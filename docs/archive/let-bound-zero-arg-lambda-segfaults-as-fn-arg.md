# A let-bound zero-argument lambda segfaults when passed as a `:fn` argument

**Severity: high** -- SIGSEGV in compiled code with no flag on, no
diagnostic; the interpreter printed the right answer.
**Status: RESOLVED** (2026-12-18).

Found while reducing a leak in the `--enable=owned-sig` spike: a test that
handed `(fn [] : int 7)` to a function that spawns it crashed with the flag
off as well.

## Repro

```turmeric
(defn call-it [f : (fn [] int)] : int (f))
(defn main [] : nil
  (let [g (fn [] : int 7)]
    (println (call-it g))))
```

`./build/tur build` then running the binary exited 139; `--interpret`
printed 7. With `(fn [x : int] : int ...)` it printed the right answer.

## Root cause

The same as
[let-bound-noncapturing-lambda-segfaults-as-fn-arg](let-bound-noncapturing-lambda-segfaults-as-fn-arg.md):
a let-bound lambda that captures nothing is a bare C function pointer, and
the call site read it as a box, `((int64_t*)g)[0]`, jumping into the
function's own machine code. That fix routes such a binding through the
`__tur_barefn_<sig>` adapter, but its gate in `src/compiler/emit_expr.c`
(the `EX_POLY_WRAP` materialization) required `bb->type.as.fn.arity > 0`,
so arity 0 kept the slot-0 read.

## Resolution

The `arity > 0` condition is gone: `ensure_bare_fnptr_poly_shim` already
handles zero parameters (`n_params == 0`). Fixture
`tests/fixtures/let-bound-zero-arg-lambda-as-fn-arg` covers int, float,
bool, cstr and struct results, a hand-on through a second function, an
alias of a named function and a choice between two such lambdas; compiled
output matches `--interpret`, and it is clean under ASan with the flag off
and with `--enable=owned-sig`.
