/* gc.h - Bacon-Rajan Cycle Collector for Turmeric (Phase 10)
 *
 * This implements a cycle collector layered on top of the Phase 9 rc<T>
 * reference counting machinery. The Bacon-Rajan algorithm uses trial
 * deletion to collect cycles that would otherwise leak with pure RC.
 *
 * See effects-plan.md §5.1.2 for design details.
 */

#ifndef TUR_GC_H
#define TUR_GC_H

#include <stdint.h>
#include <stdbool.h>

#include "rc.h"

/* GcColor is defined in rc.h to avoid circular dependency */

/* GC mode for the collector */
typedef enum {
    GC_DISABLED,   /* No cycle collection (default for v1) */
    GC_MANUAL,     /* Collection only when explicitly triggered */
    GC_THRESHOLD,  /* Collection when suspect buffer exceeds threshold */
    /* CG5: collection driven automatically from ALLOCATION checkpoints -- see
     * gc_on_alloc_checkpoint.  Appended last so the existing ordinals, which
     * the emitted copy of this enum also encodes, are unchanged. */
    GC_AUTO
} GcMode;

/* Configuration constants */
#define GC_SUSPECT_THRESHOLD 128  /* Trigger collection when this many suspects */
/* CG0 made this a "force a collection at this size" trigger rather than a hard
 * cap.  DEDUP-4a then removed the force-collect entirely -- it reentered the
 * collector from inside a refcount decrement (see gc_add_suspect) -- so this is
 * now UNUSED by the collector itself.  Kept because the emitted copy in
 * emit_module.c still defines the same constant, and the two must not drift
 * while both exist; a pressure-driven trigger belongs to CG5. */
#define GC_MAX_SUSPECTS 4096

/* CG5: allocations between AUTO collections.  The second half of the AUTO
 * heuristic: a program that buffers few candidates but allocates heavily still
 * gets swept, which a candidate-count trigger alone would miss entirely. */
#define GC_AUTO_ALLOC_INTERVAL 4096

/* ------------------------------------------------------------------------- *
 * per-thread-cycle-collector PC1: one collector per thread.
 *
 * rc<T> is not Send, so an rc graph belongs to one thread and no cycle spans
 * two.  Every thread therefore keeps its OWN registry, candidate buffer and
 * scratch queues in a GcThread record (gc.c), created on its first rc
 * allocation, and a collection walks the calling thread's record only: no
 * stop-the-world, and no other thread's blocks are ever looked at.
 *
 * A block names its record by a 16-bit slot in cb->reserved
 * (RC_RESERVED_GC_SLOT, rc.h), indexing a process-wide table of records.
 * Every registry edit locks the record the block names -- a lock only its own
 * thread takes in the ordinary case, so threads that each churn their own rc
 * values share no cache line (they used to share one spinlock, ~120x slower
 * at four threads than one).
 *
 *   GC_SLOT_NONE    the block is in no registry.
 *   GC_SLOT_SHARED  the overflow registry, for a thread that could not get a
 *                   record of its own (table full, or OOM).  It is a registry
 *                   only: several threads' blocks sit in it, so nothing ever
 *                   collects it -- a cycle there leaks, it never crashes.
 *   GC_SLOT_FIRST.. per-thread records.
 *
 * The registry globals this replaced (gc_all_blocks, gc_suspect_roots and
 * their counts) are gone; gc_thread_live_blocks / gc_thread_suspect_count read
 * the calling thread's figures, and the gc_stat_* accessors sum every thread.
 * ------------------------------------------------------------------------- */
#define GC_SLOT_NONE   0u
#define GC_SLOT_SHARED 1u
#define GC_SLOT_FIRST  2u
#define GC_SLOT_MAX    4096u   /* records in the table, slots 0-1 included */

/* GC state -- process-wide.  `(gc-auto!)` in main turns collection on for
 * every thread; each then collects its own record at its own checkpoints.
 * Read with a relaxed atomic load (gc_mode_now / gc_enabled_now): they change
 * a handful of times per run, from any thread. */
extern GcMode gc_mode;
extern bool gc_enabled;

static inline GcMode gc_mode_now(void) {
    return (GcMode)__atomic_load_n(&gc_mode, __ATOMIC_RELAXED);
}
static inline bool gc_enabled_now(void) {
    return __atomic_load_n(&gc_enabled, __ATOMIC_RELAXED);
}

/* Initialize the GC subsystem */
void gc_init(void);

/* Shutdown the GC subsystem */
void gc_shutdown(void);

/* Called when strong count reaches 0 on a control block */
void gc_on_strong_decrement(RcControlBlock *cb);

