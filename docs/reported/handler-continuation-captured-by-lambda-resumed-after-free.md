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

## Looked at 2026-12-25 (not fixed)

Still reproduces (ASan: `heap-use-after-free` in `__dk_resume_word`, the
chain freed by `__dk_entry_leave`). What the two routes emit:

- **`(set! saved r)`** stores a COPY of the chain and keeps the list alive
  for it (`emit_letraw`, `src/compiler/emit_cps_ir.c`, the B7 block):
  `saved = __dk_reap_keep(dk_copy_range(r, NULL)); __dk_kslot_note(&saved);`.
  The note is what parks the reap list at an outermost exit while the
  global holds a continuation.
- **The lambda's env fill** stores the case's own chain word, `env->r = r`,
  with no copy, no registration and no note.

Doing the same three steps at the env fill needs a slot the runtime can
follow. A global's address is good for the whole process. An env's is good
until the closure is dropped, so the note would have to be withdrawn by the
env's drop glue, and every way an env is freed would have to go through
that glue. That was not checked.

The other route is to pin the list (`tur_dk_pinned`, as call/cc does) when
such a lambda may outlive the entry. A lambda that does not must stay
unpinned: a multi-shot handler that hands `(fn [x] (resume k x))` to `map`
is the ordinary use, and pinning it would leak every entry's registrations.
Telling the two apart is the question "does this callee keep its function
argument", which the ownership-signature work is building.
