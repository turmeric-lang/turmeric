# A `let` bound to a call of a typeclass-constrained function is refused in a function that performs

> Status: open. Found 2026-12-27 by the owned-sig generator (program 53
> of seed 146), which hit it only because the owned-sig pass had bound
> such a call to a hidden local; the pass no longer does. The base
> compiler's refusal of the hand-written `let` is unchanged.

**Severity: low (false refusal, compiled path).** No flag is needed.

## Repro

```turmeric
(defstruct TA [n : int])
(defstruct TB [n : int])
(defeffect Ask [n : int] : int)
(defn adder [k : int] : (fn [int] int) (fn [x : int] : int (+ x k)))
(defclass Tag [t] (tagf [w : t f : (fn [int] int)] : (fn [int] int)))
(definstance Tag [TA] (tagf [w f] f))
(definstance Tag [TB] (tagf [w f] (adder (f (. w n)))))
(defn via [T] [(Tag T)] [w : T f : (fn [int] int)] : (fn [int] int) (tagf w f))
(defn call9 [f : (fn [int] int) a : int] : int (f a))
(defn case1 [] : int
  (do (let [t (via (TA 0) (adder 7))]
        (println (call9 t 0)))
      (println (perform (Ask 1)))
      0))
(defn main [] : int
  (println (handle (case1) (Ask [n] r) (resume r (+ n 32))))
  0)
```

`tur build` answers:

```
error: this effect operation has no lowering here: the enclosing function
left the CPS backend's supported subset, and the direct emitter cannot
lower `perform`.
```

It should print `7`, `33`, `0`.

## What builds

Each of these builds and prints `7 33 0`:

- the same call written as an argument, with no `let`:
  `(println (call9 (via (TA 0) (adder 7)) 0))`;
- the same program with the `TB` instance deleted (one instance of the
  class);
- the `let` bound to a call of a generic function that has no
  constraint, `(defn gid [T] [w : T f : (fn [int] int)] : (fn [int] int) f)`.

## Cause, as far as it was read

`TUR_TRACE_EVICT=1` names `case1` as `BODY-STRUCT-CORE`, and
`TUR_TRACE_CORE=1` names the form: a colored tail call (`CT_TAILCALL`)
that delivers to the join binding `t`, whose arguments
`tailcall_args_ok` (`src/compiler/emit_cps_ir.c`) does not accept. Which
argument it rejects (the by-value `TA`, the dictionary, or the lambda)
was not looked into.

## The owned-sig side

With `--enable=owned-sig`, the pass binds a function-valued argument
that a call made to a hidden local, so that it can be freed. In a
function that performs it does that only since step 8's twenty-seventh
part of
[the plan](https://github.com/turmeric-lang/turmeric/blob/main/docs/upcoming/owned-signatures-spike-plan.md),
and for one build it bound this call too: six generated programs of
5,400 that built without the flag stopped building with it. The pass
now leaves such a call unbound in a function that performs
(`head_calls_constrained` in `src/compiler/elab_ownsig.c`), so the
lambda leaks there as it does with no flag: probe
`tools/spike/probes/n754.tur`, a row of
[owned-sig-silent-leaks](owned-sig-silent-leaks.md).
`TUR_OSIG_BIND_CONSTRAINED_IN_PERFORMER=1` binds it again and shows the
refusal. When this report is fixed, that guard can go and the probe
should come out clean.
