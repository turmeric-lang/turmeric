# Per-thread cycle collector

> **Status (2026-12-17):** Done (PC0-PC3); PC4 looked into and not built
> (section 3, "PC4 findings"). The "before" numbers were measured against `main`
> fa5b2319 (v0.73.1) on a 4-core Linux x86-64 box, Debug `tur`, programs built
> by `tur build` with no sanitizer; the "after" numbers are in "Results" at the
> end of section 1, same box and build.
>
> **Why it is worth doing before the collector matters to anyone:** the
> registry this plan splits is taken on EVERY `rc` allocate and free, with the
> collector off. Four threads that each churn their own `rc` values run
> **about 120 times slower** than one thread does (section 1). That is the
> default configuration, not an opt-in one.
>
> **Progress:** PC0 done 2026-12-17 (structural `Send`, TUR-W0723 for
> globals); PC1, PC2 and PC3 done 2026-12-17 (per-thread `GcThread` records in
> `src/runtime/gc.c` and in the replica `src/compiler/emit_module.c` writes);
> PC4 looked into and not built (its section has the numbers): one thread
> costs what it did before PC1, and four threads cost what one does.
>
> **Prerequisites:** none.
>
> **Reports that bear on this plan:**
> - [rc-release-on-two-threads-races](../archive/rc-release-on-two-threads-races.md)
>   (resolved 2026-12-09): added the spinlock this plan replaces, and left a
>   collection "single-threaded by design".
> - [send-check-ignores-rc-inside-a-struct-or-global](../archive/send-check-ignores-rc-inside-a-struct-or-global.md)
>   (resolved 2026-12-17, as PC0): an `rc` reached a second thread through a
>   struct field or a global.
> - `docs/archive/history/two-collectors-dlopen-boundary.md`: a process can
>   already hold two collectors with separate registries. This plan makes that
>   the normal case, one per thread.

---

## The question

"The cycle collector is single-threaded. Is it feasible to make it
multithreaded?" Yes. The word covers three different things, and only the
first is worth building now:

| Meaning | Verdict |
| --- | --- |
| **Thread-safe**: a collection is safe while other threads use `rc` | This plan. One collector per thread. |
| **Parallel**: several threads collect one heap together | Not worth it (section 6). |
| **A collector for `Arc`**: cycles in graphs that are really shared | A separate, much larger project (section 7). |

The plan rests on one fact: `rc<T>` is not `Send`, so an `rc` graph belongs to
one thread and no cycle spans two threads. A collector per thread is then
complete, needs no stop-the-world, and never looks at another thread's
blocks. `src/runtime/gc.h` has said "per-thread in future" since the suspect
buffer was written.

---

## 1. What is true today (measured 2026-12-17)

The probes are in the appendix.

### 1.1 A collection with two threads crashes every time

`(gc-auto!)` in `main`, then two threads that each build and abandon their
own two-node `rc` cycles, 200,000 times. Nothing is shared between them.

| Program | Result |
| --- | --- |
| One thread, 400,000 cycles | exit 0 in 0.06 s; prints `128` live blocks |
| Two threads, 200,000 cycles each | **20 crashes in 20 runs**: SIGSEGV 16 times, glibc heap aborts 4 times (`double free or corruption`, `unaligned fastbin chunk`) |

`gc_collect` walks `gc_all_blocks` and `gc_suspect_roots` with no lock while
the other thread swap-removes from them, and both threads run a collection at
once: `gc_in_collection` is a plain `static bool` (`src/runtime/gc.c:898`).
The comment at `gc.c:36` says as much.

### 1.2 The registry lock serializes every `rc` operation, collector off

N threads, each allocating an `rc`, cloning it and dropping both, 3,000,000
times. Collector off, which is the default.

| Threads | Wall time (3 runs) | Per allocate/clone/drop pass |
| --- | --- | --- |
| 1 | 0.109 - 0.111 s | 37 ns |
| 2 | 3.07 - 3.83 s | about 570 ns |
| 4 | 13.0 - 13.3 s | about 1,100 ns |

Twenty stack samples of the four workers, taken with gdb, were all in
`gc_reg_lock`, `gc_register_block` or `gc_unregister_block`. The lock is a
bare spin (`gc.c:42`, no pause and no yield), and the lock byte, the count
and the tail of the array share cache lines that every thread writes.

