# Nothing in CI builds turmeric against an older glibc

**Summary:** Every Linux job in `.github/workflows/ci.yml` runs on
`ubuntu-latest`. A source that leans on something only newer glibc declares
without a feature macro therefore builds green here and fails for anyone on an
older distribution. One such case shipped in `v0.73.0`; it is fixed, but the
gap that let it through is not.

**Status: RESOLVED 2026-12-04.** CI has an `ubuntu-lts` job
(`.github/workflows/ci.yml`) on `ubuntu-22.04`, glibc 2.35. It builds every
target in Release with the default options and with the distribution's own
CMake, then compiles and runs one program and runs one under the JIT, so the
emitted preamble and c2mir's read of the system headers go through the older
glibc too. It runs no fixture suite. Its first step fails the job if the
runner's glibc is not 2.35, so an image label that moves cannot quietly turn
it into a second `ubuntu-latest` build.

**The decision this report left open is made: the Linux release archives
support every Ubuntu LTS in standard support** -- 22.04, 24.04 and 26.04 today
-- so they are built on the oldest. `tests/check-ubuntu-lts.sh` holds the list
and the floor (glibc 2.35), and says how to move it when 22.04 leaves standard
support in April 2027. What that took:

- **The archives were built on `ubuntu-latest` and did not start on 22.04.**
  glibc 2.38's headers redirect `strtoul` to `__isoc23_strtoul` under
  `_GNU_SOURCE`, so a `tur` built on 24.04 imports
  `__isoc23_strtoul@GLIBC_2.38` and 22.04 answers ``version `GLIBC_2.38' not
  found``. `release.yml`'s Linux legs now run on `ubuntu-22.04` and
  `ubuntu-22.04-arm`; built there the same source needs nothing newer than
  glibc 2.34.
- **A source build on stock 22.04 failed for a second reason**, CMake 3.22:
  [build-fails-on-cmake-3-22](build-fails-on-cmake-3-22.md).
- **The claim is tested, not inferred.** `scripts/check-glibc-floor.sh` reads
  the newest glibc symbol version `bin/tur` imports and fails above the floor.
  `tests/check-ubuntu-lts.sh` then mounts the staged release tree read-only
  into a container of each release, with that release's own gcc, where `tur`
  must start, compile and run a program, build the two libturi embedders, and
  run the JIT without falling back to cc. The `ubuntu-lts` job runs it on
  every PR and `release.yml` runs it on each Linux archive before upload.

Measured before it landed, in real containers: a tree built in `ubuntu:22.04`
(gcc 11.4.0, cmake 3.22.1, `-Werror`) passes on 22.04 (gcc 11.4), 24.04 (gcc
13.3) and 26.04 (gcc 15.2, glibc 2.43). The same commit built in
`ubuntu:24.04` fails the floor check, naming `__isoc23_strtoul` and
`__isoc23_strtoull`, and does not start in the 22.04 container -- so the check
refuses what the release used to publish.

On a bare image `tur` also needed `libedit.so.2`; fixed the same day:
[linux-release-binary-needs-libedit-shared-library](linux-release-binary-needs-libedit-shared-library.md).

**Severity:** Low. It bites downstream builders, not users of the release
tarballs, and each instance is a one-line fix once seen.

## The instance that shipped

`src/jit_engine.c` and `src/turi/jit_ffi.c` call `dlsym(RTLD_DEFAULT, ...)`.
glibc before 2.36 declares `RTLD_DEFAULT` only under `_GNU_SOURCE`;
`src/CMakeLists.txt` asks for `_DEFAULT_SOURCE` on top of `-std=c11`. Newer
glibc follows POSIX.1-2024 and exposes it unconditionally, so `ubuntu-latest`
(2.39) compiles it and Ubuntu 22.04 (2.35) does not. With the JIT on, which is
the default:

```
src/turi/jit_ffi.c:419:18: error: 'RTLD_DEFAULT' undeclared (first use in this function)
src/jit_engine.c:991:17: error: 'RTLD_DEFAULT' undeclared (first use in this function)
```

Found by `turmeric-godot`'s CI, whose Linux legs build `libturi.a` on
`ubuntu-22.04` so the shipped extension loads on an older glibc, the first
time its pin moved past the JIT (turmeric-godot#7).

Fixed 2026-11-24: both files define `_GNU_SOURCE` before their first include.
The guard is easy to see without a 22.04 machine -- compiled the way turmeric
compiles it, `<dlfcn.h>` leaves `__USE_GNU` undefined, and that macro is what
2.35's header puts `RTLD_DEFAULT` behind.

## Fix direction

Give one Linux job an older base (`ubuntu-22.04`, or a container with an older
glibc) that builds `tur` and `libturi` with the default options. It need not
run the suite; the failure mode is a compile error. Worth deciding at the same
time what the oldest supported glibc is, since the release tarballs are built
on `ubuntu-latest` too and carry that glibc's symbol versions.