/* CG1: classic Bacon-Rajan PossibleRoot. Called on a strong decrement that
 * leaves the count > 0 -- the edge a self-sustaining cycle actually produces,
 * and the one the old zombie-only hook never saw. Colors the block PURPLE and
 * buffers it as a candidate root (O(1), deduped via cb->gc_buffered).
 *
 * Buffering alone does not reclaim anything: the mark phase still treats every
 * block with strong_count > 0 as a root, so candidates are re-blackened each
 * collection. CG2 replaces that phase with real trial deletion, which is what
 * turns these candidates into collected garbage. */
void gc_possible_root(RcControlBlock *cb);

/* Main collection function - runs the Bacon-Rajan algorithm over the CALLING
 * thread's record.  A cycle built on another thread is that thread's to
 * collect. */
void gc_collect(void);

/* Force a full collection cycle */
void gc_force(void);

/* Enable cycle collection */
void gc_enable(void);

/* Disable cycle collection */
void gc_disable(void);

/* Set GC mode */
void gc_set_mode(GcMode mode);

/* CG5: enable collection in GC_AUTO mode -- what `(gc-auto!)` lowers to. */
void gc_auto(void);

/* ------------------------------------------------------------------------- *
 * CG6: observability.
 *
 * The counters have existed since Phase 10 but nothing surfaced them, so
 * "run the suite and see how much garbage accumulates" was unanswerable.
 * These are the four numbers `(gc-stats ...)` reads, plus TUR_GC_TRACE for a
 * per-collection log.
 *
 * All four are plain counts, so `:int` on the Turmeric side is the honest type
 * -- not a stand-in for something structured.
 * ------------------------------------------------------------------------- */
/* Accessors, so the emitted intrinsics call a function rather than naming a
 * global -- the globals are `static` in the emitted replica but external in the
 * archive, and a call works for both. */
uint64_t gc_stat_collections(void);
uint64_t gc_stat_objects_freed(void);
uint64_t gc_stat_live_blocks(void);
uint64_t gc_stat_candidate_high_water(void);

/* per-thread-cycle-collector: the four gc_stat_* figures are PROCESS-wide --
 * collections and objects freed sum every thread's record (retired records
 * included), live blocks sums every registry, and the candidate high-water
 * mark is the largest any one thread reached.  Racy by a few counts while
 * other threads run, which is what a statistic is.
 *
 * These two are the CALLING thread's own figures -- what the old
 * gc_all_blocks_count / gc_suspect_count globals read when there was one
 * registry.  Zero on a thread that has never allocated an rc. */
uint32_t gc_thread_live_blocks(void);
uint32_t gc_thread_suspect_count(void);

/* CG5: the allocation checkpoint.  Called from gc_register_block, i.e. on every
 * rc block allocation, and collects if GC_AUTO's heuristic says to.
 *
 * ALLOCATION is deliberately the only automatic trigger site.  The obvious
 * alternative -- collecting when the candidate buffer grows, on the
 * rc_strong_decrement path -- reenters the collector from inside a caller's
 * refcount drop, re-marking and potentially freeing blocks mid-mutation.  That
 * is what DEDUP-4a removed from gc_add_suspect and must not come back.  At an
 * allocation site no caller is mid-mutation. */
void gc_on_alloc_checkpoint(void);

/* Check if the value referenced by a weak pointer is still alive
 * (strong count > 0 or reachable from strong roots) */
bool gc_is_alive(RcControlBlock *cb);

/* Mark a control block with a color */
void gc_set_color(RcControlBlock *cb, GcColor color);

/* Get the color of a control block */
GcColor gc_get_color(RcControlBlock *cb);

/* Register a newly allocated control block with the GC */
void gc_register_block(RcControlBlock *cb);

/* Unregister a control block (when freed) */
void gc_unregister_block(RcControlBlock *cb);

/* The final strong decrement of a block another thread's record holds: done
 * under that record's lock, and the block detached from it at zero, so the
 * owner's concurrent collection never tears it down too.  Returns false, with
 * nothing done, for a block of the caller's own record (or of none). */
bool gc_release_last_foreign(RcControlBlock *cb);

/* Hand-off: move every block reachable from `root` that another thread's
 * record holds into the calling thread's record, so the old owner's collection
 * never walks it again.  `(rc/adopt! r)` lowers to it; the receiving thread
 * calls it before touching an rc it was handed.  Returns the blocks moved. */
uint32_t gc_adopt_graph(RcControlBlock *root);

/* Free the calling thread's collector record if it holds no blocks (what its
 * thread's exit does).  For a runtime about to be unloaded, so its record is
 * not reported as a leak.  False, doing nothing, while blocks remain. */
bool gc_thread_release_if_empty(void);

#endif /* TUR_GC_H */
