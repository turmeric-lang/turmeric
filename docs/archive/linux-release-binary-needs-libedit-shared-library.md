# The Linux release `tur` does not start without `libedit.so.2`

**Summary:** `bin/tur` in the Linux release archives links libedit
dynamically. A minimal image -- a bare `ubuntu` container, a slim CI base --
does not have that library, so the first `tur` command there is a loader
error, before `tur` prints anything of its own.

**Severity:** Low. One package fixes it, most installed systems already have
it (`openssh-client` depends on it), and the install guide names it. It is a
first-run failure in exactly the place a release archive is most often
unpacked, though: a container.

**Status: RESOLVED 2026-12-04.** On Linux the REPL loads libedit when it
starts instead of `tur` linking it -- the third fix direction below. `tur` has
no `DT_NEEDED` entry for libedit, so it starts on a bare image; where the
library is installed the REPL edits, completes and keeps history as before;
where it is not, it reads with `fgets` and says so once, to a terminal. See
[What landed](#what-landed).

## Repro (before the fix)

```
$ docker run --rm -v "$PWD/dist:/opt/turmeric:ro" ubuntu:24.04 /opt/turmeric/bin/tur --version
/opt/turmeric/bin/tur: error while loading shared libraries: libedit.so.2: cannot open shared object file: No such file or directory
$ docker run --rm -v "$PWD/dist:/opt/turmeric:ro" ubuntu:24.04 \
    sh -c 'apt-get update -qq && apt-get install -y -qq libedit2 >/dev/null && /opt/turmeric/bin/tur --version'
tur: the Turmeric compiler (v0.73.0)
```

The same on 22.04 and 26.04. `tests/check-ubuntu-lts.sh` prints what a bare
image lacks before it installs anything (`== missing on the bare image:
libedit.so.2`), so a second missing library would show up there.

## Root cause

`src/CMakeLists.txt:90` -- `find_library(LIBEDIT_LIB edit)` finds
`libedit.so`, and `tur` links it (`src/CMakeLists.txt:755`). `release.yml`
installs `libedit-dev` before it builds, so every release has the dependency.
Only the REPL uses it; `tur --version`, `tur build` and `tur run` do not, but
the loader resolves it at startup all the same.

Windows already avoids this: there `tur.exe` links libedit statically
(`CMakeLists.txt:119`), because a missing DLL was a silent exit 127.

## Fix directions

- **Link it statically on Linux too.** `libedit.a` is in `libedit-dev`; it
  pulls `libbsd.a`, `libmd.a` and `libtinfo.a` (`libbsd-dev`, `libmd-dev`,
  `libncurses-dev`). The release legs would install those and pass the
  archives to the link. `scripts/check-glibc-floor.sh` and the "missing on the
  bare image" line then say whether it worked.
- **Or build the release without libedit.** The REPL falls back to plain
  `fgets` (`src/CMakeLists.txt:96`): no line editing and no history, which is
  a real loss for the one command that uses it.
- **Or load it lazily** (`dlopen` at REPL start, fall back to `fgets`), which
  keeps editing where the library exists and costs nothing where it does not.

## What landed

**Why loading and not static linking.** Static linking would have been a
release-only code path: the release legs would install three more `-dev`
packages and link four archives, and every other Linux build -- CI's and a
contributor's -- would go on linking the shared library. That is the shape the
Windows comment in `CMakeLists.txt` warns about, a path first exercised while
cutting a release. Loading is the same path in every Linux build, so the suite
runs it on every PR. It also removes libedit as a BUILD dependency on Linux:
no header is read and nothing is linked, so a tree builds with no
`libedit-dev`, and gets line editing wherever `libedit2` is installed at run
time. The cost is that a machine with no libedit has a REPL without editing,
where a static link would have had it.

- `src/turi/repl.c`: `TURI_EDITLINE_DLOPEN`. `el_start()` runs once when the
  REPL starts and tries `libedit.so.2` (Debian, Ubuntu), `libedit.so.0`
  (Fedora, RHEL, Arch, openSUSE, Alpine) and `libedit.so`, binding the eight
  names the REPL uses: `readline`, `add_history`, `using_history`,
  `stifle_history`, `read_history`, `write_history`, and the variables
  `rl_line_buffer` and `rl_completion_entry_function`. Every use goes through
  `el_active()` / `EL()`, and the `fgets` reader is always compiled in.
- `src/CMakeLists.txt`: `TUR_EDITLINE_DLOPEN`, ON on Linux and OFF elsewhere.
  macOS and Windows link libedit as before -- it is part of macOS, and Windows
  links it statically. `-DTUR_EDITLINE_DLOPEN=OFF` links it on Linux too, for a
  distribution package that declares the dependency. When the build finds
  libedit outside the system directories (Homebrew on Linux, `/usr/local`, a
  Nix store), that path is compiled in as the first name to try, since no bare
  soname would reach it.
- `TUR_NO_LIBEDIT=1` turns line editing off, on every platform. It is also how
  the no-library path is tested on a machine that has the library.
- The release legs and CI's `ubuntu-lts` job no longer install `libedit-dev`.

## Verification

- `objdump -p build/tur` lists no libedit. Piped, the REPL answers and writes
  `~/.tur_history`; with `TUR_NO_LIBEDIT=1` it answers and writes none.
- Driven through a pseudo-terminal: a line edited in place with the arrow keys
  evaluates as edited; `:tutorial-pr<TAB>` completes to `:tutorial-progress`
  (the generator installed through the loaded library's variable); the up
  arrow recalls an earlier line.
- `tests/run-flags.sh`: `repl-no-libedit`, `repl-libedit-not-needed`,
  `repl-libedit-loaded`.
- `tests/check-ubuntu-lts.sh` now runs `tur --version` and a piped `tur repl`
  on the BARE image of each release, before any package is installed, and fails
  if `ldd` reports a missing library. After installing `libedit2` it checks
  that the REPL loaded it, which is what tests the soname list against each
  release. A tree built in `ubuntu:22.04` with no `libedit-dev` installed
  passes on 22.04, 24.04 and 26.04.

- The linked form, which macOS and Windows still use, built on Linux with
  `-DTUR_EDITLINE_DLOPEN=OFF`: `tur` needs `libedit.so.2` again, edits by
  default, and `TUR_NO_LIBEDIT=1` turns it off there too.
- The compiled-in path: configured with a copy of libedit outside the system
  directories, `LD_DEBUG=files` shows the REPL loading that copy first.
- `repl.c` compiles with `-Wall -Wextra -Werror -pedantic` in all three shapes
  (loaded, linked, neither), the first with clang as well as gcc.
- `bash tests/run.sh`: 4471 passed, 0 failed. The REPL ctest targets pass.

Not covered: Fedora, Arch and Alpine. `libedit.so.0` is their soname by their
package lists, not by a run here. macOS and Windows themselves: their path was
built and run on Linux only, and is first compiled there by CI.
