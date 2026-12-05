# A fn parameter boxed into a holder that leaves its let keeps the box

**Severity: low (leak, 32-56 B per call).** Never a use-after-free: the
caller keeps its closure alive, and the box is simply never freed.

Split out of
[fn-param-boxed-into-local-holder-kept](../archive/fn-param-boxed-into-local-holder-kept.md)
(resolved 2026-12-05), which fixed the holders that stay in the function.
Measured 2026-12-05 on `claude/friendly-cannon-u0go5s`.

## Repros

Each is called 50 times from a loop with a capturing closure `cl`.

- **The holder is returned.** `(defn mk [f : (fn [int] int)] : Box (B f))`
  with `(defdata Box (B (fn [int] int)) (E))`, and the caller writes
  `(match (mk cl) (B h) (h 1) (E) 0)`. The returned `Box` is not a fresh
  closure sum, because its closure is the caller's, so the match drops
  nothing. Each call leaks the box (32 B) and the caller's env (24 B): 2800 B
  in 100 allocations. The generic field
  `(defdata Box [A] (B (fn [A] A)) ..)` behaves the same.
- **A closure taken out by a one-arm `match` and let-bound.**
  `(let [p (Hd 3 f) g (match p (Hd _ h) h)] (g 1))`. The caller's closure is
  freed, but the arm hands the binder out of the match, so the stack-box rule
  (`sum_local_only_matched`) answers no. The box is malloc'd and nothing frees
  it: 1600 B in 50 allocations (the box, and the struct copy the match makes).

## Fix directions

- Returned holder: mark the poly-to-fat box as the holder's own. Its NULL drop
  header already frees only the box, so the caller's match drops the box and
  leaves the env to the caller. The returned `Box` then counts as a fresh
  closure sum for its box alone.
- One-arm match: treat an arm that yields its binder as handing the box to the
  let binding (an alias, as `esc_alias_field_read` does for `(.h p)`). Then the
  stack rule asks whether that binding is only invoked.
