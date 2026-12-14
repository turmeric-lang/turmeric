# A struct temporary with an owning field, passed to a performing function, is refused

> Status: narrowed 2026-12-14 -- a struct whose owning fields are all `ref`
> lowers now (below). Open: a struct with an `rc` field.

**Severity: low (false refusal, compiled path).** Filed 2026-12-11 while
narrowing
[struct-temporary-with-owning-field-passed-by-value-leaks](struct-temporary-with-owning-field-passed-by-value-leaks.md).
`tur --interpret` runs it.

## Repro

```turmeric
(defeffect Choose [] : int)
(defstruct Hold [n : int r : ref<int>])
(defn straight [^borrow h : Hold] : int
  (let [v (perform (Choose))]
    (+ (.n h) (+ v (deref (.r h))))))
(defn main [] : int
  (println (handle (straight (Hold 1 (ref 100))) (Choose [] k) (resume k 10)))
  0)
```

"this `handle` has no lowering here"; `TUR_TRACE_EVICT=1` reads
`BODY-STRUCT-CORE main`. The same with a plain `[h : Hold]` parameter (lent
since 2026-12-11), and the same before that change. Bind the struct in a
`let` outside the `handle` and it lowers
(`cps-lent-struct-param-with-owning-field`).

## Root cause (not traced)

The handled body's argument is an ANF temporary of a by-value struct whose
drop glue frees a field; the struct core check admits such an aggregate only
as a variable lent to a `^borrow` / lent parameter (`call_args_ok`,
`emit_cps_ir.c`), and the temporary has no binding the frame owns.

## Fix directions

Own the temporary in the frame that builds it: bind it before the `handle`
(it is evaluated before the handler runs anything), or reap it at the entry
boundary as a recursive sum's `let` local is (reap kind 5).

## Fixed 2026-12-14: `ref` fields

`elab_rc_release_fresh_operand` (`src/compiler/elab_call.c`) declined a
callee that may perform: the `let` it makes sits inside the `handle` that
answers the callee, so a `^multishot` resume would run the release once per
run. It now binds the temporary there too, and marks the release
`resume_once_drop`. The CPS pass keeps such a release in a colored body only
when no continuation of the program resumes twice (`cps_program_resumes_once`),
and strips it otherwise (`cps_strip_resume_once_drops`, `src/passes/cps.c`),
as it does an owned container's drop. TUR-E0500's MS2b walk passes over it
for the same reason. The temporary is then a binding the frame owns, so the
call lowers. A `^borrow` parameter counts as a read-only slot for this
(`call_release_fresh_rc_args`). Fixtures
`struct-temporary-with-ref-field-to-performing-callee` (leak-checked, both
flag arms) and `-multishot` (compiles; the box leaks there, as before).

Only `ref` fields: `drop!` is a no-op in the interpreter, which resumes a
continuation as it likes, but `rc/drop` is not.

## Still refused: an `rc` field

```turmeric
(defstruct HoldR [n : int r : rc<int>])
(defn straightp [h : HoldR] : int
  (let [v (perform (Ask))]
    (+ (.n h) (+ v @(.r h)))))
(handle (straightp (HoldR 1 (rc/of 100))) (Ask [] k) (resume k 3))
```

"no lowering here", as before. To fix it, the interpreter's multi-shot
resume would need to keep the release once-only too, or the release would
need to become an entry-boundary reap on the CPS path.
