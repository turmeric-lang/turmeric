/* gc-per-thread.c -- the runtime collector with more than one thread.
 *
 * per-thread-cycle-collector-plan PC1: one collector record per thread.  Each
 * case here is a shape the plan's section 2 has to keep safe, driven at the C
 * level against the archive's gc.c / rc.c so it runs under any sanitizer the
 * build carries (ASan in Debug).  Build gc.c with -fsanitize=thread to check
 * the locking:
 *
 *   cc -fsanitize=thread -g -pthread -Isrc/runtime tests/turi/gc-per-thread.c \
 *      src/runtime/{gc,rc,rc_free_queue,rt_alloc}.c -o /tmp/gcpt && /tmp/gcpt
 *
 * Exit status 0 = every assertion held.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "rc.h"
#include "gc.h"
#include "rc_free_queue.h"

static int failures = 0;
static pthread_mutex_t check_mu = PTHREAD_MUTEX_INITIALIZER;

static void check(int cond, const char *what) {
    pthread_mutex_lock(&check_mu);
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) failures++;
    pthread_mutex_unlock(&check_mu);
}

#define TY_RC_KIND 9   /* TypeKind TY_RC; see gc-runtime-copy-parity.c */

/* An rc whose payload is a heap cell holding one rc child: the RCK_EXISTENTIAL
 * / RCEXP_RC shape gc_each_child walks. */
static RcControlBlock *make_rc_cell(void) {
    RcControlBlock *cb = rc_cb_alloc_kinded(sizeof(int64_t), TY_RC_KIND, NULL,
                                           RCK_EXISTENTIAL, RCEXP_RC);
    void *cell = calloc(1, sizeof(int64_t));
    rc_set_value(cb, cell, NULL);
    return cb;
}

/* Build a two-node strong cycle and drop the external handles. */
static void build_garbage_cycle(void) {
    RcControlBlock *a = make_rc_cell();
    RcControlBlock *b = make_rc_cell();
    *(int64_t *)a->value = (int64_t)(intptr_t)b;
    rc_strong_increment(b);
    *(int64_t *)b->value = (int64_t)(intptr_t)a;
    rc_strong_increment(a);
    rc_strong_decrement(a);
    rc_strong_decrement(b);
}

/* --- 1. two threads collect their own cycles at once (plan 1.1) --------- */

static void *churn_cycles(void *arg) {
    int n = (int)(intptr_t)arg;
    for (int i = 0; i < n; i++) build_garbage_cycle();
    gc_collect();
    /* Everything this thread built was garbage, and it was collected here. */
    uint32_t live = gc_thread_live_blocks();
    return (void *)(intptr_t)live;
}

static void test_two_threads_collect(void) {
    enum { N = 50000 };
    gc_auto();
    pthread_t ta, tb;
    pthread_create(&ta, NULL, churn_cycles, (void *)(intptr_t)N);
    pthread_create(&tb, NULL, churn_cycles, (void *)(intptr_t)N);
    void *la, *lb;
    pthread_join(ta, &la);
    pthread_join(tb, &lb);
    check((intptr_t)la == 0 && (intptr_t)lb == 0,
          "two-threads-each-collect-their-own-cycles");
    gc_disable();
}

/* --- 2. an rc freed on a thread that did not allocate it (plan 2.3) ---- */

static void *drop_it(void *arg) {
    RcControlBlock *cb = (RcControlBlock *)arg;
    rc_strong_decrement(cb);
    rc_free_queue_drain();
    return NULL;
}

static void test_moved_block_freed_elsewhere(int collector_on) {
    if (collector_on) gc_enable(); else gc_disable();
    uint32_t before = gc_thread_live_blocks();
    enum { N = 2000 };
    RcControlBlock *blocks[N];
    for (int i = 0; i < N; i++) blocks[i] = rc_cb_alloc(sizeof(int64_t), 0, NULL);
    check(gc_thread_live_blocks() == before + N, "moved-blocks-registered-here");
    /* Every fourth block is freed on another thread while this one allocates
     * and frees its own: that free locks THIS thread's record. */
    for (int i = 0; i < N; i++) {
        pthread_t w;
        if (i % 4 == 0) {
            pthread_create(&w, NULL, drop_it, blocks[i]);
            RcControlBlock *own = rc_cb_alloc(sizeof(int64_t), 0, NULL);
            rc_strong_decrement(own);
            rc_free_queue_drain();
            pthread_join(w, NULL);
        } else {
            drop_it(blocks[i]);
        }
    }
    check(gc_thread_live_blocks() == before,
          collector_on ? "moved-blocks-left-the-owner-registry (collector on)"
                       : "moved-blocks-left-the-owner-registry (collector off)");
    gc_disable();
}

