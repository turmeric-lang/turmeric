# A let-bound captureless lambda that calls a global function value is passed to a function parameter as a bare code pointer

**Status: open.** Not started.

**Severity:** high (a segmentation fault with no flag and no `unsafe`, in a
well-typed program). Base compiler, effects backend. Found 2026-12-23 by the
ownership matrix (`tools/spike/owned-matrix.py`, capture matrix, the twelve
programs named `?s6l7?`; run 62 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).
`--enable=owned-sig` builds the same program and it crashes the same way.

## Repro

```turmeric
(def gI : (fn [int] int) (fn [x : int] : int x))
(defn app [f : (fn [int] int) x : int] : int (f x))
(defn case0 [] : int
  (let [f (fn [x : int] : int (gI x))]
    (app f 1)))
(defn main [] : int
  (println (case0))   ; want 1: AddressSanitizer SEGV in app__cps
  0)
```

`tur build` and run: a segmentation fault. No effect is declared, and the
global need not be `^mut`.

What it takes, each checked by changing one thing:

| Change | Result |
| --- | --- |
| as written | SEGV |
| the lambda calls a named function, `(inc x)`, not a global function value | prints 2 |
| the lambda captures a local, `(+ k (gI x))` | prints 3 |
| the lambda is called in place, `(f 1)`, not passed | prints 1 |
| the lambda is written at the call, `(app (fn [x : int] : int (gI x)) 1)` | prints 1 |

## Root cause

A call through a global function value may perform, so the lambda, `app`
and `case0` all take the effects path. The lambda captures nothing, so the
`let` binds `f` to its code address, not to a closure box:

```c
f = (int64_t)(intptr_t)__fn_18;
```

The call then builds the `{data, code}` pair `app__cps` takes by reading the
code pointer out of the first word of `f`, as if `f` were a closure box:

```c
void *__t206 = (void *)(intptr_t)(f);
__t0 = (tur_poly_fn_t){ __t206, (int64_t(*)(void*,int64_t))(intptr_t)((int64_t*)__t206)[0] };
return app__cps(__t0, INT64_C(1), __kont);
```

`((int64_t*)f)[0]` is the first eight bytes of the lambda's machine code,
and `app__cps` jumps to it.

The pair is written by the argument path in `src/compiler/emit_expr.c`
(the last `else` of the `tur_poly_fn_t` wrap, about line 25989: no call
adapter was found, so it reads word 0). The binding is made a bare alias by
the effects path's let rules (`cps_ir_let_global_fn_alias` and the thin
alias cases around `src/passes/cps_ir.c:4567`). The two disagree about what
`f` holds.

## Fix directions

- Where the `let` binds a captureless lambda as a bare address and the name
  is later passed as a function VALUE (not only called), box it as the
  in-place form does: the lambda written at the call works.
- Or have the argument path ask what the binder holds before reading word
  0, and build the pair from the code address itself when it is a thin
  alias.
