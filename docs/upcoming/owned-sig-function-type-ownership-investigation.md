# owned-sig: ownership in function types -- investigation

> Status: investigation (2026-12-18). Option (d)'s first slice, one hop for a
> named function, is built (run 44 of the spike plan, 2026-12-21): 9 of the 10
> P2 fixtures and 3 of P3 pass. Run 45 added a parameter handed back to its
> own function (`cata`'s recursion: three `hkt-cata-*` fixtures and
> `match-fn-result-thin-arm-first`). Not built: lambdas at a linked
> parameter, a parameter passed to another function, option (a)'s
> annotation, a view result (P4). The two
> cheaper slices in section 5 were built in the spike plan,
> P6 in run 35 and P5 in run 36. It is item 4
> of "What is next" in
> [owned-signatures-spike-plan](owned-signatures-spike-plan.md), looked at
> before deciding whether to build it.

How this was done: read-only, on the tree at `afd0196d` (`elab_ownsig.c` is
3,542 lines; line numbers are for that tree). The refusal counts start from
the log of whole-suite run 19 in the plan (198 refused ordinary fixtures),
which predates three fixes made the same day; the 74 fixtures that matter
here were then re-checked against the compiler at `afd0196d` (refusal only:
`emit-c`, nothing was run). The probes are in the appendix.

The findings were written by a second pass of the same session and have not
been re-derived line by line; the file and line references are there so that
anyone building on this can check the one they depend on. Two of its claims
were re-run by hand: probes `b7` and `c1` report what section 1 says.

## 1. What a function type carries today

- Per-argument flags are one `uint8_t` each (`Type.as.fn.arg_flags`). The enum
  is `src/compiler/types.h:1118-1125`: `FA_LINEAR`, `FA_UNIQUE`,
  `FA_UNIQUE_MUT`, `FA_AFFINE`, `FA_RELEVANT`, `FA_BORROW` (1<<5), `FA_FAT`
  (1<<6), `FA_POLY_FN` (1<<7). **All eight bits are taken. There is no own
  flag.** `FN_ARG_FLAG` / `FN_ARG_SET` (types.h:1130ff) cast to `uint8_t`;
  they are used at 87 sites in 14 files.
- `^own` on a `defn` parameter is `Binding.is_own` (`expr.h:467-471`) and is
  summed into the function binding's `own_param_mask` (`expr.h:1245`; set at
  `elab_fns.c:12513`, class/instance methods at
  `elab_typeclasses.c:841, 4585, 4918, 4984`). **It never reaches the
  function's type.**
- `^borrow` on a `defn` parameter does reach the type:
  `FN_ARG_SET(..., FA_BORROW, params[i]->is_borrow)` at
  `elab_fns.c:13335, 14954, 16948, 17361`.
- A function TYPE annotation can state `^borrow` only
  (`elab_types.c:1805-1830` and `1960-1975`).
- **`^own` inside a function type is silently read as one more parameter.**
  Probe `b7`: with `f : (fn [^own (Vec int)] int)`, `(f v 3)` reports
  "arg 2: expected (Vec int), got int". Probe `a1` (`(f v)`) compiles
  with no diagnostic.
- **`^own` on a lambda literal's parameter is also read as one more
  parameter.** Probe `c1`: `(fn [^own x : (Vec int)] : Box (Box x))`
  is typed `(fn [(Vec int) (Vec int)] : Box)`; `c2` types it as a
  curried one-argument function. So today no lambda and no function type can
  say "owns its argument".
- No `.tur` file in `stdlib/` or `tests/fixtures/` contains `(fn [^own`, so
  the spelling is free to claim.
- How flags are compared: structural compatibility
  (`fn_type_structurally_compatible`, `types.c:623`) ignores them; then
  `fn_type_subtype(actual, expected)` (`types.c:561-580`, called at
  `elab_call.c:12989`) requires `^borrow` on the actual when the expected has
  it, and `FA_LINEAR` to match otherwise. Probes `b1` to `b5`: a plain
  function or lambda is refused at a `^borrow` slot (TUR-E0001); a `^borrow`
  one is accepted at a plain slot.
- A `^own` defn passed where a plain function type is expected is accepted by
  the base compiler (probe `b6`, flag off).

## 2. The spike's one convention for a function value

"Arguments are lent, the result is owned." Enforced at:

