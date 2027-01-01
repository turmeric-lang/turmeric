#ifndef TUR_EXPR_H
#define TUR_EXPR_H

#include <stdint.h>
#include <stdbool.h>

#include "arena.h"
#include "buf.h"
#include "forms.h"   /* Span */
#include "symbols.h"
#include "types.h"
#include "lifetimes.h"  /* Phase 13: Lifetime annotations */
#include "typeclass.h"  /* Phase 15: Typeclass constraints */
#include "effect.h"    /* Phase 19: Algebraic effects */

/* Bit for argument index `i` in a per-arg uint64 bitmask (poly_arg_mask,
 * poly_agg_arg_mask).  Yields 0 for i >= 64 so ordinary functions with more
 * than 64 parameters do not trigger an undefined shift -- their masks are 0,
 * so no bit is ever needed past 63.  Only rank-2-poly/aggregate-carrier args
 * set bits, and a single call carries at most 64 of those. */
#define ARG_IDX_BIT(i) ((i) < 64 ? ((uint64_t)1 << (i)) : (uint64_t)0)

/* Forward declarations. */
typedef struct Expr        Expr;
typedef struct Binding     Binding;
typedef struct BuiltinSpec BuiltinSpec;
typedef struct FnDef       FnDef;      /* Phase 2: function definition */
typedef struct ExternC     ExternC;    /* Phase 2: extern C declaration */
typedef struct InlineC     InlineC;    /* Phase 2: inline C block */

/* UT1: Alias state for uniqueness checking.
 * AS_UNIQUE: no live aliases for this binding.
 * AS_ALIASED: at least one other live binding refers to the same value. */
typedef enum AliasState {
    AS_UNIQUE  = 0,  /* Default: no aliases */
    AS_ALIASED = 1,  /* One or more aliases exist */
} AliasState;

/* ST1: Usage state for substructural discipline checking.
 * Tracks how many times a binding has been referenced.
 * USAGE_UNUSED == 0 so zero-initialised Bindings start unused. */
typedef enum UsageState {
    USAGE_UNUSED    = 0,  /* Not yet used */
    USAGE_USED_ONCE,      /* Used exactly once */
    USAGE_USED_MANY,      /* Used two or more times */
} UsageState;

/* Which compiler mint site a synthesized binding came from (Binding.synth_kind).
 * Diagnostics use it to say where the fix goes -- a lambda takes its own row,
 * an instance or default method takes its class method's -- and to skip a
 * lint on a binding nobody can annotate. */
typedef enum SynthKind {
    SYNTH_NONE = 0,          /* a person named it */
    SYNTH_LAMBDA,            /* lifted `fn` literal, `__fn_N` */
    SYNTH_INSTANCE_METHOD,   /* `__inst_<Class>_<method>_<type>` */
    SYNTH_DEFAULT_METHOD,    /* `__default_<Class>_<method>`, a defclass default body */
    SYNTH_FORWARDING_WRAPPER /* `__poly_N`, forwards to a function passed to a rank-2 param */
} SynthKind;

/* A Binding is the resolved target of a `let`/`def`/`defn` name introduction.
 * Bindings are owned by the elaborator and live in the arena. */
