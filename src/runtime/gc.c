/* gc.c - Bacon-Rajan Cycle Collector for Turmeric (Phase 10)
 *
 * This implements the Bacon-Rajan algorithm for cycle collection on top
 * of the Phase 9 rc<T> reference counting machinery.
 *
 * Key insight: when strong count reaches 0, if weak count > 0, the object
 * enters a "suspect" state. It may be part of a cycle. The collector uses
 * trial deletion: scan from strong roots (strong_count > 0), mark reachable
 * objects. Suspects not reachable from strong roots are garbage.
 *
 * per-thread-cycle-collector (PC1): every piece of collector state below lives
 * in a per-thread GcThread record -- see gc.h for the shape and
 * docs/archive/per-thread-cycle-collector-plan.md for the measurements.
 */

#include "gc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"   /* TUR_THREAD_LOCAL */
#include <pthread.h>

/* r7rs-gc: allocate through the archive's hook (rt_alloc.h) -- libc unless a
 * collector installed itself.  Object-like, so a `free` passed by name is the
 * hook's too.  The records are reachable from the process-wide slot table, a
 * plain static array, so a collector installed through the hook sees them. */
#include "rt_alloc.h"
#define malloc  tur_rt_malloc
#define calloc  tur_rt_calloc
#define realloc tur_rt_realloc
#define free    tur_rt_free

/* ========== Locks ========== */

/* A test-and-test-and-set spinlock with a CPU pause.  The record lock is only
 * ever contended by a thread freeing a block another thread allocated (rare),
 * and the table lock only by threads being born or retiring, so a spin is
 * still the right tool -- but the old process-wide lock was a bare
 * test-and-set loop, and four threads hammering it spent their whole run
 * bouncing its cache line (per-thread-cycle-collector-plan section 1.2). */
#if defined(__x86_64__) || defined(__i386__)
#  define GC_CPU_RELAX() __builtin_ia32_pause()
#elif defined(__aarch64__) || defined(__arm__)
#  define GC_CPU_RELAX() __asm__ __volatile__("yield")
#else
#  define GC_CPU_RELAX() ((void)0)
#endif

static void gc_spin_lock(volatile int *l) {
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) GC_CPU_RELAX();
    }
}
static void gc_spin_unlock(volatile int *l) {
    __atomic_store_n(l, 0, __ATOMIC_RELEASE);
}

/* ========== Per-thread records ========== */

/* One thread's collector.
 *
 * `lock` guards the two vectors a FOREIGN thread can edit -- `blocks` (a block
 * allocated here and freed on another thread swap-removes itself) and
 * `suspects` (a decrement or a free on another thread buffers or unbuffers a
 * candidate) -- together with their counts and the `orphan` flag.  Every other
 * field is touched only by the owning thread and is never locked.
 *
 * The counters are bumped with relaxed atomics because the gc_stat_* readers
 * sum them from any thread. */
typedef struct GcThread {
    volatile int      lock;
    RcControlBlock  **blocks;       /* was gc_all_blocks */
    uint32_t          n_blocks, cap_blocks;
    RcControlBlock  **suspects;     /* was gc_suspect_roots */
    uint32_t          n_suspects, cap_suspects;
    bool              orphan;       /* its thread has exited; under `lock` */
    /* owner only: */
    RcControlBlock  **grey;
    uint32_t          n_grey, cap_grey;
    RcControlBlock  **pending;      /* the white set being freed */
    uint32_t          n_pending, cap_pending;
    RcControlBlock  **cand;         /* candidates drained this collection */
    uint32_t          n_cand, cap_cand;
    uint32_t          allocs_since_collect;
    bool              in_collection;
    uint16_t          slot;
    /* statistics, relaxed atomics: */
    uint64_t          collections, freed, candidate_high_water;
} GcThread;

/* The overflow registry (GC_SLOT_SHARED).  Never collected: see gc.h. */
static GcThread gc_shared_rec = { .slot = GC_SLOT_SHARED };

/* The slot table.  An entry is written under gc_table_lock and read either
 * under it (stats, slot allocation) or, for a block's owner, with an acquire
 * load: the record outlives every block that names it (see gc_record_release),
 * so a thread holding such a block can always reach it. */
static GcThread *gc_records[GC_SLOT_MAX] = { [GC_SLOT_SHARED] = &gc_shared_rec };
static volatile int gc_table_lock = 0;
static uint32_t gc_slot_next = GC_SLOT_FIRST;
/* What retired records contributed to the gc_stat_* sums, so a statistic does
 * not fall when a worker exits.  Under gc_table_lock. */
static uint64_t gc_retired_collections = 0;
static uint64_t gc_retired_freed = 0;
static uint64_t gc_retired_high_water = 0;

/* The calling thread's record.  NULL until its first rc allocation. */
static TUR_THREAD_LOCAL GcThread *gc_self_tls = NULL;

static pthread_key_t  gc_exit_key;
static pthread_once_t gc_exit_once = PTHREAD_ONCE_INIT;

static uint16_t gc_block_slot(const RcControlBlock *cb) {
    return (uint16_t)(cb->reserved[RC_RESERVED_GC_SLOT] |
                      ((uint16_t)cb->reserved[RC_RESERVED_GC_SLOT + 1] << 8));
}
static void gc_set_block_slot(RcControlBlock *cb, uint16_t slot) {
    cb->reserved[RC_RESERVED_GC_SLOT]     = (uint8_t)(slot & 0xFFu);
    cb->reserved[RC_RESERVED_GC_SLOT + 1] = (uint8_t)(slot >> 8);
}

/* The record a block is registered in, or NULL. */
static GcThread *gc_owner(const RcControlBlock *cb) {
    uint16_t s = gc_block_slot(cb);
    if (s == GC_SLOT_NONE || s >= GC_SLOT_MAX) return NULL;
    return __atomic_load_n(&gc_records[s], __ATOMIC_ACQUIRE);
}

/* CG0: grow a RcControlBlock* vector to hold at least `needed` entries.
 * Returns false only on allocation failure, in which case the caller keeps the
 * existing (smaller) buffer -- degrading to the old drop behavior rather than
 * crashing, but only under genuine OOM. */
static bool gc_vec_reserve(RcControlBlock ***vec, uint32_t *cap, uint32_t needed) {
    if (*cap >= needed) return true;
    uint32_t ncap = *cap ? *cap : 256u;
    while (ncap < needed) {
        if (ncap > (0xFFFFFFFFu / 2u)) { ncap = needed; break; }
        ncap *= 2u;
    }
    RcControlBlock **grown =
        (RcControlBlock **)realloc(*vec, (size_t)ncap * sizeof(RcControlBlock *));
    if (!grown) return false;
    *vec = grown;
    *cap = ncap;
    return true;
}

