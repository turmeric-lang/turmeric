#!/usr/bin/env python3
r"""tools/spike/owned-leak-sites.py -- is each leak's warning for the leak?

owned-score.sh counts a leaking program as warned when its build printed any
TUR-W07xx warning.  That is a count per FILE: a program that leaks in one
function and is warned about a local of another counts as warned.  One
fixture was scored that way for nine parts of step 8 (struct-field-closure-
sum-freed: 152 B leaked by three functions with no warning, beside a warning
for a fourth).

This reads what a score run kept (SCORE_OUT) and, for each program scored
LEAK, ties each leaked allocation to the warnings by function: the
allocation's stack, as LeakSanitizer printed it, must go through a function
the build warned in.  An allocation whose stack goes through none is printed
as UNTIED.

    SCORE_OUT=dir bash tools/spike/owned-score.sh --enable=owned-sig
    python3 tools/spike/owned-leak-sites.py dir

The score's own build cuts most allocation stacks short (inlining, sibling
calls, the fast unwinder), and a stack that does not reach `main` is left
out here.  For whole stacks, build the leaking programs again:

    F="/($(grep '^LEAK' dir/results | awk '{print $2}' | paste -sd'|'))\$"
    SCORE_STACKS=1 SCORE_FILTER="$F" SCORE_OUT=dir2 \
        bash tools/spike/owned-score.sh --enable=owned-sig
    python3 tools/spike/owned-leak-sites.py dir2

It is a check by function, not by value, so it errs both ways:

  - a stack through `main` is tied by any warning in `main`, and a helper
    called from a warned function is tied whatever it allocated;
  - a warning for a global is printed where the global is assigned, and the
    value that leaks was allocated wherever it was made.  Such a warning
    (TUR-W0725, TUR-W0721, or any whose text names a global) ties every allocation of
    its program; `--strict` turns that off;
  - a warning for a parameter is in the function, and the value that leaks
    was allocated by a caller: it reads as untied.

So UNTIED is a list to read, not a verdict.  Exit status is always 0.
"""
import argparse
import os
import re
import sys

ESC = re.compile(r'_[a-z]{2}')


def frame_keys(fn):
    """The alphanumeric keys a C function name may stand for: each `__`-
    separated part, its `_xx` escapes taken out."""
    keys = set()
    for part in fn.split('__'):
        if not part:
            continue
        # (`a_hyb` is `a-b`; a specialised copy is named with plain `_`)
        keys.add(re.sub(r'[^A-Za-z0-9]', '', ESC.sub('', part)))
        keys.add(re.sub(r'[^A-Za-z0-9]', '', part))
        # (`twice_pf0`: a piece of `twice`, cut at a `perform`)
        cut = re.sub(r'_pf\d+$', '', part)
        if cut != part:
            keys.add(re.sub(r'[^A-Za-z0-9]', '', ESC.sub('', cut)))
            keys.add(re.sub(r'[^A-Za-z0-9]', '', cut))
    return keys


def name_key(name):
    return re.sub(r'[^A-Za-z0-9]', '', name)


TOP = re.compile(r'^\(?(defn|defmacro|def|definstance|defmethod)\s+(?:\^\S+\s+)*([^\s\[\]()]+)')


def enclosing(path, line, cache):
    """The top-level form a line of a source file is in: (kind, name)."""
    if path not in cache:
        tops = []
        try:
            with open(path, errors='replace') as f:
                for i, text in enumerate(f, 1):
                    m = TOP.match(text)
                    if m:
                        tops.append((i, m.group(1), m.group(2)))
        except OSError:
            pass
        cache[path] = tops
    best = None
    for start, kind, name in cache[path]:
        if start <= line:
            best = (kind, name)
        else:
            break
    return best


