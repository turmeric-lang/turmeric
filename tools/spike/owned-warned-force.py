#!/usr/bin/env python3
"""owned-warned-force.py [--letargs] IN.tur OUT.tur HELPER...

Copy a program of tools/spike/owned-fuzz.py so that each named helper,
which its run never calls, is called once with fresh arguments, from a
handled function added just before main.  Line numbers before main do not
move, so the copy's warnings can be compared with the program's.
--letargs binds each argument with a let first (for a call the pass
refuses with TUR-E0724).  Then run owned-warned-triage.py on the copy.

Step 8, thirty-fifth part of docs/upcoming/owned-signatures-spike-plan.md."""
import re, sys
ARG = {'(Vec int)': '(mk 3)', 'int': '2', '(Option (Vec int))': '(Some (mk 2))', 'Box': '(mkbox 2)',
       'St': '(St (Some (mk 2)) (mk 1))', '(fn [int] int)': '(adder 1)', 'Hd': '(mkh 1)',
       '(Option (fn [int] int))': '(somef 1)', 'Two': '(T2 (adder 1) (adder 2))',
       '(Vec (Vec int))': '(:: (vec-new) (Vec (Vec int)))'}
def read_type(s, i):
    while s[i].isspace(): i += 1
    if s[i] == '(':
        d, j = 0, i
        while True:
            if s[j] == '(': d += 1
            elif s[j] == ')':
                d -= 1
                if d == 0: return re.sub(r'\s+', ' ', s[i:j + 1]), j + 1
            j += 1
    j = i
    while not s[j].isspace() and s[j] not in '()[]': j += 1
    return s[i:j], j
def sig(src, fn):
    m = re.search(r'^\(defn ' + re.escape(fn) + r' \[', src, re.M)
    i = m.end(); params = []
    while True:
        while src[i].isspace(): i += 1
        if src[i] == ']': i += 1; break
        j = i
        while not src[j].isspace(): j += 1
        i = j
        while src[i].isspace(): i += 1
        assert src[i] == ':', (fn, src[i:i+20]); i += 1
        t, i = read_type(src, i); params.append(t)
    while src[i].isspace(): i += 1
    assert src[i] == ':'; i += 1
    ret, i = read_type(src, i)
    return params, ret
def main():
    letargs = '--letargs' in sys.argv
    argv = [a for a in sys.argv if a != '--letargs']
    src = open(argv[1]).read(); fns = argv[3:]
    sys.argv = argv
    body = []
    for k, fn in enumerate(fns):
        params, ret = sig(src, fn)
        call = '(' + ' '.join([fn] + [ARG[p] for p in params]) + ')'
        if letargs:
            binds = ' '.join(f'a{k}x{i} : {p} {ARG[p]}' for i, p in enumerate(params))
            inner = '(' + ' '.join([fn] + [f'a{k}x{i}' for i in range(len(params))]) + ')'
            body.append(f'    (let [{binds}]\n      (let [zz{k} : {ret}\n            {inner}]\n        0))')
            continue
        if ret == 'nil': body += [f'    {call}', f'    {call}']
        elif fn == 'reset-gv-len': body += [f'    (println {call})', f'    (println {call})']
        else: body.append(f'    (let [zz{k} : {ret}\n          {call}]\n      0)')
    add = '(defn force0 [] : int\n  (do\n' + '\n'.join(body) + '\n    0))\n\n' \
          '(defn frun0 [] : int (handle (force0) (Ask [n] r) (resume r (+ n 1))))\n\n'
    i = src.index('(defn main [')
    out = src[:i] + add + src[i:]
    j = out.index('(run2)', i) + len('(run2)')
    out = out[:j] + '\n    (frun0)' + out[j:]
    open(sys.argv[2], 'w').write(out)
main()
