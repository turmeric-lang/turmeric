# rc counts released on two threads at once race on process-wide state

**RESOLVED 2026-12-09.** The deferred free queue is per thread, and the
collector's block registry and suspect buffer take a spinlock around each
edit, in both copies of the rc runtime (`src/runtime/rc_free_queue.c` and
`gc.c`, and the replica `emit_module.c` writes into a program that does not
link the runtime archive). Pinned by `rc-release-on-two-threads`
(leak-checked), and `owned-global-thread-local-struct-leaves` runs its two
workers at once again. See "Resolution" at the end.

**Severity (as filed): medium (a crash, intermittent, in a program that uses `rc` on
two threads).** The rc runtime's deferred free queue and the collector's
block registry are single process-wide arrays with no lock. Two threads that
release rc counts at the same time -- each on its own `rc` value, nothing
shared -- can both push to and drain the queue, and both swap-remove from
the registry, at once. Seen as a SEGV in `rc_free_queue_drain` or
`gc_unregister_block`, and as a double free, about one run in 36.

Measured again while fixing it, the race is far easier to hit than that: two
workers that each allocate an `rc`, clone it and drop both, 200,000 times,
crashed 20 runs in 20 (double free, `free(): unaligned chunk`, SEGV), on
the archive runtime and on the emitted replica alike.

## Repro

Before 2026-12-03, `tests/fixtures/owned-global-thread-local-struct-leaves`
(`--enable=owned-containers`, `tests/run-leak-check.sh`): two worker threads
each `set!` a `^thread-local` struct holding an `rc<int>` field three times,
and each thread's exit releases its last count. Built with ASan and run in a
loop, it crashes intermittently:

```
SEGV on unknown address 0x000000000010 ... T2
    #0 rc_free_queue_drain
    #1 __tur_tl_block_free
    #2 __nptl_deallocate_tsd
```

The fixture now runs its workers one after the other. The race needs no
flag: any two threads that drop their own rc values concurrently reach the
same code (`rc_strong_decrement` -> `rc_free_queue_push` /
`rc_free_queue_drain` -> `rc_cb_free` -> `gc_unregister_block`).

## Root cause

- `src/runtime/rc_free_queue.c:19` -- `static RcFreeQueue rc_free_queue`,
  commented "v1 is single-threaded"; `push`, `drain` and `compact` read and
  write `items`, `count`, `head` and `draining` unsynchronized.
- `src/runtime/gc.c:339` / `:381` -- `gc_all_blocks` and
  `gc_unregister_block`'s swap-remove, the same.

## Fix directions

- Make the queue (and the drain flag) thread-local: each thread frees what
  it released. The registry still needs a lock or per-thread shards, since
  the collector walks it whole.
- Or a mutex around push/drain and register/unregister, which every rc
  release pays for -- measure it first.
- Either way the thread-exit release (`__tur_tl_block_free`, owned-
  containers P7) needs nothing of its own: it calls the same functions.

## Resolution

Fix direction 1, with the lock measured first.

- **A lock around the shared queue** (the first attempt) fixed the crash and
  cost ~25 ns per rc allocate/free pair on ONE thread: a 3M-pair loop went
  0.145 s -> 0.22 s, five uncontended lock pairs per iteration. Not kept.
- **The queue is per thread.** `rc_free_queue` is `TUR_THREAD_LOCAL`, so a
  thread frees what it released and the queue needs no lock. Its storage is
  a 128-slot inline TLS array; a cascade that queues more spills to a libc
  buffer, handed back when the drain that emptied it ends, so an exiting
  thread holds no buffer. A thread that exits with blocks still pending
  (released through a site that queues without draining, such as the
  collections' value-release shim) drains them in a `pthread_key`
  destructor armed on its first push -- with one shared queue some other
  thread used to. The drain-on-full threshold is still
  `RC_FREE_QUEUE_CAPACITY`, so no block is freed earlier than before; the
  replica's fixed 65,536-slot array, which aborted when full mid-drain,
  grows like the runtime copy instead.
- **The registry and suspect buffer take a spinlock** (`gc_reg_lock`,
  `rc_rt_reg_lock_v` in the replica) around the swap-remove, the insert and
  the suspect push/remove, never across `gc_collect`, drop glue or the
  allocation checkpoint. The collector walks the whole registry, so it
  cannot be per thread. Cost: the same 3M-pair loop runs 0.165 s, ~7 ns per
  pair.

Not covered, on purpose: a collection itself (`gc_collect`, only under a
`gc_set_mode` other than the default `GC_DISABLED`) still walks the registry
unlocked and is single-threaded by design; and the counts are not atomic, so
an `rc` value shared between threads is still the `arc` type's job.
