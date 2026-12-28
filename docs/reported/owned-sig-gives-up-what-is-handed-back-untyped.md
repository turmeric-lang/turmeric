# owned-sig gives up a value handed back as a bare pointer, and eleven shapes of a function value handed back, dropped or written as an argument still leak with nothing said

> Status: open. Written 2026-12-26 with the fix that made these leaks
> out of uses of freed memory ("Step 8, nineteenth and twentieth parts"
> of
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).
> `--enable=owned-sig` only.
>
> **Partly fixed 2026-12-26** ("Step 8, twenty-first part"): the
> typeclass-method shape below is tracked and freed (probes `n662` to
> `n665` are clean), with the same shape through a plain function.
> **More fixed 2026-12-26 and 27** ("Step 8, twenty-second part"):
> `n678`, `n679` and `n680` are clean.
> Still open: the bare-pointer rows, the silent leaks `n688`,
> `n689`, `n695`, `n701` and `n702` (`n687` and `n732` are clean since
> the twenty-seventh part, 2026-12-28), the mixed shape (`n682`, `n683`:
> warned), the refused `if`. The numbers are in the plan's sections.
>
> **More fixed 2026-12-27** ("Step 8, twenty-fourth part"): lambdas
> that calls made, handed to a generic function whose value is one of
> them, are freed where that value is only called (probes `n721` to
> `n729`). Five neighbours of that shape are open, with nothing said:
> `n730` to `n733` and `n735`; a sixth is warned (`n734`).
>
> **More fixed 2026-12-28** ("Step 8, twenty-seventh part" and
> "twenty-eighth part"): `n732` (in a function that performs) and `n733`
> (beside a lambda written in place that captures) are clean. Also
> freed since then: the pair where the call's value is an argument of
> a function that only calls it (`n758`, `n759`, `n760`), and two
> capturing lambdas written in place (`n764`). Open: `n730`, `n731`,
> `n735`.
>
> **A regression on the way, fixed 2026-12-27:** from the twenty-first
> part until commit `912246d5`, a named lambda handed to a function
> that takes it over and used again afterwards leaked 32 B a call with
> nothing said, where it was clean before and with no flag. Probes
> `n696` and `n697` pin it.

**Severity: low** (a leak under an experimental flag, never a memory
error; never more bytes than with no flag).

Two shapes where the pass cannot see a value come back out of a call,
so the caller gives the argument up and nobody frees it:

```turmeric
(defclass Tag [t]
  (tagf [w : t f : (fn [int] int)] : (fn [int] int)))
(definstance Tag [TA]
  (tagf [w f] f))
(defn esc [i : int] : (fn [int] int)
  (let [g (adder i)]
    (tagf (TA 0) g)))
```

```turmeric
(defn idp [^fat f : (fn [int] int)] : ptr<void> f)
(defn escp [i : int] : ptr<void>
  (let [g (adder i)]
    (idp g)))
```

What is left open:

