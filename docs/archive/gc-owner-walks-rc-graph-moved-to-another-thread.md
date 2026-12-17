# The owner's collection walks an `rc` graph that moved to another thread

> **Severity:** low. A crash (use-after-free in the collector), reachable only
> from unsafe code with the cycle collector on. Filed 2026-12-17, found while
> fixing the narrower race of the same family (below).
>
> **RESOLVED 2026-12-17** by the explicit hand-off (the third fix direction
> below, receiver-side): `(rc/adopt! r)` in `stdlib/rc.tur`, lowering to
> `gc_adopt_graph` (`src/runtime/gc.c`, mirrored in the emitted collector).
> The receiving thread calls it before changing what it was handed. It walks
> every block reachable from `r` and moves each one another record holds into
> the caller's record: out of the old registry and candidate buffer under the
> OLD record's lock (which a collection holds for its whole walk), then into
> the caller's under its own. The old owner never walks the graph again, and
> the caller's collections collect cycles in it. Adopting from the receiving
> side rather than detaching on the sending side keeps the graph collectable
> (detaching to the shared registry would leave its cycles to nobody) and needs
> one call instead of two.
>
> Measured: the repro below, with `gc_adopt_graph(b)` added before the loop,
> runs clean under ASan (5 of 5) and TSan (2 of 2); without it, the use-after-free
> every run. Fixture `rc-adopted-graph-changed-while-owner-collects`: under ASan
> on the emitted collector a heap-use-after-free in `gc_mark_phase` 3 runs of 3
> with the `rc/adopt!` call removed, clean 3 of 3 with it, TSan clean. Cases in
> `tests/turi/gc-per-thread.c` pin that the whole graph moves, that the new
> owner collects an adopted cycle, and that adopting an orphaned record's last
> blocks frees the record.
>
> Not automatic, and cannot be: nothing marks a `ptr<void>` as an `rc`. A
> receiver that changes a handed-over graph without adopting it is still the
> crash below. Dropping or reading one without adopting it is safe
> (`gc_release_last_foreign`).

## Summary

An `rc` block stays in the registry (and possibly the candidate buffer) of the
thread that allocated it for its whole life. A block handed to another thread
as a `ptr<void>` is therefore still walked by its owner's collection: the mark
phase walks every registered block with a strong count, and the cycle phase
walks every buffered candidate and its children. If the receiving thread
CHANGES the block while the owner collects -- stores a new child into it and
drops the old one, or builds new blocks on it -- the owner reads child pointers
the other thread is replacing and follows them into blocks the other thread
frees. The other thread's own blocks are freed under its own record's lock,
which the owner does not hold.

`rc` and every type holding one are not `Send` (PC0 of
`docs/archive/per-thread-cycle-collector-plan.md`), so only a `ptr<void>`
round-trip through unsafe code reaches this.

What IS safe since 2026-12-17: dropping such a block on the receiving thread,
or reading it there. The last strong decrement of a block on a thread that does
not own it goes through the owner's lock and detaches the block
(`gc_release_last_foreign`, `src/runtime/gc.c:528`; fixture
`rc-moved-dropped-while-owner-collects`). Before that, even a plain drop was
torn down twice whenever the owner collected.

## Repro

C against the runtime, so it runs under ASan with no compiler in the loop
(`zr2.c`; build line in the comment). The owner buffers a block `b` (a clone and
a drop), makes a zombie so its mark phase runs, hands `b` over and calls
`gc_collect` four times; the other thread swaps 64 of its own blocks through
`b`'s payload, dropping each old one, then drops `b`.

