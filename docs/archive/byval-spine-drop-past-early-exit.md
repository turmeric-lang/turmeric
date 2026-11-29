# A by-value ADT local's spine is not released when the exit could carry a pointer into it

**Status: RESOLVED 2026-11-29** -- see [Resolution](#resolution). The one
leak its last open shape still shows is not the spine: it moved to
[saffron-static-ownership-residue](../reported/saffron-static-ownership-residue.md)
(shape 4).

**Severity:** low (a leak, linear in iterations, in the one shape where an
exit really does carry a pointer into the spine).

**Narrowed 2026-11-29: the aliasing shape with a by-value field.** The typed
twin of the open shape below leaked one box per turn -- the box the binder's
cell was copied out of:

```turmeric
(defdata Lst [] (Cons [hd : int tl : Lst]) (Nil))
(defn drive [i : int n : int carry : Lst] : int
  (if (= i n)
    (match carry (Cons h t) h (Nil) 0)
    (let [xs (Cons i (Cons 7 (Nil)))]
      (drive (+ i 1) n (match xs (Cons h t) t (Nil) xs)))))
```

`t`'s copy reaches the third box and is freed after the call as a lent
temporary; the second box, which held it, had no owner (24 B a turn). The
match is `xs`'s one consumer, so its arm now frees that box after the copy,
as the own-discharge does for an owned parameter: `own_let_match_discharges`
(`src/compiler/emit_core.c`) admits an owned let local its scope does not
free, whose other uses sit in arms with no recursive field, matched at most
once per evaluation of the scope (no loop or lambda between) in a scope that
can capture no continuation. Pinned by
`tests/fixtures/byval-spine-drop-let-match-discharge` (leak-checked, with a
fresh constructor over the binder and an unused tail).

Three use-after-frees in the same machinery, all reproducing before this
change, were found on the way and fixed with it:

- The scope-exit drop's alias walk read only the `let` BODY, so an alias
  reaching a LATER binding's init --
  `(let [xs (Cons ...) ys (match xs (Cons h t) (Cons 100 t) ...)] ...)` --
  let `xs` and `ys` both free the cells they share (ASan: heap-use-after-free
  in `drop_glue`). The walk covers the later inits now
  (`localowned_scope_confined`, `src/compiler/elab_forms.c`); a sibling's
  value is confined only when its binding is a non-pointer scalar.
- The ownership provenance gave a match's binders ownership whenever the
  scrutinee was owned, though a local whose scope frees it is still read
  after the match: `(llen (match xs (Cons h t) t ...))` freed the copy of `t`
  as a lent temporary, third box included, and a later `(llen xs)` read it
  freed. Binders of such a local are views now.
- The same rule ran a match inside a lambda (each call freed the lent copy)
  and inside a `while` the local was bound outside of (each turn did). A
  local a lambda captures is never an owner now (`g_own_captured`), and a
  match inside a loop on a local bound outside it makes no owners.
  `tests/fixtures/byval-spine-drop-let-match-repeated` pins both (it was
  `byval-spine-drop-let-match-kept`, with a `known-leak` marker, until the
  later pass the same day below freed those spines too).

**What is left of the open shape below is not the spine.** In the Saffron
version the fields are `any`, so `t` is a pointer to the second cell's box
itself, and every box of `xs`'s spine is reachable from it: there is nothing
to free at the back-edge. The 2 allocations a turn are the PREVIOUS turn's
`carry` -- the cells it pointed into -- overwritten by the self-call and owned
by nobody. Closing it needs an owner for an `any` parameter (a function that
frees what its `carry` held when the back-edge replaces it with something
unrelated), which no analysis provides today.

**Status:** narrowed to that shape 2026-10-23. Face i (tail self-call) was
fixed on `main` independently, by the inline tail arm's
`let_binding_push_scope_frees`. Face ii (an explicit `return`) was fixed
2026-10-21, ported from the abandoned branch
`claude/non-macos-windows-reports-6pz2pr` (2026-09-18), which found both.
Residue 1 -- a function whose signature is not all numbers -- was fixed
2026-10-23 for the `return` face; see "Residue 1" below. What is left is the
aliasing shape itself: a back-edge or `return` that hands on a pointer INTO the
spine, where only the cells that pointer does not reach could be freed.

## The two faces

`drop_localowned_<T>(&xs)` is a TRAILING free, emitted after a `let` body. Two
exits never reach it:

- **Face i, a tail self-call.** `emit_tail` emits a tail-position `let` inline
  with no trailing code. Fixed: its releases ride the early-exit channel
  (`any_scope_drops`), which the back-edge fires, and `tco_let_refusal` keeps a
  binding that is used as more than a plain number off that path.
- **Face ii, an explicit `return`** -- 2 boxes per call, every call:

  ```turmeric
  (defdata Rec [] (RCons [hd : int tl : Rec]) (RNil))
  (defn once [i : int] : int
    (let [xs (RCons i (RCons 2 (RNil)))]
      (return (match xs (RCons h t) h (RNil) 0))))
  ```

  Two causes. The elaborator's confinement walk (`box_uses_confined`, strict
  mode) had no `EX_RETURN` arm, so a body containing a `return` read as
  escaping and `xs` was never flagged `drops_local_owned`. And
  `emit_let_value` collected the spine drop only for bodies with no
  `return`. Fixed: the walk treats a `return`'s value as an unconfined result
  (so `xs`, or a binder aliasing it, is still refused there), and the drop is
  collected unconditionally, emitted on the fall-through path, and pushed onto
  the channel -- which the `return` fires after hoisting its value -- when
  `EmitCtx.current_fn_spine_drop_safe` holds: every parameter and the result a
  non-pointer scalar. That flag is reset wherever a nested C function body is
  emitted (handler fns, thunks, generators, CPS terms, fused tail-call groups).

