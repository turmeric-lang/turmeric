# An `rc` parameter a callee keeps or hands back, passed a global, is freed under the global

**Severity: high (heap-use-after-free in the default build) for the hand-back
and keep shapes; medium (one leaked count per call) for the rest.** Filed
2026-12-02, left over from
[rc-global-read-moves-out-of-the-global](../archive/rc-global-read-moves-out-of-the-global.md),
which fixed the shapes where a global's `rc` handle becomes an owner in the
function that reads it.

## Repro

```turmeric
(defstruct ^move Blob [tag : int])
(def ^mut r : rc<Blob> (rc/of (make-struct Blob 7)))

(defn id [x : rc<Blob>] : rc<Blob> x)                  ; hands it back
(defn keep [x : rc<Blob>] : int (let [y x] (rc/strong-count y)))  ; keeps it

(defn use-id [] : int (let [y (id r)] (rc/strong-count y)))

(defn main [] : int
  (println (use-id))
  (println (use-id))    ; ASan: heap-use-after-free in rc_strong_count
  (println (keep r))
  (println (keep r))    ; the same
  0)
```

And the leak, with a local:

```turmeric
(defn peek [x : rc<Blob>] : int (rc/strong-count x))
(let [a (rc/of (make-struct Blob 1))]
  (let [b (rc/clone a)]
    (peek b))
  (rc/strong-count a))  ; => 2: b's count was never released
```

## Root cause

The calling convention for an `rc` parameter is a move with no release:

- the caller marks a local it passes as moved, so the local's scope-exit
  drop is suppressed (`elab_call.c`, the Phase 11 move tracking in the
  user-call argument loop);
- the callee owns the parameter -- it may `let`-bind it (the binding
  auto-drops), return it (the caller's `let` auto-drops the result), or
  store it -- but releases nothing it does not hand on. A callee that only
  reads it (`peek`) leaks the count.

A global's handle carries no count the caller can hand over: the global keeps
its own. So passing `r` is a borrow, and a callee that disposes of its
parameter (`keep`) or hands it back to an owner (`id`) releases the global's
own count. The same goes for an `rc` field of a global struct, a `^borrow`
parameter, or a field of a parameter.

Before 2026-12-02 the first use of `r` in a function also marked the global
moved, so a second use there was TUR-E0005, and a `let` of `r` in the caller
freed it too. Those are fixed: a global is not moved by a use, and a shared
view (`elab_expr_is_shared_view`) becoming an owner -- a let-local, a
function's result, a `return`, a constructor's rc field, a `set!` of a
releasing local or field -- takes a count of its own (`elab_clone_shared_rc`,
`elab_own_byval_copy`).

## Fix directions

1. **The callee releases an `rc` parameter it does not hand on**, as a `let`
   local is released (the same moved / consumed checks, `is_binding_consumed`),
   and a caller passing a shared view clones it (`EX_RC_CLONE`) so the callee
   always owns one count. This closes both: the use-after-free (the callee's
   release takes the clone, not the global's count) and the leak. Every
   `rc`-taking function changes, so it wants the whole suite and the rc
   fixtures; inline-C bodies keep their parameters as they are.
2. **Cheaper, partial:** extend the non-retain inference
   (`nonretain_ptr_param_mask`, elab_fns.c) to `rc` parameters, and clone a
   shared view passed to a parameter the callee is not proven not to keep.
   This turns the use-after-free into a leak of one count per call into a
   keeping callee, and leaves the read-only leak as it is.

Under `--enable=owned-containers` an `rc` global or a struct global with an
`rc` field would be a place, and a `set!` releasing the old count makes the
same borrow question (a callee holding the global's word when it is replaced)
one the place's lend counting answers; see
[owned-containers-plan](../upcoming/owned-containers-plan.md).
