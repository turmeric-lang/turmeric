# `defer` of a linear value's consume counts as consuming it where the `defer` is written

> Status: resolved 2026-12-24. A `defer` that is a statement of the `let` or
> function body binding a linear value consumes it at scope exit. See
> "Resolved" below.

**Severity:** low (an expressiveness gap: no way to write "release this at
scope exit" for a `^linear` handle).

Found 2026-12-15 executing the
[manifold spice plan](../upcoming/spices/manifold-spice-plan.md).
tur-manifold's `with-solid` binds the body's value so it can free the solid
afterwards, which makes a body that ends in a void call TUR-E0023. A
`defer`-based macro would lift that, but the linearity checker rejects it.
Verified on `main` at `08a1894`.

## Repro

```turmeric
(defopaque ^linear H :int)
(defn h-new [n : int] : H
  ```c
  #include <stdlib.h>
  int64_t *p = malloc(sizeof *p); *p = n; return (intptr_t)p;
  ```)
(defn h-free [h : H] : void
  ```c
  #include <stdlib.h>
  free((void *)(intptr_t)h);
  ```)
(defn h-peek [^borrow h : H] : int
  ```c
  return *(int64_t *)(intptr_t)h;
  ```)

(defn shout [] : void
  (let [h (h-new 7)]
    (defer (h-free h))
    (println (h-peek h))))           ; TUR-E0101: 'h' used after being consumed
```

The deferred `(h-free h)` runs at scope exit, after `h-peek`, but is counted
as the consume at the point the `defer` is registered.

## Root cause

`elab_defer` (dispatched from `src/compiler/elab_call.c:6815`) elaborates the
deferred body in place, so its consumes enter the linear state there.

## Fix directions

Elaborate a `defer` body's linear effects at the end of its scope -- after the
rest of the block, on every exit path -- which is when it runs. A linear value
consumed by a `defer` is then owed by the block until scope exit and spent
there; using it after the `defer` is fine, consuming it a second time anywhere
is TUR-E0101.

## Resolved (2026-12-24)

`shout` above compiles, prints `7` and frees `h` once.

A `(defer ...)` that is itself a statement of a `let` body, a `defn` body or a
`fn` body is registered on every path through that scope and fires when it
ends. What such a defer consumes of the scope's OWN linear bindings (the
`let`'s names, the function's parameters) is now consumed there:

- `elab_defer` (`src/compiler/elab_forms.c`) elaborates its body as before,
  then hands back each of those bindings the body consumed and marks it
  `is_linear_deferred` (`src/compiler/expr.h`).
- The scope's own exit (`elab_spend_deferred_linear`, called from `elab_let`
  and from the two function-body loops in `elab_fns.c`) spends it, before the
  TUR-E0100 "dropped without being consumed" check.

So after the `defer` the value can be borrowed (`(h-peek h)`) for the rest of
the body, an early `return` included. Consuming it again is TUR-E0101, reported
at the defer: by the body ("is consumed by this defer, which runs at scope
exit, and is consumed before that as well") or by a second defer ("is consumed
by an earlier defer of this scope").

What still counts where it is written, on purpose:

- a `defer` in an inner scope (`(let [h ..] (let [x 1] (defer (h-free h)) ..)
  (h-peek h))`): it fires when the inner scope ends, so the outer use is a use
  after the free, and is TUR-E0101 as before;
- a `defer` that is not a statement of the scope -- under an `if`, a `when`, a
  `do`, or produced by a macro call in statement position -- which may be
  registered on some paths only (TUR-E0104 for the `if` shape, as before). A
  macro that expands to the whole `let` with the `defer` as a statement, which
  is what a `with-solid` wants, gets the new behaviour.

Pinned by `tests/fixtures/defer-linear-consume-at-scope-exit` (leak-checked:
a `let`, two defers with an early return, a `defn` parameter, a `fn`
parameter, a `let` in a loop) and by `errors/defer-linear-consumed-before-scope-exit`,
`errors/defer-linear-two-defers` and `errors/defer-linear-in-inner-scope-used-after`.

Found on the way, and filed:
[linear-value-borrowed-by-closure-outlives-its-consume](../reported/linear-value-borrowed-by-closure-outlives-its-consume.md).