struct Binding {
    const Symbol *name;
    Type          type;
    /* async-await-payload-is-int64-only: when this binding was initialised
     * by an `(async ..)` (through ascriptions), the thunk's declared result
     * type -- what `(await <this>)` reads the future's int64 slot back at.
     * NULL otherwise.  The future itself stays `ptr<void>`. */
    const Type   *async_payload;
    /* generator-yield-payload-is-int64-only: when this binding was initialised
     * by a `(gen-next g)`, the generator's element kind, for the `gen-unwrap`
     * that reads the binding.  gen_elem_set false otherwise. */
    TypeKind      gen_elem_kind;
    bool          gen_elem_set;
    const char   *gen_elem_tyvar;   /* generator-in-generic: see TY_GENERATOR */
    const Type   *gen_elem_type;    /* generator-type-plan: full element type, or NULL */
    bool          is_mut;
    bool          is_global;     /* top-level def vs. local let */
    bool          is_param;      /* function/extern parameter binding */
    /* perform-does-not-typecheck-its-arguments: this binding's type was NOT
     * written by the author -- it is the carrier default an un-annotated `fn` /
     * `defn` parameter takes (`saffron_default_param_kind`: TY_INT in a typed
     * file, TY_ANY in a Saffron one).
     *
     * The distinction matters because a defaulted TY_INT is not a claim that the
     * value is an integer; it is "one untyped word", and an un-annotated lambda
     * param routinely carries a `cstr` through it -- deliberately, since the
     * bidirectional inference that would refine it is gated OFF for primitive
     * expected types to avoid codegen churn (see elab_fn's expected_type arm).
     * So a type check that treats every TY_INT as an integer reports working
     * code; `(fn [msg] (perform (Log msg)))` against `Log [msg : cstr]` is the
     * shape, and it appears seven times in the fixture corpus.
     *
     * Cleared again when something DOES determine the type (bidirectional
     * inference from an expected fn type), because at that point the type is
     * known rather than defaulted. */
    bool          type_is_carrier_default;
    /* True when this binding was introduced by destructuring an ADT
     * constructor pattern in a `match` arm (e.g. `f`/`g` in `(AddF f g)`).
     * collect_free_vars uses it to capture a function-typed match-arm payload
     * invoked as a callee inside an inner closure -- the same env-capture a
     * function-typed parameter gets -- without also capturing a letrec/named-let
     * self-recursive fn binding (which is neither param nor match binding).
     * See hkt-cata-function-typed-carrier-not-threaded. */
    bool          is_match_binding;
    /* True when this binding was introduced by a `letrec`/named-let binding
     * group.  collect_free_vars uses it (together with the active
     * `letrec_self_group` exclusion set) to capture a letrec-bound fn that is
     * invoked as a callee from inside a NESTED closure -- which must reach the
     * outer closure value through its env -- while still leaving a *direct*
     * self/mutual-recursive call in the init's own top-level body to the
     * recursion machinery (it is excluded, never captured).  See
     * hkt-matcher-cata-fnarg-on-toplevel-defn-and-env-struct-collision (Edge 1). */
    bool          is_letrec_binding;
    /* letrec-mutual-recursion-between-capturing-closures: set by elab_letrec's
     * pre-scan on a group member whose `fn` init is predicted to capture (it
     * names a local outside the group, or calls a member that does).  A call to
     * such a member from a SIBLING's top-level body is a capture, not recursion
     * -- even before the member's own init is elaborated -- and the emitter ties
     * the knot by patching the sibling's env slot once the member is bound.
     * `letrec_elaborating` marks the member whose init is being elaborated
     * right now: its own self-call stays excluded (the S5 env-ptr self-call). */
    bool          letrec_predicted_closure;
    bool          letrec_elaborating;
    uint32_t      id;            /* unique within the program */
    Span          span;
    /* TY4: lexical scope depth at declaration (0 = outermost). Stamped by
     * binding_new from the live scope chain; the borrow-escape check compares
     * a borrow referent's depth against where the borrow lands. */
    uint32_t      scope_depth;
    /* Phase 3: For closure bindings, this points to the thunk function binding */
    struct Binding *closure_fn_binding;
    /* generic-closure-return-type-app (Defect B): for a call-head temp
     * (`((pure 5))` -> `(let [__call_head_N (pure 5)] (__call_head_N))`), the
     * head INIT expression that produced the closure value.  The emit-side
     * thunk direct-call uses it to find which OUTER spec the init resolved to
     * (via the specialized-call registry) and target that spec's inner-closure
     * CLONE instead of the shared generic base thunk -- the base bakes the
     * un-monomorphized body (a `ctor_Cons` that is never emitted).  NULL
     * everywhere else. */
    struct Expr *closure_head_init;
    /* let-bound-nullary-generic-retyped-invalid-c: a let binding's
     * initializer when it is a call, so S4 (elab_call.c), which pins the
     * binder's open type from a later sibling argument, can ground that call
     * to the same instantiation.  NULL everywhere else. */
    struct Expr *let_init;
    /* set-bang-of-local-with-open-type-refused: the initializer when it is a
     * `let` whose body is a call -- `(Some (vec-new))` with its argument
     * hoisted into a temp, as the interpreter's elaboration builds it.
     * NULL everywhere else; only ng_open_poly_local reads it. */
    struct Expr *let_init_wrapped;
    /* rc-count-kept-by-fresh-arg-and-global-set: an rc global a program
     * releases by hand, `(rc/drop g)`.  Its `set!`s then keep the hand-managed
     * convention and release nothing themselves. */
    bool rc_hand_dropped;
    /* fn-value-fat-normalization (effect-row increment): for a `__borrowc`
     * hoist temp of a CAPTURING closure, the lifted lambda's binding.  A
     * dedicated field, NOT closure_fn_binding -- that one carries direct-call
     * semantics at emit (the thunk direct-call path) and setting it on the
     * hoist temp reroutes pure fat dispatch.  Read only by the CPS coloring /
     * threadability walks, which must resolve the temp back to the lambda. */
    struct Binding *hoist_closure_fn_binding;
    /* Returned-closure metadata: if evaluating this binding yields a closure value,
     * this points at the closure's thunk binding. */
    struct Binding *returns_closure_fn_binding;
    /* poly-closure-result-specialization: true when the returned inner closure's
     * body fat-dispatches a captured (ptr<void>/fn-typed) closure -- i.e. its
     * intermediate result types are erased to the int64 carrier and cannot be
     * resolved to a float per-monomorphization clone.  Such a body is NOT
     * register-class-safe to specialize (the emit trigger skips it; elab keeps
     * the TUR-E0705 hard error for a float binding rather than miscompile). A
     * dispatch-free inner body (e.g. `(fn [t] : A val)` returning a captured
     * value) is safe and IS specialized. */
    bool closure_return_dispatches;
    /* poly-closure-inner-dispatch-result-erased (Direction 3): true when the
     * returned inner closure's body dispatches through a binding that Direction 3
     * cannot handle (TY_PTR_VOID bare-fat, or TY_FN without a named-tyvar
     * result_full_type).  Used to gate TUR-E0705 and the inner-spec trigger:
     * if this is false (all dispatches are typed-fn with recoverable result),
     * Direction 3 in emit_expr.c can derive the correct dispatch C type. */
    bool closure_return_dispatches_untyped;
    /* let-bound-sf-loses-outer-arg-type: true when this function's *return value*
     * is itself a fat closure box (its body evaluates to a capturing closure),
     * as opposed to a thin function pointer that merely returns a closure when
     * called.  Lets a let-binding of (f ...) decide between marking the result a
     * closure value (closure_fn_binding) vs a thin closure-returning fn
     * (returns_closure_fn_binding). */
    bool          returns_boxed_closure;
    /* Phase 5: Move semantics - whether this ref binding has been moved */
    bool          is_moved;
    /* byvalue-recursive-adt-boxes-are-never-freed (Residue 1): the two ways
     * `is_moved` gets set, kept apart because the scope-exit spine drop needs
     * the distinction and the move CHECKER does not.  `moved_owning` -- some
     * use handed ownership on for real (a call that may retain, a let
     * rebinding, a return).  `lent_to_nonretaining` -- some use passed the
     * value to a callee whose inferred mask says it neither keeps a pointer
     * into it nor can hand one back, so ownership stayed here.  Both are
     * sticky (never rolled back with the per-branch move-state snapshots): a
     * lend in one arm and a real move in the other must read as moved-for-
     * real, and that is what "sticky owning" gives.  The static rule is
     * unchanged -- a lent value is still `is_moved`, so a later use is still
     * TUR-E0201; only the drop decision reads these. */
    bool          moved_owning;
    bool          lent_to_nonretaining;
    /* byval-adt-lend-across-mutual-recursion: some use handed the value to a
     * direct callee whose mask did not say "lends" when the call was
     * elaborated -- a forward reference, or a member of a cycle the masks of
     * which are only final once the whole program is in.  Neither a lend nor
     * a move yet: elab_adt_lend_resolve_pending reads the callee's final mask
     * and turns it into one or the other (lent_to_nonretaining / moved_owning),
     * then decides the let's spine drop the let could not. */
    bool          lent_pending;
    /* affine-drop-handle-consumed-in-one-branch-double-frees: the Drop
     * instance this let-bound local is released through at scope exit, when
     * it is a fresh sole owner of a move-only Drop opaque (what
     * elab_fresh_sole_owner_drop_inst answers for its initialiser) -- else
     * NULL.  The let decides the scope-exit drop only after its body is
     * elaborated; an `if` / `match` inside that body needs the answer at its
     * join, to release the value on the paths that did not hand it on. */
    struct TypeClassInstance *scope_drop_inst;
    /* owned-drop-parameter-is-never-dropped: a by-value parameter of an
     * ^affine move-only Drop opaque, in a Turmeric-bodied `defn`.  The caller
     * gave the value up when it passed it, so the function owns its release
     * (scope_drop_inst is set as for a let local).  A parameter is not an
     * ^affine BINDING -- a second use is not TUR-E0150 -- so this flag is
     * what makes the elaborator count its uses, quietly, for the one question
     * the drop needs answered: did this path hand it on?  usage_state goes
     * UNUSED -> USED_ONCE on a use, back to UNUSED when that use turns out to
     * be a ^borrow argument, and to USED_MANY on any further use. */
    bool          owned_drop_param;
    /* local-struct-drop (fn-field): set by the elaborator's byvalue-struct-field
     * drop pass when this let-bound by-value struct local (a) passes the same
     * moved/consumed/escape guards that admit an rc/ref field auto-drop and (b)
     * owns >=1 BOXED fn-field.  Unlike rc/ref fields (freed via an injected
     * `(defer (drop! (.f o)))`), the fn-field box is freed at scope exit by the
     * DIRECT emitter (emit_let_value -> `drop_fnfields_<T>(&o)`), NOT a defer:
     * a `(defer (drop! (.fn o)))` reads a fat-fn field that the CPS/DK backend's
     * continuation-capture admission rejects, evicting a colored fn to the
     * retired direct/fiber path.  Emitting the free directly keeps colored
     * functions untouched (CPS lowering never runs emit_let_value; the box leaks
     * there exactly as it did before local fn-field drops existed) while
     * uncolored functions release it. */
    bool          drops_fn_fields;
    /* closure-stored-beyond-its-let-has-no-owner (the CPS half): the same
     * answer with a `perform` in the `let` not counted as an escape
     * (fnfield_struct_escapes_reaped).  Read ONLY by the CPS backend, which
     * frees through the entry boundary's reap list -- after every resume the
     * entry sees, so a multi-shot resume re-running the body finds the
     * closure alive.  The direct emitter's scope-end free has no such
     * guarantee and keeps reading drops_fn_fields. */
    bool          drops_fn_fields_reaped;
    /* closure-stored-beyond-its-let-has-no-owner (partial ownership): a struct
     * binder that owns SOME of its boxed closure fields but not all -- a
     * lambda it was built from beside a caller's closure, `(P cap f)`.  Bit
     * fi: field fi is this binder's to free.  Zero for a full owner
     * (fnfield_owner, which owns them all) and for a binder that owns none.
     * Decided at the end of elaboration (fnfield_resolve_ownership). */
    uint32_t      fnfield_part_mask;
    /* ...and the direct emitter frees exactly those fields at scope end: no
     * copy outlives the `let`, as for drops_fn_fields.  The CPS backend does
     * not read it (a partial owner there leaks, as before). */
    bool          drops_fn_field_part;
    /* ...and the CPS backend's answer, a `perform` in the `let` no escape,
     * as drops_fn_fields_reaped is for a full owner (emit_fnfield_reap). */
    bool          drops_fn_field_part_reaped;
    /* async-capturing-body-env-never-freed: this let-bound fresh capturing
     * closure's only use is as the body of one `async` spawn, so the SPAWN
     * owns its env box (tur_async_owns_env, dropped when the body settles)
     * and the let does not drop it (set by the direct emitter's let, read at
     * the spawn: async_spawn_owns_env). */
    bool          spawn_owns_env;
    /* async-capturing-body-env-never-freed: this let-bound fresh capturing
     * closure, whose captures are plain numbers, is spawned in a way no one
     * spawn may own -- more than once, some spawn not awaited where it is
     * written.  Each spawn then runs a COPY of the env box that it owns and
     * drops when its body settles, so a spawn is not an escape of the
     * original, and the let drops the original at its scope exit.  Set by the
     * direct emitter's let (let_mark_spawn_owned), read at the spawn and by
     * the escape walk.  The closure, for its env struct's name. */
    const struct Closure *spawn_copy_closure;
    /* async-capturing-body-env-never-freed (shared env): a let-bound lambda
     * spawned more than once, some spawn not awaited, whose env a byte copy
     * does NOT describe (a Drop-instance or owned `^fat` capture: a copy would
     * release it twice).  Its box carries a reference count after the env
     * struct and a share glue that releases only at zero; each spawn retains
     * it and owns that reference, and the let's own scope-exit drop is the
     * let's release.  Set by the direct emitter's let (let_mark_spawn_owned)
     * only when every spawn is in the let's own function, so each is emitted
     * after the mark.  The closure, for its env struct's name. */
    const struct Closure *spawn_share_closure;
    /* A lambda that captured this closure local emitted a spawn of it that
     * owns nothing of its box (not copyable, not counted).  Such a lambda may
     * be emitted before the let that binds the local, so the let reads this
     * before it treats the local's spawns as no escape. */
    bool          capture_spawn_unowned;
    /* byvalue-recursive-adt-boxes-are-never-freed: this local is a by-value
     * recursive ADT that does not escape, so the direct emitter frees its SPINE
     * at scope exit (`drop_localowned_<T>(&xs)`).  Emitted directly rather than as
     * an injected defer, for the same CPS-admission reason drops_fn_fields is --
     * and, unlike the rc/ref auto-drop beside it, there is no surface form that
     * frees a recursive box chain to inject. */
    bool          drops_local_owned;
    /* cps-recursive-sum-spine-never-dropped: the same answer with a `perform`
     * in the local's scope not counted as an escape, as drops_fn_fields_reaped
     * is for a closure-owning struct.  Read ONLY by the CPS backend, which hands
     * the spine to the entry boundary's reap list (kind 5) -- freed after every
     * resume the entry sees, so a multi-shot resume re-running the scope's tail
     * still finds it.  The direct emitter's scope-exit drop keeps reading
     * drops_local_owned. */
    bool          drops_local_owned_reaped;
    /* cps-recursive-sum-spine-never-dropped (a local lent to a performing
     * callee): the walk above still failed, so neither flag is set, but every
     * other guard of the drop passed.  The CPS backend asks the walk once more
     * at emit time with each callee's own_cps_lend_mask counted as a lend
     * (emit_let_spine_reapable_cps_lend) -- a mask only final there. */
    bool          spine_reap_cps_lend;
    /* byvalue-recursive-shared-copies-leak: this binding is a SHARED VIEW -- a
     * by-value copy whose owning fields still belong to someone else.  Set on a
     * match binder whose scrutinee is one (a ^borrow, a global, a container
     * element, or a binder of one), and on a let-local of a product with an
     * owning `ref` field initialised from one, which cannot be cloned.  Read
     * by elab_expr_is_shared_view and by the let field auto-drop, which
     * leaves such a local's ref fields to their real owner. */
    bool          shared_view;
    /* Phase 11: span of first move for note chaining diagnostics */
    Span          moved_at;
    /* Phase R5: ^no-unwind attribute on defn */
    bool          no_unwind;
    /* ^used: retain this defn with external C linkage under separate
     * compilation, even when it is unexported and unreachable through the
     * Turmeric call graph. Needed for defns reached only via their mangled C
     * symbol -- hand-written cross-module inline-C bridges and C-ABI callbacks
     * taken by address (Arrow release fns, qsort comparators, signal handlers).
     * Without it the unexported defn is demoted to `static` and the raw
     * `extern <mangled>` reference in another TU dangles at link time. */
    bool          retain_c_linkage;
    /* borrow-checks-gaps: when this `let` binding holds a borrow -- its
     * initializer is `(& place)` or `(&mut place)` -- the local binding whose
     * own storage the place names (borrow_place_root), else NULL.  `set!` of
     * that binding, or of a field path overlapping the borrowed one, is
     * refused while this one is live (elab_borrow_check_write). */
    const Binding *borrow_of;
    const struct Expr *borrow_place;   /* the borrowed place, for field overlap */
    uint64_t       borrow_bound_at;    /* Elab.borrow_clock when bound */
    uint64_t       borrow_last_use;    /* ... at the last use; UINT64_MAX once
                                        * a closure captures it */
    /* Phase T25: true if this binding is an algebraic-effect continuation (k in handle cases).
     * Used to detect continuation escape into async blocks at compile time. */
    bool          is_continuation;
    /* A handler continuation the CPS backend binds as a tur_cloneable_cont
     * wrapping the DK chain, not as the bare chain: the `k` of a fn-payload
     * case (HandleCase.resumable_payload) or of the __Shift handler.  Its
     * resumes go through __dk_resume_word, never the chain-only fast paths,
     * and only it may pass as a `multishot-effect-cont`. */
    bool          cont_is_wrapper;
    /* The type a resume of this continuation delivers -- the enclosing
     * handle's result type -- or NULL when unknown (elab_make_resume falls
     * back to the resume value's type). */
    const Type   *cont_result_type;
    /* The kind the effect operation this continuation answers declares as its
     * result -- what a resume must hand back (elab_make_resume checks the
     * value against it).  Meaningful only when cont_op_result_set. */
    TypeKind      cont_op_result_kind;
    bool          cont_op_result_set;
    /* Phase M1: Module visibility */
    bool          is_exported;          /* listed in module's (export ...) */
    /* G3 (mutable-globals-plan §4.3): this
     * global was exported as `(export (mut g))`, i.e. its module explicitly
     * permits writes from outside.  A plain `(export g)` exports it READ-ONLY:
     * importers may read it, only the defining module may `set!` it.
     *
     * The permission lives at the DEFINITION site, not the use site, so the
     * decision sits with the code that owns the invariant -- the same reason
     * `:sealed` is declared on the opaque rather than asserted by its
     * consumers. */
    bool          is_export_mut;
    /* G4a (mutable-globals-plan §4.4): a
     * `^atomic ^mut` global.  Every read lowers to TUR_ATOMIC_LOAD_* and every
     * `set!` to TUR_ATOMIC_STORE_*, sequentially consistent.
     *
     * Scalars only.  The macro layer takes a POINTER, so unlike thread-local
     * storage this works under the JIT unchanged: atomicity is an OPERATION on
     * storage the JIT already owns, where TLS is storage the host would have to
     * own (see src/runtime/tur_tls.c's header for the same distinction).
     *
     * Does NOT imply `^mut` -- decided 2026-08-05.  `^mut` is the single gate
     * for `set!`, and a second route would make `^atomic` the only annotation
     * conferring write permission as a side effect. */
    bool          is_atomic;
    /* G4b (mutable-globals-plan §4.4, §11.4):
     * a `^thread-local` global.  Each thread gets its own copy, materialized on
     * first access and initialized by running the declared initializer ON THAT
     * THREAD -- which is the whole point: `(def ^thread-local buf (make-buf))`
     * must give each thread its OWN buffer, not share one.
     *
     * Not `__thread`.  C has no dynamic thread-local initialization (a
     * non-constant `__thread` initializer is "initializer element is not
     * constant"), and c2mir has no thread-local storage at all -- it parses
     * `_Thread_local`, warns, and treats the variable as an ordinary global, so
     * every thread would silently share one slot under `tur jit`.  The lowering
     * is a `pthread_key_t` instead: a libc call needs no compiler TLS support,
     * and the key's destructor frees the per-thread block on thread exit, which
     * `__thread` in C would not give us.  See the plan's §11. */
    bool          is_thread_local;
    /* toplevel-def-initializers-run-before-toplevel-expressions: a
     * `^deferred-init` def's elaborated initializer, parked here (the EX_DEF
     * carries no init) until `(__tur-deferred-init__ name)` takes it, once. */
    struct Expr  *deferred_init;
    const Symbol *defining_module_name; /* owning module's name, or NULL for top-level */
    /* Phase M6: explicit C symbol name from ^:export-as attribute, or NULL */
    const char   *c_export_name;
    /* B6 (cps-tramp-resume): true for a typeclass INSTANCE METHOD.  Its
     * c_export_name is an INTERNAL mangled name (`__inst_<class>_<method>_<ty>`)
     * pinned only so the definition matches the dict-slot use site -- NOT a
     * user-facing ABI export.  The CPS/DK backend may therefore emit a `__cps`
     * variant for an effectful instance method (its exported direct entry still
     * backs the dict slot), unlike a genuine `^:export-as` symbol. */
    bool          is_instance_method;
    /* True when the elaborator minted this binding's NAME, rather than a
     * person writing it: a lifted anonymous lambda (`__fn_774`) or a
     * typeclass instance method (`__inst_Eq_eq_qu_int`).  There is no source
     * form a user could navigate to and no name they could have typed, so
     * every surface that enumerates program symbols for a human -- LSP
     * completion, documentSymbol, workspace/symbol -- must skip these.
     *
     * Deliberately its own bit rather than `is_instance_method ||
     * is_lifted_lambda`: those two are *specific* facts consulted by the
     * emitter and the alias rule, and a consumer asking "did a person write
     * this?" should not have to enumerate every species of synthesized
     * binding.  A future mint site opts in with one assignment.
     *
     * Not the same as a `__` prefix.  The stdlib uses that spelling for its
     * own hand-written internal helpers (`__arrow_pair_first`), which do have
     * a source form, are worth hovering, and belong in their own file's
     * outline.  See docs/archive/lsp-completion-internal-symbols.md. */
    bool          is_synthesized;
    /* What a diagnostic should call a synthesized binding, as a whole noun
     * phrase: "anonymous function in 'dfs-or'", "method 'eq?' of instance
     * Eq [int]".  Set at the mint site, where the source facts are still to
     * hand; NULL otherwise.  Read through binding_fn_describe, never
     * directly -- printing `name` for a synthesized binding hands the user a
     * gensym they cannot find in their file
     * (docs/archive/strict-effects-w0030-names-synthesized-lambdas.md). */
    const char   *diag_label;
    /* Which mint site (SynthKind); SYNTH_NONE unless is_synthesized. */
    uint8_t       synth_kind;
    /* Phase P3: HAMT lowering - whether this binding is ^persistent (immutable map) */
    bool          is_persistent;
    /* LT1: Linear type checking — whether this binding holds a linear value */
    bool          is_linear;
    /* LT1: whether the linear value has been consumed (moved/used) */
    bool          is_linear_consumed;
    /* defer-of-linear-consume-counts-at-registration: a `(defer ...)` that is
     * a statement of the `let` binding this value consumes it.  That consume
     * happens at scope exit, so the value can be borrowed until then; the
     * `let` spends it when its body is done (elab_let), and a second consume
     * in between is TUR-E0101. */
    bool          is_linear_deferred;
    Span          linear_defer_span;
    /* linear-value-borrowed-by-closure-outlives-its-consume: this local holds
     * a lambda that captures these ^linear bindings without consuming them
     * (Closure.lin_borrows).  The closure reads them when it runs, so a use
     * of this local after one of them is consumed is refused (TUR-E0101). */
    struct Binding **lin_borrows;
    uint8_t          n_lin_borrows;
    /* Theme 1 (ref<T> deref/auto-drop): true when this ref binding is a
     * non-owning view obtained from `ref/from-rc` -- it shares the rc's
     * payload and must NOT auto-drop.  Such a ref relies on deref being a
     * consumption (it cannot be discharged any other way), so elab_deref
     * leaves it consuming; owning refs (fresh `(ref ...)` or moved) get the
     * non-consuming deref + scope-exit auto-drop instead. */
    bool          is_nonowning_ref;
    /* LB1: ^borrow -- whether this parameter borrows (reads without consuming)
     * its linear/affine argument.  A non-consuming accessor (fs/tmpfile-path,
     * mutex-lock, ...) declares its handle param ^borrow so a later consuming
     * op (fs/tmpfile-free) remains the single legal consumption.  See
     * docs/archive/history/stdlib-linear-handle-borrows.md. */
    bool          is_borrow;
    /* cps-rc-param-in-performing-fn-refused: an `rc` parameter its function
     * only reads (the bit elab_infer_rc_read_mask sets in the function's
     * rc_read_param_mask).  The caller lends the handle and the callee
     * releases nothing, so the CPS backend may carry it as a bare word --
     * across the signature, a continuation env and a call slot -- as it does
     * a `^borrow` one. */
    bool          rc_param_lent;
    /* owned-containers-plan: a `^own` parameter -- the mirror of ^borrow.
     * The callee takes ownership of what it is handed, so the caller may not
     * use it again.  Recorded on the function as own_param_mask; checked at
     * a call under --enable=owned-containers (elab_owned_check_own_args). */
    bool          is_own;
    /* owned-containers-plan R1: this local was moved into a `^own` slot, so a
     * loop body that does it is refused the way a Drop owner's move is. */
    bool          own_moved;
    /* ...on some paths only: an `if` or `match` one arm of which moved it
     * into an owner (elab_owned_join_moved).  It reads as moved after the
     * join -- a later use is TUR-E0005, a loop that may run the move twice
     * is refused -- while the scope exit still drops it on the paths that
     * kept it (ov_move_handoff). */
    bool          owned_maybe_moved;
    /* affine-field-moved-out-twice-accepted: the move was a read of a
     * move-only field, `(rel (.r b))` (elab_affine_field_read_moves). */
    bool          moved_by_field_read;
    /* owned-containers-plan R2: this local is bound to a borrowed read of a
     * container's owning element (`(let [g (vec-get v 0)] ...)`), so it is
     * not an owner R1 can move into a `^own` slot. */
    bool          owned_is_read;
    /* owned-containers-plan P7: a `let` bound one of this struct local's
     * container fields (`(let [xs (. r items)] ...)`), so moving the struct
     * into a container would leave that local sharing what the container now
     * owns: R1 refuses the move. */
    bool          owned_field_lent;
    /* owned-containers-plan P5: this struct local owns every container it
     * holds (built fresh) and hands them all on to one rebuild chain -- a
     * later binding's init or its `let`'s value, `(let [s (make) s (add s
     * 1)] ...)` -- every other use lending them.  That value owns them; this
     * local drops none (ov_struct_whole_xfer). */
    bool          owned_whole_xfer;
    /* ...and the containers of its nested inline parts too: it was built
     * deep fresh (ov_struct_deep_fresh) and only lends them as well. */
    bool          owned_xfer_deep;
    /* owned-containers-plan P7: this `let` local's initializer, whatever its
     * kind (let_init holds a call only), so R1 can tell what a container,
     * glued sum or struct of containers moved into another owner was bound
     * to -- a global's, a parameter's, a field's or an element's value is
     * still that holder's.  Set under --enable=owned-containers only. */
    const struct Expr *owned_init;
    /* owned-containers-plan P4: a lambda's parameter (owned_lambda_param),
     * and a defn parameter the body hands to a `^own` slot
     * (own_consumed_param) -- inferred consuming, so the function's own
     * own_param_mask gains its bit and its callers owe it an owner. */
    bool          owned_lambda_param;
    bool          own_consumed_param;
    /* owned-containers-plan P5: this fresh optional-container or carrier-sum
     * local's scope hands it out by a `match` arm that takes a container it
     * binds -- `(match r (Ok p) (.toks p) ...)` -- and drops it on every
     * other leaf (ov_take_handoff), so such an arm's value is fresh. */
    bool          owned_take_handoff;
    /* sum-with-container-arm-node-never-freed: the same hand-off over a
     * deep sum local whose spine alone is its own (ov_dsum_spine_take): its
     * nodes are freed around a sub-node an arm hands out, never its
     * containers, so the arm's value is a spine (ov_spine_tail), not
     * fresh.  Kept apart from owned_take_handoff, which the fresh readers
     * take for a whole value handed on. */
    bool          owned_take_spine;
    /* An optional container or carrier sum local the scope hands to the
     * `let`'s value on some leaves and drops on the others (ov_cond_handoff,
     * ov_ret_drops): such a leaf owns it. */
    bool          owned_sum_handoff;
    /* owned-containers-plan P5: this deep sum local's scope drop walks its
     * nodes, the first one too (ov_dsum_free_named), so the base drop of a
     * fresh sum local's box (let_binding_sum_box_freeable) steps back. */
    bool          owned_dsum_walked;
    /* owned-containers-plan P5: this `^mut` optional-container local's
     * scope hands its value on (ov_mut_optc_local's hand case): it held only
     * fresh values, each `set!` freed the one it replaced and nothing else
     * names it, so the value it hands on is fresh. */
    bool          owned_optc_handed;
    /* owned-containers-plan P5: a constructor arm's binder -- the match's
     * scrutinee, so R1 can move a container out of a fresh one's binder,
     * `(Ok p) (vec-push! kept (.toks p))`.  Set under --enable=owned-containers
     * only. */
    const struct Expr *owned_binder_scrut;
    /* ...and the container field R1 moved out of it (ov_binder_field_take),
     * which the scrutinee's take hand-off exempts. */
    const struct Expr *owned_binder_taken;
    /* owned-containers-plan P5: a fresh struct local's container field R1
     * moved into an owner as a statement, `(vec-push! rows (.xs a))`
     * (ov_slocal_field_take) -- one field, on up to four paths.  The local
     * reads as moved after each (owned_binder_taken lets a scalar field be
     * read still), and its scope drops the field on the paths that kept it
     * or refuses the take (ov_stake_check). */
    const struct Expr *owned_stakes[4];
    uint8_t            owned_n_stakes;
    /* owned-containers-plan P5: the argument nodes R1 moved this local (or
     * an alias of it) into an owner at, which the path move hand-off finds
     * as statements on some paths (ov_move_handoff); owned_n_moves is 5
     * once more than four were seen. */
    const struct Expr *owned_moves[4];
    uint8_t       owned_n_moves;
    /* owned-containers-plan P5: the sequence number of this binding's last
     * owned move (elab_owned.c, ov_stamp), so a lambda can tell a capture its
     * body moved (elab_owned_check_capture_moves).  0 when never moved. */
    uint32_t      own_moved_seq;
    /* owned-containers-plan P5: this container local is owned by the env of
     * the one lambda that captures it (Closure.owned_capture_mask, with
     * owned_by_capture): the env's drop glue frees it through
     * `owned_env_dropw` (stdlib tur-owned-drop-word) by `owned_env_desc`. */
    bool          owned_env_container;
    /* owned-sig: a plain function-typed parameter (the by-value {env, fn}
     * pair) its function took over, captured by the one lambda that can
     * still reach it: that lambda's captured data drops the pair's env
     * (osig_env_take_fn; emit_owned_capture_release). */
    bool          owned_env_poly_fn;
    int64_t       owned_env_desc;
    const struct Binding *owned_env_dropw;
    /* owned-container-in-mut-cell-never-dropped: this `^mut` cell (is_mut_cell)
     * owns the container it holds: whoever frees the cell drops its last value
     * through `owned_cell_dropw` (stdlib tur-owned-drop-word) by
     * `owned_cell_desc` (emit_mut_cell_box_free), and the alias's `set!` drops
     * the value it replaces (emit_set_field_stmt).  NULL when it does not. */
    const struct Binding *owned_cell_dropw;
    int64_t       owned_cell_desc;
    /* owned-containers-plan P4: a local bound to `(vec-get v i)` of a
     * TYPE-VARIABLE element -- an element some instance makes an owner. */
    bool          owned_tyvar_read;
    /* owned-containers-plan R1: the local this closure local was bound to
     * (`(let [h f] ...)`, and the alias `vec-set!` / `vec-of` bind their
     * value to), so moving one moves the other. */
    struct Binding *owned_alias_of;
    /* UT0: Uniqueness type -- whether this binding holds a unique value */
    bool          is_unique;
    /* UT0: whether the unique value has been consumed (moved/aliased) */
    bool          is_unique_consumed;
    /* ST0: Substructural annotations — ^affine and ^relevant */
    bool          is_affine;       /* true if annotated with ^affine (no duplication) */
    bool          is_relevant;     /* true if annotated with ^relevant (must be used) */
    bool          is_fat;          /* A#1: ^fat -- param consumes a fat closure */
    /* typed-comparator-over-hamt-box: this parameter is DECLARED as a niche
     * `(Option P)` but its caller hands over a carrier BOX -- the shape a
     * comparator passed to `map-eq?` / `set-eq-cmp?` is in, since those iterate
     * a HAMT and pass the stored value/key verbatim.  Without it the parameter
     * is declared as the niche pointer and the box address flows in as if it
     * were the payload, so a value compares unequal to itself.  Set at the call
     * that establishes the convention (elab_call.c); emit_fns.c declares such a
     * parameter as the carrier and unboxes it at body entry, the same shape the
     * B4 wide-by-value box load uses. */
    bool          arrives_as_carrier_box;
    /* ST1: Usage tracking for substructural discipline checking */
    UsageState    usage_state;     /* how many times this binding has been referenced */
    /* UT1: alias tracking -- current alias state for this binding */
    AliasState    alias_state;
    /* UT1: name of the binding that aliased this one (for TUR_E0200 message), or NULL */
    const Symbol *alias_name;
    /* await-parks-only-to-the-nearest-c-frame: a function PARAMETER some
     * call hands an awaiting function value (a named awaiter, an awaiting
     * lambda, or another such parameter).  Calling it, passing it on, or
     * capturing it into a lambda that does then may await.  On the binding
     * rather than its FnDef so a lambda that captures the parameter sees it.
     * Written by cps_color_program's may_await fixpoint, reset with it. */
    bool          may_hold_awaiter;
    /* Phase HRT1: rank-2 polymorphic function parameter */
    bool          is_poly_fn;     /* true if this binding is a rank-2 poly fn param */
    const struct Type *poly_type; /* full TY_FORALL type, NULL if not rank-2 */
    /* Phase HRT4: for let-bound aliases of global functions, tracks the original
     * function binding so poly_arg_fn_binding can find the callable C name. */
    struct Binding *source_binding;
    /* any-fn-widen-through-local-binding-leaks: the GLOBAL fn binding an
     * immutable local alias holds -- `(let [f (fn ...)] ...)` (the lambda
     * lifts to a file-scope `__fn_N`) or `(let [f add1] ...)`.  Read by ONE
     * consumer, the EX_FN_TO_FAT static-box hoist: a widen of `f` to `any`
     * boxes a link-time constant exactly as a widen of `__fn_N` would, so it
     * takes the static box instead of a malloc nothing frees (24 bytes per
     * widen, unbounded in a loop).  Deliberately NOT `source_binding`: that
     * alias changes CALL semantics and must never chain to a lifted lambda
     * (pr-386); this one changes only where a box lives.  NULL for a `^mut`
     * binding (a `set!` could retarget it) and for anything but a global. */
    struct Binding *widen_fn_alias;
    /* r7rs-prelude-procedures-lose-identity: the all-`any` adaptor
     * (saffron_dyn_fn_adaptor) this typed function is boxed through, made the
     * first time it is and reused at every later site, so every reference
     * boxes the same lifted function -- one static fat box, one identity
     * (`(eqv? car car)`), in every module of a one-TU build.
     * `any_adaptor_module` is the module whose file defs hold it: under
     * separate compilation another module (another TU) makes its own. */
    struct Binding *any_adaptor;
    const struct Symbol *any_adaptor_module;
    /* ...and on the adaptor itself: it calls only a global function, so the
     * interpreter need not re-home it onto the referencing frame (which
     * would make each reference a new closure, and a new identity). */
    bool          is_shared_any_adaptor;
    /* ER6: true if this binding was introduced by an (extern-c ...) declaration.
     * Used by effect_check to infer #{Unsafe} for calls to extern-c functions. */
    bool          is_extern_c;
    /* DV0: true if this binding was introduced by (defdynamic ...).
     * Used by DV1 binding/set! dispatch to distinguish dynamic vars from plain locals. */
    bool          is_dynvar;
    struct DynVarEntry *dynvar_entry; /* non-NULL iff is_dynvar */
    /* F4 (cross-plan-followups): ^deprecated annotation on a defn/def.
     * Each use site (EX_VAR resolution) emits a DIAG_WARNING with the
     * stored message (or a generic one if message is NULL).  Suppressed
     * for self-recursive references via e->current_fn_name. */
    bool          is_deprecated;
    const char   *deprecation_message;   /* NUL-terminated, arena-owned, or NULL */
    /* M2a (end-to-end-monomorphization-plan): true if this binding's defn was
     * annotated `(defn ^construct ...)` (formerly `^construct`). The
     * constructor's body is synthesized by
     * the codegen as a direct by-value struct construction per ABI spec,
     * rather than going through the int64 carrier helper in the inline-C
     * body. The inline-C body is retained as a fallback for the existential /
     * carrier-return contexts where the call site genuinely wants an int64
     * handle. Generalizes the by-name `ok`/`err` synthesis from Prereq 6. */
    bool          is_construct_template;
    /* linear-values-without-a-binding-are-not-checked: `(defn ^borrow f ...)`
     * -- a call of f yields a borrowed VIEW of something another owner holds
     * (a handle re-wrapped to the linear type a borrower wants), not a fresh
     * owner.  So it carries no exactly-once obligation of its own: it may be
     * lent to a `^borrow` parameter as a temporary, or let-bound and lent
     * repeatedly, but never consumed (TUR-E0109), and it is never dropped. */
    bool          returns_borrowed_view;
    /* M5 residual-straddle retirement (docs/artifacts/m5-residual-straddle-
     * retirement.md): true if this binding's defn was annotated with
     * `(defn ^byval ...)` (formerly `^byval`). Forces emit_abi_intern_spec
     * to mint by-value specs for
     * TY_APP arg types that would otherwise be rejected by the
     * `arg_types[i].kind == TY_STRUCT` gate at emit_module.c.
     *
     * Scaffolding for the M5 transitional window: marks helpers introduced
     * for Path A spec bodies (e.g. `vec-get-byval`, `vec-eq-loop-byval`)
     * whose inline-C bodies cannot compile under carrier semantics.  Goes
     * away once M5-proper's context-aware gate lands -- at that point the
     * by-value preference flows from the calling spec body and the marker
     * is redundant. */
    bool          prefer_byvalue_spec;
    /* MF3 (test-suite-cleanup-plan): true if this binding came from an
     * auto-loaded stdlib module. Set during the M7 promotion in
     * elab_toplevel.c. Used by elab_defn to hard-error on user code that
     * shadows a stdlib name (which would otherwise produce conflicting
     * static functions of the same C name and break the C compile). */
    bool          is_from_stdlib;
    /* r7rs-programs-compile-slowly: the library unit of this program's split
     * build defined this stdlib function (emit_split_lib_owns). */
    bool          split_lib_defined;
    /* r7rs-imported-libraries-recompiled-every-build: a global created while
     * a library the program imported from the stdlib was elaborated
     * (`ids_implib`) -- a definition of the imported-library unit of a split
     * build, as is_from_stdlib marks the library unit's.  A lambda lifted out
     * of a SRFI macro's expansion in the program's own code is the
     * program's, whatever file its span names. */
    bool          is_from_implib;
    /* compiled-closure-copies-a-captured-mut: set on the NAME binding of a
     * `^mut` local that a lambda captures (elab_let_mut_to_cell).  The value
     * lives in a shared heap cell bound under this hidden symbol; every read
     * of the name elaborates as `(.v <hidden>)` and every `set!` as a field
     * write, so each closure's env holds the one cell pointer instead of a
     * copy of the value.  The binding itself is never emitted.  NULL for
     * every ordinary binding. */
    const Symbol *cell_hidden_sym;
    /* mut-cell-is-never-freed: set on the HIDDEN binding that holds the
     * `TurMutCell` itself.  Nothing but the alias's `(.v cell)` reads and
     * writes and the capturing closures' envs ever sees the pointer, so the
     * let that binds it may free it at scope exit once every capturing closure
     * is provably dead by then (mut_cell_escapes, emit_expr.c). */
    bool          is_mut_cell;
    /* aggregate-mut-captured-by-lambda-copied-compiled: this `^mut` cell
     * holds a `ref` box and every use of it is a `deref` / `set-deref!` read
     * or a `set!` of a fresh `(ref ...)` (elab_ref_cell_lent_only), so
     * nothing holds a box the cell lets go of: its `set!` frees the box it
     * replaces and its free the last one.  Otherwise both leak. */
    bool          ref_cell_frees;
    /* async-capturing-body-env-never-freed (shared env): this `^mut` cell is
     * freed by the share glue of the one closure that captures it
     * (Binding.spawn_share_closure) when its last reference goes, not by its
     * `let` -- a spawn may still be running on it when the let exits. */
    bool          cell_owned_by_share;
    /* owned-place-drop-orphans-captured-mut-cell (a counted cell): no single
     * owner frees this `^mut` cell, so it is counted.  Every cell box carries
     * a count after its struct (emit_heap_ctor_body), 1 for the `let`; every
     * env that captures it takes one at its fill and gives it back in its drop
     * glue (keyed on this flag, so the two always pair), and the `let` gives
     * its own back at its normal exit.  The last release frees the cell.
     * Decided at the end of elaboration (emit_cell_count_decide); a program
     * that can resume a continuation twice counts nothing
     * (emit_mut_cell_counted). */
    bool          cell_counted;
    /* r7rs-procedure-body-forward-reference: a `(def ^mut name : any init)`
     * the Pass-1 pre-pass declared ahead of the bodies, so a procedure
     * written above the def can name it; elab_def fills this binding in
     * when it reaches the def (elab_pre_declare_any_mut_def). */
    bool          is_forward_def;
    /* duplicate-defn-in-one-file-reaches-the-c-compiler: the span of the
     * `(defn ...)` form Pass 2 elaborated into this (Pass-1 forward-declared)
     * binding; line 0 = not claimed yet.  A second defn of the name from a
     * DIFFERENT form in the same file is then a redefinition, which elab_defn
     * reports, instead of both updating this binding and two C functions of
     * one name reaching cc.  Compared by span rather than Form pointer so one
     * source form elaborated twice (speculative deferral, a macro expansion
     * carrying its call site's span) is still recognised as itself. */
    Span          defn_claim;
    /* KB-021: true when this binding's emitted C value is a *by-value* concrete
     * carrier-ABI aggregate (e.g. a `Tuple2__int__int`/`Cons__int` local or
     * parameter) rather than the int64_t carrier.  Carrier-ABI types have two
     * coexisting C representations; the dictionary-dispatch callsite consults
     * this flag to decide whether a var argument must be bridged to the carrier
     * before the call.  Set at the binding's declaration site (let binding or
     * function parameter emission). */
    bool          emit_byvalue_carrier_abi;
    /* CONV-S1 seam 4 (carrier-held by-value-ADT receiver): true when this
     * parameter's C signature was emitted as the int64 carrier (e.g. a typeclass
     * instance method's dispatch class-var param) even though the binding's
     * elaborated type is a by-value aggregate ADT (`(Option cstr)` under the
     * defstruct-as-defadt lowering).  A field read off such a receiver must cast
     * the int64 carrier to the concrete monomorph pointer and deref, not read the
     * field off the by-value aggregate.  Set in the param emitter (emit_fns.c). */
    bool          emit_carrier_holds_byval;
    /* MB2 (constrained-hkt-forall-mode-b-plan): true when this parameter's C
     * signature was emitted as the int64 carrier (the uniform poly-carrier ABI of
     * a dict-clone) even though the binding's elaborated type is a concrete
     * POINTER-shaped value (a :heap ADT like `Point`, or a raw ptr).  Field reads
     * already bridge such a receiver via the heap-ADT-recv path, but a closure
     * that CAPTURES the param stores it into an env field typed at the concrete
     * pointer C type (`tur_adt_Point *`), so the capture assignment must cast the
     * int64 carrier through intptr_t or it is a -Wint-conversion.  Set in the
     * param emitter (emit_fns.c), consulted at the capture site (emit_expr.c). */
    bool          emit_carrier_holds_ptr;
    /* The emission that wrote the three emit_* notes above (g_emit_note_epoch).
     * They describe one emission, so read and write them through emit_note,
     * which drops the notes another emission left: a binding can be read
     * before its own emission writes it (a call argument is classified before
     * the let it names is emitted), and a second emit_program in one process
     * used to read the first one's notes there -- one cast fewer in
     * schema/alt, so a split build's retry emitted a library unit no other
     * build shared (r7rs-split-units-each-compile-the-runtime). */
    uint32_t      emit_note_epoch;
    /* True when this binding names a defn whose body is an EX_INLINE_C block.
     * The formal-param emitter (emit_fns.c:423) treats inline-C defns as
     * by-value for struct params even when they would normally cross the
     * 16-byte pass-by-pointer threshold (so inline-C can write `opts.field`).
     * The call-site emitter (emit_expr.c, around the EX_CALL `&temp`
     * transform) consults this flag to suppress the matching `&temp`
     * wrap, keeping the two ABI emitters in sync. Set in elab_fns.c when
     * the FnDef is built. */
    bool          body_is_inline_c;
    /* RM1 (reclamation-plan): true when every VALUE PATH of this defn's body
     * ends in a sum-constructor application, or in a call to a binding this
     * flag is already true for.  On the ERASED path such a callee hands back
     * either a freshly-malloc'd carrier box or NULL (the slice-A None), so the
     * caller owns the result and may free it at scope exit -- which is what
     * separates `ap` (every arm returns some(..)/none()) from `alt-or`
     * (returns an ARGUMENT; freeing its result frees a box the caller still
     * holds).  Stamped beside body_is_inline_c in elab_fns.c /
     * elab_typeclasses.c; false for inline-C bodies (their contract lives in
     * the owned-carrier table instead), false conservatively for
     * self-recursion (the flag is read before it is set).  A false negative
     * is a status-quo leak, never a use-after-free. */
    bool          returns_fresh_sum_box;
    /* cps-match-sum-payload-box-not-freed (`early`): as returns_fresh_sum_box,
     * except that a `perform` between minting the box and returning it is not
     * an escape -- `(let [r (Ok ..)] (do (perform ..) r))`.  A multi-shot
     * resume then hands the SAME box out once per resume, so only a consumer
     * that registers it with the outermost CPS entry's reap list once
     * (__dk_reap_ptr_once) may own it; nothing that frees in place reads this.
     * Implied by returns_fresh_sum_box. */
    bool          returns_fresh_sum_box_reaped;
    /* RM1 (bind chains): the body's every value path is a fresh sum box OR a
     * call through fn-typed parameter i (bit i set) -- `bind`'s `(k v)` arm.
     * A call site is then fresh exactly when every masked argument is itself
     * a fresh producer (call_returns_fresh_sum_box).  Zero when the body is
     * unconditionally fresh (returns_fresh_sum_box) or not fresh at all. */
    uint32_t      fresh_sum_via_param_mask;
    /* fnfield-struct-binder-frees-borrowed-closure: the function's every value
     * path is a by-value struct whose boxed closure fields the CALLER owns -- a
     * constructor given fresh closures, a let local that owned one and hands it
     * out, or a call to a function so flagged.  A let bound to such a call may
     * free the closures at scope end (local-struct-drop).  The mask is the
     * param-forwarding half, as fresh_sum_via_param_mask: bit i set when a
     * path returns move-only by-value parameter i, so a call is fresh exactly
     * when that argument is.  Stamped after the body (elab_fns.c); false for a
     * function not yet elaborated, which is a leak, never a double free. */
    bool          returns_fresh_fnfield;
    uint32_t      fresh_fnfield_via_param_mask;
    /* closure-stored-beyond-its-let-has-no-owner (partial ownership): when
     * returns_fresh_fnfield is false, the boxed closure fields of the result
     * that are fresh on every path anyway (bit fi) -- `(P (fn ...) f)` with
     * `f` a parameter hands the caller field 0.  A let bound to a call then
     * owns those fields (Binding.fnfield_part_mask). */
    uint32_t      fresh_fnfield_part_mask;
    /* let-bound-closure-shared-with-fnfield-struct-leaks: bit i set when
     * closure parameter i is named once in the body, in a boxed fn-field of
     * the struct the function returns -- `(defn wrap [f] (H 2 f))`, or a local
     * built so and leaving only as the result.  A caller's closure handed
     * there is in the result and nowhere else, so the escape walk follows the
     * result as a struct built around it (esc_alias_struct_init), as it does
     * `(H 2 f)` written in place.  Unlike fresh_fnfield_via_param_mask it
     * holds when the field is a fresh poly box over the parameter. */
    uint32_t      fnfield_ret_param_mask;
    /* fnfield-owner-struct-copy-outlives-scope: bit i set when parameter i is
     * a by-value struct with closure fields that the body only reads -- calls
     * through, reads fields of, or hands on to a parameter that does the same
     * (fnfield_struct_escapes).  A caller's owner struct handed there does not
     * escape, so its `let` may still free its closures.  Inferred per function
     * (elab_stamp_fnfield_param_mask) and decided again for the whole program
     * at the end (elab_fnfield_resolve_pending). */
    uint32_t      nonretain_fnfield_param_mask;
    /* fnfield-struct-handed-on-still-leaks: the same question with a `perform`
     * in the body not counted as an escape (fnfield_struct_escapes_reaped),
     * for an owner that frees at the DK entry boundary, after every resume
     * (Binding.drops_fn_fields_reaped) -- read only by that reaped walk.  A
     * superset of the mask above. */
    uint32_t      nonretain_fnfield_reaped_param_mask;
    /* ...and bit i when the body keeps that parameter nowhere but its result
     * (`(defn pick [h g n] (if (> n 0) h g))`, `(defn ident [x] x)`): a
     * caller's walk treats the call's result as another name for the struct
     * it passed.  A superset of the mask above. */
    uint32_t      resalias_fnfield_param_mask;
    /* fnfield-struct-handed-on-still-leaks (`pickp`): ...with a `perform` in
     * the body not counted as an escape (fnfield_struct_leaves_only_as_result),
     * for the CPS reap's freshness question only (elab_fnfield_init_is_fresh_
     * reaped -> drops_fn_fields_reaped).  A superset of the mask above. */
    uint32_t      resalias_fnfield_reaped_param_mask;
    /* fnfield-struct-binder-frees-borrowed-closure: this let local's INIT gave
     * it the closures in its boxed fn fields (elab_fnfield_init_is_fresh).  The
     * precondition for drops_fn_fields; also read when the local is moved on or
     * returned, which hands that ownership to the next binder. */
    bool          fnfield_owner;
    /* closure-stored-beyond-its-let-has-no-owner: this `let`-bound lambda was
     * MOVED into the constructor call named here -- the next binding's init,
     * its only mention -- so that struct owns it as it would a lambda written
     * at the argument, and this binding's own scope-end free is off
     * (let_binding_env_freeable, cps_closure_env_freeable).  NULL otherwise.
     * Set by elab_fnfield_resolve_pending. */
    const struct Expr *fnfield_moved_into;
    /* closure-stored-beyond-its-let-has-no-owner: this binding (a lambda, or a
     * struct owning its closures) is owned by the env of the lambda that
     * captures it (Closure.owned_capture_mask), which frees it; its own
     * scope-end free is off. */
    bool          owned_by_capture;
    /* byval-struct-captured-by-escaping-lambda: with owned_by_capture, a
     * by-value struct local whose rc / ref fields the env's drop glue
     * releases, as the local's scope exit would have (elab_byval_env_take). */
    bool          owned_env_byval_fields;
    /* closure-sum-field-handed-out-leaks (`cap`): a sum-of-closures local,
     * or a struct local with closure-sum fields, captured by the lambda that
     * is its `let`'s value (scp_env_lam; binding scp_env_idx of scp_env_let)
     * and named nowhere else there.  Whether that lambda's env owns it -- its
     * glue drops the closures -- is decided once, at emit time, when the
     * closures' effect rows are known (emit_scp_env_owned; scp_env_memo:
     * 0 not asked, 1 owned, 2 not). */
    const Expr   *scp_env_let;
    const Expr   *scp_env_lam;
    uint32_t      scp_env_idx;
    int8_t        scp_env_memo;
    /* class-defn-constraint-not-discharged-at-call-site: backlink to the owning
     * FnDef's typeclass constraint set (`^Encode T`, or the `[(Encode T)]`
     * middle-vector form), or NULL for a binding with no constraints.  Stamped
     * by elab_fns.c right after the FnDef stores its constraints, so the call
     * site (elab_call.c) can re-discharge each obligation against the concrete
     * type its arguments pin -- the constraint is checked abstractly in the
     * body but must be re-checked when the defn is instantiated. */
    const ConstraintSet *fn_constraints;
    /* RT1 (refinement-types-plan): the defn's per-parameter refinement
     * predicates, for the CALL-SITE crossing check.  All four arrays have
     * `n_refine_params` entries -- one per declared parameter, in order -- and
     * a parameter with no refinement has a NULL `refine_param_preds` slot.
     * `refine_param_names` is kept because a predicate may mention a SIBLING
     * parameter (`[n : int, i : #refine{ j : int | (< j n) }]`), which the call
     * site must replace with the corresponding argument.
     *
     * Stamped by elab_defn onto the binding -- which for a top-level defn is
     * the same object pass 1 forward-declared -- and read by the deferred
     * resolution pass that runs after ALL elaboration.  Deferring is what makes
     * the check order-independent: a call to a function defined later in the
     * file is checked exactly like a call to one defined earlier. */
    const struct Form **refine_param_preds;
    const char        **refine_param_vars;
    const char        **refine_param_names;
    uint32_t            n_refine_params;
    /* C2 / #reads: bitmask of the ^borrow parameters whose mutable state this
     * function's body reads (`#reads w` or `#reads [w g]`), bit i == param i,
     * or 0 for none.  A zeroed Binding therefore defaults to "no #reads".
     * Parameters beyond bit 63 cannot be named (TUR-E0024); an arity that high
     * is already a TUR-W0041 lint.
     *
     * Was a single 1-based index until 2026-08-18 -- see
     * docs/archive/reads-frame-cannot-name-multiple-params.md.  The encoder
     * grants a measure congruence inside a frozen region only when EVERY
     * named parameter is frozen; see docs/guides/stateful-refinements-guide.md.
     * Stamped on the same forward-declared Binding as the refine_* fields, so
     * it is visible to call sites elaborated before the defn. */
    uint64_t            reads_params_mask;
    /* R2 + R4 slice 1 (trusted-refinement-claims-plan): positive evidence
     * that this function's `#reads` frame is broken -- the elaborated body
     * directly reads a mutable global the frame cannot name, or mutable
     * state rooted in a PARAMETER the frame omits.  Stamped where the frame
     * is stamped; TUR-W0383 reports it, and the refinement encoder refuses
     * the congruence override on it.  False never means "clean", only "no
     * evidence" -- an
     * inline-C body is unwalkable and stays false by design. */
    bool                reads_frame_omits_state;
    /* reads-frame-verification-ignores-a-callee-write-frame: the WRITE side
     * of the same promise, from the defn-site walk reads_scan_frame_writes.
     *   reads_write_mask       -- framed parameters (bit i == param i) the
     *     body DEMONSTRABLY writes: `set!` through one, or one handed to a
     *     callee slot a `#writes` frame names.  Positive evidence; TUR-W0383.
     *   reads_write_unverified -- the walk could not vouch that every use of
     *     a framed parameter only reads it (set whenever the mask is).  An
     *     inline-C body is the trust boundary and stays false, exactly as it
     *     does for reads_frame_omits_state.
     * The loop-invariant frozen grant -- the consumer with no runtime
     * backstop -- refuses a `#reads` callee with either set. */
    uint64_t            reads_write_mask;
    bool                reads_write_unverified;
    /* R4 slice 2 (trusted-refinement-claims-plan): the read-side mirror of
     * `writes_checked`.  True only when the deferred rf_resolve_read_frames
     * pass saw the WHOLE elaborated body and attributed every read of
     * mutable state to a frame-named parameter -- silence is never enough,
     * so an inline-C body, an unvouchable call, or an unmodeled form all
     * leave it false (UNVERIFIED, not broken).  Nothing consumes it
     * behaviorally yet -- `--dump-read-frames` is the surface, and the first
     * real consumer is a post-v1 decision recorded in the plan. */
    bool                reads_checked;
    /* WF1 / #writes: the per-argument WRITE frame -- which parameters' mutable
     * state this function's body may write.  A bitmask (bit i = parameter i is
     * in the frame), the same shape `reads_params_mask` above has carried
     * since 2026-08-18 (it was a single 1-based index before that).
     *
     * `writes_declared` is what carries the meaning, and the two states are NOT
     * interchangeable:
     *   - not declared (`writes_declared == false`) -- UNKNOWN.  Assume the
     *     body may write anything; this is the conservative default a
     *     memset-zeroed Binding gets, and it is what every function that
     *     predates WF1 means.
     *   - declared with an empty mask (`#writes []`) -- writes NOTHING.  A
     *     positive, checkable claim, and the strongest frame there is.
     * Collapsing these two into "mask == 0" would silently upgrade every
     * un-annotated function to "writes nothing", which is exactly the stale-
     * hypothesis-proves-a-fresh-lie failure mode WF3 guards against.
     *
     * Capped at 32 parameters by the mask width; a `#writes` naming a parameter
     * beyond that is rejected (TUR-E0378) rather than silently dropped.
     * See docs/archive/checked-write-frames-plan.md (WF1/WF2). */
#define WF_MAX_FRAME_PARAMS 32u   /* mask width; see writes_param_mask below */
/* G2: globals in a write frame are a list, not a mask -- there is no natural
 * index for them -- so the cap is a list length rather than a word width.
 * Chosen to match RT_WF3_MAX_TARGETS's order of magnitude; a frame naming more
 * than this is rejected, never truncated, for the same reason a parameter past
 * the mask width is. */
#define WF_MAX_FRAME_GLOBALS 16u
    uint32_t            writes_param_mask;
    bool                writes_declared;
    /* WF2: true when this function's frame was VERIFIED against its body (a
     * body with no inline C), false when it is trusted-with-declaration (an
     * inline-C body, which the frame walk cannot see into).  Only a checked
     * frame may back an optimization -- elision, reordering, CSE all act on the
     * claim, so they need it checked rather than promised.  WF3's callee-frame
     * widening and WF4's entry-check elision both gate on this bit. */
    bool                writes_checked;
    /* G1 (docs/archive/mutable-globals-plan.md): does this function's body
     * write a MUTABLE GLOBAL, directly or through a callee?
     *
     * The `#writes` frame's vocabulary is PARAMETERS.  A global is written by
     * name rather than passed, so it is outside that vocabulary entirely and a
     * frame can neither name it nor exclude it -- which meant a body declaring
     * `#writes []` ("writes nothing") could mutate global state and still be
     * stamped VERIFIED.  VERIFIED is what an optimization may act on, so that
     * claim has to stop being available to a body that writes a global.
     *
     * Kept SEPARATE from `writes_param_mask` for the same reason
     * `writes_declared` is separate from the mask: the two questions have
     * different vocabularies and collapsing them would make one of the answers
     * mean something it does not.  This bit only ever DOWNGRADES a verdict
     * (VERIFIED -> UNVERIFIED); it never produces a diagnostic, because a
     * global write is outside the frame's vocabulary rather than outside the
     * declared frame -- "I cannot check this" is not "you did something
     * wrong". */
    enum WritesGlobal {
        WG_UNCOMPUTED = 0,  /* memo empty; a zeroed Binding starts here */
        WG_NO,              /* walked the body and every resolvable callee */
        WG_YES,             /* a global assignment was seen */
        WG_UNKNOWN,         /* something could not be vouched for */
        WG_IN_PROGRESS,     /* on the current recursion stack (cycle guard) */
    }                   writes_global;
    /* G2 (mutable-globals-plan §4.2): the
     * globals this function's `#writes` frame DECLARES, and (memoized beside
     * the verdict above) the globals its body actually writes.
     *
     * Two lists rather than one because they answer the two halves of the same
     * question the parameter mask answers for arguments: declared-but-unwritten
     * is fine (a frame is an upper bound), written-but-undeclared is
     * TUR-E0382.  Symbols rather than Bindings -- a global is identified by
     * name at the frame site, and the walk that collects the written set works
     * on forms.
     *
     * `writes_globals_overflow` is set when the body writes more distinct
     * globals than the collector can record; coverage is then unanswerable and
     * the verdict degrades to UNVERIFIED rather than silently claiming the
     * frame holds. */
    const struct Symbol **writes_globals_declared;
    uint32_t              n_writes_globals_declared;
    const struct Symbol **writes_globals_seen;
    uint32_t              n_writes_globals_seen;
    bool                  writes_globals_overflow;
    /* RT4: the refinement this function's RESULT satisfies -- either declared
     * (`: #refine{ r : T | q }`) or inferred by template propagation.  A call
     * appearing inside a predicate or an argument asserts it about the value
     * that call produced, so a refined result can discharge the next
     * obligation instead of being an opaque term. */
    const struct Form  *refine_return_pred;
    const char         *refine_return_var;
    /* refine-top-level-def-not-a-fact: for an immutable top-level `def` whose
     * initializer is a literal or a constructor term over literals, that
     * initializer.  A non-`^mut` global cannot be `set!`, so `name = init`
     * holds wherever the name resolves to this binding, and a crossing whose
     * argument names it asserts that equation (refine_resolve_call_sites).
     * NULL for everything else. */
    const struct Form  *refine_def_init;
    /* RT1: for a typeclass INSTANCE method that restated its own result
     * refinement, the CLASS's promise -- checked in addition to its own, and
     * only when `instance_pred |- class_pred` was not actually PROVED.
     *
     * This is what makes it sound to hand a dispatch site the class's result
     * refinement without knowing which instance runs. The variance check
     * reports only on a refutation, so an undecidable pair would otherwise
     * leave the class promise enforced by nothing while callers relied on it.
     * NULL whenever the instance inherited the class's predicate (its own
     * check already IS the class's) or the variance obligation discharged. */
    const struct Form  *refine_class_ret_pred;
    const char         *refine_class_ret_var;
    /* RT4 purity memo, for the congruence question "may two occurrences of
     * this call be modelled as the SAME value?".  0 = not yet computed,
     * 1 = pure, 2 = impure.  Computed by rt_binding_is_pure (elab_fns.c) with
     * a default-deny walk of the body; see the comment there for why the
     * declared effect row is not sufficient evidence on its own. */
    uint8_t             refine_purity;
    /* reflected-measures (docs/archive/reflected-measures-plan.md):
     * is_reflected -- the defn carried `^reflect` (gate on).
     * reflect_total -- the totality verdict, zero-means-uncomputed like
     *   refine_purity: 0 = not yet classified, 1 = TOTAL (the defining
     *   equation may be admitted), 2 = REJECTED.  Stamped by elab_reflect.c;
     *   the encoder unfolds ONLY at 1.
     * reflect_body / reflect_param_names / reflect_n_params -- the body as a
     *   single Form (a `do` over a multi-form body) and the parameter names
     *   it is written in, published to the encoder through rt_resolve_fn. */
    bool                is_reflected;
    uint8_t             reflect_total;
    const struct Form  *reflect_body;
    const char        **reflect_param_names;
    uint32_t            reflect_n_params;
    /* MB1 (constrained-hkt-forall-mode-b-plan): for a top-level `defn` binding,
     * the FnDef it defines -- lets make_dict_clone reach the original body/params
     * from the binding without scanning file-scope defs (user defns are not yet
     * registered there during elaboration).  NULL for non-defn bindings. */
    struct FnDef *source_fn_def;
    /* bare-fat-result-monomorphization-plan (Phase B):
     *
     * bare_fat_result_kind -- on a bare `^fat g` *parameter* binding, the
     *   TypeKind a direct call `(g x)` yields.  TY_UNKNOWN (the zero default)
     *   means "use the int64 carrier" (the canonical body, current behavior);
     *   a specialized clone stamps the incoming closure's result kind (e.g.
     *   TY_FLOAT) here, and elab_call's CY2 fat-dispatch reads it so `(g x)`
     *   types correctly in ANY position (not just the tail Phase A covers).
     *
     * defn_form / bare_fat_lazy -- on a top-level fn *binding* that has at
     *   least one bare-^fat param.  defn_form retains the `(defn ...)` Form so
     *   the body can be re-elaborated per closure result kind.  bare_fat_lazy
     *   is set when the canonical (int) body did NOT typecheck (it is float-
     *   only, like the plan's gate): no canonical FnDef was emitted, and the
     *   binding becomes callable only through a per-call-site specialization.
     *   bare_fat_specialized records that at least one clone was produced (so
     *   the end-of-pass sweep does not re-surface the deferred canonical
     *   error for a binding that a caller successfully specialized). */
    TypeKind            bare_fat_result_kind;
    const struct Form  *defn_form;
    bool                bare_fat_lazy;
    bool                bare_fat_specialized;
    /* SZ8 (sz8-projection-size-recovery-gap): the declared type-annotation
     * Form for this binding (a function parameter's `: T` annotation, or a
     * let binding's annotation / inferred initializer result type).  Retained
     * so cross-parameter size unification can recover a value's static size
     * index when it flows in as a plain variable or a struct field projection
     * (EX_VAR / EX_GET_FIELD args), not just a direct call.  NULL when no form
     * is recoverable. */
    const struct Form  *decl_type_form;
    /* pr-386 regression fix (docs/archive/history/pr-386-source-binding-alias-breaks-
     * closure-and-with-resource.md): true when this binding is the global
     * `__fn_N` helper minted for a captureless lifted lambda (elab_fns.c).
     * The source_binding alias rule in elab_forms.c must NOT chain a let
     * binding to such a helper: a lifted closure-returning lambda is callable
     * only through the closure-dispatch protocol on the let binding, not by a
     * direct call to the lifted global (whose C signature returns the int64
     * carrier, not a function pointer).  Only user-named globals are valid
     * source_binding targets. */
    bool                is_lifted_lambda;
    /* closure-drop-glue S1c (non-retaining fn-param inference): for a function
     * binding, bit i is set when parameter i is a fn-typed / ^fat parameter that
     * the body only CALLS -- never stores, returns, captures, or passes to a
     * retaining position (i.e. `!closure_binding_escapes(body, param_i)`).  A
     * capturing-closure argument to such a param does NOT escape the callee, so
     * its heap env may be freed at the call scope's exit, exactly like a
     * `^borrow` fn-param (FA_BORROW).  Inferred once when the defn is elaborated;
     * read at the call site (hoist) and by the emit-side escape analysis.  Params
     * beyond bit 31 are left unset (conservative -- no free).  0 for non-fns and
     * fns with no non-retaining fn-param. */
    uint32_t            nonretain_param_mask;
    /* fat-shim-arg-to-performing-callee-leaks: the same question for a CALLER'S
     * shim box only -- answered with a `perform` in the body not counted as an
     * escape (closure_binding_escapes_reaped).  nonretain_param_mask has to
     * count it, because a scope-exit free inside a captured continuation could
     * run once per resume; a shim box is static, on the caller's stack (the
     * callee's direct entry finishes every resume before it returns), or reaped
     * once at the DK entry boundary, so the perform is not a hazard for it.
     * Always a superset of nonretain_param_mask's fn bits.  Read only by the
     * `^fat` argument shim decision in elab_call.c. */
    uint32_t            nonretain_box_param_mask;
    /* fat-shim-arg-to-mutual-cps-pair-leaks: elab_infer_nonretain_masks has
     * run for this function (a forward reference's mask is still 0 because it
     * is not known yet, not because its body retains). */
    bool                nonretain_inferred;
    /* rc-param-handed-back-or-kept-from-a-global: bit i set when `rc`
     * parameter i is only READ by the body -- counted, cloned, dereferenced,
     * field-read, or handed to a slot that only reads it -- so it neither
     * keeps the handle, hands it back, nor releases it.  A caller lends a
     * local to such a slot (its own scope exit releases the count), and hands
     * every other slot a count of its own when it passes a shared view (a
     * global, a `^borrow`, a field of one).  Set with nonretain_inferred.
     * rc_param_opaque: the body is inline C, so neither is known and the
     * call keeps the convention it had (move a local, pass a view as is). */
    uint32_t            rc_read_param_mask;
    bool                rc_param_opaque;
    /* byval-adt-lend-across-mutual-recursion: a by-value recursive ADT
     * parameter of this function lost its non-retaining bit against a callee
     * whose mask was not final (a forward reference in a cycle, or another
     * function waiting the same way), so its ADT bits are solved again with
     * the cycle once the program is in (elab_adt_mask_resolve_forward).  A
     * call into it moves tentatively until then. */
    bool                adt_mask_pending;
    /* catch-box-reader-confinement-whitelist: bit i set when parameter i is a
     * POINTER-CARRYING SCALAR (cstr / ptr<void>) that the body provably does
     * not retain -- every use of it is discarded or flows into another
     * non-retaining sink.  This is what lets a caught-Result box be deep-freed
     * at scope exit when its message was handed to a USER-DEFINED logger, not
     * only to the hardcoded print family: the property is inferred from the
     * callee's body rather than trusted from a name list.  Params beyond bit 31
     * are left unset (conservative -- no free). */
    uint32_t            nonretain_ptr_param_mask;
    /* borrowed-recursive-local-never-dropped: bit i set when parameter i is a
     * `&T` / `&mut T` of a by-value recursive ADT whose body keeps nothing it
     * reaches through the borrow (the strict localowned walk, rooted at the
     * parameter, with `@p` and the match binders under it as aliases).  A
     * caller's `(f &p)` then leaves `p` confined, and `p`'s scope frees its
     * spine.  Kept apart from nonretain_ptr_param_mask, whose readers treat a
     * bit as a by-value lend. */
    uint32_t            nonretain_ref_param_mask;
    /* value-struct-payload-sum-monomorph-box-has-no-owner: the same inference
     * for a stdlib Option/Result-typed parameter -- "this body reads that sum
     * value (accessors, non-retaining callees) and never keeps it or its arm
     * pointer".  Lets a caller free a FRESH sum argument's payload box right
     * after the call, exactly as the reader allowlist does, but inferred from
     * the callee body instead of trusted by name -- which is what reaches a
     * user wrapper like `(defn res-ok? [r] (ok? r))`.  Zero for any body
     * containing inline C (a C body can stash the pointer), and only set when
     * the function's own result is a non-pointer scalar, so it cannot carry
     * the param or its arm back out. */
    uint32_t            nonretain_sum_param_mask;
    /* generic-sum-wide-struct-box-has-no-owner (a local lent to a callee):
     * the same inference for a parameter of a user generic defdata
     * application, `(Hold int)`, whose by-value monomorph boxes a wide struct
     * field.  Read only by the scope-exit free of a caller's `let` local
     * (vsp_box_binding_escapes) and only for a sum of plain data
     * (g_esc_vsp_plain), where a match binder is a copy and the box is all
     * the callee could keep.  Kept apart from the mask above so its other
     * consumers (the drop-after stamp, ...) see no new bits. */
    uint32_t            nonretain_vsp_param_mask;
    /* byvalue-recursive-shared-copies-leak: bit i set when parameter i is a
     * `^borrow` by-value RECURSIVE ADT that the body keeps nowhere but its
     * RESULT -- every use is confined except that the value it returns may
     * alias the argument's spine (`(defn id-b [^borrow x : Lst] : Lst x)`).  A
     * caller's alias walk then treats the call's result as an alias of the
     * argument instead of a hand-off, so the argument's owner can still free
     * it at scope exit.  ^borrow only: such a callee frees none of what it is
     * handed, where a consuming one may discharge part of it. */
    uint32_t            resalias_param_mask;
    /* owned-containers-plan P1 (--enable=owned-containers): bit i set when
     * parameter i -- a `(Vec A)` or a type variable -- is kept nowhere by this
     * Turmeric body: not returned, stored, captured or handed to a callee that
     * may keep or free it (owned_vec_infer_masks, elab_owned.c).  A caller's
     * fresh Vec local passed there stays its own to drop at scope exit. */
    uint32_t            owned_vec_nonretain_mask;
    /* owned-containers-plan P5 (self-tail-call-fresh-container-leaks): bit i
     * set when container parameter i (elements owning nothing, lent by this
     * body, never `set!`) is handed a FRESH container by some self call of
     * this function, whose argument carries `owned_tco_fresh`.  A self TAIL
     * call is a back edge with no "after" to free the argument in: the loop
     * owns it instead (tco_owned_params, emit_fns.c), and owned_tco_drops[i]
     * is its drop.  elab_owned_stamp_self_tail_drops sets both. */
    uint32_t            owned_tco_mask;
    struct Expr       **owned_tco_drops;
    /* ...and the function's result is itself a container (owning nothing
     * beyond its storage) that may be one of those parameters
     * (owned_vec_returns_param_mask: `(if (= n 0) m (build (- n 1)
     * (map-assoc m n n)))`).  A `return` then frees a loop-owned parameter
     * only when it is not the word being returned. */
    bool                owned_tco_ret_cmp;
    /* named-let-loop-owned-container-leaks: a named let's loop binding whose
     * owned facts above were inferred as a defn's are (elab_owned_named_loop):
     * its lambda is called and never handed on, from its own body and the
     * entry call alone.  Only the consumers that free containers read them
     * (ov_fresh, the self tail drops, the entry call's argument): R1 and R2
     * still take a call of it for a call through a function value, whose
     * captures facts about parameters do not describe.  The lifted function's
     * binding points back at it (owned_loop_of), for the emitter's loop-owned
     * parameters. */
    bool                owned_local_fn;
    struct Binding     *owned_loop_of;
    /* owned-get-or-default-local-leaks: a container local whose init is an
     * `if` with a fresh leaf and a leaf that may be a borrowed read --
     * `(if (map-has? m k) (map-get m k) (vec-new))`.  Non-NULL: a synthetic
     * bool local no `let` binds; the C emitter declares it (false) ahead of
     * the init, the fresh leaves (Expr.owned_ovf_set) set it, and the scope
     * drop runs under it (Expr.owned_ovf_read). */
    struct Binding     *owned_ovf_flag;
    /* owned-containers-plan P5: bit i set when container parameter i is
     * kept nowhere but may be this body's value -- `(defn add [v : (Vec
     * int) x : int] : (Vec int) (do (vec-push! v x) v))`.  Read only by the
     * scope walk, which takes the call's value for the handle (a caller's
     * `(add w 1)` as a statement, or inside a reader, still lends `w`). */
    uint32_t            owned_vec_returns_param_mask;
    /* owned-containers-plan P5: bit i set when container parameter i is
     * kept nowhere but by the lambda this function returns, which only
     * lends it -- `(defn make-sum [xs : (Vec int)] : (fn [int] int) (fn [x :
     * int] : int (+ x (vec-len xs))))`.  The returned closure views the
     * caller's container: a caller whose closure is only called in the
     * container's scope still lends it (ov_view_call_lends). */
    uint32_t            owned_result_views_mask;
    /* owned-containers-plan P7: the same, with a generic body's `match`
     * binder of a type-variable payload taken for the parameter itself (for
     * an `(Option (Vec int))` argument the payload is the container, not a
     * copy).  A call that hands such an argument in reads this mask. */
    uint32_t            owned_payload_nonretain_mask;
    /* owned-containers-plan P7: the value a field store's rewrite binds to
     * this `__ov_fs_new` local, for an optional container field. */
    const struct Expr  *owned_optc_init;
    /* owned-containers-plan: bit i set when parameter i is declared `^own`. */
    uint32_t            own_param_mask;
    /* owned-signatures-spike-plan (hole 35): what a defn says of its own
     * value, written before the return type -- `(defn f [] ^own : (Vec int)
     * ...)`.  1 `^own`: a new value, the caller's to free.  2 `^borrow`: one
     * the function still holds.  0: nothing said.  Read for a function
     * written in C outside the library, whose body nobody here can read. */
    uint8_t             result_decl;
    /* owned-signatures-spike-plan (elab_ownsig.c).  On a function binding,
     * its summary: what its value is (OSIG_RET_*), the parameters that value
     * may be or view, and the parameters it consumes.  On a local, its role
     * in the walk. */
    uint8_t             osig_ret;
    uint32_t            osig_ret_params;
    uint32_t            osig_consumed;
    bool                osig_addr_taken;
    uint8_t             osig_role;       /* OSIG_ROLE_* */
    struct Binding     *osig_root;       /* a view's owner, or NULL */
    bool                osig_whole;      /* a view of the whole of osig_root */
    uint32_t            osig_vfield;     /* a view of exactly this part of osig_root (OVal.field) */
    uint32_t            osig_vfm;        /* a view: its owner's osig_fmoved when bound */
    uint8_t             osig_moved;      /* OSIG_MV_* */
    uint32_t            osig_fmoved;     /* fields of a struct owner moved out */
    bool                osig_shell;      /* free only the node (payload taken) */
    uint32_t            osig_gen;        /* an owner: bumped when views of it go stale */
    uint32_t            osig_vgen;       /* a view: its owner's osig_gen when bound */
    uint32_t            osig_pgen;       /* an owner: bumped when views of its PARTS go stale */
    uint32_t            osig_vpgen;      /* a view of a part: its owner's osig_pgen when bound */
    bool                osig_deep;       /* a view that reaches into a container's elements */
    bool                osig_volatile;   /* a lambda that outlives the call discards parts of it */
    bool                osig_captured;
    bool                osig_ppin;       /* ...by a `perform` under a handler that may resume
                                          * twice (pin_live), and for no other reason before */
    bool                osig_counted;    /* owned-sig: a lambda with more than one holder whose
                                          * holders are counted, not marked never-freed */
    struct Binding     *osig_holder;     /* owned-sig: the struct or sum local whose
                                          * constructor took this lambda local (held_live) */
    bool                osig_given;      /* handed to code the pass has not read, or aliased by a
                                          * name it does not follow: it frees nothing of it */
    bool                osig_gkept;      /* a global so handed on: a `set!` keeps what it held */
    struct Binding     *osig_gsrc;       /* a view of a global: which one (see OVal.g) */
    bool                osig_let_bound;  /* a `let` of the program binds it (walk_let) */
    bool                osig_shared;     /* a lambda with more than one holder: marked never-freed where it is bound (TUR-W0726) */
    bool                osig_plain;      /* a lambda read as a plain value (not called, lent or aliased) */
    bool                osig_lent;       /* a let-bound lambda captured it at some point */
    bool                osig_loop_val;   /* a letrec-bound lambda read as a value or captured (never reset) */
    bool                osig_loop_ok;    /* a letrec-bound lambda read as a named function (elab_ownsig loop_fn) */
    uint8_t             osig_fn_fate;    /* a let-bound lambda: 0 the base compiler decides whether its
                                          * scope frees it; 1 it does (still owned there, never handed
                                          * on); 2 it does not (moved into another owner); 3 a `match`
                                          * binder that took a lambda out of a node the base compiler
                                          * frees nothing of: the owned-sig pass frees it */
    bool                osig_fn_to_callee; /* a local function value handed to a parameter its callee
                                          * takes over: the callee (or the lambda that took the
                                          * parameter) frees it, so the continuation-style backend's
                                          * own free of the local is off (cps_ir.c).  Also set for a
                                          * `^mut` local that holds a lambda, every free of which is
                                          * the owned-sig pass's.  Any other move leaves that
                                          * backend's rule as it was. */
    bool                osig_fn_vouched; /* osig_fn_fate 1, and the value may be freed through its header
                                          * whatever expression made it (scope_end) */
    bool                osig_frees_fns;  /* a local whose lambdas (in a sum, or in a sum in a struct) the
                                          * owned-sig pass frees or moved on: the emitter frees none */
    bool                osig_ret_lambda_ok; /* a function: every lambda it can hand back is one whose
                                          * free releases its box and what the owned-sig pass gave its
                                          * captured data, nothing else (ret_lambdas_settle) */
    uint32_t            osig_param_idx;  /* 1-based, for a parameter */
    bool                osig_gdef;       /* a global a top-level `def` binds: called, it is a function VALUE */
    struct Expr        *osig_first_move; /* where it was first moved */
    uint32_t            osig_tk_mark;    /* scratch: bound inside the form a trial's key is taken of (trial_key) */
    /* owned-containers-plan R1: every value this function returns is a
     * closure nobody else holds -- a lambda written in its body, a named
     * function, or the result of a call to another such function -- so R1
     * accepts a call of it as an owner (owned_infer_returns_fresh_fn).  Wider
     * than returns_fresh_closure, which is the env-free shape the scope-exit
     * free needs. */
    bool                owned_returns_fresh_fn;
    /* owned-containers-plan R2: bit i set when parameter i -- a `(Vec A)` --
     * never has an element dropped or replaced by this body, so a borrow of
     * one of its elements a caller holds survives the call. */
    uint32_t            owned_vec_keeps_elems_mask;
    /* owned-containers-plan P6: a `^mut` global holding a closure is a
     * PLACE: `set!` drops the value it overwrites, deferred while a call
     * through the global runs.  Its 1-based row in the place table
     * (stdlib/vec.tur's tur-owned-place-op), 0 when it is not one; and
     * whether some call through it went uncounted (a `^tailcall`, or a use
     * elaborated before its `def`), which turns its drops off. */
    uint16_t            owned_place_id;
    bool                owned_place_uncounted;
    /* owned-containers-plan P7: a `^mut` global holding a container (its
     * OvKind, 0 for a closure place) whose elements own nothing.  A `set!`
     * frees the container it replaces, deferred while a use that lends it
     * runs.  owned_place_nested_set: some `set!` of it is not a top-level
     * form of its own, so it can run while a use is in flight and the uses
     * must count.  owned_place_set_at / owned_place_keep_at: the first
     * `set!` and the first use that does not lend it (R2), whichever comes
     * second is refused. */
    uint8_t             owned_place_kind;
    bool                owned_place_nested_set;
    bool                owned_place_has_set;   /* a set!, or a discard (below) */
    bool                owned_place_set_is_discard; /* ...the first was a vec-set! */
    bool                owned_place_has_keep;
    Span                owned_place_set_at;
    Span                owned_place_keep_at;
    /* owned-containers-plan P7 S2 (elab_owned.c, owned_vec_infer_masks).
     * owned_struct_lend_mask: bit i set when parameter i is a `&T` borrow of
     * a struct holding containers that this body only lends -- its container
     * fields read and lent, the struct itself handed only to other such
     * parameters.  owned_rebuilds: every value this function returns is its
     * struct result type built over fresh containers or the container fields
     * of ONE `&T` parameter, owned_rebuild_param (its index + 1; 0 when they
     * are all fresh), each at most once -- so `(set! g (step (& g) dt))`
     * stores containers g owns.  owned_sets_places: the places a call of it
     * may reassign (bit id & 63), when owned_sets_known; unknown when it can
     * run code the walk cannot see (a call through a value, a `perform`). */
    uint32_t            owned_struct_lend_mask;
    bool                owned_rebuilds;
    uint8_t             owned_rebuild_param;
    bool                owned_sets_known;
    uint64_t            owned_sets_places;
    /* ...and the places a call of it may read (bit id & 63, all bits when it
     * can run code the walk cannot see): a rebuild call handed a global's
     * old value frees its nodes only if it never reads the global, which
     * still points at them until the `set!` (owned_place_rebuild_finalize). */
    uint64_t            owned_reads_places;
    /* owned-containers-plan P7: the places a call of it may take an element
     * out of (vec-pop!, vec-remove!, vec-replace!, mutmap-take! on the
     * global, or the global handed to a parameter that may), bit id & 63,
     * known with owned_sets_known.  A read of the global's element held
     * across such a call would outlive what the taker frees. */
    uint64_t            owned_takes_places;
    /* ...and the parameters (bit i) it calls, or hands to a parameter of a
     * callee that calls it: a call site adds what the function value it
     * passes there may take (a lambda's body, a function's own set). */
    uint32_t            owned_takes_callp;
    /* ...and the parameters (bit i) from which its body may drop, take,
     * replace or free something reachable -- the parameter's own elements, a
     * container field's, a nested element's, itself or through a callee
     * (ov_deep_drops).  A caller holding a read of an element of a container
     * it cannot name -- a field of a local, a nested element -- counts a call
     * that hands such a parameter anything that may reach that container. */
    uint32_t            owned_deep_drops_mask;
    /* owned-containers-plan P5/P7: while this function holds (or lends) a
     * read of an element of a container parameter (owned_held_readp, a
     * mask), it calls function parameters (owned_held_callp) and may take
     * elements out of global places (owned_held_takes, bit id & 63).  Its
     * body cannot see what a caller hands it there, so a caller that passes
     * a function value that drops through the container, or a global it
     * takes from, is refused (TUR-E0720).  Set by R2; a wrapper inherits a
     * callee's through its own parameters. */
    uint32_t            owned_held_readp;
    uint32_t            owned_held_callp;
    uint64_t            owned_held_takes;
    /* ...and while it holds a read of an element of a container parameter
     * (owned_held_dreadp) or of a global it names (owned_held_gread, bit id
     * & 63), it may drop, replace or take an element through these other
     * parameters (owned_held_dropp).  A caller handing it one container for
     * both, `(f v v)`, or that global for the second, frees the element
     * under the read: refused at the call. */
    uint32_t            owned_held_dreadp;
    uint32_t            owned_held_dropp;
    uint64_t            owned_held_gread;
    /* owned-containers-plan P4: this generic function hands a container's
     * element of type-variable type to a `^own` slot -- it copies an element
     * from one owner into another.  Harmless for a scalar `A`; for an owning
     * one two containers would hold one value, so a call that instantiates
     * the variable with an owning type is refused (TUR-E0719). */
    bool                owned_copies_tyvar_elem;
    /* owned-containers-plan P7: the function parameters (a mask) this
     * generic function lends an element of type-variable type through a
     * `^borrow` slot of, keeping what the call returns -- `(vec-push! out
     * (f (vec-get v i)))`.  A call whose function argument may return
     * something owning, with an owning element, is refused (TUR-E0719). */
    uint32_t            owned_copier_fnres_mask;
    /* owned-containers-plan P1: this function returns a fresh `(Vec A)` on
     * every path -- one it built and kept nowhere else -- so a let bound to a
     * call of it owns the container. */
    bool                owned_vec_returns_fresh;
    /* ...or, on each path, either a fresh one or one of its parameters
     * (owned_vec_returns_param_mask), or that parameter's payload: a call
     * whose every such argument is fresh is fresh (`(take-it (maybe 7))`). */
    bool                owned_vec_returns_fresh_or_param;
    /* owned-ok-val-of-result-leaks: a function returning a type variable,
     * bit i set when every value it hands back is the payload a `match` on
     * parameter i binds, a `(default-of A)`, or leaves -- `unwrap`, `ok-val`,
     * `err-val` -- and it keeps nothing of the parameter
     * (owned_vec_returns_param_mask).  A call whose argument there is a fresh
     * optional container or carrier sum hands out a fresh container. */
    uint32_t            owned_returns_payload_mask;
    /* owned-containers-plan P7: this function returns, on every path, a
     * glued sum (`(Option Pos)`) whose payload box it built -- a constructor
     * or a call of another such function -- so a struct place's field may
     * own it. */
    bool                owned_returns_fresh_sum;
    /* closure-sum-field-handed-out-leaks: this function returns a by-value
     * struct, and bit i is set when its field i holds, on every path, a
     * closure sum it built fresh (ov_cstruct_field_fresh) -- so a read of
     * that field off a call of it, `(.b (get-v 10))`, is fresh to a place. */
    uint32_t            owned_csum_fields_fresh;
    /* owned-containers-plan P5: ...or a deep sum it builds over the
     * containers of these parameters, each moved into it on its path and
     * otherwise only lent (`(Sum terms)` of an accumulator): a call whose
     * arguments there are fresh is fresh (ov_ds_fresh_call). */
    uint32_t            owned_sum_param_mask;
    /* owned-param-wrapped-in-sum-leaks: ...or an optional container or a
     * carrier sum -- `(Ok v)`, `(if bad (None) (Some v))` -- built over the
     * containers of these parameters, each moved into it on its path and
     * otherwise only lent: a call whose arguments there are fresh is fresh
     * (ov_optc_fresh, ov_csum_fresh). */
    uint32_t            owned_wrap_param_mask;
    /* owned-containers-plan P5: the deep sum parameters this function lends
     * but for a sub-node of the parameter's own def it may hand back as its
     * value -- `(defn tl [l : L] : L (match l (Cons v r) r (Nil) (Nil)))`.
     * The callee frees none of it (elab_owned_param_lent_dsum); a caller
     * that hands in a fresh one binds it and walks it after the call, up to
     * the call's value (elab_owned_hoist_fresh_args), and the call is fresh
     * where that argument is. */
    uint32_t            owned_dsum_part_param_mask;
    /* sum-with-container-arm-node-never-freed: this function returns, on
     * every path, a deep sum each of whose nodes it built -- a constructor
     * whose sub-nodes are such constructors or calls of such functions, its
     * own included -- over containers it may not own (`(Cons v (mk (- n 1)
     * v))`).  A caller that binds a call of it and only lends the local frees
     * the nodes alone (tur-owned-spine-walk). */
    bool                owned_dsum_spine_fresh;
    /* sum-with-container-arm-node-never-freed: bit i set when carrier-sum
     * parameter i is named only as the scrutinee of a `match` whose arms
     * build the value over the containers they bind, each named once --
     * `(defn bump [d : D] : D (match d (Drag v k) (Drag v (+ k 1)) (Stop)
     * (Stop)))`.  The node itself is never the value.  A caller that hands
     * in a fresh node releases that node alone after the call, and the
     * call's value is fresh (ov_cpass_infer). */
    uint32_t            owned_csum_pass_mask;
    /* ...and of those, bit i set when each container binder of that match
     * is named only as a direct argument of a leaf constructor, or nowhere on
     * a path -- `(Drag v k) (if (> k 3) (Stop) (Drag v (+ k 1)))`.  A binder
     * no leaf takes is dropped: a caller that handed in a fresh node frees
     * each container of it the value does not hold, then the node
     * (tur-owned-csum-pass-release). */
    uint32_t            owned_csum_pass_clean_mask;
    /* owned-containers-plan P5: the deep sum parameters this function
     * rebuilds its value from -- `(defn app [a : L b : L] : L (match a (Nil)
     * b (Cons v r) (Cons v (app r b))))`: taking each for fresh, and what a
     * match on one binds for its own, the value is a fresh deep sum
     * (ov_rb_infer).  A call whose arguments there are fresh is fresh
     * (ov_ds_fresh_call); the callee frees the nodes it takes apart, and what
     * it binds of them but never names, only where every caller hands it an
     * owner (tur-owned-param-own, the base compiler's own analysis). */
    uint32_t            owned_dsum_own_param_mask;
    /* ...and for a struct result, the top-level field each of the first
     * eight such parameters is on every path (byte i: field + 1; 0 when it
     * is not one field throughout), so a call of it handed a local holds
     * the local as that constructor would (ov_holder_field). */
    uint64_t            owned_struct_param_fields;
    /* P5: the struct it returns -- built over the containers it was handed
     * (owned_sum_param_mask) or a fresh rebuild (owned_rebuild_param 0) --
     * holds a fresh container in every nested inline part too
     * (ov_struct_deep_fresh), so a local bound to a call of it, where those
     * arguments are fresh, owns them as well. */
    bool                owned_struct_deep;
    /* P7: the by-value parameters holding parts of containers -- `(defn mko
     * [i : Inner] (Outer i (vec-of 1)))` -- the struct it returns is built
     * over, its top level fresh and every part fresh where those arguments
     * own theirs (owned_struct_deep is set only when it holds regardless). */
    uint32_t            owned_part_param_mask;
    /* owned-containers-plan P5/P7: the owned facts above were inferred
     * while the body calls a function whose own are not final (a cycle's
     * forward callee), so they may still grow (elab_owned_reinfer_forward). */
    bool                owned_facts_waiting;
    /* ...and this local was bound to one (elab_owned_note_let_init), from
     * `owned_sum_init`.  A struct place's `set!` that took it marks it
     * `owned_sum_stored`: the place frees the payload on a later `set!`,
     * so the local may be used only that once (ov_sum_stored_walk). */
    bool                owned_sum_fresh;
    bool                owned_sum_stored;
    const struct Expr  *owned_sum_init;
    /* owned-containers-plan P7: this function's value is, on every path, a
     * read of an element of parameter (owned_returns_read_param - 1) --
     * `(defn get-it [A] [v : (Vec A) i : int] : A (vec-get v i))` -- so a
     * call of it is a read of that argument (a borrow), as vec-get is.  0:
     * not one.  Inferred when its body is checked (elab_owned_check_reads),
     * and only when no caller looked at it before that (owned_seen_unchecked):
     * a caller checked first took its value for an owner. */
    uint8_t             owned_returns_read_param;
    /* owned-containers-plan P7: this function takes no parameters and its
     * value is, on every path, the value of the sum place with this id (a
     * getter of an `(Option Pos)` global), so a call of it is a read of that
     * global -- lent, matched in place, or refused where it may be kept, as
     * the global itself is.  0: not one.  Inferred as owned_returns_read_param
     * is, under the same owned_seen_unchecked rule. */
    uint16_t            owned_returns_place;
    /* ...and of a container place -- a global Vec or MutableMap whose
     * elements own something, or a struct place's container field
     * (`(defn get-g [] gv)`): a read of an element of the call's value is a
     * read of that place's, checked against its takes
     * (owned-place-alias-read-held-across-take).  0: not one. */
    uint16_t            owned_returns_cplace;
    /* owned-containers-plan P5/P7: this function's value may, on some path,
     * be (or hold) a value a global still owns -- `(defn getrow [] g-row)`,
     * a field or an element of one, a constructor over one -- so a local
     * bound to a call of it is not an owner R1 may move into another
     * (ov_local_shares).  A least fixed point (owned_vec_infer_masks). */
    bool                owned_returns_global;
    /* ...or may be, or hold, its parameter i (bit i) -- a borrowed one, a
     * field of one, a lent one handed back on some path: a local bound to
     * a call of it shares that argument unless the argument was fresh or
     * the function consumes it (own_param_mask). */
    uint32_t            owned_returns_param_may;
    bool                owned_reads_checked;
    bool                owned_seen_unchecked;
    /* closure-drop-glue S1c (fresh-closure-returning fn): true when this function
     * binding's body is a bare capturing EX_CLOSURE with only scalar (Copy)
     * captures and a scalar result -- so every call mallocs a FRESH, uniquely
     * owned env whose bare `free` is fully safe.  A call `(F ...)` to such an F,
     * consumed by a non-retaining fn-param, has its env freed at the call scope's
     * exit (the make-scaler shape).  False for non-fns and any fn that returns a
     * shared/owning-capture/param closure. */
    bool                returns_fresh_closure;
    /* closure-env-capturing-closures-not-released: the parameters (bit i =
     * param i) a returns_fresh_closure function's closure captures as a
     * closure -- `(defn q-not [p : (fn [D] bool)] (fn [d] (not (p d))))`.  The
     * body is the closure itself, so the env is the only place the argument
     * goes; the env's glue does not own it.  A fresh closure passed there dies
     * with the env (hoist_borrowed_closure_args). */
    uint32_t            fresh_closure_captured_params;
    /* fnfield-struct-handed-on-still-leaks (a7): the same for a parameter
     * that is a closure-owning by-value struct the closure captures and only
     * reads -- `(defn wrap [o : Only] (fn [x] ((. o g) x)))`.  The env holds
     * a copy whose closures it does not own (its glue frees the box alone),
     * so a caller's owner struct handed there lives as long as the result
     * does, and is the caller's to free once that is dead.  Read only by the
     * escape walk (esc_factory_call_args); kept apart from the closure mask,
     * whose other readers hoist or take over closure arguments. */
    uint32_t            fresh_closure_captured_struct_params;
    /* ...and on a hoisted `__borrowc` temp passed at such a position: the
     * combinator whose result env holds it.  Handing it to that combinator is
     * not an escape -- the call's result is itself a hoisted temp a
     * non-retaining parameter takes, so both are dead when the outer call
     * returns.  The temp is used at that one call only. */
    const struct Binding *closure_dies_with_fn;
    /* any-struct-box-leak-per-widen (the temporary case): every call to this
     * function produces a FRESH `any` -- its body's tail is a widen, so the
     * payload box is minted per call and aliases nothing the callee keeps.
     * That is what lets a caller drop the box after consuming it.  Inferred
     * exactly like returns_fresh_closure, and for the same reason: ownership of
     * a returned value cannot be read off the call site alone. */
    bool                returns_fresh_any;
    /* dynamic-returned-closure-env-is-never-freed: returns_fresh_any where the
     * widened value is a freshly built CAPTURING closure -- `(defn make-adder
     * [k] (fn [x] (+ x k)))` in a dynamic file.  The `any` then carries a heap
     * env with an env[-1] drop-glue header, which `__tur_any_drop` cannot free
     * (the registry row for "fn" says unboxed: a fn payload may equally be a
     * static function), so the caller's scope drop releases it through the
     * header instead.  Set only when every capture is one the drop glue leaves
     * alone (`any` or a scalar) and the closure body has no inline C, so the
     * env holds nothing a returned value could alias. */
    bool                returns_fresh_any_closure;
    /* dynamic-returned-closure-env-is-never-freed (self application): with
     * returns_fresh_any_closure, bit i set when the returned closure's
     * parameter i is only ever invoked, or handed back to itself as argument
     * i -- `(fn [self n] (self self (- n 1)))`.  A caller may then pass the
     * closure to itself in slot i without that counting as an escape
     * (any_box_binding_escapes_self_apply). */
    uint32_t            fresh_closure_self_apply_mask;
    /* any-struct-box-leak-per-widen (the passthrough case): this function's
     * body is exactly `param[returns_any_param_idx]` -- it hands its argument
     * straight back, and does not otherwise retain it.  So the OWNERSHIP of the
     * value it returns is the ownership of that argument: a caller that passed
     * a temporary it owned still owns the result.  -1 when the function is not
     * that shape.  Distinct from returns_fresh_any, which says the value was
     * minted here; this says it was forwarded. */
    int                 returns_any_param_idx;
    /* any-struct-box-leak-per-widen: this `any` binding's payload box is dropped
     * at its single consuming CALL, not at its scope's exit -- so the scope-exit
     * rule must skip it or the box would be freed twice.  Set when the drop was
     * moved to the use because the scope's end is not reachable from the body
     * (a tail call, a `return`), which is exactly where a trailing free is
     * jumped past.  On the Binding rather than the LetBinding because
     * binding_new zeroes, while LetBinding arrays are built field-by-field at
     * half a dozen sites -- one missed initializer there is an uninitialized
     * read, which is how UBSan found the first draft of this. */
    bool                any_dropped_at_use;
    /* Existential `open` dispatch: when this binding names the `v` of
     * `(open e [a v] ...)` and `e` is a constraint-carrying existential, this
     * points at the packed scrutinee's TY_EXISTS type (carrying the constraint
     * classes, in witness order).  A method call on `v` consults it to resolve
     * dispatch through the runtime witness vtable rather than failing as
     * ambiguous over the erased int64 carrier type.  NULL for ordinary
     * bindings.  See docs/archive/history/existential-open-witness-dispatch.md. */
    const struct Type  *exists_open_type;
    /* van-laarhoven-lens-composition (Gap B2): a synthetic binding standing for
     * the ENCLOSING constrained rank-2 fn's own `Functor f` dictionary.  Emitting
     * a reference to it yields the enclosing dict-clone's dict PARAMETER
     * (ctx->dict_dispatch_param_cname).  Because it is a real binding, an adapter
     * lambda that forwards the dict into a nested constrained rank-2 call captures
     * it through the ordinary free-variable machinery -- so the lifted lambda gets
     * the caller's actual dict, not a hardcoded singleton.  `ambient_repr` is the
     * representative instance used for the plain carrier-base fallback. */
    bool                is_ambient_dict;
    struct TypeClassInstance *ambient_repr;
};

