# Plan: containers that own their elements

> **Status:** Stopped, and **the flag is gone: `--enable=owned-containers`
> was removed on 2027-01-01** (its `EXPERIMENTS[]` row; the name is
> `TUR-E0310` now). **Decided 2026-12-23: `--enable=owned-sig` replaces
> this work** ([owned-signatures-spike-plan](owned-signatures-spike-plan.md),
> item 9 and "Step 5", where the two flags were measured with the same
> tools). What was done on 2027-01-01: the 511 fixtures that enabled the
> flag run under `owned-sig` (256 as programs, 238 as error fixtures that
> pin its refusal, 17 dropped as copies of fixtures `owned-sig` already
> had). **The flag's hooks into the elaborator are deleted too** (same
> day, second change): the refusals, the scope-exit walk and the place
> rewrites, 13,300 of `elab_owned.c`'s 37,600 lines, with the compiler's
> output for 4,888 programs byte-for-byte the same before and after. An
> earlier version of this line said nothing could reach that analysis once
> the flag was gone; that was wrong, and
> [owned-signatures-spike-plan](owned-signatures-spike-plan.md), "Step 8,
> thirty-eighth part", has what was measured. **What only the hooks
> filled in is deleted as well** (third change, same day): 67 fields no code wrote any more,
> the 279 functions that could only be reached through a read of one, and
> most of the "places" machinery (a `^mut` global that owned its value),
> 9,080 lines, again with the 4,888 programs' output unchanged.
> **The flag's per-function inference is deleted too** (2027-01-02,
> fourth change): it never ran once the flag was gone, and with it went
> 36 more fields and 324 functions, 10,839 lines, the 4,888 programs'
> output unchanged again. A fifth change the same day cleared what
> those left lying: a drop marker nothing set, 84 comment lines that
> named deleted code, and the explain text of the two error codes
> nothing reports. What `owned-sig` keeps of the file was then renamed:
> `elab_owned.c` is `elab_ownsig_drops.c` (4,986 lines) and the switch
> `g_opt_owned_containers` is `g_ownsig_drops_active`; the text below
> keeps the old names. **What is left** is listed in
> [owned-signatures-spike-plan](owned-signatures-spike-plan.md), "Step 8,
> forty-first part": ten functions no measured program entered, and old
> code that still runs and whose answer nothing may use (not measured;
> the place table in the runtime is in that group). This plan moves to
> `docs/archive/` when that is gone, not before: P8 below is not done and
> will not be.
> What follows is
> the state when work stopped on 2026-12-17 (written 2026-12-09, last
> touched by PR #1548 on 2026-12-22). P1-P7 are built behind
> `--enable=owned-containers` (prototype). `Vec`, `MutableMap`, `Map` and
> `Set` own their elements: closures, containers, `rc` handles, and structs
> and sums (`Option`, `Result`, `defdata`, recursive ones included) of them.
> That holds wherever the container lives: a local, a parameter, a struct
> field, a sum payload or a global (`^mut` and `^thread-local` alike). R1
> (TUR-E0719) refuses a move that would alias an owner, and R2 (TUR-E0720) a
> read held across a drop. Both hold on the compiler and on `tur
> --interpret`. Where the analysis cannot prove who owns a value it leaks
> rather than refuses, a global's `set!` included. Each phase below says what
> is built and what is left. The open leaks and refusals are filed in
> `docs/reported/` (the README's "Found executing owned-containers-plan ..."
> sections). P8 (graduation) is not started, and whether to graduate is the
> project owner's call. 2026-12-13: PR #1526 merged the 2026-12-10..13 work
> (cells, `unwrap-or`, hand-on). Its forced-on gate result, and the
> `unwrap-or` regression fixed before the merge, are in "What it will reject"
> below.

This plan is where two open reports end:

- [closure-stored-beyond-its-let-has-no-owner](../reported/closure-stored-beyond-its-let-has-no-owner.md):
  a closure kept in a vec or a global (its repro 2);
- [container-elements-have-no-owner](../reported/container-elements-have-no-owner.md):
  what a container's element owns is never freed.

Both stop at the same place. A struct returned by a function is one value with
one binder at a time, and the compiler sees every copy of it, so it can be
given an owner by analysis alone. A `Vec` is a heap handle that any number of
names can share, whose operations are inline C, and which nothing ever drops.
An analysis cannot give it an owner. A language rule can.

## What happens today

Measured 2026-11-30 under `tests/run-leak-check.sh`'s flags.

| Program | Result |
|---|---|
| A `(Vec int)` local with three pushes, never leaving its function | 56 B in 2 allocations per call (the header and the buffer) |
| The same, with `(vec-free v)` before returning | clean |
| The same, wrapped in `with-region` instead | 56 B, as without it |
| One `let`-bound closure pushed into two vecs, both freed with `vec-free` | compiles; the closure's env leaks (24 B) |
| A by-value struct element read with `vec-get`, used after `(vec-free v)` | correct: the read is a copy |
| A closure element read into a `let` and called | segfaulted, with or without the free; fixed 2026-11-30: [vec-fn-element-bound-by-let-is-called-as-a-bare-fn](../archive/vec-fn-element-bound-by-let-is-called-as-a-bare-fn.md) |

Three facts sit under those numbers.

- **A compiled `Vec` local is not freed at scope exit.** `vec-free` is the
  only release. A program that never calls it leaks the container and
  everything in it.
- **`vec-free` frees slots, not what an element owns.** `vec-free-o`
  (`stdlib/vec.tur`) frees the buffer, a wide by-value element's box (bit 0 of
  `owned`) and an `rc` element's count (bit 1). Nothing runs an element's own
  drop glue: a closure handle, a recursive element's spine.
- **Nothing says who owns an element.** A push accepts a value something else
  still owns, and `vec-get` hands the same handle back out.

The [ownership guide](../guides/ownership-guide.md) already files `vec` under
"by-value / single-owner mutable: the owner owns the one buffer it mutates".
This plan makes the compiler hold that line, and extends it from the buffer to
the elements.

turmeric-spices is the reason to do it. Compared file by file on 2026-11-30,
none of the closure-ownership work on structs changed a spice: the closures
the spices keep go to reactors, route tables and spawned bodies. Those are
containers.

## The model

An **owning element type** is one whose values own heap memory that a copy of
the value would share: a closure, a by-value struct with a closure field or
other drop glue, a recursive ADT's spine, another container. A scalar, a
`cstr` and a plain by-value struct are not; nothing below changes for them.
An `rc<T>` element is already counted, and stays as it is.

Three rules, for a container whose element type is owning. They are written
with `Vec`, which is implemented first, and they are the rules for `Set`,
`Map`, `mutmap`, `grid` and a `^mut` global too: a store moves, a read
borrows, and the holder drops what it holds.

### R1. A push moves the value in

`vec-push!`, `vec-set!` and `vec-of` take ownership of what they are given.
The argument must be an owner:

- a fresh value: a lambda written there, a constructor call, a call that
  returns a fresh value;
- a local whose last use this is. The local's own scope-end free is switched
  off, as it is for a lambda moved into a struct
  (`Binding.fnfield_moved_into`).

Anything else is refused: a local used again afterwards, a parameter the
caller still owns, a global, another container's element.

```turmeric
(let [f (fn [x : int] : int (+ x k))]
  (vec-push! v f)     ; moves f into v
  (vec-push! w f))    ; refused: f was moved
```

The refusal names the two ways out: move the value (use it once), or share it
with `rc<T>`.

**Sharing is `rc<T>`, and nothing else at first** (decided 2026-11-30). The
element type becomes `rc<(fn [int] int)>`, each holder pushes its own
`(rc/clone r)`, and a call unwraps with `rc-payload`. A container already
counts `rc` elements (bit 1 of `owned`), so P2 needs no new runtime work. A
`share` on closures themselves, which would keep the element type a plain
`(fn ...)`, needs every shared env to carry a count and is not part of this
plan. The refused-site count from the flag run says whether it is wanted
later; adding it would not change the rules. Cloning a closure is not
sharing: a captured `^mut` cell would stop being shared.

#### `^own`: a parameter that takes ownership

The stdlib primitives are inline C, so the compiler cannot infer that they
take ownership. Their signatures say so with `^own` (decided 2026-11-30):

```turmeric
(defn vec-push! [A] [v : (Vec A) ^own val : A] ...)
```

- **It is the mirror of `^borrow`.** `^borrow` says the callee never owns
  the value and the caller keeps it; `^own` says the callee takes it and
  the caller may not use it again.
- **Nothing is written at the call.** A use after the call is the existing
  use-after-move error (TUR-E0201).
- **It takes ownership only when there is some to take.** `^own val : A`
  with `A` an `int` is still a copy.
- **A Turmeric body is checked; inline C is trusted.** A Turmeric function
  that declares `^own` must hand the parameter on, store it, return it or
  drop it on every path, as a `^borrow` one is checked not to keep it. An
  inline-C body is taken at its word, as `#reads` is.
- **Declared at the leaves, inferred above them.** A function that passes
  its parameter to an `^own` slot consumes it too, with no annotation:
  `(defn add [A] [v : (Vec A) x : A] (vec-push! v x))` is inferred to
  consume `x`. That inference is the consume mask of the closure report's
  fix direction 5, which now has declared leaves to start from.
- **An unannotated parameter keeps today's meaning.** Flipping the default
  for every function that takes a closure, or making closures `^affine`,
  were the alternatives; both change far more code than containers do.

### R2. A read borrows

`vec-get` on an owning element returns a borrow: the element's own handle,
usable while the container holds it.

- **Allowed:** call it, read its fields, pass it to a parameter that does not
  keep it.
- **Refused:** return it, store it in a struct, a global or another
  container, capture it in a closure that leaves, or keep it across an
  operation that drops or replaces that element (`vec-set!`, `vec-pop!`,
  `vec-free`, the container's own scope exit).

```turmeric
(let [g (vec-get v 0)]   ; g and v[0] are one env
  (vec-free v)           ; drops that env
  (g 1))                 ; refused: g was borrowed from v
```

To keep an element, take it out. `vec-pop!` already removes and returns the
last element; under this model it hands ownership to the caller. A take by
index, and a replace that returns the old element, complete the set.

The escape walk that follows a closure through a struct (`EscAlias`,
`src/compiler/emit_core.c`) is the starting point: a `let` bound to a read is
an alias of the element, and the container is its scope.

#### The call-head read needs no annotation

`((vec-get v 0) x)` is the common spelling, and it stays as it is (decided
2026-11-30). It is a borrow that lasts exactly one call, and it is legal
wherever a `let`-bound read would be.

One check applies, the same one a `let`-bound read gets. The arguments are
evaluated after the element is read, so they may not drop or replace it:

```turmeric
((vec-get v 0) (vec-pop! v))   ; refused: the argument drops what the head borrowed
```

For a container held by a local this is all that is needed. The container
has one owner, so a closure stored in it cannot also hold it: capturing the
container either moves it (and then nothing more can be pushed into it) or
borrows it (and then the closure may not leave). The called closure has no
way to reach the container it lives in.

#### A place the running code can reach defers its drops

A `^mut` global, and a container shared through `rc`, are different: the
called closure can name the global, or hold another `rc` to the container,
and replace the very element that is running.

```turmeric
(def ^mut handler : (fn [int] int) start)

(defn next-state [x : int] : int
  (do (set! handler other)     ; would drop the closure we are inside
      (+ x k)))                ; ...and then read a freed capture
```

Such a place **defers the drop** (decided 2026-11-30). A call through it is
counted while it runs. A `set!`, a `vec-set!` or a removal that would drop
an element while that count is not zero parks the old value instead, and it
is dropped when the count returns to zero. A handler that replaces or
removes itself, which is a legitimate pattern, keeps working, and user code
does not change.

- **It costs a counter** on each owning `^mut` global and each `rc`-shared
  container, touched around every call through one of its elements, and a
  slot for a parked value. The compiler knows statically which reads go
  through such a place; a local container pays nothing.
- **The alternatives were** to never drop (today: 24 B leaked per
  reassignment), to panic on a reassignment during a call (cheaper, but it
  turns the self-replacing handler into a crash), and to require `rc<T>`
  with a count held for the call (a type change in user code).

### R3. A container local is dropped at scope exit

A `let` that binds a fresh container owns it, and frees it when the `let` ends
unless the container leaves: returned (the caller's binder owns it), or moved
into something that owns it. Dropping a container drops its elements, each
through its own drop glue (`TUR_CLOSURE_DROP`, `drop_fnfields_<T>`,
`drop_localowned_<T>`, a nested container's drop).

`vec-free` stays, as an early drop that consumes the local. A use after it is
refused, and the scope-end free does not run a second time.

## What it will reject

R1 and R2 reject programs that compile today, and a violation is an **error**
(decided 2026-11-30: the language is still beta, and the frees are only sound
when the rules hold, so a warning could not be acted on). While it is being
built it ships behind `--enable=owned-containers`, as an `EXPERIMENTS[]` row
whose `plan_path` is this file (see the experimental-features rule in
`CLAUDE.md`). Without the flag nothing changes.

Before graduation, the flag is run over the stdlib, the fixtures and
turmeric-spices, and the count of refused sites is recorded here. That count
decides how much migration help graduation needs.

**Flag run, 2026-12-01 (P1, R3 and R1 for closures).** The whole suite with
the flag forced on (a user experiments file enabling it for every fixture):
- **Refused: 5 sites in 3 fixtures, none in the stdlib.**
  `fn-param-through-type-variable-slot` pushes a closure parameter
  (TUR-E0719, P4's inferred consumer would take it);
  `sum-closure-payload-kept` pushes two call results not known to return a
  fresh closure (TUR-E0719) and uses a pushed local again (TUR-E0005);
  `closure-slot-ptr-void-param-sinks` uses a pushed local again (TUR-E0005).
  These are lower bounds: elaboration can stop at a function's first error.
  Rerun after `owned_returns_fresh_fn` landed: the same 5 sites, all
  genuine (`unwrap` reads a closure its `Option` still owns).
- **With R2 (P3), 2 more sites in 1 fixture**, both by design:
  `vec-fn-element-bound-by-let`'s `first-of` returns `(vec-get v 0)` (an
  accessor handing out a borrow), and it stores a read in a struct,
  `(Holder h 1)`. turmeric-spices: still none. Adding `vec-remove!` and
  `vec-replace!` to stdlib/vec.tur shifted the elaborator's internal name
  counters, so every `expected.c` snapshot was regenerated with them.
- **With P4: 7 sites in 4 fixtures, all genuine.** The inferred consuming
  parameter turns `fn-param-through-type-variable-slot`'s pushed parameter
  into a check at its callers, which pass; `generic-spec-carrier-crossings-4`'s
  `via-vec` copies an element of `v` into a new Vec and is called with
  closures (TUR-E0719). The rest are unchanged: `sum-closure-payload-kept`
  (3), `closure-slot-ptr-void-param-sinks` (1), `vec-fn-element-bound-by-let`
  (2). turmeric-spices: still none.
- **With generic reads noted: 5 fixtures.** `generic-fn-element-word-pointer-crossings`'s
  `pick-if` returns a read of an `A` and is called with closures, and so
  does `vec-fn-element-bound-by-let`'s `first-opt` -- the generic form of the
  accessor R2 refuses. turmeric-spices: still none.
- **Found and fixed by the run:** P1's drop made a `^tailcall` that reads
  the Vec TUR-E0716 (now no drop there), and stdlib/markdown/block.tur's
  free-then-refill loop needed `set!` to revive a freed local.
- **Everything else builds and prints the same.** The one other difference is
  the TUR-W0060 line in a fixture that captures stderr. All 162 `expected.c`
  snapshots are byte-identical with the flag on: no snapshot program has a
  Vec local the drop applies to.
- **The leak-check gate with the flag forced on**: all 404 leak-checked
  fixtures pass or leak what their marker records (382 pass, 22 known), with
  no ASan error from any new drop.
- **turmeric-spices (`880604a`)**: `tur check` on all 930 source files with
  the flag off and on. 820 are clean both ways and 108 fail the same way with
  and without it (unrelated: linear-value errors, unfetched deps). **2 files
  are newly refused, both false refusals of one shape**: `(vec-of (gain 0.8)
  (biquad-lp ...))` in signal's `05_simple_voice` example and
  `test_compose`. `gain` and `offset` return a lambda written in their body,
  and `biquad-lp` delegates to a function that does, but R1 accepted a call's
  result only when `returns_fresh_closure` was set, and that bit is narrower.
  **Fixed the same day** with an inferred bit (`owned_returns_fresh_fn`,
  below); the rerun refuses nothing: 822 files clean both ways, the same 108
  failing with identical errors. As in the fixtures, a file that fails for
  another reason can hide a site behind its first error.

- **With P5 (2026-12-01): the same 5 fixtures, nothing new refused.** One
  more snapshot differs with the flag on, `map-typed-consumer`: its `Map`
  local is now dropped (the program prints the same, and nothing in it is
  freed early under the leak-check flags). The leak-check gate with the
  flag forced on: 384 pass, 23 known, 0 fail. turmeric-spices (`880604a`,
  930 source files, manifests excluded): 822 clean both ways, the same 108
  failing with identical output, none newly refused.
- **With P5's struct fields: the same.** 5 fixtures refused, the
  `map-typed-consumer` snapshot, the leak-check gate forced on 385 pass, 24
  known, 0 fail; turmeric-spices unchanged (822 clean, 108 failing alike).
- **With P6 (2026-12-01): 13 fixtures refused, all genuine.** The 5 above,
  and 8 of the 18 fixtures with a closure-typed `^mut` global: each stores a
  closure a struct field, a caller or another global still holds. The run
  first refused two `#lang r7rs` fixtures as well -- false refusals: a
  Scheme `define` after the program's first expression lowers to a
  `^mut ^deferred-init` global set by an internal `set!`, which is not a
  place now. The leak-check gate forced on: 378 pass, 24 known, and the 8
  refused fixtures fail to build (no ASan error anywhere). turmeric-spices
  (no closure-typed global): unchanged, 822 clean, 108 failing alike.
- **With `^thread-local` places, the discard drops and TUR-E0722
  (2026-12-01): 15 fixtures refused, all genuine.** The 13 above, plus
  `r7rs-threads-stress` (its shared persistent `Map` is reassigned with
  `map-assoc`: TUR-E0722, which P7 lifts) and `thread-local-fn-global-call`
  (it binds a `^thread-local` closure global with `let` to test that path
  flag off: TUR-E0720). The two other differences are as before:
  `cli-run-program-args` prints the flag's warning, and `map-typed-consumer`'s
  snapshot moves because its map is now dropped. The leak-check gate forced
  on: 381 pass, 24 known, and the same 8 refused fixtures fail to build (no
  ASan error anywhere).
- **With the parameter box and P7's first step (2026-12-01): the same 15
  refused.** `r7rs-threads-stress` stays refused, now for the reason P7
  leaves: its shared `(Map int any)` holds boxed values (TUR-E0722 says so).
  Suite forced on: 4504 passed, 17 failed -- the 15 and the two as before.
  The leak-check gate forced on: 383 pass, 25 known, the same 8 refused
  fixtures fail to build, and no ASan error anywhere. Flag off: 4521 passed,
  0 failed.
- **With P7's closure elements (2026-12-01): the same 15 refused.** Suite
  forced on: 4506 passed, 17 failed (the same 17). The leak-check gate
  forced on: 384 pass, 25 known, the same 8 refused, no ASan error.
- **With the discards on a global's Vec and a MutableMap's (2026-12-01):
  the same 15 refused.** Suite forced on: 4508 passed, the same 17 failed.
  The leak-check gate forced on: 386 pass, 25 known, the same 8 refused, no
  ASan error. Flag off: 4525 passed, 0 failed (`cli-serve` timed out its
  server start once under load and passed alone).
- **With P7 S1, a struct global (2026-12-01): the same 15 refused.** Suite
  forced on: 4510 passed, the same 17 failed. The leak-check gate forced
  on: 387 pass, 25 known, the same 8 refused, no ASan error. Flag off: 4527
  passed, 0 failed.
- **With P7 S2, a struct lent and rebuilt by reference (2026-12-02): the
  same 15 refused.** Suite forced on: 4512 passed, the same 17 failed. The
  leak-check gate forced on: 388 pass, 25 known, the same 8 refused, no
  ASan error. Flag off: 4529 passed, 0 failed.
- **With P7 S3, closures beside a struct place's containers (2026-12-02):
  the same 15 refused.** Suite forced on: 4514 passed, the same 17 failed
  (S3's first cut, which made a struct of closures alone a place too,
  failed 8 more: see S3 below). The leak-check gate forced on: 389 pass,
  25 known, the same 8 refused, no ASan error. Flag off: 4531 passed, 0
  failed.
- **With P7 M, a Map of closures (2026-12-02): the same 15 refused.** Suite
  forced on: 4516 passed, the same 17 failed. The leak-check gate forced on:
  390 pass, 25 known, the same 8 refused, no ASan error. Flag off: 4533
  passed, 0 failed.
- **With P7 N, containers of containers (2026-12-02): 17 refused, all
  genuine.** The 15 above, and `vec-of-tvec-eq` and `vec-of-tvec-eq-manual`:
  each pushes one inner Vec into two outer Vecs (or reads it after pushing
  it), which the move now refuses (TUR-E0005) -- both outers would free it.
  The first run refused two more, falsely: a `map-get` read of a Map's Set
  handed to `set-count` (the read is the value of the macro's `let`), and a
  Vec's Map handed to `map-get` (through `tur-map-kcheck`, an identity);
  R2 now looks through both (`ov_borrow_value`). Suite forced on: 4516
  passed, 19 failed (the 17 and the two). The leak-check gate forced on:
  391 pass, 25 known, the same 8 refused, no ASan error. Flag off: 4535
  passed, 0 failed.
- **With a persistent Map of containers (2026-12-02): the same 17
  refused.** One more snapshot moves with the flag on, `data-literal-nested`:
  its Map of Sets now passes the container bit to map-assoc (the program
  prints the same; under the leak-check flags it leaks less and frees
  nothing early). Suite forced on: 4516 passed, 20 failed (the 19 and that
  snapshot). The leak-check gate forced on: 392 pass, 25 known, the same 8
  refused, no ASan error. Flag off: 4536 passed, 0 failed.
- **With nested structs of containers (S4) and the thread-exit free
  (2026-12-02): the same 17 refused.** Suite forced on: 4519 passed, the
  same 20 failed. The leak-check gate forced on: 394 pass, 25 known, the
  same 8 refused, no ASan error. Flag off: 4539 passed, 0 failed.
  turmeric-spices (`880604a`, 931 source files, manifests excluded), checked
  with containers of containers moving in: 823 clean both ways, the same
  108 failing with identical output, none newly refused.
- **With a Map of plain by-value structs (2026-12-02): the same 17
  refused.** Suite forced on: 4520 passed, the same 20 failed. The
  leak-check gate forced on: 395 pass, 25 known, the same 8 refused, no ASan
  error. Flag off: 4540 passed, 0 failed.
- **With a Vec or Map of rc handles (2026-12-02): the same 17 refused.**
  Suite forced on: 4521 passed, the same 20 failed. The leak-check gate
  forced on: 396 pass, 25 known, the same 8 refused, no ASan error. Flag
  off: 4541 passed, 0 failed.
- **With a MutableMap of structs, closure containers in a nested part, and
  the boxed nested struct refused (2026-12-02): the same 17 refused.**
  Suite forced on: 4523 passed, the same 20 failed. The leak-check gate
  forced on: 398 pass, 25 known, the same 8 refused, no ASan error. Flag
  off: 4543 passed, 0 failed.
- **With argument temporaries and the set-union fix (2026-12-02): the same
  17 refused.** Two more snapshots move with the flag on,
  `map-multiword-struct-value` and `set-typed-consumer`: their temporaries
  are now freed (the programs print the same; under the leak-check flags
  the first is leak-clean and the second leaks 560 B in 18 allocations
  where flag off leaks 920 B in 28, with nothing freed early). Suite forced
  on: 4522 passed, 22 failed (the 20 and those two). The leak-check gate
  forced on: 399 pass, 25 known, the same 8 refused, no ASan error. Flag
  off: 4544 passed, 0 failed.
- **With sums of scalars and the pass-by-pointer bridge fix (2026-12-02):
  the same 17 refused.** Suite forced on: 4523 passed, the same 22 failed.
  The leak-check gate forced on: 400 pass, 25 known, the same 8 refused,
  no ASan error. Flag off: 4545 passed, 0 failed.
- **With struct keys, tur_hamt_set_from and the map-merge comparator
  (2026-12-02): the same 17 refused.** Suite forced on: 4525 passed, the
  same 22 failed. The leak-check gate forced on: 402 pass, 25 known, the
  same 8 refused, no ASan error. Flag off: 4547 passed, 0 failed.
- **With sums of a plain struct (glue) and the (Option A) lend
  (2026-12-02): 19 refused** -- the 17 and the two generic functions that
  return an element read (`generic-vec-read-wrapper-spec`,
  `cps-typed-pointer-into-carrier-slot`). Suite forced on: 4524 passed, 24
  failed (the 22 and those two). The leak-check gate forced on: 403 pass,
  25 known, the same 8 refused, no ASan error. Flag off: 4548 passed, 0
  failed.
- **With the returns-read inference (2026-12-02): 18 refused** -- the 19
  less `generic-vec-read-wrapper-spec`, which compiles again. Suite forced
  on: 4525 passed, 23 failed. The leak-check gate forced on: 403 pass, 25
  known, the same 8 refused, no ASan error. Flag off: 4545 passed and the
  three error fixtures that pinned "a returned read is refused", since
  moved to a read mixed with an owner (`owned-nested-container-not-owned`,
  `owned-vec-read-returned`) and a generic function that stores a read
  (`owned-vec-generic-accessor-closures`). New fixtures:
  `owned-returns-read` (leak-checked; flag off it leaks 456 B in 17
  allocations), `errors/owned-returns-read-kept`.
- **With the boxed nested-struct field read (2026-12-02): the same 18
  refused.** A struct field whose type is a closure-owning struct reads as
  that struct now (half of closure-struct-field-boxed-reads-as-int, flag
  independent). Suite forced on: 4528 passed, the same 23 failed. Flag off:
  4551 passed, 0 failed.
- **With the boxed nested part (2026-12-02): the same 18 refused.** A struct
  global nesting a closure-holding (boxed) struct beside its containers is a
  place; `errors/owned-global-container-set`'s struct case is now one with
  an rc handle. Suite forced on: 4529 passed, the same 23 failed. The
  leak-check gate forced on: 405 pass, 25 known, the same 8 refused, no
  ASan error. Flag off: 4552 passed, 0 failed. New fixture:
  `owned-global-boxed-part` (leak-checked; flag off it leaks 472 B in 22
  allocations).
- **With an rc handle field (2026-12-02): the same 18 refused.** A struct
  global with an `rc` field beside its containers is a place, and its
  `set!` releases the old count; `errors/owned-global-container-set`'s
  struct case is now a nested struct that holds an rc handle. Suite forced
  on: 4531 passed, the same 23 failed. The leak-check gate forced on: 407
  pass, 25 known, the same 8 refused, no ASan error. Flag off: 4554
  passed, 0 failed. New fixture: `owned-global-struct-rc` (leak-checked,
  compiled only; flag off the old count leaks at each `set!`). Found on the
  way and fixed flag independent: an rc field read through a reference,
  `(. @w count)`, returned or stored took no count of its own
  ([rc-field-read-through-a-reference-uncounted](../archive/rc-field-read-through-a-reference-uncounted.md)).
- **With an `(Option Pos)` field (2026-12-03): the same 18 refused.** A
  struct global with an optional struct beside its containers is a place,
  and its `set!` frees the old payload box. Suite forced on: 4533 passed,
  the same 23 failed. The leak-check gate forced on: 409 pass, 25 known,
  the same 8 refused, no ASan error. Flag off: 4556 passed, 0 failed. New
  fixture: `owned-global-struct-option` (leak-checked, compiled only).
  `errors/owned-global-container-set`'s struct case says what is still
  refused. Found on the way: a local whose option a `set!` took, read again
  after a later `set!`, read the freed box (q2 of the probes) -- the reason
  for the one-use rule, refused before it shipped.
- **A global holding a container inside a sum (2026-12-03): refused.** A
  global of an `(Option (Vec int))` or of a defdata with a `Vec` in a
  constructor was no place and not refused either: its `set!` leaked the
  container. Worse, a struct field of such a defdata is erased to its int64
  carrier (`full_type` NULL, `kind` TY_INT), so a struct global holding one
  beside a `Vec` was taken for a place and its `set!` freed the `Vec` and
  leaked the sum's. `defstruct` now records the erased ADT on the field
  (`CtorField.erased_adt`), a struct place refuses a field whose erased
  type reaches a container, and TUR-E0722 refuses a `set!` of any global
  whose type reaches one (`ov_type_reaches_container`: through struct
  fields, sum and node payloads, type arguments put in, and erased fields).
  An enum or an `(Option int)` field reaches none and is not refused.
  Suite forced on: 4535 passed, the same 23 failed. Flag off: 4558 passed,
  0 failed. New fixture: `errors/owned-global-sum-container-set`.
- **A global that is an `(Option Pos)`, and a struct of sums or rc handles
  alone (2026-12-03): the same 18 refused.** A `(def ^mut sel : (Option
  Pos) ...)` global is a place of its own (`OV_SUM_PLACE`), whose `set!`
  frees the old payload box, and a getter of one is a read of it; a struct
  global whose only owning fields are optional structs or rc handles is a
  struct place (it needed a container before). Both leaked a box or a count
  per `set!`. Suite forced on: 4539 passed, the same 23 failed. The
  leak-check gate forced on: 411 pass, 25 known, the same 8 refused, no
  ASan error. Flag off: 4562 passed, 0 failed. New fixtures:
  `owned-global-sum-place`, `owned-global-struct-sums-only` (both
  leak-checked, compiled only), `errors/owned-global-sum-place-kept`, and,
  flag off, `set-bang-open-constructor` -- `(set! sel None)` was a type
  error ([set-bang-open-constructor-refused](../archive/set-bang-open-constructor-refused.md)).
- **A store into an `(Option Pos)` field, and owned initial values
  (2026-12-03): the same 18 refused.** `(set! (.sel g) v)` frees the box
  the field held; a struct place's initial value must own its options and
  rc counts (a use-after-free before, when it held another global's), and
  a global that could be a place but does not own its initial value has
  its `set!` refused. Suite forced on: 4541 passed, the same 23 failed.
  The leak-check gate forced on: 412 pass, 25 known, the same 8 refused,
  no ASan error. Flag off: 4564 passed, 0 failed. New fixtures:
  `owned-global-option-field-store` (leak-checked, compiled only),
  `errors/owned-global-unowned-init`; `errors/owned-global-sum-place-kept`
  gained the field-store refusals, and `set-bang-open-constructor` (flag
  off) a field store of `None`.
- **An `(Option Pos)` in a nested struct, and getters of a struct's
  optional struct (2026-12-03): the same 18 refused.** A struct global
  whose nested struct holds an optional struct is a place; a getter of a
  struct place's optional struct is a read. Suite forced on: 4543 passed,
  the same 23 failed. The leak-check gate forced on: 413 pass, 25 known,
  the same 8 refused, no ASan error. Flag off: 4566 passed, 0 failed. New
  fixtures: `owned-global-nested-option` (leak-checked; the interpreter
  prints the same), `errors/owned-global-nested-option-kept`.
- **A global that is an optional container (2026-12-03): the same 18
  refused.** An `(Option (Vec int))` global (or of any container this
  plan's places hold) frees the container a `set!` replaces. Suite forced
  on: 4546 passed, the same 23 failed. The leak-check gate forced on: 415
  pass, 25 known, the same 8 refused, no ASan error. Flag off: 4569
  passed, 0 failed. New fixtures: `owned-global-option-container`
  (leak-checked; the interpreter prints the same),
  `owned-global-thread-local-option` (leak-checked),
  `errors/owned-global-option-container-kept`;
  `errors/owned-global-sum-container-set` now refuses a Result of a Vec and
  an optional container that starts from another global's Vec. Filed on
  the way, flag-independent:
  [set-bang-of-local-with-open-type-refused](../archive/set-bang-of-local-with-open-type-refused.md).
- **A struct global's optional container field (2026-12-03): the same 18
  refused.** A struct global with an `(Option (Vec int))` field, its own or
  a nested part's, is a place; a `set!` frees the container the new value
  does not hold, a field store the one it replaces. Suite forced on: 4549
  passed, the same 23 failed. The leak-check gate forced on: 417 pass, 25
  known, the same 8 refused, no ASan error. Flag off: 4572 passed, 0
  failed. New fixtures: `owned-global-struct-option-container`
  (leak-checked; the interpreter prints the same),
  `owned-global-thread-local-struct-option` (leak-checked),
  `errors/owned-global-struct-option-container-kept`. Found on the way: a
  `^thread-local` struct place's thread exit freed only its own container
  fields, so a nested part's `Vec` leaked at every thread exit.
- **A thread-local struct's exit frees all it owns; a place lent by
  reference (2026-12-03): the same 18 refused.** A `^thread-local` struct
  place's thread exit frees its closures, rc counts, optional structs and
  boxed parts too, and `(f (& xs))` of a place to a `&C` parameter that only
  lends it is a lend. Suite forced on: 4555 passed, the same 23 failed. The
  leak-check gate forced on: 419 pass, 25 known, the same 8 refused, no ASan
  error. Flag off: 4578 passed, 0 failed. New fixtures:
  `owned-global-thread-local-struct-leaves`, `owned-global-borrow-lent`
  (both leak-checked), `errors/owned-global-borrow-kept`,
  `thread-local-global-borrow`, `tail-call-borrow-of-local`,
  `errors/tailcall-borrow-of-local`. Fixed on the way, flag-independent:
  [thread-local-global-borrow-not-an-lvalue](../archive/thread-local-global-borrow-not-an-lvalue.md)
  and [tail-call-borrow-of-local](../archive/tail-call-borrow-of-local.md);
  filed: [sum-with-container-arm-node-never-freed](../reported/sum-with-container-arm-node-never-freed.md).
- **A global of a `defdata` whose constructors hold containers
  (2026-12-03): the same 18 refused.** `(def ^mut mode : Mode (Idle))` of
  a sum with a `Vec` in a constructor is a place: a `set!` frees the old
  constructor's containers and its node, a `match` on it borrows them for
  the arm, and a function lent `(& mode)` that matches `@m` and keeps
  nothing reads it. Suite forced on: 4558 passed, the same 23 failed. The
  leak-check gate forced on: 420 pass, 25 known, the same 8 refused, no
  ASan error. Flag off: 4581 passed, 0 failed. New fixtures:
  `owned-global-sum-container-place` (leak-checked; the interpreter prints
  the same), `errors/owned-global-sum-container-place-kept`,
  `errors/owned-global-sum-container-place-not-owner`.
- **A global of a `(Result C E)` whose arms hold containers (2026-12-03):
  the same 18 refused.** `(def ^mut res : (Result (Vec int) int) (Err 0))`
  is the same kind of place, freeing the container the old arm held. Suite
  forced on: 4559 passed, the same 23 failed. The leak-check gate forced
  on: 421 pass, 25 known, the same 8 refused, no ASan error. Flag off: 4582
  passed, 0 failed. New fixture: `owned-global-result-container-place`
  (leak-checked; the interpreter prints the same).
- **A struct global's field of a sum of containers (2026-12-03): the same
  18 refused.** `(defstruct H [m : Mode n : int])` held in a `^mut` global,
  or a `(Result (Vec int) int)` field, is a leaf of the struct place. Suite
  forced on: 4563 passed, the same 23 failed. The leak-check gate forced
  on: 422 pass, 25 known, the same 8 refused, no ASan error. Flag off: 4586
  passed, 0 failed (two `errors/` fixtures' expected text followed E0722's
  reworded reasons). New fixtures: `owned-global-struct-sum-field`
  (leak-checked; the interpreter prints the same),
  `errors/owned-global-struct-sum-field-kept`,
  `errors/owned-global-struct-sum-field-not-owner`,
  `struct-field-carrier-sum-read` (flag off). Fixed on the way,
  flag-independent:
  [struct-field-of-carrier-sum-reads-as-int](../archive/struct-field-of-carrier-sum-reads-as-int.md)
  and
  [match-on-borrowed-sum-reads-the-pointer-as-the-node](../archive/match-on-borrowed-sum-reads-the-pointer-as-the-node.md).
- **A `^thread-local` sum of containers (2026-12-03): the same 18
  refused.** A bare `^thread-local` defdata or Result global of
  containers, or a `^thread-local` struct with one in a field, is a place
  whose thread exit frees its last value. Suite forced on: 4564 passed, the
  same 23 failed. The leak-check gate forced on: 422 pass, 25 known, the
  same 8 refused, and one intermittent crash:
  `owned-global-thread-local-struct-leaves`' two workers released their
  `rc` fields on two threads at once, which races on the rc runtime's
  process-wide free queue (about one run in 36, flag-independent:
  [rc-release-on-two-threads-races](../archive/rc-release-on-two-threads-races.md),
  resolved 2026-12-09: the free queue is per thread and the registry locked,
  and the fixture runs its two workers at once again). No other ASan error. Flag off: 4587 passed, 0 failed. New
  fixture: `owned-global-thread-local-sums` (leak-checked).
- **A global sum whose constructors hold closures (2026-12-03): the same
  18 refused.** A defdata of closures (by value or a node), an `(Option (fn
  ...))`, a `(Result (fn ...) E)` and a struct field of one are places; a
  closure in a generic or recursive sum, or in a struct inside the sum, is
  refused where it used to leak. Suite forced on: 4569 passed, the same 23
  failed. The leak-check gate forced on: 425 pass, 25 known, the same 8
  refused, no ASan error (the thread-exit fixture clean in 40 ASan runs).
  Flag off: 4592 passed, 0 failed. New fixtures:
  `owned-global-closure-sums`, `owned-global-thread-local-closure-sums`
  (both leak-checked), `errors/owned-global-closure-sum-set`,
  `errors/owned-global-closure-sum-kept`,
  `errors/owned-global-closure-sum-not-owner`. Filed:
  [owned-place-drop-orphans-captured-mut-cell](../archive/owned-place-drop-orphans-captured-mut-cell.md).
- **A global of a generic defdata (2026-12-03): the same 18 refused.**
  `(Bag int)` and the like, bare, in a struct field or `^thread-local`,
  are sum places when SR2 gives them a by-value monomorph. Suite forced on:
  4571 passed, the same 23 failed. The leak-check gate forced on: 427
  pass, 25 known, the same 8 refused, no ASan error. Flag off: 4594
  passed, 0 failed (no codegen snapshot moved). New fixtures:
  `owned-global-generic-sums` and `generic-sum-nullary-ctor-node-freed`
  (both leak-checked). Fixed on the way, flag-independent:
  [generic-sum-nullary-ctor-node-leaks](../archive/generic-sum-nullary-ctor-node-leaks.md).
- **A sum whose constructors also hold a plain struct (2026-12-03): the
  same refused.** Suite forced on: no failure outside the 23 (the rest
  were codegen snapshots, below). The leak-check gate forced on: 429 pass,
  25 known, the same 8 refused, no ASan error. Flag off: no failure but
  163 codegen snapshots, regenerated in their own commit -- the stdlib
  helper `tur-owned-sum-field-word` shifts the gensym counter of every
  program that loads `vec.tur`. New fixtures: `owned-global-struct-sums`,
  `owned-global-thread-local-struct-sums` (both leak-checked),
  `generic-sum-wide-struct-field-match`, `thread-local-struct-field-set`.
- **A sum whose constructor holds a struct of containers (2026-12-03): the
  same refused.** Suite forced on: no failure outside the 23. The
  leak-check gate forced on: 430 pass, 25 known, the same 8 refused, no
  ASan error. Flag off: 4602 passed, 0 failed (no codegen snapshot moved).
  New fixtures: `owned-global-cstruct-sums` (leak-checked),
  `bare-nullary-ctor-arg-under-tyvar-param`,
  `errors/owned-global-cstruct-sum-not-owner`,
  `errors/owned-global-cstruct-sum-kept`.
- **A sum's struct of closures, a `^thread-local` one, and containers of
  `any` (2026-12-03): no corpus fixture refused TUR-E0722 any more.**
  Suite forced on: no failure outside the 23 but codegen snapshots, and
  `r7rs-threads-stress` (its shared `(Map int any)`) passes now. The
  leak-check gate forced on: 433 pass, 25 known, the same 8 refused (P6's
  closure fixtures: a `^fat` closure moved by a consuming parameter,
  TUR-E0005, or a closure global's R1, TUR-E0719 -- none TUR-E0722), no
  ASan error. Flag off: 4606
  passed, 0 failed. New fixtures: `owned-global-closure-struct-sums`,
  `owned-global-thread-local-cstruct-sums`, `owned-global-any-containers`
  (the last two leak-checked), `errors/owned-global-closure-struct-sum-kept`.
- **A recursive sum of containers (2026-12-03).** Suite forced on: no
  failure outside the 23 but codegen snapshots (18 of them still fail). The
  leak-check gate forced on: 434 pass, 25 known, the same 8 refused, no ASan
  error. Flag off: 4609 passed, 0 failed. New fixtures:
  `owned-global-recursive-sums` (leak-checked),
  `errors/owned-global-recursive-sum-not-owner`, and, flag-independent,
  `recursive-adt-vec-global-consumed`.
- **A generic recursive sum of containers, and open elements
  (2026-12-03).** Suite forced on: no failure outside the 23 but codegen
  snapshots. The leak-check gate forced on: 436 pass, 25 known, the same 8
  refused, no ASan error. Flag off: 4611 passed, 0 failed. New fixtures:
  `owned-global-generic-recursive-sums`, `owned-open-element-containers`
  (both leak-checked).
- **A `match` on a glued element's read (2026-12-03).** Suite forced on: no
  failure outside the 23 but codegen snapshots. The leak-check gate forced
  on: 437 pass, 25 known, the same 8 refused, no ASan error. Flag off: 4613
  passed, 0 failed. New fixtures: `owned-glued-sum-read-matched`
  (leak-checked), `errors/owned-glued-sum-read-kept`.
- **Structs of containers as elements, and a container alias's move
  (2026-12-03).** Suite forced on: no failure outside the known set but
  codegen snapshots (22 now). The leak-check gate forced on: 441 pass, 25
  known, the same 8 refused, no ASan error. Flag off: 4620 passed, 0
  failed. New fixtures: `owned-struct-elements`,
  `owned-global-struct-elements`, `owned-mutmap-struct-elements`,
  `owned-map-struct-elements` (all leak-checked),
  `errors/owned-struct-element-not-owner`,
  `errors/owned-struct-element-read-kept`,
  `errors/owned-container-alias-moved`.
- **Structs of closures as elements (2026-12-03).** Suite forced on: one
  new failure outside the known set but codegen snapshots,
  `fnfield-struct-holder-closure-freed`, a refusal by design: it pushes a
  struct built over a `let`-bound closure into a global `(Vec H)` and calls
  the closure afterwards, which is TUR-E0005 now that the Vec owns the
  struct's closure -- the same error a `(Vec (fn [int] int))` has given that
  program since P2. The leak-check gate forced on: 441 pass, 25 known, 9
  refused (the 8 and that one), no ASan error. Flag off: 4622 passed, 0
  failed. New fixtures: `owned-closure-struct-elements` (leak-checked),
  `errors/owned-closure-struct-element-refused`.
- **A struct lent by value (2026-12-03).** Suite forced on: no new failure
  outside the known set but codegen snapshots (five of the known set now
  pass). The leak-check gate forced on: 443 pass, 25 known, the same 9
  refused, no ASan error. Flag off: 4624 passed, 0 failed. The effect-unit
  sweep (every owned-containers fixture with a `defeffect` added): only the
  five known leaks. New fixtures: `owned-struct-byval-lend` (leak-checked)
  and, flag-independent, `effect-ctor-operand-hoist-box-freed`
  (leak-checked) for the two bugs the effect-unit variant found
  ([effect-unit-ctor-operand-hoist-box-leaks](../archive/effect-unit-ctor-operand-hoist-box-leaks.md)).
- **A struct global lent, and takes that free the element's box
  (2026-12-03).** Suite forced on: no new failure outside the known set but
  codegen snapshots. The leak-check gate forced on: 447 pass, 25 known, the
  same 9 refused, no ASan error. Flag off: no failure but 162 codegen
  snapshots, all renumbered by the `mutmap-take!` fold and regenerated. The
  effect-unit sweep: only the five known leaks. New fixtures:
  `owned-global-struct-byval-lend`, `owned-take-element-box-freed` and
  `owned-mutmap-take-box-freed` (the last two leak-checked).
- **Re-measured over PR #1526's head (`54e874fa`, 2026-12-13).** The
  leak-check gate forced on (756 fixtures, a user experiments file):
  708 pass, 32 known, 16 fail. Of the 16, 9 are the same refused fixtures
  as above, and on `main` (`08e289f9`) the forced-on gate has those 9 and
  nothing else. `carrier-sum-tail-moved-out` runs clean, as its
  `known-leak` (a flag-off marker) expects. The two fixtures #1526 adds for
  the by-value container-arm sum (`sum-with-container-arm-byvalue`,
  `-recursive-byvalue`) leak under the flag, the case
  [sum-with-container-arm-node-never-freed](../reported/sum-with-container-arm-node-never-freed.md)
  still lists as open. The remaining four are a regression from #1526's
  `unwrap-or` rewrite, which fires on every `unwrap-or`, not only an
  optional container: one false TUR-E0001 and three new leaks
  ([owned-unwrap-or-rewrite-applies-to-any-option](../archive/owned-unwrap-or-rewrite-applies-to-any-option.md),
  fixed before the merge by `d67edfe3`; the four pass on `main`).
  No other ASan error. The whole suite was not re-run forced on.
- **Whole suite and leak gate forced on (2026-12-15).** Suite: 5027
  passed, 194 failed. 31 are refusals, all genuine and each recorded above
  (TUR-E0719/E0720, and E0005 on a pushed or set local, `vec-of-tvec-eq`
  included). `cli-run-program-args` prints the flag's warning. The other
  162 are every `expected.c` snapshot, with identical stdout: the P5
  nested-`let` merge folds the block `vec-of` expands to in the stdlib's
  `schema/alt`, which is in every program, so every later temp number shifts
  by one. That is churn for graduation's snapshot regen, not a behaviour
  change. The JIT slice forced on has the same 31 refusals and nothing
  else. Leak gate (823 fixtures): no ASan error. Besides the refused
  builds, `carrier-sum-tail-moved-out` runs clean under its flag-off
  `known-leak`, as before, and two flag-off fixtures leak a node whose Vec
  is freed by hand or shared
  ([sum-with-container-arm-node-never-freed](../reported/sum-with-container-arm-node-never-freed.md),
  2026-12-15 status). Fixed by the run:
  `cloneable-owning-in-scope-not-captured` released an `rc` twice, because
  the merge turns `(rc/drop r)` into a later init and the auto-drop searched
  only the body (`b9dd2a7b`, fixture `rc-drop-in-later-let-init-released-once`).
  Also fixed: a carrier sum built over its `let`'s own fresh Vec local, `(let [v
  (vec-of 1) d (Drag v 4)] ...)`, dropped neither (`ov_csum_fresh_over_locals`,
  fixture `owned-csum-over-let-local`).
- **Let-bound conditional hand-off (2026-12-16).** A `match` or
  `unwrap-or` bound by a `let` vector name leaked the half its arm did not
  take ([owned-match-handoff-let-bound-leaks](../archive/owned-match-handoff-let-bound-leaks.md)).
  - The walk now reads a `match` as it reads an `if`, so the default local
    is dropped at the scope's end (`ov_cond_alias_other`).
  - The bound value is dropped where the arm that takes the payload ran
    (`ov_mixed_leaves`).
  - The let pre-rewrite splices an `unwrap-or` binding, or the tail call's
    `unwrap-or` argument, into the vector as that `match`.
  - Fixture `owned-match-handoff-let-bound`.
  - Results: suite 5224/0; forced on, 5030 passed with the same 194
    failures as above; turi 4019/0; forced-on leak gate over the 319
    unwrap/option/match/hand-off fixtures, 307 passed, 0 failed.
- **`(Some v)` handed to an unwrapping callee (2026-12-16).** `(f (Some
  v))` over a local `v` of the caller's `let`, with `f` handing back its
  parameter's payload or a fresh container, leaked the value on every call.
  - The let pre-rewrite binds the argument first, `__ov_so_N (Some v)`
    (`elab_ov_lift_some`), and a one-binding `let` valued its binding is that
    init.
  - Fixture `owned-unwrap-or-some-of-local`; the report's remaining items
    are in
    [owned-unwrap-or-fresh-default-leaks](../reported/owned-unwrap-or-fresh-default-leaks.md).
  - Results: suite 5225/0; forced on, the same 194 failures; turi 4020/0;
    forced-on leak gate over the same slice, 308/0.
- **A callee that changes the unwrapped value (2026-12-16).** `(let [v
  (unwrap-or o D)] (vec-push! v k) v)`, or the same with a hand `match`,
  leaked the default inside the function and the value in every caller.
  - Fixed by `ov_cond_later_init`, `ov_let_cond_init_fresh`,
    `g_ov_rpay_walk`, and the `unwrap-or` splice over a parameter.
  - Fixture `owned-unwrap-or-callee-changes-value`.
  - Results: suite 5226/0; forced on, the same 194 failures; turi 4021/0;
    forced-on leak slice 309/0.
- **The Option read again, or `^mut` (2026-12-16).** `(let [o (maybe n) v
  (unwrap-or o (vec-of 7))] (+ (vec-len v) (if (some? o) 1 0)))` leaked `o`'s
  Vec, and the same conditional handed straight to a reader leaked the
  default.
  - With no take hand-off, the optional container or carrier sum local's
    scope drop walks again, reading the `match` as a view of the local
    (`g_ov_rpay_walk`). `ov_mut_optc_local` does the same for a `^mut` one.
  - A conditional argument fresh on some leaves only, handed to a parameter
    the callee lends, is bound by the fresh-argument hoist and freed where a
    fresh leaf ran (`mixg`).
  - Fixture `owned-unwrap-or-option-read-again` (7224 B in 258 allocations
    before).
- **A carrier node over a borrowed container (2026-12-16).** A carrier-sum
  local whose node holds a container someone else owns (freed by hand, a
  parameter's, shared by two nodes) is not fresh, and its node leaked.
  - When its `let` built the node with a constructor and the scope only
    lends it, the scope frees the node alone, `(tur-owned-node-release d)`
    (`ov_csum_node_only_drop`). Not for a sum holding a closure or a node of
    its own type: the recursive spine still leaks
    ([sum-with-container-arm-node-never-freed](../reported/sum-with-container-arm-node-never-freed.md)).
  - An optional container or carrier sum lent by value to a later binding's
    call, `(let [d (Drag (vec-of 1 2) n) r (weight d)] r)`, reads as moved
    during that init, and the scope drop gave up. It now walks as for the
    same call in the body. 80 B a call before. A deep sum too, unless the
    call hands back a sub-node of it.
  - Fixture `owned-csum-node-over-borrowed-container` (7728 B in 302
    allocations before).
  - The recursive kind: a function that builds every node of its value
    over containers it may not own -- `(Cons v (mk (- n 1) v))` -- has
    `owned_dsum_spine_fresh` (`ov_spine_tail`). A caller that binds a call of
    it and only lends the local frees the nodes alone with
    `tur-owned-spine-walk` (`stdlib/vec.tur`), which reads the sum walk's
    table and skips every container (`ov_dsum_spine_drop`). Fixture
    `owned-dsum-spine-over-borrowed-containers` (6240 B in 260 allocations
    before).
  - A node a function builds over its own container parameter and only
    reads, `(let [d (Drag v n)] (weight d))`, holds the parameter for the
    rest of that `let` (`ov_csum_holder`, the carrier-sum twin of a struct
    holder). The node's scope frees it alone, so the parameter is lent and
    the caller frees a fresh Vec it handed in. The parameter walk accepts
    the node's own node-only drop, which is in place by then
    (`node_drop_ok`). Fixture `owned-csum-node-over-param-container` (8832 B
    in 327 allocations before).
  - A call of an identity over a fresh node, `(pass (Drag (vec-of 1) n))`,
    is fresh (`ov_csum_fresh`, `ov_identity_param`).
  - A spine local a `match` arm hands a sub-node out of takes the hand-off
    in a spine mode (`ov_dsum_spine_take`): that arm frees the nodes above
    the sub-node (`tur-owned-spine-walk`'s `keep`), the others the whole
    spine, and the binder is a spine to `ov_spine_tail`
    (`owned_take_spine`, apart from `owned_take_handoff`). A spine-fresh
    call handed to a lending parameter is hoisted and walked after the
    call. Fixture `owned-dsum-spine-over-borrowed-containers` (`direct`,
    `tails`).
  - The rest of the carrier-node shapes, fixture
    `owned-csum-node-pass-and-step` (18144 B in 693 allocations before). A
    copy of a node local is the walk's alias, so the node-only and spine
    drops and the holder take it. A parameter a body only rebuilds from,
    `(bump d)`, is a pass-through (`owned_csum_pass_mask`,
    `ov_cpass_infer`): the caller releases a fresh argument's node after
    the call and takes the value for fresh. A `match` of fresh arms is
    fresh. A node built as a call argument over variables
    (`ov_csum_node_arg`) is bound and released after the call when the
    callee lends it. A self call handed such a node
    (`elab_owned_self_node_args`) releases it after the call, behind a
    strict tentative lend that program end empties unless the function
    lends that parameter.
  - A sub-node handed out at any depth of a nested `match` over the arm's
    binders (`ov_take_leaves`, `OvTake.sub`): the leaf frees the rest with
    the keep walk, and a spine local does the same (`ov_spine_held_arm`).
    Fixture `owned-dsum-nested-subnode-handoff` (25872 B in 987 allocations
    before).
  - A rebuild's node is always the call's own (`ov_csum_pass_node`), so the
    argument hoist, the self-call pass and the node-only drop release it
    after a lending use, whatever it was built from. A node local handed to a
    rebuild by a later binding, `e (bump d)`, is released alone at scope exit
    (`ov_csum_pass_later`), and the call is fresh over it where it was
    fresh. A node parameter handed to a rebuild whose value is only read is
    lent (`ov_csum_holder`, `ov_ok`). Fixture
    `owned-csum-node-handed-to-rebuild` (19432 B in 754 allocations before).
  - A take leaf that builds a new node over the sub-node it hands out,
    `(Cons (vec-of 1) r)`, is a part like the bare sub-node
    (`ov_take_ctor_over_sub`): the keep walk runs after the leaf's value is
    built, and the sub-node under the new node is taken (`ov_ds_node`).
    Fixture `owned-dsum-take-rebuild-over-subnode` (36656 B in 1383
    allocations before).
  - A take leaf whose statements name a field beside the sub-node, a stack
    pop `(do (vec-push! keep x) r)`, is a part too (`ov_take_stmt_binders`):
    a named field is moved out or lent, and the drop after the leaf frees
    the others, then the node (`ov_dsum_rest_free_keep`, the part's
    `kmask`). Fixture `owned-dsum-take-moves-binder-out` (18552 B in 702
    allocations before).
  - A pass-through parameter whose container binders are named only as
    direct arguments of leaf constructors is clean
    (`owned_csum_pass_clean_mask`), so an arm may drop one: handed a fresh
    node, the hoist binds the value and frees each container of the old
    node the value does not hold (`tur-owned-csum-pass-release`). A chain of
    rebuilds over a local or parameter lends it through the hoist's `let`s
    (`ov_pass_chain_v`). Fixture `owned-csum-rebuild-drops-binder` (18424 B
    in 717 allocations before).
  - A fresh node local handed to a later binding's clean pass-through, `e
    (tick d)`, is released after the loop, ahead of `e`'s plain drop or
    with `e` the `let`'s value, freeing what `e` does not hold
    (`ov_csum_pass_guard_release`). A later binding that is a chain of
    rebuilds, `e (bump (bump d))`, is followed to `d`
    (`ov_pass_chain_root`). Fixture `owned-csum-let-rebuild` (10384 B in
    396 allocations before).
  - A carrier sum or optional container parameter moved into an owner on
    one path gets a Vec parameter's move hand-off: the other paths free it
    (`ov_csum_param_droppable`). The take hand-off's statement path serves
    a carrier sum node too (`ov_take_csum_stmt_ok`): a leaf that moves its
    Vec out, or keeps a new node over it bound by the leaf's `let`, frees
    the rest and releases the node, for a `let` local and for a consumed
    parameter (statement takes only). R1 checks a binder in a local's
    constructor as it checks one moved itself, so the parameter is consumed
    and a global's value is refused. A local moved on one path no longer
    fails with TUR-E0201. Fixture `owned-csum-param-kept-on-one-path` (4912
    B in 191 allocations before).
  - A new node over a parameter's binder, built inside the push, `(vec-push!
    kd (Drag v (+ k 1)))`, consumes the parameter, as the binder moved itself
    does (`ov_binder_move_consumes`). A global's binder is refused there, and
    so is a binder of any place moved into another owner
    ([owned-sum-place-binder-moved](../archive/owned-sum-place-binder-moved.md),
    a use after free). The take hand-off serves a consumed parameter whose
    one `match` is a statement of the body, or under the body's `let`, and
    not only one in value position (`ov_take_stmt_scope`,
    `ov_take_stmt_match`). Fixtures `owned-csum-param-node-over-binder`
    (4696 B in 183 allocations before) and
    `errors/owned-sum-place-binder-moved`.
  - A take leaf whose statement `if` moves a binder on one branch gives
    the other branch the free of that field (`ov_take_when_els`), so a
    move under `when` or `unless` no longer leaks it on the path that
    skips it. A new node over a `let` local's binder only holds the binder
    (`ov_csum_holder`), so a node that is only lent no longer keeps the
    local from its drop. A `let` init that only lends the parameter to a
    call returning a scalar no longer stops the statement take
    (`ov_only_lent_read`). A later binding that rebuilds a local on one
    branch of an `if` is fresh when the other branches build fresh
    (`ov_pass_if_branch`, `ov_csum_fresh_over_locals`), so the guarded
    release frees the local on the other path; a test may lend the local
    first. A chain of rebuilds through
    a `let`'s bindings gets the guarded release at each step, last binding
    first. Fixtures `owned-take-move-under-when` (14984 B in 574
    allocations before), `owned-csum-node-over-local-binder` (12584 B in
    476), `owned-take-param-let-read` (1320 B in 53),
    `owned-csum-pass-on-one-path` (15096 B in 581) and
    `owned-csum-pass-let-chain` (9680 B in 374).
  - A consumed parameter's statement `match` that later items read, each
    a lend to a call returning a number, is taken with one drop after the
    `do`'s value (`OvTake.end_do`, `ov_dsum_rest_free_keeps`): each
    constructor's fields its arm did not name, then the node. Each arm is
    one leaf. Fixture `owned-take-param-read-after` (3112 B in 123
    allocations before).
  - That later read may be a second `match` on the parameter, whose arms
    lend their container binders the same way (`ov_only_lent_read`); a
    `defer` naming it is refused. An arm whose leaves name different fields
    on different paths (an `if` with a leaf on each branch, moves under
    `when`) gets a `^mut` mask instead of the static drop: each leaf sets
    the fields it spared, each `when`'s other branch clears its own, and
    the drop frees the fields whose bit is clear
    (`ov_dsum_rest_free_flag`). Fixture
    `owned-take-param-read-after-paths` (6816 B in 259 allocations
    before).
  - Such a read is safe only while the container that took the part still
    holds it. A value whose part a `match` moved out now borrows that
    element under R2 (`ov_moved_part_reads`, TUR-E0720). It may not be
    kept, or read after the container may have dropped the part: an
    operation on it, a call that may do one, or the end of its `let`. A
    part moved into anything but a container leaves the value unreadable
    after the move. That was a use-after-free, older than this work
    ([owned-binder-moved-out-then-sum-read](../archive/owned-binder-moved-out-then-sum-read.md)).
    Fixtures `errors/owned-binder-moved-out-then-sum-read`, `-then-sum-kept`,
    `-receiver-popped`, `-in-new-node` and `-into-callee`.
- **`tests/run.sh` ignores a user experiments file.** It sets
  `XDG_CONFIG_HOME` to an empty temporary directory (UC-3), so
  `XDG_CONFIG_HOME=<dir with the flag> TUR_FORCE=1 bash tests/run.sh` runs
  with the flag **off** and reports 0 failed. A forced-on run needs a copy
  of the script with that `export` pointed at the experiments directory.
  `tests/run-jit.sh` and the leak-check script keep the caller's
  `XDG_CONFIG_HOME`.
- **Found by P6's probes:** an annotated fn-typed global initialised from a
  `let` that yields a capturing lambda segfaults at its first call, with or
  without the flag
  ([fn-global-let-yielded-closure-boxed-twice](../archive/fn-global-let-yielded-closure-boxed-twice.md);
  fixed 2026-12-03, with the same crash for a call that returns a closure:
  the def's ascription dropped `boxed`).
- **Found by P5's probes, fixed the same day:** a block whose last item is an
  inner local's drop glue had that drop taken for its value, so an outer
  `Vec` local returned from under an inner one was dropped anyway -- a
  use-after-free since P1 (now `inner-drop` in `owned-maps-local-dropped`).
- **The forced-on runs need `TUR_FORCE=1`**: `tests/run.sh`'s pass-stamp
  cache does not key on the user experiments file, so a forced-on run right
  after a flag-off one reuses its passes.

## Phases

Each phase lands with a leak-checked fixture for what it frees and an
`errors/` or `-kept` fixture for what it refuses.

1. **P0, a prerequisite: fix the `let`-bound closure read. Done 2026-11-30.** R2 is
   about reading closures out of containers, and the plainest spelling of
   that crashed
   ([vec-fn-element-bound-by-let-is-called-as-a-bare-fn](../archive/vec-fn-element-bound-by-let-is-called-as-a-bare-fn.md)).
   A function value read out of a type-variable slot is typed as the fat
   handle it is, so a read bound by `let` calls it as one.
2. **P1: drop a `Vec` local at scope exit (R3), for elements that own
   nothing. Built 2026-12-01, under the flag.** `(Vec int)`, a vec of plain structs. This needs no new rule
   and rejects nothing: it frees only when a walk proves the handle does not
   leave, and leaks on doubt. It still ships under the flag with the rest
   (decided 2026-11-30), so containers get one ownership story, not an
   analysis-only one first. It needs the
   stdlib vec operations to declare what they do with `v` (read, mutate,
   never keep), as `vec-len` and `vec-get` already do with `#reads v`, and a
   non-retaining mask for user functions that take a `Vec`.

   **What was built** (`src/compiler/elab_owned.c`, called from `elab_let`):
   - **The element owns nothing**: a scalar, a `cstr`, or a plain
     by-value struct of those. For those `vec-free` already releases all the
     container holds, and a read out of it is a copy.
   - **The initialiser is fresh**: `vec-new`, `vec-of` (its
     `vec-empty-like__`), a block or `if` yielding a fresh one, or a call to a
     function inferred to return a fresh one it kept nowhere else
     (`Binding.owned_vec_returns_fresh`).
   - **The handle stays.** Every mention of the local, or of a local bound
     to it, is an argument a callee lends: an inline-C callee whose `#reads`
     / `#writes` frame names that parameter (the vec operations already carry
     one; no stdlib change was needed), or a Turmeric callee whose body was
     inferred not to keep, return or free it (`Binding.owned_vec_nonretain_mask`,
     a greatest fixed point beside the other non-retain masks). Returned,
     stored, captured by a lambda, bound to a local that leaves, reassigned,
     destructured, or handed to an unknown or indirect callee: no drop.
   - **An explicit `vec-free`** of the local leaves the drop to the program,
     and (R3's last paragraph, built the same day) consumes the local: a use
     after it is TUR-E0005, path-sensitive through `if` and `match` like every
     move (`elab_owned_note_explicit_free`, a local or a parameter). A
     `^mut` local may be given a new value with `set!` after the free, which
     makes it live again (stdlib/markdown/block.tur frees and refills `open`
     in a loop); a loop body that frees an outer local without refilling it
     is refused, as a Drop owner's move is.
   - **The drop** is ordinary scope-exit drop glue, `(defer (vec-free-o v
     ...))`, so a `return` out of the body runs it too.
   - **No drop when a backedge reads the handle**: a `^tailcall`, or a self
     call, in tail position (or under a `return`) whose arguments mention the
     local. The drop could not move ahead of the call, so it would make the
     `^tailcall` TUR-E0716 and cost an unannotated loop its constant stack
     (`tailcall-carrier-let-deep`, found by the flag run). Any other tail
     call reading it is emitted as a call followed by the drop, as for every
     owned local.
   - **A CPS-colored function gets no drop when a continuation can be
     resumed twice** (`cps_strip_owned_container_drops`, `src/passes/cps.c`):
     its block tails run once per resume, so the drop could run twice. The
     strip runs only when the program has a multi-shot construct (a
     `^multishot` or resumable-payload handler case, a cloneable or serial
     capture, `call/cc`) or is not compiled whole (`--shared`, a split
     unit). Without one, a tail runs at most once, and most colored
     functions are colored only because an indirect call MIGHT reach a
     control op -- every function that calls through a closure, so this is
     what lets P2's drop fire at all. Dropping once after every resume (the
     CPS reap list) is the follow-up for programs that do have one.
   - **The interpreter gets no drop**: it manages its collections itself,
     and an appended drop takes a multi-shot handler off its work-stack path.

   Fixtures: `owned-vec-local-dropped` (leak-checked) and
   `owned-vec-local-dropped-kept` (known-leak: captured, stored, aliased,
   multi-shot, and a Vec of closures).
3. **P2: owning elements, R1 and R3 together, for `Vec`.** Under the flag: a
   push moves, and the drop runs each element's glue. Monomorphic code first.

   **R1 built 2026-12-01, for closures; the drop is not.**
   - `^own` parses on a `defn` parameter (`Binding.is_own`, the function's
     `own_param_mask`), always; it means something only under the flag.
     `vec-push!` and `vec-set-o!` (so `vec-set!` and `vec-of`) declare their
     `val` `^own`.
   - At a call, a closure handed to a `^own` slot must be an owner
     (`elab_owned_check_own_args`): a lambda written there, a named function
     (each use mints its own handle), a call to a function that returns a
     fresh closure, or a local, which is then moved -- a later use or call of
     it is TUR-E0005, and a move inside a loop body is refused as a Drop
     owner's is. A parameter, a global, a borrowed view and `vec-get`'s
     result are TUR-E0719, which names the two ways out.
   - **Which calls return a fresh closure.** `Binding.owned_returns_fresh_fn`
     is inferred beside the other masks: every value the function returns
     (each tail, and each `return`) is a lambda written in its body that
     captures no closure, a named function, or a call to another such
     function -- through `let`, `do`, `if` and `match`. A call to a function
     with the older `returns_fresh_closure` bit is accepted too, but that box
     may hold closures the callee was handed (`(defn ident [f] f)` boxes
     `f`; `fresh_closure_captured_params` names which), and those arguments
     must be owners in turn, so `(ident f)` moves a local `f` and refuses a
     parameter.
   - **Aliases move together** (`Binding.owned_alias_of`): a closure local
     bound to another local is the same closure, so moving one moves the
     other. That covers `(let [h f] ...)` and the macro locals `vec-set!` and
     the first element of `vec-of` bind their value to
     (`errors/owned-vec-set-alias-used-again`, `-of-alias-used-again`).
   - Fixtures: `owned-vec-push-moves` (the accepted shapes) and
     `errors/owned-vec-push-param`, `-used-again`, `-in-loop`,
     `-handed-back`.

   **Why the element drop waits for P3 and P4.** Every closure word in a
   `Vec` slot is a fat handle with a drop-glue header (a capturing env, the
   static no-op box of a named function, or the header-0 box a parameter is
   wrapped in at a type-variable slot), so `TUR_CLOSURE_DROP` per slot would
   be the right release. It is only sound when no other holder can reach the
   handle, and two paths still reach it: a read (`vec-get` hands the handle
   out, and nothing refuses keeping it until R2) and generic code
   (`(vec-push! w (vec-get v i))` in a body over `A`, specialised to a
   closure, puts one handle in two containers, and R1 only sees concrete
   types). So the drop should land with P3's refusals and P4's generic
   push, not before them. (P3 is built; P4 is what is left.)

   **The drop, built 2026-12-01 for a local container.** With R1, R2, P4's
   checks and the alias moves in place, P1's scope-exit drop of a local Vec
   that stays in its `let` now covers closure elements too: it passes bit 2
   of `vec-free-o`'s `owned`, which runs `TUR_CLOSURE_DROP` on each slot (a
   capturing env's glue, the no-op glue of a named function's static box,
   a plain free of a parameter's box). Elements taken out with `vec-pop!`,
   `vec-remove!` or `vec-replace!` are no longer in the Vec and are not
   dropped. Everything else keeps today's behaviour, deliberately:
   - a Vec in a struct field or a global, a returned Vec: the element drop
     there needs P5's and P6's rules (a callee that frees a field container
     behind a live borrow is outside R2's walk);
   - the interpreter (no drop at all) and a colored function in a program
     with a multi-shot construct (stripped, above).

   **At the discards, built 2026-12-01.** The same local Vec -- fresh, its
   closures owned, proved by the same walk to stay in its `let` -- also
   drops what `vec-set!` overwrites, what `vec-drop-last!` removes and,
   for an explicit `vec-free` (which then replaces the scope-exit drop),
   every closure left. Their macros pass `vec-set-o!`, `vec-drop-last-o!`
   and `vec-free-o` an `owned` word computed from the element type (0 for a
   closure); the elaborator rewrites it to 4 on the calls whose Vec is that
   local or a `let` alias of it (`ov_elem_patch`), and both helpers gained
   bit 2 as `vec-free-o` has it. R2 already refuses a read used after any
   of them. `vec-remove!` and `vec-replace!` are Turmeric over the same
   helpers on their own parameter, so they still hand the element out. In
   a program with a multi-shot construct the CPS pass turns the 4 back to
   0 in a colored body, as it strips the scope-exit drop: a continuation
   resumed twice would run the `vec-set!` twice over one moved closure.
   A `MutableMap`'s `mutmap-set!` over an existing key and `mutmap-delete!`
   drop the value they discard since P7 (their `-o` twins take the word).
   Fixture: `owned-vec-closures-discarded` (leak-checked; flag off it
   leaks 824 B in 31 allocations).
   Known leak it leaves (`owned-vec-local-dropped-kept`): a closure taken
   out with `vec-pop!` has no owner that frees it. (A closure handed to a
   callee's `(fn ...)` parameter used to reach the Vec inside a box that did
   not own it; P6's parameter box, below, made that box the owner.)
   Fixture: `owned-vec-closures-dropped` (leak-checked). Flag forced on, the
   leak-check gate passes every fixture it passed before (383 pass, 22
   known), with no ASan error from an element drop.
4. **P3: R2.** Borrowed reads, the take and replace operations, and the
   refusals.

   **Built 2026-12-01, for closure elements** (`elab_owned_check_reads`,
   run once per `defn` body, its lambdas included):
   - **Where a read may stand.** `(vec-get v i)` of a closure element may be
     called (`((vec-get v 0) x)`), bound by `let`, passed to a parameter
     that only calls it (`nonretain_param_mask`, or `^borrow`), or
     discarded. Returned, stored (a struct field, a global), passed where it
     may be kept, or the value of a block that is: TUR-E0720. A push of one
     is R1's TUR-E0719, and so is a push of a `let`-bound read
     (`Binding.owned_is_read`): it is a borrow, not an owner.
   - **A `let`-bound read** -- the init a read, or an `if` / `match` /
     block whose values are reads and owners (`(if c (vec-get v 0) zero)`) --
     follows the same rules through its name and its aliases, may not be captured by a lambda, and may not be used after an
     operation that drops or replaces an element of its container --
     evaluation order, both arms of a branch, two turns of a loop
     (`ov_order`). The call-head read is the same rule: the compiler binds
     the head to a hidden local before evaluating the arguments, so
     `((vec-get v 0) (do (vec-drop-last! v) 1))` is refused at the call.
   - **"Drops or replaces"** (`ov_may_drop_elems`): `vec-set!`, `vec-pop!`,
     `vec-drop-last!`, `vec-free`, `vec-remove!` or `vec-replace!` on the
     container or a local bound to it; the container handed to an inline-C
     callee other than a `#reads` frame or `vec-push!`, to a Turmeric callee
     without the inferred `owned_vec_keeps_elems_mask` bit (a greatest fixed
     point beside the other masks), or to an indirect callee; a lambda that
     captures it. A push keeps every element (the buffer may move, the
     handles do not), so a read survives one.
   - **A container that is not a local or a parameter** -- a field, a
     global -- is P6's: only an explicit drop operation on some container
     counts for it here.
   - **Take and replace.** `vec-remove!` (by index, shifting the rest down)
     and `vec-replace!` (store a new element, hand back the old) join
     `vec-pop!`; all three hand ownership to the caller, and R1 accepts their
     results as owners. They are Turmeric over `vec-get` / `vec-set-o!` /
     `vec-drop-last-o!`, so no new raw store joins the region-hook list and
     the interpreter runs them as written.
   - **Not covered yet**: a wide by-value element with a closure field (the
     read is a copy that shares the closure) and generic code, where the
     element is only an `A` (P4).
   - Fixtures: `owned-vec-borrowed-reads` (the accepted uses, same output on
     all three engines) and `errors/owned-vec-read-returned`,
     `-read-used-after-free` (the example above), `-call-head-arg-drops`,
     `-read-captured`, `-read-stored-in-struct`, `-read-pushed`,
     `-read-used-across-loop`, `-read-through-if-used-after-free`.
5. **P4: generic code.** `(defn add [A] [v : (Vec A) x : A] (vec-push! v x))`
   passes its `x` on. A type-variable parameter that is pushed is a consuming
   parameter of `add`, and its callers owe it an owner. The emitter
   specializes a generic body after elaboration (`mono_specs.c`), so this is
   where the container report found no elaboration-time copy could be
   inserted. It is the hardest phase.

   **Built 2026-12-01, the checks** (no copy is inserted anywhere: the
   question was settled by refusing instead):
   - **Consuming parameters are inferred.** A `defn` parameter -- a closure,
     or a type variable some instance makes one -- handed to a `^own` slot
     is consumed (`Binding.own_consumed_param`): it is moved in the body
     (a later use is TUR-E0005) and the function's `own_param_mask` gains
     its bit, so its callers owe it an owner exactly as `vec-push!`'s do.
     It composes: `relay` passing its parameter to `stash` consumes it too.
     This replaces R1's refusal of a pushed `defn` parameter. A lambda's
     parameter is still refused (`owned_lambda_param`): a call through a
     lambda is not checked against its parameters.
   - **A generic element copy is refused where it matters.** A body that
     keeps a read of a type-variable element (`(vec-get v i)`, directly or
     through a `let`) -- hands it to a `^own` slot, returns it, stores it,
     passes it where it may be kept, or uses it after a replace: R2's rules,
     walked in a noting mode -- copies from one owner into another
     (`Binding.owned_copies_tyvar_elem`). For a scalar `A` that is fine; a
     call that makes `A` a closure -- read off the callee's `A` or `(Vec A)`
     parameters -- is TUR-E0719, and a generic caller passing its own `A`
     on is recorded as a copier in turn. `vec-remove!`'s shift is exempt: it
     moves each handle within one owner.
   - **A generic map through its function parameter** (2026-12-04, P7).
     `(defn vmap [A B] [^borrow v : (Vec A) f : (fn [^borrow A] B)] ...)`
     pushing `(f (vec-get v i))` was a copier -- a read handed to a call
     through a function VALUE was taken as kept -- so `vmap` over a vector
     of structs holding containers was refused (TUR-E0719) whatever `f` did.
     A call through a function value now lends what its type's `^borrow`
     slot receives (every function the value can be was checked against
     that slot), but the function may hand the element back: `(fn [^borrow
     it : Item] : Item it)` returns it, and `vmap` keeps the result. So the
     slot lends outright only when the function's result owns nothing (a
     scalar, a string, a plain struct). A generic body's call through one of
     its own parameters with a type-variable element lends on a condition
     instead (`Binding.owned_copier_fnres_mask`): a call of the generic
     whose function argument returns something owning, and lends it an
     element that owns something, is TUR-E0719 at the argument; a generic
     forwarding its own function parameter (`(vmap v f)` in `vmap2`)
     inherits the condition. An argument whose lent types are not visible (a
     function held in a local) is refused when the result may own memory.
     Fixtures `owned-vmap-borrow-fn-param` (leak-checked),
     `errors/owned-vmap-fn-returns-element`,
     `errors/owned-vmap2-fn-returns-field`. A generic body that hands an
     element to a function slot NOT declared `^borrow` is still a copier;
     its TUR-E0719 now carries a help line saying to declare the slot
     `^borrow` (`errors/owned-vmap-unborrowed-fn-slot-hint`). Found beside
     it (base, fixed): a
     let-bound lambda called with a struct --
     [lambda-struct-param-given-carrier-read](../archive/lambda-struct-param-given-carrier-read.md).
   - **Order matters**, as for every inferred mask here: a callee defined
     later than its caller has no bits yet when the caller is checked.
   - **Not covered**: a generic body that uses a consumed type-variable
     parameter again after pushing it (harmless for scalars, a second holder
     for a closure); recorded for the element-drop work.
   - Fixtures: `owned-vec-push-consumes-param`, `owned-vec-generic-copy-scalars`,
     `errors/owned-vec-consumed-arg-used-again`, `-consumed-param-used-again`,
     `-generic-copy-closures`, `-generic-accessor-closures`; `errors/owned-vec-push-param` is now the
     lambda-parameter case.
6. **P5: the other containers.** The same three rules for `Set`, `Map`,
   `mutmap` and `grid`, and for a struct field that holds a container (the
   struct's drop glue drops it).

   **Built 2026-12-01, for locals** (the same `elab_owned.c` walk, over a
   table of container kinds):
   - **Which locals.** A `MutableMap`, `Map` or `Set` whose keys are scalars
     (`int`, `cstr`, `float`, `bool`, ...) and whose values are scalars or
     closures, initialised fresh and kept in its `let` exactly as P1 asks of
     a `Vec`. A boxed key or value (a struct) is left out (until P7 --
     see "Struct keys" there): `set-intersect`
     and `map-merge` copy those words into a new HAMT without a reference of
     their own, so a drop there could free a box another version still reads.
   - **Persistent versions.** Every persistent operation (`map-assoc`,
     `map-dissoc`, `map-merge`, `set-add`, `set-remove`, `set-union`,
     `set-intersect`, `set-diff`) mallocs a new wrapper over a root
     reference of its own -- `tur_hamt_set` and `tur_hamt_del` hand back an
     owned reference even when nothing changed -- so each version is a fresh
     container and each `let`-bound version is dropped on its own. Two fixes
     made that true: `set-union` with an empty second set returned the
     first set's root without a reference (dropping both freed it twice),
     and `set-intersect` / `set-diff` leaked each intermediate root.
   - **Rebinding one name.** A chain such as `(let [m (map-new) m (map-assoc
     m 1 2)] ...)` drops every version: a drop is elaborated by name, so a
     shadowed binding's drop is elaborated against the binding that shadows
     it and retargeted.
   - **The stdlib frames.** The map, set and mutmap readers now carry
     `#reads` frames (`#writes m` on `mutmap-set!` and `mutmap-delete!`), so
     the walk can tell a lend from a keep, and the accessor macros' typed
     identity `tur-map-kcheck` is seen through (a function whose value is
     one of its parameters).
   - **Explicit frees.** `map-free`, `set-free` and `mutmap-free` consume
     the local (R3), as `vec-free` does.
   - **`MutableMap` closure values** are a `Vec`'s twin: `mutmap-set!`
     takes its value `^own` (R1), `mutmap-get` borrows (R2; `mutmap-set!`,
     `mutmap-delete!` and the free count as a drop or replace), the new
     `mutmap-take!` takes one out, and the scope-exit drop is `(mutmap-free-o
     m 1)`, which runs each value's closure drop glue. A generic body over
     `(MutableMap K V)` is checked as P4 checks one over `(Vec A)`.
   - **A `Map`'s closure values are not dropped.** The persistent versions
     share entries (a collision node copied on assoc duplicates its
     entries), and a closure carries no count, so the map is freed and its
     closures leak as before. A read of one stays valid, so R1 and R2 are not
     applied to a `Map` either. A counted box for closure values is the
     follow-up.
   - **`grid` is left out**: its handle and its elements are `:int`, so
     there is nothing to own and no type to recognise the handle by.
   - **A struct field that holds a container, for a struct local.** A
     by-value struct local whose constructor was handed a fresh container in
     a field drops it at scope exit (`(map-free (. b seen))`, ...) when every
     mention of the struct reads a field, and each read of that field is lent
     as the container itself would be (a field-mode walk: the field read is
     the handle, and a local bound to one is an alias). The elements are not
     dropped through a field: a borrow read out of a field's container is
     checked against explicit drop operations only (R2 for a container that
     is not a local), so a callee replacing an element behind it would not be
     seen.
   - **A struct lent by value** (built 2026-12-03). A struct holding a
     container is a unique value, so passing it moves it -- but a by-value
     struct parameter the callee only reads is inferred a lender
     (`owned_struct_lend_mask`, as for a `&T` parameter: each container or
     closure field read is lent, the struct handed on only to another
     lender, a closure field only called or handed to a fn parameter the
     callee only calls, `nonretain_param_mask`). The call then lends the
     struct: the caller's scope exit drops its containers and closure
     fields (`ov_struct_moved_fnfields` for the closures the base compiler
     stops owning at the move). The move check still applies, so the
     struct is not used after the call. In a unit with a `defeffect` the
     constructor's operands are hoisted into a `let` first
     (`elab_hoist_control_operands`); the drop sees through it
     (`ov_unhoist_ctor`). Fixture: `owned-struct-byval-lend`
     (leak-checked, the same output flag off and on the JIT).
   - **A struct global lent by value** (built 2026-12-03). The same
     inference makes `(render state)` a lend of a struct global -- a place,
     a global never reassigned, or a `^thread-local` one -- when `render`'s
     by-value parameter is a lender (`elab_owned_global_struct_lent`): the
     call does not move the global, and the place walk takes the whole
     struct there as it takes `(& state)`. The call is counted like any
     lend, so a callee that reassigns the global reads the old containers
     until it returns. A callee not elaborated yet (defined below the
     call) is still a move, TUR-E0005. Fixture:
     `owned-global-struct-byval-lend` (leak-checked, the same output on all
     three engines).
   - **Not yet: a struct handed over.** A function that keeps the struct or
     a field takes it, and the caller then has nothing to
     drop. Dropping in the callee needs three more pieces: a constructor
     field and `set-field!` that move their container in (R1 -- today a
     field may share a container with a live local), a field read that is a
     borrow of the struct (R2 -- a local bound to `(. b items)` must not
     outlive `b`'s move), and a rule for partial application: an
     auto-curried `(f b)` captures `b` and may be applied twice, so a
     callee's drop of a parameter that is not its last would run twice.
   - Fixtures: `owned-maps-local-dropped` and
     `owned-struct-field-containers-dropped` (leak-checked; the same output on
     all three engines), `owned-maps-local-dropped-kept` and
     `owned-struct-field-containers-kept` (known-leak),
     `errors/owned-map-use-after-free`, `-set-free-in-loop`,
     `-mutmap-set-used-again`, `-mutmap-read-used-after-delete`,
     `-mutmap-read-returned`.
7. **P6: `^mut` globals and `rc`-shared containers.** A store moves and a
   read borrows, as for a container, and a drop is deferred while a call
   through the place is running (R2, above). Until this phase a reassigned
   global leaks its old value, as it does today. The checks at the end of
   this plan, and the rule for a program that can start a thread, shape how
   it is built. A `^thread-local` global holding a function had to be
   callable first
   ([thread-local-fn-global-call-names-an-undeclared-variable](../archive/thread-local-fn-global-call-names-an-undeclared-variable.md),
   fixed 2026-12-01).

   **Built 2026-12-01, for a plain `^mut` global that holds a closure**
   (`elab_owned.c`, "P6"; a global of a boxed `(fn ...)` type, so not a
   bare function pointer):
   - **A place.** Each such global gets a row in a place table
     (`tur-owned-place-op`, stdlib/vec.tur): the count of calls through it in
     flight, and the values a `set!` replaced meanwhile.
   - **R1.** Its initial value and every value a `set!` gives it must be an
     owner -- a lambda written there, a named function, a call that returns
     a fresh closure, a local (moved), a `defn` parameter (consumed, so its
     callers give theirs up, as for `vec-push!`). Another global, a lambda's
     parameter, a borrowed view and a container's element are TUR-E0719.
   - **The drop.** `(set! g v)` becomes: bind `v`, read the old value, store,
     and hand the old value to the place, which drops it now or parks it
     while a call through `g` runs. `(g x)` becomes the call between an
     enter and a leave; the leave that brings the count to zero drops the
     parked values. So a handler that installs its successor and then reads
     its own captures stays alive until its call returns -- without the
     count, `owned-global-closure-dropped` is a use-after-free.
   - **R2.** Any other read of the global -- bound by `let`, passed, returned,
     stored, a global's initial value -- would outlive the count, so it is
     TUR-E0720: call the global, or pass a lambda that calls it. (Counting a
     `let`-bound read for its scope, or a lent argument for its call, would
     lift this; neither is built.)
   - **Decided for the whole program** (`cps_place_finalize`, in the
     CPS pass): a place keeps what a `set!` replaces -- the replace's last
     argument becomes 0 -- in a program with a multi-shot construct or not
     compiled whole (as the containers' drops), for a place some call went
     uncounted through (a use elaborated before its `def`), and for every
     place in a program that can start a thread: one that defines anything
     from stdlib `thread`, `threadpool`, `future`, `taskgroup`, `session` or
     `httpd`. That last one warns once per global, TUR-W0721, and names
     `^thread-local` as the way out. A place that keeps does not count
     either: its enter, leave and replace name id 0, which the table
     ignores, so two threads never write a plain global's unsynchronized
     count.
   - **The interpreter** neither counts nor drops (the rewrites are compiled
     only); R1 and R2 apply on every engine.
   - **A tail call through a place** is no longer a tail call: the leave runs
     after it. A `^tailcall` through a global was already TUR-E0716.
   - **A `^thread-local` global** (built 2026-12-01, once calling one
     compiled) is a place in any program, threads or not. Each thread has
     its own value and calls only its own, so each thread counts its own
     calls, in a table of its own: `tur-owned-place-op` reaches it through
     a pthread key (made once, behind an atomic flag) and frees it when the
     thread exits. Its rows are numbered from 257 on the wire. The thread's
     exit also drops the value the global last held: the per-thread block's
     destructor (`__tur_tl_block_free`, emitted) drops each thread-local
     place that drops. The main thread's value is still held at exit, as a
     plain global's is.
   - **A global holding a container is refused for now, not dropped**
     (2026-12-01: refuse rather than leak, until P7 drops it). A `set!` of
     a global that holds a `Vec`, `MutableMap`, `Map` or `Set` -- or a
     struct that holds one -- is TUR-E0722 under the flag, since nothing
     drops the container it replaces
     (`elab_owned_check_container_global_set`). Change it in place; a
     persistent `Map` or `Set` keeps its versions in a local or becomes a
     `MutableMap`. Its initial value and in-place changes are unaffected,
     and a never-reassigned global is not a leak. This is a stopgap, not
     the design: a limit on what a global may hold is not something users
     should have to accept, and P7 replaces it with the drop. (P7's first
     step, built the same day, frees a `Vec`, `MutableMap`, `Map` or `Set`
     whose elements own nothing; closure elements and a struct are still
     refused.) Forced on,
     the two fixtures that reassign such a global are
     `r7rs-threads-stress` (a persistent `Map` updated with `map-assoc`)
     and `owned-vec-local-dropped-kept`, whose "stored" case now pushes
     into a global's `Vec` instead. No spice does. Fixture:
     `errors/owned-global-container-set`.
   - **Not yet: an `rc`-shared container.** Nothing to refuse today: `deref`
     of an `rc` holding a `Vec` does not type-check, so no program shares
     one (checked 2026-12-01).
   - **A closure stored through a `defn` parameter** (built 2026-12-01; it
     leaked silently before). A `(fn ...)` parameter arrives as an `{ env,
     fn }` pair, and storing it -- into a place, a Vec slot, a `MutableMap`
     value -- puts the pair in a box (EX_POLY_TO_FAT) whose header was NULL:
     dropping it freed the box and left the closure. Where the parameter is
     moved (a `^own` slot or a place store, `elab_owned_box_takes_env`), it
     is consumed (P4), so its callers have given the closure up, and the box
     now owns the env: its header is `__tur_polybox_drop_env`, which drops
     the env and then the box. Three things keep that sound:
     - **The env is always a box.** The caller packs the argument of a
       consumed `(fn ...)` parameter (`poly_wrap_.own_slot`). Most shapes
       already carry a box or NULL (a named function's wrapper); a
       capture-free lambda bound by `let` is a bare C function pointer, which
       is now put in a `{ NULL, fnptr }` box and called through a shim that
       reads it from there (`ensure_bare_fnptr_poly_shim`, `boxed`). A
       carrier bridged by address for an erased sink is copied to the heap
       under `__tur_polycopy_drop` instead of pointing into the caller's
       frame.
     - **A `let` alias moves with the parameter.** A `(fn ...)` parameter is
       typed as its carrier (`is_poly_fn`), and the alias rule used to look
       only for a function type, so `(let [h f] (set! g h) (f 1))` compiled;
       it is TUR-E0005 now (`errors/owned-param-alias-used-again`).
     - **Nothing else takes the env.** A constructor function's adoption of
       a lambda into a struct field (`__tur_polybox_adopt`) skips a consumed
       parameter, and an export the REPL calls through its FFI shim keeps
       its interpreted defn when it consumes a parameter: the box the host
       passes is the host's.
     A call through a value of a consuming function is checked when it is
     a `let` alias of the function (the call resolves to it). Any other use
     of it as a value -- handed to a generic function, stored, returned --
     is TUR-E0719 (2026-12-05, `elab_owned_check_fnfresh`): nobody checks
     the calls made through it, and the box the function keeps would drop a
     closure its caller still holds (`errors/owned-consuming-fn-as-value`).
     Such a use did not run before at all: the fat box forwarded one word
     where the function takes the two-word pair, a segfault with the flag
     off too. The box now holds a wrapper that builds the pair from the
     handle word
     ([fn-with-fn-param-passed-as-value-segfaults](../archive/fn-with-fn-param-passed-as-value-segfaults.md)).
   - **Flag run.** 8 of the 18 fixtures with a closure-typed `^mut` global
     are refused, all genuine: each stores a closure that a struct field, a
     caller or another global still holds (`closure-in-escaping-struct-kept`,
     `closure-struct-partly-owned`, `fnfield-read-kept-not-freed`, ...).
     turmeric-spices has no such global.
   - Fixtures: `owned-global-closure-dropped` (leak-checked; the same output
     on all three engines), `owned-global-closure-kept` (known-leak: the
     thread rule, with its warning), `owned-param-box-dropped` (leak-checked,
     the same output on all three engines; flag off it leaks 672 B in 23
     allocations), `errors/owned-param-alias-used-again`,
     `errors/owned-global-set-from-global`, `-set-lambda-param`,
     `-stored-local-used-again`, `-read-bound`, `-read-passed`,
     `owned-global-thread-local-dropped` (leak-checked, two threads each
     replacing their own handler, in a program that loads stdlib
     `thread`; flag off it leaks 840 B in 35 allocations).
8. **P7: a global that holds a container drops on reassignment.** Added
   2026-12-01 to replace P6's stopgap refusal (TUR-E0722): a `set!` of a
   global holding a `Vec`, `MutableMap`, `Map` or `Set` -- or a struct
   holding one -- is accepted and frees the container it replaces, as a
   closure place frees its closure. Nothing about what a global may hold
   is restricted once this lands.
   - **The global is a place**, as in P6: a row in the place table, a
     count of uses in flight, and a `set!` that frees the old container
     now or parks it until the count returns to zero.
   - **What is counted is every use that can run Turmeric code while it
     holds the old value** -- more than P6 counts, because a container is
     read in more ways than a closure is called:
     - a call that lends the global to a Turmeric function, or to an
       inline-C one that takes a closure;
     - a call through one of its closure elements, `((vec-get g i) x)`;
     - a `let` that binds the global, for the `let`'s scope. The stdlib's
       `vec-set!`, `vec-free`, `vec-drop-last!` and `map-assoc` macros bind
       the container before they evaluate their later arguments, and a
       later argument can reassign the global -- this is the case that made
       P6 refuse instead;
     - a `let`-bound read of one of its closure elements, for that read's
       scope.
     An inline-C container operation that takes no closure runs no
     Turmeric code and is not counted.
   - **Counting only where it can matter.** A global that no function
     reassigns -- it has no `set!`, or only top-level ones, which never run
     inside a call -- needs no count at all, and that is most of them. The
     whole-program pass that already decides each place's drop
     (`cps_place_finalize`) removes their enters and leaves.
   - **Parking a container.** The table parks words and drops them with
     `TUR_CLOSURE_DROP`. A container is parked as a thunk that frees it
     -- `(fn [] (vec-free-o old 4))`, built by the elaborator with the
     container's own drop (`ov_drop_call`) -- which the leave that brings
     the count to zero runs and then drops. The runtime needs no per-kind
     drop.
   - **R1:** what a `set!` stores must be an owner -- a fresh container (a
     constructor, a persistent map or set operation, a function inferred to
     return a fresh one), or a local moved in. `(set! m (map-assoc m k v))`
     is the case this exists for: each version shares nodes with the next
     by count, so freeing the old one is exactly what makes the idiom stop
     leaking.
   - **R2:** the global may be lent and read, not returned, stored or
     captured -- as for a closure place, and through the same walk. An
     explicit free of the global (`(vec-free g)`) becomes `(set! g` *an
     empty one* `)` rather than a refusal, so the next `set!` cannot free
     it twice.
   - **The element drops follow.** With every read of the global counted,
     P2's discard drops (`vec-set!`, `vec-drop-last!`) apply to a global's
     Vec as they do to a local's, and `mutmap-set!` / `mutmap-delete!`
     gain theirs.
   - **The same whole-program rules as P6**: kept in a program with a
     multi-shot construct or not compiled whole, kept for a plain global
     in a program that can start a thread (TUR-W0721), dropped for a
     `^thread-local` one, whose thread's exit then frees its container too.
   - **Done when** TUR-E0722 is gone (retired 2026-12-05: a global no
     place frees leaks what its `set!` replaces, below),
     `errors/owned-global-container-set`
     becomes a leak-checked fixture that reassigns a `Vec` global, a
     persistent `Map` global through `map-assoc` and a struct global, and
     one more fixture has a closure element reassign the very global it
     was called through (parked, then freed).

   **Built 2026-12-01, for elements that own nothing** (`elab_owned.c`,
   "P7"; stdlib/vec.tur's place table gained ops 4 and 5):
   - **Which globals.** A `^mut` global of type `Vec`, `MutableMap`, `Map`
     or `Set` whose elements own nothing -- scalars, `cstr`, plain by-value
     structs, a map's or set's keys scalars (`ov_container_place_kind`) --
     and whose initial value is fresh. It gets a row in P6's place table
     (`Binding.owned_place_kind` says which container). The rest keep
     TUR-E0722, which now says why: closure elements, a struct, an element
     that owns something, an initial value that is not fresh.
   - **The `set!`** binds the new value (ascribed to the global's type, so
     `(mutmap-new)` gets its `K` and `V`), reads the old one, stores, and
     asks the table (`tur-owned-place-state`): 1 frees the old container
     now, with the scope-exit drop's own free call (`ov_drop_form`); 2
     parks a thunk that frees it (`tur-owned-place-park`), which the leave
     that brings the count to zero runs and then drops; 0 keeps it (the
     place does not drop). A parked thunk is tagged in the low bit, so the
     one list holds closures and thunks.
   - **What counts** (`ov_container_place_rewrite_call`, `-_let`): a call
     that passes the global to a Turmeric function (an identity one such as
     `tur-map-kcheck` aside), or to an inline-C one that takes a function,
     or whose later argument is a call; and a stdlib macro's `let` (its
     locals are `__tur_` names) that binds it -- `vec-set!` binds the Vec
     and then evaluates its value. The wrapper is `(do (enter ID) (defer
     (leave ID)) X)`, so the leave runs after X's value, whatever its type,
     and on a `return`. An inline-C operation with plain arguments runs no
     Turmeric code and is not counted. A global with no `set!` anywhere is
     not counted at all: `cps_place_finalize` names id 0 for its enters and
     leaves.
   - **R1**: the stored value is fresh (`ov_fresh`, which knows the
     persistent operations) or a local, which is moved. Another global and
     a parameter are TUR-E0719 (`errors/owned-global-container-set-not-owner`).
   - **R2** (`ov_gp_walk`, every `defn` body and every global's initial
     value): each use of the global lends it -- an argument a callee lends
     (`ov_callee_lends`), through an identity call and the counting
     wrapper, or a stdlib macro's local. Returning it, storing it, binding
     it with a `let` of the program's own, freeing it, or handing it to a
     callee that may keep it is TUR-E0720 once the global is also
     reassigned. Whichever of the use and the `set!` the compiler meets
     second is refused -- each earlier use at its own place, with a note
     at the `set!` (`errors/owned-global-container-not-lent`). A global
     that is never reassigned is not restricted.
   - **Whole-program rules, as P6's**: kept in a program with a multi-shot
     construct or not compiled whole, for a place a use went uncounted
     through (elaborated before its `def`), and for a plain global in a
     program that can start a thread (TUR-W0721, now worded for a
     container, and only for a global that is reassigned). A
     `^thread-local` one frees what a `set!` replaces in any program.
   - **The interpreter** neither counts nor frees; R1 and R2 apply.
   - **Closure elements** (built the same day, after the rest): a `Vec` or
     `MutableMap` global of closures is a place too, and its free runs each
     closure's drop glue (`vec-free-o` bit 2, `mutmap-free-o` bit 0). A
     closure read out of it may be running when the global is reassigned
     -- a handler that installs a new table -- so these count as well: a
     call whose head is a read of an element, `((vec-get g i) x)`, and a
     read handed to code that may call it. A read kept in a `let` of the
     program's own would outlive a free that no count covers, so once the
     global is reassigned it is TUR-E0720: call the element in place
     (`errors/owned-global-closure-elem-let-bound`). The compiler's own
     locals (`__` names, the hidden call head among them) are not refused.
     A persistent `Map` of closures stays TUR-E0722: its versions share
     their entries, and freeing a Map does not free its closures.
     Fixture: `owned-global-closures-dropped` (leak-checked, the same
     output on all three engines; flag off it leaks 1272 B in 30
     allocations): a handler reassigns the very global it was called
     through, then reads its own capture.
   - **The discards on a global's Vec** (built the same day): the closure
     `vec-set!` overwrites and the one `vec-drop-last!` removes from a
     global's Vec go to its place (bit 3 of `vec-set-o!`'s and
     `vec-drop-last-o!`'s `owned`, the place's wire id from bit 8, patched
     on the calls by the R2 walk), which frees them now or parks them while
     a call through the Vec runs -- a handler may put its successor in its
     own slot. A discard makes the place free what it holds as a `set!`
     does, so its uses count and R2 holds even when the global is never
     reassigned; `cps_place_finalize` turns the literal back to 0 for a
     place that keeps (and warns, TUR-W0721, in a program that can start a
     thread). Fixture: `owned-global-closures-discarded` (leak-checked,
     the same output on all three engines; flag off it leaks 120 B in 5
     allocations).
   - **A MutableMap's discards** (built the same day, for a local and a
     global): `mutmap-set!` over an existing key and `mutmap-delete!` --
     and a local's explicit `mutmap-free` -- are retargeted to twins that
     take an `owned` word (`mutmap-set-o!`, `mutmap-delete-o!`,
     `mutmap-free-o`; `ov_retarget_owned`). For a local that owns its
     closures (P2's walk) bit 0 frees the value at once; for a global's
     map, bit 3 hands it to the place, as a Vec's discards do. The
     interpreter keeps the plain operations (it has natives for them and
     frees nothing), and a multi-shot program's colored bodies turn bit 0
     back to 0. Fixture: `owned-mutmap-closures-discarded` (leak-checked,
     the same output on all three engines; flag off it leaks 664 B in 7
     allocations).
   - **A `^thread-local` container's thread exit** (built 2026-12-02): the
     per-thread block's destructor dropped only a closure place's value, so
     a thread's last container leaked. It now frees a container place's
     value by its descriptor (`owned_place_exit_desc`, through the
     program's own `tur-owned-drop-word`), and each container field of a
     struct place (`owned_place_exit_field_desc`); a struct place's closure
     fields and nested parts are still left at thread exit. Fixture:
     `owned-global-thread-local-containers` (leak-checked, the same output
     on both compiled engines -- the interpreter cannot spawn the threads;
     flag off it leaks 3504 B in 118 allocations, and before this the
     threads' last values leaked 1008 B in 34);
     `owned-global-container-kept` keeps only the thread rule's leak.
   - **Not yet**: the TCO caveat P6 has: a counted call in tail position is
     no longer a tail call.
   - Fixtures: `owned-global-container-dropped` (leak-checked, the same
     output on all three engines; flag off it leaks 1688 B in 37
     allocations), `owned-global-container-kept` (known-leak: the thread
     rule, with its warning, and the thread-exit gap),
     `errors/owned-global-container-set` (now a `Map` of closures and a
     struct), `errors/owned-global-container-not-lent`,
     `errors/owned-global-container-set-not-owner`.

   **Designed 2026-12-01, S1 built the same day, S2 on 2026-12-02: a struct
   that holds a container.** The
   idiom it has to serve is a game or app state reassigned every frame and
   handed whole to the code that reads it:

   ```turmeric
   (def ^mut state : State (State (vec-new) 0))
   (defn step [s : &State dt : int] : State
     (State (. @s items) (+ (. @s ticks) dt)))
   (set! state (step (& state) 16))
   (render (& state))
   ```

   (The design first wrote `[s : State]` and `(step state 16)`. That does
   not compile, flag on or off: a struct with a container field is a move
   type, so handing the global itself moves it, and the next use is
   TUR-E0005 -- a moved global is not revived by a `set!` either. The
   language's way to lend a struct is the `&` borrow, so S2 is built on it.)

   - **The place**: a `^mut` global of a by-value struct whose fields are
     plain values or containers a container place may hold (the rules
     above), initialised with its constructor over fresh containers.
   - **The free keeps what the new value shares.** A `set!` frees each
     container field of the old struct that no container field of the new
     struct holds -- a pointer comparison at run time, so `step` handing
     `items` straight back keeps it, and a container moved from one field
     to another is kept too. The rest is the container places' machinery:
     state 1 frees now, 2 parks a thunk, 0 keeps.
   - **R1, statically:** the new value's container fields must each be
     fresh, a local that is moved, or a container field of the global
     itself -- so nothing else holds what the place may later free. The
     value is the constructor written at the `set!`, a local bound to one
     (moved), or a call to a function inferred to rebuild its struct
     parameter that way (`step` above: each container field of its result
     is fresh or a container field of that parameter), with `(& g)` passed
     as that argument.
   - **R2:** a scalar field read is free; a container field read `(. g f)`
     is lent as a container place is; the whole struct lent by reference
     needs that function's parameter inferred not to keep it --
     its container fields only lent, the struct not stored or returned
     except through a rebuild the caller stores straight back into the
     global. Returning the global, binding it or a container field of it
     with a `let` of the program's own, or storing it is TUR-E0720 once it
     is reassigned. Uses count as the container places' do.
   - **Steps.** S1: the place, the identity-checked free, R1 for a
     constructor written at the `set!` or a moved local, and field-only
     uses (the whole struct handed on stays refused, pointing at the
     fields). S2: the two inferences -- a `&T` parameter that is lent,
     and a function that rebuilds the struct from one -- which together
     admit the idiom above. S3: closures in the struct. S4 (added when it
     was built): nested structs of containers. A nested struct
     that owns something stays refused until its own drop is settled.
   - **S1, as built** (`ov_struct_place_def`, `ov_struct_place_rewrite_set`):
     a struct whose fields are plain values and containers whose elements
     own nothing (a container of closures in a struct stays TUR-E0722),
     initialised with its constructor over fresh containers. The struct is
     a unique value, so the `set!` does not bind the old one whole: it
     binds each old container field, and whether the new value holds it
     (`tur-owned-same?`, a word compare), before the store; the free then
     frees the ones let go of, now or from a parked thunk. R1 takes the
     constructor written at the `set!`, its container fields fresh, a
     moved local, or one of the global's own (TUR-E0719 otherwise, naming
     the field). R2: a plain field is read and written freely; a container
     field read is lent and counted like a container place (a constructor
     call is not counted -- it runs no code); handing the whole struct to a
     function, or storing into a container field, is TUR-E0720 once the
     global is reassigned. The interpreter elaborates a constructor's
     arguments into a `let` around it; R1, R2 and the initial value's
     check look through that shape. Fixtures:
     `owned-global-struct-dropped` (leak-checked, the same output on all
     three engines; flag off it leaks 680 B in 21 allocations),
     `errors/owned-global-struct-not-lent`; `errors/owned-global-container-set`'s
     struct case is now a struct holding a Vec of closures.
   - **S2, as built** (`ov_infer_struct_masks`, `ov_struct_place_rebuild_ok`):
     three facts inferred for each function, with its other masks.
     *A `&T` parameter that is lent* (`owned_struct_lend_mask`; T a struct a
     place may have): P5's field walk, once per container field, with the
     struct read through its deref, `(. @s f)`, and handed on only to another
     such parameter (a greatest fixed point, so a recursive call keeps the
     bit). *A rebuild* (`owned_rebuilds`, `owned_rebuild_param`): every
     value the body yields -- through `let`, `do`, `if` and `match`; a
     `return` anywhere refuses it -- is `@s`, or T's constructor whose
     container fields are fresh, a field of that one parameter, or a local
     of a tail `let` bound to either (a fresh one kept nowhere else), each
     at most once; every other use of the parameter lends it. A function
     whose result is all fresh containers is a rebuild with no parameter.
     *The places it may reassign* (`owned_sets_places`, bit `id & 63`): its
     `set!`s and its callees', all of them when it can run code the walk
     cannot see -- a call through a value, a function-typed local or
     `^mut` global, a non-static dispatch, `perform` and the other control
     operators, an inline-C expression, or a callee whose facts are not
     known yet (a forward reference; since 2026-12-03 only one inside a
     cycle, as such a callee is elaborated before its callers).
     R1 takes a call of a rebuild that does not reassign the global, with
     `(& g)` at its parameter; R2 takes `(& g)` handed to a lent parameter,
     or to that rebuild at the `set!` (both calls are counted, so a lent
     function that reassigns the global mid-call frees the old containers
     when it returns). `(& g)` anywhere else, and the struct itself handed
     on (which moves it), are TUR-E0720 once the global is reassigned; any
     other value is TUR-E0719, naming the function and why it is not a
     rebuild. R1 for a constructor now also refuses one container in two
     fields (`(State (. state a) (. state a))`), which S1 let through: the
     next `set!` would have freed it twice.
     The lend fact widens P5 too: a struct local lent with `(& l)` to such
     a parameter is dropped at its scope exit.
     Fixtures: `owned-global-struct-rebuilt` (leak-checked, the same output
     on all three engines; flag off it leaks 792 B in 25 allocations),
     `errors/owned-global-struct-not-rebuilt`, and
     `errors/owned-global-struct-not-lent` (now: the struct itself handed
     on, lent to a function that keeps a container, and a call that is not
     a rebuild).
     Not covered: a `&mut T` parameter (`(set! @s v)` through it would
     store without the free), and a by-value `T` parameter.
     Since 2026-12-06 a `&mut` lend counts as a lend wherever `&` does
     (`ov_ref_kind` in `src/compiler/elab_owned.c`): a `^mut` container
     local, or a `^mut` struct of containers, handed to `(f &mut x)` is still
     dropped at its scope exit (`owned-mut-lent-local-dropped`, leak-checked;
     it leaked before). A `(set! @v w)` through a `&mut (Vec T)` types against
     the borrow's full target and stores the caller's value
     (`borrow-set-deref-container`), but still does not free what it
     replaces: the callee cannot tell an owned local from an alias it must
     not free, so that stays a safe leak.
     Found beside it while probing evaluators over `&Ex` / `&mut Env`, all
     flag-independent: a `&mut` parameter handed on (reborrowed at a `&T`
     slot, lent rather than moved by a call, refused twice in one call --
     `mut-borrow-param-handed-on-refused`), a borrow of a match view binder
     that took the view's address (`borrow-of-match-view-binder-takes-its-address`,
     a miscompile), and a by-value recursive local lent through `&` that was
     never freed (`borrowed-recursive-local-never-dropped`: a body reading a
     borrow skipped mask inference whole; `nonretain_ref_param_mask` now
     answers a `&T` slot). A fresh container handed to a function's own
     recursive call, `(ev (map-assoc env x v) &body)` or `(rec (map-assoc m
     k n) (- n 1))`, leaked every turn: the fresh-argument hoist skips a self
     call (the mask is not final there) and a tail call (a free after the
     call would cost the back edge). Since 2026-12-06 both are freed
     ([self-tail-call-fresh-container-leaks](../archive/self-tail-call-fresh-container-leaks.md)).
     Once the masks are final, `elab_owned_stamp_self_tail_drops` hoists a
     self call that is not a back edge, as it does any other call. A self
     tail call instead makes the parameter loop-owned. A per-parameter flag,
     the one the Option-box loop already carried, is false on the first
     turn (the caller's argument) and true once the loop hands a fresh
     container. A back edge frees the old container while the flag is set,
     and so does every return. A global, or a second argument that may hold
     the container, leaves the old one unfreed: a safe leak.
     An accumulator -- `(if (= n 0) m (build (- n 1) (map-assoc m n n)))`,
     a word count -- returns the parameter on its exit path, so it is no
     lend, and leaked every container but the last. Since 2026-12-06 such a
     parameter is loop-owned too when the result is that container: each
     return frees it only when it is not the word returned, and a caller
     handing such a function a fresh container frees it after the call
     unless the call handed it back
     ([accumulate-and-return-self-tail-call-leaks](../archive/accumulate-and-return-self-tail-call-leaks.md)).
     The fix also showed that a program with a `perform` anywhere lost every
     node stamp the CPS pass's copy of a function body did not carry -- the
     owned facts and the flag-independent `sum_box_drop_after` alike
     ([cps-pass-drops-node-stamps](../archive/cps-pass-drops-node-stamps.md)).
     Such a call given a local frees the result when it is not the local's
     word, by a run-time compare on the drop
     ([owned-result-of-local-argument-leaks](../archive/owned-result-of-local-argument-leaks.md);
     a performing function, a `^mut` local and element-owning containers
     still leak there). A named-let loop over a container parameter --
     `(let loop [i 0 acc 0] .. (vec-get g i) .. (loop ..))` -- lends it
     since 2026-12-06: the loop is a `letrec` lambda that captures the
     parameter and is only called, as a `let`-bound one already was
     (`ov_lam_let_lends`). Before, the capture read as a keep, so neither the
     function nor its caller freed the container
     (`owned-named-let-over-container-param`). Such a loop over a borrowed
     element -- `(let [q (mutmap-get qs k k)] (let loop [i 0 acc 0] ..
     (vec-get q i) ..))` -- is allowed too when its body drops nothing
     through the element's container (was a false TUR-E0720); one whose
     body may is still refused, as is a `let`-bound lambda over the element
     called after its container replaced it
     (`owned-named-let-over-element-read`,
     `errors/owned-named-let-element-read-loop-drops`,
     `errors/owned-let-lambda-element-read-called-after-drop`). A lambda
     that captures nothing is lifted to a file-scope function, and its body
     was never R2-checked, so a read held across a replace inside it read
     freed memory
     ([lifted-lambda-body-never-r2-checked](../archive/lifted-lambda-body-never-r2-checked.md)).
     A plain struct element copied out with `let` and pushed elsewhere is no
     share, so no longer a false TUR-E0719
     (`owned-plain-struct-element-copy-pushed`). A named-let loop's
     accumulator and result are owned since 2026-12-06: the loop is a
     `letrec` lambda that is only called, so it gets a `defn`'s inferred
     facts (`owned_local_fn`), the emitter shifts its loop-owned parameters
     past the env, and a local bound to the loop frees the result unless it
     is the seed local's word
     ([named-let-loop-owned-container-leaks](../archive/named-let-loop-owned-container-leaks.md);
     `owned-named-let-accumulator`). Still leaking, safely: a loop that reads
     its seed local on every pass, and an outer loop whose inner loop reuses
     its name (`owned-named-let-nested-same-name`). A get-or-default local,
     `(let [v (if (map-has? m k) (map-get m k) (vec-new))] ..)`, frees its
     default since 2026-12-06: each fresh leaf sets a flag the scope drop
     runs under, so the element read is left to its container
     ([owned-get-or-default-local-leaks](../archive/owned-get-or-default-local-leaks.md);
     `owned-get-or-default-local`). When the other branch is another local
     of the same `let` -- `a`, or the payload `(unwrap o)` -- that local is
     dropped by its own scope too: its walk follows the `if`'s local as
     itself (`ov_cond_alias_other`), where a fresh branch used to make it an
     escape
     ([owned-get-or-default-arm-local-leaks](../archive/owned-get-or-default-arm-local-leaks.md);
     `owned-get-or-default-arm-local`). Still leaking: the default of an
     element type that owns something, whose local takes no flag drop. The
     payload `?` unwraps is owned since
     2026-12-06: `?` over a typed `Result` / `Option` lowers to a `match`
     whose arm binds the payload, a hand-out, where an `if` over `ok-val`
     left it to nobody
     ([owned-question-payload-leaks](../archive/owned-question-payload-leaks.md);
     `owned-question-payload`). The hand-written form, `(let [r (parse n) ds
     (if (err? r) (return ..) (ok-val r))] ..)`, frees the payload with `r`
     since 2026-12-06: a local bound to an `if` whose branches leave or are
     a call that may hand `r`'s payload back is an alias of `r`, so `r` is
     dropped once `ds` is done with it. And the payload of a FRESH sum,
     `(ok-val (parse n))` / `(unwrap (maybe n))`, is a fresh container:
     `unwrap`, `ok-val` and `err-val` return only their parameter's payload
     (`owned_returns_payload_mask`), so it may be returned, pushed into an
     owner (no longer a false TUR-E0719) or read and freed
     ([owned-ok-val-of-result-leaks](../archive/owned-ok-val-of-result-leaks.md);
     `owned-ok-val-of-result`). That payload read off a fresh sum LOCAL and
     handed out of the function -- `(let [o (maybe n)] (unwrap o))`,
     `(if (ok? r) (ok-val r) (vec-new))`, a payload on every leaf, an early
     `(return (ok-val r))` -- is fresh too since 2026-12-06: the take hands
     the local on whole (`ov_payload_hand_leaf`, now for a carrier sum as
     well, and `ov_every_leaf_hands`), on both engines (the interpreter
     decides the same hand-offs, building no drop)
     ([owned-unwrap-of-local-value-leaks](../archive/owned-unwrap-of-local-value-leaks.md),
     [owned-ok-val-of-result-local-leaks](../archive/owned-ok-val-of-result-local-leaks.md);
     `owned-unwrap-of-local-value`, `owned-ok-val-of-result-local`). Still
     leaking, safely: an owning other payload on the path that takes the
     zero value, and a rename of the local before the take. The take of a local's
     payload, `(when (some? o) (vec-push! out (unwrap o)))`, is a move of
     `o` since 2026-12-06, and an `(Option C)` or carrier sum local moved on
     some paths is dropped on the others (`owned-payload-take-on-a-path`).
     A local bound to a branch is held leaf by leaf since the same day: a
     leaf that may be a parameter or a global's value is refused when the
     local moves into an owner, and a local leaf moves with it -- before,
     that was a use after free
     ([owned-local-bound-to-branch-moved-uaf](../archive/owned-local-bound-to-branch-moved-uaf.md)).
     Such a local handed to the function's value on one path -- `(when (ok?
     r) (return r))`, `(if (ok? r) r (Err ..))`, `(if (some? o) (unwrap o)
     (vec-new))` -- is dropped on the others, and the function returns a
     fresh value (`owned-sum-local-returned-on-a-path`). A `return` of the
     local's payload, `(return (Some (ok-val r)))` in a loop, hands it on
     too, and an early `return` that leaves without a container local the
     value hands out drops it (`owned-sum-payload-returned-from-a-loop`).
     Still leaking, safely: `(unwrap-or (maybe n) (vec-new))`, and
     `(ok-val r)` on one branch beside a fresh container.
     A function whose value wraps a container parameter -- `(Ok spec)`,
     `(if bad (None) (Some v))`, a defdata constructor -- is fresh where its
     argument there is, since 2026-12-06 (`owned_wrap_param_mask`, as
     `owned_sum_param_mask` is for a deep sum or a struct;
     [owned-param-wrapped-in-sum-leaks](../archive/owned-param-wrapped-in-sum-leaks.md),
     `owned-param-wrapped-in-sum`). On a path that does not wrap it, a
     fresh argument is freed by the caller after the call unless the value's
     live constructor holds it (`ov_wrap_guard_drop`, a word compare per
     field, over final facts only; `owned-param-wrapped-in-sum-other-path`,
     2026-12-09). Still leaking, safely: a local handed in and matched in
     place, a value holding the container inside a struct, and a callee in
     a cycle
     ([owned-param-wrapped-in-sum-other-path-leaks](../reported/owned-param-wrapped-in-sum-other-path-leaks.md)).
   - **S3, as built 2026-12-02: closures in the struct.** In a struct place
     -- one that holds a container -- closures may sit beside the
     containers. A struct of closures alone is not a place: its closures
     are the fn-field glue's (closure-stored-beyond-its-let-has-no-owner),
     a `^copy` one is copied freely, and making it a place refused eight
     fixtures that pass today, so it keeps today's behaviour (its `set!`
     is not refused, and the closure it replaces leaks as before). Two
     shapes, each the machinery of an earlier place, per field:
     *A Vec or MutableMap of closures as a field* is a closure container
     place's (P7b): the `set!` frees the old container with its closures;
     a call through an element, `((vec-get (. g f) i) x)`, and an element
     handed to code that may call it are counted; `vec-set!`,
     `vec-drop-last!` and `mutmap-set!` / `mutmap-delete!` hand the closure
     they discard to the place (bit 3 of `owned`); a `let` of the program's
     own that binds an element is TUR-E0720. The checks that asked "does
     this place own closures" now ask it of the field (`ov_gp_closures`,
     `ov_form_closures`), through a macro's `__tur_` alias too, which now
     records the field it names. *A closure field* is a closure place's
     (P6): the `set!` compares each old closure field with the new value's
     (`tur-owned-same?`) and hands the ones let go of to
     `tur-owned-place-replace`, which drops them now or once the uses in
     flight are done; a call through it, `((. g f) x)`, is counted; any
     other use of it -- bound by the program's `let`, handed to a function,
     stored into with `set!` -- is TUR-E0720 once the global is reassigned.
     R1 takes for a closure field a closure the place can own: a lambda, a
     named function, a fresh-closure call, a local (moved), a `defn`
     parameter (consumed, its box owning its env), or one of the global's
     own closure fields, each once (TUR-E0719 otherwise). The initial value
     must be the constructor over fresh closures and containers.
     S2's inference covers closure fields: a lent `&T` parameter may call
     its closure field (calling the handle keeps nothing), and a rebuild's
     closure fields are fresh closures or the parameter's own, each once.
     A rebuild that calls a closure field is not one: the closure may
     reassign the global.
     Found on the way: R2 took a macro's `__tur_` alias of a struct
     place's field for the whole struct, so `vec-set!` and `vec-drop-last!`
     on a field were refused as "hands the whole struct on" (S1); and a
     struct global nesting a struct that holds a container was neither a
     place nor refused, so its `set!` leaked silently -- TUR-E0722 now looks
     through nested by-value structs for a container.
     Fixtures: `owned-global-struct-closures` (leak-checked, the same output
     on all three engines; flag off it leaks 928 B in 17 allocations),
     `errors/owned-global-struct-closure-not-lent`;
     `errors/owned-global-container-set`'s struct case is now a nested
     struct that holds a Vec.
     Not yet: `(set! (. g f) v)` on a closure field (refused; reassign the
     global), a closure field handed to a parameter that only calls it.
   - **S4, as built 2026-12-02: nested structs of containers.** A field of
     a struct place may be a *nested part*: a by-value struct whose fields
     are plain values, containers (whose elements are not closures) and
     nested parts again (`ov_nested_part`). The place's containers are its
     *leaves* -- each container field of the struct or of a nested part,
     by its path of field indices (`ov_struct_leaves`, up to 4 deep), read
     `(. (. (. game player) inv) items)`. Each piece of S1-S3 follows the
     path:
     *The free*: the `set!` binds each old leaf (`__ov_old_cN`) and frees
     the ones no leaf of the new value holds (a word compare against every
     leaf, so a container moved from one path to another is kept).
     *R1* (`ov_sv_arg`, over the constructor tree): a container position is
     fresh, a local (moved), or one of the global's own leaves; a nested
     position is its constructor written there (checked the same way), the
     global's own nested part (claiming every leaf under it), or a local
     (moved). Each of the global's leaves is claimed once. The initial value
     is the constructor tree over fresh containers.
     *R2*: a leaf read is a container place's read -- lent, and counted,
     through the form-level path too (`ov_form_struct_leaf`); a nested part
     read out whole, `(. game player)`, holds the place's containers, so
     binding it, handing it on or storing into it is TUR-E0720 once the
     global is reassigned (a scalar field of one is a copy, read freely).
     *S2*: the `&T` lend inference walks each leaf in *path mode*
     (`OvWalk.spath`: the handle is the read at the path, and a nested part
     holding it read out whole keeps it), so `(show (& game))` lends; a
     rebuild may hand back the parameter's nested parts by their path, or
     rebuild them with their constructors (`ov_rb_ctor_fields`), each leaf
     once -- the interpreter's `let`-bound constructor arguments included.
     Found on the way: a struct field whose type has a closure field is
     stored boxed (closure-struct-field-boxed-reads-as-int), so a global
     whose nested struct holds a closure and a container is neither a place
     nor refused -- its `set!` still leaks silently.
     Fixtures: `owned-global-nested-struct` (leak-checked, the same output
     on all three engines; flag off it leaks 392 B in 14 allocations),
     `errors/owned-global-nested-struct-not-lent`;
     `errors/owned-global-container-set`'s struct case is now a nested
     struct that holds a Vec of closures.
   - **M, as built 2026-12-02: a persistent Map owns its closures.** A
     Map's versions share entries, and a closure carries no count, which
     is why a Map of closures was refused. The HAMT already counts what
     an entry owns when asked to -- bit 1 of the `owned` word for a boxed
     value, bit 2 for an `rc` -- through value ops it calls when a node
     copy duplicates an entry and when an entry is freed. Bit 3 is a
     closure: `hamt.c` keeps a table from the closure word to the number of
     entries holding it (an insert adopts it, a copy retains it, a freed
     entry releases it, the last release drops the closure); the word is
     read back as it is, so no read path changes, and a word the table does
     not know is never dropped. `map-merge` retains what it copies from
     its second map. Only the compiled program sets bit 3: `map-assoc`'s
     `(tur-rc-value? v)` probe folds to 2 for a closure under the flag (to 0
     in the interpreter, which frees nothing). R1: `map-assoc-eq-o` and
     `map-assoc-eq` take their value `^own`. R2: `map-get` is a borrowing
     read like `vec-get` (kept, or used after `map-free`, is TUR-E0720).
     So a Map local of closures (P5) frees them with its last version, and a
     `^mut` global one is a container place: `set!` frees the version it
     replaces, and with it the closures no other version holds; a call
     through a read, `((map-get routes k) x)`, is counted; binding a read
     with the program's own `let` is TUR-E0720 once the global is
     reassigned (the check now looks through the `let` a macro read
     expands to). A struct field may be a Map of closures too (S3).
     Found on the way, flag off: `(map-assoc m k f)` with `f` a function
     parameter did not compile -- the probe's `(& v)` refused the
     `ptr<void>` carrier a function parameter rides
     ([map-assoc-of-fn-param-refused](../archive/map-assoc-of-fn-param-refused.md)).
     Fixtures: `owned-global-map-closures` (leak-checked, the same output
     on all three engines; flag off it leaks 1984 B in 63 allocations),
     `errors/owned-map-closure-not-owned`; `owned-maps-local-dropped-kept`
     no longer lists a Map's closures among its leaks;
     `errors/owned-global-container-set`'s Map case is now a Map of Vecs.
   **N, as built 2026-12-02: a container of containers owns them.** A
   `Vec` or `MutableMap` whose elements are containers -- `(Vec (Vec int))`,
   `(MutableMap int (Vec int))`, deeper, or a `Vec` of `Map`s or `Set`s --
   follows the closure-element rules one level down, for a local and for a
   global alike.
   - **The free, by a descriptor** (`ov_container_desc`; stdlib/vec.tur's
     `tur-owned-drop-word`): one byte per level, the outermost lowest --
     the kind (Vec, MutableMap, Map, Set) and what its elements own (a
     by-value box, a closure, or a container described by the next byte).
     Five levels fit the `owned` word's bits from 24 up. Bit 4 (16) of
     `vec-free-o`, `vec-set-o!`, `vec-drop-last-o!`, `mutmap-free-o`,
     `mutmap-set-o!` and `mutmap-delete-o!` says the elements are
     containers: the free frees each, the discards the one they replace.
     With bit 3 a global's discard goes to the place: op 6 of the place
     table frees it now, or parks a `{word, descriptor}` record tagged 2 in
     the low bits until the count returns to zero. A Map or Set inside is
     freed through its HAMT, which releases what its entries own (closures
     included). `ov_drop_eligible` accepts a Vec or MutableMap whose
     element type has a descriptor, so the scope-exit drop (P1/P5), the
     discards (P2, `ov_elem_patch`) and a container place (P7) all apply,
     and a struct place's field of that type too. A struct local's field
     is freed through the same descriptor, its closures through their glue
     (`ov_field_drop_call`), so an inner container no longer leaks.
   - **R1** (`ov_owning_elem_type`, `ov_own_arg_refusal`): a container
     handed to a `^own` slot -- `vec-push!`, `vec-set!`, `mutmap-set!`,
     `map-assoc` -- must be fresh (`ov_fresh`), taken out (`vec-pop!`, ...)
     or a local, which is moved; a `defn` parameter pushed is consumed. A
     read is TUR-E0719. P4's generic copiers are refused when the call
     makes the element a container.
   - **R2** (`ov_read_container`): a read of a container element borrows.
     It may be lent to a callee that keeps nothing of it -- an inline-C
     frame or an inferred mask, as P1 lends a container (`ov_callee_lends`)
     -- through the `let` a macro wraps a read in (`map-get`), an identity
     call (`tur-map-kcheck`) or the counting wrapper (`ov_borrow_value`).
     Returned, stored, captured or freed (`(vec-free (vec-get g 0))`), or
     used after its container replaced it, is TUR-E0720. P1's walk no
     longer takes a read's result for the handle itself.
   - **A global's reads are counted.** An inner container read out of a
     place and handed to code that may run Turmeric -- a Turmeric callee,
     or an inline-C operation whose later argument is a call, such as
     `(vec-push! (vec-get g 0) (f))` -- and a `let` that binds one (the
     program's or a macro's, `vec-set!`'s `__tur_sv__`) are counted for
     their scope (`ov_form_elem_container_read_place`, also for a read out
     of a read). So a `set!` of the global, or a discard of its elements,
     while a `let` holds a row parks the free, and R2 does not refuse the
     row's later use (`ov_check_let_read`). A `let` whose value picks
     between reads with `if` or `match` is not counted, and is TUR-E0720
     once the global is reassigned. Unlike a closure element, a container
     element bound by the program's own `let` is allowed: a grid's row is
     read that way more often than not.
   - Found on the way, flag off: a `let`-bound `(vec-new)` that only a
     later push into a typed container gives its element type is refused,
     and `(vec-set! g 0 (vec-new))` with it
     ([vec-new-element-type-not-inferred-from-outer-container](../reported/vec-new-element-type-not-inferred-from-outer-container.md)).
   - **A persistent `Map` of containers** (built the same day): its
     versions share entries, so it counts them as it counts closures (M).
     The emitter folds map-assoc's `(tur-rc-value? v)` probe to 6 plus the
     value's descriptor from bit 22 for a container value
     (`elab_owned_value_desc`), which map-assoc turns into bits 3 and 4 of
     `owned` and the descriptor from bit 24; hamt.c's count table keeps the
     descriptor beside the count, and the last release frees the container
     through the program's own `tur-owned-drop-word`, which map-assoc-eq-o
     registers (`tur_hamt_set_container_drop`) before such an insert -- the
     runtime cannot link a program's stdlib. So a `Map` local of `Vec`s is
     dropped with its Vecs, a `^mut` global one is a container place, and a
     `Vec` of such Maps frees through them. `map-get` already borrows. The
     interpreter's probe stays 0. Fixture: `owned-global-map-containers`
     (leak-checked, the same output on all three engines; flag off it leaks
     1568 B in 50 allocations); `errors/owned-global-container-set`'s Map
     case is now a Map of by-value structs.
   - **A Map of plain by-value structs** (built the same day): a wide
     value rides a box the HAMT counts by the map's value ops (bit 1), and
     a read is a copy, so the one reason it was left out was `map-merge`,
     which copied the second map's value words into the result without a
     reference of their own -- the two maps' frees would have released each
     box twice. `tur_hamt_merge` now retains every value it copies by the
     ops its source counts them with (box, `rc` or the closure and container
     count) and stamps those ops on the result. `ov_drop_eligible` takes a
     Map whose values own nothing, so a local is dropped with its boxes and
     a `^mut` global is a container place. A Set's boxed elements stay out
     (set-intersect still copies them). Fixture: `owned-global-map-structs`
     (leak-checked, the same output on all three engines; flag off it leaks
     1400 B in 42 allocations); `errors/owned-global-container-set`'s Map
     case is now a Map of `rc` handles.
   - **A Vec or Map of `rc` handles** (built the same day): a store takes a
     count of its own and a read mints the caller's
     (`own_carry_for_arg` / `own_carry_for_result`), and the frees and
     discards release the slot's count (`vec-free-o` bit 1 through
     `tur-vec-elem-rc?`, the HAMT's rc ops for a Map, which `map-merge` now
     retains by too), so nothing borrows a slot and freeing the container is
     always safe. `ov_drop_eligible` takes them: a local is dropped, a
     `^mut` global is a container place. (A Vec of rc inside another
     container is not described yet -- `tur-owned-drop-word` has no rc bit
     -- so such a nesting keeps today's leak.) Fixture:
     `owned-global-rc-containers` (leak-checked and compiled only -- its
     output is the strong counts the frees bring down; flag off it leaks
     592 B in 19 allocations); `errors/owned-global-container-set`'s
     container case is now a Vec of Options. Found on the way, flag off:
     `@r` on an `rc` read out of a Vec emits invalid C (an unknown payload
     type), even when the local is ascribed `rc<int>`.
   - **A MutableMap of plain by-value structs** (built the same day): each
     value rides a box the carrier bridge mallocs at the store, which only
     the map holds -- a read copies out of it -- and nothing ever freed it,
     flag on or off (`mutmap-free` left them all). Bit 1 of the `-o` twins'
     `owned` frees them: `mutmap-free-o` each value's box, `mutmap-set-o!`
     the box it replaces, `mutmap-delete-o!` the one it removes; and
     `tur-owned-drop-word`'s MutableMap level takes the by-value bit, so a
     Vec of such maps frees through them. The elaborator sets it where the
     value type is boxed (`ov_mm_boxed_vals`, vec-free's own predicate):
     the scope-exit drop and a local's discards (`ov_elem_patch`), and a
     global's discards, which free at once since nothing borrows a box (no
     parking, no place bit). Fixture: `owned-global-mutmap-structs`
     (leak-checked, the same output on all three engines; flag off it leaks
     1808 B in 15 allocations).
   - **Closure containers in a nested part** (S4, built the same day): a
     nested struct may hold a Vec, MutableMap or Map of closures. The checks
     that asked whether a struct field holds closures ask it of the leaf's
     own type (`ov_type_elem_closures`): the form-level counting of a call
     through an element (`ov_form_closures` through `ov_form_struct_leaf`),
     the R2 walk's refusal of a `let`-bound element and its discard patches
     (`ov_gp_closures`), and the `set!`'s free of a leaf with its closures.
     Fixture: `owned-global-nested-closures` (leak-checked, the same output
     on all three engines; flag off it leaks 208 B in 8 allocations): a hook
     that replaces the whole app while it runs.
   - **The silent case refused** (the same day): a nested struct with a
     closure field is stored boxed, its def kept in the field's
     `drop_inner_def` rather than `full_type`, so TUR-E0722's check
     (`ov_struct_holds_owner`) never saw the container in it and the `set!`
     leaked without a word. The check now follows `drop_inner_def`; such a
     global was refused until the boxed field became a nested part (a
     boxed nested part, below).
   - **Argument temporaries** (built 2026-12-02): a fresh container handed
     straight to a callee that only reads it -- `(vec-len (vec-of 1 2 3))`,
     `(total (make 5))`, the map an inner `map-assoc` builds -- had no name,
     so no scope-exit drop, and nothing freed it. After a call is
     elaborated, its arguments typed, `elab_owned_hoist_fresh_args` binds
     the leading run of such arguments (literals may sit among them) to the
     compiler's own `__ov_arg_N` locals around the call and adds each one's
     drop after it -- a container that is drop-eligible, fresh (`ov_fresh`,
     which now looks through an identity call such as `tur-map-kcheck`), and
     lent by the callee (`ov_callee_lends`). Only a leading run, so nothing
     is evaluated in a new order; not when the call's value may be one of
     its arguments (a container result from a callee not known to return a
     fresh one), and not for a `^tailcall` or a self-call, which must stay a
     loop's backedge. A bare `(map-new)` handed straight to `map-assoc`
     leaked until 2026-12-03 (open elements, below). Found on the
     way, flag off: `set-union` dropped every intermediate root but the
     first (one per element of its second set); it now releases each, as
     `set-intersect` does. Fixture: `owned-arg-temporaries-dropped`
     (leak-checked, the same output on all three engines; flag off it leaks
     1704 B in 52 allocations).
   - **Open elements** (built 2026-12-03): a container whose element type
     is a type variable nothing pinned -- the K and V of a `(map-new)` that
     only `map-assoc` reads, the A of a `(set-new)` or `(vec-new)` nothing
     typed went into -- was not drop-eligible, so `(map-assoc (map-new) k
     v)` leaked the empty map on every call and `(let [m (map-new)] ...)`
     leaked it at scope exit. No value of such a type was ever stored, so
     the container owns no element and its drop frees only its storage:
     `ov_drop_eligible` now takes an open element (`ov_open_elem`: a
     `TY_TYVAR` that is not one of the enclosing signature's own variables)
     as owning nothing, for the scope-exit drop and for argument
     temporaries. A signature's own `A` is still left alone: a `(Vec A)` in
     a `[A]` function may be specialized to an element with an owner.
     Fixture: `owned-open-element-containers` (leak-checked, the same output
     on all three engines and flag off).
   - **A `match` on a glued element's read** (built 2026-12-03): under the
     flag, `(match (vec-get v i) (Some p) ...)` over a `(Vec (Option Pos))`
     was refused (TUR-E0720) -- R2 took a `match`'s scrutinee as a keep, so
     the read could neither be matched directly nor through a `let`. A
     glued sum's binders are copies (a pointer-box slot's binder copies the
     struct out of the box; the rest are scalars), so a `match` with no arm
     that binds the whole scrutinee only lends it (`ov_match_lends_glued`,
     in `ov_r2` and in the `let` walk `ov_g_ok`); the order walk still
     refuses a `let`-bound read matched after `vec-set!` replaced its
     element. **Found on the way, flag-independent:** `(vec-set! v 0
     (None))` on a `(Vec (Option int))` was refused ("vec-set-o! arg 3:
     expected (Option int), got Option"): `vec-set!`'s macro binds the value
     in a `let` first, so the bare `(None)` reached the type-variable
     parameter as a local, which the bare-nullary grounding
     (`ng_bare_nullary_ctor`) did not look through. A `let`-bound one is
     grounded now too -- the local, its initializer and the use
     (`ng_bare_nullary_local`). `tur --interpret` read a
     `MutableMap`'s struct or sum value back wrong until 2026-12-06
     ([mutmap-any-value-tag-lost-in-interpreter](../archive/mutmap-any-value-tag-lost-in-interpreter.md)). Fixtures: `owned-glued-sum-read-matched` (leak-checked, the
     same output on all three engines and flag off),
     `errors/owned-glued-sum-read-kept`, and `bare-nullary-ctor-arg-under-tyvar-param`'s
     `vec-set!` cases.
   - **Structs of containers as elements** (built 2026-12-03): a `Vec`,
     `MutableMap` or `Map` whose elements are by-value structs holding containers --
     `(Vec Row)` of `(defstruct Row [n : int items : (Vec int)])`, a struct
     nesting a plain struct, a `Map`, a `(Vec Inner)` or a `(Vec (Vec int))`
     beside its scalars -- owns those containers. The element is the
     container's box holding a copy of the struct, so the struct joins the
     glue registry (`ov_cstruct_elem`): the glue drops each container field
     through `tur-owned-drop-word` with that field's descriptor
     (`elab_owned_glue_struct_field`, emitted by `emit_owned_glue_dispatch`),
     and the container's free, `vec-set!`, `vec-drop-last!`, `mutmap-set!`
     and `mutmap-delete!` run it before freeing the box. A `Map`'s value is
     a box the HAMT counts per entry, as a glued sum's is (descriptor flag
     1), so its versions share it and the last one drops it. As a `^mut` global
     it is a place like any other container, a struct global's field of one
     rides along, and a `^thread-local` one is freed at thread exit. R1: a
     push moves the struct in, so what is pushed must own its containers --
     a constructor over owners (`ov_cstruct_value_refusal` runs R1 on each
     container argument), a local bound to one that no `let` lends a field
     of (`owned_field_lent`), a take, or a call of a function that builds
     one over fresh containers (`owned_rebuilds`; `ov_rb_tail` now looks
     through a `let` whose value is its last binding). R2: a read borrows,
     and so does a container field of it -- `(. (vec-get v i) items)`, also
     as the interpreter hoists it (`ov_hoisted_field_read`), and through
     `map-get`'s macro `let` (`ov_macro_value`) -- so it may be grown in
     place, lent or bound, and a function whose value is one is a read; any
     other field is copied out. A struct local built over owners,
     or taken or built by such a function, drops all its container fields
     at scope exit (`ov_struct_field_drops`'s `whole`). **Found on the way,
     with the flag on:** a `let` alias of a container local, `(let [b a]
     (vec-push! outer b))`, moved only `b`, so `a` stayed usable and read
     the Vec `outer` freed (a use after free), and an alias of a global's
     container was pushed as if the `let` owned it. The alias chain
     (`owned_alias_of`) now covers containers and glued values, and a new
     `owned_init` records every `let` initializer (the old `let_init` holds
     only calls), so the move reaches `a` (TUR-E0005 after) and the
     global's alias is refused (TUR-E0719). A `defn` parameter at the end
     of the chain is consumed, as a pushed parameter is. A take of one
     (`vec-pop!`, ...) hands out its containers, and frees the element's box
     since 2026-12-03 (the takes bullet below). Under `--interpret` a `MutableMap` of them
     read back wrong until 2026-12-06
     ([mutmap-any-value-tag-lost-in-interpreter](../archive/mutmap-any-value-tag-lost-in-interpreter.md)).
     Fixtures: `owned-struct-elements`, `owned-global-struct-elements`,
     `owned-mutmap-struct-elements`, `owned-map-struct-elements`
     (leak-checked; all but the `MutableMap` one the same on all three
     engines and flag off), `errors/owned-struct-element-not-owner`,
     `errors/owned-struct-element-read-kept`,
     `errors/owned-container-alias-moved`.
   - **Structs of closures as elements** (built 2026-12-03): the same,
     for a struct whose fields include boxed closures, beside containers
     or alone -- `(Vec Act)` of `(defstruct Act [n : int items : (Vec int)
     f : (fn [int] int)])`, `(Vec Only)` of `(defstruct Only [g : (fn [int]
     int)])`. Before, the whole local container leaked, flag on or off (the
     element type owned something no drop knew), and a global's `set!` was
     refused. The closure fields are what makes such a struct need drop
     glue, so `ov_cstruct_elem` no longer refuses that; the glue drops a
     closure field with `TUR_CLOSURE_DROP` (`elab_owned_glue_struct_field`
     answers -1 for one), as the struct's own `drop_fnfields_<T>` would.
     R1: each closure argument of the constructor is an owner (a lambda
     written here, a named function, a moved local); a `let` of a closure
     field lends the struct's field (`owned_field_lent`), and a closure
     field of a read is a borrow -- callable in place, refused when pushed
     or used after its element was replaced. A take of one (`vec-pop!`,
     `mutmap-take!`) hands the caller its closures: the base compiler's
     fn-field drop counts such a `let` as fresh
     (`elab_owned_take_hands_over`, in `fnfield_fresh_walk`). Not yet: a
     struct passed whole to a function that keeps it is moved and not
     dropped there (the P5 struct-local gap; one the function only reads is
     lent since 2026-12-03), and `--interpret` crashed calling a closure field
     of a `MutableMap` read until 2026-12-06
     ([mutmap-any-value-tag-lost-in-interpreter](../archive/mutmap-any-value-tag-lost-in-interpreter.md)).
     Fixtures: `owned-closure-struct-elements` (leak-checked, the same
     output on all three engines and flag off), the closure case of
     `owned-mutmap-struct-elements`, `errors/owned-closure-struct-element-refused`.
   - **A take frees the element's box** (built 2026-12-03). A by-value
     element -- a struct, a scalar-payload sum, a glued sum -- is stored in
     a box, and a take used to hand the caller the box with nothing to free
     it: 16-24 bytes per `vec-pop!`, `vec-remove!`, `vec-replace!` or
     `mutmap-take!`, the limitation
     [vec-set-pop-element-box-leak](../archive/vec-set-pop-element-box-leak.md)
     recorded. The carrier word `vec-pop!` (and a carrier instantiation of
     the others) returns is now marked owned
     (`emit_call_takes_boxed_elem`, keyed on the container argument's
     element type, CE_BOX), so the readback that copies the element out
     frees the box -- in a `let`, a generic wrapper's return, a field read
     off `(:: (vec-pop! v) Pos)`, and an effect unit's operand hoist (whose
     binder now takes the mark only when its readback did not consume it).
     The other three free the box in their by-value specializations, once
     the element is copied out: `vec-replace!` and `vec-remove!` thread
     `tur-vec-elem-wide?` to the store or drop over the slot, `mutmap-take!`
     `tur-wide-byval?` to `mutmap-delete-o!` (both 0 where the element is a
     word, and under `--interpret`). A take also counts as a fresh owner of
     a glued sum's payload box (`emit_init_owns_fresh_sum`). Flag off the
     same frees apply; the container itself is still not dropped there. A
     sum nesting a sum, `(Option (Option int))`, is marked too, with a
     second mark saying its box holds the by-value layout, so the bridge
     reads it with the plain deref rather than a builder's nested readback
     ([take-of-nested-sum-element-box-leaks](../archive/take-of-nested-sum-element-box-leaks.md),
     fixed 2026-12-16; fixture `owned-take-nested-sum-element`). Not yet: an
     element built erased because an unannotated Vec fixes its type late
     ([unannotated-vec-late-fixed-ctor-elements-leak](../reported/unannotated-vec-late-fixed-ctor-elements-leak.md)).
     Fixtures: `owned-take-element-box-freed` (leak-checked, the same output
     on all three engines and flag off), `owned-mutmap-take-box-freed`
     (leak-checked, compiled only).
   - **A callee defined after its caller** (built 2026-12-03). Every lend
     fact above -- `owned_struct_lend_mask`, the container lend masks,
     returns-read -- is inferred from the callee's body, which its pass-1
     forward declaration does not carry. A caller elaborated first therefore
     took a `Vec`, `Map` or struct local it only lent for moved, and nobody
     freed it (56 bytes for a `(Vec int)` of two), and moved a struct global
     out of itself (TUR-E0005 at the next read). Under the flag,
     `fwd_gen_order` now orders a defn with a parameter of an owning type --
     a container, or a `defstruct`/`defdata` of the unit (or an imported
     one, `elab_owned_def_needs_order`) that reaches one or holds a closure
     -- like a lossy one: its callers wait for it, as they already do for a
     by-value recursive ADT parameter. A cycle cannot be ordered; its first
     member sees the others' forward declarations. There a scope-drop walk
     takes a local handed to a callee not inferred yet for lent, and records
     the lend with the drop (`ov_tent_take`); once every body is inferred,
     `elab_owned_resolve_tentative_lends` (beside the base compiler's
     `elab_adt_lend_resolve_pending`) checks it against the callee's final
     facts and empties the drop of one the callee keeps -- the move it was
     before. Not yet: a struct global handed to such a callee is still moved
     (TUR-E0005 at the next use), and a function's own parameter masks are
     inferred against the forward declaration, so a parameter it hands to a
     later cycle member reads as kept. Also: a `set!` of a global without
     `^mut` gets the base error naming the fix again, where TUR-E0722 had
     answered first with a reason about leaking. Fixtures:
     `owned-forward-callee-lends`, `owned-forward-callee-cycle` (both
     leak-checked, the same output on all three engines),
     `errors/owned-global-set-not-mut`.
   - **Three more struct-local and argument shapes freed** (built
     2026-12-03), each a leak with or without the flag before:
     - *A struct local nesting a struct of containers*, `(let [o (Outer k
       (State k (vec-of 1 2)))] ...)`. Only a direct container field was
       dropped; the scope drop now takes every inline leaf of depth two or
       more the constructor tree hands a fresh container
       (`ov_struct_nested_drops`, through the effect unit's operand hoist
       at each level), with the path walk P7 S4 runs for a parameter. A
       nested part handed whole to a parameter the callee lends, `(show (.
       o inner))`, lends the container with it -- in a caller's walk and in
       the callee's own lend inference. A boxed part is left to its glue.
     - *A container handed back*. A parameter a function only lends or
       returns -- the builder `(defn add [v x] (do (vec-push! v x) v))` --
       is `owned_vec_returns_param_mask`, read only by the scope walk,
       which takes the call's value for the handle: `(add (add w 1) k)` as a
       statement, or `(vec-len (same w))`, lends `w`. A container-valued
       argument a callee lends (or hands back) may be the handle when the
       call's own value is discarded or a plain scalar -- not a closure or
       container read out through it, which R2 does not follow. The global
       place walk does not read the new mask: an alias of a global returned
       that way would outlive a `set!`.
     - *A fresh struct argument*, `(rs (S 1 (vec-of 9)))` to a parameter in
       `owned_struct_lend_mask`: `elab_owned_hoist_fresh_args` binds it as
       it binds a fresh container and frees the fields it was handed fresh
       containers for, once the call returns.
     Not yet: a builder's result returned out of the local's scope (the
     local is kept, and its container leaks as before); a nested part
     bound to a `let` or captured.
     Fixtures: `owned-nested-struct-local-dropped`,
     `owned-returns-param-lent`, `owned-fresh-struct-arg-freed` (all
     leak-checked, the same output on all three engines and flag off).
   - **A struct built over a local, and a struct handed back by value**
     (built 2026-12-04):
     - *A constructor over a local*, `(rs (S 3 v))` to a parameter in
       `owned_struct_lend_mask`: the struct is a temporary the call lends,
       so the scope walk lends whatever it holds of the handle -- a
       container local, a field read of a struct local, a struct local
       whole, through nested constructors and the fresh-argument hoist
       above (`ov_ctor_lends`; a callee defined below takes it
       tentatively). A function that does it lends its own parameter.
     - *A by-value rebuild*. Rebuild inference (`ov_infer_rebuild`) took
       its source only as a `&T` parameter, `@s` and `(. @s f)`; a by-value
       parameter of the result's struct type is one now, handed back whole
       (the builder `(do (vec-push! (. s items) x) s)`) or rebuilt over
       `(. s f)`. A struct local built by such a call over a struct that
       owns every container it holds (a constructor over fresh ones, a
       rebuild over fresh ones alone, or another such call) owns them too
       (`ov_struct_whole_fresh`): `(inv-add (inv-add (inv-new) 1 5) 2 7)`.
       Pushing one into a container is an owner moving in, as for the
       struct `inv-new` made.
     - *A struct place updated by value*, `(set! world (step world))` with
       `[w : World]` a by-value rebuild source: inside the place's own
       `set!` the global is lent to that parameter (no TUR-E0005), and R1
       and the place walk accept it as they accept `(& world)` to a `&World`
       one. Anywhere else -- a `let` of `(step world)`, a nested `(step
       (step world))` -- it is still refused (TUR-E0720 / TUR-E0719).
     - *A pipeline `let`*, `(let [src (vec-of ...) toks (lex src) h
       (histogram toks)] ...)`: a container-typed call whose value is kept
       may be handing the handle back, so the walk kept every stage but the
       last. A function that returns a container it built on every path
       (`owned_vec_returns_fresh`) cannot, so each stage is lent and
       dropped.
     - *A struct handed on whole*. A function whose value is a builder
       chain, `(inv-tag (inv-add (inv-new) ...) "x")`, is a fresh rebuild
       (`ov_rb_tail` takes another rebuild's call: fresh, or over its
       by-value source). A struct local built fresh that hands its whole
       struct to exactly one value -- a later binding's rebuild chain, the
       `let`'s own value, an `if` whose arms do -- and lends its
       containers everywhere else passes them on (`ov_struct_whole_xfer`,
       `Binding.owned_whole_xfer`): the shadowing style `(let [s (new) s
       (add s 1) s (add s 2)] ...)` drops the last `s`, a function ending
       in it is a fresh rebuild, and a `let` whose value it is may be
       pushed into an owner. The flag is computed on the interpreter too
       (no drops), so R1 answers the same there. A later binding of the
       same `let` bound to a struct local's field, `(let [s (make) xs (.
       s items)] ...)`, is followed as the field (a nested `let`'s
       already was). A persistent Map field leaves its old version behind
       at each `map-assoc` step, so the hand-off frees what the old binding
       holds and the new one does not (`ov_xfer_leftover_drops`, one
       `tur-owned-same?` test per container field).
     - *A struct place built by a function*, `(def ^mut world
       (world-new))`: the initializer may be a static call of a fresh
       rebuild when every field the struct holds is one a rebuild covers --
       a container, a closure, a nullable container, a sum of containers,
       or a nested struct of those, but not an rc handle or a glued sum
       (`ov_struct_init_rebuilt`). The interpreter skips the place `set!`
       rewrite, so it now names the place as the target of its own plain
       `set!` too, and `(set! world (spawn world ...))` lends the global
       there as well (it read as moved, TUR-E0005). Found on the way, flag
       off: a `defer` thunk capturing two shadowed bindings of one name (the
       shadowing style above) declared two env members of that name, a cc
       error; the members are named `s`, `s_d1`, ... now
       (`defer_env_field_name`, `src/compiler/emit_core.c`).
     - *What a rebuild leaves behind*. A rebuild whose source nothing
       keeps -- a struct local handed on as the `let`'s own value, or a
       fresh struct built right in the call, `(spawn (spawn (world-new) 1)
       2)`, in a `let` binding, a `let`'s value or a function's value --
       becomes `(let [t SRC r CALL[t]] r <drops>)`, the drops freeing each
       container of `t` that `r` does not hold, as the hand-off's leftover
       drops do (`ov_rebuild_leftovers`; not a `^tailcall` or a call to the
       function being defined, which the drops would take out of tail
       position).
     - *Discards through a field*. `vec-set!`, `vec-drop-last!`,
       `mutmap-set!` over a key and `mutmap-delete!` on a struct local's
       container field -- `(. s xs)` or a `let` alias of it -- free what
       they replace, as on a container local (`ov_field_elem_patch`), when
       the field walk proved the struct owns the field or the struct is
       handed on whole. R2 already refuses a read used after one.
     - *A reference to an element*. `(weight (& (vec-get (. @g players)
       i)))` -- a `&T` of a struct element handed to a function that only
       reads that parameter (`owned_struct_lend_mask`, as for `(& p)` of a
       struct local) -- is a lend in R2, not TUR-E0720. Found on the way,
       flag off: `&` of such a read took the address of the element's
       carrier word, not the box it points to, so the callee read the word
       as the struct (`borrow-of-container-element`; the emitter now casts
       the word, `emit_borrow_of_boxed_word`).
     - *A `^mut` container local reassigned* (2026-12-04). A `^mut` Vec,
       MutableMap, Map or Set local (`ov_mut_set_type`) may take a `set!`
       of a fresh owner: the walk
       (`mut_set_ok`) records each `(set! v NEW)` reached with no alias of
       `v` live and no explicit free before it, and each becomes `(let
       [__ov_mut_old v] (set! v NEW) DROP(__ov_mut_old))`
       (`ov_mut_set_patch`) -- NEW is computed while the old container is
       alive, and being fresh is never it. The scope drop frees the last;
       a `let` that hands the local on as its value patches the `set!`s and
       yields a fresh container, so `(set! m (map-assoc m k x))` in a loop
       followed by `m` makes the function a fresh source. A fresh local of
       an inner `let` handed over as that `let`'s last act, the double
       buffer `(let [nx (step cur)] (set! cur nx))`, is a fresh value too
       (`ov_note_set_from_local`, decided while the inner `let` is and
       recorded per `set!` node). A `set!` beside an explicit free or a
       lend still tentative frees nothing and no drop is added, as before.
       Elements that own something (a closure, a container, a boxed sum, a
       struct of containers) were left out at first, as a read of one could
       dangle; since the same day they are in too (see "Owning elements of a
       `^mut` container" below). A `^mut` struct
       local of such containers (`ov_mut_struct_type`: the other fields own
       nothing), built fresh, takes a `set!` of a fresh struct or of a
       rebuild over itself (`ov_mut_set_accept`, the rebuild's source
       exempt as in the hand-off) when every container field's walk allows
       it (`ov_mut_struct_local`); the patch frees each container of the
       old struct the new one does not hold, by the hand-off's word compare
       (`ov_leftover_drops`, run at the `set!`), and the scope drops the
       last struct's, or hands it on whole (owned_whole_xfer) when it is
       the `let`'s value. A `set!` inside the scope's value itself -- a
       nested `let`'s body, the value's `if` arm -- freed the old value
       twice until 2026-12-05: the scope drop was pushed before the value
       ran and copied the old value then. `emit_do_value` now pushes such a
       drop after the value (`emit_do_value_sets_drop_capture`; archived
       as [owned-mut-local-set-in-scope-value](../archive/owned-mut-local-set-in-scope-value.md),
       fixture `owned-mut-local-set-in-scope-value`).
     - *Early returns* (2026-12-04, a use after free). A function returned a
       fresh container (owned_vec_returns_fresh) when its body's value was
       one, whatever its `return`s handed back: `(if c (return gv) nil)
       (vec-new)` let the caller free the global `gv`. Every `return` value
       must now be fresh too (`ov_vret_visit`), as `owned_returns_fresh_fn`
       already required of closures -- or the `let`'s own fresh local, `(let
       [v (vec-new)] (when c (return v)) ... v)`, whose walk takes `(return
       v)` as handing it out (`ret_free`, `ov_local_returned_fresh`).
       Fixture `owned-early-return-fresh`.
     - *An optional container or a sum of containers, local or matched*
       (2026-12-04). `(let [o (maybe-vec 3)] (match o (Some v) (vec-len v)
       None 0))` leaked the Vec, and so did `(match (parse 2) (Ok v) ...)`
       on a `(Result (Vec int) cstr)`: only globals of these types were
       owned. A local of an `(Option C)` or of a carrier sum whose fields are
       plain values, inline plain structs and containers
       (`ov_csum_local_type`; a closure field or a box is left alone) is now
       dropped at scope exit by the global place's free
       (`ov_optc_free_named`, `ov_csum_free_named`; a defdata node is
       released with it) when its value is fresh and the walk keeps it in
       the `let` -- each match arm's binders are the handle, as for a
       parameter. Fresh is `None`, `(Some C)` of a fresh container or of the
       `let`'s own fresh local handed nowhere else (`ov_let_leaves_fresh`),
       or a call of a function that returns one on every path
       (`owned_returns_fresh_sum`, now inferred for an optional container
       too). A `match` on such a call binds it to a `let` of its own
       (`elab_owned_hoist_fresh_scrutinee`), and a `match` whose arms hand
       out its container binder, `(match (maybe-vec n) (Some v) v None
       (vec-new))`, is a fresh container itself (`ov_fresh`). Not added over
       a backedge in tail position (`ov_has_backedge`): the emitter keeps a
       loop's jump through drop glue only when the dropped local is not
       matched (`tco_drop_use_ok`), so a self-recursive arm keeps its
       constant stack and leaks as before. Under the flag this also frees
       the let-bound node of
       [sum-with-container-arm-node-never-freed](../reported/sum-with-container-arm-node-never-freed.md).
       Fixture `owned-sum-container-local`.
       Found on the way: in a unit that declares an effect, a constructor's
       arguments are bound ahead of it (`__ctlhoist`), and the rebuild
       leftovers of `(spawn (World (vec-new) (map-new) 0) 1 "a")` missed
       that shape; `ov_rebuild_leftovers` takes it now.
     - *A nested `let`* (2026-12-04). A struct handed on to a binding of a
       nested `let`, `(let [s (make)] (let [t (add s 1)] ...))`, was neither
       dropped nor handed on: the inner `let` settled `t` before the outer
       one knew `s` hands its struct on. Under the flag, a `let` whose whole
       body is another `let` is elaborated as the one `let` of both binding
       vectors (`elab_let`; at most 24 binding forms between them) -- the
       same scopes in the same order, ending at the same place -- so it is
       decided as `(let [s (make) t (add s 1)] ...)` is. Fixture
       `owned-nested-let-handoff`.
     - *A hand-off on one arm* (2026-12-04). A tokenizer's `(let [out
       (vec-new) ...] ... (if bad (Err "bad char") (Ok out)))` leaked `out`
       on both paths: the walk saw `(Ok out)` keep it, so there was no drop,
       and the value was not fresh, so its caller's `match` did not free it
       either. The let's value is now read by its leaves -- through `do`s,
       both arms of each `if` and the arms of an exhaustive `match`
       (`ov_leaves`). When some leaves hand the local to a constructor and
       the others do not, each of the others drops it after its own value,
       the same glue the scope drop would add (`ov_cond_handoff`). The walk is the plain drop's with the handing
       arguments exempt, so anything else that keeps the local refuses. A
       constructor taking the same local twice is refused: that would be two
       owners. The value is then fresh (`ov_let_leaves_fresh`, shared by the
       optional container and the carrier sum), so `(match (lex s) (Ok toks)
       ...)` frees the tokens. A fresh `(Option C)` or carrier sum passed
       straight to a parameter the callee lends, payload and all
       (`owned_payload_nonretain_mask`), is freed after the call too, as a
       fresh container argument already was (`elab_owned_hoist_fresh_args`):
       `(use-res (lex s))`. Fixture `owned-cond-handoff`.
     - *A Result of a struct of containers* (2026-12-04). A parser's `(if
       bad (Err "neg") (Ok (Parsed out n)))` hands `out` through a nested
       constructor. Its leaves now see a struct of containers built over a
       local, one level down (`ov_struct_depth1_containers`, in
       `ov_hand_leaves` and `ov_let_leaves_fresh`), so `out` is dropped
       after the `Err` leaf and the `Result` is fresh. A local or `match`
       scrutinee of such a sum -- `(Result Parsed E)`, `(Option Parsed)`, the
       struct inline or in the `Option`/`Result` pointer box -- frees the
       struct's containers at scope exit (`ov_csum_local_cstruct`). The box
       stays the base compiler's (`boxed_struct_payload_walk`): the local's
       free leaves it alone, the base escape walk reads an owned drop of the
       same local as a read (`vsp_box_binding_escapes`), and its fresh-sum
       inference skips the drop trailing a leaf (`fresh_do_value`). 56 KB of
       leaks over 1000 parses went to 0. Fixture
       `owned-result-struct-handoff`.
     - *A parameter given to a struct field* (2026-12-04). An event registry's
       `(defn register! [name : cstr f : (fn [int] int)] (vec-push! handlers
       (Handler name f)))` was refused (TUR-E0719: "it is a parameter, which
       the caller still owns"), with or without `^own f`, though `(vec-push!
       fs f)` straight into a Vec of closures was accepted. A defn's own
       parameter given to a closure or container field of the struct moved
       into an owner is now consumed the same way (P4): its callers owe it an
       owner, so `(register! "copy" (.run (vec-get handlers 0)))` is refused
       at that call instead, and the field's `{ env, fn }` box takes the env
       over, so the Vec's drop frees it. Fixture
       `owned-struct-param-fields` (440 B leaked flag off, 0 on).
     - *A match arm takes a container its scrutinee binds* (2026-12-04).
       `(match (parse k) (Ok p) (.toks p) (Err e) (vec-new))` handed out
       `toks`, but its caller did not take the value for fresh, so it
       leaked; `(Ok p) (vec-push! kept (.toks p))` was refused (TUR-E0719).
       The scrutinee's scope (a `let` local, or the one
       `elab_owned_hoist_fresh_scrutinee` binds) now takes the hand-off
       (`ov_take_handoff`): a leaf of an arm that takes nothing drops the
       whole scrutinee after its value, and a leaf of an arm that takes a
       container -- the binder itself, `(Some v) v`, a container field of a
       struct binder as the arm's value (through `do` and `if`), or one R1
       moved into an owner in a statement of the arm's top-level `do`
       (`ov_binder_field_take`, which moves the binder) -- frees the
       struct's other containers. The match's value is then fresh
       (`ov_arm_value_fresh`); the interpreter runs the same check
       (`ov_take_check`), so all three engines accept the same programs.
       Fixture `owned-match-take` (113 KB leaked flag off, 0 on).
     - *A lambda over a container local* (2026-12-04). Any capture of a
       container local counted as an escape, so the container leaked. Now:
       - A lambda only called while the scope lasts -- an argument to a
         parameter the callee only calls (`nonretain_param_mask`,
         `^borrow`), or a local whose every use is a call or such an
         argument -- lends what it captures, and the scope drops it
         (`ov_lam_lends`). Fixture `owned-lambda-capture-lend` (848 B leaked
         flag off, 0 on).
       - A container local that one lambda captures and takes out of its
         `let` -- a factory's `(let [v (vec-new)] (fn [x : int] : int (do
         (vec-push! v x) (vec-len v))))` -- is owned by the lambda's env:
         the env's drop glue frees it by its descriptor
         (`tur-owned-drop-word`), as it frees a closure it owns
         (`ov_env_takes`, `Binding.owned_env_container`). The lambda must be
         its only holder (nothing else in the `let` names the local, and the
         lambda is made once: not under a loop, a `defer` or another lambda)
         and its body only lends it. The closure is then freed wherever the
         base compiler frees one: a local, a Vec of closures, a struct field,
         a closure global's `set!`. A program that can resume a continuation
         twice frees nothing there (`cps_owned_drops_kept`), as its colored
         bodies keep no drops. Fixture `owned-lambda-capture-env-owned`
         (1344 B leaked flag off, 0 on).
       - A function that returns a lambda over its container parameter, which
         the lambda only lends -- `(defn make-sum [xs : (Vec int)] : (fn [int]
         int) (fn [x : int] : int (+ x (vec-len xs))))` -- records it
         (`owned_result_views_mask`). A caller whose closure is only called
         in the container's scope (the same rule as for a lambda written
         there) still lends the container (`ov_view_call_lends`). Fixture
         `owned-lambda-param-view` (336 B leaked flag off, 0 on).
       - A lambda that hands a container, closure or struct of them it
         captures to an owner -- `(fn [x : int] : int (do (vec-push! outer
         v) x))` -- hands the same value over on every call, and its two
         holders freed it twice, with or without the flag. Under the flag it
         is refused, TUR-E0719 (`elab_owned_check_capture_moves`); a lambda
         may move its own parameters and what it builds. Fixture
         `errors/owned-lambda-capture-moved`.
       - A fresh container written straight into such a call --
         `(let [s (make-sum (vec-of 1 2 3))] ...)` -- is bound first to a
         hidden local of the same `let` (`elab_owned_view_arg_hoist`; the
         arguments before it keep their order), which the `let` then drops as
         above. Fixture `owned-lambda-param-view-fresh` (768 B leaked flag
         off, 0 on).
       - A factory that fills or reads its container before the lambda --
         `(vec-push! xs n)`, then `(fn [] ... xs ...)` -- still hands it to
         the env when the elements own nothing: the uses before the lambda
         only lend it (`ov_env_takes`). The base compiler's fresh-closure
         rule now also reads a `do` of statements down to the lambda at its
         end (`returns_fresh_closure`; base fixture
         `fresh-closure-after-statements`), so the caller frees that env.
         Fixture `owned-lambda-capture-env-owned-pre` (728 B leaked flag
         off, 0 on). Checking that rule turned up a base miscompile, a
         `(return f)` of a function value before a tail lambda
         ([return-of-fn-value-calls-the-tail-lambda](../archive/return-of-fn-value-calls-the-tail-lambda.md)),
         fixed beside it.
       - The capture-move refusal turns down two base fixtures in a
         forced-on run, both rightly: `closure-word-into-void-pointer-slot`
         returns a lambda that `set!`s a captured closure into a closure
         global (a second call stores it again, and the `set!` frees the one
         the global holds), and `fn-param-set-into-fn-global`'s `g` does the
         same, called once (the rule does not count calls).
       - A closure a function returns through another factory's call --
         `(defn make-sum2 [xs : (Vec int)] : (fn [int] int) (make-sum xs))`
         -- is fresh as well: the base compiler's rule now takes a tail call
         of a function it already knows returns a fresh closure (base fixture
         `fresh-closure-from-factory-call`, 176 B leaked before), so the
         caller frees that env too.
       Still open: a `^mut` cell a factory's lambda captures
       after a statement the base compiler cannot prove pure -- a
       `(vec-push! xs n)` before the lambda, a `set!` of the cell -- has no
       owner, 8 B a call (`fnfield_decide_cell_single` wants pure statements,
       so that a multi-shot resume cannot build two envs over one cell); and
       the interpreter frees no closure env, so not what it holds.
     - *A factory's closure in a caller that performs* (2026-12-04). A
       colored caller's `let` has no scope exit, so a factory call's env is
       reaped at the outermost DK entry's exit instead
       (`cps_fresh_call_env_freeable`). That check used the plain escape
       walk, which reads any `perform` as an escape, so `(let [f (make-shift
       n)] (perform (Log "hi")) (f 10))` leaked the env, 24 B a call, flag
       off as on. The reap runs after every resume the entry sees, so it now
       asks the walk the lambda-`let` reap asks, where a `perform` is not an
       escape (`closure_let_binding_escapes_reaped`). Base fixture
       `cps-factory-closure-before-perform` (128 B leaked before).
     - *An early `return` that hands a container local over*
       (2026-12-04). `(when found (return (Some out)))` kept `out` from every
       drop: the walk read the `return` as an escape, and the pending drop a
       `return` runs is skipped only for a drop whose root the emitter reads
       (`drop_glue_moved_by_return`), which a container's two-argument free
       is not. Now a `return` whose value is the local, or a constructor
       holding it once -- directly, or as a field of a struct of containers
       it builds, `(return (Some (Found out n)))` -- hands it to the
       function's value (`ov_ret_hands`). The `let` keeps its scope drop for
       every other path; the `return` records the local
       (`return_.owned_hands`), and that exit skips the drop, compiled and
       interpreted alike (`drop_glue_handed_by_return`). It works beside a
       one-arm hand-off too (`ov_cond_handoff`, `ov_let_leaves_fresh`). A
       function returning an optional container or a carrier sum may now
       have `return`s, each fresh or such a hand-off, and still be fresh to
       its caller, which drops what it gets back. A lambda's `return` hands
       nothing of the scope around it, and a local whose scope lend is still
       tentative (a callee not yet checked) keeps the old behaviour. Fixture
       `owned-early-return-handoff` (1168 B leaked flag off, 0 on).
     - *Early `return`s that leave without the local* (2026-12-04). A
       builder whose value hands its local on at every leaf, `(Ok out)`,
       and whose early exits do not -- `(when bad (return (Err i)))`, a `?`
       in the body -- leaked the local on those exits. Neither a scope drop
       nor a one-arm hand-off fits: the value path hands it on, and there
       is no leaf without it to drop at. Each such `return` now drops the
       local as it leaves, after its value is computed (the value becomes
       `(do DROP X)`, `ov_ret_drops`). The walk for the function's own
       freshness reads that drop as the local's own, not a free
       (`ov_is_ret_drop`), so the caller still drops what it gets back. A
       `^mut` local may be reassigned fresh containers on the way: each
       `set!` frees what it replaces (`ov_mut_set_patch`), the leaf walks of
       the function's freshness take such a `set!` as the value-local walk
       already did, and the `return` drops the one container left. Not a
       local passed on in a self tail call, one moved and re-made, or one
       whose `set!` stores a container it does not own (that keeps the old
       behaviour, a leak). Two locals a `return` leaves without get a layer
       each, `(do D1 (do D2 X))`, and each local's walk looks through the
       other's (`ov_ret_drop_inner`). Found beside it: a match on a call
       whose fresh argument the owned pass hoists, `(match (build-index
       (vec-of 5 7)) (Ok ix) ...)`, freed the `Ok` struct's containers but
       not its 16 B box -- the base compiler frees that box only for a call
       it recognises, and the hoist wraps the call in a `let`
       (`emit_unhoist_owned_args` now looks through it). Fixture
       `owned-ret-drops` (the shapes the old compiler accepts leaked 1016 B
       before, 0 now; 3944 B flag off).
     - *A vector whose first element is `(None)`* (2026-12-04, base). The
       probe for the bullet above, over a `(Vec (Option int))`, found
       `(vec-of (None) (Some 3))` typed `(Vec Option)` -- refused by the
       parameter, and an ICE in an unannotated `let` -- because an unpinned
       nullary constructor was the bare sum. It is the sum open in its
       parameters now, which the grounding the open-container locals use
       already handles; see
       [vec-of-bare-nullary-ctor](../archive/vec-of-bare-nullary-ctor.md).
       Under the flag such a vector is an owned container like any other
       (`owned-vec-of-bare-nullary-ctor`). **Not covered:** a vector whose
       element stays an open sum to the end -- `(vec-of (none) (none))`,
       `(vec-of (Err "x") (Err "y"))` -- is not dropped (ov_drop_eligible
       has no answer for a carrier sum element; its storage and element
       boxes leak as they do without the flag). Freeing the boxes needs the
       reads of such an element to borrow, as a glued sum's do.
     - *A nested `let` after other forms* (2026-12-04). `(let [s (make)]
       (log 1) (let [t (add s 1)] ...))` leaked `s`: the merge that lets the
       walk see an inner `let`'s use of an outer local took only a body that
       was the inner `let` alone. It now takes up to four statements before
       it, each bound to a hidden local of the merged `let` in its place
       (`(do STMT 0)`), so they still run first and in order -- when an inner
       binding names an outer local, the one case the merge changes. A
       statement that holds a `defer`, or calls a macro other than `when`,
       `unless` and `cond`, keeps the two `let`s apart: in a binding's init
       the `defer` would fire at the end of that init. Fixture
       `owned-nested-let-after-statements` (840 B leaked flag off, 0 on).
     - *A `return` in a later binding's init* (2026-12-04). `(let [v
       (vec-of 1 2) n (? (parse s))] ...)` leaked `v` on the `Err` path: the
       scope drops are noted for early exits only once the body runs, and an
       init comes before it. Each `return` in a later init (not a lambda's
       own) now runs the drops of the locals bound before it
       (`return_.owed_drops`, `ov_owe_init_returns`), after its value is
       computed, except a `return` that hands one over; a drop left
       tentative by a forward callee is emptied in place, for those copies
       too. A struct handed whole to a later binding owns its containers
       until that binding's init, so a `return` in between drops each of
       them (`ov_owe_xfer_returns`); after it, the successor's drops and what
       the struct left behind. So the merge above also takes a statement
       that may `return` or `?`. The base compiler had the same gap for a
       `ref` cell, 8 B a call, closed beside it
       ([return-in-let-init-skips-earlier-drops](../archive/return-in-let-init-skips-earlier-drops.md)).
       Fixture `owned-return-in-later-init` (2056 B leaked before, 0 now;
       4344 B flag off).
     - *A fresh argument a callee may hand back* (2026-12-04). `(vec-len
       (unwrap (maybe 5)))`, `(vec-len (add (vec-of 1) 2))`, `(let [v
       (take-it (maybe 7))] ...)` leaked: the callee may return its argument
       (or, for an optional container, its payload), so the call could not
       free it once it returned, and nothing else named it. The returns-param
       inference (`owned_vec_returns_param_mask`) now also marks a parameter
       of an optional container whose payload is the result, and of a sum
       over a type variable whose payload is (`unwrap`). Written into a call
       that lends the result, the fresh argument is bound to a local of that
       call and freed after it (`ov_nested_fresh_arg`); bound by a `let`, it
       is bound first to a hidden local of the same `let`
       (`elab_owned_returns_arg_hoist`), and the binding of the call is that
       local for the scope walk (`ov_returns_call_alias`), so it is dropped
       once nothing keeps the binding -- a binding handed out keeps it, as
       for any local. Fixture `owned-returns-param-fresh-arg` (536 B leaked
       before, 0 now; the same flag off).
     - *A `Result` or `Option` of a struct a builder call makes*
       (2026-12-04). `(Ok (inv-add s n "z"))`, `(Some (inv-add (inv-new) k
       "x"))`: the sum was not fresh to its caller, so neither side freed the
       struct's containers. A constructor of a carrier sum with one struct
       argument is now fresh when that argument is a fresh struct
       (`ov_csum_arg_cstruct_fresh`, `ov_struct_whole_fresh`); a struct local
       handed to it whole is handed on (`ov_struct_whole_xfer` looks through
       the sum, `ov_sum_struct_slot`), so a `?` before it drops its
       containers; and what a rebuild in the value replaced -- the old `Map`
       of an `inv-add` -- is freed at each leaf of an `if`, `match`, `do` or
       `let` that makes the value (`ov_leaf_leftovers`). Fixture
       `owned-sum-struct-rebuild` (35656 B leaked before, 0 now; 43728 B
       flag off).
     - *The local itself as one leaf* (2026-12-04). `(let [v (vec-of 1 2)]
       (if c v (vec-of 9 9 9)))` leaked `v` on the path that does not hand
       it out: the one-arm hand-off above read only constructor leaves. A
       leaf that is the local itself now hands it out too (`ov_hand_leaves`),
       so each other leaf drops it after its own value. The value is fresh
       when each leaf is fresh or such a local, through `if`s and `match`
       arms, the walk exempting the handing leaves and the drops that trail
       the others (`ov_let_leaves_yield_fresh`), so the caller frees it. A
       function whose result is fresh whenever the arguments a callee may hand
       back are fresh -- `take-it`, returning a fresh `(vec-new)` for `None`
       and the payload otherwise -- is fresh at a call that passes fresh ones
       (`owned_vec_returns_fresh_or_param`), so `(let [v (take-it (maybe
       0))] ...)` drops what it gets back on both paths. Fixture
       `owned-cond-handoff-leaf` (1400 B leaked before, 0 now; the same flag
       off). Two regressions the suite caught on the way, both fixed before
       landing: reading a `match`-tailed `let` by its leaves first lost the
       take hand-off's own answer for it (`(vec-push! kept (match (parse k)
       (Ok p) (.toks p) ...))` was a TUR-E0719), and the sum-of-a-struct
       freshness above first read a struct of closures by its containers
       alone, so `(set! slot (Full (Handler keep-fn 1)))` -- a global's
       closure -- was accepted. It reads only a struct of plain containers
       now (`ov_struct_depth1_containers`).
     - *A move out of a binder under an `if` or `let` of the arm, and the
       scalars beside it* (2026-12-04). The take hand-off found a move of a
       binder's container field, `(vec-push! kept (.toks p))`, only as a
       statement of the arm's top-level `do`; under an `if`, a `let` or
       another `match` of the arm it refused the scrutinee's drop, and what
       else the scrutinee held leaked. It now finds the move on the way down
       to each leaf, as a statement of a `do` or a `let` init on the path
       (`ov_take_leaves`): the leaves after it free the rest of the struct,
       and the others all of the scrutinee. The move is one node of the
       tree, so it runs on exactly those leaves; one anywhere else (an `if`
       condition) still refuses the drop. And the move made the whole binder
       moved, so `(do (vec-push! kept (.toks p)) (.n p))` was a TUR-E0005
       under the flag: a read of a scalar field it did not take now reads
       the binder still (`elab_owned_taken_binder_read`), in the arm's own
       function -- from a lambda, which would capture the binder whole, it
       is still refused, as is the field it moved and the binder whole.
       Fixtures `owned-match-take-scalar-read` (1096 B leaked flag off, 0
       on) and `errors/owned-match-take-field-reread`.
     - *A `let` that renames a container local* (2026-12-04). `(let [xs
       (vec-of 1 2) ys xs] ...)`, a chain of them, or a nested `(let [ys
       xs] ...)` leaked `xs`, flag off as on: the base compiler marks the
       rename a move of `xs`, and nothing drops the new name, whose init is
       not fresh. The scope walk already followed a later binding of the
       local as the local itself; it does so now for any container local,
       not only a struct one, unless the new name is `^mut`. And a local
       whose only move is such a rename (`ov_moved_by_alias`: the rename's
       span is the one the move was recorded at) is still the scope's to
       drop, so `xs` is dropped once at the end of its scope -- or not at all
       when the walk sees the new name handed out (`(vec-push! kept ys)`).
       A `let` whose value is the new name, `(let [xs (vec-of 1) ys xs]
       ys)`, is fresh as `xs` would be (`ov_let_rename_root`, read by
       `ov_let_yields_fresh` and both leaf readers), so a function returning
       it hands its caller an owner; so is one leaf of an `if` or `match`,
       `(if c ys (vec-of 9))`, or a constructor's argument there, `(if c
       (Some ys) None)`: the conditional hand-off reads the new name as the
       local (`ov_hand_is_v`), and the other leaves drop it.
       On the way, a use after free the flag let through: an alias moved
       with its local only one way. Moving `ys` marked `xs` moved
       (`owned_alias_of`), but moving `xs` left `ys` usable, so `(vec-of xs
       ys)` built two owners of one container and freed it twice, and
       `(vec-push! kept xs) (vec-push! kept ys)` stored it twice. Moving the
       local now moves its aliases too: a use of `ys` after `xs` moved is a
       TUR-E0005 (`elab_owned_alias_check_not_moved`, from
       `binding_check_not_moved`; the base compiler's own mark of a
       move-typed rename, at the rename, is not that move).
       Fixtures `owned-let-rename` (336 B leaked before, 0 now; 448 B flag
       off) and `errors/owned-let-rename-moved`. A rename handed out of a
       nested `let` as its value, `(let [zs (let [ys xs] ys)] ...)`, put
       into a struct, `(Box ys)`, or moved on one `match` arm still leaks the
       local (56 B each), as before.
     - *A container local moved on some paths only* (2026-12-04). `(when c
       (vec-push! kept xs))`, or a move in one arm of an `if` or `match`,
       leaked `xs` on the paths that do not move it: the walk refuses a move,
       and no scope-exit drop serves both. R1 now records the argument node
       of each move of a local (`Binding.owned_moves`, `ov_note_move`; an
       alias's move on its local too), and a refused walk tries the path move
       hand-off (`ov_move_handoff`): each recorded move must be a statement on
       the way down from the body -- a `do` item, a `let` init or a leaf, not
       a condition, scrutinee, guard or lambda -- and each path below a
       branching statement either runs one or ends; a path that ends drops
       `xs` after its value, and an `if` with no `else` gains one that drops
       it. Nothing may name `xs` or an alias after a branch that resolved it
       (the base compiler does not mark a local moved on one path only, so
       that is checked here), and the plain walk, with the moves exempt, must
       take everything else. Fixture `owned-move-on-one-path` (616 B leaked
       before, 0 now; 864 B flag off). A path that leaves early -- a `return`
       before the move -- keeps it, as before.
     - *A `set!` of a global on some paths only* (2026-12-04). `(when c
       (set! g xs))` leaked `xs` on the other paths: a container place's
       `set!` moved the local without recording the move, and the walk took
       the rewrite's `__ov_place_new` for an alias of `xs` being stored. The
       place's R1 (`ov_container_place_value_ok`) now records the move, the
       path search reads the value the rewrite binds as one
       (`ov_mv_stmt_move`), and a binding of an exempt move is its new
       owner's, not the local's (`ov_ok`, `ov_mv_names_v`). The same R1 also
       moves every local the stored one is a `let` alias of: `(set! g ys)`
       then `(vec-push! kept xs)` freed one container twice (a use after
       free, now TUR-E0005). Fixtures `owned-set-global-on-one-path` (792 B
       leaked before, 0 now; 1632 B flag off) and
       `errors/owned-set-alias-then-push`.
     - *A builder that recurses, and its callers* (2026-12-04). `(defn
       range [n] (range-into (vec-new) 0 n))` over `(range-into acc i n)`,
       which pushes into its accumulator and recurses on it, was no fresh
       source, so `(sum (range 10))` leaked. Two inference gaps: the
       recursive call was never taken for one handing back its arguments
       (it is now, while the function's own masks are computed --
       `g_ov_fresh_self`, the greatest fixed point the masks are); and
       `g_ov_cur_fn`, which `ov_fresh` reads to skip a self-call, still named
       the function checked last, so `range`'s call of `range-into` looked
       like one (`owned_vec_infer_masks` now sets it to the function it
       infers). An argument reaching a callee through an erasing ascription
       is read at its peeled type. Fixture `owned-builder-call-fresh` (392 B
       leaked before, 0 now; 1840 B flag off).
     - *A function that recurses over its input* (2026-12-04). `(lex-into s
       (+ i 1) out)` returns the token Vec it builds, but its input `s` was
       taken as maybe handed back: a container-valued call taking the handle
       was refused unless its callee built its value fresh. A Turmeric
       callee that lends the argument (its own walk took its value for never
       the argument) cannot hand it back, so the call's value is not the
       handle -- and for the function's own recursive call that is the
       greatest fixed point the nonretain mask already is. Fixture
       `owned-recursive-reader-lends` (552 B leaked before, 0 now; 744 B
       flag off).
     - *A field read of a struct a call builds* (2026-12-04). `(vec-len (.xs
       (make-box 1)))` leaked every container of the struct: the field read
       is no fresh container, and nothing named the struct. A container field
       read handed to a callee that lends it, of a struct a call builds fresh
       whole (`ov_struct_whole_fresh`: a constructor over fresh containers, a
       rebuild chain, a function that returns one), now binds the struct to a
       local of the call and frees each of its container fields after it, as
       `elab_owned_hoist_fresh_args` does for a fresh struct argument. A
       struct read out of a global, `(.xs (get-g))`, is not fresh and is left
       alone. Fixture `owned-fresh-struct-field-arg` (672 B leaked before, 0
       now; the same flag off). A program that declares an effect hoists the
       read's operand first, `(let [__ctlhoist_N (make-box 1)] (. __ctlhoist_N
       xs))`; the struct that `let` binds is taken the same way.
     - *Owning elements of a `^mut` container* (2026-12-04). A graph built
       with `(set! g (add-edge g i j))` on a `^mut g` Map of Vecs leaked
       every replaced version with its Vecs: `ov_mut_set_type` took only
       containers whose elements own nothing. It now takes every container
       kind, and the patch's free passes the element drop (closures too).
       What the restriction guarded -- a borrow of an element still in use
       after the free -- the walk now tracks: a `let` or a later binding
       whose value may borrow an element of the local (`ov_elem_borrow`: an
       owning value, not fresh, that names it -- a read, a field of one, a
       callee that returns one, defined before or after), a `match` on one,
       or an earlier argument of the call a `set!` runs in, puts the walk
       under a borrow (`n_eborrow`), and a `set!` there is taken without
       being recorded: the replaced container leaks, as before, and the scope
       still frees the last. R2's order walk reads a patched `set!` as
       dropping that local's elements only. Fixtures
       `owned-mut-set-owning-elems` (a Map of Vecs, a Vec of Vecs, the
       double buffer over one, a Vec of closures, a MutableMap of Vecs, a Map
       of closures, a Vec of structs of containers; 6856 B leaked before, 0
       now; 10912 B flag off) and `owned-mut-set-elem-borrow` (each borrow
       shape, its output pinned on all three engines; it leaks what it
       did).
     - *A borrow across a persistent update* (2026-12-04, a false
       TUR-E0720). `(let [ns (map-get g 0) h (map-dissoc g 0)] (vec-len
       ns))` was refused: R2 took the accessors' typed identity over the
       map, `tur-map-kcheck`, for a callee that may drop an element. A typed
       identity (`ov_identity_param`) now hands the container on to its own
       consumer (`ov_is_v_arg`) -- here map-assoc's or map-dissoc's `#reads`
       frame -- and a persistent `Map` or `Set` parameter is a candidate for
       `owned_vec_keeps_elems_mask` as a `Vec` one is, so a helper that only
       updates the map it is lent keeps its elements too. Fixture
       `owned-map-update-with-borrow`.
     - *A `^mut` container moved, then reset* (2026-12-04). Splitting into
       groups, `(vec-push! out cur)` then `(set! cur (vec-new))` in a loop
       with a last conditional flush, leaked the last `cur`: any move made
       the local moved for good. A move by a store primitive (`vec-push!`,
       `vec-set!`, `vec-insert!`, `mutmap-set!`) as a statement, with a reset
       of the local as the very next one, is now taken as a pair
       (`ov_reinit_run`): the move is exempt and the reset frees nothing
       (what it replaces is the owner's), so the local owns a container
       again and the scope drops it -- or, when a last flush moves it on one
       path, the move hand-off does (`ov_move_handoff` now takes a `^mut`
       local, its pairs and its `set!`s). The move may be a branch's,
       `(when c (vec-push! out cur))` before the reset: each path ends in a
       move or names none, and the paths that do not move drop the local at
       their ends (`ov_reinit_cond_patch`). Between the move and the reset
       the local holds the owner's container, and a panic there would fire
       the scope's drop of it, so nothing may run between them: the two are
       adjacent, the store is the move's last act (no statement after it on
       its path), and the reset is a stdlib constructor over literals and
       variables (`ov_reinit_quiet`, `vec-of` included); nothing in the pair
       may `return`, perform or capture. Statements between the move and
       the reset are taken when they never name the local, cannot leave
       (`ov_reinit_exits`), and assign nothing the reset reads, and the reset
       does not become the `do`'s value with a different kind of unit: the
       reset is moved up next to the move first (`ov_reinit_hoist`), which
       computes the same values, and a panic between then finds a fresh
       container in the local, not the owner's. Fixture
       `owned-mut-move-reset-hoist` (48 B leaked before, 0 now; 1056 B flag
       off). A move inside a `let` statement, a reset that reads what a
       statement between assigns, or a reset to a call of the program's own
       is refused and leaks as before. The hand-off's check that nothing
       names the local after a branch resolved it now counts a `set!` of it
       too (it read only variables). Fixture `owned-mut-move-reset` (1104 B
       leaked before, 0 now; 5728 B flag off). The word splitter that
       flushes before it pushes, `(vec-push! out cur)` ahead of `(vec-push!
       cur ch)` in the text, did not type-check at all, flag on or off: the
       open `(Vec A)` local was refused where the owner wanted `(Vec int)`
       (`open-container-local-passed-before-push`, fixed in `elab_call.c`);
       under the flag it is `owned-open-local-passed-before-push`.
     - **A struct local that holds a container local** (2026-12-04). A
       container local moved into the constructor of a struct local --
       `(let [kids (vec-new)] ... (let [t (Bag 1 kids)] (vec-len (.kids
       t))))`, or `t` bound in the same `let` -- was dropped by neither: the
       struct's own drops take only fresh constructor arguments, and the
       local's walk read the constructor as a keep. Its walk now follows the
       struct (`ov_holder_field`, `ov_holder_walk`): for the rest of `t`'s
       `let`, field `kids` of `t` is the handle (P5's field mode, so `t` may
       only be read through fields, discarded, or lent, and a field alias
       `(let [ks (.kids t)] ...)` is followed), and the constructor's move is
       read as that hold, not a move (`ov_moved_by_alias`). The local's own
       scope drop then frees it after `t`'s scope. Not for a `^mut` local (a
       `set!` of it would free what `t` still holds), nor a `t` in a tail
       call that may loop. A parameter built into such a struct and only
       read is lent, so the caller frees it. Fixture
       `owned-struct-local-holds-handle` (11200 B leaked before, 0 now).
       Found beside it: a struct holding a `Vec` of itself, `(defstruct Tree
       [val : int kids : (Vec Tree)])`, sent the glue-registry check
       (`ov_cstruct_elem`) into unbounded recursion -- the compiler
       overflowed its stack under the flag. The check now treats a struct
       it is already inside as owned (co-inductively, depth-capped at 16),
       and a tree built over a local `Vec` of subtrees is freed subtrees and
       all: `owned-recursive-struct-through-vec`.
     - **A drop must not cost a self tail call its backedge** (2026-12-04).
       A container local of a loop body, `(let [g (vec-of 1 2) n (vec-len
       g)] (go (+ k 1) (+ acc n)))`, got its drop as a frame around the
       body, and proper-tail-calls T4 only carries a tail position through
       drop glue on locals it sees as dead -- any argument occurrence, `(vec-len
       g)`, reads as live. So the self call became a real call: a loop the
       unflagged program runs in constant stack overflowed it (a SEGV at 3e6
       turns). An owned container's drop (`owned_container_drop`) now
       passes T4 on its own test (`tco_owned_arg_safe`): the walk already
       proved every use in scope lends it, so only the backedge's arguments
       can carry it into the next turn, and an argument that is a plain
       number, a parameter passed on unchanged or an immutable global cannot.
       The drop then fires after the argument temporaries, before the jump.
       The elaborator's tail-use refusal (`ov_tail_mentions`) likewise only
       counts a mention inside a non-scalar argument of a self call, so
       `(go (+ k 1) (+ acc (bfs g 0)))` is dropped too (it leaked). Where T4
       still refuses -- an element handed to the next turn, or a `return` in
       the body -- `tco_mark_do` strips the owned drops from the block: the
       container leaks, as without the flag, and the loop stays a loop. A
       `^tailcall` to another function no longer gets a drop (the frame made
       it a flag-only TUR-E0716). Fixtures `owned-drop-keeps-self-tail-call`
       (2e6 turns, SEGV before) and `owned-drop-before-backedge`
       (leak-checked; 44520 B leaked before). Found beside it (base, fixed):
       [tail-backedge-carrier-arg-into-typed-param](../archive/tail-backedge-carrier-arg-into-typed-param.md).
       The optional-container and carrier-sum local drops no longer refuse
       a body with a backedge (`ov_has_backedge`) for the same reason: T4
       now decides, and the drop fires before the jump or is stripped.
     - **A recursive sum of containers, as a local and as a container's
       element** (2026-12-04). An expression tree, `(defdata Expr (Num int)
       (Add (Vec Expr)) (Neg Expr))`, leaked whole: a local of it, or of a
       list of Vecs (`(defdata L (Cons (Vec int) L) (Nil))`), got the base
       drop of a fresh sum local -- its first node's box -- and nothing
       freed the nodes below or the containers they hold, and a `(Vec
       Expr)` owned nothing (`ov_drop_eligible` refused it). Now:
       - a deep sum local (ov_dsum_def's, from a constructor over fresh
         parts or a call that builds one, or a take such as `vec-pop!` of
         a container that owns its nodes) is dropped by the place's walk,
         `(tur-owned-sum-walk (tur-owned-sum-table (& s)) (tur-owned-sum-word
         (& s)) 0 0)` -- every node, the first too, whose base drop steps
         back (the reference is a use `sum_box_binding_escapes` sees). A
         fresh one handed straight to a `^borrow` parameter is bound and
         walked after the call (elab_owned_hoist_fresh_args);
       - a Vec or MutableMap of a deep sum's nodes owns them
         (`ov_dsum_elem`, a glue type): its descriptor's element is kind 6,
         a node with no box of its own, freed by the program's
         `__tur_owned_sum_glue` -- the walk with the type's table, which
         stdlib/vec.tur's tur-owned-drop-word hands in. That makes a def
         holding a Vec of its own nodes walkable (`(Vec Expr)`'s code is
         its descriptor); the question it asks of itself on the way is
         answered by assumption, as `ov_cstruct_elem`'s is. R1: a push moves
         in a constructor over fresh parts and locals (moved), a call that
         builds one, or a local; R2: a read borrows -- pushing it on, or a
         function's return of it kept, is TUR-E0719/E0720. Globals of both
         follow (a `(Vec Expr)` place frees on `set!`, an `Expr` deep sum
         place's walk reaches the Vec's nodes).
       Still open: a persistent Map of nodes (its HAMT frees values by
       descriptor in host C, which knows no kind 6) stays unowned and
       leaks as before; a generic deep sum is not an element. (A match arm
       that hands out a sub-spine of a deep sum local, `(Cons v r) r`, left
       the local undropped; it has a take hand-off since 2026-12-05 -- "A
       deep sum's arm hands out a sub-node", below.)
       Fixtures `owned-deep-sum-locals`, `owned-deep-sum-vec-nodes` (both
       leak-checked; the interpreter prints the same),
       `errors/owned-deep-sum-node-read-pushed`,
       `errors/owned-deep-sum-node-read-kept`.
     - **A sum local handed by value to a function that only reads it**
       (2026-12-04). A sum is move-only, so `(let [s (Circ (vec-of 1 2))]
       (area s))` -- `area` taking `s : Sh`, not `^borrow` -- read `s` as
       moved, and the optional-container, carrier-sum and deep-sum local
       drops all stepped back on a moved local: the local leaked whole. The
       walk already admits only the lends (`ov_callee_lends_arg`, a real move
       fails it), so those drops no longer refuse a moved local, and the
       drop's own reference to it is the scope's, not a use after the move.
       A deep sum needed one thing more: the base's own pass
       (`emit_core.c` own_compute) read the callee's parameter as consumed
       -- every caller passes an owned value -- and its match freed the
       sub-spines it did not hand on (`emit_own_arm_discharges`). The
       fresh-argument hoist already walked a deep sum handed to such a
       callee after the call, so `(+ (total (Cons (vec-of 1 2) (Cons
       (vec-of 3) (Nil)))) 0)` freed the second node twice
       (heap-use-after-free, committed one round earlier). A parameter the
       owned analysis lends is now lent to the own pass too
       (`elab_owned_param_lent_dsum`), and a deep sum local the walk drops
       gets no let-match discharge. Fixtures
       `owned-deep-sum-lent-by-value` and `owned-sum-locals-lent-by-value`
       (both leak-checked loops: 1.36 MB and 144000 B leaked before).
       Found beside it: the deep-sum glue made every program's drop word
       reference `tur-owned-sum-walk`, whose `tur_region_free` a
       `TUR_REGIONS=0` program does not link (`region-scope-parametric`'s
       regions-off line went empty). The stdlib's owned helpers now free
       through `TUR_REGION_FREE`, a preamble macro on both arms (`free` when
       regions are off), as `TUR_REGION_NOTE` is.
     - **A deep sum built over a container it was handed** (2026-12-04). A
       parser's `(defn parse-sum [toks i terms : (Vec Ex)] : Ex (if done (Sum
       terms) (do (vec-push! terms (Prod cur)) (parse-sum toks j terms))))`,
       called as `(parse-sum toks 0 (vec-new))`, is no fresh deep sum on its
       own -- its value holds `terms` -- so the caller's local leaked the whole
       tree (67536 B for a small tokenize-parse-eval loop). Such a function
       now carries `owned_sum_param_mask`, the container parameters it builds
       its value over: path by path the value takes each at most once -- into
       a constructor, or handed on to its own call at the same place -- and
       every other occurrence only lends it (a reading callee whose result
       owns nothing, or an element read); with those taken for fresh, the
       body is a fresh deep sum (`ov_dsum_fresh`, its own calls counting as
       such calls). A call is then fresh where every masked argument is
       (`ov_ds_fresh_call`). Refused, and leaking as before: `(Two xs xs)`, a
       parameter kept elsewhere too, one also handed to its own call in a
       `let` init. A fresh deep sum call as a `match` scrutinee, `(match
       (parse src) ...)`, leaked even for a builder fresh on its own; it is
       now bound and walked as a `let` of it is
       (`elab_owned_hoist_fresh_scrutinee`). Fixture
       `owned-deep-sum-built-over-arg` (leak-checked loops; 1.47 MB leaked
       before). Still open: a path that takes nothing of the parameter, `(if
       c (Lit 0) (Sum xs))`, leaks the argument on that path. (An arm that
       takes a container out of a deep sum local, `(match (mk) (Sum xs) xs
       ...)`, leaked the node's box until 2026-12-05.)
     - **Owned facts across a cycle of functions** (2026-12-04). An
       evaluator, `(defn eval [^borrow e : Ex] (match e (Sum xs) (sum-at xs
       0 0) ...))` with `sum-at` -- which calls `eval` on each element --
       defined after it: fwd_gen_order cannot put every member of a cycle
       first, so `eval`'s owned facts were inferred while `sum-at`'s were
       not, read it as keeping `xs`, and stayed that way. `sum-at`'s `(eval
       (vec-get xs i))` was then a false TUR-E0720, and a caller's tree
       handed to `eval` leaked; defining the helpers first was the only way
       out. Now a function whose body calls one whose facts are not final
       (not inferred, or itself waiting) waits (`owned_facts_waiting`,
       `elab_owned_reinfer_forward`) and is inferred again whenever one of
       those arrives or its facts grow. A callee not inferred is read as
       keeping what it is handed, so every pass is a true answer and a
       caller checked against a shorter one stays as conservative as it was.
       An R2 lend to a function whose facts are not final is taken now and
       checked against the final facts once every body is in
       (`elab_owned_resolve_deferred_reads`), reported as it would have been
       at the call -- a callee that really keeps a part of its argument is
       still refused. A speculative elaboration (fwd_gen_order's priming
       probe, under a diagnostics capture) only notes that it waits: it
       neither infers others again from its facts nor defers a refusal,
       since it may be rolled back. Fixtures `owned-deep-sum-built-over-arg`
       (the evaluator first) and `errors/owned-cycle-element-kept`.
     - **A recursive builder's own call, pushed** (2026-12-04). `(defn build
       [d] (if (= d 0) (Leaf 1) (Node (vec-of (build (- d 1)) (Leaf d)))))`
       -- every recursive tree builder, a deep sum or a struct `T [kids :
       (Vec T)]` alike, and one whose helper is defined after it -- was a
       false TUR-E0719: R1 asks whether the pushed call builds a new value,
       and the callee being elaborated (or not yet reached) has no facts.
       A local bound to the same call was accepted, so only the direct
       spelling was refused. While a call's `^own` arguments are checked,
       a call to a function whose facts are not final is now taken for a
       fresh value and recorded (`ov_r1_defer`); once every body is in, the
       same question is asked of the final facts
       (`elab_owned_resolve_deferred_reads`) and a refusal is reported at the
       argument as it would have been. The deferred questions move nothing:
       a builder accepted only through the locals it is handed is refused, as
       before. Fixtures `owned-recursive-tree-builders` and
       `errors/owned-forward-builder-not-fresh`.
     - **A local bound to a global's getter, moved** (2026-12-04, a
       use-after-free). R1 took any call's result for an owner, so `(let [r
       (getrow 0)] (vec-push! rows r))` with `(defn getrow [d] g-row)` moved
       the global's Vec into `rows`, which freed it; `(vec-len g-row)` read
       freed memory. So did a `^mut` global's (a place) handed back, a
       closure from `(defn get-h [] g-h)`, a node built over such a local,
       and a field or a `match` binder of a global. A function now records that its value may be, or hold,
       a value a global still owns (`owned_returns_global`: the global
       itself, a field, element or binder of one, a constructor over one, or
       a call that may -- a least fixed point, inferred again across a
       cycle), and a local bound to a call of it is refused as one bound to
       the global is (`ov_local_shares`, for a deep sum's node too); a
       callee whose facts are not final is asked once they are. Fixtures
       `errors/owned-local-from-global-getter`,
       `errors/owned-local-from-forward-global-getter`,
       `errors/owned-closure-from-global-getter` and
       `errors/owned-node-from-global-getter`.
     - **A local bound to a call that hands back its argument, moved**
       (2026-12-04, a use-after-free). The same leniency let `(let [r (pick
       xs 1)] (vec-push! rows r))` through, with `(defn pick [^borrow v c]
       (if (> c 0) v (vec-new)))`: `r` may be `xs`, so `rows` freed `xs`'s
       Vec at its scope's end and a later `(vec-len xs)` read freed memory
       -- for a lent (unannotated) parameter too, and a field of a borrowed
       struct (`(.xs h)` on one path). The same walk records which
       parameters the value may be or hold (`owned_returns_param_may`), and
       a local bound to such a call is refused unless the function consumes
       that argument (`own_param_mask`) or it was fresh at the call (then
       the value owns it: a fresh argument a callee may hand back is not
       freed after the call). A typed identity over a borrowed parameter is
       that parameter. Fixtures `errors/owned-local-from-borrowed-handback`,
       `errors/owned-local-from-lent-handback` and
       `errors/owned-local-from-borrowed-field`.
     - **A recursive container builder** (2026-12-04). `(defn row [n] (if (=
       n 0) (vec-new) (let [r (row (- n 1))] (vec-push! r n) r)))` was not
       inferred fresh -- its own call read as unknown -- so `(vec-push! t
       (row n))` was a false TUR-E0719 and `(let [r (row 5)] ...)` leaked.
       `owned_vec_returns_fresh` is now a greatest fixed point, as the deep
       sum's is: one pass from `true` settles it. Fixture
       `owned-recursive-container-builders`.
     - **Builders that call each other** (2026-12-04). `evens` and `odds`,
       each building its Vec over the other's result, were inferred against
       each other's facts as they stood -- not fresh, since neither was yet
       -- and then waited on each other for good, so `(vec-push! rows (evens
       4))` was a false TUR-E0719 (a tree pair `ta`/`tb` of a deep sum the
       same). Once the waiting functions wait only on each other (a closed
       set: every callee outside it is final), the set is taken at its
       greatest fixed point -- every member's result fresh to start with,
       inferred again until nothing moves -- and its facts are final
       (`ov_reinfer_close_cycle`). A cycle one member of which may hand back
       a global's container stays refused. Fixtures
       `owned-mutual-recursive-builders` and
       `errors/owned-mutual-builder-returns-global`.
     - **A local moved on one arm, used after the join** (2026-12-04, a
       use-after-free). The base language reads a value an `if` or `match`
       moved on one arm only as not moved after it -- the other arm, which
       still owns it, releases it. For a container local R1 moved into an
       owner that was a hole: `(if c (vec-push! rows xs) ...)` then
       `(vec-push! rows2 xs)` freed it twice, a read after `rows`'s scope
       read freed memory, and a `while` whose body moved an outer local on
       one arm (or took a field out of a `match` on one) moved it again on
       the next pass, since the loop's check never saw the move. Such a
       local now reads as moved after the join (`elab_owned_join_moved`,
       `owned_maybe_moved`): a later use is TUR-E0005 and so is the loop.
       The scope exit still drops it on the paths that kept it, asking
       `owned_maybe_moved` rather than `is_moved` whether it was moved on
       every path. A `^mut` local reset with `set!` reads as unmoved again.
       Fixtures `errors/owned-moved-on-one-arm-moved-again`,
       `errors/owned-moved-on-one-arm-read-after`,
       `errors/owned-moved-on-one-arm-in-loop` and
       `errors/owned-binder-take-in-loop`.
     - **A functional update of a fresh struct local** (2026-12-04). `(defn
       bump [k] (let [a (mk k)] (Acc (.xs a) (+ (.n a) 1))))` rebuilds the
       struct it made around the container it already holds. The rebuild
       inference only took a constructor's container argument from a
       parameter or a fresh value, so `bump` was no fresh struct source: a
       push of `(bump i)` was a false TUR-E0719 and a local of it leaked.
       A constructor argument that is a container field of a fresh, by-value
       struct local -- built here or by a fresh source, never set or freed
       later -- is now a take of that field (`ov_rb_local_field`), which the
       local's own scope then does not drop; each field at most once. A
       function that recurses on its own update (`count-up`) settles as a
       greatest fixed point, as the container builder's does. A fresh
       struct handed to a callee that may hand it back is the value's own
       (`ov_rg_arg_fresh`), so a builder chain over one stays accepted.
       Each `if`/`match` arm takes the field on its own path, so the same
       field taken on every arm is fresh too. An arm whose value is a
       constructor over the field hands it to that value, and an arm that
       does not take it drops it after its own value (`ov_sv_hand_leaves`):
       `(if c (Acc (.xs a) 1) (Acc (vec-new) 2))` leaked `a`'s Vec on the
       second arm before -- on the committed compiler too, with no push in
       sight. Fixtures `owned-struct-functional-update` and
       `owned-struct-field-update-per-arm`.
     - **A struct local's container field moved out** (2026-12-04). `(let
       [a (mk 1)] (vec-push! rows (.xs a)) ...)` -- one field of a struct
       local that owns it, moved into an owner as a statement, or into a
       struct a push builds (`(vec-push! as (Acc (.xs a) 2))`) -- was a
       false TUR-E0719. It is now a partial move (`ov_slocal_field_take`):
       the local reads as moved from there on, but for a read of one of its
       other fields -- a scalar, a closure field called, another container
       read, mutated through a `let` alias or handed out as the value -- and
       its scope drops its other containers as before and the moved field
       only on the paths that did not take it -- after a leaf's value, in an
       `if`/`match` arm used as a statement (also one the elaborator
       flattened into a later `let` binding, or one inside a statement
       `do`, however deep), or in the `else` a `when` lacks
       (`ov_sv_hand_leaves`, `ov_sv_hand_stmt`, `ov_sv_hand_arm`).
       One field per local, taken at most four times, on paths of their
       own; a second field moved out is TUR-E0719. A `return` that runs
       after a take on its own path leaves without the field, and one that
       runs before it (or on a path that kept it) drops it
       (`ov_sv_after_regions`). A take on an arm that never ends -- `(do
       (vec-push! rows (.xs a)) (return 5))`, or one that panics -- leaves
       the field to every path that reaches past the statement: those may
       still read it, push to it or hand it out, and it is dropped where
       they end (`ov_sv_dead_visit`; the elaborator's join already skips
       such an arm). Before that, a field taken on a panicking arm was
       dropped on the other arms and then read (a use-after-free), and a
       `return` inside an arm that kept the field dropped it twice: once at
       the `return` and once by the arm's own trailing drop, which a
       `return` from inside runs. Whatever follows a take's statement is
       checked not to read the field, whatever the elaborator let through.
       Refused where the scope cannot tell (`ov_stake_check`, TUR-E0719): a
       `return` that may run on either side of a take (after a `when` that
       may have taken it, on an arm that never ends), a take inside a
       lambda, a move of the whole struct on another path, a second use of
       the field that keeps it; a loop around it is TUR-E0005, and so is a
       read of the field after it, a use of the whole struct, or a lambda
       that captures it. Fixtures `owned-struct-field-moved-out`,
       `owned-struct-field-moved-out-other-fields`,
       `owned-struct-field-moved-out-nested-do`,
       `owned-struct-field-moved-out-then-leave`,
       `errors/owned-struct-field-moved-out-read-after`,
       `errors/owned-struct-field-moved-out-in-loop`,
       `errors/owned-struct-field-moved-out-maybe-then-return` and
       `errors/owned-struct-field-moved-out-second-field`.
     - **A local moved on a path that then returns** (2026-12-04, a leak on
       the committed compiler too). `(when bad (vec-push! rows xs) (return
       0))`, then a use of `xs`: the scope walk refused the move, and the
       per-path hand-off refused the later use, so nothing dropped `xs` on
       the paths that went on. A move followed by a `return` in the same
       block, with nothing between them naming the local, now hands it to
       its new owner and leaves (`ov_move_then_return`): that `return`
       skips the scope's drop, as an early `return` of the local does, and
       every other path drops it at the scope's end -- under `if`, `match`,
       `when`, inside a loop, beside a `return` that leaves with it held.
       Fixture `owned-move-then-return`.
     - **A literal `match` with a `nil` arm beside a value arm** (base
       language, 2026-12-04). `(match k 0 (do .. 1) _ (println 2))` took
       its type from the first arm and assigned the `nil` arm to that
       temporary -- `int64_t t = ((void)0)`, a C compile error -- where the
       same `if` is refused. It is refused too (TUR-E0001). Fixture
       `errors/literal-match-nil-arm-beside-value-arm`. A first arm that
       never ends -- `0 (do (println "zero") (panic "boom"))` -- typed the
       match `never` the same way, so a later `nil` arm met the same C
       error; such an arm no longer sets the match's type. Fixture
       `match-literal-never-first-arm`.
     - **A program's own `check` or `or-else`** (base language,
       2026-12-04, found writing realistic programs against this plan).
       Both were taken as the STM forms everywhere, so a validator named
       `check` could never be called (TUR-E0009 outside an `stm` block).
       They are the STM forms only inside a transaction, or where no
       binding of the name is in scope
       ([stm-check-shadows-user-defn](../archive/stm-check-shadows-user-defn.md)).
       Fixture `stm-check-or-else-user-defn`. In the same vein, `import`
       outside a `defmodule` now says how to bring a file in instead:
       `(load "stdlib/<name>.tur")`.
     - **A local bound to a call through a function value, moved**
       (2026-12-04, a use-after-free). `(let [r (f)] (vec-push! out r))`
       with `f` a let-bound lambda returning a global's Vec (or the Vec it
       captures, or its argument when that is a borrowed parameter) moved a
       container something else still owned into `out`; a function
       returning what its function parameter returns (`(defn via [f] (f))`)
       handed in a getter did the same through a named call. A call through
       a value is now read as the function it runs: a lambda's body (its
       captures counted as held elsewhere, its parameters as the call's
       arguments) or a named function's facts (`ov_fnvalue_mask`); anything
       else -- a field, a container's element -- may be a global's. A lambda
       that builds a new container each call is still an owner's source.
       Fixtures `owned-fresh-lambda-result-pushed`,
       `errors/owned-local-from-fnparam-getter`,
       `errors/owned-local-from-lambda-global`,
       `errors/owned-local-from-lambda-capture` and
       `errors/owned-local-from-lambda-handback`.
     - **A builder handed in as a parameter** (2026-12-04). `(defn build [mk
       : (fn [int] (Vec int)) n] ... (vec-push! out (mk n)))` was a false
       TUR-E0719 (the result might be a global's), pushed straight or bound
       to a local first. Such a push now takes the result for fresh and
       records the demand on `build`'s parameter (`ov_fnparam_call_fresh`);
       once every fact is final each call of `build` is checked
       (`elab_owned_check_fnfresh`): the function handed in must be a named
       function that returns a new container (`owned_vec_returns_fresh`), a
       lambda whose body builds one, or a local bound to either. A caller
       that hands on a parameter of its own inherits the demand (a fixed
       point), and a use of `build` as a value -- whose calls nobody sees --
       is refused. An instance method's push stays refused, since its calls
       go through its class. Fixtures `owned-builder-callback`,
       `errors/owned-builder-callback-getter`,
       `errors/owned-builder-callback-capture`,
       `errors/owned-builder-callback-forwarded` and
       `errors/owned-builder-callback-as-value`. A local of such a call that
       is only read, never moved, leaked; it is dropped since 2026-12-05,
       softly ("A builder callback's result, only read", below).
     - **A parameter moved on some paths only** (2026-12-04). `(defn
       maybe-keep [keep xs k] (if (= k 0) (do (vec-push! keep xs) 1) (vec-len
       xs)))` consumes `xs` (P4: its callers hand it over), but nothing
       dropped it on the path that does not move it -- a leak for every call
       taking that path, with `^own` written or inferred. R1 now records a
       consumed parameter's moves as it does a local's (`ov_note_move`), and
       the defn's body gets the path move hand-off a local's scope gets
       (`elab_owned_param_handoff` -> `ov_move_handoff`, while the parameters
       are still in scope): each path that does not move it drops it after
       its value, and a `when` gains an `else` that does. The conditions are
       the local's: every move a statement on the way down, nothing naming
       the parameter after a branch that resolved it, everything else a lend;
       a self tail call (a backedge) keeps it out, as for a local. Fixture
       `owned-param-moved-on-one-path` (224 B leaked before, 0 now). Still open: a
       parameter a returned struct or deep sum holds on some paths only,
       `(if c (Holder xs 1) (Holder (vec-new) 0))` -- the result is not fresh,
       so the argument and the struct both leak, as before.
     - **A taking arm of a node** (2026-12-04). `(match (mq i) (QA xs) xs
       (QB n) (vec-new))` over a fresh defdata -- a node on the carrier --
       handed `xs` out and freed the node on the other arm, but not on the
       taking one: 16 B a call, a deep sum's arm too. The take hand-off now
       ends each taking leaf with `(tur-owned-node-release v)` after its
       value (and after the struct's other containers, for a field take).
       The same hand-off refused a take under an `if` beside a path that
       takes nothing, `(QA xs) (if c xs (vec-of 7)) (QB n) (vec-new)`, with
       TUR-E0005 (or E0201 on a `let` local): the first drop it built read
       as a move of the scrutinee, so the second was a use after it. Each
       drop is on a path of its own, so it is built as the plain scope drop
       is, with the move set aside. Fixture `owned-take-arm-frees-node` (136
       B leaked before, and `pick` refused; 0 now).
     - **A deep sum's arm hands out a sub-node** (2026-12-05). `(let [l (mk
       n)] (match l (Cons v r) r (Nil) (Nil)))` -- a list's tail, a tree's
       child `(Node a b) (if c a b)`, the head container `(Cons v r) v`, or
       `(match (mke n) (Neg e) e ...)` over a fresh scrutinee -- left the
       whole tree undropped: the deep sum had no take hand-off, so its local
       stepped back. The csum's hand-off now covers a deep sum
       (`ov_take_dsum_whole`): an arm whose value is one binder of its own
       pattern, a node of the same def or a container, with every other
       field one the walk can free. That arm frees the rest -- the node's
       other fields (`ov_dsum_rest_free_named`), or for a sub-node the
       whole tree from the local, stopping where the sub-node starts
       (`tur-owned-sum-walk` with the binder as its `keep`) -- then releases
       the node's own box, and every arm that takes nothing walks the whole
       tree. The node's release is queued first: a `do`'s trailing drops run
       last to first, and the rest is read out of the node. A function that
       returns such an arm is a fresh deep sum (`ov_ds_tail` reads the arm's
       binder as taken), so its callers may push the result. The interpreter
       infers the same: its marking loop and the fresh-scrutinee hoist cover
       a deep sum, where both had been compiled-only and the push was a
       false TUR-E0719 under `--interpret`. The match may also be a later
       binding's init rather than the body, `(let [l (mk n) t (match l (Cons
       v r) r (Nil) (Nil))] (len t))`, when nothing after that init names
       `l` (`ov_take_later_init`): the hand-off runs over that init, and the
       binding reads as fresh. Still open, leaking as before: a grandchild
       handed out through a nested match, a constructor rebuilt over the
       binder (`(Cons (vec-new) r)`), a binder renamed through a `let`
       first, and an arm that moves the head into another owner while it
       hands out the tail. Fixtures `owned-deep-sum-take-subnode` and
       `owned-deep-sum-take-in-later-binding` (both leak-checked).
     - **A function that hands back a sub-node of a deep sum it is handed**
       (2026-12-05). `(defn tl [l : L] : L (match l (Cons v r) r (Nil)
       (Nil)))` -- the take above, over a parameter -- leaked the head of
       every list handed to it, and `(vec-push! xs (tl (mk 3)))` was a false
       TUR-E0719. Freeing the head in `tl` is not safe: `(defn viab [^borrow
       x : L] (len (tl x)))` hands it a list its caller still owns. So the
       parameter is a *part parameter* (`owned_dsum_part_param_mask`,
       `ov_dsum_part_param`): every value the body hands back is a sub-node
       of it of its own def -- the parameter itself, a node binder of a
       match on one (nested matches too), or a call that hands back a
       sub-node of its part arguments, each one of these, its own recursive
       call included (`(defn dropn [l k] (if (= k 0) l (match l (Cons v r)
       (dropn r (- k 1)) (Nil) (Nil))))`, a greatest fixed point) -- or
       fresh, and the scope walk finds nothing else taking from it. A value
       the caller does not own (a global, a sibling parameter) disqualifies
       it. The bit is set only over callees whose facts are final
       (`ov_body_callees_final`), and a caller reads it only from a final
       callee (`ov_part_mask`): a bit a later inference cleared -- a forward
       callee arriving, a cycle's fixed point -- would have the callee
       consume what the caller walks, a double free. The callee frees none of it,
       not even through the base own pass (`elab_owned_param_lent_dsum`),
       and a caller that owns the argument walks it after the call, keeping
       the node the call returned. A fresh argument is bound by the
       argument hoist with the call's value beside it, `(let [__ov_arg_N
       (mk 3) __ov_res_N (tl __ov_arg_N)] __ov_res_N)`, and walked but for
       `__ov_res_N` (`tur-owned-sum-walk`'s `keep`). A local of the same
       `let` bound fresh, `(let [a (mk 3) b (tl a)] ...)`, is walked but for
       `b` at scope exit (`ov_part_later_init`), and so is a chain of them,
       `c (tl b)`. Either way the call's value is fresh where its argument
       is (`ov_ds_part_call`), on every engine: it may be pushed, returned,
       matched, or put in a constructor. Still open, leaking as before (none
       a use-after-free): a mutually recursive pair (`de`/`dodd`, each
       waiting on the other); a sibling parameter handed back whole
       (`(defn pick [a b] (match a (Cons v r) r (Nil) b))` -- `b` reads as
       built over, `owned_sum_param_mask`, and the call's freshness would
       have to check both kinds of argument); a `^mut` local cursor advanced
       with one (`(set! cur (tl cur))`); a `^mut` binding of the call's
       value; and, in a part function, its own call's value bound by a `let`
       but not handed back on some path, `(let [t (dn r k)] (if c t
       (Nil)))` -- when that value is fresh rather than a node of the
       parameter, nothing frees it (the caller's walk frees the nodes). A
       borrowed or consumed parameter handed to `tl` and its value pushed is
       still refused, as before. Fixtures `owned-deep-sum-part-param` and
       `owned-deep-sum-part-param-recursive` (leak-checked).

       *Its own call bound by a `let`.* `(let [t (dn r (- k 1))] t)` leaked
       the list: the walk read `t` as a local bound to a call that keeps `r`,
       as the function's own call's facts are not final while it is
       inferred. The inference now takes its own call's slot as a part one
       there too (`g_ov_pl_self`, the greatest fixed point `ov_pl_value`
       already assumed for a call at a tail), so `t` is the handle. Fixture
       `owned-deep-sum-part-param-let-bound` (leak-checked).

       *A function that lends its parameter through one.* `(defn n [^borrow
       l : L] (len (dropn l 1)))` read `l` as consumed -- handed to a slot
       that does not lend -- so its caller never freed what it passed. The
       walk now takes a part slot for a lend whose value may be a node of the
       handle: accepted where the call's value is discarded or lent on (a
       reading callee, a scalar result), refused where it is kept. Over a
       parameter (the lend inference and `ov_dsum_part_param`, under
       `g_ov_part_alias`) a local bound to such a call is the handle too,
       `(let [r (tl l)] (len r))`, so the lend and the part parameter both
       see through it -- `(let [b (tl a)] b)` is a part parameter. Not over a
       local, whose later binding of the call is walked around instead
       (`ov_part_later_init`) and owns its own value.

       *A `^mut` global given a part of its own value back* (2026-12-05).
       `(set! g (dropn g 2))` on a deep sum place was TUR-E0719: R1 took a
       pop, `(match g (Cons v r) r ...)`, but not a call that does the same.
       A part call over the global at a tail of the value -- each part
       argument the global or a node of it a `match` binder names, the
       callee final and never reassigning the global (`owned_sets_places`,
       as a struct place's rebuild call is checked) -- is now R1's
       (`ov_ds_part_call_over_g`) and R2's (`ov_gp_dsum_part_call`). Its
       value is fresh or a node of the old value, and the `set!`'s free
       walks the old value around it (tur-owned-sum-walk's `keep`), as it
       does a pop's. Still refused, safely: one that may reassign the global
       (its own free would take the node it hands back), one under a new
       node (`(Cons v (dropn g 2))`, which the walk would free), a nested
       one (`(tl (tl g))`, whose inner value, when fresh, nothing frees), and
       one with a fresh part argument beside the global. Fixtures
       `owned-deep-sum-place-part-call` (leak-checked) and
       `errors/owned-deep-sum-place-part-call-reassigns`.
     - **A function that rebuilds the deep sum it is handed** (2026-12-05).
       `ins` on a tree, `app` and `rev-onto` on a list -- an arm keeps some
       fields of the node it matches and builds a new node around them --
       leaked every node handed in, and `(vec-push! xs (app (mk 2) (mk 1)))`
       or `(set! g (app ...))` read the result as a view. Freeing the nodes
       in the callee is not safe on its own: a caller may hand `app` a list
       it only lends (a `^borrow` parameter, a binder of a match on one).
       So the analysis has three parts. (1) *Rebuild parameters*
       (`owned_dsum_own_param_mask`, `ov_rb_infer`): every value the body
       hands back is built from fields of nodes the parameters own --
       a constructor over them, the function's own call (or another rebuild
       function's) over them, a binder taken out of a match on one, a fresh
       value -- with each owned name taken once per path. Inferred only
       over final callees, read only from a final callee, and never with a
       `return` in the body. (2) *The caller*: a call whose arguments at
       those slots are all fresh is fresh (`ov_ds_fresh_call`), so it may be
       pushed, stored in a place, returned, or rebuilt again
       (`(app a (app b c))`). (3) *The callee*: each arm of the spine match
       on such a parameter, named once in the body, gets a guarded prologue
       (`ov_param_rebuild_frees`) -- free the containers of the fields the
       arm does not name (`ov_dsum_rest_free_keep`), then release the node
       -- under `(tur-owned-param-own p)`, which the compiled backend folds
       to the own pass's verdict for that parameter (`emit_own_param_owned`:
       every static call site hands an owned value) and which is false
       everywhere else. A function any caller hands a view therefore frees
       nothing, on any call: the nodes it would have freed for its owning
       callers leak, but none is freed under a lender. Still open, leaking
       as before (none a use-after-free): the same rebuild over a let-local
       rather than a parameter, `(match t (Cons v r) (Cons v (Nil)) ...)`; a
       let-local handed to a rebuild call, `(app t (mk 1))` (since taken
       bound, pushed, handed back and lent -- below); a mixed arm that takes one
       field out and rebuilds over another; a rebuild function passed as a
       value, or one in a mutually recursive pair; and a `^mut`
       accumulator. Fixtures `owned-deep-sum-rebuild-param` (leak-checked)
       and `owned-deep-sum-rebuild-param-lent` (leak-checked, `known-leak`).

       *A `^mut` global handed to a rebuild function* (2026-12-05).
       `(set! root (ins root k))` on a deep sum place was TUR-E0719. A
       rebuild call over the global at a tail of the value is now R1's
       (`ov_ds_rebuild_call_over_g`) and R2's (`ov_gp_dsum_rebuild_call`):
       the global named once, at a rebuild slot, or reaching it through a
       chain of rebuild calls, `(ins (ins root 1) 9)`; every other argument
       free of the global and its parts, those at rebuild slots fresh; and
       no callee in the chain reassigns the global. The `set!` frees none of
       the old value (`tur-owned-sum-walk` at depth -1): the call owns it.
       Whether the callee may free what it takes apart is decided over the
       whole program once the places are (`owned_place_rebuild_finalize`,
       after `cps_place_finalize`): yes when the place drops (no thread, no
       multi-shot continuation), no function of the chain reads or
       reassigns the global (`owned_reads_places`, `owned_sets_places`),
       and no counted use of the global runs code that may reassign it --
       a walk over the global that calls the update, say. Then the read
       handed over is marked `owned_place_handoff`, which the base own pass
       takes as an owned argument, and the callee's guarded prologue frees
       on that call as on any owning caller's. Otherwise the callee frees
       nothing it is handed and the old nodes leak; nothing is ever read
       after it is freed. Still refused: a callee that reassigns the global,
       and one handed the global (or a part of it) twice, `(app g g)`, whose
       value would hold nodes it frees. Fixtures
       `owned-deep-sum-place-rebuild-call` (leak-checked),
       `owned-deep-sum-place-rebuild-call-read` (leak-checked, `known-leak`),
       `errors/owned-deep-sum-place-rebuild-call-reassigns` and
       `errors/owned-deep-sum-place-rebuild-call-shared`.

       *A parameter lent to a rebuild call whose value is only read*
       (2026-12-05). `(defn total-of [^borrow l : L] (sum (app l (Nil))))`
       read `l` as kept -- handed to a slot that does not lend -- so lending
       a `^mut` global to `total-of` was a false TUR-E0720, and a local lent
       to it was never dropped. The walk now takes a parameter handed to a
       rebuild slot for a lend where the call's value is discarded or lent
       on, as it does a part slot: the callee frees the nodes only where
       every caller hands it an owner, which a lent parameter is not
       (`elab_owned_param_lent_dsum`), and its value, built over the
       parameter's containers, is fresh only over fresh arguments, so
       nothing frees it. The new nodes leak, and since the callee now has a
       caller that hands it no owner, so does what its other callers hand
       it. Still refused: the call's value as a `match` scrutinee, `(match
       (app l (Nil)) ...)`, whose binders may leave. Fixture
       `owned-deep-sum-rebuild-borrowed-param` (leak-checked, `known-leak`).

       *A rebuild call over a local of its own `let`* (2026-12-05). `(let [t
       (mk 3) u (app t (mk 1))] (sum u))` leaked `u`: a rebuild call's value
       was fresh only over fresh arguments, and `t` is a local. A deep sum
       built over the `let`'s own locals (`ov_dsum_fresh_over_locals`, which
       already took a constructor or an `owned_sum_param_mask` call) now
       takes a rebuild call too, each own slot fresh or an earlier local of
       the `let` bound fresh that the rest of the scope never keeps or
       frees: `u` is dropped at scope exit. A chain, `w (app u (mk 1))`,
       read `u` as bound to a call that may share `t`'s nodes
       (`ov_local_shares`) and leaked `w`; an earlier local of the same
       `let` that is itself fresh over its earlier locals now counts as
       one bound fresh there (2026-12-05), so the last of the chain owns it
       all. Handed back as a function's value -- `(let [.. w (app u ..)] w)`,
       or one arm of it, `(if d u (Nil))` -- such a local left the function
       no fresh source, and every caller leaked what it got: the strict
       freshness walk read `u` as bound to a call that may share `t`
       (`ov_csum_local_why`) before it asked anything else. A deep sum local
       of a `let` the value is in now counts as fresh there when that `let`
       builds it over its own earlier locals (`ov_dsum_fresh_over_locals`,
       which declines when anything else in the `let` keeps or views them;
       2026-12-05). Still open, leaking as before: a local of another
       `let`; such a `u` held by a lambda, or taken apart by a `match`
       first. Fixtures `owned-deep-sum-rebuild-over-local`,
       `owned-deep-sum-rebuild-chain` and
       `owned-deep-sum-rebuild-local-returned` (leak-checked).

       *A rebuild call over a local that an owner takes* (2026-12-05, a
       use-after-free before). `(vec-push! ws (app t (mk 1)))` was accepted
       whenever `t` was a `let` local bound fresh and used once, but a view
       of `t` -- `r` bound by `(match t (Cons v r) r ..)`, or a part a call
       handed back -- still points at `t`'s nodes, and `app` moves their
       containers into the value `ws` now owns: `ws` dropped them and a
       later `(sum r)` read them freed. The callee's own frees were already
       guarded (above), but not the value's owner. Whether a view is read
       after the call is known only once the body is, so R1 marks each
       rebuild call it lets an owner take over a local (`owned_rb_owner`)
       and, every function elaborated, the same exclusivity question is
       asked of it (`elab_owned_check_rebuild_owners`, `ovx_exclusive`): a
       view read after the call is a TUR-E0719 at the argument. A view read
       before the call is fine. The same mark lifted a false refusal: a
       local bound to such a call -- `(let [t (mk 3) u (app t (mk 1))]
       (vec-push! vs u))`, or the end of a chain -- read as one that "may
       hand back its argument 1, which is still held here" and was refused
       (`ov_call_shares_global`); it is now moved in, asked the same
       question. Fixtures `owned-deep-sum-rebuild-local-pushed`
       (leak-checked) and `errors/owned-deep-sum-rebuild-viewed-pushed`.

       *A rebuild call's argument must be the callee's alone* (2026-12-05,
       a use-after-free in the above before it landed). The own pass reads a
       `let` local bound fresh, and a binder of a match on one, as an owner,
       but neither is the only way to its nodes: `(let [t (mk 3) r (match t
       (Cons v r) r (Nil) (Nil))] (app t (Nil)) (sum r))` read `r` after
       `app` freed it -- as did a tail a function handed back, `(tl t)`, the
       list a binder was taken out of, `(app r (Nil)) (sum t)`, the same
       nodes in the other argument, `(app t r)`, and a parameter's binder.
       `owned_rebuild_exclusive_finalize` (after the places are decided)
       now checks every argument at a rebuild slot: the bindings its value
       may share nodes with -- those it was taken out of, and those taken
       out of or bound over any of them, but for the other binders of the
       very match arm that took it apart, which are disjoint -- must not be
       read after the call (a `while` around it counts twice, the other
       branches of an `if` or `match` it is in do not), in another argument
       of it, in a `defer`, or by a lambda. The same check runs at every
       deep-sum argument a callee does not lend, rebuild slot or not: a
       parameter is owned where every caller's argument is, so `(defn fwd [a
       r] (+ (sum (app a (Nil))) (sum r)))` called as `(fwd t r)` handed
       `app` the nodes `r` still read. Otherwise the argument is marked
       `owned_not_exclusive`, the own pass reads it as no owner, and the
       callee frees nothing on any call: the nodes leak. The guard also folds
       to false where the owned drops are stripped (a multi-shot
       continuation may run a call twice, and a shared library's callers
       are not all in the program). Fixture
       `owned-deep-sum-rebuild-arg-viewed` (leak-checked, `known-leak`).

       The check reads a `set!` that gives the argument's own local the
       call's value, `(set! acc (app acc (mk 1)))`, as renewing it: later
       reads of `acc`, and binders of a `let` or `match` bound after that
       over nothing but the new value, view the callee's value, not what it
       was handed (`ovx_renewed`). A binder of the value's own `match` is
       no ancestor of it (`ovx_inner`), and a `^mut` local's patched `set!`
       reads its old value only there, before any later call (2026-12-05).

       *A part of a local, rebuilt* (2026-12-05). `(let [t (mk 3) u (tl t)
       w (app u (mk 2))] (sum w))` leaked `w`'s nodes, as did a part of a
       part, `x (tl u)`, and the value rebuilt again, `z (app w (mk 1))`.
       `t`'s scope walk leaves `u` alone (`ov_part_walk_drop`), so the
       rebuild may take it over, but the base own pass read `u` as no owner
       -- a local bound to a call -- and the callee freed none of its nodes;
       and the exclusivity check read `t`'s walk-but-for-`u` at scope exit
       as a read of `t` after the call. A part call whose value its `let`
       local owns alone is now an owner to the own pass (`owned_part_owner`),
       and a walk that keeps what the call took -- `u`, or a local rebuilt
       from it through a chain of rebuild calls -- is no read of it
       (`ovx_keep_covers`). The same holds for the rebuild pushed,
       `(vec-push! vs (app u (mk 2)))`, also on each turn of a loop whose
       body binds `t` afresh: a binding inside the loop body is renewed on
       each turn, not read by the next one (`ovx_renewed`, which took only a
       `set!` before). Handed back as the function's value, `(let [t (mk
       3)] (app t (mk 2)))` or `(app u (mk 2))` over a part, the function
       was no fresh source and its callers leaked what it built: the strict
       freshness walk now takes a rebuild call whose other deep-sum
       arguments are locals of a `let` the value is in, each at a rebuild
       slot and only lent by the rest of that `let` (`ov_ds_let_lent_else`).
       Fixtures `owned-deep-sum-part-local-rebuilt` and
       `owned-deep-sum-rebuild-local-value` (leak-checked).

       *A rebuild over a local lent straight to a reader* (2026-12-05).
       `(let [t (mk 3)] (sum (app t (mk 2))))` leaked the list `app` built:
       a fresh argument lent to a reading callee is bound for the call and
       freed after it, but a rebuild call over a local was no fresh value.
       One whose deep-sum arguments are each fresh or a local the scope owns
       whole -- bound fresh, or a part of one (`ov_rb_temp_ok`) -- is now
       hoisted the same way (`owned_rb_temp`). Once every function is
       elaborated, `ov_rbo_scan` asks the exclusivity question of each: where
       something read after the call still points into the local -- a
       `match` binder of it, a lambda over it -- the free is dropped (the
       defer's body made `nil`) and the value leaks, as before, while the
       callee, told the same by `owned_not_exclusive`, frees nothing.

       *A use-after-free in a loop* (2026-12-05). `(let [t (mk 3)] (while ..
       (sum (app t (mk 2)))))` released `t`'s nodes on the first turn and
       read them on the second: the exclusivity check walks a `while` body
       twice, but met the call again on the second pass as the call itself,
       not as a read of its argument. The argument is a read there now,
       unless the turn bound or renewed it before the call; the callee frees
       nothing and the value leaks. (A move of such a local into an owner
       in a loop was already TUR-E0005.) Fixtures
       `owned-deep-sum-rebuild-lent-temp` (leak-checked),
       `owned-deep-sum-rebuild-lent-viewed` and
       `owned-deep-sum-rebuild-arg-in-loop` (leak-checked, `known-leak`).

       *A field an arm keeps on some paths only* (2026-12-05). A filter,
       `(Cons v r) (if (> (vec-get v 0) 1) (Cons v (keep r)) (keep r))`,
       leaked the container of every node it dropped: the arm's prologue
       frees only the fields the arm never names, and this one names `v` on
       one path. Each such field is now freed per path, in front of every
       leaf of the arm's value that does not name it
       (`ov_rb_drop_leaves`), under the same `(tur-owned-param-own p)`
       guard. The walk goes down `if`, `match`, `do` and `let`; what lies
       above a leaf may only lend the field -- an `if` test, a `do`
       statement, a `match` scrutinee or a `let` binding of a number read
       out of it -- and a `defer` that names it blocks the free. A take-while
       (the rest dropped with the node), an accumulating partition and a
       tree filter take the same frees, and so does a recursive call bound
       by a `let` before the test, `(let [rest (keep r)] (if .. (Cons v
       rest) rest))` -- once the exclusivity check stopped reading the
       guard as a read of the parameter after that call: `(tur-owned-param-own
       p)` folds to a constant and reads nothing (`ovx_is_own_guard`). Fixture
       `owned-deep-sum-rebuild-filter` (leak-checked). Still open, leaking
       as before: a test that hands the field to a callee that keeps it, and
       a `let` alias of the field. (A parameter lent to such a call, `(defn g
       [t : L] (sum (app t (mk 2))))`, is the lend described above: the
       caller walks `t`, and the nodes `app` builds leak.)

       *Handed out through a hoisted constructor* (2026-12-05). In a unit
       that declares an effect, a constructor's call arguments are bound
       out ahead of it, `(let [__ctlhoist_N (vec-of 9)] (Cons __ctlhoist_N
       t))`, but a plain local argument stays in place. The per-arm
       hand-off (`ov_hand_leaves`) and the early-return one
       (`ov_ret_hands`) read only the hoisted bindings there, so `t` was
       never seen handed out: `(if d (Cons (vec-of 9) t) (Nil))` leaked `t`
       on the `(Nil)` arm, and `(when d (return (Cons (vec-of 9) t)))` on
       the fall-through. Both now read each argument of the constructor,
       the hoisted value for one bound ahead (`ov_unhoist_arg`), when each
       hoisted binding is exactly one argument (`ov_hoist_args_cover`).
       Fixture `owned-deep-sum-handed-out-under-hoist` (leak-checked); the
       effect sweep of round 113's fixtures is clean with it.

       *A parameter taken apart off the top of the body* (2026-12-05). The
       frees of a rebuild parameter went in front of the arms of one `match`
       on it, and only when that match was the body's whole value. A zip or
       a merge takes its second list apart in an arm of the first's match,
       `(Cons v r) (match b (Nil) .. (Cons w s) ..)`, and a take-n under an
       `if`, `(if (<= n 0) (Nil) (match l ..))`: their callers handed them
       owners, and the nodes they took apart leaked (and take-n's whole list
       when n was 0). `ov_rb_spine` now follows the paths of the body's value
       -- a `do`'s value, a `let`'s body, both arms of an `if`, each arm of a
       match on something else -- to every `match` on the parameter, each
       taking the per-arm frees (`ov_rb_match_frees`), and to each leaf that
       never names it, which starts by walking it out under the same guard.
       On the way the parameter may only be lent: each mention an argument
       of a static call to a `^borrow` parameter whose value is a number,
       `(let [n (len l)] (if (< n 2) (Nil) (match l ..)))` (a unique sum's
       base checker already makes any earlier use a borrow). A leaf that
       names it hands it on; one that only lends it to a call there still
       leaks it, as before. Fixture `owned-deep-sum-rebuild-spine`
       (leak-checked).

       *Over a tail call, and a binder taken apart* (2026-12-05). A tree
       delete whose matched node's children are joined, `(join l r)`, was
       inferred a rebuild of `t`, but every node it took apart leaked: the
       frees were refused over a backedge (`ov_has_backedge`), and the test
       for a self call compared against `g_ov_cur_fn`, which the parameter
       pass never set -- it still named the function elaborated last,
       `join`. The pass now names the function being defined
       (`elab_owned_param_handoff`, from `elab_defn`), and the frees no
       longer refuse a backedge at all: they run ahead of the arm's body,
       so a tail call, the function's own included, keeps its jump (a
       filter's `(keep t)` and a `rev-onto` had them all along, by the
       stale name's accident). A node an arm binds and takes apart itself
       -- a rotation's `(match l (Leaf) .. (Node ll lv lr) ..)` under
       `(Node l v r)` -- was copied out of the released node, so it is the
       function's own as well: `ov_rb_match_frees` recurses into each match
       on such a binder along the arm's paths (`ov_rb_spine` for the
       binder), releasing its node and freeing what it binds unnamed, under
       the parameter's guard; a double rotation's binder of a binder too.
       An inner arm that names the binder again, or a match on it off the
       value's paths (a `let` init), still leaks it. Fixtures
       `owned-deep-sum-rebuild-tail-call` (432 B leaked before) and
       `owned-deep-sum-rebuild-binder-taken-apart` (768 B), both
       leak-checked.

     - **A Vec of a sum of containers that is not recursive, and a match
       on a node read** (2026-12-05). `(defdata S (A (Vec int)) (B))` as a
       Vec's or MutableMap's element owned nothing -- `ov_dsum_elem` took
       only a recursive def -- so every element leaked with its storage.
       Such a def is an element now when its table walks
       (`ov_dsum_walkable`): the node walk frees it as it frees a deep sum's
       node. Beside it, for both kinds:
       - a `match` straight on a read of a node element, or on a `let` local
         bound to one, `(match (vec-get v 0) (Nd xs r) (vec-len xs) ..)`,
         was refused (TUR-E0720, "this read borrows a container's
         element"). The match lends the read to its arms, and each arm's
         binders are views of it (`ov_node_arm_alias`): the keep check
         (`ov_g_ok`) and the use-after-discard order (`ov_order`,
         `ov_check_node_match_read`) follow them, so a view used after a
         `vec-set!` of its element, pushed elsewhere, or handed out as the
         match's value is still TUR-E0720;
       - a constructor over a container parameter, pushed, `(vec-push! v
         (Nd xs (Lf)))`, was refused (TUR-E0719). The parameter is consumed
         now (`ov_ds_local`, `ov_csum_move`) -- its callers hand it an owner
         -- and a path that does not push it drops it (`ov_note_move`; a
         take found inside a constructor argument);
       - a take of a node into a local, `(let [t (vec-pop! v)] ..)`, is a
         fresh source (`ov_csum_fresh`), so the local drops it.
       (A Vec or MutableMap of `(Option (Vec int))` came next, and a
       persistent Map of either kind after that, below.) Fixtures
       `owned-sum-elem-node-walk`, `owned-node-elem-match-read` (both
       leak-checked; the interpreter prints the same),
       `errors/owned-node-match-view-after-set`,
       `errors/owned-node-match-view-pushed`.

     - **A Vec or MutableMap of `(Option (Vec int))`** (2026-12-05). A
       nullable container as an element owned nothing, so every Some leaked
       its container. It is an owning element now (`ov_optc_elem`): a Vec
       keeps the niche pointer itself and frees it by the inner container's
       descriptor; a MutableMap keeps a carrier box (`tur_box_some`), which a
       glue entry frees with what it holds (`ov_optc_box_desc`, and a case in
       `emit_owned_glue_dispatch`). R1 and R2 hold for it as for a container
       element: an element read pushed elsewhere is TUR-E0719, and a match
       binder of a read is a view (TUR-E0720 when it is pushed, or used after
       a `vec-set!` of its element). A `(Some xs)` of a container parameter,
       pushed, consumes the parameter; a read passed to a by-value
       `(Option (Vec int))` parameter is a lend when the callee only reads it.
       Three base bugs surfaced on the way, none behind the flag:
       - `(osum (mutmap-get m 1 k))` handed the MutableMap's carrier box to
         a niche parameter as the Vec itself (a garbage length): the
         heap-pointer argument cast took every `TY_APP`, so it cast the box
         before the niche bridge could unbox it. It now leaves an
         int64-spelled niche argument to that bridge, which unboxes a box and
         casts a raw Vec slot word.
       - `vec-remove!` over such a Vec passed the niche pointer to
         `vec-set-o!`'s int64 value parameter (a gcc warning, a clang 15+
         error): the niche argument bridge now checks the callee's emitted
         formal, not just its type.
       - `mutmap-take!` leaked the box it copied the payload out of: it asks
         `tur-mutmap-boxed?` now, which folds to 1 for a niche Option too.
       And one in the interpreter: a Turmeric-bodied generic whose result is
       a bare type variable (`mutmap-take!`, a user `get-it`) returned a
       MutableMap's Option or record word untagged, so the caller's `(Some
       o)` arm matched nothing; the call-return epilogue re-tags it from the
       call site's type, as a leaf call's result is. Fixtures
       `owned-option-container-elem-vec`,
       `owned-option-container-elem-mutmap` (both leak-checked),
       `errors/owned-option-elem-pushed-elsewhere`,
       `errors/owned-option-elem-binder-pushed`,
       `errors/owned-option-elem-view-after-set`, and, without the flag,
       `option-niche-container-elem-args` and
       `turi-generic-value-read-retagged`.

     - **A persistent Map of `(Option (Vec int))`** (2026-12-05). Its maps,
       value boxes and Vecs all leaked: a Map's value rides the same
       carrier box (map-assoc's argument bridge) as a MutableMap's, so it
       takes the same descriptor (`ov_optc_box_desc` from
       `elab_owned_value_desc`), and hamt.c counts the versions holding each
       box and frees it, with its Vec, with the last -- an overwrite, a
       dissoc, a merge, a version dropped, a global replaced. A local moved
       in through map-assoc's `let` is moved itself now (the macro's alias
       carries the move, `owned_alias_of`), so a later use of it is
       TUR-E0005; without that, owning the values would have let
       `(set! gm (map-assoc gm 1 o)) (set! gm (map-new)) (osum o)` read the
       freed Vec. Fixtures
       `owned-option-container-elem-map` (leak-checked),
       `errors/owned-option-elem-map-moved-used-again`.

     - **A persistent Map of a sum of containers; a match binder of a
       global's element read** (2026-12-05). A `(Map int S)` of
       `(defdata S (A (Vec int)) (B))`, or of a deep sum, leaked its
       versions, nodes and Vecs: a node is its own value word (no box), so
       a Map's value of one takes the node's descriptor as a Vec's element
       does (kind 6, `ov_glue_desc_as` no longer refuses it for a Map), and
       hamt.c counts and walks it like a container. A read pushed elsewhere
       says it is another container's element (TUR-E0719) rather than "does
       not build a new one".
       And a use-after-free, also in the Vec/MutableMap cases of the two
       bullets above: `(match (vec-get gv 0) (A xs) (do (set! gv ..)
       (vec-len xs)))` freed `xs` under the arm. A `let` of the read already
       counted the global while it ran, so the `set!` parked its free; a
       `match` on the read does now too (`elab_owned_place_rewrite_match`
       takes an element read of a place whose elements it owns). Fixtures
       `owned-sum-elem-map`, `owned-elem-match-binder-across-set` (both
       leak-checked), `errors/owned-node-map-read-pushed`.

     - **A struct with an `(Option (Vec int))` field, as an element and as
       a local** (2026-12-05). `(defstruct Row [n : int xs : (Option (Vec
       int))])` leaked the field's Vec everywhere but a struct global: in a
       Vec, MutableMap or Map of Rows, and in a Row local. Such a struct is
       an owning element now (`ov_optc_cstruct`, `ov_cstruct_elem_d`): its
       glue frees the field by the inner container's descriptor
       (`ov_cstruct_field_desc`), and a global `(Vec Row)` is a place (it
       was TUR-E0722). R1 holds at the constructor -- the field takes `None`
       or a fresh option -- and R2 at the read: `(.xs (vec-get v 0))` is a
       borrow (`ov_cstruct_field_of`), so a binder of it used after a
       `vec-set!` of its element, an element bound with `let` and read
       after one, or a binder pushed elsewhere is TUR-E0720. A Row passed
       to a function that only reads it is lent (`ov_param_candidate`), and
       a builder over an `(Option (Vec int))` parameter, `(defn mkrow [o]
       (Row 2 o))`, is a fresh source where its argument is
       (`ov_struct_param_mask`, `g_ov_fresh_optc`). A Row local whose field
       was bound fresh drops it at scope exit (`ov_struct_field_drops`, with
       `ov_optc_free_of` as the free), through a rename, an `unwrap`, a
       `let` of the field, a branch or a loop. A fresh Row handed straight
       to a reader, `(rsum (Row 1 (Some ..)))`, `(rsum (mkrow (Some ..)))`,
       `(rsum (mk))`, is freed after the call, and one a `do` discards
       there (`ov_fresh_struct_fields`, `ov_bound_value_drops`,
       `ov_discard_fresh`). A Row built over an option local, `(let [o
       (Some ..) r (Row 1 o)] ..)` or `r (mkrow o)`, holds it: the local's
       walk follows the field (`ov_ctor_local_slots`,
       `ov_masked_call_fields`, `ov_ctor_param_slot`), and the local's own
       drop frees it. Pushing such an `r (mkrow o)` is TUR-E0719, as it is
       for a container field's `(wrap v)`: the builder may hand back what
       the local still holds.
       And a use-after-free, flag on and independent of the option: a
       field read of a global's element, `(let [o (.xs (vec-get g 0))]
       (set! g (vec-new)) (vec-len o))`, read the freed Vec -- the field
       form hid the element read from the counting rewrite, so the `set!`
       freed it at once. The rewrite looks through field forms now
       (`ov_form_field_operand`), and the free is parked until the binder
       is done, for a `let` or a `match` binder, across a `set!`,
       `vec-set!`, `mutmap-set!` or a callee that reassigns the global.
       `tur --interpret` refused the `let` case (TUR-E0720, "a `let` whose
       value picks between reads"): it elaborates the read under an effect
       unit's operand hoist, `(let [__ctlhoist_N (vec-get g 0)] (.
       __ctlhoist_N xs))`, which the check did not see through; it does
       now, so both engines take it.
       And `mutmap-take!` of any value the map runs glue for -- a struct of
       containers, a Row, a struct with a closure, an `(Option Pos)` --
       leaked the box the map kept it in: the take copied the value out,
       but `(tur-mutmap-boxed? m)` folded to 0 under the flag, so the delete
       freed nothing. It answers 1 there now (the delete frees the box
       alone; what the value holds is the caller's). A take of an optional
       struct handed straight to a reader, `(psum (mutmap-take! m k h))` or
       `(psum (vec-pop! v))`, leaked the payload box flag on or off; it is
       stamped as a fresh argument now (`call_takes_elem`) and the payload
       freed after the reader, as a `let` of it frees it at scope exit.
       And, a base fix (flag on or off): a struct that owns its closures,
       built fresh and handed straight to a function, `(call (Cb 2 (fn
       ..)))`, `(call (mk k))`, or taken from a map straight into one,
       `(call (mutmap-take! m 2 2))`, leaked the closure -- no `let` owned
       it. Such an argument is bound to a hidden `let` now
       (`elab_call_bind_fnfield_args`, `elab_fnfield_own_arg_temp`), which
       frees its closures after the call unless the callee keeps the struct
       (the escape walk over `nonretain_fnfield_param_mask`), as a `let`
       the program wrote does (`fnfield-struct-lent-by-value-freed`).
       Not yet: a getter that returns a parameter's field, a `^mut` Row
       local's `set!`, and a function that returns a Row local's field or
       an arm's binder of it still leak the field's Vec. Fixtures
       `owned-struct-option-elem`, `owned-struct-option-local`,
       `owned-global-elem-field-read-held`, `owned-mutmap-take-glued-box-freed`,
       `fnfield-struct-arg-lent-straight-freed` (all leak-checked),
       `errors/owned-struct-option-elem-read-kept`; and
       `errors/owned-global-container-set` drops its Vec of optional Vecs,
       which is no longer refused.

     - **A Vec, MutableMap or Map of a sum holding closures** (2026-12-05).
       `(Vec (Option (fn [int] int)))`, a `(Vec H)` of `(defdata H (On
       (fn [int] int)) (Off))`, a `(Result (fn ...) E)` or a generic
       `(Slot (fn ...))` owned nothing as an element, so every closure leaked
       (the Vec too, a local one), and a global of one was TUR-E0722. Such a
       sum -- closures beside scalars and plain structs, inline or boxed --
       is an owning element now (`ov_fsum_elem`): its element is a box
       holding the sum, as a glued sum's is, and the glue drops the live
       constructor's closures (`emit_owned_glue_sum_closures`) and payload
       boxes before the container frees the box; a global of one is a place.
       R1 holds at the push (a constructor whose closures are fresh or
       locals, moved; a take; a call that builds one) and R2 at the read: a
       `match` binder of a read is a view, so one called after a `vec-set!`
       of its element, or kept, is TUR-E0720, and an element read pushed
       elsewhere TUR-E0719. A take of one, `(match (vec-pop! v) (Some f)
       (f 2) None 0)` or bound by a `let`, hands the caller the closures,
       which the base sum-closure drop frees once the arms only invoked them
       (`sum_tail_builds_fresh_closure`). Fixtures `owned-closure-sum-elem`,
       `owned-closure-sum-take-dropped` (both leak-checked),
       `errors/owned-closure-sum-elem-read-kept`.
       Outside a container, flag on or off (2026-12-05): a sum of closures a
       function returns, matched in place or bound, a constructor matched in
       place, a non-generic defdata of closures, a named function as the
       payload, `(On inc1)`, and a sum over a closure local of the same `let`
       are freed by that drop now
       ([returned-sum-closure-payload-never-dropped](../archive/returned-sum-closure-payload-never-dropped.md)).
       So is a struct local's field of one, and a function's `let` local or
       field of one handed out as the let's value, `(let [o (B (fn ..))] o)`
       ([struct-field-closure-sum-never-dropped](../archive/struct-field-closure-sum-never-dropped.md)).
       Under the flag a `^mut` global or a Vec takes that `let`-returned sum
       as fresh when the local is named nowhere else
       (`ov_csum_let_local_returned`; fixture `owned-closure-sum-let-returned`).
       So is a field of a struct local built fresh there, `(let [w (V (B (fn
       ..)) 3)] (.b w))`, when the local is read elsewhere only for scalar
       fields (`ov_csum_let_field_returned`; fixture
       `owned-closure-sum-field-handed-out`). A field built from a global, or
       a local the program names elsewhere, is still refused
       ([closure-sum-field-handed-out-leaks](../reported/closure-sum-field-handed-out-leaks.md)).
       Flag-independent: a field read off a struct a call returns fresh,
       `(match (.b (get-v 10)) ..)`, binds the struct to a temporary whose
       drop frees the fields (`elab_bind_closure_sum_struct_temp`,
       `fn_returns_fresh_struct_field`; fixtures
       `struct-field-closure-sum-from-call-freed` and `-kept`). The flag side
       of that read, `(set! keep (.b (get-v 10)))` and a Vec push of it, is
       taken when the callee builds the field fresh and hands its struct out
       (`owned_csum_fields_fresh`, `ov_cstruct_field_fresh`; fixtures
       `owned-closure-sum-field-from-call-taken` and
       `errors/owned-closure-sum-field-from-call-not-fresh`).

     - **A Vec, MutableMap or Map of a sum holding containers and closures**
       (2026-12-05). `(defdata M (Both (Vec int) (fn [int] int)) (No))` as
       an element was neither a node sum the table walk frees (a closure
       field is not walkable) nor a by-value closure sum (it is a node), so
       a global `(Vec M)` was TUR-E0722 and a local one leaked. A
       non-recursive, non-generic defdata whose only unwalkable fields are
       closures is an owning element now (`ov_dsum_clo_elem`): the glue
       drops the live constructor's closures (`case` per tag in
       `emit_owned_sum_glue_dispatch`), then walks the node by its table,
       which frees the containers and the node. Globals of one (Vec,
       MutableMap, Map, `^thread-local`) are places. R1 holds at the push as
       for any sum of closures (`ov_csum_value_why`: fresh closures, moved
       locals, a take, a call that builds one; a global's closure is
       TUR-E0719), and R2 at the read: a closure or container binder of a
       read kept, pushed elsewhere, or used after the element is replaced
       is TUR-E0720, and an element read pushed elsewhere TUR-E0719. A local
       of `M` (`(let [m (mk 1)] ..)`), a fresh scrutinee `(match (mk 2)
       ..)` and a take (`vec-pop!`, `vec-remove!`, `vec-replace!`,
       `mutmap-take!`) are freed by the same glue (`ov_csum_local_type`,
       `ov_csum_free_named`). Still leaking, never freed twice -- the local
       is kept whenever a binder leaves the arm: a binder of a local's
       `match` handed out of the arm (`(let [m (mk 1) h (match m (Both xs
       f) f ..)] ..)`, a function returning its argument's closure or Vec
       binder) or pushed into another owner, and a closure binder a lambda
       captures (the lambda's env owns the capture, so the scope does not
       lend it, `ov_lam_lends`). Fixtures `owned-node-sum-closure-elem` (leak-checked),
       `errors/owned-node-sum-closure-elem-read-kept`.

     - **A use-after-free: a sum local built over other locals, moved into
       an owner** (2026-12-05). `(let [xs (vec-of 1 2 3) o (Some xs)] (set!
       g o) (set! g (None)) (vec-len xs))` read the freed Vec, and so did a
       push of `o` and a `vec-set!` over it, a defdata `(A xs)`, a closure
       `(On f)` called after, a `let` alias of the sum, and a sum over a
       `defn` parameter whose caller kept using its argument: moving `o`
       moved `o` alone, though its new owner frees what its constructor
       took. Moving a sum local now moves the locals its constructor took
       with it (`ov_sum_local_take_built`), at a push and at a place's
       `set!`, so a later use is TUR-E0005; a `defn` parameter in there is
       consumed (its caller's later use is TUR-E0005), and a global's value
       in there is refused at the move (TUR-E0719), as it is written at the
       move itself. Fixtures `owned-sum-local-over-locals-moved`
       (leak-checked), `errors/owned-sum-local-moves-built-locals`.

     - **A struct global whose field holds a recursive sum of containers**
       (2026-12-05). `(defstruct S [n : int l : L])` over `(defdata L (Cons
       (Vec int) L) (Nil))`, as `(def ^mut g : S ..)`, was TUR-E0722 on its
       first `set!`. A struct place's patch walks containers and boxed
       leaves, not a field's nodes, and a field read of one is not counted,
       so making it a place would free nodes a `(.l g)` read still holds.
       A struct whose fields own nothing but deep sums is therefore no place
       (`ov_struct_dsum_leak`): its `set!` frees nothing -- the nodes the old
       value lets go of leak, never freed twice, as before the flag -- and
       R1 still holds at the value (`elab_owned_check_leaky_set_value`),
       since what it keeps no one else may free. The value is the struct's
       constructor here, each deep-sum field read by the deep-sum place's
       walk (`ov_ds_tail`, with the global's field as its place, `gpath`):
       fresh nodes and containers, locals and `defn` parameters moved in,
       the field kept, pushed under a new node or popped, a part or rebuild
       call over it (which frees nothing there: the field is no owner). A
       local of the struct's type is moved in, R1 at the constructor it was
       built with; a builder handed nothing that owns anything, `(mk-s 3)`,
       and another global of the type are taken whole. A field store
       `(set! (.l g) ..)` leaks the same way. Refused (TUR-E0719): a deep
       sum place's value (`(S 1 h)`, which `h`'s next `set!` frees), a
       builder handed a container its caller keeps, another struct's field;
       a local moved in and used again is TUR-E0005. Still TUR-E0722: a
       recursive sum in a struct field beside a container, a closure or
       another owner (the struct is a place there, and its patch would have
       to walk the field), and one in a struct nested in the global's. A
       move-only global handed by value to a function read as a move of
       the global, so `(set! g h)` from another such global marked `h`
       moved; since 2026-12-05 a read never moves a global
       ([global-of-move-only-type-passed-by-value-moves-it](../archive/global-of-move-only-type-passed-by-value-moves-it.md)). Fixtures
       `owned-struct-dsum-field-leaks` (not leak-checked: it leaks by
       design; the interpreter prints the same),
       `errors/owned-struct-dsum-field-not-owned`. **Found and fixed on the
       way** (base language): a `match` binder of a closure field bound by
       the default arm is emitted as an `int64_t` word, but a branch merge
       handed it on assigned it uncast to its `void *` temp -- a C
       `-Wint-conversion` warning (`sum-closure-payload-fresh-call-kept`);
       the binder's C type is recorded now
       (`emit_localvar_record_ctype`), so the merge casts it. And
       `(set! g (Link f g))` left a global marked moved after the store
       (TUR-E0005 on the next read, flag on or off); a global its own new
       value consumed holds that value now, as a local does
       (`global-set-consumes-own-value`).

     - **A use-after-free: a `match` binder of a global's value moved into
       an owner** (2026-12-05). `(match gh (On f) (set! cg f))` over an
       immutable `(def gh : H (On (fn ..)))`, `(vec-push! v f)` of the same
       binder, `(vec-push! keep xs)` of a node's Vec out of `(match gl
       (Cons xs r) ..)` or out of the field of a struct global of deep sums
       above, `(match (.l gs) ..)`: the binder has no `let` init, so R1 took
       it for a local of its own and moved it, and the new owner freed what
       the global still held -- a heap use-after-free on the next read.
       A global place's binder was already R2's (a kept view, TUR-E0720);
       a global that is no place had nothing. R1 now walks a binder to its
       scrutinee (`ov_binder_shares`, through field reads and binders of
       binders): one of a global's value, a borrowed view, a container's
       element or a local bound to one of those is that holder's still,
       TUR-E0719, at a push, a closure place's `set!` and a struct place's
       closure field. A parameter's binder is unchanged -- moving it out
       makes the callee consume the parameter. Fixture
       `errors/owned-global-binder-moved-into-owner`. A `^mut` struct
       place's Vec-field binder is R1's, TUR-E0719 (2026-12-06,
       [owned-struct-place-binder-moved](../archive/owned-struct-place-binder-moved.md),
       `errors/owned-mut-struct-place-binder-moved`). So, since 2026-12-17,
       is every place's binder: R2's place walk refuses only one held past a
       `set!`, so a move into another owner went through for an optc, csum or
       dsum place and a struct place's optc/csum field
       ([owned-sum-place-binder-moved](../archive/owned-sum-place-binder-moved.md),
       `errors/owned-sum-place-binder-moved`). The place's own value may
       still take a part of itself back, a pop in the arm (`(match gl (Cons v
       r) (set! gl r))`, `ov_ds_binder_of_g`).

     - **A global whose type owns closures and nothing else** (2026-12-05).
       `(defdata Ch (Link (fn [int] int) Ch) (End))` as `(def ^mut g : Ch
       (End))` was TUR-E0722 on its first `set!`; so were a generic
       recursive `(Hook int)`, a sum of a `^copy` struct of a closure, a
       struct holding a recursive closure sum, an `(Option E)` of a
       recursive sum with a closure arm, and a closure sum or struct whose
       initial value is a global's closure (`(Run keep-me)`). Each is no
       place now (`ov_clo_leak`: the type reaches no container, and every
       ADT it reaches through sums, structs, Options, generic arguments and
       recursion holds closures, plain values or itself; a heap, opaque or
       refined type is out), and only where it would otherwise be refused
       (`ov_global_leaks`, a place stays a place). Its `set!` frees
       nothing -- the nodes and closures the old value lets go of leak, as
       with the flag off -- and R1 holds at the new value
       (`ov_clo_refusal`, from `elab_owned_check_leaky_set_value`): every
       closure in it is fresh, a builder's result, a local or parameter
       moved in (a parameter is consumed, so its callers hand over an
       owner), a part of the global's own value (a push `(Link f g)`, a
       pop `(match g (Link f t) t ..)`, `(.c holder)`) or of a global
       without `^mut`. A `^copy` struct local is copied, not moved --
       nothing frees its closures. Refused (TUR-E0719): another `^mut`
       global's value or closure, which its own `set!` frees under this
       one, named whole or through a `^copy` struct; a container's
       element; a field of a value whose holder frees it. A sum place's
       binder is R2's (TUR-E0720). A `match` on the global or a `^borrow`
       parameter reads it, and since 2026-12-05 so do a `let` of it,
       `(let [c g] ..)`, and a by-value argument, which moved the global
       (TUR-E0005 at its next read, flag on or off:
       [global-of-move-only-type-passed-by-value-moves-it](../archive/global-of-move-only-type-passed-by-value-moves-it.md)).

       The same mode takes a container whose elements own something no
       container frees yet -- `(Vec Ch)`, `(Vec (Option P))` of a struct
       holding a closure, an `(Option (Vec Ch))` -- bare, or in a struct
       or a sum beside closures and plain values (`(Reg (Vec Ch) (fn ..))`,
       `(Busy (Vec Ch))`). Nothing frees a container of such a type: every
       drop of one (a local's scope, a place's `set!`, a struct part, an
       outer container's descriptor) asks `ov_drop_eligible` first, so a
       local of one is not dropped either. `ov_clo_walk` counts it as
       owning nothing anything frees, and a bare one needs no R1 at all.
       Still TUR-E0722 then (leak mode since, below): a container
       something does free beside the
       closures or in a sum (`(defdata T (Node (Vec int) (fn ..) T) ..)`;
       a struct of a deep sum beside a Vec), and a container global
       started from another global's container. Fixtures
       `owned-global-closure-chain-leaks`, `owned-global-closure-sums-leak`,
       `owned-global-unowned-elements-leak` (none leak-checked: they leak
       by design; the interpreter prints the same),
       `errors/owned-global-closure-chain-not-owned`,
       `errors/owned-global-closure-leak-not-owned` (both engines);
       `errors/owned-global-closure-sum-set`, whose three cases are all
       accepted now, is retired.

       A struct or `(Option Pos)` global with no container in it, started
       from another global's option -- `(def ^mut t : T (T q 0))`, `(def
       ^mut o : (Option Pos) q)` -- does not own the box it holds and was
       TUR-E0722; it takes the same mode now (`ov_clo_walk` reads a plain
       struct's Option as nothing it must free, and no place frees one
       here). Its `set!` frees nothing; a local moved in or a fresh call
       is what it takes, and an element read or another global place's
       value is R2's (TUR-E0720), as for any global. A struct of a
       container started that way was still refused (leak mode since,
       below). Fixture
       `owned-global-shared-option-leaks`; `errors/owned-global-unowned-init`
       keeps the container case.

     - **A parameter a function takes apart and hands a part of**
       (2026-12-05, three use-after-frees). `(defn grab [t : L] (match t
       (Cons xs r) (vec-push! keep xs) ..))` -- a `match` binder of a
       by-value parameter moved into an owner, or stored in a container
       place -- consumed nothing R1 could see: the base compiler moves a
       local argument in, but a global handed to it, `(grab h)`, was only
       marked moved for the rest of the caller, so a function calling it
       twice put one Vec in `keep` twice and the next `set!` of `keep`
       freed it twice. The binder now consumes the parameter it views
       (`ov_binder_consumes_param`, at a push, a closure owner and a place
       `set!`), so its bit is in `own_param_mask` and a caller handing it a
       global's value is refused (TUR-E0719) -- through a function that
       hands its own parameter on, and for a slot of a struct or sum of
       closures too, which R1's call check used to skip. A lambda's
       parameter is its caller's: a binder of one moved into an owner is
       refused. Beside it, a container place's `set!` took any local: a
       binder of a global's value, `(match h (P xs k) (set! gv xs))`, or a
       `let` alias of one, `(let [c g2] (set! gv c))`, gave `gv` what the
       global keeps (freed at the next `set!`); both are refused now.
       Fixtures `errors/owned-global-part-taken-by-callee`,
       `owned-param-part-taken-from-local` (leak-checked).
       Its first cut ran the struct-or-sum-of-closures slot check for copy
       types too, so an `int` element read bound by a `let`, or an `int`
       global, pushed into a `(Vec int)` was refused as "bound to another
       container's element" / "a global, which keeps it"
       (`owned-mut-move-reset` failed); a copy value holds nothing a part
       could be taken from, and is skipped. Fixture
       `owned-push-copy-value-from-read` (leak-checked).

     - **A read never moves a global** (base language, 2026-12-05). A `let`
       of a global of a by-value struct or sum, or a by-value argument of
       one, marked the global moved, for every function elaborated after
       it, so its next read or `set!` was TUR-E0005. The mark is gone for
       such a global (`binding_global_read_not_moved`; `^unique`, linear
       and affine ones keep it); it gave no safety, since the emitter never
       counts a global's value as owned and R1 refuses a move of it, or of
       a part of it, into an owner
       ([global-of-move-only-type-passed-by-value-moves-it](../archive/global-of-move-only-type-passed-by-value-moves-it.md)).
       Fixtures `global-move-only-read-twice`, `owned-global-place-read-twice`
       (leak-checked).

     - **A global no place frees keeps what it holds** (2026-12-05;
       TUR-E0722 retired). The last refusals of a global's `set!` were
       the shapes no place describes: a struct nesting a struct with an rc
       handle beside its Vec, a sum that holds itself at another type
       (`(Nest (Vec A))` in a `(Nest A)`), a struct whose sum field holds a
       struct with an optional Vec, and a global started from another
       global's container or option (`(Some keep)`, `(S (vec-new) q 0)`).
       Each now takes the leak mode the closure and deep-sum globals took
       before: its `set!` frees nothing, so the old value leaks -- never
       freed twice, as nothing else frees what a global holds (a read of
       one is a borrow, a move of one is refused) -- and a read held across
       the `set!` stays valid. R1 holds at the new value
       (`ov_leak_refusal`): a part that owns nothing is taken; a
       constructor part by part; a fresh `rc/of` over such a part, or an
       `rc/clone` (a count the global keeps); a part of the global itself
       or of a global without `^mut`, or a view of one; a value R1 at a
       push knows (a container, an optional one, a glued sum, a struct of
       containers, a deep sum's node, a sum of closures, a closure) by
R1's own rule; any other local moved in (using it again is
       TUR-E0005); a `defn` parameter consumed, so a setter, `(defn put [c
       : C] (set! g (S c 2)))`, takes what its callers hand over (a global
       or a container's element handed to it is TUR-E0719 at the call, a
       caller before the setter's definition included); any other call as
       a local bound to it would be (`ov_call_shares_global`: one that may
       hand back a global's value, or an argument still held here, is
       refused). A container's element and another `^mut` global's value
       are TUR-E0719 -- the last because that global may be a place whose
       `set!` frees it. A global started from a place's value that the
       program also reassigns stays R2's (TUR-E0720 at the initial value).
       With these gone TUR-E0722 had no shape left (an `^atomic` global is
       an 8-byte scalar), so the check and its message are removed and
       `tur explain TUR-E0722` says it is retired. Fixtures
       `owned-global-container-set-leaks`,
       `owned-global-sum-container-set-leaks`,
       `owned-global-unowned-init-leaks` (the three `errors/` fixtures that
       were TUR-E0722, now run; none leak-checked: they leak by design;
       the interpreter prints the same), `errors/owned-global-leak-not-owner`
       (both engines).
     - **A sum a factory builds over its closure parameter** (2026-12-05).
       `(defn mk [f : (fn [int] int)] : Box (B f))` returns a fresh sum: the
       constructor's argument is a heap `{ shim, fn, env }` re-pack box
       minted there, whose drop frees the box alone (the env stays the
       caller's, or becomes the box's when the caller hands over a lambda
       written at the call -- `__tur_polybox_adopt`). So while a carrier
       sum function's freshness is stamped, a non-stack re-pack of one of
       its own closure parameters counts as fresh (`ov_csum_param_box`),
       and a local bound to a call of such a function hands back none of
       its arguments. `(set! g (mk (fn ..)))`, a setter `(set! g (mk f))`,
       a sum local of `(mk ..)` set into a global, and `(vec-push! v (mk
       cl))` were TUR-E0719 and now pass. Fixture
       `fn-param-sum-factory-into-owner` (both engines, flag on or off).

     - **Found and fixed on the way** (base language, 2026-12-05).
       - A use-after-free from round 121's closure-sum drop: a `let` local
         of a by-value recursive sum of closures, `(Link (fn ..) (Link (fn
         ..) (End)))`, is already freed node by node, its closures with it,
         by the spine drop (`drop_localowned_<T>`); the closure-sum drop
         freed the live arm's closures a second time
         (`sum_closure_payload_walk_fmt` now leaves such a type to the spine
         drop). Fixture `sum-closure-recursive-local-dropped`
         (leak-checked).
       - A fresh by-value recursive sum as a `match` scrutinee, `(match (mk
         3) ..)`, was never freed: only a `let` local got the spine drop.
         The scrutinee is bound to a hidden `let` local when its arms keep
         no part of it (`elab_hoist_localowned_scrutinee`), and the spine
         drop frees it after the match. Fixture
         `byvalue-recursive-fresh-scrutinee-dropped` (leak-checked).
       - A `match` binder of a closure field stored into a constructor's
         closure field, `(match h (On f) (On f) ..)` or `(Link f (End))`, was
         boxed a second time -- the binder already holds the field's fat
         handle -- so calling the new field jumped into the handle (a
         crash, flag on or off). The constructor's argument loop now skips
         any `is_fat` binding, as `elab_fn_value_to_fat` does. Fixture
         `closure-binder-restored-in-ctor`.
       - A `(fn ...)`-typed parameter handed to a GENERIC constructor's
         function field, `(defn push [f : (fn [int] int)] (On f hook))` for
         `(defdata Hook [A] (On (fn [A] A) (Hook A)) ..)` (or a generic
         struct's), was TUR-E0001 "expected (fn [A] : A), got (fn [int] :
         int)", where a `let`-bound lambda or a global passed. The
         parameter is the poly carrier, and the box that makes it a fat
         handle for a constructor's field wanted a ground field type; the
         field is now instantiated from the parameter's own signature
         (`A := int`) first. Fixture `generic-ctor-fn-field-takes-fn-param`.

     - **A `^mut` deep sum local** (2026-12-05). `(let [^mut acc (Nil)]
       (while .. (set! acc (Cons (vec-of i) acc))) (sum acc))` never freed
       a node. A `^mut` local of a deep sum bound fresh now owns its value
       as a deep sum place does (`ov_mut_dsum_local`): each `set!` is read
       by the place's R1 (`ov_ds_tail`, the local as its `g`) -- a push
       frees nothing, a pop or a part call the node it drops, a fresh value
       all of the old one, a rebuild call over the local what the callee
       takes apart (the callee frees it) -- and is patched to walk the old
       value against the new one at the `set!` (`ov_mds_patch`); the scope
       frees the last. A local moved in must be a `let` local bound fresh:
       a match binder of another deep sum is a view of nodes that sum still
       holds, so `(set! keep l)` walking out the old `keep` freed what `t`
       read. The rest of the scope must only lend the local (the scope
       walk, the `set!`s exempt), and a later binding of the `let` may not
       hold a view of it across a `set!` (`ov_mds_viewfree`); otherwise the
       local leaks, as before. Fixtures `owned-deep-sum-mut-local`
       (leak-checked) and `owned-deep-sum-mut-local-viewed` (leak-checked,
       `known-leak`: a part call's result, a match binder or another `^mut`
       local holding a view across a `set!`). A lambda that reads such a
       local reads a copy compiled and the local under `tur --interpret`
       ([aggregate-mut-captured-by-lambda-copied-compiled](../archive/aggregate-mut-captured-by-lambda-copied-compiled.md)).
     - **A deep sum local handed out on some paths** (2026-12-05). `(let [t
       (mk n)] (when d (return t)) (Nil))` leaked on both paths: a `return`
       of the local made the scope walk give up (the local leaked where it
       stayed), and a function with a `return` was never a fresh source (the
       caller leaked what it got). The scope walk now lets a `return` hand
       the local out (`ret_hand`, noted on the return's `owned_hands` so the
       pushed drop skips it there), and a local handed out on one arm of the
       let's value is dropped on the others (`ov_cond_handoff`, as a
       container local already was), by the deep-sum walk (`ov_dsum_drop_call`).
       A function stays fresh with `return`s when its body is fresh with
       each leaving leaf yielding nothing (`ov_dsum_body_fresh`) and each
       return's value is fresh or a local its scope hands to that return
       (`ov_dsum_rets_fresh`); the inferences over parameters still require
       no `return`. The same holds for a `^mut` deep sum local
       (`ov_mut_dsum_local`): when the scope hands it out as the value or by
       a `return` -- from inside a loop -- its `set!`s are still patched and
       the scope does not drop it; handed out by some leaves of the value
       only, `(if d acc (Nil))`, the others walk out what the `set!`s left
       there, after their own value. Still open, leaking as before: a part
       call over the local on another arm (`(if d t (tl t))`), a leaf that
       leaves (`(if d acc (return (Nil)))`), a conditional hand-out the
       scope reads in place (`(sum (if d acc (Nil)))`, a nested `let` of
       it). A `^mut` container local handed out on one arm,
       `(set! acc (vec-of 1 2 3)) (if d acc (vec-of 0))`, leaked the same
       way; `ov_cond_handoff` now takes it as `ov_ret_drops` does (no
       alias, no move-reinit pair), each `set!` patched to free what it
       replaces, so a leaf drops the one container left. Fixtures
       `owned-deep-sum-handed-out-per-path`,
       `owned-deep-sum-mut-local-handed-out` and
       `owned-mut-local-handed-out-on-arm` (all leak-checked).
     - **A `^mut` optional-container local** (2026-12-06). `(let [^mut o
       (Some (vec-of 1))] (set! o (Some (vec-of 2 2))) ..)` leaked every
       Vec it held: an `(Option (Vec int))` local was dropped only when it
       was not `^mut`. One bound fresh now owns its value
       (`ov_mut_optc_local`): a `set!` to a fresh value is patched to free
       the container it replaces (`__ov_mut_old`), and the scope drops the
       last -- in a loop, on a `when`, after a read. The scope may hand the
       local on -- as the let's value, on one arm of an `if`, by an early
       `return`, or as a push argument, `(vec-push! w (let [^mut o ..] ..
       o))` -- and then drops it on the other leaves only (`ov_hand_leaves`,
       each kept leaf wrapped with its free); a function whose result is
       such a hand-off is a fresh source (`owned_optc_handed`, read by
       `ov_optc_fresh` and by a return's `owned_hands`). The interpreter
       makes the same R1 decisions (`ov_mut_optc_local` in `mark_only`
       mode). Still leaking, never freeing early: a `set!` to a value that is
       not fresh -- a parameter, `(set! o (Some p))`, or the local's own
       payload, `(match o (Some v) (set! o (Some v)))` -- a match binder
       held across a `set!`, and a lambda that writes the local, which lives
       in a cell the pass does not drop
       ([owned-container-in-mut-cell-never-dropped](../reported/owned-container-in-mut-cell-never-dropped.md)).
       Handing the cell's value to an `^own` slot is TUR-E0719
       (`errors/owned-mut-optc-captured-handed-to-own`): a lambda still
       reads it. Fixture `owned-mut-optc-local` (leak-checked).
     - **A `^mut` carrier-sum local** (2026-12-16). `(let [^mut s (mk k)]
       (set! s (mk 5)) (rl s))` over a `(Result (Vec int) cstr)` leaked
       every Vec it held, as the optional container did. The same rewrite
       takes it now, by the sum's own freshness (`ov_csum_fresh`) and free
       (`ov_csum_free_named`): each `set!` to a fresh value frees the value
       it replaces, and the scope frees the last -- in a loop, on a `when`,
       on one arm of an `if`. Narrower than the optional container: a value
       the scope hands on (the let's value, a `return`) is left as it was,
       and so is the interpreter's R1 (no `mark_only` pass). A sum that also
       holds closures frees its containers; its closures still leak
       ([mixed-container-closure-sum-local-partly-leaks](../reported/mixed-container-closure-sum-local-partly-leaks.md)).
       Fixed with it: `ov_mut_optc_local` and `ov_mut_dsum_local` ran their
       tail-use test before setting the current function, so a tail call of
       whichever function was checked last read as a self call (a back
       edge), and the local was declined. Every other entry point the
       elaborator calls while it elaborates a body now sets it first too
       (`OV_ENTER`, 24 of them;
       [owned-pass-stale-current-function](../archive/owned-pass-stale-current-function.md)).
       Fixtures `owned-mut-container-sum-local-set` (leak-checked; 9536 B
       in 342 allocations before), `owned-mut-container-sum-local-kept`
       (values: a view across a `set!`, a value built from the old one, a
       copy, a global, a stored binder, an early `return`) and
       `owned-mut-local-tail-call-after-callee` (leak-checked: each local's
       reader defined right before the function; 2296 B in 82 allocations
       before).
     - **A container of `(Result C E)`, and a sum local of containers and
       closures** (2026-12-06). A `(Vec (Result (Vec int) cstr))` (or a
       MutableMap or Map of one) leaked every element's Vec: a by-value sum
       of containers that is neither a node nor a glued sum had no element
       kind. It is one now (`ov_vcsum_elem`), freed through kind-5 glue
       that drops the live constructor's containers by their descriptors,
       then its closures and payload boxes (`emit_owned_glue_sum_containers`)
       -- with R1 at a push, R2 views for a read's binders (a view held
       across `vec-set!` is TUR-E0720,
       `errors/owned-result-elem-view-across-set`), and a take (`vec-pop!`,
       `mutmap-take!`, `vec-replace!`) a fresh source. A local of
       `(Result (Vec int) (fn [int] int))` was never dropped at all: the
       local's free now takes the containers (`ov_csum_local_type` admits a
       closure beside a container and binds it `_`), and the base drop of a
       fresh sum local takes the closures -- which it now also does for
       `(Result int (fn [int] int))` from `ok`/`err`, flag or no flag (a
       plain payload on the other arm, `(ok n)`, read as not fresh, and a
       `Vec`/`cstr` binder read as an escape of the closure). Still
       leaking: a `^mut` one that is `set!`, an early-returned one, and a
       fresh one passed straight to a reader (its closure)
       ([mixed-container-closure-sum-local-partly-leaks](../reported/mixed-container-closure-sum-local-partly-leaks.md)).
       Also fixed (pre-existing, flag on): a persistent Map's constructor
       literal value, `(map-assoc m 1 (ok 5))`, leaked its value box -- the
       literal's open type hid the by-value sum, so the map's value probes
       read the binding's type instead. Fixtures `owned-result-elem`,
       `owned-mixed-sum-local-dropped`, `owned-map-literal-ctor-value-freed`,
       `result-closure-local-dropped` (all leak-checked).
     - **A struct with a `(Result C E)` field** (2026-12-06). `(defstruct H
       [r : (Result (Vec int) cstr) n : int])` leaked the field's Vec as a
       local, and as an element of a Vec, MutableMap or Map: a struct field
       holding a by-value sum of containers had no drop and no element kind.
       A local bound fresh now frees it (`ov_slocal_csum_field`,
       `ov_csum_field_drop_call` -- the field bound and freed as a sum local
       is). Such a struct is an element kind (`ov_vsum_cstruct`): its glue
       walks the field in place (`emit_owned_glue_struct_fields` calls
       `emit_owned_glue_sum_containers` at the field's member path). R1 holds
       at a push of a constructor over a global, a parameter or another
       element's field (TUR-E0719); R2 makes a field read of an element a
       borrow of the element (TUR-E0720 when held across `vec-set!` or
       pushed elsewhere). A fresh struct passed straight to a reader,
       discarded, or read for one field, `(rl (.r (mkh 3)))`, `(.n (mkh 5))`,
       is bound and its owned fields freed after the call -- for an
       `(Option (Vec int))` field too, whose field read leaked the same way.
       Still leaking, never freeing early: a match binder of the field
       handed out, and a `(Vec (Option (Result (Vec int) cstr)))` element
       ([struct-sum-field-handed-out-leaks](../reported/struct-sum-field-handed-out-leaks.md)).
       Fixtures `owned-struct-result-field` (leak-checked),
       `errors/owned-struct-result-field-view-across-set`,
       `errors/owned-struct-result-field-payload-kept`,
       `errors/owned-struct-result-field-global-arg`.
     - **A struct handed out by an early `return`** (2026-12-06). `(let [b
       (B (vec-of 1 2) 2)] (when d (return b)) (B (vec-of 3) (.n b)))` leaked
       on both paths, for any struct of containers (a plain `(Vec int)`
       field, an `(Option (Vec int))` or a `(Result (Vec int) cstr)` one):
       the local was not dropped on the path that leaves without it, and the
       function was no fresh struct source, since the inference read only
       the body's value. Now each owned field of the local is dropped on the
       other paths (`ov_sv_cond_handoff` takes a `return` of the whole
       local as handing the field, and builds the optional-container and
       sum-field drops too), and a function every `return` of which hands
       out a struct built fresh, or a local of the function bound to one
       whose fields nothing else keeps (`ov_struct_local_returned_fresh`), is
       a fresh source -- the caller frees what it reads, and a push takes it
       (which was TUR-E0719 before). A struct handed on as the `let`'s value
       is dropped by a body `return` of another value too
       (`ov_owe_xfer_returns`). A local whose field another binding names
       (`k (.xs b)`) is no such source, and leaks as before. Fixture
       `owned-struct-early-return` (leak-checked).
     - **A sum field of a struct local handed out** (2026-12-06). `(let [h
       (H (mk 2) 7)] (if d (.r h) (mk 1)))` -- a function whose value, on
       some leaves, or whose `return` hands out the `(Result C E)` or
       `(Option C)` FIELD of a fresh struct local -- was no fresh sum
       source: the freshness check read a `let` whose value is the field
       itself, not each leaf of an `if` or `match`, nor a `return`. So the
       caller freed neither arm. A leaf (or a returned value) may now be such
       a field read when the local was built over a fresh sum
       (`ov_csum_fresh` / `ov_optc_fresh` of the constructor's argument, or
       a struct a call builds fresh whole) and every other use of the field
       lends it (`ov_let_sum_field_owned`, the field walk with the leaves'
       own drops taken as given). One field handed out on two leaves, through
       a helper, on a loop's `return`, or after the field was lent, is fresh
       the same way. A fresh struct read for a sum field under an effect
       unit's operand hoist, `(let [__ctlhoist_N (mkh 3)] (.r
       __ctlhoist_N))`, is bound and freed after the call as the plain read
       is. Fixture `owned-struct-sum-field-handed-out` (leak-checked).
     - **A struct local moved into a rebuild and read there** (2026-12-06).
       `(let [h (H (mk 2) 1)] (rl (.r (keep-h h))))` -- a fresh struct local
       handed whole to a function that hands it back, whose value is read
       for a field a callee lends, lent whole, `(sumb (keep-b b))`, or read
       for a field as the value, `(.xs (keep-b b))` -- leaked every
       container: the read's hoist ran when the call was elaborated, before
       the local's `let` knew the local handed all of itself to the call
       (`owned_whole_xfer`), and declined. When the local is named once in
       its scope, only under `let`, `if`, `match`, `do` or call ancestors,
       its `let` now marks it handed on and runs the hoist again on a copy
       of the read's node, written over it when the hoist binds something
       (`ov_xfer_into_read`); otherwise the local leaks as before. Under a
       loop, a lambda or beside a view of the local the read still leaks,
       since the hoist frees right after the call. Alongside, a field of an
       inline part read out of a rebuild of a fresh struct, `(.zs (.inn
       (keep-out (mk-out))))`, no longer fails to compile: the part read put
       back an init whose rebuild source its scope had bound out
       (`ov_rebuild_leftovers`), naming an undeclared `__ov_xfer_t` in C. And
       that bound-out rebuild is now taken for what it is: its value owns the
       struct's parts too where the rebuild is deep and its source was
       (`owned_xfer_deep` on `__ov_xfer_res`), and a part read through it
       accepts it as the rebuild (`ov_is_xfer_let`). So `(keep-out
       (mk-out))` of a struct nesting a part of containers, bound, read for
       any field or pushed, frees every container, and the push of `(let [o
       (mk-out)] (keep-out o))` is no longer refused (TUR-E0719)
       ([nested-part-read-through-rebuild-of-fresh-leaks](../archive/nested-part-read-through-rebuild-of-fresh-leaks.md)).
       A rebuild whose new part comes from a global or a second parameter,
       `(Out gin (.tag o))`, still leaks its source
       ([rebuild-with-part-from-elsewhere-leaks](../reported/rebuild-with-part-from-elsewhere-leaks.md)).
       Fixtures `owned-struct-moved-into-rebuild-read`,
       `owned-part-read-over-rebuild-of-fresh` (both leak-checked).
     - **A struct local handed on whole on some arms only** (2026-12-06).
       `(let [h (mkb 3)] (if c (vec-len (.xs (keep-b h))) 0))` -- the local
       moved into a rebuild read on one arm -- and `(let [h (mkb 3)] (if c h
       (mkb 1)))` -- the local the value on one arm, another fresh struct on
       the other -- leaked the local on the arm that never named it, and the
       second's function was no fresh source, so both arms leaked. The arms
       of an `if` or `match` above the read that never name the local now
       drop it whole before they run (`ov_xr_arm_drops`), and an `if` arm
       yielding another fresh struct counts as handing the local on, with
       the same drop on that arm (`ov_rebuild_src_nodes_x`'s drop slots,
       `ov_whole_struct_drop_before`) -- whole and nested parts, optional and
       sum fields. A later binding taking the `if` gives up the leftover
       compare a rebuild there would get (the scope-exit compare would read
       what the arm freed). Alongside: the read's hoist runs under a builtin
       (`(println (vec-len (.xs (keep-b h))))` leaked), and a read two field
       reads deep, `(vec-len (.ys (.inn (keep-o o))))`, re-runs the hoists
       of the reads and the call around the inner one, as their own
       elaboration would have, instead of stopping at the inner one (which
       leaked the part's container). The same two-deep read as the
       function's value in an effect unit, where the operand hoist binds the
       inner read, `(let [__ctlhoist_N (.inn (keep-o o))] (.ys
       __ctlhoist_N))`, is a fresh source when the struct it binds is fresh
       and the read takes the one field of it that owns anything
       (`ov_let_yields_fresh`). A local moved in there, `(let [o (mkp 2)]
       (.ys (.inn (keep-p o))))`, whose part holds a second container, leaked
       it: the `let`'s retry bound the inner read `(.inn (keep-p o))` out and
       copied it into its node, where the retry of the read around it no
       longer found it to read through, so only the hoist's `let` held the
       part, and it drops nothing. The part read's entry now follows the copy
       (`ov_fsrc_parts_rehome`), so the read is the chain's and frees `zs`.
       A consuming getter
       that reads through a typed identity, `(defn tagk [o : O] (.tag
       (keep-o o)))`, is the field read of its argument too, so its result is
       fresh where the argument is and the argument's other parts are freed
       -- on both engines: the interpreter binds the read's call operand
       ahead of it, `(let [__ctlhoist_N (keep-o o)] (.tag __ctlhoist_N))`,
       which refused `(vec-push! g (tagk (mko 6)))` there (TUR-E0719) while
       the compiled build took it. A getter reading two deep, `(defn ys-of
       [o : O] (.ys (.inn o)))`, through an identity at the base or not, is
       stored at each call as that chain of its argument, `(.ys (.inn X))`
       (`elab_owned_inline_chain_getter`): a fresh argument's other
       containers are freed (it leaked them), a global's or an element's is
       a view, and `(vec-push! xs (ys-of (mko 4)))` is no longer refused
       (TUR-E0719). A function that only reads its parameter through an
       identity, `(vec-len (.tag (keep-o o)))`, lends it
       (`ov_is_sv_recv`), so the caller frees the argument. Fixtures
       `owned-struct-handed-on-one-arm`,
       `owned-part-leaf-read-value-effect-unit`, `owned-getter-through-identity`,
       `owned-getter-two-deep` (leak-checked). A let bound to a field that
       owns nothing, `(let [p (.pos e)] (vec-push! h p))` with `Pos` of
       ints, is a copy like `(vec-push! h (.pos e))`, not an alias the
       struct still owns: it was refused (TUR-E0719, `ov_local_shares`);
       fixture `owned-plain-field-alias-pushed`. Found on the way, a
       base leak: in an effect unit a function whose tail builds a struct
       over a fresh sum, `(G (ok k) 7)`, leaked the sum's box -- the tail
       `let` the operand hoist makes is emitted inline and never handed the
       box's owned mark to the hoist binder
       ([ctl-hoisted-sum-box-into-struct-field-leaks](../archive/ctl-hoisted-sum-box-into-struct-field-leaks.md),
       fixture `ctl-hoisted-sum-box-into-struct-field`).
     - **The JIT's cc fallback read the first compile's glue types**
       (2026-12-05, a compiler use-after-free). `tur jit` that declines a
       program falls back to the cc path in the same process; the owned
       analysis's table of element types it emits free glue for
       (`g_ov_glue_types`) still held the first compile's types, whose arena
       was gone -- an ASan use-after-poison, and a stale read in a Release
       build, on any program with a container of deep sums or glued sums.
       A fresh compile now clears it, with the other per-compile notes
       (`elab_owned_reset_places`). `tests/run-flags.sh`
       `jit-cc-fallback-reentry-owned-glue` forces the fallback.
     - **A by-value discharge of a carrier node** (base language,
       2026-12-05, a use-after-free with or without the flag). The own pass
       frees, on an arm that moves one recursive field out, the box of a
       by-value field it does not hand on (`emit_own_arm_field_discharge`,
       SHALLOW). That holds for a by-value product, whose field is an inline
       box; for a sum on the carrier the field IS the next node, so `(match
       l (Cons v r) r ...)` over a `(defdata L (Nil) (Cons (Vec int) L))`
       freed the tail it handed out. The shallow discharge now applies to
       by-value products only. Fixture `carrier-sum-tail-moved-out` (flag
       off; it still leaks the node, as
       [sum-with-container-arm-node-never-freed](../reported/sum-with-container-arm-node-never-freed.md)
       records).
     - **A builder callback's result, only read** (2026-12-05). `(defn use
       [f : (fn [int] (Vec int))] (let [v (f 3)] (vec-len v)))` leaked every
       result: `v` might be a global's (a getter handed in), and demanding a
       building function at every call, as a push of `(f 3)` does, would
       refuse a getter handed to a function that only reads. The drop is now
       soft (`ov_fnparam_call_soft`): it is built, and every call of `use`
       by name is checked once the facts are final (`ov_fnsoft_check`). A
       call handing in anything but a function that builds a new container
       -- a getter, a lambda returning what it captured, a parameter handed
       on -- or a use of `use` as a value, or an exported `use`, cancels the
       drop (emptied, as a tentative lend's is) instead of refusing the
       program. Fixtures `owned-builder-callback-result-read`
       (leak-checked) and `owned-builder-callback-result-kept`.
     - **A macro's own local in a refusal** (2026-12-04). `(Sum (vec-of e))`
       with `e` a parameter was refused with "'__vw': argument 2 of
       'vec-push!' ..." pointing into `stdlib/vec.tur` -- the name and place
       of `vec-of`'s own binding. TUR-E0719 now follows such a `__` local
       back to the expression it was bound to and reports that: "'e':
       argument 2 of 'vec-push!' ...", at the `e` the program wrote.
     - **A struct built over a parameter** (2026-12-04). `(defn wrap [xs]
       (Holder xs (vec-len xs)))` -- a smart constructor -- returned a struct
       nobody counted as fresh: `(let [h (wrap (vec-of 1 2))] ...)` leaked
       both containers, `(vec-push! hs (wrap (vec-of 3)))` was refused
       (TUR-E0719: the struct is not one the Vec can own), and `(eat (wrap
       (vec-of 7)))` leaked. The deep sum's parameter mask now covers a
       struct result too (`ov_struct_param_mask`): the parameters each path
       builds the struct over, each taken at most once and otherwise only
       lent. A call whose arguments there are fresh is a fresh struct
       (`ov_struct_whole_fresh`), so the local owns it, a container may take
       it (each masked argument must be one it can give up), and a lending
       callee's argument is bound first and its containers freed after the
       call (`elab_owned_hoist_fresh_args`). A local handed to it, `(let [v
       (vec-of 1) h (wrap v)] ...)`, is held by the struct as a constructor
       written there holds it (`ov_holder_field`, `ov_alias_move_init`):
       the inference records the one field each parameter lands in on every
       path (`owned_struct_param_fields`), and `v`'s own scope frees it once
       `h` is done. A function that hands such a struct back, `(let [v ... h
       (wrap v)] h)` or `(defn mk [v] (wrap v))`, is in turn one built over
       its parameter or a fresh source (`ov_rb_tail`, `ov_p_leaf`, and a
       `let` whose value is its last binding, `ov_let_last_value`); the
       same reach takes a deep sum through a wrapper, `(defn via [xs]
       (sum-of xs))` (4400 B leaked over 50 calls before, 0 now). Fixture
       `owned-struct-built-over-arg`.
     - **A struct nesting a part of containers, from a call** (2026-12-04).
       A local bound to a call that returns `(Outer (Inner (vec-of 1 2 3))
       (vec-of 1))` dropped nothing at all: the call path asked whether the
       struct could be a container's element (`ov_cstruct_elem`), which a
       nested part rules out, so even `tag` leaked. A fresh struct of that
       shape now owns its top-level containers, and its parts' when the
       value built every inline part fresh too (`ov_struct_deep_fresh`): a
       constructor tree of fresh containers, or a call of a function the
       inference records as building them so (`owned_struct_deep`, a
       greatest fixed point like the rest) -- a builder with no parameters,
       one built over fresh arguments (`(mk (vec-of 1))` of `(defn mk [ys]
       (Outer (Inner ys) (vec-of 1)))`), each branch of an `if`, or a `let`
       local handed on as the value (`owned_xfer_deep`, the hand-off now
       walking the parts' paths too). The local then drops each nested
       container down its path (`ov_struct_nested_drops`, whose path walk
       still refuses a use that keeps one), and a fresh argument of that
       shape hoisted into a temporary before a lending call
       (`elab_owned_hoist_fresh_args`) drops its parts' containers with
       its own. A struct built over a container
       local it holds, `(let [v (vec-of 1) h (wrap v)] ...)`, owns its
       other fields (`ov_masked_call_partial`; `tag` leaked before), and
       the hold reaches a local written into a nested part, `(mk v)`: the
       field map records a nested part's container by its leaf
       (`OV_SLOT_LEAF`), and the holder walk follows that path. Handed out
       of its `let` instead -- `(let [v (vec-of 1) c (wrap v)] (use c) c)`,
       or on to a rebuild, `c2 (add c 4)` -- the struct takes such a local
       with it, as a deep sum does (`ov_struct_fresh_over_locals`: each one
       an earlier binding bound fresh, not `^mut`, named there once and
       only lent elsewhere); the local's own drop refuses, since its holder
       leaves. A rebuild of one over its source, `(defn add [o k] (Outer
       (.inn o) (vec-of k)))` on a local `o`, is deep where the source is
       (`owned_struct_deep` for a rebuild over a parameter: every tail a
       constructor of fresh containers and the source's, `OvRb.shallow`
       otherwise), and the source frees what the result does not hold by a
       word compare against every leaf of it, at any depth
       (`ov_leftover_leaf_drops`) -- a rebuild may move a container between
       a part and the top, `(Outer (Inner (.tag o)) (.ys (.inn o)))`, which
       a compare of top-level fields alone would free while the result
       still held it. A local bound to a part on a container's path, `(let
       [o (mk0) i (.inn o)] ...)` -- a copy of the part -- is walked at the
       rest of the path (`ov_part_alias_walk`, a rename `j i` of it too, and
       under a holder, `(let [v .. c (mk v) i (.inn c)] ...)`): only lent,
       `o` still frees the part's containers; handed out of the scope, they
       stay kept. Fixture `owned-struct-nested-fresh` (33600 B leaked
       before, 0 now). Still open, leaking as before: a part handed out
       through a call or a nested `let`, `(idi i)`, or a by-value struct
       handed to a function that returns its part, `(defn inn-of [o] (.inn
       o))`. (One local written into two fields: the next bullet.)
     - **One local in two fields** (2026-12-04, P5). `(let [v (vec-of 1) c
       (mk2 v v)] ...)`, `(H v v)` or `(Outer (Inner v) v)` leaked `v` every
       time: the hold took a local written into one field only, so the
       struct dropped neither and `v`, read as moved, was never freed. The
       hold now takes each slot the local is written into, down a
       constructor's nested parts too (`ov_holder_fields`,
       `ov_ctor_local_slots`, `ov_masked_call_fields`; `(Outer (Inner v)
       (vec-of 1))` leaked as well), and walks the struct at each: the
       struct frees none of them, `v`'s scope frees it once. Moved into a
       container instead -- `(vec-push! g (mk2 v v))`, a local of it, a
       `mutmap-set!` or `map-assoc` -- the element glue freed the Vec twice
       (a use after free at 68ebdaf5): now TUR-E0719, "it writes one local
       into two of its fields" (`ov_value_slot_dup`, over a constructor's
       arguments and a builder's parameters its value holds, down the
       parts). Fixtures `owned-struct-local-in-two-fields` (8960 B leaked
       before, 0 now), `errors/owned-push-local-in-two-fields`.
     - **A container of structs nesting parts of containers** (2026-12-04,
       P7). A Vec, MutableMap or Map of `Outer [inn : Inner tag : (Vec
       int)]` owned nothing: `ov_cstruct_elem` left a nested part out (the
       glue walked top-level fields only), so every pushed struct leaked,
       containers and parts alike. Now an element struct may nest inline
       parts whose fields are plain values, plain structs, containers with a
       descriptor and such parts again (`ov_nested_cstruct`,
       `ov_cstruct_part`; no closure, optional or sum inside a part), and the
       glue walks each part in place, `__g->inn.ys`
       (`elab_owned_cstruct_field`, `emit_owned_glue_struct_fields`). A push
       moves a value that owns all of it: a constructor whose part
       arguments are owners in their turn -- a part built here, or a local
       of one, moved (`ov_part_arg_refusal`) -- or a call whose result
       makes its parts fresh or hands on its source's (`owned_struct_deep`;
       anything else is TUR-E0719, as a top-level field not known fresh
       is). A `let` of a part or of a container down a part's path, `(let
       [i (.inn o)] ...)`, marks the local lent (`owned_field_lent`), so it
       cannot be pushed while the alias lives. A read lends as before, and a
       function whose parameter of such a struct only reads down its parts,
       `(sumo (vec-get g 3))` of `(+ (vec-len (.ys (.inn o))) ...)`, lends it
       (the parameter walk follows the chain of field reads to it). A take,
       `(vec-pop! g)`, owns every part (`ov_struct_deep_fresh`), handed
       straight to a reading callee too -- a gap for flat structs of
       containers as well, `(sumr (vec-pop! g))` leaked the element's
       containers before. A function that builds the struct over a part it
       is handed, `(defn mko [i : Inner] (Outer i (vec-of 1)))`, records that
       parameter (`owned_part_param_mask`: the parameter flows into the value
       once, and with it taken for an owner of its containers the body makes
       the value and its parts fresh, as `owned_sum_param_mask` does for a
       container parameter), so `(vec-push! g (mko (Inner (vec-of 1 2))))`
       or `(mko i)` of a local `i` moves an owner; a parameter, a global or
       `(.inn o)` there is TUR-E0719. A builder that calls it, `(defn mk4 []
       (mko (Inner ..)))`, is a fresh source (`ov_rb_tail`). This was a false
       refusal the nested check above introduced; before it, a call whose
       part was not fresh -- `(mk5 (mk0))` of `(defn mk5 [o] (mkb2 (.inn o)
       (vec-of 1)))` -- was pushed and leaked. Fixture
       `owned-nested-struct-elems` (Vec, MutableMap and Map; three levels
       deep; a closure beside a part; a global Vec; a consumed parameter; a
       part-parameter builder).
     - **A rebuild handed straight to a push** (2026-12-04, P5). `(vec-push!
       g (add o 2))` over a local `o` the push moves -- or over a fresh
       struct, `(add (mk0) 3)` -- leaked what `add` replaced of its source
       (`o`'s old `tag`), flat or nested: the leftover drops of a rebuild ran
       only for a `let`'s value. A `^own` slot now rewrites such an argument
       the same way (`ov_own_arg_leftovers` into `ov_rebuild_leftovers`):
       the result is built, then each container of the source it does not
       hold, by a word compare at any depth, is freed before the slot takes
       it. The source's parts are compared too when the value it was bound
       to made each fresh (`owned_xfer_deep` for the compare; the move had
       to check as much), and a fresh source's when it built them fresh, so
       `(newi o)`, which replaces the part, frees the old one. Fixture
       `owned-push-rebuild-leftovers` (23680 B leaked before, 0 now).
     - **A container field of a `let`'s own struct local as its value**
       (2026-12-04, P5). `(let [o (H (vec-of 1) (vec-of 2 3))] (.tag o))`
       leaked the field every time: `o` kept it, since the value leaves the
       scope, and nothing took it for an owner, so a local of it was not
       dropped and a push of it was TUR-E0719. Such a `let` now yields a
       fresh container (`ov_let_yields_fresh`): `o` is not `^mut`, the field
       is a plain container the initializer makes fresh (a constructor's
       fresh argument, or a call that makes the whole struct fresh, `(mk0)`),
       and `o` is only lent in the body and never written through
       (`ov_scope_walk` at that field). `o` frees its other fields, the value
       is an owner: dropped by a local, pushed, and a function returning it
       is a fresh source. Fixture `owned-let-field-handed-out` (4480 B leaked
       in 160 allocations before, the push refused; 0 now).
     - **A `^borrow` getter is a read** (2026-12-04, P7). `(defn tag-of
       [^borrow o : H] : (Vec int) (.tag o))` called on an element read,
       `(tag-of (vec-get g 0))`, was TUR-E0720 wherever the plain field read
       `(.tag (vec-get g 0))` is a lend -- handed to a reading callee, bound
       to a local, returned as a read. Such a getter (one `^borrow` parameter
       of a by-value struct of containers, a body that is that parameter's
       container field) is taken for the field read it is
       (`ov_projection_param`, in `ov_read_container`, `ov_read_call` and
       `ov_read_arg_expr`). Moved into another container it is refused as the
       field read is. A getter whose parameter is NOT `^borrow`, `(defn
       keept [o : H] (.tag o))`, consumes its argument, so an element read
       there stays TUR-E0720 (flat or nested; 68ebdaf5 accepted the nested
       form only because a Vec of nested-part structs was not owned there).
       Fixtures `owned-borrow-getter-read` (Vec and MutableMap, a local, a
       function returning the read), `errors/owned-borrow-getter-read-kept`.
       Writing it turned up a base interpreter bug, a MutableMap's struct
       value read back untagged under `--interpret`
       ([turi-mutmap-struct-value-read-untagged](../archive/turi-mutmap-struct-value-read-untagged.md)).
     - **A `^borrow` getter of a struct local** (2026-12-04, P5). `(let [o
       (H ..)] (vec-len (tag-of o)))`, or `(let [t (tag-of o)] ...)`, leaked
       all of `o`: a struct local handed to a call is lent only to a
       parameter the callee lends (`owned_struct_lend_mask`), and a getter
       returns its parameter's field, so `o` was taken as kept. The scope
       walk now reads `(tag-of o)` as `(.tag o)` (`ov_sv_projection`, in
       `ov_is_v_var` and `ov_ok`): lent to a reading callee, an alias of the
       field in a local, written through, or the `let`'s value
       (`ov_let_yields_fresh`, where `o` frees its other fields and the value
       owns this one). The alias is a field binding as `(.tag o)`'s is
       (`ov_local_shares`, `owned_field_lent`), so moving it into a
       container, or `o` while it lives, is TUR-E0719 -- both a use after
       free at 68ebdaf5. Fixtures `owned-borrow-getter-local` (11840 B leaked
       in 400 allocations before, 0 now),
       `errors/owned-borrow-getter-alias-pushed`,
       `errors/owned-borrow-getter-owner-pushed`.
     - **A field read of a struct built right there** (2026-12-04, P5).
       `(vec-push! g (.tag (mk 3)))`, `(let [t (.tag (mk 3))] ...)` and
       `(vec-len (.n (mk 3)))` leaked every container of the struct the read
       did not take, and the push was TUR-E0719: the read is no local whose
       scope frees them. Such a read now binds the struct to a `let` of its
       own, `(let [__ov_fsrc_N (mk 3)] (.tag __ov_fsrc_N))`
       (`elab_owned_hoist_fresh_field_src`, at the dot read and at a getter
       call), as a program naming it does: the scope frees what the read
       leaves and hands the field out as the `let`'s value
       (`ov_let_yields_fresh`). A struct of plain values, containers and
       parts of them only (`ov_cstruct_part_fields`) that the source makes
       whole-fresh; a read through parts, `(.ys (.inn (mko 9)))`, takes a
       container leaf of a deep-fresh one, and so does `ov_let_yields_fresh`
       for a `let`'s value read through parts of its local. It runs before
       the control hoist, whose own `let` -- every dot read over a call, in a
       unit that declares an effect -- bound the struct with no scope to free
       it (56 B a read) and hid a part read from the chain (a false
       TUR-E0719); a part read that hoist already bound is read through and
       put back when nothing comes of it. The control hoist's own `let`, made
       after the owned pass, is never taken for a struct local handing a
       field out (its local frees nothing): a read the owned hoist leaves
       alone -- a struct with a closure field -- stays TUR-E0719 when pushed
       there, as it is with no effect. A container read whose `let` would not
       yield it fresh is left as it was too, for the call's argument hoist
       (`(sum2 (.ys (keep (make-box 7))))`). A constructor written there in
       such a unit, `(.tag (H (vec-of 1) (vec-of 2 2) 0))`, comes with its
       arguments bound by the control hoist, `(let [__ctlhoist_N (vec-of 1)
       ..] (H __ctlhoist_N ..))`, and is that constructor (`ov_unhoist_ctor`;
       112 B a read before). Engines answer alike: the interpreter keeps the
       hand-off and adds no drops. Fixtures
       `owned-fresh-struct-field-read` (672 B in 24 allocations leaked at
       68ebdaf5, the push refused), `owned-fresh-field-read-effect-unit`
       (both pushes refused at 68ebdaf5),
       `errors/owned-ctlhoist-field-read-not-owner`.
     - **A part of a struct built right there** (2026-12-04, P5). `(let [i
       (.inn (mk0))] ...)`, `(ilen (.inn (mk0)))`, `(vec-push! g (.inn
       (mk0)))` and a function returning `(.inn (mk0))` leaked the struct's
       other containers and the part's, and the push was TUR-E0719. The read
       of an inline part binds the struct as a container read does; its
       `let` yields the part whole (`ov_let_yields_part`: the struct and its
       parts fresh, every container under the part only lent there), so
       `ov_struct_whole_fresh`, `ov_struct_deep_fresh` and a function's
       rebuild tail (`ov_rb_tail`) take it for a fresh struct: a local of it
       drops it, a Vec of parts owns it, and the function is a fresh source.
       A field read of the part, `(.ys (.inn (mk0)))`, reads back through the
       part's `let` (`s_fsrc_parts`) and takes the container leaf alone.
       Fixture `owned-fresh-struct-part-read` (5488 B in 196 allocations
       leaked at 68ebdaf5 with the pushes left out, which it refused).
       Still open: a branch returning different leaves of one local,
       `(if c (.ys (.inn o)) (.tag o))` (112 B, as at 68ebdaf5).
     - **A getter of a part** (2026-12-04, P5). `(defn inn-of [o : Outer] :
       Inner (.inn o))`, by value or over a `^borrow` parameter, and a getter
       of it, `(inn2 o)`, are the read `(.inn o)` of their argument
       (`ov_part_projection_body`), as a container field's getter is: a step
       of a struct's field chain (`ov_sv_chain`), so `(.ys (inn-of o))`,
       `(ys-of (inn-of o))` and a `let` of `(inn-of o)` are that local's
       part and leaf; over a fresh struct the call binds it as the part read
       does (`ov_let_yields_part`, `s_fsrc_parts`). The chain also reads
       through the control hoist's `let` of a receiver in a unit with an
       effect, `(let [__ctlhoist_N (binn o)] (.ys __ctlhoist_N))`, which left
       the local undropped there (56 B a read, also at 68ebdaf5 without the
       effect). A function whose value is a leaf of its struct local beside
       an alias of the leaf's part, `(let [o (mk0) i (.inn o)] (.ys (.inn
       o)))`, is a fresh source too: the field-read branches of
       `ov_let_yields_fresh` walk the later bindings by name, as its local
       branch does (56 B a call before). A part alias or getter pushed into
       another owner stays TUR-E0719. Fixtures `owned-part-getter` (224000 B in 8000 allocations
       leaked at 68ebdaf5 with its pushes left out, which it refused),
       `errors/owned-part-getter-alias-pushed`.
     - **A part of an element** (2026-12-04, P7). An inline part of an
       element read, `(.inn (vec-get vs 0))`, is a borrow of that element,
       as a container field of it is (`ov_cstruct_field_of`). Since a Vec
       frees the parts its elements nest, `(let [i (.inn (vec-get vs 0))]
       (vec-set! vs 0 (mk0 9)) (ilen i))` read the freed part (a heap use
       after free under ASan; a leak at 68ebdaf5); it is TUR-E0720 now, and
       so is storing the part in a new struct, `(Outer (.inn (vec-get vs 0))
       ..)`, which built cleanly before only because nothing freed it under
       the copy. A getter of a part over an element read, `(ilen (binn
       (vec-get vs 0)))`, by value or `^borrow`, is a read as the field's is
       (`ov_projection_param`; a false TUR-E0720 before). Under the
       interpreter's hoist, `(.ys (.inn (vec-get vs 0)))` hoists twice, and
       the inner `let`'s body no longer named the element: the read was a
       false TUR-E0720 there alone (`ov_macro_value` stops at a hoisted field
       read). Fixtures `owned-element-part-reads`,
       `errors/owned-element-part-held-across-set`.
       A `vec-set!` through a Vec *parameter*, which leaked the element it
       replaced as at 68ebdaf5 (112 B a call), frees it since 2026-12-04
       (below, "Two parameters bound to one container").
     - **What a `do` discards, and takes** (2026-12-04, P5/P7). A fresh
       owning value that a `do`, a `while` body or a branch of either
       discards -- `(do (mk0 1) 0)`, `(do (vec-of k 1) k)`, `(vec-pop! vv)`
       as a statement -- is bound where it falls and freed there
       (`ov_free_discarded`); it leaked before. A take of a container's
       element, `(vec-remove! vv 0)`, is a fresh value: a `let` of it drops
       it, a lending callee's argument is freed after the call, a read
       through it frees the rest, and a function that returns one is a fresh
       source (`ov_rb_tail`, `ov_struct_whole_fresh`). Pushing one, `(vec-push!
       g (vec-remove! vv 0))` or `(vec-push! g (.tag (vec-remove! vs 0)))`,
       was a false TUR-E0719. Fixture `owned-discarded-fresh-values` (268800
       B in 9600 allocations leaked at ff798fcd with its pushes left out,
       which it refused).
     - **A global's element held across a take** (2026-12-04, P7). A read
       straight out of a global's container is counted for its `let`'s
       scope, which parks the global's `set!` and its discards -- but a take
       hands the element to the taker, which frees it (now more than ever,
       above). So `(let [x (vec-get G 0)] (vec-pop! G) (vec-len x))` read
       freed memory once takes were freed, and with a `let` of the pop in a
       callee, `(let [y (vec-pop! G)] ..)`, it already did at ff798fcd (a
       struct element). Each function now records the global places it may
       take from (`owned_takes_places`: a take on the global, a struct
       place's container field or a `let` alias of either, the global handed
       to a parameter that may take, and its callees'), and the parameters it
       calls (`owned_takes_callp`), so that a call site adds what the function
       value it passes there takes -- `(vec-each xs (fn ..))` takes what the
       lambda's body does, nothing for most. A held read used after a take,
       or after a call that may take, from its global is TUR-E0720, checked
       once every callee's facts are final, so a taker defined after its
       caller is seen (`elab_owned_resolve_deferred_reads`). A call through a
       function value the function cannot see into (a parameter of its own,
       a closure read out of a container) is taken to take. A Vec or
       MutableMap global only: a persistent Map or Set has no take. Fixtures
       `owned-global-read-across-nontaking-calls`,
       `errors/owned-global-read-held-across-take`,
       `errors/owned-global-read-held-across-taking-call`,
       `errors/owned-global-read-held-across-taking-lambda`,
       `errors/owned-global-map-read-held-across-take`.
     - **A read lent to a call, and the rest of the call** (2026-12-04, P7).
       A read passed to a lending callee borrows its element until the call
       returns, and the call's later arguments run after the read. Only a
       call *head*, `((vec-get c i) args...)`, was checked against its
       arguments; now every lent read is (`ov_lent_read_ok`): a later
       argument may not drop or replace one of the read's container's
       elements -- `(use2 (vec-get v 1) (do (vec-set! v 1 ..) 0))` read the
       freed element at ff798fcd -- nor, for a global, take one (`(use2
       (vec-get G 1) (pop-g))`); and the call itself, run while the read is
       lent, may not drop one through the container handed to it beside the
       read, `(h (vec-get v 1) v)` with `h` popping `v`, nor take one out of
       the global the read came from (the callee's `owned_takes_places`).
       The last three leaked at ff798fcd and read freed memory once takes
       were freed. Fixtures `errors/owned-read-arg-before-replacing-arg`,
       `errors/owned-global-read-arg-before-taking-arg`,
       `errors/owned-read-lent-beside-its-container`,
       `errors/owned-global-read-lent-to-taking-call`.
     - **A take that finds nothing** (2026-12-04, P5). `(vec-pop! v)` of an
       empty Vec and `(mutmap-take! ..)` of a missing key hand back a NULL
       handle, and a discarded or `let`-bound take is freed now (above), so
       the free of a container element type read through NULL. The owning
       frees (`vec-free-o`, `mutmap-free-o`, `map-free`, `set-free`) return
       on NULL. Fixture `owned-absent-takes-freed`.
     - **A read held across a call that drops deeper** (2026-12-04, P5/P7).
       R2 knew what a callee drops only of a container handed to it
       directly (`owned_vec_keeps_elems_mask`). A read out of a container
       that is not a binding -- a field of a struct local, `(vec-get (.xs
       s) 0)`, or an element, `(vec-get (vec-get o 0) 0)` -- counted only
       explicit drop ops between it and its last use, so a callee handed
       the struct, the field or the outer Vec could pop the element under
       it: `(popper (.xs s))`, `(popf s)`, `(popin o)` read freed memory
       once takes were freed. Each function now carries
       `owned_deep_drops_mask`: parameter i may have anything reachable from
       it dropped, taken, replaced or freed, by itself or by its callees (a
       least fixed point; a callee whose facts are not final counts as
       dropping, an inline-C body as dropping what it reads). Such a read is
       TUR-E0720 when a call between it and its last use hands an argument
       whose type reaches the container's type (`ov_type_reaches`, through
       constructor fields and type arguments) to a parameter that deep-drops
       (`ov_unknown_call_drops`); a reader, a recursive walk, a pop out of
       another level is still accepted, which the blanket drop-op rule
       refused before. Fixtures `owned-held-read-across-reaching-calls`,
       `errors/owned-field-read-held-across-callee-pop`,
       `errors/owned-nested-read-held-across-callee-pop`,
       `errors/owned-struct-read-held-across-callee-pop`,
       `errors/owned-nested-read-held-across-param-set`.
     - **A `let`-bound lambda called while a read is held** (2026-12-04,
       P5). `(let [f (fn [] (vec-set! v 0 ..)) x (vec-get v 0)] (f) (vec-len
       x))` replaced the element under the read at ff798fcd. A call through
       a lambda bound in the function, or through one that captures such a
       lambda, now drops what the lambda's body may drop through what it
       captures (`ov_lam_call_drops`). Fixture
       `errors/owned-read-held-across-capturing-lambda-call`.
       Through a closure read out of a container it leaks (168 B) as at
       ff798fcd. A closure take a `do` discards, `(vec-pop! G)` on a Vec of
       closures, is not freed (the running closure may be the one taken).
     - **A callback called while a read is held** (2026-12-04, P5/P7).
       `(defn run [vs f] (let [x (vec-get vs 0)] (f) (vec-len x)))` called
       as `(run v (fn [] (vec-set! v 0 ..)))` freed the element under `x`;
       `run`'s body cannot see what `f` is
       ([owned-fn-param-call-under-held-read-uaf](../archive/owned-fn-param-call-under-held-read-uaf.md)).
       R2 now records, per function, which function parameters it calls
       and which global places it may take from while it holds or lends a
       read of an element of a container parameter (`owned_held_readp`,
       `owned_held_callp`, `owned_held_takes`); a wrapper that hands both on
       inherits them. Once every function's facts are final
       (`ov_held_calls_resolve`), a call that hands such a function the
       container beside a lambda that may drop, replace or take one of its
       elements is TUR-E0720, and so is a global handed in as the container
       when the callee or that callback may take out of the global. The
       second closes a use after free the freed takes above opened: a take
       of a global lent to a reader freed the element the reader held. A
       replace (`vec-set!`) of a lent global is parked, as before. A reader
       callback, one that drops through another container, one lent the
       element itself, and `vec-each`-shaped walks are accepted. Fixtures
       `errors/owned-callback-drops-under-held-read`,
       `errors/owned-callback-drops-under-lent-read`,
       `errors/owned-callback-drops-through-wrapper`,
       `errors/owned-global-lent-taken-by-callee`,
       `errors/owned-global-lent-beside-taking-callback`,
       `owned-callbacks-beside-read-containers`.
       A `let` rename of the container parameter, `(let [ws vs x (vec-get
       ws 0)] (f) ..)`, is followed (below). Still open, leaking (168 B,
       80 B) rather than freeing under the read: a callback reached through
       a struct field, `((.f h))`, and a local lambda that takes a callback
       (it carries no facts) -- the lambda's `vec-set!` frees nothing there.
     - **Two parameters bound to one container, and a drop through a
       parameter** (2026-12-04, P5/P7). `(defn f [a b] (let [x (vec-get a
       0)] (vec-set! b 0 ..) (vec-len x)))` is sound for two containers and
       a use after free for `(f v v)`; `f`'s body cannot tell. Nor can it
       when it reads a global by name and is handed that global to drop
       through. R2 now records, per function, the parameters whose element
       it holds a read of across a drop through another parameter, the
       global places it so reads by name, and the parameters it drops
       through (`owned_held_dreadp`, `owned_held_gread`, `owned_held_dropp`;
       a wrapper that hands its parameters on inherits them). A call that
       binds two such parameters to one container -- the same local, a `let`
       rename of it, a field path over it -- or hands a dropped-through
       parameter a global the callee reads by name, is TUR-E0720. With both
       holes closed, a `vec-set!`, `vec-drop-last!`, `mutmap-set!` or
       `mutmap-delete!` through a container parameter, a `let` alias of one,
       or a by-value struct parameter's container field frees what it
       replaces or removes, as a local's does (`ov_param_elem_patch`); the
       container stays its caller's, so an explicit free of it is not
       patched. Fixtures `owned-params-distinct-containers`,
       `owned-param-set-frees-replaced` (4160 B in 150 allocations leaked
       before),
       `errors/owned-same-container-two-params`,
       `errors/owned-same-container-lent-read`,
       `errors/owned-same-container-through-wrapper`,
       `errors/owned-global-named-and-param-taken`,
       `errors/owned-struct-param-set-under-held-read`.
     - **A lambda's env owns its container's elements, and code that may run
       a lambda again** (2026-12-04, P5/P7). A container local the env of
       the one lambda capturing it owns (`ov_env_takes`) is freed with the
       env, but the lambda's own `vec-set!`, `vec-drop-last!`, `mutmap-set!`
       and `mutmap-delete!` freed nothing: a button's `(Button 1 (fn []
       (vec-set! log 0 ..)))` leaked what each click replaced (560 B over
       ten clicks). They are patched as a parameter's are now
       (`ov_param_elem_patch` over the lambda's body). That opened one
       more way to free under a read, and showed an older one: a lambda that
       leaves its `let` -- returned, stored, `set!` into a global handler --
       can be run again by code a read's holder cannot see. A read of `v`'s
       element held across `(handler 1)` in the lambda that owns `v`, where
       the handler is that lambda, would free the element under it; and with
       parameters' and takes' frees (above) the same shape was already a use
       after free on the build before: `g` holding a read of its
       parameter's element across `(handler 1)` while the handler drops
       through the caller's container (through `h`'s parameter, or a take),
       a read lent to `(use1 (vec-get v 0))` whose callee calls the handler,
       and a local's or a struct field's read held across it. R2 now keeps,
       per function, the locals a lambda that leaves its `let` captures and
       may free an element through -- a take, an explicit free, a patched
       discard, a callee's drop -- (`ov_reach_walk`; an unpatched discard
       frees nothing and does not count), and a call that may run code the
       function cannot see -- a function value, a method chosen at run time,
       a function whose facts say it may call one (`ov_call_runs_unknown`).
       A read of such a local's element held across such a call, or lent to
       one, is TUR-E0720, and so is such a local handed to a function that
       holds its parameter's read across one (the held-call facts carry it:
       `OvHeldCall.reach`). A lambda that only reads what it captured, or a
       read held across a known function, is accepted. Fixtures
       `owned-env-lambda-frees-replaced` (5280 B in 190 allocations leaked
       at bcdaf44b), `errors/owned-escaped-lambda-reentered-under-read`,
       `errors/owned-container-lent-across-handler`,
       `errors/owned-read-lent-across-handler`,
       `errors/owned-read-held-across-handler` (the last three use after
       free at bcdaf44b). The interpreter missed the first refusal at
       c108ae93: it patches nothing and has no `-o` twins, so the lambda's
       `vec-set!` (the macro's `vec-set-o!`, element word 0) counted as a
       discard that frees nothing. It now records the env take
       (`ov_env_takes` marks the local and stops there) and counts that
       lambda's discard on the local the way the compiled body's patch
       frees it (`ov_interp_env_discard`), so the refusal holds on every
       engine.
     - **A struct local that hands a different container on each arm**
       (2026-12-04, P5). `(let [o (Outer (Inner (vec-of 1 2)) (vec-of 3))]
       (if c (.ys (.inn o)) (.tag o)))` leaked both Vecs: no scope-exit
       drop can serve an arm that hands `tag` on and one that hands
       `inn.ys`, so neither was dropped, and the caller did not own the
       value. Each struct container the value hands on some leaves and not
       others is now dropped after the value of each leaf that does not
       (`ov_sv_cond_handoff`, the struct form of `ov_cond_handoff`), a field
       or a nested part's container alike, and a leaf that is such a
       container of a struct local the `let` owns fresh -- the rest of the
       `let` lending it -- is fresh (`ov_let_leaves_yield_fresh`), so the
       caller frees it. A `match` arm, a `^borrow` getter, closures and
       MutableMaps as fields, and two struct locals in one `let` work the
       same (an early `return` too: the next item). Fixture
       `owned-struct-field-per-arm` (11728 B in 424 allocations leaked at
       c108ae93).
     - **A field read handed on through a name or an identity call**
       (2026-12-04, P5). `(let [o (H (vec-of 1) (vec-of 3)) t (.tag o)] t)`,
       `(idv (.tag o))` with `(defn idv [v : (Vec int)] : (Vec int) v)`, and
       the same for a nested part, `(let [.. i (.inn o)] i)` or
       `(idi (.inn o))`, freed the struct's other containers but left the
       caller holding what it was handed as a borrow, so that leaked: the
       freshness checks (`ov_let_yields_fresh`, `ov_let_yields_part`) asked
       whether the `let`'s value was the read itself. They look through a
       last binding that only names the read, and a one-argument identity
       function, now, and walk the rest of the `let` against the read in
       place of the name -- after the scope's drop glue, and after
       statements, `(do (vec-push! (.tag o) k) (println (vec-len t)) t)`,
       that only lend the name (`ov_stmts_alias_value` walks them over it
       as a local; a statement that keeps it is refused or leaves the value
       unowned, as before). Such a binding as one leaf of an `if` or a
       `match` -- `(let [o .. u (.xs o)] (if c u (.tag o)))`, `(idv u)`, a
       nested part's `y (.ys (.inn o))` -- is that field's leaf in the
       per-leaf hand-off (`ov_sv_hand_leaves`, `ov_let_leaves_yield_fresh`).
       Open, a leak without a use-after-free: the binding captured by a
       lambda in the scope. Fixture `owned-field-read-through-alias` (9912
       B in 354 allocations leaked at c108ae93).
     - **An early `return` of a struct local's container** (2026-12-04,
       P5). `(let [o (H (vec-of 1 2) (vec-of 3))] (when d (return (.tag
       o))) (.xs o))` dropped nothing: the field walk takes a `return` of
       the field for an escape, and no scope-exit drop serves a path that
       hands a container on and one that does not. The conditional
       hand-off (`ov_sv_cond_handoff`) now takes the `return`s under the
       scope as paths too (`ov_sv_rets_visit`): one whose value is the
       container -- through other locals' drops and typed identities --
       hands it on, and any other drops it as it leaves, `(do DROP X)` as
       for a container local (`ov_ret_drops`). The function's value is
       fresh through such a `return` when the struct holds the container
       fresh and the rest of the `let` lends it
       (`ov_field_returned_fresh`, beside `ov_local_returned_fresh`); the
       freshness walks take the drops the hand-off placed as given
       (`OvWalk.sv_own_drops`), as such a path never yields the container.
       A nested part's container, a `match` arm and two `return`s of it
       work the same, and so does a `let` binding that names the field,
       `(let [o .. t (.tag o)] (when d (return t)) ..)`, returned
       (`ov_sv_rets_aliases`) or as the value beside a `return` of another
       field (the hand-off's leaves see the binding too, and
       `ov_stmts_alias_value` looks through the drop a leaf was trailed
       with). The same field handed on by a `return` and by the value --
       `(when d (return (.tag o))) (.tag o)` -- is fresh on both: the
       freshness walks exempt the `return`s that hand their own container on
       (`ov_sv_exempt_hand_rets`). Open, leaks without a use-after-free: a
       `^mut` binding of the field returned, and a field returned out of a
       struct rebuilt over the alias, `(return (.xs (H t (vec-of 4))))`.
       Fixture `owned-struct-field-early-return` (8120 B in 290
       allocations leaked at c108ae93).
     - **Cycles under the interpreter** (2026-12-04). The owned facts of a
       function that calls one defined after it are inferred again once that
       one's are (`elab_owned_reinfer_forward`); that second pass was off
       under `--interpret`, which still runs the R2 refusals, so
       `owned-deep-sum-built-over-arg`'s `eval-ex`/`sum-at` cycle was a false
       TUR-E0720 there alone. It runs on every engine now.
     - **A consuming getter** (2026-12-04, P5). `(defn tagc [o : H] : (Vec
       int) (.tag o))` -- a by-value parameter, not `^borrow` -- is a field
       read of its argument too (`ov_projection_body`), and so is a getter
       of a getter, `(defn tagcc [o : H] (tagc o))`. Over a fresh struct the
       call binds it as the dot read does, so the push of `(tagc (mk 3))`
       owns the field and the rest is freed; over a local it is the local's
       field read (an alias of it pushed stays TUR-E0719); over an element
       read it consumes the element and stays TUR-E0720. Fixtures
       `owned-consuming-getter` (784 B in 28 allocations leaked at 68ebdaf5,
       the element-read form refused), `errors/owned-consuming-getter-alias-pushed`.
     - **The interpreter's driver** (2026-12-04, base). A native leaf call
       that re-entered the driver -- an r7rs top-level form, `call/cc` --
       could grow the work stack, and `eval_drive_ex` then read the moved
       frame's `frame` and `expr` after the call (a heap use after free under
       ASan; 13 r7rs and docs fixtures under `run-turi.sh`). They are read
       before the call now. Seven `errors/owned-global-*` fixtures whose
       compiled diagnostics name several refusals, where the interpreter halts
       at the first, join `TURI_ERRORS_DENY` in `tests/run-turi.sh`.
     - **A deep sum over locals of its `let`** (2026-12-04). `(let [v
       (vec-of (Num 5)) t (Sum v)] (eval t))` leaked the node and the Vec
       (72 B a call): `t` was not fresh (its constructor names a local),
       and `v`'s drop refused (the constructor keeps it). Now a deep sum
       local whose constructor tree -- or a call that builds the sum over
       what it is handed, `(sum-of v)` -- takes earlier bindings of its own
       `let`, each bound fresh, not `^mut`, moved in once and only lent
       everywhere else (`v` may still be read after), owns them
       (`ov_dsum_fresh_over_locals`); a local in two sums, or handed to
       another owner too, still keeps both out. The same reach lets an
       owning Vec take `(sum-of v)` -- a false TUR-E0719 before -- moving
       `v` (a later use is TUR-E0005). Fixture `owned-deep-sum-holds-local`
       (3600 B leaked over 50 calls before, 0 now).
     Still open: a container local of a generic function whose element type
     is its type variable leaks. A drop guarded per specialization (an
     emit-time probe folding to 1 where the element is a scalar or a string)
     was tried and dropped: the emitter gives a generic body a
     specialization of its own only for an instantiation off the one-word
     carrier (a string, a float), so every one-word one -- `int`, and a
     closure -- shares the unspecialized body, where what an element owns is
     unknown; and a `defer` body is emitted as a function of its own, outside
     the specialization, so even there the probe could not see the type. A
     leaf whose value is the local through a call that hands it back, `(if c
     v (add v 3))`, keeps the hand-off off, and a `let` rename of a
     container local handed out of a nested `let` as its value, `(let [zs
     (let [ys xs] ys)] ...)`, put into a struct or moved on one `match` arm
     leaks the local. After a move out
     of a `match` binder, a read of another container field of it, `(vec-len
     (.errs p))`, is still a TUR-E0005 (read it first), and so is a second
     move on another branch; a move out of a `let` alias of the binder,
     `(let [q p] (vec-push! kept (.toks q)))`, is a TUR-E0719; and a move in
     an `if` condition refuses the scrutinee's drop: what else it held
     leaks. A `set!` of a `^mut` container under a borrow of one of its
     elements frees nothing, even when the borrow is never used again. A
     container whose elements are optional closures, `(Vec (Option (fn
     [int] int)))`, owns nothing: its closures leak, flag on or off (a
     container of optional containers is owned since 2026-12-05).
     Fixtures: `owned-ctor-arg-lent`, `owned-byval-builder-chain`,
     `owned-struct-handoff`, `owned-struct-world-rebuild`,
     `owned-struct-field-discards`, `owned-struct-rebuild-leftovers`,
     `owned-element-ref-lent`, `owned-mut-container-set`, `owned-mut-struct-set`,
     `owned-early-return-fresh`, `owned-early-return-handoff`,
     `owned-sum-container-local`,
     `owned-sum-container-closures`, `owned-nested-let-handoff`,
     `owned-cond-handoff`, `owned-result-struct-handoff`,
     `owned-struct-param-fields`, `owned-match-take`,
     `owned-lambda-capture-lend`, `owned-lambda-capture-env-owned`,
     `owned-lambda-capture-env-owned-pre`, `owned-lambda-param-view`,
     `owned-lambda-param-view-fresh`, `owned-nested-let-after-statements`,
     `owned-return-in-later-init`, `owned-returns-param-fresh-arg`,
     `owned-sum-struct-rebuild`, `owned-cond-handoff-leaf`,
     `owned-match-take-scalar-read`, `owned-let-rename`,
     `owned-move-on-one-path`, `owned-fresh-struct-field-arg`,
     `owned-set-global-on-one-path`, `owned-builder-call-fresh`,
     `owned-recursive-reader-lends`, `owned-mut-set-owning-elems`,
     `owned-map-update-with-borrow`, `owned-mut-move-reset`,
     `owned-mut-move-reset-hoist`, `owned-ret-drops`,
     `owned-vec-of-bare-nullary-ctor`,
     `owned-open-local-passed-before-push`,
     `owned-open-local-at-concrete-param`,
     `owned-global-struct-byval-rebuild`, `owned-pipeline-let-dropped` (all
     leak-checked, the same output on all three engines). The builder probe also turned up a base-language
     cc error -- a wide struct parameter (`const T *`) as the value of a
     `do`, a `let` or a literal `match` arm -- fixed beside it
     (`wide-struct-param-returned-from-block`); its `^mut` cousin, fixed
     2026-12-05, is [mut-wide-struct-param-reassigned-is-cc-error](../archive/mut-wide-struct-param-reassigned-is-cc-error.md).
   - **Sums of scalars** (built 2026-12-02): an `Option`, a `Result` or a
     `defdata` whose payloads are all scalars -- `(Option int)`,
     `(Result int cstr)`, `(defdata Shape (Circle [r : float]) ...)` -- is
     a by-value aggregate, so a container stores each element in a box, as
     it does a plain struct, and the box owns nothing else. Freeing the
     container frees the boxes (vec-free's own `tur-vec-elem-byval?`), so
     `ov_owns_nothing` now takes such a sum (`ov_scalar_sum`: not heap,
     opaque or self-recursive, every field a scalar once the type
     arguments are substituted, none stored boxed). A Vec, MutableMap or
     Map of them is a place, a struct field of one rides along, and a local
     is dropped. An `Option` of a struct is still refused: the struct rides
     a pointer in the payload, which no free follows. Found on the way, flag
     off: a `do` / `let` around a read of a wide by-value sum passed to a
     pass-by-pointer parameter, `(area (do (println "x") (mutmap-get m k
     1)))`, dereferenced the aggregate twice -- the spill for the
     `const T *` formal bridged the block's result temp, which the block
     had bridged already (the by-value arm learned the same rule in
     byvalue-sum-from-vec-get-bridged-twice); the counted wrapper of a place
     is such a `do`. Fixture: `owned-global-sums` (leak-checked; flag off it
     leaks 1720 B in 27 allocations), and the do/let cases in
     `byvalue-aggregate-element-as-call-arg`;
     `errors/owned-global-container-set`'s container case is now a Vec of
     Options of a struct.
   - **Struct keys** (built 2026-12-02): a `Set` of plain structs and a
     persistent `Map` keyed by them. The struct's `MapKey` boxes it
     (`mk-owned?`), and the HAMT counts each box by the key ops it stamps,
     so a version's free releases the boxes no other version holds. What
     kept them out: `set-union`, `set-intersect` and `set-diff` copied each
     box into the set they build without a count of their own, so freeing a
     source let the result read a released box, and `map-merge` copied keys
     the same way -- and with no comparator installed, so two equal struct
     keys from its maps became two entries (flag off too). Each copy now
     goes through `tur_hamt_set_from`, which takes a count when the source
     owns its keys, and `tur_hamt_merge` installs the maps' comparator and
     key ops for its inserts. `ov_hamt_key_ok` lets such a key through
     `ov_drop_eligible` and `ov_container_desc`, so a local is dropped, a
     `^mut` global is a place, a struct field or a Vec of such sets rides
     along. A MutableMap's key stays a scalar (it is a word the map
     compares by identity). Fixtures: `owned-global-struct-keys`
     (leak-checked; flag off it leaks 5272 B in 161 allocations) and, flag
     off, `map-merge-struct-keys` (leak-checked: the merged count, and the
     set algebra read after its sources are freed). Found on the way, flag
     off: `(set! xs (vec-new))` for a `(Vec int)` binding was refused
     ([set-bang-open-constructor-refused](../archive/set-bang-open-constructor-refused.md),
     fixed 2026-12-03); a place's rewritten `set!` hid it with the flag on.
   - **Sums of a plain struct** (built 2026-12-02): an `Option` or a
     `Result` holds a plain struct through a pointer -- a box of its own
     inside the element's box -- which no container free followed, flag on
     or off. Each payload field is classed (`ov_sum_field_class`): a scalar
     or a plain struct held inline owns nothing (so a non-generic `defdata`
     such as `(Click [pos : Pos])`, which holds its struct inline, now joins
     the sums of scalars); an `Option`/`Result` payload box
     (`adt_field_is_ros_pointer_box`) is freed by glue; anything else -- a
     generic sum's wide int64 box, a container, a closure -- is still
     refused. A glued sum (`ov_glued_sum`) gets an id in a registry the
     elaborator fills (`ov_glue_id`), and kind 5 of the descriptor, the id
     from bit 8; the emitter writes `__tur_owned_glue(id, w)` right before
     `tur-owned-drop-word` wherever that is emitted (an empty switch when
     nothing registered a type), one case per type, freeing the payload as
     the drop of a local of that type does (`boxed_struct_payload_walk`).
     `tur-owned-drop-word` then frees the element's box: a malloc'd Vec or
     MutableMap element box, or, with flag 1 of the kind-5 byte, a Map
     value's HAMT box (`tur_hamt_box_release`; map-assoc boxes a by-value
     value with `tur_hamt_box_key`). So every path that frees a container
     element by its descriptor -- a free, a discard, a place's deferred
     drop, a Map's last entry, a nested level -- frees these too. A Vec's
     own drop then leaves the wide-box bit off (the glue frees the box), and
     `tur-wide-byval?` folds to 0 for such a Map value, which the HAMT
     counts as it does a container. The element follows a container
     element's rules (`ov_owning_elem_type`): a push moves a fresh one --
     a constructor, a function the base compiler already treats as
     returning a fresh box (`call_returns_fresh_sum_box`), a local used
     once, a parameter (then consumed) -- and refuses another container's
     element (TUR-E0719); a read borrows (TUR-E0720 once its element is
     replaced). A parameter of such a type is lent when its function only
     matches on it (the arms copy the plain struct out), so
     `(y-of (vec-get v i))` is a borrow; so is a generic helper's
     parameter of a sum over a type variable, `(Option A)`, that it only
     matches on (`ov_sum_over_tyvars`: `unwrap`, `unwrap-or`, `ok-val`), so
     `(unwrap (vec-get v i))` is too. Two fixtures are newly refused with
     the flag forced on, as they would be with container elements: a
     generic function that returns a read of an element is a copier
     (TUR-E0719) -- `generic-vec-read-wrapper-spec`'s `get-it`, and
     `cps-typed-pointer-into-carrier-slot`'s `k`, which returns a read of a
     local Vec its scope frees (a use-after-free with the flag on). A
     "returns a borrow" inference would accept the first. Found on the
     way: the field classes recursed without a bound through a recursive
     type the def does not mark self-recursive (the `hkt-cata-*` fixtures
     crashed the compiler with the flag on); the depth is threaded through
     now. Fixture: `owned-global-glued-sums`
     (leak-checked; flag off it leaks 1920 B in 73 allocations);
     `errors/owned-global-container-set`'s container case is now a Vec of
     Options of a Vec.
   - **A function that returns a read** (built 2026-12-02): a function
     whose value is, on every path, a read of an element of one of its
     parameters -- `(defn get-it [A] [v : (Vec A) i : int] : A (vec-get v
     i))`, or a concrete `first-of` -- is a read operation of that
     argument (`owned_returns_read_param`, inferred by
     `ov_value_reads_param` through `if`, `match`, `do` and `let` bodies).
     Its own body may return the read (a tail position, `OVP_TAIL`, which
     is a keep for anything else), so it is neither TUR-E0720 nor a generic
     copier; its callers take each call for a borrow of their argument
     (`ov_call_read_arg`, which every read check now asks): a `let` of it is
     a read local, a push of it is TUR-E0719, a use after its element is
     replaced is TUR-E0720. Order: the inference runs when the function's
     body is checked, so a caller checked first could not know -- a call of
     a function not checked yet marks it (`owned_seen_unchecked`), and a
     marked function is never inferred, keeping the refusal of its returned
     read. A forward reference costs a refusal, never a missed borrow
     (since 2026-12-03 only one inside a cycle: a function with a container
     parameter is elaborated before its callers).
     `generic-vec-read-wrapper-spec` compiles with the flag on again (the
     same output; no ASan error). `cps-typed-pointer-into-carrier-slot`'s
     `k` stays refused: its value is a read of a local Vec its own scope
     frees. Found on the way (not changed): the copier refusal has the
     same order gap -- a generic copier defined after its caller is not
     refused there. Fixtures: `owned-returns-read` (leak-checked),
     `errors/owned-returns-read-kept`.
   - **A boxed nested part** (built 2026-12-02): a nested struct that
     holds a closure needs drop glue, so it is stored boxed -- the field
     holds the box's address (its def in `drop_inner_def`, no `full_type`),
     a read of the field copies the struct out, and a constructor boxes the
     struct it is handed afresh. Such a field is a nested part now
     (`ov_field_part`: inline through `full_type`, boxed through
     `drop_inner_def`), and a part may hold closures and boxed parts as well
     as containers, up to 4 deep; a struct that nests a boxed part is boxed
     itself. What the place owns grows to match:
     *Closures at any depth are leaves* (`OvLeaf.cl`), the struct's own
     closure fields with them, so R1 claims each once by its path
     (`ov_sv_closure`, `ov_rb_ctor_arg`) wherever the new value puts it --
     `(World (Inner (vec-new) (. (. @w inner) on-tick)) ...)` moves the
     closure, and taking it twice is refused. A call through one,
     `((. (. world inner) on-tick) x)`, is counted as a call through a
     field is (`ov_form_closure_field_place` through
     `ov_form_place_field`), and binding or handing one on is TUR-E0720
     (`ov_closure_field_read` follows the path). The `&T` lend walk follows
     a closure leaf by its path as it does a container's.
     *The boxes are the place's too* (`ov_struct_boxes`): the `set!` binds
     each old box's word, `(tur-owned-box-word (& (. world inner)))` -- an
     emit-time fold to the field's own word, since a read derefs it; 0 on
     the interpreter, which keeps no boxes -- and frees, with the
     containers, the boxes no box of the new value is (a rebuild may hand
     the old struct back whole, `@w`, and then keeps them all), through
     `tur-owned-box-release`. What was in a box is the leaves' business, so
     the drop glue of the part (which would free the closures again) is not
     run.
     Found on the way: a boxed field's slot kind is a scalar's, so an
     inline nested part with a boxed field read it as a plain value and its
     `set!` would have leaked the box; `ov_part_fields` and
     `ov_struct_place_type` now look at `drop_inner_def` first.
     A struct of closures alone, at any depth, is still not a place (it
     keeps today's behaviour); the place needs a container somewhere.
     Still refused (TUR-E0722): a struct field that owns something else --
     a sum that carries a container or a struct, an rc handle (since
     taken: the next item).
     Fixtures: `owned-global-boxed-part` (leak-checked, the same output on
     all three engines; flag off it leaks 472 B in 22 allocations): rebuilds
     that keep the old struct whole, move a closure into a fresh part and
     swap two boxed parts, a lend through the boxes, and a closure that
     replaces the whole world while it runs; `errors/owned-global-container-set`'s
     struct case is now a struct with an rc handle beside its Vec.
   - **An rc handle field** (built 2026-12-02): a struct global's own
     `rc<T>` field holds one count, and the place owns it
     (`ov_struct_rcs`). The `set!` reads the old handle's word before the
     store (`tur-owned-box-word` folds to a TY_RC field's word too) and
     releases it whatever the new value holds, through
     `tur-owned-rc-release` -- now, or parked while a use is running. That
     is sound because every handle the new value holds carries a count of
     its own, which R1 checks (`ov_sv_rc`): a fresh one, a clone, a call's
     result, a local moved in, or a parameter. A handle read out of the
     global, or through `@w` in a rebuild, is cloned where a constructor
     takes it (`elab_clone_shared_rc`, rc-global-read-moves-out-of-the-global
     and rc-field-read-through-a-reference-uncounted), and `@w` handed back
     whole clones its handles (`elab_clone_rc_fields`; `ov_rb_tail` looks
     through the wrapper). A word compare would have been wrong both ways:
     `(set! g (S items (. g h)))` holds the same handle with a count more.
     R2 (`ov_gp_walk`): the field read is the handle without a count, so
     it is a use unless its value is discarded -- `(rc/clone (. g h))`,
     `(rc/strong-count (. g h))` and a plain read through it, `@(. g h)` or
     `(. @(. g h) f)` of a scalar or a plain struct (`ov_rc_plain_read`),
     are reads; a `let` of it is cloned already. Handing it to a function
     is a lend when the function keeps nothing of it: an rc parameter joins
     the non-retain inference (`ov_rc_lend_ok`: read its count, read a
     plain value through it, clone it, or lend it on), and the call is
     counted (`ov_form_word_leaf`), so a `set!` under it parks the release.
     Anything else -- a callee that binds, returns or stores it, `rc/drop`,
     `rc->ptr`, a non-plain payload read kept -- is TUR-E0720.
     Only the struct's own fields: a nested struct copies its handles by
     word, with no count (the default model counts a by-value product's
     direct rc fields only), so a nested struct that holds one keeps the
     global from being a place (TUR-E0722), as before. A struct of rc
     handles and scalars alone is a place too since 2026-12-03 (the place
     used to need a container, and its `set!` leaked the old count:
     `owned-global-struct-sums-only`).
     Fixture: `owned-global-struct-rc` (leak-checked, compiled only -- the
     interpreter's box word is 0, so it releases nothing).
   - **An `(Option Pos)` field** (built 2026-12-03): a glued sum -- the
     option stored in the struct, its plain struct payload in a box of its
     own (one boxed field per constructor at most, `ov_glued_sum_one_box`)
     -- directly in a struct place (`ov_struct_sums`). Its word is the live
     constructor's payload box, 0 for `None` (`tur-owned-box-word` folds a
     tag test over the field), and the `set!` frees it through
     `tur-owned-box-release` when no sum field of the new value holds the
     same box (`ov_word_leaves_free`, as for a boxed part) -- now, or parked
     while a use runs. R1 (`ov_sv_sum`): the new value's option must hold a
     box nothing else does -- its constructor, a call of a function that
     returns one built so (`owned_returns_fresh_sum`, inferred over every
     path), a local bound to one of those, or the global's own field, once.
     A local that hands its box over may be used only there: it still
     points at the box the next `set!` frees, so a second use, or the one
     use under a `while`, a closure or a `defer`, is TUR-E0719
     (`ov_sum_stored_walk`, over the finished body, following the locals
     the box came through). A parameter's or another global's option is
     TUR-E0719. R2 (`ov_gp_walk`): the field read is the box without an
     owner, so a `match` on it in place reads it -- its arms may copy the
     plain payload out -- and handing it to a function that only reads it
     is a counted lend (`ov_form_word_leaf`); binding it by `let`,
     returning or storing it, and a match arm that binds it whole are
     TUR-E0720. Still refused: a sum with two boxed structs in one
     constructor. A nested struct that holds an optional struct is a place's
     too since 2026-12-03 (below). A struct of options and scalars
     alone is a place too since 2026-12-03 (it leaked the old box before;
     `owned-global-struct-sums-only`). The fold leads with its `int64_t`
     cast, since a call hoist reads a leading cast as its temp's C type.
     Fixture: `owned-global-struct-option` (leak-checked, compiled only --
     the interpreter frees nothing, and prints the same;
     `(set! g (let [o ...] (S ... o)))` looks through the interpreter's own
     argument `let` inside the program's).
   - **A store into an `(Option Pos)` field** (built 2026-12-03):
     `(set! (.sel g) v)` on a struct place's own glued sum field leaked the
     box the field held. It is a `set!` of that one leaf now
     (`elab_owned_field_set_rewrite`): the value is bound first, the old
     word read, and the box freed when the value does not hold it, now or
     parked while a use runs. The value must hold a box nothing else does
     (`elab_owned_check_field_value`, both engines): its constructor,
     `None`, a call of a function that builds one, or a local bound to one,
     held to that one use. Another field's or global's option is TUR-E0719.
     A store into a nested part is still refused (TUR-E0720: reassign the
     global). Fixture: `owned-global-option-field-store` (leak-checked,
     compiled only).
     Found on the way: a struct place's initial value was checked for fresh
     containers and closures only, so `(S (vec-new) q 0)`, `q` another
     global's option, made a place whose first `set!` freed `q`'s box -- a
     use-after-free. `ov_struct_ctor_fresh` checks each optional struct
     field (`ov_sum_fresh`) and rc field (`ov_rc_counted`) too, and a global
     a place's type fits whose initial value it does not own -- a struct of
     options or rc handles, or an `(Option Pos)` -- has its `set!` refused
     (TUR-E0722, `errors/owned-global-unowned-init`) rather than freeing
     nothing and leaking each later box.
   - **A global that is an `(Option Pos)`** (built 2026-12-03): the same
     glued sum, not in a struct -- `(def ^mut sel : (Option Pos) None)` --
     is a place of its own kind (`OV_SUM_PLACE`, `ov_sum_place_type`: more
     than one constructor, one payload box each at most), when its initial
     value is one whose box nothing else holds (`ov_sum_fresh`). Its `set!`
     is the struct place's for a path of no fields
     (`ov_sum_place_rewrite_set` over `ov_word_leaves_free`):
     `tur-owned-box-word (& sel)` folds over the variable as over a field,
     and the old box is freed when the new value does not hold it, now or
     parked while a use runs. R1 (`ov_sum_place_value_ok`): the new value
     holds a box nothing else does, as a field's must, or is the global
     itself; a local that hands its box over is held to that one use
     (`ov_sum_stored_walk`). R2: the global is lent to a function that only
     reads it (a counted call, so a `set!` inside it parks the free) or
     matched in place; binding it by `let`, storing it, returning it, and a
     match arm that binds it whole are TUR-E0720. A getter --
     `(defn selected [] : (Option Pos) sel)`, no parameters, its value on
     every path the global's -- is inferred as a read of it
     (`owned_returns_place`, under the `owned_seen_unchecked` rule of the
     returns-read inference): a call of it is lent or matched in place as
     the global is, and its own body's read is its callers'. A getter checked
     after a caller that kept its value is not one, and its read is refused.
     Not yet: a `^thread-local` one's thread exit leaks its last box.
     Fixtures: `owned-global-sum-place` (leak-checked, compiled only; flag
     off it leaks a box per `set!`) and `errors/owned-global-sum-place-kept`.
     Found on the way, flag off: `(set! sel None)` was a type error
     ([set-bang-open-constructor-refused](../archive/set-bang-open-constructor-refused.md),
     fixed: a `set!` elaborates its value against the binding's type).
   - **An `(Option Pos)` in a nested struct** (built 2026-12-03):
     `(Game (Player items target hp) turn)`, `target : (Option Pos)`, was
     refused (TUR-E0722): a copy of the part copies the box word. The
     struct's sums are found by path now (`ov_struct_sums` walks the nested
     parts, `ov_part_fields` counts a glued sum as something a part owns),
     so the box at `(. (. game player) target)` is a leaf of the place like
     the field's of the struct itself. R1: each sum of the new value, at any
     depth, is the global's own sum at most once (`ov_sv_claim` claims the
     sums under a part reused whole, and a sum read by path through
     `ov_sv_sum`), or one nothing else holds, as for a field. A part reused
     whole may move -- `(Outer (. o b) (. o a) k)` swaps two parts and frees
     nothing. R2: a nested part read out whole is a second holder of its
     box, TUR-E0720 as for its containers. A store into a nested part's
     field is not a form the language has (`set!` takes a symbol, a borrow
     or one field). Fixtures: `owned-global-nested-option` (leak-checked;
     the interpreter prints the same) and
     `errors/owned-global-nested-option-kept`.
     A getter of a struct place's optional struct, `(defn cur [] : (Option
     Pos) (. h sel))` or a nested one's, is a read of it now as a sum
     place's getter is (`ov_value_sum_place` takes a sum leaf; a call of it
     is a counted lend, `ov_form_word_leaf`, or a `match` in place,
     `ov_sum_getter_call`). Before, the getter's own body was TUR-E0720.
     Found on the way, flag independent (fixed 2026-12-05): a constructor's
     struct-typed field took an argument of any type, `(Box 5 4)`
     ([ctor-struct-field-arg-not-type-checked](../archive/ctor-struct-field-arg-not-type-checked.md)).
   - **A global that is an optional container** (built 2026-12-03):
     `(def ^mut path : (Option (Vec int)) None)` was refused (TUR-E0722, a
     sum that carries a container). An `Option` of a container is a niche
     option (`adt_app_is_niche_option`): `None` is 0 and `(Some v)` is the
     container's own pointer, so the global is a place of its own kind
     (`OV_OPTC_PLACE`, `ov_optc_inner`) when its initial value is owned
     (`ov_optc_fresh`: `None`, or `(Some C)` of a fresh container). Its
     `set!` is the container place's (`ov_optc_place_rewrite_set`): the old
     word is matched and its container dropped by the inner type's drop
     (`ov_optc_free_form`), now or parked while a use runs. A `match` on the
     global is a counted use (`elab_owned_place_rewrite_match`, from
     `elab_match`), so a call in an arm that reassigns it parks the free
     until the arm is done. R1 (`ov_optc_place_value_ok`): `None`, `(Some
     C)` of a fresh container or of a local (moved), or a local option
     (moved); another global's or a parameter's is TUR-E0719. R2: each arm's
     binders are aliases of the place while the arm is walked (`ov_gp_walk`,
     and `ov_ok` for a parameter, so `(defn n [p : (Option (Vec int))] ...)`
     is inferred lending); binding one by `let`, returning, storing or
     pushing it, and `(set! path (Some v))`, are TUR-E0720 once the global
     is reassigned. A `^thread-local` one's thread exit frees its container
     (`owned_place_exit_desc` hands back the inner container's
     descriptor). Fixtures: `owned-global-option-container` (leak-checked;
     the interpreter prints the same), `owned-global-thread-local-option`
     (leak-checked; flag off it leaks 504 B in 18 allocations),
     `errors/owned-global-option-container-kept`;
     `errors/owned-global-sum-container-set` keeps a Result of a Vec, a
     defdata and an option that starts from another global's Vec.
     Found on the way: a generic body's `match` binder of a type-variable
     payload was taken for a copy, so `unwrap` lent its argument, and
     `(let [v (unwrap path)] (set! path None) (vec-len v))` would read a
     freed Vec. A second mask, `owned_payload_nonretain_mask`, is inferred
     with such binders taken for the parameter, and a call that hands in an
     optional container reads it (`ov_callee_lends_arg`): `unwrap`,
     `unwrap-or` and `option-map` may keep the payload, so they are refused
     the global once it is reassigned (`match` it instead), and `some?`
     still lends it.
     Found on the way: the ascription a place's rewrite puts on the new
     value had no spelling for a fn type (`type_to_form` has no case for
     TY_FN), so `(set! cbs None)` on an optional Vec of closures failed to
     type; `ov_type_form` spells it, for every place's rewrite.
   - **A struct global's optional container field** (built 2026-12-03):
     `(defstruct Sel [items : (Vec int) path : (Option (Vec int)) n : int])`
     as a `^mut` global was refused (TUR-E0722). The field is a leaf of the
     struct place like a container field (`OvLeaf.opt`,
     `ov_struct_field_optc`), its own or a nested part's: the place's
     initial value and every new value hold `None` or `(Some C)` of a fresh
     container there (`ov_struct_ctor_fresh`, `ov_sv_optc`, a claim per
     leaf as for a container), or the source's field in a rebuild
     (`ov_rb_ctor_fields`, kind 2 of `ov_rb_fresh`). A `set!` of the global
     frees each optional container the new value does not hold, a field
     store `(set! (.path g) v)` the one it replaces
     (`elab_owned_field_set_rewrite`; R1 in `elab_owned_check_field_value`,
     reading the value its rewrite binds through `owned_optc_init`). The two
     words are compared by matching the containers out
     (`ov_optc_same_form`): a niche option handed to `tur-owned-same?`'s
     type-variable parameter is boxed (`tur_box_some`), which leaked one
     box per compare in the first cut. A `match` on the field is a counted
     use and its binders aliases of the place (`ov_gp_walk`'s `optc_leaf`),
     and a function handed `(& g)` may match it and lend it
     (`ov_ref_param_lent`, `ov_ok` matching `ov_is_v_var`). A
     `^thread-local` one is freed at thread exit by its path
     (`owned_place_exit_leaf`), which also frees a container in a nested
     part stored inline -- before, only the struct's own fields were, and a
     nested part's `Vec` leaked at every thread exit. Fixtures:
     `owned-global-struct-option-container` (leak-checked; the interpreter
     prints the same), `owned-global-thread-local-struct-option`
     (leak-checked), `errors/owned-global-struct-option-container-kept`.
   - **A `^thread-local` struct place's thread exit frees all it owns**
     (built 2026-12-03): before, it freed only containers, so a worker's
     last closure, rc count, `(Option Pos)` payload box and boxed part
     leaked at every thread exit, and a bare `^thread-local` `(Option Pos)`
     global's box did too. `owned_place_exit_leaf` hands the emitter every
     thing the struct owns by its path, a boxed part's fields read through
     its pointer: containers and optional containers (by their descriptor),
     glued sums (their live constructor's box, `emit_glued_sum_box_word`,
     factored out of the `tur-owned-box-word` fold), closures
     (`TUR_CLOSURE_DROP`), rc counts, then each outermost boxed part by its
     glue, which frees its closures, the boxes in it and the box -- what is
     in a box is freed first. `owned_place_exit_sum` does a bare optional
     struct place's box. Found on the way, flag independent: a borrow of a
     `^thread-local` global, `(& h)`, was `&` of its getter's value, which
     C refuses -- and a thread-local struct place with an rc, sum or boxed
     field did not compile under the flag, since its `set!` reads those
     words through a borrow
     ([thread-local-global-borrow-not-an-lvalue](../archive/thread-local-global-borrow-not-an-lvalue.md)).
     Fixtures: `owned-global-thread-local-struct-leaves` (leak-checked; flag
     off it leaks 1664 B in 72 allocations), `thread-local-global-borrow`.
   - **A place lent by reference, `(f (& xs))`** (built 2026-12-03): before,
     only a whole struct place could be lent by reference (S2); `(& xs)` of
     a container, optional-container or optional-struct place, or `(& (. g
     items))` of a struct place's container, to a `&(Vec int)` parameter was
     E0720 "may be kept" whenever the program reassigned the global -- and a
     local Vec lent that way was never freed. A `&C` parameter whose target
     is a container, an optional container or a glued sum now joins
     `owned_struct_lend_mask` when its body only lends what it borrows
     (`ov_ref_container_lent`: the walk follows `@p` as the handle,
     `OvWalk.v_ref`, and `p` handed on only to another such parameter,
     `ov_is_v_ref`). R2's `ov_gp_place` takes `(& G)` of any place and `(&
     (. g f))` of a struct place's container, so the existing by-reference
     branch accepts the lend; the call is counted
     (`ov_form_container_place` reads the same borrows), so a `set!` under
     it parks the free until it returns. A callee that returns `@v`, or
     stores it, is not a lend: still refused. Found on the way, both flag
     independent: a borrow of the caller's local handed to a call in tail
     position read 0 in the interpreter (the frame was handed back first),
     and a compiled self tail call that passed one looped, ending the local
     before the next turn read it
     ([tail-call-borrow-of-local](../archive/tail-call-borrow-of-local.md)).
     Fixtures: `owned-global-borrow-lent` (leak-checked; both engines),
     `errors/owned-global-borrow-kept`, `tail-call-borrow-of-local`,
     `errors/tailcall-borrow-of-local`.
   - **A global of a `defdata` whose constructors hold containers**
     (built 2026-12-03): `(def ^mut mode : Mode (Idle))` of `(defdata Mode
     (Idle) (Drag (Vec int) int) (Pick int))` was refused (TUR-E0722, a sum
     that carries a container). Such a sum rides the int64 carrier as a
     malloc'd node (`adt_is_byvalue_product` is false), so the global is a
     place of its own kind (`OV_CSUM_PLACE`, `ov_csum_def`: not generic,
     recursive, refined or `^heap`, no drop glue, every field a scalar or a
     container the drop frees, at least one container) when its initial
     value is owned (`ov_csum_fresh`: a constructor whose containers are
     fresh, or a call of a function that builds one --
     `owned_returns_fresh_sum`, which `ov_csum_let_fresh` infers for `(let
     [v (vec-new)] ... (Drag v n))` when the let keeps `v` nowhere but the
     constructor). Its `set!` goes through the optional container's rewrite
     with another free (`ov_csum_free_named`): the old node is matched,
     each constructor's containers dropped by their own drop, then the node
     freed (`tur-owned-node-release`), now or parked while a use runs. The
     rewrite's snapshot of the old value, `[__ov_place_old G]`, is not a
     move of the global (reading a global of such a sum moves it, flag off
     too). R1 (`ov_csum_place_value_ok`): a constructor whose containers are
     fresh or locals (moved, each once), or a local of the sum (moved);
     another global's container is TUR-E0719. R2: a `match` on the global
     is counted, and its container binders are the place for the arm
     (`ov_csum_binder`), as in `ov_ok` for a `Mode` or `(& Mode)` parameter,
     so a function that matches `@m` and keeps nothing is a lend. (A
     `^thread-local` one was refused until its thread exit could free it;
     see below.) Fixtures: `owned-global-sum-container-place`
     (leak-checked; the interpreter prints the same),
     `errors/owned-global-sum-container-place-kept`,
     `errors/owned-global-sum-container-place-not-owner`;
     `errors/owned-global-sum-container-set`'s defdata now starts from
     another global's Vec.
   - **A global of a `(Result C E)` whose arms hold containers** (built
     2026-12-03): the same place, `OV_CSUM_PLACE`. A Result monomorph is a
     by-value tagged struct (`tur_adt_Result__Vec__int__int`), not a node,
     and its constructor fields are type parameters: `ov_csum_head` takes
     the `Result` application with its arguments, `ov_csum_field_type` puts
     them into each field (`substitute_adt_app_type_owned`), a constructor
     call's container arguments are judged by their own type
     (`ov_csum_arg_container`), and the free drops the old arm's containers
     with no node to release (`ov_csum_is_node`). Other generic sums stay
     refused: their representation is not settled here. Fixtures:
     `owned-global-result-container-place` (leak-checked; the interpreter
     prints the same); the two `errors/owned-global-sum-container-place-*`
     fixtures gained a Result case, and `errors/owned-global-sum-container-set`
     now refuses a `^thread-local` Result.
   - **A struct global's field of such a sum** (built 2026-12-03), a
     defdata or a Result, in the struct or a nested one: a leaf of the
     struct place, as an optional container is (`OvLeaf.csum`,
     `ov_struct_field_csum`, which also reads a field stored erased --
     `erased_adt` on the int64 carrier). The struct's initial value must
     own it (`ov_csum_fresh` on that argument). The `set!` rewrite binds
     each sum leaf's old value, `__ov_old_uN`, and frees its containers
     (and a node) with `ov_csum_free_named` unless one of the new value's
     sum leaves of the same type is that same sum (`ov_csum_same_form`: a
     node's word compared by `tur-owned-same?`, read afresh from the global
     since a node is a move type; a Result's by a `match` comparing the
     first container of the same constructor) -- so `(set! g (G (. g b)
     (. g a)))` swaps two fields and frees nothing. `(set! (.f g) v)` frees
     the old one always. R1 (`ov_sv_csum`): the global's own sum at that
     path (once), or what `ov_csum_value_kind` takes, its locals moved; a
     store is checked by `ov_csum_value_why`. R2: `(match (. g f) ...)`
     binds the arm's containers as the place's, and `(f (& (. g f)))` is a
     lend when `f`'s `&Mode` parameter is. (A `^thread-local` struct with a
     sum leaf was refused until its thread exit could free it; below.) Two
     flag-independent gaps found and fixed on the way:
     [struct-field-of-carrier-sum-reads-as-int](../archive/struct-field-of-carrier-sum-reads-as-int.md)
     and
     [match-on-borrowed-sum-reads-the-pointer-as-the-node](../archive/match-on-borrowed-sum-reads-the-pointer-as-the-node.md).
     Fixtures: `owned-global-struct-sum-field` (leak-checked; the
     interpreter prints the same), `errors/owned-global-struct-sum-field-kept`,
     `errors/owned-global-struct-sum-field-not-owner`,
     `struct-field-carrier-sum-read` (flag off);
     `errors/owned-global-sum-container-set`'s struct is now `^thread-local`.
   - **A `^thread-local` sum of containers** (built 2026-12-03), a bare
     global or a struct's sum leaf (in a nested part stored boxed too):
     its thread exit frees the last value in C, in the thread-local block's
     destructor (`__tur_tl_block_free`, `emit_owned_csum_exit_free`): a
     switch on the tag drops each container field by its descriptor through
     `tur-owned-drop-word` (`owned_csum_exit_desc`), then releases a node --
     the destructor cannot call back into Turmeric for the
     `ov_csum_free_named` match, because the thread's block is already off
     its key. A sum leaf in a boxed part is freed before the box's glue
     runs. A sum with a container field that has no descriptor stays
     refused (`ov_csum_exit_ok`). Fixture: `owned-global-thread-local-sums`
     (leak-checked; flag off it leaks); `errors/owned-global-sum-container-set`
     now refuses a generic defdata and a struct whose sum also held a
     closure (a struct field of a generic sum since closures joined, below)
     in place of the two `^thread-local` cases.
   - **A global sum whose constructors hold closures** (built 2026-12-03):
     the same place, `OV_CSUM_PLACE`, now counting a closure as an owner
     beside a container (`ov_csum_type_owner`). Taken: a defdata of
     closures and plain values (`(defdata Act (Run (fn [int] int) int)
     (Stop))`, a by-value tagged struct with drop glue, so
     `adt_is_byvalue_product` replaces the old `needs_drop_glue` refusal in
     `ov_csum_def` and decides `ov_csum_is_node`), one that also holds a
     container (a node), an `(Option (fn ...))`, a `(Result (fn ...) E)`,
     and a struct field of any of them. A `set!` drops the old constructor's
     closures through `(tur-owned-place-replace ID __ov_cs_N 1)`
     (`ov_csum_free_named`, which now takes the place's id): now when no
     call through the place runs, parked while one does, as P6's fn global.
     A thread's exit drops them (`TUR_CLOSURE_DROP`, `owned_csum_exit_desc`
     returning -1 for a closure field; a sum of closures alone needs no
     stdlib drop). R1: a closure argument of the constructor is a fresh
     lambda (`ov_csum_arg_fresh_fn`) or goes through
     `ov_closure_owner_refusal` -- a local moves, a consuming `defn`
     parameter is consumed, another global or a lambda's parameter is
     TUR-E0719. R2: an arm's closure binder is the place's
     (`ov_csum_binder`): calling it in place is fine, keeping or returning
     it is TUR-E0720. Refused (TUR-E0722, `ov_type_reaches_sum_closure`): a
     closure inside a sum that is generic or recursive (a generic one that
     flows by value is a place since; below), or held in a struct inside
     the sum, and an Option or a Result of a struct that holds one --
     before, such a global was not refused at all, and a `set!` leaked the
     closure it replaced. A closure the place drops leaves a `^mut` it
     captured behind
     ([owned-place-drop-orphans-captured-mut-cell](../archive/owned-place-drop-orphans-captured-mut-cell.md),
     as P6's fn global does). Fixtures: `owned-global-closure-sums`,
     `owned-global-thread-local-closure-sums` (both leak-checked; the
     interpreter prints the same for the first),
     `errors/owned-global-closure-sum-set` (retired 2026-12-05),
     `errors/owned-global-closure-sum-kept`,
     `errors/owned-global-closure-sum-not-owner`.
   - **A global of a generic defdata** (built 2026-12-03): the same place.
     SR2 (`adt_app_is_byvalue_product`) gives a generic sum's application a
     by-value monomorph, `tur_adt_Bag__int`, as it gives a Result's, so
     `ov_csum_head` takes any generic defdata's application it says flows by
     value (`(Bag int)`, `(Either2 (Vec int) (Vec int))`, `(Hook int)` of a
     closure), with its arguments put into each field as a Result's are; an
     Option keeps its own rule (a closure only), and one on the int64
     carrier is no place. Nothing else was generic-specific: the `set!`
     free, R1, R2, the struct leaf and the thread exit took it as they take
     a Result. A recursive defdata, generic or not, stays refused. Found
     and fixed on the way, flag-independent:
     [generic-sum-nullary-ctor-node-leaks](../archive/generic-sum-nullary-ctor-node-leaks.md)
     -- `(Holder (Empty) 0)` minted `(Empty)` as the erased node, copied it
     into the `(Bag int)` field and leaked the node. Fixtures:
     `owned-global-generic-sums` (leak-checked; the interpreter prints the
     same), `generic-sum-nullary-ctor-node-freed` (flag off, leak-checked);
     `owned-global-thread-local-closure-sums` gained a `^thread-local`
     `(Bag int)` of a Vec and a closure, the two
     `errors/owned-global-sum-container-place-*` fixtures a `(Bag int)`
     case, and `errors/owned-global-sum-container-set` and
     `errors/owned-global-closure-sum-set` refuse a recursive generic
     defdata (and a struct field of a sum that also holds a struct) in
     place of the generic ones (the second retired 2026-12-05: a global
     whose type owns closures and nothing else leaks rather than being
     refused).
   - **A sum whose constructors also hold a plain struct** (built
     2026-12-03): the same place -- `(defdata Shape (Circle Pos (Vec int))
     (Nil))`, a by-value `(defdata Act (Run (fn [int] int) Pos) (Stop))`, a
     generic `(Hold (Vec int))` of `(Has Pos A Id)`, a `(Result (Vec int)
     Pos)` -- and a struct global's field of one. `ov_csum_def` takes a
     field of a plain struct (one constructor, owns nothing:
     `ov_csum_type_plain_struct`). Held inline (a non-generic by-value sum,
     or a generic monomorph's one-word struct) it needs nothing; held in a
     box of its own (`ov_csum_field_boxed`: every struct field of a node,
     which its caller boxes; a generic monomorph's struct wider than a word,
     `adt_field_is_wide_box`; a Result's payload, its pointer box) the
     `set!` frees the box in that constructor's arm. A `match` binder takes
     a copy of the struct, not the box, so the box's word is read out of
     the old value instead: `(tur-owned-sum-field-word (& OLD) CI FI)`,
     folded by the compiled backend (the word when OLD is constructor CI, 0
     otherwise; the interpreter's body is 0, it keeps no boxes), then
     `tur-owned-box-release`. A node is lent (`&`): it is a move type, and
     `tur-owned-node-release` consumes it after. A struct place compares
     an arm that holds no container by its first box word
     (`ov_csum_same_form`): a new value that hands the old sum back holds
     the same box, and a new constructor boxes a copy. A thread's exit
     frees the box (`owned_csum_exit_desc` -2). Still refused (TUR-E0722):
     a struct in the sum that owns something itself. A sum of plain values
     and structs alone is no place: a generic one's monomorph is a copy
     type whose copies share the box
     ([generic-sum-wide-struct-box-has-no-owner](../reported/generic-sum-wide-struct-box-has-no-owner.md)).
     Found and fixed on the way, flag-independent:
     [generic-sum-wide-struct-field-match-binds-the-box](../archive/generic-sum-wide-struct-field-match-binds-the-box.md)
     (a `match` on `(Hold int)` did not compile) and
     [thread-local-struct-field-set-not-an-lvalue](../archive/thread-local-struct-field-set-not-an-lvalue.md)
     (`(set! (.x g) v)` on a `^thread-local` struct did not compile).
     Filed: [let-generalized-sum-local-ascribed-not-bridged](../reported/let-generalized-sum-local-ascribed-not-bridged.md).
     Fixtures: `owned-global-struct-sums`,
     `owned-global-thread-local-struct-sums` (both leak-checked; the
     interpreter prints the same for the first),
     `generic-sum-wide-struct-field-match`, `thread-local-struct-field-set`;
     `errors/owned-global-sum-container-set`'s `held` now holds a struct
     that owns a Vec.
   - **A sum whose constructor holds a struct of containers** (built
     2026-12-03): `(defdata Mode (Running Game) (Menu int))` of `(defstruct
     Game [items : (Vec int) at : Pos score : int])`, an `(Option Game)`, a
     `(Result Game E)`, a node holding a Game beside a Vec, and a struct
     global's field of one. `ov_csum_def` takes a field of a struct whose
     fields are scalars, plain structs and containers, at least one of them
     a container (`ov_csum_type_cstruct`), boxed or inline as a plain
     struct is (`ov_csum_field_boxed`). The free arm binds a copy of the
     struct and drops each container leaf (`(. __ov_cs_FI f)`) before it
     releases the box; a struct place compares an arm by its struct's
     first container (`ov_csum_same_form`). R1: the struct is built there
     by its constructor over fresh containers or locals (moved), or comes
     from a function that rebuilds it (`owned_rebuilds`, parameter 0, as
     `(mk 3)`); else TUR-E0719. R2: a `match` binder of the struct is an
     alias of the place (`ov_csum_binder`): `(. g items)` is the place's
     container (`ov_gp_cstruct_leaf`), a plain field a copy, and the binder
     whole may be lent to a function that keeps nothing of it -- a by-value
     struct-of-containers parameter is now a lend candidate
     (`ov_param_candidate`; its container fields are the handle,
     `ov_is_v_var`). Passing the binder is still a move in the language
     (a later use of it is TUR-E0005), so the arm reads its plain fields
     first. Still refused
     (TUR-E0722): a `^thread-local` one (its thread's exit frees no
     container inside a struct yet), and a struct that also owns a closure,
     an rc handle or a sum. Fixed on the way, flag-independent:
     [bare-nullary-ctor-arg-under-tyvar-param-refused](../archive/bare-nullary-ctor-arg-under-tyvar-param-refused.md)
     (`(keep (None) (Some 3))` did not type). Fixtures:
     `owned-global-cstruct-sums` (leak-checked; the interpreter prints the
     same), `bare-nullary-ctor-arg-under-tyvar-param`,
     `errors/owned-global-cstruct-sum-not-owner`,
     `errors/owned-global-cstruct-sum-kept`;
     `errors/owned-global-sum-container-set`'s `held` now holds a struct
     that owns a closure beside its Vec, and its `tl` is a `^thread-local`
     one.
   - **A struct of containers and closures in a sum, and a `^thread-local`
     one** (built 2026-12-03): `(defdata Slot (Full Handler) (Empty))` of
     `(defstruct Handler [f : (fn [int] int) n : int])`, and the struct of
     containers above in a `^thread-local` global. `ov_csum_type_cstruct`
     also takes a closure field when the struct is not `^copy`
     (`ov_cstruct_owner_field`); such a struct `needs_drop_glue`, so a
     non-generic one is boxed (`ov_csum_field_boxed`) and its CtorField,
     which carries no `full_type`, is typed from its def
     (`ov_csum_field_type`). The free arm hands each closure leaf to
     `tur-owned-place-replace`, deferred while a call through the place
     runs, as a closure sum's arm does. R1: a closure argument of the
     struct's constructor is a fresh lambda or a local moved; a function
     that returns such a struct is a rebuild too (`ov_infer_rebuild`). R2:
     a closure field of the binder is the place's -- `((. h f) 5)` calls it
     in place, a program `let` of it, a return of it or a store of it is
     TUR-E0720. The thread's exit frees it by `owned_csum_exit_desc` -3
     (inline) or -4 (boxed): each container leaf by its descriptor, each
     closure by `TUR_CLOSURE_DROP` (`owned_csum_exit_cstruct_leaf`,
     `emit_owned_csum_exit_free`). Still refused (TUR-E0722): a `^copy`
     struct of closures (copies share the env), and a struct that also
     owns an rc handle or a sum (`(Option (Vec int))`). Fixtures:
     `owned-global-closure-struct-sums` (the interpreter prints the same),
     `owned-global-thread-local-cstruct-sums` (leak-checked),
     `errors/owned-global-closure-struct-sum-kept`;
     `errors/owned-global-cstruct-sum-not-owner` gains a struct of a kept
     closure; `errors/owned-global-sum-container-set`'s `held` now owns an
     optional Vec, and its `tl` is gone.
   - **A container of `any` values** (built 2026-12-03): a `(Map int any)`,
     `(Vec any)` or `(MutableMap int any)` global is a place, and such a
     local is dropped at scope exit. `any` is a copy type: the container
     keeps each tagged value in an element box of its own (repr_of's
     BOXED_AGG) and hands back a copy, so it owns the box and nothing the
     value points to (a widen's box is the `any` value's,
     `let_binding_any_freeable`). `ov_drop_eligible` and
     `ov_container_desc` take it as they take a plain struct
     (`ov_any_word`; the Vec's element boxes by `type_is_boxed_container_elem`,
     the MutableMap's by `ov_mm_boxed_vals`, the Map's by the HAMT's value
     ops), and `ov_type_form` spells `any` for the `set!`'s ascription.
     This was the last corpus fixture refused TUR-E0722:
     `r7rs-threads-stress`'s shared `(Map int any)`, reassigned by
     `map-assoc` under a mutex. Filed, flag-independent, and fixed
     2026-12-06: [mutmap-any-value-tag-lost-in-interpreter](../archive/mutmap-any-value-tag-lost-in-interpreter.md) -- its
     `MutableMap` stores a float since.
     Fixture: `owned-global-any-containers` (leak-checked; the interpreter
     prints the same).
   - **A recursive sum of containers** (built 2026-12-03): `(def ^mut stack
     : L (Nil))` of `(defdata L (Cons (Vec int) L) (Nil))`, a tree of them,
     and a node that holds a sum of containers which is a node itself
     (`(defdata A (Ah (Vec int) B) (An))` of `(defdata B (Bh (Vec int))
     (Bn))`, which `ov_csum_def` leaves out: its free has to follow the
     nodes). Such a def (`ov_dsum_def`: two or more constructors on the
     int64 carrier, not generic, every field a scalar, a container, a plain
     struct, or a node of the def itself or of another such def that does
     not hold it back) makes a deep sum place, `OV_DSUM_PLACE`. Its `set!`
     frees the old value's nodes by stdlib/vec.tur's `tur-owned-sum-walk`,
     driven by a table of the type that the backend folds
     `tur-owned-sum-table` to (`emit_owned_dsum_table`): each node's
     containers by their descriptor, its plain structs' boxes, its nodes,
     then the node -- except what the new value holds. R1 (`ov_ds_tail`)
     lets the new value hold the old one whole, once, inside new nodes (a
     push, `(Cons v stack)`: the walk frees nothing when the old value sits
     within the push's depth of the new one), be a part of it on its own (a
     pop, `(match stack (Cons v r) r (Nil) (Nil))`: the walk stops where it
     meets the new value), or neither (a replace). Any other part of the
     old value in a new node is TUR-E0719, as is the old value twice. A
     function that builds one on every path is a rebuild
     (`owned_returns_fresh_sum`). R2 takes a `match` binder of a node or a
     container for the place: a `let` of one, a return or a store is
     TUR-E0720, and lending one to a function that keeps nothing of it is a
     read. The global is lent by reference, `(size (& tree))` of `[t : (&
     Tree)]` (`ov_ref_container_param` takes the deep sum), as a csum place
     is: passed by value, it would move. The place inside its own `set!`
     value is not a move either (`elab_owned_place_self_move`, in the
     rewrite and in the interpreter's plain `set!`), so a push leaves the
     global usable after it. The lend and payload masks are now one joint
     greatest fixed point, so a recursive `(size (& r))` of an arm's binder
     is a lend on the first pass. A `^thread-local` one's last value is
     walked at its thread's exit. The nodes of a def that reaches no
     container are not unique -- two values may share them -- so the walk
     leaves them, as a `set!` always has. A field erased to the word of a
     drop-glued struct (a struct holding a closure) is not a node: such a
     def is refused, and `ov_csum_def`'s "another sum in a field" refusal
     leaves it to `drop_inner_def`, as before. Still refused (TUR-E0722): a
     recursive sum that holds a closure, one in a struct's field, and one
     started from another global's container (`(Link keep (End))`, fixture
     `errors/owned-global-sum-container-set`). Fixtures:
     `owned-global-recursive-sums` (leak-checked; the interpreter and the
     JIT print the same) and `errors/owned-global-recursive-sum-not-owner`.
   - **A generic recursive sum of containers** (built 2026-12-03): `(def
     ^mut stack : (Stk (Vec int)) (Empty))` of `(defdata Stk [T] (Push T
     (Stk T)) (Empty))`, a `(Tree (Vec int))`, a `(Bag int)` of `(Full (Vec
     A) (Bag A))`, a `(Stk (Map int int))`, and a `(Stk L)` of the
     non-generic `L` above. Such an application is on the int64 carrier
     (not `adt_app_is_byvalue_product`), and its node is the instance's
     monomorph, `tur_adt_Stk__Vec__int`, laid out word for word as the
     def's own. `ov_dsum_def` now takes it (`ov_dsum_gen_head`): each
     field's code comes from its `full_type` with the type arguments put in
     (`ov_dsum_gen_code`) -- the instance's own type is SELF, by
     `type_eq`, so a field of another application of the def (polymorphic
     recursion, `(Nest (Vec A))` in a `(Nest A)`) is no node of this table
     and refused; a container its descriptor; a non-generic deep sum the
     other table (-6). The backend emits the table at the monomorph's C name
     (`emit_owned_dsum_type_table`, `type_register_adt_app`), in the
     `set!`'s walk and at a `^thread-local` one's thread exit. R1 reads a
     generic constructor's argument by the value under its erasing
     ascription. The rest -- R2, the lend, the rebuild -- is the
     non-generic place's. Still refused (TUR-E0722): polymorphic recursion,
     a generic node that holds another generic one's nodes (`(Stk (Stk (Vec
     int)))`), and a closure or a struct in one. Fixtures:
     `owned-global-generic-recursive-sums` (leak-checked; the interpreter
     and the JIT print the same), and generic cases in
     `errors/owned-global-recursive-sum-not-owner` and
     `errors/owned-global-sum-container-set` (whose `bag` -- `(Bag int)` --
     was refused before and is taken now; `nest` replaces it). **Found on
     the way:** `(set! s (Push (vec-new) s))` and `(set! o (Some
     (vec-new)))` are refused flag-independently
     ([set-bang-nested-open-constructor-refused](../archive/set-bang-nested-open-constructor-refused.md));
     the flag's `(:: v T)` rewrite hid it in the compiled program, not
     under `--interpret`. Fixed 2026-12-06: a constructor under a ground
     expected type hands each argument its field's type.
     **Found and fixed on the way, flag-independent:** a global of a
     recursive defdata that holds a Vec, passed by value to a function that
     consumes it, emitted `tur_adt_L x = <int64>` -- a C compile error. The
     self field's stale `drop_inner_def` made `elab_byval_localowned_adt`
     take the int64-carrier node for a by-value product and clone its
     spine as one; it now takes only a by-value product
     (`adt_is_byvalue_product`).
   - **A global declared without `^mut`** (2026-12-06). It is never
     reassigned, but its contents change, and a take out of it frees what a
     held read of its element borrows. It was no place, so nothing refused
     `(popper (vec-get gv 1))` with `popper` popping `gv` -- a use after free
     the `^mut` spelling refused. One whose elements own something (or are
     closures), and a struct global, are places now with or without `^mut`
     (`ov_container_place_kind`, `ov_struct_place_def`). Only the read and
     take checks, counted closure reads and thread exit apply; a `set!` of
     one still gets the base language's error. That also frees a handler
     replaced in, or deleting itself from, a non-`^mut` registry
     ([owned-non-mut-global-container-elements-untracked](../archive/owned-non-mut-global-container-elements-untracked.md)).
     Such a place that is also kept -- returned by a getter, bound by a
     `let`, stored -- is not refused, as a `^mut` one with a `set!` is: its
     discards free nothing, so a `vec-set!` or `mutmap-set!` leaks what it
     replaces, as before it was a place (`ov_place_go_leaky` puts the calls
     it pointed at the freeing twins back; fixture
     `owned-non-mut-global-kept-and-replaced`).
     Alongside: a `let`-bound element read handed to a call that takes from
     its container was not refused, only a use after the call
     ([owned-let-read-lent-to-a-taking-call](../archive/owned-let-read-lent-to-a-taking-call.md));
     and `ov_type_reaches` walks a parameterless struct's fields, so a
     callback handed a `^borrow` struct parameter's element is no longer a
     false TUR-E0720. Fixtures `owned-non-mut-global-places`,
     `owned-borrow-struct-callback`,
     `errors/owned-non-mut-global-elem-held-across-take`,
     `errors/owned-let-read-lent-to-a-taking-call`,
     `errors/owned-let-read-lent-to-a-dropping-callback`.
     A place reached through a `let` rename of it or a getter is the place
     (`ov_alias_root`, `owned_returns_cplace`), on the read side and the take
     side: a read held across a take was missed whenever either went
     through one, with `^mut` too, and a getter defined after its caller is
     resolved with the deferred reads
     ([owned-place-alias-read-held-across-take](../archive/owned-place-alias-read-held-across-take.md);
     `errors/owned-place-alias-read-held-across-take`, `owned-place-alias-read`).
   - **Not taken: a sum whose payload is a closure, as an element** (a Vec
     of optional callbacks, `(Vec (Option (fn [int] int)))`): a local leaks
     its closures and a global's `set!` stays TUR-E0722. A sum whose
     payload is a container is taken since 2026-12-05 -- a Vec, MutableMap
     or Map of `(Option (Vec int))` or of a defdata of containers, and a
     struct with an `(Option (Vec int))` field, as an element or a local
     (the P7 bullets above). Its reads hand the payload out where a struct
     box's do not -- a `match` binder of a read, `unwrap` of one, a helper
     that returns its binder -- so those are views now, with the borrow
     tracking a read itself has. The closure case needs the same for a
     called binder.
   - Not yet: a discard on an inner container of a local or global
     (`(vec-set! (vec-get g y) x (vec-new))` on a Vec of Vecs of Vecs)
     leaks what it discards -- the patch reaches the place or the local,
     not the containers inside it; a container stored into a Map other than
     through `map-assoc` (`map-assoc-eq`) is not counted, and leaks; a
     struct local's field that is a container of containers frees only the
     outer one.
   - Fixtures: `owned-global-nested-containers` (leak-checked, the same
     output on all three engines; flag off it leaks 3504 B in 88
     allocations), `errors/owned-nested-container-not-owned`;
     `errors/owned-global-container-set`'s Map case says why it is still
     refused; `owned-vec-local-dropped-kept`'s `stored` no longer reads the
     Vec it pushed into a global (the push moves it).
9. **P8: graduation.** The refused-site counts, the migrations, and the flag
   becomes the default. Not before P7: the flag does not graduate with a
   refusal that limits what a global can hold. (Since 2026-12-05 none does:
   TUR-E0722 is retired, and a global no place frees leaks what its `set!`
   replaces. Graduating is the user's call.)

## Where it can go wrong

- **The stdlib is inline C.** No walk sees into `vec-push!`. The ownership
  contract lives in its signature and has to be audited by hand, once, for
  every container operation.
- **Three engines.** R1 and R2 are checked at elaboration, so they apply to
  compiled code, `tur jit` and `tur --interpret` alike. The frees are the
  compiled program's and the JIT's. The interpreter tracks and sweeps its
  collections itself and must not double up.
- **Multi-shot continuations.** A container live across a perform that is
  answered twice is dropped once, after every resume, as a struct's closures
  are (the CPS reap list). A push between the container's binding and a
  perform must not run twice over one moved value.
- **A wide element that owns.** A by-value struct element with a closure
  field is copied out by `vec-get` today. That copy is a shared view of the
  closure, so R2 has to treat it as a borrow too.
- **Regions.** A container built inside `with-region` or `bt-scope` is
  already bound by the region store hooks (`CLAUDE.md`). A take or replace
  primitive is a new store and joins that list.
- **A wrong free is worse than the leak.** Every earlier step in the closure
  report kept a `-kept` fixture whose `main` calls through what was refused,
  so a wrong free fails the leak-check gate. Each phase here does the same.

## What this plan does not cover

- Two lambdas over one `^mut` cell that live apart. That needs a counted
  cell and is its own piece of work.
- A lambda handed to a spawn that can park. That needs the inferred consume
  mask. R1's declared consuming parameter is the same mechanism, so the
  calling convention it settles should be the one that work reuses.

## Checked for P6, 2026-11-30

Both facts the deferred drop depended on, measured on this branch.

### Threads

- **A plain `^mut` global is reachable from every thread, unsynchronized.**
  The [mutable-globals guide](../guides/mutable-globals-guide.md) says so
  ("no synchronization of any kind ... nothing diagnoses it"), and a probe
  agrees: a closure run by `async` calls through a global while `main`
  reassigns it, and it compiles and runs.
- **An atomic counter would not make that safe.** A caller reads the
  global's value and then bumps the counter. Between the two, another thread
  can replace the value and drop it. Closing that gap needs a lock around
  every call, which is not what a global is.
- **`^atomic` cannot hold a function.** It takes eight-byte scalars only
  (`int`, `float`, `cstr`, `ptr`), and refuses a `(fn ...)` type.
- **`^thread-local` has one copy per thread**, so a plain counter is exact
  for it. Calling one that holds a function did not compile then
  ([thread-local-fn-global-call-names-an-undeclared-variable](../archive/thread-local-fn-global-call-names-an-undeclared-variable.md),
  fixed 2026-12-01).
- **`rc<T>` is not `Send`.** Capturing one in `thread-spawn` or `async` is
  TUR-E0010. So an `rc`-shared container cannot reach a second thread by
  capture, only through a plain global.
- **The default `async` scheduler runs every fiber on one OS thread.** The
  multi-threaded one is opt-in (`stdlib/scheduler_mt.tur`).

So the counter is a plain one, kept per thread. That is exact for a
`^thread-local` global, for an `rc`-shared container, and for a plain global
in a program with one thread. It is not safe for a plain `^mut` global that
two threads use: today that race leaks the old closure and otherwise works;
with a drop it becomes a use-after-free. "A plain global when the program
can start a thread", below, is the rule that follows.

### Continuations

- **A call through a stored closure cannot return twice.** A closure that
  performs an effect its caller would have to handle, or takes a
  continuation with `shift`, is refused when it is stored in a global or
  pushed into a vec ("escapes this function value: it is returned, stored
  ..."). `cloneable-shift` needs its `cloneable-reset` in lexical scope
  (TUR-E0016). The worry the plan recorded, a count that a second return
  would get wrong, cannot arise.
- **It can park.** A stored closure may `await` inside its body, and other
  fibers run in the meantime. So the record has to be a count per place,
  not a stack: with a count, a reassignment made while the call is parked
  waits for it, which is the wanted behaviour.
- **It can be abandoned.** Three ways, all of which compile and run today
  through a stored closure:
  - `escape` / `call/cc`: `(k v)` unwinds with `longjmp`;
  - an abortive `shift`: the same, to its `reset`;
  - a panic caught by `catch-unwind`: this one returns through each frame,
    so code placed right after the call still runs.

  After a `longjmp` the decrement is skipped, and that place's count stays
  raised. Every later drop from it is then parked for good: the leak it is
  today, never an early free. Restoring the counts where the jump lands is
  possible and can come later.

## A plain global when the program can start a thread

Decided 2026-11-30. A drop happens only where it is provably single-threaded.

| Program | Plain `^mut` global | `^thread-local` global |
|---|---|---|
| Uses no thread-starting module | dropped, deferred while in use | dropped, deferred while in use |
| Uses one | not dropped on reassignment (today's leak), with a warning | dropped, deferred while in use |

- **"Can start a thread"** means the program uses a stdlib module that does:
  `thread`, `threadpool`, `future`, `taskgroup`, `session` or `httpd`. So
  every `httpd` server counts, and those are the programs most likely to
  keep a handler table in a global.
- **In such a program a plain `^mut` global is not an owner.** The move-in
  and borrow-out rules still apply, so nothing dangles. Only the drop is
  skipped, for the global itself and for the elements of a container held in
  it: replacing an element of a shared global vec has the same cross-thread
  hazard as reassigning the global.
- **The compiler warns once per such global**: it is not freed on
  reassignment because the program can start threads, and `^thread-local`
  is the fix when one thread uses it, or each thread should have its own.
- **`^thread-local` covers the common case.** A global that only `main`
  sets up and calls is exactly a thread-local whose other copies are never
  made.

The alternatives were to drop anyway, which turns an existing race into
memory corruption in exactly those server programs, and to never drop a
plain global at all, which gives up the free for every single-threaded
program.

### What is left out, on purpose

- **A global that threads genuinely share stays a leak on reassignment.**
  Freeing it safely takes a handle with an atomic count, so each in-flight
  caller holds its own reference, and a lock around "read the global and
  take a reference". `Arc` (`stdlib/arc.tur`) holds only an `int` today, so
  there is no such handle for a closure. A typed `Arc<T>` that drops its
  payload is the follow-up, outside this plan. The lock discipline would
  still be the program's, as it is for all shared mutable state.
- **A C library that calls back on its own thread is invisible.** A program
  that uses one is treated as single-threaded. That is already unsafe today
  for anything counted with `rc`, so it is not a new hole, but a drop makes
  it one more thing such a callback must not touch.
