# borrow-of-match-view-binder-takes-its-address

Severity: high (a silent miscompile: the compiled walk read a stack address
as a tree node; ASan reported a stack-buffer-overflow, a plain build printed
garbage, and the interpreter was right). Resolved 2026-12-06.

Found while probing a realistic program (a recursive evaluator over `&Ex`)
under owned-containers-plan P5.

## Repro

```turmeric
(defdata Ex (Num int) (Add Ex Ex))

(defn cnt [e : &Ex] : int
  (match @e
    (Num n) 1
    (Add a b) (+ 1 (+ (cnt &a) (cnt &b)))))

(defn main [] : int
  (let [p (Add (Num 1) (Add (Num 2) (Num 3)))]
    (println (cnt &p))   ; 5 interpreted; garbage or a crash compiled
    0))
```

## Cause and fix

A match binder of a boxed recursive field is emitted as a view, a pointer
into the node (`const tur_adt_Ex *a_9`, registered by `emit_pbp_push`), and
its bare name already IS the pointer to the value. `EX_BORROW_IMMUT` /
`EX_BORROW_MUT` emitted `&a_9` -- the address of that local pointer -- and the
callee read it as the value.

`emit_borrow_of_pbp` (`src/compiler/emit_expr.c`) answers a borrow of a
pass-by-pointer binding (`expr_is_pbp_param`) with the pointer itself, cast to
the value's C type (`const` for `&`).

## Fixtures

`borrow-of-match-view-binder` (both engines, an evaluator with `Let` over a
persistent map environment) and `borrowed-recursive-local-dropped`
(leak-checked, flag off).
