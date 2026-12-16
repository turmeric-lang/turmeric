# `defer` of a linear value's consume counts as consuming it where the `defer` is written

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
