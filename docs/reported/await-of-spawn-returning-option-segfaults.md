# Awaiting a spawn whose body returns an `(Option int)` segfaults

**Severity: high (SIGSEGV, no diagnostic; on `main` at `a3102ddf`).** Filed
2026-11-30; found measuring
[closure-result-view-walk-gives-up-early](closure-result-view-walk-gives-up-early.md).
Not investigated beyond the emitted C.

## Repro

```turmeric
(defn wrap [n : int] : (Option int) (Some n))
(defn spawn-opt [k : int] : int
  (match (await (async (fn [] : (Option int) (wrap k))))
    (Some v) v
    (None)   0))
(defn main [] : nil
  (println (spawn-opt 5)))   ; 5 -- SIGSEGV instead
```

## Root cause (from the emitted C)

The lambda's thunk returns the by-value monomorph, a two-word struct:

```c
static tur_adt_Option__int __fn_8(void * __env_p_11) { ... }
```

The spawn stores it in the env as a word (`__t205->__fn = (int64_t)(intptr_t)__fn_8`)
and `tur_async_fiber_closure` calls it as `int64_t (*)(void *)`, so the
future's value is the first word of the struct -- the tag. The awaiting
continuation then reads that word as a pointer to the carrier layout:

```c
tur_adt_Option *__t208 = (tur_adt_Option *)(intptr_t)(__t0);
if (__t208->tag == 1) { ... }      /* dereferences the tag */
```

Two representations of one value with nothing between them: the spawn has a
typed path (`__async_wrap_N`, a file-scope wrapper at the thunk's real
prototype that converts the result to its slot bits; `EX_ASYNC`,
`src/compiler/emit_expr.c`), but it is not taken for a by-value aggregate
result.

## Fix direction

Route an aggregate-result thunk through the typed wrapper and box the result
into the carrier the await side reads (as every aggregate entering a one-word
slot is, `emit_agg_box`), with the await owning that box; or have the await
side read the by-value struct out of a box the wrapper made. Either way the
spawn and the await must agree on one word. A float payload already goes
through the wrapper (`await-fresh-spawn-future-freed`).
