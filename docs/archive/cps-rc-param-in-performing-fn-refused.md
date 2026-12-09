# A performing function that takes an `rc` parameter is refused

> **Fixed 2026-12-06** for a parameter the body only reads, or borrows. A
> parameter the body keeps, and an `rc` result, are still refused:
> [cps-rc-kept-param-or-result-in-performing-fn-refused](../reported/cps-rc-kept-param-or-result-in-performing-fn-refused.md).

**Severity: medium (false refusal, compile error).** Flag-independent,
compiled path; `tur --interpret` runs it. Filed 2026-12-05 while fixing
[rc-param-handed-back-or-kept-from-a-global](rc-param-handed-back-or-kept-from-a-global.md).

## Repro

```turmeric
(defstruct ^move Blob [tag : int])
(defeffect Tick [] : int)
(defn tk [x : rc<Blob>] : int
  (let [t (perform (Tick))] (+ t (rc/strong-count x))))
(defn main [] : int
  (let [a (rc/of (make-struct Blob 1))]
    (println (handle (tk a) (Tick [] k) (resume k 10))))
  0)
```

`tur build` stops with "this effect operation has no lowering here" at the
`perform` and "this `handle` has no lowering here" in `main`;
`TUR_TRACE_EVICT=1` names `[EVICT] SIG-REJECT eff=1 tk`. `tur --interpret`
prints 11. Writing the parameter `^borrow x : rc<Blob>` is refused the same
way, so there is no workaround short of passing the handle's contents. An `rc`
*local* of a performing function, bound before or after the `perform`, is
fine.

## Root cause

Three gates in `src/compiler/emit_cps_ir.c`, each of which an `rc` word fails:

- `fn_sig_ok`'s parameter loop: `sig_slot_ok` does not take `TY_RC` (an
  owning pointer, deliberately absent from the slot kinds). A `^borrow`
  parameter passes this gate, the others still refuse it.
- The perform continuation (`perform_body_ok` / `perform_cont_reset_ok`) of a
  body that reads the parameter after the `perform`: the capture is an `rc`.
- The caller's `handle` (`handle_delim_ok`): the delimited call passes an `rc`
  atom.

`TUR_TRACE_CORE=1` prints the CTerm kinds each check rejects.

## Fix directions

Since 2026-12-05 a function's `rc` parameters carry a read mask
(`Binding.rc_read_param_mask`, `elab_infer_rc_read_mask`): a parameter the body
only reads is a borrow in all but name -- the caller lends a local and clones
nothing, the callee releases nothing. Such a parameter, and a `^borrow` one,
can cross every gate above as the bare handle word, as `cap_owning_ok` already
lets an `rc` ride a multi-shot env by alias. A parameter the body keeps needs
an owner for its count in the continuation env, and can stay refused at first.
Admitting only the signature gate is not enough (tried 2026-12-05): the body
then evicts as BODY-STRUCT-CORE.

## Fix

`elab_infer_rc_read_mask` (`src/compiler/elab_fns.c`) now also marks each
parameter whose mask bit survives: `Binding.rc_param_lent`. Such a parameter,
or a `^borrow` one (`rc_lent_word`, `src/compiler/emit_cps_ir.c`), is a plain
word to the CPS backend, because the caller keeps the count and the callee
releases nothing on any path:

- `fn_sig_ok` admits it as a parameter;
- `atom_ok` admits a read of it;
- `cap_add` captures it as borrowed: a shallow copy into a continuation env,
  as a `^borrow` capture is, so a `^multishot` resume reads it again and never
  drops it;
- `call_args_ok` admits it, or any `rc` atom, in a call slot whose callee
  parameter is itself lent.

A lambda that captures the parameter clones it into its env, as on the direct
path. On the CPS path that env is reaped at the outermost entry boundary, so
`rc/strong-count` reads one higher until then.

The interpreter ran the plain case already. A `^multishot` handler over
`(+ t (rc/strong-count x))` fell back to the single-shot fiber, because
`ws_has_perform` (`src/turi/eval.c`) took `rc/strong-count` and `@x` for black
boxes that may perform. An `rc` read, `rc/of`, `rc/clone` and `@` now perform
exactly when their operand does.

Fixture: `cps-rc-param-lent-across-perform` (leak-checked; one-shot,
`^multishot`, a nested lend, a self call, a capturing lambda and a `^borrow`
parameter).
