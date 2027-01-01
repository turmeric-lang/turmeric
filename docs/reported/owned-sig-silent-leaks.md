# owned-sig: the leaks it leaves without a warning

**Summary:** with `--enable=owned-sig`, 48 probe programs leak memory and the
build says nothing about the leak: 47 print none of the "this is kept, not
freed" warnings, and 1 prints one that is about another function. None of
them leaks more than the same program built with no flag.
**Severity:** low each (a leak, never a memory error). None blocks R1 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md).

> Status: OPEN. This is the tracking list. Decided by the project owner on
> 2026-12-27: a leak with nothing said that is no larger than the flag-off
> build's does not block R1 (the opt-in beta), and every such leak is listed
> here. A row leaves this list when its probe is clean or its build warns.
>
> **2026-12-27, later the same day:** four rows left, because their builds
> now warn. A function the pass cannot read says so (`TUR-W0733`, new), and
> each of `n122`, `n142`, `n390` and `n661` leaks from one the warning
> names. `n140` gets the warning too, but for a helper that has nothing to
> do with its leak, so it stays (last table). `n661`
> was the one row that leaked more with the flag than without, so the
> "blocks R1" table below is empty. Its leak is still there (2,880 B against
> 1,440 B) and is tracked in
> [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md).
>
> **2026-12-27, twenty-sixth part:** one row added, `n746`. The generator
> found a lambda that a `match` yields, handed straight to a call, freed by
> nobody: 24 B with the flag and none without in one shape (seed 121 program
> 170), so it would have gone in the "blocks R1" table. The pass now binds
> that `match` to a hidden local and frees it (probes `n743` to `n745`,
> clean). What is left is the `match` with a lambda written in place as an
> arm, which leaks the same 24 B with no flag.
>
> **2026-12-27, the same part, after 20 more seeds:** two rows added, `n751`
> and `n752`, cut down from the two programs of 6,000 the generator failed
> (seed 138 program 211, seed 137 program 175). It failed them because it
> could not compare: each leaks 24 B with the flag, nothing said, and the
> flag-off build of the same program stops on a use of freed memory, which
> is the base compiler's and is elsewhere in the program
> ([fat-handle-captured-through-alias-freed-under-other-readers](fat-handle-captured-through-alias-freed-under-other-readers.md),
> shapes 4 and 5). Cut down to the leak alone, one leaks the same 24 B with
> no flag and the other 48 B.
>
> **2026-12-31, thirty-fourth part, after 20 more seeds (246 to 265):** two
> rows added, `n827` and `n828`, cut down from the two programs of 6,000
> the generator failed (seed 247 program 179, seed 252 program 186). As on
> 2026-12-27 it failed them because it could not compare: each leaks 24 B
> with the flag, nothing said, and the flag-off build of the same program
> stops on a use of freed memory elsewhere in it (the same base-compiler
> report: the thunk `fatrun` makes drops a handle that is already freed).
> Cut down to the leak alone, one leaks 48 B with no flag and the other
> 136 B. Neither is a new shape: `n827` is `n746` in a function that
> performs, and `n828` is the fourth form of `n655` alone.
>
> **2026-12-28, twenty-seventh part:** six rows left, because their probes
> are clean: `n687`, `n732`, `n736`, `n738`, `n739` and `n751`. All six were
> a lambda in a function that performs an effect (or that the base compiler
> compiles in continuation-passing form for another reason). The pass now
> vouches for such a lambda's free where no continuation of the program can
> run a scope's end twice, that is, where no handler in the program is
> `^multishot`. Two rows added. `n753` is `n751`'s shape in a program that
> has such a handler, which leaks as before. `n754` is a lambda made by a
> call of a function with a typeclass constraint, which the pass does not
> bind in a function that performs because the base compiler cannot build
> the `let`.

> **2026-12-31, thirty-second part:** one row added, `n785`. Found
> attacking the rule that lets a value stored into a struct field wait for
> the struct's drop: a struct field that is a sum whose payload is a struct
> of a lambda leaks the sum's box and the lambda, 56 B with the flag or
> without. It is the base compiler's, and the pass says nothing of it with
> the new rule switched off too.
>
> **The same part, later:** one row added, `n790`. A local that is only
> ever called and is one of two function parameters is no longer a reason
> to give both parameters up (probes `n786`, `n789`). Where one arm is a
> lambda taken out of an `Option` parameter and the other a plain
> parameter, that stops the caller's lambda leaking (24 B) and the warning
> that was about it, and leaves the base compiler's own leak with nothing
> said: the 32 B box it makes around the parameter on that path, which
> leaks with no flag too.

