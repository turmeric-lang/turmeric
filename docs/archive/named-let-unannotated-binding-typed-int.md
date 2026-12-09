# named-let-unannotated-binding-typed-int

Severity: medium (false refusal of ordinary loops: a named let over a float,
struct, cstr or bool loop variable, or one returning a float or a struct, did
not compile). Resolved 2026-12-06.

Found while probing realistic programs under owned-containers-plan P5. This
bug does not depend on the flag.

## Repro

```turmeric
(defstruct P [x : int y : int])

(defn fl [n : int] : float
  (let loop [x 7.1 i 0]
    (if (= i n) x (loop (* x 2.0) (+ i 1)))))
;; was: error: loop arg 1 expected int, got float

(defn sp [n : int] : P
  (let loop [p : P (P 1 2) i : int 0]
    (if (= i n) p (loop (P (+ (.x p) (.y p)) (.y p)) (+ i 1)))))
;; was: if branches differ, then=P else=int -- even fully annotated
```

## Causes

A named let desugars to `(letrec [loop (fn [params] body)] (loop inits...))`.
The desugaring lost the types at two points:

1. **The bindings.** An unannotated `fn` parameter takes the carrier default,
   int. Nothing tied the parameter to the initial value the loop is first
   called with.
2. **The result.** letrec's forward placeholder for `loop` has an int result
   unless the lambda is annotated. The base compiler pushes no scalar
   declared return on `expected_type`, so a float result was never
   propagated. A struct result met the int placeholder in the `if`'s other
   arm.

## Fix

The fix is in `elab_named_let` and `elab_letrec` (`src/compiler/elab_forms.c`)
and in `elab_fn_impl` (`elab_fns.c`).

**Unannotated bindings** are typed from their initial values before the
desugared form is elaborated:

- A symbol takes the type it has in scope.
- Any other init is elaborated once, into a placeholder local `__nl_init_N`.
  That local is then the call's argument, so the init still runs exactly
  once.

A closed float, cstr, bool, ADT or applied type reaches both the lambda's
parameter (`nl_param_types`) and letrec's placeholder (`arg_kinds`,
`arg_full_types`).

**The loop's result** comes from one of these, in order:

1. The enclosing expected type.
2. A tail position of the body: a loop variable whose type is known, or a
   literal (`nl_peek_result`). Only `if` and `do` are descended into.

The result reaches letrec's placeholder as a scalar `ret_kind` or a full
result type (`nl_ret_type`).

**An open initial value** -- `(map-new)` is `(Map K V)` -- cannot type the
binding. It keeps int as before. When the loop then fails, a help line says
to annotate it with concrete element types, e.g. `m : (Map int int)`.
Annotating it `(Map K V)` would not pin it.

## Fixtures

- `named-let-typed-from-inits` (both engines) -- float, struct, cstr and bool
  loop variables, a float from a let-bound local, and an annotated int.
- `named-let-typed-result` (both engines) -- float and struct results, with
  and without annotations, and a loop used as a let init.
- `errors/named-let-open-container-init` -- the help line for an open
  container init.

## Follow-up (2026-12-06)

- **A compound or struct annotation** -- `p : P`, `v : (Vec int)`,
  `m : (Map int int)` -- now types the loop variable for the result as well.
  Before, only a keyword annotation (`: int`, `: float`) reached
  `nl_peek_result`, so a loop that returned its `(Vec int)` accumulator
  failed with "if branches have mismatched types". The annotation is parsed
  quietly (`diag_push_capture`); one that does not parse leaves the slot as
  before. Fixture: `named-let-compound-annotation-result` (both engines).
- **An open local as the init** -- `(let [m0 (map-new)] (let loop [m m0] ..))`
  -- gets the same help line as an open init written in place. The help also
  fires when the loop's elaboration reported errors but still returned a
  node; it compares the error state before and after. Fixture:
  `errors/named-let-open-symbol-init`.
