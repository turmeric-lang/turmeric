#!/usr/bin/env python3
"""check-osig-reasons.py -- every TUR-E0724 reason says what to change.

`refuse()` in src/compiler/elab_ownsig.c prints `owner not placed: <reason>`
and, from the reason's row in src/compiler/diag_osig.inc, a help line and the
`tur explain TUR-E0724 <topic>` entry that shows the rewrite.  A reason with
no row prints no help, silently.  This fails when:

  - a message passed to refuse() has no row, or a row has no such message;
  - a topic has no tools/spike/explain/<topic>.{refused,accepted}.tur;
  - diag_osig.inc is not what tools/spike/owned-explain-gen.py writes;
  - docs/guides/owned-sig-guide.md shows a Turmeric program that is not a
    file under tools/spike/explain/ (which tools/spike/owned-explain.sh
    compiles and runs).

Part of Docs lint (tests/check-docs-lint.sh).
"""
import os, re, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Messages no program has been found to print on its own, so they have no
# example pair (the topic's other pairs still show the rewrite).  Each needs
# a refusal the pass's earlier rounds do not turn into another message:
#   - the lambda one: a lambda that takes over one captured function value
#     and borrows another.  Since the sole-reader rule borrows the first too
#     where the second is borrowed, the nine shapes tried are all accepted.
#   - the global one: a callee's discard from a global that a function walked
#     LATER hands to unread code.  In every order tried the hand-over is
#     known by then, and the message is the "nobody here owns" one.
NO_PAIR = {
    "a lambda owns one function value it captured and borrows another: bind the "
    "lambda's result outside it, or capture one of them",
    "a callee or lambda discards elements of a global that was handed to code "
    "which may still hold them",
}


def source_messages():
    src = open(ROOT + '/src/compiler/elab_ownsig.c').read()
    src = re.sub(r'"\s*\n\s*"', '', src)      # adjacent string literals
    msgs = set()
    for m in re.finditer(r'\brefuse\(\s*&?os\s*,', src):
        j, depth = m.end(), 1
        while depth:
            c = src[j]
            if c == '"':
                j += 1
                while src[j] != '"':
                    j += 2 if src[j] == '\\' else 1
            elif c == '(':
                depth += 1
            elif c == ')':
                depth -= 1
            j += 1
        msgs.update(re.findall(r'"((?:[^"\\]|\\.)*)"', src[m.start():j]))
    return msgs


def main():
    bad = 0
    inc = open(ROOT + '/src/compiler/diag_osig.inc').read()
    rows = re.findall(r'^    \{ "((?:[^"\\]|\\.)*)",\n      "([a-z-]+)", "', inc, re.M)
    table = {why for why, _ in rows}
    msgs = source_messages()
    if len(msgs) < 20:
        print("check-osig-reasons: found only %d refuse() messages in elab_ownsig.c: "
              "the scan no longer matches the source" % len(msgs))
        bad = 1
    for m in sorted(msgs - table):
        print("check-osig-reasons: no row for refuse() message: %s" % m)
        bad = 1
    for m in sorted(table - msgs):
        print("check-osig-reasons: row for a message refuse() no longer prints: %s" % m)
        bad = 1
    for topic in sorted({t for _, t in rows}):
        for kind in ('refused', 'accepted'):
            f = '%s/tools/spike/explain/%s.%s.tur' % (ROOT, topic, kind)
            if not os.path.exists(f):
                print("check-osig-reasons: topic '%s' has no %s" % (topic, os.path.relpath(f, ROOT)))
                bad = 1
    if subprocess.call([sys.executable, ROOT + '/tools/spike/owned-explain-gen.py', '--check']) != 0:
        bad = 1
    # every Turmeric program the guide shows is one owned-explain.sh tests
    tested = set()
    exdir = ROOT + '/tools/spike/explain'
    for name in os.listdir(exdir):
        if name.endswith('.tur'):
            tested.add(open(exdir + '/' + name).read().split('\n', 1)[1].strip())
    guide = open(ROOT + '/docs/guides/owned-sig-guide.md').read()
    for block in re.findall(r'^```turmeric\n(.*?)^```$', guide, re.M | re.S):
        if block.lstrip().startswith('(defpackage'):
            continue
        if block.strip() not in tested:
            print("check-osig-reasons: docs/guides/owned-sig-guide.md shows a program that is "
                  "not a file under tools/spike/explain/ (first line: %s)" % block.strip().split('\n')[0])
            bad = 1
    # every message is the first line of a refused example, which
    # owned-explain.sh holds the compiler to, beside its accepted rewrite
    shown = set()
    for name in os.listdir(exdir):
        if name.endswith('.refused.tur'):
            first = open(exdir + '/' + name).readline().rstrip('\n')
            if first.startswith(';; refused: '):
                shown.add(first[len(';; refused: '):])
            if not os.path.exists(exdir + '/' + name[:-len('.refused.tur')] + '.accepted.tur'):
                print("check-osig-reasons: tools/spike/explain/%s has no accepted rewrite beside it" % name)
                bad = 1
    for m in sorted(table - shown - NO_PAIR):
        print("check-osig-reasons: no tools/spike/explain/<topic>-N.refused.tur starts "
              "`;; refused: %s`" % m)
        bad = 1
    for m in sorted(NO_PAIR & shown):
        print("check-osig-reasons: a pair now shows this message; take it off NO_PAIR: %s" % m)
        bad = 1
    for m in sorted(NO_PAIR - table):
        print("check-osig-reasons: NO_PAIR names a message that has no row: %s" % m)
        bad = 1
    if bad:
        print("check-osig-reasons: add the row in tools/spike/owned-explain-gen.py, run it, "
              "and run tools/spike/owned-explain.sh")
    else:
        print("PASS check-osig-reasons (%d reasons in %d topics; %d with a tested example pair "
              "of their own, %d listed as having none)"
              % (len(rows), len({t for _, t in rows}), len(table & shown), len(NO_PAIR)))
    sys.exit(bad)


main()
