# A `^mut` global of function type passed as a function argument is read at each call

**Severity:** medium (wrong output or unbounded recursion, no flags needed).
Filed 2026-12-20 while writing owned-sig attack probes.

```turmeric
(def ^mut h : (fn [int] int) (fn [x : int] : int x))
(defn mk [k : int] : (fn [int] int) (fn [x : int] : int (+ x k)))
(defn wrap [f : (fn [int] int)] : (fn [int] int) (fn [x : int] : int (+ 1 (f x))))
(defn main [] : int
  (set! h (mk 2))
  (set! h (wrap h))
  (println (h 10))   ; want 13: AddressSanitizer stack-overflow
  0)
```

`(wrap h)` passes `h` through the adapter `make_poly_wrapper_ex` builds
(`src/compiler/elab_call.c`, about line 16915). That adapter has no
environment and calls the global by name: `__poly_N(env, x)` emits
`(*h_8)(h_8, x)`. So `f` inside `wrap` reads whatever `h` holds when `f` is
called, not the value passed in. After the `set!`, `h` calls itself without
end. The adapter is right for a named function, which never changes. It is
wrong for a `^mut` global, which is a variable.

Same family as the `let` alias fixed on 2026-12-20
(`tests/fixtures/let-alias-of-mut-global-fn`: `source_binding` and
`widen_fn_alias` no longer chain to a `^mut` global).

**Fix directions:** the callers of `make_poly_wrapper` (`elab_call.c`
around 9233, 13790, 13876 and 17382, and `elab_typeclasses.c` around 7554 and
7660) pick `inner_fn_b` with `poly_arg_fn_binding`. For a global with
`is_mut`, pass its current value as a closure handle, as for a local
function value, instead of an adapter that names the global.
