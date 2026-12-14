# A closure-owning struct handed through a generic still leaks

**Severity: low (a leak, 24 B per closure env per call).** Found 2026-12-03
fixing
[fnfield-moved-struct-lent-to-reader-leaks](../archive/fnfield-moved-struct-lent-to-reader-leaks.md).
Independent of `--enable=owned-containers`. These shapes leaked before that
fix. **RESOLVED 2026-12-14.** `b1`, `a3`, `a7`, `idg2`, `idg3` and `pick` were
fixed on 2026-12-13, and `pickp`, a generic that performs before it returns
the struct it was given, on 2026-12-14 (each below).

## Repro

```turmeric
(defeffect Ask [] : int)
(defstruct Only [g : (fn [int] int)])
(defn asky [o : Only] : int ((. o g) (perform (Ask))))
(defn idg [A] [x : A] : A x)
(defn wrap [o : Only] : (fn [int] int) (fn [x : int] : int ((. o g) x)))

(defn b1 [k : int] : int (let [o (Only (fn [x : int] : int (+ x k)))] (asky o)))
(defn a3 [k : int] : int
  (let [o (Only (fn [x : int] : int (+ x k))) p (idg o)] ((. p g) 1)))
(defn a7 [k : int] : int
  (let [o (Only (fn [x : int] : int (+ x k))) f (wrap o)] (f 2)))
```

Under ASan `(a7 7)` leaks the lambda's env, and so did `(a3 3)` and
`(handle (b1 1) (Ask [] k) (resume k 10))` until 2026-12-13.

## Fixed: `b1`, a performing reader (2026-12-13)

`asky`'s parameter was not inferred non-retaining
(`nonretain_fnfield_param_mask`), because a `perform` in the body counts as
an escape: a scope-exit free inside a captured continuation could run once
per resume. The CPS reap-once path (`drops_fn_fields_reaped`) asked the same
mask. A callee's closure-owning struct parameter now also carries
`nonretain_fnfield_reaped_param_mask`, the same greatest fixed point with a
`perform` not counted as an escape (`fnfield_struct_escapes_reaped`), per
function and again for the whole program (`elab_fnfield_resolve_pending`,
`src/compiler/elab_forms.c`). The reaped walk's call arm reads it
(`src/compiler/emit_core.c`). The reap runs once at the DK entry boundary,
after every resume, so `b1` is freed, as are a struct handed on to such a
reader, read twice under a multi-shot resume, or passed through a self-call.
A callee that stores the closure or captures the struct keeps it. Fixtures
`fnfield-struct-lent-to-performing-reader-freed` (leak-checked, both flag
arms) and `fnfield-struct-kept-by-performing-callee`.

## Fixed: `a3`, a generic identity (2026-12-13)

`(idg o)` returns its argument, so `o` hands its closures to `p`. The
freshness walk did not see a type-variable identity as returning its
parameter, so `p` was not the owner either. `elab_stamp_fnfield_freshness`
now stamps a function whose result is a type variable too: its
`fresh_fnfield_via_param_mask` is the parameters of that variable it returns
(never `returns_fresh_fnfield`; it cannot build a struct). At the call the
mask is intersected with `resalias_fnfield_param_mask`, the parameters the
body keeps nowhere but its result, because a generic body is not
move-checked at its type variable:
`(defn keep-id [A] [v : (Vec A) x : A] : A (do (vec-push! v x) x))` compiles
and returns what it stored. `p` frees the closure on both paths. Fixture
`fnfield-struct-through-generic-identity-freed` (leak-checked, both flag
arms).

## Fixed: `a7`, a factory whose closure captures the struct (2026-12-13)

The closure `wrap` returns captures `o`, and its env's glue frees the box
alone, never the captured struct's closures, so the caller's `o` stayed
their only owner -- but the hand-off counted as a move (a fn-typed result
can carry the struct), so the binder was never asked to free them. A
factory whose body is a lambda capturing a closure-owning struct parameter
and only reading it (calls through its field, reads its other fields) now
says so (`fresh_closure_captured_struct_params`, `elab_fns.c`, beside the
closure-parameter mask and kept apart from it). The caller's hand-off to
such a position is then not a move (`fnfield_moves_are_call_args`), and the
struct walk treats the result's binder as another name for the struct
(`esc_factory_call_args`): calling it, lending it to a reader, or calling
the result at once keeps the struct in, so the binder frees its closures at
scope exit -- or at the entry boundary in a performing function. Returning
the result, storing it, or handing it to a callee that keeps it is an
escape, as before. Fixtures `fnfield-struct-captured-by-factory-result-freed`
(leak-checked, 144 B in 6 allocations before) and
`fnfield-struct-captured-by-factory-result-kept`.

## Fixed: `idg2`, an identity through another generic (2026-12-13)

