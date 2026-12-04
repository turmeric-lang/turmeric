# The Linux release `tur` does not start without `libedit.so.2`

**Summary:** `bin/tur` in the Linux release archives links libedit
dynamically. A minimal image -- a bare `ubuntu` container, a slim CI base --
does not have that library, so the first `tur` command there is a loader
error, before `tur` prints anything of its own.

**Severity:** Low. One package fixes it, most installed systems already have
it (`openssh-client` depends on it), and the install guide names it. It is a
first-run failure in exactly the place a release archive is most often
unpacked, though: a container.

**Status:** Open. Filed 2026-12-04, found while running the archives on every
supported Ubuntu LTS (`tests/check-ubuntu-lts.sh`).

## Repro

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

Whichever is chosen, `tests/check-ubuntu-lts.sh` should then run
`tur --version` BEFORE its `apt-get install`, and drop `libedit2` from the
install list.
