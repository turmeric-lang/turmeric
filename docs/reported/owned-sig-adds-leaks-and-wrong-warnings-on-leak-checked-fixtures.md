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

**Still open, defect 2: 4 fixtures run leak-free and are warned that
they leak** (33 until 2026-12-30, 23 after the eleventh round, 10 after
the twelfth, 8 after the thirteenth, 4 after the fourteenth; all at the
end). The count was 19 while the score counted TUR-W0731 only;
TUR-W0726 and TUR-W0727 say "is never freed" too. **All 4 are warned of
a value a global holds to the end of the program, which is true of the
value**: it is never freed, and LeakSanitizer does not count what a
global still reaches at exit. 3 carry TUR-W0731 and 1 carries
TUR-W0726; the fourteenth round's section names each. No fixture of
the gate is left with a warning about a value that is freed.
`grep '^WARNCLEAN'` in the score's `results` file lists them. Two more
carry a TUR-W0725 ("not freed when it is reassigned"), which the score
does not count: `sum-local-built-by-if-freed` (`keptp`) and
`sum-payload-captured-by-lambda-chain-freed` (`kept`). They were listed
here as wrong. They are not: the warning is about the assignment, and
each fixture runs its assignment once. Run three times, the same
assignment leaks 32 B, with the flag or without (probe `n792`).

**No shape is known to leak more with the flag than with none and be
warned, since 2026-12-31.** Two were
found 2026-12-30 writing the twelfth round's probes, `n773` (112 B
against 56 B) and `n778` (72 B against 56 B); both are fixed (below,
fifteenth round) and leak 56 B either way. The fixture that still leaks
more is in the list above (`mut-container-sum-captured-by-lambda`).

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

