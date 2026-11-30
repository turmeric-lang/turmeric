# In a unit with an effect, `((.run (mk)) x)` leaks the returned struct's closure

**Severity: low (leak, one closure env per call, 24 B in the repro).** Found
2026-11-30 while executing
[closure-stored-beyond-its-let-has-no-owner](closure-stored-beyond-its-let-has-no-owner.md).
It reproduces on `main` (`b5e8cc94`) as well.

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

Built under `tests/run-leak-check.sh`'s flags: 24 B in 1 allocation, from `mk`.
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