```c
/* cc -fsanitize=address -g -O1 -pthread -Isrc/runtime zr2.c \
 *    src/runtime/{gc,rc,rc_free_queue,rt_alloc}.c -o zr2 && ./zr2 20000 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "rc.h"
#include "gc.h"
#include "rc_free_queue.h"
#define TY_RC_KIND 9
static RcControlBlock *volatile slot;
static volatile int done;
static RcControlBlock *make_cell(void) {
    RcControlBlock *cb = rc_cb_alloc_kinded(sizeof(int64_t), TY_RC_KIND, free,
                                           RCK_EXISTENTIAL, RCEXP_RC);
    rc_set_value(cb, calloc(1, sizeof(int64_t)), free);
    return cb;
}
static void *mutator(void *arg) {
    (void)arg;
    for (;;) {
        RcControlBlock *b;
        while (!(b = __atomic_load_n(&slot, __ATOMIC_ACQUIRE)))
            if (__atomic_load_n(&done, __ATOMIC_ACQUIRE)) return NULL;
        __atomic_store_n(&slot, NULL, __ATOMIC_RELEASE);
        for (int k = 0; k < 64; k++) {
            RcControlBlock *c = make_cell();
            int64_t *cell = (int64_t *)b->value;
            RcControlBlock *old = (RcControlBlock *)(intptr_t)
                __atomic_exchange_n(cell, (int64_t)(intptr_t)c, __ATOMIC_RELAXED);
            if (old) { rc_strong_decrement(old); rc_free_queue_drain(); }
        }
        rc_strong_decrement(b); rc_free_queue_drain();
    }
}
int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 20000;
    gc_set_mode(GC_MANUAL); gc_enable();
    pthread_t t; pthread_create(&t, NULL, mutator, NULL);
    for (long i = 0; i < n; i++) {
        RcControlBlock *b = make_cell();
        rc_strong_increment(b); rc_strong_decrement(b);  /* buffered here */
        RcControlBlock *z = make_cell();                /* a zombie: mark runs */
        rc_weak_increment(z); rc_strong_decrement(z);
        while (__atomic_load_n(&slot, __ATOMIC_ACQUIRE)) ;
        __atomic_store_n(&slot, b, __ATOMIC_RELEASE);
        for (int k = 0; k < 4; k++) gc_collect();
    }
    while (__atomic_load_n(&slot, __ATOMIC_ACQUIRE)) ;
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
    pthread_join(t, NULL);
    printf("ok\n");
    return 0;
}
```

Observed 2026-12-17, ASan: a heap-use-after-free or a SEGV in `gc_mark_phase`
(`src/runtime/gc.c:587`, the existential-payload branch, reading a freed
child's colour) in 6 runs of 6.

## Root cause

A block's owner is fixed at allocation (its slot, `RC_RESERVED_GC_SLOT`), and
nothing marks a block as having changed threads, so the owner's walks
(`gc_mark_phase`, `src/runtime/gc.c:560`; `gc_each_child` from
`gc_cycle_collect_phase`, `gc.c:676` and `gc.c:752`) keep treating it as
theirs. The collector's lock protects the owner's registry, not the payload of
a block someone else is editing. Trial deletion also assumes counts do not move
during a collection, which a mutating thread breaks.

## Fix directions

- **Do nothing but document it** (the current state, in the gc guide's
  threads section). With the collector off nothing walks, and safe code cannot
  move an `rc`.
- **Stop walks at the record boundary.** Ignore a child that is not in the
  collecting record (`idx < n_blocks && blocks[idx] == child`). This stops the
  owner following the other thread's NEW blocks, but reading `child->gc_index`
  is itself a read of a block the other thread may have just freed, so it
  narrows the window rather than closing it. It also leaves cross-thread cycles
  uncollected, which is acceptable (the cross-`.so` case already is).
- **An explicit hand-off.** A runtime call, made by the thread that gives the
  block up, that moves a block's whole reachable graph out of the owner's
  registry and candidate buffer under its lock (into the shared overflow
  registry, which is never collected, or into the receiver's record when it
  first touches it). The unsafe hand-off routes (`thread-spawn-fn` argument,
  channels of `ptr<void>`) would call it. This is the only option that closes
  the race. It costs a walk per hand-off.
- **Stop the world for a collection** when more than one record exists, as
  `src/runtime/r7gc.c` does for the r7rs collector. Heavy, and it defeats the
  point of per-thread collectors.
