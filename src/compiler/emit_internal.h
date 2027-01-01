#ifndef TUR_EMIT_INTERNAL_H
#define TUR_EMIT_INTERNAL_H

/* Shared internals for the emit_*.c translation units (emit_core, emit_expr,
 * emit_stmt, emit_fns, emit_module). This header is not installed; the public
 * codegen API lives in emit.h. */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emit.h"

/* D3 (compiled-catch-unwind-stackless-plan): max int params a stackless
 * self-recursive catch-unwind function may carry (the tur_cont saved[] width).
 * >5 positional params is already a code smell (MAX_FN_ARITY is 64), so 8 is a
 * generous cap; functions above it fall back to the normal lowering. */
#define TUR_SC_MAXP 8

/* G3 (compiled-catch-unwind-general-lowering): the general segment splitter
 * saves every live scalar local (params + hoisted let-vars + suspension result
 * temps) at each descend, so its tur_cont saved[] is wider than the scaffold's
 * per-param cap.  A function whose live-scalar count exceeds this falls back to
 * the scaffold / normal lowering. */
#define TUR_SC_MAXN 32

#include "arena.h"
#include "builtins.h"
#include "cps.h"
#include "diag.h"
#include "rc.h"
#include "rc_elision.h"
#include "types.h"
#include "emit_split.h"

/* Phase R5: Global panic strategy flag (set by the driver for --panic-abort) */
extern bool g_panic_abort;
/* r7rs-programs-compile-slowly: which unit of a split build this emission
 * writes (emit_split.h); EMIT_SPLIT_NONE for every ordinary emission. */
extern EmitSplitMode g_emit_split;
/* Is this binding a definition a library unit of a split build owns -- one
 * of the auto-loaded stdlib files' (the library unit) or of a library the
 * program imported from the stdlib (the imported-library unit) -- with
 * external linkage: defined in this unit, or in an earlier one that this unit
 * declares it from?  False outside a split. */
bool emit_split_lib_owns(const Binding *b);
/* ...and is this unit the one that DEFINES it? */
bool emit_split_defines(const Binding *b);
/* Does this split build have an imported-library unit (emit_split_set_imp)? */
bool emit_split_has_imp(void);
/* The unit a binding's definition belongs to: EMIT_SPLIT_LIB, EMIT_SPLIT_IMP
 * or EMIT_SPLIT_CLIENT (the program's). */
EmitSplitMode emit_split_binding_home(const Binding *b);
/* Decline the split for this program: the build falls back to one unit.
 * `why` is a string literal, kept for TUR_SHOW_CC-style diagnostics. */
void emit_split_refuse(const char *why);

/* Phase R6: Result/panic linting flags (set by the driver) */
extern bool g_warn_unused_result;
extern bool g_lint_panic;
/* Phase C2: --no-contracts (controls the TUR_CONTRACTS_ENABLED preamble define) */
extern bool g_no_contracts;
/* Debugger Phase 4: --debug emits `#line N "file.tur"` source-map directives. */
extern bool g_emit_debug_lines;
/* CPS3: selective CPS lowering path */
extern bool g_cps_path;
/* Phase P3: HAMT lowering - track if HAMT is needed */
extern bool g_needs_hamt;
/* stdlib/re.tur: track if any inline-C body references <regex.h>. */
extern bool g_needs_regex_h;

/* inline-c-function-scope-include-guards fix: deduped #include set lifted
 * from inline-C bodies. See globals.c and emit_core.c. */
extern char    **g_hoisted_includes;
extern uint32_t  g_n_hoisted_includes;
extern uint32_t  g_cap_hoisted_includes;
extern bool     *g_hoisted_stdlib;
extern bool      g_hoist_origin_stdlib;
extern bool     *g_hoisted_implib;
extern bool      g_hoist_origin_implib;

/* Marker appended to a hoisted `#include` whose author wrote a
 * `tur:optional` comment on the line -- a header that is EXPECTED to be
 * absent on some target (a per-platform alternative such as <direct.h> on
 * POSIX).  Such an include skips silently; every other missing angle header
 * announces itself.  See tur_emit_hoisted_include. */
#define TUR_HOIST_OPTIONAL_TAG " /* tur:optional */"

/* Append `n` bytes of `line` (the full `#include ...` directive without a
 * trailing newline) to the deduped global set. */
void   tur_hoist_include_add(const char *line, size_t n);

/* As tur_hoist_include_add, but records whether the author marked the include
 * `tur:optional`.  Dedup is by the directive itself, and an optional marking
 * from any site wins (one deliberate per-platform use makes the header
 * optional everywhere in the TU). */
void   tur_hoist_include_add_ex(const char *line, size_t n, bool optional);

/* Emit one hoisted `#include` line; angle (system) headers are wrapped in
 * `#if __has_include(...)` so a platform-missing header is skipped rather than
 * hard-failing the build.  An unmarked header that is missing emits a
 * `#pragma message` naming it, so the skip is never silent.  Quoted (project)
 * headers are emitted bare. */
void   tur_emit_hoisted_include(Buf *out, const char *line);

/* Scan `body` (length `len`) for leading blank/comment/`#include` lines,
 * append each `#include` to the global set, and return the byte count
 * consumed at the start of `body`. The caller should `memmove` to drop the
 * consumed prefix. */
size_t tur_hoist_top_includes_scan(const char *body, size_t len);
/* emit-value-dispatch-unbounded-recursion: the emitter's expression walk is
 * plain structural recursion and is bounded by a depth counter kept in
 * emit_expr.c.  Reset at the start of each program; if the bound was hit, a
 * TUR-E0712 has been reported and emit_program must fail rather than hand back
 * a TU whose over-deep expressions were replaced by `0`. */
void emit_expr_depth_reset(void);
bool emit_expr_depth_exceeded(void);

/* AR8: Variadic rest parameters - track if any variadic defn is compiled */
extern bool g_has_variadics;
/* prelude-macros (Defect B / F3): set when the user-callable `cons` runtime
 * list constructor is referenced; gates the `cons` helper emission. */
extern bool g_uses_cons;
/* SS0a: Session types enabled (-Xsessions) */
extern bool g_sessions_enabled;

/* SYM1 (runtime-symbols-plan): per-TU interned-symbol codegen registry.
 *   sym_codegen_reset()    -- clear the registry (call once per compilation unit)
 *   sym_codegen_register() -- intern `sym` by name; returns the stable mangled
 *                             C identifier of its static record (e.g.
 *                             "__tur_sym_foo").  Idempotent per name.
 *   sym_codegen_count()    -- number of distinct records registered so far.
 *   sym_codegen_emit()     -- emit `struct __tur_sym` (once) + one record per
 *                             distinct keyword into `out`.  When external_weak
 *                             is true (multi-TU/separate compilation) the
 *                             records use external weak linkage so the linker
 *                             folds same-named records across TUs (SYM2);
 *                             otherwise they are `static` (single-file/emit-c). */
/* string-literal-interning-plan: per-unit string-literal registry.
 *   cstr_codegen_reset()    -- clear it (once per compilation unit, beside
 *                              sym_codegen_reset).
 *   cstr_codegen_register() -- the C name (`__tur_str_<N>`) of the unit's one
 *                              object holding these bytes; atom_cstr's result.
 *   cstr_codegen_splice()   -- write the literal band into `out` at offset
 *                              `at`, after the whole unit is emitted. */
void        cstr_codegen_reset(void);
const char *cstr_codegen_register(const char *text, size_t len);
void        cstr_codegen_splice(Buf *out, size_t at);
/* param-or-field-named-far-or-near-fails-on-windows: `#undef` each Windows
 * lowercase macro name the unit uses as an identifier, at offset `at` (after
 * the unit's includes).  Run last, on the finished text. */
void        platform_macro_undef_splice(Buf *out, size_t at);
struct Symbol;
void        sym_codegen_reset(void);
const char *sym_codegen_register(const struct Symbol *sym);
uint32_t    sym_codegen_count(void);
void        sym_codegen_emit(Buf *out, bool external_weak);
/* r7rs-prelude-split-wrong-symbols-on-windows: forget the records the library
 * unit of a split build defined (called when a split starts and ends). */
void        sym_codegen_split_clear(void);
/* r7rs-split-units-each-compile-the-runtime: record one, and read them back,
 * for the cached library unit (emit_split_carry_save / _load). */
void        sym_codegen_split_note(const char *cid);
uint32_t    sym_codegen_split_count(void);
const char *sym_codegen_split_at(uint32_t i);
/* SYM5: note that str->sym is defined in this TU (gates the seeding ctor). */
void        sym_codegen_note_intern_used(void);

/* S1b (jit-engine-plan): per-TU explicit static-initialization registry.
 * Replaces per-site `__attribute__((constructor))`, which c2mir silently
 * discards (findings 3.1).  Bands encode the ordering the toolchain used to
 * pick for us; within a band, registration order is preserved. */
typedef enum StaticInitBand {
    STATIC_INIT_KEYS     = 0,  /* pthread_key_create for dynamic variables */
    STATIC_INIT_REGISTRY = 1,  /* __sk_register / __tur_cps_register / tur_sym_register */
    STATIC_INIT_ATEXIT   = 2,  /* module-defer atexit() registration */
    STATIC_INIT_DEFS     = 3,  /* __tur_module_def_init -- runs user code, last */
} StaticInitBand;
void     static_init_reset(void);
void     static_init_note_main(void);
void     static_init_register(const char *fn, StaticInitBand band);
uint32_t static_init_count(void);
/* `gc_collector_pasted`: this unit has src/runtime/r7gc.c in it, so
 * __tur_static_init opens by installing the archive's allocator hook --
 * the collector's own constructor priority is not enough under the prelude
 * split on Mach-O.  See the definition. */
void     static_init_emit(Buf *out, bool gc_collector_pasted);

/* Phase B5: backtrack depth cap (set by the driver for --backtrack-depth N) */
extern int64_t g_backtrack_depth;
/* Phase B5: dump cloneable capture plan (set by the driver for --dump-clone-plan) */
extern bool g_dump_clone_plan;

/* Forward declarations */
struct DeferThunk;

/* struct-of-closures monomorphization: upper bound on the number of ADDITIONAL
 * (beyond the first) inner closures a single struct-of-closures return can link
 * to one outer spec.  A generic fn returning `(make-struct S clo1 .. cloN)`
 * links clo1 via inner_closure_spec_idx and clo2..cloN here, so this caps N-1.
 * 15 (total 16 closures) matches the practical struct field ceiling. */
#define TUR_EXTRA_INNER_CLOSURE_MAX 15

/* GS5/CS3: AbiTypeBinding is defined in expr.h and shared with elab_call.c so
 * the emit phase consumes the substitution that elab already computed. */
typedef struct EmitAbiSpecialization {
    const Expr *call_expr;
    const Expr *fn_expr;
    FnDef *fn;
    Binding *binding;
    AbiTypeBinding bindings[ABI_TYPE_BINDINGS_MAX];
    uint8_t n_bindings;
    Type arg_types[MAX_FN_ARITY];
    uint8_t n_args;
    Type result_type;
    char *clone_name;
    /* J3: when true the clone is emitted with external (not static) linkage
     * and its forward decl omits 'static'.  False in whole-program mode. */
    bool external_linkage;
    /* poly-closure-result-specialization: for an inner-closure-body spec
     * (the lifted (fn ...) a generic closure-returning defn returns), this is
     * the suffixed env-struct symbol the clone -- and the enclosing outer
     * spec's EX_CLOSURE construction -- must agree on, so a float (register-
     * class-changing) specialization gets its own `struct __env_N__spec__...`
     * instead of reusing the base int64-carrier layout.  NULL for ordinary
     * specs. */
    const Symbol *env_name_override;
    /* On an OUTER (closure-returning) spec: index into abi_specializations of
     * the linked inner-closure-body spec, or -1 when none.  Lets the outer
     * spec body's EX_CLOSURE emit reference the inner clone's name + env. */
    int32_t inner_closure_spec_idx;
    /* struct-of-closures monomorphization: a generic fn that RETURNS a
     * struct-of-closures (`(make-struct S clo1 clo2 ...)`, lowered to a ctor
     * CALL whose args are the closures) links its FIRST closure via
     * inner_closure_spec_idx above; every ADDITIONAL closure needs its own
     * per-spec clone + suffixed env too, or its captured monomorph fields keep
     * the base int64-carrier type and the ctor-body construction assigns a
     * by-value struct into an int64 slot.  These are the extra links; the
     * EX_CLOSURE / thunk emit sites resolve a closure's inner spec by matching
     * `binding` across the primary index and this list. */
    int32_t extra_inner_closure_spec_idx[TUR_EXTRA_INNER_CLOSURE_MAX];
    uint8_t n_extra_inner_closure_spec_idx;
    /* M6 / gap G6(c): true when this spec is the per-spec clone of a CAPTURED
     * closure PASSED to a generic combinator (the recursive `(fn [c] : B
     * (re-cata alg c))` handed to `fmap`).  Scopes the return-only-poly result
     * recovery (recover a recursive call's `B` result from the active spec's
     * bindings) so it fires only inside such a clone body, not for every
     * return-poly call. */
    bool is_passed_closure_clone;
    /* poly-closure-result-specialization: set once this spec's body has been
     * emitted, so the spec emit loop can hoist an inner-closure clone ahead of
     * its outer (so the suffixed env struct lands at file scope) without
     * double-emitting it. */
    bool emitted;
    /* M4a (docs/archive/m4-typeclass-per-method-abi-plan.md): when this spec
     * is for a *typeclass instance method* (not an ordinary defn), the M4b/M4c
     * emit paths route it through the per-instantiation dict singleton path
     * instead of the uniform-carrier dict.  Set by emit_abi_intern_spec when
     * `fn->binding` resolves to an `__inst_*` method.
     *
     * Carries the `TypeClassInstance *` so the dict-emit loop can mangle the
     * dict struct name with this spec's type-arg tuple, and so the dispatch
     * site in emit_expr.c knows which singleton variant to reference.
     *
     * NULL for ordinary defn specs and for HKT-class instance methods (which
     * keep the uniform carrier ABI per Plan M6/M7 — see the plan doc's HKT
     * carve-out). */
    struct TypeClassInstance *typeclass_inst;
    /* VBM2b (van-laarhoven-monomorphization-plan): true when this spec is a
     * by-value monomorphized van Laarhoven lens body (`<lens>__mono_<hash>`),
     * whose HKT tyvar `f` is pinned to a concrete WIDE by-value functor.  While
     * its body is scanned/emitted the MB2.5 HKT carve-out
     * (emit_abi_register_call) is OPENED so the `fmap` dispatch inside mints a
     * by-value instance twin instead of the int64-carrier method -- the box
     * this whole path exists to remove. */
    bool is_vl_wide_mono;
    /* CM2 (van-laarhoven-consumer-mono-plan): true when this spec is a CONSUMER
     * clone -- one specialization of an ambiguous consumer (a lens param reached
     * with >= 2 distinct wide lenses) with the lens param bound to ONE concrete
     * lens.  `consumer_lens_binding` is that lens param's `Binding *`; while the
     * clone body is emitted, the `(l g s)` poly-call redirect resolves `l` to
     * `consumer_lens_name`/`consumer_lens_hash` (its `<lens>__mono_<hash>` body),
     * exactly as the |set|==1 VBM3 redirect does for a uniquely-resolved param.
     * The clone links `inner_closure_spec_idx` to the shared by-value `g` twin so
     * its `(l g s)` builds `g` by value (the twin thunk), not the boxed carrier. */
    bool is_consumer_mono;
    const void *consumer_lens_binding;
    const char *consumer_lens_name;       /* stable ptr into the mono-spec registry */
    unsigned long long consumer_lens_hash;
} EmitAbiSpecialization;

/* letrec-mutual-recursion-between-capturing-closures: the letrec closure
 * knot (EmitCtx.letrec_knot; see letrec_knot_begin in emit_expr.c). */
typedef struct LetrecKnot {
    bool                   active;
    const struct Binding **pending;       /* group members not yet bound */
    uint32_t               n_pending;
    const struct Expr     *owner_init;    /* the member init being emitted */
    const struct Binding  *owner;
    struct Closure        *in_closure;    /* ctx->closure when the knot opened */
    const struct Binding **patch_target;  /* deferred fills, by target member */
    char                 **patch_stmt;
    uint32_t               n_patches;
} LetrecKnot;

