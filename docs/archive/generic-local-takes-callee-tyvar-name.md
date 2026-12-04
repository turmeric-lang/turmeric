# A generic function's `(vec-new)` local took `vec-new`'s own `A`

**Severity: medium (an incompatible pointer in the emitted C -- a hard error
under GCC 14 -- and a local typed with the wrong element in every
specialization).** Flag-independent, compiled engines. Found 2026-12-04
probing user-written higher-order functions over `Vec` for
owned-containers-plan P5. **RESOLVED 2026-12-04** (see Fix).

```turmeric
(defn vmap [A B] [v : (Vec A) f : (fn [A] B)] : (Vec B)
  (let [out (vec-new)]
    (vec-push! out (f (vec-get v 0)))
    out))

(vmap [1 2 3] (fn [x : int] : float (* 1.5 (as float x))))
```

```text
warning: initialization of 'tur_adt_Vec__int *' from incompatible pointer
type 'tur_adt_Vec__float *' [-Wincompatible-pointer-types]
    tur_adt_Vec__int * out_6 = __ps_215;
```

The `B := float` specialization of `vmap` declared `out` as a vector of
`int` -- `A`'s element, not `B`'s. Spelled `(defn vmap [X Y] ...)` the
program compiled cleanly (the local fell back to the int64 carrier).

## Root cause

`(vec-new)` is a return-only generic call, typed `(Vec A)` in `vec-new`'s
own `A`, kept by name and marked an open slot (types.h,
`tyvar_.open_slot`). S4 forward element inference (`elab_call.c`) grounds
such a local from the first push -- but only when the pushed value's type
is concrete. `(f x) : B` names a type variable, so `out` stayed
`(Vec A-open)`. A specialization substitutes the enclosing signature's
variables BY NAME (`emit_resolve_type`), and `vec-new`'s `A` is spelled like
`vmap`'s: `out` became `(Vec int)` in every spec. With other names nothing
matched and the open slot was left to the carrier.

## Fix

S4 forwards a pushed value whose type names only the ENCLOSING signature's
rigid variables (`ng_type_only_sig_tyvars`, no open slot): inside a generic
body `B` is as ground as the body can make it, and each specialization
substitutes it. The local becomes `(Vec B)` and replaces a type that named
none of the signature's variables yet. `(vec-push! w (vec-get v 0))` inside
`(defn copy1 [X] ...)` now types `w` as `(Vec X)` rather than the carrier.

Fixture `generic-vec-local-sig-tyvar-element` (`run.sh` fails a fixture on
`-Wincompatible-pointer-types`).

## Not changed

An open-slot variable that nothing grounds is still substituted by name if
it happens to share the enclosing signature's spelling; a local that is
never pushed (`(let [w (vec-new)] (vec-len w))`) can still be typed with the
signature's `A`. Harmless today -- such a vector holds no element -- but
the substitution itself does not tell the two apart.
