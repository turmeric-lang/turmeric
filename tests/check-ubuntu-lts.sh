#!/usr/bin/env bash
# tests/check-ubuntu-lts.sh -- a staged release tree runs on every supported Ubuntu LTS.
#
# THE POLICY, written down once, here: the Linux release archives support every
# Ubuntu LTS that is still in standard support.  UBUNTU_LTS below is that list,
# oldest first.  The oldest is the FLOOR: the archives are built on it
# (.github/workflows/release.yml, and the `ubuntu-lts` job in ci.yml), because
# a binary runs on the glibc it was built against and on every newer one, and
# on no older one (scripts/check-glibc-floor.sh says why).
#
# Until 2026-12 the archives were built on `ubuntu-latest` -- 24.04, glibc 2.39
# -- and needed glibc 2.38, so they did not start on 22.04 at all
# (docs/archive/linux-glibc-baseline-untested-in-ci.md).
#
# What this checks, given a tree staged by scripts/stage-release.sh:
#
#   1. bin/tur imports no glibc symbol newer than the floor's.
#   2. In a container of EACH release in UBUNTU_LTS, with that release's own C
#      compiler and nothing of this checkout but the staged tree (mounted
#      read-only): on the bare image, before a single package is installed,
#      bin/tur wants no shared library the image lacks, `tur --version` starts
#      and `tur repl` answers; then, with gcc installed, a program compiles,
#      links against the staged runtime archives, and prints the right answer;
#      a libturi embedder does the same; the program runs under `tur jit`, on
#      the engine and not on its fallback to cc; and with libedit2 installed
#      the REPL finds it and turns line editing on.
#
# Step 2 on the floor is what covers the static archives, which step 1 cannot
# read; on the newer releases it is what shows that objects built on the floor
# still link and run against a newer glibc and a newer compiler.
#
# MOVING THE FLOOR.  When the oldest entry leaves standard support (22.04:
# April 2027), drop it here, set FLOOR_GLIBC to the next entry's glibc, and
# move the two `runs-on:` labels that build on it -- release.yml's Linux legs
# and ci.yml's `ubuntu-lts` job.  When a new LTS ships, append it.
#
# Usage: bash tests/check-ubuntu-lts.sh <staged-dist-dir> [release ...]
#        (releases default to all of UBUNTU_LTS; name some to run only those)
# Environment:
#   TUR_LTS_DOCKER_ARGS  extra `docker run` arguments, e.g. proxy settings
#   TUR_LTS_IMAGE        image name without the tag (default: ubuntu)
# Exit: 0 all pass, 1 a check failed, 2 usage / no docker.

set -u
cd "$(dirname "$0")/.."
REPO="$(pwd -P)"

UBUNTU_LTS=(22.04 24.04 26.04)
FLOOR_GLIBC=2.35            # glibc of UBUNTU_LTS[0]

if [ "$#" -lt 1 ]; then
    echo "usage: $0 <staged-dist-dir> [release ...]" >&2
    exit 2
