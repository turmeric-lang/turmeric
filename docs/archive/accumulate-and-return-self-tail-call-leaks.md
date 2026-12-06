# accumulate-and-return-self-tail-call-leaks

Severity: medium (every container but the last leaked per call of a loop
that accumulates into a container and returns it, under
`--enable=owned-containers`). Resolved 2026-12-06.

Found probing a word count, the most ordinary loop there is, under
owned-containers-plan P5.

## Repro

```turmeric
(defn build [n : int m : (Map int int)] : (Map int int)
  (if (= n 0) m (build (- n 1) (map-assoc m n n))))

(defn cw [ws : (Vec cstr) m : (Map cstr int) i : int] : (Map cstr int)
  (if (= i (vec-len ws)) m
    (let [w (vec-get ws i)]
      (cw ws (map-assoc m w (+ 1 (if (map-has? m w) (map-get m w) 0))) (+ i 1)))))

(defn main [] : int
  (let [m (build 5 (map-new))]
    (println (map-count m)))
  0)
```

`(build 5 (map-new))` printed 5 and leaked the five maps before the last one
(704 bytes). The word count leaked 856 bytes for six words.

## Cause

[self-tail-call-fresh-container-leaks](self-tail-call-fresh-container-leaks.md)
made a container parameter **loop-owned**: each back edge frees the old
container once the fresh one replaces it. It required the function to lend
the parameter (`owned_vec_nonretain_mask`), and the emitter required a result
that cannot point into it (no `*` in the C result type).

An accumulator fails both. The parameter is the function's value on the exit
path, so it is "returns the parameter" (`owned_vec_returns_param_mask`), not a
lend, and the result is the container itself.

Two more gaps sat in the same loop:

- The "no other argument can hold the container" check asked whether the
  sibling argument's type *could* hold a container of the parameter's kind.
  The word count's `(Vec cstr)` can hold no Map, but the check refused it.
- A caller that hands a fresh container to such a function at the slot it may
  return -- `(build 3 (map-new))` -- had nothing to free: the result is the
  argument when `n` is 0, and a different container otherwise.

## Fix

- **Loop-owned and returned.** `elab_owned_stamp_self_tail_drops`
  (`src/compiler/elab_owned.c`) also takes a parameter the function may
  return, when the result is that container (`owned_tco_ret_cmp`; its elements
  own nothing). The loop-owned drop then runs only when the parameter is not
  the word being returned:

  ```c
  if (__tur_lown_1 && (void *)(intptr_t)(m) != (void *)(intptr_t)(ret)) { drop m; }
  ```

  The emitter (`src/compiler/emit_fns.c`, `emit_stmt.c`) binds the returned
  value to a temporary first (`emit_ret_word_bind`) and substitutes it for the
  `TCO_LRET_TOKEN` placeholder in the drop (`emit_scope_drop_entry`). A back
  edge has no returned word, so its drop compares against `NULL` and always
  frees.
- **A sibling that cannot hold it.** `ov_tco_arg_cannot_hold` asks whether the
  argument's own type can hold a container of the parameter's type, not
  whether any container could.
- **The caller's half (rarg).** A call of a function that returns a fresh
  container or a parameter, given a fresh container at that parameter, binds
  the argument to `__ov_rarg_N` and frees it after the call unless it is the
  word the call returned (`ov_stamp_rarg`; `emit_rarg_call` in
  `src/compiler/emit_expr.c`).
- **A non-tail self call** never frees an argument the call may hand back
  (`rcand`); that container is the call's value.

The same rule covers a `(Set int)` built with `set-add1` and a `(Vec int)`
pushed to and passed on: pushing returns the same Vec, so the flag is clear
and nothing is freed.

A program that uses `perform` or `handle` lost the fix at first: the CPS pass
copies every function body it walks and dropped the stamp on the self call's
argument ([cps-pass-drops-node-stamps](cps-pass-drops-node-stamps.md)).

Pinned by `owned-self-tail-call-accumulate-return` (Map, Set and Vec
accumulators, a callee that may hand back its argument, a loop that sometimes
passes the parameter on), `owned-self-tail-call-word-count` and
`owned-self-tail-call-in-effect-program`, all `requires.leak-check`.

## Not covered

- A named-let loop (`(let loop [m (map-new) i 0] ...)`):
  [named-let-loop-owned-container-leaks](../reported/named-let-loop-owned-container-leaks.md).
- A result bound beside the local it was built from,
  `(let [m0 (...) r (build 3 m0)] ...)`:
  [owned-result-of-local-argument-leaks](../reported/owned-result-of-local-argument-leaks.md).
