# borrowed-recursive-local-never-dropped

Severity: medium (a leak of the whole tree, every time a by-value recursive
local is lent through `&`). Resolved 2026-12-06.

## Repro

```turmeric
(defdata Ex (Num int) (Add Ex Ex))

(defn cnt [e : &Ex] : int
  (match @e
    (Num n) 1
    (Add a b) (+ 1 (+ (cnt &a) (cnt &b)))))

(defn main [] : int
  (let [p (Add (Num 1) (Add (Num 2) (Num 3)))]
    (println (cnt &p))   ; 5 -- and the 4 boxes of `p` were never freed
    0))
```

A by-value `(cnt p)` to a by-value parameter already freed the tree at the
scope's end; the same program written with a borrow leaked all of it.

## Causes and fixes

1. **No mask was ever inferred for a body that reads a borrow.**
   `expr_subtree_has_inline_c` (`src/compiler/emit_core.c`) had no arm for
   `EX_DEREF`, `EX_BORROW_IMMUT`, `EX_BORROW_MUT` or `EX_SET_DEREF`, so it
   answered "may hide inline C" for every such body and
   `elab_infer_nonretain_masks` skipped it whole. The sixth missing arm in
   that predicate.
2. **A `&T` parameter had no non-retaining fact.** The callee's lend mask
   (`nonretain_ptr_param_mask`) covers by-value parameters only, and its many
   readers treat a bit as a by-value lend. A separate mask,
   `nonretain_ref_param_mask` (`src/compiler/expr.h`), is inferred in the same
   greatest fixed point (`nonretain_ref_candidates`, `elab_fns.c`): a `&T` or
   `&mut T` parameter of a by-value recursive ADT, under a scalar result,
   whose body keeps nothing it reaches through the borrow (the strict
   localowned walk rooted at the parameter).
3. **The confinement walk did not model borrows.** `box_uses_confined`
   (strict mode) now reads `@r` rooted at the local as a bare use of it (a
   shallow copy sharing the spine), `(& x)` as a pointer into it, and a write
   through a borrow rooted at it (`(set! @r v)`, `(set! (.f @r) v)`) as an
   escape. A call argument `(f &x)`, or a borrow-typed alias handed on, asks
   the callee's `nonretain_ref_param_mask`. A `let`-bound borrow of the local
   (`r (& p)`) is tracked as an alias, in a nested `let` and as a sibling
   binding (`localowned_scope_confined`, `src/compiler/elab_forms.c`).
4. **A `cstr` match binder was read as a pointer into the spine.** The spine
   drop (`emit_adt_glue_field_drops`) never frees a `cstr` field, so a string
   read out of a node and kept -- in a map, in a global -- does not dangle
   when the tree is freed; it no longer counts as an alias. An evaluator that
   handed a `Let` node's name to `map-assoc` kept its whole program tree
   alive.

A walker that keeps what it reads -- `(set! g @e)`, or a `let` copy of `@r`
-- still leaves the local unfreed (the global shares its spine), as does a
callee defined after its caller (the mask is not final when the caller is
elaborated).

## Fixtures

`borrowed-recursive-local-dropped` (leak-checked, flag off and on) and
`borrowed-recursive-local-kept-through-deref` (leak-checked: kept through a
global, through a `let`-bound borrow, and through a `let` copy of `@r`).
