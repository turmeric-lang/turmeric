# A performing function that keeps an `rc` parameter, or returns an `rc`, is refused

**Severity: low (false refusal, compile error).** Flag-independent, compiled
path; `tur --interpret` runs both. Filed 2026-12-06 while fixing
[cps-rc-param-in-performing-fn-refused](../archive/cps-rc-param-in-performing-fn-refused.md),
which admitted a parameter the body only reads or borrows.

## Repro

```turmeric
(defstruct ^move Blob [tag : int])
(defeffect Tick [] : int)

;; Returns its parameter: the count goes back to the caller.
(defn keep [x : rc<Blob>] : rc<Blob>
  (let [t (perform (Tick))] x))

;; Returns a fresh rc made after the perform.
(defn make [n : int] : rc<Blob>
  (let [t (perform (Tick))] (rc/of (make-struct Blob (+ n t)))))

(defn main [] : int
  (let [a (rc/of (make-struct Blob 5))
        b (handle (keep (rc/clone a)) (Tick [] k) (resume k 1))
        c (handle (make 4) (Tick [] k) (resume k 1))]
    (println (rc/strong-count a))   ; 2
    (println (.tag @c)))            ; 5
  0)
```

`tur build` stops with "this effect operation has no lowering here";
`TUR_TRACE_EVICT=1` prints `SIG-REJECT eff=1` for each. A parameter the body
drops, `(do (rc/drop x) t)`, is refused the same way. The workaround for a
kept parameter, `^borrow x` plus `(rc/clone x)`, is refused too, because the
result is still an `rc`.

## Root cause

`sig_slot_ok` (`src/compiler/emit_cps_ir.c`) has no slot kind for an owning
pointer. A kept parameter's count must have an owner in the continuation env,
and a `^multishot` resume runs the tail twice, so moving it in once is not
enough. An `rc` result crosses `k_ret` and the caller's `handle` delim as a
word that someone must release.

## Fix directions

- An `rc` result made after the last perform (`make`) is fresh on every
  resume, so the result slot can take it as an owned word, released by the
  caller as any `rc` call result is.
- A kept parameter on a one-shot path can ride the env by move. Under
  `^multishot`, each resume needs its own count: clone it when the
  continuation is resumed, as `cap_owning_ok` does for a multi-shot env of
  owned words.
