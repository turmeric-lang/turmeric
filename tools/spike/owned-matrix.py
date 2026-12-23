#!/usr/bin/env python3
"""tools/spike/owned-matrix.py -- every combination of a few ownership shapes,
built with --enable=owned-sig and without, under AddressSanitizer.

Why this exists
---------------
tools/spike/owned-fuzz.py draws programs at random, and its two 20-seed runs
of 2026-12-23 each found a use of freed memory in the same place: a function
value (bare, in a struct, in a sum) whose free both this pass and the base
compiler believed was theirs, mostly in a function that may perform.  A
random draw meets such a pair of shapes only now and then.  This writes ALL
of them, for three questions:

  handoff  a value built by the caller and handed to a callee: 4 types x 7
           callee bodies (reads it, puts it in a sum, in a struct, in a
           global, hands it on, through `ident`) x 6 callers x with/without
           a `perform` in the caller                               336
  capture  a lambda that captures the value: 4 types x 7 sources of the
           value (local, parameter, fresh match payload, payload of a named
           sum read twice, struct field, global, ^mut local) x 7 things done
           with the lambda (called, passed, read beside it, stored in a
           global, through `ident`, captured by a second lambda, made twice,
           stored in a struct local, stored in a sum local) x 3 places for
           a `perform`                                              756
  alias    a second name for the value: 4 types x 4 kinds of first name x 6
           ways to make the second (`ident`, plain, `ident` twice, `if`,
           `pick`, a match payload) x 5 uses x with/without a `perform`  960

The four types are a bare function value, a struct holding one, a sum of
two, and an Option of one.  Each program prints, so a wrong answer shows as
a difference between the two builds.

What it reports, per matrix: programs the flag refuses; memory errors or
crashes (flag only -- a FAILURE; flag on and off -- a base-compiler bug the
flag does not stop); programs whose output differs; leaks, and the ones
where the flag-on build leaks MORE than the flag-off one (the pass took a
free from the base compiler and did not make it).  Exit status 1 when there
is a flag-only error, an output difference, or a program not in
--more-ok that leaks more.

usage:  python3 tools/spike/owned-matrix.py [--only handoff|capture|alias]
            [--jobs N] [--out DIR] [--flag-on-only] [--flag=--enable=<flag>]
        python3 tools/spike/owned-matrix.py --print NAME     (one program)
env:    TUR=<path to tur>  (default ./build/tur)
"""
import argparse, itertools, os, re, subprocess, sys, tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TUR = os.environ.get("TUR", os.path.join(ROOT, "build", "tur"))
FLAG = "--enable=owned-sig"

PRE = '''(defeffect Ask [n : int] : int)
(defstruct Hd [f : (fn [int] int) n : int])
(defdata Two (T2 (fn [int] int) (fn [int] int)) (T0))
(defstruct WF [x : (fn [int] int) n : int])
(defstruct WH [x : Hd n : int])
(defstruct WT [x : Two n : int])
(defstruct WO [x : (Option (fn [int] int)) n : int])
(def ^mut gF : (fn [int] int) (fn [x : int] : int x))
(def ^mut gH : Hd (Hd (fn [x : int] : int x) 0))
(def ^mut gT : Two (T0))
(def ^mut gO : (Option (fn [int] int)) (:: (None) (Option (fn [int] int))))
(def ^mut gL : (fn [int] int) (fn [x : int] : int x))
(defn adder [k : int] : (fn [int] int) (fn [x : int] : int (+ x k)))
(defn lenf [v : (Vec int)] : (fn [int] int) (fn [x : int] : int (+ x (vec-len v))))
(defn mkh [k : int] : Hd (Hd (fn [x : int] : int (+ x k)) k))
(defn somef [k : int] : (Option (fn [int] int)) (Some (fn [x : int] : int (+ x k))))
(defn mkt [k : int] : Two (T2 (adder k) (adder 2)))
(defn ident [A] [x : A] : A x)
(defn pick [A] [c : int a : A b : A] : A (if (> c 0) a b))
(defn app [f : (fn [int] int) x : int] : int (f x))
'''
TY = {
 'F': dict(t='(fn [int] int)', fresh='(lenf (vec-of 8 0 6))', use=lambda e: f'({e} 1)'),
 'H': dict(t='Hd', fresh='(mkh 3)', use=lambda e: f'((. {e} f) 1)'),
 'T': dict(t='Two', fresh='(mkt 1)', use=lambda e: f'(match {e} (T2 a b) (+ (a 1) (b 1)) (T0) 0)'),
 'O': dict(t='(Option (fn [int] int))', fresh='(somef 2)', use=lambda e: f'(match {e} (Some m) (m 1) (None) 0)'),
}
PF = '(println (perform (Ask 1)))'
def wrap_main(cps, tail='(println 0)'):
    call = '(handle (case0) (Ask [n] r) (resume r (+ n 98)))' if cps else '(case0)'
    return f'(defn main [] : int (println {call}) {tail} 0)\n'

