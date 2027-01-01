#!/usr/bin/env python3
"""tools/spike/owned-fuzz.py -- generated ownership programs for --enable=owned-sig.

Why this exists
---------------
The owned-sig spike's soundness evidence is a few hundred attack programs
written by hand (tools/spike/probes) and the suite run with the flag forced
on.  Both only contain the shapes someone thought to write.  This harness
writes small programs from the vocabulary of ownership -- vectors, a struct
holding one, `(Option (Vec int))`, a vector of vectors, lambdas capturing
them, `^mut` globals of each, field stores, pushes, helpers that borrow,
return a fresh value or keep their argument, `if`, loops and `match` -- and
checks each one.  Since the second round it also writes lambdas with side
effects (a body that prints, pushes into what it captured or a global,
assigns globals -- `gf` included, so a lambda can replace itself while it
runs -- and keeps), and one to four functions of its own per program: one
to three parameters of any of the types above, a body and a value of any of
them, calls between them that move an argument the callee consumes, and
three in ten counting down an extra parameter and calling themselves.
Since the third: effects -- every case runs under a handler for `Ask`
that resumes once with n plus a per-program constant, and a case, or a
generated function that takes and returns ints only, may perform (the base
compiler lowers a perform in no function with a container parameter or
result); generics -- `ident`, and `pick`, which returns one of two
arguments; and threads -- a quarter of the programs have `tv`, a
`^thread-local` vector global, and run about half their cases each on a
thread spawned and joined at once (in the model, a fresh `tv` for that
case).  Since the fourth: three cases in ten run under a clause that does
not resume (in the model, a perform there ends the case; what the case
printed or changed before it stays), whose leak TUR-W0730 must warn of.
Since the fifth (2026-12-23, what runs 44 to 58 of the plan added): a
struct holding a lambda (`Hd`, and the global `gh`), sums holding one
(`(Option (fn [int] int))` with the global `gof`, and `Two`, of two), a
struct with a sum field (`St`); a `match` and an `if` as a value of any
type, each branch its own expression, so a lambda, a payload or a field
(`(match (. s o) (Some v) v ...)`) is handed out of one branch; and a
`letrec` loop that fills the vector it captured and hands it back, as an
expression and as a generated function's value.  A lambda's body treats
what it captured as a loop treats its outer names.
Since the sixth (2026-12-26, seed 106 on): a typeclass method handed a
function value, called by name and through a constrained generic (`tagf`,
`via`: one instance hands the function back, the other calls it and makes
another), and `^fat` parameters -- one called, one captured by a thunk the
callee runs, one kept by a lambda the callee returns (`fatcall`, `fatrun`,
`fatwrap`).  Both holes of step 8's fifteenth to nineteenth parts were of
these shapes, and the generator had neither.
Not in it: inline C, handlers that resume twice, and threads that run at
the same time.

The expected output comes from the generator's own interpreter of the
program, not from the base compiler, so the base compiler cannot agree with
the pass by being wrong with it.  Its model of values is the base
compiler's: a vector (and so a struct or Option holding one) is a handle,
and two names for it see each other's pushes.  Under the flag the pass
refuses most programs that rely on that; one it accepts must print what the
model printed.

Verdicts (per program)
----------------------
  REFUSED      the pass refused it (TUR-E07xx)                       -- fine
  CLEAN        right output, no sanitizer error, nothing leaked       -- fine
  CLEAN-WARNED the same, and the build said a local leaks (TUR-W0731):
               a wrong warning, or a value a global still holds when
               the program ends                         -- a NOTE: read it
  LEAK-WARNED  right output, leaks, and the build warned (TUR-W072x)  -- fine
  SILENT-LEAK  right output, leaks, no warning                        -- FAIL
  WRONG        stdout differs from the model                          -- FAIL
  UNSOUND      AddressSanitizer / UBSan error                         -- FAIL
  BUILD        any other build failure (the C did not compile, ...)   -- FAIL
  TIMEOUT      the program ran past the limit                         -- FAIL
  BASE-REJECTS the base compiler rejects it with the flag off too (a
               linearity error on a self-assignment, ...)              -- fine
  UNSOUND(base) a sanitizer error, and the flag-off build stops with the
               same one: the base compiler's, which the pass does not
               stop                                      -- a NOTE: read it
  WRONG(base)  stdout differs from the model, and the flag-off build
               prints the same lines: the base compiler's answer (or the
               model's), not the pass's                 -- a NOTE: read it

The flag-off arm (`--base`) is built and run too and its stdout compared to
the model: BASE-WRONG there is a base-compiler bug, or a model bug -- read
the program before believing either.  A SILENT-LEAK whose flag-off arm leaks
the same bytes is the base compiler's leak, not the pass's; it is shown as
SILENT-LEAK(base) (a NOTE line) and does not fail the run -- unless the
program has a clause that does not resume and the same program with every
clause resuming leaks less: then the abort leak went unwarned, and it is a
SILENT-LEAK.  "Warned" means any TUR-W0721 to W0732 in the build, so an
unwarned leak in a program with some other warning passes.  TUR-W0733 ("a
function is not checked") does not count: it names a function, not what
leaks, and counting it would pass every leak of a program that has one
unchecked function anywhere.  A leak it does explain is classified by hand.

Steering
--------
A refusal discards the whole program, so the generator mostly writes what
the pass accepts: a name handed to an owner is not used again, a name bound
outside a loop is not moved inside it, a view of a global (`(let [v gv])`)
is not stored as an owner and goes stale at the next `set!` of a global.
A function that may assign a global (directly, through a call by function
value, or through another such function) is known as one, and a view is not
passed to it and goes stale at a call of it; a recursive one's parameters
are a loop's outer names.  Each rule is broken one time in twenty.  It also
writes three short idioms whose parts are random: a view of a global
captured by a lambda stored in `gf`, then the global reassigned (the case
`gkeep` guards); a view read after its global was reassigned; and one
handed to `reset-gv-len`, which reassigns `gv` (the last two must be
refused, and one idiom in ten is one of them).  About half the programs
are accepted (seed 11, 300 programs of the fourth round: 42 clean, 92
leak with a warning, 131 refused, 22 the base compiler rejects, 13 leak
what the base leaks).  The fifth round's shapes are steered too: the
branches of an `if` or `match` value mostly each hand on something they
own (one owned and one borrowed is refused), and a global is read where an
owner is wanted one time in fifty.
The summary also counts, among accepted programs, those using each of the
features above (FEATURES), so a feature the pass refuses wholesale shows.

One shape the pass refuses that real code writes: a push into a global
whose value comes from a call that may assign a global -- any call through
a function value, `(vec-push! gk ((adder 0) 8))` -- is refused ("an operand
views a value a later operand moves, assigns or changes").  The generator
mostly writes a call-free value there.  And `pick`'s result stored where
an owner is wanted is refused ("a part of a local"), though `ident`'s is
not; the generator writes `pick` only where no owner is wanted.

What it found
-------------
Hole 26 of the plan, at its first 300 threaded programs (seed 11,
program 64): a view of a `^thread-local` container captured by a lambda
stored in a shared global, freed by the thread's exit while the lambda
still read it.  Probes n362 and n363 keep it.  Writing the fourth round's
probes found a base-compiler bug: a handler value whose clause does not
resume aborts the compiled program with "unhandled effect"
(docs/reported/handler-value-clause-without-resume-unhandled-effect.md);
the generator uses `handle` forms only.  The fourth round's later seeds
found hole 30 (seed 13: a fresh argument bound ahead of its call ran before
the arguments written before it), two leaks nothing warned of (probes n507
and n530) and a base-compiler bug
(docs/reported/fresh-closure-argument-runs-before-earlier-arguments.md).
The fifth round's first 300 programs found hole 31 (seed 13, program 275):
a global struct with a function field, assigned from inside the lambda it
holds, freed that lambda while it ran.  Probes n533 and n534 keep it.
Its first standing run, seeds 1 to 20 (6,000 programs, 2026-12-23), found:
  - hole 32 (seed 18, program 11): a lambda handed to a function that takes
    it over, freed again by a caller on the effects path.  Probe n535.
  - a base-compiler double free (seeds 1 and 5: a lambda that captures a
    function a `match` took out of a sum;
    docs/reported/match-payload-lambda-captured-by-lambda-freed-twice.md).
    Reducing it found hole 33, the pass's own form of it.  Probes n536, n537.
  - two base-compiler wrong answers (seed 3: a container field read after a
    later argument assigns it, already reported; seed 15:
    docs/archive/if-with-generic-call-branch-yields-none.md, fixed
    2026-12-27).
  - one unwarned leak that is the base compiler's (seed 12): the flag-off
    arm could not build, so it was not compared.  Such a program is now
    compared with its performs resolved.

Proving it can fail
-------------------
Two one-line sabotages of src/compiler/elab_ownsig.c, both caught
(2026-12-21; the second-round generator's counts in brackets):
  A. `refuse()` returns at entry: nothing is refused.  Seed 5, 100
     programs: 33 UNSOUND [28] (heap-use-after-free, double-free).
  B. `gkeep()` returns at entry: a view of a global handed to something
     that keeps it no longer keeps the global, so its next `set!` frees what
     a stored lambda still reads.  Seed 5, 200 programs: 21 UNSOUND [46].
     B went uncaught in 260 programs before the capture idiom was added.
With the third round's generator (effects, generics, threads): A 17 of
100, B 29 of 200 (fewer than the second round's, as more programs stop at
a base-compiler rejection or another refusal first).
  C. `warn_abort()` returns at entry: no TUR-W0730.  Seed 6, 80 programs:
     1 SILENT-LEAK ("an aborting clause leaks 56 B unwarned"); the rest of
     its aborting programs carry another leak warning, which counts.
With the fifth round's (2026-12-23): A 9 of 100, B 21 of 200, C 2 of 150
(seed 6).
  D. `spill_list()` returns at entry: the operands before a bound temporary
     are not bound in order (hole 30 back).  Seed 13, 300 programs: NOT
     caught.  The fourth round's generator found hole 30 once in 1,800
     programs; a wrong order shows only when two operands of one call touch
     the same state, which generated programs rarely do.  The probes n503
     to n528 hold that rule (n503 to n505 printed the wrong answer before
     it); they were not re-run against this sabotage.
To repeat one: add `if (getenv("OSIG_SABOTAGE_A")) return;` as the first
line of `refuse()` (or `..._B` in `gkeep()`), rebuild, run with the
variable set, then delete the line and rebuild.

Usage
-----
    python3 tools/spike/owned-fuzz.py --n 100 --seed 1
    python3 tools/spike/owned-fuzz.py --n 300 --seed 7 --jobs 4 --save-dir /tmp/ofz
    python3 tools/spike/owned-fuzz.py --print 1 3     # show seed 1, program 3

Exit status 0 when no program FAILed, 1 otherwise.
"""

