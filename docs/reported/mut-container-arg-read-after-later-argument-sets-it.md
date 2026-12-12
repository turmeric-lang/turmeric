# mut-container-arg-read-after-later-argument-sets-it

Severity: low (the compiled engines disagree with the interpreter; flag off,
no diagnostic). A `^mut` local holding a container, passed as an earlier
argument, is read after a later argument has run. A later argument that
`set!`s the local therefore changes the value the call receives, on the
compiled path and the JIT, while `--interpret` reads it in place.

## Repro

```turmeric
(defn pick [a : (Vec int) i : int] : int (vec-get a i))
(defn sum2 [a : int b : int] : int (+ (* 10 a) b))
(defn main [] : int
  (let [^mut v (vec-of 1 2)]
    (println (pick v (do (set! v (vec-of 7 8 9)) 0))))   ; run/jit 7, --interpret 1
  (let [^mut x 1]
    (println (sum2 x (do (set! x 5) 0))))                ; 10 on all three
  0)
```

The `int` local is spilled ahead of the later argument (`__t216 = x_14`),
but the Vec local is emitted as the text `v_11` inside the call, after the
hoisted `set!`.

## Root cause

`emit_arg_keep_order` (`src/compiler/emit_core.c`) and the saffron operand
hoist (`src/compiler/elab_call.c` ~875) spill an earlier argument that reads
mutable state only when `type_kind_is_order_spillable` (`src/compiler/expr.c`
688) accepts its kind: scalars only. "An aggregate is left alone (its copy is
an ownership question)." A container, though, is one word (a pointer to its
block), and so is any heap ADT, so copying it is a plain read.

## Fix directions

1. Accept the one-word heap kinds in the spill: a container, a heap ADT, an
   `rc`, a `ptr<T>` and a closure handle. Copying the word adds no owner, so
   the scope still frees the local as before. Expect a codegen snapshot
   regen.
2. Under `--enable=owned-containers` a write to the local beside a read of it
   frees the old container. The owned walk refuses that shape today: the
   captured-cell check (`ov_cell_touches`) and R2 for a place. Once the
   order is fixed, R2 still holds; only the value read changes.