typedef struct EmitCtx {
    Buf  *file;     /* file-scope decls (statics, includes) */
    Buf  *main_;    /* main() body */
    Buf  *thunk_typedefs; /* TS1: shared thunk typedef prelude */
    int   indent;
    int   tmp_n;
    /* S1 (jit-engine-plan, findings 16): the return C type of the call
     * expression an EX_CALL builder just finished composing, handed to
     * emit_value's panic-hoist so the `__ps_N` temp can be declared with a
     * real type instead of `__auto_type` (which c2mir cannot parse).  This is
     * GROUND TRUTH, not inference: each builder writes the same ret_c string
     * it spelled into the cast / thunk-typedef of the call text itself.
     * Protocol: a builder sets it as the LAST thing before returning its
     * composed call string (nested argument calls were already hoisted and
     * consumed their own notes by then); emit_value captures and CLEARS it
     * unconditionally after every dispatch, so a note from a void/never call
     * (whose hoist is skipped) can never leak onto a later call.  Empty
     * string == no note. */
    char  call_ret_note[256];
    /* saffron-lang-plan S9 (D8 Q1): the exact text of the most recent field
     * read the EX_GET_FIELD emitter spelled at the slot's own `tur_tagged_t`
     * type -- an `any` field of an all-`any` monomorph.  Such a read is
     * already the box, but its STATIC type is the element tyvar / its `int`
     * carrier, so the `C [any]` argument bridge (emit_arg_is_any_carrier_word)
     * would otherwise read it as a carrier word and dereference it.  Ground
     * truth from the emitter, compared by exact text; empty == none. */
    char  any_field_read_note[256];
    /* consolidation increment 2 (bind cell): set while emitting an
     * EX_POLY_WRAP argument of a call whose resolved callee is the CARRIER
     * base instance entry (an __inst_* binding with no matched by-value
     * spec and a tyvar-mentioning result).  Such a callee invokes the
     * continuation through the int64 carrier cast, so the wrapper must box
     * a by-value aggregate result (the spill shim) -- pairing the wrapper
     * ABI with the SELECTED entry point instead of guessing from receiver
     * abstractness (result-monad-bind-typed-boundary-miscompiles). */
    bool  poly_wrap_callee_carrier;
    /* fnsan-sink-aware-fat-box: while emitting an EX_FN_TO_FAT argument, the
     * declared fn type of the parameter it is headed for, as the CALLEE that
     * this call selects reads it -- instantiated through a matched spec, or
     * the declared type with `fat_box_sink_erased_*` marking the positions a
     * carrier base / inline-C body reads as words.  NULL otherwise. */
    const struct Type *fat_box_sink_type;
    /* Depth of emit_cps_ir_try_fn: >0 while a DK (CPS) body is emitted.  A
     * continuation may outlive the C frame, so nothing it can reach may live
     * on that frame's stack. */
    int in_cps_fn;
    uint64_t fat_box_sink_erased_mask;
    bool     fat_box_sink_erased_res;
    /* Phase 2: when emitting a function body, these are the parameter bindings
     * that should use raw names (without ID suffix) when referenced. */
    Binding **fn_params;
    uint32_t  n_fn_params;
    /* inline-c-locals-invisible-to-inline-c-blocks: local bindings in the
     * function currently being emitted that an inline-C block in that same
     * function references BY THEIR SOURCE NAME.  A parameter already reaches
     * inline C that way (`raw_name_for_binding` above the id-suffix path), and
     * raw_name_for_binding's own comment states the intent for locals too --
     * but a local got `<name>_<id>`, so `(let [key ...] ```c ... key ... ```)`
     * emitted `'key' undeclared`.  These bindings are spelled raw so the two
     * agree.  Populated per function body and heavily filtered (see
     * emit_inline_c_raw_locals_collect): a name only lands here when it is a
     * plain C identifier, unshadowed within the function, not a parameter
     * name, not a C keyword or libc symbol, AND actually mentioned as an
     * identifier token by one of the function's inline-C blocks -- so a
     * function whose inline C does not name a local emits exactly what it
     * emitted before. */
    const Binding **inline_c_raw_locals;
    uint32_t        n_inline_c_raw_locals;
    /* M7: while emitting the ARGUMENTS of a constructor call, the enclosing
     * ctor's substituted field type for the argument being emitted (NULL
     * otherwise).  A nested bare ctor -- the inner `(None)` of `(Some (None))`
     * -- has no concrete type of its own, and the fallback it would otherwise
     * take (the active spec's RESULT family) is the OUTER family, so it emits
     * `ctor_None__Opt__int` where the outer expects `tur_adt_Opt__int`.  The
     * field type is the answer, and only the enclosing call knows it.  Set and
     * restored around each argument; never nested-owned (the pointee lives in
     * the caller's frame for exactly that span). */
    const Type *pending_ctor_field_ty;
    /* Phase 3: Track emitted env struct names to avoid duplicates */
    const Symbol **env_struct_names;
    /* The `__fn` field spelling each registered env struct was ACTUALLY
     * emitted with (a typed-thunk typedef, or NULL meaning `int64_t`),
     * parallel to env_struct_names.
     *
     * A struct is emitted once, at whichever site reaches it first, but its
     * `__fn` is assigned at every closure-construction site -- and those sites
     * do not all resolve the thunk's result the same way.  A generic site
     * resolves a tyvar result to the int64 carrier while a monomorphising site
     * (`..__byval`, `..__spec__..`) resolves the same result to a concrete
     * aggregate typedef, so recomputing the spelling at the assignment site
     * can contradict the declaration and store a function pointer through an
     * `int64_t` field ("makes integer from pointer without a cast").  Record
     * the decision once here and have the assignment read it back. */
    char     **env_struct_fn_typedefs;
    /* generic-closure-capture-of-float-truncates: the C type each CAPTURE
     * field of a registered env struct was declared with, '\n'-joined in
     * capture order ("" for a capture that got no field), parallel to
     * env_struct_names; NULL until the emit site records it.  Same reason as
     * the `__fn` record above: a spec body fills the shared struct a generic
     * site declared, so a tyvar capture's value (`const char *`, `double`)
     * can differ from its field (`int64_t`) and the fill has to bridge. */
    char     **env_struct_cap_ctypes;
    uint32_t  n_env_struct_names;
    uint32_t  cap_env_struct_names;
    /* async-capturing-body-env-never-freed (shared env): env structs whose
     * share glue (`__share_glue_<env>`) has been emitted. */
    const Symbol **share_glue_names;
    uint32_t  n_share_glue_names;
    uint32_t  cap_share_glue_names;
    /* TS1: per-signature thunk typedef tracking */
    char    **thunk_typedef_names;
    uint32_t  n_thunk_typedef_names;
    uint32_t  cap_thunk_typedef_names;
    /* closure-typed-invocation-abi-plan: per-signature typed fat-shim tracking.
     * EX_FN_TO_FAT boxes a non-capturing fn as { shim, orig }; for a non-int64
     * closure signature the shim must speak the closure's declared C types so
     * the typed-thunk invocation cast at the call site matches the shim's ABI. */
    char    **fatshim_names;
    uint32_t  n_fatshim_names;
    uint32_t  cap_fatshim_names;
    /* saffron-lang-plan S5: has this TU already emitted the dynamic operator
     * runtime?  The block is emitted ON DEMAND, from the first EX_DYN_* node
     * that needs it, rather than unconditionally into the preamble -- a program
     * with no dynamic operator gets no dynamic runtime, which is why the ~1440
     * codegen snapshots are untouched by this stage. */
    bool      saffron_dyn_emitted;
    /* The `__tur_any_of_carrier` bridge helper has been emitted for this
     * TU (emit_module.c ensure_any_carrier_bridge). */
    bool      any_bridge_emitted;
    /* type-of-cast-kind-granularity: per-monomorph identity for `any` box tags.
     * A primitive keeps its TypeKind as its tag; a struct/ADT interns its
     * monomorph C name here, so `cast` / `is?` / `type-of` distinguish two
     * struct types instead of both reading "struct".
     *
     * any-type-ids-are-per-tu: the id is a HASH of that key, not this table's
     * index -- an index is only meaningful inside one EmitCtx, and EmitCtx is
     * per translation unit, so two TUs numbered the same type differently.
     * The table now records what this TU must publish into the runtime
     * registry, and no longer decides the numbering. */
    char    **any_type_names;   /* identity key: type_name(), per monomorph */
    char    **any_type_shown;   /* what type-of reports for that id */
    int64_t  *any_type_ids;     /* the hashed id, kept for collision checking */
    /* any-struct-box-leak-per-widen: is the payload behind this id HEAP-BOXED
     * at the widen site (a by-value aggregate) rather than carried in the tag's
     * value word?  Only a boxed one has anything to free, and the tag is the
     * only thing a drop site knows -- an `any` local is typed `any`, not by its
     * payload.  Interned alongside the id so the two cannot drift. */
    bool     *any_type_boxed;
    /* any-widen-stored-in-an-adt-field-has-no-owner (deep drop): the payload
     * type's `drop_localowned_<T>` glue name, or NULL when it owns nothing.
     * __tur_any_drop must release what the payload owns BEFORE freeing the box;
     * without it everything below the first nesting level leaked. */
    char    **any_type_dropglue;
    /* any-struct-box-leak-per-widen (the temporary case): C temp names holding
     * owned `any` values whose payload box must be dropped once the call
     * consuming them has been materialized.  Pushed when the argument is
     * emitted, drained by the enclosing call's emission -- the mark/drain pair
     * in emit_value keeps nested calls from stealing each other's entries. */
    char    **any_pending;
    uint32_t  n_any_pending;
    uint32_t  cap_any_pending;
    /* RM1: pending frees for fresh sum-carrier boxes consumed as accessor
     * arguments -- the any_pending discipline (mark before children, drain
     * after the call materializes), draining as a null-guarded free. */
    char    **sum_pending;
    Type     *sum_pending_types;
    bool     *sum_pending_owned;   /* entry's Type is a malloc'd spine to free at drain */
    uint32_t  n_sum_pending;
    uint32_t  cap_sum_pending;
    /* carrier-sum-option-boxes-have-no-owner (dictionary dispatch): pending
     * TUR_CLOSURE_DROPs for a capturing closure LITERAL handed to a
     * dict-dispatched method inside a PINNED dict clone, when the pinned
     * method's inferred nonretain_param_mask covers that slot -- the
     * continuation of `(bind x (fn [v] ..))`.  Same mark/drain discipline as
     * sum_pending: the env is minted for this one call and is dead once the
     * call has returned. */
    char    **clo_pending;
    uint32_t  n_clo_pending;
    uint32_t  cap_clo_pending;
    /* closure-stored-beyond-its-let-has-no-owner (a parameter the callee's
     * result takes over): pending ADOPTIONS.  A capturing closure handed to a
     * constructor function that keeps it nowhere but the struct it returns
     * (elab_call_result_takes_closure_arg) is given to that struct once the
     * call has returned: the hoist temp's re-pack box takes the env over
     * (__tur_polybox_adopt).  Each entry is the env's C expression and the
     * call it belongs to; an entry whose call never materialized is dropped. */
    char    **adopt_pending;
    const struct Expr **adopt_pending_call;
    uint32_t  n_adopt_pending;
    uint32_t  cap_adopt_pending;
    /* The env temp (past-header pointer) of the most recent heap closure env
     * the EX_CLOSURE emission allocated, or NULL; the call argument loop
     * clears it before emitting an argument and reads it after. */
    char     *last_closure_env_tmp;
    /* value-struct-payload-sum-monomorph-box-has-no-owner: pending frees for
     * fresh BY-VALUE sum monomorph temps whose arm holds a boxed value-struct
     * payload, consumed as a non-retaining argument.  Name + type pairs (the
     * arm layout is per-monomorph); same mark/drain discipline. */
    char    **vsp_pending;
    Type     *vsp_pending_types;
    /* generic-sum-wide-struct-box-has-no-owner: the entry was admitted for
     * the box a generic defdata's monomorph keeps a wide struct in, so its
     * drain frees with g_vsp_wide_box set. */
    bool     *vsp_pending_wide;
    uint32_t  n_vsp_pending;
    uint32_t  cap_vsp_pending;
    /* value-struct-payload-sum-monomorph-box-has-no-owner (dictionary sites):
     * the one argument node the enclosing class-method call has ADMITTED for
     * the drop-after stamp (Expr.sum_box_drop_after_dyn resolved against the
     * re-resolved instance's mask).  Set by the consumer's argument loop
     * around that argument's emission and restored after; the call hoist
     * treats pointer-identity with this as the stamp.  A nested call inside
     * the argument never matches (it is a different node). */
    const Expr *sum_drop_admit;
    /* container-element-form-plan CE2 (store half): set by the call argument
     * loop while it emits an argument that is a Vec ELEMENT STORE (the
     * callee declares `(Vec A)` and this slot as `A`) whose resolved element
     * form is CE_WORD and whose element is a niche option; the bridge's niche
     * row then hands the slot the payload WORD instead of materializing a
     * carrier box.  Restored after the argument, so nothing nested sees it. */
    bool ce_word_store_sink;
    /* any-struct-box-leak-per-widen: C names of `any` locals whose payload box
     * the ENCLOSING SCOPES own, innermost last.  The scope-exit drop is a
     * trailing free, so an early exit -- a `return`, or a self-tail-call's
     * back-edge goto -- jumps past it; those two sites walk this list and drop
     * first, the same shape as the dynvar guards beside them.  A given path
     * takes one or the other, never both, so nothing is freed twice. */
    char    **any_scope_drops;
    uint32_t  n_any_scope_drops;
    /* owned-get-or-default-local-leaks: the flags declared in the `let`
     * blocks open here (Binding.owned_ovf_flag); a fresh leaf or a drop
     * guard names one only while it is in scope (or captured by the defer
     * thunk being emitted). */
    const Binding *ovf_live[32];   /* (inline: an EmitCtx is copied by value) */
    uint32_t  n_ovf_live;
    uint32_t  cap_any_scope_drops;
    /* fresh-option-arg-to-tail-self-call-loop-leaks: the self-tail loop of
     * the function being emitted owns the sum box in each parameter of
     * tco_own_mask (fd->params index) while `__tur_lown_<i>` is set: a back
     * edge handed it a fresh box.  Its free sits in any_scope_drops
     * [tco_own_lo, tco_own_hi), which every `return` fires and a back edge
     * skips -- the back edge frees the old box itself, before reassigning. */
    uint64_t  tco_own_mask;
    uint32_t  tco_own_lo, tco_own_hi;
    /* accumulate-and-return-self-tail-call-leaks: the C word a `return`
     * about to fire any_scope_drops is handing back, NULL when none.  A
     * loop-owned container drop of a function that may return the parameter
     * (Binding.owned_tco_ret_cmp) compares against it: the entry spells the
     * word TCO_LRET_TOKEN, which emit_any_scope_drops substitutes. */
    const char *cur_ret_word;
    uint32_t  n_any_type_names;
    uint32_t  cap_any_type_names;
    /* poly-to-fat-typed-shim-plan: per-signature typed poly-to-fat shim tracking.
     * EX_POLY_TO_FAT boxes a typeclass-method closure (tur_poly_fn_t) as
     * { shim, fn, env }; for a non-int64 method signature the slot-0 shim must
     * speak the method's declared C types so the typed-thunk invocation cast at
     * the sink's call site matches the shim's ABI (mirrors fatshim_names). */
    char    **poly_fatshim_names;
    uint32_t  n_poly_fatshim_names;
    uint32_t  cap_poly_fatshim_names;
    /* fn-value-fat-normalization: STATIC {shim, orig} boxes.  A box whose
     * `orig` is a file-scope function is a CONSTANT, so it does not need the
     * per-execution malloc EX_FN_TO_FAT would otherwise emit -- which is not
     * merely slow but an unbounded leak, since nothing drops a box handed to a
     * normalized param (a 5e6-iteration `(apply1 add3 acc)` loop leaked
     * 122 MiB).  `fatbox_keys` dedups on "<shim>|<orig>"; the declarations land
     * in `thunk_typedefs`, the address-constant definitions in `fatbox_defs`
     * (after every function is declared), and the fill statements -- used only
     * where a box cannot be a static initializer -- in `fatbox_init`, emitted as
     * one `__tur_fatbox_init` registered in the earliest static-init band.
     *
     * `fatbox_names` holds the `__tur_fatbox_<i>` spelling ensure_static_fatbox
     * returns, one owned string per key and freed with them.  It used to be a
     * function-scoped `static char name[96]`, which is only correct while every
     * caller consumes the name before asking for another -- correct by call-site
     * discipline, not by construction; see
     * docs/archive/c-name-accessors-share-static-buffers.md. */
    char    **fatbox_keys;
    bool      fatbox_keep_emitted;   /* __tur_fatbox_keep glue is in thunk_typedefs */
    bool      polybox_emitted;       /* __tur_polybox_* glue is in thunk_typedefs */
    bool      osig_pin_emitted;      /* tur_osig_closure_pin is in thunk_typedefs */
    bool      polycopy_emitted;      /* __tur_polycopy_drop is in thunk_typedefs */
    char    **fatbox_names;
    uint32_t  n_fatbox_keys;
    uint32_t  cap_fatbox_keys;
    Buf      *fatbox_init;
    Buf      *fatbox_defs;
    /* constrained-byval dispatch: per-(class,struct-instance) carrier-adapter
     * witness-dict tracking.  A constrained existential over a by-value struct
     * payload points its witness at one of these `dict_<Class>_<T>__exbox`
     * thunk dicts so EX_EXISTS_DISPATCH's carrier ABI (int64 receiver) lines up
     * with the instance method's by-value-struct ABI. */
    char    **exbox_dict_names;
    uint32_t  n_exbox_dict_names;
    uint32_t  cap_exbox_dict_names;
    /* letrec-mutual-recursion-between-capturing-closures: the letrec closure
     * knot.  While a letrec's bindings are emitted, `pending` holds the group
     * members not yet bound.  A member's own EX_CLOSURE init (`owner_init`)
     * that captures a pending member fills that slot with 0 and records the
     * real fill in `patches`, rendered against the owner's binding; it is
     * emitted the moment the target is bound.  `in_closure` pins the knot to
     * the frame that set it up -- a thunk body emitted meanwhile reads its
     * captures through its own env and must not see it. */
    LetrecKnot letrec_knot;
    /* Phase 3: For closure thunk emission, track the current closure */
    struct Closure *closure;
    const char *env_var_name;  /* Name of the casted env variable (e.g., "__env_4") */
    /* Phase 4 v1: Frame tracking for unified defer model */
    const char *frame_var;    /* Name of current tur_frame variable (e.g., "__frame_3") */
    /* S1b/dynvar early-exit: the dynamic-binding guards currently in scope,
     * innermost LAST.  An early `return` out of a `binding` body must pop them
     * explicitly: the __attribute__((cleanup)) that covers this on the cc path
     * is discarded by c2mir with no diagnostic, which left the dynvar key
     * pointing at a returned function's stack frame (a SEGV, not a leak).
     * The pop is idempotent, so firing here AND via the attribute is safe. */
    char    **dynvar_guard_ptrs;
    char    **dynvar_guard_names;
    uint32_t  n_dynvar_guards, cap_dynvar_guards;
    bool in_scope_with_defers; /* Track if current scope has defers */
    struct DeferThunk *pending_defer_thunks; /* Thunks to emit at file scope */
    /* Phase 4 v1: For defer thunk emission with captures */
    Binding **defer_captures;    /* Current defer thunk's captures (NULL if none) */
    uint8_t n_defer_captures;
    /* Phase 3/4: Track if a return has been emitted in the current scope */
    bool return_emitted;
    /* Phase 19: Buffer for effect handler functions that must be emitted just
     * before the enclosing function definition (never inside a function body). */
    Buf *pending_handler_fns;
    /* Phase R5: true when currently emitting a ^no-unwind function body;
     * causes EX_PANIC/EX_PANIC_WITH to emit tur_panic_abort instead of
     * tur_panic so that no setjmp/longjmp unwinding is attempted. */
    bool no_unwind;
    /* evicted-reset-shift-degrades-to-body-eval: true while emitting the body
     * of a base (reset ...) the direct emitter lowers onto the setjmp/longjmp
     * escape landing (emit_effects_reset) -- a reset in a function the CPS
     * backend evicted.  A base `shift`/`shift0` emitted with this set aborts
     * to the innermost reset (tur_cur_shift_reset) instead of returning its
     * value into the context.  `shift_escape_ctype` is that reset's C result
     * type, which the abort value is carried at. */
    bool in_shift_escape;
    const char *shift_escape_ctype;
    /* Phase M3: when true, each module is compiled to its own .c/.h pair;
     * exported functions are not static and headers are export-filtered. */
    bool separate_compilation;
    /* Phase 19D: Handle body fiber - outer variable captures */
    Binding **handle_captures;
    uint32_t n_handle_captures;
    const char *handle_env_name;  /* e.g., "__henv_5" */
    /* GF1: Generator emission context */
    Binding    **gen_struct_bindings;    /* struct fields when inside _next fn (NULL outside) */
    uint32_t     n_gen_struct_bindings;
    const char  *gen_var_name;           /* "__g" when inside _next function (NULL outside) */
    const char  *gen_struct_type;        /* struct type name when inside _next (NULL outside) */
    /* generator-in-generic-emitted-per-clone: the GenDefs whose struct and
     * functions are already out.  A generator is emitted ONCE, on the carrier
     * representation, however many clones of its enclosing fn create it. */
    const void **emitted_gen_defs;
    uint32_t     n_emitted_gen_defs, cap_emitted_gen_defs;
    EmitAbiSpecialization *abi_specializations;
    uint32_t     n_abi_specializations;
    uint32_t     cap_abi_specializations;
    const Expr **specialized_call_exprs;
    const char **specialized_call_names;
    /* M5 Finding 7: the clone_name of the active (outer) specialization at the
     * moment this call was recorded -- NULL when recorded at top level.  One
     * shared source body (e.g. an `Eq Vec` instance method) is scanned once per
     * outer spec (Vec__int, Vec__bool, ...); each scan records the SAME inner
     * call Expr* with a DIFFERENT callee clone_name.  Keying the lookup on
     * (call Expr*, outer clone_name) instead of the call Expr* alone lets each
     * element-type spec body resolve its own callee clone, instead of all of
     * them collapsing onto the first-recorded (int) clone. */
    const char **specialized_call_outer;
    uint32_t     n_specialized_calls;
    uint32_t     cap_specialized_calls;
    /* KB-022: function bindings that are the target of a direct (non-specialized)
     * call.  A generic-unsafe function with such a callsite must still have its
     * carrier definition emitted, since no specialization clone will stand in. */
    const Binding **carrier_call_bindings;
    uint32_t        n_carrier_call_bindings;
    uint32_t        cap_carrier_call_bindings;
    /* saffron-lang-plan S9 (D8 piece 3): the set of `any` box tags this TU can
     * ever produce -- one id per type widened to `any` anywhere in it, collected
     * by the pre-emission scan from the EX_UNION_INJECT sites (which is where
     * the id is computed for the box itself, so the two agree by construction).
     *
     * This is the key runtime instance dispatch registers on.  A value can only
     * be inside an `any` by having been widened, so an instance whose receiver
     * type is not in this set can never be selected at runtime and needs no row
     * -- which is what keeps the registry to the handful of types a program
     * actually boxes instead of every instance in the autoloaded stdlib.
     *
     * Deliberately NOT crossed with "classes dispatched in this TU": each TU
     * must decide alone (--shared and `emit-c --output-dir` really do split),
     * and the tag axis alone is sound per TU -- the TU that widens a type
     * registers every instance for it, so a DIFFERENT TU dispatching on that box
     * finds the row in the merged registry. The cross-product is sound only
     * whole-program. See the plan's "Potential pre-passes" section. */
    int64_t  *any_widen_ids;
    uint32_t  n_any_widen_ids;
    uint32_t  cap_any_widen_ids;
    /* saffron-lang-plan S9 (D8 piece 3c): the `{class, tag, dict}` rows this TU
     * publishes into the runtime instance registry.
     *
     * Recorded by the dict-singleton emission itself rather than recomputed
     * later from the instance list, which is what makes the row's dict symbol
     * exist by construction.  The piece-3 attempt that was reverted got this
     * wrong in the other direction -- it built the table in the PREAMBLE, beside
     * P1's type rows, where `&dict_Shape_Circle_singleton` is still undeclared
     * (`error: 'dict_Eq_int_singleton' undeclared here`, which gcc then reported
     * as a spurious-looking `missing initializer for field 'dict'`).  Emitting
     * from what was actually written cannot drift from it. */
    char    **inst_row_class;   /* class name, as the dispatch site spells it */
    int64_t  *inst_row_tag;     /* the receiver's `any` id -- the lookup key */
    char    **inst_row_dict;    /* the emitted `dict_<Class>_<T>_singleton` */
    uint32_t  n_inst_rows;
    uint32_t  cap_inst_rows;
    /* dead-base-thunk-chain-references-undefined-ctor (fix direction 1,
     * narrowed): a HEAP parametric ADT never gets a base `ctor_X` definition
     * (only per-spec monomorphs), yet the dead base generic thunk chain still
     * emits suffix-less references to it -- `-O2` strips the chain, but a hand
     * `-O0` compile of emit-c output died at link on the undefined symbol.
     * Each such reference registers its mangled ctor name + arity here; the
     * traps are flushed as static file-scope definitions into the
     * forward-decl band (which precedes every function body), so the emitted
     * C is fully self-contained at any -O level.  A genuinely live call --
     * a compiler defect; it was an unconditional link error before -- now
     * aborts loudly at runtime with the ctor named. */
    char    **dead_base_ctor_names;
    uint32_t *dead_base_ctor_arities;
    /* The owning ADT, so the flush can tell a genuinely dead base ctor (emit a
     * trap) from a PHANTOM-ONLY one, whose layout does not depend on its type
     * arguments and whose base ctor is therefore real and callable. */
    const struct AdtDef **dead_base_ctor_defs;
    uint32_t  n_dead_base_ctors;
    uint32_t  cap_dead_base_ctors;
    const EmitAbiSpecialization *current_abi_specialization;
    const char *current_fn_ret_ctype;
    /* compiled-uncaught-panic-skips-caller-defers: true while emitting the
     * user's `main` or the program's top-level statements -- the code with no
     * caller to hand a panic signal to.  A propagation check there (whose
     * `current_fn_ret_ctype` is NULL) fires the frames and ends the unwind in
     * tur_panic_root_exit.  Saved and set per function by emit_fn. */
    bool in_user_main;
    /* byval-spine-drop-past-early-exit: true while emitting a function whose
     * every parameter AND result is a non-pointer scalar (bool/int/float and
     * the fixed-width kinds -- NOT cstr, NOT ptr, NOT any).  Only then may
     * emit_let_value put a by-value ADT local's `drop_localowned_<T>` on the
     * early-exit channel (`any_scope_drops`) for a body that `return`s: the
     * channel fires after the return value is hoisted, so only that value
     * leaves -- and a number cannot point into the spine being freed.  A match
     * binder aliasing the spine (`t` in `(Cons h t)`) returned out of the scope
     * is exactly what this refuses.  Computed once per FnDef beside
     * `current_fn_ret_ctype`; reset to false wherever a nested C function body
     * is emitted, so the default is the status-quo leak, never a free.
     *
     * 1: the signature alone vouches.  2 (residue 1 of the report): the
     * signature does not, but this is a plain function body, so the let may
     * still ask whether what its exits hand out -- each `return`'s value and
     * each self-call's arguments, the back-edge's parameters -- reaches
     * anything it built (emit_spine_exits_unaliased).  0: neither. */
    uint8_t current_fn_spine_drop_safe;
    const struct Binding *current_fn_spine_self;   /* the fn whose self-calls are back-edges */
    /* MB1 / forall-dict-pass-multi-constraint-hkt-plan (Task 1.4): set while
     * emitting a dict-clone FnDef body (see FnDef.dict_clone_*).  A class-method
     * call carrying a `dict_arg` whose instance's class matches one of
     * `dict_dispatch_classes[0..dict_dispatch_n)` is emitted as a runtime
     * dispatch through the matching dict param `dict_dispatch_param_cnames[k]`
     * (an int64 carrier), indexing the class method's slot in the dict layout.
     * `dict_dispatch_n == 0` normally.  The scalar
     * `dict_dispatch_param_cname` / `dict_dispatch_class` mirror slot 0 for the
     * single-dict ambient-dict lowering paths (lens composition) that predate
     * the vector and still key off the first dict. */
    const char     *dict_dispatch_param_cname;
    struct TypeClass *dict_dispatch_class;
    uint8_t          dict_dispatch_n;
    struct TypeClass *dict_dispatch_classes[MAX_FN_CONSTRAINTS];
    const char      *dict_dispatch_param_cnames[MAX_FN_CONSTRAINTS];
    /* The dict-param BINDINGS behind dict_dispatch_param_cnames, so a recorded
     * dict forward (call_.dict_fwd_params) can ask whether its dicts are the
     * ones in scope. */
    struct Binding  *dict_dispatch_params[MAX_FN_CONSTRAINTS];
    /* forall-dict-pass-nested-lambda-dispatch-plan (Phase 3) +
     * forall-dict-pass-nested-mapper-general-plan (Phase 1): set while emitting a
     * nested MAPPER lambda that was converted into a dict-capturing closure
     * (FnDef.dict_env_classes / dict_env_bindings).  A class-method call whose
     * class matches ANY of `cur_dict_env_classes[0..cur_dict_env_n)` dispatches
     * through that class's CAPTURED dict -- an `env->dict` load via
     * capture_env_access(cur_dict_env_bindings[k]) -- indexing the method slot,
     * instead of the baked representative instance.  The vectors are parallel;
     * `cur_dict_env_n == 0` normally. */
    uint8_t           cur_dict_env_n;
    struct TypeClass *cur_dict_env_classes[MAX_FN_CONSTRAINTS];
    struct Binding   *cur_dict_env_bindings[MAX_FN_CONSTRAINTS];
    /* Variant 2 (generic-struct-opaque-element): the EX_FN_DEF whose body the ABI
     * scan is currently descending into (top-level scan only).  Used to tell a
     * generic *relay* call (inside a generic body, resolvable by binding
     * composition once the enclosing generic specializes) apart from a top-level
     * call with unresolvable phantom tyvars (KB-022) that needs its carrier
     * fallback emitted. */
    const Expr  *current_scan_fn;
    /* nested-construct-byvalue (Gap #5): set while the ABI scan descends into the
     * argument subexpressions of a ^construct call that is itself emitting as
     * the int64 carrier (no by-value spec).  A nested construct argument under
     * such a carrier consumer must NOT be promoted to a by-value spec, or the
     * carrier consumer (`ok(int64_t)`) would be handed a by-value aggregate
     * (`Option__int`).  Gates the Phase-5 construct promotion in
     * emit_abi_register_call. */
    bool         abi_scan_suppress_construct_byvalue;
    const char  *fn_name_override;
    /* J3: when true, the clone body being emitted via fn_name_override gets
     * external (not static) linkage -- set alongside fn_name_override. */
    bool         fn_name_override_external;
    /* Phase D: pass-by-ptr param bindings for the current function.
     * Populated by emit_fn_def before body emission; cleared after.
     * expr_is_pbp_param checks this to decide whether a receiver uses -> . */
    /* Pass-by-ptr param bindings for the current fn (or specialization group).
     * Growable (realloc) rather than fixed-[MAX_FN_ARITY] so a function with an
     * arbitrary number of by-const-ptr struct params is handled without a cap. */
    Binding    **pbp_param_ptrs;
    uint32_t     n_pbp_params;
    uint32_t     cap_pbp_params;
    /* Defined in emit_fns.c; registers `b` as held by `const T *`. */

    /* ASan/LSan plan (Option C): arena for the transient Type nodes that
     * emit_resolve_type / emit_abi_instantiate_type clone while resolving
     * generic type variables to concrete types for ABI specialization. These
     * nodes live for the whole emit pass (specs reference them) and are
     * released in bulk when the pass finishes -- replacing the previous
     * never-freed mallocs that LeakSanitizer flagged. NULL falls back to
     * malloc (process-lifetime), preserving the old behavior for any context
     * that does not own an arena. */
    Arena       *type_arena;
    /* cps-transform-plan (a): the whole program, so the serial env codec can
     * scan for Serializable instances when marshaling a struct/nominal env. */
    const Expr  *program_root;
    /* Debugger Phase 4 (--debug): the (file_id, line) of the last `#line`
     * directive emitted into the current output stream, so consecutive
     * statements on the same source line do not each re-emit one.  line == 0
     * means "none emitted yet"; emit_line_reset() restores that at each
     * function-body boundary so the first statement always re-anchors. */
    uint32_t     dbg_last_line;
    uint16_t     dbg_last_file_id;
    /* CONV-S1 (borrow-struct-field): set while emitting the operand of an
     * immutable/mutable borrow so EX_GET_FIELD omits its outer `(cty)` rvalue
     * cast and yields a bare member lvalue (`(p).x`), so `&` has an lvalue
     * operand.  Read-and-cleared at EX_GET_FIELD entry so only the outermost
     * field access of the borrow operand is affected, not nested reads. */
    bool         lvalue_mode;
    /* thread-local-global-borrow-not-an-lvalue: set over the whole operand
     * of a borrow, so a `^thread-local` global read in it is spelled
     * `(*__tur_tl_ref_X())` -- an lvalue in this thread's block -- rather
     * than its getter's rvalue, which `&` cannot take. */
    bool         tl_lvalue;
    /* G3 (compiled-catch-unwind-general-lowering): the general stackless
     * catch-unwind segment splitter fills expression "holes" -- a suspended
     * sub-expression (a self-call or catch-unwind whose value is delivered on a
     * later driver iteration) is replaced by a C temp when the enclosing
     * expression is re-emitted in the resume segment.  emit_value consults this
     * pointer-keyed override table first: an Expr* that matches `sub_holes[i]`
     * emits `sub_names[i]` verbatim instead of recursing.  Empty (n==0) off the
     * general path, so it never perturbs any other emission. */
    const Expr  *sub_holes[16];
    const char  *sub_names[16];
    uint8_t      n_sub_holes;
    /* BR3b (catch-unwind-byref-aggregate-br3b-plan): while emitting a fallible
     * reader call INSIDE the stackless trampoline driver, the post-call
     * tur_panicking signal must route to the driver's unwind loop with a `break`,
     * not the native `return` (which would escape the driver, abandoning the
     * live continuation chain).  emit_panic_signal_return honors this flag; the
     * BR3b pre-emit sets it around the reader call and clears it after. */
    bool         panic_signal_is_break;
    /* proper-tail-calls T2 (T-D2): the call emit_tail is about to emit as the
     * enclosing function's tail `return f(args);`.  emit_value hands such a
     * call's text back UN-hoisted -- no `__ps_N` temp and no per-call-site
     * `if (tur_panicking) return ...;` -- so the emitted C really is a tail
     * call.  Dropping the check is safe precisely because nothing runs between
     * the call and the return: the nearest enclosing NON-tail frame performs
     * the check, and there always is one (see the plan's T-D2).
     *
     * The request can be REFUSED at the point of emission: only emit_value
     * knows whether the call's arguments left owned `any`/sum/vec-spill boxes
     * pending, and draining those is real work after the call.  It reports back
     * through `tail_call_no_hoist_taken`, and emit_tail falls back to the
     * ordinary hoist-and-check spelling when the answer is no. */
    const Expr  *tail_call_no_hoist;
    /* The call whose owned_rarg argument emit_rarg_call has bound (its own
     * emission, under way). */
    const Expr  *rarg_active;
    /* owned-get-or-default-local-leaks: the fresh leaf emit_value is
     * emitting now, so its flag-setting wrapper does not re-enter. */
    const Expr  *ovf_active;
    bool         tail_call_no_hoist_taken;
    /* proper-tail-calls T3 (T-D4): the `match` whose ARMS are in the enclosing
     * function's tail position.  `match` is how a loop over an ADT is written in
     * this language, and its arms were the one idiomatic tail shape the grammar
     * did not reach -- a self call there silently became ordinary recursion.
     *
     * Set by emit_fns.c's emit_tail around its emission of that one node; the
     * match emitter calls `emit_arm` in place of `<tmp> = <body>;` for every arm
     * of the matching node, and each arm then ends in a `return` or a backedge
     * `goto` of its own.  The `goto <end>;` after the arm and the result temp
     * stay exactly as they are: both become unreachable/unread rather than
     * absent, which is what keeps the two paths textually identical everywhere
     * else and leaves the emitter's no-arm-matched fall-through intact.
     *
     * NULL off the tail path, and compared by NODE identity, so a `match` nested
     * inside a tail `match`'s arm is emitted ordinarily. */
    const struct MatchTailCtx *match_tail;
    /* byvalue-recursive-adt-boxes-are-never-freed (own half): the function
     * whose body the DIRECT emitter is emitting, NULL elsewhere (a CPS body,
     * a fused tail-call group, a handler thunk).  The consuming-callee
     * discharge fires only where it is set. */
    const struct FnDef *own_cur_fn;
    /* proper-tail-calls T5 (T-D5): the top-level function definitions a
     * mutual-tail-call group may draw its members from -- the module's
     * EX_FN_DEF items minus the generic templates emit_abi_fn_skip_generic
     * suppresses.  Filled by the module emitter before its item loop. */
    const Expr **tcg_fn_exprs;
    uint32_t     n_tcg_fn_exprs;
    /* ... and the group member whose body is being emitted (NULL otherwise).
     * While set, tco_mark marks a tail call to another member of the group,
     * and emit_tail lowers it -- and a self tail call -- to a jump through the
     * group's fused function.  See emit_fns.c, "mutual tail-call groups". */
    const struct TcgCur *tcg_cur;
    /* proper-tail-calls T6 (T-D6): how the NEXT dynamic call emit_dyn_call
     * emits is spelled, set by the tail path right before it and cleared by
     * emit_dyn_call on entry (so a dynamic call among the arguments is never
     * affected).  DYN_TAIL_NONE is an ordinary call.  See the trampoline
     * runtime in emit_module.c (ensure_saffron_dyn_runtime). */
    uint8_t      dyn_tail_mode;
    const char  *dyn_tail_guard;   /* DYN_TAIL_DIRECT: the C condition to bounce on */
    /* The current direct-style function's bounce permission (`__tb_may`), NULL
     * when it is not a bouncer or its tail calls cannot bounce here (a fused
     * T5 group, a CPS body). */
    const char  *tb_guard;
    /* Set by tco_mark when the tail spine reaches a dynamic call, so the body
     * is routed through emit_tail, where that call is recognised. */
    bool         tail_dyn_seen;
    /* self-tco-refuses-fn-typed-params: the function whose self tail calls
     * tco_mark / tc_check are deciding, while that function admits `fn`-typed
     * parameters on condition the backedge keeps them unchanged; NULL
     * elsewhere (a T5 group, a CPS body), where none is admitted. */
    const Expr  *tco_fn_e;
    /* void-self-tail-call-not-lowered: the function whose tail spine tco_mark /
     * emit_tail / tc_check are walking returns nothing (`: nil`, C `void`).
     * Its leaves end in a bare `return;` rather than a value, and a one-armed
     * `if` is a tail position (the missing arm is the empty return). */
    bool         tail_void;
    /* proper-tail-calls T2b: the C name and body buffer of the function being
     * emitted, and where its body starts in that buffer -- what a checkless
     * tail call needs to decide whether it may also be `musttail` (identical
     * recorded signatures, and no address taken anywhere in the body so far).
     * NULL name off an ordinary function body (a fused T5 group, a CPS body). */
    const char  *mt_fn_cname;
    const Buf   *mt_body_buf;
    size_t       mt_body_start;
    bool         musttail_macro_emitted;
    /* r7rs-type-errors-are-uncatchable-panics: __tur_any_cast_check_r7 and
     * its hook are written (once per unit) the first time a Scheme cast is. */
    bool         r7rs_cast_helper_emitted;
    /* panic-location-names-the-runtime-not-the-call-site: the instance-method
     * bindings whose inline-C body calls `tur_panic(` (a definstance method
     * carries no source_fn_def, so binding_panics_in_inline_c finds its FnDef
     * here), scanned from program_root on first ask; and whether a call
     * through a fn VALUE in this unit sets the site around itself (0 = not
     * yet asked, 1 = no, 2 = yes -- some panicking inline-C fn is taken as a
     * value, or partially applied, somewhere in the program;
     * emit_fn_value_calls_sited). */
    const Binding **inst_panic_bindings;
    uint32_t     n_inst_panic_bindings;
    /* The partial-application thunks (`__papN`) of the same scan, each with
     * the function its one forwarding call reaches. */
    const Binding **pap_thunk_bindings;
    const Binding **pap_thunk_targets;
    uint32_t     n_pap_thunks;
    bool         inst_panic_scanned;
    uint8_t      fn_value_sited;
    /* The function being emitted is a `__poly_N` forwarding wrapper
     * (SYNTH_FORWARDING_WRAPPER): its one call forwards to the function the
     * program handed over as a value, so that call KEEPS a site already set
     * (emit_direct_call_site_mode) -- the site the call through the value
     * set, the program's `(f x)`, is the one to name. */
    bool         in_forwarding_wrapper;
    /* stdlib-list-null-check-retires-regions: set by emit_builtin for exactly
     * the one EX_ASCRIBE operand of `(= (:: node :int) 0)` / `not=`, and
     * consumed (cleared) by that ascription before it emits its inner.  An
     * erased word that is only compared with 0 goes nowhere, so its erasure
     * is not an escape and needs no region note. */
    bool         region_erasure_compare_only;
} EmitCtx;

