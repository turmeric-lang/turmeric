# owned-sig: a value read back from a constrained generic's carrier makes its caller opaque

**Status: open (partly fixed).** Run 45 (2026-12-21) reads the cast as owned
when its inner expression is a call whose summary says the value is owned
(the first fix direction below, `word_cast_of_fresh_call`): probe `n299`, the
repro here, is now clean, and `n389` checks the by-value case this report
asked about (a struct holding a vector, read back from the carrier: clean).
**Not fixed:** a cast of a call whose value is not known to be owned -- a
constrained generic that hands back its own parameter
(`(defn same [^m] [^Applicative m x : (m (Vec int))] : (m (Vec int)) x)`,
probe `n390`) -- still makes the caller opaque, and the vector leaks.
Since 2026-12-27 the build says so: `TUR-W0733` names the caller as not
checked, and the cast as the reason. The leak is the same. Fixing that needs the second direction below (the instantiated,
ground result type), or the cast reading the callee's "hands back parameter
N" summary.

**Severity:** low (a leak, warned since 2026-12-27; `--enable=owned-sig` only; the base compiler
leaks the same bytes). Found 2026-12-20 writing the P5 probes of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md).

## Repro

`tools/spike/probes/n299.tur`:

```turmeric
(defn wrap [^m] [^Applicative m v : (Vec int) d : (m int)] : (m (Vec int)) (pure v))
(defn main [] : int
  (let [o (:: (wrap (vec-of 1 2 3) (some 0)) (Option (Vec int)))]
    (match o
      (Some w) (println (vec-len w))
      (None) (println 0)))
  0)
```

```sh
./build/tur --enable=owned-sig build tools/spike/probes/n299.tur -o /tmp/n299
/tmp/n299        # prints 3; LeakSanitizer: 56 byte(s) leaked in 2 allocations
```

The vector `wrap` hands back is never freed. With the flag off the program
leaks the same 56 B.

## Root cause

`wrap`'s value has the type `(m (Vec int))`, which is not ground, so the pass
does not track it. The caller's `(:: ... (Option (Vec int)))` turns that plain
word into a tracked value. `walk`'s `EX_ASCRIBE` case in
`src/compiler/elab_ownsig.c` (the branch commented "a cast that makes a
tracked value out of a plain word") cannot tell from the code where such a
value came from. So it makes the enclosing function opaque, and an opaque
function frees nothing. `wrap`'s own summary is fine: it reads `ret=owned
consumed=1`.

## Fix directions

- When the inner expression of such a cast is a direct call to a constrained
  generic, and the callee's summary says its value is owned, read the cast's
  value as owned rather than unknown. The readback bridge has already freed
  the carrier cell and handed back the payload (`tur_opt_value_checked`), so
  dropping the `(Option (Vec int))` frees only the vector. Check that a
  by-value aggregate read back from a carrier is not a copy that something
  else also owns before trusting this.
- More generally, an instantiated result type (`m := Option`) would make the
  call's type ground, and the cast would no longer be needed to see that it is
  tracked. That is the same substitution P2 needs.
