# owned-place-alias-read-held-across-take

Severity: high (heap use after free under `--enable=owned-containers`, no
diagnostic). Found and resolved 2026-12-06. Not new: it is there with `^mut`
too, and was there before a global without `^mut` became a place
([owned-non-mut-global-container-elements-untracked](owned-non-mut-global-container-elements-untracked.md)).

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

## Resolution

- `ov_alias_root` (`src/compiler/elab_owned.c`) follows an expression to the
  global it may name: through typed identities, field reads, the `let`
  locals bound to one (their `owned_init`, as `ov_held_path` follows them)
  and a getter. A getter is a function without parameters whose value is a
  container place on every path, `owned_returns_cplace` (set beside
  `owned_returns_place` in `elab_owned_check_reads`, through `if`, `let` and
  `do`, and through another getter).
- `ov_alias_cplace` is `ov_counted_place` through those aliases. A read
  whose container names a place that way -- a `let`-bound read
  (`ov_check_let_read`), a match on a node element
  (`ov_check_node_match_read`), and a read lent to a call
  (`ov_lent_read_ok`) -- is checked against the place's takes
  (`ov_alias_read_check`), after the local walk it already had, so a read
  the local walk refuses is reported once.
- On the take side, `ov_order_is_place` and `ov_takes_place_of` resolve a
  rename bound outside the walk and a getter's call the same way.
- A getter defined after the function reading through it has no facts when
  that function is checked. The read is recorded with its container
  expression and resolved with the other deferred place reads
  (`elab_owned_resolve_deferred_reads`), once every fact is in.

Reads through an alias stay what they were for everything else: counted reads
(the `set!` and discard parking) still name the global itself, and a `let` of
the global or a getter returning it is still a keep, so a `^mut` place kept
and freed through is refused and one without `^mut` leaks what its discards
replace.

Fixtures:

- `errors/owned-place-alias-read-held-across-take`: the five shapes of the
  table, plus a getter defined after its caller.
- `owned-place-alias-read` (`requires.leak-check`): reads through renames,
  a getter and a getter of a getter, with takes through a rename and a getter
  outside the reads' scopes.