The archived report measured the lock at 7 ns per pass on ONE thread and
kept it for that reason. It did not time two threads.

### 1.3 `rc` is confined to a thread only one level deep

| Shape | `tur check` |
| --- | --- |
| A bare `rc<int>` captured by a `thread-spawn` or `async` closure | TUR-E0010, as intended |
| A struct with an `rc<int>` field captured the same way | accepted |
| A global `rc<int>` cloned inside a spawned thread's function | accepted |

A global `rc<int>` cloned and dropped 2,000,000 times from two threads ends
with a strong count of 5, 6 or 12 instead of 1, and aborts in glibc in 2 runs
of 6. `type_is_send` (`src/compiler/types.h:1196`) switches on the top-level
kind only, and its comment defers "struct field propagation" to a later phase
that did not happen. Only closure captures are checked, so a global is never
looked at. Details are in the report.

A fourth route was not probed: a fiber on `stdlib/scheduler_mt.tur` that
holds an `rc` local across a `fiber-yield` and is stolen by another worker.
TUR-E0022 covers `await`. Whether it covers a raw yield is PC0's first task.

### Results (after PC1 and PC2, measured 2026-12-17)

Same box, same Debug `tur`, same probes (appendix).

| Probe | Before | After |
| --- | --- | --- |
| A, two threads under `gc-auto!`, archive collector | 20 crashes in 20 runs | exit 0 in 100 runs of 100; TSan clean |
| A, two threads, emitted replica (`TUR_RCGC_FROM_ARCHIVE=0`) | crashes | exit 0 in 30 runs of 30; TSan clean in 5 runs |
| G, 1 thread | 0.109 - 0.111 s | 0.110 s |
| G, 2 threads | 3.07 - 3.83 s | 0.11 - 0.13 s |
| G, 4 threads | 13.0 - 13.3 s (14.3 s on the day of PC1) | 0.112 - 0.119 s |
| G, 4 threads, emitted replica | 18.3 s | 0.145 s |

All three PC1 targets are met: 100 of 100, four threads within 1.5 times one
thread (1.06 times), one thread no slower than before.

---

## 2. Design

### 2.1 One collector per thread, addressed by a slot

All collector state moves into one heap-allocated record per thread:

```c
typedef struct GcThread {
    volatile bool     lock;            /* guards the two vectors below */
    RcControlBlock  **blocks;          /* was gc_all_blocks */
    uint32_t          n_blocks, cap_blocks;
    RcControlBlock  **suspects;        /* was gc_suspect_roots */
    uint32_t          n_suspects, cap_suspects;
    /* touched only by the owning thread, never locked: */
    RcControlBlock  **grey, **pending, **cand;
    uint32_t          allocs_since_collect;
    bool              in_collection;
    bool              orphan;          /* its thread has exited */
    uint64_t          collections, freed, candidate_high_water;
} GcThread;
```

A thread reaches its own record through one `TUR_THREAD_LOCAL` pointer,
created on its first `rc` allocation. A block reaches its owner's record
through a **16-bit slot number** stored in `reserved[4..5]` of
`RcControlBlock`. Bytes 0 and 1 are the layout tags and byte 2 is
`RC_RESERVED_VALUE_IS_CARRIER` (`src/runtime/rc.h:165`); bytes 3 to 5 are
unused today. The block does not grow and no existing field moves, so the
layout asserts in `rc.c` and in the emitted preamble stay as they are, plus
one new assert for the slot.

Slots index a process-wide table of `GcThread *`. Slot 0 is a shared
registry: a thread that cannot get a slot (table full) uses it. Slot 0
behaves exactly as today's single registry does, so running out of slots
costs speed, not correctness.

> **As built:** slot 0 is "not registered" (`GC_SLOT_NONE`), so a zeroed
> control block, which every block not made by `rc_alloc` is, never names a
> record. The shared overflow registry is slot 1 (`GC_SLOT_SHARED`), and is
> never collected: a collection would walk blocks other threads are using.
> Per-thread records start at slot 2. The slot is `RC_RESERVED_GC_SLOT` in
> `src/runtime/rc.h`.

