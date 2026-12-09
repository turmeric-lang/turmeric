# cps-pass-drops-node-stamps

Severity: medium (leak; flag or no flag, in any program that uses `perform`
or `handle`). Resolved 2026-12-06.

Found when the accumulate-and-return fix
([accumulate-and-return-self-tail-call-leaks](accumulate-and-return-self-tail-call-leaks.md))
stopped working once a `perform` appeared anywhere in the program.

## Repro

```turmeric
(defstruct Pos [x : int y : int])
(defn mk [n : int] : (Option Pos) (Some (Pos n n)))
(defn getx [o : (Option Pos)] : int
  (match o
    (Some p) (.x p)
    (None) 0))
(defeffect Log [m : int] : nil)
(defn noisy [] #fx{Log} : int
  (do (perform (Log 1)) 1))
(defn f [n : int] : int (getx (mk n)))
(defn main [] : int
  (println (f 3))
  (println (handle (noisy)
    (Log [x] k) (do (println x) (resume k nil))))
  0)
```

Without `noisy` and the `handle`, `(getx (mk n))` frees the box `mk` made
after the call. With them, it leaked 16 bytes per call of `f`, though `f`
performs nothing.

## Cause

The CPS pass (`cps_transform`, `src/passes/cps.c`) copies every function body
before the backend sees it (`cps_mark_expr`), and the copy replaced the
binding's FnDef. Each node was rebuilt with `expr_new` and only its kind's
payload was copied back. The stamps outside the payload were lost:

- `any_drop_after` and `sum_box_drop_after`, the frees after a call;
- the owned-containers facts (`owned_tco_fresh`, `owned_rarg_*`,
  `owned_place_handoff`, `owned_rb_*`, ...).

The pass runs only in a program with a `perform` or `handle`, so the same
function leaked or not depending on code elsewhere in the program.

## Fix

`cps_rebuilt_node` builds the copy from the node itself: the whole node,
payload zeroed for the case to fill, as `expr_new` gave it. Every case of
`cps_mark_expr` uses it, so the stamps survive and the payloads are filled
exactly as before.

Pinned by `cps-pass-keeps-node-stamps` (flag off) and
`owned-self-tail-call-in-effect-program` (flag on), both
`requires.leak-check`.

## Not covered

A kind's payload is still copied field by field, so a payload field a case
does not name is still dropped -- `do_.tail_drop_hoist`, for one. No leak
from that is known.