| Where | What |
|---|---|
| `elab_ownsig.c:1545` | a call through an expression, a local, or a let-bound closure (`closure_fn_binding`) is not a known callee |
| arg loop `1960-1975`, `erased_fn_param` `1649` | arguments of an unknown callee are walked lent (`SX_ARG`), given up only when the head takes them as a plain word |
| `2053` | `if (!known) r = OV_OWNED` -- the result is a fresh owned value |
| `3187-3189` | a closure or method body starts with `consumed = 0` (`keeps`) |
| `842-846` | `consume_param` in a closure: "a borrowed parameter is kept" |
| `3250-3253` | a closure whose value is a parameter or a view: "a lambda's value must be owned (it hands back a view)" (not when the declared result is a bare type variable) |
| `1354-1358` | a named function used as a value sets `addr_taken` |
| `3501-3513` | after the rounds: an `addr_taken` non-closure with `consumed != 0` or a view result is refused ("... is used as a value") |
| `3470-3488` | any unknown call may reach every lambda, method and `addr_taken` function (effects joined) |

A lambda that captures nothing is registered as a plain function
(`fn_register(..., fn->closure != NULL)`, lines 380 and 3023), so its
`consumed` is inferred and it is refused by the `3501` check, not by `842`.

Simplest refused program (probe `c3`): `wrap [^own x]` passed to
`apply1 [f : (fn [(Vec int)] Box) ^own v]` which calls `(f v)`.

## 3. Size of the prize

### Run 23 log (before this morning's fixes)

the log of run 19, 198 refused ordinary fixtures. Fixtures with
at least one site of each message:

| Message | Fixtures |
|---|---|
| a function that consumes a parameter is used as a value | 49 |
| a lambda's value must be owned (it hands back a view) | 24 |
| a function whose value is a view is used as a value | 15 |
| a borrowed parameter is kept | 9 |
| **any of the four** | **74 of 198** |

(The plan's "about 90 of 251" is an earlier run; 14 more fixtures with these
messages are `owned-*` fixtures the suite harness leaves out.)

### The same 74 against the current compiler

I copied each of the 74 fixture directories to a scratch directory and ran
`./build/tur --enable=owned-sig emit-c` on each, one at a time (0.2 s each;
log kept with the session). This checks refusals only -- nothing was compiled to a
binary or run.

- 6 have no refusal now: `generic-fn-field-call-heap-sum-result`,
  `quote-data-typed`, `zip-children-of-leaf-panics`, `zip-edit-all-ast`,
  `zip-insert-at-top-panics`, `zip-remove-at-top-panics`.
- 8 are refused for other reasons only (all `zip-*`): `zip-edit-root`,
  `zip-find-next`, `zip-identity-sharing`, `zip-insert-remove`,
  `zip-navigate`, `zip-next-walk`, `zip-plated`, `zip-rose`.
- **60 still have one of the four messages; 53 of them have nothing else.**

### The 60 by shape (each fixture counted once)

| # | Shape | Fixtures | About function types? |
|---|---|---|---|
| P1 | The function keeps its argument by putting it in its result: `(fn [x] (mk-const x))`, `(fn [y] (make-struct Box :v y))`, `(fn [v] (some v))`, `alg` matching its argument and capturing the parts | 15 | yes: wants "owns its argument" |
| P2 | A constrained generic function that hands its argument to `fmap`/`bind` is passed as a rank-2 argument: `(use-box poly-fmap)`, `(at-option inc-all)` | 10 | yes, same want; always a named function written directly as an argument of a known callee |
| P3 | Curried combinator: a parameter (usually itself a function) is captured by the closure the function returns, or stored in a global: `(fn [sig] (fn [t] (* k (sig t))))`, `konst`, `twice-fn`, `install` | 11 | yes, same want |
| P4 | The function value's result is, or holds, something it captured: `(fn [] v)`, `(fn [] : Holder h)`, partial application `(vec-get v)`, `(fn [] (tcons x (tnil)))` | 11 | yes: wants "result is a view of the function value" |
| P5 | The result is a view only because it comes from a callee the spike has no summary for: `(pure ...)` through a dictionary (`__inst_Applicative_pure_Option` is opaque in the trace), or an inline-C constructor | 8 | **no**. Built in run 36 of the spike plan: 7 of the 8 pass; the eighth's lambda hands back a view of its argument (P4) |
| P6 | A local loop function (`letrec` / named `let`) that is only ever called by its name | 4 | **no**: every call site is statically known. Built in run 35 of the spike plan: 1 of the 4 passes, the other 3 are refused for other reasons |
| P7 | `&` reference parameters (`borrow-set-deref-container`) | 1 | no |

