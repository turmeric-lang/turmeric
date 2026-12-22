# A join of capturing lambdas in a performing function is refused

**Severity: low (false refusal, compile error).** Flag-independent, compiled
path; `tur --interpret` runs every shape below. Filed 2026-12-13, while
probing the shapes around
[closure-sum-field-handed-out-leaks](closure-sum-field-handed-out-leaks.md).

## Repro

```turmeric
(defeffect Ask [] : int)
(defn m8 [k : int] : int
  (let [z (perform (Ask))
        h (if (> z k) (fn [x : int] : int (+ x z)) (fn [x : int] : int (- x z)))]
    (h 1)))
(defn main [] : int
  (println (handle (m8 2) (Ask [] r) (resume r 10)))   ; 11
  0)
```

`tur build` fails with `error: this effect operation has no lowering here`.
`TUR_TRACE_EVICT=1` prints `[EVICT] BODY-UNSUPPORTED eff=1 m8 unsupported
form: EX_CLOSURE (capturing closure)`.

These shapes fail the same way:

- a `match` whose arms are two capturing lambdas;
- the join bound before the `perform` rather than after it;
- the closure-sum shape: a `match` arm that is a payload binder beside a
  capturing lambda, `(let [o (B (fn ..)) z (perform (Ask)) h (match o (B f) f
  (E) (fn [x : int] : int (+ x z)))] (h 1))`.

These compile:

- one capturing lambda beside a named function or a captureless lambda;
- a payload binder beside a named function;
- a single capturing lambda bound after the `perform`;
- each lambda bound to its own `let` local first, with the join over the
  locals, `(let [a (fn ..) b (fn ..) h (if c a b)] ..)`. That is the
  workaround.

## Root cause

`cps_bind_let_init` delegates a `let`-bound function-value join whole only
through `cps_fn_join_box_freeable` (`src/passes/cps_ir.c:1681`). That needs
`cps_fn_join_owned_confined` (`cps_ir.c:1606`), which asks for two things:

- `any_box`: some arm is a box made at the join (a named function or a
  captureless lambda);
- every arm is a value the join owns (`cps_fn_join_leaves_owned`,
  `cps_ir.c:1557`). That refuses a binder (`EX_VAR`).

Otherwise `cps_bind` lowers the join arm by arm. An arm whose value is a
capturing lambda literal is not delegatable on its own (`safe_to_delegate`,
`cps_ir.c:1304`), so `unsupported_form` (`cps_ir.c:634`) evicts the function.
The comment at `cps_ir.c:1304` holds back a general capturing lambda as a
plain value because its env would leak on the delegation path. The entry
boundary's reap (letraw `reap_env`, and `fn_join_mark_box_reaps` for a join
lowered arm by arm) now exists to cover it; whether it does for this shape is
untested.

## Fix directions

- Delegate a control-free join whole whenever every arm is delegatable, and
  reap the binder only when the join owns every value it yields. A join whose
  arms are all capturing lambdas (`any_box` false) owns them too. The
  binder's `reap_env` should then free whichever lambda was taken, which
  needs a leak-checked fixture with both arms taken.
- A payload binder arm is not the join's to free; the sum local owns it
  (`sum_scp_match_handout`). Delegate such a join without the reap.