enum {
    DYN_TAIL_NONE = 0,
    DYN_TAIL_DRIVE,     /* a tail call that cannot bounce: drive it in a loop */
    DYN_TAIL_DIRECT,    /* direct style: `__tur_tb_tail(<guard>, ...)` */
    DYN_TAIL_CPS,       /* a `__cps` body: bounce when __kont is the armed root */
};

/* proper-tail-calls T3 (T-D4): see EmitCtx::match_tail. */
typedef struct MatchTailCtx {
    const Expr *node;       /* the EX_MATCH whose arms are in tail position */
    void (*emit_arm)(EmitCtx *ctx, Buf *body, const Expr *arm_body, void *env);
    void *env;              /* emit_tail's own fn_e / fd / result_kind / is_main */
    /* cps-match-sum-payload-box-not-freed: the CPS backend's direct-dispatch
     * match names its scrutinee through a fresh binder; when that binder holds
     * the result of a direct (delegated, never-resumed) call, this is the
     * call, so the match's ownership rules can ask it whether the box is
     * fresh.  NULL otherwise. */
    const Expr *fresh_scrut;
    /* ...and that call is one the CPS backend lowers, which a multi-shot
     * resume can deliver twice: register the box with the entry's reap list
     * once (__dk_reap_ptr_once) instead of freeing it. */
    bool fresh_scrut_reap;
} MatchTailCtx;