import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
RUN_TIMEOUT = 20
BUILD_TIMEOUT = 180
ASAN_CC = "-O1 -g -std=c99 -fno-strict-aliasing -fsanitize=address,undefined -L{build}/src"

# ---------------------------------------------------------------------------
# The program's fixed part: types, globals and helpers.  Every helper has a
# twin in the interpreter below (HELPERS); keep the two in step.

PRELUDE = """\
;; generated by tools/spike/owned-fuzz.py -- seed {seed} program {idx}
(defstruct Box [items : (Vec int) n : int])
(defstruct Hd [f : (fn [int] int) n : int])
(defstruct St [o : (Option (Vec int)) xs : (Vec int)])
(defdata Two (T2 (fn [int] int) (fn [int] int)) (T0))
(defeffect Ask [n : int] : int)

(def ^mut gv : (Vec int) (:: (vec-new) (Vec int)))
(def ^mut gk : (Vec int) (:: (vec-new) (Vec int)))
(def ^mut gb : Box (Box (:: (vec-new) (Vec int)) 0))
(def ^mut go : (Option (Vec int)) (:: (None) (Option (Vec int))))
(def ^mut gf : (fn [int] int) (fn [x : int] : int x))
(def ^mut gvv : (Vec (Vec int)) (:: (vec-new) (Vec (Vec int))))
(def ^mut gh : Hd (Hd (fn [x : int] : int x) 0))
(def ^mut gof : (Option (fn [int] int)) (:: (None) (Option (fn [int] int))))

(defn mk [n : int] : (Vec int)
  (let [v (:: (vec-new) (Vec int))]
    (let [^mut i 0]
      (while (< i n)
        (vec-push! v i)
        (set! i (+ i 1))))
    v))
(defn sumv [v : (Vec int)] : int
  (let [^mut i   0
        ^mut acc 0]
    (while (< i (vec-len v))
      (set! acc (+ acc (vec-get v i)))
      (set! i (+ i 1)))
    acc))
(defn first-or [v : (Vec int) d : int] : int
  (if (> (vec-len v) 0) (vec-get v 0) d))
(defn keep! [v : (Vec int)] : nil (set! gk v))
(defn mkbox [n : int] : Box (Box (mk n) n))
(defn adder [k : int] : (fn [int] int) (fn [x : int] : int (+ x k)))
(defn lenf [v : (Vec int)] : (fn [int] int) (fn [x : int] : int (+ x (vec-len v))))
(defn optlen [o : (Option (Vec int))] : int (match o (Some v) (vec-len v) (None) -1))
(defn take-or-new [o : (Option (Vec int))] : (Vec int)
  (match o (Some v) v (None) (:: (vec-new) (Vec int))))
(defn mkh [k : int] : Hd (Hd (fn [x : int] : int (+ x k)) k))
(defn somef [k : int] : (Option (fn [int] int)) (Some (fn [x : int] : int (+ x k))))
(defn ident [A] [x : A] : A x)
(defn pick [A] [c : int a : A b : A] : A (if (> c 0) a b))
(defn reset-gv-len [v : (Vec int)] : int (do (set! gv (mk 1)) (vec-len v)))
(defstruct TA [n : int])
(defstruct TB [n : int])
(defclass Tag [t] (tagf [w : t f : (fn [int] int)] : (fn [int] int)))
(definstance Tag [TA] (tagf [w f] f))
(definstance Tag [TB] (tagf [w f] (adder (f (. w n)))))
(defn via [T] [(Tag T)] [w : T f : (fn [int] int)] : (fn [int] int) (tagf w f))
(defn thcall [th : (fn [] int)] : int (th))
(defn fatcall [^fat f : (fn [int] int) a : int] : int (f a))
(defn fatrun [^fat f : (fn [int] int) a : int] : int (thcall (fn [] (f a))))
(defn fatwrap [^fat f : (fn [int] int)] : (fn [int] int) (fn [x : int] : int (+ (f x) 1)))
(defn vvlen [vv : (Vec (Vec int))] : int
  (let [^mut i   0
        ^mut acc 0]
    (while (< i (vec-len vv))
      (set! acc (+ acc (vec-len (vec-get vv i))))
      (set! i (+ i 1)))
    acc))
"""

EPILOGUE = [("len", ("glob", "gv")), ("sum", ("glob", "gk")), ("fieldn", ("glob", "gb")),
            ("sum", ("items", ("glob", "gb"))), ("optlen", ("glob", "go")),
            ("call", ("glob", "gf"), ("lit", 1)), ("vvlen", ("glob", "gvv")),
            ("call", ("hf", ("glob", "gh")), ("lit", 1)), ("hn", ("glob", "gh")),
            ("ofcall", ("glob", "gof"), ("lit", 1))]
GLOBALS = {"gv": "V", "gk": "V", "gb": "B", "go": "O", "gf": "F", "gvv": "VV",
           "gh": "H", "gof": "OF"}
TYNAME = {"int": "int", "V": "(Vec int)", "B": "Box", "O": "(Option (Vec int))",
          "F": "(fn [int] int)", "VV": "(Vec (Vec int))", "H": "Hd",
          "OF": "(Option (fn [int] int))", "S": "St", "T": "Two"}
# (a global of a type that holds a function value: not read from a lambda's
# body, which it may be -- a program that calls itself without end)
FN_HOLDERS = ("F", "H", "OF")
# what a `match` binds, by the type of its scrutinee
PAYLOAD = {"O": ["V"], "OF": ["F"], "T": ["F", "F"]}

# ---------------------------------------------------------------------------
# Values of the model.  A vector is a Python list (a handle: aliases share
# it), a Box a tuple (items-list, n) -- by value, so a copy shares the list --
# an Option ("Some", list) or ("None",), a function a Python callable.  Hd is
# (callable, n), St (option, list), Two ("T2", f, g) or ("T0",); an Option of
# a function is ("Some", callable) or ("None",).


class Abort(Exception):
    """A perform under a handler that does not resume."""


class Model:
    def __init__(self):
        self.out = []
        self.fns = {}
        self.ask_k = 0
        self.aborting = False
        self.g = {"gv": [], "gk": [], "gb": ([], 0), "go": ("None",),
                  "gf": (lambda x: x), "gvv": [], "gh": ((lambda x: x), 0),
                  "gof": ("None",)}


def wrap(n):
    """int64 arithmetic, as the compiled program does it."""
    n &= (1 << 64) - 1
    return n - (1 << 64) if n >= (1 << 63) else n


