# A handler continuation captured by a lambda that outlives the handle is resumed after free

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/handler-continuation-captured-by-lambda-resumed-after-free.0.tur` has a memory error with no flag, has a memory error with `owned-containers` and has a memory error with `owned-sig` (which says TUR-W0725). **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh handler-continuation-captured-by-lambda-resumed-after-free`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

**Severity: medium (use-after-free in accepted code).** Found 2026-12-13 while
fixing [closure-arg-to-self-handling-callee-kept](../archive/closure-arg-to-self-handling-callee-kept.md);
reproduces on the session baseline `84906ce4`, both arms of
`--enable=owned-containers`.

A handler case may store its continuation and resume it after the `handle`
has returned -- `(set! saved k)` then `(resume saved 5)` from a caller prints
the right answer (the B7 escaping-continuation shape,
[cps-b7-escaping-continuation-plan](../archive/cps-b7-escaping-continuation-plan.md)).
Capture the same continuation in a lambda instead, and the lambda resumes a
freed DK chain:

## Repro

```turmeric
(defmodule m
  (defeffect Ask [] : int)
  (def ^mut saved : (fn [] int) (fn [] : int 0))
  (defn own [] : int
    (handle (+ (perform (Ask)) 10)
      (Ask [] r) (do (set! saved (fn [] : int (resume r 5))) 0)))
  (defn main [] : int
    (println (own))
    (println (saved))
    0))
```

Expected `0` then `15`. Under ASan: `heap-use-after-free` in
`__dk_resume_word`, called from the lambda; the chain was freed by
`dk_free` <- `__dk_reap_free1` <- `__dk_reap_run` <- `__dk_entry_leave`, when
`own`'s DK entry returned. The same program with `(set! saved r)` (an `int`
global) and `(resume saved 5)` in `main` prints `0` / `15`, ASan-clean.

## Root cause (partial)

The case's continuation chain goes on the entry's reap list unless the case
lets it escape, and the escape test sees a `set!` of `k` but not a capture of
`k` by a closure that outlives the entry. A lambda written in the case and
stored in a global, returned, or handed to anything that keeps it carries the
chain past `__dk_entry_leave`.

## Fix directions

- Count a capture of a handler continuation by a lambda that escapes (the
  ordinary closure escape walk over the lambda) as an escape of the
  continuation, as a `set!` of it is: the chain is then not reaped, and the
  lambda's resume finds it.
- Or refuse the shape (a diagnostic naming the captured continuation), if a
  kept chain is not wanted for it.

Pin it with a fixture that resumes through the stored lambda after the
`handle` returns, on both `run.sh` and `run-turi.sh`.
