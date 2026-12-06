# An `rc` parameter a callee keeps or hands back, passed a global, is freed under the global

> **Fixed 2026-12-05,** by fix direction 2 made exact. Each function's `rc`
> parameters get a read mask (`elab_infer_rc_read_mask`,
> `src/compiler/elab_fns.c`; `Binding.rc_read_param_mask`): a greatest fixed
> point that calls a parameter *read* when every mention of it, or of a
> counted part of it (an `rc` field of a struct parameter), is the operand of
> `rc/clone`, `rc/strong-count`, a weak, a deref or a field read, sits in a
> read-only slot of another call (`^borrow`, a callee's own read bit, the
> function's own recursive slot), or is captured by a lambda (the env takes a
> count of its own). A body with inline C keeps every parameter. At a call
> (`call_arg_rc_clone`, `src/compiler/elab_call.c`):
>
> - a shared view -- a global, a `^borrow`, a field of either, a deref, an
>   element read -- passed to a slot the callee keeps (or may keep: a closure,
>   a parameter, an instance method) gets `EX_RC_CLONE`, or
>   `elab_clone_shared_rc_product` for a struct holding rc fields; a callee
>   defined later is resolved with its mask after its body
>   (`PendingSpineClone.rc`);
> - an `rc` local passed to a read slot is lent, not moved, so its own scope
>   exit releases the count (the leak half).
>
> Constructors keep their own rc-field clone, extern-C callees and `^borrow`
> / `^unique ^mut` slots are untouched. Both engines and CPS callers (a
> function that holds a `handle`, a performing function) print the same.
> Fixtures `rc-param-shared-view-cloned` and `cps-rc-param-shared-view-cloned`
> (both leak-checked). Left over, each its own report:
> [cps-rc-param-in-performing-fn-refused](../reported/cps-rc-param-in-performing-fn-refused.md)
> (pre-existing) and
> [rc-field-of-temp-struct-never-released](../reported/rc-field-of-temp-struct-never-released.md)
> (a read of the rc field itself off a struct a call returns keeps its count;
> a plain field read, `(.n (wrap r))`, is released since the same day --
> without that, the call-site clone made a global passed there gain a count
> per call, where before the temporary held the global's own word and a
> release would have freed it under the global).
>
> Severity was: high (heap-use-after-free, default build).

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