class Gen:
    """Builds one program as an AST, with a static environment of typed names."""

    def __init__(self, rng, threaded=False):
        self.rng = rng
        self.n = 0
        # (a program that starts threads also has `tv`, a ^thread-local
        # vector: each thread sees its own, freed when the thread exits)
        self.globals = dict(GLOBALS, **({"tv": "V"} if threaded else {}))
        # Names whose value was handed to an owner (a let, a global, a
        # constructor, keep!): mostly not used again.  Names bound outside the
        # loop being generated: mostly not moved inside it (a second turn
        # would move them again).  Each rule is broken one time in twenty, so
        # the pass's refusals -- and holes in them -- stay exercised.
        self.moved = set()
        self.loop_outer = set()
        # (inside a lambda's body: no call through `gf`, which the lambda may
        # become -- a program that calls itself without end)
        self.in_lam = False
        # Names bound to a view of a global (a `let` of `gv`, `(. gb items)`,
        # ...): not stored where an owner is wanted, and stale once a global
        # may have been assigned.
        self.views = set()
        self.stale = set()
        # Generated functions: name -> (params [(name, type)], return type,
        # set of consumed parameter indices).  Calls pass a consumed
        # parameter's argument as a move.
        self.fns = {}
        self.fn_order = []
        self.defining = set()
        # Functions that may assign a global (directly, through a call by
        # function value, or through another such function); `assigned` is
        # set while one is being generated.
        self.assigns = set()
        self.assigned = False
        # Functions that may perform Ask (directly or through another).  The
        # base compiler lowers a perform only in a function whose parameters
        # and result are scalars (a `(Vec int)` there evicts it from the CPS
        # backend), so only a case or an all-int function performs, and only
        # those call one that does.  `performed` is set while one is
        # generated.
        self.performs = set()
        self.perf_ok = True
        self.performed = False

    def fresh(self, p):
        self.n += 1
        return f"{p}{self.n}"

    # env: list of (name, type, mutable) visible here, innermost last
    def pick_var(self, env, ty, mut=None, own=False):
        brk = lambda: self.rng.random() < 0.05
        c = [n for (n, t, m) in env if t == ty and (mut is None or m == mut) and
             (n not in self.moved or brk()) and (not own or n not in self.loop_outer or brk()) and
             (not own or n not in self.views or brk()) and (n not in self.stale or brk())]
        if not c:
            return None
        n = self.rng.choice(c)
        if own and ty != "int":
            self.moved.add(n)
        return n

    def expr(self, ty, env, d, own=False):
        r = self.rng.random
        if ty == "int":
            opts = [("lit", 3)]
            if d > 0:
                opts += [("len", 4), ("sum", 3), ("first", 2), ("fieldn", 1), ("call", 3),
                         ("add", 2), ("optlen", 2), ("vvlen", 1), ("resetlen", 1),
                         ("hn", 1), ("ofcall", 1), ("matchv", 1), ("ifx", 0.5),
                         ("fatcall", 1), ("fatrun", 0.7)]
                if self.fns_returning("int"):
                    opts.append(("ucall", 3))
                if not self.in_lam and self.perf_ok:
                    # (every case runs under a handler that resumes once; a
                    # lambda that performs is not lowered, so none there)
                    opts.append(("perf", 5))
            if self.pick_var(env, "int"):
                opts.append(("var", 3))
            k = self.wchoice(opts)
            if k == "lit":
                return ("lit", self.rng.randint(0, 9))
            if k == "var":
                # (pick_var is partly random -- it lets a moved or stale name
                # through one time in twenty -- so the name the test above
                # found may not be found again: seed 233 program 211 died on
                # ("var", None).  A literal then; no other program changes.)
                v = self.pick_var(env, "int")
                return ("var", v) if v else ("lit", self.rng.randint(0, 9))
            if k in ("len", "sum"):
                return (k, self.expr("V", env, d - 1))
            if k == "first":
                return ("first", self.expr("V", env, d - 1))
            if k == "fieldn":
                return ("fieldn", self.expr("B", env, d - 1))
            if k == "call":
                # (a call through a function value may assign a global)
                c = ("call", self.expr("F", env, d - 1), self.expr("int", env, 0))
                self.stale |= self.views
                self.assigned = True
                return c
            if k in ("fatcall", "fatrun"):
                # (run 106: a function value into a `^fat` parameter that is
                # called, or captured by a thunk the callee runs)
                c = (k, self.expr("F", env, d - 1), self.expr("int", env, 0))
                self.stale |= self.views
                self.assigned = True
                return c
            if k == "add":
                return ("add", self.expr("int", env, d - 1), self.expr("int", env, d - 1))
            if k == "optlen":
                return ("optlen", self.expr("O", env, d - 1))
            if k == "hn":
                return ("hn", self.expr("H", env, d - 1))
            if k == "ofcall":
                c = ("ofcall", self.expr("OF", env, d - 1), self.expr("int", env, 0))
                self.stale |= self.views
                self.assigned = True
                return c
            if k == "matchv":
                return self.matchv("int", env, d, False)
            if k == "ifx":
                return self.ifx("int", env, d, False)
            if k == "ucall":
                return self.ucall("int", env, d)
            if k == "perf":
                self.performed = True
                return ("perf", self.expr("int", env, d - 1))
            if k == "resetlen":
                a = self.expr("V", env, d - 1, "noview")
                self.stale |= self.views
                self.assigned = True
                return ("resetlen", a)
            return ("vvlen", self.expr("VV", env, d - 1))
        opts = []
        if ty == "V":
            opts = [("vecof", 3), ("mk", 3), ("glob", 1)]
            if d > 0:
                opts += [("items", 1), ("take", 1)]
        elif ty == "B":
            opts = [("mkbox", 2), ("glob", 1)]
            if d > 0:
                opts.append(("box", 3))
        elif ty == "O":
            opts = [("none", 1), ("glob", 1)]
            if d > 0:
                opts.append(("some", 3))
        elif ty == "F":
            opts = [("adder", 2), ("glob", 1), ("lam", 3)]
            if d > 0:
                opts.append(("lenf", 2))
        elif ty == "VV":
            opts = [("vvnew", 3), ("glob", 1)]
        elif ty == "H":
            opts = [("mkh", 2), ("glob", 1)]
            if d > 0:
                opts.append(("hd", 3))
        elif ty == "OF":
            opts = [("nonef", 1), ("somef", 2), ("glob", 1)]
            if d > 0:
                opts.append(("some", 2))
        elif ty == "S":
            opts = [("st", 3)]
        elif ty == "T":
            opts = [("t0", 1), ("t2", 3)]
        if ty == "F":
            opts.append(("lamb", 3))
            if d > 0:
                opts.append(("hf", 1))
                # run 106: a typeclass method that hands its function
                # argument back (TA) or calls it and makes another (TB),
                # called by name and through a constrained generic; and a
                # `^fat` parameter a returned lambda keeps
                opts += [("tagf", 1.2), ("via", 1.2), ("fatwrap", 1)]
        if d > 0:
            # runs 44 to 58: a value out of one branch, a payload or a field
            # taken out by a `match`, a loop that hands back what it captured
            opts.append(("ifx", 0.7))
            if ty in ("V", "F", "B", "H"):
                opts.append(("matchv", 1.2))
            if ty == "V":
                opts.append(("sxs", 0.5))
                if not self.in_lam:
                    opts.append(("loopv", 0.8))
            if ty == "O":
                opts.append(("sfo", 0.7))
        # generics: `ident` anywhere; `pick` (one of two arguments) only where
        # no owner is wanted -- its result stored as an owner is refused
        if d > 0:
            opts.append(("ident", 1))
            if not own or own == "let":
                opts.append(("pick", 1))
        if d > 0 and self.fns_returning(ty):
            opts.append(("ucall", 3))
        noview = own == "noview"
        if noview:
            own = False
            opts = [(k, w * 0.1 if k == "glob" else w) for k, w in opts]
        elif own and own != "let":
            # (a global's value stored where an owner is wanted is refused:
            # rarely.  A `let` of one is a view of the global, which the pass
            # allows -- and which a lambda capturing it, stored where it
            # outlives a `set!` of the global, makes the case gkeep guards)
            opts = [(k, w * 0.02 if k == "glob" else w) for k, w in opts]
        elif own == "let":
            # (a view of a plain vector global is allowed; one of a global
            # Option, struct or field of one is refused: rarely)
            f = 3 if ty == "V" else 0.05
            opts = [(k, w * f if k == "glob" else (w * 0.3 if k == "items" else w)) for k, w in opts]
        c = [n for (n, t, m) in env if t == ty and n not in self.moved and n not in self.stale and
             not (noview and n in self.views)]
        if c:
            opts.append(("var", 6))
        k = self.wchoice(opts)
        if k == "var":
            v = self.pick_var(env, ty, own=own) if not noview else self.rng.choice(c)
            if v:
                return ("var", v)
            k = opts[0][0]
        if k == "glob" and ty in FN_HOLDERS and self.in_lam:
            k = {"F": "adder", "H": "mkh", "OF": "somef"}[ty]
        if k == "glob":
            return ("glob", self.rng.choice([g for g, t in self.globals.items() if t == ty]))
        if k == "vecof":
            return ("vecof", [self.rng.randint(0, 9) for _ in range(self.rng.randint(1, 4))])
        if k == "mk":
            return ("mk", self.rng.randint(0, 5))
        if k == "items":
            was_moved = set(self.moved)
            b = self.expr("B", env, d - 1, own)
            if own and b[0] == "var" and self.rng.random() < 0.8:
                # (a field of a local stored where an owner is wanted is
                # refused: mostly the field of a fresh value instead -- and
                # then the local was not moved)
                if b[1] not in was_moved:
                    self.moved.discard(b[1])
                b = ("mkbox", self.rng.randint(0, 4))
            return ("items", b)
        if k == "take":
            return ("take", self.expr("O", env, d - 1, True))
        if k == "mkbox":
            return ("mkbox", self.rng.randint(0, 4))
        if k == "box":
            return ("box", self.expr("V", env, d - 1, True), self.rng.randint(0, 9))
        if k == "none":
            return ("none",)
        if k == "some":
            return ("some", self.expr("F" if ty == "OF" else "V", env, d - 1, True))
        if k == "mkh":
            return ("mkh", self.rng.randint(0, 9))
        if k == "hd":
            return ("hd", self.expr("F", env, d - 1, True), self.rng.randint(0, 9))
        if k == "hf":
            return ("hf", self.field_of("H", env, d, own))
        if k == "nonef":
            return ("nonef",)
        if k == "somef":
            return ("somef", self.rng.randint(0, 9))
        if k == "st":
            return ("st", self.expr("O", env, max(d - 1, 0), True),
                    self.expr("V", env, max(d - 1, 0), True))
        if k == "sfo":
            return ("sfo", self.field_of("S", env, d, own))
        if k == "sxs":
            return ("sxs", self.field_of("S", env, d, own))
        if k == "t0":
            return ("t0",)
        if k == "t2":
            return ("t2", self.expr("F", env, max(d - 1, 0), True),
                    self.expr("F", env, max(d - 1, 0), True))
        if k == "matchv":
            return self.matchv(ty, env, d, own)
        if k == "ifx":
            return self.ifx(ty, env, d, own)
        if k == "loopv":
            return self.loopv(env, d)
        if k == "adder":
            return ("adder", self.rng.randint(0, 9))
        if k == "lenf":
            return ("lenf", self.expr("V", env, d - 1, True))
        if k in ("tagf", "via"):
            inst = self.rng.choice(["TA", "TA", "TB"])
            n = self.rng.randint(0, 9)
            f = self.expr("F", env, d - 1, own)
            if inst == "TB":
                # (the instance calls the function it is handed)
                self.stale |= self.views
                self.assigned = True
            return (k, inst, n, f)
        if k == "fatwrap":
            return ("fatwrap", self.expr("F", env, d - 1, own))
        if k == "lam":
            # body: x plus an int reading what is in scope (immutable names only:
            # a lambda's copy of a `^mut` cell is a different question)
            inner = [(n, t, m) for (n, t, m) in env if not m]
            was, self.in_lam = self.in_lam, True
            # (what a lambda captures it cannot move: as a loop's outer names)
            lo, self.loop_outer = self.loop_outer, self.loop_outer | {n for (n, t, m) in inner}
            body = self.expr("int", inner, max(d - 1, 1))
            self.in_lam, self.loop_outer = was, lo
            return ("lam", body)
        if k == "vvnew":
            return ("vvnew",)
        if k == "ucall":
            return self.ucall(ty, env, d)
        if k == "ident":
            return ("ident", self.expr(ty, env, d - 1, own))
        if k == "pick":
            return ("pick", self.expr("int", env, 0), self.expr(ty, env, d - 1),
                    self.expr(ty, env, d - 1))
        if k == "lamb":
            # a lambda with side effects: pushes into what it captured or a
            # global, assigns globals (`gf` too: the lambda may replace itself
            # while it runs), keeps, prints -- then a value
            inner = [(n, t, m) for (n, t, m) in env if not m]
            was, self.in_lam = self.in_lam, True
            lo, self.loop_outer = self.loop_outer, self.loop_outer | {n for (n, t, m) in inner}
            wa = self.assigned
            stmts = self.block(inner, 0, self.rng.randint(1, 3), menu="lam")
            body = self.expr("int", inner, 1)
            self.in_lam, self.loop_outer = was, lo
            self.assigned = wa
            return ("lamb", stmts, body)
        raise AssertionError(k)

    def field_of(self, ty, env, d, own):
        """The struct a field is read from.  Where an owner is wanted the
        field moves out and the struct is spent: a local of this function or
        a fresh one, mostly not a view."""
        return self.expr(ty, env, d - 1, True if own and own != "noview" else own)

    def matchv(self, ty, env, d, own):
        """A `match` as a value: its Some arm may hand the payload on (the
        scrutinee is then taken apart, and spent), or compute from it."""
        # (a value owned on one path and borrowed on another is refused:
        # mostly every path hands on something it owns)
        own = True if self.rng.random() < 0.9 else (False if own == "noview" else own)
        if ty == "V":
            sty = "O"
        elif ty == "F":
            sty = self.rng.choice(["OF", "OF", "T"])
        else:
            sty = self.rng.choice(["O", "OF", "T"])
        if sty == "O" and self.rng.random() < 0.3:
            # (a field of a struct the function owns: run 56)
            scr = ("sfo", self.expr("S", env, d - 1, True))
        else:
            scr = self.expr(sty, env, d - 1, True if own else False)
        names = [self.fresh("m") for _ in PAYLOAD[sty]]
        if self.is_view(scr):
            self.views |= set(names)
        inner = env + [(n, t, False) for n, t in zip(names, PAYLOAD[sty])]
        if PAYLOAD[sty][0] == ty and self.rng.random() < 0.6:
            arm = ("var", self.rng.choice(names))
            if own:
                self.moved.add(arm[1])
        else:
            arm = self.expr(ty, inner, d - 1, own)
        return ("matchv", sty, scr, names, arm, self.expr(ty, env, d - 1, own))

    def ifx(self, ty, env, d, own):
        """An `if` as a value: each branch its own expression."""
        own = True if self.rng.random() < 0.9 else (False if own == "noview" else own)
        return ("ifx", self.expr("int", env, min(d - 1, 1)), self.rng.randint(0, 5),
                self.expr(ty, env, d - 1, own), self.expr(ty, env, d - 1, own))

    def loopv(self, env, d):
        """A vector bound to a local, filled by a `letrec` loop that
        captures it, and handed back by the loop (run 55)."""
        return ("loopv", self.expr("V", env, d - 1, True), self.rng.randint(0, 3),
                self.rng.randint(0, 9), self.fresh("q"))

    def calm_int(self, env):
        """An int no call computes: a literal, a name, a length of a name."""
        vs = [n for (n, t, m) in env if t == "V" and n not in self.moved and n not in self.stale]
        ints = [n for (n, t, m) in env if t == "int"]
        k = self.wchoice([("lit", 3)] + ([("len", 2)] if vs else []) + ([("var", 1)] if ints else []))
        if k == "len":
            return ("len", ("var", self.rng.choice(vs)))
        if k == "var":
            return ("var", self.rng.choice(ints))
        return ("lit", self.rng.randint(0, 9))

    def fns_returning(self, ty):
        # (not from a lambda's body: a function may call `gf`, which may be
        # that lambda)
        if self.in_lam:
            return []
        return [f for f in self.fn_order if self.fns[f][1] == ty and f not in self.defining and
                (self.perf_ok or f not in self.performs)]

    def ucall(self, ty, env, d):
        f = self.rng.choice(self.fns_returning(ty))
        params, _, consumed, rec = self.fns[f]
        writes = f in self.assigns
        if f in self.performs:
            self.performed = True
        args = [self.expr(t, env, max(d - 1, 0),
                          True if i in consumed else ("noview" if writes else False))
                for i, (pn, t) in enumerate(params)]
        if writes:
            self.stale |= self.views
            self.assigned = True
        if rec:
            args.append(("lit", self.rng.randint(0, 3)))
        return ("ucall", f, args)

    def gen_fn(self):
        """A function of 1-3 parameters; its body a block, its value an
        expression of its return type (a parameter, a part of one, or
        fresh).  One in three counts down an extra parameter and calls
        itself, passing its parameters on."""
        name = f"u{len(self.fn_order)}"
        rec = self.rng.random() < 0.3
        # (one in four takes and returns ints only: one that may perform)
        scalar = self.rng.random() < 0.25
        params = [(self.fresh("p"), "int" if scalar else
                   self.wchoice([("V", 5), ("B", 2), ("O", 2), ("F", 2), ("int", 1),
                                 ("H", 1), ("OF", 1), ("S", 1), ("T", 0.5)]))
                  for _ in range(self.rng.randint(1, 3))]
        ret = "int" if rec or scalar else self.wchoice([("int", 3), ("V", 3), ("B", 1), ("O", 1), ("F", 1.5),
                                                        ("H", 0.7), ("OF", 0.7)])
        saved = (self.moved, self.views, self.stale, self.loop_outer, self.assigned)
        self.perf_ok = all(t == "int" for _, t in params) and ret == "int"
        self.performed = False
        self.assigned = rec  # (a recursive one: assume so, it calls itself before it is known)
        self.moved, self.views, self.stale, self.loop_outer = set(), set(), set(), set()
        env = [(pn, t, False) for pn, t in params]
        if rec:
            # (a recursive function's parameters are a loop's outer names:
            # each turn passes them on, so its body mostly does not move them)
            self.loop_outer = {pn for pn, _ in params}
        self.defining = {name}
        if rec:
            # (registered first so the body can call itself)
            self.fns[name] = (params, ret, set(), True)
            self.fn_order.append(name)
            stmts = self.block(env, 1, self.rng.randint(1, 3))
            # (a parameter the body moved is not passed on to the self call --
            # a fresh value goes in its place; one it did not move is passed on)
            gone = {pn for pn, _ in params if pn in self.moved}
            selfcall = ("ucall", name, [self.expr(t, [], 0, True) if pn in gone else ("var", pn)
                                        for pn, t in params] +
                        [("add", ("var", "k"), ("lit", -1))])
            res = ("ifv", ("var", "k"), 0, stmts, ("add", ("lit", 1), selfcall),
                   self.expr("int", env, 2))
            body, result = [], res
        else:
            body = self.block(env, 1, self.rng.randint(1, 4))
            if ret == "V" and self.rng.random() < 0.25:
                result = self.loopv(env, 2)
            else:
                result = self.expr(ret, env, 2, True)
        consumed = {i for i, (pn, _) in enumerate(params) if pn in self.moved}
        if self.assigned:
            self.assigns.add(name)
        if self.performed:
            self.performs.add(name)
        self.perf_ok, self.performed = True, False
        self.moved, self.views, self.stale, self.loop_outer, self.assigned = saved
        self.defining = set()
        self.fns[name] = (params, ret, consumed, rec)
        if not rec:
            self.fn_order.append(name)
        return (name, params, ret, rec, body, result)

    def wchoice(self, opts):
        tot = sum(w for _, w in opts)
        x = self.rng.uniform(0, tot)
        for k, w in opts:
            x -= w
            if x <= 0:
                return k
        return opts[-1][0]

    def vtarget(self, env):
        """A place a push goes to."""
        k = self.wchoice([("var", 5), ("glob", 2), ("items", 2), ("vv0", 1)])
        v = self.pick_var(env, "V") if k == "var" else None
        if v:
            return ("var", v)
        if k == "items":
            b = self.pick_var(env, "B")
            return ("items", ("var", b) if b and self.rng.random() < 0.5 else ("glob", "gb"))
        return ("glob", self.rng.choice(["gv", "gk"] + (["tv"] if "tv" in self.globals else [])))

    def idiom(self, env):
        """A few statements real code writes together, parts still random.
        Names they bind are scoped to the idiom (a nested block)."""
        src = [("glob", "gv"), ("glob", "gk"), ("items", ("glob", "gb")),
               ("take", ("glob", "go")), ("glob", "tv")][
            # (taking a global's Option apart is always refused: rare)
            3 if self.rng.random() < 0.03 else self.rng.choice(
                [0, 0, 0, 1, 1, 1, 2] + ([4, 4, 4] if "tv" in self.globals else []))]
        root = {"gv": "gv", "gk": "gk", "gb": "gb", "go": "go", "tv": "tv"}[
            src[1] if src[0] == "glob" else src[1][1]]
        v = self.fresh("v")
        newv = self.expr("V", env, 1, True)
        # (stale and pass are shapes the pass must refuse, and one refusal
        # loses the whole program: rarer)
        k = self.wchoice([("capture", 18), ("stale", 1), ("pass", 1)])
        body = []
        if k == "capture":
            # a view of a global captured by a lambda stored where it outlives
            # the global's next value
            body.append(("setg", "gf", ("lam", ("len", ("var", v)))))
            if self.rng.random() < 0.7:
                body.append(self.reassign(root, newv))
            body.append(("print", ("call", ("glob", "gf"), ("lit", 1))))
        elif k == "stale":
            # a view of a global read after the global was reassigned
            body.append(self.reassign(root, newv))
            body.append(("print", ("len", ("var", v))))
        else:
            # a view of a global handed to a call that reassigns it
            body.append(("print", ("resetlen", ("var", v))))
            body.append(("print", ("len", ("glob", "gv"))))
        return [("if", ("lit", 1), 0, [("let", v, "V", False, src)] + body, [])]

    def is_view(self, e):
        k = e[0]
        if k == "glob":
            return True
        if k == "var":
            return e[1] in self.views
        if k in ("items", "take", "ident", "hf", "sfo", "sxs", "loopv", "fatwrap"):
            return self.is_view(e[1])
        if k in ("tagf", "via"):
            return e[1] == "TA" and self.is_view(e[3])
        if k == "pick":
            return True
        if k == "matchv":
            return self.is_view(e[2]) or self.is_view(e[4]) or self.is_view(e[5])
        if k == "ifx":
            return self.is_view(e[3]) or self.is_view(e[4])
        return False

    @staticmethod
    def reassign(root, newv):
        if root == "gb":
            return ("setfield", newv)
        if root == "go":
            return ("setg", "go", ("some", newv))
        return ("setg", root, newv)

    def block(self, env, d, n, menu="all"):
        out = []
        env = list(env)
        for _ in range(n):
            if menu == "lam":
                k = self.wchoice([("print", 2), ("push", 4), ("setg", 3), ("keep", 1)])
            else:
                k = self.wchoice([("let", 5), ("print", 5), ("push", 3), ("setg", 3), ("setfield", 1),
                                  ("keep", 1), ("setl", 1), ("vvpush", 1), ("idiom", 0.7)] +
                                 ([("if", 1), ("loop", 1), ("match", 1)] if d > 0 else []))
            if k == "let":
                ty = self.wchoice([("V", 5), ("B", 2), ("O", 2), ("F", 2), ("int", 1), ("VV", 1),
                                   ("H", 1.5), ("OF", 1.5), ("S", 1), ("T", 1)])
                name = self.fresh({"V": "v", "B": "b", "O": "o", "F": "f", "int": "n", "VV": "w",
                                   "H": "h", "OF": "y", "S": "s", "T": "t"}[ty])
                mut = self.rng.random() < 0.2
                init = self.expr(ty, env, 2, "let")
                out.append(("let", name, ty, mut, init))
                env.append((name, ty, mut))
                if self.is_view(init):
                    self.views.add(name)
            elif k == "idiom":
                out += self.idiom(env)
            elif k == "print":
                out.append(("print", self.expr("int", env, 2)))
            elif k == "push":
                t = self.vtarget(env)
                # (a push into a global whose value a call computes is refused
                # whenever the call may assign a global -- any call through a
                # function value: `(vec-push! gk ((adder 0) 8))`.  Mostly a
                # call-free value there)
                glob_t = t[0] == "glob" or (t[0] == "items" and t[1][0] == "glob")
                val = (self.calm_int(env) if glob_t and self.rng.random() < 0.9
                       else self.expr("int", env, 1))
                out.append(("push", t, val))
            elif k == "setg":
                g = self.rng.choice(list(self.globals))
                out.append(("setg", g, self.expr(self.globals[g], env, 2, True)))
                self.stale |= self.views
                self.assigned = True
            elif k == "setfield":
                out.append(("setfield", self.expr("V", env, 1, True)))
                self.stale |= self.views
                self.assigned = True
            elif k == "keep":
                out.append(("keep", self.expr("V", env, 1, True)))
                self.stale |= self.views
                self.assigned = True
            elif k == "setl":
                c = [(n, t) for (n, t, m) in env if m]
                if c:
                    n_, t = self.rng.choice(c)
                    e = self.expr(t, env, 1, True)
                    out.append(("setl", n_, e))
                    self.moved.discard(n_)
                    self.stale.discard(n_)
                    (self.views.add if self.is_view(e) else self.views.discard)(n_)
            elif k == "vvpush":
                w = self.pick_var(env, "VV")
                tgt = ("var", w) if w else ("glob", "gvv")
                val = (("vecof", [self.rng.randint(0, 9)]) if tgt[0] == "glob" and self.rng.random() < 0.8
                       else self.expr("V", env, 1, True))
                out.append(("vvpush", tgt, val))
            elif k == "if":
                out.append(("if", self.expr("int", env, 1), self.rng.randint(0, 5),
                            self.block(env, d - 1, self.rng.randint(1, 3)),
                            self.block(env, d - 1, self.rng.randint(0, 2))))
            elif k == "loop":
                saved = self.loop_outer
                self.loop_outer = saved | {n for (n, t, m) in env}
                body = self.block(env, d - 1, self.rng.randint(1, 3))
                self.loop_outer = saved
                out.append(("loop", self.rng.randint(1, 3), body, self.fresh("i")))
            elif k == "match":
                name = self.fresh("m")
                pty = "F" if self.rng.random() < 0.3 else "V"
                scr = self.expr("OF" if pty == "F" else "O", env, 1)
                if self.is_view(scr):
                    self.views.add(name)
                out.append(("match", scr, name,
                            self.block(env + [(name, pty, False)], d - 1, self.rng.randint(1, 3)),
                            self.block(env, d - 1, self.rng.randint(0, 2))))
        return out