/* True when `e` is the match emit_tail is currently emitting, so an arm body
 * belongs in tail position rather than assigned to the result temp. */
static inline bool emit_match_in_tail(const EmitCtx *ctx, const Expr *e) {
    return ctx->match_tail && ctx->match_tail->node == e;
}

/* byvalue-recursive-adt-boxes-are-never-freed: ownership provenance and the
 * consuming-callee discharge (emit_core.c). */
enum { EMIT_OWN_NONE = 0, EMIT_OWN_SHALLOW, EMIT_OWN_DEEP };
const struct AdtDef *emit_own_adt_of(Type t);
bool emit_own_binding_owned(EmitCtx *ctx, const Binding *b);
/* owned-containers: a deep sum parameter the owned analysis lends -- its
 * callers walk it, so the own pass leaves it lent (elab_owned.c). */
bool elab_owned_param_lent_dsum(const Binding *fb, uint32_t i, const Type *t);

/* The letrec closure knot, for the CPS emitter (emit_expr.c, letrec_knot_begin). */
void emit_letrec_knot_begin(EmitCtx *ctx, const Expr *e, LetrecKnot *save);
void emit_letrec_knot_owner(EmitCtx *ctx, const Expr *e, uint32_t i);
void emit_letrec_knot_bound(EmitCtx *ctx, Buf *body, const Binding *b);
void emit_letrec_knot_end(EmitCtx *ctx, const LetrecKnot *save);
bool emit_own_param_owned(EmitCtx *ctx, const struct FnDef *fd, uint32_t i);
bool emit_own_expr_owned(EmitCtx *ctx, const Expr *e);
bool emit_call_arg_temp_is_lent_fresh_spine(EmitCtx *ctx, const Expr *call,
                                            uint32_t i);
bool emit_call_arg_is_lent_fresh_spine_cps(EmitCtx *ctx, const Expr *call, uint32_t i);
bool emit_own_expr_split_free(const Expr *e);
char *emit_localowned_drop_call(Type t, const char *lv);
/* owned-containers-plan P7 (emit_module.c / elab_owned.c): the walk table
 * stdlib/vec.tur's tur-owned-sum-walk frees a deep sum place's nodes by. */
bool owned_dsum_walkable(const struct AdtDef *d);
void emit_owned_dsum_table(Buf *out, const struct AdtDef *d, int depth);
bool owned_dsum_type_walkable(const Type *t);
void emit_owned_dsum_type_table(Buf *out, const Type *t);
bool emit_own_match_discharges(EmitCtx *ctx, const Expr *m);
int  emit_own_arm_field_discharge(EmitCtx *ctx, const Expr *m,
                                  const struct MatchArm *arm, uint32_t fi);
void emit_own_arm_discharges(EmitCtx *ctx, Buf *body, const Expr *m,
                             const struct MatchArm *arm, const char *acc);

/* Phase 4 v1: Defer thunk tracking */
typedef struct DeferThunk {
    char *name;              /* Thunk function name (e.g., "__defer_1") */
    Expr *body;              /* The defer body expression */
    Binding **captures;      /* Captured bindings (NULL if none) */
    uint8_t n_captures;
    char *env_name;          /* Env struct name for captured defers (NULL if no captures) */
    struct DeferThunk *next; /* Linked list */
} DeferThunk;


/* ------------ shared types and macros (the prototypes follow, by file) ------------ */
/* Every function prototype below this band sits in the section of the file
 * that defines it (stale-comments-emitter item 10).  A new one goes in its
 * defining file's section; a type it needs goes up here. */

/* Two-state tag: which ABI is a value in?
 * CK_CARRIER  -- int64_t slot (heap pointer cast to intptr_t, or inline
 *                8-byte payload reinterpreted from the scalar value)
 * CK_CONCRETE -- concrete C type (struct by value, or scalar at its native
 *                width) */
typedef enum { CK_CARRIER = 0, CK_CONCRETE = 1 } CarrierKind;

/* toplevel-statements-dropped-with-user-main: a user `main`'s prologue writes
 * this line where the program's top-level statements must run -- after static
 * init and *args*, before the body.  emit_program_inner replaces it with the
 * call to the statements' function when the program has any, and deletes it
 * otherwise, so a program without them emits exactly what it did before.
 * (The statements are collected after `main` has been written, which is why
 * the prologue cannot decide by itself.) */
#define TUR_TOPLEVEL_STMTS_SENTINEL "/*@tur-toplevel-stmts@*/\n"
/* defer-skipped-on-panic-in-cps-function: set by the CPS emitter while it
 * renders a `__cps` body.  `pending` says whether any defer is pending at the
 * current point AND `body` is the buffer that body is being written into (a
 * helper the direct emitter lifts out of a delegated expression is another
 * function, with its own frames, and takes the ordinary path); `fire` writes
 * the statements that run them (LIFO) into
 * `body` at ctx->indent, inside the `if (tur_panicking) { ... }` the panic
 * return opens. */
extern void (*g_cps_panic_fire)(EmitCtx *ctx, Buf *body);
extern bool (*g_cps_panic_fire_pending)(Buf *body);
struct TypeClassInstance;
/* panic-location-names-the-runtime-not-the-call-site (emit_core.c): a defn
 * whose inline-C body calls `tur_panic(` is handed its caller's site -- a
 * sited call saves the thread's slot, sets its own site (or keeps one already
 * set), and restores the slot after (emit_site_wrap, emit_site_open_stmt);
 * the body's `tur_panic` reads it. */
typedef enum {
    EMIT_SITE_NONE = 0,  /* not sited */
    EMIT_SITE_SET,       /* the program's call: set its own site */
    EMIT_SITE_KEEP,      /* stdlib source, a forwarder: set only when none is */
} EmitSiteMode;

struct TypeClass;
extern const char EMIT_ADAPT_BARE_SLOT1[];
extern const char EMIT_ADAPT_FAT_SLOT1[];
struct EmitAbiSpecialization;

/* tail-grammar-skips-and-or-and-carrier-lets: one let-binding's declaration,
 * shared by emit_let_value and emit_tail's inline tail-position `let` arm.
 * `plain` is set for the ordinary `T name = init;` shape (not a generator
 * frame field, a fn pointer or a poly fn), and then `bind_c` is the declared C
 * type and `init_recorded_i64` says the initializer's recorded spelling was
 * the int64 carrier -- what the scope-exit sum-box drops key on. */
typedef struct {
    bool        plain;
    const char *bind_c;
    bool        init_recorded_i64;
} LetBindDecl;

/* ------------ emit_core.c: helpers, naming, atoms, builtins, the carrier ABI bridge ------------ */
/* Emit a bridge expression so that src_str (already emitted, malloc'd) is
 * delivered with the ABI expected by sink_ck.
 *
 * Returns a fresh malloc'd C expression string.  When src_ck == sink_ck the
 * input string is returned unchanged (ownership transferred).  When the
 * crossing requires spilling to a local (CK_CONCRETE -> CK_CARRIER for
 * aggregate types), the spill statement is appended to body at the current
 * indent level and the returned expression refers to the spill variable.
 *
 * concrete_ty must describe the concrete type at the crossing (the struct,
 * ADT, or scalar type -- never TY_INT / TY_TYVAR).
 *
 * Ownership: consumes src_str (frees it when wrapping). */
char *emit_carrier_bridge(EmitCtx *ctx, Buf *body,
                          char *src_str,
                          CarrierKind src_ck, CarrierKind sink_ck,
                          Type concrete_ty);
/* hkt-instance-carrier-base-if-arms-return-params-unbridged: a generic
 * carrier base's parameter (the int64 word) delivered into a sink spelled at
 * its resolved by-value aggregate (`sink_c`) -- an `if`/`match` merge temp or
 * the base's own C return.  NULL when `arm` is not such a parameter or the
 * sink is not that aggregate; else the carrier->concrete readback (malloc'd).
 * `val` is borrowed.  emit_expr.c. */
char *emit_erased_param_into_byval_sink(EmitCtx *ctx, Buf *body,
                                        const Expr *arm, const char *sink_c,
                                        Type sink, const char *val);
/* Like emit_carrier_bridge, but for a CK_CONCRETE -> CK_CARRIER crossing whose
 * carrier value is STORED in a heap container that outlives the current
 * expression (e.g. vec-push! / map-set! / set-add! of a by-value aggregate
 * element).  The default bridge spills a by-value aggregate to a stack local
 * and carries (int64_t)(intptr_t)(&tmp) -- a DANGLING address once the
 * producing frame returns (see
 * docs/archive/history/vec-push-byvalue-aggregate-element-stores-dangling-stack-address.md).
 * Here the aggregate is instead heap-promoted: a malloc'd copy is made and the
 * heap pointer is carried, matching how :heap structs are already carried (the
 * reader reconstructs by deref, unchanged).  Every other crossing -- inline
 * scalar, heap-struct pointer reinterpret, pointer-sized leaf, or the
 * carrier->concrete direction -- delegates to emit_carrier_bridge unchanged.
 *
 * Ownership: consumes src_str (frees it when wrapping). */
char *emit_carrier_bridge_escaping(EmitCtx *ctx, Buf *body,
                                   char *src_str,
                                   CarrierKind src_ck, CarrierKind sink_ck,
                                   Type concrete_ty);
/* SS2: Perform __TUR_CAP_N__ / __TUR_VAL_N__ substitution on an InlineC node.
 * Evaluates val_exprs[N] into temp vars; returns a malloc'd substituted string. */
char *inline_c_substitute(EmitCtx *ctx, Buf *body, InlineC *ic);
/* Phase G: true when the inline-C body contains a __TUR_TY_<NAME>__ template
 * marker. emit_abi_register_call uses this to gate ABI specialization on
 * inline-C bodies (only the opt-in template form is safe to specialize). */
bool inline_c_has_ty_template(const InlineC *ic);
/* True when the inline-C body contains a __TUR_CNAME_<name>__ template marker,
 * which expands to the mangled C identifier of the named binding (so inline-C
 * never hardcodes the name-mangling scheme). */
bool inline_c_has_cname_template(const InlineC *ic);
const Expr **flatten_program_items(const Expr *program, uint32_t *out_n);
/* gcc14-int-conversion (carrier-representation-tracking): a side table recording
 * the ACTUAL emitted C type of each LOCAL variable / temp, keyed by its (globally
 * unique via fresh_tmp) C name.  A binder init `int64_t z = __t169;` reading a
 * control-result temp `__t169` declared `tur_adt_X *` straddles the
 * int64<->pointer duality, but the init EXPRESSION's TYPE c-names to the carrier
 * (so a type-based check under-fires) while keying on the type broadly over-fires
 * (139-fixture churn).  Consulting the temp's REAL emitted C type bridges only the
 * genuine straddle.  emit_localvar_reset() clears it per program. */
/* inline-c-locals-invisible-to-inline-c-blocks: collect the locals of `body`
 * that an inline-C block inside it names, so they can be emitted by their raw
 * source name.  Does not descend into nested fn-defs (those are emitted as
 * their own C functions and run their own collection).  Allocates *out with
 * malloc; the caller frees it.  Yields nothing when the body has no inline C. */
void emit_inline_c_raw_locals_collect(const struct Expr *body,
                                      struct Binding **params, uint32_t n_params,
                                      const struct Binding ***out, uint32_t *out_n);
/* RM3 R5 item 3: emit `atexit(tur_region_shutdown);` at `indent` when regions
 * are enabled, else nothing.  Must be called BEFORE the `__tur_static_init();`
 * band registers a module defer -- which means INSIDE __tur_static_init, right
 * after its idempotent guard (static_init_emit), and nowhere else: a main
 * prologue is too late, because a constructor runs __tur_static_init (and so
 * registers the defers) before main.  See the definition. */
void emit_region_shutdown_atexit(Buf *out, int indent);
/* region-lock-hardening: the store-side note for an lvalue just written into
 * memory that can outlive a bracket.  `ctype` picks the spelling: a word or
 * pointer is noted directly, a by-value aggregate by its words, a float or
 * narrow scalar not at all; NULL means unknown and notes the words.  Emits
 * nothing under TUR_REGIONS=0.  `lv` must be an lvalue expression. */
void emit_region_note_lvalue(Buf *body, int indent, const char *ctype, const char *lv);
Type emit_type_from_kind(TypeKind k);
Type emit_resolve_type(EmitCtx *ctx, Type t);
/* generic-let-of-assoc-float-truncated: does `t` still mention a named type
 * variable; and the associated type `assoc` the program's instance at the
 * ground type `arg` binds (false when `arg` is not ground or none binds it). */
bool emit_type_mentions_named_tyvar(const Type *t);
bool emit_assoc_projection_reduce(const Expr *program, const Symbol *assoc,
                                  const Type *arg, Type *out);
const char *emit_type_c_name(EmitCtx *ctx, Type t);
/* fn-typed-return: typedef name for a concrete thin function-value return type,
 * or NULL when the return is not such a fn / is a dict-dispatched method impl
 * (see emit_core.c). */
const char *emit_fn_return_typedef(const FnDef *fd, const Type *rft);
/* instance-method-closure-return: carrier for an `__inst_*` method's fn-typed
 * return -- the fn-ptr typedef for a thin body, else the int64_t closure
 * carrier; NULL for non-method / non-fn returns (see emit_core.c). */
const char *emit_inst_fn_return_carrier(const FnDef *fd, const Type *rft);
/* ER2: a call through fn binding `b` dispatches fat (emit_expr.c). */
bool emit_fn_binding_invokes_fat(const Binding *b);
/* KB-021: arbiter of which struct-valued types may use the int64_t carrier ABI
 * (see emit_core.c). */
bool type_uses_carrier_abi(Type t);
/* opaque-pointer-c-spelling: true when a function's DECLARED result is the
 * int64 carrier word while its BODY is an opaque newtype over a pointer.  The
 * `_body_c` preference (emit_fns.c's definition emitter and emit_module.c's
 * forward-decl mirror) exists so a by-value AGGREGATE body is not squeezed
 * through the declared carrier word; a pointer opaque is not an aggregate, it
 * is one word, and every CALLER sees the declared type.  Preferring the body's
 * `void *` there declares a signature the function's own `return (int64_t)...`
 * statements contradict.  Both emitters ask this so the prototype and the
 * definition cannot disagree. */
bool emit_fn_body_is_opaque_ptr_over_carrier_result(const FnDef *fd,
                                                    TypeKind declared_result);
/* catch-unwind-returned-err-box-payload-leak: true when the already-resolved
 * type is a `(Result A B)` whose err arm B is an inline scalar, so a caught
 * result box returned by value can take the full (payload-reclaiming) free
 * instead of the shallow struct-only free (see emit_core.c). */
bool result_err_arm_is_freeable_scalar(const Type *t);
/* nested-construct-byvalue: the FnDef a constrained-instance body re-dispatches a
 * return/argument-dispatched method to under the active spec (e.g. the cstr
 * `dec` impl).  Used by the ABI scan to mark that instance live so the emitted
 * spec body's reference to it resolves.  Defined in emit_core.c. */
struct FnDef *emit_reresolve_method_fndef(struct EmitCtx *ctx, const struct Expr *call);
/* G2 (carrier<->concrete nested dispatch): shared dispatch-type resolver -- given
 * a typeclass-method call inside an active spec whose receiver/result element was
 * erased to the carrier, recover the concrete dispatch type (`out_resolved`) and
 * the call's dict (`out_dict`).  Returns false when no re-resolution applies.
 * Exposed so emit_module.c's ABI-registration pass can mint a by-value spec for a
 * redispatched parametric instance method whose receiver is itself a concrete
 * parametric container.  Defined in emit_core.c. */
bool emit_reresolve_disp_type(EmitCtx *ctx, const Expr *call,
                              Type *out_resolved, const Expr **out_dict);
/* RC2 (generic-show-wrapper-cps-monomorphization-plan): re-resolve a carrier-erased
 * typeclass-method call to the concrete per-ABI-spec instance method symbol, or NULL
 * when the call is not a genuine tyvar dispatch inside a spec (self-gating: safe on
 * an ordinary int dispatch).  Shared by the direct emitter and the CPS emitter so a
 * `(show x)` inside a COLORED wrapper clone body dispatches to `__inst_Show_show_<T>`
 * rather than the baked int carrier representative.  Defined in emit_core.c. */
char *emit_reresolve_method_call(EmitCtx *ctx, const Expr *call);
/* R2 (carrier-crossing-recovery-routing-plan): shared first-stage dispatch-tyvar
 * identification -- writes the TY_TYVAR a typeclass-method call dispatches on
 * (ascribed receiver, bare receiver, or result type) into *out, or returns false
 * when the call carries no dispatch tyvar.  The single spelling both the emit-time
 * chokepoint and the scan-time predicate consult.  Defined in emit_core.c. */
