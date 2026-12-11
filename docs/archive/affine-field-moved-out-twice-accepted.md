# An `^affine` field can be moved out of a struct any number of times

> Status: RESOLVED 2026-12-11. Reading a move-only opaque field off an owned
> local moves the local; a `^borrow` argument undoes it. Fixture
> `errors/affine-field-moved-out-twice`.

**Severity: medium (a move-only value consumed twice, no diagnostic).**
Filed 2026-12-11 while fixing
[matched-drop-payload-of-temporary-never-dropped](../reported/matched-drop-payload-of-temporary-never-dropped.md).

## Repro

```turmeric
(defopaque ^affine Res :int)
(defn mk [k : int] : Res (:: k Res))
(defn rel [w : Res] : void ...)            ; consumes w
(defstruct Box1 [r : Res n : int])
(defn main [] : int
  (let [b (Box1 (mk 3) 1)] (rel (.r b)) (rel (.r b)))   ; accepted
  0)
```

`rel` runs twice on the same `Res`, on both engines. With a Drop instance
that frees, that is a double free. The struct itself IS tracked: `(let [b
.. c b] (.r b))` is TUR-E0201.

## Root cause

The move checker marks a binding moved; a field read `(.r b)` is an
`EX_GET_FIELD` off `b` and passing it to an owning parameter marks nothing --
neither the field nor `b`. There is no per-field move state.

## Workaround in the compiler

`elab_drop_field_scope_drops` (`src/compiler/elab_forms.c`) has to assume
any non-`^borrow` use of the field moved it, and then skips the scope-exit
Drop (a leak, never a second Drop).

## Fix directions

- Partial moves: a per-field moved bit on the binding, set when `(.f b)` of
  an affine field reaches an owning position; a second use, or a use of `b`
  whole afterwards, is TUR-E0201. The scope-exit Drop then skips exactly the
  moved fields.
- Or refuse moving an affine field out of a struct at all (Rust's rule for a
  type with a Drop impl) and require a destructuring `match`.

## Fix (2026-12-11)

The second direction, in the form the base language already uses for a
linear aggregate (a field read consumes it): `elab_affine_field_read_moves`
(`src/compiler/elab_call.c`), called where `(.f b)` is elaborated
(`elab_typeclasses.c`), marks an owned local `b` moved when `f` is a
move-only opaque. A later use of `b`, the same field included, is TUR-E0201
with its own message ("use of 'b' after a move-only field was moved out of
it", a note at the take). At a `^borrow` parameter the call undoes the move
(`elab_affine_field_read_unmove`), as it undoes a variable's. Reading the
struct's OTHER fields after a take is refused too -- stricter than a
partial move, and the message points at a `match` for that.

A global, a `^borrow` parameter and other shared views are not owners and
are left alone.  No spice source or fixture tripped the new error.
