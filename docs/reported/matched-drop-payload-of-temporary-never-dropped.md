# A Drop-instance payload matched out of a temporary `Option` is never dropped

> Status: narrowed again 2026-12-15. The filed repro is fixed: a match
> binder that takes a Drop payload out of a scrutinee temporary drops it, and
> a struct or sum `let` local that only lends its payload drops it at scope
> exit (below). Since 2026-12-15 a payload moved on one arm of the body's
> tail `if` / `match` is dropped on the other arms, a struct field that is a
> sum holding a Drop value is dropped, and so is a sum holding a struct with
> a Drop field (`(Option Box1)`), a `^mut` local's `set!` drops the value
> it overwrites, and a struct nested in a struct, or a struct with a sum
> field held in a sum, is released leaf by leaf, and a payload moved on one
> arm of a `match` on the local itself is dropped on the others. Open: a
> local captured by a lambda, and the shapes the arm rule declines (below).

**Severity: low-medium (a Drop instance that never runs, once per match).**
Filed 2026-11-30; found while checking
[closure-returning-affine-capture-drops-it-twice](../archive/closure-returning-affine-capture-drops-it-twice.md).
Widened 2026-12-10 (below): every aggregate, not just a matched temporary.

## Repro

```turmeric
(defn mk-opt [k : int] : (Option Res) (Some (mk k)))   ; `Res`: ^affine, Drop
(defn use-opt [k : int] : int
  (match (mk-opt k)
    (Some r) (peek r)       ; `peek` takes `^borrow r`
    (None)   0))
```

`(use-opt 9)` returns 9 and the live `Res` count stays at 1: the arm's binder
`r` owns the payload of a temporary nothing else holds, borrows it, and the
arm ends without dropping it. No closure is involved.

The neighbouring shape with a CLOSURE payload is
[returned-sum-closure-payload-never-dropped](../archive/returned-sum-closure-payload-never-dropped.md).

## Wider than a matched temporary (checked 2026-12-10)

The binder is not the gap; the aggregate is. On both engines, an `^affine`
Drop value held inside ANY aggregate never has its Drop run:

```turmeric
(defdata MaybeRes (Has Res) (Nope))
(defstruct Box1 [r : Res])
(let [o (Has (mk 3))] 0)      ; live count stays +1
(let [b (Box1 (mk 3))] 0)     ; +1
(let [o (Some (mk 3))] 0)     ; +1
(let [o (mk-opt 7)] (match o (Some r) (peek r) (None) 0))   ; +1
```

So the "named local keeps owning its payload" case the fix direction sets
apart leaks the same way. A struct field's drop glue covers rc, ref, weak,
closure and nested drop-glue aggregates (`elab_structs.c`, the
`needs_drop_glue` sites) but not a field whose type has a Drop instance, and
an `(Option T)` payload has no glue at all. The fix is drop glue that calls
the field's Drop method (making the aggregate move-only, as `needs_drop_glue`
already does), on both engines; the binder rule below then falls out.

## What is fixed (2026-12-11)

`elab_drop_field_scope_drops` (`src/compiler/elab_forms.c`): a `let` local of
a non-generic, single-constructor by-value struct, initialised fresh, gets
`(defer (<Drop.drop> (.r b)))` for each field whose type is a move-only Drop
opaque, under the rc-field auto-drop's guards (not moved, not consumed).
Both engines, a performing function included (fixture
`drop-field-of-struct-local-dropped`).

A field moved OUT of the struct, `(rel (.r b))`, moves the struct (since
[affine-field-moved-out-twice-accepted](../archive/affine-field-moved-out-twice-accepted.md)),
and the drop is skipped whenever the field, or the struct itself, is used
other than as a `^borrow` argument or a read of another field. Those shapes keep the old leak rather than risk a
double Drop: a `match` on the struct, a lambda that captures it, and a field
moved out on one `if` arm only.

### Sums and match binders (2026-12-11)

- `elab_match_drop_owned_binders` (`src/compiler/elab_forms.c`, called from
  `elab_match`): when the scrutinee yields a fresh owner (a call, a block
  ending in one), each binder of a move-only Drop type that its arm only
  lends gets `(defer (<Drop.drop> r))` at the arm's end.
