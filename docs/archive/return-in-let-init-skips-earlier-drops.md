# return-in-let-init-skips-earlier-drops

**RESOLVED 2026-12-04.** Severity was medium (leak, no diagnostic). A
`return` -- or a `?`, which lowers to one -- in a `let` binding's init left
without the scope drops of the bindings before it.

## Repro

```turmeric
(defn halve [n : int] : (Result int cstr)
  (if (= (mod n 2) 0) (Ok (/ n 2)) (Err "odd")))

(defn f [n : int] : (Result int cstr)
  (let [r (ref 5)
        h (? (halve n))]
    (Ok (+ @r h))))

(defn main [] : int
  (println (ok? (f 3)))
  0)
```

Compiled with ASan, `(f 3)` leaked the cell `r`, 8 B a call. Under
`--enable=owned-containers` the same shape leaked a container local,
`(let [v (vec-of 1 2) n (? (parse s))] ...)`, on the `Err` path.

## Root cause

An early `return` runs the drops its frame chain has noted
(`emit_frame_run_pending_drops`, from
[auto-drop-defers-skipped-on-early-return](auto-drop-defers-skipped-on-early-return.md)).
A `let`'s drops are noted by the do-emitter while it emits the body, so a
`return` in a binding's init -- which runs before the body -- found nothing
noted for that `let`. The elaborator's `return` bookkeeping
(`elab_returns_release`, for a binding moved later in the body) covered
only moved bindings.

## Fix

- Base (`src/compiler/elab_forms.c`): `elab_let` records where the body's
  returns start in the return log (`ret_body_start`); a binding not
  consumed in the body releases the returns logged in the inits after it
  (`elab_returns_release_upto`), so each runs the binding's drop itself
  (`return_.owed_drops`) after computing its value.
- Owned containers (`src/compiler/elab_owned.c`): each scope drop is owed
  to the returns in later inits (`ov_owe_init_returns`), skipping a lambda's
  own `return` and one that hands the local over; a drop that names a later
  binding is owed only after that binding. A struct handed whole to a later
  binding gets plain field drops owed to the returns before it
  (`ov_owe_xfer_returns`). A tentative drop is emptied in place, so the
  shared copies are cancelled with it.

The nested-`let` merge of owned-containers-plan P5 now also takes a
statement that may `return` or `?`.

Pinned by `return-in-let-init-drops-earlier` (base, 32 B leaked before) and
`owned-return-in-later-init` (2056 B leaked before under the flag), both
leak-checked.

Not covered: a let-bound lambda's env, which the emitter frees only on the
`let`'s clean paths
([let-bound-lambda-env-leaks-on-early-return](../reported/let-bound-lambda-env-leaks-on-early-return.md)).
