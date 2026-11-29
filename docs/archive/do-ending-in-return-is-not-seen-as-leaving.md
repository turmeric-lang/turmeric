# An `if` arm written as a `do` that ends in `return` is not treated as leaving, so valid code is refused

**RESOLVED 2026-11-29.** Every join asks one question now, `elab_tail_leaves`
(`src/compiler/elab_forms.c`): a `return`, a panic or a `!` expression leaves;
so does a `do` or `let` whose last item leaves, and an `if` with an else or a
`match` (not `^non-exhaustive`) every arm of which leaves. `elab_if`'s move
check, linear check and type join, `match`'s `ArmMoves` / `ArmLinear` and both
of its result-type joins, and `elab_while` all call it. The fix directions,
item by item:

- **The helper**, with the `if` / `match` case, is `elab_tail_leaves`; the
  emitter's copy (`emit_tail_leaves`) and `expr_is_divergent` learned `match`
  too, so an `if` arm that is such a match is emitted as a statement. A
  `^non-exhaustive` match carries `match_.non_exhaustive` (`expr.h`), since a
  value no arm names falls out of it.
- **`while`**: a body that always leaves rewinds the move and usage state to
  what it was after the condition, as it already did the linear state --
  `(while c (return (take h)))` followed by `(peek h)` compiles.
- **`elab_branch_with_scope_drop`** follows a leaving arm down to its exits:
  the last item of a `do`, a `let`'s body, both arms of an `if`, every arm of a
  `match`. A `return` there gets the drop (`return_.owed_drops`) unless it is
  the one that handed the local on; a panic gets it registered ahead.
- **Typing such a `do` as `!`** was not done: a `return`'s type is still its
  value's, and the emitter reads it so.

The type join came with it: `(if c (do (log) (return "r")) 5)` was "if
branches have mismatched types: then=cstr else=int" and is an `int` now.
Pinned by `tests/fixtures/do-ending-in-return-leaves` (seven shapes, every
`mk` matched by one `rel`; `requires.compiled`, since `--interpret` skips the
drop at an early `return` --
[turi-early-return-skips-injected-drops](../reported/turi-early-return-skips-injected-drops.md)).

## Original report

**Severity:** low (a false rejection with an easy rewrite; nothing unsound).

When one arm of an `if` leaves the function, what it did to a local does not
reach the code after the `if`. #1486 taught the move check that, for an arm
that is a bare `(return ...)`. An arm that does something first and then
returns -- `(do (cleanup) (return 0))` -- is still merged as if it continued.

Listed in #1486 as not changed. Verified 2026-11-27 on `main` at `853f866`.

## Repro

`r/main.tur`:

```turmeric
(defopaque ^affine Widget :int)
(defn mk [] : Widget (println "  mk") (:: 1 Widget))
(defn rel [w : Widget] : void (println "  rel") (:: w int) nil)
(definstance Drop [Widget] (drop [x] : void (rel x)))
(defn peek [^borrow w : Widget] : int 1)

(defn f [c : bool] : int
  (let [h (mk)]
    (if c (do (rel h) (return 0)) 0)
    (peek h)))

(defn main [] : int
  (f true)
  (f false)
  0)
```

```
r/main.tur:10:11: error [TUR-E0201]: cannot copy unique value 'h' -- unique values may be used at most once
```

No path reaches `(peek h)` with `h` released: the only arm that releases it
returns. Moving the release into the returned expression compiles and is
correct, because then the arm is a bare `return`:

```turmeric
(defn f [c : bool] : int
  (let [h (mk)]
    (if c (return (take h)) 0)
    (peek h)))
```

## Root cause

`elab_if` decides whether an arm leaves from the arm's top node only
(`src/compiler/elab_forms.c:4562` for the else arm, and the matching test for
the then arm):

```c
bool else_diverges = (else_->type.kind == TY_NEVER) ||
                     (else_->kind == EX_RETURN) ||
                     (else_->kind == EX_PANIC)  ||
                     (else_->kind == EX_PANIC_WITH);
```

A `do` whose last item is a `return` is an `EX_DO`, and its type is the
returned value's type, not `TY_NEVER`. The linear check next to it
(`:4622`) and `match`'s `ArmMoves` use the same test.

## Fix directions

- One helper, "does this expression always leave": true for `return`,
  `panic`, a `TY_NEVER` expression, a `do` or `let` whose last item leaves,
  and an `if` / `match` whose arms all leave. Use it at the three sites.
  `elab_tail_leaves` (`src/compiler/elab_forms.c`, added 2026-11-27 for the
  linear check on an `if` with no else) is that helper without the
  `if` / `match` case; the move check and `ArmMoves` do not call it yet.
- The same family: after a `while` whose body always leaves, a value the
  body moved still reads as moved, so `(while c (return (sink r)))` followed
  by `@r` is TUR-E0201. `elab_while` rewinds the linear state there and not
  the move state.
- `elab_branch_with_scope_drop` (`:818`) has to agree: an arm that is a `do`
  ending in `return` needs its owed drop attached to that inner `return`,
  not appended after the `do`.
- Typing such a `do` as `TY_NEVER` would do it in one place, and needs a
  check of what else reads a `do`'s type.
