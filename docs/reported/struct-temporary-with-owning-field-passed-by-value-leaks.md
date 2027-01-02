# A struct temporary with an owning field, passed by value, leaks the field

**Narrowed 2026-12-11 (the same day): the filed repro is fixed.** A fresh
struct temporary (a constructor, a Turmeric function's result) handed to a
slot the callee only reads is bound around the call and its fields freed
after it, as a fresh bare `rc` operand already was
(`elab_rc_release_fresh_operand`, `elab_call.c`). Fixture
`struct-temporary-with-owning-field-arg-released` (leak-checked). **Left:**
what the escaping-lambda shape below still leaves, and a temporary handed to
a callee that may perform when the struct has an `rc` field, or the program
has a `^multishot` handler. **Fixed 2026-12-14:** with `ref` fields only, in
a program whose continuations resume once, the temporary handed to a callee
that may perform is bound and released too (a `resume_once_drop`, see
[cps-struct-temporary-arg-to-performing-fn-refused](cps-struct-temporary-arg-to-performing-fn-refused.md));
so is one lent to a `^borrow` parameter. Fixture
`struct-temporary-with-ref-field-to-performing-callee` (leak-checked).

**Severity: low (leak, one box per call).** Filed 2026-12-11 while fixing
[ref-field-moved-out-of-struct-local-freed-twice](../archive/ref-field-moved-out-of-struct-local-freed-twice.md).

## Repro

```turmeric
(defstruct Hold [n : int r : ref<int>])
(defn straight [h : Hold] : int
  (+ (.n h) (deref (.r h))))
(defn main [] : int
  (println (straight (Hold 1 (ref 100))))
  0)
```

Prints `101`; LeakSanitizer reports the 8-byte box.

## Root cause

A callee frees no by-value parameter's owning fields. A caller's LOCAL handed
to a slot the callee only reads is lent (`rc_read_param_mask`, the lend beside
the bare-`rc` one in `elab_call.c`), and its own scope exit frees the field.
A temporary has no scope: nothing frees it.

## The same leak, second shape: a struct an escaping lambda captures

```turmeric
(defn mk-reader [] : (fn [] int)
  (let [h (Hold 1 (ref 200))]
    (fn [] : int (deref (.r h)))))
```

The `let` used to free the box while the lambda's copy still read it (a
heap use-after-free, `ref` and `rc` fields alike). Since 2026-12-11 a struct
local captured by a lambda that may outlive its `let`
(`elab_byval_capture_escapes`, `elab_forms.c`) keeps its fields.

**Fixed the same day for one holder:** when that lambda is the struct's only
holder after it is made -- one lambda, made once (not in a loop, a `defer` or
another lambda), nothing naming the struct after it, its body and everything
before it only reading the fields, and the env's common ownership checks --
the env owns the struct (`elab_byval_env_take`, `elab_ownsig_drops.c`) and its drop
glue releases the rc / ref fields (`emit_owned_capture_release`,
`emit_expr.c`). Only in a whole-program compile with no `^multishot`
handler (`cps_program_resumes_once`), as owned containers. Fixture
`byval-struct-captured-by-escaping-lambda`, now leak-checked.

**Fixed 2026-12-14: the let-aliased lambda handed back**, `(let [h (Hold
1 (ref k)) f (fn [] ..h..)] f)`. The factory was not marked as returning a
fresh closure (`returns_fresh_closure`, `elab_fns.c`), whose tail walk
stopped at the name `f`, so no caller freed the env -- nor, through its
glue, the struct's `ref`. The walk now follows a tail that names a lambda
the innermost `let` binds, through the `do` a struct-dropping `let` wraps its
body in, when the local is named nowhere else and nothing after it can
suspend. A second mention (a call, a sibling lambda capturing it) still
declines. Fixtures `let-aliased-lambda-env-freed` (leak-checked; 400 B in 20
allocations before) and `let-aliased-lambda-env-kept`.

**Still leaking (never a use-after-free):** a struct two lambdas capture, or
one made in a loop, or one named again after the lambda is made (`(println
(.n h))`: the env is freed but not the field); a struct with closure fields
(fnfield owns those); and a `^mut` local.

## Fix directions

- Bind the temporary in a `let` around the call when the slot only reads,
  as `call_release_fresh_rc_args` does for a fresh bare `rc` operand
  (`elab_rc_release_fresh_operand`); the `let`'s field drop then frees it.
- Or give a callee-side drop to a by-value parameter that the callee owns,
  with every caller cloning or refusing a shared view (a global, a `^borrow`,
  a container element) -- a larger change.
