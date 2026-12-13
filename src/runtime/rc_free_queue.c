/* rc_free_queue.c - Deferred free queue implementation for RC values (Phase 9)
 */

#include "rc_free_queue.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "platform.h"   /* TUR_THREAD_LOCAL */
#include <pthread.h>

/* The per-thread queue's spill buffer comes from libc, not the hook below:
 * its only reference lives in thread-local storage, which a collector
 * installed through the hook does not scan (r7gc.c's limits), so a buffer
 * from its heap could be reclaimed while a drain is walking it. */
static void *rcq_spill_malloc(size_t n)           { return malloc(n); }
static void *rcq_spill_realloc(void *p, size_t n) { return realloc(p, n); }
static void  rcq_spill_free(void *p)              { free(p); }

/* r7rs-gc: allocate through the archive's hook (rt_alloc.h) -- libc unless a
 * collector installed itself.  Object-like, so a `free` passed by name is the
 * hook's too. */
#include "rt_alloc.h"
#define malloc  tur_rt_malloc
#define calloc  tur_rt_calloc
#define realloc tur_rt_realloc
#define free    tur_rt_free

/* The deferred free queue is PER THREAD (rc-release-on-two-threads-races).
 *
 * It used to be one process-wide array, commented "v1 is single-threaded",
 * and two threads each releasing their OWN rc values -- nothing shared --
 * pushed to and drained it at once: a double free in 20 runs of 20 of a two-
 * worker clone/drop loop.  A lock around it fixed that and cost ~25 ns per rc
 * allocate/free pair on one thread (0.145 s -> 0.22 s over 3M pairs), so each
 * thread now keeps its own queue and frees what it released, with no
 * synchronization at all.  The block registry in gc.c is still process-wide
 * and keeps a lock; see gc_reg_lock.
 *
 * Storage: an inline array in the thread's TLS, spilled to the heap only when
 * a cascade queues more than RC_FREE_QUEUE_INLINE blocks at once, and handed
 * back when the drain that emptied it ends.  So a thread that exits holds no
 * buffer.  A thread that exits with blocks still pending -- released through
 * a site that queues without draining, such as a collection's value-release
 * shim -- drains them in the key destructor below; with one shared queue some
 * other thread used to drain them for it.
 *
 * The drain-on-full threshold is still RC_FREE_QUEUE_CAPACITY: a push drains
 * outside a drain only once that many blocks are pending, exactly as before,
 * so no block is freed earlier than it used to be. */
#define RC_FREE_QUEUE_INLINE 128
static TUR_THREAD_LOCAL RcFreeQueue rc_free_queue;
static TUR_THREAD_LOCAL RcControlBlock *rc_free_queue_inline[RC_FREE_QUEUE_INLINE];

/* Thread exit: drain what this thread still has pending, then release a
 * spilled buffer.  Armed on the thread's first push.  If a later key
 * destructor (a ^thread-local block's) pushes again, the push re-arms the key
 * and libc runs this again in its next round. */
static pthread_key_t rcq_exit_key;
static pthread_once_t rcq_exit_once = PTHREAD_ONCE_INIT;
static TUR_THREAD_LOCAL bool rcq_exit_armed = false;

static void rcq_thread_exit(void *unused) {
    (void)unused;
    rcq_exit_armed = false;
    rc_free_queue_shutdown();
}
static void rcq_exit_key_create(void) {
    (void)pthread_key_create(&rcq_exit_key, rcq_thread_exit);
}
static void rcq_arm_thread_exit(void) {
    if (rcq_exit_armed) return;
    rcq_exit_armed = true;
    (void)pthread_once(&rcq_exit_once, rcq_exit_key_create);
    (void)pthread_setspecific(rcq_exit_key, (void *)1);
}

void rc_free_queue_init(void) {
    if (rc_free_queue.items) {
        return;  /* Already initialized */
    }
    rc_free_queue.items = rc_free_queue_inline;
    rc_free_queue.capacity = RC_FREE_QUEUE_INLINE;
    rc_free_queue.count = 0;
    rc_free_queue.head = 0;
    rc_free_queue.draining = false;
    rcq_arm_thread_exit();
}

/* Back to the inline array once the queue is empty, freeing a spill. */
static void rc_free_queue_unspill(void) {
    if (rc_free_queue.items && rc_free_queue.items != rc_free_queue_inline) {
        rcq_spill_free(rc_free_queue.items);
        rc_free_queue.items = rc_free_queue_inline;
        rc_free_queue.capacity = RC_FREE_QUEUE_INLINE;
    }
}

/* rc-free-queue-drain-quadratic: reclaim the drained prefix [0, head).
 *
 * The one memmove the cursor design still needs, and it runs only when the
 * queue would otherwise overflow -- not once per freed block.  Each compaction
 * moves the UNdrained tail only, and it can only happen after `head` slots have
 * been consumed, so the moved-pointer total stays linear in the number of
 * blocks freed rather than quadratic. */
