# A closure-owning struct captured by a closure a function returns still leaks

**Severity: low (a leak, 24 B per closure env per call).** Found 2026-12-03
fixing
[fnfield-moved-struct-lent-to-reader-leaks](../archive/fnfield-moved-struct-lent-to-reader-leaks.md).
Independent of `--enable=owned-containers`. These shapes leaked before that
fix. **`b1` and `a3` are fixed since 2026-12-13** (below); `a7` still leaks.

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

Under ASan `(a7 7)` leaks the lambda's env, and so did `(a3 3)` and
`(handle (b1 1) (Ask [] k) (resume k 10))` until 2026-12-13.

## Fixed: `b1`, a performing reader (2026-12-13)

`asky`'s parameter was not inferred non-retaining
(`nonretain_fnfield_param_mask`), because a `perform` in the body counts as
an escape: a scope-exit free inside a captured continuation could run once
per resume. The CPS reap-once path (`drops_fn_fields_reaped`) asked the same
mask. A callee's closure-owning struct parameter now also carries
`nonretain_fnfield_reaped_param_mask`, the same greatest fixed point with a
`perform` not counted as an escape (`fnfield_struct_escapes_reaped`), per
function and again for the whole program (`elab_fnfield_resolve_pending`,
`src/compiler/elab_forms.c`). The reaped walk's call arm reads it
(`src/compiler/emit_core.c`). The reap runs once at the DK entry boundary,
after every resume, so `b1` is freed, as are a struct handed on to such a
reader, read twice under a multi-shot resume, or passed through a self-call.
A callee that stores the closure or captures the struct keeps it. Fixtures
`fnfield-struct-lent-to-performing-reader-freed` (leak-checked, both flag
arms) and `fnfield-struct-kept-by-performing-callee`.

## Fixed: `a3`, a generic identity (2026-12-13)

`(idg o)` returns its argument, so `o` hands its closures to `p`. The
freshness walk did not see a type-variable identity as returning its
parameter, so `p` was not the owner either. `elab_stamp_fnfield_freshness`
now stamps a function whose result is a type variable too: its
`fresh_fnfield_via_param_mask` is the parameters of that variable it returns
(never `returns_fresh_fnfield`; it cannot build a struct). At the call the
mask is intersected with `resalias_fnfield_param_mask`, the parameters the
body keeps nowhere but its result, because a generic body is not
move-checked at its type variable:
`(defn keep-id [A] [v : (Vec A) x : A] : A (do (vec-push! v x) x))` compiles
and returns what it stored. `p` frees the closure on both paths. Fixture
`fnfield-struct-through-generic-identity-freed` (leak-checked, both flag
arms).

Still leaking, never freed early: an identity through another generic,
`(defn idg2 [A] [x : A] : A (idg x))` (its `resalias` bit is clear), and the
struct a generic `pick` does not return.

## Root cause

- **`a7`**: the closure `wrap` returns captures `o`. Freeing that closure
  frees its env but not the captured struct's closure fields.

## Fix directions

- `a7`: closure drop glue that runs a captured struct's `drop_fnfields_<T>`
  when the closure was the struct's last owner.
