# A performing function that takes an `rc` parameter is refused

**Severity: medium (false refusal, compile error).** Flag-independent,
compiled path; `tur --interpret` runs it. Filed 2026-12-05 while fixing
[rc-param-handed-back-or-kept-from-a-global](../archive/rc-param-handed-back-or-kept-from-a-global.md).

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
