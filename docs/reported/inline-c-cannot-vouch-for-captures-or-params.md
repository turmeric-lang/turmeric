# Inline C cannot say what it keeps: no value splice for a lambda's captures, no "keeps nothing" mark for a parameter

**Severity: low-medium (a cc error with no Turmeric diagnostic; elsewhere a
leak, and a Drop instance that never runs).** Filed 2026-11-30 as the design
for the inline-C half of
[async-capturing-body-env-never-freed](async-capturing-body-env-never-freed.md)'s
"cannot be freed safely" and for direction 5 of
[closure-result-view-walk-gives-up-early](closure-result-view-walk-gives-up-early.md).
Not started. Every number below was measured that day on this branch.

Inline C is opaque to the ownership analyses, so each of them assumes the
worst about it. Two additions would let the common, harmless uses say so:

- **A. a value splice**, `$(expr)`, for a block inside a function or lambda
  body: the block receives the VALUE of a Turmeric expression, never the
  storage it came from.
- **B. a parameter mark**, `^noescape`, for a function whose body is inline
  C: nothing of this argument outlives the call -- not stored, not in the
  result.

Neither syntax exists. Both names are placeholders.

## Correction to the premise

The async report lists "an inline-C block in the body that names a capture"
as unfreeable, and the test for it is exact
(`closure_body_inline_c_touches_env`, `src/compiler/emit_core.c`: a block
whose `InlineC.captures` holds one of the closure's captures). But a block a
person writes can never be that. `InlineC.captures` is filled only by the
elaborator's own blocks (session operations, `__TUR_CAP_N__`) and by
`__TUR_CNAME_<name>__` resolutions, which are functions
(`elab_toplevel.c`, `F_CBLOCK`). A hand-written block's text is not scanned
for the locals it mentions. So that item is real only for compiler-made
blocks, and the user-facing problems are the two below.

## A. A block in a lambda cannot reach a capture, and is distrusted anyway

**It does not compile.**

````turmeric
(defn f [k : int] : int
  (let [w (+ k 1)
        g (fn [] : int
            ```c
            return w + 1;
            ```)]
    (g)))
````

```
error: 'w' undeclared (first use in this function)
tur: cc invocation failed
```

A block names a parameter or a `let` local by its raw C name
(`inline_c_raw_locals`). In a lifted lambda `w` is not a C local: it lives in
the env box, and since nothing told the elaborator the block mentions it, the
lambda did not even capture it. The workaround is to rebind it inside the
lambda, `(let [v w] ...)`, and name `v`.

**And the block is distrusted although it cannot reach the env.** With the
workaround in place, a lambda whose result is not a scalar is kept by its
`let`:

````turmeric
(let [g (fn [] : cstr
          (let [v k]
            ```c
            return v > 0 ? "pos" : "neg";
            ```))]
  (g))
````

24 B a call; with a Drop-instance capture read into `v` through a borrow, the
capture is never released either (live count 1 after one call). The gate is
`expr_subtree_has_inline_c` over the body (`let_binding_env_freeable`,
`closure_init_result_env_safe`, `src/compiler/emit_expr.c`): "the result
cannot point into the box unless the body took the env's address, which only
inline C can do". A scalar result is unaffected.

### Direction A0: no new syntax

By the correction above, a hand-written block cannot name a capture, so it
cannot take an address in the box. The two gates could ask the exact
question, `closure_body_inline_c_touches_env`, instead of "is there any
inline C". To check first: that every rebinding of a capture inside the
lambda is a COPY into a C local -- a by-value struct capture bound with `let`
in particular -- and never an lvalue alias of the env field.

### Direction A1: the splice

````turmeric
(fn [] : cstr
  ```c
  return $(w) > $(limit) ? "over" : "under";
  ```)
````

- Each `$(expr)` is an ordinary Turmeric expression, elaborated in the
  block's scope, so a capture it names is captured like any other use.
- The machinery exists: an `InlineC` already carries `val_exprs`, each
  evaluated into a temp ahead of the block and substituted for
  `__TUR_VAL_N__` (`inline_c_substitute`). The session operations use it.
  The splice is surface syntax for that.
- The block still names no capture, so every exact test above keeps
  answering "cannot reach the env", by construction rather than by promise.

Things to decide:

- **Spelling.** GNU C accepts `$` in identifiers, so `$(` is not strictly
  free; `__TUR_VAL(expr)` is uglier and unambiguous. The scanner needs the
  matching paren, skipping C string and character literals and comments.
- **Evaluation.** Every splice is evaluated exactly once, left to right,
  before the block runs -- also one written inside a C loop or branch. That
  is what "a value" means, and it wants saying in the guide.
- **Types.** The temp has the expression's C type; an aggregate is copied; a
  `^mut` local is read at that moment (a block that must WRITE one is not
  served by this).
- **Substructural values.** A splice is a read: of an `^affine` / `^linear`
  value it is a borrow that ends with the block, never a move.
- **No address form.** A block that needs a capture's storage is the case
  that has to stay unfreeable. Offering no syntax for it keeps it out.

## B. An inline-C function cannot say its result keeps nothing of a parameter

A function whose body is inline C is asked two things about each parameter by
its callers: does it RETAIN the argument past the call, and can its RESULT
refer to the argument. With a Turmeric body both are inferred. With a C body
both are "it may".

`^borrow` answers neither fully. It says the callee does not consume the
argument, and the escape walk takes it as non-retaining; it says nothing
about the result (`borrow_param_result_may_view`, `src/compiler/elab_call.c`:
"a callee whose body is or contains inline C (opaque) answer[s] it may").

````turmeric
(defn size-of [^borrow r : Res] : int
  ```c
  return r;
  ```)
(defn label [^borrow r : Res] : cstr
  ```c
  return r > 0 ? "pos" : "neg";
  ```)

(size-of (mk 5))   ; the temporary is dropped after the call
(label   (mk 5))   ; it is never dropped: live count 1
````

Three places the same answer costs, all measured:

| Shape | Kept |
| --- | --- |
| `(label (mk 5))`: a Drop temporary handed to a `^borrow` parameter, non-scalar result | the temporary's `drop` never runs |
| `(await (async (fn [] : cstr (label w))))`: the same callee in a spawned body | the env box (24 B) and `w`, per spawn |
| `(call-c (fn [x : int] : int (+ x k)) 1)`: a closure handed to an inline-C function's plain `(fn ...)` parameter | the closure's env (24 B) per call; an inline-C body gets no non-retaining mask at all (`elab_infer_nonretain_masks` skips it) |

### Direction B: the mark

````turmeric
(defn label [^noescape r : Res] : cstr
  ```c
  return r > 0 ? "pos" : "neg";
  ```)
````

`^noescape` on a parameter of an inline-C function promises that nothing of
the argument outlives the call. It implies `^borrow`. Read in three places:

- `borrow_param_result_may_view`: the result cannot view this parameter, so a
  borrowed temporary is dropped after the call and the result walk
  (`closure_result_may_view_capture`) clears a call that hands it a capture.
- `elab_infer_nonretain_masks`: the parameter's bit is set in
  `nonretain_param_mask` (and the ptr / sum masks, by its type), so a caller
  frees the closure or box it passed.
- Possibly the region escape note an inline-C body's typed node parameter
  gets at entry (CLAUDE.md, "Region Store Hooks": "an inline-C body is
  opaque and may retain it"). A marked parameter is not retained, so the
  note is not needed -- but a wrong mark there is a use-after-rewind on the
  default build, so this reader wants its own decision.

### What makes it dangerous, and what contains it

It is a promise the compiler cannot check. A wrong one is a use-after-free in
the caller, far from the C that broke it.

- Accept it only on a function whose body is inline C. On a Turmeric body the
  answer is inferred; a mark there should be CHECKED against the inference
  and refused when the body contradicts it, never trusted.
- The function is already `#fx{Unsafe}` territory (TUR-W0036 asks for it on
  any inline C), so the mark adds no new trust boundary, only a sharper
  statement inside one.
- The stdlib is where it pays first, and where it must be audited one
  function at a time: an accessor that returns a pointer INTO its argument
  (`vec-get`'s borrow-shaped result, a `cstr` view of a buffer) must NOT be
  marked. `sum_box_reader_name` (`src/compiler/emit_core.c`) is the list of
  names audited by hand for the same question today; the mark would replace
  that list with something written next to each function.
- Every marked function gets a leak-checked fixture that hands it a
  temporary and a capture, so a later edit that starts keeping the argument
  fails the gate.

## Order

A0 is a gate change with a check to do first and no syntax. A1 and B are new
surface syntax, so each ships behind an `--enable=<name>` row in
`EXPERIMENTS[]` with a plan under `docs/upcoming/` (CLAUDE.md, "Experimental
Compiler Features"). A1 is safe by construction and fixes a compile error;
B is the one that needs the audit. They do not depend on each other.
