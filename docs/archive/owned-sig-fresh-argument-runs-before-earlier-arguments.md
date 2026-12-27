# owned-sig: a fresh argument the callee borrows runs before the arguments written before it

**Status: resolved 2026-12-23** (run 59 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md),
hole 30). The repro prints `11` with the flag. Where the order cannot be
kept the function is refused; those refusals are listed in the plan's "Known
holes and limits", not here.

**Severity:** high for the flag (a wrong answer, no diagnostic, no sanitizer
error; `--enable=owned-sig` only). Found 2026-12-23 by
`tools/spike/owned-fuzz.py --seed 13` (program 140). In the pass since its
first checkpoint (`a3cb18ec`, 2026-12-17).

## Repro

```turmeric
(def ^mut c 0)
(defn nx [] : int (do (set! c (+ c 1)) c))
(defn mkc [] : (Vec int) (do (set! c (* c 10)) (vec-of c)))
(defn f [k : int v : (Vec int)] : int (+ k (vec-get v 0)))
(defn main [] : int
  (println (f (nx) (mkc)))
  0)
```

Prints `11`. With `--enable=owned-sig` it prints `1`: `(mkc)` runs before
`(nx)`. Probes `n503` to `n505` (`tools/spike/probes/`) hold this and two
more: an argument that prints, and a field of a fresh struct,
`(h (g 1) (.items (b 2)))`.

What it needs: a call with an argument whose value is fresh and which the
callee only borrows, written after an argument that has an effect (a call
that prints, assigns, or reads what the later one changes).

What does not show it: two fresh borrowed arguments (both are bound, in
order: `n506`), and an operator over a nested call,
`(+ (g 3) (vec-len (.items (b 4))))` (the inner call is the one rewritten).

## Root cause

`temp_open` / `temp_close` in `src/compiler/elab_ownsig.c`. A fresh value the
callee only reads has to be freed after the call, so the pass binds it to a
hidden local around the call: `(f A B)` becomes
`(let [t B] (let [r (f A t)] (drop t) r))`. `B` now runs before `A`. Every
caller of `temp_close` wraps its whole reader this way (calls, operators,
field reads, `match` scrutinees), so any operand written before the bound one
moves after it.

## Fix

The first direction below, in `src/compiler/elab_ownsig.c` ("The order of
evaluation"): when a temporary is bound, every operand that runs before it
and is not order-free is bound first, in order, to a plain hidden local that
nothing frees. The same at a `let` binding that adopts a temporary found
inside its value. A temporary for a value that is discarded or moved out,
found at the end of a block or branch, is bound inside it. A local handed
over to the callee is read last, so one a later argument assigns is refused.

Checked by probes `n503` to `n528`, by 412 probes that now compare their
output with the flag-off build's, by the generator's seeds 13 to 17, and by
the whole suite with the flag forced on.

## Fix directions (as filed)

- When a temporary is bound, also bind every operand that runs before it and
  is not order-free (a literal, an immutable local, a lambda) to a plain
  local, in order, outside the temporary's `let`. With several temporaries in
  one call the plain locals go between their `let`s, by argument position.
  A bound operand that is a moved owner or a function value must be marked so
  the emitter frees nothing for it.
- Or bind the temporary in place: keep `(f A B)` and declare `t` before the
  call with no value, assigning it where `B` stood. That needs an
  assign-once local the emitter does not have today.
