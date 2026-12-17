# The `Send` check looks one level deep: an `rc` crosses threads inside a struct or as a global

**RESOLVED 2026-12-17.** `type_is_send` is structural, so a struct, sum or
type application that holds an `rc` is refused at a thread boundary
(TUR-E0010) and across an await (TUR-E0022), and the diagnostic names the
field. A global that is not Send and not `^thread-local`, in a program that
can start a thread, is TUR-W0723. Pinned by `errors/thread-send-struct-with-rc`,
`errors/async-send-nested-struct-with-rc`, `errors/await-live-struct-with-rc`,
`global-not-send-warns-when-threaded` and `global-not-send-quiet-single-threaded`.
See "Resolution" at the end.

**Severity (as filed): medium (silent wrong reference counts and heap corruption, no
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

## The fiber route (probed while fixing)

`fiber-new` takes a `(c-fn [] nil)`, so a fiber's entry captures nothing and
takes no argument: the only `rc` it can share with another thread is one it
reaches through a global. A captureless entry that clones a global `rc`,
yields with `scheduler-mt-yield` and is run by `scheduler-mt-spawn` on a
two-worker scheduler compiled clean, with no `unsafe` anywhere. An `rc` the
fiber creates itself moves with it and is touched by one thread at a time,
which is sound. So the fiber route is the global route, and closing that
closes it.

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

## Resolution

Fix directions 1 and 3 as written; direction 2 in its "refuse the global"
form, as a warning.

- **`type_is_send` is structural** (`src/compiler/types.c`, end of file). A
  struct or ADT is Send iff every field of every constructor is; `(F A)` iff
  F and A are; a union, intersection or row iff its members are. A field is
  read from `full_type` when recorded, else its kind, plus the two side slots
  the drop path keeps for a field erased to the int64 carrier
  (`drop_inner_def`, `erased_adt`): such a field has `full_type` NULL and kind
  `TY_INT`, and reading only those would miss an rc inside it. A recursive
  type is assumed Send on re-entry; an opaque newtype is Send, since its
  author declared what the handle holds (`Arc` is one). A `fn` stays Send:
  a closure's captures are not in its type.
- **The diagnostics name the field.** `type_send_blocker` returns the
  innermost field that holds the rc, so E0010 and E0022 read
  "captured variable `o` (field `r` of `Box` is `rc<int>`)".
- **Globals: TUR-W0723** (`elab_lint_non_send_globals`, `elab_concurrent.c`,
  run once per unit beside `wf_lint_image_globals`). Following the callees of
  every thread entry was not an option: `thread-pool-submit` and
  `thread-spawn-fn` take the task as a `ptr<void>` and `fiber-new` as a
  `c-fn`, so the set of functions a thread can run is not knowable. The rule
  is on the global, as Rust's `static: Sync` is, but only in a program that
  can start a thread: one that loads a thread module (owned-containers P6's
  list -- thread, threadpool, future, taskgroup, session, httpd -- plus
  scheduler_mt) or elaborates an `async` or `thread-spawn`. A single-threaded
  program's global `rc` stays silent.
- **Measured before choosing severity** (direction 3). With both checks on:
  `bash tests/run.sh` 5129 passed, 0 failed; `tur check` over every fixture
  source (4044 files) and every turmeric-spices source under `src/`, `tests/`
  and `examples/` (646 files) produced no TUR-E0010, TUR-E0022 or TUR-W0723
  at all. So the deeper E0010 / E0022 ship as errors, as before. The global
  rule ships as a warning because its "can start a thread" test is a
  heuristic over which modules are loaded, so it can fire on a program that
  in fact touches the global from one thread.

Not covered, on purpose: a closure value's captures (a `fn` is Send whatever
it holds), and inline C or `ptr<void>` casts that smuggle an rc past the type
system.