bool emit_dispatch_tyvar(const Expr *call, Type *out);
/* R2 (carrier-crossing-recovery-routing-plan): shared constraint-var resolution.
 * Given an instance's `type_param_constraints` and the receiver (class-var)
 * container's type-args (outermost-first) in `elems[0..n_elems)`, map each
 * `where (Class tyvar)` constraint to its concrete element: the constraint's
 * `param_idx` indexes the receiver's type-arg list (e.g. `(Eq A)` with
 * param_idx 0 against receiver elems `[int]` yields `A -> int`).  Constraints
 * with param_idx < 0 (direct type_arg), a NULL tyvar, or an out-of-range
 * param_idx are skipped.  Writes up to `cap` (name,type) bindings into `out`
 * and returns the count.  The param_idx convention lives here so the dispatch
 * chokepoint's constraint-var tail (which matches one entry by name) and
 * emit_abi_register_call's binding augmentation never re-derive it apart.
 * Each caller keeps its own receiver extraction (struct-strict vs any-TY_APP),
 * which is load-bearing for instance selection; only the mapping is shared.
 * Defined in emit_core.c. */
uint8_t emit_abi_constraint_var_bindings(const struct TypeClassInstance *inst,
                                         const Type *elems, uint8_t n_elems,
                                         AbiTypeBinding *out, uint8_t cap);
/* R3 chokepoint gate (carrier-crossing-recovery-routing-plan): assert a type
 * recovered by a carrier<->concrete recovery chokepoint is concrete before it
 * flows into code emission.  A leftover parametric param (TY_TYVAR in the spine)
 * is a 'forgot to route' hole -- a hard `tur` ICE in Debug (compiled out under
 * NDEBUG/Release; `TUR_ABI_NO_ROUTE_ICE=1` downgrades it to a warning).  Defined
 * in emit_core.c. */
void emit_abi_assert_routed_concrete(EmitCtx *ctx, const Type *recovered,
                                     const char *site, bool deep);
/* G2: the concrete instance-method FnDef a class-method call resolves to for a
 * given recovered dispatch type (e.g. `__inst_Enc_enc_Cons` for `(Cons int)`).
 * Defined in emit_core.c. */
FnDef *emit_concrete_inst_method_fndef(EmitCtx *ctx, const TypeClass *tc,
                                       Type resolved,
                                       const char *method_field_name);
/* Debugger Phase 4 (--debug): emit a `#line N "path/to/file.tur"` directive
 * into `out` for `span`, so the C compiler maps the following generated code
 * back to the Turmeric source for gdb/lldb.  A no-op unless g_emit_debug_lines
 * is set, the span carries a line, and its file_id resolves to a path.  Skips
 * a redundant directive when (file_id, line) is unchanged from the last one
 * emitted into this stream (tracked on ctx).  Guarantees the directive starts
 * at column 0 (prepends a newline if mid-line). */
void emit_line_directive(EmitCtx *ctx, Buf *out, Span span);
/* Reset the line-directive dedup tracker so the next emit_line_directive call
 * always emits.  Called at each function-body boundary. */
void emit_line_reset(EmitCtx *ctx);
void indent_buf(Buf *b, int n);
bool expr_is_divergent(const Expr *e);
bool expr_contains_return_or_throw(const Expr *e);
bool emit_spine_exits_unaliased(EmitCtx *ctx, const Expr *body);  /* emit_fns.c, byval-spine-drop-past-early-exit */
bool expr_tail_diverges(const Expr *e);
/* Fat-closure-env scoped-free escape analysis: true if `b` (holding a fat
 * closure value) is used as a value rather than only as a direct-call callee
 * within `e`.  See emit_core.c. */
bool closure_binding_escapes(const Expr *e, const Binding *b);
/* ...binding `idx` of a `let`, over its body and every sibling init at once
 * (fnfield-ctor-param-closure-leaks-in-caller). */
bool closure_let_binding_escapes(const Expr *let, uint32_t idx);
bool closure_let_binding_escapes_reaped(const Expr *let, uint32_t idx);
/* fnfield-owner-struct-copy-outlives-scope: may a copy of the closure-owning
 * by-value struct `h` outlive `scope`? */
bool fnfield_struct_escapes(const Expr *scope, const Binding *h, const Expr *ignore);
bool fnfield_struct_escapes_reaped(const Expr *scope, const Binding *h,
                                   const Expr *ignore);
void fnfield_struct_param_uses(const Expr *body, const Binding *p,
                               bool *reads, bool *result_only);
bool fnfield_struct_leaves_only_as_result(const Expr *body, const Binding *h);
/* elab_forms.c: does the struct call `c` returns take closure argument `i`
 * over -- held behind a re-pack box in the result and kept nowhere else, by a
 * callee that returns exactly once? */
bool elab_call_result_takes_closure_arg(const Expr *c, uint32_t i);
/* Any inline-C block anywhere in `e`, nested lambdas included (precise). */
bool expr_contains_inline_c_block(const Expr *e);
/* closure-stored-beyond-its-let-has-no-owner: may `lam`'s env own binding
 * `idx` of `let` (Closure.owned_capture_mask)? */
bool closure_capture_can_be_owned(const Expr *let, uint32_t idx, const Expr *lam);
/* closure-sum-field-handed-out-leaks (`cap`): a sum-of-closures local, or a
 * struct local with closure-sum fields, a lambda's env may own (emit_expr.c). */
bool emit_scp_capture_type(Type t);
bool emit_scp_capture_ownable(const Expr *let, uint32_t idx, const struct Closure *c);
bool emit_scp_env_owned(EmitCtx *ctx, const Binding *b);
void emit_owned_capture_release_scp(EmitCtx *ctx, Buf *out, const struct Closure *c,
                                    const Binding *cap);
bool closure_cell_capture_can_be_owned(const Expr *lam, const Binding *cell);
bool closure_cell_capture_can_be_counted(const Expr *lam, const Binding *cell);
bool emit_mut_cell_counted(const Binding *cb);
char *emit_mut_cell_release(EmitCtx *ctx, const Binding *cb, const char *x);
char *emit_mut_cell_retain(EmitCtx *ctx, const Binding *cb, const char *x);
void emit_counted_cell_capture_release(Buf *out, const Binding *cap);
void emit_cell_count_decide(Expr **items, uint32_t n, Expr **more, uint32_t n_more);
/* ...and the env drop glue's release of such a capture (emit_expr.c). */
void emit_owned_capture_release(Buf *out, const Binding *cap);
char *emit_dk_cell_reap(EmitCtx *ctx, const Binding *cb, const char *x);
char *emit_mut_cell_box_free(EmitCtx *ctx, const Binding *cb, const char *x);
/* cloneable-cont-escaped-chain-leaks (emit_cps_ir.c): a fresh cloneable
 * continuation nothing else frees, and a let binding that owns one. */
bool emit_ccont_fresh_source(const Expr *x);
bool emit_let_binding_ccont_owned(const Expr *let, uint32_t idx);
/* Does any inline-C block occur under `e`?  (emit_core.c) */
bool expr_subtree_has_inline_c(const Expr *e);
bool expr_subtree_has_inline_c_cps(const Expr *e);   /* a `perform` is emitter code */
/* catch-unwind-thunk-closure-leak scoped-free escape analysis: like
 * closure_binding_escapes, but a use of `b` as a read-only ok?/err?/ok-val
 * argument is not an escape.  See emit_core.c. */
bool catch_box_binding_escapes(const Expr *e, const Binding *b);
bool sum_box_binding_escapes(const Expr *e, const Binding *b);
/* sum-payload-box-leaks-at-match: a match on bare `b` with no whole-value arm,
 * and the payload-box escape walk that counts such a match as a read. */
bool match_copies_out_of_b(const Expr *m, const Binding *b);
bool vsp_box_binding_escapes(const Expr *e, const Binding *b);
bool vsp_box_binding_escapes_reaped(const Expr *e, const Binding *b);
bool vsp_mut_box_binding_escapes(const Expr *e, const Binding *b, const Expr *ignore,
                                 bool (*set_ok)(const Expr *, void *), void *ud);
/* mut-glued-sum-local-set-leaks: is `b` a `^mut` local whose `set!` frees the
 * payload box it replaces (registered by emit_let_value for its body)? */
bool emit_vsp_set_frees(const Binding *b, Type *out_t);
void emit_scp_set_own_update(EmitCtx *ctx, Buf *body, const Expr *set);
void emit_vsp_set_free_payload(EmitCtx *ctx, Buf *body, const char *name, Type t,
                               const Binding *b);
/* cps-closure-sum-across-signature-leaks (`^mut`, CPS): a store into a sum
 * local whose closures the reap list owns registers a fresh value's too. */
void emit_scp_set_register_reap(const Binding *b);
bool emit_scp_set_reap_store(EmitCtx *ctx, Buf *body, const char *bn, const char *v,
                             const Expr *set);
/* mut-glued-sum-local-set-leaks item 3: a `^mut` boxed-payload sum local in
 * a CPS-lowered function, its boxes owned by the entry boundary's reap. */
bool emit_let_binding_vsp_mut_reapable(EmitCtx *ctx, const Expr *e, uint32_t i,
                                       const char *bind_c);
bool emit_let_binding_vsp_mut_reap_glue(EmitCtx *ctx, const Expr *e, uint32_t i);
void emit_vsp_mut_reap_preregister(EmitCtx *ctx, const Expr *body);
uint32_t emit_vsp_set_mark(void);
void emit_vsp_set_pop(uint32_t mark);
/* RM1: the read-only Option/Result accessor family -- shared between the
 * escape walk's whitelist and elab_call.c's drop-after stamp so the two
 * cannot drift. */
bool sum_box_reader_name(const char *nm);
extern bool g_esc_vsp_plain;   /* emit_core.c (generic-sum-wide-struct-box-has-no-owner) */
bool sum_type_plain_data(Type rt);
bool type_is_plain_struct(Type rt);
bool sum_box_plain_binding_escapes(const Expr *e, const Binding *b, const Expr *ignore,
                                   bool reaped,
                                   bool (*set_ok)(const Expr *, void *), void *ud);
bool vsp_param_is_nonretaining(const Expr *body, const Binding *p,
                               bool result_cannot_carry);
bool sum_param_is_nonretaining(const Expr *body, const Binding *p,
                               bool result_cannot_carry);
/* byvalue-recursive-adt-boxes-are-never-freed (Residue 1): the same walk for
 * a by-value recursive ADT parameter, in its alias-aware strict mode -- match
 * binders and field reads rooted at the parameter are tracked as aliases of
 * it, and a hand-off to a callee not proven non-retaining is an escape.  The
 * caller admits only a non-pointer scalar result.  See emit_core.c. */
bool localowned_param_is_nonretaining(const Expr *body, const Binding *p);
/* The same walk for a LOCAL whose spine the scope frees at exit: true when no
 * alias of `b` (a match binder, a field read) escapes `body` -- into a store,
 * a closure, a let, a return, or a callee not proven non-retaining.
 * `result_cannot_carry` is true when the scope's value is a non-pointer
 * scalar. */
bool localowned_binding_is_confined(const Expr *body, const Binding *b,
                                    bool result_cannot_carry);
/* catch-unwind-return-bridge-residuals (Part B): like catch_box_binding_escapes
 * but the single occurrence `ignore` (the return-tail use the caller is about to
 * copy out and free) is not counted as an escape.  Used to prove a returned
 * caught box is sole-owned -- it escapes nowhere except that return. */
bool any_box_binding_escapes(const Expr *e, const Binding *b);
bool any_box_binding_escapes_except(const Expr *e, const Binding *b,
                                    const Expr *ignore);
/* dynamic-returned-closure-env-is-never-freed: the `any` walk that also admits
 * `b` handed back to itself in a masked slot of a dynamic call.  Defined in
 * emit_core.c; see there for why the mask makes that sound. */
bool any_box_binding_escapes_self_apply(const Expr *e, const Binding *b,
                                        uint32_t self_mask);
/* dynamic-returned-closure-env-is-never-freed: a closure whose env release is
 * a bare free of the env block, and an expression that yields such a closure,
 * freshly built, as an `any` (emit_core.c). */
bool closure_env_drop_is_shallow(const struct Closure *c);
/* The env's drop frees the box and nothing else (emit_core.c). */
bool closure_env_drop_frees_box_only(const struct Closure *c);
/* An inline-C block in the closure's body names one of its captures -- an
 * lvalue into the env box (emit_core.c). */
bool closure_body_inline_c_touches_env(const struct Closure *c);
bool closure_env_drop_ok_under_scalar_result(const struct Closure *c);
bool closure_result_free_of_env(const struct Closure *c);
bool closure_thunk_clears_header(const struct Closure *c);
/* closure_binding_escapes for an owner that frees at the outermost DK entry's
 * exit (the CPS reap list): a `perform` in the scope is not an escape. */
bool closure_binding_escapes_reaped(const Expr *e, const Binding *b);
/* Switch the escape walks' "a perform is no escape" mode (as the _reaped
 * walks set it) around a caller's own walk; returns the previous value. */
bool esc_perform_ok_swap(bool v);
/* generic-sum-wide-struct-box-has-no-owner: the arm tails through which a
 * producer hands out the local an escape walk asks about, set aside for the
 * walk like its `ignore` node; (NULL, 0) clears them. */
void esc_set_ignored_tails(const Expr *const *v, uint32_t n);
/* cps-recursive-sum-spine-never-dropped: may the CPS backend reap the let's
 * binding `i`, flagged spine_reap_cps_lend, with performing callees' lend
 * masks counted (emit_core.c)? */
bool emit_let_spine_reapable_cps_lend(EmitCtx *ctx, const Expr *let, uint32_t i);
bool  fn_def_panics_in_inline_c(const FnDef *fd);
bool  binding_panics_in_inline_c(EmitCtx *ctx, const Binding *b);
bool  fn_def_inline_c_cannot_panic(const FnDef *fd);
bool  emit_call_cannot_panic(EmitCtx *ctx, const Expr *e);
bool  emit_fn_def_cannot_panic(EmitCtx *ctx, FnDef *fd);
bool  emit_fn_value_calls_sited(EmitCtx *ctx);
EmitSiteMode emit_direct_call_site_mode(EmitCtx *ctx, const Expr *call, const Binding *b);
EmitSiteMode emit_fn_value_call_site_mode(EmitCtx *ctx, const Expr *call);
char *emit_site_wrap(EmitCtx *ctx, EmitSiteMode m, Span span, const char *ret_c,
                     const char *call);
char *emit_site_open_stmt(EmitCtx *ctx, EmitSiteMode m, Span span, char **close);
Span  emit_call_site_span(const Expr *call);
char *emit_site_set_text(EmitCtx *ctx, Span span);
/* `&__tur_site_N` for the same static: the site as an argument, for a helper
 * that takes one (the dynamic operators) rather than reading the slot. */
char *emit_site_ref_text(EmitCtx *ctx, Span span);
bool expr_is_fresh_any_closure(const Expr *x);
bool catch_box_binding_escapes_except(const Expr *e, const Binding *b,
                                      const Expr *ignore);
/* catch-unwind-panic-payload-leaks (Leak 2): admit a deep box free when `b` is
 * read through a reader (not only the scalar-accessor whitelist) but every such
 * reader result is confined to the scope (consumed by a non-retaining print
 * sink), and the scope value itself cannot carry a box-owned pointer out
 * (`scope_result` is a non-pointer scalar / nil).  See emit_core.c. */
bool catch_box_binding_reader_confined(const Expr *body, const Binding *b,
                                       TypeKind scope_result);
bool expr_has_multishot_handler(const Expr *e);
char *fresh_tmp(EmitCtx *ctx);
/* compiled-args-not-evaluated-left-to-right: emit argument i of an argument
 * list, spilled into a temp when it reads mutable state that a later argument
 * could change before the call.  See emit_core.c. */
char *emit_arg_value(EmitCtx *ctx, Buf *body, Expr *const *args,
                     uint32_t n, uint32_t i);
/* The same for a value already emitted: `v` is `emitted`'s text (argument
 * i, or what the caller emitted for it); returns v or the temp. */
char *emit_arg_keep_order(EmitCtx *ctx, Buf *body, Expr *const *args,
                          uint32_t n, uint32_t i, const Expr *emitted, char *v);
char *fresh_frame(EmitCtx *ctx);
/* defer-frame-chain-must-not-escape: the lexical parent of each emitted
 * `tur_frame` (recorded where the frame is declared, i.e. the `saved_frame`
 * the scope was opened under), so a scope-leaving early return can fire the
 * chain frame by frame through the INLINED `tur_frame_fire_lifo` instead of
 * handing `&frame` to the archive-resident `tur_frame_fire_chain`.  That
 * opaque call forced every frame to be materialised (536 bytes per lexical
 * scope, per recursion level): under the split runtime `gc-registry-growth`'s
 * 20000-deep recursion overflowed the 2 MiB Windows stack, exactly the cliff
 * docs/archive/cc-path-split-windows-and-hamt-findings.md describes.  NULL
 * parent = a function-outermost frame. */
void emit_frame_note_parent(const char *frame, const char *parent);
const char *emit_frame_parent(const char *frame);
/* auto-drop-defers-skipped-on-early-return: a let's injected scope-exit drops
 * trail its body's `do`, so an early `return` from the body leaves before they
 * are registered.  The do-emitters note them per frame while emitting the
 * items ahead of them (and clear the note once they push them); the `return`
 * emitter runs every pending drop on its frame chain after computing its value,
 * skipping a binding the value moves out.  emit_do_trailing_drop_glue is the
 * index of the first item of the trailing drop-glue run (n when none). */
uint32_t emit_do_trailing_drop_glue(const struct Expr *e);
/* owned-mut-local-set-in-scope-value: does `value` (the `do`'s last value
 * item) `set!` a binding one of the trailing drops at items[drops_at..]
 * captures?  A drop's env copies its captures when it is pushed, so such a
 * drop must be pushed after the value, or it frees the value the `set!`
 * replaced. */
bool emit_do_value_sets_drop_capture(const struct Expr *e, uint32_t drops_at,
                                     const struct Expr *value);
void emit_frame_note_pending_drops(const char *frame, const struct Expr *e);
void emit_frame_clear_pending_drops(const char *frame);
bool emit_frame_has_pending_drops(const EmitCtx *ctx);
void emit_frame_run_pending_drops(EmitCtx *ctx, Buf *body, const struct Expr *ret);
/* caught-panic-skips-scope-exit-drops: the same pending drops of one frame,
 * on a call's panic exit (emit_panic_signal_return). */
bool emit_frame_has_panic_drops(const EmitCtx *ctx, const char *frame);
void emit_frame_run_pending_drops_on_panic(EmitCtx *ctx, Buf *body, const char *frame);
/* > 0 while those drops are emitted: emit_panic_signal_return writes nothing. */
extern int g_emit_in_panic_exit;
/* `if (tur_panicking) goto <the scope's shared panic exit>;`, and the
 * exits themselves, written when the frame's scope closes (every do-emitter
 * that opens a frame calls the flush before restoring ctx->frame_var). */
void emit_panic_exit_goto(EmitCtx *ctx, Buf *body, const char *ret_stmt);
void emit_frame_flush_panic_exits(EmitCtx *ctx, Buf *body, const char *frame);
char *fresh_defer_thunk(EmitCtx *ctx);
char *fresh_defer_env(EmitCtx *ctx);
void register_defer_thunk(EmitCtx *ctx, const char *name, const Expr *body,
                          Binding **captures, uint8_t n_captures,
                          const char *env_name);
void emit_pending_defer_thunks(EmitCtx *ctx, Buf *decls, Buf *out);
char *mangle_dynvar_name(const char *name);
char *mangle_field_name(const char *name);
/* separator-fold-collides-emitted-c-names: injective spelling for ADT and
 * constructor NAMES (typedefs, ctor symbols, member paths, drop glue). */
