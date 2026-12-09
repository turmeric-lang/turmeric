# owned-ok-val-of-result-leaks

Severity: medium (leaks under `--enable=owned-containers`, plus one false
TUR-E0719; no use after free). Found and resolved 2026-12-06.

Under `--enable=owned-containers`, a container read out of a typed `Result`
or `Option` with `ok-val`, `err-val` or `unwrap` leaked in three ways, and
one push was refused.

## Repro

```turmeric
(defn parse [n : int] : (Result (Vec int) int)
  (if (< n 0) (Err n) (Ok (vec-of n))))

(defn maybe [n : int] : (Option (Vec int))
  (if (< n 0) (None) (Some (vec-of n))))

;; 1. the hand-written `?`: leaked the vector
(defn first-or [n : int] : int
  (let [r  (parse n)
        ds (if (err? r) (return -1) (ok-val r))]
    (vec-get ds 0)))

;; 2. a read of a Result local: leaked the vector
(defn twice [n : int] : int
  (let [r (parse n)]
    (+ (vec-len (ok-val r)) (vec-len (ok-val r)))))

;; 3. the payload of a fresh Result handed out: leaked the vector
(defn load-vec [n : int] : (Vec int)
  (ok-val (parse n)))

(defn main [] : int
  (println (first-or 3))
  (println (twice 3))
  (println (vec-len (load-vec 3)))
  ;; 4. TUR-E0719: "argument 2 of 'vec-push!' is `^own` ... not a container
  ;;    known to be fresh"
  (let [acc : (Vec (Vec int)) (vec-new)]
    (vec-push! acc (unwrap (maybe 3)))
    (println (vec-len acc)))
  0)
```

The same programs written with `match`, or with `?`
([owned-question-payload-leaks](owned-question-payload-leaks.md)), freed
everything.

## Cause

`ok-val`, `err-val` and `unwrap` are generic: `(match r (Ok v) v (Err _)
(default-of A))`. The owned pass knew they keep nothing of their parameter
and may hand back its payload (`owned_vec_returns_param_mask`), but used that
fact only for a container argument or an optional container (`(Option C)`).
Two gaps followed (`src/compiler/elab_owned.c`):

- **A carrier sum argument (`(Result C E)` by value) counted as kept.** For
  `(ok-val r)` on a Result local, `ov_callee_lends_or_returns_arg` did not
  cover the argument, so `r` was never dropped (shapes 1 and 2). A local bound
  to an `if` whose value is that call was not an alias of `r` either.
- **A call of one of them was never fresh.** The fact that makes a call fresh
  when its arguments are, `owned_vec_returns_fresh_or_param`, is computed only
  for a function whose result type is a container, and these return a type
  variable. So the payload of a fresh sum was nobody's (shape 3), and an
  owner refused it (shape 4).

## Resolution

- `ov_callee_lends_or_returns_arg` covers a carrier sum argument
  (`ov_csum_local_type`) as it covers an optional container. The fresh
  argument hoists (`elab_owned_returns_arg_hoist`, `ov_nested_fresh_arg`)
  bind such an argument to a local that frees the whole sum.
- `ov_cond_alias`: a local bound to an `if` whose branches either leave
  (`return`, a panic) or are the handle (or a call that may hand it back) is
  an alias of the handle, in the scope walk (`ov_ok`) and for later bindings
  of the same `let` (`ov_scope_walk`). So `r` is dropped once `ds` is done with
  it, and kept when `ds` escapes.
- A new per-function fact, `owned_returns_payload_mask`: a function returning
  a type variable whose every value is the payload a `match` on parameter i
  binds, a `(default-of A)`, or one that leaves, and that keeps nothing of
  that parameter. `ov_fresh` takes a call of one, over a fresh optional
  container or carrier sum, as a fresh container: its drop frees the payload,
  and for the zero value (`ok-val` of an `Err`) frees nothing, since a drop
  skips a null container.

Fixture: `owned-ok-val-of-result` (`requires.leak-check`): the hand-written
`?`, two reads with `ok?`/`err?` guards on a `(Result (Vec int) (Vec int))`,
a `match` after the read, a loop, the payload moved into a struct and
captured by a lambda, and the payload of a fresh `Result` / `Option`
returned, pushed into an owner and read in place.

## The take of a local's payload

`(when (some? o) (vec-push! out (unwrap o)))`, with `o` a local
`(Option (Vec int))`, was a false TUR-E0719 after the fix above, and the
guarded `ok-val` / `err-val` forms were too. Pushing the local `o` itself on
one path, `(when c (vec-push! opts o))`, compiled but leaked `o` on the other
path.

- R1 reads `(unwrap o)` over a local optional container or carrier sum, as an
  owned argument, as the take of its payload: a move of `o`
  (`ov_payload_take_var`). Then a later use of `o` is TUR-E0005, and so is a
  take inside a loop or by a lambda.
