# A closure shared with a closure-field struct has no owner

**Narrowed 2026-11-28** by the merge of the branch that filed
[closure-stored-beyond-its-let-has-no-owner](closure-stored-beyond-its-let-has-no-owner.md).
`main`'s fix for
[fnfield-struct-binder-frees-borrowed-closure](../archive/fnfield-struct-binder-frees-borrowed-closure.md)
and that branch's fix were the same bug fixed twice; the merge kept the
branch's rule. A struct local owns only a closure its own init minted, and a
let-bound closure that no struct took over is freed by its own `let`
(`closure_let_binding_escapes`, `src/compiler/emit_core.c`) when the escape
walk proves nothing outlives it. Three of the four shapes below are freed now:
a closure parameter stored in a struct, a let-bound closure called again after
the struct is gone (directly or through another closure), and one stored on
every pass of a `while`.

**Still leaking:** the fourth -- a function that stores its closure parameter
in a struct and returns it, `(let [w (wrap g)] ...)`. `g`'s `let` cannot tell
that `w` is the only place `wrap` kept `g`, so it treats `g` as escaping.
`tests/fixtures/fnfield-struct-binder-shared-closure` keeps its `known-leak`
for that one (24 B).

**Also leaking: a closure a getter hands back.** `(H (get-run a) 2)`, where
`(defn get-run [h : H] : (fn [int] int) (.run h))`, stores `a`'s closure in
`b`. `b` did not mint it, so it does not free it, and `a`'s own free is
declined because the closure flowed into a call whose result is kept. On
`main` before the merge this was a heap-use-after-free (`b` freed it, then
`a` called it). `tests/fixtures/fnfield-getter-closure-not-taken` pins it,
with `known-leak`; the leak-check gate still fails it on a memory-safety
error.

**Severity: low (leak, 24 B per closure).** This is what the fix for
fnfield-struct-binder-frees-borrowed-closure left behind. That fix stopped a
struct local from freeing a closure it does not own, which was a
use-after-free or a double free. In the shape below nothing else frees the
closure either, so it leaks instead.

## Repro

```turmeric
(defstruct H [raw : int handler : (fn [int] int)])
(defn main [] : int
  (let [n 5
        f (fn [x : int] : int (* x n))]
    (let [h (H 1 f)]
      (println ((.handler h) 2)))
    (println (f 3)))
  0)
```

Built as `tests/run-leak-check.sh` builds it, this program reports a 24-byte
leak: `f`'s env box. Before the fix, `h` freed that box and `(f 3)` then read
freed memory.

The same leak happens when:

- a closure **parameter** is stored in a struct (`(let [h (E 1 f)] ...)` in a
  function taking `f`), when the caller's closure is a let-bound local;
- a let-bound closure is stored on every pass of a `while`;
- a function stores its closure parameter and returns the struct.

All four are pinned by `tests/fixtures/fnfield-struct-binder-shared-closure`,
which carries `known-leak`.

## Root cause

The escape walk for a let-bound closure (`closure_let_binding_escapes`,
`src/compiler/emit_core.c`) treats a closure handed to a call as escaping
unless the callee only calls it. For a struct argument it knows better:
`resalias_fnfield_param_mask` (`src/compiler/elab_forms.c`) says a callee
keeps a struct parameter nowhere but its result, and the walk then follows the
result as an alias (`esc_alias_passthrough_call`). There is no such mask for a
closure parameter that the callee stores in the struct it returns, so `w` is
not known to be an alias of `g`.

## Fix directions

Infer, per function, which closure parameters it keeps nowhere but in a
closure field of its result, the way `fnfield_param_refine` infers
`resalias_fnfield_param_mask` for struct parameters. The escape walk then adds
a `let` binding whose init is such a call as a struct alias of the closure
(`EscAlias`), as it does for `(H 1 f)` written in place, and `g`'s `let` frees
it once `w` is dead.

The getter is the same inference the other way round: `get-run` hands back a
closure field of its struct parameter and keeps it nowhere else, so `b`'s
init is an alias of `a`'s closure, and `a`'s `let` can free it once `b` is
dead.