/* The current emission (emit_module.c: bumped as each top-level emission
 * starts).  emit_note hands back `b` with the emit_* notes another emission
 * wrote cleared, so they read as a fresh binding's until this one sets them. */
extern uint32_t g_emit_note_epoch;
static inline Binding *emit_note(const Binding *cb) {
    Binding *b = (Binding *)cb;
    if (b->emit_note_epoch != g_emit_note_epoch) {
        b->emit_byvalue_carrier_abi = false;
        b->emit_carrier_holds_byval = false;
        b->emit_carrier_holds_ptr = false;
        b->emit_note_epoch = g_emit_note_epoch;
    }
    return b;
}

/* GF1: Generator definition -- one per (gen ...) expression */
typedef struct GenDef {
    struct Expr  *body;              /* elaborated body expression */
    struct Binding **captures;       /* free variables captured from enclosing scope */
    uint32_t      n_captures;
    struct Binding **struct_bindings; /* all let bindings in gen body (yield-live) */
    uint32_t      n_struct_bindings;
    uint32_t      n_yield_points;    /* number of (yield ...) forms in body */
    TypeKind      element_kind;      /* TypeKind of values yielded */
    char          struct_name[64];   /* e.g. "__gen_myfn_0_t" */
    char          next_fn[64];       /* e.g. "__gen_myfn_0_next" */
    char          create_fn[64];     /* e.g. "__gen_myfn_0_create" */
} GenDef;

