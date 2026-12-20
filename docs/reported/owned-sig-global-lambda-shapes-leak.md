# owned-sig: globals holding lambdas that a `set!` still does not free

**Severity:** low (leak with a warning, `--enable=owned-sig` only; the base
compiler frees no global's replaced value at all). Filed 2026-12-20, run 37
of [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md).

Run 37 made a `set!` of a global free the lambdas the old value held: a sum
of a lambda, an `(Option (fn ...))` or `(Result (fn ...) E)`, a struct that
holds one, by value. Run 38 did the same for a `set!` of one field of a global
struct (probes `n322` to `n331`). Both do so only when no lambda can be
running from the global when it is replaced (the rule is in the plan). These shapes still
keep the old value and say so with `TUR-W0725`. Each is measured in a score
fixture; run them with `--enable=owned-sig` and LeakSanitizer.

## 1. A lambda that reassigns the global it is called through

`owned-global-closure-sums` (`act`; the 1304 B the fixture still leaks at
run 38), probes `n310`, `n316`, `n317`, `n318`.

```turmeric
(set! act (Run (fn [x : int] : int
                 (do (set! act (Run (fn [y : int] : int (* y k))))
                     (+ x k)))))
```

Freeing the old value at that `set!` would free the lambda that is running.
Any lambda that can reach a `set!` of the global (directly, through a
function it calls by name, or through any call by function value) keeps
the global's old values for the whole program (`gset_collect` in
`src/compiler/elab_ownsig.c`). `owned-containers` counts calls in progress
through the place and frees the value when the last one returns. The
owned-sig equivalent would be a count kept beside the global, raised around
a call through a value read out of it, and a `set!` that defers the free
while the count is non-zero.

**Measured 2026-12-20 (after run 40)** with `tools/spike/owned-why.sh`,
which compiles each owned fixture and spike probe with `TUR_OSIG_WHY=1` and
prints, per kept global, whether a lambda may assign it (`gset`) and the
branch that kept it. Only a global with `gset=1` is kept for this reason,
so only those can gain from a count:

| where | global | what else it needs |
| --- | --- | --- |
| `owned-global-closure-sums` | `act` (sum of a lambda) | nothing: the only global kept there |
| `owned-global-closure-dropped` | `handler` (bare function) | shape 3 below |
| `owned-global-thread-local-dropped` | `handler` (bare function) | shape 3 below |
| `owned-global-closure-struct-sums` | `once` | shape 2; the fixture also leaks `slot`, `kit`, `held` |
| probes `n310`, `n316`, `n317`, `n318`, `n334` | `cb`, `cur` | nothing |
| probes `n327`, `n328` | `panel` (field store) | nothing |

`n316`, `n317` and `n328` are also `gsetall=1`: a call through a function
value made every lambda a suspect. A count makes that over-approximation
harmless too. None of these programs uses `^tailcall`, so wrapping their
calls costs no tail call. Every other W0725 global in the corpus is kept for
a reason a count does not touch: a box two values share (`(Option Pos)`:
`pick`, `trail`, `o`, `t`, `g`), no free built (shape 2, containers), or
handed to unread code.

## 2. A struct holding a lambda, stored inside another type

`owned-global-closure-struct-sums` (`kit : Kit`, `slot`/`once : Slot`, and
the field store `(set! (.kit held) ...)`), `hub` in
`owned-global-thread-local-sums`; probes `n336`, `n337`, `n338`. Smallest
repro, no sum at all:

```turmeric
(defstruct Box1 [f : (fn [int] int) m : int])
(defstruct Hub [b : Box1 k : int])
(def ^mut hub : Hub (Hub (Box1 (fn [x : int] : int x) 0) 0))
(defn main [] : int
  (set! hub (Hub (Box1 (fn [x : int] : int (+ x 1)) 2) 3))
  (println ((. (. hub b) f) 1))
  0)
```

Cause (found at run 39): a struct with a lambda field gets drop glue (its
lambda field is a boxed handle, `elab_structs.c` "closure-drop-glue S2"),
and a struct or defdata field of a type with drop glue is stored as an
erased word with `drop_inner_def` set and no `full_type`
(`elab_structs.c` around line 1420 and 1683). `holds_closure` reads only
`full_type`, so `tracked` answers no and the global goes down the
untracked branch of `EX_SET` (`holds_closure_erased` names it only for the
warning). The structural free (`osig_sclass`) also refuses any
`drop_inner_def` field.

Run 39 made the free accept a struct whose only drop glue is its lambda
fields when it is not behind such a field, which freed
`cur : (Option Handler)` (an Option's payload keeps its `full_type`; probe
`n332`). What a fix of the rest needs: `tracked` to see through a
`drop_inner_def` field for a global (a local of the type is the base
compiler's, which frees it through the glue), and the free to release the
erased field -- either by calling the type's own drop glue on it or by
rebuilding the field's type from `drop_inner_def` and freeing it as
`osig_sfree` frees an inline struct, plus the box. Such a `^thread-local`
global (`hub`, `slot` in `owned-global-thread-local-cstruct-sums`) also
leaks its last value at thread exit (`TUR-W0728`): run 40's thread-exit
free is the same free, so it skips what that free skips.

## 3. A global whose type is a bare function is always kept

`owned-closure-field-handed-out-taken` (`keepf`, 80 B),
`owned-place-drop-captured-mut-cell-released` (`g`, 80 B),
`owned-lambda-capture-env-owned` (`handler`, 80 B); with shape 1 as well,
`handler` in `owned-global-closure-dropped` (264 B) and
`owned-global-thread-local-dropped` (792 B).

```turmeric
(def ^mut keepf : (fn [int] int) (fn [x : int] : int x))
(defn main [] : int
  (set! keepf (fn [x : int] : int (+ x 1)))
  (println (keepf 1))
  0)
```

Cause: the whole-global branch of `EX_SET` in `src/compiler/elab_ownsig.c`
warns `KEPT_SHARED` for any global with `fn_bind(t)` and builds no free
(`else if (fn_bind(t)) warn_kept(...)`, from commit `2840a2c6`). Run 37's
rule for a sum or struct of lambdas (`fn_global_free_ok`: no lambda assigns
it, nothing performs, no other thread holds it) was never applied to the
bare type, and `mk_drop_x` leaves a bare lambda to the base compiler. The
three fixtures above are `gset=0`, so the run-37 rule would admit them
without a count. A fix: under `fn_global_free_ok`, free the old value with
`osig_build_closure_drop`, as run 40's thread-exit free already does for a
bare-function `^thread-local` (it handles a function used as a value, whose
constant box is not freed).