# ---------------------------------------------------------------------------
# Rendering


def r_expr(x):
    k = x[0]
    if k == "lit":
        return str(x[1])
    if k in ("var", "glob"):
        return x[1]
    if k == "len":
        return f"(vec-len {r_expr(x[1])})"
    if k == "sum":
        return f"(sumv {r_expr(x[1])})"
    if k == "first":
        return f"(first-or {r_expr(x[1])} -1)"
    if k == "fieldn":
        return f"(. {r_expr(x[1])} n)"
    if k == "call":
        f = r_expr(x[1])
        return f"({f} {r_expr(x[2])})"
    if k in ("fatcall", "fatrun"):
        return f"({k} {r_expr(x[1])} {r_expr(x[2])})"
    if k in ("tagf", "via"):
        return f"({k} ({x[1]} {x[2]}) {r_expr(x[3])})"
    if k == "fatwrap":
        return f"(fatwrap {r_expr(x[1])})"
    if k == "add":
        return f"(+ {r_expr(x[1])} {r_expr(x[2])})"
    if k == "optlen":
        return f"(optlen {r_expr(x[1])})"
    if k == "vvlen":
        return f"(vvlen {r_expr(x[1])})"
    if k == "resetlen":
        return f"(reset-gv-len {r_expr(x[1])})"
    if k == "perf":
        return f"(perform (Ask {r_expr(x[1])}))"
    if k == "ident":
        return f"(ident {r_expr(x[1])})"
    if k == "pick":
        return f"(pick {r_expr(x[1])} {r_expr(x[2])} {r_expr(x[3])})"
    if k == "vecof":
        return "(vec-of " + " ".join(map(str, x[1])) + ")"
    if k == "mk":
        return f"(mk {x[1]})"
    if k == "items":
        return f"(. {r_expr(x[1])} items)"
    if k == "take":
        return f"(take-or-new {r_expr(x[1])})"
    if k == "mkbox":
        return f"(mkbox {x[1]})"
    if k == "box":
        return f"(Box {r_expr(x[1])} {x[2]})"
    if k == "hn":
        return f"(. {r_expr(x[1])} n)"
    if k == "ofcall":
        # (written in place: a global handed to a helper that calls what it
        # holds is refused, as the call may assign the global)
        return f"(match {r_expr(x[1])} (Some fo) (fo {r_expr(x[2])}) (None) -1)"
    if k == "mkh":
        return f"(mkh {x[1]})"
    if k == "hd":
        return f"(Hd {r_expr(x[1])} {x[2]})"
    if k == "hf":
        return f"(. {r_expr(x[1])} f)"
    if k == "nonef":
        return "(:: (None) (Option (fn [int] int)))"
    if k == "somef":
        return f"(somef {x[1]})"
    if k == "st":
        return f"(St {r_expr(x[1])} {r_expr(x[2])})"
    if k == "sfo":
        return f"(. {r_expr(x[1])} o)"
    if k == "sxs":
        return f"(. {r_expr(x[1])} xs)"
    if k == "t0":
        return "(T0)"
    if k == "t2":
        return f"(T2 {r_expr(x[1])} {r_expr(x[2])})"
    if k == "matchv":
        _, sty, scr, names, arm, els = x
        some, none = ("T2", "T0") if sty == "T" else ("Some", "None")
        return (f"(match {r_expr(scr)} ({some} {' '.join(names)}) {r_expr(arm)} "
                f"({none}) {r_expr(els)})")
    if k == "ifx":
        return f"(if (> {r_expr(x[1])} {x[2]}) {r_expr(x[3])} {r_expr(x[4])})"
    if k == "loopv":
        _, src, n, kk, q = x
        return (f"(let [{q} : (Vec int) {r_expr(src)}] (letrec [{q}go (fn [i : int] : (Vec int) "
                f"(if (>= i {n}) {q} (do (vec-push! {q} (+ i {kk})) ({q}go (+ i 1)))))] ({q}go 0)))")
    if k == "none":
        return "(:: (None) (Option (Vec int)))"
    if k == "some":
        return f"(Some {r_expr(x[1])})"
    if k == "adder":
        return f"(adder {x[1]})"
    if k == "lenf":
        return f"(lenf {r_expr(x[1])})"
    if k == "lam":
        return f"(fn [x : int] : int (+ x {r_expr(x[1])}))"
    if k == "vvnew":
        return "(:: (vec-new) (Vec (Vec int)))"
    if k == "lamb":
        return f"(fn [x : int] : int {r_block(x[1], 4, '(+ x ' + r_expr(x[2]) + ')')})"
    if k == "ucall":
        return "(" + " ".join([x[1]] + [r_expr(a) for a in x[2]]) + ")"
    if k == "ifv":
        return (f"(if (> {r_expr(x[1])} {x[2]}) {r_block(x[3], 6, r_expr(x[4]))} "
                f"{r_expr(x[5])})")
    raise AssertionError(k)


