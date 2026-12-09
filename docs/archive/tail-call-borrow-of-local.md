# A borrow of the caller's local, handed to a tail call, read garbage

**Severity: high (a wrong answer, silently, on both engines).**
Flag-independent. Found 2026-12-03 while executing owned-containers-plan P7
(a place lent by reference). **RESOLVED 2026-12-03** (see Fix, below).

A call in tail position whose argument borrows one of the caller's own
locals or parameters -- `(ilen (& n))` as a function's last form -- needs the
caller's slot to outlive the call. Neither engine kept it:

- **The interpreter** reuses the caller's activation for a tail call, and
  since 2026-10-05 hands its frame back to the free lists first
  ([turi-call-frames-never-reclaimed](turi-call-frames-never-reclaimed.md)).
  The borrow is a `TURI_REF` to the binding's value, so the callee read a
  reclaimed slot: `(tail-int)` printed 0, not 7. ASan saw nothing (the free
  lists hide it, as that report warns).
- **The compiled path** turns a self tail call into a backedge (CF1
  self-TCO): it reassigns the parameters and jumps to the top. A `let` local
  passed by `(& m)` ends its scope at the jump -- `-Wdangling-pointer`, and
  `walk` printed 0, not 20000 -- and a parameter passed by `(& k)` is
  reassigned before the next turn reads through the borrow. A non-self tail
  call was already safe: `TUR_MUSTTAIL` is refused when the body takes any
  address (`tail_call_musttail_ok`).

## Repro

```turmeric
(defn ilen [p : (& int)] : int @p)
(defn tail-int [] : int
  (let [n 7]
    (ilen (& n))))                  ; turi: 0
(defn walk [n : int acc : (& int)] : int
  (if (= n 0)
    @acc
    (let [m (+ @acc 1)]
      (walk (- n 1) (& m)))))       ; compiled: 0
(defn main [] : int
  (println (tail-int))
  (let [z 0] (println (walk 20000 (& z))))
  0)
```

## Fix

- **Interpreter** (`src/turi/eval.c`, the F3 tail reuse): before the
  replaced activation's frame is released, `frame_ref_into` asks whether a
  binding of the callee's new frame borrows a slot of that frame or of one
  it owns. If so, `frame_hand_to` puts the frame, and the frames it owns, on
  the callee's `owned` list instead: they go back when the callee's
  activation does. A tail loop that hands a borrow on every turn keeps its
  chain until it returns (linear: the callee's list is empty when the chain
  is linked, so nothing is walked). A frame made before the last re-entrant
  capture is kept, as `frame_release` would keep it.
- **Compiled** (`src/compiler/emit_fns.c`): `tco_self_call_borrows_frame`
  leaves a self call -- or a T5 group jump -- an ordinary call when an
  argument is a borrow rooted at anything but a global, or a ref-typed value
  other than a parameter or a global passed on. `^tailcall` on such a call
  is TUR-E0716 with that reason. A ref parameter passed through, or `(& g)`
  of a global, still loops.

Fixtures: `tail-call-borrow-of-local` (both engines),
`errors/tailcall-borrow-of-local` (compiled only: the verifier is the
emitter's).
