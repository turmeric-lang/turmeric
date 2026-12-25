# A typeclass method's function result has no one representation

**Status: RESOLVED 2026-12-25** -- see "Fix" at the end.

**Severity: medium (segfault in an accepted program; a type error for the
direct form).** A method declared to return a function, `(mk-one [x : T] :
(fn [int] int))`, returns whatever its instance body yields: a bare C
function pointer when the body names a function, a closure handle when the
body is a lambda. The call's type says neither, so a consumer cannot call
the result, and one that passes it on passes on the wrong kind of word.

Found 2026-12-25 while resolving
[handle-yielding-curried-fn-value-called-as-code](handle-yielding-curried-fn-value-called-as-code.md).
On `main` before that fix too. `tur --interpret` runs every program below.

## Repro

Through a wrapper, one instance returning a plain function:

```turmeric
(defn inc [b : int] : int (+ b 1))
(defclass Mk [T] (mk-one [x : T] : (fn [int] int)))
(definstance Mk [int]
  (mk-one [x : int] : (fn [int] int) inc))
(definstance Mk [bool]
  (mk-one [x : bool] : (fn [int] int)
    (fn [b : int] : int (if x (* b 10) b))))
(defn via [x : int] : (fn [int] int) (mk-one x))
(defn via-b [x : bool] : (fn [int] int) (mk-one x))
(defn main [] : int
  (println ((via 1) 3))        ; segfault; the interpreter prints 4
  (println ((via-b true) 3))   ; 30
  0)
```

Ascribed, with only the lambda instance (so the value is a closure):

```turmeric
(defn main [] : int
  (let [f (:: (mk-one true) (fn [int] int))]
    (println (f 3)))           ; segfault; the interpreter prints 30
  0)
```

Called directly, which no instance makes work:

```turmeric
(println ((mk-one 1) 3))
;; error [TUR-E0002]: function '__call_head_11' returns ?, which is not
;; callable
```

`(app (mk-one 1) 2)` with `app`'s parameter typed `(fn [int] int)` is a
TUR-E0001: "expected a function of type (fn [int] : int), got (fn [] : ?)".

## Root cause

The emitted instances differ in their return type:

```c
static tur_fnptr_int64_t_int64_t_t __inst_Mk_mk_hyone_int(int64_t x) {
        return inc;
}
static int64_t __inst_Mk_mk_hyone_bool(bool x) {
        ...
        return (int64_t)(intptr_t)__t73;     /* the closure's env */
}
```

- A `defn` with a declared function result always returns a closure handle
  (fn-value-fat-normalization stage 2): its tail leaves are normalized, a
  bare function is wrapped, and the result type is marked `boxed`. The
  block that does it leaves instance methods out by name
  (`src/compiler/elab_fns.c:16630`, the `__inst_` test; the same test at
  `:16565`), and they keep the carrier chosen from the body
  (`emit_inst_fn_return_carrier`, `src/compiler/emit_core.c:513`).
- So the method call cannot be given the declared type.
  `method_callable_result_type` (`src/compiler/elab_typeclasses.c:6077`)
  returns it only when it is marked `boxed`, and otherwise a shell,
  `(fn [] : ?)`. Its comment gives the reason: typing an unboxed result as
  a function would miscompile a direct call. That shell is the TUR-E0002
  and the TUR-E0001.
- `via`'s tail normalization meets the shell, cannot tell which kind of
  word it holds, and passes it through as the handle its own type promises:
  `return __ps_208;` with `__ps_208` a `tur_fnptr_...`. Its caller reads a
  code pointer as an env.
- The ascription claims the declared type for the word, and the call
  through it goes thin.

The existing fixtures (`instance-closure-return-capture-int` and its
neighbours) apply the result through an inline-C helper, which reads the
closure layout itself.

## Tried 2026-12-25

Lifting the two `__inst_` tests in `elab_fns.c` changes nothing: all four
programs above behave as before. An instance method is not built by that
path. `elab_typeclasses.c` assembles the impl's function type itself (the
"Closure-returning instance methods" block, near line 4995, which attaches
the declared result unmarked), so the normalization has to be done there,
on the impl's elaborated body.

## Fix directions

- Give instance methods the stage 2 treatment: normalize the tail leaves of
  an impl whose declared result is a concrete function type, mark the result
  `boxed`, and spell the dict field and the impl's signature from that
  (`emit_inst_fn_return_carrier` then has one answer).
  `method_callable_result_type` returns the declared type from then on, and
  the direct call, the ascription and the wrapper all work. An arrow-head
  class (`[^f]`) refines its result from the body in pass 2 and needs
  checking separately.
- Until then, refuse what cannot work: an ascription of a method's function
  result to a function type, and a `defn` tail that returns one, could be a
  diagnostic instead of a segfault.

## Fix (2026-12-25)

The first direction. `elab_definstance` normalizes the method's result once
its body is elaborated (pass 2), through a helper that shares the `defn`
code: `elab_fn_result_normalize_body` (`src/compiler/elab_fns.c`) converts
every tail leaf and every `(return v)`, marks the declared result `boxed`,
and marks the function results nested in it. Nothing else changed:

- `method_callable_result_type` already returns a `boxed` result, so the
  method call now carries the declared type. The direct call, the ascription
  and the wrapper `defn` work, at any depth of currying.
- `emit_inst_fn_return_carrier` already steps aside for a `boxed` result, so
  the dict field and the impl signature are both `void *`.

A thin leaf -- a named function or a captureless lambda -- takes the
**static** closure box rather than a box allocated per call. Without that
each call of such a method leaked 24 bytes, which the old bare pointer did
not: no caller owns a method's result, since a call through a dictionary
cannot know which instance ran.

Left as they were: an inline-C body, a declared result with a type variable
in it, and the arrow head (`[^f]`), whose result is refined from its body.

**What changes for existing code.** A method result read from inline C is a
closure handle from every instance now. Four fixtures
(`instance-closure-return-simple`, `-bool`, `-float`, `-nested`) applied a
captureless result through a cast to a bare function pointer, the only way
to call one before; they call it directly now.

**Not fixed.** A capturing lambda returned by a method is a fresh env that
nothing frees (24 bytes per call in `instance-closure-return-capture-int`,
before and after). A `defn` factory's caller frees its result because the
factory is marked `returns_fresh_closure`; an instance method is not.

Pinned by `tests/fixtures/typeclass-method-fn-result/`: three instances with
a named function, a lambda and a join of the two as bodies, each read
directly, through a constrained generic, through a wrapper `defn`, as an
argument, from a struct field, from a `let` and from a `Vec`. Compiled, JIT
and interpreter agree. Guide:
[typeclass-internals-guide](../guides/typeclass-internals-guide.md).
