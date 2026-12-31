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

**Still open, defect 2: 8 fixtures run leak-free and are warned that
they leak** (33 until 2026-12-30, 23 after the eleventh round, 10 after
the twelfth, 8 after the thirteenth; all at the end). The count was 19
while the score counted TUR-W0731 only; TUR-W0726 and TUR-W0727 say "is
never freed" too. Of the 8, 7 carry TUR-W0731 and 1 carries TUR-W0726;
the thirteenth round's section names each. `grep '^WARNCLEAN'` in the
score's `results` file lists them. Two more carry a wrong TUR-W0725,
which the score does not count: `sum-local-built-by-if-freed` (`keptp`)
and `sum-payload-captured-by-lambda-chain-freed` (`kept`), a global
assigned once whose first value owns nothing.

**Still open: two shapes leak more with the flag than with none, both
warned, found 2026-12-30** writing the twelfth round's probes. Neither
is a fixture; both are the same on the build of 2026-12-27.

| Probe | Shape | No flag | Flag | Said |
| --- | --- | --- | --- | --- |
| `n773` | a vector in a node of a by-value sum that holds itself, `(defdata Ch (Link (fn [int] int) (Vec int) Ch) (End))` | 56 B | 112 B | TUR-W0731 |
| `n778` | a vector in an unascribed `(Ok v)`, a `(Result (Vec int) B)` local | 56 B | 72 B | TUR-W0731 |

(`bash tools/spike/owned-leak-table.sh tools/spike/probes/n773.tur
tools/spike/probes/n778.tur`. LeakSanitizer's default settings show the
flag-off build of `n773` clean; the table runs it with no roots on the
stack.) In both the pass has no free for the type and says so, and
what the flag adds is the part the base compiler frees with no flag.
Fix direction: the pass's own free for a sum it has none for today (a
by-value sum that holds itself; a sum whose type an unfixed type
variable is part of), or leaving the base compiler's mark on it.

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

## Fixed 2026-12-30 (twelfth round): TUR-W0731 on a value something else frees, 13 fixtures

Step 8's thirtieth part of the plan. TUR-W0731 is said of a local the
pass does not free. Whether that is a leak is whether something else
frees it, and four cases had an answer the pass did not ask for:

- **A value of a type variable**, in a generic function every call of
  which binds that variable to a type that owns nothing. Every call
  that names a generic function is read for what it binds each type
  variable to; the warning is dropped when a call was seen and none
  binds the variable to a type the pass tracks.
  `generic-affine-local-dropped`, `numvec-class`,
  `if-arm-grounded-by-later-arm`, `async-shared-env-generic-capture`,
  `await-in-generic-capturing-lambda`. Probes `n770`, `n779` (clean, no
  warning); `n771`, `n780` (one call binds a vector: leak, warned).
- **A by-value sum that holds itself and owns only lambdas.** The base
  compiler's spine drop frees it, and the emitter says where it writes
  one. `closure-field-drop-glue-defdata`,
  `sum-closure-recursive-local-dropped`,
  `byvalue-recursive-fresh-scrutinee-dropped`. Probes `n772` (clean, no
  warning), `n773` (a vector in each node: the table above).
- **A lambda, or a struct or sum of lambdas, captured by a lambda that
  leaves.** The base compiler makes that lambda's captured data the
  owner, after the pass has run; the warning waits for it.
  `closure-env-owns-capture`, `closure-in-escaping-struct-kept`,
  `closure-sum-captured-by-returned-lambda-freed`. Probes `n774`
  (clean, no warning), `n775`, `n776` (captured by two lambdas, by one
  of two: leak, warned).
- **A sum's payload box**, on a sum local pinned across a `perform`
  (TUR-W0727) and on a sum of a type nothing fixed all of.
  `sum-local-built-by-if-freed`, `unascribed-result-local-node-freed`.
  Probes `n777` (clean, no warning), `n778` (the table above).

The gate: 504 run leak-free, of which 10 are warned (23 before); 13
leak, 11 of them with no warning; 35 refused. No verdict moved but
those thirteen.

**The 10 left** (as of that round; the thirteenth round below settles
the three TUR-W0727), each freed by a route that does not report or warned
for a reason not looked at yet:

- TUR-W0727: a `^mut` sum local
  (`sum-closure-local-alias-capture-mut-freed`), a struct built from
  `(ident cap)` (`closure-handed-back-by-generic-call`), a sum handed
  back by a call and lent to another
  (`cps-closure-sum-across-signature-freed`).
- TUR-W0731, "a lambda that may outlive it captured it": a struct
  parameter (`fnfield-struct-kept-by-performing-callee`), and a lambda
  captured by a lambda that is stored in a global
  (`sum-payload-captured-by-lambda-chain-freed`, `c-kept`). The second
  is never freed and is reachable from the global when the program
  ends, which LeakSanitizer does not count: the warning is true of it,
  and "wrong" here only by the score's measure.
- TUR-W0731, "stored or handed here where the pass frees nothing": an
  unnamed value built into a struct field or an effect operation's
  argument (`ctl-hoisted-sum-box-into-struct-field`,
  `effect-ctor-operand-hoist-box-freed`,
  `struct-field-closure-sum-sibling-local-freed`), a struct through a
  generic function the pass does not check
  (`fnfield-struct-through-generic-identity-freed`).
- TUR-W0731, "may be it or another value": `fn-value-join-in-effectful-fn`.

Wrong warnings seen outside the gate and left: a sum parameter matched
for one field and handed on; a lambda local called once and then
captured by a lambda that leaves; an unascribed `(Ok h)` whose lambda
is handed out (it is freed, and warned).

## Fixed 2026-12-31 (thirteenth round): the last three wrong TUR-W0727

Step 8's thirty-first part of the plan. Three fixtures kept a TUR-W0727
on a sum or struct of lambdas that is held across a `perform` and
freed by the base compiler, by a route that did not report:

- `cps-closure-sum-across-signature-freed`: a sum a performing callee
  hands back, `(let [o (mkp k)] (use o))`. Its lambda is reaped in the
  join the result is delivered to; the emitter says so now.
- `closure-handed-back-by-generic-call`: `(Holder (ident cap) 0)`. A
  call that only hands its argument back leaves the lambda its local's,
  and the rule for `(Holder cap 0)` (every lambda in the struct is a
  lambda local the emitter frees) now looks through such a call.
- `sum-closure-local-alias-capture-mut-freed`: a `^mut` sum of lambdas.
  The emitter registers a reap of the first value only where every
  `set!` stores a new one, whose reap that store registers; the warning
  waits for that. Not a `^mut` struct: nothing reaps what a `set!` of
  one stores, and it stays warned.

Probes `n781` (clean, no warning) and `n782` (a `^mut` struct assigned
after the `perform`, and a hand-back call with two lambdas: 112 B with
the flag or without, warned).

The gate: 504 run leak-free, of which 8 are warned (10 before); 13
leak, 11 of them with no warning; 35 refused. No verdict moved but
`cps-closure-sum-across-signature-freed` and
`sum-closure-local-alias-capture-mut-freed`.
`closure-handed-back-by-generic-call` lost its TUR-W0727 and stays on
the list for a TUR-W0726 that is true of what it names: `f` in
`stores` is put in a global by `(stash f)` and is never freed; it is
reachable from that global when the program ends, which LeakSanitizer
does not count.

**The 8 left.** Three are warned of a value a global holds to the
end, true of the value and "wrong" only by the score's measure (it is
never freed, and reachable from the global when the program ends,
which LeakSanitizer does not count):
`closure-handed-back-by-generic-call` (TUR-W0726, above),
`sum-payload-captured-by-lambda-chain-freed` (TUR-W0731, `c-kept`) and
`fnfield-struct-kept-by-performing-callee` (TUR-W0731: `cap-perf`
stores a lambda that captured its struct parameter in a global; the
fixture's own header says nothing frees it). Five are wrong, all
TUR-W0731:

- "stored or handed here where the pass frees nothing": an unnamed
  value built into a struct field or an effect operation's argument
  (`ctl-hoisted-sum-box-into-struct-field`,
  `effect-ctor-operand-hoist-box-freed`), a sum of lambdas stored into
  a struct field beside another local
  (`struct-field-closure-sum-sibling-local-freed`), a struct through a
  generic function the pass does not check
  (`fnfield-struct-through-generic-identity-freed`).
- "may be it or another value": two lambda parameters joined by an
  `if` (`fn-value-join-in-effectful-fn`).
