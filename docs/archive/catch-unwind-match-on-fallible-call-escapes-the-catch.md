# A panic in a call matched inside a stackless `catch-unwind` escapes the catch

**Severity: medium (a caught panic aborts the program instead; no
diagnostic).** Filed 2026-12-05 on `main` at `d4324bf9`, found executing
[await-of-spawn-returning-option-segfaults](../archive/await-of-spawn-returning-option-segfaults.md)
(no async is involved).

## Repro

```turmeric
(defn get-opt [k : int] : (Option int)
  (if (> k 0) (panic "opt exploded") (Some 1)))
(defn try-direct [k : int] : int
  (let [r (catch-unwind (fn [] : int (match (get-opt k) (Some v) v (None) 0)))]
    (if (err? r) -2 (ok-val r))))
(defn main [] : int
  (println (try-direct 0))   ; 1
  (println (try-direct 1))   ; -2 expected
  (println "survived")
  0)
```

```
panic at repro.tur:2: opt exploded
1
Aborted
```

The same thunk with the call alone -- `(fn [] : int (get-int k))` over an
`int`-returning `get-int` -- is caught and prints `-2`.

## Root cause

`try-direct` is lowered by the stackless catch-unwind trampoline (G3,
`emit_stackless_general_body`, `src/compiler/emit_fns.c`).  Inside it a
fallible call's panic check must be `if (tur_panicking) break;`, so the
driver's `for(;;)` unwinds to the boundary (BR3b, `panic_signal_is_break`).
The emitted case reads:

```c
case 2: {
    tur_adt_Option__int __ps_215 = (get_hyopt(k));
    if (tur_panicking) return ((int64_t)0);    /* leaves the trampoline */
    ...
```

`gs_preemit_br3b` (emit_fns.c:3850) is what pre-emits a segment's reader
calls with the break flag set, and it descends only through `EX_BUILTIN`,
`EX_CAST`, `EX_REINTERPRET`, `EX_ASCRIBE` and `EX_CALL`.  A call that is a
`match` scrutinee (and presumably an `if` test, a `let` init, ...) is left to
the ordinary emitter, whose check is `emit_panic_signal_return`'s function
`return`.  `try-direct` returns 0 with the signal still set, past its own
catch, and `main`'s root check aborts.

## Fix directions

- Descend into `EX_MATCH` (its scrutinee), and audit the other value forms
  that can hold a fallible call in a segment, in `gs_preemit_br3b`.
- Or set `panic_signal_is_break` for the whole segment emit rather than per
  pre-emitted call, so no nested check can choose `return`.

## Fix (2026-12-10)

The pre-emit route was the wrong lever: `get-opt` is not a BR3b reader
call, so `gs_preemit_br3b` would never hoist it however far it descended.
The real gap was the admission gate.  `gs_value_ok` admits a `match`,
`.field` read or `@` deref in value position (BR3a) when it holds no
suspension, no inline `panic` and no BR3b reader -- and never looked at
ordinary calls inside it, though its own `EX_CALL` arm refuses one ("any
other call could panic outside a boundary").  emit_value then emitted the
whole read, call included, with a function `return` for its panic check.

`gs_value_ok` now also requires `!gs_has_fallible_call(e)` for those three
forms: any call other than a pure accessor (`ok?`, `some?`, `ok-val`, ...),
in the scrutinee or an arm, bails the function to native, exactly as the
same call outside a `match` already did.  The native catch-unwind lands the
panic.  Fixture: `tests/fixtures/catch-unwind-match-on-fallible-call`
(scrutinee, nested arm, and `.field` of a fallible call).