def r_place(p):
    if p[0] == "items":
        return f"(. {r_expr(p[1])} items)"
    return p[1]


def r_block(stmts, ind, tail="0"):
    """A block is `(do s ... tail)`; a `let` wraps the rest of its block."""
    sp = " " * ind
    if not stmts:
        return tail
    items = []
    for i, s in enumerate(stmts):
        if s[0] == "let":
            _, name, ty, mut, e = s
            rest = r_block(stmts[i + 1:], ind + 2, tail)
            items.append(f"(let [{'^mut ' if mut else ''}{name} : {TYNAME[ty]} {r_expr(e)}]\n{sp}  {rest})")
            break
        items.append(r_stmt(s, ind))
    else:
        items.append(tail)
    if len(items) == 1:
        return items[0]
    return "(do " + f"\n{sp}    ".join(items) + ")"


def r_stmt(s, ind):
    k = s[0]
    if k == "print":
        return f"(println {r_expr(s[1])})"
    if k == "push":
        return f"(vec-push! {r_place(s[1])} {r_expr(s[2])})"
    if k == "setg":
        return f"(set! {s[1]} {r_expr(s[2])})"
    if k == "setfield":
        return f"(set! (.items gb) {r_expr(s[1])})"
    if k == "keep":
        return f"(keep! {r_expr(s[1])})"
    if k == "setl":
        return f"(set! {s[1]} {r_expr(s[2])})"
    if k == "vvpush":
        return f"(vec-push! {r_place(s[1])} {r_expr(s[2])})"
    if k == "if":
        sp = " " * (ind + 4)
        return (f"(if (> {r_expr(s[1])} {s[2]})\n{sp}{r_block(s[3], ind + 4)}\n"
                f"{sp}{r_block(s[4], ind + 4)})")
    if k == "loop":
        sp = " " * (ind + 2)
        i = s[3]
        return (f"(let [^mut {i} 0]\n{sp}(while (< {i} {s[1]})\n{sp}  {r_block(s[2], ind + 4)}\n"
                f"{sp}  (set! {i} (+ {i} 1))))")
    if k == "match":
        sp = " " * (ind + 2)
        return (f"(match {r_expr(s[1])}\n{sp}(Some {s[2]}) {r_block(s[3], ind + 4)}\n"
                f"{sp}(None) {r_block(s[4], ind + 4)})")
    raise AssertionError(k)


