# An effectful serial-shift context callee is refused under an `if`, and runs with no handlers under `resume-cont!`

**Severity:** low (a compile-time TUR-E0706 for the first; a run-time
"unhandled effect" for the second, with an easy rewrite for both).

The residue of
[serial-receiver-effect-under-if-closure-or-leaf](../archive/serial-receiver-effect-under-if-closure-or-leaf.md),
which lowered an effect escaping a serial-shift CONTEXT callee: such a callee
is a frame of the continuation, it runs when the continuation is resumed, and
its effect reaches the handlers around the resume.  Two places do not carry
that.  Found 2026-11-29 while landing it; `main` after that change.

## 1. An `if` in the context

```turmeric
(load "stdlib/serial.tur")
(defeffect Ask [] : int)
(defn bump [h : int] : int (+ h (perform (Ask))))
(defn recv [k : serial-cont] : int (k 1))
(defn run [c : bool] : int
  (serial-reset (bump (if c (serial-shift recv 0) 5))))
(defn main [] : int
  (println (handle (run true) (Ask [] r) (resume r 10)))
  0)
```

```
error [TUR-E0706]: 'bump' is a frame of this serial-shift's continuation, and an effect escapes it ({Ask}), in a context that cannot carry it
```

`tur --interpret` prints 11.  Pinned by
`tests/fixtures/errors/serial-shift-context-callee-effect`.

**Root cause.**  With an `if` in the context, the pure arm's value is run
through the OUTER frames at the reset site (`emit_cloneable_pure_arm`,
`src/compiler/emit_cps_ir.c`), by calling each frame function directly; a
colored frame is a `DKK_RESUME_FRAME` wrapper that needs the chain past it.
`build_marshal_reset` (`src/passes/cps_ir.c`) refuses `any_colored && saw_if`.

**Fix direction.**  Deliver the pure arm's value into the same chain the
outward call runs into: build the outer frames over the lifted rest and
`dk_run` them from the arm (the shape-1 fix already lifts the rest as a
resume frame for this purpose).  Only the outer frames above the `if` need
it; frames inside the shift's arm are unaffected.

## 2. `resume-cont!` and `serial-resume-owned`

Both are inline-C stdlib functions (`stdlib/workflow.tur`,
`stdlib/serial.tur`) that rebuild or take a chain and run it with
`tur_serial_cont_resume`, i.e. `dk_invoke` on a fresh standalone chain.  A
colored frame in it performs with no handler on that chain:

```turmeric
;; with `saved` the bytes of a continuation whose frame performs Ask
(handle (resume-cont! saved 2) (Ask [] r) (resume r 40))
```

```
tur: unhandled effect: Ask (tag 2)
```

and TUR-W0033 says the handler is unreachable.  `(k v)` on the rebuilt
continuation (`bytes->serial-cont`), followed by `serial-cont-free`, does
reach it: a function that resumes a rebuilt continuation is charged with
every context callee's row and resumes on its own continuation.

**Fix directions.**

- Give the two a Turmeric body built on `(k v)`.  The catch is ownership:
  they free the chain after the resume, and in a colored body that free sits
  in a join a multi-shot handler can run twice.  A composing runtime helper
  that splices the resumer's continuation into the chain it OWNS (rather
  than a copy, as `tur_serial_cont_resume_into` does) and lets the reap list
  free it once would avoid both the copy and the double free.
- Short of that, charge every caller of `resume-cont!` /
  `serial-resume-owned` with the program's frame row and warn, so the
  TUR-W0033 is not the only hint.
