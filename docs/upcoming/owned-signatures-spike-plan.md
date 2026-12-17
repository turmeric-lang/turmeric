# Spike: container ownership from per-function summaries

> **Status:** Spike, measured 2026-12-17. Behind `--enable=owned-sig`
> (prototype). Not a replacement for `--enable=owned-containers` as it
> stands: see "What the numbers say" and "Known holes and limits".

## The question

`--enable=owned-containers` (`src/compiler/elab_owned.c`, about 33,000 lines)
decides who frees a container by recognising program shapes one at a time.
A shape nobody wrote a recogniser for leaks, silently. Each fix adds a shape,
and the next program finds another.

The question this spike asks: does the same job stay small if it is done the
other way round -- every function gets one **summary**, every expression is
judged against the summaries of what it calls, and a program the rules cannot
place an owner for is a **compile error** instead of a leak?

## What was built

- `src/compiler/elab_ownsig.c` -- the whole pass, one file.
- `--enable=owned-sig` (`g_opt_owned_sig`, row in `EXPERIMENTS[]`).
- `TUR-E0724` "owner not placed": the refusal.
- `tools/spike/owned-score.sh` -- scores any flag set against the
  `tests/fixtures/owned-*` programs (304 of them), built with ASan and run
  with LeakSanitizer on.

The pass runs once, after elaboration, on the compiled path only. It decides
**where frees go**. It does not make its own drop glue: it calls the glue
builders `elab_owned.c` already has (exported at the end of that file as
`osig_build_drop` and friends). So the spike replaces the placement half of
the existing work, and reuses the freeing half.

### The rules

Every expression yields one of four things:

| Mode | Meaning |
| --- | --- |
| NONE | a plain value; nothing to place |
| OWNED | a fresh value; whoever reads it owns it |
| VIEW(root) | a look at something `root` owns (a local, a parameter, a global, or nobody this function can name) |
| BOT | no value (the call never returns) |

and is read in one of six contexts: used, lent as an argument, stored where an
owner is needed, returned, discarded, or given up (nobody will free it).

Each function gets a summary, computed to a fixed point over the whole
program:

- what its value is: owned, a parameter handed back, a view of some
  parameters, or a view of something else;
- which parameters it **consumes** (takes over and frees);
- whether it may assign or read a tracked global, may perform an effect, or
  calls a function-typed parameter.

A call is judged from the callee's summary alone. Then one more walk per
function writes the frees into the IR as ordinary statements:

- a `let` bound to an OWNED value is an owner; it is freed where its scope
  ends, unless it moved;
- an OWNED value nobody binds becomes a hidden local, freed after its reader;
- at an `if`/`match` join, an arm that kept an owner another arm moved frees
  it there;
- `return` frees what is still owned on that path;
- `set!` of an owner frees the old value first;
- a struct owner can give up fields one by one; the rest is freed;
- a `match` on an owner of a sum can take the payload: the binders own it;
- a `^mut` global is an owner inside its own `set!` (so `(set! g (f g))` and
  `(set! g (Cons x g))` work), and nowhere else;
- a free that would follow a self tail call goes before the call when the
  arguments do not read the owner; a parameter that receives a fresh value
  in a self tail call becomes consumed, so the loop stays a loop.

There are no drop flags and no deferred frees: an owner is in one state at
each program point, and a join that cannot agree is a refusal.

Function values have one convention: they borrow their arguments and return
an owned value. A lambda or a function used as a value that needs anything
else is refused.

## How to reproduce

```sh
cmake --build build -j
bash tools/spike/owned-score.sh                              # no flag
bash tools/spike/owned-score.sh --enable=owned-containers    # the existing work
bash tools/spike/owned-score.sh --enable=owned-sig           # the spike
SCORE_OUT=/tmp/out bash tools/spike/owned-score.sh --enable=owned-sig   # keep per-fixture output
SCORE_FILTER='/owned-match-take$' bash tools/spike/owned-score.sh --enable=owned-sig
TUR_OSIG_TRACE=1 ./build/tur emit-c --enable=owned-sig FILE.tur >/dev/null   # summaries, unfreed reasons
```

Classes: **CLEAN** builds, prints the expected output, frees everything.
**LEAK** is right but leaks. **REFUSED** is a `TUR-E` compile error.
**UNSOUND** is any other sanitizer error or a wrong answer. **CCFAIL** is
emitted C that does not compile.

## Results

| Flags | CLEAN | LEAK | REFUSED | UNSOUND | CCFAIL |
| --- | --- | --- | --- | --- | --- |
| none | 1 | 294 | 0 | 7 | 2 |
| `--enable=owned-containers` | 274 | 30 | 0 | 0 | 0 |
| `--enable=owned-sig` | 105 | 89 | 110 | 0 | 0 |

