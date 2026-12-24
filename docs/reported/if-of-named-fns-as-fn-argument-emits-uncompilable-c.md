# An `if` or `match` of two named functions, passed for a function-typed parameter, emits C that does not compile

**Status: open (2026-12-24).** Found while writing the examples for
`tur explain TUR-E0724 order`
([owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md),
step 7). No flag is needed.

**Severity:** medium (a valid program fails to build, with a C compiler
error and no Turmeric diagnostic). The interpreter runs it.

## Repro

```turmeric
(defn add10 [x : int] : int (+ x 10))
(defn add1 [x : int] : int (+ x 1))
(defn apply1 [f : (fn [int] int) n : int] : int
  (f n))
(defn run [big : bool] : int
  (apply1 (if big add10 add1) 2))
(defn main [] : int
  (println (run true))
  0)
```

`tur build`:

```text
error: incompatible type for argument 1 of 'apply1'
        return apply1((void *)(intptr_t)(__t204), INT64_C(2));
note: expected 'tur_poly_fn_t' but argument is of type 'void *'
```

`tur --interpret` prints `12`. The same with a `match` in place of the
`if` (`(match (some 1) (Some v) add10 (None) add1)`).

What does build:

- `(apply1 add10 2)`: a named function as the argument itself;
- `(let [f (if big add10 add1)] (apply1 f 2))`: the join bound first (it
  leaks a box under LeakSanitizer, which is a separate matter);
- an `if` whose arms are lambdas that capture.

## Cause

Likely `elab_fn_join_to_fat` (`src/compiler/elab_call.c:1446`). It leaves
a join whose arms are all plain named functions alone ("thin arms join to
a thin fn, which every consumer reads correctly", line 1459). The
argument of a function-typed parameter is a consumer that does not: the
call site wraps a named function for a `tur_poly_fn_t` parameter only
when the argument is the name itself (`args[i]->kind == EX_VAR`, around
line 14146), so the thin join reaches the parameter as a bare pointer.

Next to the archived
[fn-value-through-if-or-match-loses-its-representation](../archive/fn-value-through-if-or-match-loses-its-representation.md),
which fixed the joins whose arms differ in representation.

## Fix directions

1. At the call site, convert a thin function value of any form for a
   `tur_poly_fn_t` parameter, not only a name.
2. Or have the join box thin arms when its reader is an argument.
