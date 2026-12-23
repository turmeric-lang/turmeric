#!/usr/bin/env python3
"""owned-probe-prints.py -- give each accepted probe a `;; prints:` line.

owned-probes.sh judged a probe by the sanitizers alone until hole 30, a wrong
answer with no sanitizer error.  This writes, into each probe that is expected
to build (`;; expect: clean` or `leak`) and has no `;; prints:` line yet, what
the probe prints with the flag OFF: the base compiler's answer.

A probe gets no line when its flag-off run cannot be trusted as the answer:
it does not build, a sanitizer reports an error (not a leak), it exits by a
signal, two runs print different things, or it prints nothing.  Those are
listed at the end.

  python3 tools/spike/owned-probe-prints.py [--dry-run] [--jobs N] [GLOB]
"""
import argparse, glob, os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
TUR = os.environ.get("TUR", os.path.join(ROOT, "build", "tur"))
CC_FLAGS = ("-O1 -g -std=c99 -Wall -Wfloat-conversion -fno-strict-aliasing "
            "-fsanitize=address -L" + os.path.join(os.path.dirname(TUR), "src"))


def answer(path, tmp):
    """(printed text or None, why not)"""
    name = os.path.basename(path)[:-4]
    exe = os.path.join(tmp, name + ".bin")
    env = dict(os.environ, TUR_NO_GLOBAL_SPICES="1", TUR_RUNTIME="source", TUR_CC_FLAGS=CC_FLAGS)
    b = subprocess.run([TUR, "build", path, "-o", exe], env=env, capture_output=True, text=True)
    if b.returncode != 0:
        return None, "does not build with the flag off"
    outs = []
    renv = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:exitcode=23")
    for _ in range(2):
        try:
            r = subprocess.run([exe], env=renv, capture_output=True, text=True, timeout=30,
                               errors="replace")
        except subprocess.TimeoutExpired:
            return None, "times out with the flag off"
        if r.returncode < 0:
            return None, "exits by signal %d with the flag off" % -r.returncode
        if r.returncode == 23 or "AddressSanitizer" in r.stderr:
            return None, "a sanitizer error with the flag off"
        outs.append(" ".join(r.stdout.split()))
    if outs[0] != outs[1]:
        return None, "two flag-off runs print different things"
    if not outs[0]:
        return None, "prints nothing"
    if not outs[0].isascii():
        return None, "prints non-ASCII text"
    return outs[0], ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("glob", nargs="?", default="*")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--jobs", type=int, default=1)
    a = ap.parse_args()
    todo = []
    for path in sorted(glob.glob(os.path.join(HERE, "probes", a.glob + ".tur"))):
        lines = open(path).read().split("\n")
        m = re.match(r";; expect: (\S+)", lines[0])
        if not m or m.group(1).split("+")[0] not in ("clean", "leak"):
            continue
        if any(l.startswith(";; prints:") for l in lines[:12]):
            continue
        todo.append(path)
    skipped, wrote = [], 0
    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(a.jobs) as ex:
        for path, (text, why) in zip(todo, ex.map(lambda p: answer(p, tmp), todo)):
            name = os.path.basename(path)[:-4]
            if text is None:
                skipped.append((name, why))
                continue
            wrote += 1
            if a.dry_run:
                print("%s: %s" % (name, text))
                continue
            lines = open(path).read().split("\n")
            at = 2 if len(lines) > 1 and lines[1].startswith(";; warns:") else 1
            lines.insert(at, ";; prints: " + text)
            open(path, "w").write("\n".join(lines))
    for name, why in skipped:
        print("NO LINE %s: %s" % (name, why))
    print("owned-probe-prints: %d written, %d left without a line, of %d" % (wrote, len(skipped), len(todo)))


if __name__ == "__main__":
    sys.exit(main())