/* Drop a record from the table and free it.  Called with no lock held, once
 * nothing names its slot: its thread has exited and its registry is empty, so
 * no block can lead anyone back to it.  The table lock orders this against a
 * stats reader that is walking the table. */
static void gc_record_release(GcThread *t) {
    gc_spin_lock(&gc_table_lock);
    gc_retired_collections += __atomic_load_n(&t->collections, __ATOMIC_RELAXED);
    gc_retired_freed       += __atomic_load_n(&t->freed, __ATOMIC_RELAXED);
    uint64_t hw = __atomic_load_n(&t->candidate_high_water, __ATOMIC_RELAXED);
    if (hw > gc_retired_high_water) gc_retired_high_water = hw;
    __atomic_store_n(&gc_records[t->slot], (GcThread *)NULL, __ATOMIC_RELEASE);
    gc_spin_unlock(&gc_table_lock);
    free(t->blocks);
    free(t->suspects);
    free(t->grey);
    free(t->pending);
    free(t->cand);
    free(t);
}

/* Thread exit (a pthread key destructor, the mechanism rc_free_queue.c uses).
 *
 * A record with no blocks goes at once.  One that still holds blocks -- stored
 * in a global, leaked, or handed to another thread -- is marked orphan and
 * stays in the table; whoever later removes its last block frees it.  Cycles
 * inside an orphan are collected by nobody: a leak, never a crash.
 *
 * The order against rc_free_queue's own exit key does not matter.  If this
 * runs first, the blocks that queue still holds keep the record (orphan) and
 * its drain frees it with the last of them.  If an allocation happens after
 * this ran, gc_self makes a fresh record and re-arms the key, and libc runs
 * this again in its next destructor round.
 *
 * `main` can itself run on a deep-stack thread (tur_deep_run), so this also
 * runs as the process ends.  It frees only a record no block names, which
 * nothing else can be reading. */
static void gc_thread_exit(void *rec) {
    /* The record comes from the key's value, not from gc_self_tls.  On macOS
     * `__thread` storage is itself freed by a pthread key destructor of
     * dyld's, which may run before this one; a read of gc_self_tls here then
     * sees fresh, zeroed storage, so every exiting thread's record stayed in
     * the table, and after 4096 threads every new one fell back to the shared
     * registry, which is never collected. */
    GcThread *t = (GcThread *)rec;
    gc_self_tls = NULL;
    if (!t || t == &gc_shared_rec) return;
    /* The scratch queues are the owner's alone and empty between collections. */
    free(t->grey);    t->grey = NULL;    t->cap_grey = t->n_grey = 0;
    free(t->pending); t->pending = NULL; t->cap_pending = t->n_pending = 0;
    free(t->cand);    t->cand = NULL;    t->cap_cand = t->n_cand = 0;
    gc_spin_lock(&t->lock);
    bool empty = t->n_blocks == 0;
    if (!empty) t->orphan = true;
    gc_spin_unlock(&t->lock);
    if (empty) gc_record_release(t);
}
/* Free the calling thread's record now if it holds no blocks, as its thread's
 * exit would.  For a runtime that is about to be unloaded (an attached REPL
 * image, a dlclosed .so): its globals go with it, so a record still in the
 * table would be reported as a leak.  Only the owner adds blocks to a record
 * (allocation and rc/adopt! both run on it), so an empty record stays empty
 * under the lock.  A later rc allocation on this thread makes a fresh record.
 * Returns false, doing nothing, while the record still holds blocks. */
bool gc_thread_release_if_empty(void) {
    GcThread *t = gc_self_tls;
    if (!t || t == &gc_shared_rec) return true;
    if (t->in_collection) return false;
    gc_spin_lock(&t->lock);
    bool empty = t->n_blocks == 0;
    gc_spin_unlock(&t->lock);
    if (!empty) return false;
    gc_self_tls = NULL;
    /* Disarm the exit key, which still names t: it would be handed the freed
     * record at thread exit.  A later allocation re-arms it. */
    (void)pthread_setspecific(gc_exit_key, NULL);
    gc_record_release(t);
    return true;
}
static void gc_exit_key_create(void) {
    (void)pthread_key_create(&gc_exit_key, gc_thread_exit);
}

/* First rc allocation on this thread: claim a slot.  The table full, or no
 * memory for a record, falls back to the shared overflow registry -- slower
 * collection (none), never incorrect. */
static GcThread *gc_self_slow(void) {
    GcThread *t = (GcThread *)calloc(1, sizeof(GcThread));
    if (t) {
        uint32_t slot = GC_SLOT_NONE;
        const uint32_t span = GC_SLOT_MAX - GC_SLOT_FIRST;
        gc_spin_lock(&gc_table_lock);
        for (uint32_t k = 0; k < span; k++) {
            uint32_t s = GC_SLOT_FIRST + (gc_slot_next - GC_SLOT_FIRST + k) % span;
            if (!gc_records[s]) { slot = s; break; }
        }
        if (slot != GC_SLOT_NONE) {
            t->slot = (uint16_t)slot;
            __atomic_store_n(&gc_records[slot], t, __ATOMIC_RELEASE);
            gc_slot_next = slot + 1u;
        }
        gc_spin_unlock(&gc_table_lock);
        if (slot == GC_SLOT_NONE) { free(t); t = NULL; }
    }
    if (!t) {
        gc_self_tls = &gc_shared_rec;
        return &gc_shared_rec;
    }
    gc_self_tls = t;
    (void)pthread_once(&gc_exit_once, gc_exit_key_create);
    (void)pthread_setspecific(gc_exit_key, (void *)t);
    return t;
}

static GcThread *gc_self(void) {
    GcThread *t = gc_self_tls;
    return t ? t : gc_self_slow();
}

/* ========== Global state ========== */

/* GC state, process-wide (gc.h).  Written with relaxed atomic stores. */
GcMode gc_mode = GC_DISABLED;
bool gc_enabled = false;

static bool gc_is_on(void) {
    return gc_enabled_now() && gc_mode_now() != GC_DISABLED;
}

/* CG6: TUR_GC_TRACE.  -1 = not yet read from the environment. */
static int gc_trace_enabled = -1;

static bool gc_trace_on(void) {
    int v = __atomic_load_n(&gc_trace_enabled, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *e = getenv("TUR_GC_TRACE");
        v = (e && *e && strcmp(e, "0") != 0) ? 1 : 0;
        __atomic_store_n(&gc_trace_enabled, v, __ATOMIC_RELAXED);
    }
    return v == 1;
}

