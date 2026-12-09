# A let-bound closure passed to a closure factory is never freed

**Resolved 2026-12-05** on `claude/friendly-cannon-u0go5s` (fixtures
`closure-arg-captured-by-factory-result-freed`,
`closure-arg-factory-result-handed-out-kept` and
`closure-arg-kept-by-factory-lambda`). See "Resolution" at the end.

**Severity: low (leak, 24 B per call).** A caller binds a capturing closure
and passes it to a function whose result holds it: a lambda capturing the
parameter, or (since the fn-value join work) a box of the parameter, such as
`(if c f a2)`. The caller frees the factory's result after the call. Nothing
frees the closure it passed, although nothing reaches it any more.

Found 2026-11-28 while leak-checking
[fn-value-through-if-or-match-loses-its-representation](fn-value-through-if-or-match-loses-its-representation.md).
It reproduces on `main` at `5aebfd41` with the same numbers. There, the join
variants below also leaked their own boxes; on this branch only `cl` is left.

## Repro

```turmeric
(defn mk [f : (fn [int] int)] : (fn [int] int) (fn [x : int] : int (f x)))
(defn turn [k : int] : int
  (let [cl (fn [x : int] : int (+ x k))]
    ((mk cl) 10)))
(defn run [i : int n : int acc : int] : int
  (if (= i n) acc (run (+ i 1) n (+ acc (turn i)))))
(defn main [] : int (println (run 0 50 0)) 0)
```

It prints `1725`. Under ASan with `detect_leaks=1` it reports
`1200 byte(s) leaked in 50 allocation(s)`: `cl`'s env, allocated in `turn`.
`mk`'s own result is freed: `mk` is `returns_fresh_closure`, and the call-head
temp drops it. The same happens for a function that returns a join of its
parameter, `(defn sel [c f] : (fn [int] int) (if c f a2))`, and for one that
returns `(let [h (if c f a2)] h)`.

## Root cause

`cl`'s let frees it only when `closure_binding_escapes` says it stays in the
let (`let_binding_env_freeable`, `src/compiler/emit_expr.c`). Passing it to
`mk` reads as an escape. `mk`'s parameter escapes into its result, so its
`nonretain_param_mask` bit is clear, and that is correct: the result does hold
`cl`.

The fact the caller would need is "the result dies before `cl` does". The
compiler models that for exactly one shape: a fresh closure LITERAL at a
captured-parameter position is hoisted with `closure_dies_with_fn`
(`hoist_fresh_closure`, `src/compiler/elab_call.c`). The escape walk then
admits passing it to that callee (`emit_core.c`, the
`fresh_closure_captured_params` check), and both are freed after the call. A
let-bound closure has no such path.

## Fix directions

- Extend the `closure_dies_with_fn` relaxation to a let-bound closure. Every
  use must be an argument at a `fresh_closure_captured_params` position of a
  `returns_fresh_closure` call, and that call's result must itself be confined
  to the let: a call head, or a local that is only invoked. The local then
  dies with the last such result.
- Pin it in a `requires.leak-check` fixture with the must-keep twin: the
  factory's result returned or stored, called after the caller's let ends.

## Resolution

- **The caller's escape walk** (`esc_factory_call_args`,
  `src/compiler/emit_core.c`) no longer counts handing `b` to a
  `fresh_closure_captured_params` position as an escape when the factory's
  result is called at once, `((mk cl) 10)`, or bound to a local, `(let [g (mk
  cl)] ...)`. Such a local becomes another name for `b`, so its own uses are
  walked as `b`'s: returning it, storing it, or capturing it in a returned
  lambda still keeps `cl`. Under `--enable=owned-containers` a parameter the
  factory consumes (`own_param_mask`) is left out, because its box may own
  the env.
- **A lambda written at the call head**, `((mk (fn ...)) 10)`, is hoisted
  into a `let` around the head's temp with `closure_dies_with_fn`
  (`elab_call_head_expr_inner`, `src/compiler/elab_call.c`), as
  `hoist_borrowed_closure_args` already did for a borrowed factory result.
- **The mask itself** (`elab_fns.c`) was missing two things:
  - It never counted a carrier fn parameter. That parameter is typed
    `ptr<void>` with `is_poly_fn`, so it passed the scalar check before the
    parameter check. This is why `mk` above had no bit at all.
  - It never asked what the lambda did with the parameter. A factory whose
    lambda stores the parameter, `(fn [p] (+ (f p) (store f)))`, had its bit
    set. A fresh lambda passed to it was freed after a borrowing call while
    the global still held it: a use-after-free on `main`
    (`closure-arg-kept-by-factory-lambda`). The bit now requires
    `!closure_binding_escapes` over the lambda's body.
- **The join variants** (`sel`, and `(let [h (if c f a2)] h)`) had their
  bits already (`fn_join_returns_fresh_box`, a parameter boxed at a leaf and
  mentioned nowhere else). They are covered by the same caller rule.

Found on the way, under the flag: a lambda that hands a captured **fn
parameter** to a callee that consumes it, `(fn [x] (+ x (stash s)))`, was
not refused. A direct `set!` was, but this shape was a double hand-over and a
use-after-free once the lambda ran twice. The own-arg check skipped it
because the argument reads as a `ptr<void>` word. It now counts a fn
parameter by its binding, so `elab_owned_check_capture_moves` refuses it with
E0719 on both engines (`errors/owned-lambda-capture-moved`).