`(defn idg2 [A] [x : A] : A (idg x))` reaches its result through a carrier
reinterpret (`EX_REINTERPRET`, not retaining) around the inner call, so
neither the resalias walk (`esc_alias_struct_value`, `esc_push_value_rest`)
nor the freshness walk (`fnfield_fresh_walk`) saw the pass-through call
under it, and `idg2`'s bits stayed clear. Both look through it now.
Fixture `fnfield-struct-through-nested-generic-identity-freed` (leak-checked,
96 B in 4 allocations before).

## Fixed: `idg3`, a generic that binds the struct first (2026-12-13)

`(defn idg3 [A] [x : A] : A (let [y (idg2 x)] y))` hands back what it was
given, through a `let` local. Neither walk followed it. The resalias walk
registers a `let` local bound to a pass-through call as another name for the
struct, but only a struct-typed one, and it peeled only ascriptions off the
init, where a generic's call of another generic is a carrier reinterpret
(`src/compiler/emit_core.c`). It takes a type-variable local and looks
through the reinterpret now, so `y` as the result keeps `x` nowhere else.
The freshness walk (`fnfield_fresh_walk`, `src/compiler/elab_forms.c`) read
`y` as a local that owns nothing; when a `let`'s value is one of its own
bindings and nothing else names it, the walk now asks that binding's init.
A binding also pushed into a vector, directly or through a second name,
keeps the struct. Fixtures
`fnfield-struct-through-let-bound-generic-identity-freed` (leak-checked,
both flag arms; 96 B in 4 allocations before, 0 now) and
`fnfield-struct-through-let-bound-generic-identity-kept`.

## Fixed: `pick`, the struct a callee does not return (2026-12-13)

```turmeric
(defn pick [A] [a : A b : A] : A a)
(defn pk [k : int] : int
  (let [o1 (Only (fn [x : int] : int (+ x k)))
        o2 (Only (fn [x : int] : int (* x k)))
        p  (pick o1 o2)]
    ((. p g) 1)))
```

`p` owns `o1`'s closure (the `a3` fix), but `o2`'s leaked. A whole-struct
argument counts as a move unless the callee's result cannot carry a struct
(`fnfield_moves_are_call_args`, `src/compiler/elab_forms.c`), since the
callee might hand the struct back. So `o2`'s binder was never asked to free
it. A parameter in the callee's read-only mask (`nonretain_fnfield_param_mask`,
or its reaped twin for a callee that performs) is never the result, so
handing a struct to one is no longer a move, whatever the result type. The
escape walk then decides as it does for any reader, and `o2` frees its
closure, on the direct path and at the CPS entry boundary. The same goes for
a struct-typed `(defn pick-s [a : Only b : Only] : Only a)` and for a callee
that calls through the struct it does not return. A callee that pushes that
struct into a vector keeps it, as before. Fixture
`fnfield-struct-not-returned-by-generic-freed` (leak-checked, both flag arms;
816 B in 34 allocations before, 0 now).

## Fixed: `pickp`, a generic that performs before returning its argument (2026-12-14)

```turmeric
(defn pickp [A] [a : A b : Only] : A (do ((. b g) (perform (Ask))) a))
(defn f1 [k : int] : int
  (let [o1 (Only (fn [x : int] : int (+ x k)))
        o2 (Only (fn [x : int] : int (* x k)))
        p  (pickp o1 o2)]
    ((. p g) 1)))
```

`(handle (f1 3) (Ask [] k) (resume k 10))` leaked `o1`'s closure, 24 B a
call; `o2` was already reaped at the entry boundary (the `pick` fix). `p`
would own `o1`'s closure through `pickp`'s fresh-through-parameter mask, but
the call intersected that with `resalias_fnfield_param_mask`
(`fnfield_fresh_walk`, EX_CALL arm), and a `perform` in `pickp`'s body clears
the bit there.

That mask now has a reaped twin, `resalias_fnfield_reaped_param_mask`
(`src/compiler/expr.h`): the parameters a function keeps nowhere but its
result when a `perform` is not counted as an escape
(`fnfield_struct_leaves_only_as_result`). It is computed as the same greatest
fixed point, per function and again for the whole program
(`elab_fnfield_resolve_pending`, `src/compiler/elab_forms.c`). Only the CPS
reap reads it: `elab_fnfield_init_is_fresh_reaped` runs the freshness walk
with that mask, and the binder is then `drops_fn_fields_reaped` (at the
`let`, at a call's argument temp, and in the end-of-program pass). The
direct emitter's `fnfield_owner` / `drops_fn_fields` are unchanged. The reap
is the once-only one at the DK entry boundary, so a multishot resume frees
the closure once. Returning `p` or capturing it in a lambda keeps it, as
before. Fixtures `cps-fnfield-struct-handed-back-after-perform` (leak-checked,
both flag arms; 120 B in 5 allocations before, 0 now) and
`cps-fnfield-struct-handed-back-after-perform-kept`.