/* ========== Initialization ========== */

void gc_init(void) {
    GcThread *t = gc_self();
    gc_spin_lock(&t->lock);
    gc_vec_reserve(&t->suspects, &t->cap_suspects, 256u);
    gc_spin_unlock(&t->lock);
    __atomic_store_n(&t->collections, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&t->freed, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&t->candidate_high_water, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_enabled, true, __ATOMIC_RELAXED);
}

void gc_shutdown(void) {
    /* CG0: release the calling thread's scratch queue.  The registry and the
     * candidate buffer are intentionally NOT freed: live control blocks still
     * reference their slots via cb->gc_index and cb->gc_buffered. */
    GcThread *t = gc_self_tls;
    if (t && t != &gc_shared_rec) {
        free(t->grey);
        t->grey = NULL;
        t->cap_grey = t->n_grey = 0;
    }
    __atomic_store_n(&gc_enabled, false, __ATOMIC_RELAXED);
}

/* ========== Color accessors ========== */

void gc_set_color(RcControlBlock *cb, GcColor color) {
    if (cb) {
        cb->color = color;
    }
}

GcColor gc_get_color(RcControlBlock *cb) {
    if (cb) {
        return cb->color;
    }
    return GC_WHITE;
}

/* ========== Suspect buffer management ========== */

void gc_collect(void);

static bool gc_add_suspect(RcControlBlock *cb) {
    if (!cb || !gc_is_on()) {
        return false;
    }

    /* CG1: O(1) dedup via the classic `buffered` flag. This used to be a linear
     * scan of the whole buffer, which was tolerable when only zombies were
     * buffered but would be quadratic now that every non-zero strong decrement
     * offers a candidate root. */
    if (cb->gc_buffered) return true;

    /* CG6: a block that cannot hold rc children cannot be a cycle root, so
     * buffering it as a candidate is pure cost -- a slot, plus a walk on every
     * collection until it is freed.  Measured on 5000 scalar rc<int>
     * clone/drop pairs, the candidate high-water went 5000 -> 0. */
    if (!cb->may_contain_cycles) return false;

    /* per-thread-cycle-collector: the candidate joins the buffer of the record
     * the block is REGISTERED in, whichever thread is dropping it -- a
     * collection only ever pairs a record's candidates with that record's
     * blocks.  A block in no registry (OOM-untracked) cannot be collected, so
     * buffering it would only leave a pointer to it behind. */
    GcThread *t = gc_owner(cb);
    if (!t) return false;

    /* DEDUP-4a: no force-collect at a watermark here.  gc_add_suspect runs on
     * the rc_strong_decrement path, so collecting from it reentered the whole
     * collector from inside a refcount drop.  The automatic trigger lives at
     * the allocation checkpoint (CG5). */
    gc_spin_lock(&t->lock);
    if (cb->gc_buffered) { gc_spin_unlock(&t->lock); return true; }   /* raced in */
    if (t->n_suspects >= t->cap_suspects) {
        if (!gc_vec_reserve(&t->suspects, &t->cap_suspects, t->n_suspects + 1u)) {
            gc_spin_unlock(&t->lock);
            return false;   /* OOM: cannot track this suspect */
        }
    }

    cb->gc_buffered = true;
    t->suspects[t->n_suspects++] = cb;
    if (t->n_suspects > t->candidate_high_water)
        __atomic_store_n(&t->candidate_high_water, (uint64_t)t->n_suspects,
                         __ATOMIC_RELAXED);   /* CG6 */
    gc_set_color(cb, GC_PURPLE);
    bool over = t->n_suspects >= GC_SUSPECT_THRESHOLD;
    gc_spin_unlock(&t->lock);

    /* Threshold mode: collect -- but only a record this thread owns.  A
     * candidate offered by another thread's drop is left for the owner. */
    if (gc_mode_now() == GC_THRESHOLD && over && t == gc_self_tls) {
        gc_collect();
    }

    return true;
}

/* Swap-remove suspects[i].  Caller holds t->lock. */
static void gc_suspect_remove_at(GcThread *t, uint32_t i) {
    RcControlBlock *cb = t->suspects[i];
    t->suspects[i] = t->suspects[t->n_suspects - 1u];
    t->n_suspects--;
    cb->gc_buffered = false;
}

/* Caller holds t->lock. */
static void gc_remove_suspect_locked(GcThread *t, RcControlBlock *cb) {
    if (!cb) return;
    if (!cb->gc_buffered) return;   /* CG1: not in the buffer, nothing to scan */

    for (uint32_t i = 0; i < t->n_suspects; i++) {
        if (t->suspects[i] == cb) {
            /* Clears the flag only when THIS record actually held it.  A
             * process with two collectors (a Turmeric host that dlopens a
             * Turmeric .so) can call this on a block the OTHER collector
             * buffered: the scan finds nothing, and clearing the flag anyway
             * would desynchronize the owner -- its buffer would keep a pointer
             * to a block about to be freed, while its own removal early-returns
             * on the cleared flag.  A stale `true` on an owned-but-absent block
             * only costs a later rescan that finds nothing. */
            gc_suspect_remove_at(t, i);
            break;
        }
    }
}

/* Remove `cb` from t's registry (and candidate buffer).  Caller holds t->lock.
 * Returns false, touching nothing, when t does not hold the block -- a block
 * of another collector in the same process (two-collectors-dlopen-boundary):
 * its gc_index indexes the OTHER registry, so the identity check fails. */
static bool gc_unregister_locked(GcThread *t, RcControlBlock *cb) {
    gc_remove_suspect_locked(t, cb);
    uint32_t idx = cb->gc_index;
    if (idx == RC_GC_INDEX_NONE || idx >= t->n_blocks || t->blocks[idx] != cb)
        return false;
    RcControlBlock *last = t->blocks[t->n_blocks - 1u];
    t->blocks[idx] = last;
    if (last) last->gc_index = idx;
    t->n_blocks--;
    cb->gc_index = RC_GC_INDEX_NONE;
    gc_set_block_slot(cb, (uint16_t)GC_SLOT_NONE);
    return true;
}

/* ========== Work queue management ========== */

