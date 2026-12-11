# A Drop-instance payload matched out of a temporary `Option` is never dropped

> Status: narrowed 2026-12-11. A by-value STRUCT local owning a Drop field
> now runs its Drop at scope exit (below). Open: a sum or `Option` payload,
> a struct the body matches on, captures in a lambda or moves on one path
> only, and the matched temporary this report was filed about.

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