## How to re-run

```sh
bash tools/spike/owned-leak-table.sh           # every leaking probe, both builds
bash tools/spike/owned-leak-table.sh --check   # every silent-leak probe has a row here
```

The first prints, for each of the 177 probes that start `;; expect: leak`,
the bytes leaked with the flag, the bytes leaked with no flag, and the
warnings the flag-on build printed. Measured on `main` after PR #1552
(2026-12-27): 126 warned and 50 did not; with `TUR-W0733`, 133 warn and 45
do not (`n741` and `n742`, new, are two of the 133, and so is `n140`, whose
warning is not about its leak); with `n746`, 133 and 46; with `n751` and
`n752`, 133 and 48; after the twenty-seventh part, 133 and 44; after the twenty-eighth, which frees `n733`, 43 do not; after the thirty-second (2026-12-31), which adds `n785` and `n790`, 45 do not; after the thirty-sixth (2027-01-01) `n206` is off the list, because its generic function is no longer checked and TUR-W0733 says so (the leak is the same), and `n848` is added. The second is run by the `probes` step of
`tools/spike/owned-chain.sh`; it also fails on a leaking probe with no
`;; warns:` line, so a new leak is either warned or listed. A probe whose
only warning is about something else says so on a
`;; warning-not-about-the-leak:` line, and the check holds it to this list
as well.

A program counts as warned when its build prints any of the warnings. A
warned program can still hold a second leak that nothing names; this list
does not see those.

## More with the flag than without (blocks R1)

None since 2026-12-27. The row that was here (`n661`: a `^fat` parameter
given a second name, captured, and handed back typed as a bare pointer;
2,880 B against 1,440 B) is warned now. The 1,440 B more are
handles the flag-off build frees too early: called twice, that build reads
freed memory (probe `n741`).

## The same with the flag as without

The pass frees nothing here that the base compiler did not, and says nothing.