static void gc_enqueue_grey(GcThread *t, RcControlBlock *cb) {
    if (!cb) return;

    /* PT1: NO linear "already queued?" scan here -- the COLOR is the dedup.
     *
     * Every call site colors the block GC_BLACK before enqueuing and refuses to
     * enqueue a block that is already GC_BLACK, so a duplicate can never be
     * offered.  The scan made a collection O(live_blocks^2): measured, 3.0 s
     * against 11 ms on a 128k-block live heap. */

    /* CG0: grow instead of silently skipping -- a dropped grey entry means the
     * mark phase misses a subgraph and the collector frees something live. */
    if (t->n_grey >= t->cap_grey) {
        if (!gc_vec_reserve(&t->grey, &t->cap_grey, t->n_grey + 1u))
            return;   /* OOM only */
    }

    t->grey[t->n_grey++] = cb;
    /* DEDUP-4b: the caller owns the color; enqueuing must not change it.
     * "Everything reachable is BLACK after the mark phase" is the invariant
     * tests/fixtures/exg5-walker-rc-payload asserts. */
}

static RcControlBlock *gc_dequeue_grey(GcThread *t) {
    if (t->n_grey == 0) {
        return NULL;
    }
    RcControlBlock *cb = t->grey[0];
    /* Swap with last and shrink */
    t->grey[0] = t->grey[t->n_grey - 1];
    t->n_grey--;
    return cb;
}

/* ========== Registry ========== */

/* CG5 forward decl: the checkpoint for a known record. */
static void gc_checkpoint(GcThread *t);

/* Register a newly allocated control block in the calling thread's record. */
void gc_register_block(RcControlBlock *cb) {
    if (!cb) return;
    GcThread *t = gc_self();

    /* CG5: the allocation checkpoint, and it must run BEFORE `cb` joins the
     * registry.  A block is registered by rc_cb_alloc_kinded *before its caller
     * has written the payload*, so a collection after the insert would hand
     * the walker uninitialised heap as a child pointer (the first version did,
     * and segfaulted in gc_get_color).  See also the AUTO-mode payload zeroing
     * in rc_cb_alloc_kinded. */
    gc_checkpoint(t);

    cb->gc_buffered = false;   /* CG1: fresh block is not in the candidate buffer */
    gc_spin_lock(&t->lock);
    if (t->n_blocks >= t->cap_blocks) {
        uint32_t want = t->cap_blocks ? t->n_blocks + 1u : 4096u;
        if (!gc_vec_reserve(&t->blocks, &t->cap_blocks, want)) {
            gc_spin_unlock(&t->lock);
            cb->gc_index = RC_GC_INDEX_NONE;   /* OOM: untracked */
            gc_set_block_slot(cb, (uint16_t)GC_SLOT_NONE);
            gc_set_color(cb, GC_WHITE);
            cb->may_contain_cycles = true;
            return;
        }
    }
    cb->gc_index = t->n_blocks;
    t->blocks[t->n_blocks++] = cb;
    gc_set_block_slot(cb, t->slot);
    gc_spin_unlock(&t->lock);
    gc_set_color(cb, GC_WHITE);
    cb->may_contain_cycles = true;  /* Default: assume it might contain cycles */
}

/* Unregister a control block (when freed).
 * CG0: O(1) swap-remove via the block's stored index.  This runs on EVERY rc
 * free -- including with the collector disabled.
 *
 * per-thread-cycle-collector 2.3: it locks the record the block NAMES, not the
 * caller's, so a block allocated on one thread and freed on another leaves the
 * right registry.  When that removes the last block of a record whose thread
 * has exited, the remover frees the record. */
void gc_unregister_block(RcControlBlock *cb) {
    if (!cb) return;
    GcThread *t = gc_owner(cb);
    if (!t) return;   /* in no registry: never registered, or already removed */
    /* CG1 (safety): gc_unregister_locked drops it from the candidate buffer
     * too -- a stale pointer there would make the next collection read freed
     * memory. */
    gc_spin_lock(&t->lock);
    bool removed = gc_unregister_locked(t, cb);
    bool release = removed && t->orphan && t->n_blocks == 0;
    gc_spin_unlock(&t->lock);
    if (release) gc_record_release(t);
}

/* The last strong reference to a block that ANOTHER thread's record holds.
 *
 * per-thread-cycle-collector (foreign-last-release): a block allocated on one
 * thread can be handed to another as a `ptr<void>` and dropped there.  The
 * owner's collection reads that block's strong count under the owner's lock,
 * and treats a buffered block at zero as garbage it may tear down (the zombie
 * sweep in gc_trial_deletion_phase).  A plain `strong_count--` on the other
 * thread lets the collection see the zero while that thread is itself tearing
 * the block down -- a double drop, or a free under the decrement's feet.
 *
 * So the decrement to zero happens under the owner's lock, and the block leaves
 * the owner's registry and candidate buffer in the same critical section: the
 * collection sees either a live block or no block.  The caller then finishes
 * the teardown (zombie or free) with the block in no registry.
 *
 * Returns true when it did the decrement, false (touching nothing) when the
 * caller's own record holds the block or none does -- the caller decrements as
 * usual then.  Called only at strong_count == 1, so the owner's own hot path
 * pays one thread-local compare per final release. */
bool gc_release_last_foreign(RcControlBlock *cb) {
    uint16_t s = gc_block_slot(cb);
    if (s == GC_SLOT_NONE) return false;
    GcThread *self = gc_self_tls;
    if (self && self->slot == s) return false;
    GcThread *t = gc_owner(cb);
    if (!t) return false;
    gc_spin_lock(&t->lock);
    cb->strong_count--;
    bool release = false;
    if (cb->strong_count == 0) {
        bool removed = gc_unregister_locked(t, cb);
        release = removed && t->orphan && t->n_blocks == 0;
    }
    gc_spin_unlock(&t->lock);
    if (release) gc_record_release(t);
    return true;
}

/* ========== The Bacon-Rajan Algorithm ========== */

/* DS3: callback passed to RCK_STRUCT walk_fns during gc_mark_phase.
 * Colors and enqueues each enumerated rc child.  ctx is the GcThread. */
static void gc_mark_struct_child(RcControlBlock *child, void *ctx) {
    if (child && gc_get_color(child) != GC_BLACK) {
        gc_set_color(child, GC_BLACK);
        gc_enqueue_grey((GcThread *)ctx, child);
    }
}

/* Mark phase: traverse from strong roots and mark reachable objects.
 * Caller holds t->lock. */
