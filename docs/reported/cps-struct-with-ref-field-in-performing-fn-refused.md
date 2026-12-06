# A struct with a `ref` field is refused in a performing function

**Severity: low (false refusal, compiled path).** No wrong answer and no
leak: the program does not build. `tur --interpret` runs it. Filed
2026-12-06 while fixing
[multishot-owned-local-dropped-once-per-run](../archive/multishot-owned-local-dropped-once-per-run.md),
whose TUR-E0500 note would otherwise have suggested lending the struct as a
workaround.

## Repro

```turmeric
(defeffect Choose [] : int)
(defstruct Hold [n : int r : ref<int>])

(defn straight [^borrow h : Hold] : int
  (let [v (perform (Choose))]
    (+ (.n h) v)))

(defn main [] : int
  (let [h (Hold 1 (ref 100))]
    (println (handle (straight h) (Choose [] k) (resume k 10))))
  0)
```

`tur run`: "this effect operation has no lowering here" at the `perform`, and
"this `handle` has no lowering here" in `main`. It should print `11`, which
`tur --interpret` does. A one-shot handler is enough; nothing here is
`^multishot`.

`TUR_TRACE_EVICT=1`:

| Spelling of the parameter | `straight` | `main` |
| --- | --- | --- |
| `[^borrow h : Hold]` | BODY-TAINT | BODY-STRUCT-CORE |
| `[h : Hold]` | SIG-REJECT | SIG-TAINT |
| `[h : Hold]` with `Hold [n : int m : int]` | accepted | accepted |

So it is the `ref<int>` field, not the borrow: a struct of plain fields
crosses the same signature.

## Root cause (not yet traced to a line)

The CPS backend's admission gates (`fn_sig_ok`, `cap_add`, and the struct
core walk in `src/compiler/emit_cps_ir.c`) accept a by-value struct whose
fields are words the frame copy may duplicate freely. A `ref` field owns a
heap cell that the struct's drop glue frees, so it is neither a plain word
nor one of the owning kinds the backend threads (an rc lent by
`rc_read_param_mask`, a recursive sum's spine, a closure sum). The local in
`main` evicts for the same reason (BODY-STRUCT-CORE).

## Fix directions

- Admit a `^borrow` (or lend-inferred) struct parameter whose owning fields
  are only read: the caller keeps the struct and drops it, so the CPS side
  can carry the header as a borrowed bundle of words, as
  `byval_fnfield_only_product` does for a recursive sum.
- Admit the owning local in a handle-installing function by reaping it at
  the entry boundary, as a recursive sum's `let` local is (reap kind 5).