P1: van-laarhoven-lens-{compose,delegate,generic,wide-compose,wide-generic},
hrt-nested-lambda-enclosing-kind, generic-lambda-in-record-field-float,
generic-returned-lambda-heap-app, generic-hkt-lambda-tyvar-param,
parsec-generic-do-m-binder, hkt-cata-{captureless-fn-carrier-arm,fn-arg-carrier,
fn-carrier-recursive,mixed-fn-value-carrier}, match-fn-result-thin-arm-first.
P2: erased-reader-{float32,subword}-record-monomorph, forall-dict-fmap,
hrt-hkt-aggregate-functor-dispatch, hkt-constrained-{byvalue-carrier,
continuation-dict,middle-vector-dict}, stdlib-applicative-entails-functor,
await-below-unthreaded-frame-refused, await-through-constrained-rank2-value.
P3: closure-slot-ptr-void-fn-word, fat-captureless-closure-ptr-void,
vec-captureless-fat-closure-readback, sf-let-bind-with-inner-call,
fat-shim-void-ptr-arrow-compose, sf-apply-fat-arg-bridge,
vec-typed-fat-closure-readback, hrt-curried-fn-result,
fn-value-fat-normalized-tyvar-params, fn-param-passed-through-fn-value,
fn-with-fn-param-passed-as-value.
P4: closure-env-owns-capture-refused, closure-word-into-void-pointer-slot,
fn-value-fat-normalized-params, fn-value-matrix-ok-rows,
mut-aggregate-captured-by-lambda, option-map-generic-partial,
panic-site-let-bound-partial, panic-site-partial-through-stdlib-hof,
panic-site-through-partial, dead-base-ctor-trap,
generic-closure-return-type-app.
P5: hkt-generic-calls-generic, hkt-generic-none-to-typed-param,
stdlib-hkt-superclass-entails, stdlib-monad-entails-applicative,
hkt-constrained-pure-two-instances, hkt-rank2-forall-pure-two-instances,
hkt-rank2-result-only-pin, constrained-generic-record-lambda-dispatch.
P6: named-let-compound-annotation-result, cps-direct-ascribed-adt-int-bridge,
cps-direct-tail-erasing-ascription, letrec-self-recursive-carrier-vec-return.

So at most 47 of the 60 (P1-P4) are about ownership in function types, and
they want two different things: 36 want an owned argument, 11 want a
view result.

In P2 the consumption is inferred, not written: the trace of
`forall-dict-fmap` shows `method-owns __inst_Functor_fmap_Box: parameter 'c'`,
which makes `poly-fmap__dict_*` `consumed=2`.

## 4. Design options

### (a) Say it in the type: `(fn [^own T] R)`, and a view-result marker

Cost outside the spike:
- representation: no free flag bit. Either widen `arg_flags` (87 macro uses,
  mechanical) or add a `uint32_t own_mask` beside it (matches
  `Binding.own_param_mask`);
- parse `^own` in function types (`elab_types.c:1805-1830`, `1960-1975`) and
  on lambda parameters; copy a defn's `own_param_mask` into its type at the
  four `FA_BORROW` sites in `elab_fns.c`;
- the mask must survive every place a function type is rebuilt (substitution,
  partial application, fat/thin conversion) or be dropped so the check fails
  closed. I did not enumerate those sites.

Cost in `elab_ownsig.c`: indirect path of `walk_call` hands over the masked
arguments; `analyze_fn` seeds a closure's `consumed` from its declared mask;
`consume_param` allows them; the `3501` check becomes a per-flow check
"function's consumed set == the slot type's mask" at each place a function
value enters a typed slot (call argument, constructor field, annotated let,
return). A slot typed by a type variable or a word counts as an empty mask.
Estimate 150-250 lines in the spike plus 80-150 outside.

What it moves in the suite on its own: **nothing**. Fixture and library
signatures are unannotated. It gives the programmer the rewrite the refusal
can ask for. Library signatures would then need decisions:
- `zip/ops` (`stdlib/zip.tur:142-145`): `make-node : (fn [T ^own (Cons T)] T)`
  is natural;
- `list-map`, `list-foldl` (`stdlib/list-typed.tur:178, 223`) call `f` on
  elements they only view: they must stay lent;
- `Functor.fmap` `g : (fn [a] b)`, `Monad.bind` `k : (fn [a] (m b))`
  (`stdlib/typeclass-functor.tur:31`, `typeclass-monad.tur:36-38`): one
  choice binds every instance. `^own a` fits `Option`/`Result`; an instance
  over a shared container could not honour it.

