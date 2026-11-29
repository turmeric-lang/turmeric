# A colored call in an `if` / `match` arm whose value goes on to a join evicts the effect

**RESOLVED 2026-11-29.**  As the root cause below says, with two more pieces
the fix needed (all in `src/compiler/emit_cps_ir.c`):

- **The join is escaping.**  `join_escapes_lifted_rec` counts a call to a
  colored function (`tailcall_routes_cps_to_cps`) the way it counts a threaded
  fn-value call: deeper than its `letcont` -- an `if` / `match` arm -- the join
  is reified as a resume frame (`emit_escaping_join`).  Directly under it the
  join stays a heap join.  `needs_heap_join` admits such a call when its join
  is an enclosing escaping join (`g_esc_joins`), and the tail-call emitter
  threads that join's frame (`fv_thread`, which the fn-value arms already
  used) in its cps->cps arm, and in the serial resume's.
- **A heap join inside it** -- an arm whose own call needs one, `(if c (bump
  2) (+ 1 (bump 3)))` -- delivers to the escaping join from its lifted body.
  That body's `__kont` is the frame it was spliced onto, so the delivery
  lands exactly when that frame is the escaping join's: `needs_heap_join` now
  tracks the join whose frame is `cur_k` (`g_kont_join`: set inside an
  escaping join's body, cleared inside a handle, a reset or a shift) and
  admits a delivery to that one join only.  A heap join's body used to be
  held to no outer join at all.
- **A delivery is typed.**  An escaping join's value crosses its frame's
  one-word slot, but `deliver_ty` returned no type for a join continuation,
  so a value that rides the slot boxed went across as a bare cast:
  `r7rs-srfi-78`, whose check procedure was evicted before and is CPS-lowered
  now, delivered an `any` (`tur_tagged_t`) a direct call returned as
  `(tur_dkw)(value)`, which cc rejects.  The table of escaping joins records
  the parameter's Type (`hjoins[].ptype`), and `deliver_ty` /
  `deliver_slot_cty` answer with it, so the delivery boxes what the lifted
  join body unboxes.

Pinned by `tests/fixtures/cps-colored-call-in-if-arm-to-join` (27 lines,
every one equal to `tur --interpret`: the report's shapes, a colored call in
both arms, `match` on literals and on an `Option`, nested and three-deep
joins, a join body that captures or calls again, a perform before the call,
two joins in a row, a loop, a handle inside the arm, non-tail and multi-shot
handlers, and recursion 10000 deep through the shape).  A serial resume in a
bind-position `match` arm -- `(let [r (match ... (Ok k2) (k2 2) ...)] ...)`,
which serial-receiver-effect-under-if-closure-or-leaf had to write around --
compiles through the same path.

An escaping join is a resume frame, and its lifted body delivers with a
nested `dk_run`, so recursion through the shape takes one C frame per level
on the way back out -- what a heap join with a capture already took
(`(+ n (h (- n 1)))`).  A value-only heap join is a plain `DKK_FRAME` that
`dk_run_impl` runs in its loop and takes none.  100000 levels fit the default
build's stack and not an ASan build's, so the fixture recurses 10000.

## Original report

**Severity:** medium (a hard compile error -- "this effect operation has no
lowering here" -- on a common shape, with a rewrite).

Found 2026-11-29 while landing
[serial-receiver-effect-under-if-closure-or-leaf](../archive/serial-receiver-effect-under-if-closure-or-leaf.md);
the commit before that change behaves the same.  No serial continuation is
involved.

## Repro

```turmeric
(defeffect Ask [] : int)
(defn bump [h : int] : int (+ h (perform (Ask))))
(defn rb [c : bool] : int (+ 1 (if c (bump 2) 0)))
(defn main [] : int
  (println (handle (rb true) (Ask [] r) (resume r 40)))
  0)
```

```
error: this effect operation has no lowering here: the enclosing function left the CPS backend's supported subset ...
```

`TUR_TRACE_EVICT=1` names only BODY-TAINT for `bump`, `rb` and `main`.
The same with `(let [r (if c (bump 2) 0)] r)`, with a colored call in both
arms, and with a `match` in place of the `if`.  `(let [r (bump 2)] (+ r 1))`
-- the call directly under the join -- compiles and prints 43.

## Root cause (traced, not fixed)

`--dump-cps` shows the join, with the call one `if` down:

```
letcont j(r) = (+ r 1) ... in
if c then tailcall bump(2 j) else (j 0)
```

That is not a heap join (`letcont_is_heap_join` wants the call directly
under the `letcont`), so it is an escaping join, reified as a resume frame
(`emit_escaping_join`).  `needs_heap_join`'s `CT_TAILCALL` arm
(`src/compiler/emit_cps_ir.c:5107`) then refuses a cps->cps call to a
`KK_VAR` continuation outright, where it lets a threaded fn-value call
through when the join is one of the escaping joins being walked
(`g_esc_joins`).  The tail-call emitter threads `"__kont"` (or `cur_k`)
for a cps->cps call, never the escaping join's frame, which the fn-value arm
finds in `ce->hjoins`.

## Fix directions

- Admit a cps->cps tail call to an enclosing escaping join in
  `needs_heap_join` the way `tailcall_threads_fnvalue` calls are, and
  thread the join's frame (`ce->hjoins[..].frame`) in the cps->cps arm of the
  `CT_TAILCALL` emitter, as the fn-value arms do.  The serial resume
  (`serial_resume`) takes its thread the same way and would follow.
- Workaround: hoist the call out of the arm when evaluating it
  unconditionally is acceptable -- `(let [b (bump 2)] (+ 1 (if c b 0)))` --
  or make the `if` the function's tail, `(if c (+ 1 (bump 2)) 1)`.
