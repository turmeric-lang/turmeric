# A by-value ADT local's spine is not released when the exit could carry a pointer into it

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
  `tests/fixtures/byval-spine-drop-let-match-kept` pins both; it carries
  `known-leak` because the spine is still KEPT there -- the scope-exit drop
  refuses a captured local and a body with a loop.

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
