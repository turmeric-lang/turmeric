#!/usr/bin/env python3
"""owned-warned-triage.py FILE.tur WORKDIR

For a program that runs leak-free with --enable=owned-sig and is warned:
for each warning, did the warned line run (gcov over the C emitted with
--debug), and does a global still hold, when the program ends, a block
allocated in the warned function (LeakSanitizer with use_globals=0)?

One line per warning: program, line, function, code, name, ran=N,
held-in-fn=N, held-at-line=N, message.  ran=?A/B: the line has no mark of
its own; A and B are the counts of the nearest marked lines before and
after it in the function.  A function that performs is lowered with no
line marks at all: read those from the source.

Step 8, thirty-fifth part of docs/upcoming/owned-signatures-spike-plan.md.
The programs come from `owned-fuzz.py --print SEED IDX`."""
import os, re, subprocess, sys
REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TUR = REPO + '/build/tur'
def run(cmd, env=None, cwd=None, timeout=300):
    e = dict(os.environ); e['TUR_NO_GLOBAL_SPICES'] = '1'
    if env: e.update(env)
    return subprocess.run(cmd, capture_output=True, text=True, env=e, cwd=cwd, timeout=timeout)
def main():
    src = os.path.abspath(sys.argv[1]); work = sys.argv[2]
    name = os.path.basename(src)[:-4]
    d = os.path.join(work, name); os.makedirs(d, exist_ok=True)
    lines = open(src).read().split('\n')
    defns = [i + 1 for i, l in enumerate(lines) if l.startswith('(defn ')]
    def fn_range(ln):
        lo = max([x for x in defns if x <= ln], default=1)
        hi = min([x for x in defns if x > ln], default=len(lines) + 1) - 1
        m = re.match(r'\(defn (\S+)', lines[lo - 1])
        return lo, hi, (m.group(1) if m else '?')
    chk = run([TUR, '--enable=owned-sig', 'check', src])
    warns = []
    for m in re.finditer(r'^\S+?:(\d+):(\d+): warning \[(TUR-W07\d+)\]: (.*)$', chk.stderr, re.M):
        if m.group(3) == 'TUR-W0060': continue
        warns.append((int(m.group(1)), int(m.group(2)), m.group(3), m.group(4)))
    c = os.path.join(d, 'p.c')
    em = run([TUR, '--enable=owned-sig', 'emit-c', '--debug', src])
    # (code after a function inherits its last #line: point it nowhere)
    # A #line directive names only the next C line; the ones after it count
    # up from there, into source lines that are not theirs.  Repeat the
    # directive before every C line, and point what follows a function nowhere.
    out, cur, cont = [], None, False
    for ln_ in em.stdout.split('\n'):
        if ln_.startswith('#line '):
            cur = ln_; out.append(ln_)
        elif ln_ == '}':
            out.append(ln_); cur = '#line 1 "nowhere.c"'; out.append(cur)
        else:
            if cur and not cont and not ln_.startswith('#'): out.append(cur)
            out.append(ln_)
        cont = ln_.endswith('\\')
    open(c, 'w').write('\n'.join(out))
    for f in os.listdir(d):
        if f.endswith(('.gcda', '.gcno', '.gcov')): os.remove(os.path.join(d, f))
    cc = run(['cc', '-O0', '-g', '-std=c99', '-fno-strict-aliasing', '-fno-omit-frame-pointer', '--coverage',
              '-fsanitize=address,undefined', '-w', '-c', 'p.c', '-o', 'p.o'], cwd=d)
    if cc.returncode == 0:
        cc = run(['cc', '--coverage', '-fsanitize=address,undefined', 'p.o', '-o', 'p.bin',
                  '-L' + REPO + '/build/src', '-lturi', '-lm', '-lpthread'], cwd=d)
    if cc.returncode != 0:
        print(f'{name}\tBUILD-FAILED\t{cc.stderr[:200]!r}'); return
    r1 = run(['./p.bin'], env={'ASAN_OPTIONS': 'detect_leaks=1:fast_unwind_on_malloc=0'}, cwd=d)
    plain_leak = 'LeakSanitizer' in r1.stderr
    subprocess.run(['gcov', 'p.c'], capture_output=True, text=True, cwd=d)
    cov = {}
    for f in os.listdir(d):
        if f == os.path.basename(src) + '.gcov':
            for l in open(os.path.join(d, f), errors='replace'):
                m = re.match(r'\s*([^:]+):\s*(\d+):', l)
                if not m: continue
                cnt = m.group(1).strip()
                if cnt == '-': continue
                n = 0 if cnt.startswith('#') or cnt.startswith('=') else int(re.sub(r'\D', '', cnt) or 0)
                cov[int(m.group(2))] = max(cov.get(int(m.group(2)), 0), n)
    r2 = run(['./p.bin'], env={'ASAN_OPTIONS': 'detect_leaks=1:fast_unwind_on_malloc=0',
                               'LSAN_OPTIONS': 'use_globals=0'}, cwd=d)
    blocks = []   # (bytes, [tur lines in the stack])
    for blk in re.split(r'\n(?=(?:Direct|Indirect) leak of)', r2.stderr):
        m = re.match(r'(Direct|Indirect) leak of (\d+) byte', blk)
        if not m: continue
        tl = [int(x) for x in re.findall(re.escape(os.path.basename(src)) + r':(\d+)', blk)]
        blocks.append((int(m.group(2)), tl, m.group(1)))
    print(f'## {name}  plain-leak={"YES" if plain_leak else "no"}  held-by-globals-at-exit={len(blocks)} blocks')
    for (ln, col, code, msg) in warns:
        lo, hi, fn = fn_range(ln)
        ran = cov.get(ln)
        if ran is None:
            # the emitter marks statements, not every line: the nearest
            # marked lines before and after, inside the same function
            pv = next((cov[x] for x in range(ln - 1, lo - 1, -1) if x in cov), None)
            nx = next((cov[x] for x in range(ln + 1, hi + 1) if x in cov), None)
            ran = f'?{pv}/{nx}'
        held = [(b, [x for x in tl if lo <= x <= hi]) for (b, tl, k) in blocks if any(lo <= x <= hi for x in tl)]
        held_line = [b for (b, tl) in held if ln in tl]
        who = re.match(r"'([^']+)'", msg)
        short = re.sub(r" \(said once.*", '', msg)
        short = re.sub(r"^'[^']+' ", '', short)[:70]
        print(f'{name}\t{ln}\t{fn}\t{code}\t{who.group(1) if who else "-"}\tran={ran}\theld-in-fn={len(held)}\theld-at-line={len(held_line)}\t{short}')
main()