Pinned by `tests/fixtures/byval-spine-drop-past-early-exit` (both faces, both
glue paths -- a recursive field and an `:any` field -- leak-clean).

## Residue 1, the non-scalar signature (fixed 2026-10-23 for `return`)

The `return` face was gated on the signature (`current_fn_spine_drop_safe`:
every parameter and the result a plain number), because the channel fires at
each `return` after hoisting its value and at each back-edge after assigning
the parameters. A function with one `Cfg` parameter leaked the spine at every
`return`, 2 boxes a call. The flag is now three-valued: when the signature
does not vouch, a plain function body asks the let itself
(`emit_spine_exits_unaliased`, `src/compiler/emit_fns.c`): every `return`'s
value and every self-call's arguments must reach nothing the let built
(`tco_leave_unaliased`: a plain number, a parameter, a global, a literal, or a
named function's call over those). A typed panic or `discontinue` answers no.
Pinned by `tests/fixtures/byval-spine-drop-return-nonscalar-param`
(`requires.leak-check`: a number out of the spine, and a fresh struct built
from one, in a function with a struct parameter).

The back-edge face did not need the same change: in every shape tried
(a number out of the spine, a fresh constructor over one, the parameter passed
on unchanged, the spine handed to a reader) the use-based check
(`tco_drop_use_ok`) already admits the drop.

## Open: the aliasing shape

```turmeric
#lang saffron
(defdata Lst [] (Cons [hd : any tl : any]) (Nil))
(defn drive [i : int n : int carry] : int
  (if (= i n)
    (cast (match carry (Cons h t) h (Nil) 0) int)
    (let [xs (Cons i (Cons 7 (Nil)))]
      (drive (+ i 1) n (match xs (Cons h t) t (Nil) xs)))))
```

leaks `xs`'s spine every turn (100 allocations over 50 turns). That refusal is
correct as far as it goes: `carry` receives `t`, a pointer into this turn's
spine, so freeing the spine at the back-edge would be a use-after-free on the
next turn. But a loop that passes the parameter something UNRELATED to the
spine is refused the same way, because neither gate can tell the two apart.

`tests/fixtures/byval-spine-drop-refused-nonscalar-param` pins the refusal and
carries `known-leak` naming this report; a wrongly admitted free would show
there as a use-after-free, which the marker does not excuse.

Fix direction: the refusal is right for the cells the handed-on pointer
reaches, and wrong for the rest -- here `xs`'s first cell, which `t` does not
point into. A drop that stops where the alias begins (free the head cell,
leave the tail to whoever holds `t`) would need the alias's position in the
spine, which the confinement walk knows only syntactically (`t` is field 1 of
the head).

(2026-11-29: done for a by-value field, where it is the box `t` was copied
out of -- see the top. With an `any` field the head cell is `xs`'s own
storage and owns nothing `t` does not reach; the leak is the old `carry`.)

## Resolution

Closed 2026-11-29 in two passes, after which no shape of the title leaks.

**First pass** (top of this file): a let local whose spine one `match`
consumes is discharged by the match's arms, as an owned parameter is
(`own_let_match_discharges`, `src/compiler/emit_core.c`), which frees the box
a by-value binder was copied out of; and three pre-existing use-after-frees
in the same machinery were fixed.

**Second pass, the spines the first pass still kept.** The scope-exit drop
refused a local matched inside a `while` and one captured by a lambda,
because the strict alias walk (`box_uses_confined`) answered "escapes" for
any form it did not model. It models three more now, in strict mode only:

- `while` -- its condition's and body's values are discarded, so both are
  walked confined;
- `set!` -- the value lives on in the target, so it is confined only when the
  target is a non-pointer scalar; assigning the local itself (or an alias)
  is refused;
- a lambda bound in the local's scope that captures it
  (`bc_capturing_closure_ok`; for a sibling binding of the same `let`,
  `localowned_capturing_closure_confined` from `localowned_scope_confined`):
  its env holds a copy of the header, the boxes shared, and its glue frees
  none of them, so it keeps nothing of the spine past the scope when its body
  keeps nothing of it (the lambda's own result confined only for a
  non-pointer result) and every later use of the lambda is a call. Inline C,
  a shift receiver and an effect payload are refused.

A captured local still owns its spine at its scope's exit, so the ownership
provenance keeps it in its owned set; `own_expr` is what refuses to let it
hand that ownership on (or make a match's binders owners). Pinned by
`tests/fixtures/byval-spine-drop-let-match-repeated` (leak-checked; 96 B in
4 allocations before). Checked against shapes that must still keep the
spine, with no use-after-free and the right answers: a lambda returned out
of the scope, one returning an alias into the spine, one captured by a second
lambda, a `set!` of an alias into a non-scalar local, and a loop storing into
a global vector.

**What was left was not this report's.** In the Saffron version of the
aliasing shape (`tests/fixtures/byval-spine-drop-refused-nonscalar-param`)
every box of `xs`'s spine is reachable from `t`, so the refusal is right and
there is nothing of the spine to free. Its 2 allocations a turn are the
previous turn's `carry` -- an `any` parameter the tail self-call overwrites
and nothing owns. That is the Saffron-without-its-collector residue (the
default build's collector reclaims it), so it is shape 4 of
[saffron-static-ownership-residue](../reported/saffron-static-ownership-residue.md),
and the fixture's `known-leak` names that report now.
