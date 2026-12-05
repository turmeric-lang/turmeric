# A closure in a `Some` a function returns is never dropped by its caller

**RESOLVED 2026-12-05:** a sum a function builds over fresh closures is owned
by its caller -- matched in place, bound by a `let`, or a fn-value join as the
payload; see Resolution below.

**Severity: low (leak, 24 B per call).** A function returns
`(Some <capturing lambda>)`, and the caller matches the result in place and
only calls the closure. The closure's env is never freed.

Found 2026-11-28 while leak-checking
[fn-value-through-if-or-match-loses-its-representation](../archive/fn-value-through-if-or-match-loses-its-representation.md).
It reproduces on `main` at `5aebfd41` with the same numbers.
[sum-closure-payload-never-dropped](../reported/sum-closure-payload-never-dropped.md)
covers a `Some` held in a local, and lists "return the Option" only as a
shape the callee must keep. This is the other side: the caller that receives
the Option.

## Repro

```turmeric
(defn mk-some [k : int] : (Option (fn [int] int)) (Some (fn [x : int] : int (+ x k))))
(defn turn [k : int] : int
  (match (mk-some k) (Some h) (h 10) (None) 0))
(defn run [i : int n : int acc : int] : int
  (if (= i n) acc (run (+ i 1) n (+ acc (turn i)))))
(defn main [] : int (println (run 0 50 0)) 0)
```

It prints `1725`. Under ASan with `detect_leaks=1` it reports
`1200 byte(s) leaked in 50 allocation(s)`: the closure env allocated in
`mk-some`. `(let [o (mk-some k)] (match o ...))` leaks the same way. On this
branch, a function returning a fn-value join in a `Some`,
`(Some (if c f a2))`, leaks the join's box the same way too.

## Root cause

The sum-payload drop (`let_binding_sum_closure_freeable`,
`src/compiler/emit_expr.c`) recognises a fresh payload in two ways: a
constructor over a closure written right there, or a call whose callee's whole
body is a constructor over its one parameter (`call_wraps_sole_arg_in_ctor`,
the stdlib `some` / `ok` / `err` shape). `mk-some` builds the closure itself,
so neither matches. A `match` on the call written in place has no let to hang
the drop on either. `match_scrut_owns_carrier_cell` frees a fresh carrier
cell there, but not a closure payload.

## Fix directions

- Infer "returns a sum whose payload is a fresh closure" for a function whose
  tail constructs one over a capturing lambda, as `returns_fresh_closure` is
  inferred for a bare lambda (`elab_fns.c`), under the same capture and result
  gates.
- Accept such a call in `let_binding_sum_closure_freeable`, and give a
  `match` on it, written in place, the live arm's drop when every arm only
  invokes its binder (`closure_binding_escapes`).

## Resolution

Fixed 2026-12-05 as the fix directions said, on every build (no flag):

- `fn_returns_fresh_sum_closure` (`src/compiler/emit_expr.c`, memoized per
  FnDef in `sumcl_fresh`) answers whether every value a function returns is
  a sum it builds right there: a constructor whose closure fields are each a
  closure literal the let-drop accepts (`sum_payload_closure_literal_ok`) or
  a fn-value join it owns (`sum_payload_join_ok`), a nullary constructor, a
  `some`-shaped wrapper of one, or a call of another such function -- through
  `do` / `let` bodies and `if` / `match` arms. The body names no inline C, has
  no early `return`, and cannot suspend (a continuation resumed twice would
  hand the one closure to two owners).
  `let_binding_sum_closure_freeable` accepts such a call as the init, and a
  constructor of several fields written in place, `(Key (fn ...) k)`.
- A `match` written in place on a call of a user function returning a by-value
  sum of closures binds the scrutinee to a `let` of its own
  (`elab_hoist_closure_sum_scrutinee`, `src/compiler/elab_owned.c`), so the
  same drop applies; the arms are asked as for a named local
  (`closure_binding_escapes`).
- The CPS half: such a call is delegated as a raw let of the call itself,
  which `cps_bind_let_init` (`src/passes/cps_ir.c`) now names to the emitter as
  it names a constructor's, so a self tail call in an arm reaps the closure
  at the entry boundary.

Two neighbours closed with it. A non-generic `defdata` of closures,
`(On (fn [int] int)) (Off)`, was invisible to the drop walk
(`sum_closure_payload_walk_fmt` read only type applications), so even
`(let [o (On (fn ...))] ...)` leaked; it reads the def itself now. And a sum
built over a closure local of the same `let`, `(let [f (fn ...) o (On f)] ...)`,
is dropped when no other binding or the body lets `f` out
(`sum_payload_sibling_closure`).

Pinned by `tests/fixtures/sum-closure-payload-fresh-call-dropped`
(leak-checked: in place, let-bound through a wrapper, a two-field
constructor, a defdata local, over a sibling, a 1000-turn CPS loop, a join;
the report's repro is its first line) and
`tests/fixtures/sum-closure-payload-fresh-call-kept` (shapes that keep the
closure: an arm that stores or returns it, a storing callee, the sum
returned, an alias, a closure over the caller's, a sibling a lambda keeps).
Under `--enable=owned-containers`, a take of a container's sum of closures
(`vec-pop!`, `mutmap-take!`) is a fresh source too:
`tests/fixtures/owned-closure-sum-take-dropped`.