static void gc_mark_phase(GcThread *t) {
    /* Reset all colors to WHITE first */
    for (uint32_t i = 0; i < t->n_blocks; i++) {
        gc_set_color(t->blocks[i], GC_WHITE);
    }

    /* Step 1: Mark all strong roots (strong_count > 0) as BLACK */
    for (uint32_t i = 0; i < t->n_blocks; i++) {
        RcControlBlock *cb = t->blocks[i];
        if (cb->strong_count > 0) {
            gc_set_color(cb, GC_BLACK);
            gc_enqueue_grey(t, cb);
        }
    }

    /* Step 2: Propagate from strong roots.  EXG5: an RCK_EXISTENTIAL block
     * whose payload is RCEXP_RC holds an inner RcControlBlock pointer the
     * walker follows; DS3: an RCK_STRUCT block's walk_fn enumerates its rc
     * children. */
    while (t->n_grey > 0) {
        RcControlBlock *cb = gc_dequeue_grey(t);
        if (!cb) break;

        if (cb->value && cb->reserved[0] == RCK_EXISTENTIAL &&
                cb->reserved[1] == RCEXP_RC) {
            int64_t raw = *(const int64_t *)cb->value;
            RcControlBlock *inner = (RcControlBlock *)(intptr_t)raw;
            if (inner && gc_get_color(inner) != GC_BLACK) {
                gc_set_color(inner, GC_BLACK);
                gc_enqueue_grey(t, inner);
            }
        } else if (cb->value && cb->reserved[0] == RCK_STRUCT && cb->walk_fn) {
            cb->walk_fn(cb->value, gc_mark_struct_child, t);
        }
    }

    /* Step 3: All BLACK objects are reachable from strong roots */
    /* All WHITE objects with strong_count == 0 are not reachable */
}

/* Trial deletion over the zombies left in the candidate buffer.
 *
 * Takes t->lock to walk the buffer and drops it around each drop_fn: drop glue
 * is arbitrary code and may free blocks (this record's, or another thread's,
 * which takes THAT record's lock -- so no path ever holds two).  The buffer
 * may change while the lock is down, so it is re-read by index each turn; a
 * removal can at worst skip an entry, which the next collection sees. */
static void gc_trial_deletion_phase(GcThread *t) {
    gc_spin_lock(&t->lock);
    uint32_t i = 0;
    while (i < t->n_suspects) {
        RcControlBlock *cb = t->suspects[i];

        /* Check if this suspect is reachable from strong roots */
        if (gc_get_color(cb) == GC_BLACK || gc_get_color(cb) == GC_GREY) {
            /* Still reachable - not garbage, keep as suspect */
            i++;
            continue;
        }

        /* Check if strong count is now > 0 (was revived) */
        if (cb->strong_count > 0) {
            /* Was revived - remove from suspect list */
            gc_suspect_remove_at(t, i);
            gc_set_color(cb, GC_BLACK);
            continue;
        }

        /* WHITE and strong_count == 0: this is garbage.  Out of the buffer and
         * the registry (`i` is not advanced: the swap moved a new entry in). */
        gc_suspect_remove_at(t, i);
        (void)gc_unregister_locked(t, cb);
        gc_spin_unlock(&t->lock);

        /* CG4: honour the zombie contract the rest of RC upholds -- drop the
         * VALUE (it is genuinely dead) but keep the control block alive while
         * any weak reference can still observe it, so upgrade() reports "gone"
         * instead of dangling.  rc_weak_decrement frees the block once the last
         * weak reference goes away. */
        if (cb->value) {
            cb->drop_fn(cb->value);
            cb->value = NULL;
        }
        if (cb->weak_count == 0) {
            free(cb);
            __atomic_fetch_add(&t->freed, 1, __ATOMIC_RELAXED);
        }
        /* weak_count > 0: leave the zombie block for rc_weak_decrement. */
        gc_spin_lock(&t->lock);
    }
    gc_spin_unlock(&t->lock);
}

/* ========== CG2: Bacon-Rajan trial deletion ==========
 *
 * Real trial deletion subtracts the internal edges first, which is what
 * distinguishes an in-cycle reference from an external one.
 *
 * Three deliberate departures from the textbook, all safety-motivated:
 *   1. Trial decrements land on a SCRATCH counter (gc_trial), not the real
 *      strong_count. A bad walker can then only cause a missed cycle, never a
 *      corrupted live count.
 *   2. The white set is collected into a pending list and freed only after the
 *      whole traversal. Freeing during traversal would let a later sibling read
 *      a freed block's color.
 *   3. Members are flagged gc_collecting before their drop_fns run, so the
 *      child decrements inside drop glue cannot double-free.
 *
 * The walk callbacks carry the GcThread as their ctx.
 */

/* Enumerate the rc children of a block. Only layouts we can describe are
 * walkable: RCK_STRUCT via its registered walk_fn, and an RCK_EXISTENTIAL whose
 * payload is itself an rc. RCK_OPAQUE blocks have no enumerable children -- a
 * cycle routed through one is invisible to the collector, which is the
 * documented blind spot (and exactly Rust's situation with raw pointers). */
static void gc_each_child(RcControlBlock *cb, RcWalkChildFn fn, void *ctx) {
    if (!cb || !cb->value) return;
    if (cb->reserved[0] == RCK_EXISTENTIAL && cb->reserved[1] == RCEXP_RC) {
        int64_t raw = *(const int64_t *)cb->value;
        RcControlBlock *inner = (RcControlBlock *)(intptr_t)raw;
        if (inner) fn(inner, ctx);
    } else if (cb->reserved[0] == RCK_STRUCT && cb->walk_fn) {
        cb->walk_fn(cb->value, fn, ctx);
    }
}

static void gc_mark_gray(RcControlBlock *s, void *ctx);
static void gc_scan(RcControlBlock *s, void *ctx);
static void gc_scan_black(RcControlBlock *s, void *ctx);
static void gc_collect_white(RcControlBlock *s, void *ctx);

/* MarkGray: subtract one trial reference for each internal edge. */
static void gc_mark_gray_child(RcControlBlock *t, void *ctx) {
    if (!t) return;
    if (t->gc_trial > 0) t->gc_trial--;
    gc_mark_gray(t, ctx);
}
static void gc_mark_gray(RcControlBlock *s, void *ctx) {
    if (!s || s->color == GC_GREY) return;
    s->color = GC_GREY;
    gc_each_child(s, gc_mark_gray_child, ctx);
}

/* ScanBlack: this subgraph is externally reachable after all -- restore the
 * trial counts we subtracted and re-blacken. */
static void gc_scan_black_child(RcControlBlock *t, void *ctx) {
    if (!t) return;
    t->gc_trial++;
    if (t->color != GC_BLACK) gc_scan_black(t, ctx);
}
static void gc_scan_black(RcControlBlock *s, void *ctx) {
    if (!s) return;
    s->color = GC_BLACK;
    gc_each_child(s, gc_scan_black_child, ctx);
}

/* Scan: a grey block with trial refs left is reachable from outside the
 * candidate subgraph; one with none is provisionally garbage (white). */