char *mangle_adt_name(const char *name);
char *mangle_ctor_symbol(const struct AdtDef *adt, const char *ctor_name);
/* duplicate-ctor-names-collide-in-emitted-c: program-wide census of constructor
 * names, so an UNAMBIGUOUS one keeps its bare-name alias for hand-written
 * inline C.  Fed from elab_register_adt_def; see emit_core.c. */
void ctor_census_reset(void);
void ctor_census_snapshot(struct AdtDef *const *defs, uint32_t n_defs);
bool ctor_base_name_is_unique(const char *mangled_ctor_name);
const struct AdtDef *ctor_census_find_adt(const char *name);
void emit_ctor_bare_alias(Buf *out, const struct AdtDef *def,
                          const struct CtorDef *ctor);
char *adt_field_member_path(const AdtDef *def, const CtorDef *ctor, uint32_t fi);
void emit_heap_ctor_body(Buf *out, const AdtDef *def, const CtorDef *ctor,
                         const char *c_name, bool flat,
                         const bool *wide_box, const char *const *val_ctype);
char *raw_name_for_binding(const Binding *b);
/* A defer thunk's env member for capture `j`: its binding's raw name, made
 * unique (`_dN`) when an earlier capture has the same one -- two shadowing
 * `let` bindings of one name, which a compiler-built drop may read both of. */
char *defer_env_field_name(Binding *const *captures, uint8_t n, uint8_t j);
char *gen_field_name(const Binding *b);
size_t binding_module_prefix(const Binding *b, char *out, size_t cap);
char *emit_call_name(EmitCtx *ctx, const Expr *call, const Binding *b);
/* MB2.5 (constrained-hkt-forall-mode-b-plan): true when `call` is a class-method
 * call inside a dict-clone body that dispatches through the runtime dict param
 * (the same condition emit_call_name uses to route the call through
 * `((void **)dict)[slot]`).  Such a call speaks the carrier ABI end to end -- the
 * dict slot stores the carrier instance method -- so any by-value aggregate
 * marshalling (M7 spec matching, carrier->concrete arg deref) must be suppressed
 * on it; the aggregate box/unbox happens at the caller (poly-carrier) boundary. */
bool emit_call_is_dict_param_dispatch(EmitCtx *ctx, const Expr *call);
/* forall-dict-pass-multi-constraint-hkt-plan (Task 1.4): index of the dict slot
 * whose class owns the method call, or -1 when it is not a dict-param dispatch. */
int emit_call_dict_param_dispatch_index(EmitCtx *ctx, const Expr *call);
/* forall-dict-pass-nested-mapper-general-plan (Phase 1): index of the captured
 * env-dict slot whose class owns the method call, or -1 when it is not an
 * env-dict dispatch. */
int emit_call_dict_env_dispatch_index(EmitCtx *ctx, const Expr *call);
/* colored-generic-tyvar-elemented-param-sig-rejects: true when `call` is being
 * emitted inside a spec (ctx->current_abi_specialization) and at least one of
 * its arguments is STILL ABSTRACT once resolved through that spec -- the
 * active outer is an ERASED carrier clone (the one the ABI scan mints for an
 * unpinned call of a colored generic, `bump__spec__int64_t_int64_t` for
 * `(bump (none))`), and this call rides the int64 carrier under it.  The
 * cross-spec fallbacks in emit_call_name / find_matched_abi_spec, which adopt
 * a sibling spec's recorded clone when nothing is recorded under the active
 * outer, must not fire for such a call: the sibling is a by-value clone
 * (`ok___spec__bool_tur_adt_Result__int__cstr`) recorded under the PINNED
 * sibling, and handing it the carrier word is a cc type error.  An exact
 * per-outer recording is unaffected. */
bool emit_call_abstract_under_active_spec(EmitCtx *ctx, const Expr *call);
/* The per-expression form: `e`'s type, resolved through the active spec, still
 * mentions a type variable -- so `e` is an erased carrier word here, whatever
 * its declared shape (`(Option A)`) looks like structurally.  A by-value spill
 * of such a value is a spill of an int64 as a struct: the arg-bridge repr
 * shadow's "want=concrete got=carrier-i64". */
bool emit_expr_abstract_under_active_spec(EmitCtx *ctx, const Expr *e);
/* GHE struct-receiver: true when a constrained-generic method call re-resolved
 * in the active ABI spec targets a struct/ADT-receiver instance whose method
 * takes the receiver by `const T *`, so the by-value receiver arg must be passed
 * by address.  Defined in emit_core.c. */
bool emit_reresolved_receiver_is_by_ptr(EmitCtx *ctx, const Expr *call);
bool emit_reresolved_param_is_by_ptr(EmitCtx *ctx, const Expr *call, uint32_t i);
char *name_for_binding(EmitCtx *ctx, const Binding *b);
void emit_c_string(Buf *out, StrSlice s);
char *atom_nil(void);
char *atom_bool(bool b);
char *atom_int_typed(int64_t i, TypeKind k);
char *atom_float32(double f);
char *atom_float(double f);
char *atom_var(EmitCtx *ctx, const Binding *b);
char *callee_name_for_binding(EmitCtx *ctx, const Binding *b);
/* The clone of generic fn value `b` interned under the active specialization's
 * bindings (emit_abi_scan_fn_values), or NULL. */
char *emit_fn_value_spec_clone(EmitCtx *ctx, const Binding *b);
char *atom_cstr(StrSlice s);
char *emit_builtin(EmitCtx *ctx, Buf *body, const Expr *e);
void emit_dict_name(char *buf, size_t buflen, const TypeClassInstance *inst);
void collect_defined(const Expr *e, Binding ***defs, uint32_t *ndefs, uint32_t *cdefs);
Binding **collect_handle_captures(const Expr *body, uint32_t *n_out);
/* Does `t` mention a type variable anywhere (through applications)? */
bool emit_abi_type_is_open(const struct Type *t);
/* May a call recorded only under a sibling outer spec borrow that spec's
 * clone here, as far as its type bindings say?  They must resolve under the
 * active spec to the clone's (emit_core.c). */
bool cross_spec_clone_bindings_fit_call(struct EmitCtx *ctx, const struct Expr *call,
                                        const char *clone_name);
/* True when `call` dispatches through a runtime dict slot that returns the
 * int64 word (see dict_slot_result_is_word_scalar). */
bool emit_call_dispatches_word_result(struct EmitCtx *ctx, const struct Expr *call);

/* ------------ emit_module.c: program assembly, preamble, signatures, monomorphization ------------ */
/* VBM3: append the `<lens>__mono_<hash>` symbol (shared by the by-value lens
 * body emit and the poly-call redirect). */
void emit_vl_mono_name(Buf *out, const char *lens_name, unsigned long long hash);
/* CM2: append the `<consumer>__lens_<lenshash>` consumer-clone symbol (shared by
 * the clone emit and the CM3 call-site rewrite). */
void emit_vl_consumer_mono_name(Buf *out, const char *consumer_name,
                                unsigned long long lens_hash);
/* gcc14-int-conversion (carrier-representation-tracking): a side table recording
 * the ACTUAL emitted C parameter-type string of each function, keyed by emitted
 * C name.  Populated from the forward-declaration pass (ground truth, since the
 * monomorphized source type collides between a generic carrier-ABI callee and a
 * concrete-pointer callee).  A call site consults it to bridge int64<->pointer
 * against what the callee's signature really is.  emit_sig_reset() clears it at
 * the start of each program emission. */
void emit_sig_reset(void);
/* Changes on every emit_sig_reset; never 0. */
uint32_t emit_sig_epoch(void);
void emit_sig_record_param_ctype(const char *cname, uint32_t idx, uint32_t n_params,
                                 const char *ctype);
const char *emit_sig_lookup_param_ctype(const char *cname, uint32_t idx);
int emit_sig_lookup_n_params(const char *cname);
/* ok-nil-lowercase-miscompiles: the C spelling of a PARAMETER whose type is
 * `pc`.  `nil` c-names to `void`, which no parameter can be -- `(ok nil)`
 * monomorphised `ok` at `A := nil` as `ok__spec__..._void(void x)`.  A nil
 * parameter rides the int64 word slot a nil payload already uses
 * (adt_field_c_type), and a call site passes it 0 (emit_nil_arg_word). */
static inline const char *emit_param_c_spell(const char *pc) {
    return (pc && pc[0] == 'v' && __builtin_strcmp(pc, "void") == 0) ? "int64_t" : pc;
}
void ensure_musttail_macro(EmitCtx *ctx);
/* r7rs-raise-musttail-fails-under-clang-x86-64: write the self-reference a
 * function making a `TUR_MUSTTAIL` call needs ahead of that call (see the
 * definition). */
void emit_musttail_self_pin(Buf *body, int indent, const char *cname);
/* r7rs-type-errors-are-uncatchable-panics: write the raising cast check a
 * Scheme cast calls (once per unit). */
void ensure_r7rs_cast_helper(EmitCtx *ctx);
/* S1 (jit-engine-plan section 4): the same side table's return-type half.  A
 * call site consults it to name the type of a hoisted call temp outright,
 * instead of emitting GNU C's `__auto_type` -- which c2mir cannot parse at all
 * and which accounts for 193 of the 256 full-corpus JIT failures. */
void emit_sig_record_ret_ctype(const char *cname, uint32_t n_params,
                               const char *ctype);
const char *emit_sig_lookup_ret_ctype(const char *cname);
void emit_localvar_reset(void);
void emit_localvar_record_ctype(const char *cname, const char *ctype);
const char *emit_localvar_lookup_ctype(const char *cname);
/* Scope a recording to one emitted function (see emit_module.c): the name's
 * previous spelling, and its restoration. */
char *emit_localvar_save_ctype(const char *cname);
void emit_localvar_restore_ctype(const char *cname, char *prev);
/* inline-c-option-carrier-box-leaks: the owned-carrier side table.  A call
 * temp holding a carrier box an inline-C body malloc'd is marked here, and the
 * carrier->concrete bridge frees the box after copying its contents out.  See
 * the table's comment in emit_module.c. */
void emit_owned_carrier_mark(const char *cname);
bool emit_owned_carrier_is(const char *cname);
void emit_owned_carrier_byval_mark(const char *cname);
bool emit_owned_carrier_byval_is(const char *cname);
void emit_owned_carrier_byval_clear(const char *cname);
bool emit_call_takes_nested_sum_elem(EmitCtx *ctx, const Expr *e);
char *emit_let_hoist_mark_take(const Expr *e, const char *iv);
void emit_let_hoist_mark_give(char *hoist_src, const char *bn);
/* Does a sum's owned carrier box nest a sum's builder box in its payload word
 * (the readback the owned-carrier bridge then runs)?  emit_core.c. */
bool emit_nested_sum_box_applies(EmitCtx *ctx, Type concrete_ty);
void emit_owned_carrier_clear(const char *cname);
/* An owned carrier temp of a take headed into a non-retaining reader: the
 * bridge that copies it out queues the copy's payload box for the free after
 * the reader (emit_vsp_pending_push).  The type is the take's own. */
void emit_owned_carrier_payload_mark(const char *cname, Type t);
bool emit_owned_carrier_payload_take(const char *cname, Type *out);
void emit_vsp_pending_push(EmitCtx *ctx, const char *name, Type t);
bool emit_call_result_is_owned_carrier(EmitCtx *ctx, const Expr *e, const char *ret_ct);
/* CE2: raw Vec slot-word temps (see emit_module.c). */
void emit_slot_word_mark(const char *cname);
bool emit_slot_word_is(const char *cname);
/* CE2: true when `e` is a call to one of the container reads that hands back
 * the RAW slot word -- the value the slot holds verbatim, which for a CE_BOX
 * element is the element's heap-box pointer and for a CE_WORD element is the
 * value itself.  One fact, consulted wherever such a word has to be recognised
 * before it is used as if it were the element: the hoist that marks the temp
 * (emit_expr.c) and the spec return bridge (emit_fns.c).  `vec-get-byval` is
 * deliberately absent -- its own body already ascribes the word back to the
 * element, so it hands back the element, not the slot. */
bool emit_call_is_raw_slot_read(const struct Expr *e);
/* S1 (jit-engine-plan section 4): true when an emitted C type NAME denotes a
 * scalar -- any pointer, or one of the primitive/stdint spellings the emitter
 * produces.  Anything else (a struct typedef such as `Option__int` or
 * `tur_adt_Vec__int`) is reported as non-scalar.
 *
 * Deliberately conservative in that direction: the only consumer picks between
 * `((T)0)` and `(T){0}`, and `(T){0}` is what every site emitted before, so a
 * false "aggregate" verdict is a no-op while a false "scalar" verdict would be
 * a miscompile. */
bool emit_c_type_is_scalar(const char *cname);
/* S1: a zero of `cname`, spelled so c2mir accepts it.  `((T)0)` for scalars,
 * `(T){0}` for aggregates.  Returns a malloc'd string the caller frees.
 *
 * A scalar compound literal is C99-legal and every cc takes it, but c2mir
 * rejects it outright ("braces around scalar initializer", c2mir.c:7781), and
 * the panic-propagation return emits one per hoisted call -- 75-139 per TU. */
char *emit_c_zero_of(const char *cname);
/* `#lang r7rs`: main's first statement, re-entering on a big stack (emit_module.c). */
void emit_main_deep_stack_prologue(Buf *out);
/* r7rs-heap-frames-plan: on (graduated 2026-10-25) unless the compile-time
 * hatch TUR_R7RS_SEGMENTED_STACK=0 is set (emit_module.c). */
bool emit_seg_stack_wanted(void);
bool emit_fn_def_is_monomorphic(const FnDef *fd);
/* Phase 5 dead-instance elimination: is this HKT typeclass instance live (any
 * method base directly referenced)?  Used to skip dead instances' dict + bases
 * in lockstep.  Defined in emit_module.c. */
bool emit_instance_is_live(const struct EmitCtx *ctx, struct TypeClassInstance *inst);
/* saffron-lang-plan S9 (D8 piece 3c): should this instance get a runtime
 * registry row, and under which `any` tag?  True only when the saffron
 * experiment is on and the receiver's id is one this TU actually widens.
 * Defined in emit_module.c; called from the dict-singleton emission so the row
 * and the symbol it names are written together. */
bool emit_instance_dispatch_tag(struct EmitCtx *ctx, struct TypeClassInstance *inst,
                                int64_t *out_tag);
bool emit_instance_dispatch_recv_type(struct EmitCtx *ctx, struct TypeClassInstance *inst,
                                      Type *out);
void emit_note_instance_row(struct EmitCtx *ctx, const char *cls, int64_t tag,
                            const char *dict_symbol);
/* Emits the recorded rows + their chunk registration.  Call LAST, after every
 * dict singleton the rows take the address of. */
void emit_instance_row_table(struct EmitCtx *ctx, struct Buf *out);
/* A global whose value is a THIN function (a top-level lambda) is declared as
 * a C function pointer `R (*g)(A...)`; true and the spelling's parts when the
 * binding is one (caller frees *args_out).  emit_module.c. */
bool emit_global_def_thin_fnptr(const Binding *b, const char **ret_out, char **args_out);
/* struct-of-closures monomorphization: find the inner-closure body spec (the
 * primary inner_closure_spec_idx or one of the extra struct-of-closures links)
 * of outer spec `cur` whose lifted-fn binding is `binding`.  NULL when none
 * matches.  The EX_CLOSURE construction and thunk-call emit sites use this to
 * pick the register-class-/layout-correct clone + suffixed env for EACH closure
 * a struct-of-closures return builds, not just the first. */
const EmitAbiSpecialization *emit_inner_closure_spec_for_binding(
        const EmitCtx *ctx, const EmitAbiSpecialization *cur,
        const Binding *binding);
/* WIN1: emit the binary-stdout prologue for a generated main(). Windows opens
 * stdout in text mode, which would turn every 
 into 
. */
void emit_win_binary_stdio_prologue(Buf *out);
void emit_main_args_block(Buf *out);
void emit_main_root_unwind_prologue(Buf *out);
bool use_typed_thunk_abi(Type result_type, Type *param_types, uint8_t n_params);
/* win64-aggregate-return: the result window where Win64 uses sret and SysV
 * uses registers (a concrete app monomorph, <= 16 bytes, not 1/2/4/8). */
bool type_app_result_win64_sret_only(Type t);
/* use_typed_thunk_abi with `win64_result` admitting that window in result
 * position; the plain form is this with false, so SysV is unchanged. */
bool use_typed_thunk_abi_ex(Type result_type, Type *param_types, uint8_t n_params,
                            bool win64_result);
char *ensure_typed_thunk_typedef(EmitCtx *ctx, Buf *out,
                                 Type result_type, Type *param_types, uint8_t n_params);
/* closure-typed-invocation-abi-plan: ensure a typed fat-shim exists for the
 * given closure signature, returning its C function name.  Returns NULL when
 * the signature is the all-int64_t carrier case (caller uses the preamble
 * __tur_fatshim<arity> shim instead) -- this keeps int64 fixtures churn-free. */
const char *ensure_static_fatbox(EmitCtx *ctx, const char *shim,
                                 const char *fnptr);
/* Same box with slot 0 chosen by the preprocessor: `win_shim` under _WIN32,
 * `sysv_shim` otherwise.  For the Win64 sret-only result window. */
const char *ensure_static_fatbox_dual(EmitCtx *ctx, const char *win_shim,
                                      const char *sysv_shim, const char *fnptr);
/* Emit the no-op drop glue the static / stack fat boxes carry as their
 * header, once.  False when there is nowhere to put it. */
bool ensure_fatbox_keep(EmitCtx *ctx);
bool ensure_osig_pin(EmitCtx *ctx);
bool elab_ownsig_pin_used(void);   /* elab_owned.c: the owned-sig pass wrote a tur_osig_closure_pin call */
/* elab_ownsig.c: the emitter registered a free of this lambda local (TUR-W0727 is then not said for it) */
void osig_note_base_free(const struct Binding *b);
void osig_note_base_kept(const struct Binding *b);
/* (... of the box of a sum or struct local, and with `glue` of the lambdas
 * in it: the whole of a value that holds no lambda, or with `glue`) */
void osig_note_base_box_free(const struct Binding *b, bool glue);
/* (... of every sum-of-lambdas field of a struct local: its drop walks
 * them all, or one goes out as the let's value and the rest are dropped) */
void osig_note_base_sum_fields(const struct Binding *b);
/* (asked by the emitter: a local the pass has no free for and frees no part
 * of -- the base compiler's free of its node is the only one) */
bool osig_local_has_no_free(const struct Binding *b);   /* ...or lowered it with no free registered */
bool ensure_polybox(EmitCtx *ctx);
bool ensure_polycopy(EmitCtx *ctx);
/* catch-unwind-aggregate-return-miscompiled: per-type boxing trampoline for an
 * aggregate-returning catch-unwind / catch-panic-of thunk. */
/* type-of-cast-kind-granularity: the `any` box tag for a type -- its TypeKind
 * for a primitive, an interned per-monomorph id for a struct/ADT. */
