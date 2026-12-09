---
title: Ownership Guide
category: Compiler Internals
description: Which ownership strategy to reach for -- persistent-immutable, single-owner mutable, linear/affine handles, rc<T> for genuine sharing, and weak<T> to break the resulting cycles
tags:
  - ownership
  - memory
---

# Ownership Guide

How to decide who owns what. This is design guidance for stdlib and spice
authors, and it is descriptive before it is prescriptive: it writes down the
rule the standard library already follows.

For the machinery underneath -- reference counting, the Bacon-Rajan cycle
collector, arenas -- see [gc-guide.md](gc-guide.md). This guide is about which
of them to pick.

## The rule, in one line

**Persistent-immutable first; linear/affine handles for single-owner resources;
`rc<T>` only for genuine shared ownership; `weak<T>` to break any cycle that
sharing creates.**

Each step down that list buys you something and costs you something. Take the
first one that fits, not the most general one.

## The decision table

| If the value is ... | Reach for | Why |
|---|---|---|
| A collection or tree read from several places, updated by producing a new version | **Persistent-immutable** -- `hamt`, `map`, `set`, `list`, `string` | Sharing is structural and refcounted at the C layer. An immutable DAG has no mutable back-edges, so no cycle can form. |
| A buffer one piece of code mutates and nobody else holds | **By-value / single-owner mutable** -- `vec`, `mutmap`, `grid`, `ref`, `sized-*` | The owner owns the one buffer it mutates. No shared handles, so no back-pointers into shared nodes. |
| An external resource with exactly-once teardown -- a socket, channel, task group, file | **Linear / affine opaque handle** -- `(defopaque ^linear H ...)` / `^affine` | Single ownership and exactly-once teardown enforced by the type checker. This is the deliberate alternative to refcounting. |
| Genuinely shared: several live owners, none of which is "the" owner, and the last one out must clean up | **`rc<T>`** | Runtime refcount. Prompt, deterministic release when the last strong handle goes. |
| A back-edge, parent pointer, or observer inside an `rc<T>` graph | **`weak<T>`** ([stdlib/weak.tur](https://github.com/turmeric-lang/turmeric/blob/main/stdlib/weak.tur)) | Holds no strong count, so it cannot close a cycle. The forward edges alone decide the lifetime. |

## Where the stdlib actually sits

**The standard library builds no `rc<T>` graphs at all** -- cyclic or
otherwise -- and therefore needs
`weak<T>` nowhere. `rc<T>` appears only in `stdlib/rc.tur` (the module that
defines it), the opt-in `stdlib/rcchain.tur`, and the generated
`stdlib/docstrings.tur`.

That is not because cycles were carefully broken. It is because the library
almost never takes the fourth row of the table: it lives in the first three.
Relative to Rust's ideal -- "use `Rc`/`Arc` only when ownership is genuinely
shared, and break every cycle with `Weak`" -- the stdlib clears the bar by
rarely needing shared ownership in the first place.

The property is protected by a tripwire rather than left to vigilance: the
`tur_stdlib_no_rc_cycles` ctest (`tests/check-stdlib-no-rc-cycles.sh`) fails if
a stdlib type annotation introduces `rc<...>` without an explicit
`rc-cycle-ok` review marker. See the "Ownership across the stdlib" section of
[gc-guide.md](gc-guide.md) for the full finding, including the one reviewed
exception (`stdlib/rcchain.tur`).

## The smell: an `rc<T>` that is not pulling its weight

`rc<T>` is not free. It costs a control-block allocation per value, an
increment and a decrement per handle, and -- this is the part that bites -- it
is the only ownership strategy in the table that can leak, because it is the
only one that can form a cycle.

So it has to earn its place. Ask whether the `rc<T>` you are about to write is
really carrying shared ownership, or whether it is standing in for something
cheaper:

- **Could it be by-value?** If every use site reads the value and none outlives
  the others, pass the value. A refcount that is only ever 1 is a control block
  and two atomic-shaped operations bought for nothing.
- **Could it be a borrow?** If the callee only reads during the call, take
  `^borrow`. A clone-into-the-callee turns a read into an ownership event.
- **Could it be persistent?** If the "sharing" is several readers over a
  structure that is updated by replacement, a `map`/`list`/`set` already gives
  you sharing -- refcounted below the language, with no cycle risk above it.
- **Is there really no single owner?** Parent/child, owner/observer, and
  registry/entry all *look* shared and usually are not: one side owns, the
  other observes. That is `rc<T>` one way and `weak<T>` the other, not `rc<T>`
  both ways.
- **Is it a resource rather than a value?** A socket or a task group wants
  exactly-once teardown, which is what `^linear` / `^affine` gives you. A
  refcount gets you teardown at an unpredictable last-drop instead.

If none of those apply, you have genuine shared ownership -- use `rc<T>`, and
read on.

## Passing an `^affine` Drop value to a function

A value of an `^affine` type with a `Drop` instance has one owner at a time,
and passing it by value hands it over: the caller cannot use it again and
will not drop it. The function that received it releases it. If the body
passes it on by value or returns it, that is the next hand-off; on any path
where the body only lends it out (`^borrow` arguments) or never touches it,
the compiler drops it when the function returns, as it would a `let` local.

Three things follow from how that is decided:

- Declare the parameter `^borrow` when the function only reads the value and
  the caller should keep it.
- Any other use of the parameter -- a cast, storing it in a struct, capturing
  it in a closure -- counts as handing it on, and the function does not drop
  it on that path.
- Write the type's `(definstance Drop ...)` before the functions that take
  the type by value; one defined earlier is elaborated before the type has a
  release, and does not drop.

A plain `Drop` opaque without `^affine` works the other way round: passing a
local by value does not hand it over, and the caller still drops it.

## Containers that own their elements (experimental)

Under `--enable=owned-containers` a container owns what is stored in it
([owned-containers-plan](https://github.com/turmeric-lang/turmeric/blob/main/docs/upcoming/owned-containers-plan.md)). What is built
so far:

- **A `Vec` local is dropped at scope exit** when it was created fresh, its
  elements own nothing (scalars, `cstr`, plain by-value structs), and it stays
  in its `let`: lent to the vec operations or to functions that do not keep
  it, never returned, stored or captured. Anything the compiler cannot prove
  keeps today's behaviour, a leak, and `tur --interpret` never adds the drop.
- **`(vec-free v)` consumes `v`**: a later use of `v` is a use-after-move
  (TUR-E0005).
- **A push moves a closure in.** `vec-push!` and `vec-set!` take their
  element `^own`, the mirror of `^borrow`: the callee takes the value and the
  caller gives it up. A lambda written at the push, a named function, a call
  to a function that returns a lambda it builds (`(vec-of (gain 0.8))`), or a
  local whose last use is the push are accepted (the local is moved, so
  calling or pushing it again is TUR-E0005, and so is pushing it once per loop
  turn). A parameter, a global or another container's element is refused with
  TUR-E0719: move a value you own, or share it with `rc<T>`. A local Vec that
  stays in its `let` drops its closures with it, and so do its discards: the
  closure a `vec-set!` overwrites, the one `vec-drop-last!` removes, and every
  closure left at an explicit `vec-free`. A Vec kept in a struct or a global
  does not drop its elements yet.
- **A function that pushes its parameter consumes it.** `(defn stash [v f]
  (vec-push! v f))` takes `f` over, so its callers give `f` up as they would
  to `vec-push!`, and so does a function that passes its parameter on to
  `stash` or stores it in a global that owns its closure (below). The closure
  is then freed with the Vec, or by the global's next `set!`, exactly as one
  pushed or stored directly is. A `let` alias of the parameter is the same
  closure, so moving the alias moves the parameter too. Generic code that copies an element from one Vec into another --
  `(vec-push! w (vec-get v i))` over an `A` -- is fine for scalars and refused
  (TUR-E0719) when the call makes `A` a closure. A generic map that hands each
  element to a `^borrow` slot of its function parameter, `(vec-push! out (f
  (vec-get v i)))` with `f : (fn [^borrow A] B)`, copies nothing when `f`
  returns a value that owns nothing (an int, a string, a plain struct); the
  call is refused only when `f`'s result may own memory and the element does.
- **A read borrows.** `(vec-get v i)` of a closure may be called -- directly,
  `((vec-get v 0) x)`, or through a `let` -- or passed to a parameter that
  only calls it. Returning it, storing it, capturing it in a lambda, or
  calling it after `v` dropped or replaced that element (`vec-free`,
  `vec-set!`, `vec-pop!`, ...) is TUR-E0720. To keep an element, take it out:
  `vec-pop!`, `vec-remove!` (by index) and `vec-replace!` (store a new one,
  get the old one back) hand you its ownership. A struct, `Option` or
  `defdata` element comes back as the value, and the box the `Vec` kept it
  in is freed once it is copied out (`mutmap-take!` likewise).
- **`MutableMap`, `Map` and `Set` locals are dropped too**, under the same
  conditions as a `Vec`, when their keys are scalars (`int`, `cstr`,
  `float`, ...) and their values are scalars or closures.
  - **A persistent `Map` or `Set`.** Each version a `let` binds is dropped on
    its own: `map-assoc`, `set-add` and the like return a new map that shares
    structure with the old one by count, so dropping one never disturbs
    another. A chain that rebinds one name -- `(let [m (map-new) m
    (map-assoc m 1 2)] ...)` -- drops every version. A version that is never
    bound to a name, such as the inner `map-assoc` of a nested call, is
    freed once the call it was handed to is done, and so is any fresh
    container handed straight to a function that only reads it, `(vec-len
    (vec-of 1 2 3))` or the bare `(map-new)` of `(map-assoc (map-new) 1
    2)`. One handed to a function that may hand it back -- `unwrap`, or a
    builder that pushes and returns its argument -- is freed with what the
    call returns: after the call that reads that, `(vec-len (unwrap (maybe
    5)))`, or with the `let` binding it, `(let [v (add (vec-of 1) 2)] ...)`,
    once nothing keeps `v`. A function whose value is such a call over a
    fresh container -- `(range n)` as `(range-into (vec-new) 0 n)`, with
    `range-into` pushing into its accumulator and recursing on it -- returns
    a fresh one too, and a function that recurses over its input only reads
    that input, `(lex-into s (+ i 1) out)`.
  - **Closure values.** A `MutableMap` drops its closure values with it,
    and they follow the `Vec` rules: `mutmap-set!` takes its value `^own`,
    a `mutmap-get` read borrows (it may not outlive a `mutmap-set!`,
    `mutmap-delete!` or the map's drop), and `mutmap-take!` hands one out.
    A persistent `Map`'s versions share their entries, so it counts the
    entries holding each closure and drops one with the last version that
    holds it: `map-assoc` takes its value `^own`, and a `map-get` read
    borrows (it may not be kept, or used after `map-free` of its map).
  - **Explicit frees.** `(map-free m)`, `(set-free s)` and `(mutmap-free mm)`
    consume the local, as `vec-free` does.
- **A `^mut` container local may be reassigned.** `(set! m (map-assoc m k
  x))` or `(set! v (vec-new))` frees the container it replaces, with its
  elements -- the Vecs of a graph's `(Map int (Vec int))`, the closures of a
  `(Vec (fn [int] int))` -- and the scope frees the last one or hands it on
  as its value: a
  function that builds a map in a loop with `set!` and returns it gives its
  caller a fresh one to drop. The new value must be fresh: a constructor, a
  persistent update, a function that returns one, or a local of an inner
  `let` handed over as that `let`'s last act -- the double buffer `(let [nx
  (step cur)] (set! cur nx))`. A `set!` while another name for the old
  container is live (`(let [a v] (set! v (vec-new)) ...)`), of a value that
  is not fresh, after an explicit free, or of a local captured by a lambda
  frees nothing, and the local is then not dropped either (it leaks, as
  before). A `set!` while a read of one of its elements is still in scope --
  `(let [ns (map-get g a)] (set! g (map-dissoc g a)) (vec-len ns))` -- leaves
  the old container alone, so `ns` stays valid; that one leaks, and the
  scope still frees the last. A local moved into an owner and reset at once
  -- `(vec-push! out cur)` then `(set! cur (vec-new))`, the way words or
  groups are split in a loop -- owns a container again, so the scope (or a
  last conditional flush) still drops it; the reset frees nothing, as what
  it replaces is the owner's. The move may be one branch's, `(when full?
  (vec-push! out cur))` before the reset, and the paths that do not move it
  free it there. The move must be a `vec-push!`, `vec-set!`, `vec-insert!`
  or `mutmap-set!` with nothing after it on its path, and the reset a
  constructor over literals and variables (`(vec-new)`, `(vec-of 1 2)`).
  Statements may come between the two -- a counter, a `println` -- when they
  never name the local, cannot `return`, and assign nothing the reset reads:
  the reset is then made right after the move, which computes the same
  values. Anything else leaks the last value, as before. A `^mut` struct
  local of containers whose
  elements own nothing works the same way:
  `(set! inv (inv-add inv 1 "a"))`, with `inv-add` a rebuild (it returns
  the struct over its parameter's containers or fresh ones), or `(set! inv
  (inv-new))`, frees each container of the old struct the new one does not
  hold, and the scope drops the last struct's containers.
- **An optional container, or a sum of containers, is dropped too.** A
  local of an `(Option (Vec int))`, a `(Result (Vec int) cstr)` or a
  `defdata` whose constructors hold containers -- `(let [o (maybe-vec 3)]
  (match o (Some v) (vec-len v) None 0))` -- frees its container at scope
  exit, and so does a `match` straight on a call, `(match (parse s) (Ok
  toks) (vec-len toks) (Err e) 0)`. Each arm's binder is the container: it
  may be read and lent, and handing it out as the arm's value makes the
  `match` a fresh container for its caller, `(match (maybe-vec n) (Some v) v
  None (vec-new))`. The value must be fresh -- `None`, `(Some C)` of a fresh
  container, or a call of a function that builds one on every path -- and a
  binder pushed into another owner, stored, captured or returned leaves the
  container to it (nothing is dropped here). A sum with a closure field is
  not dropped yet, nor is one matched in an arm that calls its own function
  in tail position (the loop keeps its constant stack). Such a value passed
  straight to a function that only reads its parameter, `(count-toks (lex
  s))`, is freed after the call. So is a struct a call builds when only one
  of its container fields is read there, `(vec-len (.xs (make-box 1)))`.
- **A container handed out on one path is dropped on the others.** A
  builder that returns its local in one arm and something else in the other,
  `(let [out (vec-new)] ... (if bad (Err "bad char") (Ok out)))`, frees `out`
  on the `Err` path, after that arm's value is computed, and its result is
  fresh to the caller. The local may be handed to one constructor per path,
  once; any other way it leaves (an alias handed out, a store) keeps the old
  behaviour. The constructor may also be a struct of containers inside the
  sum, `(Ok (Parsed out n))`, and a `match` on the caller's side then frees
  the struct's containers when its arms are done. An early `return` may hand
  the local over the same way, `(when found (return (Some out)))`: that exit
  gives `out` to the function's value, and every other path still drops it.
  The converse works too: when the value hands `out` on, `(Ok out)`, an
  early `return` or `?` that leaves without it, `(when bad (return (Err
  i)))`, drops `out` as it leaves, after its value (which may read `out`) is
  computed. A `^mut out` may be reassigned fresh containers on the way.
  A `return` or `?` in a later binding's init, `(let [out (vec-new) n (?
  (parse s))] ...)`, drops the locals bound before it.
- **A container moved on one path is dropped on the others.** `(when keep?
  (vec-push! kept xs))`, `(when keep? (set! g xs))` into a `^mut` global, or
  a move in one arm of an `if` or `match`, frees
  `xs` on each path that does not move it, where that path ends -- after its
  value, or in the `else` a `when` leaves out. Each move must be a statement
  on its path (not in a condition or a lambda), and nothing may name `xs` (or
  an alias of it) after the branch: read it first. Otherwise it keeps the old
  behaviour, and an early `return` on a path that does not move it leaks it,
  as before.
- **A `match` arm may take a container out of a fresh sum.** An arm whose
  value is a container it binds -- `(Some v) v`, or a field of a struct it
  binds, `(Ok p) (.toks p)` -- hands that container to the match's value,
  which is fresh to the caller; the other arms drop the sum, and the taking
  arm frees the struct's other containers. An arm may instead move one into
  another owner in a statement of its body, `(Ok p) (do (vec-push! kept
  (.toks p)) (.n p))`, also under an `if`, a `let` or another `match` of the
  arm: the leaves after it free the struct's other containers. The binder
  is moved then, all but its scalar fields -- read another container field
  of it first. A move in an `if` condition is accepted but frees nothing
  else of the sum.
- **A lambda may capture a container.** A lambda that is only called while
  the container's scope lasts -- passed to a parameter the callee only calls,
  or bound to a local that is only ever called -- borrows what it captures,
  and the scope still drops the container. A container local captured by one
  lambda that leaves its `let`, as a factory's result does, belongs to that
  lambda: freeing the closure frees the container. A function that returns a
  lambda over its container parameter lends that parameter to the closure,
  so a caller's container is still dropped at the end of its scope, provided
  the closure is only called before then. A lambda may not hand a container
  or closure it captures to an owner (TUR-E0719): it may be called more than
  once, and each call would hand over the same value.
- **A `match` on an element read copies its payload out.** Over a container
  of a sum whose payload is a plain struct -- `(Vec (Option Pos))`, `(Vec
  (Result Pos cstr))` -- `(match (vec-get v i) (Some p) ...)` copies `p` out
  of the element, so the arms may keep `p`, directly or through a `let` of
  the read. The read itself is still a borrow: an arm that binds the whole
  scrutinee, `(match (vec-get v i) o ...)`, may not keep `o`, and a
  `let`-bound read may not be matched after `vec-set!` replaced its element
  (TUR-E0720).
- **A struct local drops the containers it was built with.** `(let [b (Bag
  (vec-new) (set-new) 0)] ...)` frees `b`'s `Vec` and `Set` at scope exit when
  the body only reads those fields and lends them, as it would lend the
  container itself. Its closure fields drop with them. A struct holding a
  container is a unique value, so passing it to a function moves it -- but
  when the function only reads it (reads the fields, calls a closure field,
  hands the struct or a field on to another such function), the call lends
  it instead: the struct stays yours to drop, and you still may not use it
  after the call. A function that keeps the struct or a field -- stores it,
  returns it, frees a field -- takes it, and does not drop it yet, so that
  still leaks. Two shapes are not a keep: a constructor handed straight to a
  function that only reads it, `(show (Pair 1 v))`, lends `v` with the
  struct; and a struct built by a chain of builders that hand it back,
  `(let [inv (inv-add (inv-add (inv-new) 1 5) 2 7)] ...)` with `[inv : Inv]`
  returned as `inv` (or rebuilt over its fields), owns every container it
  holds, as the struct `inv-new` made did. So does a function that returns
  such a chain, and the last of a run of `let` bindings that each hand the
  previous one on -- `(let [inv (inv-new) inv (inv-add inv 1 5) inv
  (inv-add inv 2 7)] ...)` -- as long as each is only lent before it is
  handed on. A field read bound in the same `let`, `(let [inv (make) its
  (. inv items)] ...)`, is the field: lending `its` lends it. Each step's
  leftovers are freed -- a builder that `map-assoc`s a field leaves the old
  Map version behind, and the chain frees it -- and so is the element a
  `vec-set!` or `mutmap-set!` through a field, `(vec-set! (. inv items) 0
  x)`, replaces, as on a container local.
- **A `^mut` global that holds a closure owns it.** A `set!` drops the
  closure it overwrites -- after any call through the global that is running
  returns, so a handler may install its successor. What you store must be an
  owner, as for a push (TUR-E0719), and the global can only be called: binding
  it to a local, passing it or returning it is TUR-E0720 -- pass a lambda that
  calls it instead. In a program that can start threads the old closure is
  not freed (TUR-W0721) -- unless the global is `^thread-local`: each thread
  then has its own value and calls only its own, so a `set!` frees what it
  replaces in any program, and a thread's exit frees its last value.
- **A `^mut` global that holds a container owns it.** When it holds a
  `Vec`, `MutableMap` or `Map` (of closures too), a `MutableMap` or `Map`
  whose values are plain structs, a `Vec` or `Map` of `rc` handles, a
  `Vec`, `MutableMap` or `Map` of `any` values (each a copy the container
  keeps in a box of its own; what it points to is not the container's), or a
  `Set` of scalars (a map's keys scalars too), and
  starts from a fresh one, a `set!` frees the container
  it replaces, closures included -- after any use that holds the old one is
  done, so a function you lend the global to, or a closure you call out of
  it, may reassign it. Keep a closure read out of it by calling it in
  place, `((vec-get handlers i) x)` or `((map-get routes k) x)`, not in a
  `let`. `(set! seen (map-assoc seen k v))` keeps one version alive,
  not all of them. What you store must be a container it can own, a fresh
  one or a local (TUR-E0719), and once the global is reassigned anywhere it
  can only be lent: returning it, storing it, binding it with your own
  `let`, freeing it or handing it to a function that may keep it is
  TUR-E0720 (use the global itself, or reassign it rather than free it).
  Lending it by reference is lending too: `(count-of (& handlers))` to a
  `[v : (& (Vec Handler))]` that reads `@v` and keeps nothing of it. A
  global that is never reassigned is not restricted. In a program that can
  start threads the old one is not freed (TUR-W0721), unless the global is
  `^thread-local`.
- **A `^mut` global struct owns the containers in its fields** when its
  fields are plain values and containers whose elements own nothing. A
  `set!` frees each container the new value does not hold, so `(set! state
  (State (. state items) (+ (. state ticks) 1)))` keeps `items`. Build the
  new value with the constructor at the `set!` (its containers fresh, a
  local, or the global's own fields, each in one field), and read the
  global through its fields. The initial value may come from a function
  too, `(def ^mut state (state-new))`, when that function builds the struct
  over fresh containers (a constructor, or a chain of builders that hand
  it back). To hand it whole to a function, pass it to one
  that only reads it -- `(render state)` to a `[s : State]` that reads
  `(. s items)` and lends the containers on but keeps none of them is a
  lend, not a move, wherever `render` is defined (a function with a
  parameter that owns something is checked before its callers). Or lend it
  by reference: `(render (& state))` to a `[s : &State]` that reads
  `(. @s items)`. A function that keeps the struct or a container takes
  it: that moves the global (TUR-E0005). So, for now, does one that calls
  back into the caller (a cycle) and is defined below it. A function that
  rebuilds the struct from that parameter is a new value too:

  ```turmeric
  (defn step [s : &State dt : int] : State
    (State (. @s items) (+ (. @s ticks) dt)))

  (set! state (step (& state) 16))
  ```

  The compiler infers it: each of its results is the constructor over fresh
  containers or the container fields of that one parameter (each once), or
  `@s` itself, and it never reassigns `state` -- nor calls through a
  function value, or performs an effect, which might. The parameter may take
  the struct by value as well: `(set! state (step state 16))` with `[s :
  State]`, the struct handed back whole (`(do (vec-push! (. s items) 1) s)`)
  or rebuilt over `(. s items)`. At the global's own `set!` that is a lend,
  as `(& state)` is; anywhere else handing the struct to such a function
  moves it. Once the global is
  reassigned, handing the struct itself on, lending it to a function that
  keeps one of its containers, or storing into a container field is
  TUR-E0720, and a `set!` value that is neither is TUR-E0719.
- **A `^mut` global struct that owns containers owns the closures beside
  them too**: a closure field, and a `Vec`, `MutableMap` or `Map` of
  closures. (A
  struct of closures alone is not covered yet: its `set!` keeps today's
  behaviour.) A `set!` frees each closure the
  new value does not hold, and `vec-set!` the closure it overwrites. Call
  a closure in it in place -- `((. app on-tick) x)`,
  `((vec-get (. app handlers) i) x)` -- or from a function you lend the
  struct to; once the global is reassigned, binding one with your own
  `let`, handing it to a function, or `(set! (. app on-tick) f)` is
  TUR-E0720 (reassign the global with the new closure instead). What you
  store in a closure field must be a closure it can own -- a lambda, a
  named function, a local (moved), a parameter (consumed) or the global's
  own -- else TUR-E0719.
- **A container of containers owns them.** A `Vec`, `MutableMap` or `Map`
  whose elements are containers -- a grid `(Vec (Vec int))`, buckets
  `(MutableMap int (Vec int))` or `(Map int (Vec int))`, three levels deep,
  or a `Vec` of `Map`s or `Set`s --
  follows the closure rules one level down: a push moves the inner container
  in, so the local you pushed is gone (TUR-E0005 if you use it again), and
  what you push must be fresh or a local (TUR-E0719). A read borrows: grow
  or read the row in place, `(vec-push! (vec-get grid y) 5)`, bind it with
  a `let`, or lend it to a function that does not keep it; returning,
  storing or freeing it, or using it after `vec-set!` replaced it, is
  TUR-E0720. Freeing the outer frees every inner one, and `vec-set!`,
  `vec-drop-last!`, `mutmap-set!` and `mutmap-delete!` free the one they
  discard. A persistent `Map`'s versions share their values, so it frees
  each inner container with the last version that holds it, as it does a
  closure. As a `^mut` global it is a place like any other container: a
  `set!` frees the old grid with its rows, after any use holding one of
  them -- a row lent to a function, or bound by your `let` -- is done.
  Two outer containers can no longer share one inner container; copy the
  values into a new one instead.
- **A container of structs that hold containers owns those too.** A `Vec`,
  `MutableMap` or `Map` of `(defstruct Row [n : int items : (Vec int)])` --
  fields of containers, plain structs and scalars, at any depth -- frees each
  row's containers with the row: when it is freed, when `vec-set!`,
  `vec-drop-last!`, `mutmap-set!` or `mutmap-delete!` discards the row, and
  with the last `Map` version holding it. A push moves the row in, so build
  it over containers you own (fresh ones, or locals you then stop using) --
  not over a parameter's or a global's, and not while a `let` still holds
  one of its fields (TUR-E0719). A read borrows the row, and
  `(. (vec-get rows i) items)` borrows the row's container: grow it in
  place, bind it or lend it, but do not keep it, free it, or use it after
  the row was replaced (TUR-E0720). A reference to the row,
  `(weight (& (vec-get rows i)))`, may be handed to a function that only
  reads its `&Row` parameter. Scalar and plain-struct fields of a read
  are copies. A closure field is owned the same way -- beside containers or
  alone, `(defstruct Act [n : int f : (fn [int] int)])`: build the row over
  a lambda, a named function or a closure local you then stop using (not a
  parameter); a closure field of a read may be called in place but not kept,
  pushed, or called after the row was replaced.
- **A `let` alias of a container moves with its source.** `(let [b a]
  (vec-push! outer b))` -- or `(set! g b)` into a `^mut` global -- moves `a`
  too, so using `a` afterwards is TUR-E0005,
  and moving `a` moves `b` the same way; an alias
  of a global's container still belongs to the global (TUR-E0719). An alias
  nothing takes, `(let [a (vec-of 1 2) b a] (vec-len b))`, is freed once at
  the end of the scope, and one that is the block's value hands the caller
  `a`.
- **A `^mut` global struct may nest structs of containers** -- a game
  holding a player holding an inventory. Read a container through its path,
  `(vec-push! (. (. (. game player) inv) items) 5)`, and the rules above
  apply to it. A `set!` frees each container the new value no longer holds,
  and the new value may reuse the global's own nested structs whole --
  `(set! game (Game (. game player) (vec-new) 2))` -- or be built by a
  function that rebuilds it from `(& game)`. Reading a nested struct out
  whole, `(let [p (. game player)] ...)`, would be a second holder of its
  containers, so once the global is reassigned it is TUR-E0720: read
  through it instead (a scalar field of it, `(. (. game player) hp)`, is
  fine). A nested struct may hold closures too -- a world whose inner
  struct holds its tick callback beside its items. Call one in place,
  `((. (. world inner) on-tick) x)`; a `set!` frees each closure the new
  value no longer holds, wherever it sits, and the box such a struct is
  stored in.
- **A `^mut` global struct may hold an `rc` handle**, beside its
  containers or on its own, and a `set!` releases the count it held. The new value may hold any handle
  with a count of its own -- a fresh `(rc/of ...)`, a clone, a call's
  result, a local -- and the global's own handle, `(set! g (S items (. g
  h)))`, which is cloned where the constructor takes it. Read the handle in
  place -- `(rc/strong-count (. g h))`, a plain field through it,
  `(. @(. g h) tag)` -- or hand it to a function that only reads it; once
  the global is reassigned, handing it to one that keeps it (binds, returns
  or stores it) is TUR-E0720: give that one `(rc/clone (. g h))` instead.
- **A `^mut` global struct may hold an optional struct**, beside its
  containers or on its own -- `sel : (Option Pos)` -- and a `set!` frees the
  `Pos` box of the option it replaces. The new value's option must be one nothing
  else holds: a constructor, `(Some (Pos 1 2))`, a call of a function that
  builds one, a local bound to one of those, or the global's own,
  `(set! g (S items (. g sel) n))`. A local that hands its option over may
  be used only there -- the next `set!` frees what it points at -- so a
  second use, or one in a loop or a closure, is TUR-E0719. Read the field
  with a `match` in place, `(match (. g sel) (Some p) (. p x) (None) 0)`,
  whose arms may copy the plain `Pos` out, or hand it to a function that
  only reads it; binding it by `let`, returning or storing it is TUR-E0720.
  A store into the field, `(set! (.sel g) (Some (Pos 3 3)))`, frees the
  box it replaces too, and takes the same kind of value. A nested struct
  may hold one as well, `(. (. game player) target)`; read it by its path
  the same way. A getter of one, `(defn target [] : (Option Pos) (. (.
  game player) target))`, is read like the field.
- **A `^mut` global may be an optional struct itself** -- `(def ^mut sel :
  (Option Pos) None)` -- with the same rules: a `set!` frees the `Pos` box
  it replaces, its new value is one nothing else holds (or `sel` itself),
  and it is read by a `match` in place or lent to a function that only reads
  it. A getter, `(defn selected [] : (Option Pos) sel)`, reads it the same
  way: `(match (selected) ...)` and `(show (selected))` are fine,
  `(let [s (selected)] ...)` is TUR-E0720 once `sel` is reassigned.
- **A `^mut` global may be an optional container** -- `(def ^mut path :
  (Option (Vec int)) None)`, carried as the `Vec`'s pointer or 0 -- and a
  `set!` frees the container it replaces, with what it holds (closures
  included: `(Option (Vec (fn [int] int)))`). Its new value is `None`,
  `(Some C)` of a fresh container or of a local (which it moves), or a
  local option (moved); another global's, or a parameter's, is TUR-E0719.
  Read it with a `match`, `(match path (Some v) (vec-len v) (None) 0)`:
  the arm's `v` is the global's own container, so push into it and read it
  there, or lend it to a function that only reads it -- binding it by `let`,
  returning it, storing it, or putting it back with `(set! path (Some v))`
  is TUR-E0720. A call in an arm that reassigns the global leaves `v`
  alive until the `match` is done; the container is freed then. `some?`
  and `none?` only look at the global, but `unwrap`, `unwrap-or` and
  `option-map` hand its container out, so once it is reassigned they are
  refused it (TUR-E0720) -- `match` it instead. A struct global's
  `(Option (Vec int))` field, its own or a nested struct's, follows the
  same rules: a `set!` of the global frees the container the new value
  does not hold, `(set! (.path g) v)` the one the field held, and
  `(match (. g path) ...)` reads it in place.
- **A `^mut` global may be a `defdata` whose constructors hold
  containers** -- `(defdata Mode (Idle) (Drag (Vec int) int) (Pick int))`,
  `(def ^mut mode : Mode (Idle))` -- and a `set!` frees the containers the
  old constructor held, then its node. Its new value is a constructor whose
  containers are fresh or locals (moved), `(Drag (vec-of 1 2) 0)`, a call of
  a function that builds one, or a local of the sum (moved); another
  global's `Vec` in it is TUR-E0719. Reading the global moves it, as it does
  without the flag, so read it with a `match` in place --
  `(match mode (Drag v k) (vec-push! v k) (Idle) nil (Pick n) nil)`, whose
  arms' containers are the global's own, as an optional container's are --
  or lend it, `(total (& mode))` to a `[m : (& Mode)]` that matches it and
  keeps nothing of it. Binding an arm's container by `let`, returning it or
  storing it is TUR-E0720, and so is lending the global to a function that
  does. A `(Result (Vec int) E)` global follows the same rules: a `set!`
  frees the container the old `Ok` (or `Err`) held. So does a struct
  global's field of such a sum, its own or a nested struct's: a `set!` of
  the global frees the containers of the old sum unless the new value holds
  that same sum (`(. g f)`, once -- swapping two fields frees nothing),
  `(set! (.f g) v)` frees the one the field held, `(match (. g f) ...)`
  reads it in place and `(total (& (. g f)))` lends it. A generic
  `defdata` is the same, `(def ^mut bag : (Bag int) (Empty))` of `(defdata
  Bag [A] (Full (Vec A) int) (Empty))`. So is one whose constructors also
  hold a plain struct, `(defdata Shape (Circle Pos (Vec int)) (Nil))` or a
  `(Result (Vec int) Pos)`: a `match` binder of the struct takes a copy, and
  a `set!` frees the box the struct sits in, if it has one. The struct may
  hold containers itself -- `(defdata Mode (Running Game) (Menu int))` of
  `(defstruct Game [items : (Vec int) at : Pos score : int])`, an `(Option
  Game)` or a `(Result Game E)`: a `set!` frees the struct's containers
  too. Its new value builds the struct right there, `(Running (Game
  (vec-new) (Pos 0 0) 0))`, over fresh containers or locals (moved). A
  `match` binder of it is a copy that shares the global's containers: read
  and change them through it in the arm, `(match mode (Running g)
  (vec-push! (. g items) 4) ...)` -- a plain field of it is a value of its
  own -- or lend the binder to a function that keeps nothing of it,
  `(score-of g)` of `[g : Game]`. Returning one of its containers out of
  the arm, or handing the binder to a function that keeps, returns or frees
  one, is TUR-E0720.
  The struct may hold closures as well, or closures alone -- `(defdata Slot
  (Full Handler) (Empty))` of `(defstruct Handler [f : (fn [int] int) n :
  int])`: call one through the binder in place, `((. h f) x)`, as an arm's
  own closure (below). Not yet: a recursive `defdata`, one that holds a
  struct that owns something besides containers and closures, and a
  `^copy` struct of closures, whose copies share them.
- **The constructors may hold closures too** -- `(defdata Act (Run (fn
  [int] int)) (Stop))`, one with a `Vec` and a closure in an arm, an
  `(Option (fn [int] int))` or a `(Result (fn [int] int) E)` global, and a
  struct global's field of one. A `set!` drops the closures the old value
  held, once no call through the global is running, so a closure that
  reassigns the global while it runs is dropped when the call returns. The
  new value's closures are lambdas written there, named functions, calls
  that return a new one, or locals (moved) -- a `defn` parameter is consumed,
  so its callers pass one they own; another global's closure or a lambda's
  parameter is TUR-E0719. Call an arm's closure in place, `(match act (Run
  f) (f x) (Stop) 0)`; returning it or keeping it is TUR-E0720. A sum that
  holds a closure where no place frees it -- a recursive `defdata`, or a
  closure inside a `^copy` struct inside the sum -- keeps what it holds:
  its `set!` leaks the closure it replaces (see "A global no place frees"
  below).
- **A `^mut` global may be a recursive `defdata` of containers** -- a
  stack, `(def ^mut stack : L (Nil))` of `(defdata L (Cons (Vec int) L)
  (Nil))`, or a tree. A `set!` frees the nodes of the old value and the
  containers they hold, except what the new value still holds, so the new
  value may push onto the old one, `(set! stack (Cons (vec-of 1) stack))`,
  pop it, `(set! stack (match stack (Cons v r) r (Nil) (Nil)))`, or replace
  it: a constructor over fresh containers and nodes or locals (moved), or a
  call of a function that builds one. Putting any other part of the old
  value in a new node, or the old value twice, is TUR-E0719. Read it with a
  `match` in place, or lend it by reference to a function that keeps
  nothing of it, `(depth (& stack))` of `[s : (& L)]` -- passed by value
  it would move out of the global; an arm's node or container is the
  global's, so binding one by `let`, returning it or storing it is
  TUR-E0720. A `^thread-local` one's last value is freed at its thread's
  exit. A generic one is the same, at its instance -- `(Stk (Vec int))` of
  `(defdata Stk [T] (Push T (Stk T)) (Empty))`, a `(Tree (Vec int))`. Not
  yet: a recursive `defdata` that holds a closure, a generic one that holds
  itself at another type (`(Nest (Vec A))` in a `(Nest A)`) or another
  generic one's nodes, and one in a struct's field.
- **A global owns only an initial value nothing else holds.** Start it
  from a constructor, a fresh container, `(rc/of ...)`, or a call of a
  function that builds one -- not from another global's option or
  container: `(def ^mut sel : (Option Pos) other-sel)` shares a box
  `other-sel` still holds, and `(Some keep)` a `Vec` the global `keep`
  holds, so such a global is no place and its `set!` frees nothing (see
  the next point). If `other-sel` is itself reassigned, the shared initial
  value is TUR-E0720.
- **A `^thread-local` global's last value is freed when its thread exits**,
  with all it owns: containers, closures, rc counts, optional structs, the
  containers, closures and struct boxes a sum's constructor holds -- the
  containers and closures of a struct in it too -- (and a defdata's node)
  and the boxed parts of a struct.
- **A global no place frees keeps what it holds.** A struct with a field
  that owns something no place describes (a sum that carries a container
  or a closure and is recursive or also holds a struct that owns something
  besides containers and closures; a nested struct that holds an `rc`
  handle), a container whose elements own something no container frees,
  a sum that holds itself at another type, and a global whose initial
  value is another global's are not freed when a `set!` replaces them: the
  old value leaks (until 2026-12-05 the flag refused such a `set!`,
  TUR-E0722, now retired). A read held across the `set!` stays valid. The
  new value must hold nothing another owner frees -- a fresh value, a
  local moved in (using it again is TUR-E0005), a `defn` parameter (which
  the function then consumes, so a setter's callers hand theirs over), or
  a part of the global's own value or of a global without `^mut`; a
  container's element or another `^mut` global's value is TUR-E0719.

## Reassigning an `rc<T>` binding with `set!`

`set!` on an `^mut` binding that holds an `rc<T>` **releases the value it
overwrites**, so the idiomatic reassign-in-a-loop does not leak. What decides
whether you get that for free is the ownership of the value going *in*:

- A fresh `(rc/of ...)` or an explicit `(rc/clone x)` carries its own `+1`.
- A bare **variable** carries one too -- the elaborator treats it as a move and
  suppresses the source binding's auto-drop.
- A bare rc **field read** (`(set! h (.next h))`) carries nothing of its own, so
  it is wrapped in a clone-on-read -- the same treatment a `let` initializer
  already gets for the same borrow shape.

The new value is fully evaluated before the old one is released, so a `set!`
whose value reads the very slot being overwritten is safe, and
`(set! h (rc/of ... (rc/clone h) ...))` takes its `+1` while the old value is
still alive. The release is gated on exactly the scope-exit auto-drop predicate,
so the two can never disagree: a binding whose ownership you manage by hand gets
neither.

`set!` of an `rc<T>` through a `&mut` borrow never reaches codegen -- the type
checker rejects it (`set! type mismatch: cannot assign rc<...> through
&mut rc<?> borrow`).

**Two shapes still leak, deliberately.** Both suppress the auto-drop entirely,
and releasing would be worse than leaking:

- `(set! h h)` -- self-assignment lowers to `h = h` with no auto-drop; a release
  would leave the binding dangling.
- `(rc/drop h)` then `(set! h v)` -- the explicit drop already suppressed the
  auto-drop, so `v` is never released. Releasing the old value here would
  double-free instead. A genuine (if unusual) remaining gap.

## Breaking the cycle

Two `rc<T>` values pointing at each other is the textbook leak: each keeps the
other's strong count above zero, so neither is ever reclaimed. Turmeric gives
you two ways out, and they are not equivalent.

**Prefer `weak<T>`.** Give the back-edge to a weak reference. It holds no
strong count, so the forward edges alone decide the lifetime, and the whole
structure is reclaimed the moment the last strong handle goes -- promptly,
deterministically, with the collector off.

```turmeric
(load "stdlib/weak.tur")

;; parent --.child--> child   (strong: the parent owns the child)
;; child  --.parent-> parent  (weak:   the back-edge owns nothing)
(defstruct ^move Node [tag : int child : rc<Node> parent : weak<Node>])

(defn build-pair [] : int
  (let [child  (rc/of (make-struct Node 2 (null-child) (null-parent)))
        parent (rc/of (make-struct Node 1 (rc/clone child) (null-parent)))]
    (set! (.parent child) (rc/downgrade parent))
    0))
```
```sweet-exp
load "stdlib/weak.tur"

;; parent --.child--> child   (strong: the parent owns the child)
;; child  --.parent-> parent  (weak:   the back-edge owns nothing)
defstruct ^move Node [tag : int child : rc<Node> parent : weak<Node>]

defn build-pair [] : int
  let [child  rc/of(make-struct(Node 2 null-child() null-parent()))
       parent rc/of(make-struct(Node 1 rc/clone(child) null-parent()))]
    set!(.parent(child) rc/downgrade(parent))
    0
```

Reading through the back-edge goes via `weak/upgrade`, which is what makes weak
observation safe rather than merely cheap -- there is no way to read without
first asking whether the value is still there:

```turmeric
(let [o (weak/upgrade w)]
  (if (some? o)
    (let [s (weak/unwrap o)]      ; a NEW strong handle -- ours to release
      (rc/drop s))
    (println "gone")))
```
```sweet-exp
let [o weak/upgrade(w)]
  if some?(o)
    let [s weak/unwrap(o)]      ; a NEW strong handle -- ours to release
      rc/drop(s)
    println("gone")
```

The full surface is `rc/downgrade`, `weak/upgrade`, `weak/unwrap`,
`weak/alive?`, and `weak/drop`, documented in
[stdlib/weak.tur](https://github.com/turmeric-lang/turmeric/blob/main/stdlib/weak.tur). Two rules are easy to miss:

- The rc handed back by `weak/upgrade` is a **new** strong reference. Drop it.
- A `weak<T>` in a local binding is **not** released at scope exit -- call
  `weak/drop`. A `weak<T>` stored in a struct field *is* released for you, by
  the owning value's drop glue.

**The cycle collector is the fallback, not the plan.** `(gc-enable!)` plus
`(gc!)` will reclaim a strong cycle (see `tests/fixtures/gc-collects-strong-cycle`),
but it is opt-in, manually driven, and only sees what the walker sees -- a cycle
routed through an opaque handle or a flat element buffer is invisible to it.
Reach for it when the cycles are genuinely unstructured; reach for `weak<T>`
when you can name which edge is the back-edge, which is most of the time.

## The builtin reference forms

`ref`, `lref`, `rc` and `weak` are compiler builtins -- no import -- documented
one by one in [tur/forms/references](../html/api/tur-forms-references.html).
What each is for:

| Form | What it gives you | Released |
|---|---|---|
| `(ref x)` | a single-owner heap cell, `ref<T>` | when the binding's scope ends, or earlier by `(drop! r)` |
| `(lref/new x)` | a **linear** cell, `lref<T>`: it must be consumed exactly once | by the `deref` that reads it (or a move into a field or call) |
| `(rc/of x)` | a shared, counted cell, `rc<T>`, count 1 | by the last `rc/drop` |
| `(rc/clone r)` | a second owner of the same cell | by its own `rc/drop` |
| `(weak r)` | a non-owning observer, `weak<T>` | see `stdlib/weak.tur` above |

`@r` and `(deref r)` are the same read, on every kind above (and on borrows and
`ptr<T>`). Reading a `ref` or `rc` does not consume it; reading an `lref` does --
that is how an `lref` is used up.

A `ref` or `lref` handed on along one path through an `if` -- moved into
another binding, or passed by value to a call -- must be handed on along
every path that carries on, or the compiler reports TUR-E0104. An `if` with no
else, and `when`, count the path that skips the branch, so
`(when c (sink r))` is refused: one path would have given the cell away and
the other would still free it. A branch that `return`s is exempt, because it
meets no other path. The same holds wherever paths meet: the arms of a
`match` must agree, the second operand of `and` / `or` may not hand a cell on
(it may not run), and neither may a loop body (it may run twice, or never --
TUR-E0101).

```turmeric
(defn main [] : int
  (let [r (ref 41)]
    (println (+ @r 1)))               ; 42 -- r is freed here
  (let [a (rc/of 7.5)
        b (rc/clone a)]
    (println (rc/strong-count a))     ; 2
    (rc/drop b)
    (println (rc/strong-count a))     ; 1
    (println @a)                      ; 7.5
    (rc/drop a))
  (let [l (lref/new 3)]
    (println @l))                     ; 3 -- consuming read frees the cell
  0)
```

```sweet-exp
#lang sweet-exp

defn main [] : int
  let [r ref(41)]
    println({@r + 1})               ; 42 -- r is freed here
  let [a rc/of(7.5)
       b rc/clone(a)]
    println(rc/strong-count(a))     ; 2
    rc/drop(b)
    println(rc/strong-count(a))     ; 1
    println(@a)                     ; 7.5
    rc/drop(a)
  let [l lref/new(3)]
    println(@l)                     ; 3 -- consuming read frees the cell
  0
```

Moving between the two cell kinds:

- `(rc/from-ref r)` moves a `ref`'s value into a new `rc` (count 1) and
  consumes the `ref` -- for a value that starts single-owner and later needs
  sharing.
- `(ref/from-rc r)` goes back, and only when the `rc` is unique: a strong count
  of 1 and no weak observers, checked at run time (it panics otherwise).
- `(rc->ptr r)` borrows a raw `ptr<void>` to the value, valid while the `rc`
  lives; reading through it needs the [unsafe builtins](unsafe-guide.md).

`(ref? x)` and `(weak? x)` answer from the argument's **static** type on both
engines -- they are type queries for generic code and macros, not runtime
inspection of an erased word.

**The builtins or `stdlib/weak.tur`?** For `rc` there is only the builtin
surface. For `weak`, use `stdlib/weak.tur`: `rc/downgrade` is the builtin
`weak`, and `weak/upgrade` / `weak/unwrap` / `weak/alive?` / `weak/drop` are the
only way to read and release one. The builtin `upgrade` is retired -- it is a
compile error naming `weak/upgrade`, which returns an `(Option rc<T>)` holding a
strong handle you release with `rc/drop`.

## Related

- [gc-guide.md](gc-guide.md) -- reference counting, the cycle collector, and the
  stdlib ownership audit
- [stdlib/weak.tur](https://github.com/turmeric-lang/turmeric/blob/main/stdlib/weak.tur) -- the `weak<T>` API
- [stdlib/rcchain.tur](https://github.com/turmeric-lang/turmeric/blob/main/stdlib/rcchain.tur) -- a collection of `rc<A>` the
  cycle collector can trace through, for when the elements can cycle
