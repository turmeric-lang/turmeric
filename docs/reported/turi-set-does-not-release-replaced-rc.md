# turi-set-does-not-release-replaced-rc

Severity: low (a different `rc/strong-count` under `tur --interpret`; no
crash, and the interpreter keeps its memory for the process anyway).

**Narrowed 2026-12-10: a `set!` of a variable is fixed.** The interpreter's
`EX_SET` arm now releases the overwritten value whenever the elaborator
marked the store `release_old` -- the compiled `set!`'s own proof that the
target owns its count (`src/turi/eval.c`, `eval_unary_post`; fixture
`rc-global-set-releases-replaced`). **Left:** a store into an rc FIELD,
`(set! (.v c) (rc/of 2))`, which carries no such mark.

## Repro

```turmeric
(defn main [] : int
  (let [o      (rc/of 1)
        ^mut r (rc/clone o)]
    (println (rc/strong-count o))   ; 2
    (set! r (rc/of 2))
    (println (rc/strong-count o)))  ; compiled 1, interpreted 2
  0)
```

The same holds for a store into an rc field, `(set! (.v c) (rc/of 2))`
(`tests/fixtures/rc-scalar-field-set` prints no count after its stores for
this reason). Found 2026-12-10.

## Root cause

The compiled `set!` releases what it replaces (set-bang-releases-old-rc,
`emit_stmt.c`). The interpreter's `EX_SET` and `EX_SET_FIELD` arms
(`src/turi/eval.c`, both the driver's post-step and `eval_expr_impl`)
overwrite the slot without calling `turi_rc_drop_value` on the old value.

## Fix directions

Before the store, `turi_rc_drop_value` the slot's current value when the
target's static type is an rc (or holds one, as the compiled drop glue
decides) -- not for a by-value copy that shares the counter, which is why it
must follow the type rather than the runtime tag.