- An optional container or carrier sum local moved on some paths is dropped
  on the others, as a container local is (`ov_move_handoff`, with the sum's
  own free from `ov_sum_local_drop_call`). A take inside a constructor
  argument, `(Box (unwrap o) n)`, counts as the statement's move.

Fixture: `owned-payload-take-on-a-path` (`requires.leak-check`): a guarded
`unwrap` in a loop, guarded `ok-val`, `ok-val` on one branch and `err-val` on
the other, the payload pushed inside a constructor and set into a
`MutableMap`, two takes on two paths, and the local itself moved on one path.

While probing this, a local bound to a branch that may pick a parameter turned
out to be a use after free:
[owned-local-bound-to-branch-moved-uaf](owned-local-bound-to-branch-moved-uaf.md).

## A sum local handed out on one path

A `Result` or `Option` local handed to the function's value on some paths
only leaked. That covered `(when (ok? r) (return r))`, the same `return`
inside a loop, `(if (ok? r) r (Err "none"))`, and
`(if (some? o) (unwrap o) (vec-new))`. The caller leaked it too: the function
was not known to return a fresh value, so a `match` on its result freed
nothing.

- The scope drop of an optional container or carrier sum local takes a
  `return` of it as a hand-off, as a deep sum's does (`ov_ret_hands`,
  `return_.owned_hands`). Before this change the `return` freed what it
  returned: the emitter skipped only a drop shaped as a call, and a sum's
  drop is a `match` (`drop_glue_handed_by_return`, `src/compiler/emit_core.c`).
- A branch that is the local, or `(unwrap o)` of an `(Option C)` local
  (whose payload is the local's own word: `ov_payload_hand_leaf`), hands it
  on. The other branches drop it (`ov_cond_handoff`). The local is marked
  `owned_sum_handoff`.
- A function whose `return`s and value leaves are such hand-offs returns a
  fresh value (`ov_rets_sum_fresh`, `ov_let_leaves_fresh`,
  `ov_let_leaves_yield_fresh`), so its caller owns the result.

Fixture: `owned-sum-local-returned-on-a-path` (`requires.leak-check`).

## A payload returned from a loop

Two shapes from a tokenizer that returns `(Result (Vec int) cstr)` still
leaked:

```turmeric
;; 1. the payload of a Result local, re-wrapped and returned in a loop:
;;    the caller leaked the vector
(defn first-good [ss : (Vec cstr)] : (Option (Vec int))
  (let [^mut i 0]
    (while (< i (vec-len ss))
      (let [r (tokenize (vec-get ss i))]
        (when (ok? r) (return (Some (ok-val r)))))
      (set! i (+ i 1)))
    (None)))

;; 2. an early `return` that leaves without `out`, which a branch of the
;;    value hands on: `out` leaked on the early return
(defn tokenize [s : cstr] : (Result (Vec int) cstr)
  (let [out : (Vec int) (vec-new)
        ^mut i          0]
    (while (< i (cstr-len s))
      (when (= (cstr-nth s i) 120) (return (Err "bad char")))
      (vec-push! out (cstr-nth s i))
      (set! i (+ i 1)))
    (if (= (vec-len out) 0) (Err "empty") (Ok out))))
```

- A `return` of `(ok-val r)`, `(unwrap o)` or `(err-val r)` of the sum local,
  bare or as a constructor argument, hands the payload on
  (`ov_ret_payload_of_v`, read by `ov_ret_hands`), and such a `return` is
  fresh (`ov_fresh`, through `return_.owned_hands`). For `(ok-val r)` of an
  `Err` the other payload stays behind: a leak, never a free of what the value
  holds.
- A container local that some branches of the value hand on and others drop
  (`ov_cond_handoff`) is also dropped at each `return` that leaves without it
  (`ov_ret_drops_visit`).

Fixture: `owned-sum-payload-returned-from-a-loop` (`requires.leak-check`).

## Still open

These still leak, safely:

- **Payload of a Result local handed out of the function.**
  `(let [r (parse n) ds (ok-val r)] ds)` keeps `r` undropped, because `ds`
  escapes, and the function's value is not known to be fresh. The same with
  `match` (`ds (match r (Ok v) v ..)`) is a hand-out and does not leak.
- **A branch that is a fresh container beside a branch that reads `r`.**
  `(if (ok? r) (ok-val r) (vec-new))` leaks the fresh one. `(ok-val r)` of an
  `Err` would leave the `Err` payload behind, so it is not a hand-off the way
  `(unwrap o)` of an `Option` is.
- **`unwrap-or` with a fresh default.** `(unwrap-or (maybe n) (vec-new))`
  leaks whichever of the two it does not return. Its value is the payload or
  its other parameter, a fact no inference records yet.
- **A nested sum.** `(ok-val (ok-val (wrap n)))`: the inner call's value is a
  sum, not a container.
