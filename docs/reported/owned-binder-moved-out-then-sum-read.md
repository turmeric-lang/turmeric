# A sum read after a binder of it was moved into a container that died first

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
[sum-with-container-arm-node-never-freed](sum-with-container-arm-node-never-freed.md).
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
