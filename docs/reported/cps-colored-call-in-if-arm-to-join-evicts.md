# A colored call in an `if` / `match` arm whose value goes on to a join evicts the effect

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