### 2.2 The lock moves from the process to the owner

Every edit that takes `gc_reg_lock` today takes the OWNING record's lock
instead: the insert, the swap-remove, the suspect push and remove. For a
block used only by its own thread that lock is never contended, and no two
threads write the same cache line. That is the whole fix for section 1.2.

A collection holds its own record's lock across the phases that walk the
vectors (mark, scan, collect-white) and releases it before any drop glue
runs. Drop glue is arbitrary code and may free a block another thread owns,
which takes that thread's lock. No path holds two record locks at once, so
there is no lock order to get wrong.

### 2.3 A block freed by a thread that does not own it

This has to stay safe, and it has to stay safe with the collector OFF,
because registration is unconditional. Today an `rc` handed to another
thread through a `ptr<void>` argument and dropped there works, as long as the
two threads do not touch the count at once. A design that made that a
corrupted registry would be a regression in the default configuration.

With the lock on the owner, nothing special is needed: `gc_unregister_block`
reads the block's slot, locks that record and swap-removes. The freeing
thread then frees the control block as it does now. The cost is one
contended-in-theory lock on a path that should be rare.

What stays unsafe is two threads changing one block's COUNT at once. The
counts are plain integers by design; that is the `Send` rule's job (PC0), not
the collector's.

### 2.4 A thread that exits with live blocks

A block can outlive its thread: stored in a global, leaked, or moved out
through one of the routes in 1.3. Its record cannot be freed while a block
still names its slot. So at thread exit (a `pthread_key` destructor, the same
mechanism `src/runtime/rc_free_queue.c:60` uses, and ordered after it):

- If the record holds no blocks, free it and recycle the slot.
- Otherwise mark it `orphan` and leave it in the table. Later frees lock it
  and swap-remove as usual. When the last block goes, whoever removed it
  frees the record and recycles the slot.

Cycles inside an orphaned record are not collected by anyone. That is a
leak, never a crash, and the same class as the cross-`.so` cycle
`docs/guides/gc-guide.md` already documents. Adopting an orphan at
`thread-join` is open decision D3.

Note that a program's `main` can itself run on a deep-stack thread
(`tur_deep_run`, `src/compiler/emit_module.c:15504`), so the exit path runs
for the main body too. That path ends the process, so it must not free
anything another thread might still be reading.

### 2.5 What stays process-wide

- `gc_mode` and `gc_enabled`. `(gc-auto!)` in `main` turns collection on for
  every thread, and each thread then counts its own allocations and
  candidates at its own allocation checkpoint. They become atomics read with
  a relaxed load; they change a handful of times per run.
- The four `(gc-stats ...)` numbers. `gc-collections` and `gc-objects-freed`
  sum the per-thread counters over the table, `gc-live-blocks` sums
  `n_blocks`, and the candidate high-water mark is the maximum. The reads are
  racy by a few counts while other threads run, which is what a statistic is.

### 2.6 What changes for a program

- `(gc!)` collects the CALLING thread's cycles. A cycle built on a worker is
  collected when that worker collects: under `gc-auto!` at its own
  checkpoints, otherwise when it calls `(gc!)` itself.
- A single-threaded program sees no change in behaviour. Its one record is
  the old registry.
- `gc_all_blocks_count` and `gc_suspect_count` are read by name from emitted
  module code and from fixtures' inline C ("measured across all 1859
  fixtures", `emit_module.c` near line 13737). They become macros over the
  calling thread's record so that text keeps compiling. PC2 lists every
  reader before choosing between that and an accessor.

---

## 3. Phases

Each phase ships on its own. PC1 is the one that pays for the plan.

### PC0 -- `rc` really stays on one thread

> **Done 2026-12-17.** Steps 1-4 as below, with these outcomes: the fiber
> route turned out to be the global route (`fiber-new` takes a captureless
> `c-fn`, so a fiber reaches a shared `rc` only through a global); step 3
> became a rule on the global itself, TUR-W0723, because `thread-pool-submit`
> and `thread-spawn-fn` take the task as a `ptr<void>` and the functions a
> thread can run are not knowable; step 4 counted zero hits across the suite
> and the spices, so E0010 / E0022 stay errors and the global rule is a
> warning (its "can start a thread" test is a heuristic). Details in the
> archived report.