fi
DIST=$1; shift
case $DIST in /*) ;; *) DIST="$OLDPWD/$DIST" ;; esac
if [ ! -x "$DIST/bin/tur" ]; then
    echo "check-ubuntu-lts: $DIST/bin/tur not found -- stage a tree with scripts/stage-release.sh first" >&2
    exit 2
fi
[ "$#" -gt 0 ] && UBUNTU_LTS=("$@")
IMAGE=${TUR_LTS_IMAGE:-ubuntu}

PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); echo "PASS $1"; }
fail() { FAIL=$((FAIL + 1)); echo "FAIL $1 -- $2"; }

# ---------------------------------------------------------------------------
# 1. The glibc floor.
# ---------------------------------------------------------------------------
if out=$(bash scripts/check-glibc-floor.sh "$FLOOR_GLIBC" "$DIST/bin/tur" 2>&1); then
    pass "glibc-floor ($out)"
else
    fail "glibc-floor" "bin/tur was not built on Ubuntu ${UBUNTU_LTS[0]} or older:"
    printf '%s\n' "$out" | sed 's/^/    /'
fi

# ---------------------------------------------------------------------------
# 2. Each release, in a container.
# ---------------------------------------------------------------------------
if ! command -v docker >/dev/null 2>&1 || ! docker info >/dev/null 2>&1; then
    echo "check-ubuntu-lts: docker is not available, so no release was run" >&2
    echo "ubuntu-lts summary: $PASS passed, $FAIL failed, containers NOT run"
    exit 2
fi

# What runs inside.  /opt/turmeric is the staged tree, /sdk the two embedder
# programs; both read-only, as an installed toolchain is.
read -r -d '' INNER <<'INNER_EOF' || true
set -u
export DEBIAN_FRONTEND=noninteractive
. /etc/os-release
echo "== $PRETTY_NAME, $(getconf GNU_LIBC_VERSION)"
bad=0
no() { echo "NO $1"; bad=1; }

export PATH=/opt/turmeric/bin:$PATH
mkdir -p /work && cd /work

# ON THE BARE IMAGE, before anything is installed.  bin/tur must want no
# shared library the image lacks, start, and run a REPL -- with no line
# editing, since libedit is not there to load.  It used to link libedit and
# die in the loader here, for every command
# (docs/archive/linux-release-binary-needs-libedit-shared-library.md).
missing=$(ldd /opt/turmeric/bin/tur 2>&1 | grep '=> not found' | awk '{print $1}' | tr '\n' ' ')
[ -z "$missing" ] || no "bin/tur needs a library a bare image lacks: $missing"
tur --version || no "tur --version (bare image)"
mkdir -p /work/bare
out=$(printf '(+ 40 2)\n' | HOME=/work/bare tur repl 2>&1)
case "$out" in
    *"=> 42"*) ;;
    *) no "tur repl on the bare image"; printf '%s\n' "$out" | sed 's/^/    /' | tail -20 ;;
esac

# A C compiler and libc headers, so it can build: the packages the install
# guide names, and no -dev package beyond libc's.
(apt-get update -qq || { sleep 20; apt-get update -qq; }) >/dev/null 2>&1
if ! apt-get install -y -qq --no-install-recommends gcc libc6-dev >/tmp/apt.log 2>&1; then
    tail -5 /tmp/apt.log
    echo "NO apt-get install (the check could not run; not a verdict on tur)"
    exit 3
fi
echo "== $(gcc --version | head -1)"

# A float with a fraction, so a truncation shows; a string; an int.
cat > hello.tur <<'TUR_EOF'
(defn main [] : int
  (println "hello from the archive")
  (println (* 1.5 4.5))
  (println (+ 40 2))
  0)
TUR_EOF
want='hello from the archive
6.75
42'

out=$(tur run hello.tur 2>&1)
[ "$out" = "$want" ] || { no "tur run hello.tur"; printf '%s\n' "$out" | sed 's/^/    /' | head -20; }

out=$(tur jit hello.tur 2>&1)
case "$out" in
    *TUR-W0070*) no "tur jit hello.tur: the engine fell back to cc"; printf '%s\n' "$out" | sed 's/^/    /' | head -20 ;;
    *"$want"*)   ;;
    *)           no "tur jit hello.tur"; printf '%s\n' "$out" | sed 's/^/    /' | head -20 ;;
esac

# libturi embedders: the whole header closure, and -lturi from the staged lib/.
for prog in turi-eval scheme-eval; do
    cp "/sdk/$prog.tur" .
    out=$(tur run "$prog.tur" 2>&1)
    [ "$(printf '%s\n' "$out" | tail -1)" = 42 ] || {
        no "tur run $prog.tur (a libturi embedder)"; printf '%s\n' "$out" | sed 's/^/    /' | tail -20; }
done

# Line editing, where the distribution's libedit IS installed.  The REPL loads
# it by soname when it starts, and the soname is the distribution's choice, so
# this is asked of each release.  The history file is the evidence: the REPL
# writes one on exit only when editing is on.
if apt-get install -y -qq --no-install-recommends libedit2 >/tmp/apt.log 2>&1; then
    mkdir -p /work/edit
    printf '(+ 40 2)\n' | HOME=/work/edit tur repl >/dev/null 2>&1
    [ -s /work/edit/.tur_history ] || no "tur repl did not load libedit ($(ls /usr/lib/*/libedit.so* 2>/dev/null | tr '\n' ' '))"
    [ ! -e /work/bare/.tur_history ] || no "tur repl wrote a history file with no libedit installed"
else
    tail -5 /tmp/apt.log
    no "apt-get install libedit2"
fi
exit $bad
INNER_EOF

for rel in "${UBUNTU_LTS[@]}"; do
    name="ubuntu-$rel"
    log=$(mktemp -t tur-lts-XXXXXX)
    # shellcheck disable=SC2086
    printf '%s\n' "$INNER" | docker run --rm -i ${TUR_LTS_DOCKER_ARGS:-} \
        -v "$DIST:/opt/turmeric:ro" -v "$REPO/tests/release-sdk:/sdk:ro" \
        "$IMAGE:$rel" sh -s > "$log" 2>&1
    rc=$?
    sed 's/^/    /' "$log"
    case $rc in
        0) pass "$name" ;;
        3) fail "$name" "the container could not install a C compiler; nothing was checked" ;;
        *) fail "$name" "exit $rc; see the NO lines above" ;;
    esac
    rm -f "$log"
done

echo
echo "ubuntu-lts summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
