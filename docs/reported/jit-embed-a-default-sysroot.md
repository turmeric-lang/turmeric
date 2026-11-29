# The JIT could embed musl's headers as a default sysroot, and does not

**Summary:** A sysroot pack lets the JIT compile on a machine with no C
headers, but the engine ships none, so that machine needs a pack made somewhere
else. musl's headers are MIT-licensed and the browser module already embeds
them. On x86-64 Linux they describe glibc's ABI closely enough that the whole
fixture corpus runs on them against a glibc host, except fibers and
continuations. Embedding them as the fallback sysroot would make the JIT work
out of the box where there is no toolchain.

**Severity:** Low, enhancement.

Filed 2026-11-29. When
[jit-embedding-is-not-toolchain-free](../archive/jit-embedding-is-not-toolchain-free.md)
was closed, "the engine embeds no headers" was put down to licensing. That is
true of a pack captured from glibc and says nothing about musl. The real
objection was that musl's headers would not match glibc's layouts, which had
not been measured. This is the measurement.

## What was measured

Ubuntu 24.04 x86-64, glibc 2.39 host, musl 1.2.4 headers (Ubuntu's `musl-dev`,
218 files, 476 kB).

**Layouts.** A probe including 49 headers, compiled once against each header
set, comparing `sizeof`, `_Alignof` and `offsetof`:

| | compared | differ |
| --- | --- | --- |
| type sizes and alignments | 96 types | 6 types |
| field offsets | 104 fields | 2 fields |
| constants (`errno`, `O_*`, `SIG*`, `AF_*`, `_SC_*`, ...) | 180 | 7 |

Seven types differ in some way; the other 89 are identical in size, alignment
and every field offset checked. The differences:

| | glibc | musl |
| --- | --- | --- |
| `ucontext_t` size | 968 | 936 |
| `regmatch_t` size / `rm_eo` offset | 8 / 4 | 16 / 8 |
| `regex_t.re_nsub` offset | 48 | 0 |
| `struct rusage` size | 144 | 272 |
| `struct sched_param` size | 4 | 48 |
| `sem_t` alignment | 8 | 4 |
| `struct cmsghdr` alignment | 8 | 4 |
| `BUFSIZ`, `FOPEN_MAX`, `TMP_MAX`, `HOST_NAME_MAX`, `NI_MAXHOST`, `SOMAXCONN`, `MB_LEN_MAX` | | all differ |

`jmp_buf`, `pthread_mutex_t`, `pthread_cond_t`, `fd_set`, `struct stat`,
`struct dirent`, `struct sigaction`, `struct termios`, the socket address
types and every `errno`, `open`, signal, socket, `mmap` and `sysconf` constant
tried are the same. `SIGSTKSZ`, `MINSIGSTKSZ` and `PTHREAD_STACK_MIN` are
`sysconf` calls in glibc and constants in musl, so they were not compared.

**The corpus.** A sysroot pack built from musl's headers, mapped onto the
system include directories, loaded with `TUR_JIT_SYSROOT`, Release build:

| headers | passed | failed | skipped | via `cc` |
| --- | --- | --- | --- | --- |
| glibc's (the host's) | 4238 | 22 | 71 | 19 |
| musl's | 4226 | 39 | 71 | 19 |

The 22 are the refinement and contract fixtures that fail on any Release
build. The 17 more under musl are all fibers, continuations and `call/cc`:
`async-await-channel`, `fiber-scheduler`, `scheduler-spawn-detached-frees-done`,
`region-escape-via-callcc`, eleven `r7rs-*` continuation and thread fixtures,
and the two docs-example fixtures that use them. That is where `ucontext_t`
is embedded by value in a struct the host and the JIT'd program both read
(`src/runtime/generated/tur_rt_split_decls.h`), so the 32-byte difference
moves every field after it. Not confirmed by fixing it.

**One shim was needed to get that far.** musl's `bits/alltypes.h` spells
`va_list` as `__builtin_va_list`, which c2mir does not know; the first
function body after `<stdio.h>` then fails with `syntax error on {`.
Including c2mir's own `<stdarg.h>` and predefining musl's `__DEFINED_va_list`
and `__DEFINED___isoc_va_list` guards from `features.h` fixes it.

## Fix directions

1. **Vendor musl's headers and embed them as a pack.** Generic headers plus
   the per-architecture `bits/`, under `external/` with musl's `COPYRIGHT`.
   The build turns the tree into a sysroot pack image compiled into
   `libturi`, the way `cmake/jit-embedded-headers.cmake` embeds `hamt.h`.
2. **Overlay the layouts that differ.** Pad `ucontext_t` to glibc's 968
   bytes, and give `regoff_t`, `regmatch_t` and `regex_t` glibc's layout. The
   others in the table are either larger in musl (safe) or alignment-only.
3. **Keep the two from drifting.** The probe above, as a test: compile it
   against the host's headers and against the embedded set and fail on any
   difference not on an allowlist. It runs wherever the host has headers,
   which is every CI machine.
4. **Use it as a fallback, not a default.** Loaded only when the host has no
   `<stdio.h>` and `TUR_JIT_SYSROOT` names nothing, so a machine with a
   toolchain keeps compiling against its own headers.

## What this does not cover

- **macOS.** Its libc is not musl's ABI, so musl's headers do not describe
  it. A machine without the Command Line Tools still needs a captured pack.
- **aarch64 Linux.** Nothing here was run on it. glibc's aarch64 `ucontext_t`
  is 4560 bytes and aligned to 16, which is its own overlay.
- **Functions with the same name and different meaning.** A layout probe
  cannot see that glibc's `strerror_r` symbol is the GNU one where musl's
  header declares the POSIX one. The corpus did not hit one; inline C could.
- **Windows**, which is
  [jit-windows-needs-the-mingw-include-dir](jit-windows-needs-the-mingw-include-dir.md).