/* --- 3. a block that outlives its thread (plan 2.4) -------------------- */

static RcControlBlock *g_survivor = NULL;

static void *leave_one_behind(void *arg) {
    (void)arg;
    g_survivor = rc_cb_alloc(sizeof(int64_t), 0, NULL);
    RcControlBlock *tmp = rc_cb_alloc(sizeof(int64_t), 0, NULL);
    rc_strong_decrement(tmp);
    rc_free_queue_drain();
    return NULL;
}

static void *leave_nothing(void *arg) {
    (void)arg;
    RcControlBlock *tmp = rc_cb_alloc(sizeof(int64_t), 0, NULL);
    rc_strong_decrement(tmp);
    rc_free_queue_drain();
    return NULL;
}

static void *collect_once(void *arg) {
    (void)arg;
    gc_collect();
    return NULL;
}

static void test_orphaned_record(void) {
    uint64_t live0 = gc_stat_live_blocks();
    pthread_t t;
    pthread_create(&t, NULL, leave_nothing, NULL);
    pthread_join(t, NULL);
    check(gc_stat_live_blocks() == live0, "exited-thread-with-no-blocks-leaves-none");

    pthread_create(&t, NULL, leave_one_behind, NULL);
    pthread_join(t, NULL);
    check(gc_stat_live_blocks() == live0 + 1, "orphaned-block-still-counted");
    /* Freed here, on main: it unregisters from the orphan, which goes with it.
     * Under ASan a use of the freed record would be reported. */
    rc_strong_decrement(g_survivor);
    rc_free_queue_drain();
    check(gc_stat_live_blocks() == live0, "orphan-freed-by-another-thread");

    /* The slot is reusable: many short-lived threads, more than the table
     * holds, each leaving nothing behind. */
    for (int i = 0; i < 5000; i++) {
        pthread_create(&t, NULL, leave_nothing, NULL);
        pthread_join(t, NULL);
    }
    check(gc_stat_live_blocks() == live0, "slots-recycled-across-5000-threads");

    /* ...and those threads gave their slots back: one more thread still gets
     * a record of its own, so its collection counts (the shared overflow
     * registry is never collected).  This failed only on macOS, where the
     * exit destructor read `__thread` storage dyld had already freed. */
    gc_enable();
    uint64_t coll0 = gc_stat_collections();
    pthread_create(&t, NULL, collect_once, NULL);
    pthread_join(t, NULL);
    check(gc_stat_collections() == coll0 + 1, "fresh-thread-gets-its-own-record");
    gc_disable();
}

/* --- 4. (gc!) collects the calling thread only (plan 2.6) -------------- */

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  cv = PTHREAD_COND_INITIALIZER;
static int stage = 0;

static void *worker_cycle(void *arg) {
    (void)arg;
    build_garbage_cycle();
    uint32_t built = gc_thread_live_blocks();
    pthread_mutex_lock(&mu);
    stage = 1;
    pthread_cond_broadcast(&cv);
    while (stage != 2) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
    uint32_t after_main = gc_thread_live_blocks();
    gc_collect();
    uint32_t after_own = gc_thread_live_blocks();
    check(built == 2 && after_main == 2,
          "main-collection-leaves-worker-cycle-alone");
    check(after_own == 0, "worker-collects-its-own-cycle");
    return NULL;
}

