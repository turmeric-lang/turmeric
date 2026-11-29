# The JIT still reads a C toolchain's files, and `libturi` cannot compile Turmeric without the driver's objects

> **Status:** Resolved 2026-11-29, both parts, on the platforms where c2mir
> reads real headers. Windows has the same gap in a different shape and is
> filed on its own:
> [jit-windows-needs-the-mingw-include-dir](../reported/jit-windows-needs-the-mingw-include-dir.md).

## What was done

### Part 2 -- `libturi` compiles Turmeric

- **`tur_jit_compile_turmeric`** ([src/jit_engine.h](../../src/jit_engine.h),
  [src/driver/jit_image.c](../../src/driver/jit_image.c)): a root `.tur` file
  and include dirs in, a resident image and its exports manifest out. It is
  `repl_jit_build`'s body, moved out of the `tur` executable; the REPL's spice
  build is now one caller of it.
- **The front half is in the archive.** `libturi.a` carries `tur_front`'s
  objects under `TUR_JIT`. A host that never calls the entry point pulls none
  of them in.
- **A normal link is enough.** `cmake/jit-runtime-symtab.cmake` runs `nm` over
  the runtime objects and writes every `tur_*` function (501 of them) into a
  table the engine's resolver reads before `dlsym`. The table's references
  are what pull `cps_rt.c` and the other emitted-code-only members into the
  link. Runtime *data* (`g_tur_args`) still resolves through `dlsym`, so a
  host still exports its symbols; an unexported one now fails with that
  import named, where it used to fail on `<stdatomic.h>` two steps later.
- **It has an installed form.** `scripts/stage-release.sh` stages
  `jit_engine.h`, and `tests/check-release-sdk.sh` builds
  `tests/release-sdk/jit-host.c` against the staged tree with
  `-lturi -ltur_mir` and runs it from `/`.

`tests/turi/jit-embed.c` now does what this report asked: the same function
as an exported defn of a Turmeric module, compiled through the entry point,
called by its manifest name and compared with the interpreter.

### Part 1 -- the engine no longer has to read the host's headers

