# A generic function's function result, called at once in a continuation-style function, is assigned to an `int64_t` without a cast

> Status: open. Found 2026-12-25 while testing owned-sig's function
> parameters. It is the base compiler: no flag is needed.

**Severity: medium.** gcc 13 prints `-Wint-conversion` and builds; clang 18
refuses the C (`incompatible pointer to integer conversion`), so the program
does not build there. The lambda the call returns is also never freed (24 B
a call), with `--enable=owned-sig` too, where nothing says so.

## Repro

```turmeric
(defn gn [A] [f : (fn [A] A)] : (fn [A] A) (fn [x : A] : A (f (f x))))
(defn mk [f : (fn [int] int)] : (fn [int] int) (fn [x : int] : int (f x)))
(defn ap [m : (fn [(fn [int] int)] (fn [int] int)) i : int] : int
  ((m (fn [x : int] : int (+ x i))) 1))
(defn body [i : int] : int
  (+ (ap mk i) ((gn (fn [x : int] : int (+ x i))) 1)))
(defn main [] : int
  (println (body 3))
  0)
```

```
$ CC=clang tur build g.tur -o g
g.c:12145:31: error: incompatible pointer to integer conversion assigning
      to 'int64_t' (aka 'long') from 'void *' [-Wint-conversion]
```

The line is, in `body`'s continuation `body_j0`:

```c
_un_uncall_unhead_un39_40 = gn((int64_t)(intptr_t)__t3); /* cps->direct */
```

`body` is emitted in continuation style because `ap` calls a function value.
With `(+ 0 ((gn ...) 1))`, where `body` is emitted directly, the call is
`void * __ps = (gn(...));` and there is no warning; with `mk` (not generic)
in `gn`'s place the continuation-style line has its cast.

## Cause

Not traced. `gn : (fn [A] A) -> (fn [A] A)` is emitted once, returning
`void *`; the continuation-style emitter's "cps->direct" call writes the
result into the hidden call-head local, declared `int64_t`, without the
`(int64_t)(intptr_t)` the direct emitter and the non-generic case write.
The same local is never handed to `__dk_reap_closure`, which is the leak.

## Fix directions

- Cast the result at the "cps->direct" assignment as the other paths do.
- Reap the call-head local when the call's result is a fresh function value
  (`cps_fresh_call_env_freeable` for a generic callee).

## A second shape, 2026-12-26: a fresh-closure argument bound under a `perform`

Found while testing owned-sig's function arguments; no flag is needed,
and it is the same on the compiler before the 2026-12-25 merge.

```turmeric
(defeffect Ask [n : int] : int)
(defn adder [a : int] : (fn [int] int) (fn [b : int] : int (+ a b)))
(defn twice [g : (fn [int] int) x : int] : int (g (g x)))
(defn c1 [i : int] : int (twice (adder (perform (Ask i))) 2))
(defn main [] : int
  (println (handle (c1 7) (Ask [n] k) (resume k (+ n 1))))
  0)
```

gcc 13 builds it and it prints 18, as the interpreter does, with

```
In function 'c1_rf0':
warning: assignment to 'int64_t' from 'void *' makes integer from pointer
without a cast [-Wint-conversion]
    _un_unborrowc_un71_72 = adder(__t1); /* cps->direct */
```

and clang 18 refuses it (`CC=clang tur build`: `incompatible pointer to
integer conversion assigning to 'int64_t' from 'void *'`), so the
program does not build there. The local is the `__borrowc` the elaborator binds a fresh-closure
argument to (`hoist_fresh_closure`, `src/compiler/elab_call.c`); here
its init is delivered by a cps->direct call in a resumed frame, and that
assignment has no cast. The closure is also never freed (24 B a call,
with and without `--enable=owned-sig`).