WARN = re.compile(r'^(.*?):(\d+):\d+: warning \[(TUR-W07\d\d)\]: (.*)$')
LEAK = re.compile(r'^(Direct|Indirect) leak of (\d+) byte\(s\) in (\d+) object\(s\) allocated from:')
FRAME = re.compile(r'^\s+#\d+ 0x[0-9a-f]+ in (\S+)')
RUNTIME = {'malloc', 'calloc', 'realloc', 'tur_region_alloc_or_malloc', '_start',
           '__libc_start_main_impl', '__libc_start_call_main'}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('dir', help='a directory owned-score.sh kept (SCORE_OUT)')
    ap.add_argument('--strict', action='store_true',
                    help='a warning for a global ties only its own function')
    ap.add_argument('--all', action='store_true', help='print tied programs too')
    args = ap.parse_args()

    results = os.path.join(args.dir, 'results')
    if not os.path.exists(results):
        sys.exit(f'owned-leak-sites: no {results}')
    leaking = []
    for text in open(results):
        p = text.split()
        if len(p) >= 2 and p[0] == 'LEAK':
            leaking.append(p[1])

    cache = {}
    n_untied_prog = n_untied_alloc = n_untied_bytes = n_cut = 0
    n_nowarn = 0
    for name in leaking:
        warned = set()       # keys of the functions the build warned in
        where = []           # for the report
        any_global = False
        build = os.path.join(args.dir, name + '.build')
        for text in open(build, errors='replace') if os.path.exists(build) else []:
            m = WARN.match(text)
            if not m:
                continue
            path, line, code, msg = m.group(1), int(m.group(2)), m.group(3), m.group(4)
            top = enclosing(path, line, cache)
            if code in ('TUR-W0725', 'TUR-W0721') or 'global' in msg:
                any_global = True
            if top is None:
                continue
            kind, fn = top
            if kind == 'def':
                any_global = True   # (a top-level value: allocated at start-up)
            warned.add(name_key(fn))
            if fn not in where:
                where.append(fn)
        blocks = []
        cur = None
        err = os.path.join(args.dir, name + '.err')
        for text in open(err, errors='replace') if os.path.exists(err) else []:
            m = LEAK.match(text)
            if m:
                cur = {'kind': m.group(1), 'bytes': int(m.group(2)), 'n': int(m.group(3)), 'fns': []}
                blocks.append(cur)
                continue
            m = FRAME.match(text)
            if m and cur is not None:
                cur['fns'].append(m.group(1))
            elif cur is not None and not text.strip():
                cur = None
        if not warned and not any_global:
            n_nowarn += 1
            if args.all:
                print(f'NOWARN {name}: no ownership warning at all (the score says SILENT)')
            continue
        untied = []
        for b in blocks:
            keys = set()
            for fn in b['fns']:
                if fn not in RUNTIME:
                    keys |= frame_keys(fn)
            if keys & warned:
                continue
            if any_global and not args.strict:
                continue
            # (a stack that does not reach `main` was cut short: nothing
            # can be said of it.  SCORE_STACKS=1 gives whole ones.)
            if 'main' not in b['fns'] and not any(f.startswith('main__') for f in b['fns']):
                n_cut += b['n']
                continue
            untied.append(b)
        if not untied:
            if args.all:
                print(f'TIED {name}: {len(blocks)} leak report(s), warnings in {", ".join(where) or "a global"}')
            continue
        n_untied_prog += 1
        nb = sum(b['bytes'] for b in untied)
        na = sum(b['n'] for b in untied)
        n_untied_alloc += na
        n_untied_bytes += nb
        # the user functions the untied allocations came through, innermost first
        seen = []
        for b in untied:
            for fn in b['fns']:
                if fn in RUNTIME or fn == 'main' or fn.startswith(('main__', '__tur_', 'ctor_')):
                    continue
                short = fn.split('__')[0] or fn
                if short not in seen:
                    seen.append(short)
        print(f'UNTIED {name}: {nb} B in {na} allocation(s) through {", ".join(seen[:8]) or "main only"}; '
              f'warnings are in {", ".join(where) or "a global"}')
    print()
    print(f'owned-leak-sites: {len(leaking)} leaking programs, {n_nowarn} with no warning at all, '
          f'{n_untied_prog} with a warning and a leak the warning is not for '
          f'({n_untied_alloc} allocations, {n_untied_bytes} B){" [strict]" if args.strict else ""}; '
          f'{n_cut} allocation(s) left out, their stacks cut short')


if __name__ == '__main__':
    main()
