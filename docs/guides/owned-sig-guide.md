---
title: Owned Values (`--enable=owned-sig`)
category: Compiler Internals
description: The experimental ownership checker -- what it frees, what it refuses (TUR-E0724) and how to rewrite, what it warns about, and what it does not check.
tags:
  - memory
  - compiler-flags
  - experimental
---

# Owned Values (`--enable=owned-sig`)

> **Status: an experiment, not yet a beta.** `owned-sig` is the ownership
> checker. It replaced `owned-containers` (decided 2026-12-23; that flag
> was removed on 2027-01-01). It is off
> by default. What it accepts has passed the checks listed under
> [How far to trust it](#how-far-to-trust-it); what it does not check is
> under [What it does not check](#what-it-does-not-check). Read both before
> relying on it. The working notes, with every measurement, are
> [owned-signatures-spike-plan](https://github.com/turmeric-lang/turmeric/blob/main/docs/upcoming/owned-signatures-spike-plan.md).

Without the flag, a vector, a map or a lambda's captured data is freed in
some places and leaked in others. With it, the compiler gives each such
value **one owner** and frees the value where its owner's scope ends. Where
it cannot say who the owner is, it stops with an error (`TUR-E0724`) or, in
a few named cases, keeps the value and warns. It does not guess.

A refused program is not necessarily wrong. It is one the checker cannot
free safely, and almost always a small rewrite gets it accepted. This guide
lists the rewrites.

## Turning it on

```sh
tur --enable=owned-sig build app.tur
tur --enable=owned-sig check app.tur     # the errors and warnings only
```

or, for a project, in `build.tur`:

```turmeric
(defpackage my-app
  :name "my-app"
  :version "0.1.0"
  :experiments [:owned-sig])
```

The flag changes compiled programs only (`tur build`, `tur run`,
`tur emit-c`). The interpreter (`tur --interpret`) ignores it. See
[experimental-flags-guide](experimental-flags-guide.md) for how flags are
set and for the lifecycle warning (`TUR-W0060`) every experiment prints.

## The model

Three words carry the whole model.

- An **owner** is the one name that will free a value: the `let` that bound
  a new value, a parameter the function takes, a container that holds an
  element, a `^mut` global.
- A **view** is another name for a value somebody else owns: a parameter
  the function only borrows, a field or an element that was read, an alias.
  A view frees nothing, and must not be used after its owner is gone.
- A **move** hands a value to a new owner: storing it in a container or a
  global, returning it, passing it to a parameter the callee takes. The old
  name is finished.

The values this applies to are the ones that own heap memory: containers
(`Vec`, `Map`, `Set`, `MutMap` and the rest of the library's), lambdas that
capture, and structs and sums that hold one of those. Numbers, booleans and
C strings are plain values; nothing here applies to them.

```turmeric
(defn row [k : int] : (Vec int)
  (vec-of k (* k 2)))

(defn sum [v : (Vec int)] : int
  (let [^mut i 0
        ^mut s 0]
    (while (< i (vec-len v))
      (set! s (+ s (vec-get v i)))
      (set! i (+ i 1)))
    s))

(defn main [] : int
  (let [rows (:: (vec-new) (Vec (Vec int)))
        r    (row 3)]
    (println (sum r))         ; `r` is lent to `sum`
    (vec-push! rows r)        ; `r` moves into `rows`
    (vec-push! rows (row 4))  ; a new value moves straight in
    (println (vec-len rows))
    0))                       ; `rows` is freed here, and both rows with it
```

Built with the flag, this program frees everything it allocates. Built
without it, it leaks 168 bytes.

### Parameters and results

The compiler works out, for every named function, what it does with each
parameter and what its result is:

- a parameter is **borrowed** (the caller still owns it afterwards) or
  **taken** (the function stores it, returns it, or frees it);
- the result is a **new value** (the caller owns it) or a **view** of a
  parameter (as `vec-get` on a vector of vectors is).

You do not have to write any of that. A named function with no annotation
is checked both ways and takes a parameter only if its body needs to. Two
annotations state it when you want it stated, or when the compiler asks:

| Annotation | Meaning |
| --- | --- |
| `^own v : (Vec int)` | the function takes `v`; a caller gives it up |
| `^borrow v : (Vec int)` | the function only reads `v`; storing or returning it is an error |
| `^own` before the return type | for a function written in inline C: each call makes a new value, and the caller frees it |
| `^borrow` before the return type | for a function written in inline C: it hands back a value it still holds, and the caller only reads it |

The last two are read only for a function whose body is inline C, which the
compiler cannot read: `(defn make-row [n : int] ^own : (Vec int) ...)`. For
a function written in Turmeric the compiler reads the body instead. See
[Inline C](#what-it-does-not-check).

A **function value** (a lambda, or a named function passed or stored as a
value) is called through its type, and a function type says nothing about
ownership. So every function value follows one convention: it borrows its
arguments and returns a new value. A lambda that needs anything else is
refused; a named function that needs anything else can still be called by
name.

A lambda that captures is itself owned, and it is the one value here that
may have more than one holder. Store a lambda under its name in a struct
and in a global and go on calling it, and the three holders are counted
while the program runs: the last one to let go frees the lambda. Where
the compiler cannot tell when a holder takes it (an `if` picks which
lambda is stored, another lambda captured it, it is handed on as a
`ptr<void>` or to inline C), it is kept for the life of the program
instead, with `TUR-W0726`.

A value that leaves as a bare pointer is given up. A function that
returns its parameter typed `ptr<void>`, the library's `map-hamt` among
them, makes its caller keep the argument for the life of the program,
with `TUR-W0731`.

A function that returns its function-typed parameter takes it over:
`(defn idf [f : (fn [int] int)] : (fn [int] int) f)` returns a new box
around the parameter, and that box frees the caller's lambda with
itself. The same holds for a typeclass instance written `(tagf [w f]
f)`; the parameter is then the class's, every call of the method hands
it over, and an instance that does not return it frees it.

Not when another path of the function hands back a view: `(match o
(Some f) f (None) d)` returns the payload of `o` or the parameter `d`.
Its value is a view, so a caller may lend one `o` to it twice. The box
it makes around `d` then has no owner and leaks, and `TUR-W0731` says
so at that path.

A local bound to one of two function parameters, `(let [h (if c f g)]
(h 10))`, leaves both with the caller as long as the local is only ever
called. If the local is handed back or captured by a lambda, the
function takes both parameters over and frees neither, and `TUR-W0731`
says so of each; stored in a container, it is refused. Pick in the
caller instead.

A function that is handed a function and returns a lambda built over it
takes the function over, and the lambda it returns frees it:

```turmeric
(defn compose [f : (fn [int] int) g : (fn [int] int)] : (fn [int] int)
  (fn [x : int] : int (g (f x))))

(defn demo [k : int] : int
  (let [h (compose (fn [x : int] : int (+ x k)) (fn [x : int] : int (* x k)))]
    (h 1)))  ; `h` is freed here, and both lambdas with it

(defn main [] : int
  (println (demo 3))
  (println (demo 4))
  0)
```

Freeing what `compose` returns frees the lambdas passed for `f` and `g`.
That holds when the returned lambda is the one thing that still uses the
parameter. With two lambdas over one parameter, or a call of the
parameter after the lambda is made, the parameter is not freed and
`TUR-W0731` says so. A caller that goes on using a lambda it passed is
fine: that lambda has two holders and is counted.

The same goes for a struct whose only owned parts are function fields:
the lambda a function returns over such a struct parameter takes the
struct, and freeing the lambda frees each field. A struct that also
holds a container or another struct is not taken; it leaks, with
`TUR-W0731`.

A `defdata` with one constructor is freed like a struct, whether its
fields have names or not: `(defdata Hold (Hd int (fn [int] int)))`,
`(let [p (Hd 3 f)] ..)` frees what `p` holds where its scope ends.

A `^mut` local that holds a lambda owns it like any other owner: the
lambda it held is freed when the local is assigned, and the one it holds
at the end is freed where its scope ends. A second name for the lambda
cannot be used after the local is assigned. In a function that performs
an effect nothing is freed at the assignment, and `TUR-W0731` says so.

## When the compiler refuses: `TUR-E0724`

```text
app.tur:6:23: error [TUR-E0724]: owner not placed: used after it was moved ('v')
...
app.tur:6:23: help: read what you need from it before the move, or move it last (`tur explain TUR-E0724 moved`)
```

The text after `owner not placed:` is the reason. The `help` line says what
to change, and names the entry that shows a refused program beside the
rewrite that is accepted:

```sh
tur explain TUR-E0724            # the topics, and the reasons in each
tur explain TUR-E0724 moved      # one topic
tur explain TUR-E0724 'used after it was moved'    # the reason, as printed
```

There are 57 reasons in 12 topics:

| Topic | The compiler says | What to change |
| --- | --- | --- |
| `moved` | a value is used after it moved | read what you need before the move, or move it last |
| `view` | a view is used after its owner was moved, assigned or changed | read through the view first and keep a plain value |
| `part` | a field or an element is stored where an owner is needed | take the part out (`vec-pop!`, `mutmap-take!`, a `match` on the owner), or store a new value |
| `kept` | a borrowed parameter is kept | write `^own` on it (or drop `^borrow`); in a lambda, store a value the lambda makes |
| `outlives` | a function's or a scope's value views a local that ends with it | return the local itself, or take the part out with a `match` |
| `paths` | a value is owned on one path and borrowed on another | give a new value on every path, or take the parameter |
| `global` | a view of a global is held across a call or a `set!` that may change it | read a plain value from the global first |
| `fn-value` | a function that takes a parameter, or returns a view, is used as a value | call it by name, or wrap it in a lambda |
| `discard` | a container's elements are discarded while other code may hold them, or may reach the same container by another name | do not hand an element to unread code first; an inline-C parameter that keeps nothing can say `^borrow`; hand a call two different containers, and make a change after the call that reads |
| `order` | a new value cannot be bound without changing the order of operands | bind it, or the function value before it, with a `let` |
| `tail` | a self tail call hands a parameter a new value, and the function also hands that parameter on elsewhere | bind the tail call's result with a `let` and return that (the call then uses the stack) |
| `form` | a value would have to be freed inside a form the checker does not rewrite | bind it with a `let` outside the form |

The three you will meet first, each with its rewrite.

**A value is used after it moved.** `vec-push!` moves `v` into `rows`:

```turmeric
(defn main [] : int
  (let [v    (vec-of 1 2 3)
        rows (:: (vec-new) (Vec (Vec int)))]
    (vec-push! rows v)
    (println (vec-len v))
    (println (vec-len rows))
    0))
```

Read what is needed before the move:

```turmeric
(defn main [] : int
  (let [v    (vec-of 1 2 3)
        rows (:: (vec-new) (Vec (Vec int)))
        n    (vec-len v)]
    (vec-push! rows v)
    (println n)
    (println (vec-len rows))
    0))
```

**A part is stored where an owner is needed.** `(vec-get rows 0)` is still
an element of `rows`; pushing it into `keep` would give it two owners:

```turmeric
(defn main [] : int
  (let [rows (vec-of (vec-of 1 2) (vec-of 3))
        keep (:: (vec-new) (Vec (Vec int)))]
    (vec-push! keep (vec-get rows 0))
    (println (vec-len keep))
    (println (vec-len rows))
    0))
```

Take the element out, so that `rows` no longer holds it:

```turmeric
(defn main [] : int
  (let [rows (vec-of (vec-of 1 2) (vec-of 3))
        keep (:: (vec-new) (Vec (Vec int)))]
    (vec-push! keep (vec-pop! rows))
    (println (vec-len keep))
    (println (vec-len rows))
    0))
```

**A view outlives the local it views.** `ok-val` reads the payload of `r`,
and `r` is freed when `rows` returns:

```turmeric
(defn parse [k : int] : (Result (Vec int) int)
  (if (> k 0) (ok (vec-of k k)) (err k)))
(defn rows [k : int] : (Vec int)
  (let [r (parse k)]
    (if (ok? r) (ok-val r) (vec-of 0))))
(defn main [] : int
  (println (vec-len (rows 2)))
  0)
```

A `match` on `r` takes the payload out:

```turmeric
(defn parse [k : int] : (Result (Vec int) int)
  (if (> k 0) (ok (vec-of k k)) (err k)))
(defn rows [k : int] : (Vec int)
  (let [r (parse k)]
    (match r
      (Ok v)  v
      (Err e) (vec-of 0))))
(defn main [] : int
  (println (vec-len (rows 2)))
  0)
```

Every example in this guide and in `tur explain TUR-E0724` is a file under
`tools/spike/explain/`. `bash tools/spike/owned-explain.sh` checks that
each refused one is refused with the message shown, and that each accepted
one builds, prints what it should, and runs under AddressSanitizer with no
error and no leak.

### When no rewrite fits

Some refusals are the checker's limits, not the program's. It refuses 108
of the 333 programs in the test suite's `owned-*` set. Read one by one, 74
are refusals the rules mean to make (20 of them only for a view of a global
held across its assignment, which may yet be tracked instead of refused), 8
come from a library function that does not fit the rules yet, and 26 are
limits of the checker. Ten of the refused programs were rewritten by hand
with the rewrites in this guide, and all ten then run clean
(`bash tools/spike/owned-ported.sh`). If the `help` line does not lead to a
program you want to write:

- share the value with `rc<T>`, which is counted and left to the existing
  rules;
- or build that file without the flag.

## When the compiler keeps a value and warns

In a few cases the checker can see that freeing a value might free it
under something still using it, and cannot prove otherwise. It then keeps
the value (the program leaks it) and says so. Each warning is printed once
per name.

| Code | What is kept, and why |
| --- | --- |
| `TUR-W0725` | the value a `set!` of a `^mut` global replaces, when a copy of it or a call through it may still be in use |
| `TUR-W0726` | a function value handed to something that keeps it and then used again, where the checker cannot count its holders (an `if` picks it, another lambda captured it, it is live across a `perform` a handler may resume twice, it leaves as a `ptr<void>` or to code the checker has not read). Elsewhere the holders are counted and the last one frees it |
| `TUR-W0727` | a value live across a `perform`, in a program where a handler may resume a continuation twice |
| `TUR-W0730` | a value live across a `perform`, in a program where a handler may return without resuming |
| `TUR-W0728` | the last value of a `^thread-local` global when its thread ends, for the types no free is built for |
| `TUR-W0729` | a method's parameter whose type is a class type parameter, on a path that drops it |
| `TUR-W0731` | a local the checker would have freed that is handed on, handed back as a bare pointer, or whose type has no free |
| `TUR-W0732` | what a function written in inline C returns, when it holds a container and the function does not say whose it is (`^own` or `^borrow` before the return type) |
| `TUR-W0721` | a `^mut` global in a program that can start threads: another thread may be using the old value |
| `TUR-W0733` | everything a function makes, when the checker cannot read the function at all: a cast makes a tracked value out of a `ptr<void>` or an `int`, a generic function keeps a value of one of its type variables, or its caller is unchecked. The function is compiled as with no flag |

`tur explain <code>` has the long form of each.

`TUR-W0733` is said once per function, and names the reason and its line.
A lambda written inside such a function is still checked. The library's own
unchecked functions are not reported.

## What it does not check

A program the checker accepts can still be wrong in these places. This is
the list to read before trusting an accepted program.

- **Inline C.** The checker cannot read a C body, so it goes by the
  signature, and nothing checks that the body agrees:
  - A parameter with no annotation may be kept by the body. A value passed
    for it is given up: it is not freed by the caller, and `TUR-W0731` says
    so. Write `^borrow` on a parameter the body only reads; the caller then
    keeps the value and frees it. A body that stores a `^borrow` argument
    leaves a pointer to freed memory.
  - What the function returns is the caller's to free only if the
    function says so. With `^own` before the return type
    (`(defn make-row [n : int] ^own : (Vec int) ...)`) the value is new and
    the caller frees it. With `^borrow`, or with nothing, it is taken to be
    one the body still holds (a static, a cache, one of its arguments): the
    caller reads it and never frees it, and it cannot be stored where an
    owner is needed. With nothing written, a new container the body made
    leaks, and `TUR-W0732` says so once per function. This covers a
    container and a sum or struct that holds one; the box of an
    `(Option T)` or `(Result T E)` is freed as it is without the flag.
    A body marked `^own` that returns a container it still holds is freed
    under its holder: the mark is trusted.
  - A function written in C can be passed or stored as a value only when
    its result is plain data or marked `^own`, and a lambda written in C
    cannot return a container at all (it has no place for the mark). Both
    are refused (`tur explain TUR-E0724 fn-value`).
  - The body is taken not to touch a Turmeric global it was not handed.

  The library's own inline C is trusted from a table of names, with the
  default "keeps nothing but its `^own` parameters".
- **Function values are checked by convention, not by type.** A function
  type cannot say "takes its argument" or "returns a view", so the checker
  refuses function values that need to. A library function that keeps a
  lambda and frees it later (the HTTP server's handler) is trusted; storing
  the same lambda in a container as well would free it twice.
- **Library functions the checker could not check.** About 20 functions in
  a program that loads only the prelude do not pass the checker themselves,
  and are treated as code it has not read. One case is known to slip
  through: a lambda that discards a container's elements, handed to such a
  function while it holds a view of an element, is not caught.
- **Threads.** A program that can start a thread keeps what a global lets
  go of (`TUR-W0721`). A value another thread reaches some other way, such
  as a raw pointer handed to `thread-spawn-fn`, is not seen.
- **Effects.** See `TUR-W0727` and `TUR-W0730` above: a value live across a
  `perform` is kept in a program that can resume twice, and leaks when a
  handler does not resume. A lambda, or a struct or sum that owns nothing
  but lambdas, is mostly freed all the same, once, after every resume has
  run; `TUR-W0727` is said only of one that is not. The body of a `gen` is
  not rewritten, so a container local of a generator is never freed.
- **`rc<T>` and `ref<T>`** are left to the existing rules.
- **Generic code.** A generic function that owns a value of a bare type
  variable is checked only when every call fills its type variables with
  plain machine words and it has no typeclass constraint. Otherwise it is
  unread code, as above. A local of a type variable that the pass does not
  free is warned (`TUR-W0731`) only when some call in the program fills
  that variable with a type that owns something, or when the pass cannot
  see every call (the function is used as a value, or is a method).
- **The order of operands.** A new value read by a call is bound to a
  hidden local, evaluated before the call's other arguments. Where that
  could change what the program does, the call is refused (`order`); what
  counts as safe to reorder is decided by the form of each operand.

**It can make a program leak that does not leak without it, and it can
warn of a leak that does not happen.** Of 526 ordinary programs the
suite holds leak-free, none leaks with the flag on today (29 did when
this was first measured). Another 4 (33 when first counted)
run leak-free and still build with a warning that says "never freed".
In all 4 the warning is about a value a global holds until the program
ends, which is never freed but is not counted as a leak; elsewhere
the pass warns of what it does not free itself and does not always know
what the compiler still frees
([report](https://github.com/turmeric-lang/turmeric/blob/main/docs/reported/owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md)).

It also still leaks, with nothing said about the leak, in 46 small programs
that are kept as tests. None leaks more than the same program built with no flag.
The
[list](https://github.com/turmeric-lang/turmeric/blob/main/docs/reported/owned-sig-silent-leaks.md)
gives each one's size with the flag and without. The shapes are also in the
plan under "Known holes and limits": among them an owner live on a path that
ends in `panic`, a lambda moved into a local struct, an element of a
container whose element type holds a lambda, a `^mut` local that
holds a lambda and is assigned in a handler clause's body, and a
one-constructor `defdata` with unnamed fields that is a `^mut` local or
sits inside another value, a struct with a function field beside a
`defdata` of lambdas when a lambda captures it or it is a `^mut` local,
the box an `Option` keeps a struct in when the `Option` is captured by a
lambda, nested in another, or a struct's field
([report](https://github.com/turmeric-lang/turmeric/blob/main/docs/reported/sum-payload-box-leaks-when-captured-nested-or-held.md)),
a lambda a call made that is written as an argument and never a local
(`(twice ((curried 0) i) 2)`), a lambda handed back by a function that
performs under a handler that resumes twice, and a `^mut` local that
holds a `defdata` of two lambdas. The closures a chained call on a
curried function makes, `(((curried 0) a) b)`, are freed with the flag
since 2026-12-26; with no flag they leak
([report](https://github.com/turmeric-lang/turmeric/blob/main/docs/reported/curried-call-chain-intermediate-closures-leak.md)).
The count of leaks "with no warning" goes by file: a program that leaks
and has any ownership warning in it counts as warned, whichever local
the warning is for.

Compile time: three nested shapes that used to multiply the checker's work
are bounded; one constructed shape still doubles per level of nesting
([report](https://github.com/turmeric-lang/turmeric/blob/main/docs/reported/owned-sig-compile-time-doubles-on-nested-failing-trials.md)).

## How far to trust it

**One container under two names.** A function is checked as if its
parameters were different values, different from every global, and out of
reach of any function value it calls. A call that breaks one of those is
refused where it is written, since 2027-01-01:

- one container handed for two parameters of a function that replaces or
  pops elements through one of them;
- a container handed to a call together with a lambda that replaces or pops
  its elements, or while a lambda held somewhere else does;
- a global container handed to a function that also changes a global by
  name.

Before that date the pass accepted 17 such programs, and each read freed
memory
([report](https://github.com/turmeric-lang/turmeric/blob/main/docs/archive/owned-sig-accepts-programs-that-read-freed-memory.md)).
They were found by running the error fixtures of the older flag,
`owned-containers`, under this one for the first time, which is a reason
to read the tables below as what was measured and no more.
`tur explain TUR-E0724 discard` shows each refusal beside a rewrite.

Measured on 2026-12-26, on the Debug build with AddressSanitizer and
LeakSanitizer:

| Programs | Result |
| --- | --- |
| the suite's 333 `owned-*` programs | 211 run clean, 18 leak with a warning, 104 are refused, 0 read freed memory or free twice |
| 703 programs written to attack the rules | all 703 do what their header says (clean, refused, or a named leak) |
| the other 5,002 fixtures, with the flag forced on | 4,883 pass, 96 are refused, 17 differ only in the C snapshot, 6 fail (below). This run compares output and memory errors, not leaks |
| 3,660 of those, leaked bytes with the flag against none | 2,566 leak nothing with the flag, 900 the same as with none, 88 fewer, 1 more (below), 98 do not build with it |
| 552 of those that the suite holds leak-free, run for leaks | 504 clean (33 of them with a warning of a leak that does not happen), 13 leak (all 13 leak with no flag too; 11 with no warning), 35 refused, 0 memory errors. With no flag, on the 548 of them measured the day before: 527 clean, 21 leak |
| 2,052 generated matrix programs | 961 clean, 673 leak, 406 refused, 12 memory errors, which are the base compiler's (the same with no flag) |

Of the 6 that fail, five break under AddressSanitizer with or without the
flag, and one compares the compiler's output and sees the experiment's
warning line. None is the flag's. One more was until 2026-12-24: `inline-c-tur-ret-heap-result`,
whose inline C returns a map it still holds, ran right without the flag
and read freed memory with it. It passes now (what inline C returns is no
longer freed unless it says `^own`; see
[What it does not check](#what-it-does-not-check)).

So no program is known today that is right without the flag and reads
freed memory with it. That is a statement about the programs that were
tried, not a proof, and it has been wrong five times. The generated
programs contain no inline C at all, which is why they never found the
first one. Until 2026-12-26 two shapes did exactly that with nothing
reporting it: a function that gives a `^fat` parameter a second name and
returns a lambda that captured the name, and the library's `dfs-solve`
handed a lambda written in place. Both are fixed and pinned
(`tests/fixtures/owned-sig-fat-param-kept-or-lent`). The third was found
later the same day, and the compiler that fixed those two still had it:
a typeclass method that hands its argument back, `(arr (mk-add 7))` with
the library's `Arrow` instance for functions, where the caller freed the
lambda it had handed over while the call's value still was that lambda.
No probe or generated program has a typeclass method that returns its
argument; the forced-on run above is what showed it, each time. It is
fixed and pinned too (probes `n658` to `n660`). The fourth and fifth
were found the same day by shapes written by hand, where no fixture,
probe or generated program had one: a named lambda handed to a
typeclass method that hands it back (`n662` to `n665`), and a
parameter a function returns typed as a bare `ptr<void>`, which the
library's `map-hamt` does too (`n666` to `n671`). Both were closed by
giving the value up, so each of those programs leaked where it read
freed memory. The four through the method are freed since: an instance
that returns its function parameter takes it over, as a plain function
that does now does. The six through a bare pointer still leak, with
`TUR-W0731`. One shape of a function parameter handed back leaks
with a warning: a function that hands the parameter back on one path
and a view on another (`n682`, `n683`). A function value that a call
made and a statement drops is freed where it is dropped, except in a
function that performs an effect (`n687`). Five more shapes of a
function value handed back, dropped or written as an argument leak
with no warning (`n688`, `n689`, `n695`, `n701`, `n702`). For two
days a sixth did that the flag itself had introduced: a named lambda
handed to a function that takes it over and used again afterwards
(`n696`, `n697`; fixed 2026-12-27). A `^mut` local that holds a
lambda inside an `Option`, a `Result`, a sum or a struct frees it
since 2026-12-27, as a local that is not `^mut` already did; it still
leaks when a lambda captured the local (`n718`, with a warning), in a
function that performs an effect (`n719`, no warning), and for an
`Option` of an `Option` (`n720`, no warning). Lambdas that calls made,
handed to a generic function whose value is one of them (`(pick c
(adder 1) (adder 2))`), are freed since 2026-12-27 where that value is
called on the spot or bound to a local that is only ever called; they
still leak with no warning where it is captured, handed back, or bound
to a `^mut` local (`n730`, `n731`, `n735`).
[What it does not check](#what-it-does-not-check) names shapes nothing
checks. The plan says what each number rests on and how to run it again.

The flag can also make a program leak more than it does without it.
Leaked bytes with and without the flag are compared over the whole suite
since 2026-12-26 (`tools/spike/owned-leak-compare.sh`). Four fixtures
leaked more with the flag when that was first run; three are fixed, and
one still does, with a warning: `mut-container-sum-captured-by-lambda`,
1,600 B against 1,472 B. One shape outside the suite does too, with no
warning: a function that gives its `^fat` parameter a second name and
returns, typed as a bare pointer (`ptr<void>`), a lambda whose inner
lambda captured the name (2,880 B against 1,440 B in the probe that
pins it).

A `defdata` that holds itself and has both a lambda and a container in
a constructor is left to the base compiler: it is stored and freed as
it is without the flag, and its containers have no owner, which the
pass says with TUR-W0731.

A `match` on a local that is bound to a constructor call and never
assigned, `(let [r (Ok x)] (match r ..))`, owes no free in the arms of
the other constructors: they cannot run, and the pass reads them as
dead code.

## See also

- [owned-signatures-spike-plan](https://github.com/turmeric-lang/turmeric/blob/main/docs/upcoming/owned-signatures-spike-plan.md)
  -- the rules in full, every measurement, the open limits.
- [gc-guide](gc-guide.md) -- how memory is managed without the flag.
- [experimental-flags-guide](experimental-flags-guide.md) -- `--enable`,
  `:experiments`, the lifecycle of an experiment.
- [inline-c-results-guide](inline-c-results-guide.md) -- what an inline-C
  body owes its caller.
