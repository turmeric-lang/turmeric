# A call that makes a closure, passed as an argument, runs before the arguments written before it

**Status: open.** Not started.

**Severity:** medium (a wrong answer with no diagnostic; needs an earlier
argument of the same call with an effect). Base compiler, no flag. Found
2026-12-23 by the ownership generator (`tools/spike/owned-fuzz.py`, seed 16
program 106 of the run-58 generator; finding 13 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).

## Repro

```turmeric
(defn a [n : int] : int (do (println n) n))
(defn mkf [k : int] : (fn [int] int)
  (do (println k)
      (fn [x : int] : int (+ x k))))
(defn use [p : int f : (fn [int] int) q : int] : int (+ p (+ (f 1) q)))
(defn main [] : int
  (println (use (a 1) (mkf 2) (a 3)))
  0)
```

Prints `2 1 3 7`. Arguments run left to right, so the answer is `1 2 3 7`.
`--enable=owned-sig` prints the same wrong order: the reordering happens
before that pass runs.

## Root cause

`src/compiler/elab_call.c`, the loop at line 4046: an argument that is a
fresh closure (a capturing lambda, or a call to a function that returns one)
passed to a parameter that does not keep it is bound to a `__borrowc`
temporary around the call (`hoist_fresh_closure`, line 3681), so that its
captured data can be freed after the call. The binding runs before the whole
call, and so before the arguments written before it. The emitted C:

```c
void * __ps_210 = (mkf(INT64_C(2)));      /* argument 2 */
int64_t _un_unborrowc_un17_18 = ...;
int64_t __ps_211 = (a(INT64_C(1)));       /* argument 1 */
int64_t __ps_213 = (a(INT64_C(3)));       /* argument 3 */
... use(__ps_211, ..., __ps_213)
```

The same loop's other hoist, the `__borrowd` temporary for a borrowed Drop
value, already checks this: it hoists only when every argument before it is
effect-free (`prefix_effect_free`, `arg_is_effect_free`, line 3744), or
binds the plain scalars before it to `__borrowa` temporaries in order. The
closure hoist has no such check.

## Fix directions

- Give the closure hoist the check the `__borrowd` hoist has: bind earlier
  scalar arguments to `__borrowa` temporaries in order, and where an earlier
  argument is not a scalar and not effect-free, do not hoist (the closure's
  captured data then leaks, as it did before the hoist existed -- a leak
  rather than a wrong answer).
- The call sites at lines 3695 and 4675 (a closure passed to a combinator
  that returns a closure) hoist the same way and need the same check.
- A fixture: the repro above, and one with a capturing lambda written in
  place after an argument that assigns what it captures.
