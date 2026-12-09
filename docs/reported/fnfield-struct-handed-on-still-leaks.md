# A closure-owning struct handed to a performing, generic or capturing function still leaks

**Severity: low (a leak, 24 B per closure env per call).** Found 2026-12-03
fixing
[fnfield-moved-struct-lent-to-reader-leaks](../archive/fnfield-moved-struct-lent-to-reader-leaks.md).
Independent of `--enable=owned-containers`. These shapes leaked before that
fix and still do.

## Repro

```turmeric
(defeffect Ask [] : int)
(defstruct Only [g : (fn [int] int)])
(defn asky [o : Only] : int ((. o g) (perform (Ask))))
(defn idg [A] [x : A] : A x)
(defn wrap [o : Only] : (fn [int] int) (fn [x : int] : int ((. o g) x)))

(defn b1 [k : int] : int (let [o (Only (fn [x : int] : int (+ x k)))] (asky o)))
(defn a3 [k : int] : int
  (let [o (Only (fn [x : int] : int (+ x k))) p (idg o)] ((. p g) 1)))
(defn a7 [k : int] : int
  (let [o (Only (fn [x : int] : int (+ x k))) f (wrap o)] (f 2)))
```

Under ASan each of `(handle (b1 1) (Ask [] k) (resume k 10))`, `(a3 3)` and
`(a7 7)` leaks the lambda's env.

## Root cause

- **`b1`**: `asky`'s parameter is not inferred non-retaining
  (`nonretain_fnfield_param_mask`), because a `perform` in the body counts
  as an escape. A scope-exit free inside a captured continuation could run
  once per resume. The CPS reap-once path (`drops_fn_fields_reaped`) asks
  the same mask.
- **`a3`**: `(idg o)` returns its argument, so `o` hands its closures to
  `p`. The freshness walk does not see a type-variable identity as
  returning its parameter, so `p` is not the owner either.
- **`a7`**: the closure `wrap` returns captures `o`. Freeing that closure
  frees its env but not the captured struct's closure fields.

## Fix directions

- `b1`: a reaped non-retaining mask for struct parameters, like
  `nonretain_box_param_mask` for fn parameters. A perform is no hazard for a
  free that runs once at the entry boundary.
- `a3`: let `fresh_fnfield_via_param_mask` see a generic identity, with
  `resalias_param_mask` as the precedent.
- `a7`: closure drop glue that runs a captured struct's `drop_fnfields_<T>`
  when the closure was the struct's last owner.
