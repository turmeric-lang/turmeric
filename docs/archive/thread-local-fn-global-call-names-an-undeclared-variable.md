# Calling a `^thread-local` global that holds a function fails in the C compiler

**Severity: medium (a C build failure with no `.tur` diagnostic; no wrong
code runs).** Found 2026-11-30 while checking the thread model for
[owned-containers-plan](../upcoming/owned-containers-plan.md).

**Fixed 2026-12-01.** The call paths now spell the callee through
`callee_name_for_binding` (`src/compiler/emit_core.c`), which reads a
`^thread-local` global through `__tur_tl_get_<name>()` as a value read does.
`(let [h hook] (h 2))` had the same failure: the alias is propagated to the
global, so it took the same path. Two more gaps turned up on the way and are
fixed with it:

- **A lambda that reads or `set!`s a thread-local** is emitted before the
  global's accessors are defined, so it called an undeclared function. The
  accessors are now declared right after the per-thread block
  (`src/compiler/emit_module.c`).
- **`(set! hook v)` with a function value in an `int64_t` local** passed it
  to the setter's `void *` parameter. The store now goes through
  `emit_store_int_ptr_bridge`, as the initializer's return does
  (`src/compiler/emit_stmt.c`).

Pinned by `tests/fixtures/thread-local-fn-global-call` (two threads, each
installing and calling its own closure; compiled and `tur jit`) and
`tests/fixtures/owned-global-thread-local-dropped` (the owned-containers
flag, where a `^thread-local` global holding a closure is now a place).

## Repro

```turmeric
(defn zero [x : int] : int 0)
(def ^thread-local ^mut hook : (fn [int] int) zero)
(defn main [] : int
  (println (hook 1))
  0)
```

```
error: 'hook_5' undeclared (first use in this function)
```

A `^thread-local` global of a scalar type works: `(def ^thread-local ^mut
counter 0)`, set and read, prints what it should.

## Root cause

A thread-local global has no C variable of its own. It lives in a per-thread
block and is reached through generated accessors:

```c
static void * __tur_tl_get_hook_5(void) { ... return b->v_hook_5; }
static void __tur_tl_set_hook_5(void * v) { ... }
```

The call through the global does not use them. It names the variable a plain
global would have:

```c
int64_t __ps_203 = ((*( tur_thunk_int64_t_int64_t_t *)((void *)(intptr_t)(hook_5)))
                        ((void *)(intptr_t)(hook_5), INT64_C(1)));
```

So the fat-dispatch call path reads a global callee by its C name, where a
value read of the same global goes through `__tur_tl_get_<name>()`.

## Fix directions

- Route the callee of a call through a `^thread-local` global through the
  getter, once, into a temp (the call names it twice: as the thunk's source
  and as the env).
- Until then, refuse the call with a diagnostic that says to bind the global
  to a local first.

Not checked then: whether binding it to a local first (`(let [h hook] (h 1))`)
works. It did not (see above).

This matters to the plan because `^thread-local` is the one kind of global
whose in-use counter needs no synchronization.