The `Send` check, as its own report describes. In short:

1. Probe the fiber route (1.3, last paragraph) and add it to the report if
   it is open.
2. Make `type_is_send` recurse through struct fields, sum payloads and type
   arguments, so a struct holding an `rc`, `weak`, `ref` or continuation is
   not `Send`.
3. Check a spawned function's reads of non-`^thread-local` globals of a
   non-`Send` type.
4. Count what breaks before choosing error or warning: run the suite and the
   spices with the stricter check and read the list. If real code depends on
   moving an `rc` between threads, it gets a warning for one release first.

PC0 does not block PC1. Section 2.3 keeps a moved block safe either way; PC0
closes the count race, which exists today with or without this plan.

### PC1 -- per-thread records in the runtime archive

> **Done 2026-12-17.** As 2.1-2.5 describe, with the slot encoding noted in
> 2.1. The registry's spin lock is now test-and-test-and-set with a CPU pause.
> `gc_all_blocks_count` and `gc_suspect_count` became the functions
> `gc_thread_live_blocks()` and `gc_thread_suspect_count()` (the calling
> thread's record) rather than macros: only four fixtures and one test script
> read them, and a function is visible to `extern` declarations in inline C.
> `(gc!)` creates the calling thread's record if it has none, so it always
> counts a collection. Measurements are under "Results" in section 1.

`src/runtime/gc.c`, `gc.h`, `rc.c`, `rc.h`.

1. Add `GcThread`, the slot table and the slot bytes in the control block.
2. Route every function in `gc.c` through `gc_self()` or the block's owner,
   as 2.1 and 2.2 describe. The traversal code does not change.
3. Thread exit, as 2.4.
4. `gc_mode` and `gc_enabled` atomic; the stat accessors sum.
5. Fixtures (section 5), and the two measurements of section 1 again.

Done when: the 1.1 program exits 0 in 100 runs out of 100, and is clean under TSan; the 1.2
program scales (target: 4 threads no slower than 1.5 times one thread's wall
time, since the threads now share nothing); one thread is no slower than
today's 37 ns per pass.

### PC2 -- the emitted replica and the JIT split

> **Done 2026-12-17.** The replica follows `gc.c` function for function. It
> keeps `gc_mode` and `gc_enabled` plain (c2mir has no atomic enum) and reads
> its counters and the lazy trace flag through the `TUR_ATOMIC_*` macros.
> 162 `expected.c` snapshots were regenerated; the diff is the collector
> block only.

A program that does not link `libturt_runtime.a` runs the copy of the
collector that `emit_module.c` writes into it (around lines 20160-21000). It
gets the same change, statement for statement. `rc-release-on-two-threads`
was fixed in both copies in one PR for the same reason.

- The new thread-local goes through `emit_rt_tls`, which also registers it
  as a root for the r7rs collector (`r7gc_note_tls_root`). The records
  themselves are allocated through `tur_rt_malloc`, so that collector can see
  them.
- `tur jit` has no thread-locals of its own (c2mir), so the new one needs a
  row in the TLS table of `tools/gen-runtime-split.py` and an accessor in
  `src/runtime/tur_tls.c`. Then regenerate `src/runtime/generated/`.

  > **As built:** no row was needed. The JIT's runtime split forces the
  > archive posture, so a JIT program runs the collector in
  > `libturt_runtime.a`, which the host links, and its thread-local is the
  > host's. `src/runtime/generated/` was regenerated for the replica's text
  > all the same.
- `--shared` builds keep one set of collector state per library
  (`emit_rcgc_global`, DEDUP-5). The slot table is per library too, so a
  host and a `.so` each have their own records per thread. Nothing new: it
  is the two-collector case, with the same identity check doing the work.
- Regenerate the `expected.c` snapshots in the same PR. Every fixture that
  emits the replica moves, so this is a large regen: pick a day when no other
  preamble change is landing.

Done when: `bash tests/run.sh`, `tests/run-jit.sh` and the Windows legs are
where they were before the change.

### PC3 -- docs

> **Done 2026-12-17.** gc-guide gained "Threads: one collector per thread"
> and a known-gaps line for orphaned records; threading-guide gained "`rc<T>`
> in a threaded program"; the `stdlib/forms/gc.tur` docstrings say which
> thread they mean, and `stdlib/docstrings.tur` was regenerated.

- `docs/guides/gc-guide.md`: the collector section, the limits list, and a
  short "threads" section saying what 2.6 says.
- `docs/guides/threading-guide.md`: `rc` in a threaded program, and what
  `(gc!)` means on a worker.
- `stdlib/forms/gc.tur`: `gc!`, `gc-auto!` and the four counters say "this
  thread" or "all threads" as 2.5 and 2.6 have it. Regenerate the API docs.
- Archive this plan.

### PC4 (optional) -- no lock on the owner's own path

> **Looked into 2026-12-17; not built.** The measurement and the design
> problems it turned up are in "PC4 findings" below. The lock is worth about
> 6.5 ns of a 47 ns allocate/free pass. Removing it safely means moving a
> foreign-freed block's drop glue onto its owner thread, or using a
> platform-specific asymmetric fence. Neither is worth 13% of the cheapest
> `rc` operation there is.

After PC1 the owner still pays an uncontended lock, the 7 ns of the archived
report. It can go: the owner edits its vectors with no lock, and a foreign
free pushes the block onto a lock-free list the owner drains at its next
registry operation, the way allocators handle a cross-thread free. This is
the only genuinely concurrent code in the plan, so it is last, optional, and
gated on a measurement that says 7 ns in 37 is worth it.

#### PC4 findings (2026-12-17)

**What the lock costs.** Three builds of `src/runtime/gc.c` were linked into
the same programs: as shipped; with `gc_spin_lock`/`gc_spin_unlock` emptied
(the upper bound of what PC4 can save, and correct only with one thread); and
with registration skipped entirely (the whole registry's cost, for scale).
They ran pinned to one core, alternated, on a 4-core Linux x86-64 VM:

| Program | As shipped | No lock | No registry |
| --- | --- | --- | --- |
| C loop calling the runtime: `rc_cb_alloc`, increment, two decrements (ns per pass, min / median of 12 best-of-9) | 46.6 / 48.4 | 39.8 / 42.0 | 34.5 / 36.1 |
| Probe G, one thread, 3,000,000 passes (ms, min / median of 40) | 133 / 148 | 122 / 141 | 113 / 132 |

So the two uncontended lock round-trips per pass (register and unregister,
one locked exchange each) cost about 6.5 ns, or 13% of the bare loop. In
probe G, which also runs the loop body, they cost 5-8%. The other half of the
registry (`gc_self`, the checkpoint, the vector push and swap-remove) costs
about as much again.

**Why the plan's sketch is not enough.** "A foreign free pushes the block onto
a list the owner drains" assumes the foreign thread can still drop the value
and only defers the registry edit. It cannot. The owner's collection walks its
blocks and calls `walk_fn(cb->value)`, and today it holds the record lock for
the whole walk. That lock is what keeps a foreign `rc_cb_free` from dropping
the value under it (`gc_unregister_block` runs before `rc_release_value`).
Take the owner's lock away and the foreign thread has nothing to wait on. A
correct version therefore needs all of these:

- The foreign thread hands over the whole block. The owner drops the value
  and frees it when it drains its list: at its next `rc` allocation or
  collection, or at thread exit. That changes behaviour in the one case PC1
  made safe. A moved `rc`'s drop glue would run on another thread, late, and
  never if the owner blocks for good (a producer parked in `thread-join`
  holds every value its consumers dropped).
- The list needs a link. `value` cannot be it, because the owner may be
  walking the block, so that means one `malloc` per foreign free, which is
  cheap only because such frees are rare.
- Thread exit closes the list with a sentinel (exchange), so a free that
  races the exit falls back to the locked orphan path rather than pushing
  onto a list nobody drains.
- `suspects` keeps its lock. A foreign decrement buffers a candidate there
  while the collector is on, and the owner's unregister removes buffered
  blocks. The owner's free can skip the lock only when `gc_buffered` is
  clear.
- All of it twice, in the emitted replica too, where c2mir has no pointer
  CAS of its own (`TUR_ATOMIC_*` would need one).

The alternative that keeps drop glue where it is: the owner takes no lock but
publishes an "in the registry" flag, and a foreign thread forces a fence on
the owner before reading it (`membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)` on
Linux, `FlushProcessWriteBuffers` on Windows). macOS and wasm have no
supported equivalent, so it cannot be the only path.

**A narrower race that existed when this was written, and a wider one.**
The zombie transition in `rc_strong_decrement` (strong count to 0 while a
`weak` is live) called `rc_release_value` without taking any record lock. Looked
into the same day, the race turned out wider than that: it needs no `weak`. A
block the owner has buffered as a candidate, handed to another thread and
dropped there, was torn down by both threads whenever the owner collected at
that moment. The owner's zombie sweep found it at strong count 0 and freed it
while the dropping thread was still in `rc_strong_decrement` or `rc_cb_free`
(ASan: use-after-free or double free on every run; glibc: `double free or
corruption` 5 runs of 5 in the fixture below).

Fixed 2026-12-17 in both copies: the last strong decrement on a thread that
does not own the block takes the owner's lock, and at zero removes the block
from the owner's registry and candidate buffer in the same critical section
(`gc_release_last_foreign`). The owner's own last decrement pays one
thread-local compare (C loop: 48.4 ns per pass before and after, median).
Fixture `rc-moved-dropped-while-owner-collects`.

The rest was the old owner's collection walking a moved block that the
receiving thread is changing: it read children the other thread replaced and
freed. No per-operation check can close that, because nothing tells the
collector a block changed threads, so the hand-off became explicit: the
receiving thread calls `(rc/adopt! r)`, which moves the whole reachable graph
into its own record under the old owner's lock (resolved the same day,
[gc-owner-walks-rc-graph-moved-to-another-thread](gc-owner-walks-rc-graph-moved-to-another-thread.md)).

**If the registry ever needs to be cheaper.** The lock is half of the
registry's cost. Not registering at all while the collector has never been
on (D2, with its `gc-live-blocks` caveat) would take back twice as much, with
no concurrent code at all. Revisit D2 before PC4.

---

## 4. Open decisions

- **D1 -- error or warning for PC0.** Decided by the count in PC0 step 4.
- **D2 -- register blocks only while the collector is on.** Would take the
  registry off the default path entirely. Not proposed: a block allocated
  before `(gc-enable!)` would be invisible, `gc-live-blocks` would read 0
  with the collector off, and several fixtures read it that way. Worth
  revisiting only if PC1's one-thread number disappoints.
- **D3 -- adopt an orphaned record at `thread-join`.** Makes blocks a thread
  left behind collectable by the thread that joined it. Needs the joiner to
  be the only thread still using them, which nothing proves. Left out until
  a program wants it.
- **D4 -- slot table size.** 16 bits allow 65,535 records. A fixed table of
  4,096 pointers (32 KiB) with slot 0 as the overflow is the proposal.
  **Decided:** 4,096 entries, with the overflow at slot 1 (2.1). Slots of
  exited threads are recycled; 5,000 short-lived threads in a row reuse them
  (`tests/turi/gc-per-thread.c`).

---

## 5. Test plan

New fixtures, all compiled, all with `requires.leak-check` unless noted:

| Fixture | Pins |
| --- | --- |
| `gc-collects-on-two-threads` | the 1.1 program: both threads collect their own cycles, `gc-live-blocks` ends near 0 |
| `gc-thread-exit-frees-registry` | a worker that collected everything leaves no record behind |
| `gc-thread-exit-orphans-live-blocks` | a block that outlives its thread is freed later by another thread with no crash |
| `rc-moved-to-thread-freed-there` | collector off, an `rc` handed over as `ptr<void>` and dropped on the other thread (2.3) |
| `gc-manual-collects-calling-thread-only` | `(gc!)` on `main` leaves a worker's cycle alone (2.6) |
| `gc-stats-sum-over-threads` | the counters after two workers each collect |
| `errors/thread-send-struct-with-rc`, `errors/thread-global-rc` | PC0 |

> **As built:** `gc-collects-on-two-threads` (and its `-tsan` twin),
> `rc-moved-to-thread-freed-there` and `gc-manual-collects-calling-thread-only`
> are fixtures. The other three pin state a Turmeric program cannot see -- a
> record's lifetime, a slot's reuse -- so they are cases of the C test
> `tests/turi/gc-per-thread.c` (ctest `tur_gc_per_thread`): an exited
> worker's record is freed, an orphaned record is freed by the thread that
> drops its last block, and the stat counters sum over threads.

The two-thread fixtures also carry `requires.tsan` twins, run by the TSan
job (`TUR_TSAN=1`). `rc-release-on-two-threads` and every `gc-*` fixture stay
green unchanged: a single-threaded program has one record and behaves as
before.

The 1.2 timing is recorded in this plan before and after PC1 rather than
pinned as a fixture, since a wall-clock ratio is not a stable assertion on a
shared CI runner.

---

## 6. Not planned: parallel collection

Several threads marking one heap together. Two reasons it is not worth
building:

- A collection is already cheap. One thread built and collected 400,000
  two-node cycles in 0.06 s (1.1). Since the mark phase became skippable
  (`gc.c`, PT2) a collection costs about what the garbage costs, not what the
  live heap costs.
- After PC1 each thread collects its own blocks while the others keep
  running. That is the parallelism a shared-nothing heap can use.

## 7. Not planned: a cycle collector for `Arc`

`Arc` graphs are shared between threads for real, so a collector for them is
a concurrent collector. It would need:

- Registry, colour, trial count and walker fields on `ArcControlBlock`
  (`src/runtime/arc.h:43` has none), and walkers that can see through a
  `Mutex` or an atomic cell, since an `Arc` is read-only and a cycle can only
  be closed through one.
- Either Bacon and Rajan's concurrent algorithm (epochs, and a second
  validation pass because counts move during the trace) or a stop-the-world
  pass. `src/runtime/r7gc.c` already stops and restarts every thread with
  signals for the dialect collector, and could be borrowed.

