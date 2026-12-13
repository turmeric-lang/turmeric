# owned-unwrap-or-rewrite-applies-to-any-option

**RESOLVED 2026-12-13** by `d67edfe3` ("Rewrite unwrap-or to a match only
over an optional container"), merged with #1526. See "Resolution" at the end.

Severity: medium, flag only (`--enable=owned-containers`). The flag now
refuses a correct program with a false TUR-E0001, on the compiler and on
`--interpret` alike, and it leaks where `main` was clean. No use-after-free.
This is a regression from PR #1526 (commits `f2f4bc04` and `39d7c819`,
2026-12-12), found 2026-12-13 by running the leak-check gate with the flag
forced on.

## Repro

```turmeric
;; 1. false refusal: TUR-E0001 "match: arm types are incompatible --
;;    expected tyvar (from earlier arm), got ptr-void", compiled and --interpret
(defn plus1 [x : int] : int (+ x 1))
(defn via-unwrap-or [d : (fn [int] int)] : int
  ((unwrap-or (none) d) 5))
(defn main [] : int
  (println (via-unwrap-or plus1))   ; 6
  0)
```

```turmeric
;; 2. new leak: 24 B in 1 allocation per call
(defn via-ap [k : int] : int
  (let [ff (some (fn [x : int] : int (+ x k)))
        fa (some 41)]
    (unwrap-or (ap ff fa) 0)))
(defn main [] : int
  (println (via-ap 1))              ; 42
  0)
```

| Build | Flag off | Flag on |
| --- | --- | --- |
| `origin/main` (`08e289f9`) | 1: `6`, 2: `42`, clean | 1: `6`, 2: `42`, clean |
| #1526 head (`54e874fa`) | 1: `6`, 2: `42`, clean | 1: TUR-E0001, 2: 24 B leaked |

These fixtures fail the leak-check gate with the flag forced on, and pass it
on `main`:

| Fixture | Flag on, #1526 |
| --- | --- |
| `fn-param-tyvar-slot-invoked-stack-box` | TUR-E0001 at `(unwrap-or (none) d)` |
| `sum-closure-payload-dropped` | 24 B in 1 allocation |
| `sum-closure-payload-unwrap-dropped` | 2424 B in 101 allocations |
| `zipper-basic` | 16 B in 1 allocation |

## Root cause

`elab_owned_unwrap_or_rewrite` (`src/compiler/elab_owned.c:20510`) turns
`(unwrap-or o D)` into `(let [.. __ov_uwd_N D] (match o (Some v) v (None)
__ov_uwd_N))`. It is called from `elab_call.c:6404` (any call) and
`elab_forms.c:4959` (a `let` body's tail). Its comment says it handles an
optional **container**, but the only checks are syntactic: the head is the
global `unwrap-or`, and `Some`/`None` are not shadowed. Nothing looks at the
Option's payload type. So with the flag on, every `unwrap-or` in the program
becomes a `match`:

- An Option of a function value hands a `ptr-void` default to a `match` whose
  `Some` arm is still an open type variable. The call's own signature unified
  them; the arm join does not (repro 1).
- The `match` loses the frees the stdlib call path did for a non-container
  payload: the sum's payload box, and a closure an `ap` result carries
  (repro 2 and the three leaking fixtures).

## Fix directions

- Gate the rewrite on the type. Rewrite only when `o`'s type is
  `(Option C)` with `C` a container, or a sum or struct the owned pass treats
  as owning one. When `o` is a symbol, its binding's type is available
  before elaboration. Otherwise, elaborate `o` once and decide from its
  resolved type (bind it to a hidden local first so it is not elaborated
  twice). The pure-default path (`ov_uw_pure_fresh_default`) already
  requires a container default, so it is safe; the general path (any
  default, added in `39d7c819`) is the one that fires everywhere.
- Add the two repros above as flag-on fixtures (a `flags` file with
  `--enable=owned-containers`, `requires.leak-check`), so the forced-on gate
  is not the only thing that sees this.

## Resolution (2026-12-13)

Fixed before #1526 merged, by the first fix direction:
`elab_owned_unwrap_or_rewrite` now rewrites only when `o` says it is an
optional container by what it names. That is a local or parameter of that
type, or a call of a global function declared to return one; at the let-tail
pre-rewrite, a name the let's own vector binds is resolved through its
initialiser. A default that builds a container in place still implies one.
Fixture: `owned-unwrap-or-non-container` (flag on, leak-checked).

Re-checked on `main` after the merge (`be8658b1`), with the flag forced on in
the leak-check gate: `fn-param-tyvar-slot-invoked-stack-box`,
`sum-closure-payload-dropped`, `sum-closure-payload-unwrap-dropped` and
`zipper-basic` pass, and both repros above print `6` and `42`, leak-clean.

Found while writing that fix, and filed separately:
[owned-match-handoff-let-bound-leaks](../reported/owned-match-handoff-let-bound-leaks.md).
