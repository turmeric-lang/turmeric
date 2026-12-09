# The build stops at configure-time header generation on CMake 3.22

**Summary:** `cmake/jit-embedded-headers.cmake` wrapped its byte table with a
regular expression of seventeen parenthesised groups. CMake 3.22 -- the one
Ubuntu 22.04 installs, and above the 3.20 `CMakeLists.txt` asks for -- refuses
that expression, so a default build (the JIT is on by default) failed there.

**Status: RESOLVED 2026-12-04.** The expression is one group of 80 characters.
CI's `ubuntu-lts` job builds with Ubuntu 22.04's own `/usr/bin/cmake` and fails
if that stops being 3.22.

**Severity:** Medium. A source build on a stock Ubuntu 22.04 did not get
through its first minute, and two guides tell the reader to do exactly that:
`devcontainer-guide.md` (an Ubuntu 22.04 container whose `postCreateCommand`
is the cmake build) and `cloudflare-deployment-guide.md` (a `FROM ubuntu:22.04`
builder stage with apt's `cmake`).

## Repro (before the fix)

In an `ubuntu:22.04` container with `build-essential cmake libedit-dev`:

```
$ cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5
$ cmake --build build -j
...
RegularExpression::compile(): Too many parentheses.
CMake Error at cmake/jit-embedded-headers.cmake:...  (string):
  string sub-command REGEX, mode REPLACE failed to compile regex ...
```

The script runs at build time, as the custom command that writes
`jit_embedded_headers.h`.

## Root cause

The file turns each bundled header into a C byte array, `0xNN,` per byte, and
then breaks the row every sixteen bytes:

```cmake
string(REGEX REPLACE "((0x..,)(0x..,) ... sixteen of them ...)" "\\1\n  " ...)
```

Sixteen inner groups and the one around them. The regex engine CMake 3.22
carries has a small fixed number of group slots and fails the compile; 3.28.3
accepts the same expression. Only the outer group was ever used.

## Why CI did not see it

Every Linux job ran on a GitHub-hosted image, and those carry a current CMake
in `/usr/local/bin`, ahead of the distribution's on `PATH`. Even a job on
`ubuntu-22.04` builds with that one unless it calls `/usr/bin/cmake` by path.
It surfaced the first time the tree was built inside a plain `ubuntu:22.04`
container, while checking that the release archives could be built on the
oldest supported Ubuntu LTS.

## Fix

```cmake
string(REPEAT "." 80 _row)
string(REGEX REPLACE "(${_row})" "\\1\n  " _bytes "${_bytes}")
```

Sixteen `0xNN,` are 80 characters, so one group of 80 breaks the row in the
same places. The generated `jit_embedded_headers.h` is byte-identical before
and after (compared on CMake 3.28.3, which runs both spellings).

## Verification

- The tree configures and builds, all targets, Release, `-Werror`, in an
  `ubuntu:22.04` container with gcc 11.4.0 and cmake 3.22.1.
- `ubuntu-lts` in `.github/workflows/ci.yml` installs the distribution's
  `cmake` and configures and builds with `/usr/bin/cmake`, after asserting that
  it reports 3.22.

`cmake_minimum_required` still says 3.20. Nothing builds with 3.20 or 3.21, so
3.22 is the oldest CMake this project can claim from evidence.