static void rc_free_queue_compact(void) {
    if (rc_free_queue.head == 0) return;
    uint32_t live = rc_free_queue.count - rc_free_queue.head;
    if (live > 0) {
        memmove(rc_free_queue.items,
                rc_free_queue.items + rc_free_queue.head,
                (size_t)live * sizeof(RcControlBlock *));
    }
    rc_free_queue.count = live;
    rc_free_queue.head = 0;
}

void rc_free_queue_shutdown(void) {
    if (rc_free_queue.items) {
        /* Drain any remaining items before shutting down */
        rc_free_queue_drain();

        rc_free_queue_unspill();
        rc_free_queue.items = NULL;
        rc_free_queue.capacity = 0;
        rc_free_queue.count = 0;
        rc_free_queue.head = 0;
        rc_free_queue.draining = false;
    }
}

void rc_free_queue_push(RcControlBlock *cb) {
    if (!cb) return;

    /* Initialize queue on first use */
    if (!rc_free_queue.items) {
        rc_free_queue_init();
    }

    if (rc_free_queue.count >= rc_free_queue.capacity) {
        /* 1. Reclaim any drained prefix first -- inside a drain this is usually
         *    the whole array, so the queue rarely has to grow at all. */
        rc_free_queue_compact();

        /* 2. Outside a drain, once RC_FREE_QUEUE_CAPACITY blocks are pending,
         *    freeing everything pending is the cheapest way to make room AND is
         *    what bounds the queue's memory.  Never from inside one: that is
         *    the reentrancy the `draining` flag exists to prevent (and the same
         *    shape DEDUP-4a removed from the collector's suspect path -- a free
         *    must not re-enter the freer). */
        if (!rc_free_queue.draining && rc_free_queue.count >= RC_FREE_QUEUE_CAPACITY)
            rc_free_queue_drain();

        /* 3. Still no room -- spill out of the inline array, or grow the spill.
         *
         *    The old code printed to stderr and then SKIPPED the block, which
         *    leaked it outright; the emitted replica aborted instead.  Growing
         *    is what the GC's own vectors settled on (CG0) for exactly this. */
        if (rc_free_queue.count >= rc_free_queue.capacity) {
            uint32_t ncap = rc_free_queue.capacity * 2u;
            RcControlBlock **grown;
            if (rc_free_queue.items == rc_free_queue_inline) {
                grown = (RcControlBlock **)rcq_spill_malloc((size_t)ncap * sizeof(RcControlBlock *));
                if (grown)
                    memcpy(grown, rc_free_queue_inline,
                           (size_t)rc_free_queue.count * sizeof(RcControlBlock *));
            } else {
                grown = (RcControlBlock **)rcq_spill_realloc(
                    rc_free_queue.items, (size_t)ncap * sizeof(RcControlBlock *));
            }
            if (!grown) {
                /* Genuine OOM: leak this block rather than abort.  A leak is
                 * never unsafe; the process is already out of memory. */
                fprintf(stderr, "rc_free_queue: out of memory, leaking a block\n");
                return;
            }
            rc_free_queue.items = grown;
            rc_free_queue.capacity = ncap;
        }
    }

    rc_free_queue.items[rc_free_queue.count++] = cb;
}

uint32_t rc_free_queue_drain(void) {
    if (!rc_free_queue.items || rc_free_queue.count == 0) {
        return 0;
    }
    /* Reentrancy: an outer drain already owns the walk, and every block this
     * call would free is either already freed or still ahead of its cursor.
     * Returning 0 is honest -- THIS call freed nothing. */
    if (rc_free_queue.draining) {
        return 0;
    }
    rc_free_queue.draining = true;

    uint32_t freed = 0;

    /* Process iteratively to keep stack depth constant regardless of nesting.
     *
     * Both `head` and `count` are re-read every iteration and deliberately not
     * cached: rc_cb_free runs drop glue, which pushes children onto the back
     * (growing `count`, and possibly spilling, reallocating or compacting
     * `items`, which rewrites `head`).  FIFO order is preserved -- children
     * queued by this pass are freed after everything already pending, in the
     * same pass. */
    while (rc_free_queue.head < rc_free_queue.count) {
        RcControlBlock *cb = rc_free_queue.items[rc_free_queue.head++];
        rc_cb_free(cb);
        freed++;
    }

    rc_free_queue.count = 0;
    rc_free_queue.head = 0;
    rc_free_queue_unspill();
    rc_free_queue.draining = false;
    return freed;
}

bool rc_free_queue_is_empty(void) {
    return rc_free_queue_size() == 0;
}

void rc_free_queue_reset_drain_state(void) {
    /* Only the flag: `head` and `count` still describe a consistent queue --
     * everything before `head` is freed, everything from `head` is pending --
     * so the next drain resumes correctly rather than re-freeing. */
    rc_free_queue.draining = false;
}

uint32_t rc_free_queue_size(void) {
    /* Blocks still PENDING -- the drained prefix does not count.  Reported this
     * way so a caller sampling the queue mid-drain sees what is left to do. */
    return rc_free_queue.count - rc_free_queue.head;
}
