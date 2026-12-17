# The `Send` check looks one level deep: an `rc` crosses threads inside a struct or as a global

**Severity: medium (silent wrong reference counts and heap corruption, no
diagnostic).** `rc<T>` is not `Send`, and a closure that captures one is
refused at a thread boundary with TUR-E0010. The same `rc` held in a struct
field, or in a global the thread's function reads, is accepted. Its count is
a plain integer, so two threads cloning and dropping it race.

Found 2026-12-17 on `main` fa5b2319 (v0.73.1) while measuring for
[per-thread-cycle-collector-plan](../upcoming/per-thread-cycle-collector-plan.md),
whose PC0 phase is this fix.

## Repro

### A struct with an `rc` field

```turmeric no-check
(defstruct Box [r : rc<int>])
(defn main [] : int
  (let [b   (make-struct Box (rc/of 7))
        fut (async (fn [] (rc/strong-count (.r b))))]
    (println (await fut)))
  0)
```

`tur check` exits 0. With `b` replaced by a bare `(rc/of 7)` captured
directly, it is the intended error:

```
error [TUR-E0010]: type `rc<int>` cannot be sent across thread boundaries
(not `Send`); captured variable `r` in async block
```

The `(thread-spawn (fn [] ...))` form behaves the same way: the bare `rc` is
refused, the struct is accepted.

### A global

```turmeric no-check
(load "stdlib/thread.tur")
(def g (rc/of 7))
(defn churn [n : int] : int
  (let [^mut i 0]
    (while (< i n)
      (let [c (rc/clone g)]
        (rc/strong-count c))
      (set! i (+ i 1)))
    i))
(defn worker [arg : ptr<void>] : ptr<void>
  (churn 2000000)
  arg)
(defn null-arg [] : ptr<void>
  ```c
  return NULL;
  ```)
(defn main [] : int
  (unsafe
    (let [t (thread-spawn-fn worker (null-arg))]
      (churn 2000000)
      (thread-join t)))
  (println (rc/strong-count g))
  0)
```

Compiles with no diagnostic. The answer is 1. Six runs printed `6`, `5`,
`12`, `12`, and twice aborted in glibc with
`tcache_thread_shutdown(): unaligned tcache chunk detected` (exit 134): a
lost decrement leaves the count high, a lost increment frees the block while
it is in use.

## Root cause

- `src/compiler/types.h:1196` -- `type_is_send` switches on the type's
  top-level kind. `TY_RC`, `TY_WEAK`, `TY_REF`, the continuation kinds and
  the borrow kinds return false; everything else, `TY_STRUCT` included,
  returns true. The comment above it says struct field propagation is
  "handled at call sites (T19-C)", and no call site does it.
- `src/compiler/elab_concurrent.c:37`, `:152`, `:309` -- the three callers
  walk a closure's capture set (and, for TUR-E0022, the bindings live across
  an `await`). A global is not a capture, so it is never checked, and
  `thread-spawn-fn` takes a C function pointer with no captures at all.

## Not probed

A fiber on `stdlib/scheduler_mt.tur` that holds an `rc` local across a
`fiber-yield` and is then stolen by another worker thread. TUR-E0022 is
written for `await`; whether a raw yield on the work-stealing scheduler is
covered was not tested.

## Fix directions

1. Make `type_is_send` structural: a struct, a sum or a type application is
   `Send` only if every field, payload and argument is. Cache the answer per
   type and treat a type under construction as `Send` so a recursive type
   terminates.
2. At a thread boundary, check the non-`^thread-local` globals of a
   non-`Send` type that the spawned function reads, transitively through its
   callees, or refuse such a global outright unless it is `^thread-local`.
3. Run the suite and the spices with the stricter check before choosing
   between an error and a one-release warning: some code may be moving an
   `rc` between threads on purpose.