def callee(k, ty):
    T = TY[ty]; t = T['t']; use = T['use']
    if k == 'k0': body = use('p')
    elif k == 'k1': body = f'(match (Some p) (Some q) {use("q")} (None) 3)'
    elif k == 'k2': body = f'(let [w (W{ty} p 1)] {use("(. w x)")})'
    elif k == 'k3': body = f'(do (set! g{ty} p) 2)'
    elif k == 'k4': body = f'(u1 p)'
    elif k == 'k5': body = f'(let [w (W{ty} (ident p) 1)] {use("(. w x)")})'
    elif k == 'k6': body = f'(let [q (ident p)] {use("q")})'
    s = ''
    if k == 'k4': s += f'(defn u1 [p : {t}] : int (match (Some p) (Some q) {use("q")} (None) 3))\n'
    return s + f'(defn u [p : {t}] : int {body})\n'
def caller(c, ty, cps):
    T = TY[ty]; fresh = T['fresh']; use = T['use']
    pf = '(println (perform (Ask 1)))' if cps else '(println 99)'
    if c == 'c1': body = f'(do {pf} (u {fresh}))'
    elif c == 'c2': body = f'(let [x {fresh}] (do {pf} (u x)))'
    elif c == 'c3': body = f'(let [x {fresh}] (do (println {use("x")}) {pf} (u x)))'
    elif c == 'c4': body = f'(let [x {fresh}] (do {pf} (let [r (u x)] (do {pf} r))))'
    elif c == 'c5': body = f'(let [^mut x {fresh}] (do {pf} (u x)))'
    elif c == 'c6': body = f'(do {pf} (+ (u {fresh}) (u {fresh})))'
    return f'(defn case0 [] : int {body})\n'
def main_(ty, k, cps):
    call = '(handle (case0) (Ask [n] r) (resume r (+ n 98)))' if cps else '(case0)'
    tail = f'(println {TY[ty]["use"](f"g{ty}")})' if k == 'k3' else '(println 0)'
    return f'(defn main [] : int (println {call}) {tail} 0)\n'
def main_(ty, k, cps):
    call = '(handle (case0) (Ask [n] r) (resume r (+ n 98)))' if cps else '(case0)'
    tail = f'(println {TY[ty]["use"](f"g{ty}")})' if k == 'k3' else '(println 0)'
    return f'(defn main [] : int (println {call}) {tail} 0)\n'

PRE_HANDOFF = ''.join(l + '\n' for l in PRE.splitlines()
                      if not l.startswith(('(def ^mut gL', '(defn pick', '(defn app')))

def handoff():
    out = {}
    for ty, k, c, cps in itertools.product('FHTO', ['k0', 'k1', 'k2', 'k3', 'k4', 'k5', 'k6'],
                                           ['c1', 'c2', 'c3', 'c4', 'c5', 'c6'], [0, 1]):
        out[f'{ty}{k}{c}{"e" if cps else "d"}'] = (PRE_HANDOFF + callee(k, ty) + caller(c, ty, cps)
                                                  + main_(ty, k, cps))
    return out

