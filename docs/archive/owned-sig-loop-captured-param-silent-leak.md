# owned-sig: a named let that captures a parameter leaks it without a warning

> Status: resolved 2026-12-19, in the same change that found it (P6 of the
> owned-signatures spike, run 35). A letrec-bound lambda that is only ever
> called by name is now read as its lifted function (`loop_fn`,
> `loops_settle` in `elab_ownsig.c`); what it captures stays the caller's,
> so `first-len` below lends `rows` and the caller frees it -- no leak, no
> refusal (probes `n274`, `n292`). A loop that hands on, frees or discards
> part of what it captured, or whose value is a view of it, is still read as
> a lambda: those are refused (probes `n282`-`n284`), not leaked.

**Severity: low (a leak, `--enable=owned-sig` only; the base compiler leaks
the same container). It breaks the spike's rule that every leak it leaves
carries a warning.**

Found 2026-12-19 writing the P6 attack probes for
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)
(probe `tools/spike/probes/n274.tur`). The run-34 compiler (before P6) leaks
it the same way, so P6 did not cause it.

## Repro

```turmeric
(defn first-len [rows : (Vec (Vec int))] : int
  (let loop [i 0]
    (if (>= i 1) (vec-len (vec-get rows i)) (loop (+ i 1)))))
(defn main [] : int
  (let [rows : (Vec (Vec int)) (vec-new)
        a    : (Vec int)       (vec-new)
        b    : (Vec int)       (vec-new)]
    (vec-push! b 1) (vec-push! b 2)
    (vec-push! rows a) (vec-push! rows b)
    (println (first-len rows)))
  0)
```

`tur --enable=owned-sig build` and run under `-fsanitize=address`: prints
`2`, then LeakSanitizer reports 136 bytes in 5 objects (`rows`, `a`, `b`).
No TUR-W07xx warning is printed. The same function written with a
`let`-bound lambda, `(let [f (fn [i : int] : int ...)] (f 1))`, is clean.

## Root cause

`elab_ownsig.c` walks a `letrec` whose loop captures a tracked value through
the `generic:` case of `walk` (the `EX_LETREC` case handles only loops that
capture nothing or only plain values, `loop_fn`). The generic walk hands
every operand on (`gen_give`), and walking the loop's `EX_CLOSURE` marks the
captured parameter as kept. So `first-len` is summarised as taking `rows`
over (`consumed=1` under `TUR_OSIG_TRACE=1`), the caller does not free it,
and `first-len` cannot either, because a lambda captured it
(`unfreed: captured=2`). `n_leak_capture` counts it but no warning is tied to
it.

## Fix directions

- Walk a letrec-bound lambda the way `walk_let` walks a `let`-bound one
  (the lambda is lent what it captures, freed where its scope ends), so the
  parameter stays the caller's. This is the rest of P6: a loop over a
  captured tracked value would then also be read as a known callee.
- At least: warn (a TUR-W07xx) where `n_leak_capture` drops an owner, so the
  leak is not silent.
