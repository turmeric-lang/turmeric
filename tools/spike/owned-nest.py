#!/usr/bin/env python3
"""owned-nest.py -- does compile time stay bounded when the forms the
owned-sig pass walks more than once are nested?

Three shapes, each nested DEPTH levels deep in one function:

  let    a `let` whose value is a `match` on its own local, bound by another
         `let` (let_needs_take: two trial walks, then the real one)
  match  a `match` on a named owner whose arm holds the next (match_needs_take:
         one trial walk, then the real one)
  while  a `while` inside a `while` (one dry turn, then the real one)

Each is compiled with `tur emit-c` with no flag and with the flag, and the
times are printed.  The check fails when a flagged compile takes more than
LIMIT seconds longer than the unflagged one, or is refused.

A fourth shape is timed and not checked, because it is a known limit:

  every  a `match` on a named owner whose arm moves its payload, nested, with
         the innermost arm reading every payload above it.  Each level's
         trial fails and its real walk follows, and the state the inner
         forms can read differs between the two, so nothing is remembered:
         the walks still double per level.  Printed as KNOWN, to depth 12.

  python3 tools/spike/owned-nest.py [--depths 4,8,12,16] [--limit 1.0]
                                    [--tur build/tur] [--flag=--enable=owned-sig]

TUR_OSIG_TRIAL_MEMO=0 in the environment turns the pass's remembered trial
answers off, which shows the growth this guards against (depth 8 takes about
ten seconds, depth 10 about forty: keep --depths small).
"""
import argparse, os, subprocess, sys, tempfile, time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def shape_let(d):
    def body(i):
        if i == 0:
            return "(fn [x : int] : int (+ x k))"
        return ("(let [h%d (let [o%d (T2 (fn [x : int] : int (+ x %d)) (fn [x : int] : int (* x k)))]\n"
                "  (match o%d (T2 f%d g%d) %s (T0) (fn [x : int] : int x)))]\n h%d)"
                % (i, i, i, i, i, i, body(i - 1), i))
    return ("(defdata Two (T2 (fn [int] int) (fn [int] int)) (T0))\n"
            "(defn pick [k : int] : (fn [int] int)\n %s)\n"
            "(defn main [] : int (println ((pick 5) 3)) 0)\n" % body(d))


def shape_match(d):
    def body(i):
        if i == 0:
            return "(vec-of k)"
        return ("(let [o%d (some (vec-of %d k))] (match o%d (Some v%d) (let [r%d %s] "
                "(do (vec-push! r%d (vec-len v%d)) r%d)) (None) (vec-of 9)))"
                % (i, i, i, i, i, body(i - 1), i, i, i))
    return ("(defn get [k : int] : (Vec int)\n %s)\n"
            "(defn main [] : int (println (vec-len (get 4))) 0)\n" % body(d))


def shape_while(d):
    def body(i):
        if i == 0:
            return "(vec-push! acc (vec-len (vec-of i0 k)))"
        return ("(let [^mut i%d 0] (while (< i%d 2) (do %s (set! i%d (+ i%d 1)))))"
                % (i, i, body(i - 1), i, i))
    return ("(defn run [k : int] : int\n (let [acc (vec-of 0) ^mut i0 0] (do %s (vec-len acc))))\n"
            "(defn main [] : int (println (run 4)) 0)\n" % body(d))


def shape_every(d):
    def body(i):
        if i == 0:
            return "(vec-push! cnt (+ %s))" % " ".join(["k", "0"] + ["(vec-len v%d)" % j for j in range(1, d + 1)])
        return ("(let [o%d (some (vec-of %d k))] (match o%d (Some v%d) (do %s (vec-push! acc v%d) 0) (None) 0))"
                % (i, i, i, i, body(i - 1), i))
    return ("(defn run [k : int] : int\n (let [acc (vec-of (vec-of 0)) cnt (vec-of 0)] "
            "(do %s (+ (vec-len cnt) (vec-len acc)))))\n"
            "(defn main [] : int (println (run 4)) 0)\n" % body(d))


SHAPES = (("let", shape_let), ("match", shape_match), ("while", shape_while))
KNOWN = (("every", shape_every),)


def compile_time(tur, flags, path):
    t0 = time.time()
    p = subprocess.run([tur] + flags + ["emit-c", path], stdout=subprocess.DEVNULL,
                       stderr=subprocess.PIPE, text=True,
                       env=dict(os.environ, TUR_NO_GLOBAL_SPICES="1"))
    return time.time() - t0, p.returncode, p.stderr


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--depths", default="4,8,12,16")
    ap.add_argument("--limit", type=float, default=1.0)
    ap.add_argument("--tur", default=os.path.join(REPO, "build", "tur"))
    ap.add_argument("--flag", default="--enable=owned-sig")
    a = ap.parse_args()
    depths = [int(x) for x in a.depths.split(",")]
    bad = 0
    print("%-6s %5s %8s %8s" % ("shape", "depth", "no flag", "flag"))
    with tempfile.TemporaryDirectory() as tmp:
        for name, gen in SHAPES + KNOWN:
            known = (name, gen) in KNOWN
            for d in depths:
                if known and d > 12:
                    continue
                path = os.path.join(tmp, "%s%d.tur" % (name, d))
                with open(path, "w") as f:
                    f.write(gen(d))
                off, rc0, err0 = compile_time(a.tur, [], path)
                on, rc1, err1 = compile_time(a.tur, [a.flag], path)
                note = ""
                if rc0 != 0:
                    note = "  (does not compile with no flag)"
                    bad += 1
                elif rc1 != 0:
                    note = "  REFUSED" if "TUR-E07" in err1 else "  FAILED"
                    bad += 1
                elif on - off > a.limit:
                    note = "  KNOWN (doubles per level)" if known else "  SLOW"
                    bad += 0 if known else 1
                print("%-6s %5d %7.2fs %7.2fs%s" % (name, d, off, on, note))
    print("owned-nest: %s" % ("ok" if not bad else "%d over the limit, refused or failed" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
