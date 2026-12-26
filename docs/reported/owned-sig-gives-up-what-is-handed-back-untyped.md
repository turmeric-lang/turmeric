# owned-sig gives up a value handed back through a typeclass method or as a bare pointer: silent leaks, and one owned program no longer clean

> Status: open. Written 2026-12-26 with the fix that made these leaks
> out of uses of freed memory ("Step 8, nineteenth and twentieth parts"
> of
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).
> `--enable=owned-sig` only.

**Severity: low** (a leak under an experimental flag, never a memory
error; never more bytes than with no flag).

Two shapes where the pass cannot see a value come back out of a call,
so the caller gives the argument up and nobody frees it:

```turmeric
(defclass Tag [t]
  (tagf [w : t f : (fn [int] int)] : (fn [int] int)))
(definstance Tag [TA]
  (tagf [w f] f))
(defn esc [i : int] : (fn [int] int)
  (let [g (adder i)]
    (tagf (TA 0) g)))
```

```turmeric
(defn idp [^fat f : (fn [int] int)] : ptr<void> f)
(defn escp [i : int] : ptr<void>
  (let [g (adder i)]
    (idp g)))
```

What is left open:

| Shape | Pinned by | Today |
| --- | --- | --- |
| a lambda handed to an instance method that hands it back, or to a function around one | probes `n662` to `n665` | leaks, **no warning** |
| a lambda handed to a function that returns it as `ptr<void>` | probes `n666` to `n669` | leaks, **no warning**; two more shapes where the pointer does not outlive the lambda leak too, and were clean before |
| a container handed to a function that returns it as `ptr<void>` | probes `n670`, `n671` | leaks, TUR-W0731 |
| a map whose trie is read through `map-hamt` inside the map's scope | fixture `owned-maps-local-dropped-kept` | **was clean**, leaks 128 B with TUR-W0731 (1,952 B with no flag); the owned score is 211 clean of 333, from 212 |
| a function handed to a blind call in one arm of an `if` and returned as it is in the other | (no probe) | refused: "a value a closure or an untyped call may still hold is moved" |

Run them:

```sh
PROBES='n66[2-9]' bash tools/spike/owned-probes.sh
PROBES='n67[01]' bash tools/spike/owned-probes.sh
bash tools/spike/owned-score.sh --enable=owned-sig
```

## Root cause

`src/compiler/elab_ownsig.c`, the call site: `c_blind` (a callee whose
summary noted nothing about its value) and `c_erased` (a callee whose
value views a parameter, in a call whose own type the pass does not
follow). Both walk the argument as given up or handed on, because the
pass has no value to attach the view to: a `ptr<void>` is not a type it
tracks, and an unannotated instance method's result type is not one it
follows.

## Fix directions

- A warning where a function argument is given up this way (the
  container case already has TUR-W0731), so no leak is silent.
- A bare pointer followed as a view of the argument it came from, at
  least while it is a local of the same scope: that takes
  `owned-maps-local-dropped-kept` back to clean and lets the two
  shapes whose pointer does not escape be freed.
- An instance method's summary computed with the class's declared
  result type, so `(tagf [w f] f)` says "hands back parameter 2" and
  the ordinary view rules apply.