typedef enum ExprKind {
    EX_NIL_LIT = 1,
    EX_BOOL_LIT,
    EX_INT_LIT,
    EX_FLOAT_LIT,       /* Phase 1: Float literals */
    EX_CSTR_LIT,
    EX_VAR,
    EX_LET,
    EX_LETREC,             /* letrec -- mutually-recursive let bindings */
    EX_IF,
    EX_DO,
    EX_WHILE,
    EX_SET,
    EX_DEF,
    EX_BUILTIN,
    EX_FN,              /* Phase 2: anonymous function (no capture) */
    EX_CALL,            /* Phase 2: function call (f a b c) */
    EX_FN_DEF,          /* Phase 2: top-level function definition (defn) */
    EX_EXTERN_C,        /* Phase 2: extern C declaration */
    EX_INLINE_C,        /* Phase 2: inline C block */
    EX_CLOSURE,         /* Phase 3: closure with captured env */
    EX_RETURN,          /* Phase 3/4: early return with defer firing */
    EX_DEFER,           /* Phase 4: defer expression */
    /* Phase 5: ref<T> with move semantics */
    EX_REF,             /* (ref expr) - owning reference constructor */
    EX_DEREF,           /* (@ expr) - dereference ref<T> or ptr<T> */
    /* Phase 9: rc<T> + weak<T> reference counting */
    EX_RC_OF,          /* (rc/of x) - create new rc<T> */
    EX_RC_CLONE,       /* (rc/clone r) - increment strong count */
    EX_RC_DROP,        /* (rc/drop r) - decrement strong count */
    /* Note: (@ r) for rc<T> reuses EX_DEREF */
    EX_RC_PTR,         /* (rc->ptr r) - borrow ptr<T> from rc<T> */
    EX_RC_COUNT,       /* (rc/strong-count r) - get strong count */
    EX_RC_FROM_REF,    /* (rc/from-ref r) - move ref<T> into rc<T> */
    EX_REF_FROM_RC,    /* (ref/from-rc r) - extract unique ref<T> from rc<T> */
    EX_WEAK,           /* (weak r) - create weak<T> from rc<T> */
    EX_WEAK_PRED,      /* (weak? w) - check if w is weak<T> */
    EX_REF_PRED,       /* (ref? x) - check if x is ref<T> */
    /* Phase 12: Borrow traits */
    EX_BORROW_IMMUT,   /* (& expr) - create immutable borrow */
    EX_BORROW_MUT,     /* (&mut expr) - create mutable borrow */
    EX_SET_DEREF,      /* (set! (@ r) v) - mutation through mutable borrow */
    /* Phase 15: Typeclasses */
    EX_TYPECLASS_DEF,   /* (defclass ...) - typeclass definition */
    EX_INSTANCE_DEF,   /* (definstance ...) - typeclass instance definition */
    /* Phase R2: Panic */
    EX_PANIC,          /* (panic msg) - print msg to stderr and abort */
    EX_PANIC_WITH,     /* (panic-with payload) - panic with typed payload */
    EX_CATCH_UNWIND,   /* (catch-unwind thunk) - catch any panic at boundary */
    EX_CATCH_PANIC_OF, /* (catch-panic-of Type thunk) - catch panic of specific type */
    EX_PANIC_PAYLOAD_TYPE,    /* (panic-payload-type p) - get type tag */
    EX_PANIC_PAYLOAD_VALUE,   /* (panic-payload-value p) - get value */
    EX_PANIC_PAYLOAD_FILE,    /* (panic-payload-file p) - get file */
    EX_PANIC_PAYLOAD_LINE,    /* (panic-payload-line p) - get line */
    EX_PANIC_PAYLOAD_DOWNS,   /* (panic-payload-downcast p Type) - downcast */
    /* Phase 18: Delimited continuations */
    EX_RESET,          /* (reset body) - establish continuation boundary */
    EX_SHIFT,          /* (shift k body) - capture continuation, pass to k */
    EX_SHIFT0,         /* (shift0 k body) - one-shot shift */
    EX_CALLCC,         /* (call/cc f) / (escape f) - undelimited capture vs the
                        * implicit root prompt; f receives a real cont<T> (CPS8/
                        * call-cc-completion). is_escape selects the abort flavor. */
    /* Phase B2: Cloneable continuations */
    EX_CLONEABLE_RESET, /* (cloneable-reset body) - continuation boundary with cloneable captures */
    EX_CLONEABLE_SHIFT, /* (cloneable-shift k body) - capture cloneable continuation */
    /* Phase 19: Algebraic effects */
    EX_DEFECT,         /* (defeffect Name [params...] : result) - define an effect */
    EX_PERFORM,        /* (perform (EffectName args...)) - perform an effect */
    EX_HANDLE,         /* (handle expr cases...) - handle effects */
    /* FH2-FH5: first-class effect handler values */
    EX_HANDLER_LIT,    /* (handler (E [params] k) body) - handler value literal */
    EX_WITH_HANDLER,   /* (with-handler hv body) - apply a handler value to a body */
    EX_COMPOSE_HANDLERS, /* (compose-handlers h1 h2) - concat two handler tables */
    EX_RESUME,         /* (resume k value) - resume continuation with value */
    EX_DISCONTINUE,    /* (discontinue k exception) - discontinue with exception */
    EX_CONT_PRED,      /* (cont? k) - check if continuation is unconsumed */
    /* Phase T21-F: async/await sugar */
    EX_ASYNC,          /* (async fn-expr) - run no-arg fn in thread; return Future (ptr<void>) */
    EX_AWAIT,          /* (await fut)     - block on Future; return int value */
    /* Phase SEL1: fair multi-channel select */
    EX_SELECT,         /* (select ((ch :recv v) body) ... (:default body)) */
    /* Phase 20: Software Transactional Memory */
    EX_STM,            /* (stm & body) - STM transaction block */
    EX_ATOMICALLY,     /* (atomically stm-block) - execute STM transaction atomically */
    EX_RETRY,          /* (retry) - retry transaction from within stm block */
    EX_CHECK,          /* (check cond) - abort transaction if cond is false */
    EX_OR_ELSE,        /* (or-else stm1 stm2) - try stm1, retry with stm2 if retry */
    EX_TVAR_NEW,       /* (TVar::new init) - create new TVar */
    EX_TVAR_READ,      /* (TVar::read tvar) - read TVar within stm block */
    EX_TVAR_WRITE,     /* (TVar::write tvar value) - write TVar within stm block */
    EX_TVAR_MODIFY,    /* (TVar::modify tvar fn) - modify TVar within stm block */
    EX_TVAR_SWAP,      /* (TVar::swap tvar new) - swap TVar value within stm block */
    EX_TVAR_CAS,       /* (TVar::cas tvar old new) - compare-and-swap within stm block */
    /* Phase N: numeric cast */
    EX_CAST,           /* (as TargetType expr) — explicit numeric cast */
    EX_REINTERPRET,    /* compiler-only bit reinterpret between same-size scalar types */
    /* Phase H §1: dictionary passing */
    EX_DICT,           /* implicit dictionary argument — address of a typeclass instance singleton */
    /* Phase 11: Struct operations */
    EX_MAKE_STRUCT,    /* (make-struct Name v1 v2 ...) - struct literal */
    EX_GET_FIELD,      /* (.field s) - struct field access */
    /* Phase DS3: struct field assignment */
    EX_SET_FIELD,      /* (set! (.field s) v) - struct field write */
    EX_PROGRAM,
    /* Phase M0: Module system */
    EX_DEFMODULE,      /* (defmodule name [docstring] (export ...) (import ...) body...) */
    /* Phase 21: Serializable continuations */
    EX_SERIAL_RESET,   /* (serial-reset body) - establish serializable continuation boundary */
    EX_SERIAL_SHIFT,   /* (serial-shift k body) - capture serializable continuation */
    /* Phase X3: Set literal */
    EX_SET_LIT,        /* #s(e1 e2 ...) - set literal */
    /* Phase HRT1: Rank-2 higher-ranked types */
    EX_POLY_WRAP,      /* wraps a fn/closure as tur_poly_fn_t for rank-2 param passing */
    EX_FN_TO_FAT,      /* A#1: auto-shim a bare fn into a fat closure for a ^fat param */
    EX_POLY_TO_FAT,    /* SC7: convert a tur_poly_fn_t (typeclass-method closure) into a fat-closure handle for a ^fat param */
    EX_ASCRIBE,        /* (:: expr type) — inline type ascription; erased at codegen */
    /* byvalue-recursive-shared-copies-leak: a deep copy of a by-value recursive
     * ADT's spine (`clone_localowned_<T>`), inserted by the elaborator where a
     * SHARED VIEW -- a ^borrow, a global, a container element, a binder of one
     * -- is handed to a parameter that consumes it.  The copy is a fresh owner,
     * so the callee may discharge it and the view's real owner keeps its own. */
    EX_BYVAL_CLONE,
    /* Phase HRT2: Existential types */
    EX_EXISTS_PACK,    /* (pack expr (exists [a] T)) — boxes value as existential */
    EX_EXISTS_OPEN,    /* (open packed [a v] body) — unboxes existential, binds v */
    EX_EXISTS_DISPATCH,/* method call on an open-bound `v`, resolved at runtime
                        * through the existential record's packed witness vtable */
    /* Phase G0: Plain ADTs */
    EX_DEFDATA,        /* (defdata Name [:copy] (Ctor1) (Ctor2 T1 T2) ...); also defgadt */
    EX_MATCH,          /* (match scrutinee (Ctor1 x y) body1 _ default-body) */
    /* IT4: Tagged union injection — wraps a value into tur_tagged_t */
    EX_UNION_INJECT,   /* (union-inject tag_idx value) — tags a member value for TY_UNION/TY_ANY */
    /* IT4 gradual typing */
    EX_ANY_TYPE_OF,    /* (type-of x) — returns cstr type name of an any-typed value */
    EX_ANY_CAST,       /* (cast x T) — unsafe downcast from any; returns the inner value as T */
    EX_ANY_IS,         /* TY3: (is? x T) — runtime type test; returns bool */
    /* saffron-lang-plan S3/D4: a builtin operator applied to at least one
     * `any` argument, in a `#lang saffron` file.
     *
     * Turmeric's builtin table is keyed by the first argument's TypeKind, so
     * `(* x 2)` with `x : any` finds no row and is TUR-E0006.  In Saffron that
     * is the ordinary case, not an error: the operator is resolved at RUNTIME
     * from the value's own tag, which is what "dynamically typed" means for
     * operators.
     *
     * A distinct node rather than a flag on EX_BUILTIN, so the compiled
     * back end cannot mistake one for a statically-resolved operator and emit
     * an int add over tagged words.  Until S5 gives it a lowering, emit
     * reports it as unsupported rather than guessing. */
    EX_DYN_OP,
    /* saffron-lang-plan S4/D4 (G5): a call whose CALLEE is a dynamic value --
     * `(f x)` where `f : any`.
     *
     * Turmeric rejects this ("'f' is not a function or continuation") because
     * the callee's type is not a TY_FN, which is the right answer for a static
     * language.  In Saffron a function is an ordinary value that arrives in an
     * `any` like any other, and higher-order code -- map, filter, fold, every
     * combinator the surface syntax exists to make pleasant -- is exactly this
     * shape.  Distinct from EX_DYN_OP because the callee is an EXPRESSION, not
     * a named operator resolved from a table. */
    EX_DYN_CALL,
    /* saffron-lang-plan S4/D4 (G11): `(.field x)` where `x : any` -- the field
     * is found on the value that actually arrived, not on a static type.
     *
     * Turmeric resolves `(.f x)` by the receiver's type (a record field, else a
     * typeclass method), and on an `any` receiver both lookups fail.  In
     * Saffron the receiver's type is the runtime value's, so the lookup is
     * deferred with it. */
    EX_DYN_FIELD,
    /* saffron-lang-plan S9/D8: `(.method x)` where `x : any` AND the method
     * name DID resolve to a typeclass.  The class and slot are static; only
     * which instance to run is deferred to the box's tag.  Distinct from
     * EX_DYN_FIELD, whose name resolved to nothing at all. */
    EX_DYN_METHOD,
    /* DV0-DV1: Dynamic vars (-Xdynamic-vars) */
    EX_DEFDYNAMIC,       /* (defdynamic *name* :type root-expr) -- declare a dynamic var */
    EX_DYNVAR_READ,      /* *name* -- read current value of a dynamic var */
    EX_DYNVAR_BINDING,   /* (binding [*v* expr ...] body) -- dynamic binding form */
    EX_DYNVAR_SET,       /* (set! *name* expr) on a dynvar -- mutate top binding frame */
    /* GF1: Generator forms */
    EX_GEN,              /* (gen [] body) -- generator expression; returns TY_GENERATOR */
    EX_YIELD,            /* (yield expr)  -- yield a value inside gen body; type TY_NIL */
    EX_GEN_NEXT,         /* (gen-next g)  -- advance generator; returns ptr<void> (option) */
    EX_GEN_DONE,         /* (gen-done? g) -- check if generator is exhausted; returns bool */
    EX_GEN_UNWRAP,       /* (gen-unwrap p) -- read the yielded value out of a gen-next result,
                          * at the generator's element type (generator-yield-payload-is-int64-only) */
    /* AR8: Variadic rest-list construction at call sites */
    EX_CONS_LIST,        /* build a right-folded cons list from N items for & rest param */
    /* SYM0 (runtime-symbols-plan): runtime symbol literal (-Xsymbols).
     * `:foo` in expression position elaborates to this; codegen lowers it to a
     * reference to a static `struct __tur_sym` record (SYM1). */
    EX_SYM_LIT,          /* :foo -- interned symbol literal; type TY_SYM */
    /* CPS2: explicit continuation application in CPS-lowered code.
     * Represents `k(v)` -- applying a continuation to a result value. */
    EX_CPS_CONT_APP,     /* (cps-apply k v) -- continuation application; type is k's result type */
    /* M2b: (default-of T) — yields a zero-valued T. Type lives in Expr::type. */
    EX_DEFAULT_OF,
} ExprKind;

