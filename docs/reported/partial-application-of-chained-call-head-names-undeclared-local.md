# A chained call on a partial application emits C that names an undeclared local

> Status: open. Found 2026-12-26 writing attack shapes for owned-sig's
> curried-chain work. It is the base compiler: no flag is needed, and it
> is the same on the compiler before the merge of 2026-12-25.

**Severity: medium.** The build fails in the C compiler; nothing runs
wrong. The interpreter runs the program and prints 8.

## Repro

```turmeric
(defn add3 [a : int b : int c : int] : int (+ a (+ b c)))
(defn main [] : int
  (println (((add3 1) 5) 2))
  0)
```

```
$ tur build chain.tur -o chain
chain.c: In function '__pap26':
error: '_un_uncall_unhead_un18_19' undeclared (first use in this function)
$ tur --interpret chain.tur
8
```

These build and print 8:

| Shape | Result |
| --- | --- |
| `(let [f (add3 1) g (f 5)] (g 2))`, each step a named local | builds, 8 |
| `((add3 1 5) 2)` | builds, 8 |
| `((add3 1) 5 2)` | builds, 8 |
| `(((add3 1) 5) 2)` | does not build |

## Cause

`(add3 1)` is a partial application, and the elaborator binds a call head
that is itself a call to a local, `__call_head_N` (`elab_call.c`,
`elab_call_head_expr_inner`). `((add3 1) 5)` is then a partial
application of that local, a function VALUE with one argument still
owed. Its wrapper (`__pap26`) keeps the argument it was given in its
environment and calls the head by the local's C name:

```c
struct __pap_env_s_28 { tur_thunk_int64_t_int64_t_t __fn; int64_t __papc20; };
static int64_t __pap26(void * __pap_env_24, int64_t __papr22) {
    ...
    return (*(tur_thunk_int64_t_int64_t_int64_t_t *)(_un_uncall_unhead_un18_19))
        (_un_uncall_unhead_un18_19, __env___pap_env_s_28->__papc20, __papr22);
}
```

The local lives in `main`, not in the wrapper, and the environment has
no slot for it. With a user-named local (`f`) the head is captured and
the program builds, so the gap is the `__call_head_N` local of a
partial application of a function value.

## Fix directions

- Capture the head in the wrapper's environment when it is a local, as
  the named-local shape already does; find why a `__call_head_N` local
  is not seen as a capture (it is made after the free-variable walk, or
  the walk skips names with that prefix).
- Who frees the head's closure then has to be decided with it: the
  wrapper's environment would hold it, and `main` drops it today
  (`TUR_CLOSURE_DROP` at the scope's end), which would be a free under a
  live wrapper once the capture is real.
