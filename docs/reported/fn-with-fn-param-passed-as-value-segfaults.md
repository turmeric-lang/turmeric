# A function with a `(fn ...)` parameter, passed as a value, segfaults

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
