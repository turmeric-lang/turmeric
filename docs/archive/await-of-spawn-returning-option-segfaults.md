# Awaiting a spawn whose body returns an `(Option int)` segfaults

**RESOLVED 2026-12-05** -- see *Fix* at the end.  A by-value aggregate
payload rides the future as a pointer to a box of the value, and the await is
typed at the aggregate.

**Severity: high (SIGSEGV, no diagnostic; on `main` at `a3102ddf`).** Filed
2026-11-30; found measuring
[closure-result-view-walk-gives-up-early](../reported/closure-result-view-walk-gives-up-early.md).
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

## Fix

The repro was one member of a family.  On `main` every `async` thunk with a
by-value aggregate result was wrong at both ends -- the spawn stored the
struct's first word, and the await was typed `int`, which `match` then
retyped to the sum's carrier:

| Shape | `main` | now |
| --- | --- | --- |
| `(Option int)`, `(await (async (fn ...)))` (the repro), `Some` and `None` | SIGSEGV | `5`, `-1` |
| `(Option int)`, a held future awaited twice | SIGSEGV | `42` |
| `(Option int)`, `(async five)` on a thin fn | SIGSEGV | `5` |
| `(Option float)`, `(Result int cstr)` | TUR-E0001 (the binder typed `int`) | right |
| a record, `(.y p)` | "no typeclass method found for 'y'" | right |
| `(defn get-opt ... : (Option int) (await ...))` | TUR-E0709 | right |
| a body that PARKS on a pending await, then settles | heap-use-after-free | `42` |

Both halves now read one predicate, `async_payload_is_boxed`
(`src/compiler/async_payload.h`): a CONCRETE by-value product or sum whose def
needs no drop glue -- the set a CPS slot boxes (`slot_box_ty`).  Such a payload
rides the future's word as a pointer to a malloc'd copy of the value, the
representation a CPS slot already gives it (Tier C).

- **Elaboration.** `elab_await` (`elab_concurrent.c`) types the await at such a
  payload when its provenance is visible (the `async` itself, or a binding of
  one), as it already did a scalar.  An await of a future from a parameter or a
  container is still `int`.
- **Spawn.** The typed spawn's wrapper (`EX_ASYNC`, `emit_expr.c`) calls the
  thunk at its real prototype -- slot 0 cast as a typed fat call casts it --
  and returns a box of the value; the expression thunk (the with-handler
  shape) boxes its value the same way.  A panicking body makes no box: its
  future is rejected and its value never read.
- **Direct await** (`EX_AWAIT`, `emit_expr.c`): copies the value out of the
  box, frees the box when it owns the future, and stands a zero value in for
  a rejected future's 0.
- **CPS await** (`emit_await`, `emit_cps_ir.c`): the continuation's Tier-C slot
  load already copies a box out; an await that owns its future registers the
  box with the reap list (`__dk_reap_ptr`), as `slot_store_reap` does a box no
  load frees.
- **A body that parks.**  Such a thunk is CPS; resumed, it settles by handing
  its value to its root as a Tier-C box on the reap list, and
  `__tur_async_resume` reaps before it fulfills the spawn's future -- so the
  future pointed at freed memory.  The wrapper now tags the park with the
  payload's size (`TurAsyncPark.box_size`, carried across a re-park), and the
  resume copies the value into a box of the future's own before the reap.
- **A rejected future.**  `__tur_await_body` resumes the continuation with 0
  after re-raising the panic, and a boxed slot load reads through it.  A boxed
  CPS await asks `__tur_await_raise_rejected` before its shift instead: it
  re-raises and unwinds to the catch (`__dk_panic_catch`) without resuming.

**Found and fixed on the way** (on `main`, any payload): every CPS
`(await (async ..))` whose task panicked under a `catch-unwind` was a
heap-use-after-free.  `__tur_await_body` freed the await-owned future when it
re-raised the panic (or resumed inline), and the await then asked
`__tur_future_pending` of it.  Those readers mark the future settled
(`owned_by_await = 2`, `__tur_future_take_deferred`) and the pending check,
which always follows them, frees it.

Left as it was: a held raw spawn future is never freed -- nothing frees one, 64
B per spawn on `main` -- and its box is reachable from it.  A payload with drop
glue, a heap ADT or carrier sum (already one word), and an application of a
type variable keep the `int` read.

Every snapshot that carries the async runtime (all 162 `expected.c`) moved by
the same 28 lines of preamble and nothing else.

Pinned by `await-spawn-aggregate-payload` (fresh awaits of every shape above,
leak-checked; compiled, `--interpret` and `tur jit`),
`await-spawn-aggregate-payload-held` (held futures, a 40-byte record, sums
with a boxed payload, a caught panic) and
`await-spawn-aggregate-payload-parked` (a parking body, held and awaited
fresh).  A parallel fix on the owned-containers branch was folded into this one when
the branches merged; its fixture, `async-await-aggregate-payload` (an
`(Option (Option int))`, a `handle` body, a branching continuation), pins the
same shapes against this implementation.

Filed on the way:
[await-of-boxed-sum-payload-inner-box-leaks](../reported/await-of-boxed-sum-payload-inner-box-leaks.md)
(an `(Option Pt)` payload's inner box has no owner when the scrutinee is an
await),
[catch-unwind-match-on-fallible-call-escapes-the-catch](../reported/catch-unwind-match-on-fallible-call-escapes-the-catch.md)
(no async involved), and
[generic-spawn-of-tyvar-sum-lambda-names-undeclared-fn](../reported/generic-spawn-of-tyvar-sum-lambda-names-undeclared-fn.md).
