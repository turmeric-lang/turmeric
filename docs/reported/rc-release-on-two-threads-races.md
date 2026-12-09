# rc counts released on two threads at once race on process-wide state

**Severity: medium (a crash, intermittent, in a program that uses `rc` on
two threads).** The rc runtime's deferred free queue and the collector's
block registry are single process-wide arrays with no lock. Two threads that
release rc counts at the same time -- each on its own `rc` value, nothing
shared -- can both push to and drain the queue, and both swap-remove from
the registry, at once. Seen as a SEGV in `rc_free_queue_drain` or
`gc_unregister_block`, and as a double free, about one run in 36.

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
