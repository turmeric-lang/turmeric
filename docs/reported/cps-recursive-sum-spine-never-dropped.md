# A recursive by-value sum's spine is never dropped on the CPS path

**Severity: low (leak, 24 B per node).** Never a use-after-free: nothing on
the CPS path frees a node, so every copy stays valid. Flag-independent,
compiled path. Filed 2026-12-05 while fixing
[cps-recursive-sum-walk-in-performing-fn-refused](../archive/cps-recursive-sum-walk-in-performing-fn-refused.md).

## Repro

```turmeric
(defeffect Tick [] : int)
(defdata St (SNil) (SCons :int :St))
(defn total [xs : St] : int
  (match xs (SCons v rest) (+ v (total rest)) _ 0))
(defn tick2 [] : int (+ 1 (perform (Tick))))
(defn main [] : int
  (let [s (SCons 5 (SCons 6 (SNil)))]
    (println (+ (total s) (handle (tick2) (Tick [] k) (resume k 10)))))
  0)
```

Prints 22 and leaks both nodes (48 B): `main` holds a `handle`, so the CPS
backend compiles it, and its `let` local `s` is never dropped. Without the
`handle` the direct path frees `s` at scope exit. This predates the fix above.

Since 2026-12-05 a performing function may also take, return or capture such a
sum (fixture `cps-recursive-sum-walk-in-performing-fn`), and the same holds
there: a fresh argument to a performing callee, `(handle (sum-ticks (SCons 1
..)) ..)`, a sum a performing function builds and returns through a `handle`,
and a local of a performing function all leak their nodes. That fixture is not
leak-checked for this reason.

## Root cause

`byval_fnfield_only_product` (`src/compiler/emit_cps_ir.c`) admits a
recursive sum's own spine (`drop_inner_def == def`) as a borrowed bundle of
words, as it admits closure fields: every parameter, continuation-env copy and
slot box borrows the head. The owner is meant to be the `let` that binds it
or the caller that passes it fresh, as on the direct path. The CPS path has no
such owner for a spine: the reap that drops a fresh closure sum
(`emit_sum_let_closure_reap`) covers closure fields only, and no CPS call site
drops a fresh argument after the callee returns.

## Fix directions

- Reap a recursive-sum `let` local in a CPS function at its scope's last use,
  as the closure-sum reap does, when the local is not handed out, captured or
  live across a `^multishot` perform (E0500 already refuses a move-only value
  there).
- Drop a fresh recursive-sum argument after a CPS call returns, in the
  continuation the call lands in, when the callee does not hand its parameter
  back (the direct path's `const T *` contract: the caller frees).
