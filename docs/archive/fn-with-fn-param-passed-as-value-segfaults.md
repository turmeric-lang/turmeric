# A function with a `(fn ...)` parameter, passed as a value, segfaults

> **Resolved 2026-12-05.** The box now holds a wrapper,
> `__tur_polyarg_<fn>` (`ensure_polyarg_wrapper`, src/compiler/emit_module.c,
> called from the EX_FN_TO_FAT emitter in emit_expr.c), that takes each
> carrier position as the fat handle word and builds the `tur_poly_fn_t` from
> it -- env the handle, fn its slot 0 -- before calling the function. Its
> signature is recorded, so the shim chosen for the box reads it as a
> word-taking function. Under `--enable=owned-containers` a use of a function
> that consumes a `(fn ...)` parameter as a value (anything but a call by name
> or a `let` alias) is TUR-E0719 (`elab_owned_check_fnfresh`), per the second
> fix direction. Found beside it and fixed in the same change: the carrier
> parameter handed to a call through a function VALUE -- `(h g)` with `h :
> (fn [(fn [int] int)] int)` -- was refused as "expected (fn [int] : int), got
> (fn [int] : int)"; it is boxed into the fat handle that call passes
> (src/compiler/elab_call.c). A third shape, the same function filling a
> generic slot -- `(idf run-f)`, `(vec-push! hs run-f)`, `(def tw2 twice)` --
> failed to compile: the value's type kept the carrier kind `ptr<void>` for
> the parameter, so the Vec spec was declared and defined with two C types
> and a call through the value built a carrier literal where the fat thunk
> reads a word. A defn named as a value now has its parameter's own fn type
> (`elab_fn_value_type`, src/compiler/elab_call.c), and is emitted as the
> wrapper where its C function would not fit (emit_value's EX_VAR). Fixtures
> `fn-with-fn-param-passed-as-value`, `fn-param-passed-through-fn-value`,
> `fn-with-fn-param-as-generic-value`, `errors/owned-consuming-fn-as-value`.
> Not freed (a leak, as before): the box of a lambda passed through a call of
> a function value, and a re-pack box such a call makes of a `(fn)`
> parameter.

**Severity: medium (crash, compiled and JIT; the interpreter is right).**
A named function whose parameter is a plain `(fn ...)` type, handed as a
value to a type-variable slot and called there, crashes. Flag-independent.

Found 2026-12-01 while checking whether a consuming function can be called
indirectly (owned-containers-plan P6, the parameter box).

## Repro

```turmeric
(defn start [x : int] : int x)
(def ^mut handler : (fn [int] int) start)

(defn install [f : (fn [int] int)] : nil
  (set! handler f))

(defn apply-to [A] [h : (fn [A] nil) x : A] : nil
  (h x))

(defn main [] : int
  (let [k 9
        c (fn [x : int] : int (+ x k))]
    (apply-to install c)
    (println (c 1)))
  (println (handler 1))
  0)
```

`tur --interpret` prints `10` twice; `tur build` and `tur jit` segfault.

## Root cause

`install` takes its parameter as the two-word carrier (`tur_poly_fn_t {
env, fn, fn_cps }`, by value). Passed as a value, `install` becomes a static
fat box whose slot-0 shim is chosen from the declared signature,
`__tur_fatshim_void_int64_t` (`typed_fatshim_name` /
`ensure_typed_fatshim_ex`, src/compiler/emit_module.c:1668 and :2413): the
`(fn [int] int)` parameter is spelled `int64_t`, so the shim forwards one
word where `install` reads a struct.

## Fix directions

- In the shim for a callee whose parameter `i` is a poly carrier
  (`is_poly_fn`), build the carrier from the incoming word -- `env` = the
  handle, `fn` = its slot 0 -- as the FFI shim does for a host box
  (`ffi_cb_param_is_poly`, emit_module.c).
- **Before fixing, read owned-containers-plan P6 ("A closure stored through
  a `defn` parameter").** Under `--enable=owned-containers` a function that
  stores or pushes its `(fn ...)` parameter consumes it, and the box it
  stores now owns the closure. A call through a value of such a function is
  not checked against the consume, so once this path runs it would drop a
  closure its caller still holds. The fix has to refuse passing a consuming
  function as a value under the flag (or check the call), in the same
  change.
