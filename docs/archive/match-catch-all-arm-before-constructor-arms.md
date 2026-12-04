# match-catch-all-arm-before-constructor-arms

**Resolved 2026-12-04.** Severity: medium. The engines gave different answers,
silently.

## Summary

Arms of a `match` are tried in order, and an arm whose pattern is `_` or a
bare symbol matches every value (a bare symbol binds the whole scrutinee to
that name). Any arm after one never runs. The compiled backend did not do
that: it emitted the match as a C `switch` on the tag and made the catch-all
the `default:` wherever it stood, so a constructor arm written after it still
ran. The interpreter tried the arms in order and answered with the catch-all.

The usual way to hit it is a nullary constructor written without its parens.
`None` in a pattern is a variable named `None`, not the constructor.

## Repro

```turmeric
(defdata Shape (Circle int) (Square int) (Dot))
(defn main [] : int
  (println (match (Circle 3) _ -1 (Circle r) r (Square s) s (Dot) 0))
  (println (match (:: (Some 5) (Option int)) None -1 (Some p) p))
  0)
```

| Engine | Before | After |
| --- | --- | --- |
| `tur run`, `tur jit` | `3`, `5` | `-1`, `-1` |
| `tur --interpret` | `-1`, `-1` | `-1`, `-1` |

## A leak from the same spelling

A bare `None` as the **last** arm means what it looks like, since nothing
follows it. But it still bound the whole scrutinee, and the base compiler's
free of a fresh `(Option Pos)` scrutinee's payload box
(`match_scrut_owns_vsp_box`, `src/compiler/emit_expr.c`) refuses any
whole-value binder. So `(match (find-pos 3) (Some p) .. None 0)` leaked the box
that `(match (find-pos 3) (Some p) .. (None) 0)` frees. The same held for a
`let`-bound scrutinee.

## Fix

`match_drop_arms_after_catch_all` (`src/compiler/elab_structs.c`) runs once
the ADT match's arms are elaborated:

- Every arm after the first unguarded catch-all is dropped, with one
  **TUR-W0046** pointing at the first dead arm. When the catch-all is a bare
  symbol naming one of the scrutinee's constructors, a help line says to write
  `(None)`. Every engine then runs the arm the order picks.
- A last catch-all whose binder the body never reads becomes a wildcard. The
  check is conservative: inline C or a nested function counts as a read. With
  no binder left, the payload box is freed as it is for `(None)`.

Fixture: `tests/fixtures/match-arm-after-catch-all`, leak-checked and
identical on `run`, `jit` and `--interpret`.

## Not changed

- A bare symbol in a pattern still binds a variable, even when it names a
  constructor. Making `None` mean the constructor would change the meaning
  of a pattern, which is a language decision, not a bug fix. The warning and
  its help cover the mistake.
- A whole-value binder the arm does read still keeps the payload box alive,
  so the box leaks there, as before.