int64_t emit_any_type_id(EmitCtx *ctx, Type t);
/* saffron-lang-plan S5: emit the dynamic operator runtime into this TU's
 * file-scope buffer, once.  Called from the three EX_DYN_* emitters rather than
 * from the preamble, so a program with no dynamic operator carries no dynamic
 * runtime.  Lands in `thunk_typedefs`, which precedes the forward decls, so the
 * helpers are declared before any body can call them. */
void ensure_saffron_dyn_runtime(EmitCtx *ctx);
void ensure_any_carrier_bridge(EmitCtx *ctx);
/* hkt-generic-none-to-typed-param-segfaults: name of a NULL-safe carrier ->
 * by-value unbox for a sum whose tag-0 constructor is nullary (emitted on
 * demand), or NULL when `t` is not such a sum. */
const char *ensure_agg_unbox_nullsafe(EmitCtx *ctx, Type t, const char *cname);
/* Emit the per-program name table `__tur_any_name_ext` for the ids allocated
 * above.  Always emitted (a stub when none were), since the preamble
 * forward-declares it. */
void emit_any_type_name_table(EmitCtx *ctx, Buf *out);
bool adt_def_has_localowned_glue(const AdtDef *def);
const char *ensure_catch_box_shim(EmitCtx *ctx, Type result_type);
/* ... and the float-return half, which returns the value's BITS. */
const char *ensure_catch_bits_shim(EmitCtx *ctx, Type result_type);
char *ensure_typed_fatshim(EmitCtx *ctx,
                           Type result_type, Type *param_types, uint8_t n_params);
/* ... with `win64_result` widening the result gate to the Win64 sret-only
 * window.  The plain form is this with false. */
char *ensure_typed_fatshim_ex(EmitCtx *ctx,
                              Type result_type, Type *param_types, uint8_t n_params,
                              bool win64_result);
/* arrow-struct-typed-arrow-abi: the erased-carrier fatshim used when the typed
 * shim is declined but a parameter is a wide by-value aggregate -- slot 0 keeps
 * the `int64_t (*)(void *, int64_t...)` spelling the erased call site casts to,
 * unboxing each b4box parameter and boxing a wide result.  NULL when the
 * signature is not in that set (the generic `__tur_fatshim<arity>` stands). */
bool carrier_fatshim_applies(Type result_type, const Type *param_types,
                             uint8_t n_params);
char *ensure_fat_word_adapter(EmitCtx *ctx, const char *rc,
                              const char **pc, uint8_t n);
char *ensure_fat_word_adapter_ex(EmitCtx *ctx, const char *rc,
                                 const char **pc, uint8_t n, bool bare);
void emit_scalar_word_conv(Buf *out, const char *from, const char *to,
                           const char *v);
char *ensure_named_call_adapter(EmitCtx *ctx, Buf *out, const char *callee,
                                const char *crc, const char **cpc,
                                const char *arc, const char **apc, uint8_t n);
Type emit_type_through_spec(EmitCtx *ctx, const Type *t,
                            const struct EmitAbiSpecialization *spec);
Type emit_type_through_adt_args(EmitCtx *ctx, const Type *t, const AdtDef *def,
                                const Type *args, uint8_t n_args);
char *ensure_call_adapter_ex(EmitCtx *ctx, Buf *out, const char *callee,
                             const char *crc, const char **cpc,
                             const char *arc, const char **apc, uint8_t n);
/* fn-with-fn-param-passed-as-value-segfaults: a wrapper over the named
 * function `fnptr` that takes each `tur_poly_fn_t` parameter as the fat
 * handle word and builds the carrier; NULL when it takes none. */
char *ensure_polyarg_wrapper(EmitCtx *ctx, const char *fnptr, uint32_t arity);
char *ensure_variadic_rest_fatshim(EmitCtx *ctx, Type result_type,
                                   Type *param_types, uint8_t n_params,
                                   const char *rest_c);
char *ensure_carrier_fatshim(EmitCtx *ctx,
                             Type result_type, Type *param_types, uint8_t n_params);
/* typed-list-byvalue-adt-element-unboxed: box a by-value aggregate result
 * for a consumer reading it as the word.  `slot` is EMIT_ADAPT_BARE_SLOT1 or
 * EMIT_ADAPT_FAT_SLOT1; NULL when the signature does not qualify. */
char *ensure_boxres_word_adapter(EmitCtx *ctx, Buf *out, const char *slot,
                                 Type result_type, const char *crc,
                                 const char **cpc, const char **apc, uint8_t n);
/* hkt-generic-forwarded-bind-continuation-segfaults: slot-0 shim that boxes a
 * by-value aggregate result into the carrier for an erased-result sink; NULL
 * when the signature does not qualify.  Caller-owned name. */
char *ensure_boxres_fatshim(EmitCtx *ctx,
                            Type result_type, Type *param_types, uint8_t n_params);
char *ensure_nilres_fatshim(EmitCtx *ctx, Type *param_types, uint8_t n_params);
char *ensure_boxres_fatshim_ex(EmitCtx *ctx, Type result_type,
                               Type *param_types, uint8_t n_params,
                               bool inner_is_fat);
/* constrained-byval dispatch: ensure a carrier-adapter witness dict exists for a
 * by-value struct payload boxed into a constrained existential, returning the
 * dict's base name (caller references `&<name>_singleton`).  Each method slot is
 * a thunk taking the receiver as the int64 carrier (the heap-box pointer),
 * dereferencing it to the concrete struct, and forwarding to the real instance
 * method through its dict singleton -- so EX_EXISTS_DISPATCH's carrier ABI lines
 * up with the instance's by-value-struct ABI.  Returns NULL when the instance is
 * not adaptable this way (a method that returns the class variable needs an
 * inverse re-box that is not implemented); the caller then falls back to the
 * real dict. */
char *ensure_exists_byval_witness_dict(EmitCtx *ctx,
                                       const TypeClassInstance *inst,
                                       Type payload_ty);
/* M7 carrier-spill shim: a poly thunk (`real_fn`) that RETURNS a by-value
 * aggregate (e.g. a Monad continuation returning `Option__int`) cannot be cast
 * to the int64 `tur_poly_fn_t.fn` ABI without corrupting the struct return.
 * Emit a wrapper `int64_t shim(void*__e, P0..) { Aggr r = real_fn(__e, a0..);
 * void*p=malloc(sizeof r); memcpy(p,&r,sizeof r); return (int64_t)p; }` so the
 * aggregate is boxed to the int64 carrier (layout-compatible with the carrier
 * the consumer reads back).  Returns the shim name, or NULL when result_type is
 * not a by-value aggregate (the plain int64 carrier needs no shim). */
char *ensure_aggregate_spill_shim(EmitCtx *ctx, const char *real_fn,
                                  Type result_type, Type *param_types,
                                  uint8_t n_params);
/* nested-bind-over-result-typed-boundary: the fat-closure twin of the above.
 * A CAPTURING continuation has no named wrapper, so the shim is keyed on the
 * signature and reads the real entry point out of the closure env's `__fn`
 * slot (offset 0) at run time.  Returns the shim name, or NULL when the return
 * already rides the int64 carrier or a param is not int-register-class. */
/* Adapter for a `:fn` value carried as a BARE C function pointer (a let-bound
 * non-capturing lambda) rather than a closure box.  Stashes the pointer in the
 * tur_poly_fn_t env slot and casts it back to its env-less signature.  See the
 * definition in emit_module.c. */
char *ensure_bare_fnptr_poly_shim(EmitCtx *ctx, Type result_type,
                                  Type *param_types, uint8_t n_params,
                                  bool erased_result, bool boxed);
/* narrow-closure-result-read-through-int64-carrier: the C spelling of a fat
 * closure's slot-0 RESULT (a narrow integer is widened to int64_t), and the
 * widening wrapper a capturing closure's slot 0 holds for such a result.  See
 * emit_module.c. */
const char *thunk_result_slot_c_name(Type t);
const char *thunk_param_slot_c_name(Type t);
const char *thunk_param_def_c_name(Type t);
const char *thunk_result_slot_c_spelling(const char *rc);
char *ensure_closure_slot0_widen(EmitCtx *ctx, Buf *out, const char *thunk_sym,
                                 Type result_type, Type *param_types,
                                 uint8_t n_params);
char *ensure_fat_aggregate_spill_shim(EmitCtx *ctx, Type result_type,
                                      Type *param_types, uint8_t n_params);
/* erased-float-carrier: shims that carry a float-class param/result of a poly
 * thunk as its BITS in the int64 carrier at the positions an erased typeclass-
 * method sink reads as int64 (`erased_mask` bit i / `erased_result`).  The
 * named form wraps `real_fn` (a __poly_ wrapper); the fat form is keyed on the
 * signature and reads the closure's `__fn` out of slot 0 of its env.  Both
 * return NULL when no erased position is float-class (the plain wrapper /
 * typed thunk already agrees with the consumer).  Defined in emit_module.c. */
char *ensure_poly_float_carrier_shim(EmitCtx *ctx, Type result_type,
                                     Type *param_types, uint8_t n_params,
                                     uint64_t erased_mask, bool erased_result);
char *ensure_float_carrier_shim(EmitCtx *ctx, const char *real_fn,
                                Type result_type, Type *param_types,
                                uint8_t n_params, uint64_t erased_mask,
                                bool erased_result);
char *ensure_fat_float_carrier_shim(EmitCtx *ctx, Type result_type,
                                    Type *param_types, uint8_t n_params,
                                    uint64_t erased_mask, bool erased_result);
/* E2 (fat-closure fn-value threading): ensure a `<wrapper>__cps` twin exists for
 * a poly-wrap thunk boxing an effectful named fn, DK-threading its call through
 * the direct->CPS registry.  Returns the malloc'd twin name (caller uses it for
 * the tur_poly_fn_t.fn_cps slot), or NULL when already emitted. */
const char *emit_fn_value_clone_for_current_spec(EmitCtx *ctx, const Binding *vb);
char *ensure_poly_wrap_spec_variant(EmitCtx *ctx, const char *inner_clone,
                                    uint32_t arity);
char *ensure_poly_wrap_cps_thunk(EmitCtx *ctx, const char *wrapper_name,
                                 const char *inner_fn, const Type *inner_ty,
                                 uint32_t n_lead_ignore, bool carrier_result);
char *ensure_fncps_env_dispatch(EmitCtx *ctx, const Type *lifted_ty);
/* poly-to-fat-typed-shim-plan: ensure a typed poly-to-fat shim exists for the
 * given (result, arg0..argN) method signature, returning its C function name.
 * Returns NULL for the all-int64_t carrier case (caller uses the preamble
 * __tur_poly_to_fat<N> shim instead), keeping int64 poly boxes churn-free. */
char *ensure_typed_poly_to_fat(EmitCtx *ctx, Type result_type,
                               const Type *arg_types, uint32_t n_args);
/* erased-float-carrier: the typed poly-to-fat shim for a box whose stored thunk
 * speaks the int64 carrier at `erased_mask` / `erased_result` (a method param
 * `g : (fn [a] b)` inside the ERASED instance base body, where the pack site
 * bridged a float-class wrapper through its bits).  Bridges those positions
 * back from bits to the sink's native float type; the rest forward as the
 * plain typed shim does.  Returns NULL when no erased position is float-class
 * (the plain typed shim already matches). */
char *ensure_typed_poly_to_fat_erased(EmitCtx *ctx, Type result_type,
                                      const Type *arg_types, uint32_t n_args,
                                      uint64_t erased_mask, bool erased_result);
/* dead-base-thunk-chain-references-undefined-ctor: register a suffix-less
 * reference to the (never-defined) base ctor of a heap parametric ADT, and
 * flush the accumulated static trap definitions into a pre-body band.  See
 * the EmitCtx.dead_base_ctor_* comment. */
void emit_note_dead_base_ctor(EmitCtx *ctx, const char *mangled, uint32_t n_args,
                              const AdtDef *def);
void emit_flush_dead_base_ctor_traps(EmitCtx *ctx, Buf *out);

/* ------------ emit_expr.c: expression-position emission ------------ */
/* RM3 R4 (docs/archive/regions-plan.md): the region boundary, shared with the
 * CPS emitter.  `emit_binding_is_region_scope` is the callee test (and is false
 * with the flag off, so both call sites are inert by default);
 * `emit_region_scope_reclaims` is the STATIC lock -- true when the bracket's
 * result type provably cannot transitively reach a region-allocated node, which
 * is the only condition under which a generation may be rewound rather than
 * retired.  Exported so the direct path and the CPS path ask ONE walk: a
 * `bt-scope` inside a CPS-lowered function never reaches emit_value, and two
 * copies of this question would drift. */
bool emit_binding_is_region_scope(const struct Binding *b);
bool emit_region_scope_reclaims(struct EmitCtx *ctx, const struct Type *t);
/* region-lock-hardening follow-up: true when a value of this type, as one
 * word, can BE region memory -- a `:heap` node or a by-value aggregate whose
 * inline words hold one, and never a malloc-backed collection handle.  The
 * filter for the inline-C parameter note; see emit_expr.c for why it is
 * narrower than the result lock. */
bool emit_region_word_can_be_node(struct EmitCtx *ctx, const struct Type *t);
/* `(panic msg)` at `span`: tur_panic_at with the source location (emit_expr.c). */
void emit_panic_call(Buf *body, Span span, const char *msg);
/* `(panic-with payload)`: tur_panic_with(tag, payload, file, line) at the
 * SOURCE position (the file's base name and span.line), as emit_panic_call
 * does for `panic`. */
void emit_panic_with_call(Buf *body, Span span, int type_tag, const char *payload);
bool emit_str_is_bare_ident(const char *s);
/* cps-let-binder-bridge-lacks-position-check: the single position-level test --
 * is `v` a bare identifier whose RECORDED emitted C type is exactly
 * `want_ctype`, and is that type a by-value aggregate?  Shared by every
 * carrier->concrete bridge so the copies cannot drift.  See emit_expr.c. */
bool emit_value_is_recorded_as(const char *v, const char *want_ctype);
/* result-nil-ok-payload-emits-void-field: the C type for a match-arm binder.
 * type_c_name answers "void" for `nil`, which no local can be declared as;
 * a `nil` payload's slot is the int64 adt_field_c_type gives it.  Shared by the
 * direct emitter's three binder sites and emit_cps_ir.c's mirror.  Defined in
 * emit_expr.c. */
const char *match_binder_c_type(const Type *t);
/* cps-edge-walk-misses-nodes-and-colored-frames-leak: fire ONE pending drop
 * the direct emitter's argument hoist queued (a fresh sum-carrier box, an owned
 * `any`, or a by-value monomorph whose arm holds a boxed value struct) at a
 * site the CPS emitter chooses -- the statement after the CPS call that
 * consumed the atom.  `kind` is 0 = sum box (emit_carrier_sum_free), 1 = any
 * (`__tur_any_drop`), 2 = boxed value-struct payload.  `name` is any C
 * expression naming the value; it is parenthesised where the walk needs it. */
void emit_pending_drop_stmt(EmitCtx *ctx, Buf *body, int kind, const char *name, Type t);
void emit_pending_drops_discard(EmitCtx *ctx, const uint32_t m[3]);
int  emit_sum_box_drop_kind(EmitCtx *ctx, const char *ctype, Type t);
bool emit_call_owes_sum_drop(EmitCtx *ctx, const Expr *e);
/* global-def-store-misses-int-ptr-bridge: the int64<->pointer bridge for a
 * STORE (module-level def init, thread-local init return, `set!`).  Returns a
 * malloc'd bridged spelling of `iv` or NULL when no bridge is needed. */
char *emit_store_int_ptr_bridge(EmitCtx *ctx, const char *target_c,
                                const char *iv, const struct Expr *init);
/* cps-body-panic-not-propagated: the per-call-site panic-signal check.  Emits
 * `if (tur_panicking) return <zero of ctx->current_fn_ret_ctype>;` (firing the
 * function's open defer frames first), or `break` inside the stackless
 * trampoline.  Shared with the CPS emitter, whose own cps->direct call sites
 * bypass emit_value and so bypassed the check. */
void emit_panic_signal_return(EmitCtx *ctx, Buf *body);
/* heap-sum-generic-never-specialized: `t` with every open slot (a parameter a
 * constructor application left unfixed) grounded to the int carrier. */
Type emit_ground_open_slots(EmitCtx *ctx, Type t, bool *changed);
/* Increment 4 stage 3 (repr-decision-function-plan): the shadow instrument,
 * shared across emitting TUs.  `repr_form_from_cty` recovers the ReprForm a
 * site ACTUALLY chose from the C type it declared (`cty`), given the type's
 * own C spelling (`own_cty`); `repr_shadow_report` prints one `repr-shadow`
 * line when that disagrees with `repr_of`'s intended protocol.  Neither ever
 * changes a decision -- the shadow is measurement only. */
ReprForm repr_form_from_cty(Type resolved, const char *own_cty,
                            const char *cty);
void repr_shadow_report(const char *site, ReprPosition pos, Type resolved,
                        ReprForm want, ReprForm got, const char *cty);
/* instance-method-return-carrier-bridge: every tail leaf of `e` already emits a
 * by-value concrete carrier-ABI aggregate (post-M2 ^construct spec, make-struct
 * literal, by-value var).  Gates off the carrier->concrete return deref so an
 * already-by-value producer is not dereferenced as a heap pointer.  Defined in
 * emit_expr.c. */
bool fn_body_tail_emits_byvalue_carrier_abi(struct EmitCtx *ctx, const struct Expr *e);
Type fn_body_tail_byvalue_carrier_type(struct EmitCtx *ctx, const struct Expr *e);
/* tail-recursive-let-drops-carrier-bridge: must this `let` binding's
 * initialiser be bridged from the int64 carrier into a by-value aggregate, and
 * into WHICH type?  Returns TY_UNKNOWN when no bridge applies.  Shared by
 * emit_let_value, emit_letrec_value (which held byte-identical copies) and
 * emit_tail's inline tail-position `let` arm (which held none, and so did not
 * compile).  Defined in emit_expr.c. */
Type emit_let_init_carrier_bridge_type(struct EmitCtx *ctx,
                                       const struct Expr *init,
                                       const char *bind_c, const char *iv);
/* let-bound-erasing-ascription-int-to-pointer: is this `let` binding a
 * pointer-represented binder initialised by an ascription whose innermost value
 * is the int64 carrier word (`(let [v (:: words (Vec int))] ...)`)?  Such an
 * init wants `(T)(intptr_t)(word)`.  Same three sites as the function above.
 * Defined in emit_expr.c. */
bool emit_let_init_is_erased_word_to_ptr(struct EmitCtx *ctx,
                                         const struct Expr *init,
                                         const char *bind_c);
/* Value-side chokepoint core (carrier<->concrete): given a binding that is a
 * parameter of the active ABI specialization, recover its monomorphized concrete
 * type from `current_abi_specialization->arg_types[]`.  Returns false when there
 * is no active spec or the binding is not one of its params.  This is the single
 * sanctioned `params[pi] == b -> arg_types[pi]` recovery; every emit site that
 * needs a spec-param's concrete type must route through it (directly, or via
 * emit_var_spec_arg_type for an EX_VAR) instead of re-rolling the loop locally.
 * Defined in emit_expr.c. */
