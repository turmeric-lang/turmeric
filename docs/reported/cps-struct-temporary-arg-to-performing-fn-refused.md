# A struct temporary with an owning field, passed to a performing function, is refused

**Severity: low (false refusal, compiled path).** Filed 2026-12-11 while
narrowing
[struct-temporary-with-owning-field-passed-by-value-leaks](struct-temporary-with-owning-field-passed-by-value-leaks.md).
`tur --interpret` runs it.

## Repro

```turmeric
(defeffect Choose [] : int)
(defstruct Hold [n : int r : ref<int>])
(defn straight [^borrow h : Hold] : int
  (let [v (perform (Choose))]
    (+ (.n h) (+ v (deref (.r h))))))
(defn main [] : int
  (println (handle (straight (Hold 1 (ref 100))) (Choose [] k) (resume k 10)))
  0)
```

"this `handle` has no lowering here"; `TUR_TRACE_EVICT=1` reads
`BODY-STRUCT-CORE main`. The same with a plain `[h : Hold]` parameter (lent
since 2026-12-11), and the same before that change. Bind the struct in a
`let` outside the `handle` and it lowers
(`cps-lent-struct-param-with-owning-field`).

## Root cause (not traced)

The handled body's argument is an ANF temporary of a by-value struct whose
drop glue frees a field; the struct core check admits such an aggregate only
as a variable lent to a `^borrow` / lent parameter (`call_args_ok`,
`emit_cps_ir.c`), and the temporary has no binding the frame owns.

## Fix directions

Own the temporary in the frame that builds it: bind it before the `handle`
(it is evaluated before the handler runs anything), or reap it at the entry
boundary as a recursive sum's `let` local is (reap kind 5).