static void test_collect_is_per_thread(void) {
    gc_enable();
    uint64_t coll0 = gc_stat_collections();
    pthread_t t;
    pthread_create(&t, NULL, worker_cycle, NULL);
    pthread_mutex_lock(&mu);
    while (stage != 1) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
    gc_collect();
    pthread_mutex_lock(&mu);
    stage = 2;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    pthread_join(t, NULL);
    /* Main's and the worker's collections both count, and the worker's
     * survive its exit. */
    check(gc_stat_collections() >= coll0 + 2, "collections-summed-over-threads");
    gc_disable();
}

/* --- 5. rc/adopt!: a handed-over graph moves to its new thread ---------
 *
 * gc-owner-walks-rc-graph-moved-to-another-thread.  Main builds a two-node
 * cycle a <-> b, keeps one external handle on a, and hands that handle to a
 * worker.  The worker adopts the graph: both blocks leave main's record for
 * its own, so dropping the external handle buffers a candidate in the
 * WORKER's record and the worker's own collection reclaims the cycle. */

typedef struct { RcControlBlock *a; uint32_t before, adopted, after, collected; } AdoptRun;

static void *adopt_and_collect(void *arg) {
    AdoptRun *run = (AdoptRun *)arg;
    run->before    = gc_thread_live_blocks();
    run->adopted   = gc_adopt_graph(run->a);
    run->after     = gc_thread_live_blocks();
    rc_strong_decrement(run->a);           /* 2 -> 1: a candidate, here */
    gc_collect();
    run->collected = gc_thread_live_blocks();
    return NULL;
}

static RcControlBlock *g_orphan_root;
static void *leave_a_pair_behind(void *arg) {
    (void)arg;
    RcControlBlock *a = make_rc_cell();
    RcControlBlock *b = make_rc_cell();
    *(int64_t *)a->value = (int64_t)(intptr_t)b;   /* a owns b */
    g_orphan_root = a;
    return NULL;
}

static void test_adopt(void) {
    gc_set_mode(GC_MANUAL);
    gc_enable();
    uint32_t main0 = gc_thread_live_blocks();

    RcControlBlock *a = make_rc_cell();
    RcControlBlock *b = make_rc_cell();
    *(int64_t *)a->value = (int64_t)(intptr_t)b;
    rc_strong_increment(b);
    *(int64_t *)b->value = (int64_t)(intptr_t)a;
    rc_strong_increment(a);                /* a: 2 (b's edge + ours), b: 1 */
    rc_strong_decrement(b);
    check(gc_thread_live_blocks() == main0 + 2, "cycle-built-on-main");
    check(gc_adopt_graph(a) == 0, "adopting-own-graph-moves-nothing");

    AdoptRun run = { a, 0, 0, 0, 0 };
    pthread_t t;
    pthread_create(&t, NULL, adopt_and_collect, &run);
    pthread_join(t, NULL);
    check(run.before == 0 && run.adopted == 2 && run.after == 2,
          "adopt-moves-the-whole-graph");
    check(gc_thread_live_blocks() == main0, "adopted-blocks-leave-the-old-owner");
    check(run.collected == 0, "new-owner-collects-the-adopted-cycle");

    /* Adopting from an orphan: the thread that allocated the pair has exited.
     * Taking its last blocks frees its record (ASan sees a use if not). */
    uint64_t live0 = gc_stat_live_blocks();
    pthread_create(&t, NULL, leave_a_pair_behind, NULL);
    pthread_join(t, NULL);
    check(gc_stat_live_blocks() == live0 + 2, "orphaned-pair-counted");
    check(gc_adopt_graph(g_orphan_root) == 2, "adopt-from-an-orphan");
    check(gc_thread_live_blocks() == main0 + 2 && gc_stat_live_blocks() == live0 + 2,
          "orphans-blocks-now-mains");
    rc_strong_decrement(g_orphan_root);
    rc_free_queue_drain();
    check(gc_stat_live_blocks() == live0, "adopted-pair-freed");
    gc_disable();
}

int main(void) {
    test_two_threads_collect();
    test_moved_block_freed_elsewhere(0);
    test_moved_block_freed_elsewhere(1);
    test_orphaned_record();
    test_collect_is_per_thread();
    test_adopt();
    if (failures) {
        printf("gc-per-thread: %d failed\n", failures);
        return 1;
    }
    printf("gc-per-thread: all passed\n");
    return 0;
}
