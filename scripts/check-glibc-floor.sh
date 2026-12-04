#!/usr/bin/env bash
# scripts/check-glibc-floor.sh -- no ELF file here needs a glibc newer than <floor>.
#
# A binary runs on a glibc at least as new as the newest symbol version it
# imports, and not on an older one: it stops at startup with
#
#   ./tur: /lib/x86_64-linux-gnu/libc.so.6: version `GLIBC_2.38' not found
#
# Which versions it imports is decided by the glibc it was BUILT against, not
# by its source.  Built on Ubuntu 24.04 (glibc 2.39), `tur` imports
# `__isoc23_strtoul@GLIBC_2.38` -- glibc 2.38's headers redirect `strtoul` to
# it under _GNU_SOURCE -- and so does not start on Ubuntu 22.04 (glibc 2.35).
# Built on 22.04 the same source imports nothing newer than 2.34 and runs on
# every later release.  That is why the Linux release archives are built on
# the oldest Ubuntu LTS still in standard support (.github/workflows/release.yml),
# and this is the check that they were.
#
# It reads the dynamic symbol table, so it has nothing to say about a static
# archive: an object file's undefined symbols carry no version until they are
# linked.  The archives are covered by linking a program against them ON the
# floor release, which tests/check-ubuntu-lts.sh and release.yml both do.
#
# Usage: bash scripts/check-glibc-floor.sh <floor> <file>...
#        e.g. bash scripts/check-glibc-floor.sh 2.35 dist/bin/tur
# Exit: 0 every file is within the floor, 1 one is not, 2 usage or no objdump.

set -u

if [ "$#" -lt 2 ]; then
    echo "usage: $0 <floor, e.g. 2.35> <elf-file>..." >&2
    exit 2
fi
floor=$1; shift
case $floor in
    [0-9]*.[0-9]*) ;;
    *) echo "check-glibc-floor: '$floor' is not a glibc version (want e.g. 2.35)" >&2; exit 2 ;;
esac
if ! command -v objdump >/dev/null 2>&1; then
    echo "check-glibc-floor: objdump not found (binutils)" >&2
    exit 2
fi

# newer A B: is version A newer than version B?
newer() {
    [ "$1" != "$2" ] && [ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | tail -1)" = "$1" ]
}

rc=0
for f in "$@"; do
    if [ ! -f "$f" ]; then
        echo "FAIL $f -- no such file"
        rc=1
        continue
    fi
    # `objdump -T` rows end "... (GLIBC_2.38)  __isoc23_strtoul" or, for the
    # default version, "... GLIBC_2.34  __libc_start_main".
    if ! table=$(objdump -T "$f" 2>/dev/null); then
        echo "FAIL $f -- objdump cannot read its dynamic symbols (not a dynamic ELF file?)"
        rc=1
        continue
    fi
    versions=$(printf '%s\n' "$table" | grep -oE 'GLIBC_[0-9]+(\.[0-9]+)+' | sed 's/^GLIBC_//' | sort -uV)
    if [ -z "$versions" ]; then
        echo "FAIL $f -- imports no versioned glibc symbol; is it statically linked or not a glibc binary?"
        rc=1
        continue
    fi
    newest=$(printf '%s\n' "$versions" | tail -1)
    if newer "$newest" "$floor"; then
        echo "FAIL $f -- needs glibc $newest, above the floor of $floor:"
        for v in $versions; do
            newer "$v" "$floor" || continue
            printf '%s\n' "$table" | grep -E "GLIBC_${v//./\\.}\)?[[:space:]]" \
                | awk -v v="$v" '{ printf "    %s (GLIBC_%s)\n", $NF, v }' | sort -u
        done
        rc=1
    else
        echo "PASS $f -- newest glibc symbol version it needs is $newest (floor $floor)"
    fi
done
exit $rc
