# A let-bound sum's payload box is never freed in a function that performs

Severity: low (leak, 16 bytes per call for a two-word struct; never a
use-after-free). No flag needed. Found 2026-12-18 while attacking
`--enable=owned-sig`; the flag changes nothing here.

## Repro

```turmeric
(defstruct Pos [x : int y : int])
(defeffect Ask [] : int)

(defn body [c : int] : int
  (let [r (:: (Err (Pos c c)) (Result int Pos))
        k (perform (Ask))]
    (+ k (match r (Ok v) v (Err p) (. p x)))))

(defn main [] : int
  (println (handle (body 1) (Ask [] k) (resume k 5)))
  0)
```

Built with AddressSanitizer: 16 bytes leaked in 1 allocation, allocated in
`body__cps`. Remove the `perform` (and the `handle`) and the same function
frees the box at the end of the `let`.

## Cause

Not traced. The direct emitter frees the box an `Option` or a `Result` keeps
a by-value struct in when the local that holds it ends its scope
(`let_binding_vsp_box_freeable`, `src/compiler/emit_expr.c`). The same local
in the CPS form of the function is not freed. The match-payload case was
fixed on the CPS path before
([cps-match-sum-payload-box-not-freed](../archive/cps-match-sum-payload-box-not-freed.md));
this is the let-bound case.

## Fix directions

- Register the box on the entry boundary's reap list when the binding is
  made, as a `^mut` cell is
  ([cps-mut-cell-never-freed](../archive/cps-mut-cell-never-freed.md)).
- Or free it in the continuation that runs the end of the `let`, when the
  function is single-shot.