/* saffron-lang-plan S3/D4: the reserved EX_DYN_OP operator that asks a dynamic
 * value whether it is truthy.  Not a builtin name -- deliberately, so it can
 * never collide with one -- and answered by the interpreter before it consults
 * the builtin table.  Shared here so elaboration and evaluation cannot spell it
 * differently. */
#define SAFFRON_TRUTHY_OP "saffron/truthy?"
/* r7rs-lang-plan R2: the same reserved operator under Scheme's rule -- only
 * `#f` is false (R7RS 6.3), so `nil` is TRUE here where Saffron's is not.
 * Chosen per file by LangTraits.scheme_truthiness (elab_saffron_truthy). */
#define SCHEME_TRUTHY_OP  "r7rs/truthy?"

/* saffron-lang-plan S5: the opcodes the compiled dynamic operator runtime
 * dispatches on.  emit_expr.c picks one from the operator's NAME (which it has
 * statically) and emit_module.c emits the matching `#define` into the preamble,
 * so the runtime never does a strcmp -- the name survives only in the panic
 * message, where a reader needs it.
 *
 * Shared here rather than duplicated in the two emitters because they have to
 * agree on the numbering, and a silent disagreement would turn `+` into `mod`
 * with nothing to notice it. */
enum {
    TUR_DYNOP_ADD = 1,
    TUR_DYNOP_SUB,
    TUR_DYNOP_MUL,
    TUR_DYNOP_DIV,
    TUR_DYNOP_MOD,
    TUR_DYNOP_EQ,
    TUR_DYNOP_NE,
    TUR_DYNOP_LT,
    TUR_DYNOP_GT,
    TUR_DYNOP_LE,
    TUR_DYNOP_GE,
    /* Integer-only, like `mod`: the builtin table has rows for the int kinds
     * and nothing else, so a float operand finds no overload in the
     * interpreter either and both back ends answer the same way. */
    TUR_DYNOP_BAND,
    TUR_DYNOP_BOR,
    TUR_DYNOP_BXOR,
    TUR_DYNOP_SHL,
    TUR_DYNOP_SHR
};

