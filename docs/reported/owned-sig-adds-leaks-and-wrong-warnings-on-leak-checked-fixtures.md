# owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures

Severity: low-medium (a leak, and a wrong warning; `--enable=owned-sig`
only; never a memory error). Found 2026-12-24, settling the
`owned-containers` reports under this flag
([owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md),
item 9 step 4). **Open.** One of its classes is fixed (below).

`tests/run-leak-check.sh` holds 547 ordinary fixtures leak-free (those
that carry `requires.leak-check` and whose own flags name neither
ownership experiment). Nothing had run them with `--enable=owned-sig`
and LeakSanitizer on: the forced-on suite runs with leak detection off,
and the score takes the `owned-*` fixtures only.

```sh
SCORE_SET=leak-check bash tools/spike/owned-score.sh                    # no flag
SCORE_SET=leak-check bash tools/spike/owned-score.sh --enable=owned-sig
```

| | Clean | Leak | of which no warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 (the gate's known leaks) | | 0 | 0 |
| `--enable=owned-sig`, as found | 464 | 48 | 24 | 35 | 0 |
| `--enable=owned-sig`, after the first fix below | 468 | 44 | 20 | 35 | 0 |
| `--enable=owned-sig`, after the second round of fixes below | 473 | 39 | 13 | 35 | 0 |
| `--enable=owned-sig`, after the third round of fixes below | 476 | 36 | 10 | 35 | 0 |
| `--enable=owned-sig`, after the fourth round of fixes below | 484 | 28 | 10 | 35 | 0 |
| `--enable=owned-sig`, after the fifth round of fixes below | 488 | 24 | 10 | 35 | 0 |
| `--enable=owned-sig`, after the sixth round of fixes below | 493 | 19 | 11 | 35 | 0 |
| `--enable=owned-sig`, after the eighth round of fixes below | 496 | 16 | 11 | 35 | 0 |
| `--enable=owned-sig`, after the ninth round of fixes below | 498 | 14 | 11 | 35 | 0 |
| `--enable=owned-sig`, after all the fixes below (current) | 499 | 13 | 11 | 35 | 0 |

Of the 526 that are clean with no flag, now: 496 are clean with the
flag, 30 are refused, and **none leaks** (29, 10 of
them with none, when filed; the lists below are as first written, and
the "Fixed" sections at the end say which names have left them). Two
defects. (The 11th leak with no warning is
`closure-struct-partly-owned-kept`, which leaks with no flag too: it
lost a TUR-W0726 about lambdas that are freed now, and what it still
leaks is the base compiler's.)

**Defect 1: no fixture of the gate leaks with the flag only now** (tenth
round below). **It is not closed.** Shapes that are not the gate's
fixtures still leak with the flag and nothing said, each but the last
as much with no flag; the probes pin them: `n617`, `n624`,
`n637`, `n644`, `n651` (a lambda handed back by a performing function
under a handler that resumes twice), `n719` (a `^mut` local that holds
an `Option` of a lambda, in a function that performs), `n720` (an
`Option` of an `Option` of a lambda), `n655` (a lambda a call
made, written as an argument, in the five positions the fifteenth part
does not bind it), `n657`, `n659` and `n661` (below). The closures a chained call on a
curried function makes were one more and are freed since 2026-12-26
(fourteenth part; `tests/fixtures/owned-sig-curried-call-chain`), and
so is a lambda a call made, written as an argument of a callee that
only calls it (`n650`; fifteenth part,
`tests/fixtures/owned-sig-fn-arg-made-by-call`).

**The flag added leaks outside the gate, found 2026-12-26; three of the
four fixtures are fixed.** `tools/spike/owned-leak-compare.sh` compares
leaked bytes, flag on against flag off, over every ordinary fixture
(3,659). Four leaked more with the flag than with none:

| Fixture | No flag | Flag, sixteenth part | Flag now (eighteenth part) |
| --- | --- | --- | --- |
| `self-recursive-goal-into-fat-sink` | 480 B | 984 B | 480 B |
| `sx2-dfs-driver` | 352 B | 792 B | 352 B |
| `httpd-mw-recover` | 0 | 24 B | 0 |
| `mut-container-sum-captured-by-lambda` | 1,472 B | 1,600 B | **1,600 B, with a warning; open** |

The fourth: a captured `^mut` local of a `defdata` that holds a
container is a heap box with the flag and a struct by value with none,
and the rule that lets a captured cell own its value takes a bare
container only, so the 16 B box of each value is freed by nobody. The
causes of the first three (plan, "Step 8, seventeenth and eighteenth
parts"): the box a function or a lambda that captures nothing is packed
into for a `^fat` parameter the callee only reads (a constant now); a
`^fat` handle captured by a lambda that leaves and by a lambda made
inside it (the outer one frees); a capturing lambda written in place for
a `^fat` parameter (bound and freed). The whole comparison now: 2,565
fixtures leak nothing with the flag, 900 the same as with none, 88
fewer, 1 more, 98 do not build with it. `n657`'s first half leaks what
it does with no flag (3,600 B; 4,320 B before); its second half (a
lambda handed to a generic callee that hands it back through a
generator) is open. Open beside it: `n659` (a `^fat` parameter handed
back as a bare pointer; 48 B, the same with no flag) and `n661` (a
returned lambda typed as a bare pointer, whose inner lambda captured a
second name of a `^fat` parameter: 2,880 B with the flag against
1,440 B with none; warned since 2026-12-27 by `TUR-W0733`, which says
the two functions are not checked. Still a leak. The 1,440 B more are
the handles the flag-off build frees too early: with the returned lambda
called twice that build reads freed memory, probe `n741`).
(`n634` and `n542` were the base compiler's leak and are clean since
2026-12-25: the box an `Option` keeps a struct in, in a function that
performs, when the constructor's argument holds a call; what is left of
that box is
[sum-payload-box-leaks-when-captured-nested-or-held](sum-payload-box-leaks-when-captured-nested-or-held.md)). And
the count "with no warning" in the table goes by file, so a leak in a
file that has an unrelated warning is counted as warned: the last
fixture fixed was one.

**Still open, defect 2: 23 fixtures run leak-free and are warned that
they leak** (33 until 2026-12-30; "Fixed 2026-12-30" at the end). The
count was 19 while the score counted TUR-W0731 only; TUR-W0726 and
TUR-W0727 say "is never freed" too. Of the 23, 19 carry TUR-W0731 and 4
carry TUR-W0727: a `^mut` sum local, a struct built from
`(ident cap)`, a sum handed back by a call into a plain function, and
an `if` of two sums of a struct. `grep '^WARNCLEAN'` in the score's
`results` file lists them.

## 1. A leak the flag adds, with nothing said: 10 fixtures

`async-fn-param-spawn-awaited`, `closure-combinator-env-released`,
`closure-moved-into-result-struct-cps`, `httpd-mw-etag`,
`httpd-mw-request-id`, `httpd-mw-secure-headers`, `httpd-mw-timeout`,
`httpd-mw-trust-proxy`, `struct-closure-field-handed-out-freed`,
`sum-local-match-init-over-call-freed`.

Every one has a function value in it. The smallest
(`struct-closure-field-handed-out-freed`, 16 B):

```turmeric
(defstruct F [f : (fn [int] int) n : int])
(defn get-p [h : (fn [int] int)] : (fn [int] int)
  (let [w (F (fn [x : int] : int (h (+ x 1))) 3)] (.f w)))
(defn main [] : int
  (let [d (fn [x : int] : int (* x 7))]
    (println ((get-p d) 2)))
  0)
```

With no flag the base compiler frees `d`. With the flag the pass takes
`d` as handed to a callee that keeps it, places no free, and says
nothing: a function-valued local handed to a call is left out of
TUR-W0731 on purpose, because a lambda handed to a spawn is freed by the
spawn and the pass cannot tell the two callees apart (plan, "Run 64").

The other 19 of the 29 leak with a warning (TUR-W0726 or TUR-W0727, three
with TUR-W0731 too): `closure-arg-captured-by-factory-result-freed`,
`closure-arg-owned-by-result-struct`, `closure-moved-and-called`,
`closure-moved-and-called-cps`, `closure-moved-past-pure-call-cps`,
`closure-moved-to-its-destination`, `closure-struct-partly-owned`,
`cps-fnfield-struct-handed-back-after-perform`,
`fn-param-boxed-into-local-holder-freed`, `fn-value-join-box-reclaimed`,
`fnfield-struct-binder-borrowed-closure`,
`fnfield-struct-captured-by-factory-result-freed`,
`fnfield-struct-lent-to-performing-reader-freed`,
`fnfield-struct-not-returned-by-generic-freed`,
`fnfield-struct-through-generic-identity-freed`,
`mut-cell-owned-by-its-one-lambda`,
`mut-cell-shared-by-struct-lambdas-cps`,
`struct-field-closure-sum-freed`,
`sum-closure-payload-fresh-call-dropped`. A leak with a warning is inside
the beta bar; each is still a program the flag makes leak.

## 2. A warning that says "so it leaks" on a program that does not: 17 fixtures

`async-shared-env-generic-capture`, `await-in-generic-capturing-lambda`,
`byvalue-recursive-fresh-scrutinee-dropped`, `closure-env-owns-capture`,
`closure-field-drop-glue-defdata`, `closure-in-escaping-struct-kept`,
`closure-sum-captured-by-returned-lambda-freed`,
`ctl-hoisted-sum-box-into-struct-field`,
`effect-ctor-operand-hoist-box-freed`,
`fnfield-struct-kept-by-performing-callee`,
`generic-affine-local-dropped`, `if-arm-grounded-by-later-arm`,
`numvec-class`, `struct-field-closure-sum-sibling-local-freed`,
`sum-closure-recursive-local-dropped`,
`sum-payload-captured-by-lambda-chain-freed`,
`unascribed-result-local-node-freed`.

Each builds with a TUR-W0731 and runs leak-free (the score's WARNCLEAN
line; 0 on the 333 owned programs). Three wordings:

- "the owned-sig pass has no free for a value of type tyvar" (or `Chain`,
  `(Result Handler B)`): the base compiler frees it;
- "a lambda that may outlive it captured it here, and a lambda does not
  free what it captured": the base compiler's closure env does;
- "it is stored or handed here where the owned-sig pass frees nothing":
  the base compiler frees it there.

The pass warns of what it does not free. It does not know what the base
compiler still frees.

## Fixed 2026-12-24: the base compiler's free mark taken off a value the pass does not free

`(ok? (ok 1))` leaked the `Result` box with the flag and not without (16
B a call; `result-typed-basic`, `erased-sum-box-scope-drop`,
`return-dispatched-sum-mint-constrained-instance`,
`sum-payload-drop-dictionary-dispatch`). The base compiler marks a fresh
sum box handed to a reader "free after the reader". The pass took that
mark off every tracked argument of a known callee, so that it and the
base compiler would not both free it, and then bound and freed the value
only when its type has a free the pass knows (`temp_binds`). An erased
`(Result int E)` with `E` not yet fixed has none. The mark now stays
unless the pass binds the value (`src/compiler/elab_ownsig.c`, the call
walk). 4 of the 14 silent leaks first measured.

## Fixed 2026-12-24 (second round): three causes among the 10 silent leaks

- **The library's http middleware (5 fixtures, clean now).** A `^fat`
  handle the function owns, read by one lambda: the lambda frees it, as
  with no flag (`fat_sole_reader`, `src/compiler/elab_ownsig.c`). Probe
  `n577`, fixture `owned-sig-fat-handle-owned-by-its-one-lambda`.
- **A sum local whose value is a `match` over a call (the direct half of
  `sum-local-match-init-over-call-freed`).** The emitter reads through
  the hidden local the pass carries the value in
  (`vsp_value_tails_fresh`, `src/compiler/emit_expr.c`). Probe `n579`,
  fixture `owned-sig-sum-local-match-init-box-freed`. The same local in a
  function that performs still leaks its box.
- **A plain function parameter the function owns, captured by a lambda
  (2 fixtures: `struct-closure-field-handed-out-freed`,
  `closure-combinator-env-released`): still a leak, warned now.** Probe
  `n578`. The same warning is wrong on 2 fixtures that do not leak (they
  joined defect 2).

## Fixed 2026-12-24 (third round): the last three leaks with nothing said

Each was the pass taking the base compiler's free away and not freeing.

- **`sum-local-match-init-over-call-freed`, the performing half.** The
  effect backend asked its question of the pass's hidden local, never of
  the `let` local (`src/passes/cps_ir.c`). Probe `n585`, fixture
  `owned-sig-sum-local-match-init-box-freed-cps`.
- **`closure-moved-into-result-struct-cps`.** A struct of lambdas bound
  to a `handle`'s value: the pass never frees it and no longer clears
  the base compiler's free of it (`bind_role`,
  `src/compiler/elab_ownsig.c`; for a `handle`, an `await` or a
  `perform` only: the same rule for any "view of nobody" freed one
  lambda twice, which the forced-on suite caught before a commit).
  Probes `n583`, `n587`, fixture
  `owned-sig-struct-of-lambdas-from-handle-freed`.
- **`async-fn-param-spawn-awaited`.** A `^fat` function parameter handed
  bare to `async` was read as consumed; it "may be kept", as a plain
  one is. Probe `n584`, fixture
  `owned-sig-fat-fn-param-spawned-freed-by-caller`.

## Fixed 2026-12-24 (fourth round): a struct of lambdas kept across a `perform`

In a program with a handler that resumes twice, the pass never frees a
local that is live across a `perform`; for a struct of lambdas it had
also cleared the base compiler's free, which runs once at the handler's
boundary. A local pinned that way, and for no other reason, keeps that
free now (`pin_live`, `elab_ownsig_finish`, `src/compiler/elab_ownsig.c`),
and TUR-W0727 is said for it only where the free does not stand. 8
fixtures are clean again: `closure-arg-owned-by-result-struct`,
`closure-moved-to-its-destination`,
`cps-fnfield-struct-handed-back-after-perform`,
`fnfield-struct-lent-to-performing-reader-freed`,
`fnfield-struct-not-returned-by-generic-freed`,
`fnfield-struct-through-generic-identity-freed`,
`mut-cell-owned-by-its-one-lambda`,
`mut-cell-shared-by-struct-lambdas-cps`. Probes `n588`, `n589`, fixture
`owned-sig-struct-of-lambdas-across-multishot-perform-freed`.

## Fixed 2026-12-25 (fifth round): a lambda called by name while its struct holds it

`(let [cap (fn ..) h (Holder cap 1)] (cap 2) .. h)` was read as two
holders of `cap` and marked never-freed (TUR-W0726). The call is a
borrow of `h`'s field while `h` is still owned whole, unmoved and in
scope (`held_live`, `src/compiler/elab_ownsig.c`). 4 fixtures are clean
again: `closure-moved-and-called`, `closure-moved-and-called-cps`,
`closure-moved-past-pure-call-cps`,
`sum-closure-payload-fresh-call-dropped`. Probes `n590`, `n591`, fixture
`owned-sig-lambda-called-by-name-while-its-struct-holds-it`.

## Fixed 2026-12-25 (sixth round): the holders of a lambda that has more than one are counted

A lambda with two holders at once (a struct a callee returned and the
caller's own name; a global and a struct) was marked never-freed
(TUR-W0726). Each store by the name now takes one more hold, the name
keeps its own to the end of its scope, and the last holder to let go
frees the lambda (`osig_counted`, `tur_osig_closure_retain`; plan,
"Step 8, eighth part"). 3 fixtures that leaked with the flag only are
clean: `closure-struct-partly-owned`, `fn-value-join-box-reclaimed`,
`fnfield-struct-binder-borrowed-closure`. So are 2 that leak with no
flag: `closure-move-refused`, `closure-moved-to-its-destination-kept`.
3 fixtures lost a wrong warning. The shapes that cannot be counted keep
the mark and the warning (probe `n593`). Probes `n592`, `n593`, fixture
`owned-sig-lambda-holders-counted`.

The count as first built had a use-after-free that no fixture of the
leak gate showed: a counted `^fat` parameter that also left as the value
of a function of type `ptr<void>` was freed under its reader. The
forced-on suite found it (`vec-captureless-fat-closure-readback`,
`vec-typed-fat-closure-readback`); such a name keeps the mark now
(probe `n594`).

## Fixed 2026-12-25 (seventh round): the lambda that leaves owns the function parameter it captured

`(defn mk [f : (fn [int] int)] : (fn [int] int) (fn [x : int] : int (f x)))`:
the factory took `f` over and nothing freed it (TUR-W0731). Where the
lambda that leaves is the one thing that can still reach `f`, it owns
`f` and frees it when it is freed; a path of the factory that makes no
lambda frees `f` itself (plan, "Step 8, ninth part"). 3 fixtures that
leaked with the flag only are clean, with no warning:
`closure-arg-captured-by-factory-result-freed`,
`closure-combinator-env-released`,
`struct-closure-field-handed-out-freed`. 1 lost a wrong warning
(`fresh-closure-nonscalar-captures`). Probes `n595` to `n604`, fixture
`owned-sig-fn-param-taken-by-returned-lambda`.

Two faults on the way, both closed before this was committed as done: a
double free where the caller is emitted in continuation style (no probe
had it), and, from the first fix for that, two fixtures of this gate
that leaked 24 B each (`closure-handed-back-by-generic-call`,
`closure-in-confined-struct-multishot`). This score found the second;
nothing else did.

**Found beside it, not from this round:** a `^mut` local that holds a
lambda and is given another leaked with the flag (24 B a turn; 48 B
without it) and nothing said so (probe `n605`).

## Fixed 2026-12-25 (eighth round): a `^mut` local that holds a lambda

Step 8's tenth part of the plan. The pass frees the lambda such a local
held when the local is assigned, and writes its scope-end free itself.
`n605` is clean. The gate's numbers do not move (none of its fixtures
has the shape): 496 clean, 16 leak, 11 of them with no warning, 35
refused, 31 warned though clean; the 3 that leak with the flag only are
the same three. Two fixtures outside the gate that leaked with the flag
are clean with it (`mut-closure-local-reassigned`,
`fn-cell-capturing-closure`).

**Still open from that shape:** the same local in a handler clause's
body leaks with nothing said (probe `n617`; the same with no flag). In a
function that performs it leaks and TUR-W0731 says so.

## Fixed 2026-12-25 (ninth round): an unnamed-field constructor, and a struct of lambdas a factory's lambda captured

Step 8's eleventh part of the plan. Two of the three fixtures that
leaked with the flag only are clean:

- `fn-param-boxed-into-local-holder-freed` (1,696 B before): a
  one-constructor `defdata` with unnamed fields had no free
  (`(let [p (Hd 3 f)] ..)`); it has one now, a `match` that binds each
  owning field and frees it.
- `fnfield-struct-captured-by-factory-result-freed` (144 B before): the
  lambda a factory returns now owns the struct parameter it captured,
  when everything the struct owns is a function field. **It keeps two
  TUR-W0727 warnings, which are wrong now**: it is one more in defect 2
  (32).

The gate: 498 clean, 14 leak, 11 of them with no warning, 35 refused,
32 warned though clean. One fixture outside the gate that leaked with
the flag is clean with it
(`fnfield-struct-captured-by-factory-result-kept`). Two more are
freed since 2026-12-27: `n623` and `n652`, a `^mut` local whose value
holds a lambda (the plan's "Step 8, twenty-third part").

**Still open, found in that work, each leaking with nothing said and
each the same or worse with no flag** (the probes pin them; none is one
of the gate's fixtures): a `^mut` local of such a `defdata` (`n623`;
freed since 2026-12-27, unless a lambda captured the local, `n718`,
or the function performs, `n719`);
such a value inside another (`n624`); the 16-byte box of an `Option` of
a struct that holds a lambda, in a program that has an effect handler
(`n634`; fixed in the base compiler 2026-12-25, see defect 1 above).
And one more wrong warning: a factory's result live across a
`perform` that a handler resumes twice got TUR-W0727 and is freed
(`n632`; not said since 2026-12-30).

## Fixed 2026-12-25 (tenth round): a struct's boxed sum of lambdas, which the pass had stopped the base compiler freeing

Step 8's twelfth part of the plan. `struct-field-closure-sum-freed` is
clean. **This report described it wrongly**: not "a struct live across a
`perform`, with TUR-W0727" but three functions with no effect and no
warning, `(let [w (M (fn ..) (B (fn ..)) 3)] ..)` over `(defstruct M [f
: (fn [int] int) b : Box n : int])`. The warning was for another
function of the file. The pass freed `f`, built no free for the boxed
sum `b`, and marked the local in a way that switched off the base
compiler's free of `b`. The mark is not set for such a struct now.

The gate: 499 clean, 13 leak (all 13 with no flag too), 35 refused, 33
warned though clean (this fixture is one more: its TUR-W0727 is wrong).

**Still open from that shape** (probe `n637`): where the base compiler
frees nothing of such a struct, the boxed sum leaks with the flag as
with none, and nothing says so.

## Fix directions

- For defect 1: frees the pass does not have, for the shapes the probes
  pin. The check that ties a warning to the function the leak came
  through exists since 2026-12-25 (`tools/spike/owned-leak-sites.py`,
  on a `SCORE_STACKS=1` run): of the gate's 13 leaking fixtures it names
  one, `async-captured-spawn-box-kept`, which leaks with no flag too. It
  is not in the standing checks yet.
- For defect 2: ask the base compiler's own "does this local get a free"
  (the marks it sets on the binding and its init) before saying "so it
  leaks", or drop "so it leaks" from the three wordings where the pass
  only knows that it frees nothing itself.
- Keep `SCORE_SET=leak-check` in the standing checks: both defects were
  invisible to the suite, the score, the probes and the generator.


## Fixed 2026-12-30 (eleventh round): TUR-W0727 on a lambda the base compiler frees, 10 fixtures

Step 8's twenty-ninth part of the plan. TUR-W0727 ("is never freed: it
is live across this `perform`, and a handler in this program may resume
a continuation twice") was said of every lambda local held across a
`perform`, and of every struct or sum that holds one. The pass frees
none of them, so whether one leaks is whether the base compiler frees
it, and that is decided where the function is lowered. The warning now
waits until the program is emitted: the emitter names each local it
registers a free for, and the warning is said for the rest.

`closure-arg-to-self-handling-callee-freed`,
`closure-in-confined-struct-multishot`, `cps-byvalue-sum-of-closures`,
`cps-mut-cell-freed`, `cps-pure-lambda-called-from-closure`,
`cps-rc-param-lent-across-perform`,
`fnfield-struct-captured-by-factory-result-freed`,
`struct-closure-sum-lent-to-reader-freed`,
`struct-field-closure-sum-freed` and
`sum-payload-captured-by-local-lambda-freed` build with no ownership
warning now. Probes `n765` and `n768` (clean, no warning), `n769` (a
sum inside a sum: leaks, still warned), `n632`.

The gate: 504 run leak-free, of which 23 are warned (33 before); 13
leak, 11 of them with no warning; 35 refused. No verdict moved but
those ten.

**The wrong warning had been hiding two leaks.** On three fixtures
outside the gate the warning had looked right, because they leak; it
named a lambda that is freed. What leaks there is in a `^mut` local a
lambda captures, and nothing was said of it:

- a vector in such a local, in a program where a handler resumes twice
  (`mut-aggregate-captured-by-lambda-effects`, 112 B with the flag or
  without). The pass called the cell the vector's owner; the emitter
  writes no drop for an owning cell where a continuation may run twice.
  The cell is no owner there now and TUR-W0731 names the vector. Probe
  `n766`.
- a lambda assigned to such a local (`mut-closure-captured-by-lambda-effects`,
  72 B with the flag or without; the base compiler frees nothing a
  captured cell is assigned, with or without an effect). The cell was
  pinned across the `perform`, which hid the one warning it gets. It is
  not pinned now and TUR-W0731 names the `^mut` local. Probe `n767`.

Both still leak, as much as with no flag; both are warned.
`effect-multishot-capturing-lambda` keeps its TUR-W0727 on the sum that
leaks and loses the two on locals that are freed.