static void gc_scan_child(RcControlBlock *t, void *ctx) { gc_scan(t, ctx); }
static void gc_scan(RcControlBlock *s, void *ctx) {
    if (!s || s->color != GC_GREY) return;
    if (s->gc_trial > 0) {
        gc_scan_black(s, ctx);
    } else {
        s->color = GC_WHITE;
        gc_each_child(s, gc_scan_child, ctx);
    }
}

/* CollectWhite: gather the garbage cycle. Nothing is freed here (see note 2). */
static void gc_collect_white_child(RcControlBlock *t, void *ctx) {
    gc_collect_white(t, ctx);
}
static void gc_collect_white(RcControlBlock *s, void *ctx) {
    GcThread *t = (GcThread *)ctx;
    if (!s || s->color != GC_WHITE || s->gc_buffered) return;
    s->color = GC_BLACK;   /* visited marker; prevents re-entry */
    if (t->n_pending >= t->cap_pending) {
        if (!gc_vec_reserve(&t->pending, &t->cap_pending, t->n_pending + 1u))
            return;   /* OOM: leave it uncollected (a leak, never unsafe) */
    }
    t->pending[t->n_pending++] = s;
    gc_each_child(s, gc_collect_white_child, ctx);
}

/* Run one trial-deletion collection over the buffered candidate roots.
 * Only roots with strong_count > 0 are candidates; strong==0 roots are zombies
 * and are left for the pre-existing zombie sweep.
 *
 * Holds t->lock across the phases that walk the two vectors (MarkRoots,
 * ScanRoots, CollectRoots) and releases it before any drop glue runs. */
static void gc_cycle_collect_phase(GcThread *t) {
    gc_spin_lock(&t->lock);
    if (t->n_suspects == 0) { gc_spin_unlock(&t->lock); return; }

    /* Reset scratch state over every registered block. */
    for (uint32_t i = 0; i < t->n_blocks; i++) {
        RcControlBlock *cb = t->blocks[i];
        if (!cb) continue;
        cb->gc_trial = cb->strong_count;
    }

    /* MarkRoots */
    for (uint32_t i = 0; i < t->n_suspects; i++) {
        RcControlBlock *s = t->suspects[i];
        if (s && s->color == GC_PURPLE && s->strong_count > 0) gc_mark_gray(s, t);
    }
    /* ScanRoots */
    for (uint32_t i = 0; i < t->n_suspects; i++) {
        RcControlBlock *s = t->suspects[i];
        if (s && s->strong_count > 0) gc_scan(s, t);
    }
    /* CollectRoots: drain the candidate roots (zombies stay in the buffer for
     * the sweep below), then CollectWhite from EACH DRAINED CANDIDATE.
     *
     * It must be the candidates, not every registered block: blocks are born
     * WHITE at registration, so sweeping all-WHITE would collect live values
     * that this collection never even looked at. */
    t->n_pending = 0;
    t->n_cand = 0;
    {
        uint32_t w = 0;
        for (uint32_t i = 0; i < t->n_suspects; i++) {
            RcControlBlock *s = t->suspects[i];
            if (s && s->strong_count > 0) {
                s->gc_buffered = false;      /* required before gc_collect_white */
                if (t->n_cand < t->cap_cand ||
                    gc_vec_reserve(&t->cand, &t->cap_cand, t->n_cand + 1u))
                    t->cand[t->n_cand++] = s;
                continue;                    /* dropped from the buffer */
            }
            t->suspects[w++] = s;            /* keep zombies for the sweep below */
        }
        t->n_suspects = w;
    }
    for (uint32_t i = 0; i < t->n_cand; i++)
        gc_collect_white(t->cand[i], t);
    t->n_cand = 0;
    gc_spin_unlock(&t->lock);

    if (t->n_pending == 0) return;

    /* Free the white set. Flag first so drop glue cannot double-free (note 3),
     * then run every drop_fn, then release the blocks. */
    for (uint32_t i = 0; i < t->n_pending; i++)
        t->pending[i]->gc_collecting = true;
    for (uint32_t i = 0; i < t->n_pending; i++) {
        RcControlBlock *cb = t->pending[i];
        if (cb->value && cb->drop_fn) { cb->drop_fn(cb->value); cb->value = NULL; }
    }
    for (uint32_t i = 0; i < t->n_pending; i++) {
        RcControlBlock *cb = t->pending[i];
        gc_unregister_block(cb);
        cb->strong_count = 0;
        if (cb->weak_count > 0) {
            /* CG4 discipline: a live weak<T> still observes this block, so keep
             * the control block as a zombie -- upgrade() must return none, not
             * dangle. It is freed by the last rc_weak_decrement. */
            cb->gc_collecting = false;
            continue;
        }
        free(cb);
        __atomic_fetch_add(&t->freed, 1, __ATOMIC_RELAXED);
    }
    t->n_pending = 0;
}

/* ========== Hand-off: adopting an rc graph from another thread ==========
 *
 * gc-owner-walks-rc-graph-moved-to-another-thread: a block stays in the record
 * of the thread that allocated it, so an rc handed to another thread (as a
 * ptr<void>, the route the Send check cannot see) is still walked by its old
 * owner's collection.  If the new thread then CHANGES the graph -- stores new
 * children and drops old ones -- the old owner follows pointers into blocks the
 * new thread is freeing.  No per-operation check can see that a block changed
 * threads, so the hand-off is explicit: the receiving thread calls
 * gc_adopt_graph on what it was handed, before it touches it.
 *
 * It walks every block reachable from `root` and moves each one that another
 * record holds into the caller's record: out of the old record's registry and
 * candidate buffer under the OLD record's lock (which a collection holds for
 * its whole walk, so the move waits for one in progress and no later
 * collection of that record can reach the block), then into the caller's
 * registry under the caller's lock.  One lock at a time, as everywhere else.
 * From then on the graph is the caller's: its own collection can collect
 * cycles in it, and the old owner never walks it again.
 *
 * Children are read only while the caller is the graph's sole user, which is
 * the hand-off contract.  A block of ANOTHER collector in the process (a
 * Turmeric .so's, two-collectors-dlopen-boundary) fails the old record's
 * identity check: it is left where it is and not descended into.  A block in
 * no registry (OOM-untracked) is left untracked but descended into.
 *
 * Returns the number of blocks moved.  Costs one walk of the reachable graph;
 * the visited set is a local open-addressing table. */

typedef struct {
    RcControlBlock **slots;
    uint32_t         cap, n;
} GcPtrSet;

static uint32_t gc_ptr_hash(const RcControlBlock *p, uint32_t mask) {
    uint64_t h = (uint64_t)(uintptr_t)p;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return (uint32_t)h & mask;
}

