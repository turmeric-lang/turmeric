# An escaping effect in a serial-shift context is refused under an `if`, in a capturing receiver, or in a leaf

**RESOLVED 2026-11-29.**  Shapes 1 and 2 were fixed 2026-10-03; shape 3 (a
leaf) is lowered now, with the semantics decided the same day: a leaf's
effect reaches the handlers of whoever RESUMES the continuation.  See
"Shape 3: lowered 2026-11-29" below.  Two residues are filed on their own:
an `if` in a context with an effectful leaf, and `resume-cont!` /
`serial-resume-owned` running such a chain with no handlers
([serial-leaf-effect-under-if-or-standalone-resume](../reported/serial-leaf-effect-under-if-or-standalone-resume.md)).

**Severity: low.** A compile-time refusal (`TUR-E0706`), not a wrong answer;
`tur --interpret` runs all three.  The residue of
[serial-receiver-effect-cannot-reach-enclosing-handler](../archive/serial-receiver-effect-cannot-reach-enclosing-handler.md),
which made a NAMED receiver's escaping effect reach the handlers around the
reset by calling the receiver as a colored callee on the reset's own
continuation (`recv_outward`).

## The three shapes

```turmeric
(load "stdlib/serial.tur")
(defeffect Ask [] : int)
(defn page [env : cstr hole : int] : int (+ hole 1))
(defn asks [] : int (+ (perform (Ask)) 1))
(defn recv-e [k : serial-cont] : int (k (asks)))

;; 1. an `if` branch point in the context
(serial-reset (if c (page "" (serial-shift recv-e 0)) 5))

;; 2. a CAPTURING closure receiver
(serial-reset (page "" (serial-shift (fn [k : serial-cont] : int
                                        (k (+ m (asks)))) 0)))

;; 3. a context callee (leaf) the effect escapes
(defn page2 [env : cstr hole : int] : int (+ hole (perform (Ask))))
(serial-reset (page2 "" (serial-shift recv 0)))
```

Shapes 1 and 2 compile now (`serial-shift-receiver-effect-under-if`,
`serial-shift-closure-receiver-effect`); shape 3 is pinned by
`tests/fixtures/errors/serial-shift-context-callee-effect`.

## Why each was refused

1. **`if`.** The outward lowering replaces the shift with a tail call whose
   continuation is the rest of the function.  With an `if` in the context the
   pure arm yields its value straight into the same rest, so the rest would
   have to be lifted once and reached from both arms -- the native serial
   lowering emits the pure arm inline instead.  `build_cloneable` refuses
   `recv_outward && saw_if` (cps_ir.c).
2. **Capturing closure.** The outward call names the receiver's `__cps` twin;
   a capturing lambda's twin takes its env first and is registered only for
   lambdas in the threadable set (`fn_sig_ok`).  Threading the closure value
   to that entry is the E2a fat-dispatch machinery, not wired here.  A
   non-capturing `fn` literal is lifted to a named global and works.
3. **Leaf.** A context callee runs when the continuation is RESUMED, not when
   it is captured -- possibly in another process, from bytes -- so its effect
   would need the resumer's handlers.  That is a question about what a
   marshalled continuation's effects mean, not a lowering gap.

## Fix directions

- (1): lift the rest as a resume frame before the branch point and deliver the
  pure arm into it (`dk_run(rest, pure)`), so both arms share one
  continuation.
- (2): call the closure through its env-taking `__cps` entry, the way the E2a
  heap join threads a fat fn value.
- (3): decide the semantics first -- probably "the resumer's handlers", which
  means `resume-cont!` would need to run the chain on the caller's `__kont`.
  **Decided 2026-11-29: the resumer's handlers** (see below).

## Shape 3: lowered 2026-11-29

The plan below, as built.  Every layer took a piece:

- **Effect inference** (`src/passes/effect_check.c`).  A serial-reset's
  context callees are found along the spine the CPS backend lowers
  (`serial_ctx_find`), and their rows are charged to the receiver's
  `FnDef.serial_resume_row`; a receiver that resumes `k` itself merges that
  row into its own, and one that hands `k` to a function (`serial-resume`)
  hands the row on (`serial_hand_scan`).  A resume of a serial-cont that is
  not a parameter -- one rebuilt from bytes -- is charged with every context
  callee's row in the program (`s_serial_frames_row`): a rebuilt chain can
  only hold this program's frames.  The reset is charged with what its
  receiver performs, which also retired the false TUR-W0033 ("handler clause
  is unreachable") the shape-1 fixture printed on a handler that ran.
  `FnDef.serial_resume_effectful` marks a function that resumes such a
  chain.  That is step 1, without a type change: the row rides the
  functions, not `serial-cont`.
- **Coloring** (`cps_color_program`): such a function is a seed.
- **The resume** (step 2): in it, `(k v)` is a `CT_TAILCALL` with
  `serial_resume` (`cps_ir.c`), emitted as `tur_serial_cont_resume_into(k, v,
  kont)` -- a copy of the chain with the resumer's continuation in place of
  its `done`, run there, reaped at the entry boundary and handed back once
  its last node runs uncopied (`copy_last`).  In bind position the rest is a
  heap join.  `safe_to_delegate` no longer hands such a body to the direct
  emitter whole.
- **The frame** (step 3): `CloneFrame.colored` -- the three `SK_REJECT`s in
  `build_marshal_reset` admit a serial frame whose callee an effect escapes
  -- is a `DKK_RESUME_FRAME` wrapper that calls the callee's `__cps` twin on
  the chain past it.  Rule D (`outward_receivers_in_s`) evicts the function
  if that twin is not emitted.  A receiver that resumes `k` must be called
  outward, so its continuation holds the reset's handlers; one that only
  saves `k` needs nothing, since the frames run only on a resume.
- **Marshalling** (step 4): a colored frame registers its resume fn
  (`SkReg.rfn`) under its own name (`page2$c2R`); the serializer walks resume
  frames too (`__sk_reg_for_node`), and the deserializer rebuilds one as a
  resume frame.
- **Arguments and slots**: a `serial-cont` crosses as its int64 carrier word
  -- as a call argument (`(serial-resume k 5)`) and as a captured slot (a
  join after `(k2 v)` that frees `k2`).

Pinned by `tests/fixtures/serial-shift-context-callee-effect` (fourteen
shapes, every line equal to `tur --interpret`: a 1- and 2-argument leaf, an
arithmetic frame around it, two colored frames, resumed twice, non-tail,
through `serial-resume`, a receiver that performs too, a leaf that performs
twice, a `let` prelude, the reset's value used after, a non-tail handler, and
resumes inside a `while` -- summed, and as the body's last form, which binds
and takes the back-edge) and
`tests/fixtures/serial-shift-context-callee-effect-saved` (compiled only:
resumed from its bytes inside the receiver, saved by a receiver and resumed
by another function under two different handlers, a multi-shot handler).
Both are leak-checked and run through `tur jit` unchanged.
`errors/serial-shift-context-callee-effect` pins the `if` shape, still
refused, with an E0706 that names the callee and its row.

Found and fixed on the way: a receiver that saves its continuation with
`(set! saved (serial-cont->bytes k))`, or resumes it inside a `while`, leaked
the chain it owns, because the confinement walk (`serial_k_use_ok`) refused
any `set!` or `while` that mentioned `k` (its default arm); it walks the
stored value, and the loop's condition and body, now.  Both leaked the same
on the commit before, with a pure callee.  Found and filed: a frame's `cstr` env rebuilt
from bytes is never freed
([serial-cont-deserialized-cstr-env-leaks](../reported/serial-cont-deserialized-cstr-env-leaks.md)).

## Shape 3: decided 2026-11-29

**The semantics: the resumer's handlers.**  A context callee is a frame of the
captured continuation; it runs when the continuation is invoked, so its
`perform` reaches the handlers around that invocation -- the receiver's
`(k v)`, or the `resume-cont!` that runs bytes another process saved.  This is
how any delimited continuation composes: the reset delimits what is captured,
and the handlers above the reset are not part of it, so they cannot travel
with it.  The capturer's handlers could not be the answer in general anyway: a
continuation resumed from bytes has no capturer left.  In the fixture both
readings coincide (the receiver resumes `k` under the same `handle`), and
`tur --interpret` prints 42.

**What lowering it takes** (the plan as written that morning; "Shape 3:
lowered" above says how each step landed, step 1 without the type change).
Each step is real work in a different layer:

1. **An effect row on `serial-cont`.**  `(k v)` elaborates to the
   `tur_serial_cont_resume` builtin, which is not colored, so nothing makes
   the receiver (or the caller of `resume-cont!`) thread a continuation --
   `recv` in the fixture is pure as far as the classifier can see.  The
   continuation's type has to carry the row of the frames it holds (`page2`'s
   `{Ask}`), computed at the reset from the context callees, and a call
   through it has to count as performing that row.
2. **A colored resume.**  With the row known, `(k v)` in a colored receiver
   becomes a call that composes a copy of the chain onto the receiver's
   `__kont` (replace the chain's terminal `dk_done` with it) and runs it there,
   instead of running it standalone (`dk_invoke` in `tur_serial_cont_resume`,
   `src/compiler/emit_dk_runtime.c`).  `resume-cont!` needs the same
   colored entry; a direct-style caller keeps today's standalone run, and an
   effect escaping it is then refused at that call.
3. **A colored frame kind.**  A leaf frame today is a `DKK_FRAME` wrapper
   `(env, value) -> value` that calls the callee's direct entry.  An
   effectful callee's frame has to be a `DKK_RESUME_FRAME`, which is handed
   `k->next` and calls `page2__cps(env, value, next)` -- the shape the outward
   receiver call already uses for the lifted rest.
4. **Marshalling for it.**  The serial marshaler maps frames to stable names
   (`<fn>$L`, `$2L`, ...) through `SkReg`; the colored frame needs its own
   tag and registry entry so a saved continuation round-trips, and the
   deserializer must refuse one whose resumer is direct-style.
5. **Lift the IR refusal.**  `build_marshal_reset` (`src/passes/cps_ir.c`)
   rejects a call frame whose callee is colored with an escaping row
   (`callee_colored(b, fb) && fn_effect_may_escape(b, fb)`, three sites);
   it would mark the frame colored instead.

Until it landed, the shape was refused with a TUR-E0706 that named the callee
and its row, instead of the generic "restructure the context into a
supported shape" (`serial_leaf_walk`, `src/compiler/emit_effects.c`).  That
message now explains the shapes still refused (an `if` in the context); at
the time it read:

```
error [TUR-E0706]: 'page2' is a frame of this serial-shift's continuation, and an effect escapes it ({Ask})
  = note: a frame of the continuation runs when it is resumed, so its effect belongs to the handlers around the resume -- the receiver's `(k v)`, or a `resume-cont!` -- and a serial-cont carries no effect row to tell the resumer so; this is not lowered yet
  = help: handle the effect inside 'page2' (or in a function it calls), or perform it in the receiver or outside the serial-reset; run `tur explain TUR-E0706` for details
```

The two "has no lowering here" errors that follow it (on the `perform` in
`page2` and the `handle` in `main`) are the evicted functions' own, as they
were for a receiver before shape 1's fix.

## Fixed 2026-10-03: shapes 1 and 2

- **(1) `if`.**  The emitter, not the IR, was the obstacle:
  `emit_serial_outward_call` already lifts the rest as a resume frame for the
  receiver's call, so with an `if` in the context the PURE arm now delivers
  its value -- the outer frames re-applied by `emit_cloneable_pure_arm`, as
  the native lowering computes it -- into that same frame
  (`dk_run(dk_frame_resume(rest, env, cur_k), pure)`).  Both arms share one
  continuation and the rest is emitted once; `build_cloneable` no longer
  refuses `recv_outward && saw_if`.  An outer frame, a shift in the `else`
  arm, a prelude `let` the condition reads, and an effect performed later in
  the rest all agree with `tur --interpret`
  (`tests/fixtures/serial-shift-receiver-effect-under-if`).
- **(2) Capturing closure.**  A closure literal used as a serial-shift
  receiver an effect escapes (`serial_closure_recv_escapes`, the same test as
  `fn_effect_may_escape`) is a threading use of its lifted lambda -- tier
  `now`, since the outward call is a tail call on the reset's continuation --
  so the lambda joins the threadable set and gets its env-taking `__cps`
  twin.  The builder marks the receiver outward; the emitter evaluates the
  closure at the reset site and calls `<lambda>__cps(<closure>, k, <rest>)`,
  the same first argument the direct thunk gets; and Rule D
  (`outward_receivers_in_s`) evicts the function if that twin is not
  emitted after all -- a capture `fn_sig_ok` does not admit -- so the
  fallback's TUR-E0706 still names it then.  Int and cstr captures, a
  receiver that never resumes, and the `if` shape together all agree with
  `--interpret` (`tests/fixtures/serial-shift-closure-receiver-effect`).

Both new fixtures run through `tur jit` with no `TUR-W0070` fallback.  Not
changed and not this report's: every serial continuation's DK chain is
leaked when the receiver resumes it, outward or not (`run-leak-check`-style
builds of `serial-shift-colored-receiver` and
`cps-oracle-serial-closure-recv` leak 52 and 25 allocations on `main`) --
filed as [serial-cont-chain-never-freed](../archive/serial-cont-chain-never-freed.md) (since resolved).
