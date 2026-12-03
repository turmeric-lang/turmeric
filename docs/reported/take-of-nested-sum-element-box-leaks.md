# A take of a sum-of-sums element leaks the element's box

**Severity: low (a leak, 24 B per take).** Found 2026-12-03 while making
takes free the element box (owned-containers-plan P7, "A take frees the
element's box").

## Repro

```turmeric
(defn nested [k : int] : int
  (let [v (vec-new)]
    (vec-push! v (some (some k)))
    (let [a (vec-pop! v)]
      (match a (Some i) (match i (Some x) x (None) 50) (None) 60))))
```

With `--enable=owned-containers`, each call leaks the 24-byte box the Vec
stored the element in. A struct, a scalar-payload sum or a glued sum
`(Option Pos)` taken the same way is freed.

## Root cause

A take hands the caller the box, and the box is freed by the owned-carrier
readback (`emit_call_takes_boxed_elem` marks the call's temp; the
carrier-to-concrete bridge in emit_core.c frees a marked temp). For a sum
whose payload is itself a sum, that bridge's owned branch reads the box
through `emit_readback_nested_sum_box`, which expects an inline-C builder's
layout: the payload word is the inner sum's own box. A Vec element box holds
the by-value monomorph instead, with the inner sum inline, so the take is left
unmarked (`emit_nested_sum_box_applies` in `emit_call_takes_boxed_elem`) and
the box keeps its old leak.

## Fix directions

- A second mark for "a box holding the by-value layout": the bridge then
  copies with the plain deref and frees, never the nested readback.
- Or free at the take site itself, after the plain readback, without the
  shared mark.