/* Phase 2: FnDef represents a function definition from defn or lifted fn. */
struct FnDef {
    Binding        *binding;     /* name binding */
    Binding       **params;      /* param bindings */
    uint32_t       n_params;     /* bounded only by uint32_t -- no fixed arity cap */
    Type          *param_types;  /* param types (for codegen) */
    /* LS2: full declared return Type, including borrow lifetimes (&'a T).  The
     * binding's TY_FN only carries result_kind (a bare TypeKind), which loses
     * the lifetime IDs the lifetime pass needs; this preserves them. */
    Type           return_type;
    Expr          *body;
    bool           is_variadic;  /* not yet supported in phase 2 */
    /* Phase 3: For closure thunks, store the closure info */
    struct Closure *closure;    /* NULL for non-closure functions */
    /* Phase 4: Future-proofing for v3 effects (effects-plan.md §6.10) - whether this
     * function may capture continuations. Always false in v0/v1. */
    bool           may_capture;
    /* CPS1 (cps-transform-plan): whole-program "may-capture" coloring result.
     * True iff this function can dynamically reach a control operator (directly,
     * transitively through a resolved call, or conservatively via an indirect
     * call). Additive analysis metadata: written by cps_color_program, consumed
     * by the future selective-CPS lowering (CPS3). Distinct from `may_capture`,
     * which the existing Phase-18 delimited-CPS pass owns. */
    bool           cps_colored;
    /* cps-catch-unwind-cannot-cross-an-effect-capture: this lifted lambda is
     * the thunk of a `catch-unwind` in a function the CPS coloring colored, so
     * the CPS backend translates its body inline (cps_catch_inline_thunk) and
     * never calls it as a fn value: its effects do not escape through it. */
    bool           cps_catch_inlined;
    /* await-through-fn-value-parks-only-the-callee: true iff this function can
     * suspend on an `await` -- its own body awaits, or it calls (by name) a
     * function that may.  `await` contributes nothing to an effect row, so a
     * row-keyed "is this fn value effectful?" test reads an awaiting function
     * as pure and builds its fn value with no CPS entry, which then parks only
     * the callee's continuation.  Written by cps_color_program; read through
     * cps_fn_may_await. */
    bool           may_await;
    /* await-parks-only-to-the-nearest-c-frame: this function may run below an
     * async body -- it is an `(async ...)` thunk, or is called or referenced by
     * one that may.  When a spawn's thunk cannot be resolved to a function (a
     * thunk handed in as a parameter), every function counts.  TUR-W0044 is
     * emitted only for these: an await anywhere else has no body to lose (the
     * run-time refusal keys on tur_async_body_depth the same way).  Written by
     * cps_color_program. */
    bool           async_reachable;
    /* await-parks-only-to-the-nearest-c-frame: TUR-W0044 has been emitted
     * for this function (the CPS eviction site may be reached more than once
     * per function -- per translation unit, per spec clone). */
    bool           await_evict_warned;
    /* sum-closure-payload-never-dropped: lazily computed, emit side.  Bit i of
     * sumcl_known says param i has been asked; bit i of sumcl_nonretain says
     * the body keeps no closure taken out of the sum it receives there (see
     * fn_param_keeps_no_payload_closure in emit_expr.c). */
    uint32_t       sumcl_known;
    uint32_t       sumcl_nonretain;
    /* returned-sum-closure-payload-never-dropped: 0 not asked, 1 in progress,
     * 2 every value the function returns is a sum it builds right there over
     * fresh closure literals (fn_returns_fresh_sum_closure), 3 not. */
    uint8_t        sumcl_fresh;
    /* cps-closure-sum-across-signature-leaks: the same three answers for the
     * CPS emitter's entry-boundary reap (g_scp_reap_mode), which takes a body
     * that performs or may suspend: the reap waits for every resume. */
    uint32_t       sumcl_known_cps;
    uint32_t       sumcl_nonretain_cps;
    uint8_t        sumcl_fresh_cps;
    /* ...and, per parameter (bit i), the same question of a by-value struct
     * parameter whose fields hold sums of closures: the body keeps none of
     * those closures (fn_param_keeps_no_struct_closure in emit_expr.c).  One
     * pair per mode, as above. */
    uint32_t       stcl_known;
    uint32_t       stcl_nonretain;
    uint32_t       stcl_known_cps;
    uint32_t       stcl_nonretain_cps;
    /* closure-sum-field-handed-out-leaks: per struct field (bit fi), whether
     * every value the function returns is a struct whose field fi is a
     * closure sum built fresh for it alone (fn_returns_fresh_struct_field in
     * emit_expr.c): asked, answered yes, and in progress. */
    uint32_t       scpf_known;
    uint32_t       scpf_fresh;
    uint32_t       scpf_busy;
    /* CPS2: true when this function has been selected for the CPS emission path
     * (set by cps_propagate_coloring; mirrors may_capture but is a separate field
     * so the CPS emitter path can be toggled independently). */
    bool           is_cps;
    /* Phase 13: Lifetime annotations */
    LifetimeContext lifetime_ctx;  /* Lifetime parameters and constraints for this function */
    /* Phase 15: Typeclass constraints */
    ConstraintSet  constraints;    /* Typeclass constraints for this function */
    /* Phase P19-3: Inferred effect row for this function.
     * NULL until the effect-row inference pass (P19-2) runs.
     * declared_effect_row lives in Type.as.fn.effect_row (the annotated row);
     * this field carries the pass-computed row so both can coexist. */
    EffectRow     *inferred_effect_row;
    /* owned-sig TUR-W0730 (elab_ownsig.c, abort_fns): this function's slot
     * in the pass's may-perform-an-aborting-effect table, valid while
     * osig_ab_gen is that table's generation. */
    uint32_t       osig_ab_idx, osig_ab_gen;
    /* serial-receiver-effect-under-if-closure-or-leaf (shape 3): the effects
     * of the context callees of every serial-reset that hands this function
     * its continuation -- the frames a `(k v)` in it runs, whose effects
     * belong to it as the resumer.  Accumulated by effect_check_pass and
     * merged into inferred_effect_row when the body resumes a serial-cont
     * parameter itself.  serial_resume_effectful says it does, and that the
     * row is not runtime-pure: the function is then colored, and each such
     * resume runs the chain on its own continuation (CT_TAILCALL
     * serial_resume) so the frames' effects reach its handlers. */
    EffectRow     *serial_resume_row;
    bool           serial_resume_effectful;
    /* CT0: Contract pre/post-conditions — NULL if not specified */
    const struct Form *pre_cond;   /* :pre predicate form, or NULL */
    const struct Form *post_cond;  /* :post predicate form, or NULL */
    /* M4a (docs/archive/m4-typeclass-per-method-abi-plan.md): when this
     * FnDef is a typeclass-instance method (i.e. the implementation behind
     * `__inst_<Class>_<method>__…`), `owner_instance` points back at the
     * `TypeClassInstance` that owns it.  NULL for ordinary defns and for
     * standalone lifted lambdas.
     *
     * Populated by elab_definstance immediately after the FnDef is constructed
     * for each method.  Used by emit_module.c to route the spec through the
     * M4b/M4c per-instantiation emit path on non-HKT classes (HKT-class
     * instance methods keep the uniform carrier ABI per Plan M6/M7). */
    struct TypeClassInstance *owner_instance;
    /* MB1 / forall-dict-pass-multi-constraint-hkt-plan (Task 1.1): when
     * `n_dict_clone > 0` this FnDef is a *dict-clone* -- a copy of a polymorphic
     * constrained function (used as a rank-2 value) that shares the original's
     * body and trailing params but prepends one int64 dict param PER constraint
     * (each holding a dictionary pointer), in constraint order.  While its body
     * is emitted, a class-method call on a constrained type variable (one
     * carrying a `dict_arg` whose instance's class matches one of
     * `dict_clone_classes[0..n)`) dispatches through the matching dict param
     * `dict_clone_params[k]` at runtime instead of the baked representative
     * instance.  `n_dict_clone == 0` means "not a dict-clone".  The vectors are
     * parallel and length `n_dict_clone`. */
    Binding             *dict_clone_params[MAX_FN_CONSTRAINTS];
    struct TypeClass    *dict_clone_classes[MAX_FN_CONSTRAINTS];
    uint8_t              n_dict_clone;
    /* carrier-sum-option-boxes-have-no-owner (dictionary dispatch): a Route B
     * clone -- the DIRECT call to a constrained HKT generic at concrete
     * instances (elab_call.c) -- is PINNED to those instances:
     * dict_clone_pinned[k] is the instance whose dictionary singleton the one
     * call site that uses this clone passes for constraint k.  A Route B clone
     * is minted per call site, so the pin is exact, and it is what lets the
     * ownership questions (is this method's result fresh, does it retain this
     * argument) be asked of the method that RUNS, where a dict load answered
     * nothing.  NULL for the ambient clones the rank-2 / nested-mapper paths
     * mint: those run under whatever dictionary arrives and are never pinned. */
    struct TypeClassInstance *dict_clone_pinned[MAX_FN_CONSTRAINTS];
    /* ... and the by-value aggregate the pinned call site reads the clone's
     * int64 carrier back as (`(Option int)`): the readback bridge keys its
     * free on the sum type, and the clone's own signature spells `(m int)`.
     * TY_UNKNOWN (zero) when the clone is not pinned. */
    Type                 dict_clone_pinned_result;
    /* forall-dict-pass-nested-lambda-dispatch-plan (Phase 1): memoized on the
     * ORIGINAL constrained FnDef the first time it is dict-cloned.  Every clone
     * of the same original reuses these per-constraint dict param Bindings so
     * their identity + cname are STABLE across clones -- a nested mapper lambda
     * (shared across all clones) can then capture one consistently and read the
     * dict from its closure env.  `n_memo_dict == 0` means "not yet cloned". */
    Binding             *memo_dict_params[MAX_FN_CONSTRAINTS];
    uint8_t              n_memo_dict;
    /* forall-dict-pass-nested-lambda-dispatch-plan (Phase 2) +
     * forall-dict-pass-nested-mapper-general-plan (Phase 1): set on a nested
     * MAPPER lambda (lifted out of a dict-clone body) that dispatches one or
     * more typeclass methods on the dict-clone's constrained type variable(s).
     * The mapper is converted to a closure that CAPTURES one runtime dict per
     * dispatched class (`dict_env_bindings[0..n_dict_env)`); while its body is
     * emitted, a class-method call whose class matches ANY of
     * `dict_env_classes[0..n_dict_env)` dispatches through that class's captured
     * dict (an `env->dict` load) instead of the baked representative instance.
     * The two vectors are parallel; `n_dict_env == 0` means "not a
     * dict-capturing mapper". */
    struct TypeClass    *dict_env_classes[MAX_FN_CONSTRAINTS];
    Binding             *dict_env_bindings[MAX_FN_CONSTRAINTS];
    uint8_t              n_dict_env;
    /* forall-dict-pass-nested-mapper-general-plan (Phase 3): true once this
     * mapper has been through the dict-capturing conversion.  Distinct from
     * `n_dict_env > 0` because a FORWARD-ONLY intermediate mapper (it dispatches
     * nothing itself but captures a dict to forward into a nested mapper it
     * constructs) is converted yet has `n_dict_env == 0`.  The conversion mutates
     * the SHARED body once per original and must stay idempotent across every
     * clone's lowering walk, so this flag -- not `n_dict_env` -- gates re-entry. */
    bool                 dict_env_converted;
    /* The mapper's user-facing (pre-env-prepend) fn type, kept so a SECOND
     * poly-wrap referencing the same already-converted mapper can be rewritten
     * to the same EX_CLOSURE form (its value type is this, boxed). */
    Type                 dict_env_mapper_ty;
    /* forall-dict-pass-nested-lambda-dispatch-plan (Phase 2): set on the now-dead
     * poly-wrapper of a mapper that was converted to a dict-capturing closure --
     * the closure form (EX_CLOSURE) replaces the wrapper, so emitting it would
     * reference the mapper with the pre-conversion arity.  emit_fn_def skips it. */
    bool                 skip_emission;
    /* WF1/WF2 (van-laarhoven-wide-functor-carrier-plan): set on the
     * functor-wrapping closure `g : (-> A (f A))` of a van Laarhoven lens when
     * `f` is pinned to a WIDE by-value aggregate functor (a `:copy` struct /
     * flat-product ADT wider than the one-int64 carrier word).  Such a closure
     * would otherwise return its `(f A)` aggregate BY VALUE, but it crosses the
     * mode-B poly carrier and is fat-dispatched (slot 0) by the generic
     * dict-clone as an `int64_t`-returning thunk.  When set, emit gives the
     * closure the int64 carrier return type and heap-boxes the aggregate result
     * (the inverse box the lens's poly-carrier boundary already unboxes).  Set
     * unconditionally for wide functors since VBM4 (never for carrier-compatible
     * ones); the VBM3 resolve pass CLEARS it on closures whose consumer resolves
     * uniquely to a mono lens (--enable=vl-wide-mono), so those return `(f A)` by
     * value straight into the by-value mono body. */
    bool                 box_aggregate_result;
    /* lens-composition-codegen-blockers (Blocker 2c): set when this lifted
     * closure is stored as a VALUE into a typed `(fn ...)` struct/ADT field (a
     * lens `get`/`put`), so it is invoked through that field's TYPED thunk (its
     * params spelled by their real C type / by-value fatshims), NOT the uniform
     * int64 carrier.  A wide by-value ADT param of such a closure must cross BY
     * VALUE, so the B4 `b4box` boxing (emit_fns.c needs_box_load) is suppressed
     * for it -- otherwise the boxed definition disagrees with the by-value typed
     * thunk + call site and the arg is corrupted (SIGSEGV).  Closures dispatched
     * through `tur_poly_fn_t` (fmap etc.) or called directly keep b4box. */
    bool                 byval_fn_field_closure;
    /* simd plan Q7: emit_fn_def_cannot_panic's memo -- 0 not yet asked, 1 being
     * asked (a recursive call answers no), 2 cannot panic, 3 may. */
    uint8_t              cannot_panic_memo;
};

/* Phase 2: ExternC represents an (extern-c ...) declaration. */
struct ExternC {
    const Symbol  *c_name;       /* C identifier */
    Binding       *binding;     /* Turmeric binding (optional) */
    Type           return_type;
    Type          *param_types;
    uint32_t       n_params;     /* bounded only by uint32_t -- no fixed arity cap */
    bool           is_variadic;
    /* CT4: Contract pre/post-conditions on extern-c calls — NULL if not specified */
    const struct Form *pre_cond;   /* :pre predicate form, or NULL */
    const struct Form *post_cond;  /* :post predicate form, or NULL */
};

/* jit-ffi-c2mir-plan F3: the explicit C signature of a `(call-ptr ...)`
 * form -- an indirect call through a raw address (dlsym result) whose
 * signature is stated at the call site rather than carried by a binding.
 * Hangs off EX_CALL's `ptr_sig` so every existing recursive walker (which
 * already visits fn_expr + args) traverses it correctly with no new expr
 * kind.  F4: a slot may also name a by-value record (TY_ADT).
 *
 * F5 reuses the same node for the REVERSE direction.  With `is_callback`
 * set the node is `(callback-ptr f [T1 T2 -> R])`: `fn_expr` is the Turmeric
 * closure rather than a target address, `n_args` is 0, and the node's value
 * is a C function pointer that calls back into that closure.  Sharing the
 * node keeps F3's property that no walker had to learn a new kind -- the
 * closure sits exactly where the address sat, and both are just `fn_expr`. */
typedef struct CallPtrSig {
    Type      return_type;
    Type     *param_types;   /* arena-owned; n_params entries */
    uint32_t  n_params;
    bool      is_callback;   /* F5: (callback-ptr f [sig]), not (call-ptr ...) */
} CallPtrSig;

/* Phase 2: InlineC represents an inline C block. ```c ... ``` */
struct InlineC {
    StrSlice       code;         /* the raw C code (may contain __TUR_CAP_N__ / __TUR_VAL_N__) */
    Type           return_type; /* annotated : T */
    Binding      **captures;     /* captured bindings; __TUR_CAP_N__ substitutes captures[N]'s C name */
    uint8_t        n_captures;
    struct Expr  **val_exprs;    /* SS2: sub-expressions; __TUR_VAL_N__ evaluates val_exprs[N] */
    uint8_t        n_val_exprs;
    /* r7rs-programs-compile-slowly: a file-scope block elaborated in the
     * auto-loaded stdlib's window -- the library unit's in a split build. */
    bool           from_stdlib;
    /* ...or in an imported stdlib library's (Binding.is_from_implib). */
    bool           from_implib;
};

/* Phase 3: Closure represents a fn with captured environment. */
/* See Closure.emit_state. */
struct ClosureEmitState {
    /* Allocate the box with a trailing reference count and the share glue
     * (Binding.spawn_share_closure, or a capturing lambda's spawn). */
    bool spawn_shared;
    /* The box's allocation has been emitted: a spawn inside a lambda that
     * captured the box may only ask for a counted box before then. */
    bool alloc_emitted;
};

struct Closure {
    FnDef         *fn;           /* the function definition (modified with env param) */
    Binding      **captures;     /* captured bindings from enclosing scope */
    uint8_t        n_captures;
    const Symbol *env_name;     /* generated name for the env struct type */
    /* closure-drop-glue (Model R) #1b: per-capture Drop/Clone instance resolved at
     * elaboration (parallel to `captures`, entry NULL = the capture's type has no
     * such instance).  When a capture's type implements Drop, the closure drop-glue
     * releases it through capture_drop_insts[i]'s `drop` method; if it also
     * implements Clone (a refcounted owner like String), the env-fill retains it
     * through capture_clone_insts[i]'s `clone` method (retain/release balances,
     * aliasing-safe -- the rc-capture pattern generalized through typeclasses).
     * Both arrays are NULL when no capture implements Drop (the common case). */
    struct TypeClassInstance **capture_drop_insts;
    struct TypeClassInstance **capture_clone_insts;
    /* linear-value-borrowed-by-closure-outlives-its-consume: the ^linear
     * captures the body leaves unconsumed -- it only lends them to `^borrow`
     * parameters -- and those of the borrowing closures it captures.  NULL
     * when there are none (the common case). */
    Binding      **lin_borrows;
    uint8_t        n_lin_borrows;
    /* cps-native-handle-in-reset (Reduction B): set when this closure is the
     * RECEIVER of a cross-function `shift` desugared onto __Shift -- i.e. the
     * single argument of `(perform (__Shift recv))`.  Such a receiver is invoked
     * only as `(recv k)` inside the __Shift handler case (never indirect-called
     * elsewhere), and the handler bridge-wraps its DK continuation, so the CPS
     * backend may delegate its build via CT_LETRAW even when it CAPTURES scalars
     * -- unlike a general capturing closure, which is not a valid indirect callee
     * (see indirect_callee_ok).  Scoped strictly to __Shift receivers. */
    bool           is_shift_receiver;
    /* httpd-mw-recover-unblocked-but-unwritten (B): set on the THUNK closure of
     * a `catch-unwind` / `catch-panic-of`.  Such a thunk is created and dropped
     * at the catch site in the same frame, so any `^fat` handle it captured is
     * BORROWED from that frame -- which still holds it.  Releasing it in the
     * thunk env's drop glue frees a handle the enclosing closure still owns:
     * the first call through a captured handle worked and the second read freed
     * memory (`heap-use-after-free ... freed by drop_glue___env_NNNN`).  Only
     * the fat-handle release is suppressed; an rc capture still balances the
     * env-fill retain. */
    bool           fat_captures_borrowed;
    /* cps-dk-multishot-user-effects (Phase A): set when this closure is the fn
     * PAYLOAD of a resumable-payload user effect (`(perform (E g))` where E is
     * resumed through g).  The user-effect analogue of is_shift_receiver: it is
     * boxed into the one-word effect slot and applied once in the handler case
     * (`(f k)`), never indirect-called elsewhere, so the CPS backend delegates its
     * build (CT_LETRAW) even though it captures.  Its boxed env is reaped at the
     * handler case (the generalized __Shift P3.d reap). */
    bool           is_effect_payload;
    /* async-capturing-body-env-never-freed (shared env): what the emitter
     * has decided about this lambda's box.  One record per lambda, shared by
     * every copy of this struct -- the CPS mark pass clones the Closure of an
     * EX_CLOSURE (cps_mark_expr), so the copy a let's init holds is not the
     * one a capturing lambda reaches through the binding
     * (closure_fn_binding->source_fn_def->closure), and a flag kept by value
     * would be set on one and read from the other. */
    struct ClosureEmitState *emit_state;
    /* closure-stored-beyond-its-let-has-no-owner: bit i set when this env OWNS
     * capture i -- a lambda or a closure-owning struct bound right before this
     * lambda, captured by it and by nothing else, which its own `let` would
     * not free (it escapes inside this env).  The env drop glue then releases
     * it: TUR_CLOSURE_DROP for a lambda, each closure field for a struct.  The
     * capture's binding carries owned_by_capture so its own free stays off.
     * Decided at the end of elaboration (elab_fnfield_resolve_pending). */
    uint32_t       owned_capture_mask;
    /* closure-consuming-drop-capture-released-again: the body hands an
     * owning capture on -- to a consuming parameter, a constructor, its
     * result (the capture_consumes_* of elab_fn).  After a call the env no
     * longer owns it, so its glue must not run then. */
    bool           consumes_capture;
};

typedef struct LetBinding {
    Binding *binding;
    Expr    *init;
} LetBinding;

/* Phase 19: Algebraic effects */

/* Effect definition: (defeffect Name [param1 : T1, ...] : R) */
typedef struct EffectDef {
    const Symbol *name;           /* Effect name */
    const Symbol **param_names;  /* Parameter names */
    TypeKind *param_types;       /* Parameter types (TypeKind for now) */
    uint8_t n_params;
    TypeKind result_type;        /* Result type of the effect operation */
    /* Phase P19-6: Module visibility */
    bool          is_private;           /* declared with ^private */
    const Symbol *defining_module_name; /* module that declared this effect, or NULL */
    /* ET4: effect hierarchy -- NULL if no ^extends */
    const Symbol *parent_name;          /* name of parent effect (for ^extends), or NULL */
    /* stdlib-effect-rows: declared with ^capability -- a coarse capability tag. */
    bool          is_capability;
} EffectDef;

/* DV0: Dynamic var metadata entry (-Xdynamic-vars).
 * One entry per (defdynamic ...) declaration. */
typedef struct DynVarEntry {
    const Symbol *name;       /* interned symbol, e.g. "*log-level*" */
    Type          value_type; /* declared element type */
    int           index;      /* sequential ID; used as pthread_key_t index in DV2 */
    bool          is_private; /* ^private annotation */
} DynVarEntry;

/* DV1: One override pair inside a (binding [...] body) form. */
typedef struct DynBinding {
    DynVarEntry *entry;         /* which dynamic var is being overridden */
    struct Expr *override_expr; /* the new value for this scope */
} DynBinding;

/* Perform expression: (perform (EffectName arg1 arg2 ...)) */
typedef struct PerformExpr {
    const Symbol *effect_name;   /* Name of the effect to perform */
    Expr **args;                /* Arguments to the effect */
    uint8_t n_args;
    /* cps-dk-multishot-user-effects (Phase A): this effect is resumed THROUGH a fn
     * payload (its constructor has a `(fn [effect-cont] R)` param).  Set by
     * elab_perform from the effect's resumable_payload_param.  Lets the CPS/DK
     * perform-arg gate admit the boxed-fn payload atom (scoped -- a plain non-
     * resumable fn payload effect stays on the fiber path), paired with the
     * handler-case cloneable-cont wrap (keyed on the handler's CK_MULTISHOT). */
    bool resumable_payload;
} PerformExpr;

/* Handle case: (EffectName [param1 param2 ...] k) body ... */
typedef struct HandleCase {
    const Symbol *effect_name;   /* Name of the effect being handled */
    const Symbol **param_names;  /* Parameter names for the effect */
    struct Binding **param_bindings; /* Resolved bindings for params (set by elab) */
    uint8_t n_params;           /* Number of parameters */
    const Symbol *k_name;        /* Name of the continuation parameter */
    struct Binding *k_binding;   /* Resolved binding for k (set by elab) */
    /* LC0: ownership discipline for k.
     * CK_UNIQUE (default): at most one resume/discontinue (affine).
     * CK_LINEAR (^linear k): exactly one resume/discontinue required.
     * CK_MULTISHOT (^multishot k): MS1: safe multi-shot via snapshot semantics. */
    CopyKind cont_kind;
    /* cps-dk-multishot-user-effects (Phase A): this case handles a resumable-payload
     * effect (constructor has a `(fn [effect-cont] R)` param).  Set at elab; drives
     * the CPS/DK cloneable-cont wrap + boxed-payload reap.  Distinct from a bare
     * `^multishot` cont_kind (which a non-payload effect can also carry). */
    bool resumable_payload;
    Expr *body;                 /* Handler body */
} HandleCase;

/* Handle expression: (handle expr case1 case2 ...) */
typedef struct HandleExpr {
    Expr *body;                 /* The expression being handled */
    HandleCase *cases;         /* Array of handle cases */
    uint8_t n_cases;
    /* F2 (shallow handlers): true for `handle-shallow`, false for `handle` /
     * `try-with`.  A shallow handler is NOT re-installed on resume (the
     * effect-side analogue of `shift0`); the flag rides through to the CPS IR
     * (CT_HANDLE) and the interpreter, where it selects dk_handler_shallow vs
     * dk_handler / the no-reinstall re-entry.  Deep vs shallow is
     * type-transparent, so only this bit differs. */
    bool shallow;
    /* defopaque-struct-payload-fails-through-unsafe-helper: set by elab_unsafe
     * for the desugaring of `(unsafe ...)`.  The built-in Unsafe effect is a
     * pure compile-time marker that is never performed, so this handle's
     * fiber-lift never suspends and its body may be emitted directly in place
     * (preserving the body's real C type).  A dedicated flag avoids reading
     * post-lowering case data, which is not reliably populated at emit time. */
    bool is_unsafe_marker;
    /* evicted-handle-reaches-deleted-fiber-emitter: set by effect_check when
     * the body performs none of the clauses' effects (TUR-W0033 for every
     * clause).  Nothing under it suspends, so an evicted function's direct
     * emitter can emit the body in place (emit_handle_is_inert). */
    bool no_clause_reachable;
} HandleExpr;

/* Resume expression: (resume k value) */
typedef struct ResumeExpr {
    Expr *k;                   /* The continuation to resume */
    Expr *value;               /* The value to resume with */
} ResumeExpr;

/* Discontinue expression: (discontinue k exception) */
typedef struct DiscontinueExpr {
    Expr *k;                   /* The continuation to discontinue */
    Expr *exception;           /* The exception to raise */
} DiscontinueExpr;

/* Phase M0: Module system */

typedef struct {
    const Symbol *module_name;   /* module to import, e.g. "geom/vector" */
    const Symbol *alias;         /* :as alias (or NULL) */
    const Symbol **refer_syms;        /* :refer list (or NULL = none) */
    uint32_t n_refer;
    const Symbol **refer_effect_syms; /* PR5-3-D: (effect Name) entries from :refer list */
    uint32_t       n_refer_effects;
    /* Stage 3 (macro-system-direction-plan): `(import m :for-macros)` --
     * macro-time only.  The module is evaluated into the compile's
     * macro-time env so defmacro* bodies can call its functions at
     * expansion time; NO runtime import happens.  Mutually exclusive with
     * :as / :refer (a module needed in both phases is imported twice). */
    bool for_macros;
    Span span;
} ImportSpec;

typedef struct DefModule {
    const Symbol *name;          /* module name, e.g. "geom/vector" */
    /* module-imports-share-one-namespace: the file its `(defmodule ...)`
     * form is written in.  A name in another file (a macro template, a
     * spliced default method, a `load`ed file) is not this module's text. */
    uint16_t      file_id;
    const char *docstring;       /* optional docstring (or NULL) */
    const Symbol **exports;           /* exported symbols */
    uint32_t n_exports;
    const Symbol **exports_mut;       /* G3: names in (export (mut g)) -- writable outside */
    uint32_t       n_exports_mut;
    const Symbol **exported_effects;  /* PR5-3-B: effect names in (export (effect Name)) */
    uint32_t       n_exported_effects;
    /* (export-from <mod> name ...) -- names this module re-exports from
     * another. Parallel arrays: reexport_srcs[i] is the module that DEFINES
     * reexports[i]. The consumer sees the defining module's Binding directly
     * (same mangled symbol), so no forwarding wrapper is emitted. */
    const Symbol **reexports;
    const Symbol **reexport_srcs;
    uint32_t       n_reexports;
    ImportSpec *imports;         /* import specs */
    uint32_t n_imports;
    Expr **body;                 /* elaborated body expressions */
    uint32_t n_body;
    /* module-type-names-collide-across-modules: the type and constructor
     * names this module defines that another module (or the stdlib, or a
     * file outside any module) already held when it was elaborated.  Each is
     * renamed `<module>/<name>` throughout the body, so rename_to[i] is the
     * name the type really has; an importer that refers rename_from[i] gets
     * it (elab_module_type_renames). */
    const Symbol **rename_from;
    const Symbol **rename_to;
    uint32_t       n_renames;
} DefModule;

/* Phase G0: A single pattern in a match arm */
typedef struct MatchPattern {
    bool is_wildcard;           /* _ wildcard */
    bool is_var;                /* bare variable capture (not a constructor) */
    bool is_literal;            /* literal value comparison (int/bool/float/cstr) */
    CtorDef *ctor;              /* NULL for wildcard/var/literal */
    Binding **bindings;         /* arena-allocated bindings for ctor fields */
    uint32_t n_bindings;
    const Symbol *var_sym;      /* for is_var: the variable being bound */
    Binding *var_binding;       /* resolved binding for is_var */
    int union_member_idx;       /* IT4: index into union members array for type-narrowing arms;
                                 * -1 for wildcard/var arms and non-union (ADT) arms */
    /* for is_literal: the literal value to compare against */
    int8_t      lit_kind;       /* F_BOOL/F_INT/F_FLOAT/F_STR/F_NIL from forms.h */
    bool        lit_bool;
    int64_t     lit_int;
    double      lit_float;
    const char *lit_cstr;
} MatchPattern;

/* Phase G0: One arm of a match expression */
typedef struct MatchArm {
    MatchPattern pattern;
    struct Expr *body;
    struct Expr *guard;  /* Phase G4: optional when-guard; NULL if no guard */
} MatchArm;

/* Phase SEL1: one clause of a (select ...) expression */
typedef struct SelectClauseEntry {
    struct Expr     *chan;         /* channel expression (ptr<void>) */
    int              op;          /* 0=recv, 1=send */
    struct Expr     *send_val;    /* for send: value expression; NULL for recv */
    Binding         *recv_binding; /* for recv: binding allocated by elab; NULL for send */
    struct Expr     *body;        /* clause body expression */
} SelectClauseEntry;

/* GS5/CS3: named-tyvar -> concrete type binding produced during call elaboration.
 * Attached to EX_CALL so emit_module.c can drive ABI specialization without
 * re-deriving the substitution. Owned by the elab arena. */
typedef struct AbiTypeBinding {
    const char *name;
    Type        type;
} AbiTypeBinding;

#define ABI_TYPE_BINDINGS_MAX 16

