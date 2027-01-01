# `owned-sig` keeps a reassigned global's old value that `owned-containers` freed

> **Status:** Open, filed 2027-01-01. Tracking list. A leak with a warning,
> never a memory error. Not to be built now: the project owner decided on
> 2026-12-23 that a reassigned global whose old value may still be in use
> leaks with a warning, and that tracking and freeing it is the ideal for
> later (item 17 of
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).

**Severity: low (a leak, said by `TUR-W0725`; `--enable=owned-sig` only).**

## What

`--enable=owned-containers` was removed on 2027-01-01 and its fixtures were
ported to `--enable=owned-sig`. Ten of them are programs that assign a
global container (or a global struct or sum that holds containers or
lambdas) more than once. `owned-containers` freed the value the global
held at each `set!`. `owned-sig` frees it only when it can show that
nothing else reads the old value; in these ten it cannot, keeps the value,
and says so with `TUR-W0725` (and `TUR-W0728` for a `^thread-local` global,
whose last value a thread leaves behind).

| Fixture | Leaked with `owned-sig` |
| --- | --- |
| `owned-global-closure-dropped` | 264 B in 11 allocations |
| `owned-global-closure-struct-sums` | 584 B in 25 allocations |
| `owned-global-closure-sums` | 1,304 B in 54 allocations |
| `owned-global-option-field-store` | 144 B in 9 allocations |
| `owned-global-struct-sums-only` | 32 B in 2 allocations |
| `owned-global-sum-place` | 144 B in 9 allocations |
| `owned-global-thread-local-cstruct-sums` | 384 B in 16 allocations |
| `owned-global-thread-local-dropped` | 792 B in 33 allocations |
| `owned-global-thread-local-struct-leaves` | 1,192 B in 56 allocations |
| `owned-global-thread-local-sums` | 960 B in 40 allocations |

Each of the ten prints what it should, and each carries a `known-leak`
marker that names this report, so `tests/run-leak-check.sh` still runs it
under AddressSanitizer and fails on anything that is not a leak.

## Repro

The smallest of the ten, 32 B:

```sh
tur --enable=owned-sig build tests/fixtures/owned-global-struct-sums-only/input.tur -o repro
```

```text
input.tur:19:3: warning [TUR-W0725]: 'g' is not freed when it is reassigned: a copy of the value it held, or a call through it, may still be in use, and nothing counts those, so the old value leaks
```

The line is `(set! g (S (. g sel) 2))`: the new value is built from a part
of the old one.

## Why

The warnings of the ten give two reasons:

- "a copy of the value it held, or a call through it, may still be in
  use, and nothing counts those" (in all ten). The global is a struct or a
  sum whose payload is shared by plain copies, or holds lambdas that are
  called through it, or a function reads it by name and may hold a view
  while a call assigns it. Freeing at the `set!` would leave those
  pointing at freed memory, and nothing counts them.
- "no free is built yet for a value of its type" (in two of the ten).

`owned-containers` freed these by recognising each shape of `set!` one at
a time. `owned-sig` has no rule per shape, and keeps the value when it
cannot show that nothing else reaches it.

## Fix direction

Item 17 of the plan: track the views of a global that are live across a
call that may assign it, and free at the `set!` when there are none.
Written up there; not started.

## To run it again

```sh
bash tests/run-leak-check.sh 2>&1 | grep -A1 'KNOWN owned-global'
```