- `sum_drop_defer`: a `let` local of a sum or an applied sum (`(Option
  Res)`, `MaybeRes`) that the body only lends -- `^borrow` arguments, and
  matches whose Drop-typed binders are only lent -- gets `(defer (match o
  (Has __sd) (<Drop.drop> __sd) (Nope) nil))`, elaborated from a form in the
  `let`'s scope with its diagnostics captured.  The same match allowance
  now applies to a struct local (`(match b (Box1 r n) (peek r))`).

Fixture `drop-payload-of-sum-dropped`, both engines and a performing
function.  Anything else that touches the binder or local -- moved into a
call, returned, captured -- keeps the old leak, never a second Drop (a move
on one arm only: below).

### A payload moved on one path only (2026-12-15)

`drop_field_into_arms` (`src/compiler/elab_forms.c`, from
`elab_drop_field_scope_drops`): when a struct local's Drop field, or a sum
local's payload, escapes only inside the arms of the `let` body's tail `if`
(with an else) or `match` -- possibly the last item of a `do` or the body of
an inner `let`, recursively -- each arm that neither hands it on nor names
the local whole becomes `(do <arm> (defer <drop>))`. An arm that escapes is
walked into when it is a join of its own, and left alone otherwise; an arm
that leaves (`return`, a TY_NEVER arm) is left alone. The drop goes only on
a path that never moved the payload, so it cannot be a second one.

The arm drop is a `resume_once_drop`: in a program that can resume a
continuation twice, the CPS pass strips it (`cps_strip_resume_once_drops`),
and the interpreter skips it once a multi-shot resume has run
(`TuriEnv.multishot_resumed`, checked where a defer fires). There it leaks
as before, and TUR-E0500 does not refuse the program for it.

Fixtures `drop-payload-moved-on-one-arm-dropped-on-other` (struct field and
sum payload; nested joins, a `match`, a `return` arm, a performing function)
and `-multishot`.

Still declined: an escape before the join or in its condition or
scrutinee, an `if` with no else, a sibling binding that moves the payload,
and a join that is not the body's tail (`(+ (if ...) 1)`).

### A struct field that is a sum (2026-12-15)

`(defstruct Box2 [o : (Option Res) n : int])`: the field's type has no Drop
instance, so the field loop skipped it. It now drops such a field the way a
sum local is dropped -- `sum_drop_defer_at` builds the same match with
`(.o b)` as its scrutinee -- under the same guards, the arm placement above
included. A match on the field whose Drop binders are only lent counts as a
read (`drop_field_use_escapes`), as a match on a sum local does. The
interpreter's multi-shot path accepts a defer whose body is such a match
(`ws_defer_body_ok`), so a `^multishot` handle around one stays on the work
stack. Fixture `drop-payload-of-sum-field-dropped` (no payload, a lent
payload, one moved on one arm, two Drop payloads beside a Drop field, live
across a perform), and a case in the `-multishot` twin.

### A sum holding a struct with a Drop field (2026-12-15)

`(Some (Box1 (mk 3) 1))`: the payload is a struct, which has no Drop
instance, so neither a sum local's drop nor a match binder's saw it. A
non-generic by-value struct with a Drop field (`struct_drop_fields_def`) now
counts as owning those fields: `binder_drop_call` drops a binder of that type
field by field, `binder_drop_escapes` asks of each Drop field whether the arm
hands it on (or the whole struct), and `sum_may_hold_drop` accepts such a
payload. So a sum local, and a match binder taking the struct out of a
temporary, drop the fields when nothing hands them on. As for a sum of a
Drop opaque, such a local live across a perform a `^multishot` handler
answers is refused (TUR-E0500, "bind it after the perform"). Fixture
`drop-payload-struct-in-sum-dropped`.

Left (then): the payload moved on one arm of a `match` on the local itself
-- since fixed, below -- and a struct payload whose own fields are sums
(fixed with deeper nesting, below).

### A `^mut` local's `set!` (2026-12-15)

`(let [^mut r (mk 1)] (set! r (mk 2)) ...)` overwrote `(mk 1)` with no drop:
the scope exit released only the last value, so a loop that `set!`s leaked
one per iteration. A `set!` after a move is refused (TUR-E0150 / TUR-E0005),
so at any accepted `set!` whose value does not hand the old value on, the
local still owns it. `elab_set_drop_old_first` (`src/compiler/elab_forms.c`)
now elaborates such a `set!` as