Wrong warnings outside the gate: **9 are open**, found by reading the
33 of 6,000 generated programs (seeds 246 to 265) that run leak-free and
are warned (the plan's "Step 8, thirty-fifth part", 2027-01-01). Of
their 63 warnings 8 are on a `match` arm that can never run and name
its binder or a local bound to `None` (`n830`, `n831`), and 1 says a
global leaks if a continuation is not resumed, where the global keeps
its value and nothing leaks (`n829`). `n832`, found on the way, is a
leak (56 B, 112 B with no flag) whose only warning names a binder that
never exists. None is fixed. The others: 7 are true and their line ran,
41 are in helpers the run never calls and the program leaks once the
helper is called, and 6 are undecided, conditional, or true of code that cannot run.
The last one found before these,
`n819` (a sum of a lambda named as a constructor argument of the next
local, a struct, which the function hands back: 0 B with the flag and
with none, and warned that it "leaks unless the code it went to frees
it"), is fixed; see the last section.

Three were listed here from the twelfth round. An unascribed `(Ok h)`
whose lambda is handed out is fixed in the fifteenth (`n811`, below).
The other two were measured again on 2026-12-31 and leak, as much with
the flag as with none, so their warnings are true: a sum parameter
matched for one field and handed on (`n817`, 24 B) and a lambda local
called once and then captured by a lambda that leaves (`n818`, 48 B).
A fourth, which the fifteenth round's second fix made, is fixed in the
same round (`n797`).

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

## Fixed 2026-12-31 (fourteenth round): the last wrong TUR-W0731 on the gate, and one that was not wrong

Four fixtures left the list; one more turned out to be warned of
something true. `SCORE_SET=leak-check bash tools/spike/owned-score.sh
--enable=owned-sig`: 505 run leak-free (504), 4 of them warned (8), 13
leak, 11 of them with no warning, 34 refused (35).

- **A value stored into a struct field, which the struct's own drop
  frees** (three fixtures; "stored or handed here where the owned-sig
  pass frees nothing"). The pass does not follow a value through a
  constructor, so it said the value had no owner. The warning waits for
  the emitter now, which says where it writes the free:
  - a sum of lambdas named as a constructor argument of the next local,
    `(let [o (B (fn ..)) w (V o 3)] ..)`: the drop of `w` walks its
    sum-of-lambdas fields, or hands one out as the `let`'s value and
    drops the rest (`struct-field-closure-sum-sibling-local-freed`);
  - the box of a constructor's operand that a unit with a `defeffect`
    binds out ahead of it, `(G (ok k) 7)`: freed where the constructor
    copies it out (`ctl-hoisted-sum-box-into-struct-field`,
    `effect-ctor-operand-hoist-box-freed`). The same program with no
    `defeffect` was never warned.

  Probes `n783` (clean, no warning) and `n784` (the struct is put in a
  global; a struct of a lambda, not a sum, goes into the struct: 96 B
  with the flag or without, TUR-W0731 stands).
- **`fn-value-join-in-effectful-fn` was not a wrong warning.** Its
  function binds a local to one of two function parameters, `(let [h
  (if c f g)] (h 10))`. The pass joined the two as "one of two", gave
  both up, and so took both over from the caller and freed neither.
  The fixture passes named functions, so nothing leaked; with a caller
  that passes a lambda it leaked 48 B a call that the build with no
  flag does not leak. Fixed, not quietened: a local that is only ever
  called owns the box around either parameter (and in a generic
  function, where there is no box, gives neither parameter up). Probes
  `n786` and `n789` (clean, no warning, 0 B both ways); `n787`, `n788`
  and `n791` (the local handed back, captured, stored, or with a branch
  that is a local assigned before the call: warned or refused as
  before, never more bytes than with no flag). `n418`, the recorded
  refusal of a parameter joined with a lambda, builds and is clean, and
  so is the fixture `fn-value-join-in-effectful-fn-fat`.

**The 4 left, all true of the value:**

| Fixture | Warning | The value | What keeps it |
| --- | --- | --- | --- |
| `closure-handed-back-by-generic-call` | TUR-W0726 | `f` in `stores` | `(stash f)` puts it in a global |
| `fnfield-struct-kept-by-performing-callee` | TUR-W0731 | `o`, a struct of a lambda | a lambda that captured it is kept; the fixture's header says nothing frees it |
| `fnfield-struct-through-generic-identity-freed` | TUR-W0731 | `o` in `kept` | `keep-id` pushes it into a global vector (listed as wrong until this round; it is not) |
| `sum-payload-captured-by-lambda-chain-freed` | TUR-W0731 | `f` in `c-kept` | a lambda that captured it is stored in a global |

Whether a warning should be said of a value a global holds to the end
is a question about the wording and about the score's measure, not
about a free. Not decided.

The two TUR-W0725 the score does not count
(`sum-local-built-by-if-freed` `keptp`,
`sum-payload-captured-by-lambda-chain-freed` `kept`) are not wrong
either: each is about an assignment the fixture runs once, and the old
value does leak when it runs again (probe `n792`: three times, 32 B
with the flag or without).

Still wrong and open: the shapes outside the gate listed under the
twelfth round.

Found on the way, both the base compiler's and both in
[owned-sig-silent-leaks](owned-sig-silent-leaks.md): `n785`, a struct
field that is a sum whose payload is a struct of a lambda (56 B with
the flag or without; also in
[sum-local-of-closure-struct-leaks](sum-local-of-closure-struct-leaks.md)),
and `n790`, the box around a parameter on one path of a called-only
local (32 B, against 56 B with no flag).

## Fixed 2026-12-31 (fifteenth round): the node of an unascribed `(Ok v)` of a vector

One of the two shapes that leaked more with the flag than with none
(`n778`: 72 B against 56 B). Measured on `479d5b00`: every suite number
is as on the build before (leak gate 505 leak-free, 4 warned, 13 leak,
11 silent, 34 refused; forced-on suite 4,745 pass, 97 refused, 6 wrong;
`tests/run.sh` 5,339 passed), and the probes below are what moved.

```turmeric
(defn u-vec [k : int] : int
  (let [r (Ok (vec-of k 2 3))]
    (match r (Ok v) (vec-len v) (Err e) 0)))
```

With no flag the base compiler frees `r`'s node where its scope ends
and leaves the vector. With the flag the emitter runs with the old
`owned-containers` setting on, under which a sum that holds a container
is "a node the owned analysis frees itself", so it asked its stricter
question of `r`, answered that `r` escapes, and wrote no free; the
function also became a tail call of `vec-len`, with nothing after it.
The pass, for its part, has no free for `r`: its type, `(Result (Vec
int) B)`, has an unfixed type variable. So nobody freed the node.

The pass now records each local it has no free for
(`osig_local_has_no_free`), and for those the emitter asks the question
it asks with no flag (`let_binding_sum_box_freeable`,
`src/compiler/emit_expr.c`). `TUR_OSIG_NO_NOGLUE_BASE_FREE=1` turns it
off. That is sound because the pass takes no part out of such a local:
an arm that hands the vector to something that keeps it is refused, as
it was (`n796`).

| Probe | Shape | No flag | Flag | Flag, fix off |
| --- | --- | --- | --- | --- |
| `n778` | the shape above | 56 B | 56 B | 72 B |
| `n793` | the Err side, three times | 168 B | 168 B | 216 B |
| `n794` | a struct that holds a vector, in an unascribed `(Ok h)`, twice | 112 B | 112 B | 176 B |
| `n795` | the arm lends the vector to a function, twice | 112 B | 112 B | 144 B |
| `n796` | the arm hands the vector to a function that keeps it | 0 B | refused | refused |

All four that build are still warned (TUR-W0731, "no free for a value
of type ..."), which is true: the vector leaks, with the flag or
without.

`n773` is not the same defect: its nodes are heap nodes only with the
flag, so there is no base free to keep. It is fixed by the next item.

### The other shape: a self-holding sum with a lambda and a container (`n773`)

Measured on `bab7cd92`: every suite number is as on the build before,
837 probes as expected.

```turmeric
(defdata Ch (Link (fn [int] int) (Vec int) Ch) (End))
```

With no flag `Ch` is stored by value, and the base compiler's spine
drop frees its tail boxes and its lambdas; nothing owns the vector.
With the flag a sum that holds a container was kept as a heap node
(`adt_sr1_sum_candidate`, `src/compiler/types.c`), because the pass
frees such nodes. It has no free for this one: its structural free
stops at a type that holds itself, and its walk of a sum's nodes frees
no lambda. So every node leaked, with the flag only.

Such a sum is left to the base compiler now
(`osig_sum_left_to_base`): stored by value, its spine freed as with no
flag, and a container a `match` takes out of it is no other name for
it (`box_uses_confined`, `src/compiler/emit_core.c`). Not when
`--enable=owned-containers` is on as well. `TUR_OSIG_NO_SUM_LEFT_TO_BASE=1`
turns it off.

| Probe | Shape | No flag | Flag | Flag, rule off | Said |
| --- | --- | --- | --- | --- | --- |
| `n773` | a chain of one link, lent | 56 B | 56 B | 112 B | TUR-W0731 |
| `n797` | an owned parameter matched, its vector handed to a keeper | 0 B | 0 B | 144 B | nothing (wrongly warned by this fix alone; see below) |
| `n798` | built by a recursive function, lent three times | 336 B | 336 B | 672 B | TUR-W0731 |
| `n799` | kept in a `^mut` global that grows | 0 B | 0 B | 0 B | nothing |
| `n800` | the vector taken out by a match and handed back | 160 B | 48 B | 112 B | TUR-W0731 |
| `n801` | a tree, its lambdas capturing a vector | 784 B | 392 B | 1,512 B | TUR-W0731 |
| `n802` | across a `perform` resumed twice | 56 B | 56 B | 144 B | TUR-W0727 |
| `n803` | the lambda taken out and called after the chain is gone | 160 B | 160 B | 224 B | TUR-W0731 |
| `n804` | the local is one of two chains | 168 B | 168 B | 400 B | TUR-W0731 |
| `n805` | captured by a lambda called twice, then handed to a taker | 224 B | 224 B | 512 B | TUR-W0731 |

Each prints the same with the flag and with none. Six of the ten
leaked more with the flag before the rule; none does now.

The warning is true of the others wherever bytes are left (the
vectors).

### The wrong warning that fix made (`n797`)

Measured on `9841acfe` with the next section's two rules: every suite
number is as on the build before but for timeouts on a slower machine
(the plan's "Step 8, thirty-fourth part" has the table and the
evidence), 848 probes as expected. With the sum stored by value, `n797`
leaks nothing, and the pass still said its parameter leaks. The
warning came from the `(End)` arm of a `match` that takes: the arm
that takes the link's parts spends the parameter, the `(End)` arm did
not, so a free was owed there and the pass has none. But an arm whose
constructor holds nothing leaves nothing of a by-value sum. Such an arm
spends the scrutinee now, at its end (`match_arms`,
`src/compiler/elab_ownsig.c`): its own constructor holds nothing, or it
is a wildcard and every constructor no unguarded arm before it names
holds nothing. `TUR_OSIG_NO_EMPTY_ARM_SPENT=1` turns it off.

| Probe | Shape | No flag | Flag | Said |
| --- | --- | --- | --- | --- |
| `n797` | the shape above | 0 B | 0 B | nothing |
| `n806` | the empty arm reads the scrutinee again | 0 B | 0 B | nothing |
| `n807` | a constructor that holds a number; a wildcard over constructors that hold nothing | 0 B | 0 B | nothing |
| `n808` | the wildcard covers a constructor that holds two vectors | 112 B | 112 B | TUR-W0731 |
| `n809` | the arm that takes is guarded, so the wildcard sees a link too | 56 B | 56 B | TUR-W0731 |
| `n810` | a local, matched where it was built, three times | 0 B | 0 B | nothing |

(Spending the scrutinee at the arm's start refused `n806`, "used after
it was moved"; hence the end.)

### An unascribed `(Ok h)` whose lambda leaves (`n811`, `n812`)

Measured on `9841acfe`, as above. One of the three wrong warnings outside
the gate left since the twelfth round.

```turmeric
(defn u-ret [k : int] : (fn [int] int)
  (let [r (Ok (Handler k (fn [x : int] : int (+ x k))))]
    (match r
      (Ok h)  (. h f)
      (Err e) (fn [x : int] : int x))))
```

0 B with the flag, and `r` was warned ("no free for a value of type
(Result Handler B)"). Two rules, one for each way the shape is written:

- **An arm for a constructor the local cannot be.** The warning came
  from the `(Err e)` arm: the `(Ok h)` arm takes the payload and frees
  the node, the other arm does not, so a free was owed there. But `r`
  is bound to `(Ok ..)` and never assigned, so that arm never runs. A
  `match` on a local that is not `^mut`, not a parameter, and bound to a
  constructor call treats the other constructors' arms as unreachable
  (`match_arms`, `src/compiler/elab_ownsig.c`).
  `TUR_OSIG_NO_KNOWN_CTOR=1` turns it off.
- **A sum whose lambdas a `match` took out.** Where the lambda is
  stored in a global instead (`n812`), the base compiler frees the node
  and the payload's box at the scope's end and reports that free as one
  that leaves the lambda, which did not count as a free of the whole.
  When every arm of a taking `match` either took the payload or binds
  nothing the pass tracks, the node and the box are all that is left,
  and that report counts (`lamtaken`). `TUR_OSIG_NO_LAM_TAKEN=1` turns
  it off.

| Probe | Shape | No flag | Flag | Said |
| --- | --- | --- | --- | --- |
| `n811` | the shape above | 24 B | 0 B | nothing |
| `n812` | the lambda is stored in a global | 24 B | 0 B | nothing |
| `n813` | the arm that cannot run hands a parameter to a keeper; in a twin it is the arm that runs | 56 B | 0 B | nothing |
| `n814` | an `Option` built `Some`, in a function called three times | 72 B | 0 B | nothing |
| `n815` | built `Err`; `Ok` is the arm that cannot run | 48 B | 0 B | nothing (warned with the rule off) |
| `n816` | a second local of the same name; a local that is one of two constructors | 144 B | 144 B | TUR-W0731, twice, both true |

### A struct of a sum of a lambda that a function hands back (`n819`)

Measured on `4d8a85fd`: every suite number and every per-fixture list
is as on `9841acfe`, 858 probes as expected.

```turmeric
(defn out [k : int] : V
  (let [o (B (fn [x : int] : int (* x k)))
        w (V o 3)]
    w))
```

`o` goes into the struct `w`, and `w` is the function's value. Where
the caller binds the call to a local, the base compiler's drop of that
local frees the lambda: 0 B. The pass said `o` "leaks unless the code
it went to frees it", which is all it could say of one function.

It now asks the whole program. The warning is dropped when all of
these hold (`hout_note`, `hout_resolve`, `src/compiler/elab_ownsig.c`):

- the `let` that binds the struct is the function's value, and the
  `let`'s own value is the struct's name;
- every use of the function anywhere in the program is a call bound by
  a `let` to a local that is never assigned (the function is never
  named as a value, and no call's value is thrown away, read through,
  stored or handed on);
- the emitter reports, for each of those locals, that it wrote the
  drop of its sum fields.

`TUR_OSIG_NO_HOLDER_OUT=1` turns it off. A first version asked only
the first of the three and dropped the warning on two programs that
leak (`n821`, `n822`); it was not pushed.

| Probe | Shape | No flag | Flag | Said |
| --- | --- | --- | --- | --- |
| `n819` | the shape above, one caller | 0 B | 0 B | nothing |
| `n820` | two callers that keep the struct in a local, one called three times | 0 B | 0 B | nothing |
| `n825` | a call inside a lambda that reads one number of the struct | 0 B | 0 B | nothing |
| `n821` | a caller throws the struct away; another reads a number through the call | 40 B | 40 B | TUR-W0731 |
| `n822` | the struct goes out through a second function; the last caller takes the lambda | 72 B | 72 B | TUR-W0731 |
| `n823` | the struct is the value on one path only; a holder that is not the value | 96 B | 96 B | TUR-W0731 |
| `n824` | the function is named as a value | 40 B | 40 B | TUR-W0731 |
| `n826` | the caller puts the struct in a global, three times | 96 B | 96 B | TUR-W0725 and TUR-W0731 |

Limit: a function that only code outside the program calls (a shared
library's export) has no call the pass sees, and keeps the warning.
