# A function parameter called while a read of a container parameter is held

**Severity: high (heap use after free, no diagnostic), under
`--enable=owned-containers` only.** A function holds a read of an element of a
container parameter and calls a function-valued parameter before its last use
of the read. The caller passes a lambda that replaces that element. The
replace frees the element, and the read is used after the free.

Found 2026-12-04 while closing owned-containers-plan P5's held-read holes
(deep drops through callees, lambdas called while a read is held). It
reproduces at `ff798fcd` and after that work.

## Repro

```turmeric
(defn run [vs : (Vec (Vec int)) f : (fn [] int)] : int
  (let [x (vec-get vs 0)]
    (f)
    (vec-len x)))
(defn go [k : int] : int
  (let [v (vec-of (vec-of 1 2))]
    (run v (fn [] : int (do (vec-set! v 0 (vec-of 9)) 0)))))
(defn main [] : int (do (println (go 1)) 0))
```

`tur --enable=owned-containers build` accepts it. Under ASan the run reports
`heap-use-after-free` in the emitted `vec-len` (`vec_hylen`), called from
`run`; the block was freed by the owned drop (`tur_hyowned_hydrop_hyword`) in
the lambda's `vec-set!`.

## Root cause

R2, the held-read check (`ov_check_let_read`, `src/compiler/elab_owned.c`),
asks of every call between the read and its last use whether it may drop an
element of the read's container. A direct call answers from the callee's
facts (`owned_vec_keeps_elems_mask`, `owned_deep_drops_mask`), and a call
through a `let`-bound lambda answers from what the lambda captures
(`ov_lam_call_drops`). A call through a function-valued *parameter* answers
"no": inside `run` nothing says what `f` is, and its caller is not visible.

Refusing every call through a function parameter while a read is held would
be sound but refuses the higher-order Vec functions (`vec-each`, folds) and
every callback-taking API, which is the wrong trade.

## Fix directions

- A caller-side fact. Infer, per function, which function parameters it
  calls while it holds or lends a read of which container parameters (a
  bitmask pair, as `owned_vec_keeps_elems_mask` is). At a call site, refuse
  handing that container together with a lambda that may drop its elements
  (it captures the container, or a global the container is, and its body
  drops through it -- the `ov_lam_captures` / `ov_deep_drops_param` walk).
  A named function passed as the callback answers from its own deep-drops
  facts.
- Cheaper and coarser: refuse the call site when the same container is both
  an argument and captured by a lambda argument that drops through it,
  without the callee fact. That refuses `vec-each` over a container whose
  callback replaces its elements, which is probably a fair refusal anyway.

## Resolution (2026-12-04)

**RESOLVED** with the first fix direction, a caller-side fact. While R2
checks a read of an element of a container parameter -- held across a `let`
body, or lent to a call -- it notes what the function calls before the
read's last use: the function parameters it calls (`owned_held_callp`,
against the container parameters `owned_held_readp`) and the global places
it may take an element out of (`owned_held_takes`). A wrapper that hands
both on inherits the callee's facts (propagated to a fixed point).

Once every function's facts are final (`ov_held_calls_resolve`, run from
`elab_owned_resolve_deferred_reads`), each static call is checked:

- a function value handed beside that container is refused (TUR-E0720) when
  it may drop, replace or take one of its elements -- a lambda that captures
  the container and drops through it, or the same through a global the
  container is;
- a global handed as the container is refused when the callee (or a
  callback it calls under the read) may take an element out of that global.
  A take hands its element to the taker, which now frees it, so that was
  the same use after free one step removed. A replace of the global
  (`vec-set!`) while it is lent is parked and stays safe.

A callback that only reads, one that drops through another container, one
lent the element itself, and a walk such as `vec-each` stay accepted.
Pinned by `errors/owned-callback-drops-under-held-read`,
`errors/owned-callback-drops-under-lent-read`,
`errors/owned-callback-drops-through-wrapper`,
`errors/owned-global-lent-taken-by-callee`,
`errors/owned-global-lent-beside-taking-callback` and
`owned-callbacks-beside-read-containers` (leak-checked).
