# A function parameter returned as `ptr<void>` does not compile, or is a different pointer depending on how the erasure is written

> Status: open. Found 2026-12-26 while writing shapes to attack the
> owned-sig pass ("Step 8, nineteenth and twentieth parts" of
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).
> It is the base compiler: both shapes are the same with no flag.

**Severity: medium.** One shape is C that does not compile. The other is
a segmentation fault in compiled code, behind a cast from `ptr<void>`
back to a function type, which nothing checks. The interpreter runs both
right.

## Shape 1: a plain function-typed parameter returned as `ptr<void>`

```turmeric
(defn idn [f : (fn [int] int)] : ptr<void> f)
(defn main [] : int
  (idn (fn [x : int] : int x))
  (println 1)
  0)
```

`tur build`: `error: incompatible types when returning type
'tur_poly_fn_t' but 'void *' was expected`. `tur --interpret` prints `1`.
The type checker accepts the implicit erasure of a function to
`ptr<void>` at the return, and the emitter returns the two-word
`{code, data}` pair a plain function-typed parameter is where a pointer
is declared.

## Shape 2: a `^fat` parameter, erased by a written cast

```turmeric
(defn adder [k : int] : (fn [int] int)
  (fn [x : int] : int (+ x k)))
(defn idp [^fat f : (fn [int] int)] : ptr<void> f)
(defn idc [^fat f : (fn [int] int)] : ptr<void> (:: f ptr<void>))
(defn callp [p : ptr<void> a : int] : int
  ((:: p (fn [int] int)) a))
(defn main [] : int
  (println (callp (idp (adder 7)) 2))
  (println (callp (idc (adder 7)) 2))
  0)
```

Expected `9` twice, which `tur --interpret` prints. Compiled: `9`, then a
segmentation fault.

The two functions differ only in `f` against `(:: f ptr<void>)`, and
they return different things:

```c
static void * idp(int64_t f) {
        return (void *)(intptr_t)f;
}
static void * idc(int64_t f) {
        void *__t208 = malloc(sizeof(void *) + 2 * sizeof(int64_t));
        *(void (**)(void *))__t208 = 0;
        int64_t *__t207 = (int64_t *)((char *)__t208 + sizeof(void *));
        __t207[0] = (int64_t)(intptr_t)__tur_fatshim1;
        __t207[1] = (int64_t)(intptr_t)f;
        void *__t209 = __t207;
        ...
```

`idp` returns the handle. `idc` wraps the handle in a second box (a shim
over it) and returns that box's payload. `callp` calls what it is given
as a handle, so the second is a jump through the wrong word. The second
box is also never freed.

## Root cause

Not located to a line. The written cast of a `^fat` function to
`ptr<void>` is lowered as "a function value on its way to a place that
wants a fat handle" and boxed again; the implicit erasure at the return
is a plain pointer cast. The comments at `src/compiler/elab_call.c:14114`
and `:14152` describe the same double boxing for a call argument, where
it is avoided.

## Fix directions

- One lowering for a function erased to `ptr<void>`, written or
  implicit: the handle itself when the value is one already.
- Shape 1: either refuse the implicit erasure of a `{code, data}` pair
  to a pointer, or box it as a call into a `^fat` parameter does.
- A fixture with both shapes, compiled and interpreted.