def capture():
    out = {}
    for ty, s, l, mode in itertools.product('FHTO', range(1, 8), range(1, 10), 'dem'):
        T = TY[ty]; t = T['t']; fresh = T['fresh']; use = T['use']
        v = {5: '(. w x)', 6: f'g{ty}'}.get(s, 'v')
        lam = f'(fn [x : int] : int (+ x {use(v)}))'
        mid = PF if mode == 'm' else '(println 7)'
        if l == 1: body = f'(let [f {lam}] (do {mid} (f 1)))'
        elif l == 2: body = f'(do {mid} (app {lam} 1))'
        elif l == 3: body = f'(let [f {lam}] (do {mid} (+ (f 1) {use(v)})))'
        elif l == 4: body = f'(do (set! gL {lam}) {mid} (gL 1))'
        elif l == 5: body = f'(let [f (ident {lam})] (do {mid} (f 1)))'
        elif l == 6: body = f'(let [f {lam}] (let [g (fn [y : int] : int (f y))] (do {mid} (g 1))))'
        elif l == 7: body = f'(let [f {lam}] (do {mid} (+ (app f 1) (app {lam} 2))))'
        elif l == 8: body = f'(let [f {lam}] (let [k (WF f 1)] (do {mid} ((. k x) 1))))'
        elif l == 9: body = (f'(let [f {lam}] (let [k (Some f)] (do {mid} '
                             f'(match k (Some m) (m 1) (None) 0))))')
        if mode == 'e': body = f'(do {PF} {body})'
        pre = ''
        if s == 1: c = f'(let [v {fresh}] {body})'
        elif s == 2:
            pre = f'(defn case0p [v : {t}] : int {body})\n'; c = f'(case0p {fresh})'
        elif s == 3: c = f'(match (Some {fresh}) (Some v) {body} (None) 0)'
        elif s == 4: c = f'(let [o (Some {fresh})] (+ (match o (Some v) {body} (None) 0) (match o (Some v) {use("v")} (None) 0)))'
        elif s == 5: c = f'(let [w (W{ty} {fresh} 1)] {body})'
        elif s == 6: c = f'(do (set! g{ty} {fresh}) {body})'
        elif s == 7: c = f'(let [^mut v {fresh}] {body})'
        tail = '(println (gL 5))' if l == 4 else '(println 0)'
        out[f'{ty}s{s}l{l}{mode}'] = PRE + pre + f'(defn case0 [] : int {c})\n' + wrap_main(mode != 'd', tail)
    return out

def alias():
    out = {}
    for ty, n, a, z, mode in itertools.product('FHTO', range(1, 5), range(1, 7), range(1, 6), 'de'):
        T = TY[ty]; t = T['t']; fresh = T['fresh']; use = T['use']
        h = f'g{ty}' if n == 4 else 'h'
        if z == 1: zb = '0'
        elif z == 2: zb = use('g2')
        elif z == 3: zb = f'(+ {use("g2")} {use(h)})'
        elif z == 4: zb = f'(do (set! g{ty} g2) 1)' if n != 4 else f'(do (set! gL (fn [x : int] : int (+ x {use("g2")}))) 1)'
        elif z == 5: zb = use(h)
        if mode == 'e': zb = f'(do {PF} {zb})'
        if a == 1: ab = f'(let [g2 (ident {h})] {zb})'
        elif a == 2: ab = f'(let [g2 {h}] {zb})'
        elif a == 3: ab = f'(let [g2 (ident (ident {h}))] {zb})'
        elif a == 4: ab = f'(let [g2 (if (> 2 1) {h} {fresh})] {zb})'
        elif a == 5: ab = f'(let [g2 (pick 1 {h} {fresh})] {zb})'
        elif a == 6: ab = f'(match (Some {h}) (Some g2) {zb} (None) 0)'
        pre = ''
        if n == 1: c = f'(let [h {fresh}] {ab})'
        elif n == 2: c = f'(let [^mut h {fresh}] {ab})'
        elif n == 3:
            pre = f'(defn case0p [h : {t}] : int {ab})\n'; c = f'(case0p {fresh})'
        elif n == 4: c = f'(do (set! g{ty} {fresh}) {ab})'
        tail = f'(println {use("g" + ty)})' if (z == 4 and n != 4) else ('(println (gL 5))' if z == 4 else '(println 0)')
        out[f'{ty}n{n}a{a}z{z}{mode}'] = PRE + pre + f'(defn case0 [] : int {c})\n' + wrap_main(mode != 'd', tail)
    return out


