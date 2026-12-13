# owned-result-of-local-argument-leaks

Severity: low (leak under `--enable=owned-containers`, never an early free).
Filed 2026-12-06. **Resolved 2026-12-06.**

A call that may return its container argument or a new container, given a
local rather than a fresh value, leaks the container it returns whenever that
is not the local.

## Repro

```turmeric
(defn build [n : int m : (Map int int)] : (Map int int)
  (if (= n 0) m (build (- n 1) (map-assoc m n n))))
(defn main [] : int
  (let [m0 (map-assoc (map-new) 100 1)
        r  (build 3 m0)]
    (println (map-count m0))
    (println (map-count r)))
  (let [m0 (map-assoc (map-new) 100 1)]
    (println (map-count (build 2 m0)))
    (println (map-count m0)))
  0)
```

Prints `1 4 3 1` and leaks 624 bytes under `--enable=owned-containers`: the
map each `build` returns. `m0` is freed.

## Cause

`build` returns a fresh container or its parameter
(`owned_vec_returns_fresh_or_param`). The two call sites:

- **`r (build 3 m0)`.** The `let` walk treats `r` as another name for `m0`
  (`ov_returns_call_alias`, `src/compiler/elab_owned.c`), so one drop covers
  both. That is right when `n` is 0 and the call hands `m0` back. Otherwise
  `r` is a different container that nothing frees.
- **`(map-count (build 2 m0))`.** The caller frees the result of such a call
  only when the argument is fresh (`ov_stamp_rarg`). It then frees the
  argument unless it is the result. A local argument has its own drop, so
  nothing frees the result.

## Fix directions (as filed)

1. Give the alias case a run-time compare, as the loop-owned return drop
   does: drop `r` at scope exit only when `r != m0`, and drop `m0` as now.
2. For a call passed straight to a reader, bind the result to a temporary and
   free it after the reader when it is not the local argument's word.

## Fix

All three shapes now compare words at run time. The compare is one node: an
`EX_BOOL_LIT false` stamped with `owned_same_a` / `owned_same_b`
(`src/compiler/expr.h`), which the C emitter prints as `a != b`
(`emit_value_dispatch`, `src/compiler/emit_expr.c`). Everything else that
reads the tree sees `false` -- the drop does not run -- so a reader that does
not know the stamp leaks rather than frees.

`ov_ralias_local` (`src/compiler/elab_owned.c`) names the local a call may
hand back: a call of a global, Turmeric-bodied function with
`owned_vec_returns_fresh_or_param` and one hand-back parameter, whose
argument there is a plain, non-`^mut` local of the result's type, and whose
container owns nothing (no element glue, no boxed Map values).

- **`r (build 3 m0)`.** `ov_scope_drops` gives `r` its own drop, guarded by
  `r != m0`. The defer captures `m0` too (`ov_defer_add_capture`), since a
  frame defer copies the words it reads. Defers fire last-in first-out, so
  `r`'s compare runs before `m0` is freed.
- **`(map-count (build 2 m0))`.** `elab_owned_hoist_fresh_args` hoists the
  call into a temporary, as it does a fresh argument, and frees the
  temporary after the reader under the same guard.
- **The `let` hands `r` on** (`(let [m0 .. r (build n m0)] r)`). `m0` is
  dropped instead, guarded by `m0 != r` (`ov_value_ralias_drop`), and the
  enclosing function is fresh: `ov_let_yields_fresh` reads `r` as the
  fresh-or-`m0` it is, and `m0` is fresh.

- **The `let` hands the call itself on** (`(let [m0 ..] (build n m0))`,
  since 2026-12-12). `ov_value_ralias_drop` binds the call to a local
  `__ov_wt_N` and drops `m0` under `m0 != __ov_wt_N`, and
  `ov_let_yields_fresh` reads the call as fresh-or-`m0` (taking the
  `__ov_wt_N` binding the drop side made for the call it was, on the
  compiled path). The local may also be a niche Option whose payload the
  value may be, `(let [o (maybe n)] (unwrap-or-dflt o))`.

Pinned by `owned-result-of-local-argument` (Map and Vec, a parameter as the
argument, the hand-back `let`, the call as the `let`'s value).

## Not covered

Each of these still leaks the returned container when it is not the local;
none frees early.

- A function that performs an effect. The CPS backend lowers the stamped
  `false` as a plain `false` (`atom_of`, `src/passes/cps_ir.c`).
- A `^mut` local, or one moved, reset or captured in the scope.
- A callee with two or more parameters it may hand back.
- A container whose elements own something (closures, containers, boxed
  struct values).
- The hand-back `let` whose later bindings or body hold a `return`.
