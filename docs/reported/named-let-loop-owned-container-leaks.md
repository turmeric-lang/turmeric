# named-let-loop-owned-container-leaks

Severity: low (leak under `--enable=owned-containers`, never an early free).
Filed 2026-12-06.

A named-let loop that accumulates into a container leaks every container
but the last. The same loop written as a `defn` that calls itself frees them
([accumulate-and-return-self-tail-call-leaks](../archive/accumulate-and-return-self-tail-call-leaks.md)).

## Repro

```turmeric
(load "stdlib/cstr.tur")
(defn count-words [ws : (Vec cstr)] : (Map cstr int)
  (let loop [m : (Map cstr int) (map-new) i 0]
    (if (= i (vec-len ws)) m
      (let [w (vec-get ws i)]
        (loop (map-assoc m w (+ 1 (if (map-has? m w) (map-get m w) 0))) (+ i 1))))))
(defn main [] : int
  (let [ws (vec-of "a" "b" "a" "c" "b" "a")
        m  (count-words ws)]
    (println (map-get m "a"))
    (println (map-count m)))
  0)
```

Prints 3 and 3, and leaks 1112 bytes in 33 allocations under
`--enable=owned-containers`.

## Cause

A named let elaborates to a `letrec` lambda, emitted as `__fn_N(env, ...)`.
Neither half of the loop-owned rule reaches it:

- The owned facts a self tail call needs (`owned_vec_nonretain_mask`,
  `owned_vec_returns_param_mask`) are inferred for top-level `defn`s only:
  `ov_fn_infers` (`src/compiler/elab_owned.c`) wants `is_global` and no
  `closure_fn_binding`. So `elab_owned_stamp_self_tail_drops` has nothing to
  stamp.
- The emitter's loop-owned parameters (`tco_ct_param`,
  `src/compiler/emit_fns.c`) are refused for a function with an env
  parameter (`tco_env_offset(fd) != 0`).

## Fix directions

1. Infer the owned facts for a `letrec` lambda whose only uses are calls in
   its own body and the `let`'s entry call. It is then a local function with
   one caller, and its facts are as final as a `defn`'s once its body is
   elaborated.
2. Shift the loop-owned parameter indices by the env offset in the emitter.
   The env is reused unchanged by the back edge, so nothing else moves.
3. Or desugar a named let whose lambda captures nothing into a hidden
   top-level `defn` before the owned pass runs.