| Shape | Pinned by | Today |
| --- | --- | --- |
| a lambda handed to an instance method that hands it back, or to a function around one | probes `n662` to `n665` | **fixed**: clean. The instance takes the parameter over and the box it returns frees the lambda |
| a function parameter handed back through a local, `(let [h f] h)` | probe `n678` | **fixed** (twenty-second part): clean. A local that is the parameter whole counts as the parameter |
| one named lambda handed twice to a function around a typeclass method, once at each instance | probe `n679` | **fixed** (twenty-second part): clean (1,680 B before; 2,400 B with no flag) |
| a named lambda handed to a function that takes it over, the value handed on, the lambda used again: `(+ (twice (idf g) 3) (g 1))` | probes `n696`, `n697` | **fixed**: clean. A regression of the twenty-first part (960 B, no warning; clean before it and with no flag) |
| a `^mut` alias of a function parameter, assigned again and handed back | probe `n695` | leaks 120 B, **no warning** |
| the taking call in both arms of an `if` that is a function-typed argument; a `do` as that argument whose last form is a lambda | probes `n701`, `n702` | leak 960 B and 720 B, **no warning** (1,680 B and 1,416 B with no flag) |
| lambdas that calls made, handed to a generic function whose value is one of its arguments, `((pick c (adder 1) (adder 2)) 5)` | probes `n721` to `n729` | **fixed** (twenty-fourth part) where the value is called on the spot or bound to a local that is only called: clean (48 B a call before, with the flag or without) |
| the same, the picked lambda captured by a returned lambda, handed back through a local, or bound to a `^mut` local | probes `n730`, `n731`, `n735` | leak, **no warning**, the same or more with no flag |
| the same in a function that performs | probe `n732` | **fixed** (twenty-seventh part): clean where no handler of the program resumes twice (1,440 B before, and still with no flag) |
| the same with three arguments | probe `n734` | two are freed; the third leaks 24 B a call, TUR-W0731 |
| the value of a function that hands its parameter back, thrown away | probe `n680` | **fixed** (twenty-second part): clean. A function value a statement drops is bound and freed there |
| a function value dropped by a statement in a function that performs | probe `n687` | **fixed** (twenty-seventh part): clean where no handler of the program resumes twice (720 B before, and still with no flag) |
| a dropped partial application; a dropped block whose value is a local | probes `n688`, `n689` | leak 720 B each, **no warning**, the same with no flag |
| a function that hands back its function parameter on one path and a view on another (a payload, an element, a global) | probes `n682`, `n683`; `n488` | leaks 120 B and 80 B, TUR-W0731 at the path that hands the parameter back (the same bytes with nothing said before the fix; refused by its first form). The warning names the box; a fresh lambda handed there leaks with it |
| a lambda handed to a function that returns it as `ptr<void>` | probes `n666` to `n669` | leaks, TUR-W0731 (since the commit after the fix); two more shapes where the pointer does not outlive the lambda leak too, and were clean before |
| a container handed to a function that returns it as `ptr<void>` | probes `n670`, `n671` | leaks, TUR-W0731 |
| a map whose trie is read through `map-hamt` inside the map's scope | fixture `owned-maps-local-dropped-kept` | **was clean**, leaks 128 B with TUR-W0731 (1,952 B with no flag); the owned score is 211 clean of 333, from 212 |
| a function handed to a blind call in one arm of an `if` and returned as it is in the other | (no probe) | refused: "a value a closure or an untyped call may still hold is moved" |

Run them:

```sh
PROBES='n66[2-9]' bash tools/spike/owned-probes.sh
PROBES='n67[0-9]' bash tools/spike/owned-probes.sh
PROBES='n68?' bash tools/spike/owned-probes.sh
PROBES='n69?' bash tools/spike/owned-probes.sh
bash tools/spike/owned-score.sh --enable=owned-sig
```

## Root cause

`src/compiler/elab_ownsig.c`, the call site: `c_blind` (a callee whose
summary noted nothing about its value) and `c_erased` (a callee whose
value views a parameter, in a call whose own type the pass does not
follow). Both walk the argument as given up or handed on, because the
pass has no value to attach the view to: a `ptr<void>` is not a type it
tracks, and an unannotated instance method's result type is not one it
follows.

## Fix directions

- (Done, twenty-second part: `n678`, a local bound to the parameter
  is read as the parameter; `n679`, the value of a call under the
  retain the pass writes is bound and freed.)
- `n695`: the same for a `^mut` local needs the old value's fate at
  the assignment.
- `n701`: the hoisted local's value is an `if` of two retained calls;
  the rules that free it read one call.
- `n702`: a lambda written under a `do` is not the argument the base
  compiler frees and not a call the pass binds.
- (Done, twenty-second part: `n680`, the unnamed box a call returns
  is freed where a statement drops it.)
- `n730`, `n731`, `n735`: a function value is followed nowhere past a
  call of it. Binding the arguments for these readers needs the pass
  to follow a function-valued view into a capture, a return and an
  assignment, as it does a container's; tried without that, `n730`
  read freed memory.
- `n687` is clean since the twenty-seventh part in a program none of
  whose handlers resumes twice. Under one that does, the scope-end free
  still has to be made safe under a continuation that runs twice.
- `n682`, `n683`: a function's value that says at run time whether
  it is an owner (the drop flag), so the box made on one path can be
  freed by the caller. Until then the value is a view and the box
  leaks with a warning.
- A bare pointer followed as a view of the argument it came from, at
  least while it is a local of the same scope: that takes
  `owned-maps-local-dropped-kept` back to clean and lets the two
  shapes whose pointer does not escape be freed.
- (Done, twenty-first part: an instance method's summary computed
  with the class's declared result type.)