| Probe | With the flag (B) | With no flag (B) | What leaks | Also in |
| --- | ---: | ---: | --- | --- |
| `n45` | 1,120,000 | 1,120,000 | an element a shared global container discards, in a program that can start a thread (kept on purpose: another thread may be reading it) | here |
| `n95` | 224 | 224 | a container local of a generator's body (the pass does not rewrite a generator) | here |
| `n98` | 152 | 152 | a fresh struct that holds a lambda, when only a part of it is read | here |
| `n105` | 144 | 144 | nodes of a `^copy` recursive type shared through a list (the type has no drop code; the guide's answer is a region) | here |
| `n111` | 56 | 56 | a lambda the library's `comp` hands back, whose free would release the caller's own lambdas | here |
| `n392` | 43 | 43 | 43 B of the String runtime's own, for an opaque handle the program frees itself | here |
| `n400` | 152 | 152 | a lambda an instance method hands to a function that stores it | here |
| `n570` | 56 | 56 | what a function still held when a caught panic left it | here |
| `n617` | 1,440 | 1,440 | a `^mut` local lambda in a handler clause, when it is assigned | [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n624` | 1,200 | 1,200 | a sum that holds a lambda, inside another such sum | [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n644` | 2,400 | 2,400 | an `Option`'s box that is handed back, captured, nested in another `Some`, or held in a struct's field | [sum-payload-box-leaks-when-captured-nested-or-held](sum-payload-box-leaks-when-captured-nested-or-held.md), [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n651` | 1,440 | 1,440 | a lambda handed back by a function that performs, under a handler that resumes twice | [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n657` | 3,600 | 3,600 | a lambda handed to a library function whose own lambda captures the `^fat` parameter; one handed back through a generator | [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n659` | 48 | 48 | a lambda whose `^fat` parameter is handed back as an erased pointer | [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n688` | 720 | 720 | a dropped partial application | [owned-sig-gives-up-what-is-handed-back-untyped](owned-sig-gives-up-what-is-handed-back-untyped.md) |
| `n689` | 720 | 720 | a dropped block whose value is a local function value | [owned-sig-gives-up-what-is-handed-back-untyped](owned-sig-gives-up-what-is-handed-back-untyped.md) |
| `n719` | 1,440 | 1,440 | a `^mut` local that holds a sum of a lambda, in a function that performs | [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n720` | 720 | 720 | an `Option` of an `Option` of a lambda | [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n730` | 1,440 | 1,440 | a lambda picked by a call and captured by a lambda that is returned | [owned-sig-gives-up-what-is-handed-back-untyped](owned-sig-gives-up-what-is-handed-back-untyped.md) |
| `n731` | 1,440 | 1,440 | a lambda picked by a call and handed back through a local | [owned-sig-gives-up-what-is-handed-back-untyped](owned-sig-gives-up-what-is-handed-back-untyped.md) |
| `n735` | 2,880 | 2,880 | a lambda picked by a call and bound to a `^mut` local that is assigned another | [owned-sig-gives-up-what-is-handed-back-untyped](owned-sig-gives-up-what-is-handed-back-untyped.md) |
| `n737` | 720 | 720 | a lambda in a field of a fresh struct, read as an argument | here |
| `n746` | 24 | 24 | a lambda a `match` takes out of a fresh `Option`, handed to a call, where another arm is a lambda written in place | here |
| `n753` | 48 | 48 | a lambda a `match` takes out of a `^mut` `Option` local into a `let`, made after a `perform` under a handler that resumes twice | here |
| `n785` | 56 | 56 | a struct field that is a sum whose payload is a struct of a lambda (the base compiler's: the same sum as a `let` local alone is freed) | [sum-local-of-closure-struct-leaks](sum-local-of-closure-struct-leaks.md) |
| `n754` | 56 | 56 | a lambda made by a call of a function with a typeclass constraint (two instances), handed to a call, in a function that performs | [cps-let-of-constrained-generic-call-in-performing-fn-refused](cps-let-of-constrained-generic-call-in-performing-fn-refused.md) |

## Less with the flag than without

The pass frees part of what the flag-off build leaks, and is silent about the
rest.

| Probe | With the flag (B) | With no flag (B) | What leaks | Also in |
| --- | ---: | ---: | --- | --- |
| `n73` | 32 | 112 | the box of a boxed sum that `match` takes apart out of a reassigned local | here |
| `n74` | 32 | 704 | the box of a local's sum when an early `return` comes before the local's first `set!` (its containers are freed) | here |
| `n226` | 6 | 118 | run-time strings in vectors that a captured `^mut` cell owns (a vector owns no `cstr`) | here |
| `n240` | 16 | 88 | a counted `^mut` cell captured by a lambda that builds lambdas, returned from a `let` in tail position | [captured-mut-cell-uncounted-shapes-leak](captured-mut-cell-uncounted-shapes-leak.md) |
| `n242` | 16 | 40 | a counted `^mut` cell when an early `return` leaves the `let`'s body | here |
| `n243` | 16 | 192 | strings held in `^mut` cells (the cells themselves are freed) | here |
| `n382` | 240 | 520 | `cata` over a container carrier: the lambda each call makes, and the recursive tree built as an argument | here |
| `n412` | 56 | 80 | a lambda that keeps an argument of its host's type variable | here |
| `n529` | 56 | 112 | a field handed over while a later argument of the same call assigns that field | [field-argument-read-after-later-argument-assigns-it](field-argument-read-after-later-argument-assigns-it.md) |
| `n637` | 10,656 | 12,096 | a struct holding a boxed sum that nothing frees (captured, `^mut`, a parameter's box, nested) | [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n655` | 4,800 | 6,960 | a lambda a call made, written as an argument, in five forms where no temporary is bound for it | [curried-call-chain-intermediate-closures-leak](curried-call-chain-intermediate-closures-leak.md), [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n695` | 1,440 | 2,400 | a function parameter bound to a `^mut` local that is assigned another parameter and handed back | [owned-sig-gives-up-what-is-handed-back-untyped](owned-sig-gives-up-what-is-handed-back-untyped.md) |
| `n701` | 960 | 1,680 | a taking call in both arms of an `if` that is itself an argument | [owned-sig-gives-up-what-is-handed-back-untyped](owned-sig-gives-up-what-is-handed-back-untyped.md) |
| `n702` | 720 | 1,416 | a `do` as a function-typed argument whose last form is a lambda written in place | [owned-sig-gives-up-what-is-handed-back-untyped](owned-sig-gives-up-what-is-handed-back-untyped.md) |
| `n740` | 1,680 | 5,040 | a class method's result written as an argument, where the instance is taken as opaque | here |
| `n790` | 32 | 56 | the box the base compiler makes around a function parameter, in one arm of a `match` that a called-only local is bound to, where the other arm is a lambda taken out of an `Option` parameter (the base compiler's; the 24 B less is the caller's lambda, which the pass no longer gives up) | here |
| `n752` | 24 | 48 | a `^mut` lambda local put in a sum that is matched and dropped, and handed to a generic call beside the lambda the `match` yields, in a function that performs | here |
| `n827` | 24 | 48 | a lambda a `match` takes out of a fresh sum of two lambdas, handed to a call, where another arm is a lambda written in place, in a function that performs (`n746` is the shape in a function that does not) | here |
| `n828` | 24 | 136 | a lambda a call made, written as an argument, in a function that performs (the fourth form of `n655`, alone) | [owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md) |
| `n848` | 8 | 8 | the box of a `(Result Pt int)` handed through a function that returns its parameter, then handed back by a lambda that captured it (the pass follows such a sum only as a read out of a container) | here |

## No flag-off number

| Probe | With the flag (B) | With no flag (B) | What leaks | Also in |
| --- | ---: | ---: | --- | --- |
| `n582` | 24 | n/a | a handle captured by two lambdas made in a loop (the flag-off build reads freed memory here) | [fat-handle-captured-through-alias-freed-under-other-readers](fat-handle-captured-through-alias-freed-under-other-readers.md) |

## Warned, but not about the leak

| Probe | With the flag (B) | With no flag (B) | What leaks | Also in |
| --- | ---: | ---: | --- | --- |
| `n140` | 56 | 56 | a fresh vector handed to a function that may keep a part of it. `TUR-W0733` names `kept-len`, the helper that reads the stash back, which is not where the vector is given up | here |

## The rows no other report covers

"here" in the last column means this section is the row's only write-up.

**Kept on purpose.** Freeing these would be wrong, so the fix is a warning or
a different type, not a free.

- `n45`: a program that can start a thread keeps what a shared global
  container discards, because another thread may be reading it. Direction:
  warn where the element is kept, or count the element.
- `n105`: a `^copy` recursive type has no drop code and its subtrees are
  shared. Direction: none in the pass; the guide's answer is a region.
- `n111`: freeing the lambda `comp` hands back would free the caller's own
  lambdas twice. Direction: a summary that says which captures a returned
  lambda owns.
- `n392`: the 43 B belong to the String runtime (`tur_string_from_bytes`);
  the program frees the handle itself. Direction: none in the pass.
- `n570`: a panic frees nothing on its way out. Direction: unwinding frees,
  which is a base-compiler change.

**A value that travels as a plain word.** The pass does not follow a value
through a cast to `int` or a type-variable slot, so it gives the value up.

- `n140`: a fresh vector handed to a function that may keep a part of it.
- `n412`: a lambda that keeps an argument of its host's type variable.
- Direction: the give-up is where to warn (`TUR-W0731` covers an owner given
  up; these sites do not reach it).

**Strings.** A vector or a cell owns no `cstr`, so run-time strings in it
leak with the flag as without: `n226`, `n243` (and `n206`, which has
carried TUR-W0733 since 2027-01-01 and so is not on this list). Direction: an owned
string element type; not a change to this pass.

**The box of a sum.** `n848`: a `(Result Pt int)` that never sits in a
container is not followed at all, so its box leaks as with no flag. `n73`
and `n74` free a reassigned local's containers
and not the box of its sum. Direction: free the node as well, the structural
free of the plan's item 2.

**A `^mut` cell.** `n242`: an early `return` leaves the `let` that counts the
cell without releasing it. The base compiler has the same leak
([captured-mut-cell-uncounted-shapes-leak](captured-mut-cell-uncounted-shapes-leak.md)
lists the shapes its count does not cover; this one is not named there).

**Code the pass does not rewrite.** `n95`: a generator's body. Direction:
walk a generator body as a scope, or refuse a tracked local in one.

**A temporary nobody binds.**

- `n98`, `n737`: a fresh struct that holds a lambda, read for one field. The
  struct is not bound, so nothing frees its lambda. Direction: bind the
  struct as a hidden local, as a container temporary is bound.
- `n382`: the lambda each `cata` call makes, and a recursive tree built as an
  argument.
- `n746`: a function-valued argument is bound to a hidden local where it is
  a call, an `if` of calls, or a `match` whose arms are calls or the lambda
  the arm's pattern took out (`fn_arg_made_by_call`). A lambda written in
  place is none of those: it is a plain function pointer until the join
  boxes it. Direction: accept an arm that captures nothing, once the hidden
  local's type is known to be the boxed one on both backends.
- `n752`: a `^mut` lambda local put in a sum that is matched and dropped,
  in a function that performs. One `adder` lambda is left, 24 B; which
  rule leaves it was not looked into.
- `n753`: a lambda local in a function that performs, in a program one of
  whose handlers resumes twice. A scope's end there may run once per
  resume, so the pass vouches for no free (`scope_end_once`) and leaves
  the local to the base compiler's own rules, which free some lambdas and
  not this one. Direction: a free registered once per value at the
  handler's boundary (`__dk_reap_closure_once`, which a heap join's helper
  already uses), in place of no free at all.
- `n754`: binding the argument would free it, and did for one build, but
  the base compiler has no lowering for a `let` bound to that call in a
  function that performs, so the program stopped building. The pass
  leaves it unbound there. Direction: fix the base refusal (the linked
  report), then remove the guard (`head_calls_constrained`).

**A local that is a box on one path only.** `n790`:
`(let [h (match o (Some f2) f2 (None) g)] (h 1))`, where `o` is an `Option`
of a lambda and `g` a function, both parameters. On the `(None)` path the
base compiler makes a 32 B box around `g` for `h`; on the other `h` is the
lambda inside `o`, which is the caller's. Nothing frees the box, with the
flag or without. The pass owns such a box where every path makes one
(`n786`); here it would have to free `h` on one path only. Direction: a
drop of `h` at the end of its scope that is conditional on the path, or a
box on both paths.

## Not in the list

Three leaks found by the generator have no probe of their own because they
reduce to a probe: program 191 of seed 113 is `n732`'s shape, program
63 of seed 111 is close to it (a picked lambda in a function that performs,
never called; `n732` is clean since the twenty-seventh part), and program 2 of seed 113 is clean since step 8's
twenty-fourth part.

Ten leaks the generator found on seeds 146 to 165 (step 8, twenty-seventh
part) are **not cut down and have no probe**. Each leaks with nothing
said and less than the same program with no flag. `python3
tools/spike/owned-fuzz.py --print SEED IDX` prints the program.

| Seed | Program | With the flag (B) | With no flag (B) |
| --- | --- | --- | --- |
| 148 | 216 | 56 | 408 |
| 149 | 123 | 32 | 744 |
| 149 | 192 | 24 | 376 |
| 154 | 56 | 112 | 1,408 |
| 155 | 129 | 48 | 592 |
| 159 | 141 | 24 | 552 |
| 160 | 265 | 72 | 688 |
| 161 | 221 | 24 | 656 |
| 161 | 237 | 72 | 368 |
| 164 | 99 | 24 | 832 |

Thirty-eight more on seeds 166 to 245 (step 8, twenty-eighth part), on
the build each batch ran on; the same holds of each. The 19 of seeds 206
to 245 are measured on the final build of that part.

| Seed | Program | With the flag (B) | With no flag (B) |
| --- | --- | --- | --- |
| 168 | 192 | 24 | 976 |
| 170 | 29 | 24 | 856 |
| 172 | 140 | 24 | 296 |
| 173 | 191 | 24 | 952 |
| 173 | 226 | 24 | 368 |
| 176 | 261 | 24 | 776 |
| 183 | 121 | 232 | 2,056 |
| 183 | 137 | 24 | 720 |
| 186 | 191 | 24 | 1,008 |
| 189 | 4 | 24 | 208 |
| 189 | 44 | 24 | 1,016 |
| 189 | 153 | 32 | 552 |
| 189 | 288 | 80 | 1,440 |
| 192 | 151 | 24 | 568 |
| 192 | 236 | 80 | 520 |
| 193 | 207 | 80 | 376 |
| 202 | 164 | 48 | 616 |
| 202 | 198 | 96 | 1,112 |
| 202 | 220 | 48 | 432 |
| 213 | 84 | 24 | 936 |
| 214 | 53 | 24 | 576 |
| 218 | 104 | 48 | 992 |
| 219 | 296 | 56 | 608 |
| 221 | 87 | 24 | 216 |
| 222 | 196 | 160 | 976 |
| 223 | 2 | 24 | 1,096 |
| 223 | 56 | 112 | 680 |
| 223 | 198 | 24 | 192 |
| 227 | 110 | 24 | 384 |
| 228 | 186 | 24 | 688 |
| 230 | 294 | 24 | 184 |
| 231 | 53 | 24 | 384 |
| 234 | 120 | 24 | 584 |
| 241 | 91 | 24 | 984 |
| 241 | 140 | 24 | 576 |
| 242 | 110 | 72 | 1,184 |
| 245 | 22 | 24 | 880 |
| 245 | 153 | 24 | 408 |