A view result needs a root for the view ("of the function value" or "of
argument i") in the type; that is a second annotation and more of
`walk_call`. Not first-slice material.

### (b) Infer a lambda literal's convention at a known callee's parameter

A subset of (d): only literals, only one hop. Covers none of P1's
record/lens/returned-lambda cases (the lambda reaches an unknown callee `l`
or a struct field) and none of P2 (named functions).

### (c) A second fixed convention

A caller sees only the type, so a second convention with no marker in the type
means changing the one convention for everything. "Arguments owned" would
accept P1-P3 and refuse every library function that applies `f` to elements
it views (`list-map`, `list-foldl`, `vec` iteration). Net loss. Not
recommended.

### (d) Summaries for function-typed parameters

Per (callee, function parameter, argument) one inferred bit: "the callee
hands this argument over at every call of the parameter". It starts false;
it becomes true when some function reaching the parameter consumes that
argument and the callee can give it (fresh or last use) at every call;
every function reaching the parameter is then made to own it (it drops what
it does not keep).

Cost, all in `elab_ownsig.c`, no syntax: a field on `OsFn`; the
`cur_param`/`fn_bind` branch that sets `calls_param` (1686, 1726) decides
handed-over vs lent; the `fnish` branch of the arg loop (1965) links a named
function or literal to the callee's parameter; `analyze_fn` 3187 and
`consume_param` 843 read the linked bit for closures; the `3501` check
refuses only functions with a use that is not linked; `dict_join` needs the
bit per class method slot, joined over instances, like `class_own`.
Estimate 250-400 lines. Covers functions passed directly to known callees
(P2, and hkt-cata once forwarding through a captured copy is handled).
Does not cover values that travel through a record, a returned closure, a
partial application or a function-typed parameter called as a lens
(most of P1, all of P3).

Stays refused under every option: a consuming function that also flows
somewhere the convention is not known (a type-variable slot, a word, inline
C); P4 until a view-result convention exists; P5 and P6 (not this item).

## 5. Smallest first slice

Measurable with `tools/spike/owned-suite.sh`, so it has to be inference:
**(d), one hop -- a named function or lambda written directly as an argument
of a known callee whose only use of that parameter is to call it.** Canonical
test: `c3` should compile and free the vector once.

Estimate: the 10 P2 fixtures are exactly this shape (all ten pass a named
function straight to `use-*` / `at-*` / `r2*-apply`, which call it once with
a fresh value or their own parameter). Up to 2 more from P1 if `bind` is
statically dispatched there. So about 8-12 of the 60, not 47.

What could go unsound:
- a function made consuming that is also used where the convention is the
  old one (stored, returned, passed to an unlinked callee): callee keeps,
  caller frees -- a double free. The rule "every use linked, or refuse" is
  the whole safety argument;
- a callee that hands the parameter on (stores it, captures it, passes it to
  inline C) while the bit says "handed over";
- one summary per generic function shared by all instantiations: one caller
  flipping the bit changes who frees for all callers. A function that reaches
  the parameter unlinked then leaks rather than double-frees, but only if the
  first rule holds;
- library leaves passed as values cannot be made to own; those calls must
  refuse.

Two cheaper slices in the same refusal family, not about function types:
P6 (treat a `letrec`/named-`let` function called only by name as a known
callee; 4 fixtures plus `owned-named-let-*`) and P5 (summarise the library's
`pure` instances; 8 fixtures).

## Could not determine

- Post-fix whole-suite counts. I rechecked only the 74 fixtures, for refusal
  only. Fixtures outside the 74 may have gained these messages; "no refusal"
  is not "passes".
- Whether a rank-2 argument still names its function in the tree the spike
  walks (it may be wrapped by `EX_POLY_WRAP`); the P2 estimate depends on it.
- Whether the callees in P2 can give at every call (`r2e-apply` passes the
  same value twice: `(f x x)`).
- Why the partial application `(vec-get v)` over `(Vec int)` is judged to
  have a tracked result at all (4 fixtures in P4).
- Every site that rebuilds a function type (needed to cost option (a)
  exactly).
- Interaction with CPS-converted (`await`) functions (2 fixtures in P2).


## Appendix: the probes

`a1.tur`:

```turmeric
(defn apply-own [f : (fn [^own (Vec int)] int) v : (Vec int)] : int (f v))
(defn main [] : int
  (println (apply-own (fn [^own v : (Vec int)] : int (vec-len v)) (vec-of 1 2)))
  0)
```

`a2.tur`:

```turmeric
(defn apply-b [f : (fn [^borrow (Vec int)] int) v : (Vec int)] : int (f v))
(defn len [^borrow v : (Vec int)] : int (vec-len v))
(defn len2 [v : (Vec int)] : int (vec-len v))
(defn main [] : int
  (let [v (vec-of 1 2)]
    (println (apply-b len v))
    (println (apply-b len2 v))
    (println (apply-b (fn [^borrow w : (Vec int)] : int (vec-len w)) v))
    (println (apply-b (fn [w : (Vec int)] : int (vec-len w)) v)))
  0)
```

`a3.tur`:

```turmeric
(def ^mut kept : (Vec (Vec int)) (vec-new))
(defn keep [^own v : (Vec int)] : int (do (vec-push! kept v) 1))
(defn apply-p [f : (fn [(Vec int)] int) v : (Vec int)] : int (f v))
(defn apply-b [f : (fn [^borrow (Vec int)] int) v : (Vec int)] : int (f v))
(defn main [] : int
  (let [v (vec-of 1 2)]
    (println (apply-p keep v))
    (println (apply-b keep v))
    (println (vec-len v)))
  0)
```

`b1.tur`:

```turmeric
(defn apply-b [f : (fn [^borrow (Vec int)] int) v : (Vec int)] : int (f v))
(defn len [^borrow v : (Vec int)] : int (vec-len v))
(defn main [] : int
  (let [v (vec-of 1 2)]
    (println (apply-b len v)))
  0)
```

`b2.tur`:

```turmeric
(defn apply-b [f : (fn [^borrow (Vec int)] int) v : (Vec int)] : int (f v))
(defn len2 [v : (Vec int)] : int (vec-len v))
(defn main [] : int
  (let [v (vec-of 1 2)]
    (println (apply-b len2 v)))
  0)
```

`b3.tur`:

```turmeric
(defn apply-b [f : (fn [^borrow (Vec int)] int) v : (Vec int)] : int (f v))
(defn main [] : int
  (let [v (vec-of 1 2)]
    (println (apply-b (fn [^borrow w : (Vec int)] : int (vec-len w)) v)))
  0)
```

`b4.tur`:

```turmeric
(defn apply-b [f : (fn [^borrow (Vec int)] int) v : (Vec int)] : int (f v))
(defn main [] : int
  (let [v (vec-of 1 2)]
    (println (apply-b (fn [w : (Vec int)] : int (vec-len w)) v)))
  0)
```

`b5.tur`:

```turmeric
(defn apply-p [f : (fn [(Vec int)] int) v : (Vec int)] : int (f v))
(defn len [^borrow v : (Vec int)] : int (vec-len v))
(defn main [] : int
  (let [v (vec-of 1 2)]
    (println (apply-p len v)))
  0)
```

`b6.tur`:

```turmeric
(def ^mut kept : (Vec (Vec int)) (vec-new))
(defn keep [^own v : (Vec int)] : int (do (vec-push! kept v) 1))
(defn apply-p [f : (fn [(Vec int)] int) v : (Vec int)] : int (f v))
(defn main [] : int
  (let [v (vec-of 1 2)]
    (println (apply-p keep v))
    (println (vec-len v)))
  0)
```

`b7.tur`:

```turmeric
(defn apply-own [f : (fn [^own (Vec int)] int) v : (Vec int)] : int (f v 3))
(defn main [] : int 0)
```

`c1.tur`:

```turmeric
(defstruct Box [v : (Vec int)])
(defn apply1 [f : (fn [(Vec int)] Box) v : (Vec int)] : Box (f v))
(defn main [] : int
  (let [b (apply1 (fn [^own x : (Vec int)] : Box (Box x)) (vec-of 1 2 3))]
    (println (vec-len (.v b)))
    0))
```

`c2.tur`:

```turmeric
(defn main [] : int
  (let [f (fn [^own x : (Vec int)] : int (vec-len x))]
    (println (f (vec-of 1 2 3)))
    0))
```

`c3.tur`:

```turmeric
(defstruct Box [v : (Vec int)])
(defn wrap [^own x : (Vec int)] : Box (Box x))
(defn apply1 [f : (fn [(Vec int)] Box) ^own v : (Vec int)] : Box (f v))
(defn main [] : int
  (let [b (apply1 wrap (vec-of 1 2 3))]
    (println (vec-len (.v b)))
    0))
```
