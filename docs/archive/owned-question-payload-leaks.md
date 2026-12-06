# owned-question-payload-leaks

Severity: medium (a leak under `--enable=owned-containers` on every call that
unwraps a container with `?`; no use after free). Found and resolved
2026-12-06.

`(? (parse cs))` over a typed `(Result (Vec int) E)` or `(Option (Vec int))`
unwrapped a fresh container that nobody freed: not the local it was bound to,
not the reader it was passed to.

## Repro

```turmeric
(defn parse [n : int] : (Result (Vec int) int)
  (let [out : (Vec int) (vec-new)]
    (vec-push! out n)
    (Ok out)))

(defn total [n : int] : (Result int int)
  (let [ds (? (parse n))]
    (Ok (vec-len ds))))

(defn main [] : int
  (match (total 3)
    (Ok v)  (println v)
    (Err e) (println e))
  0)
```

Under `--enable=owned-containers` this printed `1` and LeakSanitizer reported
the vector. The same `parse` taken apart with a `match` did not leak.

## Cause

`elab_question` (`src/compiler/elab_forms.c`) lowered a typed operand to

```turmeric no-check
(let [__q expr]
  (if (err? __q) (return (Err (err-val __q))) (ok-val __q)))
```

The owned pass reads `(ok-val __q)` as a borrowed read of the local `__q`,
so `ds` holds a borrow and owns nothing. `__q` itself is a Result local
whose payload is read and then left to it, a shape that local drops did not
cover (the hand-written `if` / `ok-val` form still leaks; see below). So
nothing dropped the payload.

## Resolution

A typed operand lowers to a `match` whose arm binds the payload:

```turmeric no-check
(match expr
  (Ok __qv)  __qv
  (Err __qe) (return (Err __qe)))
```

and `(Some __qv) __qv (None) (return (None))` for an `Option`. A match arm
that binds the scrutinee's container and yields it is already a hand-out
(`ov_fresh` on EX_MATCH, `ov_arm_value_fresh`), so the receiver owns the
payload: a let-bound local drops it at scope exit, a reader's argument is
freed after the call, and a re-wrapped `(Ok (? ..))` hands it on. The `match`
is plain Turmeric, so `--interpret` and the CPS backend take it unchanged.

Fixture: `owned-question-payload` (`requires.leak-check`): a let-bound
payload, the payload straight into a reader, re-wrapped and returned, two `?`
in one `let` with the second failing, `Option`, a loop, an effect-performing
function, and an `if` operand
([question-op-on-compound-operand-refused](question-op-on-compound-operand-refused.md)).

## Still open

The hand-written form, `(let [r (parse cs) ds (if (err? r) (return ..)
(ok-val r))] ..)`, still leaks the payload: `ok-val` of a Result local is a
borrowed read, and the local is not dropped after it. A safe leak; write it
as a `match` or with `?`.
