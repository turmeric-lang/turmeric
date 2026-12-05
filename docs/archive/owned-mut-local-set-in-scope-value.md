# owned-mut-local-set-in-scope-value

**RESOLVED 2026-12-05** (found and fixed in the same change).

Severity: high (heap use after free, no diagnostic; `--enable=owned-containers`
only). A `^mut` container local whose last `set!` sat inside the scope's
value -- the body of a nested `let`, an arm of the value's `if` -- freed the
first value twice and never the last.

## Repro

```turmeric
(defn f [] : int
  (let [^mut acc (vec-of 1 2)]
    (let [n (vec-len acc)]
      (set! acc (vec-of 4 5 6))
      (+ n (vec-len acc)))))
```

Under the flag the `set!` frees `(vec-of 1 2)` (owned-containers-plan P5, a
`^mut` container local reset with `set!`), and the scope's drop then freed
it again.

## Root cause

A `let`'s scope-exit drops trail its body's `do`, and `emit_do_value`
(`src/compiler/emit_expr.c`) pushed them before it emitted the `do`'s last
item, the value. A drop's env copies its captures when it is pushed
(`emit_frame_push_defer`), so a drop pushed before a value that `set!`s the
local held the old value. A `set!` in an earlier item was fine: the items
before the value run before the push.

## Fix

`emit_do_value_sets_drop_capture` (`src/compiler/emit_core.c`) asks whether
the value `set!`s a binding a trailing drop captures; when it does,
`emit_do_value` emits the value first and pushes the drops after it (still
pending until then, so a `return` or a panic in the value runs them). The
tail-call path (`tco_drop_glue_refusal`, `src/compiler/emit_fns.c`) pushes
the drops before its tail, so it declines such a block. The same shape in a
`^mut` deep-sum local or a `^mut` struct of containers is covered by the same
change.

Pinned by `owned-mut-local-set-in-scope-value` (a Vec, a MutableMap of
containers, a struct of containers and a deep sum, reset in a nested `let`,
an `if` arm and a `while`).
