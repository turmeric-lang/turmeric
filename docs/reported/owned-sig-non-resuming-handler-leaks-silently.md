# owned-sig: a handler that never resumes leaks what the continuation held, with no warning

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

Rough reach: a pattern match over `tests/fixtures` finds 76 of the 513
files that use `handle` with a clause whose body never names its
continuation. That counts every such clause, including ones in programs
with nothing live across the perform, so the warning would fire in far
fewer.

The warning is wanted even once the leak is fixed by
[owned-sig-free-on-abort-plan](../upcoming/owned-sig-free-on-abort-plan.md):
that plan frees on abort only where the effect backend lowers the function,
and the warning stays for the rest.
