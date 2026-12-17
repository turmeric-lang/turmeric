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

int main(void) {
    test_two_threads_collect();
    test_moved_block_freed_elsewhere(0);
    test_moved_block_freed_elsewhere(1);
    test_orphaned_record();
    test_collect_is_per_thread();
    if (failures) {
        printf("gc-per-thread: %d failed\n", failures);
        return 1;
    }
    printf("gc-per-thread: all passed\n");
    return 0;
}
