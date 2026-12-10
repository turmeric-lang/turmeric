# multishot-resume-into-vec-of-shares-the-vec

Severity: low (wrong answer, `^multishot` only; the interpreter refuses
the shape instead).
**RESOLVED 2026-12-10** (see Fix, below).

## Repro

```turmeric
(defeffect Tick [] : int)
(defn w1 [] : int (vec-len (vec-of 1 2 (perform (Tick)))))
(defn main [] : int
  (println (handle (w1) (Tick [] ^multishot k) (+ (resume k 1) (resume k 2))))
  0)
```

Each resumption should evaluate `(vec-of 1 2 <answer>)` to a new three-element
vector, for `3 + 3 = 6`. Compiled and under `tur jit`, it prints `7`.
`tur --interpret` stops with "this continuation has already been resumed"
(the multi-shot path does not descend the perform in a `vec-of` argument).
The `let`-bound form `(let [v (vec-of 1 2 (perform (Tick)))] (vec-len v))`
gives the same `7`. It is flag-independent.

## Root cause

`vec-of` is emitted as a `vec_new` followed by one push per argument, and the
`vec_new` runs before the arguments are evaluated. The perform in the third
argument therefore captures a continuation that already holds the half-built
Vec, and both resumptions push into that one object (`[1 2 1]`, then
`[1 2 1 2]`). See the `__ps_N = vec_new__spec...()` that precedes the pushes in
`tur emit-c` output.

## Fix directions

1. Evaluate a `vec-of`'s non-trivial arguments into temporaries before the
   `vec_new` (only when an argument may perform, so the common path keeps its
   shape).
2. Have the interpreter's multi-shot path descend `vec-of` arguments, so the
   engines agree on the answer rather than one refusing.

Tried 2026-12-09 (direction 1, in the macro): `vec-of` cannot hoist its
elements with more recursive helper macros. Macro expansion stops at depth
256, and `vec-of` already spends one level per element in
`vec-push-each__` (`(vec-of 0 ... 249)` builds, 260 elements is "maximum
macro expansion depth exceeded"). Hoisting the compound elements into
`gensym` temps and reversing the accumulated names would take two more
levels per element, cutting the largest `vec-of` -- and `[...]` literal --
to about 85 elements. The fix belongs where depth is not spent per element:
a `defmacro*` body (an ordinary loop at expansion time, at some compile-time
cost per literal), or the elaborator, which knows which arguments can
perform and could leave every other `vec-of` as it is.

Found probing a captured `^mut (Option (Vec int))` set from a performing
function (aggregate-mut-captured-by-lambda-copied-compiled).

## Fix (2026-12-10)

Both directions, the first one outside the macro:

1. **Compiled and `tur jit`.** At the call of the stdlib `vec-of`, before
   the macro expands, the elaborator binds the elements up to the last
   compound one (a call, a nested literal) to `__veN` locals, in order, and
   hands those to `vec-of`:
   `(vec-of x0 (f) 3)` is `(let [__ve0 x0 __ve1 (f)] (vec-of __ve0 __ve1 3))`
   (`elab_vec_of_hoist_elems`, `src/compiler/elab_call.c`). A symbol before
   the last compound element is bound too, since a later element may `set!`
   it; a literal stays in place. A `vec-of` of atoms alone -- and every
   `[...]` of them -- expands exactly as before, and the 256-deep macro cap
   is unchanged: the inner call's elements are atoms.
2. **`tur --interpret`.** The refusal came from `ws_arg_may_perform`, which
   guards a native callee against being handed a performing closure but read
   any call in the argument as "may perform" -- so even
   `(+ (perform (Tick)) (vec-len (vec-of 1 2 3)))` left the multi-shot path.
   An argument whose type cannot hold a function (a scalar, a string, a
   stdlib container of those: `ws_type_fn_free`, `src/turi/eval.c`) now
   hands the callee nothing to perform with; the argument's own performs
   were already checked capturable, since the driver evaluates call
   arguments on the work stack.

Pinned by `tests/fixtures/multishot-resume-into-vec-of` (third element,
`let`-bound, two performs in a `[...]`, element values, a native call after
the perform, evaluation order, a `set!` by a later element); every line
agrees compiled, under `tur jit` and under `tur --interpret`. Not
leak-checked: flag off, nothing owns a `vec-of` temporary
(owned-containers-plan).
