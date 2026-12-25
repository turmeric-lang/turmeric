---
title: Substructural Types
category: Type Safety
description: `^linear`, `^affine`, `^relevant` type disciplines
tags:
  - ownership
---

# Substructural Types in Turmeric

Turmeric supports three substructural type disciplines. Each discipline
restricts which structural rules a value may use:

| Annotation   | May be dropped | May be duplicated | Summary                    |
|--------------|---------------|-------------------|----------------------------|
| `^linear`    | No            | No                | Used exactly once          |
| `^affine`    | Yes           | No                | Used at most once          |
| `^relevant`  | No            | Yes               | Used at least once         |
| (none)       | Yes           | Yes               | No restrictions (default)  |

These disciplines are enabled by default; no flag is required.

---

## When to use each discipline

### `^linear` -- use exactly once

Use `^linear` for values that represent exclusive ownership of a resource, where both
dropping the resource unintentionally and aliasing it are errors.

```turmeric
(defn open-file  [path : cstr]             : ^linear FileHandle)
(defn close-file [^linear fh : FileHandle] : unit)

(defn copy-file [src dst : cstr] : unit
  (let [fh (open-file src)]
    ;; fh must be consumed exactly once
    (close-file fh)))
```

```sweet-exp
defn open-file  [path : cstr]             : ^linear FileHandle
defn close-file [^linear fh : FileHandle] : unit

defn copy-file [src dst : cstr] : unit
  let [fh open-file(src)]
    ;; fh must be consumed exactly once
    close-file(fh)
```

`ref<T>` bindings are automatically inferred as `^linear` unless another
annotation is present. You must explicitly `(drop! r)` or consume the ref --
it will not be silently freed.

**A linear call result written as a statement is `TUR-E0100`.** Nothing can
consume a value that was never bound:

```turmeric
(let [fh (open-file src)]
  (reopen fh)        ;; ERROR TUR-E0100: the FileHandle it returns is discarded
  0)
```

```sweet-exp
let [fh open-file(src)]
  reopen(fh)         ;; ERROR TUR-E0100: the FileHandle it returns is discarded
  0
```

**`set!` gives a `^mut` linear binding a fresh value.** The old value has to
be consumed by then -- before the `set!`, or by the new value's own
expression -- so a loop can thread a linear value through each iteration:

```turmeric
(let [^mut acc (start)]
  (while (more?)
    (set! acc (step acc)))   ; `step` consumes the old acc, acc holds the new one
  (finish acc))
```

```sweet-exp
let [^mut acc start()]
  while more?()
    set!(acc step(acc))      ; `step` consumes the old acc, acc holds the new one
  finish(acc)
```

Overwriting a value nobody consumed -- `(set! acc (start))` on a live `acc` --
is `TUR-E0100`.