/* Insert p.  1 = newly added, 0 = already present, -1 = out of memory. */
static int gc_ptrset_add(GcPtrSet *s, RcControlBlock *p) {
    if ((s->n + 1u) * 2u > s->cap) {
        uint32_t ncap = s->cap ? s->cap * 2u : 64u;
        RcControlBlock **ns = (RcControlBlock **)calloc(ncap, sizeof(RcControlBlock *));
        if (!ns) return -1;
        for (uint32_t i = 0; i < s->cap; i++) {
            RcControlBlock *q = s->slots[i];
            if (!q) continue;
            uint32_t h = gc_ptr_hash(q, ncap - 1u);
            while (ns[h]) h = (h + 1u) & (ncap - 1u);
            ns[h] = q;
        }
        free(s->slots);
        s->slots = ns;
        s->cap = ncap;
    }
    uint32_t h = gc_ptr_hash(p, s->cap - 1u);
    while (s->slots[h]) {
        if (s->slots[h] == p) return 0;
        h = (h + 1u) & (s->cap - 1u);
    }
    s->slots[h] = p;
    s->n++;
    return 1;
}

typedef struct {
    RcControlBlock **items;
    uint32_t         n, cap;
    bool             oom;
} GcAdoptStack;

static void gc_adopt_push(RcControlBlock *child, void *ctx) {
    GcAdoptStack *st = (GcAdoptStack *)ctx;
    if (!child) return;
    if (st->n >= st->cap && !gc_vec_reserve(&st->items, &st->cap, st->n + 1u)) {
        st->oom = true;
        return;
    }
    st->items[st->n++] = child;
}

/* Move one block from `old` into `self`.  False when `old` does not hold it. */
static bool gc_adopt_block(GcThread *old, GcThread *self, RcControlBlock *cb) {
    gc_spin_lock(&old->lock);
    bool removed = gc_unregister_locked(old, cb);
    bool release = removed && old->orphan && old->n_blocks == 0;
    gc_spin_unlock(&old->lock);
    if (release) gc_record_release(old);
    if (!removed) return false;

    gc_spin_lock(&self->lock);
    if (self->n_blocks >= self->cap_blocks &&
        !gc_vec_reserve(&self->blocks, &self->cap_blocks, self->n_blocks + 1u)) {
        gc_spin_unlock(&self->lock);
        return true;   /* OOM: left untracked, as gc_register_block does */
    }
    cb->gc_index = self->n_blocks;
    self->blocks[self->n_blocks++] = cb;
    gc_set_block_slot(cb, self->slot);
    gc_spin_unlock(&self->lock);
    return true;
}

uint32_t gc_adopt_graph(RcControlBlock *root) {
    if (!root) return 0;
    GcThread *self = gc_self();
    GcPtrSet seen = { NULL, 0, 0 };
    GcAdoptStack st = { NULL, 0, 0, false };
    uint32_t moved = 0;
    gc_adopt_push(root, &st);
    while (st.n > 0) {
        RcControlBlock *cb = st.items[--st.n];
        int fresh = gc_ptrset_add(&seen, cb);
        if (fresh == 0) continue;
        if (fresh < 0) { st.oom = true; break; }
        GcThread *old = gc_owner(cb);
        if (old && old != self) {
            if (!gc_adopt_block(old, self, cb)) continue;   /* another collector's */
            moved++;
        }
        gc_each_child(cb, gc_adopt_push, &st);
    }
    free(st.items);
    free(seen.slots);
    if (st.oom) {
        fprintf(stderr, "rc/adopt!: out of memory walking the graph\n");
        abort();
    }
    return moved;
}

/* Main collection function: the calling thread's record. */
void gc_collect(void) {
    if (!gc_is_on()) {
        return;
    }
    /* A thread that has allocated no rc yet gets its (empty) record here, so
     * `(gc!)` counts the same on every thread.  The shared overflow registry
     * holds several threads' blocks and is never collected (gc.h). */
    GcThread *t = gc_self();
    if (t == &gc_shared_rec) return;
    /* CG5: drop glue run during a collection may allocate, which re-enters the
     * allocation checkpoint.  Refuse to nest rather than sweep a registry that
     * is mid-collection. */
    if (t->in_collection) return;
    t->in_collection = true;
    t->allocs_since_collect = 0;

    uint64_t ncoll = __atomic_add_fetch(&t->collections, 1, __ATOMIC_RELAXED);

    /* CG6: TUR_GC_TRACE.  Sampled before the phases so the "in" figures
     * describe what this collection was handed. */
    gc_spin_lock(&t->lock);
    uint32_t trace_candidates_in = t->n_suspects;
    uint32_t trace_live_in       = t->n_blocks;
    gc_spin_unlock(&t->lock);
    uint64_t trace_freed_before  = __atomic_load_n(&t->freed, __ATOMIC_RELAXED);

    /* CG2: real trial deletion over the buffered candidate roots -- this is the
     * phase that reclaims genuine strong cycles. */
    gc_cycle_collect_phase(t);

    /* Clear grey queue */
    t->n_grey = 0;

    /* Pre-existing zombie sweep (strong==0 with live weak refs).
     *
     * PT2: skipped outright when the candidate buffer is empty.
     * gc_cycle_collect_phase has just DRAINED every candidate with
     * strong_count > 0, so whatever is left is exactly the zombie set -- and
     * gc_trial_deletion_phase reads that buffer and nothing else.  With it
     * empty the pair is a no-op that would still cost gc_mark_phase a walk of
     * the whole registry.  No runtime consumer reads the colors this skips
     * (gc_is_alive has no callers; rc_upgrade tests strong_count), and
     * tests/fixtures/exg5-walker-rc-payload, which reads them through inline
     * C, leaves a real zombie in the buffer first.  Measured, 256 garbage
     * cycles against a 256k-block live heap: 34.0 ms of a 37.3 ms collection
     * was this walk. */
    gc_spin_lock(&t->lock);
    bool zombies = t->n_suspects > 0;
    if (zombies) gc_mark_phase(t);
    gc_spin_unlock(&t->lock);
    if (zombies) gc_trial_deletion_phase(t);
    t->n_grey = 0;

    if (gc_trace_on()) {
        /* One line per collection, to stderr so it never contaminates a
         * program's stdout (which the fixture harness diffs).  `#` counts this
         * thread's collections. */
        gc_spin_lock(&t->lock);
        uint32_t live_out = t->n_blocks;
        gc_spin_unlock(&t->lock);
        fprintf(stderr,
                "[gc] #%llu mode=%d candidates=%u freed=%llu live=%u->%u\n",
                (unsigned long long)ncoll, (int)gc_mode_now(),
                trace_candidates_in,
                (unsigned long long)(__atomic_load_n(&t->freed, __ATOMIC_RELAXED)
                                     - trace_freed_before),
                trace_live_in, live_out);
    }

    t->in_collection = false;
}