# ---------------------------------------------------------------------------
# The interpreter


def ev(x, env, m):
    k = x[0]
    if k == "lit":
        return x[1]
    if k == "var":
        return env[x[1]][0]
    if k == "glob":
        return m.g[x[1]]
    if k == "len":
        return len(ev(x[1], env, m))
    if k == "sum":
        return wrap(sum(ev(x[1], env, m)))
    if k == "first":
        v = ev(x[1], env, m)
        return v[0] if v else -1
    if k == "fieldn":
        return ev(x[1], env, m)[1]
    if k == "call":
        f = ev(x[1], env, m)
        return wrap(f(ev(x[2], env, m)))
    if k in ("fatcall", "fatrun"):
        f = ev(x[1], env, m)
        return wrap(f(ev(x[2], env, m)))
    if k in ("tagf", "via"):
        f = ev(x[3], env, m)
        if x[1] == "TA":
            return f
        r = wrap(f(x[2]))
        return lambda a: wrap(a + r)
    if k == "fatwrap":
        f = ev(x[1], env, m)
        return lambda a: wrap(f(a) + 1)
    if k == "add":
        a = ev(x[1], env, m)
        return wrap(a + ev(x[2], env, m))
    if k == "optlen":
        o = ev(x[1], env, m)
        return len(o[1]) if o[0] == "Some" else -1
    if k == "vvlen":
        return sum(len(e) for e in ev(x[1], env, m))
    if k == "resetlen":
        v = ev(x[1], env, m)
        m.g["gv"] = [0]
        return len(v)
    if k == "perf":
        n = ev(x[1], env, m)
        if m.aborting:
            # (the case's handler does not resume: the case ends here)
            raise Abort()
        return wrap(n + m.ask_k)
    if k == "ident":
        return ev(x[1], env, m)
    if k == "pick":
        c = ev(x[1], env, m)
        a = ev(x[2], env, m)
        b = ev(x[3], env, m)
        return a if c > 0 else b
    if k == "vecof":
        return list(x[1])
    if k == "mk":
        return list(range(x[1]))
    if k == "items":
        return ev(x[1], env, m)[0]
    if k == "take":
        o = ev(x[1], env, m)
        return o[1] if o[0] == "Some" else []
    if k == "mkbox":
        return (list(range(x[1])), x[1])
    if k == "box":
        return (ev(x[1], env, m), x[2])
    if k == "hn":
        return ev(x[1], env, m)[1]
    if k == "ofcall":
        o = ev(x[1], env, m)
        a = ev(x[2], env, m)
        return wrap(o[1](a)) if o[0] == "Some" else -1
    if k == "mkh":
        kk = x[1]
        return ((lambda a: wrap(a + kk)), kk)
    if k == "hd":
        return (ev(x[1], env, m), x[2])
    if k == "hf":
        return ev(x[1], env, m)[0]
    if k == "nonef":
        return ("None",)
    if k == "somef":
        kk = x[1]
        return ("Some", lambda a: wrap(a + kk))
    if k == "st":
        o = ev(x[1], env, m)
        return (o, ev(x[2], env, m))
    if k == "sfo":
        return ev(x[1], env, m)[0]
    if k == "sxs":
        return ev(x[1], env, m)[1]
    if k == "t0":
        return ("T0",)
    if k == "t2":
        f = ev(x[1], env, m)
        return ("T2", f, ev(x[2], env, m))
    if k == "matchv":
        _, sty, scr, names, arm, els = x
        o = ev(scr, env, m)
        if o[0] in ("Some", "T2"):
            return ev(arm, dict(env, **{n: [v] for n, v in zip(names, o[1:])}), m)
        return ev(els, env, m)
    if k == "ifx":
        return ev(x[3] if ev(x[1], env, m) > x[2] else x[4], env, m)
    if k == "loopv":
        v = ev(x[1], env, m)
        for i in range(x[2]):
            v.append(i + x[3])
        return v
    if k == "none":
        return ("None",)
    if k == "some":
        return ("Some", ev(x[1], env, m))
    if k == "adder":
        kk = x[1]
        return lambda a: wrap(a + kk)
    if k == "lenf":
        v = ev(x[1], env, m)
        return lambda a: wrap(a + len(v))
    if k == "lam":
        body, cenv = x[1], dict(env)
        return lambda a: wrap(a + ev(body, cenv, m))
    if k == "vvnew":
        return []
    if k == "lamb":
        stmts, body, cenv = x[1], x[2], dict(env)

        def f(a):
            e2 = run_block(stmts, cenv, m)
            return wrap(a + ev(body, e2, m))
        return f
    if k == "ucall":
        params, rec, fbody, fres = m.fns[x[1]]
        vals = [ev(a, env, m) for a in x[2]]
        fenv = {pn: [v] for pn, v in zip(params, vals)}
        e2 = run_block(fbody, fenv, m)
        return ev(fres, e2, m)
    if k == "ifv":
        if ev(x[1], env, m) > x[2]:
            e2 = run_block(x[3], env, m)
            return ev(x[4], e2, m)
        return ev(x[5], env, m)
    raise AssertionError(k)


