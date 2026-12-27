# owned-sig: a handler that never resumes leaks what the continuation held, with no warning

> **Status: open (partly addressed).** Run 43 of the spike built the
> warning this report asked for, TUR-W0730 (see "As built" at the end). The
> leak itself is NOT fixed: the bytes still leak when the handler does not
> resume. That work is the open plan
> [owned-sig-free-on-abort-plan](../upcoming/owned-sig-free-on-abort-plan.md),
> which also lists what the warning does not see yet. This report stays here
> until the leak is gone.

**Severity:** low (silent leak, `--enable=owned-sig`; the base compiler leaks
the same bytes). Filed 2026-12-21. The fix asked for here is a warning; the
leak itself is
[owned-sig-free-on-abort-plan](../upcoming/owned-sig-free-on-abort-plan.md).
Part of the
[owned-signatures spike](../upcoming/owned-signatures-spike-plan.md) ("Known
holes and limits", Effects).

## Repro

`tools/spike/probes/n92.tur`:

```turmeric
(defeffect Ask [n : int] : int)
(defn work [k : int] : int
  (let [v (vec-of k 2 3)
        a (perform (Ask (vec-len v)))]
    (vec-push! v a)
    (vec-len v)))
(defn never [k : int] : int
  (handle (work k)
    (Ask [n] r) (+ n 100)))
(defn main [] : int
  (println (+ (never 1) (never 2)))
  0)
```

```sh
./build/tur --enable=owned-sig build tools/spike/probes/n92.tur -o /tmp/n92
/tmp/n92     # prints 206; LeakSanitizer: 112 byte(s) leaked in 4 allocations
```

No `TUR-W07xx` warning. The leak is the two vectors `v` (2 x 24 B headers in
`work__cps`, 2 x 32 B data in `vec_push_ex`). The continuation's frames
themselves are reclaimed. With the flag off it leaks the same 112 B. `n94`
(an outer handler that aborts past an inner one that resumes) is the same.

Every other leak of an accepted program warns since run 34 (TUR-W0721,
W0725 to W0729). This one does not, so a user cannot tell it from a free
that works, and `tools/spike/owned-fuzz.py` has to leave non-resuming
handlers out of its vocabulary (a silent leak is a FAIL there).

## Root cause

`src/compiler/elab_ownsig.c`: an owner live across a `perform` (`EX_PERFORM`,
around line 4517) or across a call to a function that may perform
(`c_perf`, around line 2973) goes through `pin_live`. When
`g_resume_once` holds (no `^multishot` case anywhere, `cps_item_has_multishot`),
`pin_live` returns at once and the owner keeps its ordinary free, written
after the perform. That free is on the path the continuation runs, so a
handler that never resumes it skips it. The comment at `g_resume_once`
(around line 2547) says so: "A continuation that is never resumed leaks
what it held, as before." Nothing warns.

## Fix direction: warn

Mirror TUR-W0727 (which warns at `pin_live` for the `^multishot` case):

1. **Find the handlers that may not resume.** Walk every `EX_HANDLE` in the
   program once, as `cps_item_has_multishot` does. A clause may abort unless
   its body, through `do` / `let` / `if` (both arms), ends in a `resume` of
   its own continuation binder. A clause whose body ends in something that
   cannot return (`panic`, `exit`) does not count: the process ends and the
   leak does not matter. That exempts `with-fail-panic` and
   `with-abort-panic` in `stdlib/effects.tur`. Record the effects
   (`Ask`, `Fail`, ...) with such a clause, or a flag "any" when the clause
   is not of a known effect.
2. **Warn where an owner is live across a perform of one.** At the two
   `pin_live` sites, when the performed effect is one of those (or for a
   callee that performs, since its summary has `performs` but not which
   effects: any of them), warn once per name: "'v' is live across this
   `perform`, and a handler in this program may not resume the
   continuation, so it leaks then". New code TUR-W0730
   (`TUR_W0730_LIVE_ACROSS_ABORT`), with a `tur explain` entry.
3. **Probes:** `n92` and `n94` gain `;; warns: TUR-W0730`; add one whose
   only handler is a `panic` clause (no warning), and one whose clause
   resumes in one `if` arm only (warns).
4. **Fuzzer:** add an aborting clause to `owned-fuzz.py`'s handlers (the
   model ends the case with the handler's value), so the leak is
   LEAK-WARNED and checked rather than left out.

Rough reach (at filing): a pattern match over `tests/fixtures` finds 76 of the 513
files that use `handle` with a clause whose body never names its
continuation. That counts every such clause, including ones in programs
with nothing live across the perform, so the warning would fire in far
fewer.

The warning is wanted even once the leak is fixed by
[owned-sig-free-on-abort-plan](../upcoming/owned-sig-free-on-abort-plan.md):
that plan frees on abort only where the effect backend lowers the function,
and the warning stays for the rest.

## As built (2026-12-21)

- `src/compiler/elab_ownsig.c`: `abort_scan` walks every item once (handle
  forms and handler values, through function and lambda bodies and module
  bodies) and records the effects with a clause that may not resume
  (`clause_resumes`: a resume of its own binder or a `panic` / `exit` on
  every path, through `do`, `let`, `if`, `match` and call arguments; a
  `^linear` or `^multishot` clause is skipped). A handler value's clause
  counts for every effect (`g_abort_any`).
- `abort_fns`: a least fixpoint over the functions, marking each that may
  perform one of those effects itself or through a callee it names; a call
  through a function value, a shift, call/cc or yield counts as may. The
  base compiler's `inferred_effect_row` was tried first and is not yet
  computed when this pass runs.
- `pin_live` (a perform, or a call to a function that performs) warns
  TUR-W0730 for each owner live there when a handler of that effect, or of
  one the callee may perform, may not resume -- once per name, in user code
  only. Under `^multishot` TUR-W0727 is given instead, as before.
- `diag.c` / `diag.h`: the code, its name, and a `tur explain TUR-W0730`
  entry.
- Probes: `n92` and `n94` now expect the warning; `n364` (the only
  non-resuming clause panics: none), `n365` (resumes in one `if` arm:
  warned), `n366` (through a call: both owners warned), `n367` (the
  aborting clause is of another effect: none), `n368` (a resume inside a
  `let`, and one in every `match` arm: none).
- `tools/spike/owned-fuzz.py`: three cases in ten run under a clause that
  does not resume (the model ends the case at the perform). A
  SILENT-LEAK(base) verdict in a program with such a clause is checked
  against the same program with every clause resuming, so an unwarned
  abort leak cannot hide behind the flag-off build's own.
- Measured: the spike's score unchanged (190/16/99/0/0, every verdict and
  every other warning count the same; no fixture gets TUR-W0730); probes
  400 of 400; the fuzzer, seed 11, 300 programs: no failure, 101 accepted
  programs with an aborting handler. With `warn_abort` disabled the fuzzer
  catches it (seed 6, program 69: "an aborting clause leaks 56 B
  unwarned"), but only 1 of 80 programs, since a program with any other
  leak warning counts as warned.

Writing the probes found a base-compiler bug, filed as
[handler-value-clause-without-resume-unhandled-effect](handler-value-clause-without-resume-unhandled-effect.md).

## A shape TUR-W0730 did not see (found 2026-12-23, warned since run 60)

Found by `tools/spike/owned-fuzz.py --seed 17` (program 253), reduced to
`tools/spike/probes/n507.tur`:

```turmeric
(defeffect Ask [n : int] : int)
(defn pick [A] [c : int a : A b : A] : A (if (> c 0) a b))
(defn c2 [] : int
  (let [o : (Option (Vec int))
          (pick 9 (Some (vec-of 1 2)) (:: (None) (Option (Vec int))))]
    (do (println (perform (Ask 7)))
        0)))
(defn main [] : int
  (println (handle (c2) (Ask [n] r) (+ n 36)))
  0)
```

Leaks 56 bytes with the flag and without. It gave no warning; since run 60
it gets TUR-W0730, "the value made at line 4 leaks if the continuation is
not resumed".

The cause was not the generic call as such (this section said so at first).
The pass binds the call's two fresh arguments to hidden locals of its own
and frees them where `o`'s scope ends, which is after the `perform`. The
warning skipped every local whose name starts with an underscore, and those
have one. It now names such a local by the line its value is made on, once
per line; TUR-W0727 (a handler that may resume twice) does the same. A
fresh argument that is live across a `perform` in a later argument of the
same call, `(two (vec-of 1 2) (perform (Ask 1)))`, was the same case (probe
`n532`).