`elab_ownsig.c` is 2,083 lines. The default suite (`bash tests/run.sh`, flag
off) was run once, on the tree as of the second-to-last row below, and
passed, 5134 of 5134; the last row's rules touch only `elab_ownsig.c`.

Score as rules were added (all on the same 304 programs):

| Rules so far | Lines | CLEAN | LEAK | REFUSED | UNSOUND | CCFAIL |
| --- | --- | --- | --- | --- | --- | --- |
| containers only; drop flags and deferred frees (abandoned) | 988 | 17 | 145 | 132 | 2 | 8 |
| frees as statements; structs, sums, `match`; function values | 1,201 | 27 | 95 | 146 | 36 | 0 |
| a function's return type read from its body | | 37 | 112 | 140 | 15 | 0 |
| giving up consumes; multi-root views; tail-call placement | | 33 | 105 | 160 | 6 | 0 |
| closure captures; pin across `perform` | 1,453 | 31 | 108 | 162 | 3 | 0 |
| struct field moves; `match` takes the payload | | 44 | 127 | 131 | 2 | 0 |
| globals; `&` and `@`; stale views; top-level forms; methods | | 63 | 125 | 114 | 2 | 0 |
| operators walked in place (`println`, `+`, `=`) | 1,868 | 100 | 93 | 108 | 3 | 0 |
| closure-holding types tracked; tail-call consumption | 1,960 | 98 | 87 | 119 | 0 | 0 |
| a generic sum's bare type; casts; empty summaries | | 102 | 84 | 118 | 0 | 0 |
| a local read beside its own hand-over; field of a temporary | | 105 | 88 | 111 | 0 | 0 |
| callers of functions that perform; field as a scope's value | 2,083 | 105 | 89 | 110 | 0 | 0 |

The count does not only go up: closing a hole turns CLEAN or LEAK programs
into refusals (rows 4, 5 and 9). The two UNSOUND left before row 9 were not
memory errors but stack overflows -- a free placed after a self tail call
made a two-million-turn loop recurse.

### What the existing work leaks on

`owned-containers` leaks on 30 of the 304. On those 30 the spike is
2 CLEAN, 9 LEAK and 19 REFUSED. It refuses most of what the existing work leaks silently.

### Why programs are refused

All 110 refusals are `TUR-E0724`. A program can be refused for more than one
reason.

| Reason | Programs | Sites |
| --- | --- | --- |
| used after it was moved | 23 | 47 |
| the value of a scope views a local that ends with it | 23 | 59 |
| the function's value views a local that ends with it | 20 | 64 |
| a value nobody here owns is stored where an owner is needed | 19 | 55 |
| a part of a local is stored where an owner is needed | 12 | 27 |
| a view of a global is used after a global may have been assigned | 10 | 19 |
| a view of a global is passed to a function that may assign a global | 10 | 13 |
| a borrowed parameter is kept | 9 | 22 |
| a part of a temporary is kept | 8 | 15 |
| a local a self tail call still views would have to be freed after the call | 8 | 16 |
| a value is owned on one path and borrowed on another | 6 | 22 |
| a value a global (or an unknown call) holds is stored where an owner is needed | 5 | 9 |
| the function's value is owned on one path and a view on another | 4 | 4 |
| a value a closure or an untyped call may still hold is moved | 4 | 5 |
| a lambda's value must be owned (it hands back a view) | 4 | 10 |
| eight other reasons | 1 to 3 each | 22 |

Read against the fixtures, the reasons fall in two groups.

