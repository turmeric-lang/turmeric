# In a unit with an effect, `((.run (mk)) x)` leaks the returned struct's closure

**Status: RESOLVED 2026-11-30**, filed and fixed the same day -- see
[Resolution](#resolution).

**Severity: low (leak, one closure env per call, 24 B in the repro).** Found
2026-11-30 while executing
[closure-stored-beyond-its-let-has-no-owner](../reported/closure-stored-beyond-its-let-has-no-owner.md).
It reproduced on `main` (`b5e8cc94`) as well.

A function returns a struct that owns its closure, and the caller reads the
closure out and calls it in one expression. Without an effect in the file, the
call-head temp's `let` frees the struct after the call
(`drop_fnfields_tur_adt_Holder`). Declare any effect in the same file and the
closure is never freed.

## Repro

```turmeric
(defstruct Holder [run : (fn [int] int)  tag : int])
(defeffect Pick [] : bool)     ;; delete this line and the leak goes away
(defn mk [k : int] : Holder (Holder (fn [x : int] : int (+ x k)) 1))
(defn main [] : int
  (do (println ((.run (mk 2)) 5)) 0))
```

Built under `tests/run-leak-check.sh`'s flags: 24 B in 1 allocation, from `mk`
(before the fix).
Binding the struct first, `(let [h (mk 2)] ((.run h) 5))`, frees it.

## Root cause

In a unit with a user effect, a field read whose receiver holds a call has the
receiver hoisted into a `let`, so the CPS translation sees a plain local there
(effect-row-lost-through-a-constructor-argument:
`elab_hoist_control_operands`, called from `src/compiler/elab_typeclasses.c:8207`).
The read becomes `(let [__ctlhoist_N (mk 2)] (.run __ctlhoist_N))`. The hoisted
struct owns its closure, since `mk` is fresh, but its `let` ends right after the
field read, before the closure that was read is called. A free there would be a
use-after-free, so the free is withheld, and nothing later frees it either: the
call head now holds a bare closure word, which owns nothing.

## Fix directions

1. When the field read is a call's head, hoist around the CALL instead:
   `(let [__ctlhoist_N (mk 2)] ((.run __ctlhoist_N) 5))`. The struct's `let` then
   covers the call and frees the struct after it, as the call-head temp does
   today without an effect.
2. Hoist only a receiver that can perform. That cannot be decided at
   elaboration, which is why the probe is syntactic (`saffron_operand_has_call`).
   A call that only hands its argument back is already exempt, since
   closure-stored-beyond-its-let-has-no-owner.

## Resolution

Fix direction 1. The call-head path, `elab_call_head_expr`
(`src/compiler/elab_call.c`), already bound an owning call receiver around the
whole call -- `(let [t (mk 2)] ((.run t) 5))` -- and freed it after the call,
but only when the head was a plain field read. In a unit with an effect the
head arrived already rewritten into `(let [t (mk 2)] (.run t))`. That shape is
now recognised: the hoisted binding moves out around the call and gets the
same owner flags.

`tests/fixtures/closure-owner-struct-cps-reaped` (leak-checked) carries the
call-head spelling and the method spelling `(.run (make n) 2)`, in a loop. It
also has a struct handed back from a global, called through twice, which no
receiver owns. No other fixture's emitted C changes, and no turmeric-spices
file does.
