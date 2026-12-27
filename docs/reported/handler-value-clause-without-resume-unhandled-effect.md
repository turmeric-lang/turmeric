# A handler value whose clause does not resume aborts the compiled program with "unhandled effect"

**Severity:** medium (abort at run time, no flags needed; the interpreter
gives the right answer). Found 2026-12-21 writing probes for TUR-W0730
([owned-signatures spike](../upcoming/owned-signatures-spike-plan.md)).

## Repro

```turmeric
(defeffect Ask [n : int] : int)
(defn main [] : int
  (let [h (handler (Ask [n] k) (+ n 100))]
    (println (with-handler h (+ 1 (perform (Ask 5))))))
  0)
```

```sh
./build/tur build hv3.tur -o /tmp/hv3 && /tmp/hv3
# tur: unhandled effect: Ask (tag 2)        -- abort, exit 134
./build/tur --interpret hv3.tur
# 105
```

The same clause written in a `handle` form, `(handle (+ 1 (perform (Ask 5)))
(Ask [n] k) (+ n 100))`, prints 105 compiled. The same handler value with a
clause that resumes, `(handler (Ask [n] k) (resume k (+ n 100)))`, works
compiled, including when the perform is in a function `with-handler`'s body
calls. So the failure needs a first-class handler value (`handler` /
`with-handler`) and a clause that returns without resuming.

## Root cause

Not investigated. The message comes from the DK runtime's perform when it
finds no handler frame (`src/runtime/cps_prompt.c` around line 265, and the
generated copy in `src/runtime/generated/tur_rt_split.c` around line 2899).
A first guess: the lowering of `with-handler` installs the handler value's
table in a way that an abortive clause's return path does not unwind to, or
the clause is lowered as resuming and its return value lost; compare how
`EX_HANDLE` and `EX_WITH_HANDLER` reach `CT_HANDLE` in
`src/compiler/emit_cps_ir.c`.

## Fix directions

- Lower `with-handler` with a value-held clause as `handle` lowers the same
  clause; a fixture with an abortive clause (inline perform and perform in
  a callee) pins it.
- Until then, the owned-sig pass's TUR-W0730 already counts a handler
  value's non-resuming clause (`abort_cases` in `elab_ownsig.c`, as "any
  effect"), so the warning is right once the program runs.
