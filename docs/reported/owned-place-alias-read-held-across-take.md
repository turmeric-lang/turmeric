# owned-place-alias-read-held-across-take

Severity: high (heap use after free under `--enable=owned-containers`, no
diagnostic). Found 2026-12-06. Not new: it is there with `^mut` too, and was
there before a global without `^mut` became a place
([owned-non-mut-global-container-elements-untracked](../archive/owned-non-mut-global-container-elements-untracked.md)).

A read of a global place's element, held across a take out of that global,
is refused when both name the global directly. It is missed when either side
reaches the global through a `let` rename of it, or through a getter:

```turmeric
(def ^mut gv : (Vec (Vec int)) (vec-new))
(defn get-g [] : (Vec (Vec int)) gv)

(defn main [] : int
  (vec-push! gv (vec-of 1 2))
  (vec-push! gv (vec-of 3))
  (let [a gv]                       ; or (let [a (get-g)] ...)
    (let [e (vec-get a 1)]
      (vec-pop! gv)                 ; frees what `e` borrows
      (println (vec-len e))))       ; heap-use-after-free
  0)
```

Missed the same way:

| Read | Take |
| --- | --- |
| `(vec-get a 1)`, `a` bound to `gv` | `(vec-pop! gv)` |
| `(vec-get a 1)`, `a` bound to `(get-g)` | `(vec-pop! gv)`, or a callee that pops `(get-g)` |
| `(vec-get gv 1)` | `(vec-pop! a)`, `a` bound to `gv` |
| `(vec-get gv 1)` | `(vec-pop! (get-g))`, or a callee that does |
| `(f (vec-get (get-g) 1))` | `f` pops `gv` |

Refused already: `(let [e (vec-get (get-g) 1)] (vec-pop! gv) e)`, whose
container the order walk cannot name, so it counts any drop operation; and a
callee that pops a `let` rename of the global (`ov_takes_place_of` follows
the walk's own aliases).

## Cause

A read is checked against takes of a place when its container *is* the place
by name (`ov_counted_place`, `ov_order_is_place`, `ov_takes_place_of`,
`src/compiler/elab_owned.c`). A `let` rename of the global is a different
binding, and a getter's call is a call. The order walk over the read then
treats `a` as a local container of its own, which `(vec-pop! gv)` does not
touch.

A `set!` or a discard (`vec-set!`) of the global is not affected: a `let` of
the global or a getter returning it is a keep, and a `^mut` place that is
both kept and freed through is refused (a place without `^mut` frees
nothing then).

## Fix direction

One resolver from an expression to the place it may name -- through `let`
renames (`Binding.owned_init`) and a zero-argument getter whose value is the
place (a container-place analogue of `owned_returns_place`) -- used by the
three lookups above. A getter whose facts are not in yet when its caller is
checked (defined after it) needs the deferred check
(`elab_owned_resolve_deferred_reads`), or is taken as possibly any place.

Probes: a `let` rename and a getter, each on the read side and on the take
side, with the take direct or in a callee (the table above).
