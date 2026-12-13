# A struct with a `ref` field is refused in a performing function

**RESOLVED 2026-12-11.** A plain by-value parameter, `[h : Hold]`, whose body
only reads the owning field (a `deref` of a `ref`, a count or deref of an
`rc`) is lent now: `rc_read_param_mask` (`elab_fns.c`) covers a struct with a
`ref` field as it did one with an `rc` field, the caller lends its local to
such a slot instead of moving it (`elab_call.c`, beside the bare-`rc` lend),
and the CPS gates treat the parameter as a `^borrow` one (`rc_lent_word`,
`emit_cps_ir.c`): it crosses the signature, a continuation env and a call
slot as words, and the function frees nothing. The repro prints `11` on both
engines. Fixture `cps-lent-struct-param-with-owning-field` (a `ref` and an
`rc` field, a helper that only reads, a multi-shot resume; leak-checked).

Found on the way, and fixed in the same change: the direct path leaked that
struct's box (the caller moved it, the callee never freed it), and a `let`
local's field drop freed boxes it no longer owned --
[ref-field-moved-out-of-struct-local-freed-twice](ref-field-moved-out-of-struct-local-freed-twice.md).

Still refused, by design: a parameter whose body KEEPS the field (moves it
out, stores it, returns it, captures the struct in an escaping lambda). It
owns the box then, and the backend threads no owning by-value aggregate.
That shape has no report of its own; nothing has needed it.

**Narrowed 2026-12-10: a struct LENT to a `^borrow` parameter is fixed.**
`call_args_ok` (`emit_cps_ir.c`) admits a by-value aggregate whose drop glue
frees an owning field when the callee's parameter is `^borrow`: the callee
never drops it, so the call hands it the words and the caller keeps it
(fixture `cps-borrowed-struct-with-owning-field`, a `ref` and an `rc`
field, leak-checked). **Left:** the same struct as a plain by-value
parameter, `[h : Hold]` (SIG-REJECT), which owns it.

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

## Root cause (traced 2026-12-10)

An `rc<int>` field is refused the same way (`(Hold 1 (rc/of 100))`); a bare
`ref` local in the same `main` lowers. `straight` is only BODY-TAINT -- it
shares `Choose` with `main` -- and `main` fails the structural core check
at its `CT_HANDLE`, whose four gates read (temporary trace, 2026-12-10)
`slot=1 delim=0 cont=1 caps=1`: the **handled body** `(straight h)` is the
rejection. `handle_delim_ok` -> `tailcall_args_ok` -> `call_args_ok` asks
`atom_ok` of `h`, and `slot_ok_t` admits a by-value aggregate only through
`slot_box_ty`, which refuses one whose drop glue frees something -- a frame
copy of it could be dropped twice. A `^borrow` parameter never drops it, so
for this call the copy is a borrowed bundle of words; the gate does not
know the parameter lends.

## Earlier notes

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