struct Expr {
    ExprKind kind;
    Type     type;
    Span     span;
    /* any-struct-box-leak-per-widen (the temporary case): this expression
     * PRODUCES an `any` whose payload box nothing else owns, and it flows into
     * a call parameter that provably neither retains it nor suspends -- so the
     * box dies as soon as that call returns.  Stamped by elab at the call site
     * (the only place that knows the callee); emit_value hoists such a value
     * into a temp and the enclosing call emission drops it once the call has
     * been materialized.  Outside the union because the argument can be any
     * node kind. */
    bool     any_drop_after;
    /* RM1 (reclamation-plan), same architecture one type over: this CALL
     * produces an erased sum-carrier box nothing else owns (its callee's
     * returns_fresh_sum_box flag), and it flows into argument 0 of a pure
     * read-only accessor -- so the box dies as soon as that call returns.
     * Stamped by elab_call.c beside the any stamp; consumed at emit_value's
     * call hoist, which frees the temp (null-guarded; None IS NULL) once the
     * consuming call has been materialized. */
    bool     sum_box_drop_after;
    /* value-struct-payload-sum-monomorph-box-has-no-owner (dictionary sites):
     * the same stamp, TENTATIVE on the CONSUMER.  This fresh-producer call is
     * an argument of a class-method call whose receiver is still abstract at
     * elab, so the instance that runs -- and therefore whose
     * nonretain_sum_param_mask decides the drop -- is only known per
     * monomorph at emit.  The consumer's argument loop re-resolves the
     * dispatch (emit_reresolve_method_fndef, exactly as the freshness question
     * is re-asked) and admits this node for the drop only when THAT binding's
     * mask covers the slot; nothing is ever freed on the representative's
     * say-so.  Distinct from sum_box_drop_after so an unadmitted node stays a
     * status-quo leak, never a free. */
    bool     sum_box_drop_after_dyn;
    /* discarded-partial-application-is-silent: this node is the closure an
     * under-saturated call to a defn built (elab_partial_apply).  A statement
     * position that discards it warns, TUR-W0047 (elab_note_discarded_linear). */
    bool     from_pap;
    /* owned-containers-plan P7: this read of a deep sum place is the old
     * value a `set!` hands to a function that rebuilds it, `(set! root (ins
     * root k))`, proved free of other holders for the whole program
     * (owned_place_rebuild_finalize): the base own pass reads it as an owner,
     * so the callee frees the nodes it takes apart. */
    bool     owned_place_handoff;
    /* owned-containers-plan P5: this argument of a rebuild call may share
     * nodes with a binding read after the call -- one it was taken out of,
     * or one taken out of it (owned_rebuild_exclusive_finalize): the base own
     * pass reads it as no owner, so the callee frees nothing it is handed. */
    bool     owned_not_exclusive;
    /* owned-containers-plan P5: this rebuild call, handed a local at a
     * rebuild slot, is a value R1 let an owner take (a push of it, or of a
     * local bound to it): nothing else may still point into what it was
     * handed, or the owner frees containers a view reads
     * (elab_owned_check_rebuild_owners refuses it then). */
    bool     owned_rb_owner;
    /* owned-containers-plan P5: this call hands back a part of a deep sum
     * local its `let` walks but for that value -- `(let [t (mk 3) u (tl t)]
     * ...)` (ov_part_walk_drop): the value is its own local's alone, so the
     * base own pass reads it as an owner, and a rebuild call handed it frees
     * the nodes it takes apart. */
    bool     owned_part_owner;
    /* owned-containers-plan P5: this rebuild call over a local the scope
     * owns whole, lent straight to a reading callee, `(sum (app t (mk 2)))`,
     * is hoisted and freed after that call -- unless something read after it
     * still points into the local, which elab_owned_check_rebuild_owners
     * asks once every function is elaborated (the free is dropped then). */
    bool     owned_rb_temp;
    /* owned-containers-plan P5: this argument of a self call is a fresh
     * container its parameter lends (Binding.owned_tco_mask): a self tail
     * call's loop owns it from here. */
    bool     owned_tco_fresh;
    /* owned-param-wrapped-in-sum-other-path-leaks: this `let` is
     * elab_owned_hoist_fresh_args's binding of a call that wraps fresh
     * arguments in its optional container or carrier sum
     * (owned_wrap_param_mask): the call's value, fresh, and each argument
     * freed after it unless the value holds it. */
    bool     owned_wrap_fresh;
    /* accumulate-and-return-self-tail-call-leaks (the caller's side): a call
     * of a function that hands back a parameter or a fresh container, given
     * a FRESH container (argument owned_rarg_idx) for that parameter --
     * `(build 5 (map-new))`.  The call's value is its consumer's; the
     * argument is the caller's to free unless it IS that value.  The emitter
     * binds it to owned_rarg_bind ahead of the call and runs owned_rarg_drop
     * (its drop) after it when the value is another container. */
    uint32_t        owned_rarg_idx;
    struct Binding *owned_rarg_bind;
    struct Expr    *owned_rarg_drop;
    /* owned-result-of-local-argument-leaks: an EX_BOOL_LIT `false` that the
     * C emitter reads as "do these two locals hold different words?" -- the
     * guard of the drop of owned_same_a, a local bound to a call that hands
     * back the local owned_same_b or a fresh container.  Any other reader
     * sees `false`: no drop, a leak at worst, never a double free. */
    struct Binding *owned_same_a;
    struct Binding *owned_same_b;
    /* owned-get-or-default-local-leaks: on a fresh leaf of such an init,
     * the flag it sets (Binding.owned_ovf_flag); on an EX_BOOL_LIT guard, the
     * flag it reads.  An emitter that has not declared the flag in scope
     * emits neither: no drop, a leak at worst. */
    struct Binding *owned_ovf_set;
    struct Binding *owned_ovf_read;
    union {
        bool         b;
        int64_t      i;
        double       f;        /* Phase 1: Float literal value */
        StrSlice     s;

        struct { Binding *binding; }                                       var;
        struct { LetBinding *bindings; uint32_t n; Expr *body; }           let_;
        struct { Expr *cond; Expr *then_; Expr *else_or_null; }            if_;
        /* `tail_drop_hoist` (proper-tail-calls T4, T-D3): set by emit_fns.c's
         * tco_mark when this block's only defers are trailing drop glue whose
         * locals are dead at every exit of its tail -- the tail path then fires
         * them before each backedge / return instead of treating the whole
         * block as a non-tail position. */
        struct { Expr **items; uint32_t n; bool tail_drop_hoist; }        do_;
        /* `invariant` (loop-invariants-plan LI0): the raw `:invariant <pred>`
         * Form, kept as a Form exactly as TY_CONTRACT keeps its predicate;
         * NULL when none was written.  No visitor reads it -- the runtime
         * checks are injected as ordinary Exprs by elab_while, and the static
         * discharge works on Forms (LoopInvSite, elab_internal.h). */
        struct { Expr *cond; Expr *body; const Form *invariant; }          while_;
        /* set-bang-rc-release: `release_old` is stamped by elab_set_rc_release
         * when `target` is an rc-managed binding that owns a continuous +1 from
         * its init to its scope-exit auto-drop.  Overwriting such a binding must
         * release the value being overwritten, or every assignment leaks one rc
         * block.  Deliberately NOT set for a binding whose ownership is
         * hand-managed (moved, or explicitly dropped/consumed somewhere in the
         * body) -- there the auto-drop is suppressed too, and releasing here
         * would double-free.  See emit_set_stmt for the ordering. */
        /* hoisted_from: the value cps_ir's set_value_hoisted bound to the
         * binder `value` now names (NULL otherwise) -- what the store
         * really holds, for emit_scp_set_reap_store's freshness question. */
        struct { Binding *target; Expr *value; bool release_old;
                 const Expr *hoisted_from; }                              set_;
        struct { Binding *binding; Expr *init; }                           def_;
        struct { const BuiltinSpec *spec; Expr **args; uint32_t n; }       builtin;

        /* Phase 2 */
        struct { FnDef *fn; }                                               fn_def_;
        /* Phase 16 v2: fn_expr is non-NULL for indirect capability field calls
         * (EX_GET_FIELD callee). fn_binding is NULL in that case. */
        /* Phase H §1: dict_arg is non-NULL for typeclass method calls; holds the
         * EX_DICT node for the selected instance's dictionary singleton.
         * Full runtime dict passing is deferred; this field annotates the IR
         * so the information is available for future passes. */
        struct { Binding *fn_binding; Expr **args; uint32_t n_args;
                 struct Expr *fn_expr;
                 struct Expr *dict_arg;
                 /* panic-location-names-the-runtime-not-the-call-site: when
                  * this call was written in a macro's template (`vec-set!`
                  * expanding to `vec-set-o!`), the macro use the program
                  * wrote (elab_macro_use_site); zero otherwise.  A panic the
                  * callee raises names it (emit_call_site_span), as the
                  * node's own span would name the template. */
                 Span site;
                 /* The one call in a partial application's thunk
                  * (elab_partial_apply), which forwards the call made
                  * through the partial's value: a panic in the callee
                  * names that call through the value -- `(f i)` in a HOF --
                  * and this call's own span (where the partial was made)
                  * only when nothing set one (both engines). */
                 bool forwards_site;
                 bool is_poly_call;   /* Phase HRT1: call through rank-2 poly fn param */
                 /* Bitmasks over argument index.  64-bit: ordinary parameters
                  * are unbounded (these masks stay 0 for non-poly calls), but a
                  * single call can flag at most 64 rank-2-poly / aggregate-carrier
                  * arguments.  Always index via ARG_IDX_BIT(i) so i >= 64 yields 0
                  * rather than an undefined shift. */
                 uint64_t poly_arg_mask; /* Phase HRT3: bitmask of args that are nested poly fns.
                                          * In poly_call: bit i → pass arg by pointer (stack-alloc).
                                          * In direct call: bit i → deref int64_t arg as tur_poly_fn_t*. */
                 uint64_t poly_agg_arg_mask; /* Slice 3 (constrained-hkt-forall): in a poly-wrapper's
                                              * direct inner call, bit i → the int64 arg is a heap-box
                                              * pointer to a by-value aggregate; deref it to the param type. */
                 AbiTypeBinding *abi_bindings; /* GS5/CS3: named-tyvar substitution captured at the call site;
                                                * NULL when the call has no named-tyvar bindings. Arena-owned. */
                 uint8_t  n_abi_bindings;
                 bool is_tail_self_call; /* CF1: direct self-tail-call lowered to a goto backedge
                                          * by the emitter (set by emit_fns.c tco_mark). */
                 /* proper-tail-calls T2 (T-D2): this call sits in the enclosing
                  * function's tail position but is NOT a self call, so there is
                  * no backedge to take -- it is emitted as a genuine C tail
                  * `return f(args);` with NO per-call-site panic check, because
                  * nothing runs between the call and the return.  Set by
                  * emit_fns.c's tco_mark; mutually exclusive with
                  * `is_tail_self_call`. */
                 bool is_tail_call;
                 /* proper-tail-calls T1 (T-D1): the author wrote `^tailcall`
                  * on this call and is asking to be told, at compile time, if
                  * it does NOT become a real tail call.  Read by emit_fns.c's
                  * tailcall verifier, which reports TUR-E0716 whenever the
                  * call did not end up with `is_tail_self_call`. */
                 bool wants_tailcall;
                 /* Set once the verifier has reported on this node, so a
                  * function emitted more than once (header + implementation,
                  * or several ABI specializations) reports TUR-E0716 once. */
                 bool tailcall_diagnosed;
                 /* proper-tail-calls T5 (T-D5): 1 + the index, within the
                  * enclosing function's mutual-tail-call group, of the member
                  * this tail call targets -- lowered to a jump through the
                  * group's fused function rather than a C call.  0 when the
                  * call is not such a jump.  Set (and cleared) by emit_fns.c's
                  * tco_mark. */
                 uint8_t tail_group_idx;
                 /* SZ8: when this call is a sized-GADT constructor, `ctor` is the
                  * resolved CtorDef and `size_index` is the inferred type-level
                  * size index of the constructed value (NULL otherwise). Both
                  * are elaboration-only; size indices are erased in codegen. */
                 struct CtorDef *ctor;
                 struct SizeTerm *size_index;
                 /* gadt-length-index-not-enforced: for a GADT constructor
                  * application, the constructed value's type with its
                  * phantom index instantiated from the arguments --
                  * `(Vec (Succ Zero))` for `(VCons 7 (VNil))`, `?` where an
                  * index is unknown.  The value's TYPE stays the bare ADT;
                  * this is what sz_recover_type_form hands a claim check
                  * (gadt_index_check_call / gadt_claim_disagrees).
                  * Elaboration-only; NULL for everything else. */
                 const struct Form *gadt_form;
                 /* jit-ffi-c2mir-plan F3: non-NULL marks this call as
                  * `(call-ptr ...)` -- an indirect call through a raw
                  * address with the explicit C signature here.  fn_expr
                  * holds the pointer expression; fn_binding is NULL.  AOT
                  * codegen emits the direct cast-and-call; turi routes it
                  * through the JIT FFI thunk provider. */
                 struct CallPtrSig *ptr_sig;
                 /* constrained-generic-relay-drops-dict: a call, inside a
                  * constrained generic, to ANOTHER constrained generic whose
                  * kind-* constraints pin the caller's own variables.  While
                  * the caller is emitted as one of its dict clones (which has
                  * `dict_fwd_params` as its dict params), the call goes to the
                  * callee's dict clone `dict_fwd_clone` with those dicts
                  * prepended; everywhere else (the carrier base, concrete
                  * specs) it is the call as written.  Recorded, not rewritten,
                  * because every clone shares this body. */
                 struct Binding *dict_fwd_clone;
                 struct Binding **dict_fwd_params;
                 uint8_t dict_fwd_n; } call_;
        struct { FnDef *fn; }                                               fn_;
        struct { ExternC *ext; }                                            extern_c_;
        struct { InlineC *inline_c; }                                       inline_c_;
        /* Phase 3 */
        struct { struct Closure *closure; }                                 closure_;
        /* Phase 4 */
        struct { 
            Expr *body;              /* the defer body expression */
            /* v1 lowering: closure-style capture for defer bodies that reference
             * local variables. These are lifted into thunk functions with env structs.
             * Per effects-plan.md §6.10.1, this allows the S1/S2/S3 strategy choice
             * to be a runtime policy decision. */
            Binding **captures;       /* captured bindings from enclosing scope */
            uint8_t n_captures;
            /* proper-tail-calls T4 (T-D3): this defer is COMPILER-SYNTHESIZED
             * drop glue -- the scope-exit auto-drop of an owned local (`ref<T>`,
             * `rc<T>`, a move-only Drop opaque, or a by-value ADT's owning
             * field) -- rather than a `defer` the author wrote.  The two look
             * identical in the AST otherwise, and they have different answers
             * at a tail call: drop glue has no observable order relative to the
             * call when the value is dead there, so it may run BEFORE a
             * backedge; a written `defer` runs after the call, innermost first,
             * and hoisting it would reorder output.  Set at each synthesis site
             * in elab_forms.c; read by emit_fns.c's tail grammar. */
            bool is_drop_glue;
            /* generic-affine-local-never-dropped: non-NULL for the scope-exit
             * drop of a local typed by a generic's type variable.  The body is
             * a nil placeholder; the emitter resolves this binding's type in
             * the active specialization and runs that type's Drop method when
             * it is a move-only Drop opaque (emit_defer_body), else nothing. */
            struct Binding *spec_drop_of;
            /* owned-containers-plan P1: the scope-exit drop of a fresh Vec
             * local (elab_owned.c).  A CPS-colored function re-runs a block's
             * tail on every resume of a multi-shot continuation, so its drop
             * could run twice; cps_color_program strips these from every
             * colored body (the container leaks there, as before). */
            bool owned_container_drop;
            /* struct-temporary-with-owning-field-passed-by-value-leaks: the
             * release of a struct temporary handed to a callee that may
             * perform (elab_rc_release_fresh_operand).  Kept in a colored body
             * only when no continuation of the program resumes twice
             * (cps_program_resumes_once); stripped otherwise, as above. */
            bool resume_once_drop;
        } defer_;
        /* Phase 3/4: (return) or (return expr) - early return with defer firing */
        struct {
            Expr *value;
            /* affine-drop-handle-consumed-in-one-branch-double-frees: the
             * Drop-owning locals already handed on when control reaches this
             * `return`.  An enclosing let's scope-exit drop that is still
             * pending here must not run for them: the let appended it because
             * some OTHER path reaches its end still owning the value. */
            struct Binding **moved;
            uint32_t n_moved;
            /* The other direction: `(<Drop.drop> b)` calls this `return`
             * runs itself, after its value is computed.  A branch join hands
             * a local to the arm that still owns it; when that arm is a
             * `return` no trailing defer would ever be reached. */
            Expr **owed_drops;
            uint32_t n_owed;
            /* early-return-before-later-consume-leaks: the locals (and owned
             * parameters) of the enclosing function with a scope-exit drop
             * -- scope_drop_inst, or a `ref<T>` -- that this path still owns
             * here.  A let decides its drop only after its whole body; when
             * a LATER statement hands one on, the let appends no drop, and
             * this `return` is told to release it (elab_returns_release). */
            struct Binding **owned;
            uint32_t n_owned;
            /* owned-containers-plan P5: the container locals this `return`'s
             * value takes over from their `let` (ov_ret_hands, elab_owned.c):
             * the local's scope drop does not run on this exit
             * (drop_glue_handed_by_return), and the function's freshness reads
             * them as handed over. */
            struct Binding **owned_hands;
            uint32_t n_owned_hands;
        } return_;
        /* Phase 5 */
        struct { Expr *expr; }        ref_;    /* (ref expr) - inner expression */
        struct { Expr *expr; }        deref_;  /* (@ expr) - expression to dereference */

        /* Phase 9: rc<T> + weak<T> operations */
        struct { Expr *expr; }        rc_of_;      /* (rc/of x) - value to wrap */
        struct { Expr *expr; bool elide; } rc_clone_;  /* (rc/clone r) - rc to clone; elide=true skips rc_strong_increment */
        struct { Expr *expr; bool elide; } rc_drop_;   /* (rc/drop r) - rc to drop; elide=true skips rc_strong_decrement */
        /* Note: (@ r) for rc<T> reuses deref_ field */
        struct { Expr *expr; }        rc_ptr_;    /* (rc->ptr r) - rc to borrow ptr from */
        struct { Expr *expr; }        rc_count_;  /* (rc/strong-count r) - rc to count */
        struct { Expr *expr; }        rc_from_ref_; /* (rc/from-ref r) - ref to convert */
        struct { Expr *expr; }        ref_from_rc_; /* (ref/from-rc r) - rc to convert */
        struct { Expr *expr; }        weak_;      /* (weak r) - rc to create weak from */
        struct { Expr *expr; }        weak_pred_;   /* (weak? w) - expr to check */
        struct { Expr *expr; }        ref_pred_;    /* (ref? x) - expr to check */
        /* Phase 12: Borrow traits */
        struct { Expr *expr; }        borrow_immut_; /* (& expr) - expression to borrow immutably */
        struct { Expr *expr; }        borrow_mut_;   /* (&mut expr) - expression to borrow mutably */
        struct { Expr *ref; Expr *value; } set_deref_; /* (set! (@ r) v) - mutation through &mut T */
        /* Phase 15: Typeclasses */
        struct { TypeClass *typeclass; }                                  typeclass_def_;
        struct { TypeClassInstance *instance; }                          instance_def_;
        /* Phase R2: Panic */
        struct { Expr *payload; }        panic_;    /* (panic msg) - message to print before abort */
        struct { Expr *payload; }        panic_with_;    /* (panic-with payload) - typed payload */
        struct { Expr *thunk; }        catch_unwind_;    /* (catch-unwind thunk) - thunk to call */
        struct { TypeKind type_kind; Expr *thunk; } catch_panic_of_; /* (catch-panic-of Type thunk) */
        struct { Expr *payload; }        panic_payload_type_;   /* (panic-payload-type p) */
        struct { Expr *payload; }        panic_payload_value_;  /* (panic-payload-value p) */
        struct { Expr *payload; }        panic_payload_file_;   /* (panic-payload-file p) */
        struct { Expr *payload; }        panic_payload_line_;   /* (panic-payload-line p) */
        struct { Expr *payload; TypeKind target_type; } panic_payload_downs_; /* (panic-payload-downcast p Type) */
        /* Phase 18: Delimited continuations */
        struct { Expr *body; }         reset_;      /* (reset body) - body to run with fresh continuation */
        struct { 
            Expr *k_fn;             /* (shift k body) - k is a function (fn [v] ...) that receives the continuation */
            Expr *body;             /* body to run with captured continuation */
        } shift_;
        struct {
            Expr *k_fn;             /* (shift0 k body) - k is a function that cannot resume */
            Expr *body;             /* body to run */
        } shift0_;
        struct {
            Expr *fn;               /* (call/cc f) / (escape f) - f : cont<T> -> T */
            bool  is_escape;        /* true for (escape f): abort flavor (no re-install) */
        } callcc_;

        /* Phase B2: Cloneable continuations */
        struct { Expr *body; }         cloneable_reset_; /* (cloneable-reset body) */
        struct {
            Expr *k_fn;             /* (cloneable-shift k body) - k receives cloneable continuation */
            Expr *body;             /* body to run with captured cloneable continuation */
            /* CPS-CL1: live locals at this shift site (arena-allocated, set by cps_transform) */
            Binding   **live_captures;
            uint32_t    n_live_captures;
            /* CPS-CL3: the post-shift subtree (code that runs after this shift inside
             * the enclosing reset).  Set by cps_transform; NULL until then. */
            Expr       *cont_body;
            /* CPS-CL11: per-capture deep-clone / drop function names recorded by
             * cps_emit_capture_environment().  Each entry is parallel to
             * live_captures[i]; an entry may be NULL when no Clone method is
             * available (in which case emit.c falls back to a bitwise copy).
             * Strings live in the arena and are safe to inline into emitted C. */
            const char **capture_clone_fns;
            const char **capture_drop_fns;
        } cloneable_shift_;
        /* Phase 19: Algebraic effects */
        struct { EffectDef *def; }                   effect_def_;   /* (defeffect ...) */
        struct { PerformExpr *perform; }             perform_;     /* (perform ...) */
        struct { HandleExpr *handle; }               handle_;      /* (handle ...) */
        /* FH2-FH5: first-class handler values */
        struct { HandleExpr *handle; }               handler_lit_; /* (handler ...) -- cases, body==NULL */
        struct { Expr *handler; Expr *body; }        with_handler_;/* (with-handler hv body) */
        struct { Expr *h1; Expr *h2; }               compose_handlers_; /* (compose-handlers h1 h2) */
        struct { ResumeExpr *resume; }               resume_;      /* (resume k v) */
        struct { DiscontinueExpr *discontinue; }     discontinue_; /* (discontinue k e) */
        struct { Expr *expr; }                       cont_pred_;   /* (cont? k) */
        /* Phase T21-F: async/await */
        /* async-await-payload-is-int64-only: `payload` is the thunk's declared
         * result type.  The future handle stays `ptr<void>` (every consumer in
         * the tree passes it that way), so the type rides the NODE, and a
         * `let`/`def` that binds an `(async ..)` copies it onto the binding
         * (Binding.async_payload) for the `await` to find. */
        /* on_thread: the body captures a session / role endpoint, so it runs on
         * its own OS thread (tur_async_thread_via) rather than inline --
         * compiled-async-fiber-deadlocks-on-a-session-op. */
        struct { Expr *fn_expr; Type payload; bool on_thread; } async_; /* (async fn-expr) */
        /* `payload`: the type the awaited value is read back at (the async's
         * payload when its provenance is known, else the int64 slot's `int`). */
        struct { Expr *fut_expr; Type payload; }     await_;       /* (await fut) */
        /* Phase SEL1: fair multi-channel select */
        struct {
            SelectClauseEntry *clauses;   /* arena-allocated array */
            uint32_t           n_clauses;
            int                has_default;   /* 1 if :default arm present */
            struct Expr       *default_body;  /* :default body; NULL if none */
        } select_;                                                  /* (select ...) */
        /* Phase 20: Software Transactional Memory */
        struct { Expr **body; uint32_t n_body; }      stm_;         /* (stm expr1 expr2 ...) */
        struct { Expr *stm_expr; }                   atomically_;  /* (atomically stm-expr) */
        struct { Span dummy; }                       retry_;       /* (retry) - no fields, dummy for GNU */
        struct { Expr *cond; }                       check_;       /* (check cond) */
        struct { Expr *stm1; Expr *stm2; }           or_else_;     /* (or-else stm1 stm2) */
        struct { Expr *init; }                       tvar_new_;    /* (TVar::new init) */
        struct { Expr *tvar; }                       tvar_read_;   /* (TVar::read tvar) */
        struct { Expr *tvar; Expr *value; }           tvar_write_;  /* (TVar::write tvar value) */
        struct { Expr *tvar; Expr *fn; }              tvar_modify_; /* (TVar::modify tvar fn) */
        struct { Expr *tvar; Expr *new_val; }         tvar_swap_;   /* (TVar::swap tvar new) */
        struct { Expr *tvar; Expr *old_val; Expr *new_val; } tvar_cas_; /* (TVar::cas tvar old new) */
        /* Phase N: numeric cast */
        struct { Expr *expr; TypeKind target_kind; } cast_;        /* (as T e) */
        /* `retain` is meaningful only when one side is an owning kind (rc/weak/
         * ref): true means crossing the carrier hands out a NEW strong
         * reference (a collection taking ownership of a pushed element, or a
         * read handing the caller its own count), false means the existing
         * reference merely moves (a borrow, or a pop transferring the slot's
         * count out).  See docs/archive/history/collections-cannot-hold-rc-values.md. */
        struct { Expr *expr; TypeKind source_kind; TypeKind target_kind; bool retain; } reinterpret_;
        /* Phase H §1: dictionary passing */
        struct {
            TypeClassInstance *instance;
            char dict_name[128];  /* "dict_<Class>_<type>" singleton name */
            char method_name[64]; /* sanitized method field name; '\0' = address-only mode */
            /* van-laarhoven-lens-composition: an AMBIENT dict value -- the dict for
             * the ENCLOSING constrained rank-2 fn's own constraint, forwarded into
             * a nested constrained rank-2 call at the same abstract functor.  When
             * emitted inside a dict-clone body it lowers to the clone's dict
             * PARAMETER (ctx->dict_dispatch_param_cname); otherwise it falls back to
             * `instance`'s singleton (the plain carrier-base form). */
            bool is_ambient;
        } dict_; /* (dict Instance) */

