# A field `set!` on a `^thread-local` struct global wrote through a by-value read

**RESOLVED 2026-12-03** (found and fixed the same day, executing
owned-containers-plan P7; flag-independent).

**Severity: medium (cc refused a correct program).**

## Repro

```turmeric
(defstruct P [x : int y : int])
(def ^mut ^thread-local g : P (P 1 2))
(defn main [] : int
  (set! (.x g) 5)
  (println (. g x))
  0)
```

```
error: lvalue required as left operand of assignment
    (__tur_tl_get_g_5()).x = INT64_C(5);
```

## Root cause

A read of a `^thread-local` global goes through its accessor,
`__tur_tl_get_g()`, which returns this thread's value by value. A borrow's
operand asks for the slot instead (`ctx->tl_lvalue`, giving
`(*__tur_tl_ref_g())`, thread-local-global-borrow-not-an-lvalue), but
`emit_set_field_stmt` (`emit_stmt.c`) emitted its receiver as a plain read.

## Fix

`emit_set_field_stmt` sets `ctx->tl_lvalue` while it emits the receiver, so
the field is written in this thread's slot. Pinned by
`tests/fixtures/thread-local-struct-field-set`, and under
`--enable=owned-containers` by `owned-global-thread-local-struct-sums`'
`(set! (.r rs) ...)`.
