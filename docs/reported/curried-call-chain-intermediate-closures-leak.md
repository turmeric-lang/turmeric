# The closures a chained call on a curried function makes are never freed

**Severity: low (leak, two closures a chain).** Compiled path. Filed
2026-12-25, measured while resolving
[handle-yielding-curried-fn-value-called-as-code](../archive/handle-yielding-curried-fn-value-called-as-code.md);
the same before and after that change.

## Repro

```turmeric
(defn adder [a : int] : (fn [int] int)
  (fn [b : int] : int (+ a b)))
(defn curried [k : int] : (fn [int] (fn [int] int))
  (fn [a : int] : (fn [int] int)
    (fn [b : int] : int (+ a b k))))
(defn loop1 [n : int acc : int] : int
  (if (= n 0) acc (loop1 (- n 1) ((adder acc) n))))
(defn loop3 [n : int acc : int] : int
  (if (= n 0) acc (loop3 (- n 1) (((curried 0) acc) n))))
(defn main [] : int
  (println (loop1 100 0))
  (println (loop3 100 0))
  0)
```

Built with `TUR_CC_FLAGS="-fsanitize=address,undefined -g"` and run with
`ASAN_OPTIONS=detect_leaks=1 LSAN_OPTIONS=use_stacks=0:use_registers=0`:

```
SUMMARY: AddressSanitizer: 5600 byte(s) leaked in 200 allocation(s).
```

All 200 are `loop3`'s: two a turn, the env of `curried`'s lambda (24 B) and
the env of the lambda that one returns (32 B). `loop1`, one level, leaks
nothing: the closure `(adder acc)` makes is freed after the call.

The same two closures leak when the chain is spread over a `let`
(`(let [f (curried 0) g (f acc)] (g n))`), and when the function is reached
through a parameter (`(defn fold [f : (fn [int] (fn [int] int)) ..] ..
((f acc) n) ..)`: the inner closure each turn, and the argument's own once).

## Root cause (not traced)

A call head that is itself a call is bound to a temporary
(`elab_call_head_expr_inner`, `src/compiler/elab_call.c`), and the one-level
case frees that temporary's closure after the call. Whatever makes that
decision does not fire when the head's own head is a call, or when the
closure came from a call through a closure value rather than a named
function.

## Fix directions

Find the one-level free (the fresh-closure release on a call-head temporary)
and see which test declines the nested head: the callee of `((curried 0) acc)`
is a closure value, not a function stamped `returns_fresh_closure`. A lambda
whose body is a capturing lambda returns a fresh closure as much as a defn
does.

## Looked at again 2026-12-25 (not fixed)

The release of a call-head temporary's closure is decided by
`let_binding_env_freeable` (`src/compiler/emit_expr.c`), from the callee's
`returns_fresh_closure` stamp. That function and the rules round it are
being rewritten by the ownership-signature work, so this is left for it: the
missing fact here -- "a call through a closure value returns a fresh
closure" -- is a signature on a function VALUE, which is what that work
adds.

Since the same day a function result a GENERIC returns from a thin leaf (a
named function, a captureless lambda) is a static box and is not part of
this leak; the envs of capturing lambdas still are.