        /* Phase 11: Struct operations */
        struct { Expr **field_values; uint32_t n_fields; } make_struct_; /* (make-struct Name v1...) */
        struct { Expr *struct_expr; uint32_t field_idx;
                 /* CONV-S0/S4: the receiver is a single-variant record ADT;
                  * adt_def/adt_ctor carry the sole variant and codegen reads
                  * `((tur_adt_X *)v)->as.Ctor._<idx>`. */
                 const struct AdtDef *adt_def; const struct CtorDef *adt_ctor;
                 /* affine-field-moved-out-twice-accepted: the read of a
                  * move-only opaque field off a local moved the local
                  * (moved_owner); a `^borrow` argument undoes that, back to
                  * owner_was_moved / owner_moved_at. */
                 struct Binding *moved_owner; bool owner_was_moved;
                 Span owner_moved_at;
               } get_field_; /* (.field s) - field read */
        /* Phase DS3: (set! (.field s) v) - field write.  receiver_is_rc is true
         * when the receiver expression is rc<ADT> (auto-deref); codegen casts
         * through the rc-block's value pointer.
         * CONV-S1 seam 4: the receiver is a single-variant record ADT;
         * adt_def/adt_ctor drive the ADT member path. */
        struct { Expr *receiver; Expr *value; uint32_t field_idx; bool receiver_is_rc; const struct AdtDef *adt_def; const struct CtorDef *adt_ctor;
                  /* aggregate-mut-captured-by-lambda-copied-compiled: the
                   * write of a `^mut` cell's alias (elab_set); the cell owns
                   * a wide value's box, so the write frees the one it
                   * replaces. */
                  bool mut_cell_write; } set_field_;

        struct { Expr **items; uint32_t n; }                               program;

        /* Phase X3: Set literal */
        struct { Expr **items; uint32_t n; }                               set_lit_;

        /* Phase M0: Module system */
        struct { struct DefModule *mod; }                                   defmodule_;
        /* Phase 21: Serializable continuations */
        struct { Expr *body; }         serial_reset_; /* (serial-reset body) */
        struct {
            Expr *k_fn;   /* function receiving the serial continuation */
            Expr *body;   /* body expression */
        } serial_shift_;
        /* Phase HRT1: Higher-ranked types */
        struct {
            struct Expr    *inner;           /* the fn/closure being wrapped */
            struct Binding *wrapper_binding; /* the __poly_N wrapper thunk binding */
            /* turi-dict-passing-plan: when the wrapped fn is CONSTRAINED and
             * was dict-cloned for this rank-2 crossing, the clone's global
             * binding.  The interpreter evaluates the poly value to the CLONE
             * (whose leading dict params the elaborated call site supplies)
             * instead of the original -- the tree-walking analogue of the
             * wrapper targeting the clone on the compiled path.  NULL for
             * unconstrained wraps. */
            struct Binding *dict_clone_binding;
            /* Phase CCL: true when inner is a fat closure (void*) rather than a
             * named function.  The emitter packs it into tur_poly_fn_t at the
             * call site instead of emitting a (tur_poly_fn_t){ NULL, wrapper }. */
            bool            is_closure;
            /* Slice 3 (constrained-hkt-forall): true when the sink is a FORALL
             * carrier (rank-2 poly param), so a by-value aggregate result must be
             * heap-boxed by a carrier-spill shim to ride the uniform int64
             * carrier.  False for a typed `:fn` carrier / monad continuation,
             * which the concrete-cast call site consumes by value (no spill). */
            bool            boxes_aggregate;
            /* erased-float-carrier (float32 residue of erased-generic-field-
             * read): the sink is a typeclass-method `:fn` param whose DECLARED
             * signature is erased at these positions (`g : (fn [a] b)` --
             * the instance body invokes it through the int64 carrier cast,
             * `((int64_t (*)(void*, int64_t))g.fn)`), so a float-class value
             * the wrapper carries natively there must cross as its BITS in an
             * int64 (tur_sc_bits_f32 / _f64) rather than in xmm0.  Bit i =
             * declared arg i is a tyvar; the result flag likewise.  A typed
             * `:fn` / `^fat` sink leaves both clear and keeps the native
             * thunk. */
            uint64_t        carrier_erased_arg_mask;
            bool            carrier_erased_result;
            /* fnsan-poly-carrier-named-wrapper: the declared result is an
             * application headed by a type variable -- the `(m b)` of a
             * Monad `bind` continuation -- which the carrier base reads as a
             * word as well.  Separate from carrier_erased_result, whose
             * readers (the float shims) only ever see a bare variable. */
            bool            carrier_erased_result_hkt;
            /* owned-containers-plan P6 (the parameter box): the argument of
             * a `^own` (consumed) `(fn ...)` parameter.  The callee's box
             * then owns the env (poly_to_fat_.owns_env), so the env must be
             * one TUR_CLOSURE_DROP can take: a bare function pointer is
             * boxed first rather than carried in the env slot as is. */
            bool            own_slot;
        } poly_wrap_;
        struct {
            struct Expr *inner;
            /* The raw ascribed type Form, retained so a `(:: e (SizedBuf
             * (Static 4)))` ascription is a recoverable size claim
             * (sz_recover_type_form).  NULL for internally-built ascriptions. */
            const struct Form *type_form;
        } ascribe_; /* (:: expr type) — type erased at codegen */
        /* A#1: fat-closure auto-shim.  inner is a bare (non-capturing) fn value;
         * the emitter generates an env-ignoring wrapper thunk and a heap fat
         * struct { thunk, orig_fn_ptr } so a ^fat consumer can fat-call it. */
        /* `static_ok` OPTS IN to the file-scope { shim, orig } box the emitter
         * can use when `inner` is a global fn (fn-value-fat-normalization).
         * Default off, deliberately: the box is then shared between sites and
         * lives forever, which is only sound at a sink that never DROPS its
         * argument.  A `^fat` sink may (tests/fixtures/closure-drop-glue-
         * fatshim calls TUR_CLOSURE_DROP on one), and an owning struct
         * fn-field does at scope exit; the no-op drop glue keeps both correct,
         * but GCC cannot see that through the inlined tur_closure_drop and
         * reports `'free' called on unallocated object`.  Only the normalized
         * NOMINAL param slot sets this -- nothing drops a box handed to one,
         * which is exactly why that slot leaked a box per call. */
        /* stack_ok: the sink was PROVEN non-retaining (inferred mask or a
         * declared ^borrow), so the { shim, orig } box is dead when the call
         * returns and may live on the stack.  static_ok alone also covers a
         * normalized nominal param, which never drops but MAY store the
         * value -- fine for an immortal static box, not for a stack one. */
        /* erased_result (hkt-generic-forwarded-bind-continuation-segfaults):
         * the sink's declared fn type returns an HKT-erased `(M b)`, so every
         * consumer of this box calls slot 0 through the erased int64 cast and
         * reads the result as a carrier; a by-value aggregate result must be
         * boxed by the slot-0 shim (ensure_boxres_fatshim). */
        /* inner_is_fat: `inner` is already a fat closure handle (a capturing
         * closure); the node wraps it in a { boxres shim, inner } box instead
         * of shimming a bare fn pointer.  Only set together with
         * erased_result. */
        /* `sink_fn_type`: the declared fn type of the `^fat` slot the box is
         * headed for, when it is fully concrete (no type variable): its call
         * sites cast slot 0 at exactly those types, so the box's shim must be
         * spelled the same way (fnsan-concrete-sink-bare-fn).  NULL when not
         * known or erased somewhere. */
        /* nil_result_word: with inner_is_fat, the closure returns nil and the
         * sink's declared result is a bare type variable: every consumer of
         * the slot calls it through the erased `int64_t (*)(void *...)` cast,
         * so the wrapper's shim calls the closure and answers the zero word
         * (ensure_nilres_fatshim).  Calling the `void` thunk through that cast
         * was a -fsanitize=function trap and reads rax garbage. */
        /* word_params (fnsan-fat-closure-at-tyvar-sink): with inner_is_fat,
         * the sink's declared fn type has a type variable in a parameter
         * position.  A callee that reads it erased -- an inline-C body such as
         * `vec-eq?`, or a carrier base -- calls slot 0 with WORDS there, while
         * the closure's thunk takes its own types (`double` for `(fn [a :
         * float ...])`).  When the call's selected callee does read words and
         * the spellings differ, the emitter wraps the closure in a { adapter,
         * handle } box whose adapter converts each word (a float by its bits);
         * otherwise the handle passes through unchanged. */
        /* opaque_static (fn-value-at-tyvar-slot-static-box): with static_ok,
         * hand the static box out through TUR_OPAQUE_PTR.  A type-variable
         * slot may pass the box on to a dropping sink (a struct fn-field's
         * drop glue); once the callee is inlined gcc sees the static address
         * reach tur_closure_drop's free() branch -- never taken, the header is
         * the no-op keep glue -- and reports -Wfree-nonheap-object. */
        struct { struct Expr *inner; bool static_ok; bool stack_ok; bool erased_result; bool inner_is_fat;
                 bool opaque_static;
                 bool nil_result_word; bool word_params;
                 const struct Type *sink_fn_type; } fn_to_fat_;
        /* SC7: convert a tur_poly_fn_t {env,fn} (a typeclass-method closure
         * param) into a single-int64 fat-closure handle so a ^fat consumer can
         * fat-call it.  inner is the tur_poly_fn_t value; the emitter heap-boxes
         * { __tur_poly_to_fat1, fn, env } and yields the box pointer. */
        /* poly-to-fat-typed-shim-plan: sink_fn_type is the ^fat consumer's
         * declared fn signature for this argument slot (a TY_FN), threaded from
         * elaboration so the emitter can pick a typed slot-0 shim whose ABI
         * matches the typed-thunk cast the sink will apply.  NULL for the int64
         * carrier case (keeps __tur_poly_to_fat1). */
        /* poly-to-fat-box-leaks-per-call: stack_ok, with the same meaning as
         * fn_to_fat_.stack_ok -- the ^fat sink was PROVEN non-retaining
         * (inferred mask or a declared ^borrow), so the { shim, fn, env } box
         * is dead when the call returns and lives on the stack.  Only the
         * argument-position conversion sets it; a tail-leaf or join
         * conversion hands the box out and keeps the heap. */
        /* closure-stored-beyond-its-let-has-no-owner: field_sink, the box
         * is a constructor's boxed closure-field argument in a function that
         * returns such a struct (elab_stamp_fnfield_freshness marks it).  Its
         * header then NAMES it a re-pack box, so a caller that handed the
         * function a fresh lambda can give the env to it
         * (__tur_polybox_adopt).  Only a STORED fn value is so marked: one
         * that carries an effect is refused there, so the CPS fat dispatch,
         * which probes slot 1 of a NULL-headered box, never needs to
         * recognise this header. */
        /* owned-containers-plan P6 (the parameter box): owns_env, the box
         * minted where a consumed `(fn ...)` parameter is moved -- handed to
         * a `^own` slot or stored into a place.  Its header then drops the
         * env with the box (__tur_polybox_drop_env): the caller gave the
         * closure up, and the parameter is not used again. */
        struct { struct Expr *inner; const struct Type *sink_fn_type;
                 bool stack_ok; bool field_sink; bool owns_env; } poly_to_fat_;
        /* EX_BYVAL_CLONE: the shared view being copied. */
        struct { struct Expr *expr; } byval_clone_;
        /* Phase HRT2: Existential types.
         * Phase EX1c: optional resolved constraint witnesses (one per constraint
         * in the target existential type).  NULL when the target has no
         * constraints. */
        struct {
            struct Expr           *value;     /* the value being packed */
            TypeClassInstance    **witnesses; /* arena-allocated; length n_witnesses */
            uint8_t                n_witnesses;
        } exists_pack_;
        struct {
            struct Expr    *packed;      /* the packed existential expression */
            struct Binding *var_binding; /* binding for v (the unboxed inner value) */
            struct Expr    *body;        /* the open body expression */
        } exists_open_;
        /* Existential-open method dispatch: a `(.m v ...)` call whose receiver
         * `v` was bound by an `open` over a constraint-carrying existential.
         * The receiver type is erased to the int64 carrier, so the call cannot
         * pick a static instance; instead it reads the per-constraint witness
         * vtable bundled in the existential record (located via open_binding)
         * and calls the method pointer at method_idx through the carrier ABI. */
        struct {
            struct Binding   *open_binding; /* the `v` binding of the enclosing open */
            const TypeClass  *typeclass;    /* the constraint class being dispatched */
            uint8_t           witness_idx;  /* index into the record's witnesses[] */
            uint8_t           method_idx;   /* index of the method within the class */
            struct Expr     **args;         /* call args; args[0] is the receiver `v` */
            uint32_t          n_args;
        } exists_dispatch_;
        /* Phase G0: ADT definition -- `defdata` and `defgadt` alike
         * (adt-gadt-unification: one node, one elaborator). */
        struct {
            AdtDef  *def;      /* the ADT being defined */
            Binding *binding;  /* global binding for the ADT type */
        } defdata_;
        /* Phase G0: match expression */
        struct {
            struct Expr *scrutinee;
            MatchArm    *arms;      /* arena-allocated array */
            uint32_t     n_arms;
            /* `(match ^non-exhaustive ...)`: a value no arm names falls out
             * of the match instead of being refused, so the match does not
             * leave even when every arm does (elab_tail_leaves). */
            bool         non_exhaustive;
        } match_;
        /* IT4: Tagged union injection — wraps a member value into tur_tagged_t */
        struct {
            int64_t     tag_idx;  /* member index (for TY_UNION) or TypeKind (for TY_ANY) */
            struct Expr *value;   /* the value being injected */
            /* any-struct-box-leak-per-widen: this widen is a call ARGUMENT whose
             * callee provably neither retains the `any` nor suspends, so the
             * by-value payload can live in a caller-frame temporary instead of a
             * malloc'd box nothing ever frees.  Set by elab at the call site
             * (which is the only place that knows the callee); the emitter
             * consults it only on the by-value-ADT branch, the one that boxes. */
            bool        frame_box;
        } union_inject_;
        /* IT4 gradual typing */
        struct { struct Expr *value; } any_type_of_;   /* (type-of x) — x must be TY_ANY */
        /* TY3: (is? x T) — runtime type test; emits TUR_GETTAG(x) == test_tag. */
        /* type-of-cast-kind-granularity: `test_type` carries the NAMED target
         * (a struct/ADT) so emit can allocate the same per-monomorph box id the
         * inject site does; `test_tag` remains the TypeKind for primitives and
         * as the fallback when no named type was resolved. */
        struct { struct Expr *value; int64_t test_tag; Type test_type; } any_is_;
        /* saffron-lang-plan S3: the operator NAME is kept rather than a
         * resolved BuiltinSpec -- resolution is exactly what is deferred to
         * runtime.  The interpreter looks the spec up from the evaluated first
         * argument's tag and hands it to the same eval_builtin every static
         * call uses, which is why its arm is thin. */
        struct { const Symbol *op; struct Expr **args; uint32_t n_args; } dyn_op_;
        /* saffron-lang-plan S4: callee plus arguments; arity is checked when it
         * runs, against the closure that actually arrived. */
        struct { struct Expr *fn; struct Expr **args; uint32_t n_args;
                 /* proper-tail-calls T6 (T-D6): `^tailcall` on a dynamic call,
                  * and the once-only report flag -- the EX_CALL pair's twins. */
                 bool wants_tailcall; bool tailcall_diagnosed; } dyn_call_;
        /* saffron-lang-plan S4: receiver plus the field NAME, resolved against
         * the runtime value's constructor when it runs. */
        struct { struct Expr *obj; const Symbol *field; } dyn_field_;
        /* saffron-lang-plan S9 (D8 piece 4): a typeclass method call whose
         * receiver is an `any`.  The CLASS and the method SLOT are static -- the
         * elaborator resolved both by name -- and only the instance is deferred,
         * which is what separates this from EX_DYN_FIELD (where the name itself
         * is unresolved).  Lowered to a `__tur_inst_find(class, TUR_GETTAG(obj))`
         * and a call through the dict's slot. */
        struct {
            struct Expr     *obj;
            struct TypeClass *tc;
            uint8_t          method_idx;
            struct Expr    **args;      /* the arguments AFTER the receiver */
            uint32_t         n_args;
        } dyn_method_;
        /* TY2.3: (cast x T) — checked downcast; panics on tag mismatch. */
        struct {
            struct Expr *value;
            TypeKind     target_kind;
            /* r7rs-type-errors-are-uncatchable-panics: a cast in `#lang r7rs`
             * source fails by RAISING an R7RS error object -- "<who>: not
             * <want>", the value its irritant -- which `guard` can catch.
             * `who` is the procedure the value was passed to (NULL when there
             * is none, e.g. a cast the prelude writes), `want` the target in
             * Scheme's words ("a pair").  Both back ends reach the prelude's
             * `r7rs-type-error__`; a program without one still panics. */
            bool         scheme_raise;
            const char  *scheme_who;
            const char  *scheme_want;
        } any_cast_;
        /* DV0: Dynamic var declaration */
        struct {
            DynVarEntry        *entry;      /* the registered dynvar (name, value_type, index) */
            struct Expr        *root_expr;  /* elaborated root value expression */
        } defdynamic_;
        /* DV1: Read the current value of a dynamic var */
        struct {
            DynVarEntry        *entry;      /* which dynamic var to read */
        } dynvar_read_;
        /* DV1: (binding [*v* expr ...] body) -- push override frames, run body, pop */
        struct {
            DynBinding         *pairs;      /* override pairs (var + override expr) */
            uint32_t            n_pairs;
            struct Expr        *body;       /* body evaluated with overrides active */
        } dynvar_binding_;
        /* DV1: (set! *name* expr) on a dynamic var -- mutate top binding frame */
        struct {
            DynVarEntry        *entry;      /* which dynamic var to mutate */
            struct Expr        *value;      /* new value */
        } dynvar_set_;
        /* GF1: Generator expression */
        struct {
            GenDef             *def;        /* generator definition */
        } gen_;
        /* GF1: Yield expression -- inside a gen body */
        struct {
            struct Expr        *value;      /* value being yielded */
            uint32_t            yield_id;   /* 1-based yield point index */
        } yield_;
        /* GF1: Advance a generator -- returns ptr<void> (option) */
        struct {
            struct Expr        *gen_expr;   /* the generator value */
            GenDef             *def;        /* generator definition */
        } gen_next_;
        /* GF1: Check if a generator is exhausted */
        struct {
            struct Expr        *gen_expr;   /* the generator value */
        } gen_done_;
        /* generator-yield-payload-is-int64-only: read the yielded value out of
         * a gen-next result.  `elem` is the generator's element kind, found
         * through the `(gen-next g)` this consumes or the let binding holding
         * one (Binding.gen_elem_kind); TY_INT when the provenance is opaque,
         * which is the stdlib reader's old behaviour. */
        struct {
            struct Expr        *ptr_expr;   /* the gen-next result (ptr<void>) */
            TypeKind            elem;       /* element kind the slot is read at */
        } gen_unwrap_;
        /* AR8: variadic rest-list construction */
        struct {
            struct Expr **items;   /* the surplus args to pack into a cons list */
            uint32_t     n;        /* number of items */
            TypeKind     item_kind; /* element type (determines cast in emitter) */
        } cons_list_;
        /* SYM0: runtime symbol literal -- carries the interned compile-time Symbol */
        struct {
            const Symbol *sym;     /* interned name (e.g. "foo" for :foo) */
        } sym_lit_;
        /* CPS2: explicit continuation application — used in CPS-lowered functions.
         * Represents applying continuation `k` to a result value: `k(v)`.
         * `cont` is the continuation expression (type TY_CONT); `value` is the
         * argument passed to it. */
        struct {
            struct Expr *cont;     /* the continuation to apply */
            struct Expr *value;    /* the value to pass to the continuation */
        } cps_cont_app_;
    } as;
};

Expr *expr_new(Arena *a, ExprKind k, Type t, Span span);

void  expr_print(Buf *b, const Expr *e);   /* debug only */

/* Write what a diagnostic should call the function bound by `b`, as a noun
 * phrase: "function 'boom'" for a function someone named, the binding's
 * diag_label ("anonymous function in 'dfs-or'") for one the elaborator named,
 * and "anonymous function" when there is no binding at all.  Returns `buf`.
 * Every diagnostic that names a function should go through this rather than
 * print `b->name->name`, which for a synthesized binding is a gensym. */
const char *binding_fn_describe(const Binding *b, char *buf, size_t cap);

/* Map a well-known stdlib helper name (e.g. "float->int") to the stdlib file
 * that defines it (e.g. "stdlib/math.tur"), or NULL when there is no hint.
 * The compiled path uses this to suggest the exact `(load ...)` line on an
 * unknown call head (elab_call.c UCH1); the interpreter reuses it to emit the
 * same hint when a deferred runtime-dispatch head turns out to be unbound. */
const char *tur_stdlib_load_hint(const char *name);

/* True when `name` is dispatched unconditionally as a special form in call-head
 * position, so a `defn`/`defmacro` of that name is unreachable by its bare
 * name.  Drives TUR-W0042; see the table in elab_call.c for the membership
 * rule (deliberately-shadowable and arity-gated forms are excluded). */
bool tur_name_is_reserved_special_form(const char *name);

/* RM1: does this EX_CALL mint a fresh Option/Result box the caller owns?  A
 * ctor, a callee flagged returns_fresh_sum_box, or a callee whose freshness
 * rides its continuation parameters (fresh_sum_via_param_mask) with every such
 * argument a fresh producer -- a closure literal whose body is fresh, or a
 * defn so flagged.  Defined in elab_fns.c; shared with the emitter. */
bool call_returns_fresh_sum_box(const Expr *call);
/* cps-match-sum-payload-box-not-freed: ... or one a multi-shot resume may hand
 * out again (Binding.returns_fresh_sum_box_reaped), for a reap-once owner. */
bool call_returns_fresh_sum_box_reaped(const Expr *call);
/* carrier-sum-option-boxes-have-no-owner (dictionary dispatch): the instance
 * method FnDef a dict-dispatched `call` runs inside PINNED dict clone `clone`
 * (FnDef.dict_clone_pinned), or NULL -- not a pinned clone, not one of its
 * constraints' classes, or no such method. */
struct FnDef *dict_clone_pinned_method_fndef(const struct FnDef *clone,
                                             const Expr *call);
/* The pinned clone whose body the freshness walk is currently asked about, so
 * a dict-dispatched call inside it (and inside its continuation lambdas) is
 * answered by the pinned method rather than "not static, not fresh".  Returns
 * the previous value; callers restore it.  NULL clears. */
const struct FnDef *elab_fresh_pin_clone_set(const struct FnDef *clone);
/* The same question with the callee supplied by the caller -- the emitter's
 * per-spec re-resolution of a dictionary dispatch hands in the instance
 * method that actually runs. */
bool call_returns_fresh_sum_box_as(const Expr *call, const Binding *fb);
/* await-of-boxed-sum-payload-inner-box-leaks: is `aw` an `(await (async
 * THUNK))` whose thunk mints the sum it returns, so the awaited value's boxes
 * have no other holder?  Defined in elab_fns.c. */
bool await_returns_fresh_sum_box(const Expr *aw);

/* Is this call's callee the function its fn_binding names?  An ordinary call,
 * yes.  A typeclass dispatch (dict_arg set) carries the RESOLVED instance
 * method as fn_binding, but inside a constrained generic the receiver is the
 * constrained type variable and the call goes through the dictionary
 * parameter at emit -- fn_binding is then only a representative, and its
 * masks / freshness say nothing about the instance that actually runs.
 * Static exactly when the receiver's type head is a concrete nominal type or
 * a scalar.  Defined in elab_fns.c. */
bool call_dispatch_is_static(const Expr *call);

/* Emit TUR-W0042 at `span` when `name` collides with a reserved special form.
 * `form_kind` names the definition form in the message ("defn", "defmacro"). */
void tur_warn_if_shadows_special_form(const Symbol *name, Span span,
                                      const char *form_kind);

/* Map a legacy "store pointers as :int and hand-roll allocation" form that was
 * never a Turmeric language operator (`sizeof`, `float64*`/`float32*` raw-pointer
 * indexing, `declare`) to a one-line migration pointer, or NULL when the name is
 * not one of them.  Such a name surfaces as a bare "unknown function or operator"
 * call head with no path forward; the hint says what to use instead.  See
 * docs/guides/structs-guide.md (legacy pointer/struct migration). */
const char *tur_legacy_form_hint(const char *name);

/* compiled-args-not-evaluated-left-to-right: true when `e`'s value is read
 * from mutable state -- a `^mut` binding (global or local), a field, a
 * dereference, a dynamic var -- directly or through a pure builtin, cast,
 * ascription or `if` over such reads.  Such an operand must be read where it
 * is evaluated: a later operand's call or assignment can change it.  A
 * literal or an immutable binding cannot change, so it is false there.  Used
 * by the emitter's argument spill (emit_arg_value) and by the elaborator's
 * operand hoist (elab_hoist_control_operands). */
bool expr_reads_mutable(const Expr *e);
/* The value kinds that spill sets copy into a temp: scalars, whose copy is
 * just a read.  An aggregate is left alone (its copy is an ownership
 * question). */
bool type_kind_is_order_spillable(TypeKind k);

#endif