/* Called when strong count reaches 0 */
/* CG1: classic Bacon-Rajan PossibleRoot -- see gc.h for why this is the edge
 * that matters for strong cycles. */
void gc_possible_root(RcControlBlock *cb) {
    if (!cb || !gc_is_on()) return;
    gc_add_suspect(cb);   /* colors PURPLE and buffers, O(1)-deduped */
}

void gc_on_strong_decrement(RcControlBlock *cb) {
    if (!cb || !gc_is_on()) {
        return;
    }

    if (cb->weak_count > 0) {
        /* Enter suspect state */
        gc_add_suspect(cb);
        gc_set_color(cb, GC_PURPLE);
    }
}

/* Force collection */
void gc_force(void) {
    gc_collect();
}

/* Enable cycle collection */
void gc_enable(void) {
    __atomic_store_n(&gc_enabled, true, __ATOMIC_RELAXED);
    /* DEDUP-4: gc_collect() gates on BOTH gc_enabled and gc_mode, and gc_mode
     * starts at GC_DISABLED.  `(gc-enable!)` lowers to this function, so it
     * must pick a mode too -- the emitted copy has always defaulted to
     * GC_MANUAL here. */
    if (gc_mode_now() == GC_DISABLED)
        __atomic_store_n(&gc_mode, GC_MANUAL, __ATOMIC_RELAXED);
}

/* Disable cycle collection */
void gc_disable(void) {
    __atomic_store_n(&gc_enabled, false, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_mode, GC_DISABLED, __ATOMIC_RELAXED);   /* DEDUP-4 */
}

/* Set GC mode */
void gc_set_mode(GcMode mode) {
    __atomic_store_n(&gc_mode, mode, __ATOMIC_RELAXED);
}

/* ========== CG6: statistics accessors ========== */

/* Sum (or max) one figure over the table.  The table lock keeps every record
 * it names alive while the walk reads it (gc_record_release takes it too). */
enum { GC_STAT_COLLECTIONS, GC_STAT_FREED, GC_STAT_LIVE, GC_STAT_HIGH_WATER };

static uint64_t gc_stat_over_threads(int which) {
    uint64_t acc = 0;
    gc_spin_lock(&gc_table_lock);
    switch (which) {
    case GC_STAT_COLLECTIONS: acc = gc_retired_collections; break;
    case GC_STAT_FREED:       acc = gc_retired_freed;       break;
    case GC_STAT_HIGH_WATER:  acc = gc_retired_high_water;  break;
    default: break;
    }
    for (uint32_t s = GC_SLOT_SHARED; s < GC_SLOT_MAX; s++) {
        GcThread *t = gc_records[s];
        if (!t) continue;
        switch (which) {
        case GC_STAT_COLLECTIONS:
            acc += __atomic_load_n(&t->collections, __ATOMIC_RELAXED);
            break;
        case GC_STAT_FREED:
            acc += __atomic_load_n(&t->freed, __ATOMIC_RELAXED);
            break;
        case GC_STAT_HIGH_WATER: {
            uint64_t hw = __atomic_load_n(&t->candidate_high_water, __ATOMIC_RELAXED);
            if (hw > acc) acc = hw;
            break;
        }
        default:
            gc_spin_lock(&t->lock);
            acc += t->n_blocks;
            gc_spin_unlock(&t->lock);
            break;
        }
    }
    gc_spin_unlock(&gc_table_lock);
    return acc;
}

uint64_t gc_stat_collections(void)          { return gc_stat_over_threads(GC_STAT_COLLECTIONS); }
uint64_t gc_stat_objects_freed(void)        { return gc_stat_over_threads(GC_STAT_FREED); }
uint64_t gc_stat_live_blocks(void)          { return gc_stat_over_threads(GC_STAT_LIVE); }
uint64_t gc_stat_candidate_high_water(void) { return gc_stat_over_threads(GC_STAT_HIGH_WATER); }

uint32_t gc_thread_live_blocks(void) {
    GcThread *t = gc_self_tls;
    if (!t) return 0;
    gc_spin_lock(&t->lock);
    uint32_t n = t->n_blocks;
    gc_spin_unlock(&t->lock);
    return n;
}

uint32_t gc_thread_suspect_count(void) {
    GcThread *t = gc_self_tls;
    if (!t) return 0;
    gc_spin_lock(&t->lock);
    uint32_t n = t->n_suspects;
    gc_spin_unlock(&t->lock);
    return n;
}

/* ========== CG5: automatic collection (GC_AUTO) ========== */

void gc_auto(void) {
    __atomic_store_n(&gc_enabled, true, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_mode, GC_AUTO, __ATOMIC_RELAXED);
    if (gc_self_tls) gc_self_tls->allocs_since_collect = 0;
}

/* The checkpoint for one record.  Each thread counts its own allocations and
 * its own candidates (allocs_since_collect is reset by gc_collect too, so an
 * explicit `(gc!)` restarts the window). */
static void gc_checkpoint(GcThread *t) {
    if (gc_mode_now() != GC_AUTO || !gc_enabled_now()) return;
    if (t == &gc_shared_rec || t->in_collection) return;

    t->allocs_since_collect++;

    /* Two triggers, because either alone has a blind spot.  A candidate-count
     * trigger misses a program that allocates heavily but buffers few
     * candidates (nothing ever reaches the watermark); an allocation-count
     * trigger alone makes a cycle-churning program wait out the full interval
     * even while candidates pile up.  The candidate count is read under the
     * lock: another thread's drop can change it. */
    bool by_allocations = t->allocs_since_collect >= GC_AUTO_ALLOC_INTERVAL;
    bool by_candidates = false;
    if (!by_allocations) {
        gc_spin_lock(&t->lock);
        by_candidates = t->n_suspects >= GC_SUSPECT_THRESHOLD;
        gc_spin_unlock(&t->lock);
    }
    if (!by_candidates && !by_allocations) return;

    gc_collect();
}

void gc_on_alloc_checkpoint(void) {
    GcThread *t = gc_self_tls;
    if (t) gc_checkpoint(t);
}

/* Check if a weak pointer's target is still alive */
bool gc_is_alive(RcControlBlock *cb) {
    if (!cb) return false;
    /* Alive if strong count > 0 */
    if (cb->strong_count > 0) return true;
    /* Or if it's reachable from strong roots (was marked BLACK/GREY in last collection) */
    GcColor color = gc_get_color(cb);
    return (color == GC_BLACK || color == GC_GREY);
}
