# jit-c2mir-warnings-on-every-program

> Status: fixed 2026-12-15. `tur jit` on hello world now leaves stderr empty.
>
> - **Pragmas:** the emitter wraps its three `#pragma GCC diagnostic` lines
>   in `#if !defined(__MIRC__)` (`emit_module.c`), and `r7gc.c` its one. The
>   split runtime was regenerated, and 162 `expected.c` snapshots gained the
>   two guard lines and nothing else.
> - **Empty structs:** the nullary-constructor payload `struct { } None;`
>   stays. c2mir lays it out exactly as gcc and clang do (`sizeof` 0; an
>   all-nullary ADT is 4 bytes on both engines), and JIT code and cc code share
>   ADT values, so dropping the member under `__MIRC__` would have bought a
>   layout split, and the constructors read `sizeof(__r.as.None)`. Instead the
>   engine's relay (`jit_is_nullary_ctor_payload_warning`, `jit_engine.c`)
>   drops an "empty struct/union" warning when the `<tur-jit>` line it names
>   is exactly that shape. An empty struct in a user's inline C is still
>   reported.
> - **`TUR_JIT_DUMP_C`:** the engine now writes it again with `JIT_PRELUDE`
>   in front, as it already did for `TUR_JIT_DUMP_FULL`, so its lines are
>   the ones a diagnostic counts.
>
> `tests/check-jit-quiet-stderr.sh` (ctest `tur_jit_quiet_stderr`) checks all
> three, and fails all three on v0.73.0.

Severity: low (noise on stderr, never wrong output). Filed 2026-12-15, found
integrating v0.73.0 into Trowel, whose Build / Run shows `tur`'s stderr.

Every program run through the JIT -- `tur jit`, `TUR_ENGINE=jit tur run`,
`:engine "jit"` -- prints six c2mir warnings before its output, hello world
included. They name lines of the emitted preamble, not of the program, so
there is nothing a user can do about them.

```sh
printf '(defn main [] : int (println (+ 7.1 1.25)) 0)\n' > h.tur
tur jit h.tur
```

```
<tur-jit>:47:2: warning -- unknown pragma
<tur-jit>:48:2: warning -- unknown pragma
<tur-jit>:49:2: warning -- unknown pragma
<tur-jit>:2261:9: warning -- empty struct/union
<tur-jit>:2495:9: warning -- empty struct/union
<tur-jit>:2527:9: warning -- empty struct/union
8.35
```

Same output from v0.73.0 and from `main` at 2026-12-12 (Linux x86-64; the
line numbers move with the preamble). An editor that shows a run's stderr --
Trowel's Build output, anything that wraps `tur jit` -- shows these on every
run, where they read as problems with the user's code.

## Root cause

Both come from text every program's preamble carries. Read against
`TUR_JIT_DUMP_FULL` (see the last section for why not `TUR_JIT_DUMP_C`):

- **`unknown pragma`** -- the three
  `#pragma GCC diagnostic ignored "-W..."` lines the emitter writes near the
  top of every TU, `src/compiler/emit_module.c:16408-16410` (and their copies
  in `src/runtime/generated/tur_rt_split*.{c,h}`). c2mir implements no GCC
  pragmas and warns on each. The clang `push`/`pop` pair further down is not
  reported: it sits under `#ifdef __clang__`.
- **`empty struct/union`** -- `struct { } None;`, the payload member a
  nullary constructor gets in an ADT's union. The constructor loop writes
  `struct {`, one member per field, then `} Name;`, so a constructor with no
  fields yields an empty struct: `src/compiler/emit_module.c:12861-12867`,
  with the same loop at `src/compiler/types.c:2635` and
  `src/compiler/emit_module.c:22525`. An empty struct is a GNU extension;
  gcc and clang accept it silently, c2mir warns. One warning per ADT with a
  nullary constructor that survives pruning -- three in hello world
  (`Option` and two monomorphs of it).

## Fix directions

1. **Pragmas:** guard them, `#if defined(__GNUC__) && !defined(__MIRC__)`
   (c2mir predefines `__MIRC__`), or emit them only on the `cc` path. They
   only quiet gcc's unused-helper warnings, which c2mir does not produce.
2. **Empty payloads:** skip the member for a constructor with no fields
   (nothing addresses it: a nullary constructor is its tag), or give it a
   dummy `char _unused;` if a member must exist for some offsetof. Fixing the
   loop at all three sites keeps the monomorph and generic layouts in step.
3. Either way, a `tests/run-jit.sh` check that a hello-world `tur jit` writes
   nothing to stderr would keep new preamble text from bringing this back.

## Side note: `TUR_JIT_DUMP_C` does not line up with the diagnostics

`src/driver/jit.c:211` says `TUR_JIT_DUMP_C` dumps "the text c2mir is handed
first, so a <tur-jit>:LINE diagnostic reads against it". It does not:
`jit_compile_and_link_dirs` (`src/jit_engine.c:2048-2085`) prepends
`JIT_PRELUDE` before c2mir sees the text, so every line is off by the
prelude's length -- 39 lines here (47 above is line 8 of the dump).
`TUR_JIT_DUMP_FULL` includes the prelude and does line up. Either the comment
should point at `TUR_JIT_DUMP_FULL`, or `TUR_JIT_DUMP_C` should include the
prelude.