def place(p, env, m):
    if p[0] == "items":
        return ev(p[1], env, m)[0]
    return ev(p, env, m)


def run_block(stmts, env, m):
    """env maps a name to a one-element list (its cell): a `let` makes a new
    cell in a copy of env, a `set!` writes the cell it names, so an inner
    block's `set!` of an outer `^mut` local is seen after the block."""
    env = dict(env)
    for s in stmts:
        k = s[0]
        if k == "let":
            env[s[1]] = [ev(s[4], env, m)]
        elif k == "print":
            m.out.append(str(ev(s[1], env, m)))
        elif k in ("push", "vvpush"):
            p = place(s[1], env, m)
            p.append(ev(s[2], env, m))
        elif k == "setg":
            m.g[s[1]] = ev(s[2], env, m)
        elif k == "setfield":
            v = ev(s[1], env, m)
            m.g["gb"] = (v, m.g["gb"][1])
        elif k == "keep":
            m.g["gk"] = ev(s[1], env, m)
        elif k == "setl":
            env[s[1]][0] = ev(s[2], env, m)
        elif k == "if":
            run_block(s[3] if ev(s[1], env, m) > s[2] else s[4], env, m)
        elif k == "loop":
            for _ in range(s[1]):
                run_block(s[2], env, m)
        elif k == "match":
            o = ev(s[1], env, m)
            if o[0] == "Some":
                run_block(s[3], dict(env, **{s[2]: [o[1]]}), m)
            else:
                run_block(s[4], env, m)
        else:
            raise AssertionError(k)
    return env


def gen_program(seed, idx, n_cases):
    rng = random.Random(seed * 100003 + idx)
    threaded = rng.random() < 0.25
    g = Gen(rng, threaded)
    ask_k = rng.randint(10, 99)
    fns = [g.gen_fn() for _ in range(rng.randint(1, 4))]
    cases = [g.block([], 2, rng.randint(3, 8)) for _ in range(n_cases)]
    # (in a program that starts threads, about half the cases run on a thread
    # of their own, joined before the next case starts: the same order as
    # the model, and a fresh `tv` each)
    on_thread = [threaded and rng.random() < 0.5 for _ in range(n_cases)]
    # (three cases in ten run under a handler that does not resume: a perform
    # there ends the case, and what the case held leaks -- TUR-W0730)
    aborts = [rng.random() < 0.3 for _ in range(n_cases)]
    src = PRELUDE.format(seed=seed, idx=idx)
    if threaded:
        src = src.replace("(defstruct Box", '(load "stdlib/thread.tur")\n(defstruct Box', 1)
        src += "(def ^mut ^thread-local tv : (Vec int) (:: (vec-new) (Vec int)))\n"
    for (name, params, ret, rec, body, result) in fns:
        ps = [f"{pn} : {TYNAME[t]}" for pn, t in params] + (["k : int"] if rec else [])
        src += f"\n(defn {name} [{' '.join(ps)}] : {TYNAME[ret]}\n  {r_block(body, 2, r_expr(result))})\n"
    calls = []
    for i, c in enumerate(cases):
        src += f"\n(defn case{i} [] : int\n  {r_block(c, 2)})\n"
        # (each case under a handler for Ask that resumes once with n + ask_k)
        clause = f"(+ n {ask_k})" if aborts[i] else f"(resume r (+ n {ask_k}))"
        src += f"(defn run{i} [] : int (handle (case{i}) (Ask [n] r) {clause}))\n"
        if on_thread[i]:
            src += f"(defn w{i} [arg : ptr<void>] : ptr<void> (do (run{i}) arg))\n"
            calls.append(f"(unsafe (let [t (thread-spawn-fn w{i} (:: 0 ptr<void>))] (thread-join t)))")
        else:
            calls.append(f"(run{i})")
    # (and what the globals hold at the end: a free that went wrong shows here)
    tail = [("print", e) for e in EPILOGUE] + ([("print", ("len", ("glob", "tv")))] if threaded else [])
    src += ("\n(defn main [] : int\n  (do " + "\n      ".join(calls) +
            "\n      " + r_block(tail, 6) + "))\n")
    m = Model()
    m.ask_k = ask_k
    m.g["tv"] = []
    for (name, params, ret, rec, body, result) in fns:
        m.fns[name] = ([pn for pn, _ in params] + (["k"] if rec else []), rec, body, result)
    for i, c in enumerate(cases):
        main_tv = m.g["tv"]
        if on_thread[i]:
            m.g["tv"] = []
        m.aborting = aborts[i]
        try:
            run_block(c, {}, m)
        except Abort:
            pass
        m.aborting = False
        if on_thread[i]:
            m.g["tv"] = main_tv
    run_block(tail, {}, m)
    return src, "".join(o + "\n" for o in m.out)


# ---------------------------------------------------------------------------
# Running


def resolve_performs(src_text):
    """The program with each `(perform (Ask E))` replaced by the value a
    resuming clause gives it, `(+ E k)`: the same output when every clause
    resumes, and nothing for the effect backend to lower."""
    m = re.search(r"\(resume r \(\+ n (\d+)\)\)", src_text)
    if not m:
        return None
    k, out, i = m.group(1), [], 0
    while True:
        j = src_text.find("(perform (Ask ", i)
        if j < 0:
            out.append(src_text[i:])
            return "".join(out)
        a = p = j + len("(perform (Ask ")
        depth = 1
        while depth:
            depth += {"(": 1, ")": -1}.get(src_text[p], 0)
            p += 1
        out.append(src_text[i:j] + f"(+ {src_text[a:p - 1]} {k})")
        i = p + 1


# The flag of the "on" arm (--flag).  The verdicts were written for owned-sig:
# under another flag a SILENT-LEAK is that flag's to judge, while WRONG, UNSOUND
# and BUILD mean the same thing.
FLAG = "--enable=owned-sig"

ABORT_RE = re.compile(r"\(Ask \[n\] r\) \(\+ n (\d+)\)\)")
LEAK_RE = re.compile(r"SUMMARY: AddressSanitizer: (\d+) byte\(s\) leaked")
SAN_RE = re.compile(r"ERROR: AddressSanitizer: [A-Za-z-]+|runtime error: [^\n]*")


def run_arm(tur, build, src, d, flags, tag):
    env = dict(os.environ, TUR_NO_GLOBAL_SPICES="1", TUR_RUNTIME="source",
               TUR_CC_FLAGS=ASAN_CC.format(build=build))
    exe = os.path.join(d, f"{tag}.bin")
    try:
        b = subprocess.run([tur] + flags + ["build", src, "-o", exe], capture_output=True,
                           text=True, env=env, timeout=BUILD_TIMEOUT)
    except subprocess.TimeoutExpired:
        return {"status": "BUILD", "detail": "build timed out", "build": ""}
    blog = b.stdout + b.stderr
    if not os.path.exists(exe):
        if re.search(r"error \[TUR-E07\d\d\]", blog):
            return {"status": "REFUSED", "build": blog,
                    "detail": re.search(r"error \[TUR-E07\d\d\][^\n]*", blog).group(0)[:160]}
        m = re.search(r"error[^\n]*", blog)
        return {"status": "BUILD", "build": blog, "detail": (m.group(0) if m else blog[-300:])[:200]}
    res = {"build": blog, "warned": bool(re.search(r"warning \[TUR-W07(2[1-9]|3[012])\]", blog)),
           "gave_up": bool(re.search(r"warning \[TUR-W0731\](?![^\n]*(?:assigned again|kept by something that frees it))", blog))}
    # (twice: LeakSanitizer ends the process before a buffered stdout is
    # flushed, so the output is read with leak detection off, and the leak
    # count from a second run)
    try:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=RUN_TIMEOUT,
                           env=dict(env, ASAN_OPTIONS="detect_leaks=0",
                                    UBSAN_OPTIONS="print_stacktrace=1"))
        lr = subprocess.run([exe], capture_output=True, text=True, timeout=RUN_TIMEOUT,
                            env=dict(env, ASAN_OPTIONS="detect_leaks=1",
                                     LSAN_OPTIONS="use_stacks=0:use_registers=0"))
    except subprocess.TimeoutExpired:
        res.update(status="TIMEOUT", detail="")
        return res
    res["stdout"] = r.stdout
    san = SAN_RE.search(r.stderr)
    lk = LEAK_RE.search(lr.stderr)
    res["leak"] = int(lk.group(1)) if lk else 0
    if san and "LeakSanitizer" not in san.group(0):
        res.update(status="UNSOUND", detail=san.group(0)[:200], stderr=r.stderr)
    else:
        res.update(status="RAN", detail="", stderr=r.stderr)
    return res


FEATURES = [
    # (name, pattern over the program after the prelude)
    ("threads", r"thread-spawn-fn"),
    ("thread-local", r"\(set! tv |[ (]tv[ )]"),
    ("perform", r"\(perform "),
    ("an aborting handler", r"\(Ask \[n\] r\) \(\+ n"),
    ("generics", r"\((ident|pick) "),
    ("a typeclass method handed a function", r"\((tagf|via) \(T[AB] \d"),
    ("a ^fat parameter", r"\((fatcall|fatrun|fatwrap) "),
    ("recursion", r" k : int\]"),
    ("calls of generated functions", r"\(u\d+ "),
    ("side-effecting lambdas", r"\(fn \[x : int\] : int \(do "),
    ("a struct holding a lambda", r"\(Hd \(|\(mkh \d|[( ]gh[) ]"),
    ("a sum holding a lambda", r"\(somef \d|\(T2 \(|\(Some \((fn|adder|lenf) |[( ]gof[) ]"),
    ("a match as a value", r"\(match [^\n]*\((Some|T2) m\d+( m\d+)?\) [^\n]*\((None|T0)\) "),
    ("a field taken by a match", r"\(match \(\. [^\n]* o\) "),
    ("an if as a value", r"\(if \(> [^\n]*\) \d\) [^\n]"),
    ("a loop handing back its capture", r"\(letrec \["),
]