**A value with no name is held to the rule too.** A fresh linear value
passed straight to a `^borrow` parameter has no owner -- the callee only
borrows it -- so `(h-peek (h-new 7))` is `TUR-E0100`; bind it, lend it, then
consume it. (An `^affine` type with a `Drop` instance is dropped after the
call instead.) A re-wrap that is not a fresh owner is declared
`(defn ^borrow ...)`; see [Borrowed views](#borrowed-views-defn-borrow).

**A struct with a linear field is linear.** Dropping a struct would drop its
field unconsumed, so a field whose declared type is linear needs the type to
be declared `^linear` as well (`TUR-E0100` at the field otherwise). The struct
is then consumed by a `match` or a field read:

```turmeric
(defstruct ^linear Box [h : H n : int])

(defn box-take [b : Box] : int
  (match b
    (Box h n) (do (h-free h) n)))
```

```sweet-exp
defstruct ^linear Box [h : H n : int]

defn box-take [b : Box] : int
  (match b
    (Box h n) (do (h-free h) n))
```

Reading one field of such a struct consumes the whole value, so a read that
leaves another linear field behind -- `(.n b)` here -- is `TUR-E0100`; the
`match` above is the way to take it apart.

**A generic container holding a linear value is linear too.** `(Option H)`,
`(Result H E)` and a generic struct instantiated at a linear type, `(Duo H)`,
must each be consumed, and a `match` hands the value inside back:

```turmeric
(defn try-open [path : cstr] : (Result FileHandle cstr) ...)

(match (try-open "data.txt")
  (Ok fh) (close-file fh)
  (Err msg) (println msg))
```

```sweet-exp
defn try-open [path : cstr] : (Result FileHandle cstr) ...

(match try-open("data.txt")
  (Ok fh) (close-file fh)
  (Err msg) (println msg))
```

`ok?`, `err?`, `some?` and `none?` borrow their argument, so `(? r)` and
`(if (ok? r) (use (ok-val r)) (report (err-val r)))` consume `r` once on each
path. An `if` that reads the payload in one branch and drops `r` in the other
is `TUR-E0104`; write the `match`.

A container whose type parameter reaches no field -- `Vec`, which keeps its
elements behind a `ptr<void>` -- cannot follow a linear element: `vec-get`
copies one out and `vec-free` drops them all. A linear type in that slot,
`[(h-new 1) (h-new 2)]` or a `(Vec H)` parameter, is `TUR-E0110`.

**A linear value may be bound at module level.** Linearity constrains how many
times a value is *used*, not where it may live, so a top-level `def` holding
one is fine:

```turmeric
(def hub-mutex (mutex-new))   ; Mutex is (defopaque ^linear Mutex :ptr<void>)
```

The initializer produces the value once, at static-init, and it lives for the
process -- one production, one lifetime. This is the intended spelling for a
process-lifetime mutex, connection pool, or shared registry; see
[mutable-globals-guide](mutable-globals-guide.md#any-type-may-be-bound-at-module-level).

(Older code sometimes casts such a global through `:int` and back at each
borrow. That worked around a codegen bug, not a linearity rule, and the bug was
fixed 2026-08-29.)

### `^affine` -- use at most once

Use `^affine` when a value may be discarded but must not be aliased. This is
appropriate for one-shot tokens, single-use callbacks, or initialization keys.

```turmeric
(defn initialize [^affine key : EncryptionKey] : unit
  ...)

;; OK: use once
(let [^affine k (generate-key)]
  (initialize k))

;; OK: discard without use (weakening allowed)
(let [^affine k (generate-key)]
  0)

;; ERROR TUR-E0150: affine value used more than once
(let [^affine k (generate-key)]
  (initialize k)
  (initialize k))
```

```sweet-exp
defn initialize [^affine key : EncryptionKey] : unit
  ...

;; OK: use once
let [^affine k generate-key()]
  initialize(k)

;; OK: discard without use (weakening allowed)
let [^affine k generate-key()]
  0

;; ERROR TUR-E0150: affine value used more than once
let [^affine k generate-key()]
  initialize(k)
  initialize(k)
```

Uses are counted per path. The arms of an `if` or a `match` are alternatives,
so a use in each arm is one use, and a value consumed in only some arms is
still fine:

```turmeric
;; OK: one use on either path
(let [^affine k (generate-key)]
  (if fast?
    (initialize k)
    (initialize-slowly k)))

;; OK: used on one path, discarded on the other
(let [^affine k (generate-key)]
  (when fast? (initialize k))
  0)
```

```sweet-exp
;; OK: one use on either path
let [^affine k generate-key()]
  if fast?
    initialize(k)
    initialize-slowly(k)

;; OK: used on one path, discarded on the other
let [^affine k generate-key()]
  when fast? initialize(k)
  0
```

When the type has a `Drop` instance (the owning-handle shape
`stdlib/numvec.tur` uses), "discarded" means dropped, and that holds per path
too: the arm that did not hand the value on drops it, and the value is gone
after the `if` on every path. Using it there is a use-after-move, and handing
it on inside a `while` body is refused, since a second iteration would hand it
on again. See
[emitted-code-ownership-guide](emitted-code-ownership-guide.md) for the
mechanism.

### `^relevant` -- use at least once

Use `^relevant` for values that must be observed but may be inspected multiple times.
This is appropriate for audit logs, mandatory acknowledgements, or results that
must not be silently discarded.

```turmeric
(defn log-and-store [^relevant msg : str] : unit
  (log msg)     ;; first use (duplication OK)
  (store msg))  ;; second use

;; ERROR TUR-E0151: relevant value dropped without use
(let [^relevant msg "important event"]
  0)
```

```sweet-exp
defn log-and-store [^relevant msg : str] : unit
  log(msg)     ;; first use (duplication OK)
  store(msg)   ;; second use

;; ERROR TUR-E0151: relevant value dropped without use
let [^relevant msg "important event"]
  0
```

---

## On a type declaration

The same words attach to a type. Written before the name of a `defopaque`,
`defstruct`, `defdata` or `defgadt`, `^linear` or `^affine` makes *every* value
of the type exactly-once or at-most-once, so a binding of that type is checked
without repeating the annotation:

```turmeric
(defopaque ^linear FileHandle :ptr<void>)
(defstruct ^affine Lease [secs : int])
(defdata ^linear Job (Job int))
```

```sweet-exp
defopaque ^linear FileHandle :ptr<void>
defstruct ^affine Lease [secs : int]
defdata ^linear Job
  Job(int)
```

On a binding, `^linear` marks that one binding; on a declaration it marks the
type, which is the same discipline with a wider reach. The other flags of a
declaration are written the same way: `^copy` and `^move` (the copy kind of a
struct or sum), `^heap` (keep the value behind a pointer), `^no-auto-ctor`,
and, for an opaque, `^sealed` and `^non-null`. `^linear` with `^affine` is an
error, and so is `^copy` with `^move`. See [Opaques](opaques-guide.md),
[Structs](structs-guide.md), [Sum Types](sum-types-guide.md) and
[GADTs](gadts-guide.md) for each form.

The older spelling, a keyword such as `:linear` after the name (after the
representation type, for a `defopaque`), is an error, `TUR-E0717`
(`tur explain TUR-E0717`). `tur fmt` rewrites it.
`tools/caret-type-attrs-rewrite.py` moves a file from one to the other.

## Borrowing a linear handle: `^borrow` parameters

A `^linear` (or `^affine`) handle must be consumed exactly once, but resources
typically expose **non-consuming accessors** -- reads that observe the handle
and hand it back for further use (`fs/tmpfile-path`, `mutex-lock`,
`mutex-unlock`, ...). Marking such a parameter `^borrow` lets the function read
its argument **without consuming it**: the single-consumption obligation stays
with the caller for a later consuming op.

```turmeric
;; mutex-lock / mutex-unlock borrow; mutex-free consumes.
(defn mutex-lock [^borrow m : Mutex] : nil ...)
(defn mutex-free [m : Mutex]         : nil ...)   ;; consumes

(let [m (mutex-new)]
  (mutex-lock m)      ;; borrow -- m not consumed
  (mutex-unlock m)    ;; borrow again -- still fine
  (mutex-free m))     ;; the single legal consumption
```

Rules:

- A `^borrow` parameter keeps its **nominal** type (`Mutex`, `TmpFile`, ...);
  it is not a `&T` borrow *type*, so opaque identity is checked as usual.
- Borrowing an **already-consumed** handle is `TUR-E0101`
  (`mutex-free` then `mutex-lock`).
- A handle that is only ever borrowed, never consumed, is still `TUR-E0100`
  (dropped without being consumed).
- **Inside** the borrowing function (or a `(fn [^borrow h : H] ...)` lambda)
  the parameter can be read or lent on to another `^borrow` parameter, but
  passing it to a consuming parameter is `TUR-E0109`: the caller still owns
  it, so that consumption would be a second one (a double close).
- `^borrow` is a no-op for non-linear arguments, so the same accessor works
  whether or not the handle's type is under a linear discipline.

### Releasing a linear handle at scope exit: `defer`

A `defer` written as a statement of the `let` (or function body) that binds a
linear handle consumes it when that scope ends, not where the `defer` is
written. The handle can be borrowed for the rest of the body, and it is
released on every way out, an early `return` included:

```turmeric
(let [m (mutex-new)]
  (defer (mutex-free m))   ;; the single consumption, at scope exit
  (mutex-lock m)           ;; borrows -- still fine
  (mutex-unlock m))
```

Consuming the handle again before the scope ends, in the body or in a second
`defer`, is `TUR-E0101`. A `defer` in an inner scope, or under an `if`, still
counts where it is written: it fires when that inner scope ends, or only on
some paths.

### A lambda that borrows a linear handle

A lambda whose body only lends a linear handle to `^borrow` parameters
captures the handle without consuming it. The local it is bound to may be
used for as long as the handle is live:

```turmeric
(let [m   (mutex-new)
      try (fn [] : bool (mutex-try-lock m))]   ;; borrows m
  (println (try))
  (mutex-free m)
  (try))         ;; TUR-E0101: 'try' borrows 'm', consumed before this use
```

The same holds through another name for the local, through a lambda that
captures it, and for an `if` that yields one of two such lambdas. A lambda
that consumes the handle instead owns it, and is itself linear. The check
follows locals only: a borrowing lambda stored in a struct, or handed to a
callee that keeps it, is not followed
([linear-value-borrowed-by-closure-outlives-its-consume](https://github.com/turmeric-lang/turmeric/blob/main/docs/reported/linear-value-borrowed-by-closure-outlives-its-consume.md)).

### Borrowed views: `(defn ^borrow ...)`

A typed wrapper that keeps its handle as a raw word has to re-wrap it to the
linear type before it can lend it to a `^borrow` accessor. Such a call is not
a fresh owner -- the wrapper still owns the handle -- so it must not be held
to "consume exactly once". `^borrow` before a defn's name says so: the
function's result is a **borrowed view**.

```turmeric
(defn ^borrow raw->rows-view [h : int] : Rows ```c return (int64_t)h; ```)
(defn raw->rows [h : int] : Rows ```c return (int64_t)h; ```)   ;; owning

(defn trows-count [r : TRows] : int
  (rows-count (raw->rows-view (.handle r))))   ;; lent: fine
(defn trows-free [r : TRows] : void
  (rows-free (raw->rows (.handle r))))         ;; the release takes ownership
```

- A view may be lent to a `^borrow` parameter as a temporary, discarded, or
  bound and lent repeatedly; a local bound to one is a borrow, like a
  `^borrow` parameter, and owes no consume.
- Passing a view, or a local holding one, to a parameter that consumes it is
  `TUR-E0109`: another owner still holds the handle. Re-wrap with a function
  that is not `^borrow` where the handle is released.
- A view is never dropped, even when its type has a `Drop` instance.

---

## Closures inherit the discipline of what they consume

**A closure that consumes a captured `^linear`, `^unique` or `^affine` value is
itself linear or unique** (an `^affine` capture makes it unique: callable at
most once). The obligation travels with the closure, so every check that
applied to the captured value applies to the closure that swallowed it:

```turmeric
(let [b (bytes-alloc 8)
      f (fn [] : void (bytes-free b))]
  (f)
  (f))           ;; ERROR TUR-E0101: linear value used after being consumed
```

| Shape | `^linear` | `^unique` / `^affine` |
|---|---|---|
| The consuming closure called twice | `TUR-E0101` | `TUR-E0201` |
| Aliased first (`g` = `f`), then each called once | `TUR-E0101` | `TUR-E0201` |
| Called inside a loop's body | `TUR-E0101` | `TUR-E0201` |
| Handed to a plain `(fn ...)` parameter, returned, or stored in a field or container | `TUR-E0102` | `TUR-E0201` |
| `(rc/of f)` on the consuming closure | `TUR-E0103` | `TUR-E0202` |
| The consuming closure never called | `TUR-E0100` | -- |

The never-called row is not a technicality: a consuming closure that is dropped
unused means the captured resource is never released, which is exactly what
"linear value dropped without being consumed" is for.

**Consuming, not merely capturing -- that distinction is the whole rule.** A
closure that only *reads* its capture is unaffected at any arity; a read-only
capture called twice is as legal as it ever was. Passing the capture to a
`^borrow` parameter is a read. A blanket "captures a linear value" rejection
would take out every read-only handler closure in the tree (the `httpd`
middleware family alone), which is why the rule is scoped to consumption.

### Where a consuming closure may go

There is no call-once function type, so a consuming closure may only be written
where its obligation is carried along:

- bound by a `let` (the binding is linear or unique, and the checks above
  apply to it);
- called where it is written, `((fn [] w))`;
- the operand of `async`, `thread-spawn` or `catch-unwind`, each of which calls
  it once;
- the argument of a `^linear` parameter, or for an at-most-once closure a
  `^unique` one. Inside the callee the parameter is linear or unique, so a
  second call there is refused too. `with-region` and `session-spawn` take
  their thunk this way.

```turmeric
(defn call-once [^unique f : (fn [] Res)] : int (peek (f)))
(let [w (mk 3)]
  (call-once (fn [] : Res w)))   ;; accepted
```

Anywhere else -- a plain `(fn ...)` parameter, a function's result, a struct
field, a container, a `set!` -- the closure would reach a holder that may call
it twice, handing one captured value to two owners, so it is refused.

---

## Stdlib macros

### `(must-use expr)`

Wraps `expr` so that the binding holding its value is inferred as `^relevant`.
The bound value must be used at least once before its scope exits.

```turmeric
(let [r (must-use (acquire-resource))]
  (process r)   ;; OK -- ^relevant allows duplication
  (process r))

;; ERROR TUR-E0151: relevant value 'r' dropped without use
(let [r (must-use (acquire-resource))]
  0)
```

```sweet-exp
let [r must-use(acquire-resource())]
  process(r)   ;; OK -- ^relevant allows duplication
  process(r)

;; ERROR TUR-E0151: relevant value 'r' dropped without use
let [r must-use(acquire-resource())]
  0
```

### `(with-resource [name init] body...)`

Scoped resource binding -- equivalent to `(let [name init] body...)`.
Useful to signal intent that `name` is a resource to be consumed within `body`.
With a `ref<T>` init, the binding is inferred as `^linear` and must be
explicitly consumed (via `(drop! name)` or a consuming call).

```turmeric
(with-resource [r (ref 42)]
  (drop! r))    ;; must consume the linear ref
```

```sweet-exp
with-resource [r ref(42)]
  drop!(r)    ;; must consume the linear ref
```

---

## Error codes

| Code        | Meaning                                      |
|-------------|----------------------------------------------|
| `TUR-E0100` | Linear value dropped without being consumed  |
| `TUR-E0101` | Linear value used after being consumed       |
| `TUR-E0102` | Cannot copy a linear value                    |
| `TUR-E0103` | Cannot wrap a linear value in `rc<T>`         |
| `TUR-E0104` | Linear value consumed on one path only        |
| `TUR-E0109` | A borrowed value (or view) is consumed        |
| `TUR-E0110` | Linear type in a slot that reaches no field   |
| `TUR-E0150` | Affine value used more than once             |
| `TUR-E0151` | Relevant value dropped without being used    |

Use `tur --explain TUR-E0150` (or any other code) for a detailed explanation
and fix suggestions.

---

## Interaction with other features

### `ref<T>` and linear inference

All `ref<T>` let bindings and `:ref` parameters are automatically inferred
as `^linear`. You do not need an explicit `^linear` annotation -- but you
must explicitly consume the ref.

```turmeric
(defn consume [r : ref] : int
  (drop! r)
  0)
```

```sweet-exp
defn consume [r : ref] : int
  drop!(r)
  0
```

### Affine vs. move semantics

Turmeric's ownership model is affine by default for move types (`CK_UNIQUE`):
values can be dropped implicitly but cannot be aliased. The explicit `^affine`
annotation makes this restriction visible in the type signature, enabling
the elaborator to catch double-use at compile time.

### Pattern matching

Substructural annotations are checked at each match arm independently.
A `^linear` value bound inside a match arm must be consumed within that arm.

```turmeric
(match opt
  (some v) (let [^linear r (ref v)]
             (drop! r))   ;; must consume before arm exits
  none     0)
```

```sweet-exp
match opt
  (some v)
  let [^linear r ref(v)]
    drop!(r)   ;; must consume before arm exits
  none
  0
```

---

## Borrows and Lifetimes (TY4)

A borrow (`(& x)` / `(&mut x)`) is a non-owning reference whose validity is tied
to the value it points at. Turmeric enforces, at compile time, that **a borrow
never outlives the value it borrows from** (TUR-E0105):

```turmeric
;; ERROR (TUR-E0105): `r` borrows `x`, which lives only in the inner let.
(defn bad [] : int
  (let [r (let [x 42] (& x))]   ;; x dies when the inner let ends ...
    (deref r)))                 ;; ... but r still points at it

;; OK: the borrow does not outlive its referent.
(defn deref-outer [] : int
  (let [x 42]
    (let [r (& x)]              ;; x outlives r
      (deref r))))
```

The check is flow-sensitive through `do`, `let`, and both `if` branches, so a
borrow produced inside a nested block is still attributed to its referent. It
fires at two positions: a `let` binding whose initializer is an escaping borrow,
and a function whose result is a borrow of one of its own locals. A borrow of an
equal-or-outer-scope binding is always fine.

### Borrow types and explicit `'a` lifetimes

Borrows are first-class **type annotations**, written Rust-style with the
lifetime immediately after the borrow sigil:

```turmeric
;; &'a int        -- immutable borrow with lifetime 'a
;; &mut 'a int    -- mutable borrow with lifetime 'a
;; &int           -- borrow with an elided (implicitly fresh) lifetime
```

Lifetimes are **implicitly quantified**: every distinct `'a` in a signature is a
fresh lifetime parameter, and a repeated `'a` refers to the same one (just like
type variables). A borrow may also be a **return type**, which is how an output
borrow is tied back to an input:

```turmeric
;; The result borrows from x and y (both 'a), so it is valid for as long as
;; the shorter of the two arguments.
(defn longer [x : &'a int y : &'a int] : &'a int
  (if (> @x @y) x y))
```

### Inter-procedural borrow checking

Because the return lifetime is tied to a parameter, the borrow checker follows
the relationship **across calls**. A borrow returned from a call is treated as a
borrow of the corresponding argument, so it cannot outlive that argument's
referent:

```turmeric
(defn idb [x : &'a int] : &'a int x)

;; ERROR (TUR-E0105): (idb (& a)) borrows the local `a`; returning it lets that
;; borrow escape `bad`, where `a` no longer exists.
(defn bad [] : &int
  (let [a 5]
    (idb (& a))))
```

This reuses the same TUR-E0105 escape machinery as the direct case, so a single
diagnostic is reported (no double-reporting).

### Lifetime elision and outlives constraints

A borrow parameter or return that omits a lifetime gets one by the classic
elision rules -- each borrow parameter gets its own lifetime (rule 1), a sole
input lifetime flows to an elided borrow return (rule 2), and a receiver-style
first borrow parameter lends its lifetime to the return (rule 3). Explicit `'a`
annotations override elision for the borrows that carry them.

Nested borrows imply outlives constraints: `&'a &'b T` requires the inner
reference to outlive the outer, i.e. `'b` outlives `'a`. The resulting
constraints are solved with cycle detection, so a contradictory, cyclic
signature -- e.g. one parameter `&'a &'b int` paired with another `&'b &'a int`
-- is rejected (TUR-E0106) rather than looping. The elision rules, the
name-to-id interning, and the cycle-safe solver are unit-tested in
`tests/lifetime_unit.c`; end-to-end fixtures live in `tests/fixtures/lifetime-*`
and `tests/fixtures/errors/lifetime-*`.

## See also

- [Uniqueness Types Guide](uniqueness-types-guide.md) -- `^unique` (at-most-one-reference discipline)
- `tur --explain TUR-E0100` -- linear drop without consume
- `tur --explain TUR-E0150` -- affine used twice
- `tur --explain TUR-E0151` -- relevant dropped without use