- **Sysroot packs.** `tur jit --capture-sysroot <file>` (or
  `tur_jit_sysroot_capture`) writes the system headers this machine's c2mir
  reads as one file; `TUR_JIT_SYSROOT=<file>` (or `tur_jit_sysroot_load`)
  loads it on another. With a pack loaded the engine opens no system header
  from disk. [jit-guide](../guides/jit-guide.md#compiling-on-a-machine-with-no-c-toolchain)
  has the rules.
- **`hamt.h` is served from the library.** It is compiled into `libturi` and
  put first on c2mir's include path, so an embedder points at no source tree.
- **The mechanism** is one hook: `src/jit_c2mir_io.h` is force-included ahead
  of `c2mir.c` and routes its `fopen` through `tur_c2mir_fopen`
  ([src/jit_vfs.c](../../src/jit_vfs.c)), which answers from a table of
  in-memory files. A build-level shim, because `external/mir` is a synced
  copy; an open hook in `struct c2mir_options` is the right home for it.

Measured on Ubuntu 24.04 x86-64:

| | |
| --- | --- |
| pack | 227 files, 1.1 MB |
| `tur jit hello.tur`, `/usr/include` hidden, no pack | `error in opening file stdio.h` |
| same, `TUR_JIT_SYSROOT` set | `hi` |
| `tests/run-jit.sh` under a pack, Release build | 4238 passed, 22 failed, 71 skipped, 19 through the `cc` fallback -- the same four numbers as against the host's headers |
| paddle-pong in Godot 4.3 through the JIT, `/usr/include` hidden, pack loaded | compiles in process and passes |

### What was not done, and why

- **The engine embeds no headers.** A pack captured from this machine holds
  glibc's and the kernel's headers verbatim, and shipping those inside every
  `tur` binary would be a licensing decision. That was the reason given when
  this was closed, and it is only half an answer: it rules out embedding
  *glibc's* headers, not embedding any. musl's are MIT and the browser module
  already embeds them. What was actually in the way was an ABI worry -- musl's
  headers describing glibc's layouts -- that was asserted here and not
  measured. Measured since, it mostly holds up in musl's favour, and the work
  is filed as
  [jit-embed-a-default-sysroot](../reported/jit-embed-a-default-sysroot.md).
- **A hand-written prelude was the other route considered** (fix direction 1
  below, as on Windows). It lost because it means maintaining by-value libc
  layouts by hand for each OS, architecture and libc, where a pack takes them
  from headers that define them.
- **The stdlib is not embedded.** It is this project's own source and a host
  can ship the directory; `TurJitTurmericOptions.stdlib_dir` names it.
- **macOS and arm64 are unmeasured.** Nothing in the mechanism is specific to
  Linux x86-64, and the pack records its target, but only that target was
  run.

---

# The report as filed

**Summary:** Two gaps between "the JIT is vendored into `libturi`" and "a host
can compile Turmeric with nothing else installed". The engine reads the host's
libc headers, the stdlib sources and a runtime header from disk at every
compile, so it fails on a machine without a development toolchain. And
`libturi`'s embedding API takes C, while the code that turns Turmeric into C
is not in the library.

**Severity:** Low, enhancement. `tur jit` on a developer machine is
unaffected. It matters to any plan that counts on the JIT to run where no
toolchain is installed.

Found 2026-11-29 by the Godot embedding spike
([jit-godot-embedding-spike](jit-godot-embedding-spike.md),
question 5), which is the worked example of both gaps.

## 1. The engine reads system headers from the host

The emitted C includes `<stdio.h>`, `<pthread.h>`, `<sys/select.h>` and more,
and c2mir opens them from the host's include path.

```sh
printf '(defn main [] : int\n  (println "hi")\n  0)\n' > hello.tur
strace -f -e trace=openat -o trace.txt ./build-rel/tur jit hello.tur
grep -v ENOENT trace.txt | grep -o '"/usr/include[^"]*"' | sort -u | wc -l   # 92
```

92 distinct files for a hello program, 114 for a Godot script. On Debian and
Ubuntu they belong to `libc6-dev`, which a machine that only runs software
does not have. Hiding them:

```sh
unshare -m sh -c 'mount -t tmpfs none /usr/include && ./build-rel/tur jit hello.tur'
# <tur-jit>:89:10: error in opening file sys/select.h
# tur: warning: TUR-W0070: jit engine could not compile this program ...;
#      falling back to the cc path
# ...fatal error: sys/select.h: No such file or directory
```

The `cc` fallback needs the same headers, so it fails too.

Windows is the same by construction, though it was not re-measured here.
`JIT_PRELUDE_WIN` ([src/jit_win_prelude.h](../../src/jit_win_prelude.h))
declares the libc surface itself and stuffs the include guards, but the
`#include` lines still have to open a file, and
`jit_win_sys_include_dir` ([src/driver/jit.c](../../src/driver/jit.c)) finds
the directory by walking `PATH` for `cc.exe`.

Per compile the engine also reads the stdlib `.tur` files that compiled-mode
elaboration preloads (35 of them for a Godot script) and
`src/runtime/hamt.h`.

**Fix directions.** The browser module already solves this for its own
target: it embeds a musl header subset at `/sysinclude`
([tools/wasm-jit/headers.txt](../../tools/wasm-jit/headers.txt)). Natively
that does not transfer as is, because the declarations have to match the libc
the process is linked against (`jmp_buf`, `pthread_mutex_t` and `fd_set` are
embedded by value). Two shapes that would:

1. A per-platform prelude that declares the surface the emitted C uses and
   predefines the include guards, as `JIT_PRELUDE_WIN` does, plus empty stub
   headers for the `#include` lines to open. About 106 declarations on
   Windows today.
2. Have the emitter stop including system headers under the JIT and emit the
   declarations it needs.

Either one also wants the stdlib and `hamt.h` embedded in `libturi`, the way
`rt_split_embed.h` embeds the runtime declarations.

## 2. `libturi` has no Turmeric-to-C entry point

`tur_jit_compile_image` takes C source. `compile_to_c` lives in the
`tur_front` OBJECT library ([src/CMakeLists.txt:563](../../src/CMakeLists.txt)),
which `tur` and the browser module link and `libturi.a` does not contain:

```sh
nm build-rel/src/libturi.a | grep -c ' T compile_to_c$'          # 0
nm build-rel/src/libturi.a | grep -c ' T tur_jit_compile_image$' # 1
```

`tur_front` has no archive and is not installed, so an embedder outside this
build tree has nothing to link. The steps around `compile_to_c` that produce a
loadable image -- `g_emit_for_link`, `g_emit_ffi_export_shims`, the manifest
sink, the include hoist, the autolink scan, `jit_try_split_preamble` -- are
`repl_jit_build`, which is `static` in `driver/jit.c`. The Godot spike copied
that function.

Two more things an embedder has to know, neither written down:

- It must link `libturi.a` whole. JIT'd code resolves the runtime by name, and
  a normal archive link leaves out members the host never calls:
  `tur: jit: import of undefined item tur_set_contract_handler`.
- An image build needs the split preamble to engage. Without it the full
  translation unit includes `<stdatomic.h>`, which c2mir has no copy of.
  `tur jit` gets past that by pruning, which a module set with `static`
  exports cannot use.

**Fix direction.** A second embedding entry point in `jit_engine.h` that
takes a root file and include dirs and returns an image plus its manifest --
`repl_jit_build` made public -- with `tur_front` folded into `libturi` under
`TUR_JIT`. `tests/turi/jit-embed.c` would then cross-check the interpreter
against a JIT'd *Turmeric* function instead of a hand-written C one, which is
the case an embedder has.
