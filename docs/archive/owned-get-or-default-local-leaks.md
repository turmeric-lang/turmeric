# owned-get-or-default-local-leaks

Severity: medium (a leak under `--enable=owned-containers`, every time the
default is taken; no use after free). Found and resolved 2026-12-06.

The get-or-default idiom binds a local to an element read on one path and a
fresh container on the other. The owned pass could not drop such a local:
on the read path it holds an element its container owns, and freeing it
would be a double free. So it dropped nothing, and the fresh default leaked
every time it was made.

## Repro

```turmeric
(defn main [] : int
  (let [m : (Map int (Vec int)) (map-assoc (map-new) 1 (vec-of 1 2))]
    (let [v (if (map-has? m 2) (map-get m 2) (vec-new))]
      (println (vec-len v))))
  0)
```

Under `--enable=owned-containers` this printed `0` and LeakSanitizer
reported the `(vec-new)` box. The same shape with a `match` init, or a
`mutmap-get` read, leaked the same way.

## Cause

`ov_scope_drops` (`src/compiler/elab_owned.c`) drops a container local only
when its init is fresh on every path (`owned_vec_init_is_fresh`), or through
the `unless` / soft paths, which need the init to be fresh or a parameter's
container. An `if` or `match` with a fresh leaf beside a borrowed-read leaf
is neither, so the local got no drop.

## Resolution

Such a local is now "mixed" (`ov_mixed_leaves` finds both kinds of leaf).
It gets a synthetic bool local, its flag (`Binding.owned_ovf_flag`):

- each fresh leaf is stamped (`Expr.owned_ovf_set`), and the C emitter sets
  the flag right after that leaf's value, inside its own branch;
- the scope drop runs under a guard, an EX_BOOL_LIT `false` stamped with the
  flag (`Expr.owned_ovf_read`, built by `ov_guard_flag`), which the C
  emitter reads as the flag;
- the emitter declares the flag (`emit_ovf_decl`) ahead of the init, in
  `emit_let_value` and in the self-tail-call `let` path of `emit_fns.c`,
  and a defer thunk that runs the guarded drop captures it beside the local
  (`emit_frame_push_defer`).

Anything that does not know the stamp -- the interpreter, the CPS backend,
an emitter path that never declared the flag -- reads `false` and drops
nothing: the old leak, never a double free. The R2 walks that would read the
guarded drop as freeing a borrow (`ov_g_ok`, `ov_order`) skip it, as they
skip the `unless`-guarded drop of owned-result-of-local-argument-leaks.

Fixture: `owned-get-or-default-local` (`requires.leak-check`): a persistent
map, a mutable map, an early return, the map and the local in one `let`, a
`match` init, a nested `if`, and a loop.

## Still open

A function that returns the idiom's value,
`(defn get-or [m k] (if (map-has? m k) (map-get m k) (vec-new)))`, is still
TUR-E0720 (its value may be a borrowed read), as is a lambda that captures
the local. In an effect-performing function the CPS backend does not
declare the flag, so the default still leaks there.
