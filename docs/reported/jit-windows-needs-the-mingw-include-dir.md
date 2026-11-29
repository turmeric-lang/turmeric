# On Windows the JIT still has to find a MinGW include directory it reads nothing from

**Summary:** `tur jit` on Windows declares the libc surface itself
(`JIT_PRELUDE_WIN`) and predefines the system headers' include guards, so
`#include <stdio.h>` contributes nothing. But the `#include` still has to
open a file, and the engine finds the directory by walking `PATH` for
`cc.exe`. On a machine without MinGW there is no such directory and the
compile fails before it parses anything.

**Severity:** Low, enhancement. It only matters to running the JIT on a
Windows machine with no toolchain, which nothing does today.

**Not measured.** This is read from the code. No Windows machine was
available when it was filed (2026-11-29, while closing
[jit-embedding-is-not-toolchain-free](../archive/jit-embedding-is-not-toolchain-free.md),
which fixed the same gap on the platforms where c2mir reads real headers).

## What the code does

- `jit_win_sys_include_dir` ([src/driver/jit_image.c](../../src/driver/jit_image.c))
  returns `<dir of cc.exe>/../include`, or `TUR_JIT_SYS_INCLUDE` when set, and
  `false` when neither names a directory. Its own comment says what follows:
  "the engine then fails to open the header and falls back to cc".
- `JIT_PRELUDE_WIN` ([src/jit_win_prelude.h](../../src/jit_win_prelude.h))
  defines `_INC_STDIO`, `_INC_STDLIB`, `WIN_PTHREADS_H` and the rest, so the
  real headers expand to nothing once opened.

So the directory is needed for its file *names*, not their contents.

## Why sysroot packs do not cover it

A sysroot pack serves headers from memory through the hook under c2mir's
`fopen` ([src/jit_vfs.c](../../src/jit_vfs.c)). That hook answers with
`fmemopen`, which MinGW does not have, so on Windows it passes every open
through to the disk and `tur_jit_sysroot_load` refuses.

## Fix directions

1. **Serve empty stubs.** The engine knows the header names the emitted C
   includes. Registering each as an empty in-memory file under a virtual
   include directory needs no captured pack at all on Windows -- the prelude
   already carries the declarations. It does need the file layer to serve
   from memory there: `tmpfile()` plus a write and a rewind is the portable
   stand-in for `fmemopen`.
2. **Stop emitting the includes under the JIT on Windows.** The prelude makes
   them dead text already.

Either way the check is a `tur jit` run with `PATH` holding no `cc.exe` and
`TUR_JIT_SYS_INCLUDE` unset.
