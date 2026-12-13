# mut-glued-sum-local-set-leaks

Severity: low (a leak, flag or no flag, never an early free). Narrowed
2026-12-06; what is left is below.

A `^mut` local of a sum whose payload is a boxed struct -- `(Option Pos)`,
`(Result Pos E)`, a defdata over a plain struct -- leaked every payload box
it ever held once it was `set!`: the scope-exit free
(`let_binding_vsp_box_freeable`, `src/compiler/emit_expr.c`) declines a
reassigned local, because the escape walk counts a `set!` of the binding as
an escape (a reassigned owner would free whatever it holds last).  The
search loop every imperative program writes leaked one box a call:

```turmeric
(defstruct Pos [x : int y : int])
(defn find [k : int] : (Option Pos)
  (let [^mut out (None) ^mut i 0]
    (while (< i 5)
      (when (= i k) (set! out (Some (Pos i 9))))
      (set! i (+ i 1)))
    out))
```

## Fixed 2026-12-06

When every `set!` of the local stores a fresh sum (a constructor, or a call
of a producer stamped fresh) and nothing else keeps it, each `set!` frees
the box it replaces once the new value is in a temp (`emit_set_stmt`,
`src/compiler/emit_stmt.c`; the walk admits such a store through the
`g_esc_set_ok` hook, `vsp_mut_box_binding_escapes`), and:

- the scope frees the last one (`let_binding_vsp_mut_set_mode` 1), on the
  ordinary path and the tail-call path (`let_binding_push_scope_frees`);
- or the `let` hands the last one out as its value (mode 2), and the
  producer is stamped fresh (`fresh_let_binding_returned`,
  `src/compiler/elab_fns.c`), so its caller frees it -- `find` above.

Fixture `mut-glued-sum-local-set-frees-replaced` (leak-checked).

## Still leaking

1. A `set!` whose value is a call that is not fresh, `(set! out (same
   out))`, or has a tail that is not -- `(if c out (Some ...))` keeps the old
   value on one path.  (**Fixed 2026-12-10:** a value whose every tail is
   fresh -- `(set! out (match out (Some p) (Some (Pos (.x p) 1)) (None)
   (None)))`, an `if` or `do` of constructors -- now frees what it replaces:
   `vsp_value_tails_fresh`, `src/compiler/emit_expr.c`; fixture
   `mut-glued-sum-set-from-match-frees-replaced`, leak-checked.)
2. A local any use of which keeps it -- an alias `(let [q out] ...)`, a push
   into a container, a struct field, a capturing lambda: declined whole, as
   before (freeing the replaced box would free the alias).
3. A function that performs an effect: the CPS emitter lowers its `let`s
   itself and never registers the local, so its stores free nothing.
4. A struct of closures as the payload: the box is freed without the
   struct's glue (`vsp_free_glue` stays off for a reassigned local), so the
   closures in it still leak.  (**Fixed 2026-12-13:** when the init and every
   stored value build their closures right there -- a closure literal or a
   named function, through `if` / `match` tails -- and no use of the local
   keeps them, each `set!` and the scope's free of the last box run the
   struct's glue (`let_binding_vsp_mut_glue`, the registration's
   `g_vsp_set_glue`); fixture `mut-glued-sum-local-closure-struct-freed`,
   216 B in 9 allocations before.  A store that reuses the old value's
   closure, a struct something keeps, and a local handed out (mode 2) still
   release the box alone, or nothing, as before:
   `mut-glued-sum-local-closure-struct-kept`.)

Found probing realistic programs under owned-containers-plan P7
(2026-12-06).
