# A sum read after a binder of it was moved into a container that died first

> **Status: fixed 2026-12-17.** After a `match` moves a part of a value out,
> the value is checked as R2 checks a borrowed element read: TUR-E0720 when
> it is kept, or read after the container that took the part may have
> dropped it. See [Resolution](#resolution).

**Severity:** medium -- a use-after-free, but only under
`--enable=owned-containers`. With the flag off the program prints the
right answer.

Under the owned-containers flag, a `match` arm that moves a container
binder out of the sum it matched -- `(Drag v k) (vec-push! kk v)` -- hands
the binder to the receiving container, which frees it when it is dropped.
Nothing records that the sum itself is now partly moved. So a later read of
the sum (here `weight`, through its `^borrow` parameter) reaches the field
after the container that took it has freed it, if that container is
dropped first.

Found 2026-12-17 while probing later reads of a parameter for
[sum-with-container-arm-node-never-freed](../reported/sum-with-container-arm-node-never-freed.md).
A build from before this branch's owned-containers work behaves the same,
so this is older than the later-read hand-off.

## Repro

```turmeric
(defdata D (Drag (Vec int) int) (Stop))

(defn weight [^borrow d : D] : int
  (match d
    (Drag v k) (+ (vec-len v) k)
    (Stop)     0))

(defn f [n : int] : int
  (let [d (Drag (vec-of 1 2 3) n)]
    (let [kk (:: (vec-new) (Vec (Vec int)))]
      (match d
        (Drag v k) (vec-push! kk v)
        (Stop)     nil)
      0)
    (weight d)))

(defn main [] : int
  (println (f 2))
  0)
```

`tur --interpret` prints `5`, and so does the compiled program with the
flag off. With `--enable=owned-containers` and ASan the compiled program
stops with `heap-use-after-free` in `vec_hylen`, called from `weight`. The
inner `let` drops `kk`, which frees the `Vec` it took from `d`. The same
happens when `d` is a consumed parameter instead of a `let` local.

The receiving container must die before the read. When `kk` lives as long
as the read -- the same `let` -- its drop runs after the read and the
program is right. Moving the binder twice, or reading `v` itself after the
push, is refused as TUR-E0005.

## Root cause

The owned pass marks the binder moved (`OV_MOVED`,
`src/compiler/elab_owned.c:69`), which is what makes a second use of `v` a
TUR-E0005. The binder is a field read out of the scrutinee's node, and the
scrutinee binding carries no record that one of its fields was moved. A
later lend of the scrutinee is therefore accepted, and the borrowing
callee reads the field.

## Fix directions

- Record a partial move on the scrutinee's binding when a `match` arm
  moves one of its container binders, and refuse a later read of the
  scrutinee as use-after-move (TUR-E0005, naming the field), as a move of
  the whole sum is refused.
- Or, where the read must stay legal, make the move step back: have the
  push take a copy, or keep the binder lent so that the sum's own drop
  frees the field.

## Resolution

The fix follows the first direction above, but narrower than "any later
read": after the move the value borrows the receiving container's element,
so the plan's R2 applies to it as it does to a `let` bound to `(vec-get kk
0)`. `ov_moved_part_reads` (`src/compiler/elab_owned.c`, called from
`elab_owned_check_reads`) finds each binder of a `match` that R1 moved (its
`owned_moves`, or a field moved out of it, `owned_binder_taken`). For each
one it does three things:

- It walks up from the move to the store that took it, through any
  constructors around it, to find the container it went into.
- It collects what runs after the move, in evaluation order, up to the
  value's own `let`.
- It checks the scrutinee there with R2's two walks. `ov_g_ok` refuses a
  keep: returned, stored, pushed whole, captured. `ov_order` refuses a use
  after the container may have dropped the element. That covers a
  `vec-pop!` or a `vec-set!` on it, a call that may do one, and the end of
  the container's `let`.

The end of the container's `let` comes from the tree structure, not from
its drop glue, so `tur --interpret` refuses the same programs. A global
container goes through R2's place check. Drop glue the hand-off placed
names the value without reading the moved part, so the walks skip it.

The check repeats for each value the scrutinee is itself a binder of, so a
part moved out of a nested `match` makes the outer value unreadable in the
same way.

A part moved into anything else (a callee's `^own` parameter, a `vec-of`)
leaves the value unreadable after the move. This check cannot follow where
that part went.

Still accepted, and freed by the take hand-off: reads while the container
holds the part. That covers `owned-take-param-read-after` and
`owned-take-param-read-after-paths`, and a push into a global that nothing
after it takes from.

A lambda that captures the value after the move is refused, even one its
`let` only calls. R2 accepts such a lambda only over a container view, and
the value here is a sum.

R1 now records where each binder of a `match` moves (`ov_note_move`) on
every path that moves one: a node built over it, a closure owner, a sum
value. Before, only a plain argument was recorded.

Fixtures (all `--enable=owned-containers`, checked on both engines):
`errors/owned-binder-moved-out-then-sum-read` (the repro: the container's
`let` ended), `errors/owned-binder-moved-out-then-sum-kept` (the value
returned), `errors/owned-binder-moved-out-receiver-popped` (a `vec-pop!`
before the read), `errors/owned-binder-moved-out-in-new-node` (the part
moved inside a new node) and `errors/owned-binder-moved-out-into-callee`
(a part handed to an `^own` parameter).