MATRICES = {'handoff': handoff, 'capture': capture, 'alias': alias}

# Programs known to leak more with the flag than without, each with its
# reason in the plan (docs/upcoming/owned-signatures-spike-plan.md):
#   alias Fn3a5z*d -- a value that is one of two owners (`pick` of a
#   parameter and a fresh value): the either-owner leak, finding 3.
#   capture *l8* -- a named lambda moved into a local struct: what it
#   captured is given up, where the base compiler frees it (probe n543,
#   OPEN).  Fs3l5d -- the same through `ident`, for a function value a
#   `match` took out of a fresh sum.
MORE_OK = {'alias': {'Fn3a5z1d', 'Fn3a5z2d', 'Fn3a5z3d', 'Fn3a5z5d'},
           'capture': {'Fs1l8d', 'Fs1l8e', 'Fs1l8m', 'Fs2l8d', 'Fs3l5d', 'Fs3l8d', 'Fs3l8e',
                       'Fs3l8m', 'Fs4l8e', 'Fs4l8m', 'Hs1l8d', 'Hs1l8e', 'Hs1l8m', 'Hs2l8d',
                       'Hs2l8e', 'Hs2l8m', 'Hs7l8e', 'Os1l8d', 'Os1l8e', 'Os1l8m', 'Os2l8d',
                       'Os2l8e', 'Os2l8m', 'Ts7l8e'}}

def run_one(d, name, src, on):
    tag = 'on' if on else 'off'
    path = os.path.join(d, name + '.tur')
    with open(path, 'w') as f:
        f.write(src)
    exe = os.path.join(d, 'bin', f'{name}.{tag}')
    env = dict(os.environ, TUR_NO_GLOBAL_SPICES='1',
               TUR_CC_FLAGS=f'-O0 -fsanitize=address -L{ROOT}/build/src')
    cmd = [TUR] + ([FLAG] if on else []) + ['build', path, '-o', exe]
    b = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if b.returncode != 0:
        m = re.search(r'error(?: \[(TUR-E\d+)\])?: (.*)', b.stderr)
        return dict(st='refused', why=((m.group(1) or 'build') + ' ' + m.group(2)[:70]) if m else 'build')
    try:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=30,
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0:detect_stack_use_after_return=1'))
        l = subprocess.run([exe], capture_output=True, text=True, timeout=30,
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:exitcode=23',
                                    LSAN_OPTIONS='use_stacks=0:use_registers=0'))
    except subprocess.TimeoutExpired:
        return dict(st='ran', rc=-9, out='', asan='timed out', leak=0, warn=0, gave=0, kept=0)
    a = re.search(r'ERROR: AddressSanitizer: [A-Za-z-]+', r.stderr)
    k = re.search(r'SUMMARY: AddressSanitizer: (\d+) byte', l.stderr)
    return dict(st='ran', rc=r.returncode, out=' '.join(r.stdout.split()), asan=a.group(0) if a else '',
                leak=int(k.group(1)) if k else 0, warn=len(re.findall(r'TUR-W07\d\d', b.stderr)),
                gave=len(re.findall(r'warning \[TUR-W0731\](?![^\n]*(?:assigned again|kept by something that frees it))', b.stderr)),
                kept=len(re.findall(r'warning \[TUR-W0731\][^\n]*(?:assigned again|kept by something that frees it)', b.stderr)))

def run_matrix(name, progs, out, jobs, flag_on_only):
    d = os.path.join(out, name)
    os.makedirs(os.path.join(d, 'bin'), exist_ok=True)
    res = {}
    for on in ([True] if flag_on_only else [True, False]):
        with ThreadPoolExecutor(jobs) as ex:
            rs = list(ex.map(lambda kv: run_one(d, kv[0], kv[1], on), progs.items()))
        res[on] = dict(zip(progs, rs))
        with open(os.path.join(d, 'on.txt' if on else 'off.txt'), 'w') as f:
            for n, r in res[on].items():
                f.write(f'{n} {r}\n')
    return res

