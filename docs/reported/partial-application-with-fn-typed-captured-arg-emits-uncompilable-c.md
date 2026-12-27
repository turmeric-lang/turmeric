# A partial application that captures a function-typed argument emits C that does not compile

> Status: open. Found 2026-12-25 while testing owned-sig's function
> parameters. It is the base compiler: no flag is needed.

**Severity: medium.** The build fails in the C compiler; nothing runs
wrong. The interpreter runs the program and prints 14.

## Repro

```turmeric
(defn a2 [x : int] : int (* x 2))
(defn app2 [f : (fn [int] int) x : int] : int (f x))
(defn main [] : int
  (let [c (app2 a2)]
    (println (c 7)))
  0)
```

```
$ tur build pap.tur -o pap
pap.c: In function '__pap14':
error: incompatible type for argument 1 of 'app2'
note: expected 'tur_poly_fn_t' but argument is of type 'void *'
$ tur --interpret pap.tur
14
```

The same with two function parameters
(`(defn two [f : (fn [int] int) g : (fn [int] int)] ...)`, `(two a2)`).

## Cause

`app2`'s `f` is a plain function parameter, which travels as the by-value
pair `tur_poly_fn_t {env, fn, fn_cps}`. The partial application's wrapper
(`__papN`) keeps the captured argument in its environment as one `void *`
(`struct __pap_env_s_N { ...; void * __papc8; }`) and passes that word to
`app2`, which wants the pair.

## Fix directions

- Keep a captured argument of a pair-typed parameter as a `tur_poly_fn_t` in
  the wrapper's environment (and drop its `env` in the wrapper's glue), or
- wrap the captured word back into a pair at the call (`EX_POLY_WRAP`, as an
  ordinary call site does for a lambda or a named function).