def features(src_text):
    body = src_text[src_text.index("(defn vvlen"):src_text.index("(defn main ")]
    # (a thread is started from `main`)
    return [n for n, pat in FEATURES if re.search(pat, src_text if n == "threads" else body)]


def check(tur, build, seed, idx, n_cases, base, save_dir):
    try:
        src_text, want = gen_program(seed, idx, n_cases)
    except Exception as ex:  # a generator or model bug: say so, do not stop the run
        return idx, "GEN-ERROR", f"{type(ex).__name__}: {str(ex)[:120]}", True, []
    with tempfile.TemporaryDirectory(prefix="ofz") as d:
        src = os.path.join(d, f"ofz_{seed}_{idx}.tur")
        with open(src, "w") as f:
            f.write(src_text)
        on = run_arm(tur, build, src, d, [FLAG], "on")
        verdict, detail = on["status"], on.get("detail", "")
        if verdict == "RAN":
            if on["stdout"] != want:
                verdict, detail = "WRONG", diff_line(want, on["stdout"])
            elif on["leak"] == 0:
                # (a program the build said leaks a local, TUR-W0731, and
                # that leaks nothing: the warning is wrong, or what it
                # names is still held by a global when the program ends)
                verdict = "CLEAN-WARNED" if on["gave_up"] else "CLEAN"
            elif on["warned"]:
                verdict, detail = "LEAK-WARNED", f"{on['leak']} B"
            else:
                verdict, detail = "SILENT-LEAK", f"{on['leak']} B"
        off = None
        if base or verdict in ("SILENT-LEAK", "WRONG", "UNSOUND", "BUILD"):
            off = run_arm(tur, build, src, d, [], "off")
            if off["status"] == "RAN" and off["stdout"] != want:
                detail += f" [BASE-WRONG: {diff_line(want, off['stdout'])}]"
                # (the flag-off build prints the same lines: the answer is the
                # base compiler's, or the model's, and not the pass's.  A
                # NOTE to read, not a failure of the run)
                if verdict == "WRONG" and off["stdout"] == on["stdout"]:
                    verdict = "WRONG(base)"
            elif off["status"] != "RAN":
                detail += f" [base: {off['status']} {off.get('detail', '')}]"
            if verdict == "BUILD" and off["status"] == "BUILD":
                verdict = "BASE-REJECTS"
            if verdict == "SILENT-LEAK" and off["status"] == "RAN" and off.get("leak", 0) >= on["leak"]:
                verdict = "SILENT-LEAK(base)"
                detail += f" (flag off leaks {off['leak']} B)"
                # (the flag-off build leaks on abort too, so an abort leak
                # the pass did not warn of would hide here: the same program
                # with every clause resuming must leak as much)
                if ABORT_RE.search(src_text):
                    rsrc = os.path.join(d, f"ofz_{seed}_{idx}_resumed.tur")
                    with open(rsrc, "w") as f:
                        f.write(ABORT_RE.sub(r"(Ask [n] r) (resume r (+ n \1)))", src_text))
                    rs = run_arm(tur, build, rsrc, d, [FLAG], "res")
                    if rs["status"] == "RAN" and rs["leak"] < on["leak"]:
                        verdict = "SILENT-LEAK"
                        detail += f" [an aborting clause leaks {on['leak'] - rs['leak']} B unwarned]"
            # (the flag-off build cannot lower a perform the pass's rewrite
            # made lowerable, so there is no flag-off leak to compare: when
            # every clause resumes, compare the two builds of the program
            # with each perform replaced by its resumed value.  The same
            # leak there with the flag on, and no less with it off, is the
            # base compiler's leak)
            if (verdict == "SILENT-LEAK" and off["status"] == "BUILD" and
                    not ABORT_RE.search(src_text)):
                psrc_text = resolve_performs(src_text)
                if psrc_text:
                    psrc = os.path.join(d, f"ofz_{seed}_{idx}_noperf.tur")
                    with open(psrc, "w") as f:
                        f.write(psrc_text)
                    pon = run_arm(tur, build, psrc, d, [FLAG], "pon")
                    poff = run_arm(tur, build, psrc, d, [], "poff")
                    if (pon["status"] == "RAN" and poff["status"] == "RAN" and
                            pon["stdout"] == want and pon["leak"] == on["leak"] and
                            poff["leak"] >= on["leak"]):
                        verdict = "SILENT-LEAK(base)"
                        detail += f" (performs resolved: flag off leaks {poff['leak']} B)"
            # (the flag-off build reads freed memory too: the base
            # compiler's, which the pass does not stop.  A NOTE to read)
            if verdict == "UNSOUND" and off["status"] == "UNSOUND" and off.get("detail") == on.get("detail"):
                verdict = "UNSOUND(base)"
        fail = verdict in ("SILENT-LEAK", "WRONG", "UNSOUND", "BUILD", "TIMEOUT")
        if save_dir and (fail or "BASE-WRONG" in detail):
            os.makedirs(save_dir, exist_ok=True)
            base_n = os.path.join(save_dir, f"ofz_{seed}_{idx}")
            with open(base_n + ".tur", "w") as f:
                f.write(src_text)
            with open(base_n + ".expected", "w") as f:
                f.write(want)
            with open(base_n + ".log", "w") as f:
                f.write(f"verdict: {verdict} {detail}\n\n--- build (flag on)\n{on.get('build', '')}\n"
                        f"--- stdout (flag on)\n{on.get('stdout', '')}\n--- stderr (flag on)\n"
                        f"{on.get('stderr', '')[:6000]}\n")
    return idx, verdict, detail, fail, features(src_text)


def diff_line(want, got):
    w, g = want.splitlines(), got.splitlines()
    for i in range(max(len(w), len(g))):
        a = w[i] if i < len(w) else "<none>"
        b = g[i] if i < len(g) else "<none>"
        if a != b:
            return f"line {i + 1}: want {a} got {b}"
    return "?"


def main():
    global FLAG
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--n", type=int, default=50)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--cases", type=int, default=3, help="case functions per program")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    ap.add_argument("--base", action="store_true", help="also check every flag-off arm")
    ap.add_argument("--save-dir")
    ap.add_argument("--tur", default=os.path.join(REPO, "build", "tur"))
    ap.add_argument("--flag", default=FLAG, help="the flag of the \"on\" arm, written --flag=--enable=NAME (default --enable=owned-sig)")
    ap.add_argument("--print", nargs=2, type=int, metavar=("SEED", "IDX"),
                    help="print one program and its expected output, then exit")
    a = ap.parse_args()
    FLAG = a.flag
    if a.print:
        s, w = gen_program(a.print[0], a.print[1], a.cases)
        sys.stdout.write(s + "\n;; expected output:\n" + "".join(";; " + l + "\n" for l in w.splitlines()))
        return 0
    build = os.path.dirname(os.path.abspath(a.tur))
    counts, fails, why, feat = {}, 0, {}, {}
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        futs = [ex.submit(check, a.tur, build, a.seed, i, a.cases, a.base, a.save_dir)
                for i in range(a.start, a.start + a.n)]
        for fu in concurrent.futures.as_completed(futs):
            idx, v, detail, fail, fs = fu.result()
            if v in ("CLEAN", "CLEAN-WARNED", "LEAK-WARNED", "SILENT-LEAK(base)"):
                for n in fs:
                    feat[n] = feat.get(n, 0) + 1
            key = v + (" +base-wrong" if "BASE-WRONG" in detail else "")
            counts[key] = counts.get(key, 0) + 1
            if v == "REFUSED":
                r = re.sub(r"\('[^']*'\)|'[^']*'", "", detail.split("owner not placed: ")[-1]).strip()
                why[r] = why.get(r, 0) + 1
            if fail or "BASE-WRONG" in detail or v in ("SILENT-LEAK(base)", "WRONG(base)", "UNSOUND(base)",
                                                           "CLEAN-WARNED"):
                print(f"{'FAIL' if fail else 'NOTE'} seed={a.seed} idx={idx} {v} {detail}", flush=True)
            fails += fail
    for r, c in sorted(why.items(), key=lambda kv: -kv[1])[:8]:
        print(f"  refused {c:4d}  {r}")
    print("accepted programs using: " +
          ", ".join(f"{n} {feat.get(n, 0)}" for n, _ in FEATURES))
    print("summary: " + ", ".join(f"{k} {v}" for k, v in sorted(counts.items())) +
          f" (seed {a.seed}, programs {a.start}..{a.start + a.n - 1})")
    # (a run in which no program was built and run measured nothing: seed 106
    # first ran with a prelude name a generated function also used, and its
    # 300 programs were all BASE-REJECTS or REFUSED, with exit 0)
    if a.n >= 20 and not any(counts.get(k, 0) for k in counts if not k.startswith(("BASE-REJECTS", "REFUSED"))):
        print("GEN-ERROR: no program was built and run; read one with --print", flush=True)
        return 1
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
