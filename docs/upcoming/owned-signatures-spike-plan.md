# Spike: container ownership from per-function summaries

> **Status:** In progress, last measured 2027-01-02 (**step 8, third to
> twenty-fourth parts: the flag made 29 of the leak gate's 526 leak-free
> fixtures leak, 10 with no warning; it is 0 now, and 4 that do
> not leak are warned that they do (33 when first counted; the
> twenty-ninth to thirty-second parts), each of a value a global holds
> to the end, which is true of the value. The two shapes outside the
> suites that leaked more with the flag than with none, both warned, are
> fixed (the thirty-third part), and so are three warnings outside the
> suites on programs that leak nothing. The 33 of 6,000 new generated
> programs that run leak-free and are warned have been read (the
> thirty-fifth part, 2027-01-01): of their 63 warnings 9 are wrong, 8 on
> a `match` arm that can never run and 1 that says a global leaks if a
> continuation is not resumed; all are pinned as probes and open
> (`n829` to `n832`). **The generator's bar, a fixed number of clean
> seeds, is no longer part of R1 (decided by the project owner,
> 2027-01-01). The same day, `owned-containers`' 178 error fixtures were
> run under this flag for the first time: 17 built and read freed memory.
> Thirty-sixth part: all 17 are refused (aliasing rules at every call),
> and the probes, the 333 owned programs, the leak gate's fixtures and
> the suite with the flag forced on are where they were.
> Thirty-seventh part: the `owned-containers` flag is removed and its 511
> fixtures run under this one. Thirty-eighth to forty-first parts
> (2027-01-01 and 2027-01-02): its code is deleted, and the file and
> the switch this flag keeps are renamed (`elab_ownsig_drops.c`,
> `g_ownsig_drops_active`); the forty-first part lists what is left.
> Forty-second part (2027-01-02): twenty new generator seeds, 6,000
> programs, found no use of freed memory and no wrong output, and one
> program that built without the flag and not with it; fixed.**
>
> **2027-01-02, after the forty-second part: the flag ships as it is in
> v0.74.0 (`VERSION` on `main`), still a prototype. This plan never weighed
> the language's own `^affine` types against an inferred pass; see "Not
> considered: the linear and affine checker", next.**

## Not considered: the linear and affine checker

Written 2027-01-02. This plan is 9,500 lines and does not once weigh the
language's substructural types (`^linear`, `^affine`, on by default, no
flag: [substructural-types-guide](../guides/substructural-types-guide.md))
against a pass that infers ownership. `owned-containers-plan.md` weighs it
in one clause: "making closures `^affine`" is set aside because it would
"change far more code than containers do". Nothing in either plan measures
it.

**What the default build already does for a type that says it is owned.**
`stdlib/numvec.tur` declares its arrays this way:

```turmeric
(defopaque ^affine F64Vec :int)
(defopaque F64View :int)
(definstance Drop [F64Vec] (drop [x] : void (f64vec-free x)))
```

That is this plan's model -- an owner, a view, a move -- written as types.
Probed on `main` (`1018cbb9`), no flag:

| Program | Result |
| --- | --- |
| `(let [v (f64vec-new 4 7.1)] (println (f64vec-len v)) 0)` | the emitted C drops `v` at scope exit (`__inst_Drop_drop_F64Vec`) |
| `(+ (eat v) (eat v))`, `eat` a function that takes an `F64Vec` | refused, `TUR-E0201`: "cannot copy unique value 'v'" |

**What `Vec` and `MutableMap` are.** `(defstruct ^heap Vec [A] ...)` and
`(defstruct ^heap MutableMap [K V] ...)` in `stdlib/vec.tur` and
`stdlib/mutmap.tur`: no discipline and no `Drop` instance. The checker that
frees and move-checks an `F64Vec` has nothing to go on for a `Vec`, and
`elab_ownsig.c` (11,105 lines) infers for it what the type does not say.

**The question this leaves open, and what would settle it.** How much of
what this pass does -- a free at scope exit, a move into a container or a
taking parameter, a refusal on a second use -- does the existing checker
give if the library's containers, and a lambda that captures, are `^affine`
with a `Drop` instance? Not measured. One branch settles it: mark `Vec`
that way, run `tests/run.sh`, and sort the failures as
`tools/spike/owned-suite.sh` does, against the count below. What it will
not give by itself is known from this plan: a view type for an element read
out of a container (numvec has `F64View` for this), and anything about a
value held across a `perform`.

**The count to compare against** (2027-01-02, `main` at `1018cbb9`,
`bash tools/spike/owned-suite.sh --enable=owned-sig`, no ASan; this is the
forced-on run the forty-first and forty-second parts say was not made):

| Class | Fixtures |
| --- | --- |
| pass | 5,087 |
| refused (`TUR-E0724`) | 96 |
| only `expected.c` differs | 158 |
| build failure | 0 |
| wrong | 1: `cli-run-program-args`, which compares the compiler's output and sees the experiment's `TUR-W0060` line |

It was 94 refused at run 58 (2026-12-23). Of the 96, 92 are refused at
sites in the fixture's own code only, 3 in the fixture and the library,
and 1 in the library only (`rc-family-type-in-app-argument`). The reasons
that name a function value ("a value a closure or an untyped call may
still hold is moved" 12, "a lambda's value must be owned" 10, "a function
that may keep a parameter is used as a value" 6, "a function that consumes
a parameter is used as a value" 5, "a function whose value is a view is
used as a value" 1) are on 34 fixture-and-reason pairs; "used after it was
moved" is on 16 fixtures and "a part of a local is stored where an owner
is needed" on 12.

## The question

`--enable=owned-containers` (`src/compiler/elab_owned.c`, 34,154 lines at run 33)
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
- `tools/spike/owned-suite.sh` -- runs the whole of `tests/run.sh` with a flag
  forced on and sorts the result (pass / refused / wrong / build / snapshot).
- `tools/spike/owned-probes.sh` -- small programs written to attack the
  rules, each marked `clean`, `refused` or `leak` (281 at run 33).

The pass runs once, after elaboration, on the compiled path only. It decides
**where frees go**. It does not make its own drop glue: it calls the glue
builders `elab_owned.c` already has (exported at the end of that file as
`osig_build_drop` and friends). So the spike replaces the placement half of
the existing work, and reuses the freeing half, apart from a free built from
a type's structure for compositions that hold only containers (run 26).

### The rules

Every expression yields one of four things:

| Mode | Meaning |
| --- | --- |
| NONE | a plain value; nothing to place |
| OWNED | a fresh value; whoever reads it owns it |
| VIEW(root) | a look at something `root` owns (a local, a parameter, a global, or nobody this function can name) |
| BOT | no value: the call never returns, or the value is the null of its type (`(:: 0 (Cons A))`, `(default-of T)`) |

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

Rules added after the first measurement:

- **A container frees the elements it discards.** `vec-set!`,
  `vec-drop-last!`, `mutmap-set!` over a key, a delete and the frees
  themselves get their "what do my elements own" word from the container's
  type at every call site.
- **A view into an element goes stale** when its container may have discarded
  one: directly, through a callee (its summary says which parameters it
  discards from), through a global, or through a lambda that captured the
  container. Only views that reach into elements go stale; an alias of the
  container, or of a struct field, does not.
- **Operands in flight**: an operand that views a local is refused when a
  later operand of the same call moves, assigns or changes that local.
- **A getter says which part it hands out.** A function whose value is
  exactly one field of a parameter, or the one payload of the constructor it
  matched, carries that in its summary. A caller whose argument ends there
  moves the part out and frees the rest: `(let [o (mk k)] (tag-of o))`,
  `(let [o (maybe n)] (unwrap o))`. A view binding remembers the part it is,
  so `(let [t (.tag o)] t)` works the same way.
- **Moving one field out** makes stale only the views of that field (and
  views of an unknown part bound before it), not every view of the struct.
- **A null test is a read**: `(= (:: l :int) 0)`.
- **A type nothing can free is not tracked.** A self-linked generic struct of
  plain values (`(Cons int)`) used to be tracked and then never freed.
- **Struct drops reach nested structs and sum-typed fields.**
- A function in a dynamic dialect and a library function the rules cannot
  place are *unchecked*: left exactly as found. What is passed to one is
  never freed here, and its value is nobody's. An unchecked body frees
  nothing and expects nothing it holds to be freed under it, so every
  function it calls by name that could do that -- free a parameter it was
  not declared to own, discard a container's elements, replace a global's
  value -- is left unchecked too.
- **Typeclass methods.** Every instance method is walked as borrowing its
  parameters, so a call through a dictionary lends its arguments when every
  instance of that method is one the pass summarised; its value is owned
  when every instance's is. A method owns a parameter when the class
  signature (or an instance) writes it `^own`: every instance is then walked
  as owning it and every call hands it over.
- **An instance method that needs to own a parameter is taken as written
  `^own`.** `(definstance K [B] (stash [x : B] : int (do (vec-push! keep
  (.v x)) 1)))` keeps a part of `x`. It was refused ("a borrowed parameter
  is kept"), and the way out was to write `^own` on the parameter. The
  pass now infers that, for instances the program wrote: the rule above
  then applies unchanged -- every instance of the method owns the
  parameter (one that only reads it frees it), and every call, direct or
  through a dictionary, hands the argument over, so a caller that reads its
  local afterwards is refused there (probes `i1`, `n99`, `n100`). Not
  inferred: for the library's instances (their classes are every
  program's; one that keeps a parameter is left unchecked, as before), for
  a parameter typed `&T` or `^borrow`, and for a value of a type parameter.
- **A cast to a plain word on the way into a callee is not always a
  give-away.** `(:: v :int)` hands `v` to nobody: the value leaves its type,
  so nothing can say who frees it, and the caller never does. Three callees
  are known to take the word as what it is, and the argument under the cast
  is then lent like any other:
  - a library predicate written in C and declared `#fx{}` with a `bool`
    value (`map-eq-raw?`, `vec-eq?`, `set-eq?`). A function with no effect
    whose value is a truth value has nowhere to keep a word. (Only `bool`:
    `grid-set!` and the `-free` leaves are declared `#fx{}` too, and a
    word-valued one may hand the argument back inside its value, as the
    HAMT setters do.) Comparing two maps twice was refused -- `map-eq?`
    passes them to `map-eq-raw?` as words, so it was read as keeping both
    -- and comparing two vectors leaked them (probes `n101`, `n102`);
  - a function with a body whose own parameter has the value's type. A call
    written above the callee's definition is compiled against an untyped
    signature, so a `^heap` value or a node travels as a word; the callee's
    summary says what happens to the parameter (probes `n103`, `n104`);
  - a call the compiler resolved to one instance of a method (`(.eq? a b)`
    on two vectors) is judged by that instance alone. It used to be joined
    with every instance of the class, and one library instance the pass
    leaves unchecked (the untyped list's `Eq`) made every `.eq?` in every
    program an unknown call.
- **A parameter typed a plain word and cast to a type is a value nobody
  here owns.** `(definstance Eq [Vec] (eq? [x y] ... (:: x (Vec A))))`: the
  word is the caller's argument, so the cast value can be read and not
  kept. Any other cast from a word to a tracked type still leaves the
  function unchecked (where the word came from cannot be read off the code).
- **A type that reaches itself through another type holds a closure only if
  it does.** `(defdata ^heap ^copy Tree (Leaf int) (Node (Cons Tree)))` was
  answered "may hold a closure" because the walk ran out of depth going
  round the cycle, so every such type was treated as an owner with nothing
  to free: the only effect was refusals (a shared subtree "used after it
  was moved"). The walk now visits a definition once. Such a type owns
  nothing -- the language gives a `^copy` recursive type no drop code
  ([emitted-code-ownership-guide](../guides/emitted-code-ownership-guide.md)),
  its nodes leak, and a region is the documented answer (probe `n105`).
- **Inline C outside the library may keep an argument** it was not declared
  to borrow (`^borrow`) or own (`^own`): the caller never frees that
  argument. This is the assumption regions already make about inline C. The
  library's own inline C is trusted to keep nothing but its `^own`
  parameters -- except a function value: inline C anywhere, the library's
  too, may keep a function argument it was not declared to borrow or own
  (the base compiler reads inline C the same way).
- **What was handed on is not freed, whole or in part.** A value is handed
  on when it goes to code the pass has not read (inline C outside the
  library, a function it could not check, a cast to a plain word), or when
  it gets a second name the pass does not follow (a reassigned parameter, a
  local that may view either of two owners). Whoever got it may still hold
  it, or a part of it, so from then on the pass frees nothing it reaches:
  - a local handed on is not freed where its scope ends (as before);
  - an operation that discards its elements (overwrite, remove, drop the
    last) frees no element. This is decided when the function's walk is
    over, so an overwrite written above the hand-over in a loop is covered;
  - a container whose owner the pass cannot name -- what unread code
    returned, a plain word cast back, a field of a struct it does not track
    -- is treated the same way;
  - a callee that discards elements of its parameter, and a lambda that
    discards elements of a variable it captured, are already written to
    free them. Calling one on such a container, or making such a lambda
    over it, is refused. A lambda that hands on a variable it captured says
    so in its summary, and the function that made it takes every container
    the lambda captured as handed on;
  - a global handed on keeps its old value at a `set!`, at a field store
    and at an element overwrite, and the compiler says so (`TUR-W0725`).
    Which global a view is of travels with the view, through locals and
    through a getter's summary; a view that may be of any global keeps
    them all. Functions are walked in file order, so whether a global's old
    value is freed is settled after the last one;
  - unread code is taken to reach only what it was handed. A global that
    an unread Turmeric body names is kept for that reason. Inline C is
    taken not to reach a Turmeric global it was not given.

  Probes `n112` to `n132`. This was hole 20.
- **A parameter handed to unread code does not have to be owned.** A
  function that passes its parameter, or a part of it, to code the pass has
  not read used to take the parameter over, because that code may keep it.
  The caller's value then moved at the call: it could not be used again,
  and a global's value could not be passed at all. Nothing in such a
  function frees the parameter, so it does not need to own it. Its summary
  now says the parameter *may be kept*: at the call the caller's value is
  handed on -- never freed, by the rule above -- and stays usable. The
  function itself frees nothing of the parameter either. Three limits:
  - only a hand-over to unread code counts. A parameter *stored* somewhere
    (a reassigned parameter, a struct the pass does not track) gets a
    second name, and the function still has to own it;
  - a lambda or a method is called through a type, which cannot say "may
    be kept": those are refused as before, and so is a function that may
    keep a parameter when it is used as a value;
  - a function that may keep a parameter and also discards elements of it
    frees none of them itself, but its callers are refused (the summary
    does not tell the two apart).

  Summaries only grow from round to round, so a fact one function took
  from a callee that a later round found unchecked ("it takes this argument
  over") used to stay. When the rounds turn up unchecked functions, the
  facts the checked ones hold are now cleared and the rounds run again.
  Probes `n133` to `n143`.
- **A lambda that captures is a value with one owner**, like a vector. A
  named function and a lambda that captures nothing are constants: any
  number of places may hold one. So a `(Vec (fn ...))` or a
  `(MutableMap K (fn ...))` frees its lambdas with itself and when it
  discards one, and the rules above do the rest: one lambda cannot go into
  two containers, a lambda read out of a container is a view of it, a
  function that stores its function-typed parameter owns that parameter.
  Two things are particular to function values:
  - *calling one is a read of it*, so a lambda called out of a container
    must still be there: calling one out of a global container is refused
    when the call may change a global container (it could discard the
    lambda while it runs), and likewise out of a local one a lambda may
    change;
  - *the base compiler writes the free of a let-bound lambda, and this
    pass says whether it may*. The base compiler already frees a let-bound
    lambda it can see never leaves its scope; it knows what a lambda's
    captured data needs released and where the early exits are. Its own
    escape judgement is replaced by this pass's answer where the pass has
    one: a lambda moved into another owner is not freed by its scope, and a
    lambda still owned at the end of its scope -- only called, or lent to
    functions that are done with it when they return -- is. A lambda read
    any other way (as a plain value, given up) is left to the base
    compiler's judgement, as before;
  - *a lambda bound to a name borrows what it captures while it stays
    there*. "Stays there" is the same answer as above: never moved, given
    up, captured by another lambda or read as a plain value. At the end of
    the lambda's scope each local it captured is its owner's again and is
    freed like any other; a parameter it captured was only borrowed, so
    the function does not have to own it. Until then the captured local
    cannot be moved or have a field moved out, and assigning it does not
    free the value the lambda holds. If the lambda does leave, what it
    captured is given up, as before. A lambda that is not bound to a name
    by a `let` (a struct field, a branch's value, a call's result) still
    pins what it captures;
  - *a function value handed to a parameter typed as a plain word*
    (`^fat next : int`) is given up: a summary says nothing about a word,
    so the callee may keep it;
  - *a function value its callee hands straight back* is the call's value
    and goes where the call's value goes: stored, it is a lambda stored,
    and what it captured must outlive the scope.
- **A lambda that leaves its scope takes the container it captures.**
  `(let [v (vec-new)] (fn [x : int] : int (do (vec-push! v x) (vec-len
  v))))` used to give `v` up: nothing freed it. The lambda's captured data
  owns it now and frees it when the lambda is freed (the base emitter's
  hook for this, `Closure.owned_capture_mask`), when the lambda is the only
  thing left that can reach it: `v` is a `let`-bound local of a concrete
  container type and the lambda is made once per `v` (no loop or `defer`
  between them); nothing names `v`, or a local that views it, after the
  lambda; no operand evaluated beside the lambda reads `v`; no lambda bound
  to a name borrowed it and no `defer` reads it; and the lambda's body
  makes no lambda that captures `v` again. Otherwise `v` is given up as
  before. Only a lambda not bound to a name by `let`: that one borrows.
- **A program that can start a thread keeps what a global lets go of.** A
  program that defines anything from stdlib `thread`, `threadpool`,
  `future`, `taskgroup`, `session` or `httpd` (the base compiler's own test)
  frees neither the value a `set!` of a plain `^mut` global replaces nor an
  element discarded by a container that is not a local owner or a
  `^thread-local` global named outright. Another thread may be reading it.
- **A global that keeps what a `set!` replaces says so.** A reassigned
  global whose old value may still be in use keeps it: the value leaks, and
  the compiler warns, once per global (`TUR-W0725`; in a program that can
  start a thread, the existing `TUR-W0721`). The cases:
  - *a function value*: it may be the one running when the `set!` happens,
    and a copy of it may be held anywhere;
  - *a sum that boxes a plain struct* (`(Option Pos)`), alone or as a field
    of the global struct: plain copies share the box;
  - *a type no free is built for* (a sum that holds a function value, a
    struct that nests a struct with a counted handle beside its container, a
    user sum with two owning fields in one constructor);
  - *a `set!` of one field*, `(set! (.sel g) v)`, that a field store does
    not free (see the next rule): a field of a field, or a field whose type
    is any of the above;
  - *a `set!` inside a form the pass does not rewrite* (`unsafe`).
- **A call's value may view two fresh arguments.** `(unwrap-or (maybe) (dflt))`
  is the first one's payload or the second. A view names one temporary, so
  the second is recorded against the first: whoever binds the first to read
  the value binds the second after it, and frees both where it frees one.
  Before this the second was given up and never freed, with nothing said.
  With two such arguments the value is no longer "exactly one part of the
  first", so it cannot move a field out of it.
- **A `match` that takes a lambda out of a heap node frees it.** The base
  compiler frees nothing a node holds, so the binder is this pass's to free
  at the end of the arm (unless the arm handed it on). A by-value sum's
  lambda is still left to the base compiler, which frees the lambdas of a
  fresh by-value sum local itself.
- **The base compiler still frees a payload box behind a temporary.** It
  frees the box an `Option` or `Result` keeps a struct in only when the value
  comes straight from a call. This pass binds a fresh argument ahead of the
  call that reads it, which put a `let` between the two; the emitter now
  reads through that `let` (`emit_unhoist_osig_temps`, as it already did for
  the existing implementation's).
- **A lambda that leaves its function can own a parameter the function
  consumes.** `(defn make-sum [xs : (Vec int)] (fn [x] (+ x (vec-len xs))))`
  consumes `xs` (the lambda keeps it). The lambda's captured data could
  already own a local container only it can reach; the check never accepted
  a parameter, so `xs` was given up and never freed. It does now, under the
  same conditions as a local (probe `n110`).
- **A container a lambda's captured data takes has moved.** It used to be
  marked "captured, never freed here" for the whole function, so on a path
  that made no such lambda -- the other branch of an `if` -- the function
  still held the container and nobody freed it. Nothing reported that. It is
  now a move like any other: the join frees it on the paths that kept it.
- **A lambda a call handed back is freed where its scope ends, when the pass
  can vouch for the callee.** The base compiler frees a let-bound lambda that
  came from a call only when it can show the callee always returns a fresh
  one. The pass adds one case: the callee is a function it checked whose
  every value is a lambda written there -- one whose free releases its box
  and what this pass gave its captured data, nothing else -- or the constant
  box of a lambda that captures nothing, whose free does nothing
  (`osig_ret_lambda_ok`; probe `n110`).

  The first version of this rule was unsound, and the whole-suite run under
  ASan caught it (run 22). It let the caller free any lambda a call handed
  back that the pass called owned. Freeing a lambda runs the free the base
  compiler wrote for its captured data, and that releases a counted capture,
  a `^fat` function-value capture and a capture with a Drop instance. The
  library's `comp` hands back `(fn [x] (g (f x)))`, whose free releases `f`
  and `g`; `(twice addb)` freed the caller's `addb` twice more
  (`stdlib-arrow-generic-entails-category`). Neither the probes nor the 304
  owned fixtures have that shape. The rule above is the narrowed one; the
  shape is probe `n111`, which must leak and not crash. A lambda that comes
  back out of a container (`mutmap-take!`) or through a function the pass
  cannot vouch for is left to the base compiler, as before.

  A global that holds a container, or a struct of containers, is still
  freed on reassignment and gives no warning: a container has one owner,
  and a view of a global may not be used after the global is assigned. The
  existing implementation frees the first two cases by counting at run
  time who is inside a use of the global; this pass has no counterpart and
  does not refuse the programs either.
- **A field store into a global struct frees what the field held.**
  `(set! (.items bag) v)` is an assignment of that part of the global, when
  the receiver is the global itself (not a field of a field) and the
  field's value has one owner: a container, a sum or a struct of
  containers; not a function value, not anything that can reach one, not a
  sum that boxes a plain struct. The rules are the whole-global `set!`'s:
  the global is an owner while the new value is computed, so the new value
  may take the old one over (`(set! (.items bag) (grow (. bag items)))`),
  and may take nothing else of the global (refused: two fields would own
  one container); every view of a global ends at the store, in this
  function and in each caller, through the callee's "assigns a global"
  fact; and a program that can start a thread keeps the old value
  (`TUR-W0721`) unless the global is `^thread-local`.
- **A `^thread-local` global's last value is freed when its thread ends.**
  Each thread has its own copy of such a global, and the copy a thread
  leaves behind has no later `set!` to free it. The base compiler already
  runs a block at thread exit; under this flag the block also frees, for a
  `^mut ^thread-local` global, a container, an optional container, and each
  container (or optional container) field of a by-value struct, nested
  structs included, that is not behind a box. It is sound for the same
  reason the `set!` free is: such a value has one owner, so nothing a
  thread-local global holds at exit is held anywhere else (storing it in a
  shared global, or a shared global's value in it, is refused: probes `n86`
  and `n87`). Not freed at exit, and so still a leak per thread: function
  values, counted handles, sums that box a struct, and sums of containers
  other than `Option`. The main thread's copy is a global's last value at
  program exit, which is not freed either way. Since run 34 a global whose
  last value a thread exit does not free says so, once, in a program that
  can start a thread (`TUR-W0728`; probes `n263`, and `n264` for a
  container global that must not warn).
  **Run 40** frees the rest the way a `set!` does. For each such global the
  block above does not cover, the pass builds a function, `__osig_tlx_N`,
  whose body is the free a `set!` of the global builds -- sums, structs,
  the lambdas they hold (`tl_exit_build`) -- and the emitted block free
  calls it when the global was set on that thread, with the block put back
  as the thread's for the call (POSIX clears it before a key's destructor
  runs, and the global is read through its accessor). Nothing runs on the
  thread then, so the only question is whether a part of the value is held
  elsewhere: a global the pass keeps (`gkept`: stored in another global,
  handed to inline C, captured by a lambda that may outlive it) is not
  freed. Still lost with the thread, and still `TUR-W0728`: a plain copy
  that shares a box (`(Option Pos)`, a struct holding one), a counted
  handle, and a struct holding a lambda stored inside another struct or a
  sum ([owned-sig-global-lambda-shapes-leak](../reported/owned-sig-global-lambda-shapes-leak.md)).
  Probes `n339` to `n346`: a copy into a shared global, a lambda read out
  into one, a view captured by a lambda in one, a vector pushed into a
  shared vector, a vector handed to inline C -- each refused or kept.
  Run 40 also frees the lambda of a generic sum, `(Bag int)` with a
  `(fn [A] A)` field: the sum's list free took its containers and left the
  lambda, silently (probe `n347`).
- **An owner live across a `perform` is freed when no continuation can run
  twice.** What follows a `perform` (or a call to a function that may
  perform) is a continuation, and a free placed there runs once per resume.
  The pass used to free nothing that was live at such a point, in every
  program. It now asks what the effect backend asks before it keeps a
  colored body's frees (`cps_color_program`): is this a whole-program
  compile with no `^multishot` or resumable-payload handler case, no
  cloneable or serializable capture and no `call/cc`? Then every
  continuation runs once or never, and owners are freed as anywhere else
  (probes `n91`, `n96`). Otherwise they are pinned as before (probe `n93`:
  a handler that resumes twice, no double free), and since run 34 each
  pinned name is said once (`TUR-W0727`; probe `n261`).
- **A lambda taken out of a container is freed by its new holder** (run
  34). `vec-pop!`, `vec-remove!`, `vec-replace!` and `mutmap-take!` hand the
  element's ownership out; the container owned the lambda and would have
  freed it with the same free. So a lambda bound from such a call, or from
  a function whose every value is such a call, is freed where its scope
  ends, as a lambda a vouched-for function hands back is. The base
  compiler writes the free, as for any let-bound lambda. A popped lambda
  composed from two the caller keeps using frees only the composition
  (probe `n250`); one handed on (pushed elsewhere, stored in a global,
  handed to a function that keeps it) is not freed here (`n251`, `n252`,
  `n257`). A generic wrapper around a take is not vouched for and leaks as
  before (`n255`). Probes `n250` to `n261`.
- **A loop called only by its name is a known callee** (run 35). A
  `letrec` or named-`let` lambda that is never read as a value -- not bound
  to another name, passed, returned, stored or captured by another lambda
  -- is checked as the function it was lifted to, with the convention of a
  top-level function, and each call uses its summary. That is sound because
  every call is in sight: nothing reaches the loop through its type. One
  that captures nothing is the file-scope function `elab_letrec` already
  calls directly. One that captures is its closure's lifted function, whose
  environment is its first parameter (its parameter i + 1 is the call's
  argument i). Its captures are read through the environment in place, so
  a loop that captures a counted, `^fat`, `^mut`, function or Drop value,
  or whose inline C touches the environment, stays a lambda. Over a
  container it captured, a loop may only read: one the rounds find handing
  part of it on, freeing or discarding part of it, or returning a view of
  it (but see "A loop may hand back" below) stays a lambda, and the rounds start over without anything its callers
  took from it (that only goes one way). Each call reads the captures, so
  a call after one was moved, or after the container a captured view
  points into dropped a part, is refused (probes `n285`, `n286`); a free a
  capture would see goes after the entry call, not before it (`n287`). A
  loop passed or aliased as a value is refused as before (`n266`, `n276`).
  Probes `n265` to `n292`.
- **A method may own a parameter of its class's type parameter** (run 36).
  An instance method that hands on a parameter whose whole type is the
  class's type parameter (`pure`'s `x`, stored in the `some` it builds)
  owns it, in the library's instances as in the program's, and every call
  hands it over (`class_own`). Where such a method does not hand it on, it
  cannot free it: a value of unknown type has no free. That path leaks,
  and in the program's own instances `TUR-W0729` says so, once per
  parameter (probe `n296`). Borrowing instead would not be safe, because
  what the method hands the value to may keep it. A call that names an
  instance method directly, with no dictionary (`pure` chosen by the type
  it must give), is summarised from that method's body; before, it was
  read as unread C (hole 23). A `defopaque` applied to any type is a plain
  word, its type parameters phantom. Dictionary-passing clones share their
  original's body, so after the rewrite each clone is pointed at what the
  original's body became. Probes `n293` to `n303`.
- **A reassigned global frees the lambdas its old value held** (run 37).
  A `set!` of a global whose value is a sum of a lambda, an
  `(Option (fn ...))` or `(Result (fn ...) E)`, or a by-value struct that
  holds one, frees the old value: the free built from a type's structure
  takes a lambda as one more part, freed through `tur_closure_drop`
  (`osig_set_fn_leaf`, on only for a global's replaced value; a local's
  lambdas are still the base compiler's). That is done only when no lambda
  the global held can be running at the `set!`: no lambda, nor anything it
  calls by name (nor, once any of them calls through a function value or a
  dictionary, any lambda, method or function used as a value) assigns that
  global (`gset_collect`); nothing performs (a handler could); and another
  thread cannot hold it, or the global is `^thread-local`. Otherwise the
  old value is kept and `TUR-W0725` says so, as before. A copy read out of
  the global is a view of it: used after a `set!` may have run, it is
  refused (`n306`, `n307`, `n312`, `n314`); handed on, the global is kept
  (`n308`, `n319`), including into a lambda that may outlive it (hole 24).
  Probes `n304` to `n320`; hole 25 is `n321`. Run 38 made a `set!` of
  one field of a global struct free the lambdas the field held, under the
  same rule (`EX_SET_FIELD`, `lamf`): probes `n322` to `n331`, where a
  lambda in the field that replaces the field, the field's old value read
  out or handed on before the store, and a call through a function value
  all keep or refuse. Run 41 applied the rule to a global whose type is a
  bare function value, `(def ^mut h : (fn [int] int) ...)`, which every
  `set!` used to keep (`fn_bind` in the whole-global branch of `EX_SET`):
  the old value is freed through `tur_closure_drop` (`mk_drop_x`, under
  `bare_fn_global_free_ok`), and `gkeep` no longer passes over a
  function-typed global, so a copy handed on keeps it. Probes `n348` to
  `n361`: a copy used after the `set!`, stored in a vector, another global,
  a struct or an Option, captured by a lambda, wrapped by the new value,
  passed to a call that reassigns the global -- each refused or kept.
  Writing them found a base-compiler bug with no flag on: a `let` bound to
  a `^mut` global of function type was a second name for the global
  (`source_binding`), so `(let [f h] (set! h g) (f 1))` called `g`. Fixed
  (`tests/fixtures/let-alias-of-mut-global-fn`); two more of the family are
  open,
  [mut-global-fn-passed-to-fn-param-read-at-call](../reported/mut-global-fn-passed-to-fn-param-read-at-call.md)
  and
  [letrec-binding-mut-global-fn-emits-undeclared-name](../reported/letrec-binding-mut-global-fn-emits-undeclared-name.md).
  What it still keeps:
  [owned-sig-global-lambda-shapes-leak](../reported/owned-sig-global-lambda-shapes-leak.md).
- **A field of a field of a fresh struct moves out.** One field of a fresh
  struct already moved out with the rest freed, `(.tag (mk))`. A field of
  a field, `(.zs (.inn (mk)))`, where an owner is wanted (returned, bound
  by a `let`, stored) is that rule once per level: the struct is bound and
  gives up its part, the part is bound and gives up its field, and each
  frees what it has left. Before, the value was taken for a view of
  nobody, and the whole struct leaked (returned) or the program was
  refused (stored). Only when every read on the way is a field of a
  by-value struct, and each part read through is held inline: a part
  behind a box (a struct that holds a lambda) leaves the struct whole, and
  it leaks as before (probes `n97`, `n98`). This is fresh structs only; a
  field of a field of a named local is still a view.
- **An `if` with one arm frees what the arm discards.** `(when c (vec-pop!
  vv))` is `(if c (do ...))`: the `if` yields nothing, so nobody downstream
  owns the arm's value. A fresh value there is bound and freed inside the
  arm, as a `do` frees one it discards (it leaked before; probe `n88`). An
  `if` with two arms is unchanged: its arms have one type, and whoever
  reads the `if` owns the value.
- **A `match` that takes the payload out of a heap node frees the node.**
  A `defdata` whose constructors hold containers,
  `(defdata Q (QA (Vec int)) (QB int))`, is a malloc'd node. When an arm's
  binders take what the node held (`(QA xs) xs`), the node is freed after
  the arm. This was already the rule for a list or a tree; a plain sum of
  containers was classed with `Option` and `Result`, which have no node,
  so its node leaked on every take (probes `n89`, `n90`).
- **A `set!` frees the box of the value it replaces.** An `Option` or a
  `Result` keeps a struct of containers, `(Option Game)`, in a box of its
  own. The base compiler frees that box for the value a local ends its
  scope with, so the borrowed free of such a sum leaves it alone -- and the
  value a `set!` replaced lost its containers and kept its box. The free
  written at a `set!` now takes the box too: for a global of such a sum, a
  global struct with one as a field, and a `^mut` local of such a sum. For
  that local the free at the end of its scope takes the last box as well:
  once a `set!` of it stores through this pass's hidden local, the base
  compiler frees no box of it at all (it asks for every stored value to be
  a fresh constructor). A struct *local* with such a field is not covered.
- **A struct that holds a lambda frees it.** A by-value struct's lambda
  fields are freed with the struct, field by field, like its container
  fields: at the end of its scope, on an early return, in the function that
  owns it as a parameter, and not for a field that was moved out. The free
  is the one every lambda's goes through (`tur_closure_drop`, which does
  nothing for a named function). The base compiler frees the lambda fields
  of some struct locals itself, at the end of their scope; it decides which
  after this pass has run, so the pass takes the structs it frees back out
  of that decision (`elab_ownsig_finish`).
- **A type no shape list names gets a free built from its structure.** The
  frees above are borrowed from the existing implementation, which builds
  one per shape it knows: a container, an optional container, a struct of
  those, a sum of those. A type put together another way was tracked and
  never freed: a sum that boxes a struct of containers beside a container
  (`(defdata Scene (Play Game (Vec int)) (Idle))`), a `Result` with a
  container on one side and a struct on the other, a generic holder
  (`(Hold Game)`), a struct with one of those as a field. For such a type
  the free is now written by walking the type: a container is freed as a
  container; a struct, field by field; a sum, by a `match` with one arm
  per constructor that frees each payload and then releases whatever box
  that payload sat in (a node boxes every struct it holds; an `Option` or
  `Result` boxes a struct payload; a generic sum boxes a struct wider than
  a word), and then the node itself. It is used only where no shape list
  claims the type, so no free that was built before changes. It stops, and
  the type stays unfreed as before, at: a lambda, a type variable, a
  counted handle, a `^heap` or recursive type, a user `^copy` type, a
  by-value sum held inside another sum's constructor, and anything nested
  deeper than six levels. A payload taken out of such a sum by a `match`
  is a view (refused if it escapes; probes `n145`, `n146`, `n154`), so
  these values move only whole. Probes `n144` to `n163`. The generator is
  `osig_sclass` / `osig_sfree` in `elab_owned.c`'s export block (about 270
  lines); it writes Turmeric forms, not C, so the emitter's own frees see
  the same program they always did.
- **A lambda with two holders is never freed, and the program is told.** A
  lambda has one owner, and handing it to something that keeps it moves
  it. Using the name again -- calling it, handing it on a second time, in a
  loop, on another branch -- was refused ("used after it was moved"). There
  is no rewrite to ask for there: a function type cannot say "shared", and
  the base language has no counted lambda. So the program is accepted. The
  lambda is marked never-freed right after the `let` that binds it (its
  header is replaced by one that does nothing, so every holder's free of it
  is a no-op), it and what it captured leak, and `TUR-W0726` says so once
  per name. Its moves stay moves: what it captured is given up as for any
  lambda that left its scope. Only a name a `let` binds to a function value
  held as one handle; a function-typed parameter, a `match` binder, a
  reassignable (`^mut`) name and a struct that holds a lambda are refused
  as before. A lambda so marked never counts as having stayed in its scope,
  whatever a loop or a join restores its state to: what it captured is
  given up, and the base compiler is told not to free it. This is the same
  answer as for a reassigned global (keep, warn), extended on my own
  judgement to a place the decision did not name; making it a refusal again
  is one line (`share_fn` returning false). Since run 29 a `^fat` function
  parameter is covered too: it arrives as a box handle with the same
  header, the mark is written where the function starts (before anything
  can hand it on), and the function's own free of it is then a no-op.
  Probes `n181` (refused before) and `n194` to `n199`; `n200` is the plain
  parameter, still refused. Probes `n2`, `n7`, `n12`, `n20`
  (refused before, by this rule's absence), `n165` to `n176` and `n182` to
  `n187`.
- **A plain function handed to a parameter the callee takes over travels in
  a box.** See hole 21.
- **What a spawn captures of a function-typed parameter "may be kept".**
  `(async f)` is elaborated as `(async (fn [] (f)))`: a lambda, written as
  the operand, that captures `f`. Whether the spawn keeps that lambda (a
  body that parks is resumed later) or has run it to the end (a settled
  body) is the backend's choice, made at emission. So a function-typed
  parameter such a lambda captures is not taken over: the function "may
  keep" it, as if it were handed to code the pass has not read, and a
  function that hands a function value to a parameter its callee may keep
  may keep it too (as a container already did). The caller then gives its
  lambda up -- the pass never frees it -- and the base compiler's rule for
  a settled spawn (`emit_param_spawn_settled_nonretain`) decides whether
  its scope frees it, as it does with the flag off. Taking it over left
  nobody to free it (run 27). Not for a spawn on its own thread, and not
  for a container a spawned lambda captures (which the lambda's data takes
  and frees, as before). Probes `n188` to `n193`.
- **A type variable every call fills with a machine word is plain.** A
  generic function (one whose signature has a type variable) that would be
  refused over a value whose type is a bare type variable is checked again
  with its type variables treated as owning nothing -- its containers of
  `A` are still owned and freed -- provided every call to it binds each
  type variable to `int`, `float`, `bool`, `nil` or a sized integer or
  float (a caller's own type variable counts when that caller is plain
  too). One call that binds a string, a struct, a container, a lambda or
  anything else; a use of the function as a value; a call from code the
  pass has not read; a lambda, method or function whose address is taken:
  any of these makes the function unchecked, as before. A function with a
  typeclass constraint is left out: its dictionary-passing copies share its
  body and are emitted under other names, and the first run of this rule
  broke the build of two such fixtures (see run 30). Not "a type
  `tracked` says owns nothing": a string or a struct of ints owns nothing as
  a local, but a vector's drop frees its string elements, so a copier of
  `A`s between two vectors would have given the string two owners (the
  first version of this rule did, under ASan: probe `n202`). Each
  instantiation is emitted from the one rewritten body, so the body holds
  only frees that are right for a word. Probes `n201` to `n206`.
- **A partial application of a generic function hands back a word when
  its call does.** `(vec-get v)` is typed from `vec-get`'s signature, so
  the lambda's value was a bare type variable and the lambda was refused
  ("a lambda's value must be owned"). The type variable is now bound from
  the arguments it captured (`lam_ret_word`): when it is a machine word
  (as for the plain-type-variable rule), the lambda hands back nothing a
  view could reach. A string or a container element is still refused
  (probe `n212`). The capture's own type is the base compiler's to fix:
  [generic-partial-application-result-typed-int](../reported/generic-partial-application-result-typed-int.md).
- **A captured `^mut` cell owns its container** (leak A of
  [owned-sig-mut-cell-leak-investigation](owned-sig-mut-cell-leak-investigation.md)).
  A `^mut` local a lambda captures lives in a `TurMutCell`; the pass gave
  its first value up to the cell's constructor and freed none of them. The
  cell now owns what it holds -- each `set!` frees the container it
  replaces and the cell's free drops the last one, both done by the
  emitter from the verdict on the cell's binding (`owned_cell_dropw`,
  `owned_cell_desc`, which `owned-containers` already sets) -- when no view
  of a value it held can outlive the next write: its elements own nothing;
  its first value and every value a `set!` stores is fresh (a call the
  summaries say hands back an owned value, or a `let`, `do` or `if` whose
  value is one -- `vec-of` is a `let` that fills a local in place and hands
  it back); each read of it is an argument a static call lends (not taken
  over, not kept) and whose own value owns nothing, beside no argument
  that can write the cell; and each lambda over it is bound by the `let`
  (or is a literal argument) and is only called, there or by a callee that
  does not keep it. A read aliased by a `let`, a lambda that escapes, is
  stored, or sits inside another lambda, a callee that hands a read back,
  a container of containers: each leaves the cell as before (it leaks, or
  is refused for another reason). `owned-containers`' `ov_cell_own`, with
  this pass's summaries in place of its callee facts. Probes `n214` to
  `n236`; `n35` changed from leak to clean.
- **A named function handed straight to a parameter its callee only calls
  is linked to it** (run 44; item 4's first slice, option (d) of
  [owned-sig-function-type-ownership-investigation](owned-sig-function-type-ownership-investigation.md),
  one hop). When a callee's body does nothing with a function-typed
  parameter but call it -- it does not pass it on, capture it, store it or
  assign it -- a call through it reaches exactly the functions its callers
  hand it. Each named function written as such an argument (through a
  poly-wrap or fat conversion) is linked to the parameter (`OPLink`);
  anything else written there (a lambda, a local, a parameter passed on)
  is a lender, which reads its arguments. At a call through the parameter
  the linked functions are joined argument by argument: if every one takes
  the argument over, the call hands it over (moved, as to a known callee
  that consumes it); if every one may keep it, the call gives it up and
  never frees it, as a direct call to such a function does; if every one
  only reads it, the call lends it. Arguments and parameters line up from
  the right, so the dictionaries a call through a constrained rank-2
  parameter passes first map to nothing (they must not be tracked or
  function values). A function used as a value that consumes or may keep a
  parameter is then refused only when some use of it is not a link, or the
  functions at one of its links disagree on an argument, or the link cannot
  be trusted: its callee is itself used as a value, is a method, a lambda
  or opaque, or one of its calls through the parameter cannot use the joined
  summary (an argument the head takes as a plain word). Such a call lends,
  so a function that takes the argument over there would double-free it;
  that is why the link then refuses. What it does not cover yet: lambdas
  (a lambda reaching a linked parameter is a lender, so a consuming lambda
  stays refused), a callee that passes the parameter on (`cata`'s recursion
  in the four `hkt-cata-*` fixtures), and values that travel through a
  record, a returned closure or a partial application. A function whose
  value is a view is refused as before (P4). Probes `n369` to `n380`; with
  the join forced to "reads", five of them turn UNSOUND.
- **A parameter handed back to its own function, at its own position, keeps
  its link** (run 45; `cata`'s recursion). `(cata alg c)` inside `cata`
  hands `alg` the same functions that reach it already, so it adds nothing
  to the link and is no lender. It may be written inside a lambda when the
  lambda does nothing else with it: a call through it there is refused (the
  lambda may run after the call is over, and that call would not be
  linked). Handing it to another position, or to another function, still
  breaks the link. Probes `n383` to `n387`; with a lambda allowed to call
  it, `n386` turns UNSOUND.
- **A cast of a fresh call holds the value** (run 45). A cast, or a
  compiler bit cast, from a plain word to a tracked type, applied to a call
  (through the `let`s a lifted lambda argument is bound by) whose summary
  says its value is owned -- a dictionary method every instance of which
  builds its result, `(:: (fmap ...) (ExprF B))` -- reads as an owned value,
  where it used to make the function opaque. During the rounds a value not
  seen yet (a recursive call) counts; the last round asks for owned. Any
  other such cast still makes the function opaque, now with a trace line
  (`opaque-because ... a cast makes a tracked value out of a word`).
  Probes `n381`, `n382`, `n389`; with every such cast read as owned, `n381`
  turns UNSOUND.
- **A dictionary call whose instance calls a function it is handed** reads
  what that function does off the call's function arguments, as a direct
  call does, instead of counting as unknown. Probe `n388`; with the check
  removed it turns UNSOUND.
- **A compiler `letrec` of one lambda that does not name itself** (a lifted
  lambda argument) is walked as a `let`, and a let-bound lambda borrows a
  function-typed parameter it captures until it is seen to leave, as it
  borrows a container (run 45).
- **An opaque handle held in a sum beside a container is a word** (run 46).
  `(Result (Vec cstr) IoError)` used to read as owning nothing: the type
  classifier the pass shares with `--enable=owned-containers`
  (`ov_csum_def`, `ov_csum_local_type`) takes a sum's field only as a
  scalar, an owner or a plain struct, and a `defopaque` handle is none of
  them, so the vector a `match` took out of an inline-C `Result` was
  nobody's, and handing it to `fs/paths-free` was refused. It hid until a
  program loaded `stdlib/fs.tur` itself (without the load `IoError` was an
  unknown name, read as a type variable). Under owned-sig only
  (`ov_osig_opaque_word`) such a field is a word: the pass tracks no
  opaque value anyway, so the sum's free takes the container and leaves
  the handle to whoever freed it before. Probes `n391`, `n392`; with the
  rule off, `n391` leaks.
- **No temporary is made for a value whose type has no free** (`(ExprF B)`
  with `B` a type variable): it freed nothing, and it took a call out of
  tail position, which made the base compiler build a CPS variant that
  leaked more (run 45; found as 160 B more in
  `hkt-cata-wide-byvalue-carrier` before it was added).
- The base compiler's own "free this fresh box after its reader" mark comes
  off any value this pass takes over (two owners otherwise).
- **A lambda may keep its `^fat` function parameter** (runs 47 and 48; the
  signal-function shape, `(fn [^fat sig : (fn [float] float)] (fn [t] (sig t)))`).
  It used to be refused: a lambda is called through a function type, which
  cannot say "takes over". The parameter arrives as a box with a header, so
  the lambda marks it never freed where it starts (the two-holders mark of
  run 27), and warns `TUR-W0726` once per parameter: the lambda passed for
  it, and what that captured, leak. A captureless lambda is lifted to a
  plain function and gets the same rule. Two more rules make it sound:
  - **A plain function parameter** (a {code, data} pair with no header)
    handed to a callee that may keep it -- one nobody here has read, or a
    known one whose summary says "may keep" -- is given up by its holder:
    the box minted over the pair for a `^fat` slot is marked, but the data
    it points at is the caller's, and the mark does not reach it. The
    caller's summary says "may keep" for that parameter, so its own caller
    gives the value up. Probe `n393` was a heap-use-after-free under ASan
    before this rule; with it removed, `n393` and `n398` turn UNSOUND.
  - **In a lambda**, which cannot give a captured plain parameter up, that
    is refused (`n397`). **In an instance method** it is taken as written
    `^own` there (the run-19 rule), so its callers hand the lambda over
    (`n400`, `n401`); refusing it there, as run 47 did, refused two fixtures
    run 46 accepted.
  Skipping the mark where the lambda starts turns `n394`, `n395` and
  `n399` UNSOUND.
- **A `match` may take a lambda out of a sum this pass has no free for**
  (runs 49 and 50): a sum whose payload is a lambda, or a struct of one
  (`(Option (fn [int] int))`, `(Option Handler)`), is neither of the sum
  kinds the take reads (`osig_type_unboxed_sum`, `osig_type_boxed_sum`), so
  a match over a local of one never took from it, and an arm that needed
  to own its payload -- to hand it back, store it, rebuild it -- was
  refused. Nobody frees such a sum, so a match whose arms need it now
  takes the payload and leaves the node unfreed, as it was; the scrutinee
  is spent after, as for any take. A taken struct is an owner, so its
  lambda is freed (probe `n406`: 0 B leaked, 48 B flag off). Not a fresh
  scrutinee whose arms need no take, and not in the library: there it made
  `st-length` and `st-take` checked, with summaries that consume their
  stream, and `logic-unify-basic` and `hkt-stdlib-logic-instances`, which
  read one twice, were refused (run 49). Probes `n402` to `n408`; with the
  scrutinee not marked spent, `n407` and `n408` (the taken lambda stored
  in a global, freed by its next `set!`, the sum read after) are
  heap-use-after-frees.
- **A lambda's type variables are its host's** (runs 51 and 52). A lambda
  records the function its body sits in (`scan_body`; a captureless lambda,
  lifted to a file-scope function, gets the function that names it). When
  the host is checked with its type variables plain -- every call binds
  them to numbers (`tv_call_plain`) -- so is the lambda, and a refusal over
  a value of one inside the lambda makes the host plain, as one in the host
  would. A host found opaque later takes its lambdas' plainness with it
  (the rounds restart). Probes `n412` (accepted, leaking what flag off
  leaks) and `n413` (one call binds the variable to a vector: refused);
  with the link off, `n412` is refused. One ordinary fixture moved,
  `generic-lambda-in-record-field-float`; most lambdas of this shape have
  hosts this cannot read as plain (see "Function types" under "What the
  refusals are").
- **A refusal over a lambda's own parameter of a type variable is
  reported** (hole 27), not turned into an unchecked lambda.
- **A box around a parameter that a call's head is, is owned** (run 53).
  `((if c f (fn [x] ...)) 10)`: the base compiler boxes the parameter arm
  for the call (EX_POLY_TO_FAT), a fresh box that frees only itself, and
  drops the head after the one call. The pass read the box as a view of
  `f`, so the join with the lambda was "owned on one path and borrowed on
  another". A box in a tail of a call's head -- or of the `__call_head`
  binding the elaborator binds the head to -- around a view of a parameter
  of this function is now owned. Bound to any other name, stored or
  returned, it is still a view (probe `n418`). Probes `n415` to `n419`;
  with the rule off, `n415` and `n416` are refused.
- **A loop may hand back the one variable it captured** (run 55). A loop
  whose value, on every path that gives one, views the same captured
  variable is still a loop. Its summary names the variable and says whether
  the value is the whole of it or a part, and a call reads as that variable
  does where the call is made: a view of its owner, which can move out as
  the function's value (`n420`), or of what the variable itself views
  (`n433`). One of two captures, a capture beside a fresh value, or a
  capture beside a parameter still makes the loop a lambda (`n424`, `n432`,
  `n443`), and so do two loops that call each other, since each captures
  the other, a function value (`n441`: a limit, not a hazard). Probes
  `n420` to `n443`, and `n283`, which this rule turned from refused to
  clean.
- **An inner scope may hand out a part of its own local** (run 56).
  `(let [h (let [o (T2 f g)] (match o (T2 a b) b ...))] ...)`: the inner
  `let` was asked only for something to borrow, so the part was "the value of
  a scope views a local that ends with it", though the same body as a
  function's value moved it out. When such a scope's value is a `match` on
  one of its own locals (or on a field of one), borrowing it would be
  refused and owning it would not, it is walked as an owner. Both are tried
  first, on a dry walk. In the program's own functions only (`n444` to
  `n448`).
- **A `match` may take a field out of a struct the function owns** (run 56).
  `(match (.o s) (Some v) v ...)`: the field moves out, as it does when read
  as a value, and is then matched as a fresh sum; the rest of the struct is
  freed (`n449`, `n451`, `n452`), and the field may not be read again
  (`n450`, `n453`, `n454`). Since run 57 a struct
  holding a sum of lambdas is one too.
- **A local frees the lambdas it owns** (runs 57, 58). A local sum or struct
  holding a lambda (`(W (some (mk k v)) 3)`) frees it with the rest of the
  value, by its structure, and a let-bound lambda is freed where its scope
  ends whatever expression handed it over: a `match` payload, a struct's
  field, a call. The base compiler freed one only when it was written in
  place, so one a call made was freed by nobody, and nothing said so. The
  free goes through the lambda's header, which knows what its captured data
  needs released; a lambda with a second holder is marked never-freed, so
  releasing it there does nothing. This replaces the narrower rule above
  ("when the pass can vouch for the callee") in the program's own functions;
  the `comp` shape that made its first version unsound is hole 29. The
  emitter is told not to free the same lambdas (`Binding.osig_frees_fns`).
  Not in the library, in a function that performs, or for a `^mut` local
  (`n455` to `n469`).
- **A branch frees the lambda another branch handed on** (run 58). `(if c h
  id1)`: the base compiler freed `h` on neither path (`n474`, `n476` to
  `n483`).
- **What no round has read yet is not nobody's** (run 58). A `match` on the
  value of a function a later round reads (`some`) bound its payload as a
  view of nobody in the first round, and the function's value kept that
  answer. It is now unknown until read (`n475`).
- **Operands keep their order around a bound temporary** (run 59, hole 30).
  A fresh value a callee only reads is bound to a hidden local ahead of the
  call, so it used to run before the operands written before it. Each of
  those that is not order-free (a literal, an immutable local, a lambda
  written in place) is now bound first, in order, to a plain local nothing
  frees: `(f (nx) (mkc))` becomes `(let [s (nx)] (let [t (mkc)] (f s t)))`.
  The same where a `let` binding adopts a temporary found inside its value,
  and through nested calls, operators, field reads and struct literals. A
  value that is discarded or moved out of a temporary at the end of a block
  or branch is bound inside it, not around it. A local handed over is read
  last, so one a later argument assigns is refused. Refused too, on the dry
  walks as well: a function value that is computed before the fresh one, an
  erasing cast over a computed value, a form on the way whose order is not
  followed (`n503` to `n528`).
- **A `perform`'s operands are walked like an operator's** (run 60). A
  `perform` was read without being rewritten, so a fresh value inside its
  operand -- `(perform (Ask (vec-len (vec-of 1 2))))` -- was bound to
  nothing and leaked with no warning, as it does with the flag off. When
  every operand is a word, each is now walked through its slot, and the
  value is bound and freed before the effect is performed (`n530`, `n531`).
  An operand of a tracked type is still read only, and given up.
- **A hidden local is warned of too** (run 60). TUR-W0730 and TUR-W0727
  name the local that is live across the `perform`; a temporary the pass
  bound itself has no name and was skipped, so its leak under a clause
  that does not resume said nothing (finding 12 of the review). The
  warning now gives the line the value is made on, once per line (`n507`,
  `n532`).
- **A global struct with a function field is kept when its lambda may be
  running** (run 60, hole 31). A `set!` of such a global freed the struct
  it replaced, lambda and all, without asking what a global of a plain
  function value or of a sum of one is asked: can a lambda, or what one
  calls, assign this global (`fn_global_free_ok`)? If so the old value is
  kept and TUR-W0725 says so; if not it is freed as before (`n533`,
  `n534`).
- **A parameter the function owns is one no caller frees** (run 61, hole
  32). The base compiler works out, from a function's body, which
  parameters it "keeps nothing of", and reads that answer again when it
  emits each caller: on the effects path a lambda handed to such a slot is
  registered for a free at the handler's exit. The pass can give the
  parameter an owner the base compiler did not see (`(match (Some p) ...)`:
  the `Some` owns `p` and frees it). So when the pass makes a parameter
  owned it clears the base compiler's bit for it, and every reader agrees
  (`n535`).
- **A lambda that captures a function value it does not own borrows it**
  (run 61, hole 33). The base emitter has a lambda's captured data free
  every function handle held in a local that it captured, as if capturing
  moved the handle in. The pass moved it in only where the lambda is its
  one holder. Anywhere else the lambda is now marked as borrowing its
  handles (the mark the base compiler puts on a catch boundary's thunk),
  and the owner frees them. A lambda that owns one handle and borrows
  another is refused: the mark is the whole lambda's. (`n536`, `n537`;
  `n315` now leaks 24 B with its warning, where it was clean because of the
  bug.)
- **A second name for a struct holding a lambda is no second owner, where
  a `perform` is** (run 61, hole 34). In a function that performs, a struct
  whose owned parts are lambdas is left to the base compiler ("Known holes
  and limits"). For `(let [g (ident h)] ...)` the base compiler gives the
  free of the lambda to one of the two names, and for a `^mut` `h` to both.
  The pass knows `g` is the whole of `h`. After the base compiler has
  decided, `g` frees nothing if `h` still does, or if the pass took `h`
  over (`n538`). Since run 62 the pass frees such a struct itself there
  (next but one), so this rule now matters only for a struct that also
  holds a counted value.
- **A named lambda borrows a lambda local it captures** (run 62). `(let
  [f (fn ...)] (let [g (fn [y] (f y))] (g 1)))`: `g` borrows `f` as it
  would a container, and when `g` ends where it was bound, `f` is still
  its scope's. Before, capturing `f` marked it as handed away, so `f` had
  "left its scope" and everything `f` captured was given up: a struct's
  lambda the base compiler frees leaked 24 B with no warning (`n539`).
- **A struct or a sum of lambdas in a function that may perform is the
  pass's to free, unless it also holds a counted value** (run 62). It was
  left to the base compiler there, because a free written after
  `(mx (rc/clone a) 1)` takes the function out of what the effects backend
  lowers: that backend must see each `rc/clone` dropped before the next
  control operator. That is one program in the suite, and the limit covered
  every struct and sum of lambdas in every function that performs. It now
  covers a type that holds an `rc<T>`, a `ref<T>` or a `weak<T>` beside the
  lambda, and nothing else (`n540`; `n541` is what is left).
- **A temporary sum or struct of lambdas is bound and freed** (run 62), as
  a temporary of a type with a free of its own is. The base compiler binds
  a call's value that a `match` reads to a local, so this is for what it
  does not bind: in a unit that declares an effect, a constructor's
  argument is hoisted, and `(match (Some (mk)) ...)` reaches the pass with
  no local for its scrutinee (`n540` case-a).
- **The frees go before a function-valued tail that captures nothing**
  (run 63). `(let [f (match (somef 1) (Some g) inc (None) dbl)] ...)`: the
  scrutinee is freed once the match has its value, so the value was
  carried past the free in a local the pass made. The effect backend
  lowers no local bound to a function value that is no closure box (the
  base compiler rejects `(let [f (let [r inc] r)] ...)` in a function that
  performs), so the function left that backend and the program failed to
  build with the flag. Where every tail of the scope's value is a lambda
  that captures nothing or a function's name, the frees are written before
  it and nothing is carried (`n544`).
- **A local owner that is given up is said: TUR-W0731** (run 64). Where a
  scope ends, each local it still owns is freed. Three kinds are not, and
  nothing else frees them: one that was handed on (`give`), one whose type
  has no free, and one a lambda that left its scope captured. Until run 64
  those leaked with nothing said. Now the hand-over records why, and the
  scope's end says it, once per name, at the place of the hand-over. The
  messages:
  - *stored or handed where the pass frees nothing* (into a struct or sum
    it has no free for, to inline C, to a function it has not read): "leaks
    unless the code it went to frees it", because that code is not read.
  - *a lambda that may outlive it captured it*: the lambda borrows what it
    captures that way and frees none of it.
  - *the value may be it or another value*: two branches that view
    different locals, or a call that hands back either argument. Neither
    is freed. A fresh argument of such a call that nothing binds is said
    by its place ("the value of this argument"), as leaking unless the
    call hands it back and its value is kept by something that frees it;
    not said for a constructor of no fields, which holds nothing.
  - *no free for a value of its type*.
  - *a lambda stored in a global captured it*: "leaks when that global is
    assigned again". One run of the store leaks nothing a leak checker can
    see, since the global's lambda holds the value; the second run frees
    the first lambda and not what it captured (`n546`, and "Run 64").

  A value the program did not name (a `match`'s scrutinee, an argument the
  elaborator bound ahead of its call) is said by its line. A program that
  is refused gets no such warning: they wait for the end of the pass.
  Not said, because nothing leaks: a `^mut` local a lambda captures (its
  cell frees it), a container a global's lambda captured (the lambda owns
  it), a function value a leaving lambda took out of its own `match`
  scrutinee (hole 33: the lambda frees it), a function-typed parameter.
  Not said, though it may leak: a function-valued local that moved (into a
  struct, a spawn, another lambda), a `^mut` local of a type with no free,
  and a fresh value stored straight into a struct the pass does not track;
  see "Known holes and limits". Probes `n545` to `n547`.

## How to reproduce

```sh
cmake --build build -j
bash tools/spike/owned-score.sh                              # no flag
bash tools/spike/owned-score.sh --enable=owned-containers    # the existing work
bash tools/spike/owned-score.sh --enable=owned-sig           # this work
SCORE_OUT=/tmp/out bash tools/spike/owned-score.sh --enable=owned-sig   # keep per-fixture output
SCORE_FILTER='/owned-match-take$' bash tools/spike/owned-score.sh --enable=owned-sig
bash tools/spike/owned-probes.sh                             # 579 programs, each clean, leaking or refused as its first line says (and warning or not, where a `;; warns:` line says)
python3 tools/spike/owned-matrix.py                          # 2,052 programs: every combination of a few shapes, flag on and off under ASan (about 20 minutes)
python3 tools/spike/owned-fuzz.py --n 300 --seed 41 --jobs 4 # generated programs, one seed (about 6 minutes)
bash tools/spike/owned-suite.sh --enable=owned-sig           # the whole suite, flag forced on
bash tools/spike/owned-suite.sh --enable=owned-sig --asan    # the same, every fixture program built with ASan
CMP_OUT=/tmp/cmp bash tools/spike/owned-leak-compare.sh      # leaked bytes, flag on against flag off, every ordinary fixture (about 40 minutes)
bash tools/spike/owned-suite.sh --enable=owned-containers --asan   # the other flag, same tool (step 5)
python3 tools/spike/owned-matrix.py --flag=--enable=owned-containers --flag-on-only   # and the matrices
bash tools/spike/owned-probes.sh --enable=owned-containers | grep UNSOUND   # and the probes: only UNSOUND means anything there
bash tools/spike/owned-ported.sh                             # ten owned programs this flag refuses as written, each with its edit
python3 tools/spike/owned-nest.py                            # compile time of four nested shapes, depth 4 to 16 (step 6)
bash tools/spike/owned-same.sh build/tur-old build/tur tools/spike/probes tests/fixtures   # two builds: same C, same diagnostics?
bash tools/spike/owned-explain.sh                            # the refused and accepted examples of `tur explain TUR-E0724 <topic>` and the guide (step 7)
python3 tools/spike/owned-explain-gen.py                     # write src/compiler/diag_osig.inc from them; --check fails if it is stale
python3 tests/check-osig-reasons.py                          # every refuse() message has a row, a topic, a tested pair (Docs lint)
bash tools/spike/owned-same.sh build/tur-step7 build/tur tools/spike/probes tests/fixtures DIR   # hole 35: 15 of 8,172 differ (build/tur-step7 is the compiler of commit 459ad488)
IGNORE_HELP=1 bash tools/spike/owned-same.sh OLD NEW PATHS   # the same comparison, leaving TUR-E0724's help line out
TUR_OSIG_TRIAL_CHECK=1 ./build/tur --enable=owned-sig emit-c FILE.tur >/dev/null   # walk every remembered trial answer again; prints a MISMATCH and the counts
TUR_OSIG_TRIAL_MEMO=0 ...                                    # step 6's two changes off
TUR_OSIG_TRACE=1 ./build/tur emit-c --enable=owned-sig FILE.tur >/dev/null   # summaries, unfreed reasons
TUR_OSIG_TRACE=2 ...                                         # the same, library functions included
```

Classes: **CLEAN** builds, prints the expected output, frees everything.
**LEAK** is right but leaks. **SILENT** (since run 64) is a LEAK whose
build has no TUR-W07xx warning, counted a second time; **WARNCLEAN** is a
CLEAN program whose build says a local leaks (TUR-W0731). **REFUSED** is a
`TUR-E` compile error.
**UNSOUND** is any other sanitizer error or a wrong answer. **CCFAIL** is
emitted C that does not compile.

## Results

| Flags | CLEAN | LEAK | REFUSED | UNSOUND | CCFAIL |
| --- | --- | --- | --- | --- | --- |
| none | 1 | 294 | 0 | 7 | 2 |
| `--enable=owned-containers` | 274 | 30 | 0 | 0 | 0 |
| `--enable=owned-sig`, first measurement | 105 | 89 | 110 | 0 | 0 |
| `--enable=owned-sig`, now (run 41; 305 programs) | 190 | 16 | 99 | 0 | 0 |

On today's 333 programs, one build (run 64's, 2026-12-23): none 1 / 321 /
0 / 7 / 4, `--enable=owned-containers` 304 / 29 / 0 / 0 / 0,
`--enable=owned-sig` 208 / 17 / 108 / 0 / 0. "Step 5" under "What is next"
has both flags on the suite, the probes and the matrices too.

`elab_ownsig.c` is 5,361 lines (2,083 at the first measurement).
The default suite (`bash tests/run.sh`, flag off) was last run on run 64's
tree (2026-12-23) and passed, 5,276 of 5,276. Runs 60 to 63 changed only
`src/compiler/elab_ownsig.c`, which runs only with the flag; the default
suite was not run for them. Run 64 added a diagnostic code, so it was.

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
| containers free what they discard; stale element views | | 123 | 70 | 111 | 0 | 0 |
| holes from the whole-suite run; nested struct drops | | 127 | 72 | 105 | 0 | 0 |
| nulls, null tests, self-linked structs (no change here; see below) | | 127 | 72 | 105 | 0 | 0 |
| getters hand out a part; field moves stale less | 2,448 | 133 | 72 | 99 | 0 | 0 |
| every emitted body walked; unchecked code calls only unchecked code; typeclass calls lend | | 133 | 75 | 96 | 0 | 0 |
| user inline C may keep an argument; `^own` on method parameters | 2,667 | 133 | 75 | 96 | 0 | 0 |
| a lambda that captures has one owner; containers of lambdas are freed | 2,773 | 147 | 52 | 105 | 0 | 0 |
| the pass says when a let-bound lambda's scope frees it; holes 16 and 17 | 2,842 | 147 | 52 | 105 | 0 | 0 |
| a lambda bound to a name borrows what it captures | 2,936 | 152 | 47 | 105 | 0 | 0 |
| a struct that holds a lambda frees it; hole 18 | 2,999 | 154 | 46 | 104 | 0 | 0 |
| a program that can start a thread keeps what a global lets go of; hole 19 | 3,031 | 154 | 46 | 104 | 0 | 0 |
| a lambda that leaves its scope takes the container it captures | 3,212 | 156 | 44 | 104 | 0 | 0 |
| a global that keeps what a `set!` replaces says so (no free added) | 3,297 | 156 | 44 | 104 | 0 | 0 |
| a `set!` frees the box of the value it replaces | 3,330 | 156 | 44 | 104 | 0 | 0 |
| a field store into a global struct frees what the field held | 3,398 | 157 | 43 | 104 | 0 | 0 |
| a `^thread-local` global's last value is freed when its thread ends | 3,398 | 160 | 40 | 104 | 0 | 0 |
| an `if` with one arm frees what the arm discards | 3,404 | 161 | 39 | 104 | 0 | 0 |
| a `match` that takes a heap node's payload frees the node | 3,404 | 163 | 37 | 104 | 0 | 0 |
| owners live across a `perform` are freed when no continuation can run twice | 3,413 | 168 | 32 | 104 | 0 | 0 |
| a field of a field of a fresh struct moves out | 3,455 | 169 | 31 | 104 | 0 | 0 |
| an instance method that needs to own a parameter is taken as written `^own` (ordinary programs: see run 19) | 3,479 | 169 | 31 | 104 | 0 | 0 |
| a cast into a known callee is looked through; a library equality leaf only reads; a statically dispatched method is judged by its one instance (ordinary programs: see run 20) | 3,542 | 169 | 31 | 104 | 0 | 0 |
| three leaks nothing reported: a second fresh argument a call's value may view, a lambda a `match` takes out of a node, a payload box behind a temporary | 3,646 | 172 | 28 | 104 | 0 | 0 |
| a leaving lambda owns a consumed parameter it captures; a container a lambda takes has moved (the other path frees it); a lambda a call handed back is freed where its scope ends -- **unsound in the whole suite (run 22), replaced by the next row** | 3,649 | 174 | 26 | 104 | 0 | 0 |
| ... the last of those only for a callee the pass can vouch for | 3,741 | 173 | 27 | 104 | 0 | 0 |
| what was handed on is not freed, whole or in part (hole 20: seven use-after-frees no fixture reaches) | 4,005 | 173 | 27 | 104 | 0 | 0 |
| a parameter handed to unread code does not have to be owned (ordinary programs: see run 25) | 4,070 | 173 | 28 | 103 | 0 | 0 |
| a type no shape list names gets a free built from its structure (run 26) | 4,070 | 174 | 27 | 103 | 0 | 0 |
| a let-bound lambda with two holders is never freed and says so (TUR-W0726); a plain function handed to a parameter the callee takes over travels in a box (hole 21) (run 27) | 4,171 | 174 | 27 | 103 | 0 | 0 |
| what a spawn captures of a function-typed parameter may be kept, not taken over (run 28) | 4,205 | 174 | 27 | 103 | 0 | 0 |
| a `^fat` parameter with two holders is never freed and says so (run 29) | 4,233 | 174 | 27 | 103 | 0 | 0 |
| a type variable every call fills with a machine word is plain (run 30) | 4,337 | 175 | 26 | 103 | 0 | 0 |
| a partial application's capture is tracked (hole 22); one of a generic function hands back a word when its call does (run 31) | 4,437 | 175 | 26 | 103 | 0 | 0 |
| a captured `^mut` cell owns its container (run 32) | 4,752 | 176 | 25 | 103 | 0 | 0 |
| a captured `^mut` cell is counted, and the last of its `let` and its lambdas frees it (leak B; a base-compiler change, `elab_ownsig.c` unchanged) (run 33) | 4,752 | 177 | 24 | 103 | 0 | 0 |
| a lambda taken out of a container is freed by its new holder; every leaking program now warns (`TUR-W0727`, `TUR-W0728`, and `TUR-W0725` for a lambda behind a boxed constructor field) (run 34; 305 programs, the 305th leaks by the global rule) | 4,845 | 178 | 24 | 103 | 0 | 0 |
| a loop called only by its name is a known callee (P6; run 35) | 5,017 | 181 | 24 | 100 | 0 | 0 |
| a method may own a parameter of its class's type parameter; a directly named method is summarised from its body (P5, hole 23; run 36) | 5,100 | 181 | 25 | 99 | 0 | 0 |
| a reassigned global frees the lambdas its old value held; a kept lambda's view of a global keeps the global (hole 24) (run 37) | 5,208 | 185 | 21 | 99 | 0 | 0 |
| a field `set!` frees the lambdas the field held; a lambda stored from inside a lambda hands its capture on (hole 25) (run 38; every verdict the same as run 37's) | 5,224 | 185 | 21 | 99 | 0 | 0 |
| a struct whose only drop glue is its lambda fields is freed as a part, `(Option Handler)` (run 39; every verdict the same as run 38's) | 5,224 | 185 | 21 | 99 | 0 | 0 |
| a `^thread-local` global's last value is freed at thread exit by the free a `set!` builds; a generic sum's lambda is freed (run 40) | 5,330 | 187 | 19 | 99 | 0 | 0 |
| a global typed as a bare function frees the value a `set!` replaces (run 41; the three that moved are its three fixtures, every other verdict and leak the same as run 40's) | 5,361 | 190 | 16 | 99 | 0 | 0 |
| a `^thread-local` global whose value was handed on is not freed at thread exit (hole 26; run 42; every verdict the same as run 41's) | 5,372 | 190 | 16 | 99 | 0 | 0 |
| an owner live across a perform a handler may not resume is warned, TUR-W0730 (run 43; every verdict and every other warning the same as run 42's, and no fixture gets the new one) | 5,584 | 190 | 16 | 99 | 0 | 0 |
| a named function handed straight to a parameter its callee only calls is linked to it (item 4's first slice); a bare-function global is read into a local before its free (run 44; every verdict and warning count the same as run 43's -- what it moves is in the whole-suite table) | 5,785 | 190 | 16 | 99 | 0 | 0 |
| a parameter handed back to its own function keeps its link; a cast of a fresh call holds the value; a dictionary call reads its function arguments' effects (run 45; every verdict the same as run 43's -- what it moves is in the whole-suite table) | 5,934 | 190 | 16 | 99 | 0 | 0 |
| an opaque handle in a sum beside a container is a word (run 46; every verdict the same as run 43's) | 5,934 | 190 | 16 | 99 | 0 | 0 |
| a lambda may keep its `^fat` function parameter, TUR-W0726; a plain function parameter handed to a callee that may keep it is given up (runs 47, 48; every verdict and every leak's bytes the same as run 46's -- what it moves is in the whole-suite table) | 6,041 | 190 | 16 | 99 | 0 | 0 |
| a `match` may take a lambda out of a sum with no free, in user code (runs 49, 50; every verdict and every leak's bytes the same as run 48's) | 6,050 | 190 | 16 | 99 | 0 | 0 |
| a lambda's type variables are its host's; hole 27 (runs 51, 52; every verdict and every leak's bytes the same as run 50's) | 6,138 | 190 | 16 | 99 | 0 | 0 |
| a box around a parameter that a call's head is, is owned (run 53; every verdict and every leak's bytes the same as run 50's) | 6,196 | 190 | 16 | 99 | 0 | 0 |
| main merged (run 54): 28 more programs, 333 in all; the 305 keep their verdicts; of the 28, 14 clean, 1 leaks (`owned-unwrap-or-callee-changes-value`), 13 refused, 11 of them "used after it was moved" | 6,196 | 204 | 17 | 112 | 0 | 0 |
| a loop may hand back the one variable it captured; hole 28 (run 55; every verdict and every leak's bytes the same as run 54's) | 6,256 | 204 | 17 | 112 | 0 | 0 |
| an inner scope, and a `match` on a struct's field, may hand out a part (run 56) -- `owned-question-payload`, `owned-struct-result-field` and `owned-struct-sum-field-binder-handed-out` go from REFUSED to CLEAN; every leak's bytes the same as run 55's | 6,324 | 207 | 17 | 109 | 0 | 0 |
| a local frees the lambdas it owns; hole 29 (run 57; every verdict and every leak's bytes the same as run 56's) | 6,376 | 207 | 17 | 109 | 0 | 0 |
| ...and one another branch handed on; a payload not read yet is unknown (run 58) -- `owned-wrapped-local-arm-handed` goes from REFUSED to CLEAN; every leak's bytes the same as run 56's | 6,396 | 208 | 17 | 108 | 0 | 0 |
| operands keep their order around a bound temporary; hole 30 (run 59; every verdict and every leak's bytes the same as run 58's) | 6,750 | 208 | 17 | 108 | 0 | 0 |
| a `perform`'s operands are walked; a hidden local is warned of; a global struct with a function field is kept when its lambda may be running, hole 31 (run 60; every verdict the same as run 59's) | 6,808 | 208 | 17 | 108 | 0 | 0 |
| a parameter the function owns is one no caller frees, hole 32; a lambda borrows a function value it captured and does not own, hole 33; a second name for a struct holding a lambda is no second owner where a `perform` is, hole 34 (run 61; every verdict the same as run 60's) | 6,895 | 208 | 17 | 108 | 0 | 0 |
| a named lambda borrows a lambda local it captures; the effects-path limit covers only a struct that also holds a counted value; a temporary sum or struct of lambdas is bound (run 62; every verdict the same as run 60's) | 6,945 | 208 | 17 | 108 | 0 | 0 |
| the frees go before a function-valued tail that captures nothing (run 63; every verdict the same as run 60's) | 7,032 | 208 | 17 | 108 | 0 | 0 |
| a local owner that is given up is warned, TUR-W0731 (run 64; every verdict the same as run 60's; 0 of the 17 leak with no warning, 2 before; no clean program gets the new warning) | 7,293 | 208 | 17 | 108 | 0 | 0 |

The count does not only go up: closing a hole turns CLEAN or LEAK programs
into refusals (rows 4, 5 and 9). The two UNSOUND left before row 9 were not
memory errors but stack overflows -- a free placed after a self tail call
made a two-million-turn loop recurse.

### The whole suite with the flag forced on

The 304 `owned-*` programs were written for the other implementation. The
rest of the suite is ordinary Turmeric that never asked for ownership, which
makes it the better test of two things: does the pass break programs that
were fine (a wrong answer or a crash is a hole), and how much ordinary code
would it refuse. `tools/spike/owned-suite.sh` runs it; the 476 fixtures that
enable `owned-containers` themselves are left out, which leaves 4,834 at run 33 (the count grows as fixtures are added).

| Run | PASS | REFUSED | WRONG | BUILD | SNAPSHOT only |
| --- | --- | --- | --- | --- | --- |
| 1 (at 123 / 70 / 111) | 4,463 | 344 | 11 | 1 | 9 |
| 2 (holes from run 1 closed) | 4,592 | 226 | 2 | 1 | 9 |
| 3 (nulls, null tests, self-linked structs) | 4,632 | 187 | 2 | 0 | 9 |
| 4 (every emitted body walked; typeclass calls) | 4,658 | 159 | 3 | 0 | 9 |
| 5 (user inline C may keep an argument; `^own` methods) | 4,618 | 200 | 2 | 0 | 9 |
| 6 (a lambda that captures has one owner) | 4,567 | 251 | 2 | 0 | 9 |
| 7 (the pass says when a lambda's scope frees it; holes 16, 17) | 4,567 | 253 | 2 | 0 | 9 |
| 8 (a lambda bound to a name borrows what it captures) | 4,570 | 250 | 2 | 0 | 9 |
| 9 (a struct that holds a lambda frees it; hole 18) | 4,572 | 246 | 2 | 0 | 11 |
| 10 (the thread rule; hole 19) | 4,572 | 246 | 2 | 0 | 11 |
| 11 (a lambda takes the container it captures) | 4,572 | 246 | 2 | 0 | 11 |
| 12 (a global that keeps a replaced value warns) | 4,572 | 246 | 2 | 0 | 11 |
| 13 (a `set!` frees the box of the value it replaces) | 4,572 | 246 | 2 | 0 | 11 |
| 14 (a field store into a global struct frees; one fixture added) | 4,573 | 246 | 2 | 0 | 11 |
| 15 (a `^thread-local` global's last value is freed at thread exit) | 4,573 | 246 | 2 | 0 | 11 |
| 16 (a one-armed `if` frees what it discards; a taken node is freed) | 4,573 | 246 | 2 | 0 | 11 |
| 17 (owners live across a `perform` are freed when no continuation can run twice) | 4,574 | 245 | 2 | 0 | 11 |
| 18 (a field of a field of a fresh struct moves out) | 4,574 | 245 | 2 | 0 | 11 |
| 19 (an instance method that needs to own a parameter is taken as written `^own`) | 4,621 | 198 | 2 | 0 | 11 |
| 20 (casts into known callees, library equality leaves, one instance for a static dispatch; **built and run with ASan**) | 4,644 | 170 | 7 | 0 | 11 |
| 21 (three leaks nothing reported; built and run with ASan) | 4,644 | 170 | 7 | 0 | 11 |
| 22 (a lambda a call handed back freed on the pass's word alone; ASan) -- **one new wrong answer, a use after free** | 4,642 | 170 | 8 | 0 | 12 |
| 23 (... only from a callee the pass vouches for; ASan) | 4,644 | 170 | 7 | 0 | 11 |
| 24 (what was handed on is not freed, whole or in part; ASan) | 4,644 | 170 | 7 | 0 | 11 |
| 25 (a parameter handed to unread code does not have to be owned; ASan) | 4,663 | 151 | 7 | 0 | 11 |
| 26 (a type no shape list names gets a free built from its structure; ASan) | 4,663 | 151 | 7 | 0 | 11 |
| 27 (a let-bound lambda with two holders is never freed, warned; hole 21; ASan) -- **one new wrong answer, a leak the fixture counts** | 4,681 | 134 | 8 | 0 | 11 |
| 28 (what a spawn captures of a function-typed parameter may be kept; ASan) | 4,683 | 134 | 7 | 0 | 11 |
| 29 (a `^fat` parameter with two holders is never freed, warned; ASan) | 4,686 | 131 | 7 | 0 | 11 |
| 30 (a type variable every call fills with a machine word is plain; ASan) | 4,686 | 131 | 7 | 0 | 11 |
| 31 (a partial application's capture is tracked, hole 22; a generic one hands back a word; ASan) | 4,690 | 127 | 7 | 0 | 11 |
| 32 (a captured `^mut` cell owns its container; ASan) | 4,689 | 127 | 7 | 0 | 11 |
| 33 (a captured `^mut` cell is counted, leak B; ASan; every list the same as run 32's) | 4,689 | 127 | 7 | 0 | 11 |
| 34 (a lambda taken out of a container is freed; TUR-W0727, TUR-W0728; ASan) | 4,688 | 127 | 8 | 0 | 11 |
| 35 (a loop called only by its name is a known callee; ASan; of 4,835) | 4,692 | 125 | 7 | 0 | 11 |
| 36 (P5: type-parameter owners, directly named methods; ASan; of 4,834; WRONG, ASan and timeout lists the same as run 35's) | 4,702 | 114 | 7 | 0 | 11 |
| 37 (a reassigned global frees its lambdas, hole 24; ASan; of 4,833) -- **one new refusal, `region-escape-via-store`**, from the first version of hole 24's fix (see hole 25) | 4,700 | 115 | 7 | 0 | 11 |
| 38 (a field `set!` frees its lambdas; hole 25; ASan; of 4,833; `region-escape-via-store` passes again, every other list the same as run 37's) | 4,701 | 114 | 7 | 0 | 11 |
| 40 (a thread-local's last value is freed at thread exit; ASan; of 4,835) -- one new timeout, `cps-tramp-resume-deep-1m`, which runs 61 s with the flag and 62 s without against its 60 s limit when run alone under ASan; every other list the same as run 38's | 4,702 | 114 | 8 | 0 | 11 |
| 44 (a named function linked to a parameter its callee only calls; ASan; of 4,835; runs 41 to 43 were not run on the whole suite, so this row carries them too) -- 12 fixtures stop being refused; one new refusal, `let-alias-of-mut-global-fn`, from run 41 (a local alias of a global's old lambda, read after a `set!` that now frees it: rightly refused); `cps-tramp-resume-deep-1m` passed this time; WRONG, ASan and SNAPSHOT lists otherwise the same as run 40's | 4,714 | 103 | 7 | 0 | 11 |
| 45 (a parameter handed back to its own function; a cast of a fresh call; ASan; of 4,835) -- 6 fixtures stop being refused: `hkt-cata-captureless-fn-carrier-arm`, `hkt-cata-fn-arg-carrier`, `hkt-cata-fn-carrier-recursive`, `match-fn-result-thin-arm-first`, `cps-typed-pointer-into-carrier-slot`, `hrt-integration`; none is newly refused; three leave the SNAPSHOT list (`arrow-compose-float`, `load-inside-defmodule-injects-names`, `sf-compose-typed`); WRONG and ASan lists the same as run 44's | 4,723 | 97 | 7 | 0 | 8 |
| 46 (an opaque handle in a sum is a word; ASan; of 4,835) -- 4 fixtures stop being refused: `fs-interp-basics`, `fs-process-typed-errors`, `fs-stream-walk`, `fs-symlink-perms`, each leaking the same bytes as with the flag off; none is newly refused; every other list the same as run 45's | 4,727 | 93 | 7 | 0 | 8 |
| 47 (a lambda may keep its `^fat` function parameter; ASan; of 4,835) -- the 7 signal-function fixtures of "The 93 refused at run 46" stop being refused, each with the right output, no ASan error and the same leaked bytes as with the flag off; **two new refusals**, `hkt-instance-closure-to-fat` and `poly-to-fat-bare-fat-sink`: an instance method handing its plain function parameter on (fixed in run 48); `fat-shim-void-ptr-arrow-compose` joins the SNAPSHOT list (it is one of the 7 now accepted); every other list the same as run 46's | 4,730 | 88 | 7 | 0 | 9 |
| 48 (an instance method handing its plain function parameter on owns it; ASan; of 4,835) -- the two run 47 refused pass again; against run 46, 7 fewer refused and none newly refused; WRONG, ASan and timeout lists the same as run 46's; SNAPSHOT as run 47's | 4,732 | 86 | 7 | 0 | 9 |
| 49 (a match may take a lambda out of a sum with no free; ASan; of 4,835) -- 3 fixtures stop being refused: `closure-binder-restored-in-ctor`, `sum-local-of-closure-struct-option-kept` (24 B leaked, 48 B flag off) and `sum-closure-payload-dict-dispatch-kept`; **two new refusals**, `logic-unify-basic` and `hkt-stdlib-logic-instances`, from the take in the library (fixed in run 50); one new timeout, below | 4,734 | 85 | 8 | 0 | 9 |
| 50 (the same, user code only; ASan; of 4,835) -- against run 48, the 3 stop being refused, each with the right output and no ASan error, leaking what flag off leaks or less; none is newly refused; one new timeout, `cps-tramp-resume-deep-1m` (the run-34 borderline: built alone with ASan at `-O1` it takes 74 s with the flag and 78 s without, against its 60 s limit); every other list the same as run 48's | 4,733 | 83 | 8 | 0 | 9 |
| 51 (a lambda's type variables are its host's; hole 27's refusal, first version; ASan; of 4,835) -- `generic-lambda-in-record-field-float` stops being refused; **four new refusals**: two from the refusal reaching values a lambda captured (`generic-spawn-of-tyvar-sum-lambda`, `poly-combinator-application-element-inference`; narrowed in run 52), two discarded partial applications (kept, see hole 27); probes `n272` and `n275` refused, the host link registering a loop's lambda early (fixed in run 52); one new timeout, `cps-tramp-resume-multicase-500k` | 4,732 | 86 | 9 | 0 | 9 |
| 52 (hole 27's refusal for a lambda's own parameters; ASan; of 4,835) -- against run 50: `generic-lambda-in-record-field-float` stops being refused; `discarded-partial-application-warns` and `heap-ascribed-to-ptr-void-arg` are newly refused (hole 27, wrongly: each discards a partial application); one new timeout, `cps-tramp-resume-multicase-500k` (built alone with ASan at `-O1`, 71 s with the flag and 71 s without, against its 60 s limit); every other list the same as run 50's | 4,733 | 84 | 9 | 0 | 9 |
| 53 (a box around a parameter that a call's head is, is owned; ASan; of 4,835) -- against run 52, `fn-value-join-box-reclaimed` and `fn-value-through-if-or-match` stop being refused, each with the right output; the second leaks what flag off leaks (72 B), the first 1,272 B against 0, with TUR-W0726 (two of its functions store the borrowed parameter in a constructor and take it over, and the loop goes on using the lambda); every other list the same as run 52's | 4,736 | 82 | 9 | 0 | 9 |
| 54 (main merged, with the owned-containers work of PR #1548; no change to this pass; ASan; of 4,943, 108 more; one PASS line was garbled in the log, so 4,827) -- all 16 new refusals are fixtures main added; every other list the same as run 53's | 4,827 | 98 | 9 | 0 | 9 |
| 55 (a loop may hand back the one variable it captured; hole 28; ASan; of 4,943) -- `cps-direct-ascribed-adt-int-bridge` and `cps-direct-tail-erasing-ascription` stop being refused, each with the right output and no ASan error; none is newly refused; `cps-tramp-resume-multicase-500k` finished inside its limit this time; every other list the same as run 54's | 4,830 | 96 | 8 | 0 | 9 |
| 56 (an inner scope, and a `match` on a struct's field, may hand out a part; ASan; of 4,943) -- `closure-sum-sibling-of-handed-out-binder-freed` stops being refused, with the right output, no ASan error and no leak; every other list the same as run 55's | 4,831 | 95 | 8 | 0 | 9 |
| 57 (a local frees the lambdas it owns; hole 29; ASan; of 4,943) -- `struct-closure-sum-lent-to-reader-freed` stops being refused; **19 fixtures newly WRONG**, all one cause: the new free read a pointer as an integer in C (`-Wint-conversion`, which `tests/run.sh` fails a fixture on; no wrong output, no ASan error). Fixed in run 58, and `owned-probes.sh` now fails on those warnings; three snapshots differ by the new frees alone | 4,810 | 94 | 27 | 0 | 12 |
| 58 (the fix; a branch frees what another handed on; ASan; of 4,943) -- against run 56: `struct-closure-sum-lent-to-reader-freed` stops being refused; three more snapshots (`arrow-compose-float`, `load-inside-defmodule-injects-names`, `sf-compose-typed`), each only a new `TUR_CLOSURE_DROP`; one new timeout, `cps-tramp-resume-multicase-500k`, whose C is the same with the flag and without (65 s and 84 s built alone with ASan at `-O1`, against its 60 s limit); every other list the same | 4,828 | 94 | 9 | 0 | 12 |
| 59 (hole 30: operands keep their order; ASan; of 4,943) -- against run 58: every list the same, but for two timeouts that did not recur (`cps-tramp-resume-deep-1m`, `cps-tramp-resume-multicase-500k`: load, as run 58 says); none of the new refusals fires in the suite. A first run of the fix had one new build failure (`typed/result-basic`): it bound an earlier operand where nothing is bound for the later one, which took the base compiler's own frees off the call; corrected before this row | 4,830 | 94 | 7 | 0 | 12 |
| 60 (hole 31, a `perform`'s operands, hidden locals warned; ASan; of 4,943) -- against run 59: every list the same | 4,830 | 94 | 7 | 0 | 12 |
| 61 (holes 32, 33 and 34; ASan; of 4,943) -- against run 60: every list the same, on the build with holes 32 and 33 closed and again on the one with hole 34 closed | 4,830 | 94 | 7 | 0 | 12 |
| 62 (the three rules of run 62; ASan; of 4,943) -- against run 60: every list the same | 4,830 | 94 | 7 | 0 | 12 |
| 63 (frees before a function-valued tail; ASan; of 4,943) -- against run 60: every list the same | 4,830 | 94 | 7 | 0 | 12 |
| 64 (TUR-W0731; ASan; of 4,943) -- against run 60: every list the same | 4,830 | 94 | 7 | 0 | 12 |

Run 44's first pass, before its last fix, had 21 WRONG: run 41's free of a
global typed as a bare function read the global -- a `void *` in C -- as the
carrier word (`.s = handler_11` in a union), which cc warns about
(`-Wint-conversion`), and the suite fails a fixture on that warning. Fifteen
fixtures hold such a global; fourteen failed the same way with run 43's
compiler, and the fifteenth had been refused until run 44. The program was
right (the same bits either way); the free now reads the global into a
local first, and all fifteen pass but the one rightly refused.

(SNAPSHOT: the program is right and only its `expected.c` differs. Run 5 has
one more fixture, added with it. Runs 9 to 11's own summaries say 4,569 or 4,568 (run 12's says 4,572, run 13's 4,569, runs 14 and 15's 4,572, run 16's 4,571, runs 17 and 18's 4,572, run 19's 4,619): the
suite's log had three or four `PASS` lines run into another line, which the
counter misses; they are counted here.)

Run 20 is the first whole-suite run with every fixture program built with
AddressSanitizer (`owned-suite.sh --asan`), so a use-after-free or double
free in a program the pass accepted aborts it and counts as WRONG instead of
passing on the right output. 28 fixtures went from refused to passing and
none the other way; none of the 28 has a memory error. Its own summary says
4,643 (one `PASS` line ran into another). Its seven WRONG are the two
standing ones plus five that ASan itself breaks: `gc-registry-growth` and
`turi-option-result-map-deep-recursion` overflow the stack under ASan's
larger frames, `cps-capturing-letrec-loop-deep` and
`cps-capturing-letrec-mutual-deep` time out, and `repl-installed-spices`
cannot load a library built with the sanitizer. All five fail the same way
with the flag **off** and the same compiler flags, and pass with the flag on
and no sanitizer, so on run 19's terms run 20 is 4,649 / 170 / 2 / 0 / 11.
Under ASan the standing `inline-c-tur-ret-heap-result` shows as the
use-after-free it is (see below).

Run 21 has the same seven WRONG, the same 170 refused and the same 11
snapshots as run 20, fixture for fixture: the three leak fixes changed what
is freed in the owned fixtures and moved no ordinary program. Its own
summary says 4,643, for the same reason.

Run 22 is the run that found a hole. The owned score for that tree was 174
clean and 0 unsound, and the probes all passed; the whole suite under ASan
had one new WRONG, `stdlib-arrow-generic-entails-category`, a heap use
after free (see "A lambda a call handed back" above for the cause and the
narrowed rule). The twelfth snapshot is `let-tail-noncapturing-lambda-fat-temp`,
whose emitted C gained a free and whose output is right. Its own summary
says 4,641.

Run 23, with the narrowed rule, has the same seven WRONG, 170 refused and
11 snapshots as run 21, fixture for fixture. Its own summary says 4,642.

Run 24 is the rule for hole 20. Its lists of refused, WRONG, snapshot and
ASan-reporting fixtures are the same as run 23's, fixture for fixture, and
the owned score's per-fixture output (leak sizes included) is byte for byte
the committed one: the rule costs the fixtures nothing, because no fixture
hands a container to unread code and then replaces it. That is also why no
run before it could find the hole. Its own summary says 4,643 of 4,831
(one fixture more than run 23; one `PASS` line ran into another). Run 24
and the flag-off run were made before a text-only change to `tur explain
TUR-W0725`; the probes and the owned score were run again after it.

Run 25 moved 19 fixtures from refused to passing and none the other way;
its WRONG, snapshot, ASan-reporting and timed-out lists are run 24's,
fixture for fixture. The 19 are seven of the `logic-*` fixtures, nine of
the `zip-*` ones, `hkt-stdlib-logic-instances`, `gde-generic-dict-eq-map`
and `heap-ascribed-to-ptr-void-arg`: library code that passes a stream or
a cursor to a function the pass could not check, which used to make every
function on the way own it. All 19 were built and run with ASan in this
run, with the expected output. Whether they leak was not measured (the
suite does not look). One owned fixture, `owned-vec-generic-copy-scalars`,
went from refused to accepted and leaked the vector it hands to an
unchecked generic function (clean since run 30: its generic function is
called only with `int` and is checked with a plain type variable). Its own summary says 4,661 (two `PASS` lines
ran into others).

Run 26 has run 25's lists of refused, WRONG and snapshot fixtures, fixture
for fixture: the free built from a type's structure moved no ordinary
program either way. Its own summary says 4,662 (one `PASS` line ran into
another). The fixture added with this change
(`return-in-let-init-frees-scope-boxes`, for the base-compiler leak found
on the way) was written while the run was going and is not in it; it was
run by hand, flag on and off, under ASan with leak detection.

Run 27 moved 17 fixtures from refused to accepted and none the other way;
its snapshot, ASan-reporting and timed-out lists are run 26's. Sixteen of
the 17 pass. The seventeenth, `async-settled-lambda-spawn-freed`, prints a
wrong last line: the fixture ends with its count of live resources, expects
0 and gets 21. That is a leak, not a memory error, and it is not the
two-holders rule: the function that leaks (`res-named`) binds a lambda to a
name and hands it once to a function that spawns it, `(async f)`. The pass
has no rule for `async`, so it takes the callee to keep the parameter, and
nobody frees it (24 B a call, and what the lambda captured). The base
compiler frees it there. The refusal of another function in the same file
hid this until now; the same program without that function leaks the same
way on the tree before this change (probe `n188`, which expects the leak
and no warning). It was closed in run 28. Its own summary says 4,680 (one `PASS` line ran
into another).

Run 28 closes that leak: `async-settled-lambda-spawn-freed` passes, with its
live count at 0 and no ASan report, and run 27's lists of refused,
snapshot, ASan-reporting and timed-out fixtures are unchanged, fixture for
fixture; its seven WRONG are the standing seven. Two fixtures were added
since run 27, both passing: `owned-sig-plain-fn-to-consuming-param` (run
27's) and `let-bound-zero-arg-lambda-as-fn-arg`, for a crash found while
reducing the leak -- a let-bound lambda that takes no arguments and
captures nothing segfaulted when handed to a function-typed parameter,
with no flag on
([let-bound-zero-arg-lambda-segfaults-as-fn-arg](../archive/let-bound-zero-arg-lambda-segfaults-as-fn-arg.md),
fixed in the base compiler). Of 4,835 fixtures; no `PASS` line ran into
another.

Run 29 moved three fixtures from refused to passing and none the other way
(`cps-closure-arg-kept-by-callee`, `fat-shim-arg-to-mutual-pair-freed`,
`closure-struct-partly-owned`; the last leaks, with `TUR-W0726`, which the
suite does not look at); its WRONG, snapshot, ASan-reporting and timed-out
lists are run 28's, fixture for fixture. The first run of this rule had
`closure-struct-partly-owned` as WRONG: its emitted C drew a
`-Wint-conversion` warning, which the suite treats as an error. A self tail
call whose frees run before it copies each argument into a temporary first,
and the copy of a `^fat` parameter (an `int64_t` handle) was typed as a
function pointer. Nothing reached that before, because the function was
refused. A parameter nothing there frees is no longer copied (it reads the
same after the frees); the probes, the owned score and this whole run were
redone after that change. Its own summary says 4,685 of 4,834 (one `PASS`
line ran into another; run 28's 4,835 ran the same fixture names).

Run 30 has run 29's lists of refused, WRONG, build, snapshot,
ASan-reporting and timed-out fixtures, fixture for fixture, of 4,835 (no
`PASS` line ran into another). The plain-type-variable rule moved no
ordinary fixture; its gain is the owned fixture
`owned-vec-generic-copy-scalars` (LEAK to CLEAN). The first run of the
rule was not like that: two fixtures that built before failed to build
(`class-var-applied-result-in-constrained-generic`,
`subword-payload-box-read-at-wrong-offset`, an undeclared temporary in
C). Both have a generic function with a typeclass constraint, whose
dictionary-passing copies share its body and are emitted under other
names. Such functions are now left out of the rule, and the probes, the
owned score and this whole run were redone after that change. Attack
programs written for the rule found one hole before it was committed: a
string bound to the type variable was taken as plain, and a generic
copier of elements between two `(Vec cstr)` freed one string twice under
ASan (probe `n202`). The rule now takes only machine words. Writing the
attacks also found a base-compiler build failure with no flag on: a
generic function over `(Vec A)` passed as a function value is never
instantiated
([generic-over-type-app-as-fn-value-never-emitted](../reported/generic-over-type-app-as-fn-value-never-emitted.md)).

Run 31 moved four fixtures from refused to passing and none the other
way: `option-map-generic-partial`, `panic-site-let-bound-partial`,
`panic-site-partial-through-stdlib-hof` and `panic-site-through-partial`,
each a partial application of a generic library function over a vector
of ints. Its WRONG, build, snapshot, ASan-reporting and timed-out lists
are run 30's, fixture for fixture. Its own summary says 4,689 of 4,834
(one `PASS` line ran into another). The owned score did not move. Hole 22
closed in the same change; it was found by the attacks on the new rule
(see "Holes found"). Writing them also found a base-compiler bug with no
flag on: a generic partial application's result is typed `int`, so a
float element prints as its bits
([generic-partial-application-result-typed-int](../reported/generic-partial-application-result-typed-int.md)).

Run 32 moved nothing in the whole suite: its PASS, refused, WRONG, build,
snapshot, ASan-reporting and timed-out lists are run 31's, fixture for
fixture (the two `PASS` lines the logs disagree on ran into another line in
one log or the other; both fixtures pass in both). That is what the
investigation expected: the ordinary fixtures that build such a cell are not
leak-checked. In the owned score `owned-container-in-mut-cell-dropped` went
from LEAK to CLEAN, and nothing else moved. `tests/run.sh` with the flag
off: 5,139 / 0.

Run 19's 47 fixtures that went from refused to passing were also built
with ASan and run one by one, since the suite compares output only: no
memory error, no wrong output (4 leak nothing; the other 43 leak, as
ordinary fixtures do -- they were not written to free what they allocate).

Run 1's eleven wrong answers were real: use-after-frees and double frees in
programs the pass had accepted. They had two causes, both closed (see "Holes
found"). Run 4's third was real too: `r7rs-threads-lifecycle` imports a
Turmeric module whose inline C stashes its argument, and run 4 was the first
to walk imported modules (hole 12). The two left are not memory errors the
pass could have refused: `cli-run-program-args` captures the compiler's
output and sees the experiment warning line; `inline-c-tur-ret-heap-result`
is inline C that hands back, as a `(Map int int)`, a map it still holds. A
container an inline-C function is declared to return is the caller's to free
-- the convention the base compiler already has for `(Option T)` and
`(Result T E)` boxes -- so that function needs a borrow-shaped signature.
(Not since hole 35, 2026-12-24: that paragraph called a use of freed memory
the flag causes "not a memory error the pass could have refused". The
result of inline C outside the library is no longer the caller's to free,
and the fixture passes with the flag forced on.)

Run 5 refuses 41 more programs than run 4 and that is the price of hole 12:
nearly all are typeclass instances that pass a parameter to an inline-C
helper. The helper may keep it, the method only borrowed it, so the method
is refused ("a borrowed parameter is kept"). Each has a one-word fix:
`^borrow` on the helper's parameter if it only reads, `^own` on the method's
if it keeps.

Run 6 refuses 51 more programs than run 5, and none of them is a new kind
of mistake in the pass: a lambda now has an owner, so the programs that put
one lambda in two places, or use it after storing it, are refused like the
same programs with a vector would be. 23 of the 51 are "used after it was
moved"; among eight read by hand, five store one lambda twice or call it
after storing it (`(Two f f)`, `(set! kept h)` then `(P 4 h)`) and three
hand it twice to a function that only captures it in a lambda it returns
(`(comp cl g)` ... `(comp h cl)`). The second kind does not need a refusal:
a captured value is never freed, so the caller could keep using it. Telling
"kept and never freed" from "owned" in a summary is the next refinement on
the refusal side.

Run 7 refuses two more than run 6 (`hkt-instance-closure-to-fat`,
`poly-to-fat-bare-fat-sink`): both hand a function-typed parameter of a
method to inline C that keeps it. The first cut of this change, before hole
17 was closed, ran as 4,563 / 252 with five wrong answers -- the three
middleware fixtures crashing on a double free.

Run 8 refuses three fewer (`closure-in-constrained-generic-assoc-capture`,
`region-escape-via-store`, `region-escape-via-store-future`): each binds a
lambda that captures a parameter to a name and only calls it, which used
to make the function own that parameter.

The harness writes its log from parallel workers and now and then two lines
land on one (`cpPASS conv-with-record-variant`), which the counter misses.
Runs 7 and 8 are corrected for that by hand (one line and two); earlier
rows are as the script printed them, so a row's total can be one or two
short of 4,831.

Four `fs-*` fixtures appear as newly refused in run 4. They are refused by
the commit run 3 was recorded at as well (rebuilt and checked), so run 3's
PASS for them came from an intermediate tree. The cause is in "Known holes
and limits": `(Result (Vec cstr) IoError)` is a type the borrowed drop glue
does not recognise.

Why ordinary programs are refused (a program can have several reasons):

| Reason | Run 5 | Run 6 |
| --- | --- | --- |
| used after it was moved | 40 | 73 |
| a borrowed parameter is kept | 71 | 72 |
| a function that consumes a parameter is used as a value | 41 | 48 |
| a value a global (or an unknown call) holds is stored where an owner is needed | 35 | 35 |
| a part of a local is stored where an owner is needed | 15 | 30 |
| a lambda's value must be owned (it hands back a view) | 22 | 24 |
| a value a closure or an untyped call may still hold is moved | 21 | 24 |
| an operand views a value a later operand moves, assigns or changes | 17 | 23 |
| ownership cannot be placed inside a form this spike does not rewrite | 19 | 18 |
| a function whose value is a view is used as a value | 15 | 15 |
| a value nobody here owns is stored where an owner is needed | 10 | 14 |
| nine other reasons | 1 to 6 each | 1 to 10 each |

The second row is the annotation described above. About 90 of the rest are
the one convention for function values (rows 3, 6 and 10). Function types carry no ownership, so there is no way to write "this
function value takes its argument over"; a program that needs one has no
rewrite today. That is a language change, not a rule in this pass.

### The 93 refused at run 46, one by one

**Since run 48** 7 of these are accepted: the signal-function shape below
(8), all but `parsec-generic-do-m-binder`, which keeps a value of a type
variable, not a function parameter. **Since run 50** 3 more: two of the
"part out of a dying value" shape and `sum-closure-payload-dict-dispatch-kept`
(see each list). That leaves 83, and 44 checker limits. **Since run 52**
one more (`generic-lambda-in-record-field-float`, function types), and two
new refusals outside the 93 (hole 27's discarded partial applications):
84 refused. **Since run 53** two more, the drop-flag shape's
`fn-value-join-box-reclaimed` and `fn-value-through-if-or-match`: 82.
**Since run 55** two more, `cps-direct-ascribed-adt-int-bridge` and
`cps-direct-tail-erasing-ascription` (function types). Main's merge (run 54)
brought 16 refused fixtures that are not in this list (read one by one
below, "The 29 main's merge added"): 96. **Since run 56** one of those 16,
`closure-sum-sibling-of-handed-out-binder-freed`: 95. **Since run 57**
another, `struct-closure-sum-lent-to-reader-freed`: 94.

Each of the 93 fixtures run 46 refuses was read at its first error (the
fixture's source around the line `tur --enable=owned-sig emit-c` names), most
of them in full. The library entries were confirmed with `TUR_OSIG_TRACE=1`.
Five claims were tested by editing a copy of the fixture: they are marked
"tried" below. Everything else is a judgment from reading the code.

| Group | Fixtures |
| --- | --- |
| Rightly refused: the program needs a rewrite | 24 |
| Rightly refused: the program needs an annotation | 3 |
| Rightly refused: a value is moved after a perform that may resume more than once | 3 |
| Library: the refusal comes from a stdlib function | 9 |
| Checker limit | 53 |
| Not understood | 1 |

So 30 are refusals this discipline means to make, 9 are fixed in the
library, and 53 are work on the checker. The 53 fall into eight shapes. The
three largest are function types with no ownership (16), a lambda that keeps
its function parameter (8) and moving a part out of a value that dies (9):
together 33.

**Rightly refused, rewrite (24).** One value with two owners, or a value used
after it was handed over:
- a closure kept in a global and also by its `let`, a struct or a lambda's
  env: closure-arg-kept-by-factory-lambda, closure-arg-owned-by-result-struct-kept,
  closure-in-confined-struct-freed, closure-moved-into-result-struct-kept,
  closure-word-into-void-pointer-slot, fn-param-passed-through-fn-value,
  fn-param-set-into-fn-global, fnfield-read-kept-not-freed,
  fnfield-struct-holder-closure-freed;
- a value in two fields or two containers, or used after a constructor or
  push took it: fn-param-lambda-at-sum-factory-kept (`(P f f)`),
  sum-with-container-arm-byvalue, sum-with-container-arm-recursive-byvalue,
  vec-of-tvec-eq, vec-of-tvec-eq-manual, process-output,
  fnfield-struct-binder-forward-callee, gc-blind-spot-cycle-through-vec (the
  cycle it builds aliases a Vec; its first error is at `rc/of`, an
  unrewritten form);
- other: closure-env-owns-capture-refused (a lambda hands out its capture,
  used after the env is gone), closure-handed-back-by-either-argument-kept
  (returns a struct holding a view of a local), global-move-only-read-twice
  (two globals share one value), mut-container-arg-read-in-order (an argument
  views a `^mut` local a later argument reassigns), rc-family-type-in-app-argument
  (frees a field of an rc-shared struct), generic-map-assoc-sig-tyvar-value
  (returns an element of a temporary map; first error inside `map-get`),
  tail-backedge-carrier-arg-into-typed-param (hands an element of a local to
  the next turn; tried: `^own prev` alone still refuses, as it should, until
  the element is taken out of the vector).

**Rightly refused, annotation (3).** refine-loop-invariant-frozen-grant-declines
(tried: `^borrow` on the inline-C parameter, accepted),
closure-let-in-self-tail-loop (tried: `^own g`, accepted),
sum-closure-payload-dict-dispatch-kept (an instance method keeps a borrowed
binder; not tried; accepted since run 50, when the match takes the binder
out of its sum, clean as with the flag off).

**Rightly refused, multi-shot (3).** closure-owner-struct-cps-reaped,
cps-byvalue-struct-closure-field-value, struct-field-closure-sum-kept: a
`let` bound before a perform is moved after it; a handler that resumes twice
moves it twice. The same function without the perform is accepted
(`get-fn` in struct-field-closure-sum-kept). Accepting these needs an effect
known to resume at most once.

**Library (9).** markdown-blocks, markdown-gfm, markdown-headings,
markdown-inlines, markdown-math (`markdown/doc-free` frees fields of a
parameter it does not own); dead-base-ctor-trap and
generic-closure-return-type-app (`tcons` casts its `:int` tail to
`(Cons A)` and is opaque); logic-reify (`run-logic` hands back a view of a
global); zip-find-next (`zip/find-next` is opaque).

**Checker limits (53).**

| Shape | Fixtures | Plan item |
| --- | --- | --- |
| Function types carry no ownership: a function value that consumes or keeps its parameter, or whose result views its parameter or its env | 16 | 4 and P4 |
| A part moved out of a value that dies (a match binder of a temporary or of a local not used again) | 9 | none yet |
| A lambda keeps its function parameter in the lambda it returns (the signal-function shape; 7 accepted at run 48) | 8 | 3 |
| A struct or local that holds a view and stays in its scope | 7 | none yet |
| A form this spike does not rewrite (`handle`, `open`, `set!` through `&mut`, `::` reinterpret) | 6 | unrewritten forms |
| Owned on one path, borrowed on another (needs a drop flag) | 3 | none yet |
| Other, one each | 3 | -- |
| A named-let binder cannot be written `^own` | 1 | self tail calls |

- Function types (16): await-below-unthreaded-frame-refused,
  constrained-generic-record-lambda-dispatch, cps-direct-ascribed-adt-int-bridge,
  cps-direct-tail-erasing-ascription, fn-value-fat-normalized-params,
  fn-value-matrix-ok-rows, generic-hkt-lambda-tyvar-param,
  generic-lambda-in-record-field-float, generic-returned-lambda-heap-app,
  hkt-cata-mixed-fn-value-carrier, hrt-nested-lambda-enclosing-kind,
  van-laarhoven-lens-compose, -delegate, -generic, -wide-compose,
  -wide-generic. Read again at run 52, they are four shapes: a lambda
  handing back a view of what it captured (6: the two `cps-direct-*`,
  `fn-value-fat-normalized-params`, `fn-value-matrix-ok-rows`, the two
  `-compose`); a lambda that keeps its argument of its host's type variable
  (7: `generic-hkt-lambda-tyvar-param`, `generic-lambda-in-record-field-float`,
  `generic-returned-lambda-heap-app`, `hrt-nested-lambda-enclosing-kind`,
  `-delegate`, `-generic`, `-wide-generic`); a named function that consumes
  its parameter used as a value (2: `await-below-unthreaded-frame-refused`,
  `hkt-cata-mixed-fn-value-carrier`); and a view result in a record of
  lambdas (1: `constrained-generic-record-lambda-dispatch`). Of the
  type-variable ones, `generic-lambda-in-record-field-float` is accepted
  since run 52; the rest have hosts called with a string or a `^copy ^heap`
  struct, which a type variable cannot be read as plain for (`tv_word_kind`:
  a container's drop frees such elements), or hosts that return a function
  over the variable, which `tv_bind_plain` cannot read (a function type
  keeps only its arguments' kinds).
- Part out of a dying value (9; 2 accepted since run 50, by a match
  taking a lambda out of a sum with no free): closure-binder-restored-in-ctor,
  cps-match-binder-view-into-cps-call, fn-param-through-type-variable-slot,
  fn-value-one-arm-match-keeps-box (tried: with `^own f` it is still refused
  here), heap-sum-generic-rebuild, sum-closure-payload-fresh-call-kept,
  sum-closure-payload-kept, sum-local-of-closure-struct-kept,
  sum-local-of-closure-struct-option-kept. Accepted since run 50:
  closure-binder-restored-in-ctor and sum-local-of-closure-struct-option-kept.
  Read again at run 50, the other 7 are not all this shape:
  fn-param-through-type-variable-slot and sum-closure-payload-fresh-call-kept
  stop, past their first error, at a parameter used after a constructor
  over it moved it; sum-closure-payload-kept takes its part through a call
  (`unwrap`), not a match; sum-local-of-closure-struct-kept's sum boxes a
  struct, whose lambda the pass does not see (see "Known holes and
  limits"); fn-value-one-arm-match-keeps-box binds the part with a `let`
  and stores it later, so the match needs no take where it is;
  cps-match-binder-view-into-cps-call stops at an unrewritten form, and
  heap-sum-generic-rebuild at a value an unknown call holds.
- Lambda keeps its function parameter (8): closure-slot-ptr-void-fn-word,
  fat-captureless-closure-ptr-void, fat-shim-void-ptr-arrow-compose,
  parsec-generic-do-m-binder, sf-apply-fat-arg-bridge,
  sf-let-bind-with-inner-call, vec-captureless-fat-closure-readback,
  vec-typed-fat-closure-readback. All but `parsec-generic-do-m-binder` are
  accepted since run 48, each warning `TUR-W0726`. That one is still
  refused: the lambda keeps `v`, whose type is a type variable `A`, and
  that is not a `^fat` box the mark can reach.
- A struct that holds a view (7): closure-handed-back-by-either-argument,
  closure-handed-back-by-either-argument-cps,
  fn-param-boxed-into-returned-holder-freed, fnfield-getter-closure-not-taken,
  fnfield-struct-binder-shared-closure, mut-aggregate-captured-by-lambda,
  vec-fn-element-bound-by-let.
- Unrewritten forms (6): borrow-set-deref-container (`set!` through `&mut`),
  exists-method-returns-carrier-vec (`open`),
  fat-shim-arg-to-performing-callee and fn-value-join-in-effectful-fn-fat
  (`handle`), nullary-generic-grounded-by-later-sibling (reinterpret),
  van-laarhoven-lens-show-deep.
- Drop flag (3): fn-value-join-box-reclaimed, fn-value-through-if-or-match,
  return-of-fn-value. The first two are accepted since run 53: their joins
  were a borrowed parameter boxed for one call and a lambda, and the box is
  the call's. `return-of-fn-value` returns a global's closure on one path
  and a fresh lambda on another; that still needs a flag.
- Other (3): fnfield-owner-struct-copy-kept (a scalar field read after the
  by-value struct was moved into a global), mut-closure-struct-captured-by-lambda
  (a `^mut` local moved out of its cell after the lambda sharing it is dead),
  let-alias-of-mut-global-fn. Run 44 called the last one rightly refused. It
  is listed here because the rule decided on 2026-12-17 is that a global's
  old value still in use leaks with a warning, and this shape is refused
  instead.
- Named let (1): named-let-compound-annotation-result (tried: `^own` on the
  binder is a parse error).

**Not understood (1).** borrow-of-match-view-binder: `ev` is summarised as
consuming its map, so passing it twice is refused. `map-assoc` on a borrowed
map in a plain function is accepted (tried), so the cause is in the
self-recursive call with a match-binder key, not found yet.

### The 29 main's merge added

Run 54 refuses 16 ordinary fixtures and 13 owned programs that PR #1548
added. Each was read at its first error, as the 93 were (judgments from
reading; nothing here was tried).

| Group | Ordinary (16) | Owned programs (13) |
| --- | --- | --- |
| Rightly refused: the program needs a rewrite | 5 | 12 |
| Rightly refused: the program needs an annotation | 1 | 0 |
| Checker limit | 10 | 1 |

- Rewrite, owned programs (12): a container put in a node (`(Drag v n)`,
  `(Cons v ...)`, `(Some v)`) and then used by its own name
  (owned-csum-node-handed-to-rebuild, -over-borrowed-container,
  -over-param-container, -pass-and-step, owned-csum-over-let-local,
  owned-dsum-nested-subnode-handoff, owned-dsum-spine-over-borrowed-containers,
  owned-unwrap-or-some-of-local); a sum read after a `match` took its
  container out (owned-take-param-read-after, -paths,
  owned-unwrap-or-option-read-again); a copy of a `^mut` sum read after the
  sum was reassigned (owned-mut-container-sum-local-kept).
  `owned-containers` accepts these by freeing the node alone and leaving the
  container to its other owner.
- Rewrite, ordinary (5): one closure kept in two places
  (closure-handed-out-of-match-on-fresh-local-kept, fnfield-getter-call-read-freed,
  -kept, let-aliased-lambda-env-kept), and a closure called after the
  `set!` that replaced the sum it came from (sum-closure-local-alias-capture-mut-kept).
- Annotation (1): sum-closure-mut-local-nonfresh-store-freed stores a
  parameter it declared `^borrow`.
- Checker limits (11):
  - a part taken out of a dying value (6): closure-handed-out-of-match-on-fresh-local-freed,
    closure-sum-sibling-of-handed-out-binder-freed, -kept,
    generic-sum-closure-struct-payload-kept, struct-closure-sum-lent-to-reader-freed,
    sum-local-of-closure-struct-option-performing. Since run 56 the second
    is accepted, and the third (-kept) stops only at a closure that is both
    returned and held by a lambda stored in a global, which is rightly
    refused. Since run 57 struct-closure-sum-lent-to-reader-freed is
    accepted, and the first stops at one function (`get-cap-arm`): its
    struct's field is a plain sum type stored behind a word, which `tracked`
    does not see (see "Known limits"), and following it needs a free for the
    box. The other two hold a struct of a lambda in a sum, one of them in a
    function that performs;
  - a generic identity over a struct of lambdas (2):
    fnfield-struct-through-let-bound-generic-identity-freed,
    -through-nested-generic-identity-freed;
  - a lambda that hands back what it captured (1):
    closure-sum-captured-by-returned-lambda-kept (function types);
  - a local moved after the last call of the lambda that captured it (1):
    closure-sum-handed-out-through-alias-freed;
  - drop flag (1): owned-match-handoff-let-bound, a fresh value on one arm
    and a local on the other.

### The 108 refused owned programs, one by one

Step 5 of "Order of work" (2026-12-23, run 64's build). The 93 above are
ordinary fixtures; these are the `owned-*` programs, written to pin what
`--enable=owned-containers` does. Each was read at the first site of each
of its refusal reasons (up to three reasons a program; all 498 error sites
were listed with `tur --enable=owned-sig check`, and the source around the
first site of each reason read). A program is put in the strongest class
any of its sites has: "rightly refused" if lifting every checker limit and
fixing the library would still leave it refused. Eight programs were
tested by editing a copy; they are marked "tried". Everything else is a
judgment from reading the code.

The yardstick for "rightly refused": a checker that knew nested paths, drop
flags and divergence, and had no run-time bookkeeping, would refuse it too.
Rust's borrow checker refuses all of group R but two shapes (see g and the
note under a).

| Group | Programs | `owned-containers` on the same programs |
| --- | --- | --- |
| R. Rightly refused: the program needs a rewrite | 74 | 57 clean, 17 leak |
| L. Library: a stdlib getter reads as a view | 8 | 8 clean |
| C. Checker limit | 26 | 24 clean, 2 leak |

So 74 are refusals this discipline means to make, and 34 are work: 8 in
the library and 26 on the checker. **`owned-containers` runs 57 of the 74
with every byte freed.** It does that with what this pass does not have: a
count of the uses of a global in progress and a free parked until it drops,
a walk at a `set!` that asks whether the new value still holds the old one,
and a node freed alone where its container has another owner. That is the
difference between the two flags, and it is a difference of design, not of
how far each has got.

A `*` marks a program `owned-containers` leaks on.

**R. Rightly refused (74).**

- a. *A value read after something took it over (32).* A local or a
  parameter put in a constructor, handed to a function that wraps or
  rebuilds from it, taken apart by a `match`, or given to a loop as its
  seed, and then read by its own name: named-let-accumulator,
  result-of-local-argument, self-tail-call-fresh-container,
  self-tail-call-fresh-container-kinds, deep-sum-rebuild-arg-in-loop\*,
  named-let-nested-same-name\*, struct-nested-fresh,
  deep-sum-rebuild-arg-viewed\*, csum-node-handed-to-rebuild,
  csum-node-over-borrowed-container, csum-node-over-param-container,
  csum-node-pass-and-step, csum-over-let-local, ctor-arg-lent,
  deep-sum-holds-local, deep-sum-mut-local-handed-out,
  deep-sum-mut-local-viewed\*, deep-sum-rebuild-lent-viewed\*,
  deep-sum-rebuild-local-pushed, dsum-nested-subnode-handoff,
  dsum-spine-over-borrowed-containers, struct-built-over-arg,
  struct-field-containers-kept\*, struct-local-in-two-fields,
  struct-option-local, sum-binder-returned-early, take-param-read-after,
  take-param-read-after-paths, unwrap-or-option-read-again,
  unwrap-or-some-of-local, wrapped-local-tail-handed,
  wrapped-local-view-dropped. The first four are also refused at their
  self tail call (group C's shape); the caller reading its seed after the
  loop took it is what keeps them here. `sum-binder-returned-early` moves
  only on a path that returns: Rust refuses it as written, and a checker
  that followed paths could accept it.
- b. *A struct rebuilt from a borrow of itself, or a borrowed list handed
  to a function that keeps it (9).* `(defn step [s : &T] : T (T (. @s
  items) ...))` gives the new struct a container the old one still owns:
  deep-sum-rebuild-borrowed-param\*, deep-sum-rebuild-param-lent\*,
  global-nested-struct, global-struct-closures, global-struct-option,
  global-struct-option-container, global-struct-rc, global-boxed-part,
  global-struct-rebuilt.
- c. *A view held across an assignment of what it views (17).* A read of a
  global, or of an element of a `^mut` local, still in use when a `set!`,
  a `vec-set!` or a called function replaces the owner:
  deep-sum-place-rebuild-call-read\*, mut-container-sum-local-kept\*,
  mut-set-elem-borrow\*, global-borrow-lent, global-container-dropped,
  global-map-containers, global-nested-containers,
  global-struct-byval-lend, global-struct-dropped,
  deep-sum-place-part-call, elem-match-binder-across-set,
  global-elem-field-read-held, global-option-container,
  global-recursive-sums, global-result-container-place,
  global-sum-container-place, global-read-across-nontaking-calls. These
  fixtures exist to test the parked free.
- d. *A handler called out of a global container that it changes (6).*
  Each fixture was checked for a handler that does: `self-replacing` in
  global-closures-discarded and mutmap-closures-discarded, a handler that
  calls `install-defaults` in global-closures-dropped, one that re-routes
  its own key in global-map-closures, `reboot` pushed as a hook in
  global-nested-closures, one that deletes its own entry in
  non-mut-global-places.
- e. *One value with two owners (5).* A closure put in two nodes of one
  list, a global's value stored in a second global, a global handed to a
  loop that consumes its argument: global-closure-chain-leaks\*,
  global-closure-sums-leak\*, global-sum-container-set-leaks\*,
  global-unowned-elements-leak\*, self-tail-call-global-arg\*.
  `owned-containers` leaks on all five, by design: the fixtures' names say
  so.
- f. *A value that is a view on one path and fresh on another (4).*
  `(if (map-has? m k) (map-get m k) (vec-new))`, a function that returns a
  global or a fresh container, `(if (> c 0) v (vec-new))` over a borrowed
  `v`: get-or-default-arm-local, get-or-default-local, early-return-fresh,
  recursive-container-builders. Freeing it needs a copy or a flag carried
  with the value.
- g. *An element of a local handed to the next turn of a loop (1).*
  drop-keeps-self-tail-call\*: the local would have to be freed after the
  self tail call, which turns the loop into recursion. Rust accepts the
  recursion; a language that promises the loop cannot. A port is in
  `tools/spike/ported/`.

**L. Library (8).** `ok-val`, `err-val`, `unwrap` and `unwrap-or` are
ordinary stdlib functions whose value reads as a view of their argument,
so `(vec-push! out (ok-val r))` stores a part of `r` and
`(unwrap-or (maybe n) (vec-new))` is nobody's: ok-val-of-result,
payload-take-on-a-path, sum-payload-returned-from-a-loop,
param-wrapped-in-sum, param-wrapped-in-sum-other-path,
unwrap-or-fresh-default, ok-val-of-result-local, unwrap-or-any-default.
**Tried** on two: with a `match` in place of the getter
(`(match r (Ok v) (vec-push! out v) (Err e) nil)`),
payload-take-on-a-path and sum-payload-returned-from-a-loop are accepted,
CLEAN, and print what the fixture expects. The fix on the library's side
is getters that consume (`^own`), which is item 5.

**C. Checker limits (26).**

| Shape | Programs | |
| --- | --- | --- |
| Nested field paths, and a part taken out of a dying value through a getter | 9 | global-nested-option, push-rebuild-leftovers, getter-two-deep, field-read-through-alias, fresh-struct-field-read, part-getter, part-leaf-read-value-effect-unit, struct-field-early-return, struct-field-per-arm |
| Function types carry no ownership and no view | 4 | param-box-dropped, builder-callback-result-kept\*, param-part-taken-from-local, lambda-param-view |
| A drop flag: a local moved on one path and kept on another | 4 | deep-sum-take-in-later-binding, local-bound-to-branch, match-handoff-let-bound, struct-handed-on-one-arm |
| A sum of lambdas built in a local and handed out | 3 | closure-sum-field-from-call-taken, closure-sum-field-handed-out, closure-sum-local-lent-then-handed-out |
| A self tail call whose new argument reads the parameter it replaces | 3 | self-tail-call-accumulate-return, self-tail-call-in-effect-program, self-tail-call-word-count |
| The same in a function that also calls itself elsewhere | 1 | self-tail-call-env-evaluator |
| A global rebuilt from a part of itself | 1 | struct-dsum-field-leaks\* |
| A path that ends in `panic` is not known to end | 1 | struct-field-moved-out-then-leave |

What was tried:

- The self tail call (3): `(build (- n 1) (map-assoc m n n))` is refused
  because `m` must be freed before the call and the argument reads it.
  With the argument bound first, `(let [m2 (map-assoc m n n)] (build (- n
  1) m2))`, all three are accepted, CLEAN, and print what the fixture
  expects. The pass could do this itself: evaluate the arguments, free,
  then call. It is the cheapest limit on this list. (This shape was
  expected to be the library's, a persistent map's update. It is not: a
  user function in the argument is refused the same way.)
- self-tail-call-env-evaluator: neither `^borrow` on the environment
  ("a borrowed parameter is kept") nor binding the argument first (the
  message above, for the new local) is accepted. No port found.
- param-part-taken-from-local: `^own` on the four taking parameters
  leaves it refused at `(vec-push! fs f)`, a lambda taken out of a sum.
  The container half of the fixture is accepted; the function half is
  function types.
- struct-field-moved-out-then-leave: a ten-line copy of the path that
  moves and then panics is refused, for a field and for a whole local.

The five ports that came out CLEAN are in `tools/spike/ported/`, and
`bash tools/spike/owned-ported.sh` shows each edit and re-checks it.

Against the estimate this replaces ("the reasons fall in two groups", by
sample): the first group is 74 of 108, not "many"; and the reason a
program gives does not say which group it is in. "Used after it was moved"
is group R in 31 programs and a checker limit in two; "a value is owned on
one path and borrowed on another" is a drop flag in four and group f in
two. The 84 error sites at stdlib lines are all inside a macro the program
called (`vec-free`, `vec-set!`), none in a library function's body.

### What the existing work leaks on

Both flags on the 333 owned programs, one build (run 64's), 2026-12-23:

| | `owned-sig` CLEAN | `owned-sig` LEAK | `owned-sig` REFUSED | Total |
| --- | --- | --- | --- | --- |
| `owned-containers` CLEAN | 204 | 11 | 89 | 304 |
| `owned-containers` LEAK | 4 | 6 | 19 | 29 |
| Total | 208 | 17 | 108 | 333 |

Neither is UNSOUND on any of them. `owned-containers` refuses none. It
leaks on 29, 27 of them with no warning; `owned-sig` leaks on 17, each
with one. Where `owned-containers` leaks, the spike mostly refuses (19 of
29); where the spike refuses, `owned-containers` mostly frees everything
(89 of 108: see "The 108 refused owned programs, one by one" for what
those are). The 11 the spike leaks on and `owned-containers` does not are
all warned leaks of the spike's.

Bytes leaked, summed over the leaking programs: 626,423,608 with no flag,
336,019,488 under `owned-containers` (336,000,000 of it in one program,
owned-drop-keeps-self-tail-call, which leaks a vector on each of two
million turns by design; 19,488 in the other 28), 19,304 under
`owned-sig`. The sums are not like for like: a refused program leaks
nothing.

(Before main's merge, on 304 programs: `owned-containers` leaked on 30,
and on those the spike was 2 CLEAN, 9 LEAK and 19 REFUSED.)

### Why programs are refused

All 108 refusals are `TUR-E0724` (run 58; re-counted 2026-12-23 from
`tur --enable=owned-sig emit-c` on each refused program). A program can be
refused for more than one reason.

| Reason | Programs | Sites |
| --- | --- | --- |
| used after it was moved | 33 | 88 |
| an operand views a value a later operand moves, assigns or changes | 30 | 82 |
| the function's value views a local that ends with it | 13 | 27 |
| a view of a global is passed to a function that may assign a global | 11 | 14 |
| a view of a global is used after a global may have been assigned | 10 | 19 |
| a value nobody here owns is stored where an owner is needed | 10 | 38 |
| a local a self tail call still views would have to be freed after the call | 10 | 19 |
| a part of a local is stored where an owner is needed | 9 | 17 |
| a borrowed parameter is kept | 9 | 27 |
| a value is owned on one path and borrowed on another | 8 | 24 |
| the value of a scope views a local that ends with it | 7 | 15 |
| a view is used after its owner was moved | 7 | 53 |
| a function is called out of a global container while the call may change one | 7 | 19 |
| a value a global (or an unknown call) holds is stored where an owner is needed | 6 | 15 |
| a part of a temporary is kept | 5 | 10 |
| twelve other reasons | 1 to 3 each | 31 |

The table this one replaces counted the 99 refused of the 305, with "used
after it was moved" at 23: 11 of the 13 refusals main's merge added give
that reason.

The "operand in flight" row is a second message on programs already refused
for another reason in all but one case; it is not a cause of its own.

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

**There is no rule yet.** Nested field paths (`(.ys (.inn o))`) only move
one level, through a getter or directly. A getter of one arm of a sum with
two payloads (`ok-val` of a `(Result (Vec int) (Vec int))`) cannot move the
whole. The value of an opaque library function or a typeclass method reached
through a dictionary is "nobody's" and cannot be stored. `handle` clause
bodies are read but not rewritten.

The split between the two groups was estimated here by reading samples of
each reason. Step 5 of "Order of work" then read all 108: 74 are the first
group, 34 the second (26 on the checker, 8 in the library). See "The 108
refused owned programs, one by one".

### Why programs leak

**The 31 that leaked at run 20 (2026-12-18).** (Four of the five in the last
row have since been fixed, and `owned-vec-generic-copy-scalars`, which
started leaking silently at run 25, is clean since run 30, and the fifth,
`owned-container-in-mut-cell-dropped`, since run 32, and
`owned-vec-push-moves` (in the third row) since run 33: 24 leak now.) Each was checked
with `tur --enable=owned-sig check` for a warning, and against the list of
fixtures `--enable=owned-containers` leaks on:

| | Programs | Which |
| --- | --- | --- |
| the existing implementation leaks too, and both warn | 4 | two say "the program can start threads", one "a copy may still be in use", one "no free is built yet" |
| the existing implementation leaks too, and neither says so | 3 | `owned-vec-push-moves`, `owned-maps-local-dropped-kept`, `owned-vec-local-dropped-kept` |
| only the spike leaks, with a warning: a reassigned global whose old value may still be in use | 7 | the rule chosen for the spike (TUR-W0725); the existing implementation counts uses at run time instead |
| only the spike leaks, with a warning: "no free is built yet" for the global's type | 11 | in ten, at least one such global holds a lambda; in one (`owned-global-cstruct-sums`), all hold only containers |
| only the spike leaks, with a warning: a field store that frees nothing | 1 | `owned-global-option-field-store` |
| only the spike leaks, and nothing says so | 5 | `owned-ret-drops`, `owned-unwrap-or-non-container`, `owned-node-sum-closure-elem`, `owned-lambda-param-view-fresh`, `owned-container-in-mut-cell-dropped` (a container in a `^mut` local a lambda captures) -- all five fixed since |

So 23 of the 31 are globals. The ten "no free is built yet" fixtures with a
global that holds a lambda would not become clean if a free were built: a lambda taken out
of a global may be running when the global is assigned, which is the "old
value may still be in use" case, so they would move to the row above it and
keep leaking with a warning (their container-only globals would be freed). A free for them only helps together with a way
to show no such call can be running (the `set!` is in a function no lambda
and no function used as a value can reach). The five in the last row are the
ones that break the rule "a leak is said": nothing reports them.

The one left in that row was fixed in run 32, by a rule of its own rather
than the structural free this paragraph expected: the cell owns its
container (see "The rules"). As first written: a `^mut` local a lambda
captures is rewritten by the compiler into a generic heap cell,
`(TurMutCell v)` (`stdlib/pair.tur`: `(defstruct ^heap TurMutCell [A] (v
A))`), and every read and `set!` of the name into a field read or store on
it. The pass has no free for a generic heap struct that holds a container: a
hand-written `(defstruct ^heap Cell [A] (v A))` holding a vector leaks the
same way. So this fixture waits for the free built from a type's structure
(item 2 of "What is next", slices 2 and 3 of its investigation).

**A local of a type with no free leaks with nothing said** (as it stood
until run 64; since then TUR-W0731 says it for a local that is not `^mut`,
and for a local handed on or captured: "The rules", "Run 64"). The warnings
(`TUR-W0725`, `TUR-W0721`) are about globals. A local whose type the pass
has no free for (`TUR_OSIG_TRACE=1` says `no-glue`), or one handed to a
constructor or call the pass cannot follow (`given`), is not freed and no
warning says so. Making those warn was looked at and not done: of the
owned fixtures the trace names such a local in, two are clean (the base
compiler frees a by-value sum's lambdas itself, and the trace cannot tell),
so the warning would be wrong there.

One of the three the existing implementation leaked silently was the base
compiler's, under any flag: a `^mut` local a lambda captures lives in a heap
cell that nothing freed (8 bytes in `owned-vec-push-moves`). Fixed in run 33
by counting the cell
([owned-place-drop-orphans-captured-mut-cell](../archive/owned-place-drop-orphans-captured-mut-cell.md)).
`owned-vec-push-moves` is clean under both flags and leak-checked.

To redo the table: `bash tools/spike/owned-score.sh --enable=owned-sig` for
the LEAK list, the same with `--enable=owned-containers` for the other, and
`tur --enable=owned-sig check` on each fixture for its warnings.

**The first measurement (72 leaks).** The breakdown below was taken at 70 leaks, with
`TUR_OSIG_TRACE=1` naming the reason where the pass knows it; it has not
been redone since:

| What the trace says | Programs |
| --- | --- |
| an owner whose type has no drop glue, in a program with a lambda | 24 |
| nothing, no lambda in the program | 14 |
| nothing, a lambda in the program | 14 |
| an owner given up (an opaque call, a closure that may escape), with a lambda | 7 |
| given up, and a type with no glue | 5 |
| an owner pinned across a `perform` | about 5 |

The largest group is closures: this pass never frees a closure's
environment, and a container or struct that can reach a closure has no glue
it will call (a view of a closure element is not tracked, so freeing one
would not be safe). That is a missing feature, not a hole -- a leak, as
without the flag. The element-replacement leaks of the first measurement
(27 programs) are gone.

## What the numbers say, and what they do not

Numbers as of run 58 (2026-12-23). The tables in "Results" have every run.

- **The placement half stays small.** `elab_ownsig.c` is 6,396 lines;
  `elab_owned.c` is 37,405. The rules above are the whole of the pass. They
  moved programs in batches of five to forty, not one at a time.
- **Nothing was unsound on these programs** at the end. Every earlier
  unsoundness had a rule as its cause, not a shape: a summary stored in the
  wrong place, a missing consume, a missing "view goes stale".
- **It is not at parity.** Of the 333 owned programs, 208 are clean (17
  leak, 108 are refused). `owned-containers` has not been scored on the 28
  that main's merge added. On the 305 before it, 194 are clean against its
  275 (its 274 of run 33's 304, plus the 305th,
  `owned-place-drop-captured-mut-cell-released`, which its leak check
  passes). It leaks on fewer (16 against 30) but refuses 95,
  where `owned-containers` refuses none. Refusing is allowed (the 2026-12-17
  decision), but most of the gap is those refusals. The largest reason is
  ownership in function types (item 4 of "What is next").
- **Two of the 17 leaking programs say nothing** (run 58):
  `owned-hkt-generic-calls-generic`, the base compiler's own, and
  `owned-unwrap-or-callee-changes-value`, one of the merge's 28, which is
  this pass's (finding 3 of the review in "What is next"). The other 15
  warn.
- **Of the 16 leaks among those 305** (run 44, the same as run 43's), all but one give a warning (runs 34 and 35 had
  every one warning; run 33 had three that said nothing). The one that
  says nothing, `owned-hkt-generic-calls-generic` (refused until run 36),
  is the base compiler's own: with the flag off it leaks the same 1904 B,
  dictionary-dispatch boxes now listed in
  [carrier-sum-option-boxes-have-no-owner](../reported/carrier-sum-option-boxes-have-no-owner.md). Most are reassigned globals, which keep the old
  value and warn (`TUR-W0725`, `TUR-W0721`) by the rule chosen for the
  spike. A `^thread-local` global whose last value a thread exit does not
  free warns `TUR-W0728`. An owner kept across a `perform` in a program
  with a multi-shot handler warns `TUR-W0727`
  (`owned-vec-local-dropped-kept`). A warning on a program does not show
  that everything it leaks is warned for: it was checked per program, not
  per leaked allocation. The probes hold programs that leak with no
  warning, all of them the base compiler's own leak of a captured `^mut`
  cell (`n290`, `n291`: one captured by a `letrec` lambda), and one that
  the base compiler also leaks: a value read back from a constrained
  generic's carrier, from a callee that hands back its parameter, and cast
  to a tracked type makes its caller opaque (`n390`; run 45 made `n299`, a
  callee whose value is fresh, clean:
  [owned-sig-carrier-readback-makes-caller-opaque](../reported/owned-sig-carrier-readback-makes-caller-opaque.md)).
  The captured `^mut` cell shapes the count does not cover are open:
  [captured-mut-cell-uncounted-shapes-leak](../reported/captured-mut-cell-uncounted-shapes-leak.md).
- **Ordinary programs mostly pass.** With the flag forced on and every
  program built with ASan, 4,828 of 4,943 fixtures that never asked for
  ownership pass (run 58; 4,702 of 4,835 at run 36). 94 are refused, and 12
  differ only in `expected.c`. 9 are WRONG: run 33's 7, which are not this
  pass's, and two timeouts. One is `cps-tramp-resume-deep-1m`. The other comes
  and goes: `cps-tramp-resume-multicase-500k` took 71 s built alone with
  ASan at `-O1`, with the flag and without, against its 60 s limit.
  `cps-tramp-resume-deep-1m` timed out at run 50 (it was WRONG at run 34
  too). Under ASan it takes about 58.5 s on both the run-33 and the
  run-34 compiler, against its 60 s limit, so it passes or times out by a
  second either way; built alone at run 50 it took 74 s with the flag and
  78 s without. The 7:
  - five break under ASan alone and fail the same way with the flag off;
  - `cli-run-program-args` compares the compiler's output and sees the
    experiment's warning line;
  - `inline-c-tur-ret-heap-result` was the flag's: measured in step 7, it
    passed under ASan with no flag and was a heap-use-after-free with it
    ([owned-sig-inline-c-result-it-still-holds-is-freed](../archive/owned-sig-inline-c-result-it-still-holds-is-freed.md)).
    This list said until step 7 that both fail without the flag too. That
    was wrong. Since hole 35 it passes with the flag forced on.

  Apart from that timeout, the WRONG list has been the same, fixture for
  fixture, since run 31. Run 35's refused list is run 34's less two
  fixtures, both now passing (`letrec-self-recursive-carrier-vec-return`,
  `letrec-open-existential-env-leak`). Run 36's is run 35's less eleven,
  all now passing: seven of P5's eight fixtures and four that apply a
  `defopaque` (`exists-pack-multifield-struct`,
  `make-struct-phantom-typeparam`, `sized-buf-existential-pack-open`,
  `sized-struct-field-share-accept`); none was added. (Run 34's own summary says 4,687:
  one `PASS` line ran into another.)
- **`UNSOUND 0` here is not a soundness result.** The fixtures were written
  for a different implementation and do not probe this one. 34 holes were
  found and all 34 are closed (next section; hole 34 fully only since run
  62). Hole 30 was a wrong answer
  with no sanitizer error, which the score cannot show. Nearly all of them came from small
  programs written to attack the pass, or from the whole suite run with the
  flag on, not from the score (holes 26, 30, 31, 32 and 34 came from
  generated programs, and 33 from reducing one).
  `owned-probes.sh` keeps the 579 probe programs (579 of 579 as expected
  at run 64; 576 of 576 at run 63; 570 of 570 at run 61; 566 of 566 at run 60; 515 of
  515 at run 58). Since run 59, all but two of the probes
  that are expected to build also say what they print, taken from the
  flag-off build, so a wrong answer fails a probe (before, 24 did; since run 44 its `warns: none` check covers TUR-W0730, which
  it missed in run 43). There are certainly more holes.
- **Generated programs (2026-12-21).** `tools/spike/owned-fuzz.py` writes
  small ownership programs (vectors, a struct and an Option holding one, a
  vector of vectors, lambdas, `^mut` globals of each, field stores, pushes,
  helpers that borrow, return fresh or keep, `if`, loops, `match`, and
  three idioms around views of globals), predicts their output with its
  own interpreter, and checks each under ASan, UBSan and LSan. Seed 10,
  300 programs, on run 41's tree: 124 clean, 31 leak with a warning, 144
  refused, 1 leaks with no warning what the flag-off build leaks too; no
  wrong answer, sanitizer error or silent leak of the pass's own, and the
  flag-off build printed what the model printed for all 300. It can fail:
  with `refuse()` disabled 33 of 100 programs are UNSOUND, with `gkeep()`
  disabled 21 of 200 (the script's docstring has both). Second round
  (same day): lambdas with side effects (print, push, assign globals --
  `gf` included -- and keep), and one to four generated functions per
  program, of one to three parameters of any of those types, calling each
  other with moves of consumed arguments, three in ten recursive through a
  counter. Seed 11, 300 programs: 76 clean, 79 leak with a warning, 140
  refused, 3 the base compiler rejects, 2 leak what the flag-off build
  leaks; no failure, and the flag-off build printed what the model printed
  for all 300. The sabotages: A 28 of 100, B 46 of 200. One refusal real
  code meets: a push into a global whose value comes from a call that may
  assign a global (any call through a function value) is refused as "an
  operand views a value a later operand moves, assigns or changes". Third
  round (same day): effects (every case runs under a handler for `Ask`
  that resumes once; a perform anywhere in a case or in an all-int
  generated function, since the base compiler lowers one nowhere else),
  generics (`ident` and a `pick` of two arguments), and threads (a quarter
  of the programs have a `^thread-local` vector global, and run about half
  their cases each on a thread joined at once). It found hole 26 at its
  first 300 programs. After the fix, seeds 11 and 12, 300 programs each:
  42 and 35 clean, 92 and 107 leak with a warning, 131 and 127 refused, 22
  and 18 the base compiler rejects (a perform it cannot lower, mostly), 13
  and 13 leak what the flag-off build leaks; no failure. Accepted programs
  using each new feature, seed 11: threads 30, the thread-local 36,
  perform 105, generics 143, recursion 75, calls of generated functions
  126, lambdas with side effects 89 (the script prints this tally). The
  sabotages: A 17 of 100, B 29 of 200. One more refusal real code meets:
  a `pick`'s result stored where an owner is needed ("a part of a local"),
  though `ident`'s is accepted. Still outside the vocabulary: inline C,
  handlers that resume twice, and effects in a function with a container
  parameter (the base compiler lowers none), so this is evidence for the
  shapes above only. Fourth round (run 43): three cases
  in ten run under a clause that does not resume, checked against
  TUR-W0730; seed 11, 300 programs: 35 clean, 102 leak with a warning, 131
  refused, 22 the base compiler rejects, 10 leak what the flag-off build
  leaks (each checked against the same program with every clause
  resuming, so an unwarned abort leak cannot hide there); no failure; 101
  accepted programs have an aborting handler. Fifth run (2026-12-23, run
  58's tree): seed 11 again and seeds 13 to 17, 1,800 programs. Seed 11
  gave run 43's counts; the new seeds found hole 30, one unwarned leak
  under a clause that does not resume, and one line where the flag-off
  build and the model disagree (the table is in "What is next"). Sixth run
  (run 59's tree): seeds 13 to 17 again, 1,500 programs. No wrong answer
  of the pass's; the leak and the flag-off disagreement are as they were;
  27 programs are newly refused (the table is in "Run 59").
- **The freeing half is partly addressed.** A free built from a type's
  structure exists for compositions that hold only containers (run 26).
  Everything else still reuses the existing drop glue: lambdas inside, `^heap`
  and recursive types, container elements of such values (item 2 of "What is
  next").
- **Compile time**, on the Debug `tur` (ASan and UBSan), timed for
  `tur check` as the mean of 20 runs, twice, interleaved:

  | Fixture | Flag off | `--enable=owned-sig` |
  | --- | --- | --- |
  | `hkt-stdlib-suite` | 0.173 to 0.176 s | 0.202 s |
  | `structural-eq` | 0.174 to 0.175 s | 0.198 to 0.202 s |
  | `owned-return-in-later-init` | 0.192 to 0.196 s | 0.236 to 0.238 s |

  That is 0.03 to 0.045 s more per file (about 15 to 23 percent). Nothing
  larger was timed, and neither was a Release build. The first measurement,
  on one fixture, was 0.158 s against 0.164 s.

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

Found by the whole-suite run and by probes, after the first measurement:

5. A program that frees a container itself (`mutmap-free`, any `*-free`
   leaf) was freed a second time by the pass. Such a leaf now consumes its
   argument.
6. An argument that reassigns a local an earlier argument of the same call
   had read: the earlier operand dangled. Closed by the in-flight rule.
7. A stale view read through a field (`(. g items)`) skipped the staleness
   check a plain read made.
8. A lambda that discards from a captured container was invisible to its
   maker: an element view held across the call dangled.
9. The base compiler marks a fresh sum box "free after the reader"; the pass
   gave the same box an owner. The emitted C did not compile in the case
   found; in another scope shape it would have been a double free.

Found after the second measurement, by asking why a rule never fired:

10. A call whose value views an argument on one path and a global on another
    was treated as a view of the argument only; held across an assignment to
    that global, it dangled (probe `h1`).
11. The pass walked the entry file's top-level forms and whatever they
    reached by name. Typeclass instance methods, imported modules and
    generated functions are registered on a separate file-scope list and
    were never walked. An instance body could hand a part of its borrowed
    argument to a function that frees what it is given (probe `i3`: a
    use-after-free that compiled). Hole 2 above had only been closed for a
    shape that does not occur. Every form the emitter writes is now walked.
    The same reasoning applies to any body the pass gives up on, which is
    the "unchecked code calls only unchecked code" rule.
12. Inline C that stashes its argument: the caller freed the argument after
    the call (`r7rs-threads-lifecycle` in whole-suite run 4, probe `j1`).

Found while giving lambdas an owner (each was reachable only once a
container of lambdas was actually freed):

13. A local function value called by name was not read as a view: a lambda
    read out of a vector and called after that slot was overwritten was a
    use-after-free (probe `n10`).
14. A function-typed parameter is passed as a {code, data} pair and typed a
    plain word where it is read, so the pass did not see it as a function
    value at all: one lambda handed twice to a function that stores its
    parameter was a double free (probe `n7`). The same blind spot hid the
    lambda's effects from the callee's summary.
15. A handler in a global container that replaces its own slot while it
    runs, then reads what it captured: freed under itself (four `owned-*`
    fixtures, probe `n15`). The existing implementation parks such a lambda
    until its call returns; this pass refuses the call.

Found after that, one by a probe written to attack argument position and
one by the whole-suite run:

16. A lambda in argument position was only lent ("the callee calls it and
    is done"), even when the callee hands its argument back. Stored, the
    call's value was that same lambda, and the local vector it captured was
    freed at the end of the scope under it: a use-after-free (probe `n26`).
    This predates the lambda work; it was reachable from the first cut that
    let a captured owner be freed.
17. The change that lets this pass say "this scope frees its lambda" (above)
    freed a lambda that had been handed to a parameter typed `int`, which
    the callee captured and later freed: a double free in three HTTP
    middleware fixtures (`httpd-mw-compose`, `httpd-mw-compose-of`,
    `httpd-h7-middleware`; probe `n27`). It was never committed: the
    whole-suite run caught it first. This is the "two escape judgements
    must agree" limit below turning out to be real the first time it was
    leaned on.
18. The same limit again, in the change that frees a struct's lambda fields.
    The base compiler also frees the lambda fields of some struct locals,
    and it picks the owner by its own rule: for `(let [g h] ...)` or
    `(let [p (idd o)] ...)` it frees through the alias, where this pass
    frees through the original. Both freed: a double free in three fixtures
    (`fnfield-struct-binder-owns-only-fresh`,
    `fnfield-struct-binder-takes-closure`,
    `fnfield-struct-lent-by-value-freed`). Never committed: whole-suite run
    9's first cut caught it. The pass now takes every struct local it gives
    a role to out of the base compiler's decision, not only the ones it
    writes a free for. The same cut also pushed one effect-using function
    out of the effect backend (a free written after a temporary struct is a
    form that backend does not lower), a build failure in
    `fnfield-of-temp-struct-released`; in a function that may perform, a
    struct whose only owned parts are lambdas is now left to the base
    compiler unless this pass moves it.

Found by reading the existing implementation's whole-program rules against
this pass, not by a test:

19. A plain `^mut` global was freed on reassignment in every program. The
    existing implementation does not free it in a program that can start a
    thread (it warns, TUR-W0721), because another thread may be reading the
    old value: the program's race would become a use-after-free. With this
    pass it did: probe `n44`, one thread reassigning a global vector while
    another reads it, was a heap-use-after-free under ASan. No fixture
    caught it -- none races -- and neither whole-suite run could have. The
    pass now uses the base compiler's own test for "can start a thread" and
    keeps, in such a program, what a `set!` of a plain global replaces and
    any element discarded by a container it cannot see is a local's or a
    `^thread-local` global's (probes `n44` to `n46`). The other two
    whole-program rules of the existing implementation were checked the
    same way and hold: a continuation cannot be resumed twice outside the
    cloneable ones, and an owner live across a `perform` was neither freed
    nor movable here. (It is both now, in a program with no multi-shot
    construct: the rule under "an owner live across a `perform`" above.)

20. **Handing a value on stopped its scope-end free and nothing else.** The
    rule "inline C may keep an argument" meant the caller never freed that
    argument. An overwrite could still free an element of it, and a `set!`
    could still free a global. Seven programs, written to attack a
    different change, were use-after-frees on the committed code:
    a global passed to inline C that keeps the word and then reassigned;
    an element of a local or global vector passed the same way and then
    overwritten (straight-line and in a loop); the same with the overwrite
    or the hand-over inside a lambda; and one with no inline C at all --
    `(set! p vv)` on a reassignable parameter gives one vector two names,
    and an overwrite through `p` freed what a view through `vv` still read.
    The existing implementation refuses the six that pass an element or a
    global to inline C (`TUR-E0720`); the seventh is a use-after-free under
    it as well. No fixture and none of the 143 probes did any of this, so
    no whole-suite run could have caught it. Closed by "what was handed on
    is not freed, whole or in part" above: of the seven, four now leak, two
    keep the global's old value with a warning, and one is refused. Probes
    `n112` to `n132` are these seven and fourteen variants (through a
    getter, a local view, a cast to `int`, a callee, a global struct's
    field, a mutable map, a function defined below the `set!`).

    The change it was found against did not land in that form. It let a
    function whose parameter reaches unread code say "may be kept" in its
    summary instead of taking the parameter over. As first written it was
    unsound in two more ways, both use-after-frees and neither committed:
    the kept parameter could be a global's value, which a `set!` then
    freed, and "reaches unread code" included being stored into a
    reassigned parameter, a second name through which an overwrite freed
    what the caller still viewed. It was rebuilt on the rule above and
    limited to hand-overs to unread code ("a parameter handed to unread
    code does not have to be owned", run 25; probes `n134` and `n135` are
    the two programs).

21. **A callee that takes over a function parameter freed a plain function
    pointer.** A function whose summary says it consumes a `(fn ...)`
    parameter stores the parameter's {code, data} pair in a box that frees
    the data with itself. A lambda that captures nothing, bound by a `let`,
    is a plain C function pointer, and it travels as the data of that pair:
    the box's free then read a "header" out of the function's machine code
    and crashed. The program is five lines -- bind `(fn [x] (+ x 1))`, pass
    it to a function that stores its parameter in a struct, drop the struct
    -- and it had been accepted since the pass first let a parameter be
    taken over. No fixture and none of the 196 probes did it; it was found
    writing attack programs for the rule above. The existing implementation
    already had the answer (a consumed parameter's argument is marked so
    the emitter boxes a bare pointer, and heap-copies a carrier that would
    otherwise be the address of a local); the pass never set the mark. It
    does now, at every call whose callee takes the argument over. Probes
    `n177` to `n180`; fixture `owned-sig-plain-fn-to-consuming-param`.

    The two-holders rule itself was unsound as first written, and that was
    found the same way, before it was committed or run against the suite. A
    lambda that captures a local vector, handed on inside a loop into a
    global and called after the function returned, read a freed vector: the
    loop rule walks the body and then restores every local's state, so the
    lambda was "not moved" again at the end of its scope, counted as having
    stayed there, and the vector it borrowed was freed. A marked lambda now
    never counts as having stayed (probes `n182`, `n183`). A second form was
    closed by leaving it out: a `^mut` name can be assigned a second lambda
    after the mark was written, which would have two holders unmarked
    (probe `n186`, refused).

22. **A partial application's hold on what it captured went unseen.**
    `(at2 v)`, with `at2` taking two arguments, is built as a `let` that
    binds `v` to a capture (`__papc`, `elab_call.c`) around a lambda. The
    capture is typed from `at2`'s signature with its type variables left
    open: `(? ?)` for `(Vec A)`, whose parts are null pointers, which the
    pass read as a ground type that owns nothing. So the capture was not a
    view of `v`, the lambda was not seen to hold `v`, and a partial
    application returned out of the `let` that owned `v` read `v` after
    the `let` freed it (probe `n207`; a plain function, no generics
    needed). It was in the committed spike since the first run; no
    fixture reached it. Found writing attacks for the next item: a
    partial application of a generic function had been refused for its
    own value's type, which hid the plain one. A capture is now tracked
    as the value it binds (`papc_tracked`), and the name a partial
    application is bound to is the lambda's (`pap_let`), as for any
    let-bound lambda. Probes `n207` to `n213`.
23. **A call that names an instance method directly handed nothing over.**
    A method chosen by the type its value must have (`pure`, or a user
    class's method dispatched the same way) is called with no dictionary,
    by the instance method's binding, and that binding does not point at
    the method's FnDef. `callee_summary` therefore read the call as
    unread C: it took nothing, and its value might view any argument. A
    user method that owns a parameter, keeps it on one path and frees it
    on the other then freed what its caller went on to read (probe
    `n303`: a heap-use-after-free under ASan on the run-33 reference
    build; with a dictionary the same call was already right). No fixture
    reached it. Found writing P5's attacks, when `(pure v)` followed by a
    read of `v` was accepted. Such a call is now summarised from the
    method's body (`method_body`), and hands over what its class owns.
24. **A lambda that kept a view of a global did not keep the global.**
    A lambda that may outlive its expression -- stored in another global,
    returned -- and captures a view of a global (`(let [v g] (set! wrap
    (Some (fn [y] (+ y (vec-len v))))))`) is walked capture by capture, and
    a capture whose root is the global root fell through the "not an
    owner" test with nothing recorded. So the global was not kept, and its
    next `set!` freed the vector the lambda still read (probe `n313`: a
    heap-use-after-free under ASan on the run-33 reference build, a
    container global; `n309` is the same with a lambda global). No fixture
    reached it. Found attacking run 37's lambda frees. Such a capture now
    keeps the global, as handing on any part of it does (`give_x`).
25. **A lambda made inside a lambda did not hand on what both captured.**
    A lambda that captures a local vector stores, in a global, a second
    lambda that captures the vector too; the vector's scope ends and the
    stored lambda runs (probe `n321`). Inside the first lambda the
    capture's root is the captured-variable root, and the capture loop
    skipped it as "not an owner", so the first lambda's summary did not
    say it hands its capture on, and the function that made it freed the
    vector the stored lambda still read: a heap-use-after-free under ASan
    on the run-33 reference build too. No fixture reached it. Found
    attacking hole 24's fix, whose first version treated this root like
    the global root for every lambda and so refused
    `region-escape-via-store`, whose inner lambda only runs inside
    `with-region`. A lambda that is stored or returned now marks the
    capture handed on (`gives_cap`); one handed to a callee does not.

26. **A `^thread-local` global's value outlived its thread's exit free.**
    A view of a `^thread-local` container, or of a `^thread-local`
    struct's container field, captured by a lambda stored in a shared
    global: the thread ends, the exit free (`osig_tl_exit_class` in
    `elab_owned.c`, the block free run 40 added) frees the thread's last
    value, and the main thread calls the lambda -- a heap-use-after-free
    under ASan, on the run-33 reference build too (probes `n362`, `n363`).
    `gkeep` had marked the global kept, but only `tl_exit_build`, the path
    for other types, asked. A kept global now has no exit free
    (`osig_global_kept`), and TUR-W0728 says so even when no `set!`
    assigns it. Found by `owned-fuzz.py`'s first threaded programs (seed
    11, program 64); no fixture or probe reached it.

27. **A lambda that kept an argument of a type variable went unchecked
    without a word.** A refusal over a value of a type variable makes the
    function unchecked (opaque). That is safe for a named function, whose
    callers then give their arguments up. A lambda is called through a
    function type, and its callers lend it their arguments whatever it is.
    So a generic lambda that stored its argument -- in a global (probe
    `n409`), in a vector it captured (`n410`), or a partial application of
    `vec-push!` (`n414`) -- was handed a vector its caller freed after the
    call: a heap-use-after-free under ASan, on run 46's and run 50's
    compiler too. Found while making lambdas share their host's plain type
    variables (run 51). A refusal over a parameter of a lambda of the
    program, of a type variable, is now reported; with that off, `n409`,
    `n410` and `n414` are UNSOUND. Over a value the lambda captured it
    still makes the lambda unchecked; no probe found a hole there. Two
    ordinary fixtures are refused for it, wrongly: each discards a partial
    application of `mutmap-set!` (TUR-W0047 says so), which nothing can
    call. `n207`'s partial application of `vec-push!` over a `(Vec int)` is
    refused too: its lambda types the element as a type variable whatever
    it is.

28. **A loop read what it captured after the call had freed it** (run 55).
    The check that a loop's captures are still there ran at the head of the
    call, before its arguments were walked and before the loop's own
    effects. Three programs were accepted and used freed memory: an argument
    of the call moves the captured container (`n428`), the loop assigns the
    global a captured variable views (`n429`), and the loop overwrites an
    element of its argument that a captured variable views (`n430`). All
    three were built and run with the pass as of run 54: UNSOUND. The check
    now runs after all of that. In the tree since run 35, when loops became
    known callees.
29. **A lambda that keeps a `^fat` parameter with no type was said to keep
    nothing** (run 57). An instance method's unannotated parameters,
    `(comp [f g] (fn [x] (g (f x))))` in `stdlib/arrow.tur`, are typed as a
    bare pointer, so the pass did not read them as function values: the
    summary said `comp` kept neither argument and handed back a fresh lambda.
    Freeing that lambda releases both, and the caller freed its own again. A
    struct field (`n470`) and the replaced value of a global struct (`n471`)
    or global function value (`n472`) did that: built and run with the pass
    as of run 56, all three used freed memory. Such a parameter is now a
    function value like any other; `comp` is then opaque, as `>>>` was, and
    those programs are refused. Found by `n111`, which run 57's first version
    broke. It also stops one leak (`n401`).
30. **A fresh argument the callee borrows ran before the arguments written
    before it** (found 2026-12-23 by the generator's seed 13; closed the
    same day, run 59). `(f (nx) (mkc))`: the fresh `(mkc)` is bound to a
    hidden local around the call so it can be freed after it, and so ran
    first. When the two arguments touch the same state the program printed a
    different answer (`1` for `11`), with no diagnostic and no sanitizer
    error. In the pass from its first checkpoint. Fixed by binding the
    earlier operands in order ("The rules"); two more shapes of it turned up
    while fixing: a local handed over that a later argument assigns (read
    last, it handed over the new value; now refused), and a field of a fresh
    struct discarded at the end of a block (bound around the block, so ahead
    of the block's statements; now bound inside).
    [owned-sig-fresh-argument-runs-before-earlier-arguments](../archive/owned-sig-fresh-argument-runs-before-earlier-arguments.md);
    probes `n503` to `n528`.
31. **A global struct with a function field, assigned from inside the
    lambda it holds, freed that lambda while it ran** (found and closed
    2026-12-23, run 60; the generator's seed 13, program 275, in the first
    300 programs after it learned to write a struct holding a lambda).
    `(set! gh (Hd (fn [x] (do (set! gh (Hd ...)) (+ x (vec-len v)))) 5))`,
    then `((. gh f) 1)`: the inner `set!` freed the struct it replaced, and
    the rest of the lambda's body read captured data that was gone. A
    heap-use-after-free. A global of a plain function value and a global
    sum of one were already kept in this case (run 40's rule); a struct
    with a function field is droppable without the lambda-leaf switch that
    rule hangs on, so it was never asked. In the pass since run 57, which
    made a struct's free release its lambdas. Now kept, with TUR-W0725.
    Probes `n533` and `n534`.
32. **A lambda handed to a function that takes it over was freed twice,
    when the caller is compiled through the effects backend** (found and
    closed 2026-12-23, run 61; the generator's seed 18, program 11, in the
    first standing run of 20 seeds).
    `(defn u [p : (fn [int] int)] : int (match (Some p) (Some m) (m 1) (None) 3))`
    owns `p` under the pass: the `Some` it is put in frees it. A caller
    that performs, `(do (perform (Ask 1)) (u (lenf v)))`, still registered
    the lambda for a free at the handler's exit, because the effects path
    reads the base compiler's "this slot keeps nothing" bit, computed
    before the pass ran. The direct emitter read the pass's answer, so only
    the effects path failed. A heap-use-after-free; four ways to write the
    argument all failed. In the pass since a sum of a lambda could own a
    parameter. Probe `n535`.
33. **A lambda that captured a function value taken out of a sum freed it,
    and so did the sum** (found and closed 2026-12-23, run 61; found by
    hand, while reducing the base compiler's double free the generator met
    at seed 1 program 147).
    `(match (T2 (adder 1) (adder 2)) (T2 a b) (let [f (fn [x] (+ x (a 4)))] (+ (f 1) (b 1))) ...)`:
    the base emitter has `f`'s captured data free `a`; the pass frees the
    `T2`, and `a` with it. A heap-use-after-free with the flag only (the
    flag-off build never frees a `Two`). Through a global it failed without
    the `match`'s value being freed at all: a lambda that captured the
    lambda a `match` took out of a global freed it, and the global still
    held it (`n537`; that one fails with the flag off too). In the pass
    since run 57. One probe that was clean is now a 24 B leak with a
    warning (`n315`): it was clean because the capturing lambda freed the
    global's old value. Probes `n536`, `n537`.
34. **A `^mut` struct holding a lambda, named a second time through a
    generic call, in a function that performs: the lambda was freed under
    both names** (found and closed 2026-12-23, run 61; the generator's seed
    34, program 188, in the second standing run).
    `(let [^mut h (mkh 3)] (do (perform (Ask 1)) (let [g (ident h)] 0)))`.
    The flag-off build fails the same way, and without the `perform` too
    ([mut-struct-with-lambda-through-generic-call-freed-twice](../reported/mut-struct-with-lambda-through-generic-call-freed-twice.md)):
    it is the base compiler's double free. It counts as a hole here because
    the pass accepted the program, knew `g` was `h`, and left both frees in
    place; without the `perform` the pass already had it right. Since the
    pass first left these structs to the base compiler. Probe `n538`.
    **Run 61 closed it for `(ident h)` only.** `(pick 1 h (mkh 3))`, one of
    two owners, still used freed memory with the flag on, in four programs
    of run 62's alias matrix. Closed in run 62 by having the pass free such
    a struct itself in a function that performs, which is the cause run 61
    left in place.

The rule that lets a lambda take the container it captures was attacked
with probes before its first whole-suite run. Three use-after-frees, none
committed: a `defer` that reads the container at scope exit, after the
lambda was freed (probe `n58`); the lambda's body making a second lambda
that captures the container and outlives the first (`n59`, `n60`). Each is
now a condition of the rule. One probe crashed for a reason that has
nothing to do with ownership -- it crashes with no flag at all -- and is
filed as `docs/reported/fn-value-from-indirect-call-bound-as-bare-fn-pointer.md`.

The scorer had a hole of its own: a leak report ends the process before its
buffered output is written, so LEAK programs' answers were not being
compared. It now runs them a second time without leak detection. All 89
print the expected output.

## Known holes and limits

**Compile time is bounded for the shapes that were found, not in
general** (step 6, 2026-12-24). A `let` whose value is a `match` on its
own local, a `match` on a named owner and a `while` each walk their body
more than once; nested, they multiplied (finding 4: 8.4 s at eight levels
against 0.18 s with the flag off). A trial's answer is now remembered and
a `while` inside a dry walk walks its body once: sixteen levels of each
take under half a second. One constructed shape still doubles per level
(2.5 s at twelve levels, 10 s at fourteen): a `match` whose arm moves its
payload, nested, with the innermost arm reading every payload above it.
"Step 6" of "What is next".

Soundness (a program this accepts may still be wrong):

- **The order of operands is kept by refusing what cannot be bound** (run
  59). Refused: a function value that is computed (`(adder 3)`, `(ident (fn
  ...))`) before a fresh value the same call reads; an erasing cast over a
  computed value there; a call whose value views a fresh argument, after an
  argument a temporary was bound for; a local handed over that a later
  argument assigns. None of these fires in the suite or the 333 owned
  programs; the first fires in 27 of 1,500 generated programs, which write
  function-valued arguments more than ordinary code does. What is order-free
  is decided by form (a literal, an immutable local, a lambda in place, a
  field of an immutable by-value struct local): if another form can depend
  on when it is read, that is a hole. A field of a `^mut` struct local
  handed over is read where the base compiler reads it, which is after a
  later argument's assignment
  ([field-argument-read-after-later-argument-assigns-it](../reported/field-argument-read-after-later-argument-assigns-it.md),
  the base compiler's).
- **The library's inline C** is a table of names plus a default ("keeps
  nothing but its `^own` parameters; its value may view any argument"). A
  library leaf that stores an argument and is not in the table breaks the
  rule. Inline C outside the library no longer gets that trust for its
  arguments (hole 12) or for its result (hole 35): what it returns is
  nobody's here, read and never freed, unless the function says `^own`
  before its return type. `^own` on a body that returns a container it
  still holds, or one of its arguments, gives one container two owners (a
  use-after-free); the mark is trusted, nothing checks it. For the
  library's own inline C a container result is still taken as new. Inline
  C is also taken not to reach a Turmeric global it was not handed.
- **Unchecked code and function values.** An unchecked body is kept away
  from functions that free under it only for calls by name and through a
  dictionary. A lambda that discards a container's elements, handed to an
  unchecked library function that holds a view of one across the call, is
  not caught. The cure is to have no unchecked library functions: there are
  about 20 in a program that loads only the prelude, each refused for a
  reason in the table above.
- **Walking every emitted body** now follows the two lists the emitter
  writes from. Nothing yet asserts at emit time that every function was
  walked.
- **A type the borrowed drop glue does not recognise is not tracked.** The
  pass asks the existing implementation which types own heap memory and how
  to free them, and that answer is shape by shape: `(Result (Vec int) int)`
  is known, `(Result (Vec int) IoError)` (an opaque newtype in the error
  slot) is not. A value of such a type is never freed, and a container read
  out of one is nobody's: storing or freeing it is refused. Sound, but the
  wrong answer; it goes away with a drop built from the type's structure.
- **The base compiler's own frees** (closure environments, fresh sum boxes,
  `any` payloads) run beside this pass. One overlap was found and closed
  (hole 9). For let-bound lambdas this pass now gives the base compiler
  its answer (moved: do not free; still owned here and only lent: free), so
  those two cases no longer rest on two analyses agreeing. A lambda the
  pass has no answer for is still judged by the base compiler alone, and
  hole 17 was exactly a use the pass counted as a lend that was not one.
  Lambdas inside structs and sums, fresh sum boxes and `any` payloads were
  not audited.
- **A library function that keeps a lambda and frees it later** (the HTTP
  server's handler) is trusted like any library inline C: the pass lends the
  lambda. Storing the same lambda in a container as well would free it
  twice.
- **Assigning a global that holds a lambda** frees nothing, and warns
  (`TUR-W0725`). A lambda called out of a global *variable* is therefore
  not checked against the call assigning that variable. It has to be, the
  day that assignment frees.
- **A view bound before an `if` or `match`** is judged against the state the
  earlier arm left, not the state before the branch. That only refuses more.
- **Threads**: only the rule above (a program that can start a thread
  keeps what a global lets go of). An owner another thread reaches some
  other way -- a raw pointer handed to `thread-spawn-fn` -- is not seen.
- **`rc<T>`, `ref<T>`** values are left to the existing rules.
- **A struct or a sum that holds a lambda and a counted value, in a
  function that may perform, is left to the base compiler** (the rule of
  run 62, `n541`). It leaks where the base compiler leaks, with no
  warning, and its soundness there is the base compiler's. Before run 62
  this was every struct and sum of lambdas in such a function: hole 34
  and the standing leak of run 61 (seed 37 program 76) both came from it.
- **The effects backend reads none of the pass's marks itself.**
  `src/passes/cps_ir.c` and `src/compiler/emit_cps_ir.c` do not mention
  `osig_fn_fate` or `osig_frees_fns`; the direct emitter reads them at
  eight places. What reaches the effects path is what the pass changes in
  the base compiler's own answers (`nonretain_param_mask`, hole 32;
  `fat_captures_borrowed`, hole 33; the `drops_fn_fields` flags of a
  binding it took), and the marks the shared helpers in `emit_expr.c`
  check. Its own decisions to free a let-bound lambda
  (`cps_closure_env_freeable`, `cps_fresh_call_env_freeable`, the landing
  pad's `reap_env`) rest on the base compiler's escape walk alone. The
  matrix of run 62 found no program where the two disagree into an error;
  nothing proves there is none.
- **A program that builds without the flag and not with it** (the one
  shape known is refused since step 8, third part; the limit behind it is
  open). A scope with something to free whose value is a function value, in
  a function the effect backend lowers, where a tail of that value is a
  lambda that captures: `(match (somef 1) (Some v) (fn [x : int] : int (+ x
  k)) (None) ...)`. The error is the effect backend's ("this effect
  operation has no lowering here"), not a refusal that names the cause.
  Tails that capture nothing are handled (the rule of run 63, `n544`). Any
  other free the pass writes that takes a function out of what the effect
  backend lowers would fail the same way; the pass cannot ask that backend
  in advance, which runs after it.
- **Leaks the flag-off build does not have** (open, run 62; warned since
  run 64 in 23 of the 28 matrix programs; measured on the leak gate's
  fixtures in step 8, third part: 29 of 526, 10 with no warning). A
  named lambda moved into a local struct, or handed through `ident`, has
  left its scope as far as the pass can say, so what it captured is given
  up: 24 B where the base compiler frees it (`n543`; 24 of the capture
  matrix's 756 programs). The pass does not follow a lambda into its new
  owner. TUR-W0731 names the captured local now; the 5 it does not are a
  function-typed parameter given up the same way. And, still unwarned, an
  Option whose payload is a struct holding a lambda, live
  across a `perform`: the pass frees the lambda, and the 16 B box is the
  base compiler's to free at the local's scope end, which on the effects
  path it does not (`n542`; the flag-off build leaks 40 B there).
- **A local a global's lambda captured leaks when the global is assigned
  again** (found in run 64, warned). `(set! g (fn [x] ... v ...))` with `v`
  a function value or a struct holding one: the lambda borrows it, the
  next `set!` frees the lambda and not `v` (80 B a call; 104 B with the
  flag off). The fix is to have such a lambda own what it borrows, as it
  owns a container; not built. `n546`.
- **Leaks TUR-W0731 does not say** (run 64; 228 of the 673 leaking matrix
  programs, the table under "Run 64"): an owner the pass has no record of
  (nested `match` on a fresh sum, a function value handed to a call and
  then dropped); a lambda left to the base compiler that the base compiler
  does not free; a `^mut` local of a type with no free; a function-valued
  local handed to a call; a function-typed parameter given up. And `n529`
  (a field handed over that a later argument assigns) and `n542`, which
  the pass has no record of either. Since step 8's ninth part a
  function-typed parameter is freed on a path that hands it to nobody
  and by the lambda that leaves with it. Since the tenth part a `^mut`
  local that holds a lambda frees it when it is assigned (`n605`, clean
  now). Since the eleventh part a one-constructor `defdata` with
  unnamed fields has a free, and the lambda a factory returns owns a
  struct of function fields it captured. Pinned as still silent: that
  local in a handler clause's body (`n617`); a `^mut` local of an
  unnamed-field `defdata` (`n623`, freed since the twenty-third part)
  and such a value nested in another (`n624`); the box an `Option` keeps a struct in, when the `Option` is
  captured by a lambda, nested in another, a struct's field, or handed
  back by a function that performs (`n644`; `n634` and `n542`, the same
  box in a function that performs, were the base compiler's and are
  clean since the thirteenth part); a lambda a call made, written as
  an argument and never a local, where the fifteenth part does not
  bind it (`n655`: in a function that performs, a self tail call's
  argument, a callee that is a function value or generic, a callee
  that hands it back; `n650`, a callee that only calls it, is clean
  since that part, and the closures a chained call on a curried
  function makes since the fourteenth); a lambda written in place and
  handed to a `^fat` parameter the callee lends to a lambda of its own
  (`n657`: 24 B a call more than with no flag in the sixteenth part,
  the same as with no flag since the seventeenth; its other half, a
  lambda a generic callee hands back through a generator, is open); a
  `^fat` parameter handed back as a bare pointer (`n659`, the same
  with no flag); a lambda handed back as a bare pointer whose inner
  lambda captured a second name of a `^fat` parameter (`n661`: twice
  what it leaks with no flag); a lambda handed back by a function that
  performs,
  under a handler that resumes twice (`n651`); a `^mut` local that
  holds a sum of two lambdas (`n652`, freed since the twenty-third
  part); a partial application a later
  lambda captured (main's
  `kept-partial-application-env-captured-by-lambda-leaks`, the same
  with no flag); a struct with a function
  field beside a boxed sum of lambdas, where the base compiler frees
  nothing of it (`n637`: captured by a lambda that stays, a `^mut`
  local, the box a parameter, inside another struct, built by an `if`,
  the field given a second name); and a lambda in an `Option`
  made in a continuation after a `perform` (generator seed 96, programs
  172 and 272; seed 97, program 25; seed 98, program 33 and seed 99,
  programs 106 and 135, not read; seed 101's two were read and are
  `n652`).
- **Effects**: in a program that can resume a continuation twice (it has a
  `^multishot` or resumable-payload handler case, a cloneable or
  serializable capture, or `call/cc`), or one compiled as a shared library
  or a split unit, an owner live across a `perform`, or across a call to a
  function that may perform, is pinned (never freed). The test is per
  program, not per handler: one `^multishot` case anywhere pins every
  function that performs. In any program, a handler that never resumes
  leaks what the continuation held (probes `n92`, `n94`). Since run 43
  TUR-W0730 says so where an owner is live across such a perform
  ([owned-sig-non-resuming-handler-leaks-silently](../reported/owned-sig-non-resuming-handler-leaks-silently.md));
  the free itself, through the unwinders the effect backend already runs
  for an abandoned frame, and what the warning does not see yet (an
  abortive `shift`), are
  [owned-sig-free-on-abort-plan](owned-sig-free-on-abort-plan.md).
- **A captured `^mut` cell that owns its container, under effects: not
  tested.** The case that would break the run-32 rule is a handler that
  writes the cell (through a writer lambda) while a callee holds a read of
  it lent across a `perform`: the `set!` would free the container the
  callee still reads. No such program compiles today -- a function with a
  `(Vec int)` parameter or local leaves the CPS backend's subset, and then
  can neither `perform` nor install a handler (the attacks tried it three
  ways, generic and lambda-only included). The rule does not check for
  it: if that limit is lifted, a read lent to a callee that may perform
  must not count as lent.
- **Generators**: the body of a `gen` is not rewritten, so a container local
  of it is never freed (probe `n95`).
- **A method that owns a value of its class's type parameter** and does
  not hand it on, on some path, leaks it there (P5, run 36). In the
  program's own instances `TUR-W0729` says so (`n296`); in the library's
  it is silent. `(pure v)` at `Schema` hands `v` to inline C that keeps
  it, which is the library's convention and leaks it as before.
- **A value read back from a constrained generic's carrier** and cast to a
  tracked type makes the function that casts it opaque, so nothing in it
  is freed, unless the callee's summary says the value is owned (run 45,
  `n299` clean). Still open: a callee that hands back its parameter
  (`n390`; the base compiler leaks the same):
  [owned-sig-carrier-readback-makes-caller-opaque](../reported/owned-sig-carrier-readback-makes-caller-opaque.md).

Behaviour:

- A hidden temporary is evaluated before its call's other arguments.
- An owner live on a panic path leaks.
- A boxed sum's node leaks on a `return` inside the arm that took it apart.
- `match` take mode walks the arms twice; nested, that is exponential.
- One level of struct field can move out; so can a field of a field of a
  fresh struct, when the inner struct sits inline (not behind a box).
- Function values have one convention, and function types cannot state
  another.
- A sum that holds a lambda (`(Option (fn ...))`, `(Result (fn ...) int)`)
  is tracked, and this pass frees it only as the value a `set!` of a global
  replaces (run 37; the base compiler frees a local one when it never
  leaves its scope). Globals it still keeps are in
  [owned-sig-global-lambda-shapes-leak](../reported/owned-sig-global-lambda-shapes-leak.md).
  Never freed by this pass: a `^heap` struct that holds
  one, and a struct that is an element of a container (the container frees
  the element's box, not the lambda in it). A by-value struct local or
  parameter, a vector and a mutable map of lambdas are freed.
- The free built from a type's structure does not reach four places. A
  container whose *elements* are such a type (`(Vec Scene)`) has no
  element free: the container's buffer is freed and each element is lost
  (probe `n164`, marked `leak`). A type it stops at (one that holds a
  lambda, a `^heap` or recursive type, a by-value sum inside another sum)
  is tracked and never freed, as before. And a generic function's body
  frees nothing whose type is a type variable. A generic function that handles a
  value of a bare type variable as an owner is checked only when every
  call fills its type variables with machine words and it has no
  typeclass constraint (run 30); otherwise it is unchecked and what it is
  handed is given up.
- A lambda with two holders is kept only when a `let` binds it or it is
  a `^fat` parameter (run 29). A plain function-typed parameter used after
  the function handed it on is still refused (probe `n200`): it arrives as
  a {code, data} pair whose data word can be a bare code pointer, with no
  header to mark. So is a struct that holds a lambda and is used after it
  moved, and a `match` binder.
- A lambda the caller gives up because a callee may keep it (a spawn, code
  the pass has not read) gives up what it captured: a local container it
  captures is not freed by the pass, and is freed only if the base
  compiler's own frees reach it. Spawning a lambda over a local vector
  leaks the vector, unwarned, exactly as it does with the flag off (probe
  `n193`). (Run 27 had a worse form of this, closed in run 28: a named
  lambda handed to a function that spawns it was itself never freed.)
- A lambda only lends what it captures when a `let` binds the lambda
  itself to a name. One that reaches its name through a branch, a call or
  a struct pins what it captures (never freed), as does any lambda that
  captures another lambda.
- A lambda moved on one path and only called on another is not freed on
  the path that only called it (probe `n34`).
- A local a let-bound lambda captured is kept, not freed, when the scope
  ends in a tail call that is handed any function value.
- A handler that changes the table it was called out of is refused; the
  existing implementation defers the free instead.
- `TUR-W0725` is about the `set!`, not about a leak it has seen: a global
  assigned exactly once from a first value that owns nothing (a lazy
  start-up `set!`) still gets it, though nothing leaks there.
- A `^thread-local` global's last value is freed when its thread ends
  unless a part of it is held elsewhere or its type is a plain copy that
  shares a box (`(Option Pos)`), a counted handle, or a struct of a lambda
  inside another type (run 40); those are lost with the thread, and said
  (`TUR-W0728`, once per global, only in a program that can start a
  thread). A global's last value
  at program exit is not freed and is not counted as a leak.
- **A lambda behind a constructor field the sum boxes is not seen.**
  `tracked` (and `holds_closure`) read a constructor field's full type, and
  a struct a sum boxes is stored as its node's word with no full type, only
  `erased_adt`. So a `(defdata Slot (Full Handler) (Empty))` whose `Handler`
  holds a lambda is not tracked: a global of it frees nothing at a `set!`.
  Since run 34 that global warns (`TUR-W0725`; probe `n262`), through a
  check that follows `erased_adt` for the warning only. Making `tracked`
  follow it changes what the pass frees, and was not done: a lambda behind
  such a box is exactly the "a call through the old value may still be
  running" case. A local of such a type, or of a struct with a field of one,
  is left to the base compiler, as with the flag off. Tracking it was tried
  at run 57 and backed out: a struct keeps such a field as a pointer to a box
  of its own, and once the lambda is taken out nothing here frees the box.
- The box of a sum that boxes a struct of containers is still lost when a
  `match` takes the payload out of a reassigned local (probe `n73`), on an
  early `return` written before the local's first `set!` (probe `n74`), and
  for such a sum in a field of a struct local that is reassigned.
- **A lambda passed for a parameter a lambda keeps is never freed**, nor
  what it captured (runs 47, 48; `TUR-W0726` says so once per parameter).
  The mark that makes it sound is a run-time one on the box, and nothing
  counts who still holds it. Neither is a plain function parameter handed
  to a callee that may keep it: its holder gives it up. On the 305 owned
  programs and the whole suite this freed nothing less than run 46 did
  (every verdict and every leak's bytes the same), but it is a new way to
  leak, and the warning is on the keeping lambda, not on the caller that
  gives up.
- **A box minted for an untyped `^fat` parameter is given up even when the
  callee only calls it**: `(defn call-bare [^fat g x : float] (g x))`
  types `g` as a word, which a summary reads as "may keep". Through an
  instance method that leaks the 24 B box that flag off frees (probe
  `n401`, `poly-to-fat-bare-fat-sink`), silently. Run 46 leaked the same;
  it is older than runs 47 and 48.

## What is next

Reviewed 2026-12-23, after run 58. The review comes first, then the roadmap
and the order of work. The numbered work items the rest of this plan refers
to ("item 4 of What is next") follow, unchanged in number, with their history.

### Review of runs 55 to 58 (2026-12-23)

What was read: the four slices since main was merged (`9558de35` to
`a86d8e82`): 262 changed lines of `elab_ownsig.c`, 9 of `elab_owned.c`, 10
of `emit_expr.c`, probes `n420` to `n483`, and the saved logs of runs 57 and
58. What was run: 29 attack programs at the newest rules, the generator on
this tree (seed 11 again, and seeds 13 to 17, never run before), all probes
and the score.

Findings, the worst first.

1. **A wrong answer (hole 30; closed in run 59).** `(f (nx) (mkc))`, where
   `(mkc)` is fresh and `f` only borrows it: the pass binds the fresh value
   ahead of the call, so it runs before `(nx)`. A program whose two arguments
   touch the same global prints `1` where the base compiler prints `11`. No
   diagnostic and no sanitizer error. The generator found it at its fourth
   seed (seed 13, program 140; seeds 10 to 12 do not write it). It has been
   in the pass since its first checkpoint (2026-12-17), so every run's
   "UNSOUND 0" was true of the programs scored and not of the pass. Open:
   [owned-sig-fresh-argument-runs-before-earlier-arguments](../archive/owned-sig-fresh-argument-runs-before-earlier-arguments.md);
   probes `n503` to `n505` held it. **Closed in run 59** (below).
2. **The probes could not have seen it.** `owned-probes.sh` judged a probe
   by the sanitizers alone and never compared what it printed. It now reads
   a `;; prints:` line. At the review only four new probes had one. **Since
   run 59, all but two of the probes expected to build have one** (416
   of 418 at run 60; below).
3. **Two leaking programs say nothing, not one.** The plan said every leak
   but the base compiler's warns. `owned-unwrap-or-callee-changes-value`
   (one of the 28 programs main's merge added) leaks 10,584 B with no
   warning; with the flag off 15,344 B, under `owned-containers` nothing.
   Reduced: `(vec-len (unwrap-or o d))` with `o` and `d` locals leaks 112 B.
   The value is either argument, so both are given up, the same cause as
   [owned-sig-view-of-either-owner-leaks-silently](../reported/owned-sig-view-of-either-owner-leaks-silently.md),
   which now has this shape. `unwrap-or` with a container default is
   ordinary code.
4. **Compile time grows about 3.3 times per level of one nesting.** A `let`
   whose value is a `match` on one of its own locals, bound by another
   `let` (run 56's rule), is walked twice dry before it is walked for real,
   and the `match` inside once more. Nested, the walks multiply:

   | Depth | Flag off | `--enable=owned-sig` |
   | --- | --- | --- |
   | 2 | 0.18 s | 0.20 s |
   | 4 | 0.17 s | 0.24 s |
   | 6 | 0.18 s | 0.74 s |
   | 8 | 0.18 s | 8.35 s |

   (`tur emit-c` on the Debug build, one run each.) The `match` trial and
   the dry walk of a `while` body were there before and each double per
   level; run 56 added a third factor. No fixture nests deep enough to
   show it in the suite's time. **Fixed in step 6 for these three shapes**
   (0.28 s at depth 8, 0.33 s at 16); one constructed shape is left.
5. **The one-minute checks could not see run 57's regression.** 19 fixtures
   failed in the 40-minute suite on a C warning `tests/run.sh` treats as a
   failure. The score never looked at C warnings: run 57's saved logs have
   three owned programs with one, all scored CLEAN. The score now prints a
   `CCWARN` count (0 at run 58), and both scripts check the four warnings
   `tests/run.sh` checks, `-Wfloat-conversion` included.
6. **No hole in the three newest rules themselves.** 29 programs attack the
   lambda freed through its header (one read out of a vector, handed back
   by a function on one path only, through a generic identity, by a lambda
   that captured it, through an alias), the branch free (in a loop, read
   after the join, nested branches, a second lambda that captured the
   first) and the field a `match` takes out (in a loop, matched again, the
   struct then lent, returned, pushed, captured or moved to another name).
   The base compiler rejects 2. Of the other 27, 9 are refused and 18 are
   accepted; each accepted one prints what it prints with the flag off,
   with no sanitizer error. 19 are kept as probes `n484` to `n502`. This
   is the same kind of evidence as before: the shapes someone thought of.
7. **The generator does not write what runs 44 to 58 added.** Seed 11 gave
   the counts it gave at run 43 (35 clean, 102 leak
   with a warning, 131 refused, 22 the base compiler rejects, 10 leak what
   the flag-off build leaks). Its vocabulary has no struct or sum holding a
   lambda, no lambda handed out of a branch, no loop that hands back what
   it captured, no field taken out by a `match`. It is evidence for the
   rules up to run 43 only. And it had run three seeds; the fourth found
   hole 30. **It writes them since run 60**, and its first 300 programs
   found hole 31 ("Run 60", below); its first standing run of 20 seeds
   found hole 32 ("Run 61").
8. **Two frees of the emitter are not gated on the new mark.** Four of its
   let-binding frees skip a local the pass frees (`osig_frees_fns`).
   `let_binding_vsp_glue` and the two `fnfld` frees do not. Probes `n489`,
   `n460` and `n461` and the suite under ASan show no double free, but why
   those two never meet the pass's free was not traced.
9. **Each slice now moves one to three programs.** From run 46 to run 58,
   leaving out the 28 programs the merge added: the owned score went from
   190 clean to 194, and the ordinary suite from 93 refused to 78 of those
   93 (and from 16 to 14 of the merge's). 12 runs, 21 programs, each run a
   40-minute suite. The function-type slices of runs 44 and 45 moved 18 in
   two runs; nothing since has moved more than seven.
10. **"Function types are the largest cause of refusals" is true only of
   ordinary programs, and narrowly.** By first error, of the 94: the four
   function-value messages 17, "used after it was moved" 14, a value a
   closure may still hold 9. Of the 108 owned programs, counting a program
   under every reason it gives: "used after it was moved" 33, an operand
   in flight 30, the function's value views a local 13, and the
   function-value messages 2. Most of the 108 ask for two
   owners by construction (see "Why programs are refused"); a rule for
   function types moves few of them.
11. **The beta items below were proposed at run 40 and are as they were**,
   apart from the generator: the slices since were all toward parity.
12. **A leak under a clause that does not resume goes unwarned for one more
   shape.** Seed 17, program 253: an owner bound from a generic call's
   value, live across a `perform`, leaks 56 B with no TUR-W0730 (the base
   compiler leaks the same bytes). Reduced to probe `n507` and added to
   [owned-sig-non-resuming-handler-leaks-silently](../reported/owned-sig-non-resuming-handler-leaks-silently.md).
   **Warned since run 60**: the leak was of two hidden locals of the pass,
   which the warning skipped ("The rules").
13. **One generated program prints a different line than the generator's
   model with the flag off too** (seed 16, program 106: line 5 is 4, the
   model says 3). It is the base compiler's bug or the model's, not this
   pass's. **Read at run 60: the base compiler's.** `(use (a 1) (mkf 2) (a
   3))`, `mkf` returning a closure, runs `(mkf 2)` first: the closure
   argument is bound to a temporary around the call, hole 30's mistake in
   the base compiler's own hoist. Filed as
   [fresh-closure-argument-runs-before-earlier-arguments](../reported/fresh-closure-argument-runs-before-earlier-arguments.md).
   With the flag the program prints the same wrong order: the hoist is made
   before this pass runs. The generator now reports a program whose two
   builds agree against the model as WRONG(base), a note to read and not a
   failure of the run.

The generator's six runs on this tree, 300 programs each:

| Seed | Clean | Leak, warned | Refused | Base rejects | Leaks what the base leaks | Failures |
| --- | --- | --- | --- | --- | --- | --- |
| 11 | 35 | 102 | 131 | 22 | 10 | 0 |
| 13 | 43 | 85 | 140 | 15 | 16 | 1 wrong answer (hole 30) |
| 14 | 32 | 89 | 141 | 22 | 16 | 0 |
| 15 | 34 | 96 | 136 | 19 | 15 | 0 |
| 16 | 28 | 113 | 131 | 15 | 12 | 1 wrong with the flag off too (finding 13) |
| 17 | 29 | 115 | 127 | 14 | 14 | 1 unwarned leak (finding 12) |

No program used freed memory.

### Run 59 (2026-12-23): hole 30 closed, every probe says what it prints

Steps 1 and 2 of the order of work.

- **Hole 30 is closed.** The rule is in "The rules" (operands keep their
  order); the two further shapes found while fixing it are in "Holes
  found", 30. Checked by 26 new probes, by the probes' new output check,
  by the suite with the flag forced on (4,830 pass, the same 94 refused, no
  new wrong answer, no build failure) and by the generator (below). The
  default suite, flag off, was run on this tree: the count is in "Results".
- **411 probes say what they print** (416 at run 60). `tools/spike/owned-probe-prints.py`
  builds each probe that is expected to build with the flag off and writes
  what it prints as its `;; prints:` line. Two have none: `n337` does not
  build with the flag off, `n392` prints nothing. All 561 probes were as
  expected with the flag on, so none of the 411 prints another answer than
  the base compiler's. `owned-probes.sh` had not been reading a leaking
  run's output at all (LeakSanitizer ends the run before standard output is
  flushed to a file); it now runs such a probe once more without the leak
  check. Without that the 140 leaking probes would have gone unchecked.
- **Two more leaks that say nothing**, neither from this change, both kept
  as probes that expect the leak and no warning:
  - `n529`: a field handed over while a later argument assigns the same
    field, 56 B (the base compiler leaks 112 B).
  - `n530`: a fresh value read inside the argument of a `perform`,
    `(perform (Ask (vec-len (vec-of 1 2))))`, 56 B with the flag and
    without. The generator's seed 14 (program 127) shows it now because
    the program builds only with the flag: the bound operand puts a
    performing call in a form the effect backend lowers.
- **A base-compiler bug, filed**:
  [field-argument-read-after-later-argument-assigns-it](../reported/field-argument-read-after-later-argument-assigns-it.md).
  No flag: prints `8` for `6`.
- **The cost in refusals**: none in the suite or the owned programs; 27 of
  1,500 generated programs, all "a function value is computed before a
  fresh value the same call reads".

The generator on run 59's tree, 300 programs each (run 58's counts are in
the table above):

| Seed | Clean | Leak, warned | Refused | Base rejects | Leaks what the base leaks | Failures |
| --- | --- | --- | --- | --- | --- | --- |
| 13 | 42 | 82 | 145 | 15 | 16 | 0 |
| 14 | 31 | 87 | 144 | 20 | 17 | 1 unwarned leak (`n530`; the base does not build the program) |
| 15 | 33 | 93 | 141 | 18 | 15 | 0 |
| 16 | 25 | 112 | 138 | 13 | 11 | 1 wrong with the flag off too (finding 13) |
| 17 | 29 | 112 | 132 | 14 | 12 | 1 unwarned leak (finding 12) |

### Run 60 (2026-12-23): the generator learns runs 44 to 58, and finds hole 31

Step 3 of the order of work.

- **The generator's vocabulary** (`tools/spike/owned-fuzz.py`, its fifth
  round): a struct holding a lambda, with a global of one; a sum holding a
  lambda, with a global of one, and a sum of two; a struct with a sum
  field; `match` and `if` as values of any type, so a lambda, a payload or
  a field is handed out of one branch; a `letrec` loop that fills the
  vector it captured and hands it back. These are the shapes finding 7
  listed. Counted over the 12,000 programs of run 61's two standing runs
  ("Run 61"): 53% are refused (about four in ten before the new shapes),
  and of the programs it accepts about nine in ten use a struct or a sum
  holding a lambda and a `match` as a value, six in ten an `if` as a
  value, four in ten the loop, a third a field taken by a `match`.
- **Hole 31, in its first 300 programs**: a global struct with a function
  field, assigned from inside the lambda it holds, freed that lambda while
  it ran ("Holes found", 31). Closed.
- **The three failing seeds of run 59 are settled.**
  - Seed 14 (`n530`): a fresh value inside a `perform`'s operand leaked
    with no warning. It is now freed ("The rules").
  - Seed 17 (finding 12, `n507`): a hidden local live across a `perform`
    had no warning. It has one now.
  - Seed 16 (finding 13): the base compiler's bug, filed.
- **It can still fail.** The three sabotages of the generator's header,
  against the new generator: with `refuse` off, 9 of 100 programs read
  freed memory (17 with the last generator); with `gkeep` off, 21 of 200
  (29); with the TUR-W0730 warning off, 2 of 150 leak unwarned (1 of 80).
  **A fourth was not caught**: with run 59's order rule off, 300 programs
  of seed 13 showed no wrong answer. A wrong order shows only when two
  operands of one call touch the same state, and generated programs rarely
  do that: the last generator met hole 30 once in 1,800 programs. For that
  rule the evidence is the probes `n503` to `n528`, not the generator.

### Run 61 (2026-12-23): two standing runs of 20 seeds, holes 32 to 34

Step 3's bar: 20 seeds of 300 generated programs with no failure. It was
run twice and **met neither time**.

**First run, seeds 1 to 20, on run 60's build.** 6,000 programs: 2,133
accepted, 3,166 refused, 701 the base compiler rejects.

| Seed | Clean | Leak, warned | Refused | Base compiler rejects | Leaks what the flag-off build leaks | Failures and notes |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | 29 | 72 | 148 | 35 | 15 | **1**: program 147, the base compiler's double free |
| 2 | 23 | 82 | 157 | 32 | 6 | none |
| 3 | 27 | 82 | 142 | 38 | 10 | a wrong answer the flag-off build gives too (program 175) |
| 4 | 25 | 78 | 147 | 45 | 5 | none |
| 5 | 24 | 77 | 152 | 39 | 7 | **1**: program 132, the same double free |
| 6 | 19 | 69 | 173 | 36 | 3 | none |
| 7 | 32 | 77 | 161 | 20 | 10 | none |
| 8 | 21 | 84 | 148 | 38 | 9 | none |
| 9 | 22 | 73 | 159 | 33 | 13 | none |
| 10 | 18 | 62 | 176 | 38 | 6 | none |
| 11 | 20 | 81 | 151 | 38 | 10 | none |
| 12 | 29 | 63 | 158 | 41 | 8 | **1**: program 115, an unwarned leak the flag-off build has too |
| 13 | 26 | 70 | 161 | 36 | 7 | none |
| 14 | 27 | 70 | 166 | 29 | 8 | none |
| 15 | 27 | 73 | 159 | 31 | 9 | a wrong answer the flag-off build gives too (program 214) |
| 16 | 23 | 78 | 156 | 36 | 7 | none |
| 17 | 23 | 78 | 164 | 30 | 5 | none |
| 18 | 24 | 81 | 154 | 33 | 7 | **1: program 11, hole 32** |
| 19 | 21 | 66 | 167 | 41 | 5 | none |
| 20 | 18 | 73 | 167 | 32 | 10 | none |
| **all** | **478** | **1,489** | **3,166** | **701** | **160** | 4 failures, 2 notes |

- **Seed 18 program 11 is hole 32** ("Holes found"): a use of freed memory
  with the flag only. Closed.
- **Seeds 1 and 5** read freed memory with the flag on and off: the base
  compiler's double free of a lambda that a lambda captured out of a
  `match`. Reducing it showed the pass had its own form of it, with the
  flag only: **hole 33**. Closed, and with it the base compiler's form is
  gone when the flag is on.
- **Seed 12 program 115** leaks 160 B with no warning. The flag-off build
  of it cannot be built (it has a `perform` only the pass's rewrite makes
  lowerable), so the generator had nothing to compare. With each `perform`
  replaced by the value its clause resumes with, the flag-off build leaks
  648 B and the flag-on build the same 160 B: a leak the base compiler has
  too. The generator now makes that comparison itself.
- **Seeds 3 and 15** print what the flag-off build prints, and both are
  wrong: two base-compiler bugs ("Order of work", the table of six).

**Second run, seeds 21 to 40, on the build with holes 32 and 33 closed.**
6,000 new programs: 2,119 accepted, 3,175 refused, 706 the base compiler
rejects.

| Seed | Clean | Leak, warned | Refused | Base compiler rejects | Leaks what the flag-off build leaks | Failures and notes |
| --- | --- | --- | --- | --- | --- | --- |
| 21 | 22 | 81 | 152 | 36 | 9 | none |
| 22 | 28 | 68 | 160 | 36 | 8 | none |
| 23 | 30 | 73 | 146 | 34 | 17 | none |
| 24 | 21 | 73 | 157 | 39 | 10 | none |
| 25 | 31 | 79 | 139 | 41 | 10 | none |
| 26 | 20 | 84 | 145 | 44 | 7 | none |
| 27 | 25 | 81 | 151 | 37 | 6 | none |
| 28 | 16 | 85 | 156 | 37 | 5 | the filed `if` wrong answer (program 96) |
| 29 | 21 | 80 | 158 | 31 | 10 | none |
| 30 | 20 | 66 | 173 | 31 | 10 | none |
| 31 | 28 | 74 | 161 | 32 | 5 | none |
| 32 | 17 | 72 | 168 | 36 | 7 | none |
| 33 | 19 | 79 | 165 | 33 | 4 | none |
| 34 | 35 | 69 | 156 | 31 | 8 | program 188: a use of freed memory the flag-off build has too, **hole 34** |
| 35 | 31 | 64 | 164 | 34 | 7 | none |
| 36 | 22 | 66 | 171 | 35 | 4 | the filed `if` wrong answer, twice (programs 205, 283) |
| 37 | 24 | 75 | 164 | 29 | 7 | **1**: program 76, an unwarned leak; by hand, the flag-off build's |
| 38 | 27 | 57 | 168 | 39 | 8 | program 163: a crash the flag-off build has too (filed) |
| 39 | 22 | 61 | 174 | 36 | 7 | none |
| 40 | 25 | 85 | 147 | 35 | 8 | none |
| **all** | **484** | **1,472** | **3,175** | **706** | **157** | 1 failure, 5 notes |

- **Seed 34 program 188 is hole 34**: a use of freed memory, flag on and
  off. The base compiler's double free, which the pass had the knowledge
  to stop and did not. Closed.
- **Seed 37 program 76 leaks 96 B with no warning, and stands as a
  failure.** `(let [t (pick 8 (T2 ...) (T2 ...))] 0)` in a function that
  performs: a sum of lambdas there is left to the base compiler, which
  frees neither. The same shape by hand leaks the same 96 B with the flag
  off, and nothing with the flag on once the `perform` is taken out. So it
  is the limit "a struct or sum of lambdas in a function that performs is
  left to the base compiler", with no warning. The generator could not
  attribute it: the flag-off build of the whole program does not build,
  and one of its clauses does not resume, so the `perform`s cannot be
  resolved.
- **Seeds 28 and 36** (three programs) are the `if` wrong answer already
  filed from seed 15. **Seed 38 program 163** crashes with the flag on and
  off: a fifth base-compiler bug, filed.

**What the programs use.** Of the 4,252 accepted programs of the two runs:
a sum holding a lambda in 91%, a `match` as a value in 88%, a struct
holding a lambda in 85%, `perform` in 69%, an `if` as a value in 59%, a
loop handing back what it captured in 42%, a field taken by a `match` in
36%, threads in 21%. 53% of all programs are refused; the commonest reason
is "a value is owned on one path and borrowed on another" (719 of the
first run's 3,166), which the new branch-valued shapes produce.

**After the fixes.** The six flagged programs of the first run, re-run on
the build with holes 32 and 33 closed: seeds 1, 5 and 18 no longer read
freed memory; seeds 3, 12 and 15 are the base compiler's, as above. Seed
34 program 188 runs with no error on the build with hole 34 closed (it
leaks 24 B, with warnings). Seeds 34 to 38 were run again on that build,
1,500 programs: the same counts as before in every class but that one
program, the seed 37 leak still there, and the seed 38 crash now reported
as a sanitizer error the flag-off build has too (the generator had read an
ASan `SEGV` as a wrong answer). Seeds 21 to 33, 39 and 40 were **not** run
again after hole 34's fix; the score, the probes and the suite were.

**What this says about the bar.** 12,000 programs found three holes of the
pass (32, 34, and 33 by way of a base bug), one unwarned leak that is a
known limit, and five base-compiler bugs, four of them new reports. Each run of 20 seeds found a new
hole, so there is no reason to think a third would not. The rate is about
one hole in 4,000 programs, down from one in 300 when the new shapes were
first added (hole 31). All three holes are where the pass and the base
compiler both think they decide a free: the effects path's reap (32, 34)
and a lambda's captured handles (33). Review finding 8 named that seam
for two frees of the direct emitter; the effects path has its own readers
of the base compiler's answers, and nobody has listed them.

### Run 62 (2026-12-23): the effects path, shape by shape

Run 61 ended with "list every place the effects path reads the base
compiler's answers and gate each on the pass's". Two things were done
instead of a list, because a list of sites says nothing about which of
them disagree.

**By reading.** The effects backend does not read the pass's marks at all
("Known holes and limits"). So no site there is gated; the pass reaches it
only by changing what the base compiler concluded.

**By testing.** `tools/spike/owned-matrix.py` writes every combination of
a few shapes for the one kind of value all three holes were about -- a
function value, bare, in a struct, in a sum of two, in an Option -- and
builds each program with the flag and without, under ASan. Three matrices:
a value handed to a callee (336 programs), a lambda that captures the
value (588, then 756), a second name for the value (960). Each has the
same body with and without a `perform`.

| Matrix | Build | Clean | Leak | Refused | Memory error, flag only | Memory error, flag on and off | Leaks more than flag off |
| --- | --- | --- | --- | --- | --- | --- | --- |
| handoff, 336 | run 61's | 219 | 117 | 0 | 0 | 0 | 0 |
| | run 62's | 234 | 102 | 0 | 0 | 0 | 0 |
| | flag off | 76 | 260 | 0 | | | |
| capture, 588 | run 61's | 228 | 334 | 14 | 0 | 12 | 27 |
| | run 62's | 309 | 253 | 14 | 0 | 12 | 1 |
| | flag off | 192 | 360 | 14 | | 22 | |
| capture, the 168 added in run 62 | run 62's | 16 | 140 | 12 | 0 | 0 | 23 |
| | flag off | 28 | 127 | 12 | | 1 | |
| alias, 960 | run 61's | 360 | 216 | 380 | 0 | 4 | 4 |
| | run 62's | 402 | 178 | 380 | 0 | 0 | 4 |
| | flag off | 364 | 435 | 137 | | 24 | |

No program's output differs between the two builds, on either build of
the pass. "Refused" in the capture rows is the base compiler's own build
failure (a `perform` in a function it cannot lower), the same with the
flag off.

What the first run of the matrices found, on run 61's build:

- **Hole 34 was half closed.** `(let [^mut h (mkh 3)] (let [g2 (pick 1 h
  (mkh 3))] ...))` in a function that performs used freed memory, flag on
  and off: the four alias programs. Run 61's rule knew `(ident h)` is the
  whole of `h`; `(pick 1 h fresh)` is one of two owners and it said
  nothing. Gone since the limit was narrowed (the pass frees the struct
  itself there; the result leaks 24 B with no warning, the either-owner
  shape).
- **A lambda captured by a second lambda gave up what it captured**: 24 B
  with no warning, where the flag-off build is clean (the rule "a named
  lambda borrows a lambda local it captures").
- **Hole 33's rule cost a leak.** Since it, a lambda no longer frees a
  function value it captured and does not own. Where the owner was a sum
  the pass left to the base compiler -- any sum of lambdas in a function
  that may perform, and in a unit that declares an effect a call through a
  function value may -- nobody freed it: 80 B against the flag-off
  build's 56 B, in 13 programs. Run 61's score, probes and suite did not
  show it.
- **The limit was the cause of all of it.** With the limit lifted by a
  switch, the score and all 571 probes were unchanged, and of 277
  fixtures that hold a function field, a sum of closures or an effect,
  one failed to build: the one the limit was written for, whose struct
  also holds an `rc`. So the limit now covers that and nothing else.
  Seed 37 program 76, run 61's standing failure, is clean.
- **A crash in the base compiler**, flag on and off: 12 capture programs,
  filed as
  [let-bound-captureless-lambda-calling-global-fn-value-passed-as-bare-pointer](../reported/let-bound-captureless-lambda-calling-global-fn-value-passed-as-bare-pointer.md).

What is still wrong on run 62's build, all leaks, none warned:

- 24 capture programs leak more with the flag than without: a named
  lambda moved into a local struct (23, the shape added in run 62 to test
  the effects path's own free of a let-bound lambda) or handed through
  `ident` (1). Probe `n543`, open.
- 4 alias programs: the either-owner shape (finding 3), open since run 58.
- An Option of a struct holding a lambda, live across a `perform`, leaks
  its 16 B box (`n542`, open; found writing `n540`, not by the matrix).
- 673 of the 2,052 programs leak with the flag on, 655 of them with no
  warning; the flag-off build leaks in 1,182. In all but the 28 above the
  flag leaks no more than the base compiler does. So for function values
  the bar "every leak warns" is not near: these are the `given` and
  `no-glue` locals of "Why programs leak", which step 4 of the order of
  work is for.

**Checks on run 62's build.** Score 208 / 17 / 108 / 0, every verdict as
run 60's. Probes 571 of 571, then `n540` to `n543` added and each as
expected. The suite with the flag on under ASan: 4,830 / 94 / 7 / 0 / 12,
every list as run 60's. The default (flag-off) suite was not run: the
changes are in the flag-gated pass and in tools.

**The generator's third standing run** (seeds 41 to 60, on run 62's
build) was stopped after 7 seeds: it had failed. 4 of 2,100 programs build
without the flag and fail to build with it, all one shape, and run 62
caused it (next section).

### Run 63 (2026-12-23): a function value carried past a free

| Seeds 41 to 47, run 62's build | |
| --- | --- |
| programs | 2,100 |
| fail to build with the flag only | **4** (seed 43 programs 27 and 127, seed 44 program 103, seed 47 program 242) |
| a use of freed memory or a wrong answer the flag causes | 0 |
| a wrong answer the flag-off build has too | 3 (seed 44 program 165, seed 45 program 299, seed 46 program 9): all [if-with-generic-call-branch-yields-none](../archive/if-with-generic-call-branch-yields-none.md), already filed -- the first reduced to it, the other two have the same `(set! go (if c (ident (:: (None) ...)) (Some ...)))` on the line that prints wrong |

All four are `((match <a sum of lambdas> (Some m) (fn ...) (None) (fn
...)) n)` where the effect backend lowers the function. Run 62 made the
pass free such a scrutinee; the free goes after the match's value, which is
then carried in a local; and the effect backend rejects that local (the
rule "the frees go before a function-valued tail that captures nothing").
The error is the base compiler's "this effect operation has no lowering
here", not a refusal of the pass's. Run 62's checks did not show it: no
fixture, owned program, probe or matrix program has a function-valued
`match` over a sum of lambdas there. The same failure existed before run 62
for a container owner (`((let [v (someo 1)] (match v (Some q) inc (None)
dbl)) 8)`), which the generator does not write.

Fixed for tails that capture nothing. **Open: a tail that captures.**
`(match (somef 1) (Some v) (fn [x : int] : int (+ x k)) (None) (fn [x :
int] : int (+ x 2)))` with `k` a local still fails to build with the flag
in a function that performs. The free cannot go in the arm (the base
compiler rejects a `match` in an arm beside a lambda that captures, with
the flag off too, and the free of a sum of lambdas is a `match`) and the
value cannot be carried. Two attempts in this run did not build it and
were discarded: the frees before a tail that captures, and leaving such a
scrutinee to the base compiler again. What is left to try is having the
`match` take the payload, so that the arm frees one lambda, not the sum.

**Checks on run 63's build.** Score 208 / 17 / 108 / 0, every verdict as
run 60's. Probes 576 of 576. The suite with the flag on under ASan: 4,830
/ 94 / 7 / 0 / 12, every list as run 60's. The four generated programs
build and run. The three matrices, both arms: every count as on run 62's
build (no error with the flag only, no output that differs, the same 28
programs that leak more with the flag). The default (flag-off) suite was
not run: the change is in the flag-gated pass.

**The generator's fourth standing run, on run 63's build (commit
`e4a53181`): no failure in 27 seeds, 8,100 programs.** It was started
after these checks, stopped by hand after two seeds to try the attempts
above, and started again from seed 41 on the same build.

Which 20 seeds count matters. Seeds 41 to 60 are 20 seeds with no failure,
but the fix was written from four programs of seeds 43, 44 and 47, so that
is not 20 seeds the build had not seen. Seeds 61 to 67 were added for that:
**seeds 48 to 67 are 20 seeds, 6,000 programs, that no build had run
before, with no failure.** The bar is met for the first time, with the
shape under "Open" above known to be outside what the generator writes.

| Seed | Clean | Leak, warned | Refused | Base compiler rejects | Leaks what the flag-off build leaks | Failures and notes |
| --- | --- | --- | --- | --- | --- | --- |
| 41 | 35 | 75 | 151 | 30 | 9 | none |
| 42 | 33 | 59 | 163 | 40 | 5 | none |
| 43 | 32 | 81 | 155 | 30 | 2 | none |
| 44 | 28 | 69 | 164 | 33 | 5 | the filed `if` wrong answer (program 165) |
| 45 | 20 | 68 | 170 | 34 | 7 | the filed `if` wrong answer (program 299) |
| 46 | 28 | 66 | 167 | 34 | 4 | the filed `if` wrong answer (program 9) |
| 47 | 33 | 69 | 157 | 37 | 4 | none |
| 48 | 26 | 82 | 145 | 40 | 7 | none |
| 49 | 37 | 76 | 151 | 28 | 8 | none |
| 50 | 32 | 70 | 155 | 39 | 4 | none |
| 51 | 36 | 61 | 166 | 29 | 8 | none |
| 52 | 38 | 57 | 165 | 31 | 9 | none |
| 53 | 33 | 76 | 148 | 34 | 8 | the filed `if` wrong answer (program 178) |
| 54 | 22 | 64 | 157 | 51 | 6 | none |
| 55 | 32 | 67 | 149 | 48 | 4 | none |
| 56 | 34 | 66 | 157 | 38 | 5 | none |
| 57 | 27 | 77 | 154 | 34 | 7 | the filed `if` wrong answer (program 212) |
| 58 | 25 | 61 | 181 | 29 | 3 | the filed `if` wrong answer (program 250) |
| 59 | 37 | 65 | 154 | 39 | 5 | none |
| 60 | 25 | 70 | 163 | 37 | 4 | the filed `if` wrong answer (program 96) |
| 61 | 36 | 80 | 147 | 32 | 5 | none |
| 62 | 37 | 52 | 170 | 38 | 3 | none |
| 63 | 31 | 73 | 159 | 33 | 3 | the filed `if` wrong answer (program 265) |
| 64 | 22 | 74 | 161 | 33 | 9 | the filed `if` wrong answer (program 109) |
| 65 | 27 | 78 | 156 | 31 | 8 | none |
| 66 | 23 | 77 | 157 | 41 | 2 | none |
| 67 | 25 | 71 | 160 | 39 | 5 | none |
| **41 to 60** | **613** | **1,379** | **3,172** | **715** | **114** | 0 failures, 7 notes |
| **48 to 67** | **605** | **1,397** | **3,155** | **724** | **113** | 0 failures, 6 notes |
| **all 27** | **814** | **1,884** | **4,282** | **962** | **149** | 0 failures, 9 notes |

- **No failure**: no program builds without the flag and fails with it,
  uses freed memory, prints a different answer with the flag, or leaks
  with no warning where the flag-off build does not.
- **The 9 notes are one bug of the base compiler**, a wrong answer with
  the flag on and off, already filed:
  [if-with-generic-call-branch-yields-none](../archive/if-with-generic-call-branch-yields-none.md).
  One was reduced to it; in the other eight the line that prints wrong
  prints the global that a `(set! go (if c (ident (:: (None) ...)) (Some
  ...)))` (or its mirror) set.
- **149 programs leak with no warning, each less than its flag-off
  build**: 9,944 B against 115,208 B in all. They are counted as notes,
  not failures, by the rule the earlier runs used; they are still leaks
  with no warning, which the bar "every leak warns" does not allow.
- 4,282 of 8,100 programs are refused (53%), as in the earlier runs: the
  generator writes views of globals across calls far more than programs
  do. The owned programs refuse 108 of 333.

### Run 64 (2026-12-23): a local owner that is given up is said

Step 4 of the order of work. The rule is in "The rules" (TUR-W0731); this
is what was measured, and what is left.

**Before.** On run 63's build the three matrices of run 62 ran 1,634
programs with the flag on: 961 clean, 673 leaking, and 655 of the 673 with
no warning. The score had 2 of its 17 leaking programs with no warning.
`TUR_OSIG_TRACE=1` already named why a local was not freed (`given`,
`no-glue`, `lambda-left-to-base`), so the first measurement was which of
those reasons can be said without warning a clean program:

| What the trace says of the program | Clean | Leak, no warning |
| --- | --- | --- |
| nothing | 625 | 187 |
| `lambda-left-to-base` only | 264 | 82 |
| `given` (alone or with others) | 46 | 236 |
| `no-glue` (alone or with `lambda-left-to-base`) | 2 | 150 |

(The other 42 already had a warning, TUR-W0725, all in `alias`: 24 clean
and 18 leaking.) `given` on a clean program was 40 times a local a lambda stored in a
global captured, and 6 times a hidden value in the same shape. `no-glue`
on a clean program was a `^mut` local of a type with no free (2 clean, 60
leaking: the base compiler frees it in some callees and not in others).
`lambda-left-to-base` says only that the pass adds no free of its own: the
base compiler frees most such lambdas, so it cannot be a warning.

**After.** The same 1,634 programs, the same verdicts (961 clean, 673
leaking, no memory error the flag causes, no output that differs, no
program that leaks more than before):

| Matrix | Leaking | With a warning | With none (before) |
| --- | --- | --- | --- |
| `handoff` | 102 | 48 | 54 (102) |
| `capture` | 393 | 315 | 78 (393) |
| `alias` | 178 | 82 | 96 (160) |
| **all** | **673** | **445** | **228 (655)** |

No clean matrix program gets a TUR-W0731 that says "it leaks". 57 clean
programs of `capture` get the one that says "leaks when that global is
assigned again", which is true of them and which one run does not show
(below).
Of the 28 programs where the flag adds a leak the flag-off build does not
have (run 62; `n543`), 23 warn now and 5 do not.

**A leak the matrices could not see.** Writing the probe for "a local a
global's lambda captured must not warn" called the function twice, and it
leaked:

```turmeric
(def ^mut gL : (fn [int] int) (fn [x : int] : int x))
(defn in-global [] : int
  (let [v (lenf (vec-of 8 0 6))]
    (set! gL (fn [x : int] : int (+ x (v 1))))
    (gL 1)))
```

One call: 0 B, with and without the flag, because the global's lambda
holds `v`. Two calls: 80 B with the flag, 104 B without. The second
`set!` frees the first lambda, which borrowed `v` and frees none of it. The
same for a struct holding a lambda that such a lambda captures (40 B
against 72 B). A container captured that way is freed: the lambda owns it
(0 B with the flag, 80 B without). The capture matrix calls each case
once, so it scored all of these clean. They are warned of now, in those
words; the matrix counts them apart, and so do the score and the
generator, where a warning on a program that one run finds clean would
otherwise read as a wrong warning. Probe `n546`.

**What still leaks with nothing said: 228 of the 673.** 188 leak the same
bytes as the flag-off build, 35 fewer, 5 more (the 5 above).

| Why nothing is said | Programs | Shape |
| --- | --- | --- |
| the pass has no record of an owner | 91 | `(match (Some p) (Some q) (match q ...))` where the pass takes nothing (`handoff` k1, k4: 48); a function value handed to a call and then assigned or dropped (`alias` a6, a2: 28); a lambda in a hidden scrutinee (`capture` s3: 15) |
| `lambda-left-to-base`, and the base compiler does not free it | 64 | 60 in `capture`: a lambda bound in a `match` arm of a hidden scrutinee. The pass cannot tell these from the 264 the base compiler does free |
| a `^mut` local of a type with no free | 50 | excluded on purpose: 2 such programs are clean |
| a function-valued local handed to a call | 16 | `(pick 1 h (lenf ...))` with `h` a local. Excluded on purpose: a lambda handed to a spawn is freed by the spawn (`n188` to `n192` are clean), and the pass cannot tell the two callees apart |
| a function-typed parameter given up | 7 | not the function's to free, so not said there; the caller's fresh argument has no name to say it by. 5 of these are the flag's own leak |

So "every leak warns" is met for the owned programs and is not met for
function values: 228 of 673 in the matrices, 5 of them the pass's own.

**Four warnings that were wrong on the way.** A lambda handed to a spawn
warned and is freed (`n188` to `n192`): a function-valued local that is
handed on says nothing. A leaving lambda that takes a function value out
of its `match`'s scrutinee warned and frees it (`n536`, hole 33). A
refused program printed warnings about leaks beside its refusals (12
probes): the warnings now wait for the end of the pass and are dropped if
anything was refused. Those three the probes caught. The fourth only the
generator did: `(pick 7 go (:: (None) (Option (Vec int))))` said its fresh
second argument leaks, and a `(None)` holds nothing. 9 of 1,500 generated
programs, none of the 2,052 matrix programs or the 579 probes. A
constructor of no fields is skipped now, and the message for a fresh
argument says what is true of it: it leaks unless the call hands it back
and its value is kept by something that frees it.

**The generator, five seeds nothing had run (68 to 72), 1,500 programs: no
failure.**

| | Clean | Leak, warned | Refused | Base rejects | Leak, no warning | Notes |
| --- | --- | --- | --- | --- | --- | --- |
| 68 to 72 | 165 (4 of them with a warning) | 371 | 786 | 168 | 9 | 1 base-compiler abort |

- **9 programs leak with no warning** (0.6%; 149 of 8,100, 1.8%, on run
  63's build), each less than its flag-off build: 504 B against 10,632 B.
- **4 clean programs have a TUR-W0731 that says "it leaks"**, and in all
  four the code it is about does not run: three are in a helper the
  program never calls (seed 68 programs 117 and 264, seed 70 program
  235), one in a `match` arm that is not taken (seed 71 program 133). The
  warning is about the function, as every warning is; the generator's new
  note, CLEAN-WARNED, is for reading, not a failure.
- **1 program aborts with and without the flag**: "unhandled effect". A
  bug of the base compiler, reduced to 10 lines and filed:
  [let-bound-if-of-lambdas-calling-a-performer-aborts-unhandled-effect](../reported/let-bound-if-of-lambdas-calling-a-performer-aborts-unhandled-effect.md).

**Tools.** `owned-score.sh` has two new classes: SILENT, a leaking program
whose build has no TUR-W07xx warning, and WARNCLEAN, a clean program whose
build says a local leaks. Both are 0. `owned-fuzz.py` has a new note,
CLEAN-WARNED, for the same thing. `owned-matrix.py` counts both kinds of
TUR-W0731 on clean programs. None of the three counts the two messages
one run cannot check (a global assigned again, a fresh argument) as a
wrong warning. `TUR_OSIG_TRACE=1` prints `osig: gave <why>
'<name>' line N` for each hand-over. Three probes added (`n545` warns for
each reason, `n546` is the global case, `n547` is what must not warn) and
five changed to expect the warning (`n193`, `n290`, `n291`, `n447`,
`n543`): 579.

**Checks on run 64's build.** Score 208 / 17 / 108 / 0, every verdict as
run 60's, SILENT 0, WARNCLEAN 0. Probes 579 of 579. Matrices as above.
The suite with the flag on under ASan: 4,830 passed, 94 refused, 7 wrong,
0 build failures, 12 snapshot, and every list the same as run 63's (and
so as run 60's). The default suite, flag off: 5,276 passed, 0 failed
(this run adds a diagnostic code, which is not behind the flag). All of
these are on the last build; the matrices, probes and score were also run
on the build before the `(None)` fix, with the same numbers.

### Step 5 (2026-12-23): both flags measured with the same tools

Step 5 of "Order of work": item 9's steps 1 and 2, and the reading its
step 3 needs. Nothing in the compiler changed; `./build/tur` is run 64's.
**The decision (item 9, step 3) was made by the project owner on the
same day, after reading this: see "Decision" at the end of this
section.** What follows is what was measured, the recommendation as it was
given, and the decision.

Every number below is from one build, on one day, with one set of tools.
The tools took a flag to do it: `owned-matrix.py` and `owned-fuzz.py` have
`--flag=--enable=NAME`, and `owned-suite.sh` counts a refusal by the
flag's own error code (TUR-E0724 for `owned-sig`; TUR-E0719, TUR-E0720 and
the TUR-E0005 "use-after-move" it adds for `owned-containers`).

| Programs | | No flag | `owned-containers` | `owned-sig` |
| --- | --- | --- | --- | --- |
| 333 `owned-*` programs (written to pin `owned-containers`) | clean / leak / refused / unsound | 1 / 321 / 0 / 7 (and 4 whose C does not compile) | **304 / 29 / 0 / 0** | 208 / 17 / 108 / 0 |
| | leaks with no warning | 321 | 27 | 0 |
| 4,943 ordinary fixtures, flag forced on, under ASan | pass / refused / wrong / snapshot only | not run this way (the default suite, 5,276 of 5,276, has no ASan) | 4,743 / **32** / 6 / 162 | 4,830 / 94 / 7 / 12 |
| 579 probes (written to attack `owned-sig`) | clean / leak / refused / unsound | not run | 176 / 257 / 128 / **18** | 285 / 146 / 148 / 0 |
| | unsound that the flag causes | | **14** | 0 |
| 2,052 matrix programs (function values on the effects path) | clean / leak / refused / memory error | 660 / 1,182 / 163 / 47 | 522 / 1,115 / 367 / 48 | 961 / 673 / 406 / 12 |
| | memory errors the flag causes | | **1** | 0 |
| | memory errors of the base compiler's it removes | | 0 of 47 | 35 of 47 |
| | leaks with no warning | 1,182 | 1,115 | 228 |
| Generator, seeds 68 and 69, 600 programs | | | every program refused | 0 failures |

How to read each row:

- **The owned programs** are `owned-containers`' own regression tests.
  It passes all of them, as it must, and leaks on 29. `owned-sig` refuses
  108; "The 108 refused owned programs, one by one" reads each: 74 are
  refusals this discipline means to make, 8 are the library's, 26 are
  checker limits. `owned-containers` runs 89 of the 108 with everything
  freed, 57 of them among the 74. With no flag these programs leak, which
  is what they were written to show; the 7 unsound and 4 that do not
  compile with no flag are in "Results" since the first measurement (7
  and 2 then).
- **The ordinary suite.** `owned-containers` refuses 32 fixtures that
  never asked for ownership (0.65%), `owned-sig` 94 (1.9%); 16 are refused
  by both. Neither prints a wrong answer of its own. Six WRONG are the
  same under both: five that ASan itself breaks and one that sees the
  experiment's warning line (see the note under run 20 above).
  `owned-sig` had a seventh, `inline-c-tur-ret-heap-result`, inline C that
  hands back a map it still holds (closed since: hole 35). `owned-containers` changes the emitted
  C of 162 fixtures that pass, `owned-sig` of 12.
- **The probes** are `owned-sig`'s regression tests, so it passes all of
  them, as it must. Under `owned-containers`, 18 abort under
  AddressSanitizer. Four also abort with no flag (one calls `ok-val` on an
  `Err`; three are the base compiler's). **The other 14 print the right
  answer with no flag and read freed memory, or free twice, with
  `owned-containers`**: 10 to 30 lines each, no inline C, six shapes.
  Filed:
  [owned-containers-reads-freed-memory-on-ownership-probes](../archive/owned-containers-reads-freed-memory-on-ownership-probes.md).
  Its 128 refusals are all its own codes (TUR-E0720 60, TUR-E0719 53,
  TUR-E0005 15).
- **The matrices.** One program is a use of freed memory that only
  `owned-containers` causes (`capture` `Fs4l9d`, in the same report). The
  other 47 memory errors under it are the base compiler's, unchanged.
  `owned-sig` runs 35 of those 47 without error (its hole-33 and hole-34
  rules) and leaves 12 (one base bug, open). `owned-containers` warns of
  no leak; 1,038 of its 1,115 leaks are the flag-off build's, byte for
  byte, 71 are smaller and 6 larger. It frees everything in fewer of
  these programs (522) than the build with no flag does (660): of those
  660 it refuses 178 and leaks on 6.
- **The generator cannot measure `owned-containers`.** Every generated
  program shares a prelude of helpers, and one of them stores a parameter
  in a `^mut` global, which R1 refuses (TUR-E0719). All 600 programs stop
  there. A generator for `owned-containers` would need a prelude written
  for it; that was not done.

Two things the table does not say. Each flag is measured mostly on tests
written for it or against it: the owned programs favour
`owned-containers`, the probes favour `owned-sig`, and only the ordinary
suite and the matrices were written for neither. And the 14 are found by
tools that found 34 holes in `owned-sig` first: `owned-containers` has
never been attacked by anything but its own fixtures until this run, so
14 is a first count, not a bound.

What was and was not run for this step. No compiler source changed, so
`owned-sig`'s column is run 64's: its score, probes, matrices, suite and
generator were not run again, and neither was the default suite. Run for
this step, all on run 64's build: the score with no flag and with
`owned-containers`; the suite, the probes and the matrices with
`owned-containers`; the generator's seeds 68 and 69 with it;
`owned-ported.sh` (10 of 10 CLEAN). The first matrix and generator runs
under `owned-containers` failed on a mistyped option and were run again;
the suite's tally was redone from its log after the script was edited
while it ran.

#### What the two flags are

The numbers come from a difference of design, not of progress.

`owned-containers` accepts a program unless it can show a problem, frees
what it can prove it owns, and otherwise either leaks without saying so
or decides at run time: a count of the uses of a global in progress with
the free parked until it drops, a walk at a `set!` that asks whether the
new value still holds the old one, a node freed alone where its container
has another owner. That is why it refuses nothing of the 333, why it
frees everything in 57 programs that have two names for one value, and
why its checker is 37,410 lines (`elab_owned.c`) with the flag read in
thirteen other files. It is also why it is unsound where a second name is
one it did not think of: a shape nobody listed is assumed to have one
owner.

`owned-sig` refuses a program unless it can place every free, and says
so. A shape nobody listed is refused. That is why it refuses 108 of the
333 and has no known use of freed memory on any of the four sets, in
7,304 lines (which call 23 helpers of `elab_owned.c`).

So the choice in item 9 is a choice of which failure is acceptable: a
program refused that would have worked, or a program accepted that reads
freed memory. The decision of 2026-12-17 ("Turmeric may reject a program
and ask for `^own` or a rewrite") already answers that for refusals.

#### Recommendation

**`owned-sig` replaces `owned-containers`, and nothing is deleted yet.**

1. Decide the direction now: no more work on `owned-containers`, and its
   19 reports (18 and step 5's) are settled under `owned-sig` (item 9,
   step 4) rather than fixed in `elab_owned.c`.
2. Keep `owned-containers`' code, flag and fixtures in the tree until
   `owned-sig` meets R1 (the bar below). Deleting first would leave no
   ownership flag that accepts the 108.
3. Order the checker work by what this reading found, cheapest first:
   - a self tail call evaluates its arguments, frees, then calls (3
     programs, CLEAN today with the argument bound by hand, and a fourth
     of the same shape that was not ported);
   - stdlib getters that consume: `ok-val`, `err-val`, `unwrap`,
     `unwrap-or` (8 programs; item 5);
   - a path that ends in `panic` ends (1);
   - nested places (10 programs; item 6);
   - the drop flag for a local moved on one path (4);
   - function types (7 programs here, 16 of the ordinary suite's; item 4).
   That is the whole of the 34. Nothing on this list moves the 74.
4. Port or retire the 74 (item 7). Ten ports exist in
   `tools/spike/ported/`. Groups c and d, 23 programs, are the one place
   where `owned-containers` does something a user will miss: a view of a
   global held across its assignment, and a handler that replaces itself.
   Under `owned-sig` they are refused. They could instead leak with a
   warning, as a reassigned global whose old value may be in use already
   does (TUR-W0725, "The rules"); that would cost every `set!` of such a
   global its free. That is a second question for the project owner, and
   it does not change the first.

The case against, so that it is on the page. `owned-sig` is not at R1:
compile time is unbounded on one nesting (finding 4), one shape fails to
build, 228 matrix programs leak with nothing said, and a refusal does not
yet say what to change. It refuses three times as many ordinary programs.
Twenty-two per cent of the owned fixtures need a rewrite. And the 14 are
bugs with repros: `owned-containers` could fix them one by one, as
`owned-sig` fixed its 34. What the history says against that is the
count: each of its fixes was a new case in a checker that assumes one
owner by default, and the reports did not stop.

If the decision is to keep `owned-containers` instead: the new report is
its soundness list, the 27 silent leaks need the warning `owned-sig` has
(TUR-W0731 and its neighbours), and this spike is shelved with its plan
marked so.

#### Decision (2026-12-23)

The project owner decided both questions.

1. **`owned-sig` replaces `owned-containers`.** As recommended: no more
   work on `owned-containers`; nothing of it is deleted until `owned-sig`
   meets R1; `owned-sig` may incubate behind its flag for as long as that
   needs. Item 9's step 3 is closed. Its step 4 (the 19 reports) and the
   deletion are what is left of item 9.
2. **Groups c and d: the ideal is to track and free, not to refuse and
   not to leak.** With the reservation that these may be niche cases, and
   the first of them (a view of a global held across its assignment) still
   being thought through. So it is neither built nor dropped: item 17
   says what it would take, so the thinking has something to stand on.

### Step 6 (2026-12-24): the walks the pass repeats no longer multiply

Step 6 of "Order of work", item 14. Finding 4 of the review: compile time
grew about 3.3 times per level of one nesting, 8.4 s at depth 8.

**What was slow.** Three forms walk their body more than once, and each
did so again inside every walk of the form around it:

- a `let` whose value is a `match` on its own local (`let_needs_take`):
  two trial walks, then the real one;
- a `match` on a named owner (`match_needs_take`): one trial walk, then
  the real one;
- a `while`: one dry turn to find a local moved in the loop, then the
  real one.

**What changed.**

- **A trial's answer is remembered** for the rest of the function's walk.
  The key is the form and the state it can read: the context, and for
  every local it mentions that is bound outside it, its state (moved,
  role, what it views and whether that view is stale, what a lambda has
  borrowed), and every live local's if the form holds a `return`. The
  same form in the same state gets its answer without a walk.
- **A `while` inside a dry walk walks its body once.** The dry turn and
  the walk after it start from the same state in the same mode, so the
  first stands for the second, unless the turn marked a lambda shared
  (TUR-W0726), which the second walk would have seen from its start.

Neither can make the pass accept what it refused. A trial only chooses
between two walks, borrow or take, and each is a whole check on its own:
a wrong answer could refuse a program or place a free elsewhere, not skip
a check. `TUR_OSIG_TRIAL_CHECK=1` walks every remembered answer again and
prints any that differs; `TUR_OSIG_TRIAL_MEMO=0` turns both changes off.

**Times** (`tur emit-c`, Debug build, one run each;
`python3 tools/spike/owned-nest.py`):

| Shape | Depth | No flag | Run 64 | Now |
| --- | --- | --- | --- | --- |
| `let` of a `match` on its own local | 8 | 0.20 s | 6.88 s | 0.28 s |
| | 16 | 0.25 s | not run (43 s at depth 10) | 0.33 s |
| `match` on a named owner | 8 | 0.16 s | 9.84 s | 0.30 s |
| | 16 | 0.22 s | not run | 0.47 s |
| `while` in a `while` | 8 | 0.21 s | 0.23 s | 0.22 s |
| | 16 | 0.15 s | 13.90 s | 0.24 s |
| the shape below that is not bounded | 12 | 0.22 s | 2.40 s | 2.50 s |

**No verdict changed.** The evidence is a comparison, not a count:

- `tools/spike/owned-same.sh` runs `emit-c` with the flag under run 64's
  compiler and the new one and compares the C and the diagnostics byte
  for byte. **8,171 programs, 0 differ**: the 579 probes, all 5,531
  `.tur` files under `tests/fixtures/` (the 333 owned programs among
  them), the 2,052 matrix programs, 9 nests.
- With `TUR_OSIG_TRIAL_CHECK=1`, on the 8,090 of them the pass reaches:
  **41,540 remembered answers walked again, 0 differ**.
- What the check mode shows about real programs is how seldom they nest
  a trial: in 8,081 of them (those the pass reached), 9,274 trials were
  walked and 293 answers remembered, in 42 programs. The other 41,247
  remembered answers are the 9 nests'. So for the code there is today
  this change is close to no change, in time as in verdicts, and the
  check mode's 0 rests on 293 answers outside programs written for it.
  The byte comparison is the stronger of the two.

The standing checks on the new build:

| Check | Result | Against run 64 |
| --- | --- | --- |
| `owned-score.sh`, 333 owned programs | 208 clean, 17 leak (0 with no warning), 108 refused, 0 unsound | the same |
| `owned-probes.sh`, 579 probes | 579 as expected | the same |
| `owned-ported.sh` | 10 of 10 clean, fixture output | the same |
| `tests/run.sh`, no flag | 5,276 passed, 0 failed | the same |
| `owned-suite.sh --asan`, 4,943 fixtures | 4,829 pass, 94 refused, 8 wrong, 0 build, 12 snapshot | one more wrong: see below |
| `owned-matrix.py`, 2,052 programs, both arms | 961 clean, 673 leak, 406 refused, 12 memory errors (the base compiler's) | all 4,104 results the same, leak bytes included |
| `owned-fuzz.py`, seeds 80 to 82, 900 programs | 0 failures | seeds no build had run |

The suite's eighth WRONG is `cps-tramp-resume-deep-1m`, which timed out
at its 60 s limit under ASan. Both compilers emit the same C for it, and
it passes run alone with the same tool. The refused, build, and snapshot
lists are run 64's line for line.

**Not bounded: one shape, constructed for it.** A `match` on a named
owner whose arm moves its payload, nested, with the innermost arm reading
every payload above it (`owned-nest.py`'s `every`). Each level's trial
fails, so its real walk follows; between the two the payload above is a
view and then an owner, the inner forms mention it, so their keys differ
and nothing is remembered. The walks still double per level, as in run
64: 0.7 s at depth 10, 2.7 s at 12, 10 s at 14. Nothing in the fixtures,
the probes or the matrices does this. Closing it needs the key to know
that a local is only read (a view and an owner then answer alike), which
is the walk's own logic again; or a budget on trial walks per function,
which would refuse a program for its size. Neither is built. Filed:
[owned-sig-compile-time-doubles-on-nested-failing-trials](../reported/owned-sig-compile-time-doubles-on-nested-failing-trials.md).

### Step 7 (2026-12-24): every refusal says what to change; a user guide

Step 7 of "Order of work", items 15 and 16. Writing, no new rule: no
message changed, and nothing the pass accepts or refuses changed.

**What a refusal prints now.** The error as before, and under it a help
line that says what to change and names the entry with the rewrite:

```text
app.tur:6:23: error [TUR-E0724]: owner not placed: used after it was moved ('v')
app.tur:6:23: help: read what you need from it before the move, or move it last (`tur explain TUR-E0724 moved`)
```

**What was built.**

- `refuse()` prints **48** distinct messages, counted from the source
  (this plan said 33). Each has a row: the message, one of **12
  topics**, one line of what to change. The table is
  `src/compiler/diag_osig.inc`, written by
  `tools/spike/owned-explain-gen.py`.
- `tur explain TUR-E0724` lists the topics and the reasons in each;
  `tur explain TUR-E0724 <topic>` prints one topic: what the rule is, a
  refused program, the rewrite that is accepted, and every reason of the
  topic with its line. The reason as the error printed it works in place
  of the topic.
- The examples are files, `tools/spike/explain/<topic>.refused.tur` and
  `.accepted.tur`, and the entry is generated from them.
  `bash tools/spike/owned-explain.sh` checks that each refused file is
  refused with the message on its first line, and that each accepted file
  builds with the flag, prints what its first line says, and runs under
  AddressSanitizer with no error, no leak and no TUR-W07xx warning. **53
  files (26 refused, 27 accepted), all as written.**
- `docs/guides/owned-sig-guide.md`: the model (owner, view, move), the
  two annotations, the refusals by topic with three worked rewrites, the
  eight warnings, what is not checked, and how far to trust it. Every
  Turmeric program it shows is one of the tested files.
- `tests/check-osig-reasons.py`, in Docs lint (so in CI and before every
  push): fails when a message `refuse()` prints has no row, a row has no
  message, a topic has no example pair, the table is not what the
  generator writes, or the guide shows a program that is not a tested
  file. Tried both ways: a row renamed and a guide example edited each
  fail it.
- Fixture `errors/owned-sig-refusal-says-what-to-change` pins the help
  line; `tests/run-flags.sh` `tur-explain-topic` checks that every topic
  the index lists has an entry, that the printed reason finds it, and
  that an unknown topic is an error.

**How far the rewrites are tested.** Not every message has a pair of its
own:

| | Messages | Of the 851 refusals in 350 known refused programs |
| --- | --- | --- |
| a refused program and a tested rewrite of its own | 26 | 764 (90%) |
| a help line and its topic's entry, no pair of its own | 22 | 87 |
| of those: no program known that triggers it | 8 | 0 |

The 851 are every TUR-E0724 printed by `tur check` for the 350 programs
that are refused among the probes, the owned programs and the suite's
refused fixtures. A pair shows one program per message, not every way the
message arises: the rewrite is tested for that program. The 8 with no known program
have a help line written from the message and the code that prints it,
and nothing else: "a moved local is assigned inside a loop", "an owned
value is assigned to a local that views another", "a view of a temporary
leaves a branch", "the value of a `match` views its temporary scrutinee",
"a view into a global container is passed to a function that may change
one", "a lambda owns one function value it captured and borrows another",
the global form of "discards elements", and "a fresh value is read where
the order of the operands before it cannot be kept".

One error can still print two reasons for one mistake: a value used after
its move is also "an operand views a value a later operand moves" on the
same span. Both help lines are true; the second is noise. Not changed
here (it would be a change to what the pass reports).

**Found while writing the examples.**

- **A use of freed memory the flag causes, in the suite all along.**
  `inline-c-tur-ret-heap-result` passes under ASan with no flag and is a
  heap-use-after-free with the flag: its inline C returns, as a `(Map int
  int)`, a map it still holds, and the pass takes a container an inline-C
  function returns as new. The limit was written down ("Known holes and
  limits"), but this plan's list of the suite's seven WRONG said the
  fixture fails without the flag too, and the status line said "no known
  use of freed memory". Both are corrected. Filed with three fix
  directions, the first of which (do not free what user inline C returns
  unless it says so) is a soundness fix that belongs before any beta:
  [owned-sig-inline-c-result-it-still-holds-is-freed](../archive/owned-sig-inline-c-result-it-still-holds-is-freed.md).
  **Closed the same day: "Hole 35" below.**
- **A value passed to a user's inline-C parameter with no annotation is
  given up** (it leaks, with TUR-W0731); `^borrow` on the parameter makes
  the caller keep and free it. True since hole 12, and now in the guide,
  because every existing inline-C helper meets it.
- **Two rewrites the `order` message offers leak.** Where the function
  value is an `if` of two calls that return lambdas (`(if big (adder 10)
  (adder 1))`), binding it with a `let`, or binding the fresh value
  instead, is accepted and leaks 24 B with no warning (the no-flag build
  leaks 80 B on the same two programs). It looks like the leak "a
  function-valued local handed to a call" of run 64; not looked into. The
  entry shows the shape that is clean (named functions in the `if`).
- **The base compiler rejects its own C** for `(apply1 (if big add10
  add1) 2)` with `apply1`'s parameter a function type: the `if` of two
  named functions is passed as `void *` where `tur_poly_fn_t` is
  expected. No flag needed. Filed:
  [if-of-named-fns-as-fn-argument-emits-uncompilable-c](../reported/if-of-named-fns-as-fn-argument-emits-uncompilable-c.md).

**No verdict changed.** The checks, on the build that has the table:

| Check | Result |
| --- | --- |
| `owned-same.sh`, run 64's compiler against this one, help lines left out (`IGNORE_HELP=1`) | 8,163 programs (the 579 probes, the 5,532 `.tur` files under `tests/fixtures/`, the 2,052 matrix programs), **0 differ**; 736 of them are refused |
| `owned-score.sh`, 333 owned programs | 208 clean, 17 leak (0 with no warning), 108 refused, 0 unsound: the same as step 6 |
| `owned-probes.sh`, 579 probes | 579 as expected |
| `owned-ported.sh` | 10 of 10 clean |
| `tests/run.sh`, no flag | 5,277 passed, 0 failed (5,276 and the new fixture) |
| `tests/run-flags.sh` | 232 passed, 0 failed. The first run failed one, `golden-help-explain`: the golden copy of `tur explain --help`, updated for the new usage line |
| `owned-explain.sh` | 53 as written, 0 not |
| every TUR-E0724 printed for the 350 known refused programs has a help line under it | 851 errors, 851 help lines, by topic: view 219, moved 159, part 143, outlives 82, global 79, kept 66, paths 37, fn-value 25, tail 23, form 13, discard 5 |
| Docs lint | passes |

Not run again: the forced-on suite, the matrices and the generator. For
the suite's and the matrices' programs the byte comparison says what
they would: the same C for every one, and diagnostics that differ only
by the help line. The generator's programs are not in the comparison; a
change that emits the same C for 8,163 programs is not expected to move
them, and that is an inference, not a run.

### Hole 35 (2026-12-24): what inline C returns is not the caller's to free

Step 7 found it: with the flag, a container that a function written in
inline C returns while still holding it was freed by the caller. A program
right without the flag read freed memory with it, and one suite fixture
did (`inline-c-tur-ret-heap-result`). By the owner's order (soundness,
then leaks, then refusals) it came before step 8.

**The rule.** For a function whose body is inline C and which is not the
library's:

- What it returns is nobody's here unless the function says otherwise. It
  may view any argument; it is read and never freed; storing it where an
  owner is needed is refused ("a value nobody here owns is stored where an
  owner is needed").
- `^own` before the return type says each call makes a new value, and the
  caller then owns and frees it: `(defn make-row [n : int] ^own : (Vec int)
  ...)`. `^borrow` there says the body holds it. The marks sit where
  `^fat` already does; they are parsed for every `defn` and read only for
  such a function (`Binding.result_decl`).
- With nothing written, a new container the body made leaks, and the
  build says so once per function: `TUR-W0732`, with `tur explain
  TUR-W0732`.
- The rule covers a container and a sum or struct that holds one. The
  first cut covered only a declared container; the same use of freed
  memory then came back through `tur_some_ptr(held)` returned as
  `(Option (Vec int))`. The box of an `Option` or `Result` is the base
  compiler's to free, as with no flag.
- A call through a function type takes the result as new, so two more
  forms are refused, each a use of freed memory when tried: a function
  written in C with no `^own` on its result **used as a value**, and a
  **lambda written in C** that returns a value with an owner (a lambda
  has no place for the mark). Two messages, both under the `fn-value`
  topic, each with a help line; the first has a tested example pair.

The library's own inline C keeps its convention (a container result is
new). `^own` on a body that returns a container it still holds is a use of
freed memory: the mark is trusted, as `^borrow` on a parameter is.

**What it cost.** `owned-same.sh`, step 7's compiler against this one, on
8,172 programs: 15 differ. Nine are the new probes. One is probe `n391`,
whose inline C makes a new `Result` of a vector: it now says `^own` (the
form with nothing written is kept as `n556`, a leak with `TUR-W0732`).
The other five are files of the two suite programs with this shape,
`inline-c-tur-ret-heap-result` and `r7rs-threads-lifecycle`: each gains
the warning, and neither frees the map any more. No other program's C or
diagnostics moved, so no program outside these was made to leak or was
newly refused.

| Check | Result |
| --- | --- |
| the report's repro, ASan, with the flag | `7 7`, no error (before: heap-use-after-free) |
| `inline-c-tur-ret-heap-result` and `r7rs-threads-lifecycle`, flag forced on, ASan (`owned-suite.sh --asan`, filtered to them) | both pass (the first was the suite's one use of freed memory that was the flag's) |
| `owned-probes.sh`, 595 probes (16 new: `n548` to `n563`) | 595 as expected |
| `owned-score.sh`, 333 owned programs | 208 clean, 17 leak (0 with no warning), 108 refused, 0 unsound: the same |
| `owned-ported.sh` | 10 of 10 clean |
| `owned-explain.sh` | 57 as written, 0 not (2 new pairs) |
| `tests/run.sh`, no flag | 5,279 passed, 0 failed (5,277 and two new fixtures) |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| Docs lint | passes (50 reasons in 12 topics) |
| `owned-suite.sh --enable=owned-sig --asan`, the whole suite (run after the commit, 18 minutes) | 4,946 fixtures: **4,833 pass, 94 refused, 12 snapshot, 7 wrong** (8 before: the flag's one is gone). Of the 7, 2 have an ASan report, neither the flag's (`gc-registry-growth`, `turi-option-result-map-deep-recursion`: the same with no flag), and 3 timed out; the 7 are the five that break under ASan with or without the flag, `cli-run-program-args` and `cps-tramp-resume-deep-1m` |
| `owned-fuzz.py --n 300 --seed 83` (a seed nothing had run) | 41 the base compiler rejects, 18 clean, 2 clean with a warning, 67 leak with a warning, 169 refused, 3 leak with nothing said that leak more with no flag; **0 use of freed memory, 0 wrong answer** |

Not run again: the matrices. The byte comparison covers them: the same C
and the same diagnostics for every one of their 2,052 programs.

**Why nothing had found it.** `tools/spike/owned-fuzz.py` and
`tools/spike/owned-matrix.py` write no inline C at all, so "0 uses of
freed memory in 8,100 generated programs" never said anything about it,
and no run of either could have. 71 of the probes have inline C; none
returned a held container. The fixture that did was in the suite's WRONG
list from run 4, read as "not the pass's" until step 7. An inline-C leaf
in the matrix (held and new, each way of returning) would have found this
and would test the next change here; it is not built.

**Also true, and not changed.** An instance method written in C, and
inline C as the last form of a Turmeric body, were already taken as
nobody's (probes `n562`, `n563`): right, and a new container from either
leaks. Neither has a place for the mark yet, and neither is warned of.
`extern-c` cannot declare a container result, so it is not a way in.

### Step 8, first part (2026-12-24): a self tail call's new argument

The cheapest checker limit of step 5's reading: `(build (- n 1)
(map-assoc m n n))` was refused, because `m` ends with the turn, its free
has to go before the call for the loop to stay a loop, and the new
argument reads `m`. Binding the argument by hand got all three programs
accepted, so the pass now does that itself.

**What changed** (`tail_args_bind`, `src/compiler/elab_ownsig.c`).

- Before a named function of the program is first walked, each self tail
  call with a tracked argument that is not a plain read, and that mentions
  a tracked local other than a parameter the call passes on in its own
  place, is rewritten: the arguments up to that one are computed into
  locals, in the order written, and the call is handed the locals. An
  argument whose value cannot depend on when it is computed (a literal, an
  immutable local, a lambda) stays where it is. The walk then frees the
  old value after the new one is made, and the call still ends the turn.
- The local such an argument is bound to counts as the fresh value it
  holds: the function has to own the parameter it goes to (the rule there
  already was for a fresh argument). So a loop that only reads its
  accumulator, `(if (= n 0) (map-count m) (total (map-assoc m n n) (- n
  1)))`, is accepted with nothing written.
- A parameter owned for that reason, and for no `^own`, gets its own
  message when it is then used after it was handed on: "a parameter a
  self tail call replaces with a new value is used after it was handed
  on", with the help "bind the tail call's result with a `let` and return
  that (the call then uses the stack), so the function only borrows the
  parameter". That is the evaluator's shape (`owned-self-tail-call-env-
  evaluator`: `(+ (ev env &a) (ev env &b))` beside a tail call that
  extends `env`), which said "used after it was moved ('env')" with
  nothing to say why `ev` owns `env`. The rewrite the help names was
  tried on that fixture: accepted, clean, the expected output.
- Not for a lambda, a named `let` loop or a method: those cannot own a
  parameter the same way ("A named-let binder cannot be written `^own`").
  `owned-named-let-accumulator` is still refused there.

**What moved.** `owned-same.sh`, hole 35's compiler against this one, on
8,185 programs: 30 differ, and **no program is newly refused**.

- Refused before, accepted now (4): `owned-self-tail-call-accumulate-
  return`, `-in-effect-program`, `-word-count` (the three this was for:
  clean under ASan, the fixture's output) and the ordinary fixture
  `named-let-compound-annotation-result`.
- Still refused, fewer refusals (5): `owned-self-tail-call-fresh-
  container` (8 to 4), `-fresh-container-kinds` (4 to 3), `-global-arg`
  (3 to 2), `owned-named-let-accumulator` (4 to 3),
  `owned-result-of-local-argument` (10 to 8). In the first, all four
  loops are accepted now; what is left is `main` reading `m0` after
  handing it to a function that owns it, a refusal this discipline means
  to make.
- Still refused with as many refusals (7): two say the new message
  where they said "used after it was moved" (`owned-self-tail-call-env-
  evaluator`, `borrow-of-match-view-binder`), and for five only the help
  line of the old message changed.
- Accepted before and now, with other C (11: the bound arguments), each
  with the same verdict in the run that owns it (the score, the probes,
  the forced-on suite).
- The other 3 are probes written for this change (`n564` to `n566`).

| Check | Result |
| --- | --- |
| `owned-score.sh`, 333 owned programs | **211 clean, 17 leak (0 with no warning), 105 refused, 0 unsound** (208 and 108 before; the three programs above are the whole difference) |
| `owned-probes.sh`, 599 probes (4 new: `n564` to `n567`) | 599 as expected |
| `owned-suite.sh --enable=owned-sig --asan`, the whole suite | 4,946 fixtures: **4,835 pass, 93 refused, 12 snapshot, 6 wrong** (4,833, 94, 12, 7 before). The 6: the five that break under ASan with or without the flag, and `cli-run-program-args`. `cps-tramp-resume-deep-1m`, which timed out in the run before, passed |
| `owned-ported.sh` | 10 of 10 clean. Three of the ten are the hand ports of the programs above, which no longer need the edit |
| `owned-explain.sh` | 57 as written, 0 not (the `tail` pair is new: the old refused example is accepted now) |
| `tests/run.sh`, no flag | 5,279 passed, 0 failed; 5,281 with the two fixtures added after the run, each run alone |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 84` (a seed nothing had run) | 35 the base compiler rejects, 21 clean, 1 clean with a warning, 80 leak with a warning, 159 refused, 4 leak with nothing said that leak more with no flag; **0 use of freed memory, 0 wrong answer** |
| a loop of 100,000 turns (`n564`, and 200,000 at `-O0` by hand) | no stack overflow, nothing leaked: the call is still `goto __tur_tailcall` |
| the order arguments run in (`n565`: both arguments print) | the flag-off build's output |

Not run again: the matrices (the comparison has their 2,052 programs:
the same C for each).

Of step 5's 26 checker limits, 3 are gone and 23 are left. Next in the
order of work: the path that ends in `panic` (1 program), the library's
getters (8), nested places (10), the drop flag (4), function types (7).

### Step 8, second part (2026-12-24): a path that ends in `panic`

`(when (= k 0) (vec-push! rows (.xs a)) (panic "boom"))` followed by a
read of `(.xs a)` was refused: the move was taken to reach the read. A
`(panic ...)` now ends the path as a `return` does. The emitted C leaves
the function right after it (`if (tur_panicking) return`), and a panic is
only caught around a thunk (`catch-unwind`), never inside the function
that raised it. One line in the walk's generic case.

Nothing is freed on the way out, which was so before and is so of every
panic that passes through a function, raised there or in a callee ("An
owner live on a panic path leaks", under "Known holes and limits"; probe
`n570` runs such a path under `catch-unwind`: no memory error, the leak,
no double free of what was handed on before the panic).

| Check | Result |
| --- | --- |
| `owned-same.sh`, hole 35's compiler against this one, 8,192 programs | 36 differ: the 30 of the first part, 5 files added since, and **one program this rule changes**, `owned-struct-field-moved-out-then-leave`, refused before and clean now |
| `owned-score.sh`, 333 owned programs | **212 clean, 17 leak (0 with no warning), 104 refused, 0 unsound** |
| `owned-probes.sh`, 602 probes (3 new: `n568` to `n570`) | 602 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,950 fixtures: 4,839 pass, 93 refused, 12 snapshot, 6 wrong, the same six as the first part |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 57 as written |
| `tests/run.sh`, no flag | 5,283 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 85` (a seed nothing had run) | 37 the base compiler rejects, 29 clean, 2 clean with a warning, 67 leak with a warning, 163 refused, 2 leak with nothing said that leak more with no flag; 0 use of freed memory, 0 wrong answer |

Fixtures `owned-sig-panic-ends-path` (leak-checked) and
`errors/owned-sig-panic-arm-does-not-hide-move` (a panic on one arm does
not hide a move on the other).

Of step 5's 26 checker limits, 4 are gone and 22 are left.

### Step 8, third part (2026-12-24): the leak gate's fixtures with the flag, the one build failure, and the 18 reports

Three things, in the order they were found.

**1. The open `owned-containers` reports, run under this flag** (item 9,
step 4). `bash tools/spike/owned-reports.sh` builds a repro written from
each report (`tools/spike/reports/<report>.<n>.tur`) and every fixture the
report names (`tools/spike/reports/fixtures.txt`) under AddressSanitizer
three ways: no flag, `--enable=owned-containers`, `--enable=owned-sig`.
185 programs. No build that runs prints something else than the no-flag
build.

| Report | Its repro: no flag / owned-containers / owned-sig | The fixtures it names, under owned-sig |
| --- | --- | --- |
| [closure-stored-beyond-its-let-has-no-owner](../reported/closure-stored-beyond-its-let-has-no-owner.md) | clean / clean / clean (TUR-W0731); leak:80 / clean / clean | 50: 20 clean, 17 leak, 12 refused, 1 UNSOUND |
| [closure-sum-field-handed-out-leaks](../reported/closure-sum-field-handed-out-leaks.md) | clean / clean / clean | 25: 14 clean, 2 leak, 9 refused |
| [container-elements-have-no-owner](../reported/container-elements-have-no-owner.md) | leak:80 / leak:48 / leak:48 | 3: 1 clean, 1 leak, 1 refused |
| [generic-sum-wide-struct-box-has-no-owner](../reported/generic-sum-wide-struct-box-has-no-owner.md) | clean / clean / clean | 16: 12 clean, 4 leak |
| [handler-continuation-captured-by-lambda-resumed-after-free](../reported/handler-continuation-captured-by-lambda-resumed-after-free.md) | UNSOUND / UNSOUND / UNSOUND (TUR-W0725) | none named |
| [mixed-container-closure-sum-local-partly-leaks](../reported/mixed-container-closure-sum-local-partly-leaks.md) | leak:192 / leak:24 / leak:24 | 3: 3 clean |
| [mut-container-arg-read-after-later-argument-sets-it](../reported/mut-container-arg-read-after-later-argument-sets-it.md) | leak:112 / leak:56 / refused | 1: 1 refused |
| [mut-glued-sum-local-set-leaks](../reported/mut-glued-sum-local-set-leaks.md) | leak:112 / leak:112 / leak:112 | 7: 5 clean, 2 leak |
| [owned-container-in-mut-cell-never-dropped](../reported/owned-container-in-mut-cell-never-dropped.md) | leak:224 / clean / clean | 2: 2 clean |
| [owned-containers-reads-freed-memory-on-ownership-probes](../archive/owned-containers-reads-freed-memory-on-ownership-probes.md) | leak:280 / UNSOUND / leak:168 (TUR-W0731); leak:80 / UNSOUND / refused | none named |
| [owned-param-wrapped-in-sum-other-path-leaks](../reported/owned-param-wrapped-in-sum-other-path-leaks.md) | leak:336 / leak:224 / clean | 6: 3 clean, 3 refused |
| [owned-unwrap-or-fresh-default-leaks](../reported/owned-unwrap-or-fresh-default-leaks.md) | leak:376 / clean / leak:264 (TUR-W0731); leak:168 / leak:56 / refused | 5: 1 leak, 4 refused |
| [rebuild-with-part-from-elsewhere-leaks](../reported/rebuild-with-part-from-elsewhere-leaks.md) | leak:280 / leak:280 / refused | 1: 1 clean |
| [recursive-field-binder-pushed-into-vec-emits-bad-c](../reported/recursive-field-binder-pushed-into-vec-emits-bad-c.md) | build-error / build-error / build-error (TUR-W0731) | 2: 2 clean |
| [struct-sum-field-handed-out-leaks](../reported/struct-sum-field-handed-out-leaks.md) | leak:248 / leak:136 / leak:136 (TUR-W0731) | 6: 5 clean, 1 refused |
| [sum-local-of-closure-struct-leaks](../reported/sum-local-of-closure-struct-leaks.md) | clean / clean / clean | 14: 9 clean, 2 leak, 3 refused |
| [sum-with-container-arm-node-never-freed](../reported/sum-with-container-arm-node-never-freed.md) | clean / clean / clean | 26: 14 clean, 12 refused |
| [unannotated-vec-late-fixed-ctor-elements-leak](../reported/unannotated-vec-late-fixed-ctor-elements-leak.md) | leak:88 / leak:32 / leak:32 | 1: 1 clean |

Read with care: a fixture is built here with none of its own flags, so a
`-kept` fixture (one that pins a leak) counts as a leak, and a fixture the
flag refuses is a port, not a fix. What the table settles:

- **No report is closed by the change of flag alone.** Every report whose
  repro runs clean under this flag (6 of them) names at least one fixture
  that still leaks or is refused, or its "still open" shapes are the base
  compiler's. None is archived. Each carries a status line with its row.
- **The two memory errors of `owned-containers` are gone**
  (`owned-containers-reads-freed-memory-on-ownership-probes`: a leak with
  a warning and a refusal here). The one that is on all three builds is
  the base compiler's (`handler-continuation-captured-by-lambda-resumed-
  after-free`).
- **Four repros leak under this flag with no warning**, each less than or
  as much as with no flag: `container-elements-have-no-owner` (48 B),
  `mixed-container-closure-sum-local-partly-leaks` (24 B),
  `mut-glued-sum-local-set-leaks` (112 B),
  `unannotated-vec-late-fixed-ctor-elements-leak` (32 B). They are leaks
  the base compiler has and the pass does not claim; TUR-W0731 does not
  say them.
- **Two reports' repros leak here and not under `owned-containers`**:
  `owned-unwrap-or-fresh-default-leaks` (264 B with TUR-W0731; the
  library's getters, item 5) and 8 fixtures that are clean with no flag
  (the next finding).

**2. The flag adds leaks to ordinary leak-clean programs, and warns of
leaks that do not happen.** The table above showed fixtures clean with no
flag and leaking with it. Nothing measured that: the forced-on suite runs
with leak detection off and the score takes the `owned-*` fixtures only.
`SCORE_SET=leak-check bash tools/spike/owned-score.sh [--enable=owned-sig]`
now scores every fixture `tests/run-leak-check.sh` holds leak-free whose
own flags name neither ownership experiment, 547 of them, each with its
own flags plus the given ones.

| | Clean | Leak | of which no warning | Clean with a warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 (the gate's known leaks) | | | 0 | 0 |
| `--enable=owned-sig`, as found | 464 | 48 | 24 | 17 | 35 | 0 |
| `--enable=owned-sig`, after the fix below | 468 | 44 | 20 | 17 | 35 | 0 |

Of the 526 clean with no flag, after the fix: 467 clean, 30 refused, **29
leak** (10 with no warning, 19 with one). And 17 that run leak-free build
with a TUR-W0731 that says "so it leaks". Both are written up, with the
names, in
[owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](../reported/owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md),
which stays open.

One class is fixed. `(ok? (ok 1))` leaked the box, 16 B a call, with the
flag only. The base compiler marks a fresh sum box handed to a reader
"free after the reader"; the pass took that mark off every tracked
argument of a known callee, then bound and freed the value itself only
when its type has a free the pass knows (`temp_binds`), which an erased
`(Result int E)` with `E` not fixed does not. The mark now stays unless
the pass binds the value. 4 of the 14 silent added leaks; probe `n576`
(a leak on the build before, clean now), fixture
`owned-sig-lent-erased-sum-box-freed` (leak-checked).

The 10 that are left all hand a function value to a call or store one,
where the pass says nothing because it cannot tell a callee that frees
the lambda (a spawn) from one that does not: item 4, the ownership of
function types. That is the next thing to build, ahead of the refusals,
by the order of work (leaks before refusals).

**3. The one program that built without the flag and not with it is
refused.** A scope with something to free whose value is a function
value with a capturing lambda in tail position, in a function that itself
performs, failed with the effect backend's error. It is a refusal now,
with a help line and a tested pair (`tur explain TUR-E0724 form`, example
`form-2`): "a function value is the value of a scope that has something
to free, in a function that performs an effect"; the rewrite binds what
the scope frees with a `let` of its own around the code that calls the
function. Probes `n571` and `n573` (refused; a build error before),
`n572` (the rewrite, clean), `n574` and `n575` (a helper that does not
perform, and a lambda inside a performer, are not refused). Fixture
`errors/owned-sig-fn-value-past-free-in-performer`. The refusal is for
the one shape known. The pass still cannot ask the effect backend, which
runs after it, so the row of R1 is met for what is known and not proven.

| Check | Result |
| --- | --- |
| `owned-same.sh`, the second part's compiler against this one, 8,197 programs | 15 differ: `n571` and `n573` (the refusal) and 13 programs where the base compiler's free of a lent sum box is back; none newly refused but those two |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak (0 with no warning), 104 refused, 0 unsound: unchanged |
| `SCORE_SET=leak-check owned-score.sh`, 547 fixtures | the table above |
| `owned-probes.sh`, 607 probes (`n571` to `n575` new; `n576` added after, run alone) | 607 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,950 fixtures: 4,839 pass, 93 refused, 11 snapshot (`option-construct-byvalue-return-spec` matches again), 7 wrong: the same six, and `cps-tramp-resume-deep-1m`, which timed out in the full run and passes alone |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 59 as written |
| `tests/run.sh`, no flag | 5,283 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 86` (a seed nothing had run) | 34 the base compiler rejects, 21 clean, 3 clean with a warning, 78 leak with a warning, 162 refused, 2 leak with nothing said that leak more with no flag; 0 use of freed memory, 0 wrong answer |

### Step 8, fourth part (2026-12-24): three of the leaks the flag added

The 10 fixtures that leaked with the flag only and with no warning (third
part) had three causes. Two are fixed, one is warned, three fixtures are
left.

**1. A `^fat` handle the function owns, read by one lambda (5 fixtures:
`httpd-mw-etag`, `-request-id`, `-secure-headers`, `-timeout`,
`-trust-proxy`).** Every middleware of the library is `(let [_n next] (fn
[c] (httpd-call _n c) ...))`. The base compiler has the lambda's captured
data free a `^fat` handle it captured. Hole 33's rule marks a lambda that
captures such a handle through a local as borrowing it, since the local
may view a value that still has an owner; so the function owned `next`,
gave it up to the lambda, the lambda borrowed it, and nobody freed it.
New rule (`fat_sole_reader`): where the handle is a parameter this
function owns, or a local bound to it whole, and the one lambda is all
that reads it (no other mention in the function, a call through it
included; no other lambda that captures it; the lambda not under a `while`
or a `defer`), the lambda is its one holder and frees it, as with no flag.
The mark is the whole lambda's, so where another handle of the same
lambda is still borrowed, all of them are, as before the rule. Probe
`n577`, fixture `owned-sig-fat-handle-owned-by-its-one-lambda`.

Writing the probes that attack the rule found a **base-compiler error**:
the three shapes where the lambda is not the only reader (`n580` a call
through the handle after the lambda is gone, `n581` two lambdas, `n582` a
lambda made in a loop) read freed memory **with no flag**. With this flag
each is a leak. Filed as
[fat-handle-captured-through-alias-freed-under-other-readers](../reported/fat-handle-captured-through-alias-freed-under-other-readers.md)
(high, open). The rule's first version did not count a call through the
handle as a mention, and made `n580` the base compiler's error again; the
probe caught it before anything was committed.

**2. The payload box of a sum local whose value is a `match` over a call
(half of `sum-local-match-init-over-call-freed`).** For a local `(Option
Handler)` the pass frees the lambda inside and leaves the 16 B box to the
base compiler, which frees it when every tail of the local's value is
fresh. The pass carries a `match`'s value past the free of its scrutinee
in a hidden local, `(let [__osig_rN V] (do DROPS __osig_rN))`, and the
emitter read that local as not fresh. It now reads through it
(`vsp_value_tails_fresh`, `src/compiler/emit_expr.c`; flag-on only).
Probe `n579`, fixture `owned-sig-sum-local-match-init-box-freed`. The
same local in a function that performs still leaks its box (the other
half of that fixture, 320 B of its 640).

**3. A plain function parameter the function owns, captured by a lambda
it hands out (2 fixtures: `struct-closure-field-handed-out-freed`,
`closure-combinator-env-released`).** The caller boxes a bare function
to hand it over (16 B) and a lambda frees nothing it captured unless the
handle is `^fat`. Still a leak; it is warned now (TUR-W0731 was not said
for a function-valued parameter, on the ground that a parameter is not
the function's to free, which is wrong for one it owns). Probe `n578`.
The warning is also given on 2 fixtures that do not leak
(`fn-value-join-in-effectful-fn`, `fresh-closure-nonscalar-captures`):
the callee cannot see that every caller hands over a function that owns
no memory.

Left with no warning, of the 526 leak-free fixtures: 3.
`async-fn-param-spawn-awaited` (a lambda handed to a spawn),
`closure-moved-into-result-struct-cps`, and the performing half of
`sum-local-match-init-over-call-freed`.

| The leak gate's fixtures (547) | Clean | Leak | of which no warning | Clean with a warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 | | | 0 | 0 |
| the flag, as found (third part) | 464 | 48 | 24 | 17 | 35 | 0 |
| the flag, third part | 468 | 44 | 20 | 17 | 35 | 0 |
| the flag, now | **473** | **39** | **13** | 19 | 35 | 0 |

Of the 526 clean with no flag: 472 clean, 30 refused, **24 leak, 3 with
no warning** (29 and 10 after the third part). The other 10 with no
warning leak with no flag too.

| Check | Result |
| --- | --- |
| `owned-same.sh`, the second part's compiler against this one, 8,208 programs | 149 differ: the third part's 15, 10 files added since, and 124 whose C this part changes (48 of them the library's http middleware, 18 `arrow-*`, 12 capture-matrix programs: the 4 of those that build have the same verdict under ASan on both compilers, the other 8 the base compiler rejects with or without the flag); 743 refused, which is the third part's 742 and the error fixture it added |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak (0 with no warning), 104 refused, 0 unsound: unchanged |
| `SCORE_SET=leak-check owned-score.sh`, 547 fixtures | the table above |
| `owned-probes.sh`, 614 probes (`n576` to `n582` new) | 614 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,954 fixtures: 4,844 pass, 93 refused (the same 93), 11 snapshot, 6 wrong (the same six) |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 59 as written |
| `tests/run.sh`, no flag | 5,287 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 88` (a seed nothing had run) | 31 the base compiler rejects, 26 clean, 2 clean with a warning, 73 leak with a warning, 166 refused, 2 leak with nothing said that leak more with no flag; 0 use of freed memory, 0 wrong answer |

The first build of this part passed all of the above but one: the rule
made the library's `dfs-and` (`(fn [k] (g1 (fn [] (g2 k))))`, one handle
with a sole reader and one without) a lambda that "owns one function
value and borrows another", which is refused; the function turned opaque
and the ordinary fixture `self-recursive-goal-into-fat-sink` was refused
for it. The forced-on suite showed it (94 refused), the rule was made
all-or-nothing per lambda, and the whole chain was run again on that
build: the numbers above.

### Step 8, fifth part (2026-12-24): the last three leaks with nothing said

The three fixtures the fourth part left. Each was the pass taking a free
away from the base compiler and then not freeing; in each the base
compiler's free stands again. Of the 526 leak-free fixtures, **21 leak
with the flag now and every one is warned** (24 and 3).

**1. A sum local over a `match`, in a function that performs
(`sum-local-match-init-over-call-freed`).** The effect backend names the
`let` on the term that binds its local and asks about that local when
the value arrives. With the flag the value arrives in the pass's hidden
local (`__osig_rN`), which is its own let's value and so "leaves": the
question was never asked of `s`. The term is now named for the outer
`let` (`src/passes/cps_ir.c`, flag-on only). Probe `n585`, fixture
`owned-sig-sum-local-match-init-box-freed-cps`.

**2. A struct of lambdas bound to the value of a `handle`
(`closure-moved-into-result-struct-cps`).** The pass knows no owner of
such a value (it is "a view of nobody") and never frees it, but it
cleared the base compiler's free of the local's lambdas as it does for
every struct local. Not for a local bound to a `handle`, an `await` or
a `perform` now. Probe `n583`, fixture
`owned-sig-struct-of-lambdas-from-handle-freed`.

The first form of this rule was "any struct local whose value is a view
of nobody", and it was **wrong**: a generic call the pass cannot read
gives such a value too, and it can be one of the call's arguments.
In `(let [o (Only ..) p (idg3 o)] ..)` the pass frees `o` and the base
compiler then freed `p`, the same lambda. The probes, both scores and
the generator passed; the forced-on suite under ASan caught it in the
ordinary fixture `fnfield-struct-through-let-bound-generic-identity-kept`
(3 fixtures with an ASan report where there had been 2). Narrowed to the
three forms, attacked with probe `n587` (the generic call; a `handle`
whose value comes from a clause and is a struct the function owns; a
`perform` answered with a struct the handler's function owns), and the
whole chain run again. Nothing of the first form was committed.

**3. A `^fat` function parameter that is itself the operand of an
`async` (`async-fn-param-spawn-awaited`).** A plain one is wrapped in a
lambda, which the pass already read as "the spawn may keep it"; the
`^fat` one arrives bare, was read as given away, so as consumed, and the
caller dropped the base compiler's free of its lambda. Read as "may be
kept" too. Probe `n584`, fixture
`owned-sig-fat-fn-param-spawned-freed-by-caller`.

**What the 21 are.** By the warning each gets: 10 TUR-W0727 (a local
live across a `perform` in a program one of whose handlers resumes
twice: the pass never frees it, the base compiler frees it once at the
handler's boundary), 9 TUR-W0726 (a `^fat` parameter a lambda's value
keeps), 2 TUR-W0731 alone. Probe `n586` is the first kind in 25 lines.

**The count of wrong warnings was low.** `owned-score.sh` counted a
clean program as wrongly warned only for TUR-W0731. TUR-W0726 and
TUR-W0727 say "is never freed" as well. Counting all three, 34 of the
leak gate's fixtures run leak-free with a warning that they leak (19
by the old count, which was 19). The tool counts all three now. It also
scored a program that ran out its 60 s as a memory error ("stdout
mismatch (rc=124)"): two deep-recursion fixtures got that on this run
from binaries byte-identical to ones scored clean. They are a TIMEOUT
line now, and run alone both are clean (84 s and 97 s).

| The leak gate's fixtures (547) | Clean | Leak | of which no warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 | | 0 | 0 |
| the flag, fourth part | 473 | 39 | 13 | 35 | 0 |
| the flag, now | **476** | **36** | **10** | 35 | 0 |

The 10 with no warning leak with no flag too.

| Check | Result |
| --- | --- |
| `owned-same.sh`, the fourth part's compiler against this one, 8,216 programs | 12 differ: the three fixtures above, 8 files added since, and `mut-cell-shared-by-struct-lambdas-cps` (a struct bound to a `handle`: it leaked 128 B, 64 B now); 743 refused, as before |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak (0 with no warning), 104 refused, 0 unsound: unchanged |
| `SCORE_SET=leak-check owned-score.sh`, 547 fixtures | the table above |
| `owned-probes.sh`, 619 probes (`n583` to `n587` new) | 619 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,957 fixtures: 4,845 pass, 93 refused (the same 93), 11 snapshot (the same 11), 8 wrong: the same six, and two that ran out their time (`cps-tramp-resume-deep-1m`, `cps-tramp-resume-multicase-500k`; their C is byte-identical to the fourth part's, and they ran out their time again run alone) |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 59 as written |
| `tests/run.sh`, no flag | 5,290 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 90` (a seed nothing had run) | 24 the base compiler rejects, 30 clean, 1 clean with a warning, 68 leak with a warning, 174 refused, 3 leak with nothing said and leak as much with no flag; 0 use of freed memory, 0 wrong answer |

### Step 8, sixth part (2026-12-24): a struct of lambdas kept across a `perform`

The largest group of the 21 fixtures that leaked with the flag only: 10
with TUR-W0727. In a program one of whose handlers resumes twice, the
pass never frees a local that is live across a `perform` (its free would
be in a continuation that runs twice). The base compiler does free a
struct local's lambdas there: once, at the handler's boundary, after
every resume has run. The pass had taken that free away when it bound
the local, as it does for every struct of a type it frees, so the lambda
leaked, with the warning.

**Rule.** A struct local the pass pins at a `perform`, and for no other
reason, keeps the base compiler's free of its lambdas (`pin_live`,
`pinheld_add`, `elab_ownsig_finish`). Not a parameter, not `^mut`, not
one a field was moved out of. The pass frees nothing of such a local,
moves nothing out of it afterwards (a move of a pinned owner is refused)
and had moved nothing out of it before, so the base compiler's free is
the only one, as with the flag off. Where the base compiler had put the
free on a second name (`(let [o (Only ..) q (idg o)] ..)`: it picks
`q`), that name's stands. TUR-W0727 is said for such a local only when
the base compiler's free does not stand, which is known once every
function is walked: the warning waits until then.

**8 of the 10 are clean:** `closure-arg-owned-by-result-struct`,
`closure-moved-to-its-destination`,
`cps-fnfield-struct-handed-back-after-perform`,
`fnfield-struct-lent-to-performing-reader-freed`,
`fnfield-struct-not-returned-by-generic-freed`,
`fnfield-struct-through-generic-identity-freed`,
`mut-cell-owned-by-its-one-lambda`,
`mut-cell-shared-by-struct-lambdas-cps`. The other two
(`fnfield-struct-captured-by-factory-result-freed`,
`struct-field-closure-sum-freed`) give a struct to a lambda as well
(TUR-W0731) and stay with function types.

Probe `n588` (five shapes, clean, no warning), fixture
`owned-sig-struct-of-lambdas-across-multishot-perform-freed`. Probe
`n589` attacks it: a `^mut` struct assigned after the `perform`, a
struct with a vector beside its lambda, a struct whose lambda another
struct held first. No memory error; the first two leak as much with no
flag, the third leaks 24 B with the flag only, with the warning.

**Tried and put back.** The same build also dropped TUR-W0727 for a
lambda local, on the ground that the pass frees a lambda local in two
cases only and otherwise leaves it to the base compiler, pinned or not.
That removed 14 wrong warnings and made three fixtures outside the leak
gate (`effect-multishot-capturing-lambda`,
`mut-aggregate-captured-by-lambda-effects`,
`mut-closure-captured-by-lambda-effects`) leak with nothing said: the
base compiler leaks those lambdas, with or without the flag, and the
warning had been right. The pass cannot tell the two apart, so the
warning is back and the chain was run again on that build. TUR-W0727 is
wrong on 14 of the leak gate's fixtures, most of them for a lambda
local; function types decide it.

| The leak gate's fixtures (547) | Clean | Leak | of which no warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 | | 0 | 0 |
| the flag, fifth part | 476 | 36 | 10 | 35 | 0 |
| the flag, now | **484** | **28** | **10** | 35 | 0 |

Of the 526 clean with no flag: 483 clean, 30 refused, **13 leak, each
with a warning** (21 after the fifth part, 29 as found). 35 run
leak-free with a warning that they leak (34 before: fixtures that leaked
with two warnings and are clean now still carry the other one). The 13,
by warning:
9 TUR-W0726 (a `^fat` parameter kept by a lambda's value), 2 TUR-W0727, 2 TUR-W0731 alone.

| Check | Result |
| --- | --- |
| `owned-same.sh`, the fifth part's compiler against this one, 8,219 programs | 14 differ: the 8 fixtures above, 3 whose warnings changed in place or number and nothing else (`closure-handed-back-by-generic-call`, clean before and after; `closure-owner-struct-cps-reaped` and `cps-byvalue-struct-closure-field-value`, refused before and after), and 3 files added since; 743 refused, as before |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak (0 with no warning), 104 refused, 0 unsound: unchanged |
| `SCORE_SET=leak-check owned-score.sh`, 547 fixtures | the table above (482 clean and 2 that ran out their 60 s, both clean run alone in 65 s and 66 s) |
| `owned-probes.sh`, 621 probes (`n588`, `n589` new) | 621 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,958 fixtures: 4,847 pass, 93 refused (the same 93), 11 snapshot (the same 11), 7 wrong: the same six, and `cps-tramp-resume-deep-1m` out of time, its C unchanged |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 59 as written |
| `tests/run.sh`, no flag | 5,291 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 92` (a seed nothing had run) | 35 the base compiler rejects, 26 clean, 2 clean with a warning, 66 leak with a warning, 169 refused, 2 leak with nothing said and leak as much with no flag; 0 use of freed memory, 0 wrong answer |

### Step 8, seventh part (2026-12-25): a lambda called by name while its struct holds it

`(let [cap (fn ..) h (Holder cap 1)] (cap 2) .. h)`. The constructor
took the lambda, and the name `cap` is then called. The pass read that
as a second holder (nothing counts holders of a function value), marked
the lambda never-freed where it is bound, and warned (TUR-W0726). The
base compiler frees it. 4 of the 13 fixtures that leaked with the flag
only are this shape.

**Rule** (`held_live`, `holder_note`). A lambda local that a struct or
sum local's constructor took, called by its own name, is a borrow of
that local's field, not a second holder, while the local is still where
it was bound: owned whole by this function, not moved, no field moved
out, not `^mut` (a field of a `^mut` local can be assigned, which frees
the lambda), not captured, not pinned, still in scope. Only a call's
head. A second name for the lambda (`(let [g cap] ..)`) or handing it on
again is a second holder, as before.

**4 are clean:** `closure-moved-and-called`,
`closure-moved-and-called-cps`, `closure-moved-past-pure-call-cps`,
`sum-closure-payload-fresh-call-dropped`.

Probe `n590` (five shapes, clean, no warning) and fixture
`owned-sig-lambda-called-by-name-while-its-struct-holds-it`. Probe
`n591` attacks it with the holder gone by the time of the call: freed by
a callee on one path, earlier in the same call's arguments, before a
later binding, in one arm of an `if`, or out of scope. Each is marked
and warned as before (leak, TUR-W0726); none is a memory error.

On the way: `n590` leaks 24 B with no flag (and not with it). A struct
of a lambda returned by a call is not freed in a `main` that also has a
`handle`, when the callee called the lambda by name. Filed:
[lambda-struct-result-bound-in-handling-fn-leaks](../reported/lambda-struct-result-bound-in-handling-fn-leaks.md).

**What the other 9 need.** Looked at one by one. 5 carry TUR-W0726 for a
lambda that really has two holders at once (a struct a callee returned
and the caller's own name; a global and a struct). No rule about scopes
frees those: the holders have to be counted. A function value's box has
a one-word header that every drop goes through, so a count can live
beside it; that is the next part. The other 4 are a function parameter
captured by a lambda that outlives the call (TUR-W0731) and a struct
with a sum-of-lambda field (TUR-W0727).

| The leak gate's fixtures (547) | Clean | Leak | of which no warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 | | 0 | 0 |
| the flag, sixth part | 484 | 28 | 10 | 35 | 0 |
| the flag, now | **488** | **24** | **10** | 35 | 0 |

Of the 526 clean with no flag: 487 clean, 30 refused, **9 leak, each
with a warning** (13 after the sixth part, 29 as found). 35 run
leak-free with a warning that they leak.

| Check | Result |
| --- | --- |
| `owned-same.sh`, the sixth part's compiler against this one, 8,222 programs | 11 differ: the 4 fixtures above, 4 matrix programs of the same shape (80 B leaked to none, printing what the no-flag build prints), `fnfield-struct-holder-closure-freed` (refused before and after, one warning fewer) and 2 files added since; 743 refused, as before |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak (0 with no warning), 104 refused, 0 unsound: unchanged |
| `SCORE_SET=leak-check owned-score.sh`, 547 fixtures | the table above (486 clean and 2 that ran out their 60 s, both clean run alone in 84 s and 83 s) |
| `owned-probes.sh`, 623 probes (`n590`, `n591` new) | 623 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,959 fixtures: 4,847 pass, 93 refused (the same 93), 11 snapshot (the same 11), 8 wrong: the same six, and `cps-tramp-resume-deep-1m` and `cps-tramp-resume-multicase-500k` out of time, their C unchanged |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 59 as written |
| `tests/run.sh`, no flag | 5,292 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 93` (a seed nothing had run) | 39 the base compiler rejects, 38 clean, 1 clean with a warning, 78 leak with a warning, 143 refused, 1 leaks with nothing said and leaks as much with no flag; 0 use of freed memory, 0 wrong answer |

### Step 8, eighth part (2026-12-25): the holders of a lambda that has more than one are counted

`(let [g (fn ..) a (hold g 1)] (set! kept g) (g 1))`. One lambda, three
holders at once: a struct a callee made, a global, and the name. Until
now the pass marked such a lambda never-freed where it is bound and
warned (TUR-W0726). No rule about scopes frees it, because no one holder
outlives the others on every run. So the holders are counted.

**Rule.** A let-bound lambda, or a `^fat` parameter the function owns,
that an earlier walk found to have two holders is *counted* on the last
walk (`osig_counted`). Each time the name is stored (handed to a
constructor, a function that keeps it, a `set!`), a retain is written in
front of the expression that does the store, and the name is not moved:
it keeps its own hold and lets it go where its scope ends. Every holder
already drops a function value through the one-word header in front of
its box. The first retain puts the count and the box's header in a table
and replaces the header; each drop takes one off; the last one puts the
header back and runs the drop the box always had.

**This is a run-time mechanism, and it is new for this pass.** The table
(`ensure_osig_pin` in `emit_module.c`: a hash table keyed by the box's
address, one lock) is emitted only into a program in which the pass
counted or marked something. A lambda with one holder pays nothing. A
counted one pays a table lookup under the lock for each extra holder
taken and each holder dropped. The alternative is what was there: never
free it and say so. `TUR_OSIG_NO_COUNT=1` in the compiler's environment
turns the counting off and gives the old behaviour, for comparison.

**Where the pass cannot say when a holder takes the lambda, it does not
count** (`uncount`): the lambda is marked never-freed and warned, as
before, which makes any retain already written do nothing.

| Shape | Why not counted |
| --- | --- |
| `(hold (if c g j) 2)` | the store happens on one path only, and the retain would be written in front of the whole `if` |
| another lambda captures `g` | that lambda's body stores `g` without the count |
| `g` is live across a `perform`, in a program where a handler may resume twice | the release at the end of the scope would run once per resume |
| a tail call is handed `g` both to keep and to read | the release cannot go after the call (the loop would grow the stack) and cannot be dropped against the retain (the next turn may let its hold go and read on) |
| `g` leaves by a route other than a call's head, a second name, an argument, a store or a function-typed value: read as a plain word, the value of a function of type `ptr<void>`, handed to code the pass has not read, the value of one arm of a join, a view of it kept or returned | nothing there takes a hold, and the name's release at the end of its scope would end the lambda under whoever read it |
| a lambda's own `^fat` parameter; a name first found shared on the last walk; a `^mut` name | as before |

A tail call handed `g` only to keep is the one place a retain is taken
back: `(do (retain g) (loop .. g ..))` followed by `g`'s release is the
call alone, the callee taking the name's hold. That is done only when
every retain in front of the call is for an argument of that call, by
the identity of the expression (`rwrap_cancels`).

**5 fixtures of the leak gate are clean:** `closure-struct-partly-owned`,
`fn-value-join-box-reclaimed`, `fnfield-struct-binder-borrowed-closure`
(3 of the 9 that leaked with the flag only), and `closure-move-refused`,
`closure-moved-to-its-destination-kept`, which leak with no flag too.

**One reads worse and is not:** `closure-struct-partly-owned-kept` leaked
with TUR-W0726 and leaks 48 B now with no warning (72 B with no flag).
The 48 B are two lambdas a `set!` of a struct field replaced, which the
base compiler does not free and the fixture's `known-leak` marker
records; the warning it lost was about other lambdas, which are freed
now. The score counts it: 11 leaks with nothing said, 10 before, all 11
leaking with no flag as well.

**Probes.** 36 probes expected the mark. 26 are clean with no warning
now. The other 10 carry TUR-W0731, and 5 of them still leak (`n171`,
`n184`, `n195`, `n197`, `n198`): the lambda is freed, and what a lambda
with more than one holder captured is still given up (open, below). New: `n592` (ten shapes, clean, no warning: two structs and the
name; a global; a struct per turn of a loop; a struct that outlives the
name; one arm of an `if`; a `^fat` parameter stored twice and handed to
a self tail call; a `match` that takes the lambda out of one holder;
1,500 counted lambdas alive at once) and `n593` (the five shapes of the
table above: leak, TUR-W0726, no memory error). `n591`, the seventh
part's attack, is clean with no warning. Fixture
`owned-sig-lambda-holders-counted`.

**Four things were wrong on the way.** Three were found before this was
measured as a whole. The retain in front of a tail call was first
taken back whenever the name's release came next, which is wrong when
the call also reads the name (the fourth row of the table; no program
in the tree has it, `n593` does now). The table was a list scanned on
every retain and drop. And it was written into every program that calls
a function value in a function that performs.

**The fourth was a use-after-free, and the forced-on suite found it, not
a probe.** `vec-captureless-fat-closure-readback` and
`vec-typed-fat-closure-readback` have a `^fat` parameter that a self
tail call takes and that is also the value of the function, whose type
is `ptr<void>`. The parameter was counted, the function's value was a
view of it that nothing counted, and the release at the end of the
function freed the lambda the caller then called. A counted name is now
marked instead whenever it leaves by a route the count does not cover
(the fifth row of the table). Both fixtures leak what they leak with no
flag (184 B and 192 B) and say so. Probe `n594` is the first of them.
The 625 probes, both scores and the generator all passed with this
fault in the tree: none of them had the shape.

**Still open.**

- 6 fixtures leak with the flag only, each with a warning:
  `closure-arg-captured-by-factory-result-freed`,
  `closure-combinator-env-released`,
  `fn-param-boxed-into-local-holder-freed`,
  `fnfield-struct-captured-by-factory-result-freed`,
  `struct-closure-field-handed-out-freed` (TUR-W0731: a plain function
  parameter, a `{code, data}` pair with no header to count through,
  captured by a lambda that outlives the call) and
  `struct-field-closure-sum-freed` (TUR-W0727: a struct with a
  sum-of-lambda field).
- What a counted lambda captured (a container, another lambda) is given
  up (TUR-W0731), as it was when the lambda was marked. The lambda's own
  drop could free it if it were moved into the lambda.
- A program linked from several object files has one table in each.
  The counts stay right (a second file counts on top of the first's
  header and hands back to it). What is lost across files is the
  effect backend's knowledge that a counted box of a plain function is
  one, as it already is for a static box; the call then takes that
  backend's fallback. Not tested: every program in the tree that the
  pass counts in is one C file.
- 32 fixtures run leak-free with a warning that they leak (35 before).

| The leak gate's fixtures (547) | Clean | Leak | of which no warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 | | 0 | 0 |
| the flag, seventh part | 488 | 24 | 10 | 35 | 0 |
| the flag, now | **493** | **19** | **11** | 35 | 0 |

Of the 526 clean with no flag: 490 clean, 30 refused, **6 leak, each
with a warning** (9 after the seventh part, 29 as found). 32 run
leak-free with a warning that they leak.

**Checks, all on the build this was committed from** (after the fourth
fix; the chain was stopped and started again three times before it, once
for each of the first three, and run once more in full after the
fourth).

| Check | Result |
| --- | --- |
| `IGNORE_TEMP_NUMBERS=1 owned-same.sh`, the seventh part's compiler against this one, 8,226 programs | 96 differ, 743 refused by both. 90 of the 96 carried TUR-W0726 on the seventh part's compiler: 70 lost it (9 of those are refused by both compilers, for another reason) and 20 keep it (2 refused by both). 5 differ only in the numbers of hidden locals the option does not cover. 1, `hkt-generic-forwarded-continuation`, was marked never-freed without a warning before and has the warning now; it leaks 48 B either way, and with no flag |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak (0 with no warning), 104 refused, 0 unsound: unchanged |
| `SCORE_SET=leak-check owned-score.sh`, 547 fixtures | the table above (491 clean and the usual 2 that ran out their 60 s); the same verdict for every fixture before and after the fourth fix |
| `owned-probes.sh`, 626 probes (`n592`, `n593`, `n594` new; 36 re-headed) | 626 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,960 fixtures: 4,849 pass, 93 refused (the same 93), 11 snapshot (the same 11), 7 wrong: the same six, and `cps-tramp-resume-deep-1m` out of time. **Before the fourth fix: 9 wrong, the two `vec-*-fat-closure-readback` fixtures with a use-after-free** |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 59 as written |
| `tests/run.sh`, no flag | 5,293 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 95` (a seed nothing had run) | 40 the base compiler rejects, 26 clean, 4 clean with a warning, 81 leak with a warning, 148 refused; 0 use of freed memory, 0 wrong answers the flag adds. 1 prints a wrong answer with and without the flag: the base compiler's, reported as [if-arm-generic-call-at-option-of-vec-unwraps-the-other-arm](../reported/if-arm-generic-call-at-option-of-vec-unwraps-the-other-arm.md) |

Not measured: `tests/run-leak-check.sh` as a whole (the leak-gate score
above runs its 547 fixtures with the flag on, by another harness), and a
counted lambda in a program built from more than one C file.

### Step 8, ninth part (2026-12-25): a lambda that leaves its function owns the function parameter it captured

`(defn mk [f : (fn [int] int)] : (fn [int] int) (fn [x : int] : int (f x)))`.
The factory takes `f` over (its caller gives it up), and the lambda that
leaves captured it. Until now nothing freed `f`: a lambda frees nothing it
captured, so `f` leaked and the pass said so (TUR-W0731). This was 5 of the
6 fixtures that leaked with the flag only.

**Rule.** Where one lambda leaves the function and is the one thing that
can still reach a function parameter the function took over, that lambda
owns the parameter: its captured data frees `f` when the lambda is freed
(`osig_env_take_fn`; the emitter's `emit_owned_capture_release`). It is
the rule a container captured by a leaving lambda already had
(`env_takes`), with the same conditions: the lambda is made once, nothing
names the parameter after it, no sibling operand reads or calls it, no
inner lambda captures it. It holds for both ways a function parameter
travels: the by-value `{env, fn}` pair (a type of all words), and the one
handle a function type with a struct argument has.

**And a path that hands the parameter to nobody frees it**
(`plain_fn_owned`, `osig_build_polyfn_drop`):
`(if c (fn [x] (f x)) a2)` frees `f` in the second arm, and
`(if (> n 100) (do (set! gf f) 1) (f n))` frees it after the call. Both
leaked with nothing said, the second one before this part too. Not in a
function that performs (the free would run once per resume), a lambda or
a method.

`TUR_OSIG_NO_TAKE_FN=1` in the compiler's environment turns both off, for
comparison. `TUR_OSIG_TRACE=1` prints `osig: lambda-takes-fn-param` and
`osig: fn-param-freed` where they apply.

**Not taken over, and still said (TUR-W0731):**

| Shape | Why |
| --- | --- |
| two lambdas capture the parameter, at once or one in each arm of an `if` | neither is the only one that can reach it. (One per arm could each own it; not built) |
| the lambda is bound to a name and called, or the parameter is called, after the lambda was made | something else still reads the parameter |
| the function performs, or is a lambda or a method | as above |

Refused, as before this part: a factory that takes its parameter over
used as a value (`(let [m mk] ..)`), or handed to a parameter that is
also handed a function that does not; a global's lambda, or a struct's
field that is read again, handed to such a factory.

**Three things were wrong on the way.**

1. **A double free, in a caller emitted in continuation style.** That
   backend binds a lambda it hands to a call to a hidden local and frees
   it when the call's value dies (`__dk_reap_closure`). With the rule
   above the factory's lambda frees it too. `((mk (fn ..)) 1)` inside a
   function with a self tail call was a heap-use-after-free on the first
   build. No probe had the shape: every probe that called such a factory
   did so from `main`. Found by writing the caller as a loop to make the
   leak checker see the leak. That backend now leaves a lambda alone when
   it was handed to a parameter the callee takes over
   (`osig_fn_to_callee`, `osig_arg_taken` in `src/passes/cps_ir.c`).
2. **A leak with nothing said, which the first build added**: the arm of
   `maybe` that makes no lambda. Before, both arms leaked with a warning;
   after the rule, the warning was gone and that arm still leaked. Hence
   the free on a path that hands the parameter to nobody.
3. **Two fixtures the leak gate holds clean leaked 24 B each**, with a
   warning (`closure-handed-back-by-generic-call`,
   `closure-in-confined-struct-multishot`). The fix for (1) was first
   written as "that backend frees no lambda the pass moved". A lambda in
   a struct that is kept across a `perform` is moved, and that backend's
   free is the only one it has. **The leak-gate score found this; the
   probes, the owned programs' score and the forced-on suite all passed
   with it in the tree.** The fix is the narrower rule in (1).

**3 of the 6 fixtures that leaked with the flag only are clean:**
`closure-arg-captured-by-factory-result-freed`,
`closure-combinator-env-released`,
`struct-closure-field-handed-out-freed`. None has a warning.

**Still open.**

- 3 fixtures leak with the flag only, each with a warning:
  `fn-param-boxed-into-local-holder-freed` (TUR-W0731: a function
  parameter put in a local `Some` or constructor, which the pass has no
  free for), `fnfield-struct-captured-by-factory-result-freed`
  (TUR-W0731 and TUR-W0727: a struct with a lambda field captured by the
  lambda that leaves), `struct-field-closure-sum-freed` (TUR-W0727: a
  struct with a sum-of-lambda field).
- **A `^mut` local that holds a lambda and is given another leaks, and
  nothing says so** (24 B a turn with the flag, 48 B without). Not from
  this part: the same on the eighth part's compiler. Found here because
  TUR-W0731 on a factory used to be printed beside it. Probe `n605` pins
  it as a leak with no warning.
- In a function emitted in continuation style, the lambda a *generic*
  factory returns, called at once, is never freed, flag or no flag, and
  the C has a pointer assigned to an integer. With the flag nothing says
  so. The base compiler's:
  [cps-generic-fn-result-called-at-once-assigns-pointer-to-int](../reported/cps-generic-fn-result-called-at-once-assigns-pointer-to-int.md).
- What a counted lambda captured, the 31 wrong warnings, and the
  rest of the eighth part's list.

Also found, and the base compiler's: a partial application that captures
a function-typed argument does not compile
([report](../reported/partial-application-with-fn-typed-captured-arg-emits-uncompilable-c.md)).

| The leak gate's fixtures (547) | Clean | Leak | of which no warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 | | 0 | 0 |
| the flag, eighth part | 493 | 19 | 11 | 35 | 0 |
| the flag, now | **496** | **16** | **11** | 35 | 0 |

Of the 526 clean with no flag: 493 clean, 30 refused, **3 leak, each
with a warning** (6 after the eighth part, 29 as found). 31 run leak-free with a
warning that they leak (32 before).

**Checks, all on the build this was committed from** (`dea630be`'s
compiler). The chain was run in full twice: once on the build with fault
3, which is how it was found, and once on this one.

| Check | Result |
| --- | --- |
| `IGNORE_TEMP_NUMBERS=1 owned-same.sh`, the eighth part's compiler against this one, 8,238 programs | 112 differ, 746 refused by the new build (743, and the 3 new probes that are refused). 73 differ only by one macro the helper block gains. 39 have the new frees: 21 lose TUR-W0731 (18 all of it, 3 some), 11 are the library's parser combinators with no change in what is said, and 7 have a free on a path that kept nothing. No program has a free taken away other than the continuation-style backend's own free of a lambda a factory now owns (2 programs) |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak (0 with no warning), 104 refused, 0 unsound: unchanged |
| `SCORE_SET=leak-check owned-score.sh`, 547 fixtures | the table above (494 clean and the usual 2 that ran out their 60 s). Against the eighth part, fixture by fixture: 3 leak to clean, 1 loses a wrong warning, nothing else moves. **On the build with fault 3: 2 clean to leak** |
| `owned-probes.sh`, 637 probes (`n595` to `n605` new; `n250`, `n468`, `n469`, `n578` re-headed: a leak or a wrong warning gone) | 637 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,961 fixtures: 4,849 pass, 93 refused (the same 93), 11 snapshot (the same 11), 8 wrong: the same seven, and `cps-tramp-resume-multicase-500k` out of time. That fixture's C is byte for byte the eighth part's, and alone it takes 52 to 70 s under ASan against the harness's 60 s; it passed on the first full run of this part. 2 ASan reports, the usual two |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 59 as written, and 60 with the guide's new example (`guide-compose`), added after the chain and run by itself: clean, and 72 B leaked with this part's rule off |
| `tests/run.sh`, no flag | 5,294 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 96` (a seed nothing had run) | 40 the base compiler rejects, 35 clean, 3 clean with a warning, 76 leak with a warning, 144 refused; 0 use of freed memory, 0 wrong answers. **2 leak with the flag and nothing said** (programs 172 and 272: 48 B and 24 B, against 792 B and 376 B with no flag). Both are the same on the eighth part's compiler and with this part's rule off, so not from this part: a lambda in an `Option` made in a continuation after a `perform`. Open; `owned-fuzz.py --n 1 --start 272 --seed 96` shows it |

Not measured: `tests/run-leak-check.sh` as a whole (the leak-gate score
runs its fixtures with the flag on by another harness; the new fixture
was run under LeakSanitizer by hand), and a factory in one C file called
from another.

### Step 8, tenth part (2026-12-25): a `^mut` local that holds a lambda owns it

`(let [^mut g (mk 1)] (set! g (mk i)) (g 1))` leaked the first lambda,
flag or no flag, and with the flag nothing said so (the ninth part's
probe `n605`). The base compiler frees a let-bound lambda where its
scope ends and nothing where it is replaced, and it judges the scope end
by the lambda the local was first bound to.

**Rule.** For a `^mut` local of function type the pass writes every
free itself (`mut_fn_local_free_ok`, `mk_drop_x`), as it does for a
`^mut` container local:

- at a `set!`, the lambda the local held, unless it had moved;
- on a path that did not hand it on, where another did;
- at a `return`;
- where the scope ends.

Both backends' own scope-end free is off for such a local
(`osig_fn_fate` 2 for the direct emitter, `osig_fn_to_callee` for the
continuation-style one). The free goes through the lambda's header, so a
named function's constant box is left alone, and a local first bound to
a named function is an owner too (`bind`: it was "holds nothing" before,
and whatever a later `set!` gave it leaked).

Not for: a local a lambda captured (it lives in a cell the lambda
shares), a parameter, a local in a function that performs (the `set!`
could run once per resume), in the library, or in a function the pass
does not read. **In a function that performs, TUR-W0731 now says the
lambda leaks** (`warn_mut_fn_set`); it said nothing before.

`TUR_OSIG_NO_SET_FREE=1` in the compiler's environment turns the rule
and the warning off, for comparison. `TUR_OSIG_TRACE=1` prints `osig:
mut-lambda-freed` and, per lambda local, `osig: fn-fate`.

**What it costs: a refusal.** A second name for the lambda, used after
the local is assigned, is refused ("a view is used after its owner was
assigned"). That was already so when the local was bound to a call's
result (`n610`, `n611`). It is new when the local was bound to a named
function, which nothing frees: the rule goes by the local's type, not by
what it holds (`n612`). None of the suite's 4,961 fixtures, the 333
owned programs or the leak gate's 547 is refused for it: the forced-on
suite refuses the same 93 as before.

**One thing was wrong on the way.** The first build freed only at the
`set!`. Ten of 28 attack shapes still leaked with nothing said: once the
local had moved (`(vec-push! v g)`, `(set! g g)`, an `if` one arm of
which is `g`), the pass's note "its scope frees nothing" stayed on the
local for the value assigned afterwards, and in a function emitted in
continuation style the scope-end free was not the one the pass's note
controls. Hence "every free is the pass's". Found by running the shapes
before the chain, not by the chain.

**Open.**

- **A `^mut` local lambda in a handler clause's body is not freed when
  it is assigned, and nothing says so** (probe `n617`; 48 B a turn, the
  same with no flag). The pass does not walk a clause's body as a scope.
- The 3 fixtures that leak with the flag only, unchanged and each with
  a warning. Read, not built: in
  `fn-param-boxed-into-local-holder-freed` only `(let [p (Hd 3 f)] ..)`
  leaks, 32 B a call: the pass has no free for a `defdata` of one
  constructor with unnamed fields (`osig_sclass` gives up on an owning
  field with no name; the struct free reads fields by name). In
  `fnfield-struct-captured-by-factory-result-freed` the lambda that
  leaves captured a struct parameter that holds a lambda; the ninth
  part's rule covers a bare function parameter only.
- What a counted lambda captured, the 31 wrong warnings, and the rest
  of the eighth part's list.

Also found, the base compiler's, no flag needed: a `^mut` local of
function type lent to a call inside a `while` that assigns it, and
called after the loop, is a segmentation fault (gcc 13; a build error
under clang 18; the interpreter prints the answer). No effect in the
program. It is the second shape of
[mut-fn-local-assigned-beside-perform-called-through-its-cell](../reported/mut-fn-local-assigned-beside-perform-called-through-its-cell.md),
added there.

| The leak gate's fixtures (547) | Clean | Leak | of which no warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 | | 0 | 0 |
| the flag, ninth part | 496 | 16 | 11 | 35 | 0 |
| the flag, now | 496 | 16 | 11 | 35 | 0 |

The leak gate does not move: none of its fixtures has the shape. Two
fixtures outside it, which leak with no flag, run clean with the flag
now and leaked with it before: `mut-closure-local-reassigned` (96 B) and
`fn-cell-capturing-closure` (48 B).

**Checks, all on the build this was committed from** (`ca828765`'s
compiler; the chain ran once). After the chain one paragraph was added
to the text `tur explain TUR-W0731` prints; the 13 probes of this part,
`owned-explain.sh` and the new fixture were run again on that build.

| Check | Result |
| --- | --- |
| attack shapes, ASan, flag on and off (52 programs: 28 around the `set!`, 8 the direct backend emits, 9 bound to a named function, 7 with effects, generics and lambdas) | no memory error with the flag; the same answers as with no flag wherever both build; 31 that leak with no flag are clean with it; 8 refused; 2 do not build either way (the base compiler's own errors); 1 is the base compiler's crash above |
| `IGNORE_TEMP_NUMBERS=1 owned-same.sh`, the ninth part's compiler (`build/tur-step8i`) against this one, 8,250 programs | 25 differ, 749 refused by the new build (746, and 3 of the new probes). The 25: 9 new probes, 14 matrix programs and 2 fixtures. The 16 that are not probes, built by both compilers under ASan: the same output; the 14 matrix programs clean on both; the 2 fixtures leak on the old and are clean on the new |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak (0 with no warning), 104 refused, 0 unsound: unchanged, program by program |
| `SCORE_SET=leak-check owned-score.sh`, 547 fixtures | the table above; fixture by fixture the same verdicts as the ninth part (the two that usually run out their 60 s finished, clean) |
| `owned-probes.sh`, 649 probes (`n606` to `n617` new; `n605` re-headed from an open silent leak to clean) | 649 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,961 fixtures: 4,851 pass, 93 refused (the same 93), 11 snapshot (the same 11), 6 wrong, all six among the ninth part's eight (`cps-tramp-resume-deep-1m` and `cps-tramp-resume-multicase-500k` finished in time on this run). 2 ASan reports, the usual two |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 60 as written |
| `tests/run.sh`, no flag | 5,294 passed, 0 failed (5,295 with this part's fixture, run by itself) |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 97` (a seed nothing had run) | 27 the base compiler rejects, 34 clean, 70 leak with a warning, 168 refused; 0 use of freed memory, 0 wrong answers. **1 leaks with the flag and nothing said** (program 25: 96 B, against 904 B with no flag); it is the same on the ninth part's compiler |

Fixture: `tests/fixtures/owned-sig-mut-lambda-local-reassigned` (20
functions from the clean probes; clean under ASan with the flag, 50,640
B leaked without it, the same output interpreted).

Not measured: `tests/run-leak-check.sh` as a whole; a program built from
more than one C file; what the new refusal costs outside this repo's
programs.

### Step 8, eleventh part (2026-12-25): a constructor with unnamed fields, and a struct of lambdas a factory's lambda captured

Two of the three fixtures that leaked with the flag only. Two rules,
each with a switch.

**Rule 1: a `defdata` of one constructor with unnamed fields is freed.**
`(defdata Hold (Hd int (fn [int] int)))`, `(let [p (Hd 3 f)] ..)`: the
pass had no free for the type (`osig_sclass` gave up on an owning field
with no name, because the struct free reads fields by name), so `p` was
"a value of a type with no free", and the box the function made of its
parameter to store it leaked 32 B a call
(`fn-param-boxed-into-local-holder-freed`, with the flag only). The free
is now a `match` on the constructor that binds each owning field and
frees it (`osig_sfree`). A struct with named fields is freed as before.
The rule goes by the type, so it holds for a constructor of containers
and no lambda too (`(defdata PV (Pv (Vec int) (Vec int)))`).

`TUR_OSIG_NO_POSITIONAL=1` turns it off.

**Rule 2: the lambda a function returns owns a struct parameter it
captured, when every owned part of the struct is a function field.**
`(defn wrap [o : Only] : (fn [int] int) (fn [x : int] : int ((. o g)
x)))`: `o` was given up ("captured by a lambda that leaves"), with
TUR-W0731, and where the struct was built from a lambda written in place
the base compiler's own free was off as well, so the flag added the leak
(`fnfield-struct-captured-by-factory-result-freed`). Now the lambda's
captured data takes the struct (`osig_env_take_fnstruct`, from
`env_takes`): freeing the lambda releases each function field, through
the emitter's existing release of a struct a lambda owns
(`emit_owned_capture_release`). Under the ninth part's limits: the
returned lambda is the one thing that still uses the parameter, it is
made once a call, and the function is not a lambda, a method or one that
performs. A path that makes no lambda frees the struct itself.

Not for a struct that holds a container or another struct beside the
lambda (the release frees function fields only), nor a generic one.
Those still leak, with TUR-W0731 (`n631`).

`TUR_OSIG_NO_TAKE_FNSTRUCT=1` turns it off. `TUR_OSIG_TRACE=1` prints
`osig: lambda-takes-fn-struct`.

**Open, found here, none of them new with this part.**

- **An `Option` of a struct that holds a lambda, in a program that has
  an effect handler, leaks the 16-byte box the `Option` keeps the struct
  in, and nothing says so** (probe `n634`; the same on the tenth part's
  compiler). A handler anywhere in the program has the function emitted
  in continuation style; the direct backend frees the box, that one does
  not, and the pass's free of the `Option` frees the lambda only. Found
  when the shapes were put in one file for the fixture: each was clean
  alone.
- **A `^mut` local of a one-constructor `defdata` with unnamed fields is
  not freed, and nothing says so** (`n623`; the same with no flag). With
  named fields the base compiler frees it.
- **Such a value inside another is not freed, and nothing says so**
  (`n624`; the same with no flag).
- **A warning that is wrong**: the factory's result live across a
  `perform` that a handler resumes twice gets TUR-W0727 ("never freed")
  and is freed, once (`n632`).
- The third fixture, `struct-field-closure-sum-freed`, still leaks with
  the flag only, with TUR-W0727.

| The leak gate's fixtures (547) | Clean | Leak | of which no warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 | | 0 | 0 |
| the flag, tenth part | 496 | 16 | 11 | 35 | 0 |
| the flag, now | 498 | 14 | 11 | 35 | 0 |

Two fixtures moved, from leak to clean:
`fn-param-boxed-into-local-holder-freed` (rule 1) and
`fnfield-struct-captured-by-factory-result-freed` (rule 2; it keeps two
TUR-W0727 warnings that are wrong now, so the clean fixtures warned that
they leak are 32, not 31). Every other verdict is the tenth part's. Of
the 526 the gate holds leak-free, 1 leaks with the flag
(`struct-field-closure-sum-freed`, 152 B, warned); the other 13 leak
with no flag too.

Outside the gate, two that leak with no flag and leaked with the flag
are clean with it: `fnfield-struct-captured-by-factory-result-kept` (48
B before, 96 B with no flag) and the matrix program `capture/Hs2l5d` (24
B).

**Checks, all on the build this was committed from** (`cd69d500`'s
compiler; the chain ran once).

| Check | Result |
| --- | --- |
| attack shapes, ASan, flag on and off (66 programs: 30 around the unnamed-field constructor, 36 around the factory) | no memory error with the flag; the same answers as with no flag wherever both build; 37 that leak with no flag are clean with it, and 4 that leaked with the flag only are clean; 14 leak both ways (8 with TUR-W0731, 6 with nothing said: the three open shapes above); 4 refused, 2 of them the same on the tenth part's compiler; 6 do not build either way (the base compiler's own errors) |
| `IGNORE_TEMP_NUMBERS=1 owned-same.sh`, the tenth part's compiler (`build/tur-step8j`) against this one, 8,269 programs | 15 differ, 751 refused by the new build (749, and 2 of the new probes). The 15: 8 new probes, 2 matrix programs and 5 fixtures. The 7 that are not probes, built by both compilers under ASan: the same output; 5 leak on the old and are clean on the new (the two above, the two the gate shows, this part's fixture); `capture/Hs2l4d` is clean on both and loses a wrong TUR-W0731; `fn-value-one-arm-match-keeps-box` is refused by both and loses a TUR-W0725 ("no free is built yet for a value of its type"), which rule 1 made untrue |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak (0 with no warning), 104 refused, 0 unsound: unchanged, program by program |
| `SCORE_SET=leak-check owned-score.sh`, 547 fixtures | the table above |
| `owned-probes.sh`, 666 probes (`n618` to `n634` new) | 666 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,963 fixtures: 4,853 pass, 93 refused (the same 93), 11 snapshot (the same 11), 6 wrong (the same 6). 2 ASan reports, the usual two |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 60 as written |
| `tests/run.sh`, no flag | 5,296 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 98` (a seed nothing had run) | 30 the base compiler rejects, 36 clean, 2 clean with a warning, 71 leak with a warning, 160 refused; 0 use of freed memory, 0 wrong answers. **1 leaks with the flag and nothing said** (program 33: 24 B, against 1,352 B with no flag); it is the same on the tenth part's compiler |

Fixture: `tests/fixtures/owned-sig-unnamed-field-holder-and-struct-factory`
(38 functions from the clean probes; clean under ASan with the flag,
46,504 B leaked without it, the same output interpreted).

Not measured: `tests/run-leak-check.sh` as a whole; a program built from
more than one C file.

### Step 8, twelfth part (2026-12-25): a struct's boxed sum of lambdas is left to the base compiler's free

The last fixture that leaked with the flag only,
`struct-field-closure-sum-freed`. **It was described wrongly until now,
and it was a silent leak.** The eleventh part and the report said "a
struct with a lambda field live across a `perform`, with TUR-W0727". Its
three functions that perform run clean on their own. The 152 B came from
three others, `a5` to `a7`, which have no effect in them and no warning:

```turmeric
(defdata Box (B (fn [int] int)) (E))
(defstruct M [f : (fn [int] int) b : Box n : int])

(defn a5 [k : int] : int
  (let [w (M (fn [x : int] : int (* x 2))
            (B (fn [x : int] : int (+ x k)))
            3)]
    (+ ((.f w) 1) (match (.b w) (B h) (h 1) (E) 0))))
```

The warning the score saw was for `c1`, another function of the same
file. **The score's "no warning" count is per file**: a leaking program
with any ownership warning in it counts as warned, whichever local the
warning is for. So "each with a warning" in the R1 row was not true of
this fixture, and was not checked for the fixtures fixed in the earlier
parts. Nothing in the tools checks a warning against the allocation that
leaks; splitting the fixture into one function a file is what showed it.

**Cause.** `M` keeps `b` behind a one-word box (a sum that has drop glue,
inside a struct that has it: the field's type is dropped, the sum's def
kept). The pass builds no free for that layout and counts the field as
owning nothing, so it freed `f` and nothing else. But it also marked the
local as one whose lambdas the pass frees (`osig_frees_fns`), and that
mark switches off the base compiler's own free of such a field
(`struct_scp_let_freeable`). With `V [b : Box n : int]`, no function
field, the pass tracks nothing, sets no mark, and the base compiler
frees `b`: that is why `a2` was clean and `a5` was not.

**Rule.** A struct with a field that holds a lambda where the pass
builds no free of it is not one "whose lambdas the pass frees"
(`fn_field_uncovered`, read by `local_fn_leaf`). The pass still frees
the function field, and a container beside it; the base compiler's free
of the boxed sum stands, on its own conditions, as with no flag. The two
frees are of different fields.

`TUR_OSIG_NO_UNCOVERED=1` turns it off.

**What it does not do.** The pass still has no free of the boxed sum, so
where the base compiler frees nothing of it, it leaks as with no flag,
and nothing says so (probe `n637`, open): the struct captured by a
lambda that stays, a `^mut` local, the box a parameter, the struct
inside another, built by an `if`, the field given a second name. Where
the struct leaves through a lambda, an `Option` or a vector, TUR-W0731
says so (`n638`); stored in a global that is assigned again, TUR-W0725
(`n639`). Three shapes are refused (`n640` to `n642`).

**A warning that is wrong, still**: `c1`'s struct, live across a
`perform` under a handler that resumes twice, gets TUR-W0727 and the
base compiler frees it. The fixture is one more of the clean programs
warned that they leak.

| The leak gate's fixtures (547) | Clean | Leak | of which no warning | Refused | Memory error |
| --- | --- | --- | --- | --- | --- |
| no flag | 526 | 21 | | 0 | 0 |
| the flag, eleventh part | 498 | 14 | 11 | 35 | 0 |
| the flag, now | 499 | 13 | 11 | 35 | 0 |

One fixture moved, `struct-field-closure-sum-freed`, from leak to clean.
**Of the 526 the gate holds leak-free, none leaks with the flag now**
(496 clean, 30 refused): the 13 that leak all leak with no flag. 33 run
leak-free and are warned that they leak (32, and this fixture).

Two fixtures ran out the score's 60 s in the chain
(`cps-capturing-letrec-loop-deep`, `cps-capturing-letrec-mutual-deep`).
Run again alone they take 62 s and 64 s, print the expected output and
leak nothing; the table counts them clean. They are that close to the
limit on every run.

**Checks, all on the build this was committed from** (`d435e60c`'s
compiler). The chain was stopped once by the tool's 30-minute limit,
during the comparison; what had finished was kept and the rest was run
from the comparison on.

| Check | Result |
| --- | --- |
| attack shapes, ASan, flag on and off (30 programs: the fixture's three functions with and without an effect declared, 24 around the struct) | no memory error with the flag; the same answers as with no flag wherever both build; 13 that leaked with the flag only, with nothing said, are clean; 2 that leak with no flag are clean with it (one of them leaked more with the flag before); 1 is clean both ways; 10 leak both ways, as much or more with no flag (6 with nothing said, 3 with TUR-W0731, 1 with TUR-W0725); 3 refused; 1 does not build either way (the base compiler's own error) |
| `IGNORE_TEMP_NUMBERS=1 owned-same.sh`, the eleventh part's compiler (`build/tur-step8k`) against this one, 8,278 programs | 4 differ, 754 refused by the new build (751, and 3 of the new probes). The 4: 2 new probes and 2 fixtures (`struct-field-closure-sum-freed` and this part's), both of which leak on the old compiler and are clean on the new, with the same output |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak (0 with no warning, by the per-file count above), 104 refused, 0 unsound: unchanged, program by program |
| `SCORE_SET=leak-check owned-score.sh`, 547 fixtures | the table above |
| `owned-probes.sh`, 674 probes (`n635` to `n642` new) | 674 as expected |
| `owned-suite.sh --enable=owned-sig --asan` | 4,964 fixtures: 4,854 pass, 93 refused (the same 93), 11 snapshot (the same 11), 6 wrong (the same 6). 2 ASan reports, the usual two |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 60 as written |
| `tests/run.sh`, no flag | 5,297 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 99` (a seed nothing had run) | 36 the base compiler rejects, 19 clean, 86 leak with a warning, 157 refused; 0 use of freed memory, 0 wrong answers. **2 leak with the flag and nothing said** (programs 106 and 135: 24 B each, against 872 B and 816 B with no flag); both are the same on the eleventh part's compiler |

Fixture: `tests/fixtures/owned-sig-fn-field-beside-boxed-closure-sum`
(12 functions from the clean probes; clean under ASan with the flag,
2,400 B leaked without it, the same output interpreted).

**The check that was missing, written the same day:
`tools/spike/owned-leak-sites.py`.** For each program the score calls
LEAK it ties every leaked allocation to the warnings by function: the
allocation's stack must go through a function the build warned in.
`SCORE_STACKS=1` makes the score build for whole stacks (no inlining, no
sibling calls, the slow unwinder); with the score's own build most
stacks are cut after two frames. It goes by function, not by value, and
a warning for a global ties its whole program unless `--strict` is
given, so what it prints is a list to read.

| Programs | Leaking | No warning at all | A warning, and a leak it is not for |
| --- | --- | --- | --- |
| the leak gate's 547, eleventh part's build (the score's own stacks: 26 allocations left out, cut short) | 14 | 11 | 1: `struct-field-closure-sum-freed`, the one this part fixed (104 B through `a5`, `a6`, `a7`; the warning is in `c1`) |
| the leak gate's 547, this build | 13 | 11 | 1: `async-captured-spawn-box-kept` (504 B through `mkbody`; the warnings are in `alias` and `esc`) |
| the 333 owned programs, this build | 17 | 0 | 3: `owned-global-closure-kept` (120 B of 184), `owned-hkt-generic-calls-generic` (800 B of 1,904), `owned-unwrap-or-callee-changes-value` (1,232 B of 10,584) |

All four leak as much or more with no flag (184 B, 1,904 B and 15,344 B
for the three owned programs; the gate's is one of the 13). So none is
a leak the flag adds. But **"0 of the 17 leaking owned programs has no
warning" is true by file only**: in 3 of them part of what leaks came
through functions with no warning. They are leaks the pass does not
know of, as much the base compiler's as with no flag. With `--strict`
the count is 8: the five others are globals, where the warning is at
the assignment and the value was made elsewhere, which this check
cannot tell apart from a miss.

Not measured: `tests/run-leak-check.sh` as a whole; a program built from
more than one C file. The new check is not in the chain yet, and it has
not been run on the probes or the generator's programs.

### Step 8, thirteenth part (2026-12-25): the box of an `Option` of a struct, in a function that performs

Two open probes, `n634` (eleventh part) and `n542` (run 62), pinned the
same thing: an `Option` of a struct that holds a lambda, in a program
with an effect handler; the pass frees the lambda, the 16-byte box the
`Option` keeps the struct in is the base compiler's to free, and it did
not. **It was not the flag's leak and not about lambdas.** A plain
struct leaks the same way with no flag:

```turmeric
(defn body [i : int] : int
  (let [o (Some (Pt 3 (idf i)))]
    (+ (work i)
       (match o
         (Some p) (+ (. p x) (. p y))
         (None)   0))))
```

480 B in 30 calls, where `work` performs. `(Some (Pt 3 i))`, with no
call in the argument, was clean.

**Cause.** A call inside a constructor's argument is hoisted, in a
program with an effect, into a `let` around the constructor: `(let
[__ctlhoist_N (idf i)] (Some (Pt 3 __ctlhoist_N)))`. The CPS backend
names the `let` that binds a local on the term that computes it, so
that the emitter can ask whether the local owns a box
(`emit_let_binding_vsp_box_reapable`); it looked for a call as the
init, found a `let`, and named nothing. The emitter was never asked.

**Fix** (`src/passes/cps_ir.c`, in the base compiler, no flag): the
call under those `let`s is the one that binds the local. The emitter's
own tests then decide as they do for a constructor written without a
call. `TUR_NO_HOISTED_SUM_LET=1` turns it off.

**What it does not do.** Five shapes of the same box still leak with
nothing said, the same with and without the flag (probe `n644`; base
report
[sum-payload-box-leaks-when-captured-nested-or-held](../reported/sum-payload-box-leaks-when-captured-nested-or-held.md)):
the `Option` captured by a lambda that stays, inside another `Some`,
held in a struct's field (these three on both backends), handed back by
a function that performs, handed back from one arm of an `if` (the CPS
backend only). Around a struct that owns a vector or a lambda, live
across a `perform` a handler resumes twice, the box is freed and what
the struct owns is kept, with TUR-W0727 (`n645`).

**Checks, all on the build this was committed from** (`ea0eac0a`'s
compiler, kept as `build/tur-step8m`). The chain's first run filled the
disk during the leak gate's score; everything from that step on was
thrown away and run again after space was freed. The explain run, the
probes and the owned score are from the first run.

| Check | Result |
| --- | --- |
| attack shapes, ASan, flag on and off (19 programs) | no memory error; the same answers both ways. With the fix against without it: 7 that leaked both ways are clean both ways (used after a `perform` under a handler that resumes twice, the argument itself performing, a `Result`, a `^mut` local stored again, the struct taken out and handed back, a second name, a loop); 2 leak less, under a handler that resumes twice (the struct owns a vector or a lambda: TUR-W0727); 1 whose struct owns a vector, under a handler that resumes once, is clean with the flag and leaks less with none; 5 leak as before, with nothing said (above); 2 stored in a global leak as before with TUR-W0725; 2 are unchanged (an `if` of two constructors, clean both ways; the `Option` pushed into a vector, clean with the flag only) |
| `IGNORE_TEMP_NUMBERS=1 owned-same.sh`, the twelfth part's compiler (`build/tur-step8l`) against this one, 8,283 programs | 66 differ, 754 refused by the new build (the same count). The 66: this part's fixture, 5 probes (`n542`, `n634`, `n643`, `n645`, `n646`) and 60 of the matrix's `capture` programs. All 60 were run on both compilers under ASan: the same output, and each leaks less on the new one (30 are clean now, 24 of them had leaked 16 B with nothing said; the other 30 leak 16 B or 24 B less, with the same TUR-W0731). No memory error |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak, 104 refused, 0 unsound: unchanged, program by program |
| `SCORE_SET=leak-check owned-score.sh`, 548 fixtures (this part's is new) | 500 clean (33 of them warned), 13 leak (11 with no warning), 35 refused, 0 timed out, 0 memory errors. No fixture changed verdict; the two that ran out the 60 s last time finished this time |
| `owned-leak-sites.py` on `SCORE_STACKS=1` runs of the leaking programs (in the chain now) | the gate: 1 of 13 named; the owned programs: 3 of 17 named, 2 once the tool knew TUR-W0721 is a warning for a global. Read below |
| `owned-probes.sh`, 678 probes (`n643` to `n646` new) | 677 as expected in the chain; the one that was not, `n542`, expected a leak and is clean, and its header was changed. 678 of 678 after that |
| `owned-suite.sh --enable=owned-sig --asan` | 4,965 fixtures: 4,855 pass, 93 refused (the same 93), 11 snapshot (the same 11), 6 wrong (the same 6). 2 ASan reports, the usual two |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 60 as written |
| `tests/run.sh`, no flag | 5,298 passed, 0 failed. No `expected.c` moved (162 regenerated and compared) |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 100` (a seed nothing had run) | 27 the base compiler rejects, 39 clean, 1 clean with a warning, 64 leak with a warning, 167 refused; 0 use of freed memory, 0 wrong answers. **2 leak with the flag and nothing said** (programs 17 and 207: 24 B each, against 384 B and 1,296 B with no flag); both are the same on the twelfth part's compiler |

Fixture, with no flag:
`tests/fixtures/cps-sum-box-under-hoisted-ctor-arg-freed` (8 functions;
clean under ASan, 18,240 B leaked with the fix turned off, the same
output interpreted).

**The four programs `owned-leak-sites.py` named, read.** Two are leaks
no warning is for, both the same with no flag; one is the check's
limit; one was the tool's mistake.

| Program | What it is |
| --- | --- |
| `async-captured-spawn-box-kept` (the gate) | A leak nothing warns of: `fac` binds a lambda a call returned, `(mkbody k)`, and a second local lambda captures it. 24 B a call. The warnings in the file are for `alias` and `esc`, where the captured lambda is written in place |
| `owned-hkt-generic-calls-generic` | A leak nothing warns of: in `add-two`, `(add-one (add-one m))`, the inner call's value is an unnamed temporary handed to a generic's copy the pass has not read. 24 B a call. The warnings are for named locals in `add-four` and `count-down` |
| `owned-unwrap-or-callee-changes-value` | Warned: the warning is for a parameter (`o` in `grow-match`), and the vector that leaks was allocated by the caller. A check by function cannot see that |
| `owned-global-closure-kept` | Warned: TUR-W0721 is a warning for a global, and the tool did not know it. Fixed in the tool |

So of the 17 leaking owned programs, 1 has a leak no warning is for, not
0 and not 3.

**From main the same day:**
[curried-call-chain-intermediate-closures-leak](../reported/curried-call-chain-intermediate-closures-leak.md),
left there for this work. Measured on this build before the merge:
`(((curried 0) acc) n)` and the same over a `let` leak 5,600 B in 100
turns with the flag and with no flag, **and the flag says nothing**. It
is on the list below.

Not measured: `tests/run-leak-check.sh` as a whole; a program built from
more than one C file; the new check on the probes and the generator's
programs.

### Step 8, fourteenth part (2026-12-26): the closures of a chained call on a curried function

Main filed
[curried-call-chain-intermediate-closures-leak](../reported/curried-call-chain-intermediate-closures-leak.md)
on 2026-12-25 and left it for this work: `(((curried 0) acc) n)` frees
neither of the two closures the chain makes, 56 B a chain. Measured
after the merge (`40e49f9e`), with the flag and with none: 5,600 B in
100 turns, **and the flag said nothing**.

**Cause, with the flag.** The pass was not the gap. It followed both
closures to the locals the elaborator binds them to (`__call_head_N`)
and marked each owned where its scope ends, with nothing having taken
it (`osig_fn_fate` 1, `osig_fn_vouched`; `TUR_OSIG_TRACE=1` prints
both). Only the direct emitter read those marks
(`let_binding_env_freeable`). A function that calls a function value is
lowered by the CPS backend, whatever else it does, and that backend
decides by its own rules, which ask for a callee stamped
`returns_fresh_closure`: a function whose lambda hands back a lambda is
not, and a call through a function value has no callee to carry a
stamp. So the marks were read by nothing in exactly the functions that
call closures.

**Fix** (`src/passes/cps_ir.c`, `src/compiler/emit_cps_ir.c`; under the
flag only). The CPS backend frees a local lambda the pass vouches for,
at the three places such a local is bound: a call evaluated in place
(the `letraw`'s `reap_env`), the landing pad of a local join (a callee
that prints, say), and a heap join's helper (a callee lowered by the CPS
backend; registered once, since a callee resumed twice delivers the
same lambda again). At a self tail call it is freed at the turn when
every use was a call, as the base rules do. `TUR_OSIG_NO_CPS_VOUCHED=1`
turns it off.

**The merge had made one probe leak.** `n628` (eleventh part, a
factory's lambda that captured a struct of function fields) was clean
before the merge and leaked 1,440 B in 60 after it, with the flag, on
the merged compiler before this change. Main's
`handle-yielding-curried-fn-value-called-as-code` change sends a
function that prints and hands back a lambda through the CPS backend;
its caller's local arrives at a heap join, where nothing read the
marks. The third place above is that one. `n628` is clean again.

**What it does not do.**

- **With no flag the leak is as it was**, so main's report stays open.
  The base compiler has no fact that says "the lambda this lambda hands
  back is fresh"; the pass has, and only the flag runs the pass.
- A lambda a call made, written as an argument and never a local, is
  freed by nobody and nothing says so: `(twice ((curried 0) i) 2)`
  (`n650`), and the report's own third shape, `(fold (curried 0) 100
  0)`, which leaks its one 24 B closure where it leaked 3,224 B. The
  same shape as the unnamed temporary `owned-leak-sites.py` found in
  `owned-hkt-generic-calls-generic`.
- A lambda handed back by a function that performs, under a handler
  that resumes twice, is not vouched for (`n651`): 1,440 B in 30 turns,
  nothing said, the same with no flag.
- What the outer lambda captured and the inner one shares is kept, with
  TUR-W0731 (`n649`): the two closures of the chain are freed, the
  captured lambda is not.
- Main's other open closure leak,
  [kept-partial-application-env-captured-by-lambda-leaks](../reported/kept-partial-application-env-captured-by-lambda-leaks.md):
  its fixture leaks 72 B in 3 allocations with the flag and with none,
  **and the flag says nothing**. Not touched.
- A chain on a partial application of a plain function, `(((add3 1) i)
  2)`, does not build, with or without the flag, before and after the
  merge (the C names a local that is not declared). Not this pass's;
  see
  [partial-application-of-chained-call-head-names-undeclared-local](../reported/partial-application-of-chained-call-head-names-undeclared-local.md).

**Three of main's new fixtures are refused with the flag**, each for a
rule the pass already had: `cps-performing-fn-returns-curried-fn` and
`cps-performing-fn-returns-fn-value` (a lambda made before a `perform`
and handed back after it: "a value a closure or an untyped call may
still hold is moved") and `float-generic-nested-closure` (a lambda's
parameter of a generic type captured by the lambda it hands back: "a
borrowed parameter is kept").

**Checks, all on the build this was committed from** (`dfdb34a2`'s
compiler, kept as `build/tur-step8n`), against the merged tree's
compiler before the change (`build/tur-merge1`), on which the same
chain was run first. "Unchanged" below means against that run, program
by program.

| Check | Result |
| --- | --- |
| attack shapes, ASan, flag on and off (52 programs) | no memory error; the same answers both ways. 40 are the chain in every position found (an argument, a vector, a global, a struct field, a `match`, two heads sharing one closure, a factory that prints or performs, handlers that resume once, twice or never); 12 are an inner closure that outlives the outer one and shares what it captured. With the change against `TUR_OSIG_NO_CPS_VOUCHED=1`: of the 40, 12 that leaked are clean, 3 leak less (what the two closures share is kept, TUR-W0731), 5 leak as before (a lambda written as an argument; a performing callee under a handler that resumes twice), 14 are clean both ways, 3 are refused both ways ("a lambda's value must be owned"), and 3 do not build with or without the flag (two handler shapes the effect backend does not lower, and the partial-application chain above). In the 12, 6 keep the shared capture with TUR-W0731, 2 are refused, 4 are clean; none frees it early |
| `IGNORE_TEMP_NUMBERS=1 owned-same.sh`, `build/tur-merge1` against this one, 8,328 programs | 8 differ, 757 refused by the new build. All 8 were run on both compilers under ASan: the same output, no memory error. 4 are clean now (`n628`, `n647`, `n648`, and the fixture `owned-sig-unnamed-field-holder-and-struct-factory`, 1,440 B on the merged compiler: see below); 4 leak less with the same warnings (`curried-fn-value-without-its-producer` 4,000 B to 400 B, `n598` 6,480 to 4,080, `n629` 2,160 to 1,440, `n649` 2,400 to 720) |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak, 104 refused, 0 unsound: unchanged |
| `SCORE_SET=leak-check owned-score.sh`, 552 fixtures (4 from main are new, all clean) | 504 clean (33 of them warned), 13 leak (11 with no warning), 35 refused, 0 timed out, 0 memory errors: unchanged |
| `owned-leak-sites.py` on `SCORE_STACKS=1` runs of the leaking programs | the gate: 13 leaking, 11 with no warning at all, 1 named; the owned programs: 17 leaking, 2 named. Unchanged; the same programs as the thirteenth part read |
| `owned-sig-gate.sh` (new, below), the 18 `owned-sig-*` fixtures | 18 passed. On `build/tur-merge1`: 16, the two that fail being this part's fixture and `owned-sig-unnamed-field-holder-and-struct-factory` |
| `owned-probes.sh`, 683 probes (`n647` to `n651` new) | 683 as expected; on the merged compiler before the change, 677 of 678 (`n628`). `n652` was added after the chain and run alone |
| `owned-suite.sh --enable=owned-sig --asan` | 4,996 fixtures: 4,883 pass, 96 refused (the thirteenth part's 93 and the three above), 11 snapshot, 6 wrong, of which 2 ASan reports and 2 timed out. Every list unchanged |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 60 as written |
| `tests/run.sh`, no flag | 5,329 passed, 0 failed (this part's fixture was added after and passes alone). No `expected.c` can move: the change reads nothing with the flag off |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 101` (a seed nothing had run) | 24 the base compiler rejects, 27 clean, 1 clean with a warning, 81 leak with a warning, 165 refused; 0 use of freed memory, 0 wrong answers. **2 leak with the flag and nothing said** (programs 177 and 282: 72 B and 48 B, against 208 B and 352 B with no flag); both are the same on `build/tur-merge1`, and both were read: below |

Fixture: `tests/fixtures/owned-sig-curried-call-chain` (six loops: one
level, two, two over a `let`, three, two chains in one expression with a
head chosen by an `if`, a factory that prints; clean under ASan with
the flag, 23,208 B in 786 allocations with none and on the merged
compiler with the flag; the same output interpreted).

**The `owned-sig-*` fixtures were in none of the chain's checks.**
`owned-score.sh` leaves out a fixture whose own flags name an ownership
experiment, and `tests/run-leak-check.sh`, which holds them, is the one
check the chain never ran whole. So when the merge made
`owned-sig-unnamed-field-holder-and-struct-factory` leak (the eleventh
part's fixture, the same cause as `n628`), nothing but the comparison of
emitted C showed it. `tools/spike/owned-sig-gate.sh` runs the leak
gate's recipe on those fixtures alone, four at a time, in under a
minute; it belongs in every chain from here.

**The generator's two silent leaks, read.** Both are one shape: a
`^mut` local that holds a sum of two lambdas, `(let [^mut t : Two (T2
(adder i) (adder 4))] ...)`, never assigned. Nothing frees the two
closures and nothing says so, the same with no flag; without `^mut`
the flag frees them. Pinned as `n652` (1,440 B in 30 turns). The tenth
part made a `^mut` local own a lambda; a sum that holds one was not in
it.

Not measured: `tests/run-leak-check.sh` as a whole; a program built from
more than one C file; `owned-leak-sites.py` on the probes and the
generator's programs.

### Step 8, fifteenth and sixteenth parts (2026-12-26): a lambda a call made, written as an argument -- and three holes its chain found

The fourteenth part left `(twice ((curried 0) i) 2)` open (`n650`): a
lambda a call made, handed to a callee and never given a name. 928 B
in 29 turns with the flag, nothing said; the third shape of main's
report, `(fold (curried 0) 100 0)`, is the same lambda once.

**Cause.** The base compiler binds a fresh-closure argument to a local
of its own (`hoist_fresh_closure`, `__borrowc_N`) when the callee that
made it is stamped `returns_fresh_closure` and the parameter it goes to
is marked as not kept. A call through a function value has no callee to
carry the stamp, so `((curried 0) i)` stayed where it stood and nothing
freed it. The pass knew both facts: the argument's value is owned, and
the callee's summary says the parameter is only read. It binds a fresh
container in that position to a hidden owner; for a function value it
did not (`temp_binds`: "the base compiler frees a lambda it can see
never leaves its expression", which is true of a lambda written in
place and not of one a call made).

**Fifteenth part** (commit `1a31c4e8`, under the flag only).

- `src/compiler/elab_ownsig.c`: where the callee is known, the
  parameter is only read, and the argument is a call whose value is
  owned (or an `if` whose arms are each one), the pass binds the lambda
  to a hidden local ahead of the call, in order, and the local's scope
  frees it as it does one the program named (`fn_local_settle`, the
  rule `scope_end` had, now shared). `TUR_OSIG_NO_FN_ARG_TEMP=1` turns
  it off.
- `src/passes/cps_ir.c`: a local the pass vouches for that an `if` or
  `match` join binds is registered at the join's landing pad. The
  fourteenth part did this for a call; a join was read by the direct
  emitter only, so `(let [g (if c (adder i) (adder 1))] (twice g 2))`
  leaked in every function the CPS backend lowers. This is what makes
  `n417` clean (a call head that is an `if` of a parameter and a call:
  the box the parameter's arm is packed into was the leak).

**That commit was unsound, and the sixteenth part is what its chain
found.** The 61 shapes written against it, the 687 probes and the
generator (seed 102, 300 programs) all passed. The forced-on suite did
not: five ordinary fixtures read freed memory with the flag that had
not the day before (`arrow-instance-vs-bare`,
`fn-value-through-if-or-match`, `generator-thunk-call-site-carrier`,
`self-recursive-goal-into-fat-sink`, `sx2-dfs-driver`). Four causes,
two of them older than the fifteenth part, which only made them
reachable from an argument with no name:

1. **A second name for a `^fat` parameter typed as nothing but a
   pointer** (older). `(defn b-comp [^fat f ^fat g] (let [fv f gv g]
   (fn [x] (gv (fv x)))))` keeps both parameters. `fv` is typed
   `ptr<void>` like `f`, and only the parameter itself was read as a
   function value (hole 29), so the capture of `fv` was a capture of
   nothing and the summary said the callee keeps neither. `(let [a
   (adder n)] (b-comp a add1))` then freed `a` under the lambda that
   was returned: a use after free on the fourteenth part's compiler
   too. Fix: such a local is a view of the parameter.
2. **A lambda that captures a `^fat` parameter its function only
   borrows** (older). The base emitter has a lambda free every `^fat`
   handle it captured, as if the capture moved it in. Hole 33 marked a
   lambda as borrowing a handle it does not own, and left parameters
   out. So `(defn use [^fat f ..] (run (fn [] (f a))))` freed the
   caller's lambda while its summary said the caller still owned it:
   freed twice from `(let [g (adder 3)] (use g 4))` on the fourteenth
   part's compiler. Fix: a borrowed parameter is borrowed by the
   lambda too (`TUR_OSIG_NO_BORROWED_FAT_PARAM=1` turns it off). The
   mark is also written inside a form the pass reads without rewriting
   (`gen_apply`): the library's `dfs-solve` writes that lambda as the
   argument of a generic function, which is such a form.
3. **A callee whose value may be the argument, where the summary
   cannot say so** (new). `(gen-unwrap (gen-next (gen [] (yield ((fn
   [] x))))))` hands `x` back through a generator; the summary says
   the value is a view of nothing it can name. `((gbody (mk false)))`
   bound and freed the lambda before the outer call called it. Fix:
   the argument is not bound where the call's value is such a view and
   its type can hold a function value.
4. **A join the base rule already frees arm by arm** (new).
   `((if c f (panic "..")) 10)` is lowered one arm at a time and each
   re-packed box is registered where it is made
   (`fn_join_mark_box_reaps`); the fifteenth part's join rule
   registered the joined value as well. Fix: not where that rule
   applies.

With no flag the two shapes under cause 2 still read freed memory
(`fat-handle-captured-through-alias-freed-under-other-readers`, open);
with the flag they are clean. `n656` holds all four.

**What the sixteenth part costs.** A lambda that borrows a parameter
no longer frees it, so an argument only that lambda's free was
reaching now leaks: a lambda written in place and packed into a box
for a `^fat` parameter, 24 B a call (`n657`, with nothing said).

**Where the fifteenth part does not bind, and the argument stays as it
was** (each leaks as before with nothing said; `n655` pins five):

- in a function that performs: the free of a scope is vouched for only
  where no continuation can run the scope's end twice;
- the argument of a self tail call (the loop's parameter holds it);
- a callee that is a function value, or generic;
- a callee that hands the lambda back, `((idf (adder i)) 2)`;
- where binding it would need a refusal the program does not get
  today: an operand before it that cannot be bound in order (a function
  value that is computed), or a later operand the call's value may
  view. So the change adds no refusal.

**What the miss says about the checks.** Neither the generator nor the
probes write a `^fat` parameter that a callee's lambda captures, a
generic callee that hands its argument back, or a join with a
diverging arm; the forced-on suite is the only step that had them. The
suite stays in every chain, and a commit that changes what is freed is
not called measured before it has run.

**Checks, all on the sixteenth part's compiler** (commit `0ccaf22e`,
kept as `build/tur-step8p`), against the fourteenth part's
(`build/tur-step8n`) and its chain. The fifteenth part's compiler
(`build/tur-step8o`) is kept too, for the five fixtures.

| Check | Result |
| --- | --- |
| `owned-suite.sh --enable=owned-sig --asan` | 4,997 fixtures (one more than the fourteenth part: its own): 4,884 pass, 96 refused, 11 snapshot, 6 wrong, of which 2 ASan reports and 2 timed out. `wrong.txt`, `asan.txt`, `refused.txt`, `snapshot.txt` and `timedout.txt` are the fourteenth part's, name for name. On the fifteenth part's compiler: 4,879 pass, 11 wrong, 7 ASan reports |
| the five fixtures, ASan, flag on | no memory error, the expected output |
| attack shapes, ASan, flag on and off (71 programs: 28 argument positions, 10 joins, 24 against the fifteenth part's order and aliasing rules, 9 mixed) | no memory error; the same answers both ways; none that was clean leaks |
| `owned-probes.sh`, 689 probes (`n653` to `n657` new; `n650` and `n417` now expect clean) | 689 as expected |
| `owned-sig-gate.sh` | 18 passed; 21 with this part's three fixtures, added after the chain |
| `IGNORE_TEMP_NUMBERS=1 owned-same.sh`, `build/tur-step8n` against this one, 8,335 programs | 32 differ, 757 refused by the new build. All 32 were run on both compilers and with no flag, under ASan: the same output in every one that ran clean of memory errors before. 14 leak less (10 of them nothing now: `n417`, `n650`, `n653`, `n654`, `typeclass-method-fn-result` and four of the matrix's alias programs; `curried-fn-value-without-its-producer` 400 B to 160 B, `generic-fn-result-is-a-handle` 144 to 24, `float-generic-fn-value-as-argument` 152 to 80, `generic-closure-at-cstr-through-generic-consumer` 96 to 72, `let-alias-of-fat-fn-param` 48 to 24); 14 leak the same; `n656` read freed memory and is clean; `n657` read freed memory and leaks; **2 leak more: `self-recursive-goal-into-fat-sink` 888 B to 984 B and `sx2-dfs-driver` 664 B to 792 B** (below) |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak, 104 refused, 0 unsound: unchanged |
| `SCORE_SET=leak-check owned-score.sh`, 552 fixtures | 504 clean (33 of them warned), 13 leak (11 with no warning), 35 refused: unchanged |
| `owned-leak-sites.py` | the gate: 13 leaking, 11 with no warning at all, 1 named; the owned programs: 17 leaking, 2 named: unchanged |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 60 as written |
| `tests/run.sh`, no flag | 5,330 passed, 0 failed (this part's three fixtures were added after and pass alone, compiled and interpreted) |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 102` (on the fifteenth part's compiler) | 34 the base compiler rejects, 32 clean, 4 clean with a warning, 60 leak with a warning, 166 refused; 0 use of freed memory; 4 leak with nothing said (programs 28, 92, 169, 229, not read) |
| `owned-fuzz.py --n 300 --seed 103` | 35 the base compiler rejects, 28 clean, 2 clean with a warning, 72 leak with a warning, 163 refused; 0 use of freed memory, 0 wrong answers, 0 leak with nothing said |

Fixtures: `tests/fixtures/owned-sig-fn-arg-made-by-call` (`n653`: 21,608 B
with no flag, 11,408 B on the fourteenth part's compiler, clean now),
`owned-sig-fn-join-of-calls` (`n654`: 4,752 B, 3,712 B, clean) and
`owned-sig-fat-param-kept-or-lent` (`n656`: reads freed memory with no
flag and on the fourteenth part's compiler, clean now).

**Two ordinary fixtures leak more with the flag than with none, and did
before this part.** `self-recursive-goal-into-fat-sink` leaks 480 B
with no flag, 888 B on the fourteenth part's compiler and 984 B now;
`sx2-dfs-driver` 352 B, 664 B and 792 B. Neither carries
`requires.leak-check`, so the leak gate never held them, and the
forced-on suite compares output and memory errors, not leaks. So the
sentence this plan has carried, that every leak left with the flag
leaks as much or more with none, was measured on the gate's 552
fixtures and the 333 owned programs and nowhere else, and is false on
these two. What the sixteenth part added to them is `n657`'s 24 B a
call; what the earlier parts added has not been read. **No check
compares leaked bytes, flag on against flag off, over the whole suite;
that is the next measurement**, ahead of the next fix.

Not measured: that comparison; `tests/run-leak-check.sh` as a whole; a
program built from more than one C file; `owned-leak-sites.py` on the
probes and the generator's programs; the fifteenth part's 61 shapes
were re-run as part of the 71 above, not separately.


### Step 8, seventeenth and eighteenth parts (2026-12-26): leaked bytes compared over the whole suite -- three leaks taken back, and a hole the sixteenth part still had

The sixteenth part ended on a measurement nobody had made: leaked
bytes, flag on against flag off, over every ordinary fixture and not
only the 552 the leak gate holds.

**The comparison** (`tools/spike/owned-leak-compare.sh`, commit
`d8371d6e`). It builds each fixture with the flag under
AddressSanitizer, runs it with LeakSanitizer, and builds and runs each
that leaks again with no flag. About 40 minutes. On the sixteenth
part's compiler, 3,659 fixtures:

| Class | Fixtures |
| --- | --- |
| nothing leaked with the flag | 2,559 |
| the same bytes both ways | 912 |
| fewer with the flag | 79 |
| **more with the flag** | **4**: `self-recursive-goal-into-fat-sink` (984 B against 480 B), `sx2-dfs-driver` (792 against 352), `httpd-mw-recover` (24 against 0), `mut-container-sum-captured-by-lambda` (1,600 against 1,472) |
| did not build with the flag (refusals, mostly) | 98 |
| another memory error with the flag | 3, each a stack overflow that is the same with no flag |
| timed out | 4 |

**Seventeenth part** (commit `56b1f13d`, under the flag only): three
causes of the first three.

- **A.** A function, or a lambda that captures nothing, packed into a
  box for a `^fat` parameter the callee only reads: the box is a
  constant, or lives in the call's frame, where the base compiler
  allocates one a call and frees none. `TUR_OSIG_NO_FAT_ARG_STACK=1`
  turns it off.
- **B.** A lambda that leaves owning a `^fat` handle which a lambda
  made inside it also captures: the inner one borrows, the outer one
  frees. Not where a lambda that captured something of the outer one's
  leaves it. `TUR_OSIG_NO_INNER_FAT_READER=1`.
- **C.** A capturing lambda written in place for a `^fat` parameter the
  callee only reads is bound to a hidden local and freed, as the
  fifteenth part does for one a call made.
  `TUR_OSIG_NO_FAT_LAMBDA_ARG=1`.

**That commit was unsound, and so was the sixteenth part.** Its chain's
forced-on suite went from 6 wrong to 13 and from 2 AddressSanitizer
reports to 3; the leak comparison showed the same new report. The
probes (689 of 689), the score, the gate, `tests/run.sh` and the
generator (seed 104) showed nothing. Two causes:

1. **A typeclass method that hands its argument back** (older than the
   seventeenth part). `(arr [f] f)` of `Arrow [(->)]` returns the
   function it is given, and its own result type is an erased carrier
   the pass does not follow, so its summary noted nothing about the
   result. The join over a method's instances read "nothing noted" as
   "the method makes a new value". The caller then freed the lambda it
   handed over while the call's value still was that lambda. `(arr
   (mk-add 7))` reads freed memory on the fifteenth and sixteenth
   parts' compilers too, and the sixteenth was pushed as sound: no
   fixture, probe or generated program had the shape with a lambda a
   call made, and fix C made the fixture `arrow-instance-closure-capture`
   reach it with one written in place. The same reading was wrong for a
   direct callee: `(defn idp [^fat f] : ptr<void> f)`.
2. **Fix C bound every capturing lambda written as an argument** (new),
   one handed to a parameter that is itself a parameter included (a
   lens). The hidden local was typed as a bare pointer and the
   by-value path that specialises such a call printed heap addresses:
   six `van-laarhoven-lens-wide-*` fixtures.

**Eighteenth part** (commits `5ebda72a`, `89ea6647`, under the flag
only).

- A call whose summary noted nothing about its result, and whose value
  is more than a number or a string, may be holding a function it was
  handed: the function argument is neither bound to a hidden local nor
  given a borrowed box. For a method call the same holds when any
  instance's summary is such a one. `TUR_OSIG_NO_BLIND_RESULT=1` turns
  it off.
- Fix C applies only where the parameter is a `^fat` parameter of a
  callee that is named and has a body.

The first form of the first rule (`5ebda72a`) made such a method's
result a view of every argument. The forced-on suite put wrong answers
and memory errors back at the sixteenth part's lists and **refused 13
fixtures that were accepted before** (96 to 109: `arrow-instance-basic`,
three `hkt-cata-*`, `numvec-class` and eight more). The second form
(`89ea6647`) asks at the call site and refuses none of them.

**What the three fixes took back, and what the eighteenth part gave
up.** Against the sixteenth part's comparison, 21 fixtures changed
class and none for the worse:

| Change | Fixtures |
| --- | --- |
| more with the flag, now clean | `httpd-mw-recover` |
| more with the flag, now the same as with none | `self-recursive-goal-into-fat-sink` (984 B to 480 B), `sx2-dfs-driver` (792 to 352) |
| leaked, now clean | `currying-point-free`, `data-literal-typed-empty`, `map-of-tvec-eq`, `result-of-typed-eq`, `sf-let-bind-with-inner-call` |
| the same as with none, now fewer | 13: `dict-classvar-float-param-value-converted` (288 B to 144 B), `option-niche-vec-closure-cmp` (387 to 339), and eleven `van-laarhoven-lens-*` (72 B less each, 24 B and 96 B for two) |

Still more with the flag: `mut-container-sum-captured-by-lambda`,
1,600 B against 1,472 B, with a warning. Read after the chain: a
captured `^mut` local of a `defdata` that holds a container (`(defdata
Bx (B (Vec int)) (E))`). With the flag such a value is a heap box,
with none it is a struct by value; the rule that lets a captured cell
own its value takes a bare container only (`cell-declines o: its
elements own`), so nothing frees the boxes: 16 B a value, 9 of them
here. The container inside leaks both ways. The fix is that rule for a
sum or struct that holds a container; not built. The seventeenth
part's compiler had 8 more fixtures leaking less than with no flag
(`hkt-closures`, `hkt-closure-capture`, `hkt-multi-capture-hkt`,
`hkt-single-capture-hkt-regression`, `stdlib-arrow`,
`closure-slot-ptr-void-fn-word` and two lens fixtures: 8 B to 152 B
each); with the eighteenth they leak what they do with no flag. The two
lens fixtures printed wrong answers on that compiler. Whether the
frees in the other six were sound has not been read, so that is not
counted as a loss. `n657`'s `dfs-solve` half leaks what it does with
no flag (3,600 B, 4,320 B before); `n106` (the comparator box
`eq-synth-comparator-box-never-freed` reports) is clean with the flag.

**Checks, all on the eighteenth part's compiler** (commit `89ea6647`,
kept as `build/tur-step8r`), against the sixteenth part's
(`build/tur-step8p`) and its chain. The seventeenth part's compiler is
kept as `build/tur-step8q`.

| Check | Result |
| --- | --- |
| `owned-suite.sh --enable=owned-sig --asan` | 5,000 fixtures: 4,881 pass, 96 refused, 17 snapshot, 6 wrong, of which 2 ASan reports and 2 timed out. `wrong.txt`, `asan.txt`, `refused.txt`, `timedout.txt` and `build.txt` are the sixteenth part's, name for name. The 6 more in `snapshot.txt` are five `van-laarhoven-lens-show*` fixtures and `van-laarhoven-lens-wide-functor-show`: fix A's constant box where the base compiler allocates one; right output, 72 B to 96 B less leaked each. On the seventeenth part's compiler: 4,873 pass, 13 wrong, 3 ASan reports |
| `owned-leak-compare.sh` | 3,659 fixtures: 2,565 clean, 900 the same, 88 fewer, **1 more** (`mut-container-sum-captured-by-lambda`), 98 not built, 3 stack overflows (the same with no flag), 4 timed out |
| attack shapes, ASan, this compiler against the seventeenth part's (72 programs: that part's 57 and 15 written against the two causes) | 66 the same, of which 9 build on neither (5 refused, 4 that are not valid programs); 4 read freed memory and are clean; 1 read freed memory and leaks what it does with no flag (48 B); 1 printed a wrong number and is right. None with a memory error |
| `owned-probes.sh`, 692 probes (`n658` to `n660` new; `n106` now expects clean) | 692 as expected. `n661` was added after the chain and does what its header says |
| `owned-sig-gate.sh` | 21 passed; 22 with this part's fixture, added after the chain |
| `IGNORE_TEMP_NUMBERS=1 owned-same.sh`, `build/tur-step8p` against this one, 8,341 programs | 78 differ, 757 refused by the new build: 73 fixtures and 5 probes (`n106`, `n657` to `n660`). All 73 are in the forced-on suite, with the verdict they had. In the leak comparison 50 of them are clean, 17 leak less than with no flag and 3 the same; 3 are not in it (`httpd-mw-compress`, `httpd-mw-log`, `van-laarhoven-lens-wide-mono-resolve`: they need a sibling checkout, a hook or flags of their own, which the comparison does not run; all three pass in the forced-on suite) |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak, 104 refused, 0 unsound: unchanged |
| `SCORE_SET=leak-check owned-score.sh`, 552 fixtures | 504 clean (33 of them warned), 13 leak (11 with no warning), 35 refused: unchanged |
| `owned-leak-sites.py` | the gate: 13 leaking, 11 with no warning at all, 1 named; the owned programs: 17 leaking, 2 named: unchanged |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 60 as written |
| `tests/run.sh`, no flag | 5,333 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed |
| `owned-fuzz.py --n 300 --seed 104` (on the seventeenth part's compiler) | 34 the base compiler rejects, 30 clean, 5 clean with a warning, 80 leak with a warning, 147 refused; 0 use of freed memory; 2 wrong answers, both the base compiler's (below); 2 leak with nothing said (programs 228 and 260, less than with no flag, not read) |
| `owned-fuzz.py --n 300 --seed 105` | 34 the base compiler rejects, 29 clean, 4 clean with a warning, 57 leak with a warning, 174 refused; 1 crash, the base compiler's (below); 1 leaks with nothing said (program 126: 24 B, 464 B with no flag, not read) |

**Two bugs of the base compiler the generator found on the way**, each
the same with no flag:

- Seed 104, programs 47 and 142: a wrong answer, the mirror shape of
  [if-arm-generic-call-at-option-of-vec-unwraps-the-other-arm](../reported/if-arm-generic-call-at-option-of-vec-unwraps-the-other-arm.md),
  added to that report.
- Seed 105, program 14: a segmentation fault. `((match o (Some m) m
  (None) f6) 4)`, where `f6` is a local holding a plain function, calls
  the box `m` is as code.
  [fn-join-of-thin-fn-local-and-fat-arm-jumps-into-the-box](../reported/fn-join-of-thin-fn-local-and-fat-arm-jumps-into-the-box.md):
  fixed where `f6` is bound to a lambda that captures nothing
  (`src/compiler/elab_call.c`, no flag needed, fixture
  `fn-join-thin-lambda-local-beside-fat-arm`), open where it is bound
  to an `if` or `match` of such lambdas, which is the generator's own
  program. With that fix `tests/run.sh` is
  5,334 passed, 0 failed, and `owned-same.sh` against
  `build/tur-step8r` finds the new fixture and nothing else different
  in 8,342 programs, so the checks above stand for the compiler with
  it; the probes (692), the gate (21) and `tests/run-flags.sh` (232)
  were run again on it all the same.

**What the miss says about the checks, a second time.** The `arr` hole
was in two pushed compilers. Nothing but the forced-on suite and the
leak comparison has a typeclass method that returns its argument, or a
lambda written in place for a parameter that is a parameter; the
generator has no typeclass method and no `^fat` parameter at all. Both
whole-suite runs stay in every chain. The generator needs those two
shapes before its "0 use of freed memory" says anything about them.

Fixture: `tests/fixtures/owned-sig-fat-arg-borrowed` (fixes A, B and C
and the `arr` shape; clean with the flag; it reads freed memory on the
sixteenth and seventeenth parts' compilers, and with no flag, where
the base compiler's open report
`fat-handle-captured-through-alias-freed-under-other-readers` is the
cause).

**Open after these parts.** With nothing said: `n661`, which is the
one known shape that leaks more with the flag than with none and says
nothing (a function that gives its `^fat` parameter a second name and
hands back, typed as a bare pointer, a lambda whose inner lambda
captured the name: 2,880 B against 1,440 B. The caller casts the
pointer back to a function type, which the pass does not read, so
caller and callee are left to the base compiler; the inner lambda
borrows the handle with the flag, where with none it frees it, and the
outer lambda that should free it is one the base compiler never
frees); `n659` (a
`^fat` parameter handed back as a bare pointer: 48 B, the same with no
flag); the `gbody` half of `n657`. With a warning:
`mut-container-sum-captured-by-lambda`; a lambda made inside another
that leaves with the outer one's `^fat` parameter (four attack shapes:
720 B each, 2,400 B or more with no flag). Not tested: a method whose
summary noted nothing, handed a container and not a function.

Not measured: `tests/run-leak-check.sh` as a whole; a program built
from more than one C file; `owned-leak-sites.py` on the probes and the
generator's programs; the leak comparison on the probes.


### Step 8, nineteenth and twentieth parts (2026-12-26): a function handed back through a typeclass method or as a bare pointer -- two more holes, found by writing the generator's new shapes

The eighteenth part ended on "the generator needs a typeclass method
and a `^fat` parameter before its 0 says anything about them". Writing
those two shapes into the generator's prelude, and trying each term by
hand before a seed ran, found a hole the eighteenth part had left. A
second set of hand-written shapes, against the fix, found another that
is older than this week's work.

**The nineteenth part's hole.** A typeclass instance that hands its
function argument back:

```turmeric
(defclass Tag [t]
  (tagf [w : t f : (fn [int] int)] : (fn [int] int)))
(definstance Tag [TA]
  (tagf [w f] f))
(defn esc [i : int] : (fn [int] int)
  (let [g (adder i)]
    (tagf (TA 0) g)))
```

An unannotated instance method is emitted with a result type the pass
does not follow, so its summary notes nothing about the value. The
eighteenth part kept an unnamed argument of such a call from being
bound and freed. A named local was still freed where its scope ended,
and so was the argument of a function around the method (`(defn via
[T] [(Tag T)] [w : T f : (fn [int] int)] : (fn [int] int) (tagf w
f))`). With the flag, `((esc i) 2)`, `((via (TA 1) (adder i)) 2)` and
a global assigned the method's value each called a freed lambda; with
no flag each ran right.

**The fix** (commits `ae48af89` and `24d84151`, under the flag only),
three rules:

- a call resolved by name to one instance method whose result the
  pass does not follow is "blind", as a call through a dictionary
  already was;
- a function whose body makes a blind call, and whose own value can
  hold a function, is blind too (`OsFn.blind`; off with
  `TUR_OSIG_NO_BLIND_WRAPPER=1`);
- a function argument of a blind call whose value can hold a function
  is given up: never freed by the caller (off with
  `TUR_OSIG_NO_BLIND_GIVE=1`).

**The first form was too broad, and the chain said so.** As first
pushed (`ae48af89`) every callee with an unfollowed result was blind,
not only an instance method: a function returning a `(Future int)` or
a file handle too. It was sound, and the whole chain on it cost:
probe `n190` (expected clean) leaked; two fixtures were newly refused
(`fs-stream-walk`, `fs-symlink-perms`: 98 refusals in the forced-on
suite, from 96); two more fixtures leaked more with the flag than
with none (`cps-multishot-cell-per-run-with-lambda`, 696 B against
576 B, and `list-byvalue-adt-elements`, 580 B against 556 B); 19 of
8,348 programs emitted different C. The second commit keeps the rule
to instance methods and the functions that call one. The 13 fixtures
among the 19 emit the eighteenth part's C again.

**The twentieth part's hole.** A function that returns its parameter
typed as a bare pointer:

```turmeric
(defn idp [^fat f : (fn [int] int)] : ptr<void> f)
(defn escp [i : int] : ptr<void>
  (let [g (adder i)]
    (idp g)))
```

The callee's summary says its value views the parameter (the body's
type is the function's). The call's type is `ptr<void>`, which the
pass does not follow, so nothing in the caller saw the view leave: `g`
was freed where its scope ended, under the pointer `escp` returned.
The same with an unnamed lambda whose pointer a global is assigned,
and with a container (`(defn idv [v : (Vec int)] : ptr<void> v)`).
Three of eight hand-written function shapes, the container shape and
the library's `map-hamt` used the same way read freed memory with the
flag and ran right with none; `escp` did on `build/tur-step8n` too, so
the hole is older than the fifteenth part.

**The fix** (commit `7670757f`, under the flag only; off with
`TUR_OSIG_NO_ERASED_VIEW=1`): an argument the callee's value views, of
a call whose own type the pass does not follow, is

- given up, when it is a function and the call's value is not a number
  or a string;
- read as handed to code nobody read, when it is a container and the
  call's value is a bare pointer. That one is warned of (TUR-W0731).

**Two wider forms were measured and taken back.** With no limit on the
call's type, fixture `fn-param-passed-through-fn-value` went from
refused to leaking: a summary that says "may view" of an `int` result
is only being careful. With every unfollowed type for a container
argument, and not only a bare pointer, 94 programs emitted different C
and 24 more were refused: a getter whose value is an element of a
plain struct type views its argument too, and that view is a copy.

**What the two fixes cost.** Every shape they reach was a use of freed
memory and is a leak now, the same bytes as with no flag or fewer:
probes `n662` to `n665` (nineteenth) and `n666` to `n671`
(twentieth). The two container probes are warned of; the eight
function probes leaked with nothing said as first pushed, and the four
bare-pointer ones are warned of since ("said", below). Beyond the
holes:

- Four of the eight bare-pointer function shapes were clean before and
  leak now. In two the pointer does not outlive the lambda
  (`(callp (idp (adder i)) 2)`); the rule cannot tell them from the
  ones that escape.
- **One owned program moves from clean to leaking.**
  `owned-maps-local-dropped-kept` reads a map's trie through the
  library's `map-hamt`, which returns a bare pointer, inside the map's
  own scope. It leaks 128 B with a warning (1,952 B with no flag).
  The same getter with the pointer returned out of the map's scope was
  a use of freed memory (`n671`), so the cost buys a hole and not only
  a hand-written one. Getting it back needs a bare pointer the pass
  can follow as a view, which it has no rule for.

**Measured.** The nineteenth part as narrowed (`24d84151`, kept as
`build/tur-step8t`) had the whole chain. The twentieth (`7670757f`)
had the comparison of emitted C against it first: 7 of 8,354 programs
differ, the one fixture and the six new probes, and 757 are refused by
both. So the two whole-suite runs with the flag, which do not hold
that fixture, were not run again; everything else was.

| Check | Nineteenth part, `24d84151` | Twentieth part, `7670757f` |
| --- | --- | --- |
| `IGNORE_TEMP_NUMBERS=1 owned-same.sh` against the part before | 4 of 8,348 differ: `n662` to `n665` | 7 of 8,354: `owned-maps-local-dropped-kept`, `n666` to `n671` |
| `owned-probes.sh` | 697 as expected | 703 as expected |
| `owned-sig-gate.sh` | 22 passed | 22 passed |
| `owned-score.sh`, 333 owned programs | 212 clean, 17 leak, 104 refused, 0 unsound | **211 clean, 18 leak**, 104 refused, 0 unsound; every leak warned |
| `SCORE_SET=leak-check owned-score.sh`, 552 fixtures | 504 clean (33 of them warned), 13 leak (11 with no warning), 35 refused | the same |
| `owned-leak-sites.py` | the gate: 13 leaking, 11 with no warning at all, 1 named; the owned programs: 17 leaking, 2 named | the gate: the same; the owned programs: 18 leaking, 2 named |
| `owned-ported.sh`, `owned-explain.sh` | 10 of 10 clean; 60 as written | the same |
| `owned-suite.sh --enable=owned-sig --asan`, 5,002 fixtures | 4,883 pass, 96 refused, 17 snapshot only, 6 wrong (2 with a memory error, 2 timed out): the eighteenth part's lists, and two fixtures more that pass | not run again (same C) |
| `owned-leak-compare.sh`, 3,660 fixtures | 2,566 leak nothing with the flag, 900 the same, 88 fewer, **1 more** (`mut-container-sum-captured-by-lambda`), 98 do not build, 3 stack overflows that are the same with no flag, 4 timed out | not run again (same C) |
| `tests/run.sh`, no flag | 5,335 passed, 0 failed | 5,335 passed, 0 failed |
| `tests/run-flags.sh` | 232 passed, 0 failed | 232 passed, 0 failed |

The first form of the nineteenth part (`ae48af89`) had the whole chain
too, and that is where its cost above comes from; its other numbers
were these.

**The generator** (commit `40808235`, and a fix in this one). Its
prelude has a class `Tag` with two instances (one hands the function
back, one wraps it), a generic function around the method, and four
functions with a `^fat` parameter (called, called from a thunk,
wrapped in a returned lambda). Seeds from 106 on generate different
programs than before.

- **Seed 106 measured nothing the first time.** A prelude function was
  named `run0`, which every generated program also defines, so all 300
  programs failed to build: 109 "the base compiler rejects" and 191
  "refused", exit 0. The name is `thcall` now, and a run of 20 or more
  programs in which none was built and run ends with `GEN-ERROR` and
  exit 1.
- Seed 106 again, on the nineteenth part's compiler: 26 the base
  compiler rejects, 23 clean, 4 clean with a warning, 51 leak with a
  warning, 192 refused; 0 use of freed memory; 1 wrong answer, the base
  compiler's (program 169, the open
  [if-arm-generic-call-at-option-of-vec-unwraps-the-other-arm](../reported/if-arm-generic-call-at-option-of-vec-unwraps-the-other-arm.md));
  3 leak with nothing said, each less than with no flag (programs 24,
  90 and 109, not read). Of the 81 programs that ran, 27 use the
  method and 45 a `^fat` parameter.
- Seed 107, on the twentieth part's compiler: 29 the base compiler
  rejects, 26 clean, 1 clean with a warning, 52 leak with a warning,
  191 refused; 0 use of freed memory, 0 wrong answers; 1 leaks with
  nothing said (program 215: 80 B, 488 B with no flag, not read). Of
  the 80 that ran, 21 use the method and 50 a `^fat` parameter.
- Nearly two in three programs are refused now (147 and 174 of 300 on
  the two seeds before), so each seed runs fewer programs than it did.

**Two bugs of the base compiler met on the way**, both with no flag,
both in
[fn-param-returned-as-bare-pointer](../reported/fn-param-returned-as-bare-pointer.md):
a plain function-typed parameter returned as `ptr<void>` emits C that
does not compile, and a `^fat` one returned through a written cast
`(:: f ptr<void>)` is a pointer that crashes when cast back and
called, where the same function without the cast works.

**What the misses say about the checks, a third time.** Both holes
were found by hand-written shapes, not by a tool: no fixture, probe or
generated program had a named lambda handed to a method that returns
it, or a parameter returned as a bare pointer and kept. The generator
has the first now. It does not have the second (no `ptr<void>` at
all), and a generator run that measures nothing now fails.

**The bare-pointer give-ups are said** (the commit after, the same
day). TUR-W0731 has a fifth reason, "the call here hands it back as a
bare pointer, which the owned-sig pass does not follow", for a named
local, for a parameter the function took over, and for an unnamed
argument. `n666` to `n669` expect it now. Two limits, each measured:

- **Only for a function written outside the library.** As first
  built the warning was said for every such callee, and 62 ordinary
  fixtures that do not leak got it: the library's `future-map` and
  `session-spawn` return a handle whose runtime frees the lambda with
  it. A library callee keeps the message it had (`map-hamt`: "handed
  here where the pass frees nothing ... leaks unless the code it went
  to frees it") or none.
- **Not for a lambda that captures nothing.** It owns nothing, and
  the warning was wrong in fixture `opaque-tyvar-through-wrapper-fn`,
  which hands one to its own inline C and is clean.
- **Not for the typeclass-method give-ups** (`n662` to `n665`): the
  same give-up is clean in `n658` and `n660`, where the base compiler
  frees the call's value. Those four are freed instead, by the
  twenty-first part below.

Measured with the twenty-first part, below.

**Open after these parts**
([owned-sig-gives-up-what-is-handed-back-untyped](../reported/owned-sig-gives-up-what-is-handed-back-untyped.md)
holds what these two parts leave). With nothing said: `n662` to `n665`
(given up, never freed, no warning; the same bytes as with no flag or
fewer; **clean since the twenty-first part**), with `n661`, `n659`,
and the `gbody` half of `n657` from before. With a warning: `mut-container-sum-captured-by-lambda`, still
the one fixture that leaks more with the flag, and
`owned-maps-local-dropped-kept` (above). Refused where it need
not be: a function handed to a blind call in one arm of an `if` and
returned as it is in the other ("a value a closure or an untyped call
may still hold is moved"). Not tested: a struct with a function field
handed to a blind method; a bare pointer in the generator.

Not measured: `tests/run-leak-check.sh` as a whole; a program built
from more than one C file; `owned-leak-sites.py` on the probes and the
generator's programs; the leak comparison on the probes.


### Step 8, twenty-first part (2026-12-26): a function that returns its function parameter takes it over

> **Measured 2026-12-26** by two chains: the whole chain on the first
> form (commit `9302cfb5`), which found one regression, and a shorter
> one on the fix (`1de47da3`). Numbers under "Measured" below.

The question this part answers: the nineteenth part made four probes
leak with nothing said, and the reason given for saying nothing was
that the same give-up is clean in other programs. That is a reason
not to warn. It is not a reason to leak. The intended end state is
track and free, and this part does it for the shape.

**The cause was one bug in two places.** A function that returns its
plain function-typed parameter does not return the caller's lambda. It
returns a new box around the parameter's code and data:

- `(defn idf [f : (fn [int] int)] : (fn [int] int) f)`. The pass
  summarised it as "hands back parameter 1". A caller then let its
  lambda go with the call's value, and whoever held that value freed
  the box and never the lambda: 24 B a call, nothing said (`n673`,
  `n672`, 720 B and 1,440 B before).
- `(definstance Tag [TA] (tagf [w f] f))` emits the same C. An
  instance with no annotations has no result type of its own, so the
  pass noted nothing about its value, the call was "blind", and the
  nineteenth part gave the argument up (`n662` to `n665`).

**Three rules**, each with a switch:

1. **An instance method is followed by the result type its class
   declares**, when that is a ground type the pass tracks
   (`TUR_OSIG_NO_METHOD_DECL_RET`). Its summary is then a function's.
   A call through a dictionary whose every instance is followed that
   way joins their own summaries, and is no longer blind.
2. **A box around a parameter, as the function's value, takes the
   parameter over** (`TUR_OSIG_NO_REBOX_OWNS`). The box frees the
   lambda with itself, as the lambda a factory returns over a captured
   parameter does since the ninth part. For an instance this is read
   as `^own` on that parameter, which makes it the class's: every
   call hands it over.
3. **An instance frees a function parameter its class owns** when it
   does not pass it on (`TUR_OSIG_NO_METHOD_FN_FREE`):
   `(tagf [w f] (adder (f 4)))` beside `(tagf [w f] f)` (`n676`).
   Without this the second rule moved the leak into the other
   instance.

4. **The take-over waits for the function's end, and does not happen
   when another path hands back a view** (`rebox_settle`;
   `TUR_OSIG_NO_REBOX_DEFER`). The first form took the parameter over
   wherever the box was the function's value. A function whose other
   path hands back the payload of another parameter, an element or a
   global was then an owner on one path and a view on another, so the
   older rule made it own what it viewed:
   `(match o (Some f) f (None) d)` called twice with one `o` was
   refused ("used after it was moved"), and so was a function with a
   global on the other path. Both built before this part. Now such a
   function's value stays a view, as it was, and TUR-W0731 says at
   the path that hands the parameter back that the box has no owner
   and leaks. Before this part that leak was silent. A plain function
   only: an instance method or a lambda with that shape is as in the
   first form.

**Measured.** The first chain ran on the first form against the
twentieth part's compiler; the second on the fix against the first
form.

| Check | First form | With the fix | Twentieth part |
| --- | --- | --- | --- |
| Emitted C and diagnostics | 35 of 8,364 programs differ | 4 of 8,366 differ from the first form | n/a |
| Refused, of those programs | 758 | 756 | 757 |
| Probes | 710 as expected, 3 not | 715 of 715 | 703 of 703 |
| Gate | 22 | 22 | 22 |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | same | same |
| Leak gate, 552 fixtures | 504 clean, 13 leak (11 silent), 33 wrongly warned, 35 refused | 502 clean and 2 timed out; the rest the same | same as the first form |
| Leaking programs with no warning at all | 0 of 18 owned, 11 of 13 leak-gate | same | same |
| Explain / ported | 60 / 10 | 60 / 10 | 60 / 10 |
| Forced-on suite, 5,002 fixtures | 4,883 pass, 96 refused, 6 wrong, 17 snapshot; every list identical to the nineteenth part's | not run | n/a |
| Leak comparison, 3,660 fixtures | 2,566 clean, 899 same, 88 less, 1 more, 98 no build, 3 errors, 5 timed out | not run | n/a |
| `tests/run.sh` | 5,335 passed, 0 failed | 5,335 passed, 0 failed | same |
| Flags suite | 232 | 232 | 232 |
| Generator | seed 108: 271 built by the base compiler, 189 refused, 20 clean, 5 clean with a warning, 57 leak with a warning, 0 silent, 0 unsound | seed 109: 270 built, 195 refused, 15 clean, 59 leak with a warning, 1 silent leak (24 B; 832 B with no flag), 0 unsound | seed 107: 1 silent leak |

- **The 35 programs that differ in the first chain**: 23 probes (the
  new ones and those this part changes) and 12 fixtures. Against the
  nineteenth part's leak comparison, five fixtures leak less with the
  flag (`closure-arg-factory-result-handed-out-kept` 88 to 64 B,
  `fn-value-carrier-fat-seams` 208 to 128, `fn-value-through-if-or-match`
  72 to 48, `poly-fn-float-result-through-typed-sink` 72 to 24, and
  `narrow-fat-value-into-concrete-carrier` 168 B to clean); none
  leaks more. The one fixture that leaks more with the flag than
  without is still `mut-container-sum-captured-by-lambda`.
- **The three probes that did not match in the first chain.** `n26`
  is clean (it leaked 80 B). `n28` builds and prints the right answer
  (it was refused); the vector its two lambdas captured leaks 56 B
  and TUR-W0731 names it. `n488` was refused: the regression the
  fourth rule fixes.
- **The 4 programs that differ in the second chain** are the ones the
  fix is for: `n488` and fixture `errors/owned-vec-read-returned`
  build again, and the two new probes `n682` and `n683` (the mixed
  shape with both paths run, and with a global) build where the first
  form refused them. They leak 120 B and 80 B, the bytes they leaked
  before this part, now with TUR-W0731. The forced-on suite and the
  leak comparison were not run again: no other program's C changed.
- **Timeouts are the clock, not the change.** In the second chain's
  leak gate two fixtures hit the 60 s limit,
  `cps-capturing-letrec-loop-deep` and
  `cps-capturing-letrec-mutual-deep`; their C is the same as in the
  first chain, where they were clean. In the first chain's leak
  comparison `threads-effects-tail-resume` timed out; alone it is
  clean in about 40 s.
- `n662` to `n665`: clean (720, 720, 696 and 720 B before; about
  1,680 B with no flag). Ten probes `n672` to `n681`: seven clean,
  each a leak before (five with nothing said, `n677` with a
  warning), and three that still leak with nothing said, below.
- 24 hand-written shapes around the method (the nineteenth part's
  `f1` to `f16` and `g1` to `g8`) and 16 new ones around a plain
  function and a method of two function parameters, on the first
  form: none reads freed memory, none prints a wrong answer. Not run
  again on the fix.

**Not this part's:** the generator's silent leak (seed 109, program
286) is the same 24 B on the nineteenth and twentieth parts'
compilers. It is one box made in a function that performs, after the
`perform`; it is not reduced to a probe yet.

**Not measured:** an instance method or a lambda with the mixed shape
has no probe.

**Open after this part**, all with nothing said, all the same bytes as
before or fewer, in
[owned-sig-gives-up-what-is-handed-back-untyped](../reported/owned-sig-gives-up-what-is-handed-back-untyped.md):

- `n678`: the parameter returned through a local, `(let [h f] h)`.
  The second rule reads the parameter itself.
- `n679`: one named lambda handed twice to a function around the
  method, once at each instance.
- `n680`: the call's value thrown away, `(do (idf g) (g 1))`. The
  unnamed box is not freed where a statement drops it.

Open with a warning:

- The mixed shape (`n682`, `n683`, and the path of `n488` that does
  not run): the box around the parameter, and a fresh lambda handed
  as that parameter, which hangs from the box. The warning names the
  box only. Freeing it needs the function's value to say at run time
  whether it is an owner (the drop flag, a later item).
- The bare-pointer leaks (`n666` to `n671`): that needs a `ptr<void>`
  followed as a view.


### Step 8, twenty-second part (2026-12-26): a function value a statement drops is freed

> **Measured 2026-12-26** by the whole chain on commit `2ff6a550`,
> against the twenty-first part's compiler.

Probe `n680`, `(do (idf g) (g 1))`, was left open by the twenty-first
part as "the unnamed box is not freed where a statement drops it".
The cause is wider than that probe. **A function value that a call
made and a statement throws away was never freed, with the flag or
without**: `(do (adder i) i)` leaked 24 B each time. The pass does not
bind a temporary for a function value, because the base compiler
frees a lambda it can see never leaves its expression; it sees no
lambda in a call.

**The rule** (`discard_here`; `TUR_OSIG_NO_FN_DISCARD_TEMP`): an owned
function value dropped by a statement is bound and freed there, under
the limits a function-typed argument's temporary already has
(`fn_arg_temp_ok`): the value is made by a call, in a function the
program wrote that performs no effect. The retain this pass writes
before a call that takes a counted lambda is looked through.

**Measured.**

| Check | Result | Twenty-first part |
| --- | --- | --- |
| Emitted C and diagnostics, 8,374 programs | 6 differ, all probes (`n680`, `n684` to `n686`, `n690`, `n691`) | n/a |
| Refused, of those programs | 756 | 756 |
| Probes | 723 of 723 as expected | 715 of 715 |
| Gate | 22 | 22 |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | same |
| Leak gate, 552 fixtures | 503 clean, 1 timed out, 13 leak (11 silent), 33 wrongly warned, 35 refused | 502 clean, 2 timed out |
| Explain / ported | 60 / 10 | same |
| Forced-on suite, 5,002 fixtures | 4,883 pass, 96 refused, 6 wrong, 17 snapshot; every list identical | same |
| Leak comparison, 3,660 fixtures | 2,567 clean, 899 same, 88 less, 1 more, 98 no build, 3 errors, 4 timed out; the one change is `threads-effects-tail-resume`, clean again | 2,566 clean, 5 timed out |
| `tests/run.sh` / flags | 5,335 passed, 0 failed / 232 | same |
| Generator, seed 110 | 274 built by the base compiler: 192 refused, 25 clean, 2 clean with a warning, 54 leak with a warning, 0 silent, 0 unsound, 1 wrong answer that the base compiler gives too | seed 109: 1 silent leak |

- **No fixture has the shape.** The fix changes the emitted C of six
  probes and of no fixture, so the fixture scores cannot move and did
  not. What it closes is measured by the probes and the shapes below
  only.
- 16 hand-written shapes (a loop body, an `if` of two calls, a
  `when`, a named function, a lambda that captured a vector, a
  typeclass method, a `^fat` wrapper, one lambda handed twice): none
  reads freed memory, none prints a wrong answer. Ten that leaked are
  clean, one was clean already, two are refused as before, three
  leak the same bytes as before with nothing said.
- The generator's wrong answer (seed 110, program 255) is
  [if-arm-generic-call-at-option-of-vec-unwraps-the-other-arm](../reported/if-arm-generic-call-at-option-of-vec-unwraps-the-other-arm.md),
  the mirrored row of that report: the base compiler, no flag needed.
- The leak gate's one timeout is `cps-capturing-letrec-mutual-deep`,
  at the 60 s limit as in the last chain; its C did not change.

**Open after this part**, all with nothing said, the same bytes with
the flag or without:

- `n687`: a dropped function value in a function that performs. A
  temporary's free at a scope's end is only vouched for where no
  continuation can run that end twice.
- `n688`: a dropped partial application (the kept partial
  application of the open list).
- `n689`: a dropped block whose value is a local that moved out of
  its `let`, `(do (let [h (adder i)] h) i)`.

#### A parameter handed back through a local (commit `dd808ca0`)

Probe `n678`: `(let [g f] (g 0) g)` in a function whose parameter is
`f`. The take-over rule of the twenty-first part asked for the
parameter itself where the value is boxed, and saw a local.

**The rule** (`TUR_OSIG_NO_REBOX_ALIAS`): a local that is not `^mut`
and not a global, and that is the parameter whole, counts as the
parameter there.

Measured 2026-12-26 by the short chain (no forced-on suite, no leak
comparison) against the compiler before it; the next full chain,
below, ran both.

| Check | Result |
| --- | --- |
| Emitted C and diagnostics, 8,378 programs | 6 differ: probes `n678`, `n692` to `n694`, fixtures `fn-value-carrier-fat-seams` and `poly-fn-float-result-through-typed-sink` |
| Refused | 756 |
| Probes / gate | 727 of 727 / 22 |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound |
| Leak gate, 552 fixtures | 504 clean, 13 leak (11 silent), 33 wrongly warned, 35 refused, 0 timed out |
| `tests/run.sh` / flags | 5,335 passed, 0 failed / 232 |
| Generator, seed 111 | 267 built by the base compiler: 188 refused, 17 clean, 1 clean with a warning, 57 leak with a warning, 4 silent leaks, 0 unsound, 0 wrong |

- The two fixtures leaked 128 B and 24 B with the flag and are clean.
- The generator's four silent leaks (programs 63, 138, 164, 170: 24,
  48, 80, 24 B) leak the same bytes on the twentieth part's compiler.
  They are not this part's. They are not read yet.
- 12 hand-written shapes: none reads freed memory, none prints a
  wrong answer. Six that leaked are clean, three are refused as
  before, two leak with a warning, and one leaks 1,440 B with
  nothing said: a `^mut` alias that is assigned again (`n695`, open).

#### A regression of the twenty-first part, found and fixed (commit `912246d5`)

**Since the twenty-first part, a named lambda handed to a function
that takes it over, and used again afterwards, leaked the box that
function hands back: 32 B a call, nothing said.**

```turmeric
(let [g (adder i)]
  (+ (twice (idf g) 3) (g 1)))
```

It was clean on the twentieth part's compiler and is clean with no
flag. No fixture and no probe had the shape, so three chains passed
over it. Shapes written by hand around `n679` found it.

**Cause.** `idf` now takes `g` over, so the caller retains `g` ahead
of the call, and the pass writes that as `(do (retain g) (idf g))`.
The rules that free the local the call's value is bound to ask for a
call and saw a `do`.

**Fix.** They look through the pass's `do` to the call:

- `cps_fresh_call_env_freeable` and `cps_osig_vouched_env_freeable`
  (`src/passes/cps_ir.c`), which is what the shape above needed;
- `let_binding_env_freeable` (`src/compiler/emit_expr.c`), the direct
  emitter's twin. **Not measured**: every shape written so far goes
  through the CPS lowering;
- `fn_arg_temp_ok` (the pass; `TUR_OSIG_NO_FN_TEMP_THRU_DO`), which
  is what `n679` needed: one named lambda handed twice around a
  typeclass method. `n679` is clean (1,680 B before).

Measured 2026-12-27 by the whole chain against the compiler of
`dd808ca0`.

| Check | Result | Before |
| --- | --- | --- |
| Emitted C and diagnostics, 8,385 programs | 6 differ, all probes (`n679`, `n696` to `n700`) | n/a |
| Refused | 756 | 756 |
| Probes | 734 of 734 as expected | 727 of 727 |
| Gate | 22 | 22 |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | same |
| Leak gate, 552 fixtures | 503 clean, 1 timed out, 13 leak (11 silent), 33 wrongly warned, 35 refused | 504 clean, 0 timed out |
| Explain / ported | 60 / 10 | same |
| Forced-on suite, 5,002 fixtures | 4,883 pass, 96 refused, 6 wrong, 17 snapshot; every list identical to the last full chain's | same |
| Leak comparison, 3,660 fixtures | 2,569 clean, 899 same, 86 less, 1 more, 98 no build, 3 errors, 4 timed out | 2,567 clean, 88 less |
| `tests/run.sh` / flags | 5,335 passed, 0 failed / 232 | same |
| Generator, seed 112 | 271 built by the base compiler: 185 refused, 19 clean, 65 leak with a warning, 2 silent leaks, 0 unsound, 0 wrong | seed 111: 4 silent leaks |

- **The regression never showed in a fixture score**, in either
  direction: no fixture's C changed when it came in or when it went.
  Probes `n696` and `n697` pin it now.
- The leak comparison's two changes are the alias rule's two
  fixtures, clean now (this is the first leak comparison since that
  rule).
- The leak gate's timeout is `cps-capturing-letrec-mutual-deep` at
  the 60 s limit again; its C did not change.
- The generator's two silent leaks (programs 92 and 239: 24 B and
  360 B) leak the same bytes on the twentieth part's compiler. Not
  read yet.
- 14 hand-written shapes, against the twentieth part's compiler: none
  reads freed memory, all print what the interpreter prints. Nine are
  clean on both, three that leaked there are clean (`n698` to
  `n700`), two leak the same bytes with nothing said (`n701`,
  `n702`).

**Open after these two**, with nothing said:

- `n695`: a `^mut` alias of a function parameter, assigned again and
  handed back.
- `n701`: the taking call in both arms of an `if` that is a
  function-typed argument.
- `n702`: a `do` as a function-typed argument whose last form is a
  lambda written in place.
- The generator's silent leaks of seeds 109, 111 and 112 (seven
  programs), all older than the twenty-first part.


### Step 8, twenty-third part (2026-12-27): a `^mut` local owns the lambdas its value holds

Commit `4fda8675`. Found by reading one of the generator's silent
leaks (seed 112, program 92), which reduces to:

```turmeric
(let [^mut y : (Option (fn [int] int)) (Some (adder i))]
  ...)
```

Nothing freed the lambda, with the flag or with none, and nothing said
so. The pass already freed it for a local that is not `^mut`
(`local_frees_fns`): its structural drop frees the lambdas a sum or a
struct holds, and a mark tells the emitter to leave them alone. A
`^mut` local was left out, on the grounds that the base compiler may
have freed a value an assignment replaced.

**The rule now:** a `^mut` local is treated the same, when all of
these hold (`mut_fn_leaf_ok`):

- no lambda captured it (it is not a shared cell);
- it is not a parameter and not a view;
- the function it is in performs no effect, and is not one the pass
  does not read.

`TUR_OSIG_NO_MUT_FN_LEAF=1` turns the rule off.

**A base-compiler bug found on the way, fixed in the same commit, no
flag involved.** `(Some (adder (perform (Ask 2))))` emitted
`int64_t x = adder(...)` for a function that returns a pointer: a
warning under gcc 13 and an error under clang. The CPS emitter's
direct call now casts (`src/compiler/emit_cps_ir.c`). New fixture
`cps-direct-call-of-lambda-factory-into-word-binder`. No existing
fixture's snapshot moved.

**Measured** by the whole chain, against the commit before
(`912246d5`):

| Tool | Result | Before |
|---|---|---|
| `owned-same.sh`, 8,404 programs | 57 differ: 18 probes, 34 generated matrix programs, 5 fixtures; 756 refused | — |
| `owned-probes.sh`, 752 probes (`n703` to `n720` new) | 752 as expected | 734 of 734 |
| `owned-sig-gate.sh` | 22 passed | same |
| Owned score, 333 programs | 211 clean, 18 leak (0 silent), 104 refused, 0 unsound | same |
| Leak gate, 552 fixtures | 504 clean, 0 timed out, 13 leak (11 silent), 33 wrongly warned, 35 refused | 503 clean, 1 timed out |
| Explain / ported | 60 / 10 | same |
| Forced-on suite under ASan, 5,003 fixtures | 4,883 pass, 96 refused, 7 wrong (2 ASan, 3 timed out), 17 snapshot | 5,002 fixtures, 6 wrong (2 timed out) |
| Leak comparison, 3,661 fixtures | 2,569 clean, 899 same, 86 less, 1 more, 98 no build, 3 errors, 5 timed out | 3,660 fixtures, 4 timed out |
| `tests/run.sh` / flags | 5,336 passed, 0 failed / 232 | 5,335 / 232 |
| Generator, seed 113 | 272 built by the base compiler: 186 refused, 26 clean (3 wrongly warned), 58 leak with a warning, 2 silent leaks, 0 unsound, 0 wrong | seed 112: 2 silent leaks |

- **The five fixtures whose C changed:** the new one, and four that
  hold a `^mut` sum of a lambda
  (`mut-glued-sum-local-closure-struct-freed`,
  `mut-glued-sum-local-closure-struct-kept`,
  `sum-closure-local-alias-capture-mut-freed`,
  `sum-closure-local-return-in-scope-freed`). All four pass the
  forced-on suite under ASan. One leaked 72 B with the flag and is
  clean (`mut-glued-sum-local-closure-struct-kept`); the other three
  were clean and are.
- **The forced-on suite's lists are the last chain's but for one
  timeout**, `cps-tramp-resume-deep-1m`. Both compilers build the
  same binary for it, byte for byte. Run alone under ASan, four runs
  took 56 to 62 s against a 60 s limit. No new ASan report.
- **The leak comparison's three changes:** the fixture above, less to
  clean; the new fixture, which leaks 48 B with no flag and 24 B with
  it (the performing function's lambda, `n719`'s shape); and
  `threads-effects-tail-resume`, clean to timed out, which is clean
  run alone.
- The leak gate's one change is last chain's timeout
  (`cps-capturing-letrec-mutual-deep`), which did not recur.
- The generator's two silent leaks (programs 2 and 191: 24 B and
  48 B) leak the same bytes on the twentieth part's compiler. Not
  read yet.
- **37 hand-written shapes**, against the commit before and no flag:
  none reads freed memory, all print what the interpreter prints. 25
  that leaked with nothing said are clean; five are refused as before
  (`TUR-E0724`, a view of a `^mut` local assigned again); none leaks
  more. Fifteen are probes now (`n703` to `n717`).
- Two silent leaks the probes had pinned since the tenth part are
  clean: `n623` (a `^mut` local of an unnamed-field `defdata` that
  holds a lambda) and `n652` (a `^mut` local that holds a sum of two
  lambdas).

**Open after this part:**

- `n718`: a lambda captured the `^mut` local. Leaks, with `TUR-W0731`.
- `n719`: the same local in a function that performs an effect. Leaks
  with nothing said.
- `n720`: an `Option` of an `Option` of a lambda, `^mut` or not. Leaks
  with nothing said.
- The generator's silent leaks of seeds 109, 111, 112 and 113 (eight
  programs), all older than the twenty-first part. One of seed 112's
  two (program 92) is this part's shape and is clean now.


### Step 8, twenty-fourth part (2026-12-27): lambdas handed to a call whose value is one of them

Commit `ac2a6548`. Both of generator seed 113's silent leaks, and one
of seed 112's two, reduce to:

```turmeric
((pick c (adder 1) (adder 2)) 5)
```

with `(defn pick [A] [c : int a : A b : A] : A (if (> c 0) a b))`.
Both lambdas leaked, 48 B a call, with the flag or with none, and
nothing said so. `pick`'s summary says its value is one of two
parameters. For a vector in that place the call's value views the
argument and whoever reads the value binds it to a hidden local
(`viewed`, `cot_add`). A function value was given up instead.

**The rule now:** a lambda a call made, handed to such a callee, is
bound the way a container is, when the call's value is

- called on the spot (the elaborator's `__call_head` local), or
- bound by a `let` to a local that is only ever called: not captured,
  not handed on, not stored, not assigned, not returned
  (`let_local_only_called`).

Not in a function that performs (`fn_arg_temp_ok`).
`TUR_OSIG_NO_FN_VIEW_TEMP=1` turns the rule off.

**The first version read freed memory.** It bound the arguments for
every reader. `(let [f (pick c (adder 1) (adder 2))] (fn [x] (f x)))`
then freed both lambdas under the lambda that had captured `f`: this
pass follows no function value into a capture. A hand-written shape
found it before any commit; the rule was narrowed to a reader that
only calls, and that shape leaks as it did before (`n730`).

**Measured** by the whole chain, against the commit before
(`4fda8675`'s compiler):

| Tool | Result | Before |
|---|---|---|
| `owned-same.sh`, 8,419 programs | 27 differ: 11 probes, 16 generated matrix programs, no fixture; 756 refused | — |
| `owned-probes.sh`, 767 probes (`n721` to `n735` new) | 767 as expected | 752 of 752 |
| `owned-sig-gate.sh` | 22 passed | same |
| Owned score, 333 programs | 211 clean, 18 leak (0 silent), 104 refused, 0 unsound | same |
| Leak gate, 552 fixtures | 504 clean, 13 leak (11 silent), 33 wrongly warned, 35 refused | same |
| Explain / ported | 60 / 10 | same |
| Forced-on suite under ASan, 5,003 fixtures | 4,884 pass, 96 refused, 6 wrong (2 ASan, 2 timed out), 17 snapshot | 4,883 pass, 7 wrong (3 timed out) |
| Leak comparison, 3,661 fixtures | 2,570 clean, 899 same, 86 less, 1 more, 98 no build, 3 errors, 4 timed out | 2,569 clean, 5 timed out |
| `tests/run.sh` / flags | 5,336 passed, 0 failed / 232 | same |
| Generator, seed 114 | 267 built by the base compiler: 196 refused, 21 clean (1 wrongly warned), 49 leak with a warning, 1 silent leak, 0 unsound, 0 wrong | seed 113: 2 silent leaks |

- **No fixture has the shape**: none's C changed, and the only moves
  in the suite and the leak comparison are the last chain's two
  timeouts, which did not recur (`cps-tramp-resume-deep-1m`,
  `threads-effects-tail-resume`).
- Four of the 16 matrix programs were run by hand: all leak less
  than before (two are clean), print what the interpreter prints, and
  show no memory error.
- The generator's one silent leak (program 272, 24 B) leaks the same
  on the twentieth part's compiler. Not read yet.
- **47 hand-written shapes**, on the rule as committed, against the
  commit before and the interpreter: none reads freed memory, all
  print what the interpreter prints. 21 that leaked with nothing said
  are clean, 6 leak less, 16 are unchanged (9 of them clean before),
  4 are refused as before, none leaks more.

**Open after this part**, each given up as before it:

- `n730`: the picked lambda captured by a lambda that is returned.
  Nothing said.
- `n731`: handed back through a local. Nothing said.
- `n732`: in a function that performs an effect. Nothing said.
- `n733`: beside a lambda written in place that captures; the call's
  lambda is freed, the written one is not. Nothing said.
- `n735`: bound to a `^mut` local that is assigned another. Nothing
  said.
- `n734`: a third argument (`cot_ok` binds two) leaks, with
  `TUR-W0731`.
- The generator's other silent leaks, read and not fixed, each a
  different shape: seed 109 program 286 (a lambda made in a
  performing function), seed 111 program 63 (a `match` that yields a
  lambda, written as an argument), program 164 (a lambda that
  captured a vector, handed back by a function) and program 170 (a
  lambda in a field of a fresh struct). Seed 111 program 138 is clean
  since the twenty-third part. Seed 114 program 272 is not read.

**The chain is a tool now**: `tools/spike/owned-chain.sh --out DIR
[--old TUR] [--matrix DIR] [--seed N] [STEP...]`. It keeps a marker
for every step that finished, so the same command run again after an
interruption carries on with the first step that has none (this
part's chain was killed by a container restart 13 minutes in and had
to start over). Step names as arguments run only those; `--from STEP`
runs that step and the rest; `--list` shows what is done. It refuses
to carry on in a directory another compiler started, and discards a
step under which `build/tur` changed.

### Step 8, twenty-fifth part (2026-12-27): a function the pass cannot read says so

The one silent leak that blocked R1 was `n661`: 2,880 B with the flag
against 1,440 B with none, nothing said.

```turmeric
(defn mw [^fat next : (fn [int] int)] : ptr<void>
  (let [_n next]
    (fn [c : int] : int (run (fn [] (_n c))))))
(defn c [i : int] : int
  (let [h (mw (fn [x : int] : int (+ x i)))]
    ((:: h (fn [int] int)) 2)))
```

**What happens.** `c` casts a `ptr<void>` to a function type. Where
the pointer came from cannot be read off the code, so the pass marks
`c` as not checked, and `mw` with it, which `c` calls. The lambda `mw`
hands back is never freed, in either build: nothing frees a lambda
held as a `ptr<void>`. The lambda inside it captured the handle `_n`.
With no flag that inner lambda frees the handle with its own captured
data, on the first call. With the flag it borrows the handle, which
stays with the outer lambda and leaks with it.

**The 1,440 B more are not the pass's.** They are the handles the
flag-off build frees too early. Probe `n741` is `n661` with the
handed-back lambda called twice: with no flag it reads freed memory
(ASan: heap-use-after-free); with the flag it prints the right answer
and leaks the same 2,880 B.

**What was wrong was the silence.** A function the pass gives up on
looked like a checked one. Several reasons can mark a function this
way, and none of them was ever printed outside `TUR_OSIG_TRACE`.

**The change: `TUR-W0733`, "a function is not checked by the owned-sig
pass".** Each place that marks a function records its reason and line.
After the last round the pass prints one warning per such function of
the program, naming the reason:

```
warning [TUR-W0733]: 'c' is not checked by the owned-sig pass: a cast
makes a value the pass tracks out of a plain pointer or integer, and
where that came from cannot be read off the code (line 18). The pass
frees nothing in it, and what it hands back is taken as a value
nobody owns, so what it makes or is handed can leak
```

An instance's method is named by its class ("the method 'bump' of an
instance of 'Bump'": probe `n742`). The library's own functions and
other compiler-made ones are not reported. `tur explain TUR-W0733` has
the reasons and what to write instead.
`TUR_OSIG_NO_UNCHECKED_WARNING=1` turns it off.

**How often it fires**, with the flag forced on:

| Where | Programs that print it | Of |
| --- | ---: | ---: |
| probes | 32 | 774 |
| fixture programs (`tests/fixtures/*/input.tur`) | 48 | 4,082 |

The 48 fixtures print it 114 times, 7 of them for an instance's method:

| Reason | Times |
| --- | ---: |
| a generic function called at a type that may own something | 44 |
| a cast from a plain pointer or integer to a tracked type | 39 |
| a generic function whose value views a local that ends with it | 14 |
| a generic function stores a value nobody there owns where an owner is needed | 8 |
| called by a function that is not checked | 5 |
| a generic function keeps a borrowed parameter, stores a part of a local, or is owned on one path only | 4 |

**What it costs.** The warning is about checking, not a claim that the
program leaks, and it fires on programs that do not:

- 11 of the 32 probes are clean. All 11 read a stashed word back with
  one helper, `(vec-len (:: (kept-word) (Vec int)))`.
- 6 of the 48 fixtures carry `requires.leak-check`, so the base
  compiler builds them leak-free:
  `erased-capture-box-handed-out-by-lambda-result-freed`,
  `fat-box-ascribed-aggregate-return`,
  `fnfield-struct-through-generic-identity-freed`,
  `generic-spawn-of-tyvar-sum-lambda`,
  `poly-combinator-application-element-inference` and
  `sum-payload-drop-dictionary-dispatch`. Whether each leaks with the
  flag was not measured in this part.

**The scores do not count it.** `owned-score.sh` and `owned-fuzz.py`
call a leak "warned" on any of `TUR-W0721` to `TUR-W0732`.
`TUR-W0733` is left out of both on purpose: it names a function, not
what leaks, and counting it would pass every leak of a program with
one unchecked function anywhere. So "0 silent" keeps its old meaning,
and a generated program of `n661`'s shape still shows as a silent leak
there and is classified by hand. The leak gate's "wrongly warned"
count (33) reads `TUR-W0726`, `TUR-W0727` and `TUR-W0731` only, so it
does not move either; the 6 fixtures above are beside it, not in it.

**Probes.** Four silent leaks now warn, each from a function the
warning names, and left
[owned-sig-silent-leaks](../reported/owned-sig-silent-leaks.md):
`n122`, `n142`, `n390` and `n661`. A fifth, `n140`, prints the warning
for a helper that has nothing to do with its leak. It stays on the
list, under "Warned, but not about the leak"; a probe line
`;; warning-not-about-the-leak:` makes `owned-leak-table.sh --check`
hold it there. The list has 46 rows, none larger with the flag than
without. `n741` and `n742` are new.

**The gate holds what claims to be leak-free.**
`tools/spike/owned-sig-gate.sh` took every `tests/fixtures/owned-sig-*`
fixture. The new `owned-sig-unchecked-fn-warned` pins the answer of a
program that leaks by design, so the gate now holds the fixtures that
carry `requires.leak-check` (22) and names the others (1).
`tests/run-flags.sh` checks the warning's text on that fixture.

| Check, on the final build | Result |
| --- | --- |
| `owned-probes.sh`, 774 probes | 774 as expected |
| `owned-sig-gate.sh` | 22 passed, 0 failed, 1 not held |
| `owned-leak-table.sh --check` | 46 rows, 0 out of step |
| `tests/run-flags.sh` | 233 passed, 0 failed |
| `tests/run-demangle.sh` | 16 passed; precision 25 of a ceiling of 25 |
| `tests/run.sh` | 5,337 passed, 0 failed |

Not run in this part: the full chain (`owned-chain.sh`), so the score,
the forced-on suite, the leak comparison and the generator have no new
numbers. The change adds a warning and frees nothing differently.

**R1 after this part.** No listed silent leak is larger with the flag
than without. Left, in order: the generator's bar of 20 fresh seeds on
the final build, the 33 wrong warnings, and rewrite pairs for 22 of the
refusal messages.


### Step 8, twenty-sixth part (2026-12-27): two generator failures, hole 36, a pair per message

The generator ran eight seeds nothing had run before (115 to 122, 2,400
programs) on the twenty-fifth part's build. Two programs failed. Writing
the missing rewrite pairs then found a use of freed memory by hand.

**1. A wrong answer of the base compiler's (seed 116, program 145).**
With or without the flag, an `if` one of whose arms is a call to a
generic function turned `Some` into `None` when the value is an
`Option` of a pointer type:

```turmeric
(defn ident [A] [x : A] : A x)
(let [o (if c (ident (:: (None) (Option (Vec int)))) (Some (vec-of 1 2)))]
  (match o (Some v) (vec-len v) (None) -1))     ; printed -1 for c = false
```

An `Option` of a pointer is the pointer itself, null for `None`. The
`if` took the generic call's type for its result and passed every other
arm through the conversion that unwraps a boxed `Option`, which unwrapped
the pointer a second time. The fix is in `emit_if_value`
(`src/compiler/emit_expr.c`): an arm already in that form is left alone.
Fixtures `if-arm-generic-call-niche-option` (21 lines, 20 of them wrong
before) and `if-arm-generic-call-niche-option-inline-c`. The report is
archived:
[if-with-generic-call-branch-yields-none](../archive/if-with-generic-call-branch-yields-none.md).
Two more of the eight seeds' programs printed a wrong answer in both
builds (seed 115 program 33, seed 122 program 231); both have this
shape by reading, and neither was run again one by one.

**2. A silent leak of the pass's own (seed 121, program 170): 24 B with
the flag, 0 with none.**

```turmeric
(fatrun (match (somef 6)
          (Some m5) m5
          (None)    (adder 9)))
```

`fatrun` takes a `^fat` function and its own lambda captures it. A
lambda a call makes and hands straight to another call is bound to a
hidden local, which frees it. That rule knew a call and an `if` of
calls, not a `match`. It now takes a `match` each of whose arms is such
a call or the arm's own pattern variable. The question has to be asked
before the argument is walked: the walk rewrites the arms.
`TUR_OSIG_NO_FN_ARG_MATCH=1` turns it off.

| Shape (bytes leaked: flag / no flag) | Before | After |
| --- | ---: | ---: |
| both arms calls | 24 / 24 | 0 / 24 |
| one arm the pattern variable, one a call (the program above) | 24 / 0 | 0 / 0 |
| the `Option` in a local first | 24 / 24 | 0 / 24 |
| one arm a lambda written in place | 24 / 24 | 24 / 24 |

The last row is probe `n746`, a new row of
[owned-sig-silent-leaks](../reported/owned-sig-silent-leaks.md): a lambda
written in place has no call to bind. Probes `n743` to `n745` hold the
other rows clean.

**3. Hole 36: a use of freed memory the pass accepted.**

```turmeric
(def ^mut rows : (Vec (Vec int)) (vec-of (vec-of 1 2) (vec-of 3)))
(defn use [v : (Vec int)] : int
  (do (vec-set! rows 0 (vec-of 9))
      (vec-len v)))
(defn main [] : int
  (println (use (vec-get rows 0)))
  0)
```

`use` is handed a view of an element of `rows`, overwrites that element,
which frees it, and reads the view. With the flag: ASan,
heap-use-after-free. With none: no memory error, 56 B leaked. The rule
that refuses this ("a view into a global container is passed to a
function that may change one") existed. It read whether the callee may
discard from a global out of a file-level variable, and the walk of the
argument, itself a call, overwrote that variable before the check ran.
So the rule was only ever asked of an argument that is a plain name.
The flag is a parameter now. Of nine variants written (`vec-set!` or
`vec-pop!` in the callee; the view taken directly, through an `if` or
through a `match`), six were accepted and all nine are refused now;
probes `n747` to `n749` hold three, and `n750` holds the accepted form,
which reads the plain value first.

No fixture, owned program or generated program had the shape: it was
found writing an example for a message that had none.

**4. A pair per refusal message.** 21 pairs added under
`tools/spike/explain/`, each a refused program and an accepted rewrite
that `owned-explain.sh` compiles, runs under ASan and compares. 50 of
the 52 messages now have a pair of their own (26 before).
`tests/check-osig-reasons.py`, part of Docs lint, now fails when a
message has none, and names the two that do not:

- "a lambda owns one function value it captured and borrows another":
  five shapes tried are all accepted, since a lambda that only reads a
  captured function borrows it.
- "a callee or lambda discards elements of a global that was handed to
  code which may still hold them": in every order of functions tried the
  hand-over is known before the discard is settled, and the message
  printed is "... of a container nobody here owns", which has a pair.

`tur explain TUR-E0724 <topic>` shows the pairs. The longest entry is
7,472 characters, past the 4,095 C99 promises for one string literal,
so the generated table holds each entry in parts.

**The chain on the final build** (`owned-chain.sh`, 93 minutes), beside
the twenty-fourth part's, the last one run:

| Check | This build | Twenty-fourth part |
| --- | --- | --- |
| `owned-probes.sh` | 782 as expected, 0 not (784 with `n751` and `n752`, added after) | 767 as expected |
| `owned-leak-table.sh --check` | 47 rows, 0 out of step (49 after) | not run then |
| `owned-sig-gate.sh` | 22 passed, 0 failed, 1 not held | 22 passed |
| score, 333 owned programs | 211 clean, 18 leak, 104 refused, 0 unsound | the same |
| leak-gate fixtures | 504 clean, 13 leak (11 with no warning), 33 wrongly warned, 35 refused | the same |
| `owned-explain.sh` | 102 files as written, 0 not | 60 |
| forced-on suite, 5,006 fixtures | 4,744 pass, 98 refused, 6 wrong, 158 snapshot | 4,884 / 96 / 6 / 17 of 5,003 |
| leak comparison, flag on against off | 2,570 clean, 899 same, 86 less, 1 more, 100 not built | the same but 98 not built |
| `tests/run.sh` | 5,339 passed, 0 failed | 5,336 |
| `tests/run-flags.sh` | 233 passed, 0 failed | 232 |
| generator, seed 124 | no FAIL line | seed 114, none |

Two rows moved, and neither is a fixture this part broke:

- **Refused, 96 to 98.** The two new ones are this part's two `if`
  fixtures: with the flag forced on they are refused, "a value is owned
  on one path and borrowed on another" (an `if` whose arms are a generic
  call that hands its argument back and a fresh `Option`). They are the
  2 more that the leak comparison could not build. No older fixture
  became refused: hole 36's fix and the `match` rule cost nothing there.
- **Snapshot, 17 to 158.** All 141 new ones differ from `expected.c` in
  one spelling only, `TUR_OPAQUE_PTR(...)` where the flag-off build
  writes `(void *)(...)`, from `db1bb349` (a named function's constant
  box is handed out opaque; no instruction changes), which landed after
  the twenty-fourth part's chain. Checked by rewriting that spelling in
  each of the 141 and comparing: 141 identical, 0 with another
  difference.

The wrong, sanitizer-report and timed-out lists are the same six
fixtures as before. The one fixture that leaks more with the flag is
still `mut-container-sum-captured-by-lambda` (1,600 B against 1,472 B,
warned).

**The generator's bar: not met on this build, as the bar is written.**
20 seeds nothing had run before (125 to 144), 6,000 programs, on the
build the chain ran on:

| Verdict | Programs |
| --- | ---: |
| refused | 3,846 |
| leak, warned | 1,028 |
| the base compiler rejects the program | 620 |
| clean | 454 |
| clean, with a warning | 32 |
| silent leak, no larger than with no flag (a NOTE line) | 16 |
| memory error in both builds (a NOTE line) | 2 |
| **silent leak the generator could not compare (a FAIL line)** | **2** |
| use of freed memory with the flag only, or a wrong answer | 0 |

The two FAIL lines are seed 137 program 175 and seed 138 program 211.
Each leaks 24 B with the flag, nothing said, and its flag-off build
stops on a heap-use-after-free, so the generator has no flag-off number
to hold the 24 B against. Both were cut down by hand, the leak apart
from the memory error:

| | The leak, alone (flag / no flag) | The flag-off memory error, alone |
| --- | --- | --- |
| seed 138 #211 | 24 B / 24 B: probe `n751` | `(call2 (fatwrap (adder 1)) 2)`: a segmentation fault in the ordinary build, clean with the flag |
| seed 137 #175 | 24 B / 48 B: probe `n752` | `(fatrun (adder 4) 2)`: heap-use-after-free, clean with the flag |

So neither leak is larger than the flag-off build's, which by the
decision of 2026-12-27 does not block R1 and is tracked: two rows in
[owned-sig-silent-leaks](../reported/owned-sig-silent-leaks.md) (49
now). Both memory errors are the base compiler's and are one open
report,
[fat-handle-captured-through-alias-freed-under-other-readers](../reported/fat-handle-captured-through-alias-freed-under-other-readers.md),
which gained the first as a fourth shape. The two "memory error in both
builds" programs are a third base-compiler defect, filed as
[fn-value-join-to-fat-param-after-perform-reads-dead-stack](../reported/fn-value-join-to-fat-param-after-perform-reads-dead-stack.md).

What the bar says is "no FAIL line", and there are two. Whether a silent
leak whose flag-off build crashes counts against it is the project
owner's to say; the generator was not changed to pass them.

**Decided by the project owner, 2026-12-28: the two do not block R1, and
have to be tracked.** They are: probes `n751` and `n752`, their rows in
[owned-sig-silent-leaks](../reported/owned-sig-silent-leaks.md), and the
two base-compiler reports above. The missing free is the next work
("Step 8, twenty-seventh part").

**Why `n751` leaks**, since the cause is wider than the probe. The pass
decides a lambda local is owned and not taken, and leaves the free to
the base compiler (`TUR_OSIG_TRACE`: `unfreed lambda-left-to-base`). In
a function compiled directly the base compiler frees it on the pass's
word. In one compiled in continuation-passing form no free is written,
and the pass does not know which form a function will take. My reading,
not measured: the 16 "live across this perform" warnings among the 33
wrong ones are the same gap seen from the other side, the base compiler
freeing what the pass says nobody will.

**Not done.** The 33 wrong warnings: read, not changed. Whether the
base compiler frees a lambda local is decided in more than fifteen
places of the emitter, and the pass runs before it.

**R1 after this part.** No use of freed memory and no wrong answer of
the pass's in 6,000 new programs, 782 probes, 333 owned programs and the
forced-on suite. 50 of 52 refusal messages have a tested rewrite. Left:
the owner's call on the two FAIL lines above; then the 33 wrong
warnings and the free the continuation-passing emitter does not write,
which are one piece of work.

### Step 8, twenty-seventh part (2026-12-28): the free a function that performs did not get

The work the twenty-sixth part named next: probe `n751`, a lambda local
the pass marks owned and not taken, freed by nobody where the function
is compiled in continuation-passing form.

**The cause was two tests, not one.** The pass vouches for a lambda
local's free (`osig_fn_vouched`) and binds a function-valued argument to
a hidden local (`fn_arg_temp_ok`) only where a scope's end cannot run
twice, and it asked that as "the function performs nothing". The
continuation-passing lowering, for its part, frees a vouched local only
where its value is a plain call (`cps_osig_vouched_env_freeable`).

**The change.**

- `scope_end_once` (`src/compiler/elab_ownsig.c`): a scope's end runs
  once or never in a function that performs nothing, **or in any
  function of a program none of whose handlers is `^multishot`**
  (`g_resume_once`, which `pin_live` already used). Both tests above ask
  it. `TUR_OSIG_NO_VOUCH_RESUME_ONCE=1` puts the old test back.
- `src/passes/cps_ir.c`: a vouched lambda local whose value is an `if`,
  a `match` or a `do` that the lowering delegates whole is registered
  for the free, as one whose value is a call already was.
  `TUR_OSIG_NO_CPS_VOUCHED_JOIN=1` turns it off.

**What it moved.** Six probes that leaked with nothing said are clean,
and left the tracking list:

| Probe | Shape | Before (flag / no flag) | Now |
| --- | --- | --- | --- |
| `n751` | a lambda a `match` takes out of a `^mut` `Option` into a `let` | 24 B / 24 B | 0 / 24 B |
| `n687` | a function value a statement drops | 720 B / 720 B | 0 / 720 B |
| `n732` | a lambda picked by a generic call | 1,440 B / 1,440 B | 0 / 1,440 B |
| `n736` | a lambda that captured a fresh vector, handed back by a function that performs | 2,400 B / 2,400 B | 0 / 2,400 B |
| `n738` | the payload of an `Option` a call made, called in place | 720 B / 720 B | 0 / 720 B |
| `n739` | a local bound to the payload of a `Some` of a lambda | 720 B / 720 B | 0 / 720 B |

`n655` went from 4,800 B to 3,840 B (6,960 B with no flag) and stays on
the list. `n752`, the other generator failure of the twenty-sixth part,
is unchanged at 24 B (48 B with no flag); which rule leaves it was not
found. Nothing in the leak gate's fixtures or the leak comparison moved:
the 11 silent leaks and the 33 wrong warnings there are as they were, so
my reading in the twenty-sixth part that this gap is behind 16 of those
warnings is **not borne out**.

**Under a handler that resumes twice nothing changed, by design.** Probe
`n753` is `n751`'s local in such a program: 48 B, the same with no flag,
no double free. On the list. Direction: a free registered once per value
at the handler's boundary (`__dk_reap_closure_once`).

**A regression of this part, found by the generator and fixed.** With
the first build, six generated programs of 5,400 (seeds 146 to 163) that
build without the flag did not build with it ("this effect operation
has no lowering here"). Four were this part's: a function-valued
argument made by a call of a function with a typeclass constraint (a
class with two instances) was now bound to a hidden local in a function
that performs, and the base compiler has no lowering for that `let`,
written by hand and with no flag too
([cps-let-of-constrained-generic-call-in-performing-fn-refused](../reported/cps-let-of-constrained-generic-call-in-performing-fn-refused.md),
new, open). The pass leaves that call unbound there
(`head_calls_constrained`; `TUR_OSIG_BIND_CONSTRAINED_IN_PERFORMER=1`
binds it and shows the error). The lambda leaks as it did: probe `n754`,
56 B with the flag or without, on the list.

**Two older build failures, found by the same seeds.** The other two of
the six fail the same way with this part's rule switched off and on the
compiler of `ac2a6548`; fresh seeds found them.

- **Fixed** (seed 149 program 158, probe `n755`): a `match` of lambdas
  that capture nothing as the arm of a `match` of lambdas, both
  scrutinees owned. The rule that puts the frees before such a lambda
  (`fn_tails_const`) stopped at the `let` that binds the inner
  scrutinee, so the value was carried in a local the effect backend does
  not lower. It looks through that `let` now
  (`TUR_OSIG_NO_FN_TAILS_THRU_LET=1` for the old behaviour).
- **Open** (seed 155 program 297): the inner scrutinee is a constructor
  holding a capturing lambda written in place. Reported with a
  self-contained repro:
  [owned-sig-match-of-lambdas-in-performing-fn-stops-building](../archive/owned-sig-match-of-lambdas-in-performing-fn-stops-building.md).
  It has no probe: the probe harness has no "does not build"
  expectation.

**The checks, on the final build** (compiler of commit `3b80e131`'s
sources; the chain run as four jobs and the seeds as a fifth, one after
another, in `S/w80`):

| Check | Result | Twenty-sixth part |
| --- | --- | --- |
| probes | 787 as expected, 0 not | 782, 0 |
| `owned-leak-table.sh --check` | 45 rows, 0 out of step | 47 (49 after `n751`, `n752`) |
| `owned-sig-gate.sh` | 22 passed, 0 failed, 1 not held | the same |
| score | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | the same |
| leak-gate score | 504 clean, 13 leak, 11 silent, 33 wrongly warned, 35 refused | the same |
| `owned-explain.sh` | 102 as written, 0 not | the same |
| forced-on suite, 5,006 fixtures | 4,744 pass, 98 refused, 6 wrong, 158 snapshot, 0 build failures | the same, the same fixtures in each list |
| leak comparison | 2,570 clean, 899 same, 86 less, 1 more, 100 not built | the same |
| `tests/run.sh` | 5,339 passed, 0 failed | the same |
| `tests/run-flags.sh` | 233 passed, 0 failed | the same |
| generator, seed 145 | no FAIL line | (seed 124: none) |

**The generator, seeds 146 to 165, 6,000 programs, on the final build:**

| Verdict | Programs |
| --- | --- |
| REFUSED | 3,828 |
| LEAK-WARNED | 1,078 |
| BASE-REJECTS | 580 |
| CLEAN | 458 |
| CLEAN-WARNED | 44 |
| SILENT-LEAK(base), a NOTE: smaller than the flag-off build's | 10 |
| UNSOUND(base), a NOTE: the same memory error with no flag | 1 (seed 156 #209, stack-use-after-return) |
| BUILD, **a FAIL** | 1 (seed 155 #297, the open report above) |
| SILENT-LEAK, WRONG, UNSOUND (the flag's) | 0 |

So no use of freed memory, no wrong answer and no silent leak the
generator counts against the flag; one program that builds without the
flag and not with it. The ten smaller silent leaks are not cut down;
they are listed by seed and program in
[owned-sig-silent-leaks](../reported/owned-sig-silent-leaks.md) ("Not in
the list").

**Not done.** `n752`. The open build failure. The 33 wrong warnings,
which this part did not touch and, as measured above, does not explain.

**R1 after this part.** The silent-leak list is 45 probes (49 before),
none larger than with no flag. One row of the bar got worse on the
record, not in the compiler: "a program that builds without the flag
builds with it, or is refused" has one known shape that does neither.

### Step 8, twenty-eighth part (2026-12-28 to 2026-12-30): the build failure, then four batches of new seeds

Asked for: look into the one FAIL line the twenty-seventh part left (a
program that builds without the flag and not with it). It is fixed.
Checking the fix on seeds nothing had run before then found six more
failures, two of them uses of freed memory the pass accepted. All six
are older than this part: each reproduces on the compiler of `ac2a6548`
(2026-12-27). All are fixed or warned; the fourth batch of new seeds
found none.

**1. The build failure (seed 155 #297).** In a `match` arm whose value
is a lambda taken out of the scrutinee, with another lambda to free, the
pass wrote `(let [r m14] (do <free m15> r))`. The continuation-passing
backend does not lower a local bound to a function value, so a function
that performs left that backend and its `perform` had no lowering. A
function-valued local nothing assigns reads the same after the frees, so
the pass now writes `(do <free m15> m14)` (`fn_var_after_ok`, in
`run_after`). Probe `n756`: 0 B with the flag, 48 B without.
`TUR_OSIG_NO_FN_VAR_AFTER=1` brings the build error back. The report is
archived:
[owned-sig-match-of-lambdas-in-performing-fn-stops-building](../archive/owned-sig-match-of-lambdas-in-performing-fn-stops-building.md).
A second rule tried with it (no free of the scrutinee in the arm of a
constructor with no fields) was removed before the commit: no failing
program needed it.

`TUR_OSIG_DUMP=<function>` is new: it prints that function's body as the
pass leaves it. `expr_print` prints a call's callee and arguments and a
`match`'s arms.

**2. What the new seeds found.** Each batch is 20 seeds, 6,000 programs,
none run before, on the build of the batch before it.

| Seeds | FAIL lines | What | Now |
| --- | --- | --- | --- |
| 166 to 185 | 2 | seed 184 #194: a use of freed memory (hole 37). Seed 167 #39: a silent leak, 24 B | refused, `n757`. Freed, `n758`, `n759` |
| 186 to 205 | 2 | seed 205 #262: a program that stopped building. Seed 201 #160: a leak the flag adds under an aborting handler, with nothing said | builds, `n761`. Warned (`TUR-W0730`), still leaks, `n762` |
| 206 to 225 | 2 | seed 217 #232: a use of freed memory (hole 38). Seed 209 #293: a silent leak, 96 B | both vectors kept, warned, `n763`. Freed, `n764` |
| 226 to 245 | 0 of the compiler's | seed 233 #211 was not judged: the generator script died on it (below) | judged after the script's fix: LEAK-WARNED |

Each of the first three batches, run again after its fixes, has no FAIL
line.

- **Hole 37** (`n757`). A lambda stored in a global holds a view of the
  global `gk`. `(set! gk (match (. (St (None) gk) o) ..))` moves the old
  vector into a struct built in place, which is freed once `.o` is read;
  the lambda then reads freed memory. A global is an owner inside its
  own assignment, and that rule did not ask whether the global had been
  handed to code that may still hold it (a plain `(set! gk (mk 0))` does,
  and keeps the old value with `TUR-W0725`). Now refused, once every
  function is walked: "a global that was handed to code which may still
  hold it is taken by its own assignment", with a help line and the
  example pair `global-7`. `TUR_OSIG_NO_GTAKE_KEPT_REFUSAL=1` for the
  memory error.
- **Hole 38** (`n763`). `(let [v (pick c (vec-of 9 4) (vec-of 9 8 8))]
  (set! gf (fn [x] (+ x (vec-len v)))))`. A view names one owner; the
  other fresh argument is bound beside it. Handing the view to something
  that keeps it gave up the named one only, and the other was freed at
  the scope's end: the one the lambda held when the call picked it. The
  owners bound beside one are now given up with it (`colink_add`,
  `give_x`); both are kept and the build warns (`TUR-W0731`).
  `TUR_OSIG_NO_CO_GIVE=1` for the memory error.
- **The second build failure** (`n761`). `(set! gf m10)`, a lambda taken
  out of an `Option` and assigned to a global in an `if` arm of a
  function that calls one that performs. The same cause as item 1 at
  the assignment: the new value was bound to a hidden local before the
  old one was freed. No local is written for a function-valued local
  nothing assigns.
- **Lambdas picked by a generic call and handed on** (`n758`, `n759`,
  `n760`, `n764`; `n733` is clean too). `(app (pick 5 (adder 3) (adder
  4)) 8)` gave both lambdas up with nothing said, 24 B or 48 B a call
  with the flag or without; the `let` and call-head forms were bound
  since the twenty-fourth part. The argument site now asks for them to
  be bound as a `let` does, binds the temporary the argument's value
  views, and settles the lambdas bound beside it; the order rule looks
  through the wrapper a function value gets on its way into a plain
  function-typed parameter. A capturing lambda written in place is bound
  there as a call's is. `TUR_OSIG_NO_FN_ARG_VIEW_TEMP=1`,
  `TUR_OSIG_NO_FN_VIEW_LAMBDA=1` for the leaks.
- **The abort warning** (`n762`). The value a `match` reads, made in
  place, in an arm that performs under a handler that does not resume:
  the pass frees it after the `match`, so it leaks when the continuation
  is dropped, 24 B and none with no flag. `TUR-W0730` skipped it because
  the local the elaborator binds a scrutinee to has no name of the
  program's. It is named by its line now. **The leak itself stands.**
  `TUR_OSIG_NO_ABORT_SCRUT_WARN=1` for the silence.
- **The generator script.** `pick_var` lets a moved or stale name
  through one time in twenty, so a name found by a test may not be found
  again by the use: `("var", None)`. A literal is used then. Two sampled
  programs print byte for byte the same before and after.
- A crash met on the way needs no flag and was already reported:
  [mut-fn-local-assigned-beside-perform-called-through-its-cell](../reported/mut-fn-local-assigned-beside-perform-called-through-its-cell.md)
  has one more variant in its table.

**3. Measured on the final build** (`af09d63e` for the compiler; the
chain run as four jobs, one after another):

| Check | Result | Against the twenty-seventh part |
| --- | --- | --- |
| Probes | 796 as expected, 0 not | 787 |
| Gate | 22 passed, 0 failed, 1 not held | same |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | same |
| Leak-gate score | 504 clean, 13 leak, 11 silent, 33 wrongly warned, 35 refused | same |
| Explain examples | 104 as written, 0 not | 102 |
| Forced-on suite | 4,744 pass, 98 refused, 6 wrong (2 ASan, 2 timed out), 158 snapshot, 0 build failures | same, and the same fixtures in each list |
| Leak comparison | 2,570 clean, 899 same, 86 less, 1 more (`mut-container-sum-captured-by-lambda`, 1,600 B against 1,472), 100 not built, 3 stack overflows with the flag, 4 timeouts | same |
| `tests/run.sh` | 5,339 passed, 0 failed | same |
| `tests/run-flags.sh` | 233 passed, 0 failed | same |
| Silent-leak list | 44 probes | 45 |

**The generator on the final build**, 12,000 programs:

| Verdict | Seeds 206 to 225 (run again) | Seeds 226 to 245 (new) |
| --- | --- | --- |
| REFUSED | 3,909 | 3,874 |
| LEAK-WARNED | 1,081 | 1,024 |
| BASE-REJECTS | 541 | 600 |
| CLEAN | 433 | 461 |
| CLEAN-WARNED | 26 | 31 |
| SILENT-LEAK(base), a NOTE: smaller than the flag-off build's | 9 | 10 |
| UNSOUND(base), a NOTE: the same memory error with no flag | 1 (seed 213 #211, stack-use-after-return: the shape of [fn-value-join-to-fat-param-after-perform-reads-dead-stack](../reported/fn-value-join-to-fat-param-after-perform-reads-dead-stack.md)) | 0 |
| BUILD, SILENT-LEAK, WRONG, UNSOUND (the flag's) | 0 | 0 |

The 38 smaller silent leaks of seeds 166 to 245 are not cut down; they
are listed by seed and program in
[owned-sig-silent-leaks](../reported/owned-sig-silent-leaks.md) ("Not in
the list").

**4. Probes that leak more with the flag than without.** All ten carry a
warning; nine are older than this part. `bash
tools/spike/owned-leak-table.sh` prints the table.

| Probe | With the flag (B) | With no flag (B) | Warning |
| --- | ---: | ---: | --- |
| `n315` | 24 | 0 | `TUR-W0725` |
| `n336` | 400 | 328 | `TUR-W0725` |
| `n342` | 80 | 56 | `TUR-W0725`, `TUR-W0728` |
| `n345` | 104 | 96 | `TUR-W0721`, `TUR-W0725`, `TUR-W0728` |
| `n447` | 272 | 224 | `TUR-W0731` |
| `n543` | 48 | 24 | `TUR-W0731` |
| `n586` | 48 | 0 | `TUR-W0727` |
| `n589` | 128 | 104 | `TUR-W0727` |
| `n661` | 2,880 | 1,440 | `TUR-W0733` |
| `n762` | 24 | 0 | `TUR-W0730` |

**Not done.** `n752`, `n753`, `n754`. The leak under an aborting handler
that `n762` now warns of. The 33 wrong warnings and 11 silent leaks on
the leak gate, which this part did not move.

**R1 after this part.** Two rows change, neither to "met".

- "No use of freed memory": two of the three batches of new seeds that
  found anything found one (holes 37 and 38), each on a build an earlier
  batch had passed. The fourth batch found none. One clean batch of
  6,000 is the same evidence run 63 had before holes were found after
  it; the row stays not met.
- "A program that builds without the flag builds with it, or is
  refused": no shape is known that fails. The cause (a hidden local
  bound to a function value, in a function the continuation-passing
  backend lowers) turned up at two sites, `run_after` and the assignment
  of a global; a third site would fail the same way. 0 BUILD lines in
  the 12,000 programs above and 0 build failures in the forced-on suite.

### Step 8, twenty-ninth part (2026-12-30): the wrong warnings, first group

Asked for: start on the 33 leak-gate fixtures that run leak-free and are
warned that they leak. They fall in three groups by what the warning
says: 16 carry `TUR-W0727` ("live across this `perform`, and a handler
may resume twice"), 10 say the pass has no free for a value of the type,
7 say the value was captured or stored where nothing is freed. This part
takes the first group. **23 are left** (19 with `TUR-W0731`, 4 with
`TUR-W0727`).

**1. Why TUR-W0727 was wrong.** It was said of every lambda local held
across a `perform`, and of every struct or sum that holds one. The pass
frees none of them (`mk_drop_x`: "lambda-left-to-base"), so whether one
leaks is whether the base compiler frees it. That is decided where the
function is lowered, from every use: `(+ t (f 1))` is reaped at the
handler's boundary after both resumes; other shapes are not. The sixth
part tried dropping the warning for lambda locals and put it back,
because three fixtures then leaked with nothing said.

**2. The warning waits for the emitter.** `pin_live` no longer says
`TUR-W0727` of a lambda local, or of a struct or sum local whose owned
parts are all lambdas (`fn_only`): it queues it (`epin_add`). The
emitter names each local it registers a free for
(`osig_note_base_free`): the continuation-passing emitter's reap of a
lambda (`letraw.reap_env`), of a struct's lambda fields
(`emit_fnfield_reap`, all fields only) and of a sum's lambda payload,
and the direct emitter's scope-end free of each. A lowering that binds
a lambda local and registers no free records that too
(`osig_note_base_kept`), since a function can be lowered twice. Once
every unit is emitted (`elab_ownsig_emit_done`, called from the driver)
the warning is said for what is left. A struct built from named lambda
locals, `(Holder cap 0)`, counts as freed when each of them is. A local
in a function that is never emitted is warned as before. `tur check`
runs the emitter, so it says the same as a build.
`TUR_OSIG_NO_PIN_FN_DEFER=1`, `TUR_OSIG_NO_PIN_HOLDER_DEFER=1` for the
warnings as they were.

**3. What the wrong warning had been hiding.** The three fixtures the
sixth part named do leak, and the `TUR-W0727` on them named a lambda
that is freed. Two leaks stood behind it with nothing said of them:

- `mut-aggregate-captured-by-lambda-effects`: a vector in a `^mut`
  local a lambda captures, 112 B with the flag or without. The pass made
  the cell the vector's owner (`cell_own`), and the emitter writes no
  drop for an owning cell where a continuation may run twice
  (`emit_mut_cell_box_free`: `cps_owned_drops_kept`). The cell is no
  owner in such a program now and `TUR-W0731` names the vector. Probe
  `n766`. `TUR_OSIG_NO_CELL_OWN_ONCE=1` for the silence.
- `mut-closure-captured-by-lambda-effects`: a lambda assigned to a
  `^mut` local another lambda captures, 72 B with the flag or without.
  The base compiler frees nothing a captured cell is assigned, with or
  without an effect. The cell was pinned across the `perform`, and a
  pinned local with a hidden name gets no warning from either place. A
  cell the pass has no free for is not pinned now, and the scope's end
  says `TUR-W0731` of the `^mut` local. Probe `n767`.
  `TUR_OSIG_NO_CELL_UNPINNED=1` for the silence.

Both still leak, as much as with no flag. Both are warned, and the
warning names what leaks. `effect-multishot-capturing-lambda` keeps the
`TUR-W0727` on its sum inside a sum, which leaks (probe `n769`), and
loses the two on locals that are freed.

**4. Measured** on the final build:

| Check | Result | Against the twenty-eighth part |
| --- | --- | --- |
| Leak-gate fixtures that run leak-free and are warned | **23** | 33 |
| Leak-gate score, the rest | 504 leak-free in all, 13 leak, 11 silent, 35 refused | same |
| Probes | 801 as expected, 0 not | 796 |
| Gate | 22 passed, 0 failed, 1 not held | same |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | same |
| Explain examples | 104 as written, 0 not | same |
| Forced-on suite | 4,744 pass, 98 refused, 6 wrong, 158 snapshot, 0 build failures | same, and the same fixtures in each list |
| Leak comparison | 2,571 clean, 899 same, 86 less, 1 more, 100 not built, 3 stack overflows with the flag, 3 timeouts | one timeout fewer, one clean more |
| `tests/run.sh` | 5,339 passed, 0 failed | same |
| `tests/run-flags.sh` | 233 passed, 0 failed | same |
| Generator, seeds 226 to 233 (2,400 programs) | no FAIL line; every verdict count as on the build before | |
| Silent-leak list | 44 probes | same |

The ten fixtures that left the list:
`closure-arg-to-self-handling-callee-freed`,
`closure-in-confined-struct-multishot`, `cps-byvalue-sum-of-closures`,
`cps-mut-cell-freed`, `cps-pure-lambda-called-from-closure`,
`cps-rc-param-lent-across-perform`,
`fnfield-struct-captured-by-factory-result-freed`,
`struct-closure-sum-lent-to-reader-freed`,
`struct-field-closure-sum-freed`,
`sum-payload-captured-by-local-lambda-freed`. No other verdict on the
gate moved. Probes `n765` (six shapes of lambda local) and `n768`
(struct, sum, struct of an `Option`) are clean with no warning; `n632`,
a wrong warning on record, is no longer warned.

**Not done.** Four fixtures keep a wrong `TUR-W0727`: a `^mut` sum local
(`sum-closure-local-alias-capture-mut-freed`), a struct built from
`(ident cap)` (`closure-handed-back-by-generic-call`), a sum handed
back by a call into a function that does not itself perform
(`cps-closure-sum-across-signature-freed`), an `if` of two sums of a
struct (`sum-local-built-by-if-freed`); the emitter frees each by a
route that does not report yet. The other two groups, 19 fixtures with
`TUR-W0731`, are untouched: the same question (does the base compiler
free it) with other answers. A wrong `TUR-W0731` of the same kind
outside the gate: a `^mut` lambda local a lambda captures that is never
assigned is warned and does not leak.

### Step 8, thirtieth part (2026-12-30): the wrong warnings, TUR-W0731

Asked for: take what is next. That was the leak-gate fixtures that run
leak-free and are warned by `TUR-W0731`, 19 of the 23 left. They are
warned because the pass does not free the value. Whether it leaks is
whether something else frees it, and there are four different answers
to that below. **10 are left** of the 33 this work started from.

**1. A value of a type variable** (5 fixtures). "The pass has no free
for a value of type tyvar" is true of every local typed by a type
variable of a generic function. It is a leak only where a call makes
that variable a type that owns something. A constrained generic is
never checked with its type variables plain (its dictionary clones
share its body), so the question is asked for the warning alone
(`tvq_build`, `tvq_quiet`): every call that names a generic function is
read for what it binds each type variable to, a ground type or a type
variable of the caller, which is then asked the same. The warning is
dropped when at least one call was seen and none binds the local's
variable to a type the pass tracks. An associated type, `(Elem V)`, is
reduced through the instance at each type `V` is bound to. Said as
before: a function used as a value, a method, a function with a
dictionary clone, a call whose types cannot be matched, a function no
call names. It is asked in every wording of the warning: a parameter
a lambda captures and hands on is warned as "stored or handed here
where the pass frees nothing", and the answer is the same. Probes
`n770` and `n779` (clean, no warning); `n771` (one call binds a vector,
directly and through a caller's type variable: leaks, warned) and
`n780` (one call hands a struct that owns a vector: leaks, warned).
`TUR_OSIG_NO_TV_QUIET=1`.

**2. A by-value sum that holds itself** (3 fixtures). `(defdata Ch
(Link (fn [int] int) Ch) (End))`: the pass builds no free for it, and
the base compiler's spine drop (`drop_localowned_<T>`) frees every node
and each node's lambda. Where it writes that drop is decided at
lowering. The warning waits for the emitter, as the twenty-ninth part's
did: `rec_fn_only` says the type owns nothing but itself and lambdas,
the emitter says where it writes the drop (`let_binding_locown_type`,
the direct emitter's non-tail list, `emit_binding_spine_reap_x`), and a
continuation-passing lowering that binds such a local and reaps nothing
says that too. `TUR-W0727` for one held across a `perform` waits the
same way. Probes `n772` (five shapes, clean, no warning) and `n773` (a
vector in each node: leaks, warned). `TUR_OSIG_NO_SPINE_DEFER=1`.

**3. Captured by a lambda that leaves** (3 fixtures). "A lambda that
may outlive it captured it, and a lambda does not free what it captured
that way" is the pass's own rule. The base compiler has another: a
lambda, or a struct or sum of lambdas, bound right before the lambda
that captures it and named nowhere else is owned by that lambda's
captured data (`Binding.owned_by_capture`), which is decided after the
pass has run (`elab_fnfield_resolve_pending`), or when the glue is
written (`emit_scp_env_owned`). The warning waits for both. Probes
`n774` (four shapes, clean, no warning), `n775` (captured by two
lambdas that both leave: leaks, warned) and `n776` (captured by one of
two: leaks, warned). `TUR_OSIG_NO_ENV_OWNED_QUIET=1`.

**4. A sum's box** (1 fixture, and one `TUR-W0727`). A sum local whose
only owned part is the box its struct payload is kept in, pinned across
a `perform`; and a sum local of a type nothing fixed all of, an
unascribed `(Ok x)`, in a function that is not generic. The emitter now
says where it frees or reaps such a box and whether with the payload's
lambdas (`osig_note_base_box_free`: counted as the whole value when the
type holds no lambda, or the free runs the payload's glue). Probes
`n777` (clean, no warning) and `n778` (a vector in such a sum: leaks,
warned). `TUR_OSIG_NO_OPEN_SUM_DEFER=1`.

**Found writing the attacks, each on the build of 2026-12-27 too, each
warned.** Two leak more with the flag than without, by
`owned-leak-table.sh`: a vector in a node of a by-value sum that holds
itself (`n773`, 112 B against 56 B) and a vector in an unascribed
`(Ok v)` (`n778`, 72 B against 56 B). Both are in
[owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures](../reported/owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md).
LeakSanitizer's default settings show the flag-off build of `n773` and
of `n775` clean; the table's settings (no roots on the stack) show 56 B
and 24 B.

**Measured** on the final build:

| Check | Result | Against the twenty-ninth part |
| --- | --- | --- |
| Leak-gate fixtures that run leak-free and are warned | **10** | 23 |
| Leak-gate score, the rest | 504 leak-free in all, 13 leak, 11 silent, 35 refused | same |
| Probes | 812 as expected, 0 not | 801 |
| Gate | 22 passed, 0 failed, 1 not held | same |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | same |
| Explain examples | 104 as written, 0 not | same |
| Forced-on suite | 4,743 pass, 98 refused, 7 wrong, 158 snapshot, 0 build failures | one more timeout (below); every other list the same |
| Leak comparison | 2,570 clean, 899 same, 86 less, 1 more, 100 not built, 3 stack overflows with the flag, 4 timeouts | one more timeout (below); every other row the same |
| `tests/run.sh` | 5,339 passed, 0 failed | same |
| `tests/run-flags.sh` | 233 passed, 0 failed | same |
| Generator, seeds 226 to 233 (2,400 programs) | no FAIL line; every verdict count as on the build before | |
| Silent-leak list | 44 probes | same |

**Timeouts, not verdicts.** The machine ran slower through this chain
than through the last, and four long-running fixtures crossed a limit
they had been under. Each was checked:

- The leak-gate score gave `TIMEOUT` to `cps-capturing-letrec-mutual-deep`
  on one run and to it and `cps-capturing-letrec-loop-deep` on the
  next. Their binaries are byte-identical to the ones the twenty-ninth
  part's run scored clean, and alone they run 37 s and 45 s, clean. The
  score's limit was 60 s for a program run four at a time; it is
  `SCORE_RUN_LIMIT` now, 180 s, and the third run is the row above.
- The forced-on suite's seventh "wrong" is `cps-tramp-resume-deep-1m`,
  `timed out (>60s)`. Built the same way and run alone it takes 36 s
  and prints what is expected. The other two timeouts are the two
  fixtures above, as before.
- The leak comparison's fourth timeout is
  `cps-tramp-resume-multicase-500k`, at its 30 s limit; it was clean in
  the last run. Alone it runs 27 s with the flag and 29 s with none,
  and leaks nothing either way.

The thirteen fixtures that left the list:
`async-shared-env-generic-capture`,
`await-in-generic-capturing-lambda`,
`byvalue-recursive-fresh-scrutinee-dropped`,
`closure-env-owns-capture`, `closure-field-drop-glue-defdata`,
`closure-in-escaping-struct-kept`,
`closure-sum-captured-by-returned-lambda-freed`,
`generic-affine-local-dropped`, `if-arm-grounded-by-later-arm`,
`numvec-class`, `sum-closure-recursive-local-dropped`,
`sum-local-built-by-if-freed`, `unascribed-result-local-node-freed`.
No other verdict on the gate moved.

**Limits of the four answers.** The type-variable question sees only
calls that name the function. "The emitter frees it" is one note for a
local, from whichever lowering of its function writes a free; a
lowering that writes none says so for a lambda local and for a spine
drop, and for nothing else, so for a sum's box a free in one lowering
can hide a missing one in the other. `owned_by_capture` is trusted as a
whole free for a type that owns only lambdas. The attacks above are
the checks of each; none found a leak with nothing said.

**Not done: 10 fixtures.** Each is freed by a route that does not
report, or is warned for a reason not looked at yet:

- `TUR-W0727`: a `^mut` sum local
  (`sum-closure-local-alias-capture-mut-freed`; the emitter's report is
  for the value it was made with, and a `set!` replaces it), a struct
  built from `(ident cap)` (`closure-handed-back-by-generic-call`), a
  sum handed back by a call and lent to another
  (`cps-closure-sum-across-signature-freed`: the free is of the
  argument's temporary).
- `TUR-W0731`: a struct parameter a lambda captures
  (`fnfield-struct-kept-by-performing-callee`), a lambda captured by a
  lambda that is stored in a global
  (`sum-payload-captured-by-lambda-chain-freed`: never freed, and
  reachable from the global at exit, which LeakSanitizer does not
  count, so the warning is true of it), an unnamed
  value built into a struct field or an effect operation's argument
  (`ctl-hoisted-sum-box-into-struct-field`,
  `effect-ctor-operand-hoist-box-freed`,
  `struct-field-closure-sum-sibling-local-freed`), a value that may be
  one of two (`fn-value-join-in-effectful-fn`), and a struct through a
  generic function the pass does not check
  (`fnfield-struct-through-generic-identity-freed`).
- `TUR-W0725`, which the score does not count, on a global that is
  assigned once (`sum-local-built-by-if-freed`,
  `sum-payload-captured-by-lambda-chain-freed`): "the old value leaks"
  of a first value that owns nothing.

Wrong warnings outside the gate, seen on the way and left: a sum
parameter matched for one field and handed on, a lambda local called
once and then captured by a lambda that leaves, an unascribed `(Ok h)`
whose lambda is handed out.

### Step 8, thirty-first part (2026-12-31): the last three wrong `TUR-W0727`

Asked for: continue with those warnings, the three fixtures left with a
`TUR-W0727` ("is never freed: it is live across this `perform`") on a
sum or struct of lambdas the base compiler frees. Since the
twenty-ninth part that warning waits for the emitter, which names each
local it registers a free for. Each of the three was freed by a route
that did not report, or held by a local the wait did not cover.

**1. A sum a performing callee hands back**
(`cps-closure-sum-across-signature-freed`, `(let [o (mkp k)] (use
o))`). The result arrives in a join; the emitter reaps the lambda its
live arm holds there, once (`emit_sum_closure_payload_reap_once`), and
the payload box of a sum of a struct beside it. Both sites report now.

**2. A struct built over a hand-back call**
(`closure-handed-back-by-generic-call`, `(Holder (ident cap) 0)`). A
call whose body is its type-variable parameter leaves the lambda where
it was (`call_hands_back_arg`), so `cap`'s own `let` frees it. The wait
already took `(Holder cap 0)`: every lambda in the struct is a lambda
local named as a constructor argument, and the emitter registered a
free of each (`base_freed_by_args`). It looks through such a call now.
`TUR_OSIG_NO_HANDBACK_ARG=1`.

**3. A `^mut` sum of lambdas**
(`sum-closure-local-alias-capture-mut-freed`). The wait left every
`^mut` local out, because the emitter's report is for the value the
local is made with and a `set!` replaces it. For a sum it is enough:
the emitter registers that reap only where every `set!` of the local
stores a new value (`emit_let_binding_sum_closure_freeable`), and each
such store registers the reap of what it stores
(`emit_scp_set_register_reap`). A `^mut` sum of lambdas that no lambda
captures waits; a `^mut` struct does not, since nothing reaps what a
`set!` of one stores. `TUR_OSIG_NO_PIN_MUT_SUM_DEFER=1`.

Probes `n781` (the three, and a sum handed back and then held across a
second `perform`: clean, no warning) and `n782` (the attacks: a `^mut`
struct assigned after the `perform`, and a hand-back call with two
lambdas one of which is named again; 112 B with the flag or without,
`TUR-W0727` stands for both). Tried and refused by the pass or by the
base compiler, so no probe: a `^mut` sum assigned another local's value
or a parameter (`TUR-E0500` under a twice-resuming handler, "owner not
placed" with the flag under a one-shot one).

**Measured** on the final build:

| Check | Result | Against the thirtieth part |
| --- | --- | --- |
| Leak-gate fixtures that run leak-free and are warned | **8** | 10 |
| Leak-gate score, the rest | 504 leak-free in all, 13 leak, 11 silent, 35 refused, 0 timeouts | same |
| Probes | 814 as expected, 0 not | 812 |
| Gate | 22 passed, 0 failed, 1 not held | same |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | same |
| Explain examples | 104 as written, 0 not | same |
| Forced-on suite | 4,744 pass, 98 refused, 6 wrong, 158 snapshot, 0 build failures | the timeout of `cps-tramp-resume-deep-1m` did not recur; every other list the same |
| Leak comparison | 2,570 clean, 899 same, 86 less, 1 more, 100 not built, 3 stack overflows with the flag, 4 timeouts | every row the same |
| `tests/run.sh` | 5,339 passed, 0 failed | same |
| `tests/run-flags.sh` | 233 passed, 0 failed | same |
| Generator, seeds 226 to 233 (2,400 programs) | no FAIL line; every verdict count as on the build before | |
| Silent-leak list | 44 probes | same |

`cps-closure-sum-across-signature-freed` and
`sum-closure-local-alias-capture-mut-freed` left the list; no other
verdict on the gate moved. `closure-handed-back-by-generic-call` lost
its `TUR-W0727` and stays for a `TUR-W0726` on `f` in `stores`, which
`(stash f)` puts in a global: it is never freed, and reachable from
the global at exit, which LeakSanitizer does not count.

**Not done: 8 fixtures.** Three are warned of a value a global holds
to the end, which is true of the value: it is never freed, and it is
reachable from the global at exit, which LeakSanitizer does not count
(`closure-handed-back-by-generic-call`,
`sum-payload-captured-by-lambda-chain-freed`,
`fnfield-struct-kept-by-performing-callee`, whose own header says
nothing frees it). Whether such a warning should be said at all is a
question about the wording and the score's measure, not about a free.
Five are wrong, all `TUR-W0731`:

- an unnamed value built into a struct field or an effect operation's
  argument (`ctl-hoisted-sum-box-into-struct-field`,
  `effect-ctor-operand-hoist-box-freed`), and a sum of lambdas stored
  into a struct field beside another local
  (`struct-field-closure-sum-sibling-local-freed`);
- a struct through a generic function the pass does not check
  (`fnfield-struct-through-generic-identity-freed`);
- two lambda parameters joined by an `if`
  (`fn-value-join-in-effectful-fn`).

And the two wrong `TUR-W0725` the score does not count, on a global
assigned once (`sum-local-built-by-if-freed`,
`sum-payload-captured-by-lambda-chain-freed`).

### Step 8, thirty-second part (2026-12-31): the last wrong warnings on the leak gate

Asked for: keep going with the fixtures that run leak-free and are
warned, starting with the three whose value is "stored into a struct
field". Eight were left: three warned of a value a global holds, which
is true of it, and five listed as wrong. Of the five, three were wrong
and are fixed here, one was a leak the pass added and is fixed here,
and one is a fourth true warning that had been misread.

**1. A sum of lambdas stored into the next local's struct**
(`struct-field-closure-sum-sibling-local-freed`, `(let [o (B (fn ..))
w (V o 3)] ..)`). The pass does not follow a value through a
constructor, so `o` had no owner it knew of and `TUR-W0731` said
"stored or handed here where the owned-sig pass frees nothing". The
base compiler frees it: the drop of `w` walks every field that is a
sum of lambdas (`struct_scp_let_freeable`), or hands one out as the
`let`'s value and drops the rest. The pass now records, while it walks
a `let`, which local is named as a constructor argument of which
(`clink_note`), the warning waits (`egu_add`), and both emitters say
where they write that drop (`osig_note_base_sum_fields`: the direct
emitter's two `let` sites and the three reap sites of the
continuation-passing one). Only for a sum of lambdas: a struct of a
lambda stored into a struct is not reached by that drop, and its
warning stands. `TUR_OSIG_NO_CTOR_ARG_DEFER=1`.

**2. The box of a constructor's operand in a unit with a `defeffect`**
(`ctl-hoisted-sum-box-into-struct-field`,
`effect-ctor-operand-hoist-box-freed`, `(G (ok k) 7)`). Such a unit
binds the operand out ahead of the constructor (`__ctlhoist_N`), and
the pass warned of that hidden local; the same program with no
`defeffect` has no such local and was never warned. The base compiler
frees the box where the constructor copies it out, by moving its
owned-box mark onto the hidden local. The emitters report at the four
places they move that mark (`emit_let_hoist_mark_take` in the direct
emitter's two `let` arms, the `letcall` and `letraw` binders of the
continuation-passing one), and the hidden local's warning waits for
it. `TUR_OSIG_NO_HOIST_DEFER=1`.

**3. A local bound to one of two function parameters: a leak, not a
wrong warning** (`fn-value-join-in-effectful-fn`, `(let [h (if c f g)]
(h 10))`). The two branches were joined as a view of one of two
values, which gives both up, so the function took both parameters
over from its caller and freed neither. The fixture passes named
functions and ran clean. With a caller that passes a lambda it leaked
48 B a call, where the build with no flag leaks nothing: a leak the
flag added, warned, and counted as a wrong warning because the one
program measured did not reach it. Fixed:

- Not generic: the base compiler makes a box around the parameter in
  each branch. For a call's head that box was already the call's own
  (`head_box`). A local the program names gets the same
  where it is only ever called (`let_local_only_called`) and every
  branch is a parameter the function borrows, a lambda written there
  or a named function (`called_local_tails_ok`): the local owns the
  box, frees it where its scope ends, and the box frees only itself.
  `TUR_OSIG_NO_CALLED_LOCAL_BOX=1`.
- Generic, where the parameters are written plain and there is no box:
  the join gives neither up (`g_called_join`), since only the calls
  read the local and a parameter outlives them.
  `TUR_OSIG_NO_CALLED_LOCAL_JOIN=1`.

That also takes a refusal away: a parameter in one branch and a lambda
in the other was "owned on one path and a view on another" (probe
`n418`, which expected the refusal and is clean now, and the fixture
`fn-value-join-in-effectful-fn-fat`).

**4. `fnfield-struct-through-generic-identity-freed` is not wrong.**
Its one `TUR-W0731` is on `o` in `kept`, which `keep-id` pushes into a
global vector: never freed, and reachable from the global at exit. It
was listed with the wrong ones since the thirtieth part.

**5. The two `TUR-W0725` are not wrong.** "Not freed when it is
reassigned" on `keptp` and `kept` is about an assignment each fixture
runs once. Run three times it leaks the old value, 32 B with the flag
or without (probe `n792`).

Probes, 10 new (`n783` to `n792`):

| Probe | Shape | Flag (B) | No flag (B) | Said |
| --- | --- | --- | --- | --- |
| `n783` | items 1 and 2, six shapes, two across a `perform` resumed twice | 0 | 0 | nothing |
| `n784` | the struct is put in a global; a struct of a lambda goes into a struct | 96 | 96 | `TUR-W0731` |
| `n785` | a struct field that is a sum whose payload is a struct of a lambda | 56 | 56 | nothing: the base compiler's, a new row of the silent-leak list |
| `n786` | item 3, six shapes, one across a `perform` resumed twice | 0 | 0 | nothing |
| `n787` | the local handed back, or captured by a lambda that is | 256 | 256 | `TUR-W0731` |
| `n788` | the local pushed into a vector | refused, as before | 88 | |
| `n789` | item 3 in a generic function, two and three parameters | 0 | 0 | nothing |
| `n790` | one branch is a lambda taken out of an `Option` parameter | 32 | 56 | nothing: the base compiler's box, a new row of the silent-leak list |
| `n791` | one branch is a local, in one function assigned before the call | 160 | 160 | `TUR-W0731` |
| `n792` | item 5 | 32 | 32 | `TUR-W0725` |

**Measured** on the final build:

| Check | Result | Against the thirty-first part |
| --- | --- | --- |
| Leak-gate fixtures that run leak-free and are warned | **4**, all of a value a global holds | 8 |
| Leak-gate score, the rest | 505 leak-free in all, 13 leak, 11 silent, 34 refused, 0 timeouts | 504 and 35: `fn-value-join-in-effectful-fn-fat` builds and is clean |
| Probes | 823 as expected, 0 not, in the chain; `n792`, written after it, as expected | 814 |
| Gate | 22 passed, 0 failed, 1 not held | same |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | same |
| Explain examples | 104 as written, 0 not | same |
| Forced-on suite | 4,745 pass, 97 refused, 6 wrong, 158 snapshot, 0 build failures | 4,744 and 98: the same fixture; every other list the same |
| Leak comparison | 2,571 clean, 899 same, 86 less, 1 more, 99 not built, 3 stack overflows with the flag, 4 timeouts | 2,570 and 100: the same fixture; every other row the same |
| `tests/run.sh` | 5,339 passed, 0 failed | same |
| `tests/run-flags.sh` | 233 passed, 0 failed | same |
| Generator, seed 1 and seeds 226 to 233 (2,700 programs) | no FAIL line; every verdict count as on the build before | |
| Silent-leak list | 46 probes | 44: `n785` and `n790`, both the base compiler's |

The chain ran on `b8ff9acc` in four chunks, one after another, the
compiler's checksum checked after each. The first chunk's probes step
failed one probe, `n418`, which expected the refusal item 3 takes
away; its header was corrected and the step run again. The first
build of this part (items 1 and 2 alone, `4ce2cc94`) was measured by
the first two chunks before item 3 was written: 504 leak-free, 5
warned, 35 refused, and the forced-on suite's lists the same as the
thirty-first part's.

**Not done.**

- The 4 fixtures still warned are warned of a value a global holds to
  the end (`closure-handed-back-by-generic-call`,
  `fnfield-struct-kept-by-performing-callee`,
  `fnfield-struct-through-generic-identity-freed`,
  `sum-payload-captured-by-lambda-chain-freed`). Whether that should
  be said, and whether the score should count it, is not decided.
- Wrong warnings outside the gate, from the thirtieth part: a sum
  parameter matched for one field and handed on, a lambda local called
  once and then captured by a lambda that leaves, an unascribed `(Ok
  h)` whose lambda is handed out.
- The two leaks the flag adds with a warning, `n773` and `n778`.
- A local bound to one of two parameters that is handed back or
  captured still takes both over and frees neither (`n787`): no more
  than with no flag, and warned.
- `n785` and `n790` are the base compiler's.

### Step 8, thirty-third part (2026-12-31): the two leaks the flag added

The thirty-second part left two shapes that leak more with the flag
than with none, both warned: `n773` (112 B against 56 B) and `n778`
(72 B against 56 B). This part fixes both; they turned out to be two
defects, fixed in two builds, each measured.

**1. The node of a sum local the pass has no free for (`n778`).**

```turmeric
(defn u-vec [k : int] : int
  (let [r (Ok (vec-of k 2 3))]
    (match r (Ok v) (vec-len v) (Err e) 0)))
```

With no flag the base compiler frees `r`'s node where its scope ends
and leaves the vector (56 B). With the flag the node leaked too (72 B).
Two facts met:

- After the pass, the emitter runs with the `owned-containers` setting
  on (`elab_toplevel.c`, "from here on the emitter and the CPS pass see
  owned-containers' frees"). Under that setting
  `let_binding_sum_box_freeable` asks a stricter question of a sum that
  holds a container, because "the owned analysis frees it itself, in
  the arm that takes from it". That question answered "escapes", so no
  free was written, and with nothing due after the call the function
  became a tail call of `vec-len`.
- The pass has no free for `r`. Its type, `(Result (Vec int) B)`, has
  an unfixed type variable, and the pass says so (`TUR-W0731`, "no free
  for a value of type ...").

The pass now records each local it has no free for where its scope
ends (`noglue_add`, read through `osig_local_has_no_free`), and for
those `let_binding_sum_box_freeable` asks the question it asks with no
flag. `TUR_OSIG_NO_NOGLUE_BASE_FREE=1` turns that off.

It is sound because the pass takes no part out of such a local: an arm
that hands the vector to something that keeps it is refused ("a part
of a local is stored where an owner is needed"), as it was (`n796`).
The warning stays, and is true: the vector leaks either way.

**2. `n773` is not the same defect.** `(defdata Ch (Link (fn [int]
int) (Vec int) Ch) (End))` is a by-value struct with no flag, whose
tail boxes the base compiler's spine drop frees. With the flag a sum
that holds a container is a heap node (`ctor_Ch_Link` mallocs), which
only the pass frees, and the pass has no free for a sum that holds
both a lambda and a container. So there is no base free to keep. A
free in the pass for that kind of sum, with the rules for who owns the
lambda, is one fix; item 3 is the other.

**3. A self-holding sum with a lambda and a container is left to the
base compiler (`n773`, fixed after all).** Item 2 said what a fix
needs; the smaller one is to not make the node at all. With the flag a
sum that holds a container was kept as a heap node
(`adt_sr1_sum_candidate`, `src/compiler/types.c`) because the pass
frees such nodes. For one that holds itself and has a lambda in a
constructor the pass has no free, so `osig_sum_left_to_base` now
answers for it as with no flag: stored by value, its spine freed by
`drop_localowned_<T>`. The alias rule in `box_uses_confined`
(`src/compiler/emit_core.c`) follows it: a container a `match` takes
out of such a sum is no other name for the sum, as with no flag. Not
when `--enable=owned-containers` is on as well (asked of the experiment
registry, because the pass turns `g_opt_owned_containers` on for its
helpers and for the emitter). `TUR_OSIG_NO_SUM_LEFT_TO_BASE=1` turns it
off.

Probes, 9 new (`n797` to `n805`) and `n773` rewritten. Each prints the
same with the flag and with none:

| Probe | Shape | Flag (B) | No flag (B) | Flag, rule off (B) | Said |
| --- | --- | --- | --- | --- | --- |
| `n773` | a chain of one link, lent | 56 | 56 | 112 | `TUR-W0731` |
| `n797` | an owned parameter matched, its vector handed to a keeper | 0 | 0 | 144 | `TUR-W0731`: **wrong now** |
| `n798` | built by a recursive function, lent three times | 336 | 336 | 672 | `TUR-W0731` |
| `n799` | kept in a `^mut` global that grows | 0 | 0 | 0 | nothing |
| `n800` | the vector taken out by a match and handed back | 48 | 160 | 112 | `TUR-W0731` |
| `n801` | a tree, its lambdas capturing a vector | 392 | 784 | 1,512 | `TUR-W0731` |
| `n802` | across a `perform` resumed twice | 56 | 56 | 144 | `TUR-W0727` |
| `n803` | the lambda taken out and called after the chain is gone | 160 | 160 | 224 | `TUR-W0731` |
| `n804` | the local is one of two chains | 168 | 168 | 400 | `TUR-W0731` |
| `n805` | captured by a lambda called twice, then handed to a taker | 224 | 224 | 512 | `TUR-W0731` |

Six of the ten leaked more with the flag before the rule; none does
now. `n797` is a new wrong warning: the base compiler frees the nodes
and lambdas, a global holds the vectors, and the pass still says the
parameter leaks, because it has no free for the type.

Probes for item 1, 4 new (`n793` to `n796`) and `n778` rewritten:

| Probe | Shape | Flag (B) | No flag (B) | Flag, fix off (B) | Said |
| --- | --- | --- | --- | --- | --- |
| `n778` | item 1 | 56 | 56 | 72 | `TUR-W0731` |
| `n793` | the Err side, three times | 168 | 168 | 216 | `TUR-W0731` |
| `n794` | a struct that holds a vector, in an unascribed `(Ok h)`, twice | 112 | 112 | 176 | `TUR-W0731` |
| `n795` | the arm lends the vector to a function, twice | 112 | 112 | 144 | `TUR-W0731` |
| `n796` | the arm hands the vector to a function that keeps it | refused, as before | 0 | refused | |

**Measured** on the final build, `bab7cd92` (items 1 and 3):

| Check | Result | Against the thirty-second part |
| --- | --- | --- |
| Leak-gate score | 505 leak-free, 4 of them warned, 13 leak, 11 silent, 34 refused, 0 timeouts | same, fixture by fixture |
| Probes | 837 as expected, 0 not | 824: the 13 new ones |
| Gate | 22 passed, 0 failed, 1 not held | same |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | same |
| Explain examples | 104 as written, 0 not | same |
| Forced-on suite | 4,745 pass, 97 refused, 6 wrong, 158 snapshot, 0 build failures | every list the same |
| Leak comparison | 2,572 clean, 899 same, 86 less, 1 more, 99 not built, 3 stack overflows with the flag, 3 timeouts | `cps-tramp-resume-multicase-500k` timed out then and is clean now; every other row the same |
| `tests/run.sh` | 5,339 passed, 0 failed | same |
| `tests/run-flags.sh` | 233 passed, 0 failed | same |
| Generator, seed 1 and seeds 226 to 233 (2,700 programs) | no FAIL line; every verdict count as on the build before | |
| Silent-leak list | 46 probes, in step | same |

The chain ran twice, each time in four chunks, one after another, the
compiler's checksum checked after each: on `479d5b00` (item 1 alone)
and on `bab7cd92` (items 1 and 3). Every row above is the same on
both, but for the probe count (828 on the first). On the first build
the second chunk (the forced-on suite) was run twice: its first run
filled the session's disk and reported 1,019 build failures for lack
of space; old scratch output was deleted and the chunk run again.
No fixture moves in either build: neither shape is one the suites
hold, and the numbers that change are the probes'.

**Not done.**

- `n797`, the wrong warning item 3 leaves.
- A free in the pass for a self-holding sum with a lambda and a
  container, which would also free the vectors the ten probes of item 3
  leave (with the flag and with none).
- The 4 leak-gate fixtures still warned are warned of a value a global
  holds to the end. Whether that should be said, and whether the score
  should count it, is not decided.
- Wrong warnings outside the gate, from the thirtieth part: a sum
  parameter matched for one field and handed on, a lambda local called
  once and then captured by a lambda that leaves, an unascribed `(Ok
  h)` whose lambda is handed out.
- `n787`, `n785` and `n790`, as in the thirty-second part.

### Step 8, thirty-fourth part (2026-12-31): wrong warnings outside the gate

The thirty-third part left four warnings on programs outside the
suites that were listed as wrong. Two are fixed, two were measured
again and are true, and one more was found and fixed.

1. **An arm whose constructor holds nothing spends a sum left to the
   base compiler (`n797`).** `n797` leaks nothing and its parameter was
   warned ("no free for a value of type Ch"). In a `match` that takes,
   the arm that takes the link's parts spends the parameter and the
   `(End)` arm did not, so a free was owed there and the pass has none
   for the type. Nothing of a by-value sum is left in an arm whose
   constructor holds nothing, so that arm spends the scrutinee, at its
   end (`match_arms`, `src/compiler/elab_ownsig.c`): its own
   constructor has no fields or only numbers, or it is a wildcard and
   every constructor no unguarded arm before it names is such a one.
   It applies only to a sum `osig_sum_left_to_base` names.
   `TUR_OSIG_NO_EMPTY_ARM_SPENT=1` turns it off. Spent at the arm's
   start, an arm that reads the scrutinee again was refused ("used
   after it was moved", `n806`).
2. **An arm for a constructor a local cannot be is unreachable
   (`n811`).** `(let [r (Ok (Handler k (fn ..)))] (match r (Ok h) (. h
   f) (Err e) ..))` leaks nothing with the flag and `r` was warned. The
   warning came from the `(Err e)` arm, which never runs. A `match` on
   a local that is not `^mut`, not a parameter, not a global, and bound
   to a constructor call walks the other constructors' arms as dead
   code (`match_arms`). `TUR_OSIG_NO_KNOWN_CTOR=1` turns it off.
3. **A sum whose lambdas a `match` took out (`n812`).** Where the
   lambda is stored in a global instead, the base compiler frees the
   node and the payload's box at the scope's end and reports that free
   as one that leaves the lambda (`osig_note_base_box_free(b, false)`),
   which did not count as a free of the whole. When every arm of a
   taking `match` either took the payload or binds nothing the pass
   tracks, that report counts (`lamtaken`).
   `TUR_OSIG_NO_LAM_TAKEN=1` turns it off.

| Probe | Shape | Flag (B) | No flag (B) | Said |
| --- | --- | --- | --- | --- |
| `n797` | item 1 | 0 | 0 | nothing |
| `n806` | the empty arm reads the scrutinee again | 0 | 0 | nothing |
| `n807` | a constructor that holds a number; a wildcard over constructors that hold nothing | 0 | 0 | nothing |
| `n808` | the wildcard covers a constructor that holds two vectors | 112 | 112 | `TUR-W0731` |
| `n809` | the arm that takes is guarded, so the wildcard sees a link too | 56 | 56 | `TUR-W0731` |
| `n810` | a local, matched where it was built, three times | 0 | 0 | nothing |
| `n811` | item 2 | 0 | 24 | nothing |
| `n812` | item 3 | 0 | 24 | nothing |
| `n813` | the arm that cannot run hands a parameter to a keeper; in a twin it is the arm that runs | 0 | 56 | nothing |
| `n814` | an `Option` built `Some`, in a function called three times | 0 | 72 | nothing |
| `n815` | built `Err`; `Ok` is the arm that cannot run | 0 | 48 | nothing (warned with item 2 off) |
| `n816` | a second local of the same name; a local that is one of two constructors | 144 | 144 | `TUR-W0731`, twice, both true |

**Measured again, and true.** The other two shapes listed as wrong
since the thirtieth part leak, as much with the flag as with none, so
their warnings stand and they leave the list:

| Probe | Shape | Flag (B) | No flag (B) | Said |
| --- | --- | --- | --- | --- |
| `n817` | a sum parameter matched for one field, which is handed on | 24 | 24 | `TUR-W0731` |
| `n818` | a lambda local called once, then captured by a lambda that leaves | 48 | 48 | `TUR-W0731` |

`n818` is written from the description, the program of the thirtieth
part not having been kept; `n817` is that part's program.

4. **A struct handed back by a function whose every caller drops it
   (`n819`).** Every attack program kept from the thirtieth to
   thirty-third parts was measured again (`owned-leak-table.sh`). Three
   are warned and leak nothing. Two are of a value a global holds to
   the end, which the list below already has. The third was new: a sum
   of a lambda named as a constructor argument of the next local, a
   struct, which the function hands back. 0 B either way, and `o` was
   warned ("leaks unless the code it went to frees it"), which is all
   the pass could say of one function. It asks the whole program now
   (`hout_note`, `hout_resolve`). The warning is dropped when the `let`
   that binds the struct is the function's value and its own value is
   the struct's name; every use of the function in the program is a
   call bound by a `let` to a local that is never assigned; and the
   emitter reports, for each such local, that it wrote the drop of its
   sum fields. `TUR_OSIG_NO_HOLDER_OUT=1` turns it off.

   A first version asked only the first of the three. It dropped the
   warning on two programs that leak (`n821`, `n822`), which the
   attacks showed before it was pushed.

   Limit: a function only code outside the program calls (a shared
   library's export) has no call the pass sees, and keeps the warning.

| Probe | Shape | Flag (B) | No flag (B) | Said |
| --- | --- | --- | --- | --- |
| `n819` | item 4, one caller | 0 | 0 | nothing |
| `n820` | two callers that keep the struct in a local, one called three times | 0 | 0 | nothing |
| `n825` | a call inside a lambda that reads one number of the struct | 0 | 0 | nothing |
| `n821` | a caller throws the struct away; another reads a number through the call | 40 | 40 | `TUR-W0731` |
| `n822` | the struct goes out through a second function; the last caller takes the lambda | 72 | 72 | `TUR-W0731` |
| `n823` | the struct is the value on one path only; a holder that is not the value | 96 | 96 | `TUR-W0731` |
| `n824` | the function is named as a value | 40 | 40 | `TUR-W0731` |
| `n826` | the caller puts the struct in a global, three times | 96 | 96 | `TUR-W0725` and `TUR-W0731` |

**Measured** twice, the chain in four chunks each time and generator
seeds 226 to 233: on `9841acfe` (items 1 to 3) and on `4d8a85fd` (all
four). Every row is the same on both but the probe count (848 on the
first):

| Check | Result | Against the thirty-third part |
| --- | --- | --- |
| Leak-gate score | 505 leak-free, 4 of them warned, 13 leak, 11 silent, 34 refused, 0 timeouts | same, fixture by fixture |
| Probes | 858 as expected, 0 not | 837: the 21 new ones |
| Gate | 22 passed, 0 failed, 1 not held | same |
| Score, 333 owned programs | 211 clean, 18 leak, 0 silent, 104 refused, 0 unsound | same |
| Explain examples | 104 as written, 0 not | same |
| Forced-on suite | 4,743 pass, 97 refused, 8 wrong, 158 snapshot, 0 build failures | 2 more timeouts (below); every other list the same |
| Leak comparison | 2,570 clean, 899 same, 86 less, 1 more, 99 not built, 3 stack overflows with the flag, 5 timeouts | 2 more timeouts (below); every other row the same |
| `tests/run.sh` | 5,339 passed, 0 failed | same |
| `tests/run-flags.sh` | 233 passed, 0 failed | same |
| Generator, seed 1 and seeds 226 to 233 (2,700 programs) | no FAIL line; every verdict count as on the build before | |
| Silent-leak list | 46 probes, in step | same |

**Twenty new generator seeds, 246 to 265** (6,000 programs, on
`4d8a85fd`): no `UNSOUND`, `WRONG`, `BUILD` or `TIMEOUT` line. Two
`FAIL` lines, both `SILENT-LEAK 24 B` on a program whose build with no
flag stops on a use of freed memory (seed 247 program 179, seed 252
program 186), so the generator had nothing to compare the leak with.
The read of freed memory is the base compiler's, in another function
of each program (the thunk `fatrun` makes drops a handle that is
already freed:
[fat-handle-captured-through-alias-freed-under-other-readers](../reported/fat-handle-captured-through-alias-freed-under-other-readers.md)).
Cut down to the leak alone:

| Probe | Shape | Flag (B) | No flag (B) |
| --- | --- | --- | --- |
| `n827` | a lambda a `match` takes out of a fresh sum of two lambdas, handed to a call, where another arm is a lambda written in place, in a function that performs | 24 | 48 |
| `n828` | a lambda a call made, written as an argument, in a function that performs | 24 | 136 |

Neither is a new shape (`n746` in a function that performs; the fourth
form of `n655`, alone), neither leaks more than with no flag, and both
have a row in the silent-leak list, which is 48 probes now. Twelve
programs of the 6,000 have a `(base)` note: ten silent leaks no larger
than with no flag and two reads of freed memory that the build with no
flag has too.

**33 of the 6,000 run leak-free and are warned** (the generator's
`CLEAN-WARNED` note, which is for reading and is not a failure). They
were read in the thirty-fifth part. Their warnings, by message, a program
counted once for each it has:

| Warning | Programs |
| --- | --- |
| `TUR-W0731`, a lambda that may outlive it captured it | 20 |
| `TUR-W0725`, its value is handed to code the pass has not read | 15 |
| `TUR-W0725`, a copy of the value it held may still be in use | 9 |
| `TUR-W0731`, may be it or another value | 7 |
| `TUR-W0731`, stored or handed where the pass frees nothing | 6 |
| `TUR-W0731`, the call may hand back it or another argument | 3 |
| `TUR-W0730`, leaks if the continuation is not resumed | 1 |

Each is one of three things: true of a value a global holds to the end
(which the leak check does not count), true of a path the program's run
did not take, or wrong. The thirty-fifth part says which.

**The added timeouts are the machine's.** The session's machine was
replaced between the two measurements (its uptime was under two hours
when the forced-on suite ran), and the new one is slower: the
forced-on suite took 1,587 s against 958 s, the leak comparison 3,376 s
against about 2,200 s. Three fixtures that passed before timed out:
`cps-tramp-resume-deep-1m` and `cps-tramp-resume-multicase-500k` in
the forced-on suite (60 s limit), and `cps-tramp-resume-multicase-500k`
and `threads-effects-tail-resume` in the leak comparison (30 s limit).
What says it is not the change:

- The C the compiler writes for each of the three is byte for byte the
  same with the three switches of this part set.
- `cps-tramp-resume-deep-1m`, built the way the forced-on suite builds
  it (ASan, `-O1`) and run alone on the idle machine, takes 82 s with
  the flag and 107 s with none.
- Run alone, twice, the way the forced-on suite runs them, both time
  out again, and so do the two that timed out on every earlier build.

They have not been run again on a machine of the earlier speed.

**Not done.**

- The 33 generated programs that run leak-free and are warned: read in
  the thirty-fifth part.
- A free in the pass for a self-holding sum with a lambda and a
  container, which would also free the vectors the probes of the
  thirty-third part's item 3 leave (with the flag and with none).
- The 4 leak-gate fixtures still warned are warned of a value a global
  holds to the end. Whether that should be said, and whether the score
  should count it, is not decided.
- `n787`, `n785` and `n790`, as in the thirty-second part.

### Step 8, thirty-fifth part (2027-01-01): the 33 warned programs, read

The thirty-fourth part left 33 generated programs (of the 6,000 of
seeds 246 to 265) that run leak-free with the flag and are warned. This
part reads them. **No generator seed was run, and the compiler is not
changed**: the build is the one of `4d8a85fd`, and each program was
printed again with `owned-fuzz.py --print SEED IDX`.

The 33 programs carry 63 warnings (36 `TUR-W0731`, 25 `TUR-W0725`, 2
`TUR-W0730`). For each one, three things were measured, not judged by
eye:

- **Did the warned line run?** The program is emitted with `--debug`,
  built with coverage, and run. (A function that performs is lowered
  with no line marks, so for two warnings this was read from the source.)
- **Does a global hold the value when the program ends?** The same
  binary run with LeakSanitizer told not to count globals as roots.
- **For a helper the run never calls: does the program leak once it is
  called?** A copy of the program calls that one helper once, with fresh
  arguments, from a handled function added before `main`. One copy for
  each helper, 38 copies; the copy's warnings are the same as the
  program's.

| What the warning is | Warnings | Verdict |
| --- | --- | --- |
| Its line ran; the value is captured by a lambda a global holds when the program ends | 2 | true of the value; not a leak |
| Its line ran; `TUR-W0725`, and the value replaced was the global's first one (`None`, or a lambda that captures nothing) | 5 | true of the assignment; nothing to leak on this run |
| In a helper the run never calls; called alone, the program leaks (35 copies, 24 B to 168 B) | 41 | consistent with the warning; see below |
| In a helper the run never calls; called alone, the program stays leak-free | 2 | one replaces a `None`, one is on the branch of an `if` whose condition is a constant |
| `TUR-W0730` on a local, in a helper the run never calls; called under a handler that resumes, leak-free | 1 | true as a condition |
| In a function that ran, on code that did not (a branch not taken, a lambda never called), and not made to run | 2 | not decided |
| **On a `match` arm that can never run, naming the arm's binder or a local bound to `None`** | **8** | **wrong** |
| On a `match` arm that can never run, naming a global assigned there | 1 | true of the code, which cannot run |
| **`TUR-W0730` naming a global** | **1** | **wrong** |

**The 9 wrong warnings, in 9 of the 33 programs.**

- **A `match` arm that can never run (8).** The scrutinee is `None`
  written in place, a local bound to `None`, an `if` of two `None`s, or
  the field of a struct written in place with `None` in it. The `Some`
  arm cannot run, and the warning says its binder leaks (a lambda
  captured it there, or a call there may hand it back). Nothing of that
  name ever exists. Seed and program: 246/110, 248/198, 249/29, 249/158,
  254/210, 256/225, 259/231, 264/186. The rule of the thirty-fourth part
  (an arm for a constructor a local cannot be) does not reach them: it
  stops the frees owed in such an arm, and these warnings come from a
  capture or a call, which are still read there. Only a generator writes
  a `match` on a `None` it has just written, so the harm is small.
- **`TUR-W0730` naming a global (1).** `(set! gf (if (> (perform (Ask
  2)) 3) ..))` under a handler that does not resume: the assignment
  never happens, the global keeps the value it had, and nothing leaks.
  Seed 265 program 68.

Pinned, all open:

| Probe | Shape | Flag | No flag | Warning |
| --- | --- | --- | --- | --- |
| `n829` | a global assigned a value that performs, handler does not resume | 0 B | 0 B | `TUR-W0730`, wrong |
| `n830` | a local bound to `None`, matched; the `Some` arm calls `pick` on its binder | 0 B | 0 B | `TUR-W0731`, wrong |
| `n831` | a `None` written in place, matched; a lambda in the `Some` arm captures its binder | 0 B | 0 B | `TUR-W0731`, wrong |
| `n832` | the field of a struct written in place, matched; the struct's other field leaks | 56 B | 112 B | `TUR-W0731`, under the wrong name |

`n832` was found while cutting `n831` down and is not one of the 33: a
leak, smaller than with no flag, whose only warning names a binder
that never exists. It is a leak with a warning by the score's count and
a leak nobody could find from the warning.

**What the 41 say and do not say.** In each of the 35 copies the helper
has one or two warnings and the copy leaks. That ties a leak to the
helper, and not each warning to a block. The warned line itself ran in
29 of the 41; in the other 12 it is inside a lambda or a branch that
still did not run. In the four such copies looked at (seed/program
246/230, 251/248, 256/218, 264/168) the block that leaks is the warned
value: a parameter the helper owns, or the payload of the `match` it
names.

**Not done.**

- The two wrong shapes are not fixed. Both fixes only take a warning
  away and change no free: for `n829`, leave globals out where the pass
  warns of what is live across a `perform`; for `n830` and `n831`, say
  nothing about the binders of an arm that can never run or about a
  local bound to a constructor that holds nothing.
- `n832`'s leak and its warning.
- The two warnings on code that did not run and was not made to run
  (seed/program 246/21 line 140, 265/68 line 185).

**To run it again** (no generator seed is run; `--print` only writes a
program's text):

```sh
python3 tools/spike/owned-fuzz.py --print 249 158 > /tmp/p.tur
python3 tools/spike/owned-warned-triage.py /tmp/p.tur /tmp/work
python3 tools/spike/owned-warned-force.py /tmp/p.tur /tmp/p-u1.tur u1
python3 tools/spike/owned-warned-triage.py /tmp/p-u1.tur /tmp/work
```

The 33, seed/program: 246/21, 246/110, 246/169, 246/196, 246/230,
248/128, 248/198, 249/29, 249/126, 249/154, 249/158, 251/248, 252/30,
252/264, 253/115, 254/210, 254/252, 255/156, 256/164, 256/218, 256/225,
257/229, 259/231, 259/275, 260/105, 261/49, 261/103, 262/62, 263/105,
264/168, 264/186, 265/68, 265/164. The line numbers in this part are
those of the program after `tur fmt`, which was checked to change
neither its warnings nor its output.

### Step 8, thirty-sixth part (2027-01-01): one container under two names

**Found.** `owned-containers` has 178 error fixtures, each a program it
refuses because it would read or free memory twice. None had been run
under this flag. Run for the first time (`tools/spike/owned-old-errors.sh`):
134 refused, 27 built and ran with no memory error, and **17 built with no
error and no warning and read freed memory** (16 `heap-use-after-free`, 1
double free). With no flag none of the 17 has a memory error. Report:
[owned-sig-accepts-programs-that-read-freed-memory](../archive/owned-sig-accepts-programs-that-read-freed-memory.md).

One fault under most of them: a function's summary is made with its
parameters distinct from each other, from every global, and from whatever
a function value it calls can reach, and nothing checked a call that
breaks that. Varying the 17 found four more faults, each its own:

| Fault | Shape | Probe |
| --- | --- | --- |
| a call of a global that holds a function value was read as a call of a C function that touches nothing | a read of an element held across `(handler 1)` | `n833` |
| the cast a generic body puts round `vec-get` made the element a view of nobody | `(defn get-it [A] [v : (Vec A) i : int] : A (vec-get v i))`, then `vec-set!`, then the element | `n836` |
| a lambda that captured a read was checked where it was made and not where it was called | `(let [q (vec-get vs 0) f (fn [] (vec-len q))] (vec-set! vs 0 ..) (f))` | `n846` |
| the pass does not follow `(Option Pos)`, a sum whose payload is a boxed plain struct, and a vector frees that box when it replaces an element | a read of such an element used after `vec-set!`, or pushed into a second vector | `n840` to `n842` |

**Changed, all in `elab_ownsig.c`** (one predicate added to
`elab_owned.c`, `osig_type_glue`):

1. `alias_args`, at every call, refuses: one container handed for two
   parameters of a callee that discards elements through one; a container
   handed beside a lambda that discards from it; a global container handed
   to a callee that may discard elements of that global (or of one it
   cannot name), or that discards through the parameter while it reads a
   global by name; a container some live lambda may discard from
   (`osig_volatile`), or a read of one of its elements, handed to a callee
   that may run a lambda it cannot name.
2. A summary says two more things: `cap_disc`, the function may run a
   lambda it cannot name that discards from a variable it captured; and
   which global it discards from (`g_disc_b`, or `g_disc_top` for more
   than one), so that a function which pops `H` may still be lent `G`.
3. `gvar_fn`: a call of a `def`-bound global of function type is a call
   through a function value.
4. `vcap_add` / `vcap_check`: a let-bound lambda's captured reads are
   checked at each use of the lambda.
5. `word_cast_of_leaf_read`: a word-to-type cast of `vec-get` and the
   other reads is a view of the container.
6. `tracked` is true of a sum a container frees through glue, and
   `glue_only` keeps that to reads: a fresh value of such a type, a local
   holding one, and the value of a global of one are nobody's here, as
   before, and the base compiler's rules stand for them.

Nineteen error fixtures hold the refusals in `tests/run.sh`:
`tests/fixtures/errors/owned-sig-*`, the 17 programs under this flag and
the first two rows of the table above.

`TUR_OSIG_NO_ALIAS_ARGS=1` switches 1 to 5 off and
`TUR_OSIG_NO_GLUE_TRACK=1` switches 6 off. Four refusal messages are new,
each with a tested pair under `tools/spike/explain/` (`discard-3` to
`discard-7`): 57 reasons now, 55 with a pair.

**Measured on the build with these changes** (Debug, ASan; no seeds run):

| Check | Before | After |
| --- | --- | --- |
| `owned-old-errors.sh`, 178 programs | 134 refused, 27 no memory error, **17 read freed memory** | 151 refused, 27 no memory error (22 clean, 5 leak), **0 read freed memory** |
| probes | 864 as their headers say | 880 as their headers say (16 new, `n833` to `n848`; `n206` now carries TUR-W0733) |
| gate | 22 passed, 1 not held | the same |
| the 333 owned programs | 211 clean, 18 leak, 104 refused, 0 unsound | the same |
| example pairs | 106 as written | 114 as written |
| silent-leak list | 48 rows | 48 (`n206` off it, `n848` on) |
| the suite with the flag forced on | 4743 pass, 97 refused, 8 wrong, of 5006 | 4763 pass, 96 refused, the same 8 wrong, of 5025 (the 19 new fixtures, and `generic-map-assoc-sig-tyvar-value` builds now, not checked, TUR-W0733) |
| `tests/run.sh`, `tests/run-flags.sh` | | 5358 passed, 0 failed; 233 passed, 0 failed |
| leak-gate fixtures (552) | 505 clean, 13 leak, 11 silent, 4 warned clean, 34 refused | the same |

On the way there the rules refused six legal programs among the 333, and
each was a rule too wide, narrowed: two fields of one struct are two
containers; a callee that pops one global may be lent another; a library
store (`vec-push!`, `vec-set-o!`, ...) does not call the function value it
stores; and a global of type `(Option Pos)`, read whole, is a copy the
global's `set!` keeps (TUR-W0725), as before.

**The first cut was wrong twice, and the forced-on suite is what said
so.** Commit 399cb561 was pushed with the probes, the gate, the 333 and
the 178 all as above, and the suite with the flag forced on not yet run.
Run afterwards, it had two changes:

- `generic-map-assoc-sig-tyvar-value`, refused before, **built and read
  freed memory.** Change 5 followed the cast round a read back to the
  container only when the container had a name; `(map-get (map-assoc
  (map-new) 1 x) 1)` reads a fresh map, which is freed when the read
  returns, and the element was still a view of nobody. Such a read is
  refused now, "a part of a temporary is kept" (`n847`).
- `sum-passthrough-param-not-dropped`, which built, **was refused.**
  Change 6 made a `(Result Pt int)` handed back by a lambda a view. A
  value of such a type is a view only as a deep read out of a container
  that has a root (`n848`).

Both were in the pushed commit for about two hours; the pull request said
not to merge it. The numbers in the table are from the build with both
fixed.

**The leak compare against no flag, and what the fix cost.** 3,655
programs: 2,568 clean both ways, 904 the same leak, 84 less with the
flag, 1 more (`mut-container-sum-captured-by-lambda`, known), 98 not
built; before the fix 2,570, 899, 86, 1 and 99. Five programs leak more
with the flag than they did before the fix, none more than with no flag,
each with a warning:

| Program | Before | After | Says |
| --- | --- | --- | --- |
| `m5-spec-body-byval-redirect` | clean | 56 B, as with no flag | TUR-W0731 |
| `m5-option-c-vec-byval-redirect` | clean | 56 B, as with no flag | TUR-W0731 |
| `generic-spec-carrier-crossings` | 168 B of 448 | 448 B | TUR-W0733 |
| `generic-spec-carrier-crossings-5` | 304 B of 432 | 432 B | TUR-W0733 |
| `cps-typed-pointer-into-carrier-slot` | 324 B of 560 | 524 B | TUR-W0733 |

One cause. A generic function that reads an element and hands it to a
class method, `(eq? (vec-get x i) (vec-get y i))`, handed the method a
view of nobody; it hands it a view of `x` now, a method may keep its
argument, so the function's summary says it keeps `x`, and its caller
does not free the vector. That is the cautious reading of a method the
pass cannot see. It is **open**: a function whose every call binds the
type variable to a plain type could be checked with the variable plain
before it is checked with it tracked, which would give these five back.
(`curried-fn-value-without-its-producer` leaks less: 104 B, from 136.)

**For the removal of `owned-containers` (R2):** of its 178 error
fixtures, 151 are refused under this flag and 27 are not. The 27 run
with no memory error (22 clean, 5 leak). Each is a program the old flag
refuses and this one accepts, and each needs a look when its fixture is
ported: `bash tools/spike/owned-old-errors.sh | grep -v REFUSED` lists
them.

The generator was not run (no seed runs until the project owner asks).

**Not proved, and what this says about the rest.** "No use of freed
memory is known" was this plan's statement for weeks, and it stood only
because nobody had run these 178 programs. The 17 are refused now, and so
are the shapes found by varying them. That is what is known. The
generator writes no program that hands one container to a call twice, so
its clean seeds said nothing about this either.

### Step 8, thirty-seventh part (2027-01-01): `owned-containers` is removed (R2, the flag and its fixtures)

Asked for by the project owner on 2027-01-01, after the decision of
2026-12-23 that this flag replaces it. Done here: the flag and everything
that named it. Not done here: deleting its code.

**The flag.** Its `EXPERIMENTS[]` row is gone. It did not graduate, so the
name is not in `GRADUATED[]`: `--enable=owned-containers` is `TUR-E0310`,
an unknown experiment (fixture `errors/experiment-removed-owned-containers`).
`g_opt_owned_containers` stays as an internal switch that this pass turns
on once it has run, for the emitter.

**Its 511 fixtures run under this flag.**

| They were | They are | Count |
| --- | --- | --- |
| 333 programs | programs, `flags` naming `owned-sig` | 229 (211 leak-free, 18 leak) |
| | error fixtures that pin the `TUR-E0724` and where it points | 104 |
| 178 error fixtures | error fixtures that pin this flag's refusal | 134 |
| | programs (this flag accepts them; they print what the base build prints) | 27: 22 leak-free, now leak-checked; 5 leak |
| | dropped: `errors/owned-sig-*` already holds each | 17 |

Every ported error fixture carries `requires.compiled`, as this flag's
own did: the pass does not run under `tur --interpret`.

**Eleven ported programs leak under this flag and did not under the old
one**, and `tests/run-leak-check.sh` held them leak-free. Each leaks with
a warning, and each has a `known-leak` marker naming an open report, so
the harness still runs it under AddressSanitizer and fails on anything
that is not a leak:

- ten assign a global container, struct or sum more than once, and the
  old value is kept (`TUR-W0725`):
  [owned-sig-keeps-reassigned-global-the-old-flag-freed](../reported/owned-sig-keeps-reassigned-global-the-old-flag-freed.md),
  filed for them; the direction is item 17, which the owner has said is
  not for now;
- `owned-unwrap-or-callee-changes-value` (`TUR-W0731`):
  [owned-unwrap-or-fresh-default-leaks](../reported/owned-unwrap-or-fresh-default-leaks.md).

**A fault of this pass that the old flag's test had hidden.**
`tests/run-flags.sh` has a test that compiles one program twice in one
process (`tur jit` falling back to cc), written for `owned-containers`.
Pointed at this flag it failed: the second compile refused, 32 times, a
program the first had accepted. The switch this pass turns on for the
emitter was still on when the second compile began, so the old flag's
decision hooks ran during elaboration and moved things this pass then
refused. Every compile now starts with the switch off
(`elab_toplevel.c`). A REPL turn had the same fault.

**A second fault, found by CI on Windows.** No `^thread-local` program
had run under this flag on Windows before the port. Two printed nothing
there (`owned-global-thread-local-sums`, `-cstruct-sums`; both pass on
Linux). The thread-exit function this pass's exit hooks use
(`__tur_tl_block_free`) sets the thread's block back to NULL when it is
done. POSIX never calls a key's destructor with NULL; winpthreads goes
by "was set" and not by the value, called it again with NULL, and the
first read through the block crashed. The function now returns at once
on NULL (`emit_module.c`). Not run on Windows from here: CI on the pull
request is the check.

**Tools.** `owned-old-errors.sh` is gone: the 178 programs it ran are
fixtures of `tests/run.sh` now, and the 22 that run leak-free are under
`tests/run-leak-check.sh`, which fails on a use of freed memory.
`owned-score.sh` scores the programs whose `flags` name this flag (the
104 refused are error fixtures, so its REFUSED count is gone).
`owned-suite.sh` leaves nothing out. `owned-reports.sh` has two columns.

**Guides.** The ownership guide's section on `owned-containers` (500
lines) is replaced by a pointer to the owned-sig guide; the
experimental-flags and error-handling guides name this flag.

**Measured, on the build with the switch fix.**

| Check | Result |
| --- | --- |
| `tests/run.sh` | 5342 passed, 0 failed (5358 before: 17 dropped, 1 added) |
| `tests/run-leak-check.sh` | 781 passed, 0 failed, 36 known-open (759 and 25 before: the 22 newly accepted programs, and the 11 above) |
| `tests/run-flags.sh` | 233 passed, 0 failed |
| `owned-probes.sh`, 880 probes | 880 as their headers say, 0 not; leak table 48 rows, in step |
| `owned-score.sh`, now the 281 programs whose `flags` name this flag | 255 leak-free, 24 leak with a warning, 1 leak the score calls silent (`owned-sig-unchecked-fn-warned`, which says `TUR-W0733`), 1 warned and leak-free (`owned-vec-read-returned`: the warned function is never called), 0 refused, 0 unsound |
| `tests/run-turi.sh` | 3875 passed, 0 failed, 1398 skipped of 5273 (before the switch fix, which the interpreter does not reach) |

**Left of R2, none of it started:**

1. **Delete the code.** Started: see the thirty-eighth to forty-first
   parts, below, for what is deleted and what is left. (This item said the old flag's
   analysis could not be reached once every compile starts with the switch
   off. That was wrong: this pass turns the switch on around the free
   calls it builds, and elaborating those calls ran 31 of the old flag's
   67 entry points.)
2. **Archive [owned-containers-plan](owned-containers-plan.md)** when the
   code is gone; its status line says what is left.
3. **The fixtures' comments still speak of the old flag** and its error
   codes. The `flags` and `expected.diag` files are right; the prose in
   466 `input.tur` files is history.
4. **The 20 open reports that name the old flag** each need a line for
   this flag in place of the removed one; `owned-reports.sh` gives it.
   (A 21st,
   [owned-containers-reads-freed-memory-on-ownership-probes](../archive/owned-containers-reads-freed-memory-on-ownership-probes.md),
   was the old flag's own defect and is archived: the flag is gone.)
5. **The 27 programs the old flag refused and this one accepts** have
   each been run (no memory error) and not each been read.

### Step 8, thirty-eighth part (2027-01-01): the old flag's hooks are deleted

The second half of "remove `owned-containers`": its code. Not all of it;
what is left is listed at the end.

**The thirty-seventh part was wrong about one thing.** It said, and PR
#1557's description said, that the old flag's analysis could not run any
more. It could. This pass turns `g_opt_owned_containers` on around the
free calls it builds (`osig_build_drop` and about 20 more entry points in
`elab_owned.c`), and those calls are elaborated like any other
call, through `elab_call`, with the switch on. Measured on a build with a
counter in each of the old flag's 67 entry points, over `tests/run.sh` and
the 880 probes: **31 were entered with the switch on, 36 never were.**

**So the deletion was done by measurement, not by reading.**

1. Every read of the switch during elaboration, and the first test of
   each old entry point, was replaced by a constant `false`.
2. The compiler built that way and the one on `main` each emitted C for
   4,888 programs (every positive fixture, 4,008, with its own flags plus
   `--enable=owned-sig`, and the 880 probes). **4,870 were the same byte
   for byte; 18 differed**, in the C only: one extra `{ }` scope around a
   free. One of the 25 sites caused all 18: the merge of a `let` whose
   whole body is another `let`, which the old flag added and which this
   pass's free code has come to depend on. That site reads the switch as
   before and stays. With it restored, 4,888 of 4,888 are the same: the C,
   the diagnostics and the exit code.
3. With the hooks off, the compiler's own unused-function warning named
   what nothing calls. That was deleted, and again until it named nothing
   (13 rounds), then the 42 entry points that were empty by then and
   their 65 call sites, then what only those had used in the other
   elaborator files.
4. The same 4,888 programs again on the result: **all the same as
   `main`'s.**

| | Before | After |
| --- | --- | --- |
| `elab_owned.c` | 37,563 lines | 24,279 lines |
| the nine files touched | | 13,973 lines deleted, 211 added |
| reads of `g_opt_owned_containers` | about 150, in 14 files | 81, in 8 files |

Gone with the hooks: the ordering of a program's definitions by "owns
something", the `set!`, `let` and `match` rewrites of a "place", the check
of what a `^own` parameter is given (27 of the 36 places that reported
`TUR-E0719`), the scope-exit walk. `TUR-E0719`, `TUR-E0720` and
`TUR-E0722` still have report sites in code that is left.

**One thing changed that the 4,888 cannot show is harmless by
construction.** Eighteen of the deleted entry points recorded the name of
the function being elaborated (`g_ov_cur_fn`) before they tested the
switch, so they did it with the flag off too; code that is left compares
against that name. Entry points that are left still set it. The 4,888
programs and the suites below show no difference; that is evidence, not
proof.

**What is left of the old flag, not started:**

1. **What only the deleted hooks filled in.** (Done the same day: the
   thirty-ninth part, below.) 40 fields of `Binding` and
   `Expr` (`owned_place_id`, `owned_place_kind`, `owned_init`,
   `owned_alias_of`, the `owned_tco_*` fields and 35 more) have no code
   left that writes them. 280 places read one: 226 in `elab_owned.c`, 45
   in the emitter, 2 in the continuation-passing pass, 7 in two headers.
   Each read is a
   constant now and the code under it is dead. Deleting it is the same
   method again: replace the read by its constant, compare the 4,888,
   sweep.
2. **The switch itself.** Of the 81 places that name it, 65 are in
   `elab_owned.c`, most of them this pass's entry points turning it on
   and back off; the rest are the emitter and the type classifiers asking
   "is ownership on". It could become a flag of this
   pass's own with a name that says so.
3. **`elab_owned.c` is still the wrong home** for what this pass uses of
   it (the type questions, the drop builders, the per-function facts).
   Moving them is a rename, not a deletion.
4. The error codes, when nothing reports them.
5. **48 comments still name a deleted function** (`elab_owned_named_loop`,
   `elab_owned_place_rewrite_call` and others), as the reason for code
   that is left. The reason each gives is history now.

**Measured, on the final build.**

| Check | Result |
| --- | --- |
| C, diagnostics and exit code for 4,888 programs, against `main`'s | 4,888 the same, 0 differ |
| `tests/run.sh` | 5342 passed, 0 failed |
| `tests/run-flags.sh` | 233 passed, 0 failed |
| `tests/run-leak-check.sh` | 781 passed, 0 failed, 36 known-open (as before) |
| `tests/run-turi.sh` | 3875 passed, 0 failed, 1398 skipped of 5273 |
| `tests/run-jit.sh`, the 324 fixtures named `owned*`, `mut-*`, `sum-local*`, `thread-local*` | 324 passed, 0 failed |
| `owned-probes.sh`, 880 probes | 880 as their headers say, 0 not; leak table 48 rows, in step |

Not run: the forced-on suite (`owned-suite.sh`). The first row compares
the same programs with the flag forced on, as emitted C; it does not run
them.

### Step 8, thirty-ninth part (2027-01-01): what only the old hooks filled in is deleted

Item 1 of the thirty-eighth part's "left" list, and more than it named.
**67 fields and 279 functions are gone, and `elab_owned.c` is 15,911
lines, from 24,279.** The compiler's output for the same 4,888 programs
is byte for byte what `main`'s is.

**Method.** The thirty-eighth part's idea again, by script, because 280
reads were too many to fold by hand.

1. Every read of a field that nothing writes was replaced by its constant
   (`NULL`, `false`, 0) and the field's declaration deleted. The table of
   "places" (`g_ov_places`, `g_ov_n_places`), which nothing fills either,
   went the same way.
2. A script folded the constants through the code. An `if` whose
   condition is now constant keeps one branch. Code after an
   unconditional `return` goes. A local that can only hold a constant
   becomes it. A function that can now only return one constant is
   replaced by that constant at its calls and deleted. A call was dropped
   only when gcc itself says the callee has no side effects (its
   `-Wsuggest-attribute=pure` list, 522 functions) or when the function
   was read and found to have none (4 functions).
3. The compiler's unused warnings named what nothing used any more. That
   was deleted, and again until they named nothing.
4. **A ring of functions that call each other is not "unused" to the
   compiler.** The linker was asked instead: each function in a section
   of its own, then `--gc-sections --print-gc-sections`. It named 164
   functions nothing can reach the first time and 37 more over the next
   two rounds. The whole walk over "places" (`ov_gp_walk` and the 14
   other `ov_gp_*` functions) was among them: its one caller went in the thirty-eighth part, and
   nothing had entered it since.
5. Deleting those left 16 more fields with no writer: the lists
   `owned_r2_pending`, `owned_place_reads`, `owned_held_calls` and
   `owned_tent_pending`, which only deleted code appended to, and 12
   others. Steps 1 to 4 again for those, and a third time for the 7 that
   round left (`owned_is_read` and six `owned_held_*` masks). After the
   third round every `owned_*` field that is left has a writer.
6. By hand: 15 functions the script could not prove constant (each read,
   each listed in the pull request), the sites it could not fold, the
   comments left above deleted code, 57 types and 14 macros nothing
   names, and eight statics (`g_ov_place_keeps` and the other per-place
   tables) that were set or reset and never read.

| | Before | After |
| --- | --- | --- |
| `elab_owned.c` | 24,279 lines, 815 functions | 15,911 lines, 547 functions |
| `owned_*` fields in `expr.h` and `elab_internal.h` | | 67 fewer |
| the twelve files touched | | 9,080 lines deleted, 52 added |
| lines that name `g_opt_owned_containers` | 85 | 80 |

Gone with them, in the emitter: the loop-owned parameters of a self tail
call (`owned_tco_drops`), the flag local of a "fresh on one leaf" init
(`owned_ovf_flag`), the rebuild-argument temporaries (`owned_rarg_*`) and
the place drops at function exit. In the continuation-passing pass: the
whole-program decision of which "place" keeps what a `set!` replaces
(`cps_place_finalize`), which ran only when the place table had an entry.

**Two things the comparison rests on.**

- **A field nothing writes is zero.** That holds when the struct is
  zeroed where it is made. One that was not would have held garbage in
  such a field, and the deleted code would have acted on it where the
  new code acts on zero. The 4,888 programs agree; that is evidence and
  not proof.
- **The 4,888 are programs that compile or are refused. They are not
  run.** The suites below run them.

**What is left of the old flag:**

1. **Code that still runs and whose result nothing uses.** This round
   deleted what cannot run: a field nothing writes, a function nothing
   can reach. A field that is written and read by code that can be
   reached stays, whether or not this pass has a use for the answer. How
   much of what is left is like that is not measured. It needs the
   thirty-eighth part's counter (which functions are entered at all over
   the suite and the probes) and then reading, not this round's method.
   Also, the linker check was run on the six files this change touches,
   not on the whole compiler.
   One case is known: the table that counted calls through a "place"
   is still in the runtime (`stdlib/vec.tur`, `tur-owned-place-op` and
   the functions around it), and `ov_csum_free_named` can still build a
   call to `tur-owned-place-replace`. Whether any program reaches that
   branch now is not measured.
2. **The switch itself** (`g_opt_owned_containers`, 80 lines).
   Unchanged from the thirty-eighth part.
3. **`elab_owned.c` is still the wrong home** for what this pass uses of
   it. Unchanged.
4. The error codes `TUR-E0719`, `TUR-E0720` and `TUR-E0722`, when nothing
   reports them. Unchanged.
5. **Comments that name something deleted.** 31 places in the source
   name a function or field this round deleted (23 of them in
   `elab_owned.c`), on top of the 48 the thirty-eighth part counted. A
   few are paragraphs on how "places" worked, which no code does any
   more.

**Measured, on the final build.**

| Check | Result |
| --- | --- |
| C, diagnostics and exit code for 4,888 programs, against `main`'s | 4,888 the same, 0 differ |
| `tests/run.sh` | 5342 passed, 0 failed |
| `tests/run-flags.sh` | 233 passed, 0 failed |
| `tests/run-leak-check.sh` | 781 passed, 0 failed, 36 known-open (as before) |
| `tests/run-turi.sh` | 3875 passed, 0 failed, 1398 skipped of 5273 |
| `tests/run-jit.sh`, the fixtures named `owned*`, `mut-*`, `sum-local*`, `thread-local*` | 324 passed, 0 failed |
| `owned-probes.sh`, 880 probes | 880 as their headers say, 0 not; leak table 48 rows, in step |

Not run: the forced-on suite (`owned-suite.sh`), as in the thirty-eighth
part.

### Step 8, fortieth part (2027-01-02): the old flag's inference, and what only it filled in

Item 1 of the thirty-ninth part's "left" list: it was measured this time.
**324 functions and 36 fields are gone, and `elab_owned.c` is 5,284
lines, from 15,911.** The compiler's output for the same 4,888 programs
is byte for byte what `main`'s is.

**Measured first.** A coverage build of the compiler
(`--coverage -O0`, no sanitizers) compiled 6,094 programs: every
fixture, the error fixtures included, and the 880 probes under this
flag. On `main`, 324 of the 550 functions in `elab_owned.c` were never
entered, and 6,511 of its 9,112 lines of code never ran.

Coverage is evidence and not proof, so **nothing was deleted because
coverage said so.** It said where to look. Each deletion below has a
reason that does not depend on which programs were compiled.

1. **The old flag's per-function inference never runs.**
   `owned_vec_infer_masks` was called at the end of every `defn`: 3,349,195
   calls over the 6,094 programs. Its first line reads the switch, and it
   returned there every time. That is not luck. The switch is on in two
   places only: after this pass has run, and inside the `osig_*` entry
   points, which elaborate a call they built and never a `defn`. The
   function is deleted with everything only it reached.
2. **34 fields then had no writer** (the masks that inference filled in:
   `owned_vec_nonretain_mask`, `owned_returns_fresh_fn`,
   `owned_dsum_own_param_mask` and 31 others). Folded as in the
   thirty-ninth part: each read becomes its constant, and the script
   carries the constants through.
3. **The deferred R1 check was always empty.** `ov_r1_defer` put a call
   on a list only when `g_ov_r1_elab` was set, and nothing set it. So
   `elab_owned_resolve_deferred_reads` walked an empty list on every
   compile. Both are deleted, with the list.
4. **Ten file-level variables were read and never written**
   (`g_ov_fresh_params`, `g_ov_note_mode`, `g_ov_pl_bit` and seven
   others). Each is its zero; folded the same way. Five more were
   written and never read, and are deleted.
5. **A closed group the linker could not see.** The thirty-ninth part
   asked the linker which functions nothing reaches. `tur` is linked
   with `-rdynamic`, so every exported function is a root to the
   linker, called or not. `owned_vec_init_is_fresh` was exported,
   nothing in the tree calls it, and **143 functions (4,331 lines) were
   named only by it and by each other**: the old flag's walk over a
   function body (`ov_ok`, `ov_scope_walk`, `ov_fresh`, `ov_csum_fresh`
   and the rest). A script now computes this directly: the largest set
   of functions that only members of the set name. Coverage agrees for
   all 143: none was entered.
6. **By hand:** `elab_owned_param_lent_dsum` could only return false (it
   returned early for an inline-C callee, and what it then called was
   true only for one). Its two call sites are folded, one of them in
   the emitter's own pass (`emit_core.c`).

| | Before | After |
| --- | --- | --- |
| `elab_owned.c` | 15,911 lines, 547 functions | 5,284 lines, 223 functions |
| `owned_*` fields in `expr.h` and `elab_internal.h` | 50 | 14 |
| types and macros in `elab_owned.c` (`Ov*`, `OV_*`) | 68 | 24 |
| file-level variables in `elab_owned.c` | 53 | 13 |
| the seven files touched | | 10,839 lines deleted, 4 added |
| lines that name `g_opt_owned_containers` | 80 | 78 |

**A bug in the thirty-ninth part's script, found after that change
merged.** The script that folds constants deleted a dead
`if (false) S;` even where it was the whole body of a loop or an `if`
with no braces. The next statement then became the body, and C compiles
that without a word. This round hit it twice; one was caught only
because gcc's fall-through warning happened to fire. A second bug
deleted the last line of a condition split over two lines.

Both are fixed, and **the merged change (#1559) was audited for both**:

| Audit | Checked in #1559 | Flagged | Result |
| --- | --- | --- | --- |
| the body of every `for`/`while`/`if`/`else`/`do` with no braces, before and after | 10,460 | 18 | each read: an intended fold |
| the line after every line that ends in an operator, before and after | 7,113 | 13 | each read: an intended fold |

So #1559 has neither. The same two audits were run on this round's
change: 4,020 headers and 2,546 continued lines, 1 flagged, which is the
hand edit in item 6.

**What is left of the old flag:**

1. **Ten functions no program entered, 106 lines.**
   `elab_owned_type_is_fsum`, `elab_owned_type_is_vcsum`,
   `ov_cstruct_owner_field`, `ov_glued_sum_one_box`,
   `ov_reaches_sum_closure_d`, `ov_reaches_sum_closure_t`,
   `ov_struct_has_container`, `owned_csum_exit_cstruct_leaf`,
   `owned_csum_exit_def` and `owned_csum_exit_desc`. Live code calls
   each one, on a condition none of the 6,094 programs made true. That
   is not a proof, so they stay.
2. **Code that runs and whose answer nothing uses.** Still not measured.
   Coverage says a function was entered; it does not say the result
   mattered. 213 functions are entered. Which of them this pass needs is
   a question for reading, function by function.
   One case is known, as before: `ov_csum_free_named` can still build a
   call to `tur-owned-place-replace`, and the table that call counts in
   is still in the runtime (`stdlib/vec.tur`).
3. **The switch itself** (`g_opt_owned_containers`, 78 lines).
   `elab_owned_struct_owns_containers` reads it and was called 87 times
   over the 6,094 programs, each time with it off. That is a small
   sample and it has callers where the switch can be on, so it stays.
4. **`elab_owned.c` is still the wrong home** for what this pass uses of
   it. At 5,284 lines it is now small enough to move.
5. The error codes `TUR-E0719`, `TUR-E0720` and `TUR-E0722`, when nothing
   reports them. Unchanged.
6. **Comments that name something deleted.** 32 lines in the source
   name a function, field or variable this round deleted. The counts
   from the two parts before (48 and 31) were not taken again; many of
   those comments went with the code around them.
7. Not the old flag's, found by the script in item 5 and left alone:
   four exported functions in the emitter that nothing calls
   (`emit_ovf_live`, `emit_reresolved_receiver_is_by_ptr`,
   `static_init_count`, `sym_codegen_count`).

**Two things the comparison rests on**, as in the thirty-ninth part: a
field or variable nothing writes is zero (true of a file-level variable
by the language; true of a field when its struct is zeroed where it is
made), and the 4,888 programs are compiled, not run. The suites below
run them.

**Measured, on the final build.**

| Check | Result |
| --- | --- |
| C, diagnostics and exit code for 4,888 programs, against `main`'s | 4,888 the same, 0 differ |
| `tests/run.sh` | 5342 passed, 0 failed |
| `tests/run-flags.sh` | 233 passed, 0 failed |
| `tests/run-leak-check.sh` | 781 passed, 0 failed, 36 known-open (as before) |
| `tests/run-turi.sh` | 3875 passed, 0 failed, 1398 skipped of 5273 |
| `tests/run-jit.sh`, the fixtures named `owned*`, `mut-*`, `sum-local*`, `thread-local*` | 324 passed, 0 failed |
| `owned-probes.sh`, 880 probes | 880 as their headers say, 0 not; leak table 48 rows, in step |

Not run: the forced-on suite (`owned-suite.sh`), as before.

### Step 8, forty-first part (2027-01-02): what the deletions left lying

Items 5 and 6 of the fortieth part's "left" list, one more field nothing
sets, and the open reports' headers. Small: 732 lines deleted and 104
added over 18 source files. The compiler's output for the 4,888 programs
is unchanged again.

1. **A marker nothing sets.** `owned_container_drop` marked a scope-exit
   drop as the old flag's. Its one setter was in the group the fortieth
   part deleted; what was left was a copy of the field in the
   continuation-passing pass, which the fortieth part's "has a writer"
   check counted as a writer. It is not one. Eleven places still tested
   the marker: the tail-call grammar (`tco_strip_owned_drops`, which
   could strip nothing), the continuation pass, the escape walk, the
   early-`return` exits of all three back ends
   (`drop_glue_handed_by_return`, always false). All folded. The same
   check, done properly this time (a write that is not a copy of the
   field itself), found `return_.owned_hands` in the same state, and
   four fields nothing read: `owned_lambda_param`, `own_moved_seq`,
   `rarg_active`, `ovf_live`.
2. **Comments.** 84 comment lines in 11 files named a function, field,
   variable, type or macro that no code has any more. Each is fixed or
   deleted; 361 comment lines went, most of them whole sections of
   `elab_owned.c` on rules no code applies (R2's borrow rules, the
   "place" rewrite of a `set!`). A script lists such lines and now
   lists none. Checked separately: with comments and whitespace removed,
   the eleven files are the same text as before.
3. **Error codes.** Nothing reports `TUR-E0719` or `TUR-E0720`. Their
   `tur explain` text said "under --enable=owned-containers ..." as if
   the flag existed. Both are marked retired, as `TUR-E0722` already
   was: the number stays reserved and the text says what replaced it.
4. **The open reports.** 16 reports carried a header that quoted a
   measurement in three columns, one of them the removed flag's. Each
   was measured again (`tools/spike/owned-reports.sh`, 185 programs, no
   flag and `owned-sig`) and its header rewritten from the result. All
   16 stay open.

**Checked along the way, because the tail-call code said it mattered:**
the deleted `tco_strip_owned_drops` existed so that a container's drop
would not turn a self tail call into real recursion. Since the
thirty-ninth part at the latest nothing could set the marker, so it
stripped nothing. A loop of 3,000,000 self tail
calls with a fresh `Vec` local in each turn runs to the end under
`owned-sig` on the default stack, so the loop is still a loop.

**What is left of the old flag:**

1. **Ten functions no program entered** (106 lines), as in the fortieth
   part. Not proved dead.
2. **Code that runs and whose answer nothing uses.** Still not measured.
   The runtime's place table (`stdlib/vec.tur`, `tur-owned-place-op`) is
   in this group and is not dead: the containers' own element drops go
   through it. What changed is that every place id the compiler passes
   is now 0. Making that a plain drop changes the emitted C, so it is a
   change of its own and not a deletion.
3. ~~Two names.~~ **Renamed the same day, on the owner's word:** the
   file `elab_owned.c` is `elab_ownsig_drops.c` (the types this flag
   frees and the free calls it builds), and the switch
   `g_opt_owned_containers` is `g_ownsig_drops_active` (it was never an
   option once the flag went: the pass sets it when it has run). 78
   lines in 10 source files, the build list, and the one test list that
   names the file (`tests/repr-decision-baseline.txt`). Sections of
   this plan and of `owned-containers-plan.md` written before
   2027-01-02 keep the old names. An open branch that edits the old
   file has to carry its edit over: git follows the rename in a merge,
   but a new use of the old switch name will not compile.
4. **Comments that describe a rule no code applies, without naming
   anything deleted.** The script in item 2 cannot see these. Some
   section banners in `elab_owned.c` are like that ("R1: a `^own`
   argument must be an owner", "R3: an explicit `vec-free` consumes the
   local"). Not counted.
5. The body text of the 16 reports, and comments in 466 fixture inputs,
   still say `--enable=owned-containers` where they tell the history.
6. Not the old flag's: three exported emitter functions nothing calls
   (`emit_reresolved_receiver_is_by_ptr`, `static_init_count`,
   `sym_codegen_count`).

**Measured, on the final build.**

| Check | Result |
| --- | --- |
| C, diagnostics and exit code for 4,888 programs, against `main`'s | 4,888 the same, 0 differ |
| `tests/run.sh` | 5342 passed, 0 failed |
| `tests/run-flags.sh` | 233 passed, 0 failed |
| `tests/run-leak-check.sh` | 781 passed, 0 failed, 36 known-open (as before) |
| `tests/run-turi.sh` | 3875 passed, 0 failed, 1398 skipped of 5273 |
| `tests/run-jit.sh`, the fixtures named `owned*`, `mut-*`, `sum-local*`, `thread-local*` | 324 passed, 0 failed |
| `owned-probes.sh`, 880 probes | 880 as their headers say, 0 not; leak table 48 rows, in step |

Not run: the forced-on suite (`owned-suite.sh`), as before. The
brace-less-body audit could not parse `src/turi/eval.c`; its one change
there is a single hand-edited condition.

After the rename, on that build: the 4,888 programs' output the same
again (0 differ), `tests/run.sh` 5342 passed and 0 failed,
`tests/run-flags.sh` 233 passed and 0 failed,
`tests/check-repr-decision-ratchet.sh` passes. The other checks of the
table were not run again for it.

### Step 8, forty-second part (2027-01-02): twenty new seeds, and the one build failure they found

The project owner asked for the seeds again. Seeds 266 to 285, which no
build had run, 6,000 programs, on the build of the forty-first part
after its rename.

| Verdict | Programs |
| --- | --- |
| refused (`TUR-E0724`) | 3,821 |
| leak, warned | 1,073 |
| not built by the compiler with no flag either | 625 |
| clean | 437 |
| clean, and warned | 33 |
| silent leak no larger than with no flag, a NOTE | 10 (24 to 48 B each; 408 to 2,400 B with no flag) |
| `UNSOUND`, `WRONG`, `TIMEOUT`, a silent leak with none or less with no flag | 0 |
| `BUILD`: builds with no flag, not with it | **1** (seed 280 program 172) |

**The build failure.** A join of two lambdas called in place, in a
function that performs, where one lambda captures a local `Vec` (and so
takes it) and the other captures nothing:

```turmeric
(let [z (perform (Ask 9))]
  (let [v (mk 3)]
    (println ((if (> z k) (fn [x : int] : int (+ x (vec-len v)))
                (fn [x : int] : int (+ x 1)))
               5))))
```

On the arm whose lambda does not take `v`, the pass frees `v`, and it
carried the arm's value past the free in a hidden local,
`(let [r (fn->fat f)] (do <free v> r))`. The effect backend lowers no
local bound to a function value, so the function left that backend and
its `perform` had no lowering: "this effect operation has no lowering
here". The same cause as seed 155 program 297 in the twenty-eighth part,
whose fix covered a function-valued local and not a function's box. It
is not new with the removal: the compilers saved on 2026-12-26 and
2026-12-27 fail on it the same way.

**Fixed.** The box of a named function, or of a lambda that captures
nothing, reads no value when it is built, so it is the same built after
the frees: the pass now writes `(do <free v> (fn->fat f))`
(`fn_ref_after_ok`, in `run_after`). `TUR_OSIG_NO_FN_REF_AFTER=1` brings
the error back. Probe `n849` (both forms: a lambda that captures
nothing, and a named function): clean with the flag, 48 B with none.

The emitted C of 26 of the 4,888 programs moves (6 fixtures, 20 probes),
each the same way: the free comes before the box, and the carrying local
is gone. No exit code and no diagnostic changes.

**Measured, on the build with the fix.**

| Check | Result |
| --- | --- |
| The same 20 seeds again, 6,000 programs | no FAIL line; every seed's verdict counts as on the run before, but seed 280's: `BUILD` 1 to 0, clean 21 to 22. Every NOTE line the same |
| C, diagnostics and exit code for 4,888 programs, against the build before | 26 differ, in their C only, as described above |
| `tests/run.sh` | 5342 passed, 0 failed |
| `tests/run-flags.sh` | 233 passed, 0 failed |
| `owned-probes.sh`, 881 probes | 881 as their headers say, 0 not; leak table 48 rows, in step |
| `tests/run-leak-check.sh` | 781 passed, 0 failed, 36 known-open (as before) |

Not run for this change: `tests/run-turi.sh` (the pass does not run in
the interpreter), the JIT suite, the forced-on suite.

The 10 silent leaks no larger than with no flag are not cut down (leaks
in generated programs are a separate thread of work, by the owner's
decision of 2027-01-01); seed and program: 269/18, 270/147, 270/286, 271/193,
272/106, 274/243, 275/197, 277/240, 278/28, 283/56. Print one with
`python3 tools/spike/owned-fuzz.py --print SEED IDX`.

### Roadmap

Four stages. Each has a bar, so that "releasable" means something that can
be checked.

**R0. Shipped behind the flag: on `main` since 2026-12-27 (PR #1552).** An
experiment needs only that the default build is unaffected. With the flag off the suite is 5,276
passed, 0 failed (run 59's tree). The `EXPERIMENTS[]` row says prototype,
introduced 0.74.0, `expires_at` 0.76.0 (advisory); VERSION is 0.73.1.

**R1. Opt-in beta: the project owner decided it met on 2027-01-01;
hours later 17 programs were found that the pass accepted and that read
freed memory, which that decision did not know of; they are refused now
(thirty-sixth part, above). Whether R1 stands is the owner's to say
again.** Nothing known reads freed memory. Nothing is proved, and the 17
were found by running a corpus that had never been run, so "none known"
is worth what the corpora are worth. Open and tracked: rewrite pairs for 22
refusal messages; the 48 silent leaks no larger than with no flag; the 9
wrong warnings and `n832`. The bar: a user who turns the flag on gets a
correct program, a refusal that says what to change, or a leak with a
warning. Never a wrong answer and never a silent leak of the pass's own.
This line read "not met" until 2027-01-01, when the generator's bar was
removed (below): that bar was the one condition that was failing. Of the
rows below, "a refusal says what to change" is met for 26 of the 48
messages (764 of 851 known refusals); every other row is met or has
nothing known open, and none is proved.

**Leaks in generated programs are a separate thread of work, decided by
the project owner on 2027-01-01: not now, and not on this track.** What
the generator has found and nobody has fixed stays tracked where it is:
the 48 silent leaks no larger than with no flag
([owned-sig-silent-leaks](../reported/owned-sig-silent-leaks.md)), and
the 9 wrong warnings and `n832`
([report](../reported/owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md)).
This track goes on to R2.

**What counts as the pass's own, decided by the project owner on
2026-12-27:** a leak with nothing said that is no larger than the same
program's with no flag does not block R1. Every such leak is tracked in
[owned-sig-silent-leaks](../reported/owned-sig-silent-leaks.md): 48 probe
programs, of which 27 leak the same as with no flag, 20 less and 1 has no
flag-off number (46 before the thirty-fourth part, which added two the
generator found; 49 before "Step 8, twenty-seventh part", which freed six
and added two; 45 before the twenty-eighth, which freed `n733`; 44 before
the thirty-second, which found two of the base compiler's). One leaked more and blocked R1, `n661`; its build warns
since "Step 8, twenty-fifth part" (`TUR-W0733`), so it is a leak with a
warning and no longer blocks. `bash tools/spike/owned-leak-table.sh`
measures all 177 leaking probes with the flag and without; its `--check` (run by the chain's
`probes` step) fails when a leaking probe says neither which warning its
build gives nor has a row in the list.

**The generator's bar is removed from R1, decided by the project owner
on 2027-01-01.** R1 had a condition that a fixed number of generator
seeds that no build had run before (20 seeds, 6,000 programs) pass with
no failure on the final build, and that the run be made again after every
change to the pass. That condition is gone. No count of clean seeds, and
no count of clean runs of any kind, is part of R1. The generator stays a
tool for finding shapes; what it finds is fixed or tracked as before.
The runs recorded in this plan are its history and are not a bar.

| Part of the bar | Where it stands |
| --- | --- |
| no wrong answer | none of the pass's known since run 59: 420 probes compare their output with the flag-off build's, the suite has no new wrong answer, 20,100 generated programs have none of the pass's. Fifteen of those programs print a wrong answer or crash with the flag on because the base compiler does (four open reports). Not proved: what is order-free is decided by form |
| no use of freed memory | **none known since the thirty-sixth part; not proved.** On 2027-01-01 the 178 error fixtures of `owned-containers` were run under this flag for the first time: 17 built and read freed memory ([report](../archive/owned-sig-accepts-programs-that-read-freed-memory.md)). All 17 are refused now, with the shapes found by varying them (`n833` to `n846`); `tools/spike/owned-old-errors.sh` exits 1 if one comes back. The first cut of the fix itself made one refused program read freed memory, which the forced-on suite caught and the next commit fixed. The seed bar this row also carried was removed from R1 on 2027-01-01 (above). The record of the generator's runs: Step 8's thirty-fourth part ran 20 new seeds (246 to 265), 6,000 programs, on the build of its four rules: no use of freed memory, no wrong answer, no build failure and no timeout with the flag; two FAIL lines, each a silent 24 B leak in a program whose flag-off build reads freed memory, both cut down, both smaller than with no flag, both tracked (`n827`, `n828`). Step 8's twenty-eighth part ran four batches of 20 new seeds, 6,000 programs each: the first and the third each found a use of freed memory the pass accepted (holes 37 and 38, both older than that part, both closed: `n757`, `n763`), the second found none, and the fourth, on the final build, found none. Earlier: the generator's bar was met once (run 63) and was not met on the build of the twenty-seventh part as written: step 8's twenty-sixth part ran 20 new seeds, 6,000 programs, with no use of freed memory and no wrong answer of the pass's, and two FAIL lines for a silent 24 B leak whose flag-off build reads freed memory (cut down: no larger than with no flag; **decided 2026-12-28: they do not block, and are tracked**). Step 8's twenty-seventh part freed one of the two and ran 20 more seeds, 6,000 programs: no use of freed memory, no wrong answer and no silent-leak FAIL; one FAIL line, a program that does not build with the flag (the row below). Run 63: 0 in 8,100 generated programs on one build, 6,000 of them from 20 seeds nothing had run before; 0 in 333 owned programs and 576 probes; in the suite under ASan, of 3 reports at run 63, 2 are not the pass's and 1 was the flag's (`inline-c-tur-ret-heap-result`, inline C that returns a map it still holds: right with no flag; this row said "not the pass's" until step 7), **closed by hole 35**: the fixture passes with the flag forced on. The generator and the matrices write no inline C, so their counts say nothing about it; 0 that the flag causes in the 2,052 programs of run 62's matrices. It is not proved: each of the first two runs of 6,000 found one (holes 32 and 34, closed), hole 34 was only half closed until run 62, and until 2027-01-01 every change to the pass needed the run again |
| a program that builds without the flag builds with it, or is refused | **no shape known that fails; not proven** (step 8, twenty-eighth part: the shape the twenty-seventh part left is fixed, [owned-sig-match-of-lambdas-in-performing-fn-stops-building](../archive/owned-sig-match-of-lambdas-in-performing-fn-stops-building.md), and so is a second site of the same cause that 6,000 new programs found, `n761`; then 0 BUILD lines in 12,000 generated programs, 6,000 of them new, and 0 build failures in the forced-on suite. The cause is a hidden local bound to a function value in a function the continuation-passing backend lowers; a third site would fail the same way). Before that (step 8, third part): the one shape that failed with the effect backend's error is a refusal with a rewrite. 0 build failures in the 4,950 ordinary fixtures, the 547 of the leak gate, the 333 owned programs and 8,400 generated programs. The pass cannot ask the effect backend in advance, so another free that takes a function out of what that backend lowers would fail the same way |
| every leak of the pass's own warns | **met on the leak gate's fixtures, not proven** (step 8, third to eighteenth parts): of 526 fixtures the gate holds leak-free, none leaks with the flag (29, 10 of them with none, when first measured). **The count of "with no warning" is per file**: a leaking program with any ownership warning in it counts as warned, and the last fixture to leak with the flag only was a silent leak counted as warned for that reason (twelfth part); since that part `owned-leak-sites.py` checks, by function, that a leaked allocation came through a function with a warning: read one by one (thirteenth part), 1 of the gate's 2 warned leaks and 1 of the 17 leaking owned programs have a leak no warning is for, each the same with no flag (a lambda a call returned, captured by a second local lambda; an unnamed temporary handed to a generic's copy). Known and open against this row, each leaking with nothing said: a struct with a function field beside a boxed sum of lambdas, where the base compiler frees nothing of it (`n637`, six shapes); a `^mut` local lambda assigned in a handler clause's body (probe `n617`; outside a clause it is freed since the tenth part); a `^mut` local of a one-constructor `defdata` with unnamed fields (`n623`) and such a value inside another (`n624`); the box an `Option` keeps a struct in, when the `Option` is captured by a lambda, nested, a struct's field, or handed back by a function that performs (`n644`; in other shapes it was the base compiler's leak and is fixed, thirteenth part); a lambda a call made, written as an argument, where the fifteenth part does not bind it (`n655`, five shapes; where the callee only calls it, `n650`, it is freed since that part, and the closures of a chained call on a curried function, main's report `curried-call-chain-intermediate-closures-leak`, since the fourteenth); a lambda a generic callee hands back through a generator (`n657`'s second half); a `^fat` parameter handed back as a bare pointer (`n659`); a lambda handed back by a performing function under a handler that resumes twice (`n651`); a `^mut` local that holds a sum of two lambdas (`n652`, generator seed 101's two); a partial application a later lambda captured (main's `kept-partial-application-env-captured-by-lambda-leaks`); 2 of generator seed 96's programs, 1 of seed 97's, 1 of seed 98's, 2 of seed 99's, 2 of seed 100's, 4 of seed 102's, 2 of seed 104's and 1 of seed 105's. Each leaks as much or more with no flag. **Outside the gate that is measured now and not yet so**: `owned-leak-compare.sh` compares the two over the whole suite ("Step 8, seventeenth and eighteenth parts"); of 3,659 fixtures 4 leaked more with the flag than with none, 1 does now (`mut-container-sum-captured-by-lambda`, 128 B more, with a warning), and one shape that is not a fixture does with nothing said (`n661`: a returned lambda typed as a bare pointer, 2,880 B against 1,440 B). The other way round, on the gate's fixtures: 4 that do not leak are warned that they do (33 until the twenty-ninth part, 23 until the thirtieth, 10 until the thirty-first, 8 until the thirty-second), and all 4 are warned of a value a global keeps to the end, which is true of it, so no fixture of the gate is left warned about a value that is freed; outside the gate the thirty-fourth part fixed three, found two of the listed ones true, and pinned all of them as probes, and the thirty-fifth part read the 33 of 6,000 new generated programs that run leak-free and are warned: 9 of their 63 warnings are wrong and open, 8 on a `match` arm that can never run (`n830`, `n831`) and 1 that says a global leaks if a continuation is not resumed (`n829`); [report](../reported/owned-sig-adds-leaks-and-wrong-warnings-on-leak-checked-fixtures.md)). Before that measurement this row read: **met for the owned programs, not met for function values** (run 64): 0 of the 17 leaking owned programs has no warning (2 before), and the score now counts it (SILENT). In run 62's matrices 228 of the 673 leaking programs have no warning (655 before); 223 of those leak no more than the flag-off build, 5 are the pass's own (a function-typed parameter a lambda that left had captured). Named and open: the five classes under "Run 64", `n529`, `n542`. A new warning can be wrong: none is on 961 clean matrix programs, 208 clean owned programs and the probes; four were on the way there, one of which only the generator caught ("Run 64") |
| a refusal says what to change | **met for the common reasons, in part for the rest** (step 7): all 48 messages print a help line and name a `tur explain TUR-E0724 <topic>` entry; 26 messages, which are 764 of the 851 refusals in the known refused programs, have a refused program and a rewrite that is tested clean; 22 share their topic's entry with no pair of their own, 8 of them with no program known that triggers them. Hole 35 added two messages, each with a tested pair, and step 8's first part one, which took over the `tail` pair: 51 messages, 28 with a pair of their own. **Step 8, twenty-sixth part: 52 messages, 50 with a tested pair of their own**; Docs lint fails when a message has none and names the two that do not, for which no program that prints them has been found |
| compile time is bounded | **met for every shape found, not proven** (step 6): the three nestings of finding 4 take under 0.5 s at depth 16; one shape constructed to defeat the fix doubles per level (2.5 s at depth 12), and nothing in the fixtures, probes or matrices has it |
| what is not checked is written for users | **met** (step 7): `docs/guides/owned-sig-guide.md`, "What it does not check" and "How far to trust it" |

**R2. One ownership flag (item 9). Decided 2026-12-23: this flag
replaces `owned-containers`. The flag and its fixtures went on 2027-01-01
(thirty-seventh part, above); its hooks into the elaborator the same day
(thirty-eighth part), what only they filled in after that
(thirty-ninth part), and its per-function inference on 2027-01-02
(fortieth part); what is left of its code is listed in the forty-first
part.** 212 clean, 17 leak, 104 refused of 333 (208 and 108 until step 8),
against `owned-containers`' 304 clean, 29 leak and no refusals on the same
programs. Parity by adding rules is not the goal and cannot be: 74 of the
108 are refusals by design, and the other 34 are the whole of what rules
can move (26 checker limits, 8 in the library). On the ordinary suite, 36
of the 94 are rightly refused, 9 come from the library, 46 are checker
limits, 2 are hole 27's and 1 is not understood. Against that,
`owned-containers` reads freed memory on 15 small programs that run
correctly without it, and this flag on none that is known. What is left
of R2 is work: settle the 19 reports under this flag (item 9, step 4),
port or retire the 74 (item 7), and, once R1 is met, move the 23 shared
helpers out of `elab_owned.c` and delete the rest with its
`EXPERIMENTS[]` row.

**R3. On by default: far.** 94 of 4,943 ordinary fixtures (1.9%) are
refused with the flag forced on. Default-on needs that near zero, or a
migration guide for a breaking change, and the library under the checker
(item 5).

### Order of work

Soundness first, then what makes the checks trustworthy, then the rest of
R1. Parity work (items 2 to 6) waits for the decision in step 5.

1. **Fix hole 30** (item 10). **Done, run 59.**
2. **Give every probe a `;; prints:` line** (item 11). **Done, run 59**: all
   but two (426 of 428 at run 63).
3. **Run the generator by the hour, and teach it runs 44 to 58** (item 12).
   Three seeds were never enough: the fourth found a hole. The bar was a
   fixed number of seeds with no failure, after its vocabulary has the
   shapes of finding 7. **The bar was removed from R1 on 2027-01-01 (see
   R1); what follows is the record of it.** **The vocabulary is done (run 60); the bar was
   met on the fourth run (run 63).** The first two runs of 20 seeds,
   12,000 programs, found holes 32, 33 and 34 and left one unwarned leak
   standing. Run 62 tested the seam all three holes came through with the
   matrices instead of a list of sites, closed the rest of hole 34 and the
   standing leak, and narrowed the limit behind them; the third run then
   stopped at 7 seeds on a build failure that change caused. Run 63 fixed
   it, and 20 seeds no build had run before passed with no failure. What
   is left of this step, none of it blocking the next: the generator does
   not write the matrices' shapes (a lambda captured by a lambda, a lambda
   moved into a local struct) or a function-valued `match` whose arm is a
   lambda that captures, which is how the open build failure of run 63
   stays outside it; and the matrices are run by hand, not by CI.
4. **Warn where an owner is given up** (item 13). **Done for what the
   pass can name, run 64** (TUR-W0731): the either-owner shape, both
   forms; the `given` locals; the `no-glue` locals that are not `^mut`.
   The score checks "every leak warns" now (SILENT 0 of 17). Finding 12
   was warned in run 60 and `n530` fixed there. **Not done**: the five
   classes of "Run 64" (228 of 673 leaking matrix programs), `n529` and
   `n542`. Three of the five need the pass to know more than it does (who
   frees a lambda the base compiler is left with; whether a callee frees a
   function value it is handed), so they belong with function types
   (item 4), not with another round of warnings.
5. **Measure both flags on the same footing and decide** (item 9, steps 1
   to 3): one score and one suite run of `owned-containers`, and the 108
   refusals read one by one into "rightly refused", "library" and "checker
   limit". **Done 2026-12-23 ("Step 5"): measured, read, and decided
   by the project owner: this flag replaces `owned-containers`.** It says what items 2 to 6 are worth
   on the owned programs: nested places (item 6) 10, the library (item 5)
   8, function types (item 4) 7, and three shapes with no item yet, a
   self tail call's argument (4), the drop flag (4) and a path that ends
   in `panic` (1). The structural free (item 2) moves none of the 108.
6. **Bound the speculative walks** (item 14). **Done 2026-12-24 ("Step
   6")** for the three shapes of finding 4, with no verdict changed on
   8,171 programs. One constructed shape still doubles per level.
7. **One `tur explain` entry per refusal reason, and a user guide** (items
   15 and 16). Writing, no new rule. **Done 2026-12-24 ("Step 7")**: a
   help line on every refusal, 12 topic entries, 26 messages with a
   tested rewrite of their own, the guide. Left: pairs for the other 22
   messages. The inline-C result the flag freed under its holder, found
   here, is closed ("Hole 35").
8. Then, since step 5's decision is to replace: the 19 reports settled
   under this flag (item 9, step 4); the self tail call's argument
   (**done 2026-12-24, "Step 8, first part"**: 3 of its 4 programs are
   clean, the fourth has a message that says what to change) and the
   path that ends in `panic` (**done 2026-12-24, "Step 8, second
   part"**: its 1 program is clean). The reports are measured
   (**"Step 8, third part"**: none is closed by the flag; each has a
   status line), and that measurement found leaks the flag adds to
   ordinary programs. The 10 that leaked with no warning are fixed or
   warned (fourth and fifth parts), and a struct of lambdas kept across
   a `perform` under a handler that resumes twice is freed again (sixth
   part), and a lambda called by name while the struct that took it
   still holds it is no second holder (seventh part), and the holders
   of a lambda that has more than one are counted (**done 2026-12-25,
   "Step 8, eighth part"**: 3 of the 9 fixtures that leaked with the
   flag only are clean; the shapes it cannot count keep the mark and
   TUR-W0726), and the lambda a factory returns owns the function
   parameter it captured (**done 2026-12-25, "Step 8, ninth part"**: 3
   of the 6 are clean), and a `^mut` local that holds a lambda frees it
   when it is assigned (**done 2026-12-25, "Step 8, tenth part"**: the
   silent leak `n605` pinned is gone; the leak gate does not move), and
   a one-constructor `defdata` with unnamed fields is freed and the
   lambda a factory returns owns a struct of function fields it
   captured (**done 2026-12-25, "Step 8, eleventh part"**: 2 of the 3
   fixtures that leaked with the flag only are clean), and a struct's
   boxed sum of lambdas is left to the base compiler's free (**done
   2026-12-25, "Step 8, twelfth part"**: the last of them is clean; it
   was a silent leak, not a warned one), and the closures a chained
   call on a curried function makes, which main left for this work,
   are freed (**done 2026-12-26, "Step 8, fourteenth part"**: clean
   with the flag; main's report stays open for the compiler with no
   flag), and a lambda a call made, written as an argument of a callee
   that only calls it, is bound and freed (**done 2026-12-26, "Step 8,
   fifteenth and sixteenth parts"**: `n650` and the third shape of
   main's report are clean; the first push of it read freed memory in
   five fixtures), and leaked bytes are compared, flag on against flag
   off, over the whole suite, and three of the four fixtures that
   leaked more with the flag do not (**done 2026-12-26, "Step 8,
   seventeenth and eighteenth parts"**: the first push of it read
   freed memory too, through a hole the sixteenth part still had), and
   the generator has a typeclass method and `^fat` parameters, and
   writing them found two more uses of freed memory, both closed by
   giving the value up (**done 2026-12-26, "Step 8, nineteenth and
   twentieth parts"**: ten new probes leak where they read freed
   memory; `owned-maps-local-dropped-kept` moved from clean to a
   warned leak). So the order from here is:
   **what still leaks more with the flag than with none**: the
   returned lambda typed as a bare pointer (`n661`: 2,880 B against
   1,440 B; **warned since 2026-12-27, "Step 8, twenty-fifth part"**) and `mut-container-sum-captured-by-lambda` (128 B,
   warned: a captured `^mut` cell that holds a sum with a container
   owns nothing yet); **a bare pointer the pass can follow as a view**,
   which would take `owned-maps-local-dropped-kept` back to clean and
   free what `n666` to `n671` give up, and a `ptr<void>` in the
   generator, which has none; then
   **the rest of function types (item 4)**: where the fifteenth part
   does not bind the argument (`n655`), `n657`'s second half and
   `n659`, a lambda made inside another that leaves, the four lambdas
   given up with nothing said (`n662` to `n665`), and the unnamed
   temporary
   `owned-leak-sites.py` found in `owned-hkt-generic-calls-generic`
   (not re-checked since); the other
   silent leaks the probes pin (`n617`, `n624`, `n637`, `n644`,
   `n651`; `n623` and `n652` are freed since the twenty-third part;
   `n634` and `n542` were the base compiler's and are
   fixed, **"Step 8, thirteenth part"**); the other leak
   `owned-leak-sites.py` found that no warning is for (`fac` in
   `async-captured-spawn-box-kept`) and main's kept partial
   application, and that check on the probes; what a
   counted lambda captured; and the wrong warnings (33; 23 since "Step
   8, twenty-ninth part", which settled the ones on a lambda the base
   compiler frees, `n632` among them; 10 since "Step 8, thirtieth
   part"; 8 since "Step 8, thirty-first part"; 4 since "Step 8,
   thirty-second part", all true of a value a global holds, with three
   wrong shapes outside the gate left, and a fourth, `n797`, since
   "Step 8, thirty-third part", which fixed the two shapes that leaked
   more with the flag than with none and were warned; "Step 8,
   thirty-fourth part" fixed `n797` and one of the three, measured the
   other two again and found them true, and found and fixed one more,
   `n819`); then the
   library's getters (item 5), nested places (item 6), the drop flag,
   and the ports (item 7).

Not on the list: the base compiler's bug
[mut-global-fn-passed-to-fn-param-read-at-call](../reported/mut-global-fn-passed-to-fn-param-read-at-call.md)
(a wrong answer with no flag) is open and was part of the beta list at run
40. It is not this pass's, and it should be fixed whatever is decided here.

So should the seven the generator and the matrices have found or met again
in the base compiler, all open, all with no flag. A program the pass
accepts shows five of them with the flag on too:

| Report | What | With the flag |
| --- | --- | --- |
| [if-with-generic-call-branch-yields-none](../archive/if-with-generic-call-branch-yields-none.md) (fixed 2026-12-27, twenty-sixth part) | `(if c (ident (Some v)) (Some w))` was `None` | the same wrong answer |
| [fresh-closure-argument-runs-before-earlier-arguments](../reported/fresh-closure-argument-runs-before-earlier-arguments.md) | a call that makes a lambda runs before the arguments written before it | the same wrong answer |
| [field-argument-read-after-later-argument-assigns-it](../reported/field-argument-read-after-later-argument-assigns-it.md) | a container field handed over is read after a later argument assigns it | refused, or the same wrong answer where the global is kept |
| [mut-fn-local-assigned-beside-perform-called-through-its-cell](../reported/mut-fn-local-assigned-beside-perform-called-through-its-cell.md) | a segmentation fault: a `^mut` function-valued local assigned in a branch that performs | the same crash |
| [let-bound-captureless-lambda-calling-global-fn-value-passed-as-bare-pointer](../reported/let-bound-captureless-lambda-calling-global-fn-value-passed-as-bare-pointer.md) | a segmentation fault: a let-bound lambda that captures nothing and calls a global function value, passed by name (run 62) | the same crash |
| [match-payload-lambda-captured-by-lambda-freed-twice](../reported/match-payload-lambda-captured-by-lambda-freed-twice.md) | a heap-use-after-free | **gone with the flag** since run 61 (hole 33's rule) |
| [mut-struct-with-lambda-through-generic-call-freed-twice](../reported/mut-struct-with-lambda-through-generic-call-freed-twice.md) | a heap-use-after-free | **gone with the flag** since run 61 for `ident` (hole 34's rule) and since run 62 for `pick` (the pass frees the struct itself); without a `perform` it already was |

The first five are a wrong answer or a crash that a user of the flag still
gets. They are the base compiler's to fix; R1's "no wrong answer" is about
the pass, and says so.

Two more since (2026-12-25 and 2026-12-26, generator seeds 95, 104 and
105), both the same with the flag:
[if-arm-generic-call-at-option-of-vec-unwraps-the-other-arm](../reported/if-arm-generic-call-at-option-of-vec-unwraps-the-other-arm.md)
(a wrong answer) and
[fn-join-of-thin-fn-local-and-fat-arm-jumps-into-the-box](../reported/fn-join-of-thin-fn-local-and-fat-arm-jumps-into-the-box.md)
(a segmentation fault; fixed for one of its two shapes). And one met
by hand the same day:
[fn-param-returned-as-bare-pointer](../reported/fn-param-returned-as-bare-pointer.md)
(C that does not compile, and a segmentation fault behind an unchecked
cast).

### How the leaks came down (history)

At run 58, 17 programs leak and 108 are refused (see "What the numbers
say"). The account below follows the leaks down from 44, the count when it
was written, and its figures are as of each step. Run 37 took the row "a
struct or sum with no free" down for globals: a reassigned global's
lambdas are freed when none of them can be running, which made four
fixtures clean and three leak less (`owned-global-closure-sums` 6104 B to
2504 B). Run 38 did the same for a `set!` of one field of a global struct
(`owned-global-closure-sums` 2504 B to 1304 B, probes `n322` to `n331`),
and run 39 for a global of `(Option S)`, `S` a struct holding a lambda
(`owned-global-closure-struct-sums` 624 B to 584 B, probes `n332` to
`n338`). Run 40 freed a `^thread-local` global's last value at thread exit
by the same free, which made `owned-global-thread-local-closure-sums` and
`owned-global-thread-local-struct-sums` clean and three more leak less
(`-cstruct-sums` 1584 B to 384 B, `-sums` 1616 B to 960 B, `-dropped` 840 B
to 792 B);
what is still kept is in
[owned-sig-global-lambda-shapes-leak](../reported/owned-sig-global-lambda-shapes-leak.md).

In order of what the measurements point at. Leaks first; what the 44 leaking
programs' traces name (a program can have several):

| What is left unfreed | Programs | Places |
| --- | --- | --- |
| an owner given up (stored in a sum with no free, an unchecked call, a lambda that may escape) | 9 | 35 |
| a struct or sum with no free (`(Option (fn ...))`, a struct of one) | 9 | 31 |
| an owner pinned across a `perform` | 7 | 8 |
| a global kept because the program can start a thread | 2 | 3 |
| nothing the trace names | 22 | |

23 of the 44 are `owned-global-*` fixtures. Most of what they leak is the
value a global held when it was reassigned, where the type is one a plain
copy of can be live elsewhere (`(Option Pos)`, a lambda): the existing
implementation frees those by counting, at run time, who is inside a use of
the global. This pass has no counterpart. The decision taken is to keep the
value and warn (`TUR-W0725`, `TUR-W0721`), not to refuse the programs and
not to port the counting. Of the 44 leaking fixtures, 22 now get
`TUR-W0725` and 2 more `TUR-W0721`; of the 23 `owned-global-*` ones, 20
warn, and the three that do not are `^thread-local` globals whose last
value is not freed when the thread ends. Two of the 156 clean fixtures get
the warning as well (a `set!` that happens to leak nothing in that run).
Four of the 44 leak under the existing implementation too (`known-leak`).

Two frees this pointed at, both narrower than the counting. A `set!` of a
sum that boxes a struct of containers now frees the box with the containers
(done, probes `n67`, `n70` to `n76`; it moved no fixture to CLEAN -- two
leak less, `owned-global-cstruct-sums` 19 allocations to 16 and its
`^thread-local` twin 139 to 130). A field store into a global struct now
frees the field's old value when the field has one owner (done, probes
`n77` to `n83`): `owned-global-struct-sum-field` went from LEAK to CLEAN,
which leaves 43, and the two `cstruct-sums` fixtures leak less again (16
allocations to 14, 130 to 112). A third free came from the three fixtures
that leaked without a warning: a `^thread-local` global's last value is
now freed when its thread ends (done, probes `n84` to `n87`), which moved
`owned-global-thread-local-containers`, `-option` and `-struct-option`
from LEAK to CLEAN and leaves 40. The counts in the table and the
paragraph above were taken at 44.

Two leaks in local code, neither about globals, were found by reducing
fixtures the trace named nothing for. A fresh value discarded by an `if`
with one arm (every `when`) was never freed: `owned-discarded-fresh-values`
went from LEAK to CLEAN. A `match` that took the payload out of a `defdata`
of containers left the node behind: `owned-cond-handoff` and
`owned-take-arm-frees-node` went from LEAK to CLEAN. That leaves 37.

The "pinned across a `perform`" row is closed for programs with no
multi-shot construct, which is all seven fixtures in it:
`owned-fresh-field-read-effect-unit`, `owned-return-in-later-init`,
`owned-struct-byval-lend`, `owned-sum-container-closures` and
`owned-take-element-box-freed` went from LEAK to CLEAN (the other two leak
for a second reason). That leaves 32.

A field of a field of a fresh struct, returned, leaked the whole struct:
`owned-part-read-over-rebuild-of-fresh` went from LEAK to CLEAN. That
leaves 31. Of those, 23 have a global that keeps a replaced value and
says so (`TUR-W0725`, `TUR-W0721`; whether that is all such a program
leaks was not checked one by one), 4 carry `known-leak` (they leak under
the existing implementation too; 2 of them are among the 23), and 6 leak
in local code with no warning: `owned-container-in-mut-cell-dropped`,
`owned-lambda-param-view-fresh`, `owned-node-sum-closure-elem`,
`owned-ret-drops` (the box of a `(Result Struct E)` a `match` took the
struct out of), `owned-unwrap-or-non-container` (a generic library
function that cannot free the argument it does not return) and
`owned-vec-push-moves` (a lambda's captured data).

1. (Done: the pass decides when a let-bound lambda's scope frees it, and
   such a lambda only borrows what it captured. The first half alone
   changed no score; the second moved five fixtures from LEAK to CLEAN.)
   What is left of it: lambdas that reach their name some other way than
   a `let` of the lambda itself. (Done, run 34: one taken out of a
   container -- `vec-pop!`, `vec-remove!`, `vec-replace!`, `mutmap-take!`,
   or a function whose value is such a take -- is freed by its new holder.
   `owned-maps-local-dropped-kept` went from LEAK to CLEAN.)
2. A drop built from a type's structure (containers, structs, sums,
   newtypes, by recursion), replacing the shape-by-shape glue borrowed from
   the existing implementation. It frees structs and sums that hold lambdas,
   ends untracked wrapper types, and is what would let this pass stand
   without `elab_owned.c`. **Partly built (run 26):** the slice for
   compositions that hold only containers, used only where no borrowed
   shape claims the type. Not built: lambdas inside, `^heap` and recursive
   types, the element free for a container of such values,
   and replacing the borrowed shapes themselves. Investigated 2026-12-18:
   [owned-sig-structural-drop-investigation](owned-sig-structural-drop-investigation.md).
   In short: the pass reaches about 2,000 of `elab_owned.c`'s 33,800 lines,
   nearly all of it "what does a value of this type own"; four separate
   free-by-type mechanisms exist today, each with its own list of shapes;
   and the risk in one generator is the dozen places where the emitter
   frees on its own. Its proposed first slice is by-value sums and structs
   that hold lambdas (every "no glue" row in the leaking fixtures).
   **That first slice would move less than the investigation says**: both
   fixtures it names as likely to become clean are reassigned globals that
   hold lambdas, which leak with a warning by rule (see "Why programs
   leak"). The slice with fixtures behind it is the other one: compositions
   that hold only containers (`(defdata Mode (Running Game) (Menu int))`,
   `(defdata Scene (Play Game (Vec int)) (Idle))`): one leaking fixture
   whole, and the container-only globals of ten more.
   **What building that slice measured:** `owned-global-cstruct-sums` went
   from LEAK to CLEAN (174 / 27 / 103), and three fixtures that still leak
   for the lambda rule leak less: `owned-global-struct-sums` 12,896 bytes
   to 1,288, `owned-global-thread-local-cstruct-sums` 3,120 to 1,584,
   `owned-global-thread-local-struct-sums` 3,760 to 880. Writing probes for
   it found two leaks in the base compiler, with no flag on. One is fixed
   in the same change: a `return` written in a `let` binding's value
   skipped every enclosing scope's frees
   ([return-in-let-init-skips-scope-frees](../archive/return-in-let-init-skips-scope-frees.md);
   the pass's own rewrite binds a body's value with a `let`, so this was
   every early return out of a function it rewrote). One is reported and
   open: a let-bound sum's payload box is never freed in a function that
   performs
   ([cps-let-bound-sum-payload-box-never-freed](../archive/cps-let-bound-sum-payload-box-never-freed.md); its repro is clean since, found so 2026-12-25).
   (Done, run 28: a named lambda handed to a function that spawns it, the
   leak run 27 found, is freed by the base compiler's settled-spawn rule;
   see "The rules".)
   **The last silent leaks** (investigated 2026-12-19; leak A built in
   run 32, leak B in run 33:
   [owned-sig-mut-cell-leak-investigation](owned-sig-mut-cell-leak-investigation.md)).
   Leak A is done: the cell owns its container (see "The rules"), and
   `owned-container-in-mut-cell-dropped` is clean. Leak B is done: a cell
   that nothing else frees is counted when every capture is a plain closure,
   and `owned-vec-push-moves` is clean. The cells it does not cover are open:
   [captured-mut-cell-uncounted-shapes-leak](../reported/captured-mut-cell-uncounted-shapes-leak.md).
   What follows is the investigation as written.
   They are two leaks, not one. In `owned-container-in-mut-cell-dropped` the cell is
   freed but the spike never frees the container it holds: it gives up a
   value stored into the cell, so the fixture frees nothing (2,728 bytes,
   the same as flag off). `owned-containers`' rule for that (`ov_cell_own`)
   records its verdict on the cell binding and the emitter does the frees;
   called from the spike for one experimental run, it took the fixture to 464
   bytes with the right output and no ASan error. Building the spike's own
   version is about 200 lines. In `owned-vec-push-moves` the leak is the cell
   itself, orphaned when the lambdas that captured it are freed: a base-compiler
   leak that needs a counted cell. Of 23 fixtures whose programs build such
   a cell, it is the only one where the cell leaks on its own.
   **Refusals:** a function-typed parameter used after it was handed
   on. The two-holders rule took 17 ordinary fixtures out of the refused
   list for let-bound lambdas (run 27) and three more for `^fat`
   parameters (run 29). What is left of that reason is not one shape: a
   plain parameter (a {code, data} pair; marking it needs the caller's
   help, since its data word can be a bare code pointer), a struct that
   holds a lambda, a `match` binder, and fixtures refused for a second
   reason as well (`closure-arg-kept-by-factory-lambda`,
   `fat-shim-arg-to-performing-callee`, `fn-param-lambda-at-sum-factory-kept`).
3. "Kept, never freed" as its own fact in a summary, beside "owned".
   Half done (run 25): a function that hands its parameter to code the pass
   has not read says "may be kept", and the caller keeps using the value;
   19 ordinary fixtures stopped being refused. A lambda that keeps its
   `^fat` function parameter in the lambda it returns is accepted since run
   48, by the run-time mark and `TUR-W0726` (see "The rules"): 7 ordinary
   fixtures stopped being refused. Not done: a defn that only captures its
   parameter in a lambda it returns still has to own it, and a lambda that
   keeps a value of a type variable (`parsec-generic-do-m-binder`) or a
   captured plain function parameter (probe `n397`) is still refused.
4. Ownership in function types (`^own` on a function type's parameter): about
   90 of the 251 refusals in ordinary programs when it was counted (127 are
   refused at run 33), with no rewrite today.
   Investigated 2026-12-18, not built:
   [owned-sig-function-type-ownership-investigation](owned-sig-function-type-ownership-investigation.md).
   In short: the count is smaller and less uniform than "about 90" -- of 74
   fixtures refused with one of the four function-value messages, 60 still
   are, and of those 36 want "the function owns its argument", 11 want "the
   result is a view", and 13 are not about function types at all. An
   annotation alone moves no fixture (nothing in the suite or the library
   is annotated), and today `^own` inside a function type or on a lambda's
   parameter is silently read as one more parameter
   ([own-in-fn-type-or-lambda-param-read-as-a-parameter](../reported/own-in-fn-type-or-lambda-param-read-as-a-parameter.md)).
   Its proposed first slice infers, for a known callee that only calls its
   function parameter, whether each argument is handed over.
   **First slice done (run 44):** a named function handed straight to a
   parameter its callee only calls is linked to it (see "The rules"). With
   the flag forced on, 12 ordinary fixtures stopped being refused: 9 of the
   investigation's 10 P2 and 3 of its P3 (`fn-value-fat-normalized-tyvar-params`,
   `fn-with-fn-param-passed-as-value`, `hrt-curried-fn-result`). The tenth
   P2, `await-below-unthreaded-frame-refused`, writes the function through a
   cast, `(:: level3o (forall [a] (-> a a)))`, which the link does not look
   through (a cast can change what the arguments are). Still refused with one of the four
   function-value messages: 45 ordinary fixtures. The next slices, by what
   they hold: lambdas reaching a linked parameter (about 20 of the 45 name a
   lambda, `__fn_N`); a callee that passes the parameter on, including its
   own recursion (`cata`: the four `hkt-cata-*`); a view result (P4, which
   needs a convention in the type).
   **Second slice done (run 45):** a parameter handed back to its own
   function at its own position keeps its link, and the cast `cata` reads
   `fmap`'s erased result through holds that value (see "The rules"). With
   the flag forced on, three `hkt-cata-*` fixtures and
   `match-fn-result-thin-arm-first` stopped being refused; the fourth,
   `hkt-cata-mixed-fn-value-carrier`, is refused rightly (one `cata` body is
   linked to `fn-alg`, which takes its argument, and `size-alg`, which reads
   it). Counted by each refused fixture's first error, the four
   function-value messages went from 23 fixtures at run 44 to 19 (the 45
   above counted every message a fixture prints, and is not comparable).
   The cast also moved `cps-typed-pointer-into-carrier-slot` and
   `hrt-integration`, which were refused for other reasons. Not built:
   lambdas reaching a linked parameter, handing the parameter to another
   function, P4.
   **P6 done (run 35):** a loop called only by its name is a known callee
   (see "The rules"). Of the investigation's four P6 fixtures,
   `letrec-self-recursive-carrier-vec-return` passes; of the
   `owned-named-let-*` fixtures, `-over-container-param` and
   `-over-element-read` are clean, and `owned-plain-struct-element-copy-pushed`
   became clean with them. Still refused, each for a reason that is not the
   loop's: `named-let-compound-annotation-result` and
   `owned-named-let-accumulator` / `-nested-same-name` (a self tail call
   whose argument is built from the parameter it replaces: freeing the old
   map after the call would grow the stack; in `-accumulator` the loop so
   takes its starting map over, and the caller's later read of that map is
   refused too). 
   `cps-direct-ascribed-adt-int-bridge` and
   `cps-direct-tail-erasing-ascription` (the loop hands back a container it
   captured) are accepted since run 55; each leaks 112 B with the flag and
   without, and says nothing. A loop that captures a `^mut` cell is not a loop, and
   its cell leaks silently as before (shape 5 of
   [captured-mut-cell-uncounted-shapes-leak](../reported/captured-mut-cell-uncounted-shapes-leak.md)).
   **P5 done (run 36):** a method may own a parameter of its class's type
   parameter, and a directly named method is summarised from its body (see
   "The rules"). Of the investigation's eight P5 fixtures, seven pass with
   the flag forced on: `hkt-generic-calls-generic`,
   `hkt-generic-none-to-typed-param`, `stdlib-hkt-superclass-entails`,
   `stdlib-monad-entails-applicative`, `hkt-constrained-pure-two-instances`,
   `hkt-rank2-forall-pure-two-instances` and `hkt-rank2-result-only-pin`.
   Each prints its expected output under ASan with no error, and whatever
   each leaks it leaks by the same bytes with the flag off. The eighth,
   `constrained-generic-record-lambda-dispatch`, is still refused, rightly:
   its `children` lambda hands back `.kids` of its argument, a view, and a
   function type cannot say so (P4's want).
5. The library under the checker: each unchecked library function either
   passes or gets an annotation, and each consuming instance method
   (`fmap` over `Result` moves the error out) gets `^own` in its class
   signature or a rewrite that borrows. This changes signatures the default
   build also reads, so it is a decision per class, not a mechanical pass.
6. Nested places (field of field, element of field) as movable.
7. Port the by-design refusals in the fixtures, or keep those fixtures for
   the existing flag only.
8. A check at emit time that every function body was walked.
9. **Revisit `--enable=owned-containers`, and end it in a decision.** Two
   analyses of the same frees, neither the default, is a cost every change
   to ownership pays twice. The `owned-containers` work stopped on
   2026-12-17, part way through. This item keeps it from drifting.

   State on 2026-12-22:
   - Its last 104 commits (branch `claude/gracious-cori-s6iqq8`) land
     through PR #1548, merged 2026-12-22. Its own plan,
     [owned-containers-plan](owned-containers-plan.md), still reads "In
     progress, 2026-12-09".
   - Its `EXPERIMENTS[]` row: introduced 0.74.0, `expires_at` 0.80.0.
     `owned-sig`'s: 0.74.0, 0.76.0.
   - 335 `owned-*` fixtures exercise it. 18 open reports in
     `docs/reported/` name it: closure-stored-beyond-its-let-has-no-owner,
     closure-sum-field-handed-out-leaks, container-elements-have-no-owner,
     generic-sum-wide-struct-box-has-no-owner,
     handler-continuation-captured-by-lambda-resumed-after-free,
     mixed-container-closure-sum-local-partly-leaks,
     mut-container-arg-read-after-later-argument-sets-it,
     mut-glued-sum-local-set-leaks, owned-container-in-mut-cell-never-dropped,
     owned-param-wrapped-in-sum-other-path-leaks,
     owned-place-drop-orphans-captured-mut-cell,
     owned-unwrap-or-fresh-default-leaks,
     rebuild-with-part-from-elsewhere-leaks,
     recursive-field-binder-pushed-into-vec-emits-bad-c,
     struct-sum-field-handed-out-leaks, sum-local-of-closure-struct-leaks,
     sum-with-container-arm-node-never-freed,
     unannotated-vec-late-fixed-ctor-elements-leak.
     A nineteenth was filed in step 5, the first that is a use of freed
     memory and not a leak:
     owned-containers-reads-freed-memory-on-ownership-probes.
   - This pass depends on its code. `elab_ownsig.c` calls 23 `osig_*`
     helpers defined in `elab_owned.c`: the drop builders
     (`osig_build_drop`, `osig_build_closure_drop`, ...), the type
     classifiers (`osig_type_droppable`, `osig_type_owns`, ...) and
     `osig_patch_elem_op`. Retiring `owned-containers` cannot delete
     `elab_owned.c` wholesale.

   When: by the first of `owned-sig` reaching its `expires_at` (0.76.0), or
   this spike being judged a replacement or not. Until then, each release
   cut checks that this plan's status line and
   [owned-containers-plan](owned-containers-plan.md)'s say where the
   decision stands.

   Steps:
   1. Update [owned-containers-plan](owned-containers-plan.md)'s status
      line: paused since 2026-12-17, with the decision made here. **Done
      2026-12-23.**
   2. Measure both on the same footing. Score each flag on
      `tools/spike/owned-score.sh`'s fixtures and run the whole suite with
      each forced on, under ASan. Record UNSOUND, LEAK and REFUSED for each,
      beside the "What the existing work leaks on" table. **Done
      2026-12-23**, with the probes and the matrices as well: "Step 5", and
      the table named.
   3. Decide one of (**decided 2026-12-23: the first, with the deletion
      held until this flag meets R1**):
      - `owned-sig` replaces it. Move the 23 shared helpers out of
        `elab_owned.c` into a file of their own, then delete the rest and
        its `EXPERIMENTS[]` row. Port or retire its fixtures (the by-design
        refusals are item 7).
      - Keep both, for a reason written here, with `owned-containers`' plan
        resumed and someone working on it.
      - Keep `owned-containers` and shelve this spike.
   4. Whatever is decided, settle each of the 19 reports. Archive one only
      when its repro, run under the flag that survives, no longer shows the
      defect. Otherwise re-point it at that flag. No report may be left
      naming a flag that no longer exists.

   Done when one `owned-*` flag remains, or this plan says why both do,
   and both plans' status lines are current.
10. **Done (run 59). Hole 30: keep the order of evaluation when a fresh
    argument is bound ahead of its call.**
    [owned-sig-fresh-argument-runs-before-earlier-arguments](../archive/owned-sig-fresh-argument-runs-before-earlier-arguments.md)
    has the repro, the cause (`temp_close` wraps the whole reader) and two
    ways to fix it. Done when probes `n503` to `n505` print what the base
    compiler prints, the generator's seeds 13 to 17 have no WRONG, and the
    suite with the flag forced on has no new failure.
11. **Done (run 59), for all but two of the probes that build. Every probe
    says what it prints.** Add a `;; prints:` line to each
    accepted probe, taken from its flag-off output and checked by reading a
    sample. A probe whose flag-off output is itself wrong (it reads freed
    memory with the flag off) gets none.
12. **The generator: more seeds, and the newer rules.** Add to its
    vocabulary a struct and a sum holding a lambda, a lambda handed out of
    one branch, a loop that hands back what it captured, and a `match` that
    takes a field out. Re-run sabotages A to C to show it can still fail.
    Then a standing run: 20 seeds of 300 with no failure, about 100
    minutes. Seeds 14, 16 and 17 fail today (`n530`, findings 13 and 12):
    each needs its cause fixed, or, for seed 16, read and filed against the
    base compiler or the generator's model.
    **State at run 61.** Vocabulary: done. Sabotages A to C: caught; a
    fourth, of run 59's order rule, was not ("Run 60"). Seeds 14, 16, 17:
    settled. Standing run: made twice (seeds 1 to 20, then 21 to 40), about
    two hours each, and each found a hole ("Run 61"). **Not done:** a run
    of 20 seeds with no failure. Before the next one, audit the effects
    path's readers of the base compiler's free decisions
    (`reap_env`, `call_slot_nonretaining`, `emit_fnfield_reap` and the
    `cps_*_freeable` family in `src/passes/cps_ir.c` and
    `src/compiler/emit_cps_ir.c`): holes 32 and 34 are two of them, found
    by chance. And give the generator a way to attribute a leak when the
    flag-off build cannot be built and a clause does not resume (seed 37).
13. **Warn where a local owner is given up.** `give` on a local the pass
    would otherwise have freed (two branch values that view different
    locals, a call whose value is either argument, a `given` or `no-glue`
    local) gets a warning in the TUR-W072x family, or, where both owners
    outlive the value, keeps both as owners. The objection recorded under
    "Why programs leak" (two clean fixtures would warn wrongly, because the
    base compiler freed a by-value sum's lambdas itself) is weaker since run
    57, when the pass took those frees over. Then add "leaks with no
    warning" as a class of its own to `owned-score.sh`. **Done in run 64
    as a warning (TUR-W0731) and the SILENT class; "keeps both as owners"
    is not built** and stays open in
    [owned-sig-view-of-either-owner-leaks-silently](../reported/owned-sig-view-of-either-owner-leaks-silently.md).
14. **Bound the speculative walks.** `let_needs_take`, `match_needs_take`
    and the dry walk of a `while` body each walk a body again, and nest.
    Either remember a trial's answer for the rest of the enclosing trial, or
    decide without a second walk. Done when the depth-8 program of finding 4
    compiles in under a second and no verdict changes. **Done in step 6**:
    0.28 s, and 8,171 programs emit the same C and diagnostics as before.
    Left open, with no item: the shape of "Step 6" that still doubles per
    level, which needs the key to know that a local is only read.
15. **A `tur explain` entry per refusal reason**, each with the rewrite
    that gets the program accepted (`^own`, a take instead of a read, a
    binding before the call). 33 messages today. **Done in step 7 for 26
    of what are now 48 messages** (90% of the refusals seen); every
    message has a help line and a topic entry. To finish it: a tested
    pair for each of the other 22, which needs a program for the 8 that
    have none.
16. **A user guide** in `docs/guides/`: what the flag checks, what it
    refuses and why, what it does not check (inline C, unchecked function
    values, the limits under "Known holes and limits"). **Done in step
    7**: `docs/guides/owned-sig-guide.md`.
17. **Track and free a view of a global held across its assignment
    (groups c and d of "The 108 refused owned programs").** Not started;
    the project owner's ideal for these cases, still being thought
    through (see "Decision" in "Step 5"). Today the pass refuses at three
    kinds of site: a view of a global passed to a function that may
    assign a global, a view of a global used after one may have been
    assigned, and a function called out of a global container while the
    call may change one. **20 of the 108 refused owned programs are
    refused for these reasons and no other**; 6 more have one of them
    beside another reason.

    What it takes. The frees in question cannot be placed at compile
    time when the assignment is in a callee: the callee cannot know
    whether its caller holds a view. So it needs one piece of run-time
    state per owning global: a count of the views in use, and a list of
    values whose free was parked while the count was not zero.
    - The run-time half exists. `tur-owned-place-op` in `stdlib/vec.tur`
      is that table (enter, leave, "drop now or park", a `^thread-local`
      variant), written for `owned-containers` and exercised by these
      same fixtures. `elab_ownsig.c` does not call it today.
    - The compile-time half is where the pass refuses: each of the three
      refusal sites becomes an enter and a leave around the view's
      extent, and every free of that global's value (a `set!`, an element
      a `vec-set!` or a removal discards) goes through "drop now or
      park".
    - It stays refusal by default. A view is counted only where the pass
      can see its whole extent: a `let`, a `match` arm, a call's
      argument. A view that leaves its scope (captured by a lambda that
      is stored, put in a container) cannot be counted by scope and stays
      refused.

    What can go wrong, each a known place:
    - Enter and leave must balance on every way out of the extent: an
      early `return`, a panic that unwinds, a `perform` whose clause does
      not resume, and one that resumes twice. `owned-containers` keeps
      (leaks) in a program that can resume twice; the effects path is
      where runs 61 to 63 found this pass's last holes.
    - Coverage by kind of place. `owned-containers` counts a call through
      a `Vec` or `MutableMap` element and not every one through a struct
      field: probes `n327` and `n328` (a lambda that replaces the field it
      is called through) and `n330` (a field read held by a `let` across
      the field's `set!`) are 3 of its 15 uses of freed memory. Four more
      of the 15 (`n309`, `n315`, `n329`, `n335`) are a view that left its
      scope in a lambda.
    - A plain global in a program that can start a thread is not freed
      at all (the thread rule), counted or not.
    - Cost: a counter touched around each counted view, and a test at
      each `set!` of such a global. A local pays nothing. The table has
      255 rows a program.

    A view of a `^mut` local held across its `set!`
    (owned-mut-container-sum-local-kept, owned-mut-set-elem-borrow) needs
    should need no run-time state: both are in one function, so the old
    value can be handed to a hidden local that ends with the view. Not
    tried.

    Done when the 20 are CLEAN with the fixtures' output, the probes for
    each way out of an extent above are refused or clean, and the
    generator and the matrices have a global viewed across an assignment
    in their vocabulary and find nothing.