bool emit_spec_arg_type_for_binding(EmitCtx *ctx, const struct Binding *b,
                                    Type *out);
/* generic-affine-local-never-dropped: the body an EX_DEFER runs in the active
 * specialization -- its own body, or for a type-variable local's scope-exit
 * drop (defer_.spec_drop_of) the spec's Drop-method call, or NULL when there is
 * nothing to run here.  Every emit site that runs a defer body goes through it.
 * Defined in emit_core.c. */
const struct Expr *emit_defer_body(EmitCtx *ctx, const struct Expr *d);
/* G6: true when a call's result type and a candidate spec's result type are
 * distinct PRIMITIVE kinds, or (capturing-thunk-returning-heap-field-record-
 * garbles-int) are both concrete and spell different C types -- a return-
 * differentiated sibling spec that the by-args lookup must not match.  Every
 * by-args spec matcher on the direct path consults this one predicate so they
 * cannot drift; the CPS emitter's find_mono_clone_for_call carries the same
 * rule for its arms.  Defined in emit_expr.c. */
bool emit_spec_result_mismatch(EmitCtx *ctx, Type call_result, Type spec_result);
/* True when `e` is a bare read of a pass-by-pointer binding (a `const T *`
 * parameter or match binder registered by emit_pbp_push).  emit_expr.c. */
bool emit_expr_is_pbp_param(EmitCtx *ctx, const Expr *e);
/* The pending-drop bracket for a call at STATEMENT position (emit_stmt.c);
 * see emit_pending_drops_mark's comment in emit_expr.c. */
void emit_pending_drops_mark(EmitCtx *ctx, uint32_t m[3]);
void emit_pending_drops_drain(EmitCtx *ctx, Buf *body, const uint32_t m[3]);
/* sum-closure-payload-never-dropped, the CPS half (emit_expr.c): does the
 * let's binding `i` hold a sum whose live arm's closure nothing else reaches
 * (the direct emitter's scope-exit question), and the tag-dispatched
 * entry-boundary reap of that closure. */
bool  emit_let_binding_sum_closure_freeable(EmitCtx *ctx, const Expr *e, uint32_t i);
void  emit_sum_closure_payload_reap(EmitCtx *ctx, Buf *body, const char *name, Type t);
bool  emit_sum_closure_payload_reap_once(EmitCtx *ctx, Buf *body, const char *name, Type t);
/* cps-let-bound-sum-payload-box-leaks (emit_expr.c): does the let's binding
 * `i`, declared `bind_c`, own a fresh sum's boxed value-struct payload that
 * nothing outside the scope reaches; and that payload's reap-once release. */
bool  emit_let_binding_vsp_box_reapable(EmitCtx *ctx, const Expr *e, uint32_t i,
                                        const char *bind_c);
void  emit_vsp_payload_reap(EmitCtx *ctx, Buf *body, const char *name, Type t);
/* generic-sum-wide-struct-box-has-no-owner: the same, for the `let` local
 * emit_let_binding_vsp_box_reapable admits (a generic monomorph's wide-struct
 * box counts). */
void  emit_vsp_payload_reap_let(EmitCtx *ctx, Buf *body, const char *name, Type t);
/* sum-local-of-closure-struct-leaks: the reap above, each payload box whose
 * struct owns closures released through the struct's drop glue
 * (__dk_reap_glue_once), when emit_let_binding_vsp_glue_reapable says the
 * local owns them. */
bool  emit_let_binding_vsp_glue_reapable(EmitCtx *ctx, const Expr *e, uint32_t i,
                                         const char *bind_c);
void  emit_vsp_payload_reap_glue(EmitCtx *ctx, Buf *body, const char *name, Type t);
bool fn_may_bounce(const struct FnDef *fd);
const struct FnDef *tb_static_tail_callee(const struct Expr *e);
void tb_register_fatbox(EmitCtx *ctx, const char *box, const char *fnptr);
void tb_register_thunk(EmitCtx *ctx, const char *thunk);
/* r7rs-lang-plan R6: register a boxed variadic fn type's id with its fixed
 * parameter count, for the dynamic call's rest packing. */
void dyn_register_variadic(EmitCtx *ctx, int64_t id, int fixed);
void emit_frame_push_defer(EmitCtx *ctx, Buf *body, const char *frame_var,
                           const Expr *it);
/* MB2 (constrained-hkt-forall-mode-b-plan): true when a function body tail is a
 * generic (tyvar-returning) call that emits as the int64 carrier and is NOT
 * resolved to a concrete by-value spec -- so a pointer-returning function must
 * bridge int64->pointer at its return.  Defined in emit_expr.c. */
bool emit_tail_call_returns_tyvar_carrier(EmitCtx *ctx, const Expr *e);
/* fn-value-fat-normalization (effect-row increment): fat-closure env struct +
 * drop glue at file scope, deduped via ctx->env_struct_names.  Called from the
 * EX_CLOSURE construction site (emit_expr.c) and from the CPS twin pre-pass
 * (emit_cps_ir.c), whichever runs first. */
void emit_closure_env_struct_and_glue(EmitCtx *ctx, Buf *out,
                                      struct Closure *closure,
                                      const Symbol *env_name,
                                      bool resolve_spec_params);
/* Register / read back the `__fn` field spelling an env struct was emitted
 * with (NULL = `int64_t`).  Every env-struct emit site registers; every
 * `__fn` assignment site reads, so the two cannot disagree. */
void emit_env_struct_register(EmitCtx *ctx, const Symbol *env_name,
                              const char *typedef_name);
const char *emit_env_struct_fn_typedef(EmitCtx *ctx, const Symbol *env_name);
void emit_env_struct_set_cap_ctypes(EmitCtx *ctx, const Symbol *env_name,
                                    const char *joined);
char *emit_env_struct_cap_ctype(EmitCtx *ctx, const Symbol *env_name,
                                uint32_t cap_idx);
/* async-await-payload-is-int64-only / generator-yield-payload-is-int64-only:
 * the C expression storing a value of type `t` into an int64 word slot as its
 * bits (float pattern, pointer cast, scalar widen).  Returns a malloc'd string
 * the caller frees.  Defined in emit_expr.c. */
char *emit_word_slot_bits(const Type *t, const char *v);
/* any-struct-box-leak-per-widen: the predicate the `any` widen uses to decide
 * whether a payload is heap-boxed.  Exported so emit_any_type_id can intern the
 * same answer for the drop side -- one predicate, not two that can drift. */
bool emit_type_is_byvalue_adt(EmitCtx *ctx, Type t);
/* The lifted lambda of a closure EX_POLY_WRAP whose fat value gets a `fn_cps`
 * dispatcher (cps_ir_fncps_closure_sig_ok), or NULL.  Asked by the emitter that
 * fills the slot and by the analysis that relies on it (arg_fat_has_fn_cps). */
const Binding *emit_poly_wrap_fncps_closure(const Expr *pw);
char *emit_value(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_glued_sum_box_word(EmitCtx *ctx, Type ft, const char *slot);
/* any-struct-box-leak-per-widen: enclosing-scope `any` drops (see emit_expr.c). */
void any_scope_drops_push(EmitCtx *ctx, const char *name);
void any_scope_drops_pop(EmitCtx *ctx, uint32_t mark);
void emit_any_scope_drops(EmitCtx *ctx, Buf *body);
/* accumulate-and-return-self-tail-call-leaks: the token a loop-owned drop
 * spells for the word its `return` hands back (EmitCtx.cur_ret_word). */
#define TCO_LRET_TOKEN "__TUR_LRET__"
/* generic-sum-wide-struct-box-has-no-owner: the token a tail `let`'s hand-out
 * drop spells for the VALUE its `return` hands back -- `(v)`, or a zero of the
 * frame's return type where nothing is handed back (a back edge), whose boxes
 * match none. */
#define TCO_LRETV_TOKEN "__TUR_LRETV__"
/* Before a `return` of `*val` fires any_scope_drops: when an entry compares
 * against the returned word, bind `*val` to a temp of the frame's return type
 * unless it is already a plain name, and point cur_ret_word at it. */
void emit_ret_word_bind(EmitCtx *ctx, Buf *body, char **val);
void emit_scope_drop_entry(EmitCtx *ctx, Buf *body, const char *d);
/* any-struct-box-leak-per-widen: does let-binding `idx` hold an `any` whose
 * payload box that scope owns and may drop?  Exported because emit_tail emits a
 * tail-position `let` inline rather than through emit_let_value. */
bool let_binding_any_freeable(EmitCtx *ctx, const Expr *e, uint32_t idx);
/* union-tagged-union-c-emission 1b: the drop STATEMENT for a binding
 * `let_binding_any_freeable` greenlit -- `__tur_any_drop(x)` for an `any`, a
 * plain `free` of the untagged payload for a union (whose tag is a member index
 * the any-drop switch does not cover, and which the ownership rule proved is a
 * heap box).  The drop channels carry these rather than names so one channel
 * serves both.  Caller frees the returned string. */
char *let_binding_widen_drop_stmt(EmitCtx *ctx, const Expr *e, uint32_t idx);
/* owned-get-or-default-local-leaks: declare a container local's flag
 * (Binding.owned_ovf_flag) ahead of its init, live until the mark the
 * enclosing `let` restores. */
void emit_ovf_decl(EmitCtx *ctx, Buf *body, const Binding *b);
bool emit_ovf_live(const EmitCtx *ctx, const Binding *fb);
char *emit_let_binding_decl(EmitCtx *ctx, Buf *body, const Expr *e, uint32_t i,
                            const char *bn, char *iv, LetBindDecl *out);
/* Could let-binding `i` be given a scope-exit release by emit_let_value (other
 * than the `any` drop)?  Decided before emission, so it over-approximates the
 * two decisions that need the emitted declaration. */
bool let_binding_may_need_scope_free(EmitCtx *ctx, const Expr *e, uint32_t i);
/* generic-sum-wide-struct-box-has-no-owner: ...or only the drop of a local the
 * `let` hands out from some arms, `(let [h (Has ..)] (if c h (Gone)))`? */
bool let_binding_may_need_handout_free(EmitCtx *ctx, const Expr *e, uint32_t i);
/* sum-payload-box-leaks-at-match: is that release ONLY the value-struct
 * payload box (so a copying match on the binding is a read)? */
bool let_binding_scope_free_is_vsp_only(EmitCtx *ctx, const Expr *e, uint32_t i);
/* Push every scope-exit release emit_let_value would give let-binding `i` onto
 * the `any` scope-drop channel, which a tail path's backedge and every
 * `return` fire.  The caller has proved each use of the binding is a plain
 * scalar read (emit_fns.c, tco_let_refusal), so firing early is safe. */
void let_binding_push_scope_frees(EmitCtx *ctx, Buf *body, const Expr *e, uint32_t i,
                                  const LetBindDecl *d);
/* mut-glued-sum-local-set-leaks: a `^mut` local of a boxed-payload sum the
 * let hands out, every store fresh -- its stores free what they replace. */
void let_binding_register_vsp_handout(EmitCtx *ctx, const Expr *e, uint32_t i,
                                      const LetBindDecl *d);
void emit_temp_decl(EmitCtx *ctx, Buf *body, Type type, const char *name, const char *init_or_null);

/* ------------ emit_stmt.c: statement-position emission ------------ */
/* saffron-lang-plan S9 (D8 piece 4): emit this instance's uniform `(int64_t) ->
 * ret` shims and the table the registry row points at, then record the row.
 * Defined in emit_stmt.c, beside the dict emission it follows. */
void emit_instance_dyn_table(struct EmitCtx *ctx, struct TypeClassInstance *inst,
                             const char *dict_name, const char *type_suffix,
                             int64_t tag);
bool dict_slot_param_is_word_scalar(const struct TypeClass *tc, int slot,
                                    const FnDef *mi, uint32_t j);
bool dict_slot_result_is_word_scalar(const struct TypeClass *tc, int slot,
                                     const FnDef *mi, const char **impl_rc);
void emit_stmt(EmitCtx *ctx, Buf *body, const Expr *e);
void emit_while_stmt(EmitCtx *ctx, Buf *body, const Expr *e);
void emit_set_stmt(EmitCtx *ctx, Buf *body, const Expr *e);
void emit_set_deref_stmt(EmitCtx *ctx, Buf *body, const Expr *e);
void emit_set_field_stmt(EmitCtx *ctx, Buf *body, const Expr *e);
const char *emit_adt_byval_field_slot_c_type(const CtorField *f);

/* ------------ emit_fns.c: function-definition emission ------------ */
bool emit_inst_result_rides_carrier(EmitCtx *ctx, const FnDef *fd, const Type *rft);
/* M5 straddle (root cause C): every tail leaf of `e` is a carrier-int64
 * producer call (a ^construct helper or an __inst_ method).  Defined in
 * emit_fns.c; consumed there and in emit_module.c's forward-decl mirror. */
bool fn_body_tail_is_carrier_producer(const struct Expr *e);
/* CONV-S1 seam 4: does an inline-C body with declared result `rft` return that
 * result BY VALUE (the concrete aggregate) rather than through the int64
 * carrier?  This is the single question that decides an inline-C function's C
 * return type, so it must be asked the same way everywhere:
 *
 *   - emit_fns.c   -- emits the definition's signature
 *   - emit_module.c-- emits the matching forward declaration
 *   - emit_expr.c  -- decides whether a CONSUMER must bridge carrier->by-value
 *
 * The first two had hand-duplicated copies that had to be kept in lockstep; the
 * third inferred it from the type's shape and got it wrong for a by-value
 * result, deref-ing a value that was never a pointer.  Defined in emit_fns.c.
 * `rft` is the declared (unresolved) result type; pass body_is_inline_c so
 * callers that already computed it do not re-derive it. */
bool inline_c_returns_byvalue_adt(struct EmitCtx *ctx, bool body_is_inline_c,
                                  const Type *rft);
/* Register a binding as pass-by-pointer for the current function (emit_fns.c).
 * Parameters at fn entry, and the match binder that borrows a wide boxed
 * recursive field (emit_expr.c B3) rather than copying the node out. */
void emit_pbp_push(EmitCtx *ctx, Binding *b);
void tcg_reset_group_registry(void);
/* tests/check-emitted-float-conversions.py: record an inline-C (hand-written)
 * function's C name; emit_program writes the list as one trailing comment. */
void emit_note_inline_c_fn(const char *cname);
void emit_write_inline_c_fns(Buf *out);
void emit_fn_def(EmitCtx *ctx, Buf *file, const Expr *e);
/* owned-containers-plan P7: the glue dispatch tur-owned-drop-word calls. */
void emit_owned_glue_dispatch(EmitCtx *ctx, Buf *file, const char *dropw);
/* G4: reset the per-module shared-driver group registry. */
void gs_reset_group_registry(void);

/* ------------ emit_effects.c: effects/CPS expression emission ------------ */
/* Region C -- algebraic effects (EX_DEFECT, EX_PERFORM, EX_HANDLE, EX_RESUME,
 * EX_DISCONTINUE).  Expression-position emission only; emit_program runtime
 * fragments remain in emit_module.c. */
char *emit_effects_defect(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_effects_handle(EmitCtx *ctx, Buf *body, const Expr *e);
/* FH2-FH5: first-class handler values */
char *emit_effects_handler_lit(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_effects_compose_handlers(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_effects_resume(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_effects_discontinue(EmitCtx *ctx, Buf *body, const Expr *e);
/* Region A -- delimited / cloneable / serial continuations */
char *emit_effects_reset(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_effects_cloneable_reset(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_effects_shift(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_effects_shift0(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_effects_cloneable_shift(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_effects_serial_reset(EmitCtx *ctx, Buf *body, const Expr *e);
char *emit_effects_serial_shift(EmitCtx *ctx, Buf *body, const Expr *e);
/* Region B -- continuation predicate */
char *emit_effects_cont_pred(EmitCtx *ctx, Buf *body, const Expr *e);
/* True when a handle's sole case is the built-in `Unsafe` effect -- a pure
 * compile-time marker that is never performed, so its fiber-lift never
 * suspends and the body can be emitted directly in place (preserving the
 * body's real C type instead of truncating a by-value struct result through
 * the fiber's int64_t result slot).  See emit_effects_handle. */
bool emit_handle_is_pure_unsafe(const struct HandleExpr *h);
/* A handle the direct emitter can lower by emitting its body: the (unsafe ...)
 * marker, or one whose every clause is unreachable (TUR-W0033). */
bool emit_handle_is_inert(const struct HandleExpr *h);
/* The located error for any other handle that reaches the direct emitter. */
void emit_handle_no_lowering(const struct Expr *e);

/* ------------ emit_cps_ir.c: the CPS IR backend ------------ */
/* B3 part 2: per-effect integer tag (memoized by symbol) used by the DK backend
 * (dk_perform / dk_handler tags).  Defined in emit_cps_ir.c; called from
 * emit_effects.c to stamp a first-class handler entry's DK case tag. */
int effect_tag(const struct Symbol *eff);
/* The tag emitted C carries for `eff`: effect_tag's in a whole-program build,
 * one derived from the effect's name in a separately compiled unit, where
 * every unit must agree (emit_cps_ir.c, "cross-module threading"). */
int effect_emit_tag(const struct Symbol *eff);
/* sepcomp-cross-module-effect-unhandled: `b` is the callee of a call the
 * direct path is about to make.  When it is another module's function that
 * can perform a user effect, reports the located error (once per site) and
 * returns true: entered through its plain entry, its `perform` would find no
 * handler. */
bool emit_cps_ir_xmod_refuse_direct_call(const struct Binding *b, Span span);
/* B7b: is this `^mut` binding promoted to a shared heap cell for the function
 * the CPS backend is currently emitting?  Owned by emit_cps_ir.c (g_byref_muts);
 * exposed so the value-position chokepoint (atom_var) can deref a read no matter
 * which emitter produces it -- a delegated `set!` value expression goes through
 * the direct emitter even inside a CPS-lifted body. */
bool emit_binding_is_byref_cell(const Binding *b);

/* ------------ elab_call.c: the elaborator's answers the emitter asks ------------ */
/* Does `x` evaluate to an `any` whose payload box it owns (a fresh widen, a
 * returns_fresh_any call, or a passthrough of an owned argument)?  Defined in
 * elab_call.c; the scope-exit drop asks it of a call initializer. */
bool any_expr_is_owned_temp(const Expr *x, int depth);

/* async-capturing-body-env-never-freed (emit_core.c): the spawn whose body
 * has settled when it returns, and the program the escape walk asks it of. */
bool emit_async_spawn_settles_inline(const Expr *program, const Expr *async_expr,
                                     bool classify);
void emit_set_escape_walk_program(const Expr *program);
/* ...and a global function's fn parameter `i` that it only spawns as such a
 * body: kept nowhere once it returns.  Emission only; adds to the elaborator's
 * nonretain_param_mask, never contradicts it. */
bool emit_param_spawn_settled_nonretain(const Binding *fb, uint32_t i);
/* emit_core.c: does static call `c` hand back its argument `*idx` itself --
 * a callee whose body is that type-variable parameter, `(defn ident [x] x)`? */
bool call_hands_back_arg(const Expr *c, uint32_t *idx);

/* closure-returning-affine-capture-drops-it-twice (emit_core.c). */
bool type_is_plain_data(const Type *t);

#endif