That is weeks of work with real risk, for a type whose guide already tells
you to break cycles with `arc-downgrade`. It gets its own plan if a program
ever needs it.

---

## Appendix: the probes

Run from a scratch directory with `TUR_NO_GLOBAL_SPICES=1`.

### A -- the collector with two threads (1.1)

```turmeric no-check
(load "stdlib/thread.tur")
(defstruct ^move S [next : rc<S>])
(defn null-rc-s [] : ptr<void>
  ```c
  return NULL;
  ```)
(defn build-cycle [] : int
  (let [s1 (rc/of (make-struct S (null-rc-s)))
        s2 (rc/of (make-struct S (rc/clone s1)))]
    (set! (.next s1) (rc/clone s2))
    0))
(defn churn [n : int] : int
  (let [^mut i 0]
    (while (< i n)
      (build-cycle)
      (set! i (+ i 1)))
    i))
(defn worker [arg : ptr<void>] : ptr<void>
  (churn 200000)
  arg)
(defn main [] : int
  (gc-auto!)
  (unsafe
    (let [ta (thread-spawn-fn worker (null-rc-s))
          tb (thread-spawn-fn worker (null-rc-s))]
      (thread-join ta)
      (thread-join tb)))
  (println (gc-live-blocks))
  0)
```

The one-thread control drops the threads and calls `(churn 400000)` from
`main`.

### G -- the registry lock under contention (1.2)

```turmeric no-check
(load "stdlib/thread.tur")
(defn null-arg [] : ptr<void>
  ```c
  return NULL;
  ```)
(defn churn [k : int] : int
  (let [^mut i   0
        ^mut acc 0]
    (while (< i 3000000)
      (let [r (rc/of (+ k i))
            s (rc/clone r)]
        (set! acc (+ acc (rc/strong-count s))))
      (set! i (+ i 1)))
    acc))
(defn worker [arg : ptr<void>] : ptr<void>
  (churn 5)
  arg)
(defn main [] : int
  (unsafe
    (let [ta (thread-spawn-fn worker (null-arg))
          tb (thread-spawn-fn worker (null-arg))]
      (thread-join ta)
      (thread-join tb)))
  0)
```

Spawn one, two or four workers. It is `rc-release-on-two-threads` with a
longer loop and no shared slots.

The `Send` probes (1.3) are in the report.
