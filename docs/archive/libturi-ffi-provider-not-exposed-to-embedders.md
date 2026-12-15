# libturi-ffi-provider-not-exposed-to-embedders

> Status: fixed 2026-12-15. `jit_engine.h`, which the release archive already
> stages, declares `tur_jit_ffi_install()`, and its EMBEDDING notes (item 4) and
> the jit-guide ("The interpreter's FFI in an embedded host") say a host calls
> it. With no provider installed, `register_extern_c_binding` now registers
> `register_extern_c_unavailable`, so the call fails with "extern-c 'labs': the
> interpreter cannot call C in this process -- no FFI provider is installed
> (an embedder calls tur_jit_ffi_install(), declared in jit_engine.h, ...)"
> instead of answering nil. `tests/check-release-sdk.sh` builds
> `tests/release-sdk/ffi-host.c` against the staged archive and checks both
> sides: installed, `(labs -7)` is 7; not installed, the error names the
> function. Staging `turi/jit_ffi.h` itself was tried and rejected: it includes
> `compiler/types.h`, which compiles only with the build's own include paths.
> A no-JIT build keeps the interpreter suite green (simulated: 3883 passed, 0
> failed -- no fixture reaches an extern-c call without `requires.jit`), and the
> web examples print the same with and without a provider. `turi_init` still
> does not install the provider itself: that would put `libtur_mir` on every
> libturi link line, the WASM build's included.

Severity: medium (a host's `extern-c` silently returns nil). Filed 2026-12-15,
found integrating v0.73.0 into Trowel, whose plugins run in sandboxed libturi
envs and can be granted `TURI_CAP_FFI`.

A C host that links `libturi.a` and evaluates `extern-c` gets nil from every C
call, with no error and no diagnostic. Two gaps combine:

1. **The provider a host must install is in no shipped header.** The
   interpreter calls C through the MIR JIT's FFI provider, which
   `tur_jit_ffi_install()` (`src/turi/jit_ffi.c:589`) installs. `tur` calls it
   from `main` (`src/main.c:66`). It is compiled into `libturi.a`, but it is
   declared only in `src/turi/jit_ffi.h`, which `scripts/stage-release.sh`
   does not stage: its roots are `turi/eval.h turi/env.h turi/value.h
   turi/fiber.h turi/r7rs_embed.h jit_engine.h`, and `jit_engine.h` does not
   declare it. The jit-guide's Embedding section never mentions it either, so
   a host has no way to learn that it exists.
2. **Without a provider the failure is silent.** `register_extern_c_binding`
   (`src/turi/eval.c:1300-1357`) falls through to `native_nil_stub` when
   `tur_jit_ffi_provider()` is NULL. With a provider, a name that does not
   resolve gets `register_extern_c_unavailable`'s error ("no C symbol of that
   name in this process ..."), and the comment above that helper explains why
   the nil stub was replaced: "a misspelt C name answered 0 and the program
   carried on". The no-provider path still answers 0.

## Repro

```c
/* ffi.c -- cc ffi.c -I<prefix>/include -L<prefix>/lib -lturi -ltur_mir \
 *            -lturt_runtime -lturt_preamble -lm -ldl -lpthread */
#include <stdio.h>
#include "turi/eval.h"
#include "turi/env.h"
void tur_jit_ffi_install(void);   /* no header declares it */

int main(int argc, char **argv) {
    (void)argv;
    turi_init(false);
    if (argc > 1) tur_jit_ffi_install();
    TuriEnv *env = turi_env_new();
    TuriValue v = turi_eval(env, "(extern-c labs [x : int] : int) (labs -7)");
    char buf[64]; turi_value_repr(buf, sizeof buf, v);
    printf("%s\n", buf);
    return 0;
}
```

Against the v0.73.0 linux-x86_64 archive:

| | result |
| --- | --- |
| `./ffi` | `nil` -- no error, no diagnostic |
| `./ffi install` | `7` |
| `./ffi install`, sandboxed env with `turi_env_allow(env, TURI_CAP_FFI)` | `7` |
| `./ffi install`, `/usr/include` hidden (a mount namespace) | `7` -- the thunks need no system headers |

A host that calls `tur_jit_ffi_install()` must link `-ltur_mir` after
`-lturi`, or the link fails on `default_mem_protect` and the other MIR
symbols. `-rdynamic` is not needed to reach libc. On macOS a hardened-runtime
host also needs `com.apple.security.cs.allow-jit`, since the thunks go
through MIR's `MAP_JIT` allocator.

Trowel declares the function itself and calls it at startup
(`src/plugin/turi_api.h`, `src/plugin/plugin_host.cpp`), and links
`libtur_mir.a`.

## Fix directions

1. **Declare it in a staged header.** Either add `jit_ffi.h` (or the one
   function) to `stage_headers`' roots, or declare
   `void tur_jit_ffi_install(void);` in `jit_engine.h`, which already ships for
   embedders. Then document it in jit-guide's Embedding section, beside the
   link line: "call `tur_jit_ffi_install()` once, before evaluating
   `extern-c`".
2. **Make the no-provider path an error, not nil.** When the provider is
   NULL, register `register_extern_c_unavailable` with a reason that names the
   fix -- e.g. "the interpreter has no FFI: this host did not call
   `tur_jit_ffi_install()` (or was built without the JIT)" -- rather than
   `native_nil_stub`. That also covers `tur --interpret` on a `TUR_JIT=OFF`
   build, which answers 0 today. The known-override table
   (`register_extern_c_known`) is unaffected.
3. Optionally, install the provider from `turi_init` when the JIT objects
   are present (a weak reference, or a `TUR_HAVE_JIT` build of libturi that
   always carries them). That makes FFI work for every host that links
   `-ltur_mir`, with no call to forget.