def bad(r):
    return r['st'] == 'ran' and (r['asan'] != '' or r['rc'] != 0)

def report(name, res, n):
    on = res[True]
    ran = [p for p in on if on[p]['st'] == 'ran']
    err = [p for p in ran if bad(on[p])]
    good = [p for p in ran if p not in err]
    leak = [p for p in good if on[p]['leak'] > 0]
    print(f'{name}: {n} programs')
    print(f'  flag on : ran {len(ran)}, refused {n - len(ran)}; memory error or crash {len(err)}; '
          f'clean {len(good) - len(leak)}; leak {len(leak)} '
          f'(no warning: {sum(1 for p in leak if on[p]["warn"] == 0)})')
    wc = sorted(p for p in good if on[p]['leak'] == 0 and on[p].get('gave', 0))
    print(f'  flag on : clean, and the build said a local leaks (TUR-W0731): {len(wc)}  {" ".join(wc[:12])}')
    wk = [p for p in good if on[p]['leak'] == 0 and on[p].get('kept', 0) and not on[p].get('gave', 0)]
    print(f'  flag on : clean, and the build said a value leaks on another run or path (a global assigned again, a fresh argument): {len(wk)}')
    fails = 0
    if False in res:
        off = res[False]
        offran = [p for p in off if off[p]['st'] == 'ran']
        offerr = [p for p in offran if bad(off[p])]
        both_ok = [p for p in good if p in offran and p not in offerr]
        only = sorted(p for p in err if p in offran and p not in offerr)
        both = sorted(p for p in err if p in offerr)
        wrong = sorted(p for p in both_ok if on[p]['out'] != off[p]['out'])
        more = sorted(p for p in both_ok if on[p]['leak'] > off[p]['leak'])
        new_more = [p for p in more if p not in MORE_OK.get(name, ())]
        print(f'  flag off: ran {len(offran)}, rejected {n - len(offran)}; memory error or crash '
              f'{len(offerr)}; clean {sum(1 for p in offran if p not in offerr and off[p]["leak"] == 0)}')
        print(f'  FAILURE  errors with the flag only: {len(only)}  {" ".join(only[:40])}')
        print(f'  base     errors with the flag on and off: {len(both)}  {" ".join(both[:40])}')
        print(f'           errors with no flag that the flag stops or refuses: '
              f'{sum(1 for p in offerr if p not in err)}')
        print(f'  FAILURE  output differs: {len(wrong)}  {" ".join(wrong[:40])}')
        print(f'  FAILURE  flag on leaks more than flag off: {len(new_more)}  {" ".join(new_more[:40])}')
        print(f'  known    ...and the ones the plan explains: {len(more) - len(new_more)}')
        fails = len(only) + len(wrong) + len(new_more)
    c = Counter(on[p]['why'] for p in on if on[p]['st'] == 'refused')
    for k, v in c.most_common(6):
        print(f'    refused {v:4d}  {k}')
    return fails

def main():
    global FLAG
    ap = argparse.ArgumentParser()
    ap.add_argument('--only', choices=sorted(MATRICES))
    ap.add_argument('--jobs', type=int, default=os.cpu_count() or 2)
    ap.add_argument('--out')
    ap.add_argument('--flag-on-only', action='store_true')
    ap.add_argument('--flag', default=FLAG,
                    help='the flag of the "on" arm, written --flag=--enable=NAME (default '
                         '--enable=owned-sig); the lists of known cases are owned-sig\'s')
    ap.add_argument('--print', dest='show')
    a = ap.parse_args()
    FLAG = a.flag
    if a.show:
        for fn in MATRICES.values():
            p = fn()
            if a.show in p:
                sys.stdout.write(p[a.show])
                return 0
        sys.exit(f'no program named {a.show}')
    out = a.out or tempfile.mkdtemp(prefix='owned-matrix-')
    fails = 0
    for name, fn in MATRICES.items():
        if a.only and a.only != name:
            continue
        progs = fn()
        fails += report(name, run_matrix(name, progs, out, a.jobs, a.flag_on_only), len(progs))
    print(f'results under {out}')
    return 1 if fails else 0

if __name__ == '__main__':
    sys.exit(main())