```turmeric
(let [__setv value] (do (do nil (defer <drop old>)) (set! r __setv)))
```

-- the new value first (it may perform, or read the old one through a
borrow), then the old one's drop, then the store. A Drop opaque local is
handled in `elab_set`; a struct local's Drop field, a struct's sum field
and a sum local are handled where their scope drop is decided
(`set_drop_old_visit`, from `elab_drop_field_scope_drops`), and only when the
body has no escape at all, so the whole old value is owned at every
`set!`. The drop is a `resume_once_drop`, like the arm drops above: a
program that can resume twice leaks the old value, as before. MS2b now
walks a `set!`: one after the perform gives its target a value each run
makes for itself, as a `let` after it does, so its scope drop is not a
second release (a branch's `set!` counts on that branch only). Fixtures
`drop-mut-local-set-drops-old-value` and `-multishot`.

A struct or sum local whose payload escapes somewhere in the body keeps
the old leak at its `set!`s.

### Deeper nesting (2026-12-15)

`(defstruct Outer [b : Box1 m : int])`: a field that is a struct owning a
Drop value had no drop -- the field loop only knew a Drop opaque and a sum.
`type_owns_drop_deep` (`src/compiler/elab_forms.c`) now answers "can this
value own a Drop value" through plain structs and sums, bounded, and
`struct_drop_fields_def` uses it, so `Outer` and a `Box2 [o : (Option
Res)]` count as owning their fields. `deep_drop_of` builds the release of
a place -- a variable or a chain of field reads -- leaf by leaf: the Drop
method for an opaque, the scope drop's match on the field path for a sum
(`sum_drop_defer_path`; a match binder it names is put in a scope of its
own while the match is elaborated), and the same over each owning field of
a struct. A struct local's such field gets it at scope exit
(`drop_field_deep_defer`), through the arm placement and the `set!`
rewrite above too; a match binder of such a struct gets it through
`binder_drop_call`. The escape walk reads a deeper field chain, `(.n (.b
o))`, as handing on only what the selected value can own, and a `^borrow`
argument of any chain over the local as a view. Fixture
`drop-field-of-nested-struct-dropped` (a scalar read, a lent leaf, the inner
struct moved on one arm, a sum inside, three field kinds side by side, a
`set!` loop, a match on a temporary, a sum holding a struct with a sum
field, a performing function).

As for a direct Drop field, such a local live across a perform a
`^multishot` handler answers is refused (TUR-E0500); before, it was accepted
and leaked.

### A move inside a match on the local itself (2026-12-15)

`(let [o (Some (mk 3))] (match o (Some r) (if c (do (rel r) 1) (peek r))
(None) 0))`: the arm rule stopped at a scrutinee naming the local, so the
payload leaked on every path that kept it. `drop_field_into_arms` now
treats such a match by its binders: each binder that owns a Drop value --
a Drop opaque, or a struct owning one, whose field reads are watched as a
whole (`DROP_FI_ANY`) -- is walked as a root of its own
(`DropFieldArmMk.binder`, dropped by `drop_binder_defer`), so the paths of
its arm that never hand it on drop it, and an arm that only lends it drops
it at its end. Two binders of one arm are each placed on their own paths.
An arm that binds the whole value, or names the local, is left alone.
Fixture `drop-payload-moved-in-match-on-local`.

Still declined: an alias of the binder (`(let [q r] ...)`), a loop that
moves it, an arm that leaves (`return`), and a program that may resume a
continuation twice (the drops are resume_once_drops).

## Why it matters next door

A let-bound lambda returning `(Some w)` over its Drop capture `w` used to
"work" by accident: the let dropped `w` with the env, and the match binder
never dropped it, so the count came out even. Since the let no longer drops a
capture its result may be (closure-returning-affine-capture-drops-it-twice),
that shape shows this leak instead.

## Fix direction

A match binder that takes an owning payload out of a scrutinee TEMPORARY is
the payload's owner, as a `let` local bound to the same value would be: drop
it at the arm's exit unless the arm moved it on. The scrutinee being a named
local (which keeps owning its payload) is the case to keep apart.
