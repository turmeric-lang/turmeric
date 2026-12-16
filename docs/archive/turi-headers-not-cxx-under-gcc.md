# The embedding headers did not compile as C++ under GCC

> Status: fixed 2026-12-15.

**Severity:** high for any C++ host on Linux or Windows. Trowel, the editor,
links libturi for its plugins, and its Linux and Windows (MinGW) builds failed
from 2026-10-06 until it staged a patched copy of `value.h`.

## What happened

`turi/value.h`'s constructors mixed a positional first clause with a
designated one:

```c
static inline TuriValue turi_int(int64_t i) { return (TuriValue){TURI_INT, .as_int = i}; }
```

That is legal C99. In C++20 GCC makes it a hard error ("either all initializer
clauses should be designated or none of them should be"), and no flag or
pragma turns it off. clang accepts it with a warning, so a host built only on
macOS never sees the problem. `turi_nil` already wrote `.tag = TURI_NIL`; the
other eleven constructors did not. `turi/fiber.h`'s `turi_future_val` had the
same shape.

The compound literals themselves (`(TuriValue){...}`) are only a pedantic
warning in C++, and a host that includes the headers as system headers never
sees it.

## Why nothing caught it

`scripts/stage-release.sh` proves the staged `include/` compiles on its own,
but only as C, and `tests/check-release-sdk.sh` builds C embedders. Nothing
compiled the headers as C++.

## Fix

- Every constructor in `value.h`, and `turi_future_val` in `fiber.h`,
  designates `.tag`. The meaning in C is unchanged.
- `stage_headers` also compiles the root headers as C++
  (`${CXX:-c++} -std=c++20`, wrapped in `extern "C"` the way a host must wrap
  them). It skips the check, with a note, when no C++ compiler is present.
  `tur_release_sdk` (per PR) and release.yml both go through it. Verified: it
  fails on the old headers and passes on the new ones.

All six root headers (`turi/eval.h`, `turi/env.h`, `turi/value.h`,
`turi/fiber.h`, `turi/r7rs_embed.h`, `jit_engine.h`) now compile as C++14, 17
and 20 under g++ and clang++.

## Possible follow-up

The headers carry no `#ifdef __cplusplus extern "C"` guards, so each C++ host
has to wrap the include itself. Adding the guards to the root headers would
remove that step.