**The program asks for something one owner cannot give.** A function that
both lends a part and gives it away depending on the caller
(`(set! g (dn g 3))` where `dn` hands back a suffix of the list it was lent);
a local read after the struct built from it took it over; one container in
two fields; a view of a global held across a call that assigns the global; an
element of a local handed to the next turn of a loop. The existing work
accepts these with runtime checks ("does the new value still hold the old
one?") and by leaking when unsure. Under this discipline they are errors, and
the program is rewritten: a parameter marked `^own`, a take instead of a read.
The `owned-*` fixtures were written to pin the existing behaviour, so many of
them are this kind **by construction**. Eight refused fixtures were tried by hand: four become CLEAN with a one- or
two-line edit, one is accepted and then leaks elsewhere in the same file, and
three cannot be ported without a deep copy or reference counting -- they
share one list between two owners, return a global on one path and a fresh
value on another, or exist to test assigning a global under a live borrow of
it. The five that were ported are in `tools/spike/ported/`;
`bash tools/spike/owned-ported.sh` shows each edit and re-checks it.

**The spike has no rule yet.** Nested field paths (`(. (. game player) inv)`)
only move one level. A getter called on a temporary cannot say which part it
returned. The value of an opaque library function or a typeclass method is
"nobody's" and cannot be stored. `handle` clause bodies are read but not
rewritten.

The split between the two groups was estimated by reading samples of each
reason, not by classifying all 110 programs.

### Why programs leak

Of the 89, with `TUR_OSIG_TRACE=1` naming the reason where the pass knows it:

| What the trace says | Programs | of which use a lambda |
| --- | --- | --- |
| nothing (the value never had an owner) | 47 | 20 |
| an owner whose type has no drop glue the spike can call | 31 | 31 |
| an owner given up (an opaque call, a closure that may escape) | 14 | 13 |
| an owner pinned across a `perform` | 5 | 4 |

(A program can be in more than one row.) 60 of the 89 use a lambda.

The 27 with no trace and no lambda are mostly containers whose **elements**
are replaced or removed (`vec-set!`, `mutmap-set!` over a key, a delete):
the library decides whether that frees the old element from bits computed
during elaboration, and those bits are computed under the existing flag
only. The spike turns the existing machinery on after elaboration, so they
are zero.

The largest group is closures: the spike never frees a closure's environment,
and a type that can reach a closure has no glue it can call. That is a
missing feature, not a hole -- a leak, as without the flag.

## What the numbers say, and what they do not

- **The placement half stays small.** 2,083 lines against 33,000, with
  the rules above being the whole of it. Rules moved programs in batches of
  ten to forty, not one at a time.
- **Nothing was unsound on these programs** at the end, and every earlier
  unsoundness had a cause that was a rule, not a shape (a summary stored in
  the wrong place, a missing consume, a missing "view goes stale").
- **It is far from parity**: 105 clean against 274. Most of the gap is
  programs it refuses or leaks for the reasons above.
- **`UNSOUND 0` here is not a soundness result.** The fixtures were written
  for a different implementation and do not probe this one. Four real holes
  were found by writing small programs outside them, and none of the four was
  visible in the score (see below). There are certainly more.
- **The freeing half is not addressed.** The spike reuses the existing drop
  glue. Deriving one drop function per type, structurally, is the other half
  of "handle it recursively", and nothing here shows how big that is.
- **Compile time** was timed on one fixture only (389 functions with the
  library, three rounds to the fixed point): 0.158 s without the flag, 0.164 s
  with it, on the Debug `tur`. Nothing larger was timed.

## Holes found and closed during the spike

Each was a program that compiled and then read freed memory. None was caught
by the 304 fixtures.

1. Top-level forms were not walked at all: a top-level `let` could pass a
   local to a consuming function and keep using it.
2. Typeclass instance methods were not walked either.
3. A sum or struct that holds a closure was not tracked, but a container's
   drop frees the closure: an element read out of a temporary container
   dangled.
4. A cast from a plain word to a tracked type (`(:: p (Vec A))`) produced a
   value with no origin; a function whose summary never saw a value produced
   was taken to return nothing.

Also closed: a view kept across a `set!` of its owner; a function value boxed
on the C stack whose block the pass had narrowed; a caller's owners live
across a call to a function that performs (a handler that resumes twice runs
the caller's frees twice). The last was closed from the rules, by pinning;
whether it double-freed before was not checked.

The scorer had a hole of its own: a leak report ends the process before its
buffered output is written, so LEAK programs' answers were not being
compared. It now runs them a second time without leak detection. All 89
print the expected output.

## Known holes and limits

Soundness (a program this accepts may still be wrong):

- **Inline-C leaves** are a table of names plus a default ("keeps nothing but
  its `^own` parameters; its value may view any argument"). A leaf that
  stores an argument and is not in the table breaks the rule. This is the
  same trust boundary `^own` already is.
- **Any function body the scan does not reach** is unchecked. Top-level
  forms, lambdas, methods and named functions are reached; nothing asserts
  that every emitted function was.
- **A view in flight inside one expression** is not invalidated by a `set!`
  in a sibling argument.
- **Threads** are not considered.
- **`rc<T>`, `ref<T>`** values are left to the existing rules.
- **Effects**: an owner live across a `perform`, or across a call to a
  function that may perform, is pinned (never freed), because a handler may
  resume twice. This leaks in every program that uses effects with owners in
  scope; telling one-shot handlers apart is not done.

Behaviour:

- A hidden temporary is evaluated before its call's other arguments.
- An owner live on a panic path leaks.
- A boxed sum's node leaks on a `return` inside the arm that took it apart.
- `match` take mode walks the arms twice; nested, that is exponential.
- Only one level of struct field can move out.
- Function values have one convention.

## If this were taken further

In order of what the measurements point at:

1. A structural drop per type (the freeing half), so "no glue" stops being a
   leak and closures can be owned.
2. A second convention for function values (consuming, or returning a view),
   which is most of "a lambda's value must be owned".
3. Nested places (field of field, element of field) as movable.
4. Port the by-design refusals in the fixtures, or keep those fixtures for
   the existing flag only.
5. A check at emit time that every function body was walked.
