/* elab_ownsig.c -- ownership from per-function summaries
 * (owned-signatures-spike-plan, --enable=owned-sig).
 *
 * One question, asked the same way of every expression: is this value OWNED
 * (a fresh value its consumer must keep or free) or a VIEW (of a named owner,
 * or of something nobody here owns)?  The answer for a compound form is built
 * from the answers for its parts, and the answer for a call comes from the
 * callee's SUMMARY:
 *
 *   ret       its value is owned / is one of its parameters / views a
 *             parameter / views something else
 *   consumed  the parameters it takes ownership of
 *
 * Summaries are computed by walking each body with the same function, to a
 * fixed point over a finite lattice (so recursion terminates).  A leaf with no
 * Turmeric body (inline C) is taken at its declaration: `^own` parameters,
 * and the short name tables below.  A function VALUE has one signature, which
 * its type cannot vary: it borrows its arguments and its result is owned.
 *
 * Then one more walk per function applies them.  Every free is an ordinary
 * statement at a place the walk can name:
 *
 *   - a local bound to an OWNED value owns it, and is freed after its scope's
 *     value is computed, unless it was moved;
 *   - a consuming position (a consumed argument, a constructor argument, a
 *     `set!`, the function's value) MOVES a local owner there;
 *   - where one arm of an `if` / `match` moved an owner and another did not,
 *     the other frees it there, so every join agrees;
 *   - a `return` frees what its path still owns;
 *   - an OWNED value that is only read is bound to a hidden local and freed
 *     after its reader;
 *   - anything else is an ERROR (TUR-E0724).  The walk never leaves a value
 *     unowned because it did not recognise how the value was made.
 *
 * What a free of a given TYPE takes is elab_ownsig_drops.c's (osig_build_drop); this
 * file never looks at how a value was built, only at its mode.
 *
 * Spike limits (docs/upcoming/owned-signatures-spike-plan.md has the list):
 * each leaks, none frees early.
 */
#include "elab_internal.h"
#include "diag.h"
#include "globals.h"
#include "cps.h"
#include "runtime/experiments.h"
#include "lang_dialects.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { R_BOT = 0, R_OWNED, R_PARAM, R_VIEW, R_MIXED };
enum { ROLE_NONE = 0, ROLE_OWNER, ROLE_VIEW, ROLE_BOT };
enum { MV_NO = 0, MV_YES = 2 };

typedef enum { OM_NONE = 0, OM_BOT, OM_OWNED, OM_VIEW } OMode;
#define FLD_PAYLOAD 32u
#define FLD_MIXED   UINT32_MAX
/* SX_GIVE: stored where this pass frees nothing (a place it does not track).
 * SX_HAND: handed to code it has not read (an unchecked callee, inline C
 * that may keep an argument, a cast to a plain word). */
typedef enum { SX_USE = 0, SX_ARG, SX_STORE, SX_RET, SX_DISCARD, SX_GIVE, SX_HAND } SCtx;

typedef struct {
    OMode    k;
    Binding *root;   /* VIEW: the owner or parameter viewed; NULL = nobody here */
    bool     whole;  /* VIEW: of the whole of root (an alias), not a part */
    Expr   **temp;   /* VIEW of an OWNED temporary not bound yet: its slot */
    uint32_t field;  /* VIEW of exactly field (field - 1) of a struct root; FLD_PAYLOAD:
                      * of the one payload of the constructor its root matched */
    bool     deep;   /* VIEW that reaches into a container's elements: stale once
                      * the container discards any */
    bool     nul;    /* BOT: the null of a tracked type, not a path that never
                      * gets here */
    Binding *g;      /* VIEW with root g_caproot: the captured variable viewed
                      * (NULL: one of several).
                      * VIEW with root g_groot: the global viewed; &g_gnone: no
                      * global (a value of unknown origin); NULL: any of them */
} OVal;

typedef struct OsFn {
    FnDef   *fd;
    bool     is_closure;
    bool     opaque;      /* a body the walk could not type: nothing is assumed */
    bool     addr_taken;
    bool     tv_plain;    /* a generic function checked as if each type variable were a
                           * plain value (owning nothing): every call must bind them so
                           * (tv_call_plain), or it is opaque -- one body serves every
                           * instantiation */
    bool     is_method;   /* a typeclass instance method: reached through a dictionary */
    struct OsFn *host;    /* a lambda: the function its body sits in (scan_visit) */
    const TypeClass *tc;  /* ... of this class */
    uint32_t midx;        /* ... in this method slot */
    uint32_t own_decl;    /* ... with these parameters written `^own` */
    bool     g_sets;      /* may assign a tracked global (itself or a callee) */
    bool     g_reads;     /* may read one */
    bool     calls_param; /* calls a function-typed parameter */
    bool     ret_g;       /* its value may view a global */
    Binding *ret_gb;      /* ... this one (OVal.g), when ret_gb_top is not set */
    bool     ret_gb_top;  /* ... any of them */
    Binding *ret_cap;     /* a loop (loop_fn): the captured variable its value views,
                           * when ret_cap_top is not set */
    bool     ret_cap_top; /* ... one of several, or something this cannot name */
    bool     ret_cap_part;/* ... a part of it, on some path */
    bool     gives_cap;   /* a lambda: it hands a variable it captured (or a part)
                           * to code this pass has not read, or aliases it */
    bool     frees_cap;   /* a lambda: it frees elements of a variable it captured */
    bool     tr_ret;      /* its value is of a tracked type */
    bool     performs;    /* may perform an effect (itself or a callee) */
    uint32_t inval;       /* the parameters it discards parts of (overwrite, remove) */
    bool     inval_cap;   /* it discards parts of a variable it captured */
    bool     cap_disc;    /* it may run a lambda it cannot name, which may discard parts
                           * of a variable that lambda captured (alias_args) */
    bool     g_disc;      /* may discard elements of a global container */
    Binding *g_disc_b;    /* ... this one, when g_disc_top is not set */
    bool     g_disc_top;  /* ... more than one, or one this cannot name */
    bool     ret_deep;    /* its value, a view of a parameter, reaches into elements */
    bool     ret_null;    /* its value can be the null of its type */
    bool     frees;       /* its rewritten body frees something (itself or a callee) */
    uint32_t ret_field;   /* its value is exactly this part (OVal.field) of the one
                           * parameter it views; 0 not known yet, FLD_MIXED no */
    uint8_t  ret;
    uint32_t ret_params;
    uint32_t consumed;
    uint32_t pinned;      /* the parameters it may keep without owning them: handed to code
                           * the pass has not read.  The caller's value is never freed,
                           * and the caller goes on using it. */
    bool     unlinked;    /* used as a value somewhere other than straight as the
                           * argument of a parameter its callee only calls (OPLink) */
    bool     link_bad;    /* ... or there, beside a function value that does
                           * something else with an argument */
    bool     tails_bound; /* tail_args_bind has been over its body */
    uint32_t tail_owned;  /* the parameters it owns because a self tail call hands them
                           * a new value (said when one is then used after it moved) */
    /* a call in its body may hand a function argument back with nothing
     * noted (g_cs_blind), and its own result can hold one: so may it */
    bool blind;
    /* TUR-W0733: why the function is opaque, for the one warning that says
     * it is not checked (the first reason found; `opq_who` is a name the
     * reason ends on, or NULL) */
    const char *opq_why, *opq_who;
    uint32_t    opq_line;
    bool        opq_tv;   /* ... about a value of one of its type variables */
} OsFn;
/* (the first reason stands: later ones follow from it) */
static void opq_note(OsFn *f, const char *why, const char *who, uint32_t line) {
    if (!f || f->opq_why) return;
    f->opq_why = why;
    f->opq_who = who;
    f->opq_line = line;
}

/* A let-bound lambda `l` captured `b`: while the lambda stays where it was
 * bound (only called, or lent to functions that are done with it when they
 * return) it borrows `b`, and `b` is freed after it like any other local. */
typedef struct OCap { Binding *l, *b; Span sp; } OCap;
/* An operation that discards elements of a container, by what frees them:
 * the operation itself once this pass patches it (EOP_ELEM, `c`), or a
 * callee or lambda already patched to (EOP_CODE). */
enum { EOP_ELEM, EOP_CODE };
typedef struct OEop { Expr *c; Binding *root, *g; uint8_t kind; Span sp; } OEop;
typedef struct {
    Elab    *e;
    bool     dry;
    bool     frees;
    OsFn    *cur;
    bool     dead;
    uint8_t  ret;
    uint32_t ret_params;
    uint32_t consumed;
    uint32_t pinned;
    uint32_t refusals;
    SCtx     gen_ctx;
    bool     gen_give;
    /* inside a form that is read without being rewritten (generic_visit),
     * reached from a walk that is not a trial: a mark that needs no slot --
     * a lambda's "borrows the handles it captured" -- is still written */
    bool     gen_apply;
    uint32_t force_mask;   /* mk_drop: free exactly these fields of a struct */
    bool     g_sets, g_reads, calls_param, ret_g, performs;
    Binding *ret_gb, *ret_cap;
    bool     ret_gb_top, ret_cap_top, ret_cap_part, gives_cap, frees_cap;
    struct OEop *eops; uint32_t n_eops, cap_eops;   /* element discards, settled at the function's end */
    uint32_t inval;
    bool     inval_cap, g_disc, ret_deep, ret_null;
    Binding *g_disc_b;
    bool     g_disc_top;
    bool     cap_disc;
    uint32_t ret_fld;     /* the part every value noted so far is (0 before any) */
    /* A box around a function parameter as the function's value (the
     * rebox rule, EX_POLY_TO_FAT): taken over only once the body has been
     * walked and no other path hands back a view (rebox_settle). */
    struct { Binding *p; Span sp; const Type *ty; } rebox[8];
    uint32_t n_rebox;
    uint32_t n_view_notes; /* values noted as views of something (ret_note_f) */
    uint32_t n_rebox_notes;/* ... of which a rebox arm's own */
    bool     ret_any;
    uint32_t g_touch;      /* calls so far that may read or assign a global */
    int      gen_parent;
    uint32_t in_generic;   /* inside a form walked without rewriting */
    const Expr *tails[64]; uint32_t n_tails;   /* this function's self calls in tail position */
    Binding **live;  uint32_t n_live, cap_live;
    struct OCap *caps; uint32_t n_caps, cap_caps;   /* locals lent to let-bound lambdas */
    struct OCap *vcaps; uint32_t n_vcaps, cap_vcaps; /* reads of elements let-bound lambdas captured (vcap_check) */
    uint32_t n_drops, n_temps, n_refused, n_leak_capture, n_leak_nodrop, n_leak_given, n_env_takes;
} Os;

static OsFn  **g_fns;
static uint32_t g_n_fns, g_cap_fns;
static bool    g_changed;
static bool    g_trace;
static Binding g_dry_owner;   /* stands for a hidden temporary on a dry walk */
static Binding g_groot;       /* what a view of a global (or of an unknown call's value) views */
/* Which global a view of g_groot views (OVal.g, Binding.osig_gsrc): the
 * global itself; &g_gnone for a value of unknown origin that is no global's
 * (a plain word cast back, what unread code returned); NULL for "any of
 * them".
 *
 * A value handed to code this pass has not read -- inline C, a function it
 * could not check, an erasing cast -- may be kept there.  From then on the
 * pass frees nothing reachable from it: a local so handed on is never freed
 * (osig_captured), an element operation on it frees no element
 * (osig_given, eops_settle), and a global so handed on keeps its old value
 * at a `set!` (osig_gkept), which is said (KEPT_GIVEN).  Unread code is
 * taken to reach only what it was handed -- a global an unread Turmeric body
 * names is kept for that reason (opq_visit). */
static Binding g_gnone;
static bool    g_all_gkept;   /* a view of "any global" was handed on: every global is kept */
/* The program can start a thread: it defines something from one of the
 * stdlib modules that do (the base compiler's own test, passes/cps.c).
 * Another thread may then be reading what a plain `^mut` global holds, so
 * nothing a global lets go of is freed: not the value a `set!` replaces, and
 * not an element a container reached through anything but a local owner (or
 * a `^thread-local` global named outright) discards.  The program's race
 * stays a race; it does not become a use-after-free. */
static bool g_threads;
bool cps_file_is_thread_module(uint16_t file_id);
static uint32_t g_gen_ctr;
static Binding g_caproot;     /* what a captured variable views: an owner out of sight */
static bool    g_unk_sets, g_unk_reads;   /* what a call nobody can name may do */
static bool    g_final;       /* the summaries have converged */
/* A `^mut` global that keeps what a `set!` replaces says so, once: the old
 * value leaks, and the program's author should hear it from the compiler,
 * not from a leak checker.  Why it is kept:
 *   KEPT_THREADS  the program can start a thread (TUR-W0721, the existing
 *                 implementation's warning for the same rule);
 *   KEPT_SHARED   a copy of the value, or a call through it, may still be
 *                 in use -- a function value, a sum that boxes a plain
 *                 struct -- and nothing counts those;
 *   KEPT_NO_FREE  no free is built for the type yet;
 *   KEPT_FORM     the `set!` is inside a form this pass does not rewrite;
 *   KEPT_FIELD    the `set!` stores into a field of the global that a
 *                 field store does not free (a field of a field, a value
 *                 of one of the kinds above). */
enum { KEPT_THREADS, KEPT_SHARED, KEPT_NO_FREE, KEPT_FORM, KEPT_FIELD, KEPT_GIVEN };
static const Binding **g_kept_warned;
static uint32_t g_n_kept_warned, g_cap_kept_warned;
bool osig_tl_exit_frees_all(const Binding *b);   /* elab_ownsig_drops.c */
static const Binding **g_tl_warned;
static Span *g_tl_warn_sp;
static uint32_t g_n_tl_warned, g_cap_tl_warned;
/* The thread-exit frees this pass builds (tl_exit_build): a function per
 * `^thread-local` global, `__osig_tlx_N`, whose body frees the global's
 * value as a `set!` frees the value it replaces.  The emitter calls it from
 * the thread's block free (osig_tl_exit_fn). */
typedef struct { const Binding *g; const Binding *fn; } TlExit;
static TlExit *g_tlx;
static uint32_t g_n_tlx, g_cap_tlx;
const Binding *osig_tl_exit_fn(const Binding *g) {
    /* (only while the pass's table is this compilation's) */
    if (!g_opt_owned_sig) return NULL;
    for (uint32_t i = 0; g && i < g_n_tlx; i++) if (g_tlx[i].g == g) return g_tlx[i].fn;
    return NULL;
}
/* (said once the thread-exit frees are built: tl_exit_warn) */
static void warn_tl_exit(const Binding *g, Span sp) {
    if (!g || diag_file_is_stdlib(g->span.file_id) || diag_file_is_stdlib(sp.file_id)) return;
    for (uint32_t i = 0; i < g_n_tl_warned; i++) if (g_tl_warned[i] == g) return;
    if (g_n_tl_warned == g_cap_tl_warned) {
        g_cap_tl_warned = g_cap_tl_warned ? g_cap_tl_warned * 2 : 16;
        g_tl_warned = (const Binding **)realloc(g_tl_warned, g_cap_tl_warned * sizeof *g_tl_warned);
        g_tl_warn_sp = (Span *)realloc(g_tl_warn_sp, g_cap_tl_warned * sizeof *g_tl_warn_sp);
    }
    g_tl_warn_sp[g_n_tl_warned] = sp;
    g_tl_warned[g_n_tl_warned++] = g;
}
static void tl_exit_warn(void) {
    for (uint32_t i = 0; i < g_n_tl_warned; i++) {
        const Binding *g = g_tl_warned[i];
        if (osig_tl_exit_fn(g)) continue;
        Span sp = g_tl_warn_sp[i];
    diag_emit_with_code(DIAG_WARNING, sp, TUR_W0728_THREAD_LOCAL_EXIT_KEPT,
                        "'%s' is `^thread-local` and the program can start threads: the value "
                        "each thread leaves in it is not freed when the thread ends (a part of it "
                        "may still be held elsewhere, or no free is built for its type), so it "
                        "leaks once per thread (said once per global; `tur explain TUR-W0728`)",
                        g->name ? g->name->name : "?");
    }
}
/* TUR_OSIG_WHY=1: one stderr line per kept global, with the facts that
 * decide whether counting the calls in progress through it would let it be
 * freed: which branch kept it (`line`), whether a lambda -- or what one
 * calls by name -- may assign it (`gset`), whether an unknown call made
 * every lambda, method and function value a suspect (`gsetall`), whether
 * anything performs, threads, `^thread-local`, and the type's kind. */
static bool gset_has(const Binding *g);
static bool g_unk_performs, g_gset_all_dbg;
#define warn_kept(g,sp,w) warn_kept_at(g,sp,w,__LINE__)
static void warn_kept_at(const Binding *g, Span sp, int why, int line) {
    if (!g_final || !g || !g->is_global || diag_file_is_stdlib(g->span.file_id)) return;
    if (getenv("TUR_OSIG_WHY")) fprintf(stderr, "OSIG-WHY %s why=%d line=%d gset=%d gsetall=%d unkperf=%d threads=%d tl=%d ty=%d\n", g->name ? g->name->name : "?", why, line, gset_has(g), g_gset_all_dbg, g_unk_performs, g_threads, g->is_thread_local, g->type.kind);
    for (uint32_t i = 0; i < g_n_kept_warned; i++) if (g_kept_warned[i] == g) return;
    if (g_n_kept_warned == g_cap_kept_warned) {
        g_cap_kept_warned = g_cap_kept_warned ? g_cap_kept_warned * 2 : 16;
        g_kept_warned = (const Binding **)realloc(g_kept_warned, g_cap_kept_warned * sizeof *g_kept_warned);
    }
    g_kept_warned[g_n_kept_warned++] = g;
    const char *nm = g->name ? g->name->name : "?";
    if (why == KEPT_THREADS) {
        diag_emit_with_code(DIAG_WARNING, sp, TUR_W0721_PLACE_NOT_DROPPED_THREADS,
                            "'%s' is not freed when it is reassigned: the program can start "
                            "threads, and another thread may be using the value a `set!` would "
                            "free, so the old value leaks; if each thread can have its own, "
                            "declare it `^thread-local` (`tur explain TUR-W0721`)", nm);
        return;
    }
    if (why == KEPT_FIELD) {
        diag_emit_with_code(DIAG_WARNING, sp, TUR_W0725_GLOBAL_KEEPS_REPLACED,
                            "a `set!` of a field of '%s' does not free the value the field "
                            "held, so the old value leaks: a field store frees only a field "
                            "of the global itself whose value has one owner (a container, a "
                            "sum or struct of containers) (said once per global; `tur explain "
                            "TUR-W0725`)", nm);
        return;
    }
    diag_emit_with_code(DIAG_WARNING, sp, TUR_W0725_GLOBAL_KEEPS_REPLACED,
                        "'%s' is not freed when it is reassigned: %s, so the old value leaks "
                        "(said once per global; `tur explain TUR-W0725`)", nm,
                        why == KEPT_GIVEN ? "its value, or a part of it, is handed to code the "
                                            "owned-sig pass has not read (inline C, a function it "
                                            "could not check, a cast to a plain word, a lambda "
                                            "that may outlive it), which may still hold it"
                        : why == KEPT_SHARED ? "a copy of the value it held, or a call through it, "
                                             "may still be in use, and nothing counts those"
                        : why == KEPT_NO_FREE ? "no free is built yet for a value of its type"
                        : "this `set!` is inside a form the owned-sig pass does not rewrite");
}
static bool    g_unk_disc;
static bool    g_unk_inval;   /* a call nobody can name may discard parts of an argument */
static bool    g_unk_inval_cap; /* ... or, being a lambda, parts of a variable it captured */

static const OVal OV_NONE = { OM_NONE, NULL, false, NULL, 0, false, false, NULL };
static const OVal OV_OWNED = { OM_OWNED, NULL, false, NULL, 0, false, false, NULL };

/* ---- tables: the declarations of the inline-C leaves ------------------- */

static const char *fn_name(const Binding *fb) { return (fb && fb->name) ? fb->name->name : NULL; }
/* A named let's loop, or any letrec binding, that captures nothing is a
 * second name for the file-scope function it was lifted to (elab_letrec
 * marks it global and points source_binding there): a call by that name is
 * a call of that function, summarised like any other. */
static Binding *loop_fn(const Binding *fb) {
    if (fb && fb->is_letrec_binding && fb->is_global && !fb->source_fn_def &&
        !fb->closure_fn_binding && fb->source_binding && fb->source_binding->is_global &&
        fb->source_binding->source_fn_def)
        return fb->source_binding;
    /* ...and so is one that captures only plain values, called by name and
     * never read as a value (osig_loop_ok, settled where its letrec is
     * walked): its captures are nobody's, so it is the lifted function. */
    if (fb && fb->is_letrec_binding && fb->osig_loop_ok && !fb->osig_loop_val &&
        fb->closure_fn_binding && fb->closure_fn_binding->source_fn_def)
        return fb->closure_fn_binding;
    return (Binding *)fb;
}
/* A call of such a loop that captures (loop_fn), made by its name: the
 * lifted function takes its environment first, so its parameter i + 1 is
 * the call's argument i. */
static uint32_t call_off(const Expr *c) {
    const Binding *fb = c->as.call_.fn_binding;
    const Binding *r = loop_fn(fb);
    return (r != fb && r && r->source_fn_def && r->source_fn_def->closure) ? 1u : 0u;
}
/* The closure a call by name of such a loop that captures enters, or NULL. */
static const struct Closure *call_loop_closure(const Expr *c) {
    if (c->kind != EX_CALL || c->as.call_.fn_expr || c->as.call_.ctor) return NULL;
    const Binding *fb = c->as.call_.fn_binding;
    const Binding *r = loop_fn(fb);
    return (r != fb && r && r->source_fn_def) ? r->source_fn_def->closure : NULL;
}
static void loop_val(Binding *b) {
    if (b && b->is_letrec_binding && !b->is_global && !b->osig_loop_val) {
        b->osig_loop_val = true;
        g_changed = true;
    }
}

static bool name_in(const char *nm, const char *const *tab) {
    if (!nm) return false;
    for (; *tab; tab++) if (strcmp(nm, *tab) == 0) return true;
    return false;
}
/* Hands an element's ownership out of a container. */
static bool leaf_is_take(const char *nm) {
    static const char *const t[] = { "vec-pop!", "vec-remove!", "vec-replace!", "mutmap-take!", NULL };
    return name_in(nm, t);
}
/* For the emitter: does a call to `fb` hand an element out of a container? */
bool osig_call_is_take(const Binding *fb) { return leaf_is_take(fn_name(fb)); }
/* Makes a container nobody else holds. */
static bool leaf_is_fresh(const char *nm) {
    static const char *const t[] = {
        "vec-new", "vec-empty-like__", "mutmap-new", "map-new", "map-assoc-eq-o",
        "map-dissoc-eq-o", "map-assoc-eq", "map-dissoc-eq", "map-merge", "set-new",
        "set-add-eq-o", "set-del-eq-o", "set-union", "set-intersect", "set-diff", NULL };
    return name_in(nm, t);
}
/* Reads a part: a view of its first argument. */
static bool leaf_is_read(const char *nm) {
    static const char *const t[] = { "vec-get", "vec-first", "vec-last", "mutmap-get",
                                     "map-get-eq-o", "map-get-eq", "mutmap-get-or", NULL };
    return name_in(nm, t);
}
/* Its value is its first argument. */
static bool leaf_is_pass(const char *nm) {
    static const char *const t[] = { "tur-map-kcheck", "tur-set-kcheck", NULL };
    return name_in(nm, t);
}
/* The program's own free: consumes its first argument. */
static bool leaf_is_free(const char *nm) {
    static const char *const t[] = { "vec-free-o", "mutmap-free-o", "mutmap-free", "map-free", "set-free",
                                     "env/all-free", "fs/paths-free", NULL };
    if (name_in(nm, t)) return true;
    /* (a leaf named as a free is one) */
    size_t n = nm ? strlen(nm) : 0;
    return n > 5 && strcmp(nm + n - 5, "-free") == 0;
}

/* Stores its arguments and calls none of them: handed a function value, it
 * does not run it (call_cap_disc, alias_args). */
static bool leaf_is_store(const char *nm) {
    static const char *const t[] = { "vec-push!", "vec-push-ex", "vec-set-o!", "vec-replace!", "mutmap-set!",
                                     "mutmap-set-o!", "map-assoc-eq-o", "map-assoc-eq", "set-add-eq-o", NULL };
    return name_in(nm, t);
}
/* Discards elements of its first argument (the container frees them). */
static bool leaf_is_discard(const char *nm) {
    static const char *const t[] = { "vec-set-o!", "vec-drop-last-o!", "vec-pop!", "mutmap-set!",
                                     "mutmap-set-o!", "mutmap-delete!", "mutmap-delete-o!", NULL };
    return name_in(nm, t);
}

/* ---- types ------------------------------------------------------------ */

static bool borrowy(const Type *t) {
    return t && (t->kind == TY_REF_IMMUT || t->kind == TY_REF_MUT);
}
/* May a value of `t` reach a closure?  (Its environment is freed by whoever
 * owns the value, so a copy read out of that owner is a view of it.)
 *
 * A type that reaches itself through another (`(defdata Tree (Leaf int)
 * (Node (Cons Tree)))`) is walked once: `seen` holds the definitions on the
 * way down, and meeting one again adds nothing.  (Without it the walk ran
 * out of depth and answered "yes" for every such type.) */
static bool holds_closure_in(const Type *t, int depth, const AdtDef **seen, uint32_t n_seen) {
    if (!t) return false;
    if (t->kind == TY_FN) return true;
    if (depth > 12) return true;
    if (t->kind == TY_APP)
        return holds_closure_in(t->as.app.arg, depth + 1, seen, n_seen) ||
               holds_closure_in(t->as.app.fn, depth + 1, seen, n_seen);
    if (t->kind == TY_ADT && t->as.adt_.def) {
        const AdtDef *d = t->as.adt_.def;
        for (uint32_t i = 0; i < n_seen; i++)
            if (seen[i] == d) return false;
        if (n_seen >= 16) return true;
        seen[n_seen++] = d;
        for (uint32_t c = 0; c < d->n_ctors; c++)
            for (uint32_t f = 0; d->ctors[c] && f < d->ctors[c]->n_fields; f++) {
                const CtorField *cf = &d->ctors[c]->fields[f];
                if (cf->kind == TY_FN) return true;
                if (!cf->full_type) continue;
                if (holds_closure_in(cf->full_type, depth + 1, seen, n_seen)) return true;
            }
    }
    return false;
}
static bool holds_closure(const Type *t, int depth) {
    const AdtDef *seen[16];
    return holds_closure_in(t, depth, seen, 0);
}
/* For a warning only: holds_closure, also through a constructor field the
 * sum boxes (stored as its node's word: no full type, the struct named by
 * erased_adt).  `tracked` does not look there, so such a global is not
 * tracked and its replaced value is never freed. */
static bool holds_closure_erased_in(const Type *t, int depth, const AdtDef **seen, uint32_t n_seen) {
    if (!t) return false;
    if (holds_closure(t, 0)) return true;
    if (depth > 12 || t->kind != TY_ADT || !t->as.adt_.def) return false;
    const AdtDef *d = t->as.adt_.def;
    for (uint32_t i = 0; i < n_seen; i++) if (seen[i] == d) return false;
    if (n_seen >= 16) return false;
    seen[n_seen++] = d;
    for (uint32_t c = 0; c < d->n_ctors; c++)
        for (uint32_t f = 0; d->ctors[c] && f < d->ctors[c]->n_fields; f++) {
            const CtorField *cf = &d->ctors[c]->fields[f];
            Type nt;
            if (cf->full_type) {
                if (holds_closure_erased_in(cf->full_type, depth + 1, seen, n_seen)) return true;
            } else if (cf->erased_adt) {
                nt = type_adt((AdtDef *)cf->erased_adt);
                if (holds_closure_erased_in(&nt, depth + 1, seen, n_seen)) return true;
            }
        }
    return false;
}
static bool holds_closure_erased(const Type *t) {
    const AdtDef *seen[16];
    return holds_closure_erased_in(t, 0, seen, 0);
}
/* Is the binding a function value?  (A function-typed parameter passed as a
 * {code, data} pair is typed a plain word, and marked.) */
static bool fn_bind(const Binding *b) {
    /* (hole 29: a `^fat` parameter typed as nothing but a pointer -- an
     * unannotated parameter of an instance method, `(comp [f g] (fn [x] (g
     * (f x))))` -- is a function value held as one handle: a lambda that
     * captures it releases it) */
    return b && ((b->type.kind == TY_FN && !b->type.as.fn.cfnptr) || b->is_poly_fn ||
                 (b->is_param && b->is_fat && b->type.kind == TY_PTR_VOID));
}
/* Is the expression a function value, whatever its node is typed?  (A
 * change of representation around one is typed a plain word.) */
static bool fnish(const Expr *x) {
    for (int d = 0; x && d < 8; d++) {
        if (x->type.kind == TY_FN) return !x->type.as.fn.cfnptr;
        if (x->kind == EX_VAR) return fn_bind(x->as.var.binding);
        if (x->kind == EX_POLY_WRAP) x = x->as.poly_wrap_.inner;
        else if (x->kind == EX_POLY_TO_FAT) x = x->as.poly_to_fat_.inner;
        else if (x->kind == EX_FN_TO_FAT) x = x->as.fn_to_fat_.inner;
        else return false;
    }
    return false;
}
/* A lambda's type variables are its host's (the function its body sits in):
 * plain when the host is checked with them plain and still holds to it --
 * every call of the host binds them to plain values (tv_call_plain), so every
 * value of one the lambda sees is plain too. */
static bool fn_is_lambda(const OsFn *f) {
    return f && (f->is_closure || (f->fd->binding && f->fd->binding->is_lifted_lambda));
}
static bool fn_owns_param(const FnDef *fd, const Binding *b) {
    for (uint32_t i = 0; fd && i < fd->n_params; i++) if (fd->params[i] == b) return true;
    return false;
}
static bool fn_tv_plain(const OsFn *f) {
    for (int d = 0; f && d < 16; d++) {
        if (f->tv_plain) return true;
        if (!fn_is_lambda(f) || !f->host || f->host->opaque) return false;
        f = f->host;
    }
    return false;
}
/* the function a lambda's type variables belong to: itself, or its host's */
static OsFn *tv_home(OsFn *f) {
    for (int d = 0; f && d < 16 && fn_is_lambda(f) && f->host; d++) f = f->host;
    return f;
}
static bool tracked(Os *os, const Type *t) {
    if (!t) return false;
    /* (a function value: a lambda's captured data has one owner, like any
     * other heap value; a C function pointer owns nothing) */
    if (t->kind == TY_FN) return !t->as.fn.cfnptr;
    /* (a borrow of a tracked value is a view of it) */
    if (borrowy(t)) return t->as.ref_borrow.target_full && tracked(os, t->as.ref_borrow.target_full);
    /* (a generic type that mentions a type parameter may own anything --
     * unless the function is checked with its type variables plain) */
    if (t->kind == TY_TYVAR) return !(os->cur && fn_tv_plain(os->cur));
    /* (an opaque newtype applied to anything is its int64_t handle, its type
     * parameters phantom: it holds no value of them, ground or not) */
    if (t->kind == TY_APP) {
        const Type *h = t;
        while (h && h->kind == TY_APP) h = h->as.app.fn;
        if (h && h->kind == TY_ADT && h->as.adt_.def && h->as.adt_.def->is_opaque) return false;
    }
    if (t->kind == TY_APP && !elab_type_is_ground(t)) return true;
    /* (the bare type of a generic sum -- what its own constructors are typed
     * as inside the library -- may hold anything) */
    if (t->kind == TY_ADT && t->as.adt_.def) {
        const AdtDef *d = t->as.adt_.def;
        for (uint32_t c = 0; c < d->n_ctors; c++)
            for (uint32_t f = 0; d->ctors[c] && f < d->ctors[c]->n_fields; f++) {
                const Type *ft = d->ctors[c]->fields[f].full_type;
                if (ft && (ft->kind == TY_TYVAR || (ft->kind == TY_APP && !elab_type_is_ground(ft))))
                    return true;
            }
    }
    if (osig_type_owns(os->e, t) || holds_closure(t, 0)) return true;
    /* (a sum a container frees through glue: a read of an element of a
     * container of them is a view -- the two fixtures the old flag refuses
     * and this pass built into a use of freed memory and a double free,
     * errors/owned-glued-sum-read-kept and errors/owned-returns-read-kept;
     * 2027-01-01.  TUR_OSIG_NO_GLUE_TRACK=1: as before) */
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_GLUE_TRACK") != NULL;
    return !off && osig_type_glue(os->e, t);
}
/* ... and only for that: a value of the type on its own owns nothing this
 * pass frees (the base compiler's rules stand for it, as with no flag), so
 * a fresh one is nobody's here.  Only a READ of one is followed. */
static bool glue_only(Os *os, const Type *t) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_GLUE_TRACK") != NULL;
    if (off || !t || t->kind == TY_FN || t->kind == TY_TYVAR || borrowy(t)) return false;
    return !osig_type_owns(os->e, t) && !holds_closure(t, 0) && osig_type_glue(os->e, t);
}
static bool void_type(const Type *t) { return t->kind == TY_NIL; }
/* Can discarding an element of a container of type `t` free anything?  (Not
 * when its elements are plain values: nothing views one.) */
static bool elems_tracked(Os *os, const Type *t) {
    if (t && borrowy(t)) t = t->as.ref_borrow.target_full;
    if (!t || t->kind != TY_APP) return true;
    for (; t && t->kind == TY_APP; t = t->as.app.fn)
        if (t->as.app.arg && (t->as.app.arg->kind == TY_FN || tracked(os, t->as.app.arg))) return true;
    return false;
}

/* ---- registry of functions -------------------------------------------- */

static OsFn *fn_find(const FnDef *fd) {
    for (uint32_t i = 0; i < g_n_fns; i++) if (g_fns[i]->fd == fd) return g_fns[i];
    return NULL;
}
static OsFn *fn_register(FnDef *fd, bool is_closure) {
    if (!fd || !fd->body) return NULL;
    OsFn *f = fn_find(fd);
    if (f) return f;
    if (g_n_fns == g_cap_fns) {
        g_cap_fns = g_cap_fns ? g_cap_fns * 2 : 256;
        g_fns = (OsFn **)realloc(g_fns, g_cap_fns * sizeof *g_fns);
    }
    f = (OsFn *)calloc(1, sizeof *f);
    g_fns[g_n_fns++] = f;
    f->fd = fd;
    f->is_closure = is_closure;
    if (fd->binding) f->consumed = fd->binding->own_param_mask;
    g_changed = true;
    return f;
}
/* A global that a top-level `def` binds to a function value -- `(def ^mut
 * handler : (fn [int] int) ...)`, `(def h (make))`.  A call of it is a call
 * through a function value: it may run any lambda of the program.  Until
 * 2027-01-01 it was read as a call of a C function by that name, one that
 * touches nothing, so a read of an element held across `(handler 1)` was
 * accepted whatever `handler` held (probe n833).
 * TUR_OSIG_NO_ALIAS_ARGS=1: as before. */
static bool gvar_fn(const Binding *fb) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_ALIAS_ARGS") != NULL;
    return !off && fb && fb->is_global && fb->osig_gdef && !fb->source_fn_def && !fb->closure_fn_binding;
}
static bool fn_has_body(const Binding *fb) {
    return fb && fb->source_fn_def && fb->source_fn_def->body && !fb->body_is_inline_c &&
           fb->source_fn_def->body->kind != EX_INLINE_C;
}

bool closure_body_inline_c_touches_env(const struct Closure *c);   /* emit_core.c */
static const Expr **g_letrecs;   /* every letrec of the program (scan_visit) */
static uint32_t g_n_letrecs, g_cap_letrecs;
static bool g_loop_flip;          /* a loop was found not to be one: the rounds start over */
static OsFn *g_scan_host;   /* the function whose body scan_visit is in */
/* hosts noted for lifted lambdas named before their definition is scanned */
static const FnDef **g_hn_fd;
static OsFn **g_hn_host;
static uint32_t g_n_hn, g_cap_hn;
static void host_note(const FnDef *fd, OsFn *h) {
    for (uint32_t i = 0; i < g_n_hn; i++) if (g_hn_fd[i] == fd) return;
    if (g_n_hn == g_cap_hn) {
        g_cap_hn = g_cap_hn ? g_cap_hn * 2 : 16;
        g_hn_fd = (const FnDef **)realloc(g_hn_fd, g_cap_hn * sizeof *g_hn_fd);
        g_hn_host = (OsFn **)realloc(g_hn_host, g_cap_hn * sizeof *g_hn_host);
    }
    g_hn_fd[g_n_hn] = fd;
    g_hn_host[g_n_hn++] = h;
}
static OsFn *host_noted(const FnDef *fd) {
    for (uint32_t i = 0; i < g_n_hn; i++) if (g_hn_fd[i] == fd) return g_hn_host[i];
    return NULL;
}
static void scan_body(OsFn *f, const Expr *body, void *ud);
static bool scan_visit(const Expr *x, void *ud) {
    if (!x) return false;
    /* (a letrec-bound lambda read as a value anywhere is no loop: loop_fn) */
    if (x->kind == EX_VAR) loop_val(x->as.var.binding);
    /* (a lambda that captures nothing is lifted to a file-scope function,
     * and its site names it: the function it was written in is its host) */
    if (x->kind == EX_VAR && g_scan_host && x->as.var.binding && x->as.var.binding->is_lifted_lambda &&
        x->as.var.binding->source_fn_def) {
        /* (only looked up: registering it here would settle how it is read
         * before its own definition is scanned) */
        const FnDef *lfd = x->as.var.binding->source_fn_def;
        OsFn *lf = fn_find(lfd);
        if (lf && !lf->host && lf != g_scan_host) lf->host = g_scan_host;
        else if (!lf) host_note(lfd, g_scan_host);
    }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure)
        for (uint32_t i = 0; i < x->as.closure_.closure->n_captures; i++)
            loop_val(x->as.closure_.closure->captures[i]);
    if (x->kind == EX_LETREC) {
        if (g_n_letrecs == g_cap_letrecs) {
            g_cap_letrecs = g_cap_letrecs ? g_cap_letrecs * 2 : 32;
            g_letrecs = (const Expr **)realloc(g_letrecs, g_cap_letrecs * sizeof *g_letrecs);
        }
        g_letrecs[g_n_letrecs++] = x;
    }
    if ((x->kind == EX_FN_DEF || x->kind == EX_FN) && x->as.fn_.fn) {
        bool had = fn_find(x->as.fn_.fn) != NULL;
        OsFn *f = fn_register(x->as.fn_.fn, x->as.fn_.fn->closure != NULL);
        if (f && !had) scan_body(f, x->as.fn_.fn->body, ud);
        return false;
    }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure && x->as.closure_.closure->fn) {
        bool had = fn_find(x->as.closure_.closure->fn) != NULL;
        OsFn *f = fn_register(x->as.closure_.closure->fn, true);
        if (f && !had) scan_body(f, x->as.closure_.closure->fn->body, ud);
        return false;
    }
    if (x->kind == EX_INSTANCE_DEF && x->as.instance_def_.instance) {
        TypeClassInstance *in = x->as.instance_def_.instance;
        for (uint32_t i = 0; i < in->n_method_impls; i++) {
            FnDef *m = in->method_impls[i];
            if (!m) continue;
            bool had = fn_find(m) != NULL;
            OsFn *f = fn_register(m, false);
            if (!f) continue;
            f->is_method = true;
            f->tc = in->typeclass;
            f->midx = i;
            for (uint32_t j = 0; j < m->n_params && j < 32; j++)
                if (m->params[j] && m->params[j]->is_own) f->own_decl |= 1u << j;
            if (!had) scan_body(f, m->body, ud);
        }
        return false;
    }
    cps_visit_children(x, scan_visit, ud);
    return false;
}
static void scan_body(OsFn *f, const Expr *body, void *ud) {
    if (!f->host && f != g_scan_host) f->host = g_scan_host ? g_scan_host : host_noted(f->fd);
    OsFn *h0 = g_scan_host;
    g_scan_host = f;
    scan_visit(body, ud);
    g_scan_host = h0;
}

/* ---- the owners in scope, and their state ------------------------------ */

static void live_push(Os *os, Binding *b) {
    if (os->n_live == os->cap_live) {
        os->cap_live = os->cap_live ? os->cap_live * 2 : 64;
        os->live = (Binding **)realloc(os->live, os->cap_live * sizeof *os->live);
    }
    os->live[os->n_live++] = b;
}
/* An owner's state: ST_WHOLE once it was moved; else the fields of a struct
 * owner that were moved out one by one. */
#define ST_WHOLE 0x80000000u
static uint32_t st_get(const Binding *b) {
    return (b->osig_fmoved & ~ST_WHOLE) | (b->osig_moved != MV_NO ? ST_WHOLE : 0);
}
static void st_set(Binding *b, uint32_t s) {
    b->osig_moved = (s & ST_WHOLE) ? MV_YES : MV_NO;
    b->osig_fmoved = s & ~ST_WHOLE;
}
static uint32_t *snap(Os *os) {
    uint32_t *s = (uint32_t *)malloc((os->n_live + 1) * sizeof *s);
    for (uint32_t i = 0; i < os->n_live; i++) s[i] = st_get(os->live[i]);
    return s;
}
static void restore(Os *os, const uint32_t *s, uint32_t n) {
    for (uint32_t i = 0; i < n && i < os->n_live; i++) st_set(os->live[i], s[i]);
}

/* ---- diagnostics ------------------------------------------------------ */

static bool user_fn(const Os *os);
/* Is the function being walked a generic function of the program that may
 * be checked with its type variables plain?  Not a lambda or a method (their
 * callers are not all seen), not one used as a value, and not once the
 * rounds are over. */
static bool fn_generic(const FnDef *fd) {
    if (!fd) return false;
    if (!elab_type_is_ground(&fd->return_type)) return true;
    for (uint32_t i = 0; i < fd->n_params; i++)
        if (fd->params[i] && !elab_type_is_ground(&fd->params[i]->type)) return true;
    return false;
}
/* (Not a constrained generic: its dictionary-passing clones share its body
 * and are emitted from it under other names, which the rewrite does not
 * follow -- class-var-applied-result-in-constrained-generic,
 * subword-payload-box-read-at-wrong-offset.) */
static bool tv_can_plain_f(const Os *os, const OsFn *f) {
    return f && !f->tv_plain && !f->opaque && !f->is_closure && !f->is_method && !f->addr_taken &&
           !g_final && user_fn(os) && fn_generic(f->fd) && f->fd->constraints.n_constraints == 0 &&
           f->fd->n_dict_clone == 0;
}
/* make plain the function `os->cur`'s type variables belong to (a lambda's:
 * its host's) */
static bool tv_make_plain(Os *os) {
    OsFn *h = os->cur ? tv_home(os->cur) : NULL;
    if (!h || !tv_can_plain_f(os, h)) return false;
    h->tv_plain = true;
    g_changed = true;
    return true;
}
static void refuse(Os *os, Span sp, const char *why, const Binding *b, const Type *t) {
    os->refusals++;
    /* A refusal over a value of a type parameter, or inside the library, says
     * the function is not one this walk can summarise, not that the program
     * is wrong: the function becomes opaque (its callers assume nothing). */
    if (g_trace)
        fprintf(stderr, "osig: refused|%s|%s|%s|%s|%u\n", why, b && b->name ? b->name->name : "",
                b ? type_name(b->type) : t ? type_name(*t) : "", os->cur ? fn_name(os->cur->fd->binding) : "(top)",
                (unsigned)sp.line);
    bool lib = os->cur && !user_fn(os);
    /* A refusal over a value of a type parameter in a generic function of
     * the program: check it again as if its type variables were plain
     * values (tv_plain).  Its calls then say whether that holds. */
    if (os->cur && !os->cur->opaque && t && t->kind == TY_TYVAR && tv_make_plain(os)) {
        if (g_trace)
            fprintf(stderr, "osig: tv-plain %s: %s (line %u)\n", fn_name(tv_home(os->cur)->fd->binding), why,
                    (unsigned)sp.line);
        return;
    }

    /* (not over a parameter of a lambda of the program: a lambda is called
     * through a function type, and its callers lend it their arguments
     * whatever it is -- an unchecked one could keep one they free, so it is
     * refused; hole 27) */
    bool lam_tv = !lib && t && t->kind == TY_TYVAR && fn_is_lambda(os->cur) && b &&
                  fn_owns_param(os->cur->fd, b);
    if (os->cur && !os->cur->opaque && (lib || (t && t->kind == TY_TYVAR && !lam_tv))) {
        if (g_trace)
            fprintf(stderr, "osig: opaque-because %s: %s%s%s (line %u)\n", fn_name(os->cur->fd->binding), why,
                    b && b->name ? " " : "", b && b->name ? b->name->name : "", (unsigned)sp.line);
        if (!os->cur->opq_why) os->cur->opq_tv = !lib;
        opq_note(os->cur, why, b && b->name ? b->name->name : NULL, sp.line);
        os->cur->opaque = true;
        g_changed = true;
    }
    if (os->dry) return;
    if (os->cur && os->cur->opaque) return;
    os->n_refused++;
    /* (the reason's row says what to change and which `tur explain` topic
     * has the example: diag_osig_reason) */
    const char *topic = NULL;
    const char *help = diag_osig_reason(why, &topic);
    if (!help) {
        diag_emit_with_code(DIAG_ERROR, sp, TUR_E0724_OWNER_NOT_PLACED,
                            "owner not placed: %s%s%s%s", why,
                            b && b->name ? " ('" : "", b && b->name ? b->name->name : "",
                            b && b->name ? "')" : "");
        return;
    }
    char msg[512], hint[512];
    snprintf(msg, sizeof msg, "owner not placed: %s%s%s%s", why,
             b && b->name ? " ('" : "", b && b->name ? b->name->name : "",
             b && b->name ? "')" : "");
    snprintf(hint, sizeof hint, "%s (`tur explain TUR-E0724 %s`)", help, topic);
    DiagSuggestion sg = { hint, NULL, NULL };
    diag_emit_with_suggestion_code(DIAG_ERROR, sp, TUR_E0724_OWNER_NOT_PLACED, msg, &sg);
}

static void why_unfreed(Os *os, const char *why, const Binding *b, Span sp);
static void warn_given_up(Os *os, const Binding *b, Span sp, bool noglue);
static void noglue_add(const Binding *b);
static void pinheld_add(Binding *b);
static void pdropped_add(Binding *b);
static void ptaken_add(Binding *b, Binding *root);
static void taken_add(Binding *b);
static void vtaken_add(Binding *b, Binding *root);
static bool user_fn(const Os *os);
/* ---- IR builders ------------------------------------------------------ */

static Expr *mk_var(Elab *e, Binding *b, Span sp) {
    Expr *v = expr_new(e->arena, EX_VAR, b->type, sp);
    v->as.var.binding = b;
    return v;
}
static Binding *mk_local(Elab *e, const char *stem, Type t, Span sp) {
    char nm[48];
    snprintf(nm, sizeof nm, "__osig_%s%u", stem, (unsigned)elab_fresh_id(e));
    return binding_new(e, intern_cstr(e->st, nm), t, false, false, sp);
}
static Expr *mk_let1(Elab *e, Binding *b, Expr *init, Expr *body, Span sp) {
    Expr *l = expr_new(e->arena, EX_LET, body->type, sp);
    l->as.let_.bindings = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    l->as.let_.bindings[0].binding = b;
    l->as.let_.bindings[0].init = init;
    l->as.let_.n = 1;
    l->as.let_.body = body;
    b->let_init = init;
    return l;
}
static Expr *mk_do(Elab *e, Expr **items, uint32_t n, Type t, Span sp) {
    Expr *d = expr_new(e->arena, EX_DO, t, sp);
    d->as.do_.items = (Expr **)arena_alloc(e->arena, n * sizeof(Expr *));
    memcpy(d->as.do_.items, items, n * sizeof(Expr *));
    d->as.do_.n = n;
    return d;
}
/* The free of `b`, or NULL when its type has none this spike can build. */
/* A struct whose only owned parts are lambdas, in a function that may
 * perform an effect: a free written after it (or a hidden local for a
 * temporary of it) takes the function out of the forms the effect backend
 * lowers.  It is left to the base compiler, which frees the lambdas of such
 * a struct itself when it never leaves its scope -- unless this pass moves
 * it, when its new owner frees it (taken_add at the move). */
/* Does a value of this type hold an `rc<T>`, a `ref<T>` or a `weak<T>`
 * (through a struct's or a sum's fields)? */
static bool holds_counted_in(const Type *t, int depth, const AdtDef **seen, uint32_t n_seen) {
    if (!t) return false;
    if (t->kind == TY_RC || t->kind == TY_REF || t->kind == TY_WEAK) return true;
    if (depth > 12) return true;
    if (t->kind == TY_APP)
        return holds_counted_in(t->as.app.arg, depth + 1, seen, n_seen) ||
               holds_counted_in(t->as.app.fn, depth + 1, seen, n_seen);
    if (t->kind == TY_ADT && t->as.adt_.def) {
        const AdtDef *d = t->as.adt_.def;
        for (uint32_t i = 0; i < n_seen; i++)
            if (seen[i] == d) return false;
        if (n_seen >= 16) return true;
        seen[n_seen++] = d;
        for (uint32_t c = 0; c < d->n_ctors; c++)
            for (uint32_t f = 0; d->ctors[c] && f < d->ctors[c]->n_fields; f++) {
                const CtorField *cf = &d->ctors[c]->fields[f];
                if (cf->kind == TY_RC || cf->kind == TY_REF || cf->kind == TY_WEAK) return true;
                if (!cf->full_type) continue;
                if (holds_counted_in(cf->full_type, depth + 1, seen, n_seen)) return true;
            }
    }
    return false;
}
static bool holds_counted(const Type *t) {
    const AdtDef *seen[16];
    return holds_counted_in(t, 0, seen, 0);
}
/* (run 62) Only a struct that also holds a counted value.  The effect
 * backend takes a function whose `rc/clone` it cannot see dropped before
 * the next control operator out of what it lowers (letraw_ok), and a
 * hidden local for `(mx (rc/clone a) 1)` moves that drop out of its sight:
 * that, in `fnfield-of-temp-struct-released`, is all the limit was ever
 * for.  It used to cover every struct of lambdas in such a function, and
 * what it left to the base compiler was hole 34 (freed under two names)
 * and a leak wherever the base compiler does not free. */
static bool lambda_struct_in_effect_fn(Os *os, const Type *t) {
    if (!holds_counted(t)) return false;
    if (!(os->performs || (os->cur && os->cur->performs))) return false;
    if (t->kind != TY_ADT || !t->as.adt_.def) return false;
    uint32_t owned = osig_struct_owned_fields(os->e, t);
    const AdtDef *d = t->as.adt_.def;
    if (!owned || d->n_ctors != 1 || !d->ctors[0]) return false;
    for (uint32_t fi = 0; fi < d->ctors[0]->n_fields && fi < 31; fi++) {
        if (!(owned & (1u << fi))) continue;
        const Type *ft = d->ctors[0]->fields[fi].full_type;
        if (!ft || ft->kind != TY_FN) return false;
    }
    return true;
}
static bool cap_pinned(const Os *os, const Binding *b);
static bool cap_any(const Os *os, const Binding *b);
/* Set by a `set!`: the free being made is of the value it replaces.  0 no;
 * 1 a local (only a sum's own box is taken: what the base compiler frees of
 * a struct local's fields is not known here); 2 a global (the base compiler
 * frees nothing of one). */
static int g_drop_replaced;
/* Locals of a sum type one of whose `set!`s was given a free of the value
 * it replaces.  The stored value is then a hidden local, not a fresh
 * constructor, so the base compiler frees no box of such a local -- neither
 * at a `set!` nor when its scope ends (let_binding_vsp_mut_set_mode asks
 * for every stored value to be fresh; let_binding_vsp_box_freeable declines
 * a reassigned local).  The free at the end of its scope takes the box. */
static const Binding **g_setdrop;
static uint32_t g_n_setdrop, g_cap_setdrop;
static bool setdrop_has(const Binding *b) {
    for (uint32_t i = 0; i < g_n_setdrop; i++) if (g_setdrop[i] == b) return true;
    return false;
}
static void setdrop_add(const Binding *b) {
    if (setdrop_has(b)) return;
    if (g_n_setdrop == g_cap_setdrop) {
        g_cap_setdrop = g_cap_setdrop ? g_cap_setdrop * 2 : 16;
        g_setdrop = (const Binding **)realloc(g_setdrop, g_cap_setdrop * sizeof *g_setdrop);
    }
    g_setdrop[g_n_setdrop++] = b;
}
/* May the value a `set!` of a global replaces be freed when it holds a
 * function value?  Only when no call through a function value can reach
 * code that assigns that global (gset_collect; or performs: a handler may),
 * so no lambda the global held is running when it is replaced.  A copy of the
 * lambda read out of the global is a view of the global, as for any part of
 * it: used after the global may have been assigned, it is refused; handed
 * on, the global is kept (gkeep). */
/* The globals a lambda may assign while it runs: the body of every lambda
 * and of each function it calls by name, read for `set!`s of a global
 * (gset_collect, once the rounds are over; read off the code, checked or
 * not).  A call through a function value or a dictionary in any of them
 * may reach any lambda, method or function used as a value, and all of
 * those are read too.  (A function used as a value is no seed of its own:
 * its constant box is not freed with the value that held it, so it can run
 * on after its holder is replaced.) */
static const Binding **g_gset;
static uint32_t g_n_gset, g_cap_gset;
static bool gset_has(const Binding *g) {
    for (uint32_t i = 0; i < g_n_gset; i++) if (g_gset[i] == g) return true;
    return false;
}
static void gset_add(const Binding *g) {
    if (!g || gset_has(g)) return;
    if (g_n_gset == g_cap_gset) {
        g_cap_gset = g_cap_gset ? g_cap_gset * 2 : 16;
        g_gset = (const Binding **)realloc(g_gset, g_cap_gset * sizeof *g_gset);
    }
    g_gset[g_n_gset++] = g;
}
typedef struct { Os *os; const FnDef **q; uint32_t n, cap; bool unk; } GsetQ;
static void gset_push(GsetQ *w, const FnDef *fd) {
    if (!fd || !fd->body) return;
    for (uint32_t i = 0; i < w->n; i++) if (w->q[i] == fd) return;
    if (w->n == w->cap) {
        w->cap = w->cap ? w->cap * 2 : 64;
        w->q = (const FnDef **)realloc(w->q, w->cap * sizeof *w->q);
    }
    w->q[w->n++] = fd;
}
static FnDef *method_body(Os *os, const Binding *fb);
static bool dyn_dict(const Expr *c);
static bool gset_visit(const Expr *x, void *ud) {
    GsetQ *w = (GsetQ *)ud;
    if (!x) return false;
    if (x->kind == EX_SET && x->as.set_.target && x->as.set_.target->is_global) gset_add(x->as.set_.target);
    if (x->kind == EX_SET_FIELD && x->as.set_field_.receiver &&
        x->as.set_field_.receiver->kind == EX_VAR && x->as.set_field_.receiver->as.var.binding &&
        x->as.set_field_.receiver->as.var.binding->is_global)
        gset_add(x->as.set_field_.receiver->as.var.binding);
    if (x->kind == EX_CALL) {
        const Binding *fb = loop_fn(x->as.call_.fn_binding);
        if (x->as.call_.fn_expr || !fb || !fb->is_global || fb->closure_fn_binding || dyn_dict(x))
            w->unk = true;
        if (!x->as.call_.fn_expr && fb && fb->source_fn_def) gset_push(w, fb->source_fn_def);
        else if (!x->as.call_.fn_expr && fb) gset_push(w, method_body(w->os, fb));
    }
    cps_visit_children(x, gset_visit, ud);
    return false;
}
static void gset_collect(Os *os) {
    GsetQ w = { os, NULL, 0, 0, false };
    g_n_gset = 0; g_gset_all_dbg = false;
    for (uint32_t i = 0; i < g_n_fns; i++)
        if (g_fns[i]->is_closure) gset_push(&w, g_fns[i]->fd);
    bool all = false;
    for (uint32_t i = 0; i < w.n; i++) {
        gset_visit(w.q[i]->body, &w);
        if (w.unk && !all) {
            all = true; g_gset_all_dbg = true;
            for (uint32_t j = 0; j < g_n_fns; j++) {
                const OsFn *f = g_fns[j];
                if (f->is_closure || f->is_method || f->addr_taken) gset_push(&w, f->fd);
            }
        }
    }
    free(w.q);
}
static bool fn_global_free_ok(const Binding *g);
static bool bare_fn_global_free_ok(const Binding *g);
static bool holds_closure(const Type *t, int depth);
static bool global_droppable(Os *os, Binding *g) {
    /* (hole 31: a struct with a function field is droppable as it stands,
     * and its free releases the lambda -- which may be the one running the
     * `set!`.  As for a sum of one: only when none can be running) */
    if (holds_closure(&g->type, 0) && !fn_global_free_ok(g)) return false;
    if (osig_type_droppable(os->e, &g->type)) return true;
    return fn_global_free_ok(g) && osig_type_droppable_fn(os->e, &g->type);
}
/* A global typed as a bare function value whose old value a `set!` may free. */
static bool bare_fn_global_free_ok(const Binding *g) {
    return g && g->is_global && g->type.kind == TY_FN && !g->type.as.fn.cfnptr && !g->is_poly_fn &&
           fn_global_free_ok(g);
}
static bool fn_global_free_ok(const Binding *g) {
    /* (a handler may assign it while a lambda waits on a `perform`; another
     * thread may be running a lambda it held, unless each has its own) */
    return g && !gset_has(g) && !g_unk_performs && (!g_threads || g->is_thread_local);
}
/* A type whose lambdas are a local owner's to free: it holds one inside a
 * sum or a struct, and the free its structure gives covers them
 * (osig_set_fn_leaf).  The base compiler frees such a lambda only when it
 * sees it written in place, `(W (some (fn ...)) 3)`, and never kept; one a
 * call made was freed by nobody.  A local this pass frees, or moves on, is
 * marked so the emitter leaves its lambdas alone (osig_frees_fns).
 *
 * Not, in a function that performs, a type that also holds a counted
 * value: a free there takes it out of the forms the effect backend lowers
 * (lambda_struct_in_effect_fn).  Not in the library.  Not a `^mut` local, whose replaced values the base compiler
 * may have freed. */
/* A struct one of whose fields holds a lambda where this pass builds no
 * free of it: a sum of lambdas kept behind its box, `(defstruct M [f : (fn
 * [int] int) b : Box n : int])` with `(defdata Box (B (fn [int] int)) (E))`
 * (the field's type is dropped and the sum's def kept, with the struct's
 * drop glue reaching it: a layout osig_sclass does not read).  The base
 * compiler frees such a field of a struct local it sees built and used in
 * place (struct_scp_let_freeable), unless the local is marked as one whose
 * lambdas this pass frees.  So the mark is not for such a struct: the pass
 * freed `f`, marked the local, and `b` -- the box and its lambda -- leaked
 * with the flag only and nothing said (three functions of the fixture
 * struct-field-closure-sum-freed; step 8's twelfth part).
 * TUR_OSIG_NO_UNCOVERED=1: as before. */
static bool g_uncovered_rule = true;
static bool holds_closure_erased(const Type *t);
static bool fn_field_uncovered(Os *os, const Type *t) {
    if (!g_uncovered_rule || !t || t->kind != TY_ADT || !t->as.adt_.def) return false;
    const AdtDef *d = t->as.adt_.def;
    if (d->n_ctors != 1 || !d->ctors[0] || d->n_type_params != 0) return false;
    bool was = osig_fn_leaf_on();
    osig_set_fn_leaf(true);
    uint32_t m = osig_struct_owned_fields(os->e, t);
    osig_set_fn_leaf(was);
    for (uint32_t fi = 0; fi < d->ctors[0]->n_fields && fi < 31; fi++) {
        const CtorField *f = &d->ctors[0]->fields[fi];
        if ((m & (1u << fi)) || f->full_type) continue;
        const AdtDef *in = f->drop_inner_def ? f->drop_inner_def : f->erased_adt;
        if (!in) continue;
        Type it = type_adt((AdtDef *)in);
        if (holds_closure_erased(&it)) return true;
    }
    return false;
}
static bool local_fn_leaf(Os *os, const Type *t) {
    return t && t->kind != TY_FN && !borrowy(t) && user_fn(os) &&
           (!holds_counted(t) || (!os->performs && !(os->cur && os->cur->performs))) &&
           holds_closure(t, 0) &&
           osig_type_droppable_fn(os->e, t) && !fn_field_uncovered(os, t);
}
/* (a `^mut` local too, EXPERIMENT of step 8's twenty-third part: one no
 * lambda captured, in a function that performs nothing.
 * TUR_OSIG_NO_MUT_FN_LEAF=1: as before, never.) */
static bool mut_fn_leaf_ok(const Os *os, const Binding *b) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_MUT_FN_LEAF") != NULL;
    return !off && !b->is_mut_cell && !b->is_param && !b->is_borrow && os->cur && !os->cur->opaque &&
           !os->performs && !os->cur->performs;
}
static bool local_frees_fns(Os *os, const Binding *b) {
    return b && !b->is_global && (!b->is_mut || mut_fn_leaf_ok(os, b)) && local_fn_leaf(os, &b->type);
}
static void frees_fns_mark(Os *os, Binding *b) {
    if (!os->dry && local_frees_fns(os, b)) b->osig_frees_fns = true;
}
/* The fields of a struct that own memory, one holding a sum of lambdas,
 * `(defstruct W [b : (Option (fn ...)) n : int])`, included. */
static uint32_t owned_fields(Os *os, const Type *t) {
    uint32_t m = osig_struct_owned_fields(os->e, t);
    if (!local_fn_leaf(os, t)) return m;
    osig_set_fn_leaf(true);
    m |= osig_struct_owned_fields(os->e, t);
    osig_set_fn_leaf(false);
    return m;
}
static Expr *mk_drop_x(Os *os, Binding *b, Span sp);
static Expr *mk_drop(Os *os, Binding *b, Span sp) {
    bool leaf = (g_drop_replaced == 2 && b->is_global && fn_global_free_ok(b)) ||
                local_frees_fns(os, b);
    if (leaf) osig_set_fn_leaf(true);
    Expr *r = mk_drop_x(os, b, sp);
    if (leaf) osig_set_fn_leaf(false);
    if (r) pdropped_add(b);
    if (r && leaf && !b->is_global) { frees_fns_mark(os, b); taken_add(b); }
    return r;
}
/* Set while a branch frees what another branch handed on (join_arms). */
static bool g_join_drop;
/* A let-bound lambda one branch handed on: the base compiler frees it on no
 * path then (osig_fn_fate 2), so a branch that still holds it frees it here,
 * through its header.  Not a parameter's {code, data} pair, whose data word
 * can be a bare code pointer. */
static bool fn_join_free(Os *os, const Binding *b) {
    return g_join_drop && b->type.kind == TY_FN && b->type.as.fn.boxed && !b->is_poly_fn &&
           !b->is_param && b->osig_let_bound && !b->is_mut && !b->osig_shared && user_fn(os) &&
           !os->performs && !(os->cur && os->cur->performs);
}
/* TUR_OSIG_NO_TAKE_FN=1: a lambda does not take over a plain function
 * parameter it captured, and a path that keeps none does not free it (the
 * behaviour before step 8's ninth part). */
static bool g_take_fn_params = true;
/* The function-typed argument being walked goes to a parameter its callee
 * takes over (walk_call; read where a local lambda's move is recorded). */
static bool g_take_slot = false;
static bool cur_param(const Os *os, const Binding *b);
/* TUR_OSIG_NO_SET_FREE=1: a `set!` of a `^mut` local that holds a lambda
 * frees nothing (the behaviour before step 8's tenth part). */
static bool g_free_replaced_fn = true;
static bool user_fn(const Os *os);
/* A `^mut` local that holds a lambda as a box with a header, whose one
 * owner the local is.  Not one a lambda captured (it lives in a cell the
 * lambda shares), one with a second holder, or in a function that
 * performs (a `set!` after a `perform` runs once per resume). */
static bool mut_fn_local_shape(const Os *os, const Binding *b) {
    return g_free_replaced_fn && b->is_mut && !b->is_param && !b->is_global && !b->is_mut_cell &&
           !b->is_borrow && b->type.kind == TY_FN && b->type.as.fn.boxed && !b->type.as.fn.cfnptr &&
           !b->is_poly_fn && !b->is_fat && os->cur && !os->cur->opaque && user_fn(os) &&
           !os->performs && !os->cur->performs;
}
static bool mut_fn_local_free_ok(const Os *os, const Binding *b) {
    return mut_fn_local_shape(os, b) && !b->osig_shared && !b->osig_counted &&
           b->osig_role == ROLE_OWNER;
}
/* A plain function-typed parameter (the by-value {env, fn} pair) that the
 * function being walked took over.  Not in a lambda or a method, which are
 * called through a type that cannot say "takes over"; not in a function
 * that performs. */
static uint32_t class_own(const TypeClass *tc, uint32_t midx);
static bool plain_fn_owned(const Os *os, const Binding *b) {
    if (!g_take_fn_params || !b || !b->is_param || b->is_fat || b->is_mut || b->is_borrow ||
        b->is_global || borrowy(&b->type) || b->osig_role != ROLE_OWNER)
        return false;
    /* (the pair, or the one handle a function type that is not all words
     * travels as -- `(fn [D] bool)` over a struct: a box with a header, a
     * constant one for a named function) */
    if (!b->is_poly_fn && !(b->type.kind == TY_FN && !b->type.as.fn.cfnptr)) return false;
    /* (an instance method: only a parameter its class owns -- one some
     * instance took over, so every call hands it over and each instance
     * that does not pass it on has to free it: `(tagf [w f] (adder (f 4)))`
     * beside `(tagf [w f] f)`.  Step 8, twenty-first part;
     * TUR_OSIG_NO_METHOD_FN_FREE) */
    if (os->cur && os->cur->is_method) {
        static int off = -1;
        if (off < 0) off = getenv("TUR_OSIG_NO_METHOD_FN_FREE") != NULL;
        /* (an owner's osig_param_idx is 0: find it by position) */
        uint32_t i = 0;
        const FnDef *mfd = os->cur->fd;
        for (uint32_t k = 0; mfd && k < mfd->n_params && k < 32; k++)
            if (mfd->params[k] == b) i = k + 1;
        if (off || !i || !(class_own(os->cur->tc, os->cur->midx) & (1u << (i - 1)))) return false;
    }
    return os->cur && !os->cur->is_closure && !os->cur->opaque &&
           cur_param(os, b) && !os->performs && !os->cur->performs;
}
static Expr *mk_drop_x(Os *os, Binding *b, Span sp) {
    Elab *e = os->e;
    if (lambda_struct_in_effect_fn(os, &b->type)) {
        why_unfreed(os, "struct-left-to-base", b, sp);
        return NULL;
    }
    if (b->osig_captured || cap_pinned(os, b)) {
        os->n_leak_capture++;
        if (b->osig_captured) warn_given_up(os, b, sp, false);
        if (b->osig_ppin && !b->osig_fmoved && b->osig_moved == MV_NO && !os->dry && !b->is_param &&
            !b->is_mut)
            pinheld_add(b);
        return NULL;
    }
    if (b->osig_shell) {
        Binding *tn = mk_local(e, "d", b->type, sp);
        scope_add(e->scope, tn);
        Expr *rel = osig_build_node_release(e, tn, sp);
        if (!rel) { os->n_leak_nodrop++; return NULL; }
        osig_retarget(rel, tn, b);
        os->n_drops++;
        return rel;
    }
    if (fn_bind(b) && (b->osig_fn_fate == 3 || fn_join_free(os, b) || b->osig_counted)) {
        /* a lambda a `match` took out of a node (match_arms): the base
         * compiler frees nothing a node holds, so this pass frees it */
        Type bt = b->type;
        if (bt.kind == TY_FN) bt.as.fn.boxed = true;   /* (a handle, not a bare code pointer) */
        Binding *tn = mk_local(e, "d", bt, sp);
        scope_add(e->scope, tn);
        Expr *cd = osig_build_closure_drop(e, tn, sp);
        if (!cd) { os->n_leak_nodrop++; return NULL; }
        os->n_drops++;
        /* (read into a local first, as for a global below: a `match` binder
         * can be a pointer in C) */
        return mk_let1(e, tn, mk_var(e, b, sp), cd, sp);
    }
    if (g_drop_replaced == 2 && bare_fn_global_free_ok(b)) {
        /* the value a reassigned global held, a bare function value: the
         * base compiler frees nothing a global holds, and no lambda may be
         * running from it (fn_global_free_ok).  Through its header, which
         * leaves a named function's constant box alone. */
        Binding *tn = mk_local(e, "d", b->type, sp);
        scope_add(e->scope, tn);
        Expr *cd = osig_build_closure_drop(e, tn, sp);
        if (!cd) { os->n_leak_nodrop++; return NULL; }
        os->n_drops++;
        /* (read into a local first: such a global is a pointer in C, not
         * the carrier word the drop's cast starts from) */
        return mk_let1(e, tn, mk_var(e, b, sp), cd, sp);
    }
    if (fn_bind(b) && mut_fn_local_free_ok(os, b)) {
        /* the lambda a `^mut` local holds, wherever the walk frees an
         * owner: at a `set!` of the local (the value it held), on a path
         * that did not hand it on, at a `return`, where its scope ends.
         * The base compiler frees a let-bound lambda where its scope ends
         * and nothing where it is replaced, and judges the scope end by
         * the lambda the local was bound to; so for these the scope's own
         * free is off (scope_end) and every free is this pass's.  Through
         * the header, which knows what the lambda's captured data needs
         * released and leaves a named function's constant box alone. */
        Binding *tn = mk_local(e, "d", b->type, sp);
        scope_add(e->scope, tn);
        Expr *cd = osig_build_closure_drop(e, tn, sp);
        if (!cd) { os->n_leak_nodrop++; return NULL; }
        os->n_drops++;
        if (g_trace && !os->dry)
            fprintf(stderr, "osig: mut-lambda-freed '%s' (line %u%s)\n",
                    b->name ? b->name->name : "?", (unsigned)sp.line,
                    g_drop_replaced == 1 ? ", replaced" : "");
        return mk_let1(e, tn, mk_var(e, b, sp), cd, sp);
    }
    if (fn_bind(b) && plain_fn_owned(os, b)) {
        /* a plain function-typed parameter this function took over, on a
         * path that handed it to nobody: the caller gave it up, so nothing
         * else frees it.  (Not where a `perform` may be resumed twice: the
         * free would run once per resume.) */
        Expr *pd = NULL;
        if (b->is_poly_fn) pd = osig_build_polyfn_drop(e, b, sp);
        else {
            Type bt = b->type;
            bt.as.fn.boxed = true;   /* (a handle, not a bare code pointer) */
            Binding *tn = mk_local(e, "d", bt, sp);
            scope_add(e->scope, tn);
            Expr *cd = osig_build_closure_drop(e, tn, sp);
            if (cd) pd = mk_let1(e, tn, mk_var(e, b, sp), cd, sp);
        }
        if (!pd) { os->n_leak_nodrop++; return NULL; }
        os->n_drops++;
        if (g_trace && !os->dry)
            fprintf(stderr, "osig: fn-param-freed '%s' (line %u)\n", b->name ? b->name->name : "?",
                    (unsigned)sp.line);
        return pd;
    }
    if (fn_bind(b)) {
        /* a lambda nothing took: the base compiler frees one it can see
         * never left its scope; this pass adds no free of its own */
        if (g_trace && !os->dry && b->is_param)
            fprintf(stderr, "osig: fn-param-unfreed '%s' take=%d fat=%d mut=%d borrow=%d role=%d poly=%d kind=%d "
                            "cfn=%d method=%d closure=%d opaque=%d curp=%d perf=%d idx=%u own=%x\n",
                    b->name ? b->name->name : "?", (int)g_take_fn_params, (int)b->is_fat, (int)b->is_mut,
                    (int)b->is_borrow, (int)b->osig_role, (int)b->is_poly_fn, (int)b->type.kind,
                    b->type.kind == TY_FN ? (int)b->type.as.fn.cfnptr : -1, os->cur ? (int)os->cur->is_method : -1,
                    os->cur ? (int)os->cur->is_closure : -1, os->cur ? (int)os->cur->opaque : -1,
                    (int)cur_param(os, b), (int)(os->performs || (os->cur && os->cur->performs)),
                    (unsigned)b->osig_param_idx,
                    os->cur && os->cur->is_method ? (unsigned)class_own(os->cur->tc, os->cur->midx) : 0u);
        why_unfreed(os, "lambda-left-to-base", b, sp);
        return NULL;
    }
    if (!osig_type_droppable(e, &b->type)) {
        os->n_leak_nodrop++;
        why_unfreed(os, "no-glue", b, sp);
        if (!os->dry && g_final && !b->is_param && !b->is_global && !b->is_mut) noglue_add(b);
        warn_given_up(os, b, sp, true);
        return NULL;
    }
    /* a struct: the fields it still holds (or the ones a join names) */
    uint32_t owned = osig_struct_owned_fields(e, &b->type);
    uint32_t mask = os->force_mask ? os->force_mask : ~b->osig_fmoved;
    if (owned && !(owned & mask)) return NULL;
    Binding *tmp = mk_local(e, "d", b->type, sp);
    scope_add(e->scope, tmp);
    Expr *call = (g_drop_replaced == 2 || (!owned && (g_drop_replaced == 1 || setdrop_has(b))))
                     ? osig_build_drop_replaced(e, tmp, owned ? (owned & mask) : ~0u, sp)
                 : owned ? osig_build_drop_fields(e, tmp, owned & mask, sp)
                         : osig_build_drop(e, tmp, sp);
    if (!call) { os->n_leak_nodrop++; return NULL; }
    osig_retarget(call, tmp, b);
    os->n_drops++;
    return call;
}
/* A call that was in tail position no longer is, once a free follows it. */
static void untail(Expr *x) {
    if (!x) return;
    switch (x->kind) {
    case EX_CALL: x->as.call_.is_tail_call = false; x->as.call_.is_tail_self_call = false; break;
    case EX_IF: untail(x->as.if_.then_); untail(x->as.if_.else_or_null); break;
    case EX_LET: case EX_LETREC: untail(x->as.let_.body); break;
    case EX_ASCRIBE: untail(x->as.ascribe_.inner); break;
    case EX_DO: {
        uint32_t n = x->as.do_.n;
        while (n > 0 && x->as.do_.items[n - 1] && x->as.do_.items[n - 1]->kind == EX_DEFER) n--;
        if (n) untail(x->as.do_.items[n - 1]);
        break;
    }
    case EX_MATCH:
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++) untail(x->as.match_.arms[i].body);
        break;
    default: break;
    }
}
/* A function value boxed on the C stack "for the call's frame" must not be
 * the value of an expression this pass wraps in a block of its own: the block
 * ends before the value is read.  Such a box goes on the heap instead. */
static bool unstack_visit(const Expr *x, void *ud) {
    if (!x) return false;
    Expr *m = (Expr *)x;
    if (x->kind == EX_FN_TO_FAT) m->as.fn_to_fat_.stack_ok = false;
    if (x->kind == EX_POLY_TO_FAT) m->as.poly_to_fat_.stack_ok = false;
    if (x->kind == EX_CLOSURE || x->kind == EX_FN || x->kind == EX_FN_DEF) return false;
    cps_visit_children(x, unstack_visit, ud);
    return false;
}
static bool holds_closure(const Type *t, int depth);
static void unstack(Expr *x) {
    if (!x) return;
    TypeKind k = x->type.kind;
    if (k == TY_FN || k == TY_TYVAR || k == TY_PTR_VOID || k == TY_ANY || holds_closure(&x->type, 0))
        unstack_visit(x, NULL);
}
/* Is `x` a function-valued local that nothing assigns, read as it is? */
static bool fn_var_after_ok(const Expr *x) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_FN_VAR_AFTER") != NULL;
    if (off || !x || x->kind != EX_VAR || x->type.kind != TY_FN) return false;
    const Binding *b = x->as.var.binding;
    return b && !b->is_mut && !b->is_mut_cell && !b->is_global && !b->source_fn_def;
}
/* Is `x` the box of a named function or of a lambda that captures nothing?
 * Building it reads no value, so it is the same built after the frees. */
static bool fn_ref_after_ok(const Expr *x) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_FN_REF_AFTER") != NULL;
    if (off || !x || x->kind != EX_FN_TO_FAT || x->type.kind != TY_FN) return false;
    const Expr *in = x->as.fn_to_fat_.inner;
    if (!in || in->kind != EX_VAR || x->as.fn_to_fat_.inner_is_fat) return false;
    const Binding *b = in->as.var.binding;
    return b && (b->source_fn_def || b->is_lifted_lambda) && !b->is_param && !b->is_mut && !b->is_mut_cell;
}
/* `*slot`, then `drops`, yielding `*slot`'s value. */
static void run_after(Os *os, Expr **slot, Expr **drops, uint32_t n) {
    Elab *e = os->e;
    if (n == 0) return;
    Expr *x = *slot;
    Span sp = x ? x->span : drops[0]->span;
    Expr *nil = expr_new(e->arena, EX_NIL_LIT, TYPE_NIL, sp);
    Expr **items = (Expr **)malloc((n + 2) * sizeof(Expr *));
    uint32_t k = 0;
    if (!x) {
        for (uint32_t i = 0; i < n; i++) items[k++] = drops[i];
        items[k++] = nil;
        *slot = mk_do(e, items, k, TYPE_NIL, sp);
    } else if (x->type.kind == TY_NEVER) {
        /* never falls out of it */
    } else if (void_type(&x->type)) {
        untail(x);
        items[k++] = x;
        for (uint32_t i = 0; i < n; i++) items[k++] = drops[i];
        items[k++] = nil;
        *slot = mk_do(e, items, k, x->type, sp);
    } else if (fn_var_after_ok(x)) {
        /* (a function value that is a local nothing assigns reads the same
         * after the frees as before them: no local to carry it.  The effect
         * backend lowers no local bound to a function value that is no
         * closure box, so the carry took a function that performs out of
         * that backend and its program did not build -- `(T2 m14 m15) m14`
         * with `m15` to free, as the arm of a `match` it lowers arm by arm:
         * the generator's seed 155 program 297, probe n756; step 8,
         * twenty-eighth part.  TUR_OSIG_NO_FN_VAR_AFTER=1 carries it again.) */
        for (uint32_t i = 0; i < n; i++) items[k++] = drops[i];
        items[k++] = x;
        *slot = mk_do(e, items, k, x->type, sp);
    } else if (fn_ref_after_ok(x)) {
        /* (the same for the box of a named function or of a lambda that
         * captures nothing: `((if c (fn [x] (+ x (vec-len v))) (fn [x] x))
         * 5)` with `v` to free on the arm whose lambda does not take it,
         * in a function that performs -- the generator's seed 280 program
         * 172, probe n849.  TUR_OSIG_NO_FN_REF_AFTER=1 carries it again.) */
        unstack(x);
        for (uint32_t i = 0; i < n; i++) items[k++] = drops[i];
        items[k++] = x;
        *slot = mk_do(e, items, k, x->type, sp);
    } else {
        untail(x);
        unstack(x);
        Binding *r = mk_local(e, "r", x->type, sp);
        for (uint32_t i = 0; i < n; i++) items[k++] = drops[i];
        items[k++] = mk_var(e, r, sp);
        *slot = mk_let1(e, r, x, mk_do(e, items, k, x->type, sp), sp);
    }
    free(items);
}

static bool tracked(Os *os, const Type *t);
/* Does `x` read `b`, or a local that views it? */
typedef struct { const Binding *b; bool hit; } ORef;
static bool refs_visit(const Expr *x, void *ud) {
    ORef *r = (ORef *)ud;
    if (!x || r->hit) return false;
    if (x->kind == EX_VAR && x->as.var.binding &&
        (x->as.var.binding == r->b || x->as.var.binding->osig_root == r->b)) {
        r->hit = true;
        return false;
    }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure) {
        for (uint32_t i = 0; i < x->as.closure_.closure->n_captures; i++)
            if (x->as.closure_.closure->captures[i] == r->b) r->hit = true;
        return false;
    }
    cps_visit_children(x, refs_visit, ud);
    return false;
}
static bool is_self_tail(Os *os, const Expr *x) {
    if (!x || x->kind != EX_CALL || x->as.call_.ctor || x->as.call_.fn_expr) return false;
    if (x->as.call_.is_tail_self_call || x->as.call_.is_tail_call) return true;
    const Binding *fb = loop_fn(x->as.call_.fn_binding);
    return fb && os->cur && fb->source_fn_def == os->cur->fd;
}
static bool tail_has_call(Os *os, const Expr *x) {
    if (!x) return false;
    switch (x->kind) {
    case EX_CALL: return is_self_tail(os, x);
    case EX_IF: return tail_has_call(os, x->as.if_.then_) || tail_has_call(os, x->as.if_.else_or_null);
    case EX_LET: case EX_LETREC: return tail_has_call(os, x->as.let_.body);
    case EX_ASCRIBE: return tail_has_call(os, x->as.ascribe_.inner);
    case EX_DO: {
        uint32_t n = x->as.do_.n;
        while (n > 0 && x->as.do_.items[n - 1] && x->as.do_.items[n - 1]->kind == EX_DEFER) n--;
        return n ? tail_has_call(os, x->as.do_.items[n - 1]) : false;
    }
    case EX_MATCH:
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
            if (tail_has_call(os, x->as.match_.arms[i].body)) return true;
        return false;
    default: return false;
    }
}
/* ---- the arguments of a self tail call, computed before the turn ends ----
 *
 * `(build (- n 1) (map-assoc m n n))`: `m` ends with this turn, its free
 * has to go before the call for the loop to stay a loop, and the new
 * argument reads `m`.  That was refused ("a local a self tail call still
 * views would have to be freed after the call"), and the rewrite the
 * refusal asked for is the one made here, before the function is first
 * walked: the arguments are computed into locals, in the order written, and
 * the call is handed the locals --
 *     (let [a0 (- n 1)  a1 (map-assoc m n n)] (build a0 a1))
 * -- so the walk sees a local that owns (or views) the new argument, frees
 * `m` after it is made, and the call still ends the turn.
 *
 * Only where it is needed: a tracked argument that is not a plain read and
 * mentions a tracked local of this function other than a parameter the call
 * passes on in its own place.  Every argument before the last such one is
 * bound too unless its value cannot depend on when it is computed
 * (order_free), so nothing runs in another order than written. */
static bool order_free(const Expr *x);
static bool hidden_local(const Binding *b) {
    return b && b->name && strncmp(b->name->name, "__osig_", 7) == 0;
}
/* a local tail_args_bind made */
static bool ta_local(const Binding *b) {
    return b && b->name && strncmp(b->name->name, "__osig_ta", 9) == 0;
}
typedef struct { Os *os; const Expr *call; const FnDef *fd; bool hit; } OTaRef;
static bool ta_refs_visit(const Expr *x, void *ud) {
    OTaRef *r = (OTaRef *)ud;
    if (!x || r->hit) return false;
    if (x->kind == EX_VAR && x->as.var.binding) {
        const Binding *b = x->as.var.binding;
        if (b->is_global || !tracked(r->os, &b->type)) return false;
        /* (a parameter the call hands on in its own place does not end) */
        for (uint32_t i = 0; i < r->fd->n_params && i < r->call->as.call_.n_args; i++) {
            const Expr *a = r->call->as.call_.args[i];
            if (r->fd->params[i] == b && a && a->kind == EX_VAR && a->as.var.binding == b) return false;
        }
        r->hit = true;
        return false;
    }
    cps_visit_children(x, ta_refs_visit, ud);
    return false;
}
static void tail_args_bind(Os *os, Expr **slot, const FnDef *fd) {
    Expr *x = *slot;
    if (!x) return;
    switch (x->kind) {
    case EX_IF:
        tail_args_bind(os, &x->as.if_.then_, fd);
        if (x->as.if_.else_or_null) tail_args_bind(os, &x->as.if_.else_or_null, fd);
        return;
    case EX_LET: case EX_LETREC: tail_args_bind(os, &x->as.let_.body, fd); return;
    case EX_ASCRIBE: tail_args_bind(os, &x->as.ascribe_.inner, fd); return;
    case EX_DO: {
        uint32_t n = x->as.do_.n;
        while (n > 0 && x->as.do_.items[n - 1] && x->as.do_.items[n - 1]->kind == EX_DEFER) n--;
        if (n) tail_args_bind(os, &x->as.do_.items[n - 1], fd);
        return;
    }
    case EX_MATCH:
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++) tail_args_bind(os, &x->as.match_.arms[i].body, fd);
        return;
    case EX_CALL: {
        const Binding *fb = loop_fn(x->as.call_.fn_binding);
        if (x->as.call_.ctor || x->as.call_.fn_expr || x->as.call_.dict_arg || !fb || fb->source_fn_def != fd) return;
        if (fd->is_variadic || x->as.call_.n_args != fd->n_params || x->as.call_.n_args > 32) return;
        int last = -1;
        for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
            const Expr *a = x->as.call_.args[i];
            if (!a) return;
            if (order_free(a) || !tracked(os, &a->type)) continue;
            OTaRef r = { os, x, fd, false };
            ta_refs_visit(a, &r);
            if (r.hit) last = (int)i;
        }
        if (last < 0) return;
        Elab *e = os->e;
        Binding *bs[32];
        Expr *inits[32];
        memset(bs, 0, sizeof bs);
        for (int i = 0; i <= last; i++) {
            Expr *a = x->as.call_.args[i];
            if (order_free(a)) continue;
            bs[i] = mk_local(e, "ta", a->type, a->span);
            inits[i] = a;
            x->as.call_.args[i] = mk_var(e, bs[i], a->span);
        }
        Expr *body = x;
        for (int i = last; i >= 0; i--)
            if (bs[i]) body = mk_let1(e, bs[i], inits[i], body, x->span);
        *slot = body;
        return;
    }
    default: return;
    }
}
static Expr *mk_drop(Os *os, Binding *b, Span sp);
/* ---- a function value past a free, in a function that may perform -------
 *
 * `(let [f (match (somef 1) (Some g) inc (None) dbl)] ...)`: the scrutinee
 * is freed once the match has its value, and that value is carried past the
 * free in a local.  The effect backend does not lower a local bound to a
 * function value that is no closure box (the base compiler refuses `(let [f
 * (let [r inc] r)] ...)` in a function that performs too), so the function
 * leaves that backend -- and fails to build if it performs, or if a caller
 * that performs needs it there.  Where every tail of the value is a lambda
 * that captures nothing or a function's name, the frees go BEFORE it
 * instead: nothing is carried.  (A lambda that captures is left to the
 * carry: the effect backend lowers one only where it lowers the whole
 * `match`, which a free written in the arm prevents.) */
static bool fn_tail_stuck(const Expr *x) {
    return x && x->type.kind == TY_FN && !(x->type.as.fn.boxed && !x->type.as.fn.cfnptr);
}
static bool fn_leaf_const(const Expr *x) {
    for (int d = 0; x && d < 8; d++) {
        switch (x->kind) {
        case EX_POLY_WRAP: x = x->as.poly_wrap_.inner; continue;
        case EX_POLY_TO_FAT: x = x->as.poly_to_fat_.inner; continue;
        case EX_FN_TO_FAT: x = x->as.fn_to_fat_.inner; continue;
        case EX_FN: return true;
        case EX_CLOSURE:
            return x->as.closure_.closure && x->as.closure_.closure->n_captures == 0;
        case EX_VAR: {
            const Binding *b = x->as.var.binding;
            return b && (b->source_fn_def || b->is_lifted_lambda) && !b->is_param;
        }
        default: return false;
        }
    }
    return false;
}
/* (through a `let` to its body: an arm that is itself a `match` has its
 * scrutinee bound by one, `(let [__sc_N (somef 6)] (match __sc_N ..))`.
 * Stopped there, a `match` of lambdas under a `match` of lambdas -- both
 * scrutinees owned -- was carried past the outer free in a local, which the
 * effect backend does not lower: the program built without the flag and
 * not with it.  The generator's seed 149 program 158, probe n755; step 8,
 * twenty-seventh part.  TUR_OSIG_NO_FN_TAILS_THRU_LET=1 stops there again.) */
static bool fn_tails_thru_let(void) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_FN_TAILS_THRU_LET") != NULL;
    return !off;
}
static bool fn_tails_const(const Expr *x, int depth) {
    if (!x || depth > 24) return false;
    switch (x->kind) {
    case EX_LET:
        return fn_tails_thru_let() && fn_tails_const(x->as.let_.body, depth + 1);
    case EX_IF:
        return x->as.if_.else_or_null && fn_tails_const(x->as.if_.then_, depth + 1) &&
               fn_tails_const(x->as.if_.else_or_null, depth + 1);
    case EX_ASCRIBE: return fn_tails_const(x->as.ascribe_.inner, depth + 1);
    case EX_DO: {
        uint32_t k = x->as.do_.n;
        if (!k || !x->as.do_.items[k - 1] || x->as.do_.items[k - 1]->kind == EX_DEFER) return false;
        return fn_tails_const(x->as.do_.items[k - 1], depth + 1);
    }
    case EX_MATCH:
        if (!x->as.match_.n_arms) return false;
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
            if (!fn_tails_const(x->as.match_.arms[i].body, depth + 1)) return false;
        return true;
    default: return fn_leaf_const(x);
    }
}
/* Is a tail of `x` a lambda that captures, written there? */
static bool fn_tails_capture(const Expr *x, int depth) {
    if (!x || depth > 24) return false;
    switch (x->kind) {
    case EX_IF:
        return fn_tails_capture(x->as.if_.then_, depth + 1) ||
               (x->as.if_.else_or_null && fn_tails_capture(x->as.if_.else_or_null, depth + 1));
    case EX_ASCRIBE: return fn_tails_capture(x->as.ascribe_.inner, depth + 1);
    case EX_POLY_WRAP: return fn_tails_capture(x->as.poly_wrap_.inner, depth + 1);
    case EX_POLY_TO_FAT: return fn_tails_capture(x->as.poly_to_fat_.inner, depth + 1);
    case EX_FN_TO_FAT: return fn_tails_capture(x->as.fn_to_fat_.inner, depth + 1);
    case EX_LET: case EX_LETREC: return fn_tails_capture(x->as.let_.body, depth + 1);
    case EX_DO: {
        uint32_t k = x->as.do_.n;
        return k && x->as.do_.items[k - 1] && fn_tails_capture(x->as.do_.items[k - 1], depth + 1);
    }
    case EX_MATCH:
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
            if (fn_tails_capture(x->as.match_.arms[i].body, depth + 1)) return true;
        return false;
    case EX_CLOSURE: return x->as.closure_.closure && x->as.closure_.closure->n_captures > 0;
    default: return false;
    }
}
static void unstack(Expr *x);
static void fn_tails_place(Os *os, Expr **slot, Binding **bs, uint32_t n) {
    Expr *x = *slot;
    switch (x->kind) {
    case EX_IF:
        fn_tails_place(os, &x->as.if_.then_, bs, n);
        fn_tails_place(os, &x->as.if_.else_or_null, bs, n);
        return;
    case EX_ASCRIBE: fn_tails_place(os, &x->as.ascribe_.inner, bs, n); return;
    case EX_LET:
        if (fn_tails_thru_let()) { fn_tails_place(os, &x->as.let_.body, bs, n); return; }
        break;
    case EX_DO: fn_tails_place(os, &x->as.do_.items[x->as.do_.n - 1], bs, n); return;
    case EX_MATCH:
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
            fn_tails_place(os, &x->as.match_.arms[i].body, bs, n);
        return;
    default: break;
    }
    Expr **items = (Expr **)malloc((n + 1) * sizeof(Expr *));
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        Expr *d = mk_drop(os, bs[i], x->span);
        if (d) items[k++] = d;
    }
    if (k) {
        unstack(x);
        items[k++] = x;
        *slot = mk_do(os->e, items, k, x->type, x->span);
    }
    free(items);
}
/* The owners `bs` end after `*slot`'s value is computed: free them there.
 * Where the value is a tail call to this function that reads none of them,
 * they are freed BEFORE it (its arguments first), so the call stays a tail
 * call -- a loop written as recursion must not grow the stack. */
/* (the `do`s retain_wrap wrote, and the name each retains) */
typedef struct { const Expr *x; Binding *b; const Expr *at; } RWrap;
static RWrap *g_rwrap;
static uint32_t g_n_rwrap, g_cap_rwrap;
static void rwrap_add(const Expr *x, Binding *b, const Expr *at) {
    if (g_n_rwrap == g_cap_rwrap) {
        g_cap_rwrap = g_cap_rwrap ? g_cap_rwrap * 2 : 16;
        g_rwrap = (RWrap *)realloc(g_rwrap, g_cap_rwrap * sizeof *g_rwrap);
    }
    g_rwrap[g_n_rwrap].x = x;
    g_rwrap[g_n_rwrap].at = at;
    g_rwrap[g_n_rwrap++].b = b;
}
static Binding *rwrap_find(const Expr *x) {
    for (uint32_t i = 0; i < g_n_rwrap; i++) if (g_rwrap[i].x == x) return g_rwrap[i].b;
    return NULL;
}
static const Expr *rwrap_at(const Expr *x) {
    for (uint32_t i = 0; i < g_n_rwrap; i++) if (g_rwrap[i].x == x) return g_rwrap[i].at;
    return NULL;
}
static void rwrap_forget(const Expr *x) {
    for (uint32_t i = 0; i < g_n_rwrap; i++) if (g_rwrap[i].x == x) g_rwrap[i].x = NULL;
}
static void uncount(Os *os, Binding *b, Span sp);
/* `x` is `(do (retain rb) ..)` and ends in a tail call: is every retain of
 * `rb` on the way to that call for an argument of it (the very expression
 * the store queued, retain_pend), and does no other argument that can
 * still view `rb` when the callee runs name it?  (A plain value is
 * computed before the call.)  The way to the call goes through what
 * tail_args_bind and an inner scope's frees put around it: `(let [a0 ..]
 * (do (free p) (f a0 rb ..)))`. */
static bool rwrap_cancels(Os *os, const Expr *x, Binding *rb) {
    const Expr *at[8];
    uint32_t w = 0, hit = 0;
    for (int d = 0; x && d < 32; d++) {
        if (x->kind == EX_DO && rwrap_find(x) == rb) {
            if (w == 8) return false;
            at[w++] = rwrap_at(x);
            x = x->as.do_.items[1];
        } else if (x->kind == EX_DO) {
            uint32_t k = x->as.do_.n;
            while (k > 0 && x->as.do_.items[k - 1] && x->as.do_.items[k - 1]->kind == EX_DEFER) k--;
            if (!k) return false;
            x = x->as.do_.items[k - 1];
        } else if (x->kind == EX_LET) {
            for (uint32_t i = 0; i < x->as.let_.n; i++) {
                const Expr *in = x->as.let_.bindings[i].init;
                if (!in || (!fnish(in) && !tracked(os, &in->type))) continue;
                ORef r = { rb, false };
                refs_visit(in, &r);
                if (r.hit) return false;
            }
            x = x->as.let_.body;
        } else if (x->kind == EX_ASCRIBE) {
            x = x->as.ascribe_.inner;
        } else {
            break;
        }
    }
    if (!x || x->kind != EX_CALL || !is_self_tail(os, x)) return false;
    for (uint32_t a = 0; a < x->as.call_.n_args; a++) {
        const Expr *arg = x->as.call_.args[a];
        if (!arg) continue;
        bool mine = false;
        for (uint32_t i = 0; i < w; i++) if (at[i] == arg) mine = true;
        if (mine) { hit++; continue; }
        if (!fnish(arg) && !tracked(os, &arg->type)) continue;
        ORef r = { rb, false };
        refs_visit(arg, &r);
        if (r.hit) return false;
    }
    return hit == w;
}
static void place_drops(Os *os, Expr **slot, Binding **bs, uint32_t n) {
    Elab *e = os->e;
    Expr *x = *slot;
    if (n == 0) return;
    if (x && x->type.kind == TY_NEVER) return;
    if (fn_tail_stuck(x) && fn_tails_const(x, 0)) {
        fn_tails_place(os, slot, bs, n);
        return;
    }
    if (x && tail_has_call(os, x)) {
        switch (x->kind) {
        case EX_IF:
            if (x->as.if_.else_or_null) {
                place_drops(os, &x->as.if_.then_, bs, n);
                place_drops(os, &x->as.if_.else_or_null, bs, n);
                return;
            }
            break;
        case EX_LET: case EX_LETREC: place_drops(os, &x->as.let_.body, bs, n); return;
        case EX_ASCRIBE: place_drops(os, &x->as.ascribe_.inner, bs, n); return;
        case EX_DO: {
            /* `(do (retain g) CALL)` (retain_wrap) with `g`'s release due
             * after CALL, a tail call: the two cancel.  The store in CALL
             * takes the name's own hold, as a move would, and nothing is
             * left to do after the call.  Only where CALL names `g` for
             * its stores and for nothing else (rwrap_cancels): a callee
             * handed `g` a second time, to read, may let its hold go
             * and read on. */
            Binding *rb = rwrap_find(x);
            for (uint32_t i = 0; rb && i < n; i++) {
                if (bs[i] != rb) continue;
                Binding **b2 = (Binding **)malloc((n ? n : 1) * sizeof *b2);
                uint32_t w = 0;
                for (uint32_t j = 0; j < n; j++) if (j != i) b2[w++] = bs[j];
                if (rwrap_cancels(os, x, rb)) {
                    *slot = x->as.do_.items[1];
                    rwrap_forget(x);
                    if (g_trace) fprintf(stderr, "osig: retain of '%s' cancelled by its release (line %u)\n",
                                         rb->name ? rb->name->name : "?", (unsigned)x->span.line);
                } else {
                    /* (the call reads the name some other way as well, and
                     * a release after it would end the loop: not counted
                     * after all -- marked where it is bound, which makes
                     * this retain and every other do nothing) */
                    uncount(os, rb, x->span);
                }
                place_drops(os, slot, b2, w);
                free(b2);
                return;
            }
            uint32_t k = x->as.do_.n;
            while (k > 0 && x->as.do_.items[k - 1] && x->as.do_.items[k - 1]->kind == EX_DEFER) k--;
            if (k) { place_drops(os, &x->as.do_.items[k - 1], bs, n); return; }
            break;
        }
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                place_drops(os, &x->as.match_.arms[i].body, bs, n);
            return;
        case EX_CALL: {
            /* (a loop reads what it captured through its env, after any
             * free put before the call: the frees go after it -- the call
             * enters the loop, it is no turn of one) */
            const struct Closure *lcl = call_loop_closure(x);
            bool cap_reads = false;
            for (uint32_t i = 0; lcl && i < n && !cap_reads; i++)
                for (uint32_t k = 0; k < lcl->n_captures && !cap_reads; k++) {
                    const Binding *cap = lcl->captures[k];
                    if (cap && (cap == bs[i] || cap->osig_root == bs[i])) cap_reads = true;
                }
            if (cap_reads) break;
            bool reads = false;
            for (uint32_t i = 0; i < n && !reads; i++) {
                ORef r = { bs[i], false };
                for (uint32_t a = 0; a < x->as.call_.n_args && !r.hit; a++) {
                    const Expr *arg = x->as.call_.args[a];
                    /* (a plain value is computed before the free) */
                    if (arg && (fnish(arg) || tracked(os, &arg->type)))
                        refs_visit(arg, &r);
                }
                reads = r.hit;
            }
            /* (the base compiler frees a lambda at the end of its scope:
             * not one this call still holds) */
            for (uint32_t i = 0; i < n; i++)
                if (fn_bind(bs[i])) {
                    ORef r = { bs[i], false };
                    for (uint32_t a = 0; a < x->as.call_.n_args && !r.hit; a++)
                        if (x->as.call_.args[a]) refs_visit(x->as.call_.args[a], &r);
                    if (r.hit) bs[i]->osig_fn_fate = 0;
                }
            if (reads) {
                /* freeing after the call would turn a loop into recursion */
                if (user_fn(os))
                    /* (a hidden local made by tail_args_bind has no name
                     * a user wrote) */
                    refuse(os, x->span, "a local a self tail call still views would have to be freed "
                                        "after the call (the loop would grow the stack): move it in",
                           hidden_local(bs[0]) ? NULL : bs[0], NULL);
                for (uint32_t i = 0; i < n; i++) why_unfreed(os, "kept-for-tail-call", bs[i], x->span);
                os->n_leak_given += n;
                return;
            }
            uint32_t na = x->as.call_.n_args;
            Expr **items = (Expr **)malloc((n + 1) * sizeof(Expr *));
            uint32_t k = 0;
            bool fn_arg = false;
            for (uint32_t a = 0; a < x->as.call_.n_args; a++)
                if (x->as.call_.args[a] && fnish(x->as.call_.args[a])) fn_arg = true;
            for (uint32_t i = 0; i < n; i++) {
                /* (a lambda that captured this local may be the one the
                 * call is handed: it is not freed under it) */
                if (fn_arg && bs[i]->osig_lent) { why_unfreed(os, "kept-for-tail-call", bs[i], x->span); continue; }
                Expr *d = mk_drop(os, bs[i], x->span);
                if (d) items[k++] = d;
            }
            if (k == 0) { free(items); return; }
            items[k++] = x;
            Expr *body = mk_do(e, items, k, x->type, x->span);
            free(items);
            if (na) {
                Expr *l = expr_new(e->arena, EX_LET, x->type, x->span);
                l->as.let_.bindings = (LetBinding *)arena_alloc(e->arena, na * sizeof(LetBinding));
                uint32_t nl = 0;
                for (uint32_t a = 0; a < na; a++) {
                    Expr *arg = x->as.call_.args[a];
                    /* (a parameter nothing here frees reads the same after
                     * the frees: it needs no copy -- and a `^fat` one, an
                     * int64_t handle, would get a copy typed as a function
                     * pointer) */
                    const Binding *vb = arg && arg->kind == EX_VAR ? arg->as.var.binding : NULL;
                    bool keep = vb && vb->is_param;
                    for (uint32_t i = 0; keep && i < n; i++) if (bs[i] == vb) keep = false;
                    if (keep) continue;
                    Binding *ab = mk_local(e, "a", arg->type, arg->span);
                    ab->let_init = arg;
                    l->as.let_.bindings[nl].binding = ab;
                    l->as.let_.bindings[nl].init = arg;
                    nl++;
                    x->as.call_.args[a] = mk_var(e, ab, arg->span);
                }
                l->as.let_.n = nl;
                l->as.let_.body = body;
                if (nl) body = l;
            }
            *slot = body;
            return;
        }
        default: break;
        }
    }
    Expr **drops = (Expr **)malloc(n * sizeof(Expr *));
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        Expr *d = mk_drop(os, bs[i], x ? x->span : bs[i]->span);
        if (d) drops[k++] = d;
    }
    /* The value is carried past the frees in a local.  Where a tail of it
     * is a lambda that captures, in a function that performs, the effect
     * backend does not lower that local (it lowers a join of capturing
     * lambdas only where it lowers the whole `match`), the function leaves
     * that backend and the program fails to build, with that backend's
     * error and nothing that names the cause.  The frees cannot go before
     * such a tail either (fn_tails_const).  Say it here instead. */
    if (k && x && x->type.kind == TY_FN && fn_tails_capture(x, 0) && user_fn(os) && os->cur &&
        os->cur->performs && !os->cur->is_closure)
        refuse(os, x->span, "a function value is the value of a scope that has something to free, "
                            "in a function that performs an effect", NULL, &x->type);
    run_after(os, slot, drops, k);
    free(drops);
}

/* ---- the walk --------------------------------------------------------- */

static OVal walk(Os *os, Expr **slot, SCtx ctx);

static void ret_note_f(Os *os, uint8_t k, uint32_t params, uint32_t fld);
static void ret_note(Os *os, uint8_t k, uint32_t params) { ret_note_f(os, k, params, 0); }
static void ret_note_f(Os *os, uint8_t k, uint32_t params, uint32_t fld) {
    if (k == R_VIEW || k == R_PARAM) os->n_view_notes++;
    if (k != R_VIEW || !fld) fld = FLD_MIXED;
    if (!os->ret_any) os->ret_fld = fld;
    else if (os->ret_fld != fld) os->ret_fld = FLD_MIXED;
    os->ret_any = true;
    if (os->ret == R_BOT) { os->ret = k; os->ret_params = params; return; }
    if (os->ret == R_MIXED) { os->ret_params |= params; return; }
    bool a_own = os->ret == R_OWNED, b_own = k == R_OWNED;
    if (a_own != b_own) { os->ret = R_MIXED; os->ret_params |= params; return; }
    if (a_own) return;
    if (k == R_VIEW) os->ret = R_VIEW;
    os->ret_params |= params;
}

/* The function's value may view the global `g` (OVal.g). */
static void gb_merge(Binding **cur, bool *top, Binding *g) {
    if (*top) return;
    if (!g) { *top = true; return; }
    if (!*cur) *cur = g;
    else if (*cur != g) *top = true;
}
static void ret_g_note(Os *os, Binding *g) {
    os->ret_g = true;
    gb_merge(&os->ret_gb, &os->ret_gb_top, g);
}
/* The function's value views `v`, which has no parameter as its root: which
 * captured variable that is, if it is one. */
static void ret_cap_note(Os *os, OVal v) {
    if (v.root != &g_caproot) { if (v.root != &g_groot) os->ret_cap_top = true; return; }
    gb_merge(&os->ret_cap, &os->ret_cap_top, v.g);
    if (!v.whole || v.deep) os->ret_cap_part = true;
}
/* Does the loop `f` hand back one variable it captured, on every path that
 * gives a value?  Its caller then reads the call as that variable. */
static bool ret_one_cap(const OsFn *f) {
    return f->tr_ret && f->ret == R_VIEW && !f->ret_params && !f->ret_g && f->ret_cap && !f->ret_cap_top;
}
/* Give a value up without saying to whom: it is never freed here. */
static void refuse(Os *os, Span sp, const char *why, const Binding *b, const Type *t);
/* The function needs to own parameter `p` (or a part of it): its summary
 * says so, and the next round walks it as an owner. */
/* Is `b` a parameter of the function being walked?  (A consumed one is an
 * owner there, with no parameter index.) */
static bool cur_param(const Os *os, const Binding *b) {
    if (!os->cur || !os->cur->fd) return false;
    const FnDef *fd = os->cur->fd;
    for (uint32_t i = 0; i < fd->n_params; i++) if (fd->params[i] == b) return true;
    return false;
}
/* An instance method owns a parameter whose type is a type variable
 * (consume_param) and a path would have to free it: nothing can (the type
 * is unknown; mk_drop places no free for it), so that path leaks it when the
 * method is called with a value that owns something.  It is the reading
 * that cannot free twice: the parameter is the method's, not the caller's,
 * and an inline C callee may have kept it (`schema/always` stores `pure`'s
 * argument in the schema it makes). */
static const Binding **g_tv_warned;
static uint32_t g_n_tv_warned, g_cap_tv_warned;
static void tv_owner_unfreed(Os *os, Binding *b, Span sp) {
    if (!(os->cur && os->cur->is_method && b && b->osig_role == ROLE_OWNER &&
          b->type.kind == TY_TYVAR && !b->osig_captured && cur_param(os, b)))
        return;
    why_unfreed(os, "type-parameter-owned", b, sp);
    /* TUR-W0729: said once per parameter, in the program's own instances */
    if (!g_final || os->dry || !user_fn(os) || diag_file_is_stdlib(sp.file_id) ||
        diag_file_is_stdlib(b->span.file_id))
        return;
    for (uint32_t i = 0; i < g_n_tv_warned; i++) if (g_tv_warned[i] == b) return;
    if (g_n_tv_warned == g_cap_tv_warned) {
        g_cap_tv_warned = g_cap_tv_warned ? g_cap_tv_warned * 2 : 16;
        g_tv_warned = (const Binding **)realloc(g_tv_warned, g_cap_tv_warned * sizeof *g_tv_warned);
    }
    g_tv_warned[g_n_tv_warned++] = b;
    diag_emit_with_code(DIAG_WARNING, sp, TUR_W0729_METHOD_TYPE_PARAM_DROPPED,
                        "'%s' is not freed here: this method hands it on elsewhere, so a "
                        "caller gives it up, but its type is a class type parameter, which "
                        "has no free, so a value that owns something leaks on this path "
                        "(said once per parameter; `tur explain TUR-W0729`)",
                        b->name ? b->name->name : "?");
}
/* a plain function-typed parameter, named (or boxed for a `^fat` slot): a
 * {code, data} pair, no header */
static bool plain_fn_pair(const Expr *a) {
    /* (the box a `^fat` slot needs is minted over the pair: EX_POLY_TO_FAT) */
    if (a && a->kind == EX_POLY_TO_FAT) a = a->as.poly_to_fat_.inner;
    if (!a || a->kind != EX_VAR) return false;
    const Binding *b = a->as.var.binding;
    /* (such a parameter is the by-value poly carrier: is_poly_fn, typed as
     * the word it travels in -- as is a rank-2 one) */
    return b && b->is_param && !b->is_global && !b->is_fat && b->is_poly_fn;
}
/* the parameters of `fd` marked never-freed where it starts (keep_fat_param,
 * share_fn) */
static uint32_t rt_pin_mask(const FnDef *fd) {
    uint32_t m = 0;
    /* (bit k is parameter k, as osig_param_idx numbers it while a body is
     * walked -- read here between walks, when that is cleared) */
    for (uint32_t k = 0; fd && k < fd->n_params && k < 32; k++) {
        const Binding *pk = fd->params[k];
        if (pk && pk->osig_shared && pk->is_fat) m |= 1u << k;
    }
    return m;
}
/* ---- a lambda that keeps its `^fat` function parameter ----------------
 *
 *     (defn sine [freq : float]
 *       (fn [^fat sig : (fn [float] float)] : ptr<void>
 *         (fn [t : float] : float (* freq (sig t)))))
 *
 * The lambda's value holds `sig`, so it keeps it.  A defn that does so takes
 * the parameter over (consumed); a lambda cannot, since it is called through
 * a function type, which cannot say "takes over" (item 4).  A `^fat`
 * parameter arrives as a box handle with a header, though, and that is what
 * the two-holders rule marks (share_fn): the mark is written where the
 * lambda starts, so every drop of the handle -- by the caller, by anyone it
 * shared it with -- does nothing, and the value outlives whatever keeps it.
 * The caller's lambda and what it captured leak, and TUR-W0726 says so once
 * per parameter.  Not a plain function-typed parameter (a {code, data} pair
 * with no header) or a `^mut` one, as for share_fn. */
static const Binding **g_keepfat_warned;
static uint32_t g_n_keepfat_warned, g_cap_keepfat_warned;
static bool keep_fat_param(Os *os, Binding *p, Span sp) {
    if (!p || !p->is_param || !p->is_fat || p->is_poly_fn || p->is_mut || p->is_borrow) return false;
    if (p->type.kind != TY_FN || p->type.as.fn.cfnptr) return false;
    p->osig_shared = true;
    p->osig_given = true;
    /* (a known caller reads it as "may be kept" and gives its value up:
     * a plain parameter of the caller is not a box this mark reaches) */
    if (p->osig_param_idx && p->osig_param_idx <= 32) os->pinned |= 1u << (p->osig_param_idx - 1);
    if (!g_final || os->dry || !user_fn(os) || diag_file_is_stdlib(sp.file_id) ||
        diag_file_is_stdlib(p->span.file_id))
        return true;
    for (uint32_t i = 0; i < g_n_keepfat_warned; i++) if (g_keepfat_warned[i] == p) return true;
    if (g_n_keepfat_warned == g_cap_keepfat_warned) {
        g_cap_keepfat_warned = g_cap_keepfat_warned ? g_cap_keepfat_warned * 2 : 16;
        g_keepfat_warned = (const Binding **)realloc(g_keepfat_warned,
                                                     g_cap_keepfat_warned * sizeof *g_keepfat_warned);
    }
    g_keepfat_warned[g_n_keepfat_warned++] = p;
    diag_emit_with_code(DIAG_WARNING, sp, TUR_W0726_LAMBDA_SHARED_KEPT,
                        "'%s' is kept by this lambda's value, and a function type cannot say "
                        "so: it is marked never freed where the lambda starts, so a lambda "
                        "passed for it is never freed and what it captured leaks (said once "
                        "per parameter; `tur explain TUR-W0726`)",
                        p->name ? p->name->name : "?");
    return true;
}
static void consume_param(Os *os, Binding *p, Span sp, const Type *ty) {
    /* (a lambda's parameter of its host's type variable: the host checked
     * with it plain, a value of it owns nothing -- fn_tv_plain) */
    if (p->type.kind == TY_TYVAR && fn_is_lambda(os->cur) && tv_make_plain(os)) {
        if (g_trace)
            fprintf(stderr, "osig: tv-plain %s: lambda %s keeps '%s' (line %u)\n",
                    fn_name(tv_home(os->cur)->fd->binding), fn_name(os->cur->fd->binding),
                    p->name ? p->name->name : "?", (unsigned)sp.line);
        return;
    }
    /* (a lambda: one that captures nothing is lifted to a plain function,
     * still called through its type) */
    if (os->cur && (os->cur->is_closure ||
                    (os->cur->fd->binding && os->cur->fd->binding->is_lifted_lambda)) &&
        keep_fat_param(os, p, sp))
        return;
    if (p->is_borrow || borrowy(&p->type) || (os->cur && os->cur->is_closure)) {
        refuse(os, sp, "a borrowed parameter is kept", p, ty);
        return;
    }
    if (os->cur && os->cur->is_method) {
        /* An instance method the program wrote that needs to own its
         * parameter: taken as if the instance had written `^own` there
         * (own_decl), which is what the refusal asked for.  The method's
         * every instance then owns that parameter and every call hands it
         * over (class_own); the next round walks them so.  Not once the
         * rounds are over.  A parameter whose whole type is a type
         * variable (`pure`'s `x`) is taken so in any instance, the
         * library's included: the method keeps the value whole, whatever it
         * is, and a path that would have to free it leaks it instead
         * (tv_owner_unfreed: no free exists for a value of unknown type).
         * Not the library's other parameters (their classes are every
         * program's: `eq?` would take what it compares), and not a part of
         * a value of a type parameter (refuse makes the method unchecked). */
        uint32_t bit = 1u << (p->osig_param_idx - 1);
        bool whole_tv = p->type.kind == TY_TYVAR;
        if (g_final || !os->dry || p->osig_param_idx > 32 ||
            (!whole_tv && (!user_fn(os) || (ty && ty->kind == TY_TYVAR)))) {
            refuse(os, sp, "a borrowed parameter is kept", p, ty);
            return;
        }
        if (!(os->cur->own_decl & bit)) {
            os->cur->own_decl |= bit;
            g_changed = true;
            if (g_trace)
                fprintf(stderr, "osig: method-owns %s: parameter '%s' (line %u)\n",
                        fn_name(os->cur->fd->binding), p->name ? p->name->name : "?",
                        (unsigned)sp.line);
        }
        return;
    }
    os->consumed |= 1u << (p->osig_param_idx - 1);
}
static Span g_give_span;
/* the lambda written as an `async` operand being walked (EX_ASYNC) */
static const Expr *g_async_operand;
static bool user_fn(const Os *os) {
    return os->cur && !(os->cur->fd->binding && os->cur->fd->binding->is_from_stdlib) &&
           !diag_file_is_stdlib(os->cur->fd->body->span.file_id);
}
static void why_unfreed(Os *os, const char *why, const Binding *b, Span sp) {
    if (os->dry || !g_trace || !user_fn(os)) return;
    fprintf(stderr, "osig: unfreed %s '%s' line %u (type %s%s)\n", why,
            b && b->name ? b->name->name : "?", (unsigned)sp.line, b ? type_name(b->type) : "?",
            b && elab_type_is_ground(&b->type) ? ", ground" : "");
}
/* ---- what was handed on is not freed ----------------------------------- */

static bool gkept(const Binding *g) { return g_all_gkept || (g && g->osig_gkept); }
/* (for elab_ownsig_drops.c's thread-exit free of a `^thread-local` container or
 * struct: a global whose value was handed on is not freed when the thread
 * ends either -- a lambda in a shared global may still read it) */
bool osig_global_kept(const Binding *g) { return g_opt_owned_sig && gkept(g); }
/* The global `g` (OVal.g: NULL any, &g_gnone none) is handed on. */
static void gkeep(Os *os, Binding *g) {
    if (g == &g_gnone) return;
    if (!g) {
        if (g_all_gkept) return;
        g_all_gkept = true;
        g_changed = true;
        if (g_trace) fprintf(stderr, "osig: every global is kept (a view of any of them is handed on)\n");
        return;
    }
    if (g->osig_gkept || !g->is_global || g->source_fn_def ||
        !tracked(os, &g->type))
        return;
    g->osig_gkept = true;
    g_changed = true;
    if (g_trace) fprintf(stderr, "osig: global kept '%s'\n", g->name ? g->name->name : "?");
}
/* Frees of a global's old value or of its elements, decided once every
 * function is walked (a later function may hand the global on): the element
 * operation `c` to patch, or the free `*at` written at a `set!`, which
 * `repl` replaces when the global turns out kept. */
typedef struct { Expr *c; Expr **at; Expr *repl; Binding *g; Span sp; } OGDefer;
static OGDefer *g_gdefer;
static uint32_t g_n_gdefer, g_cap_gdefer;
static void gdefer_add(Expr *c, Expr **at, Expr *repl, Binding *g, Span sp) {
    if (g_n_gdefer == g_cap_gdefer) {
        g_cap_gdefer = g_cap_gdefer ? g_cap_gdefer * 2 : 16;
        g_gdefer = (OGDefer *)realloc(g_gdefer, g_cap_gdefer * sizeof *g_gdefer);
    }
    OGDefer d = { c, at, repl, g, sp };
    g_gdefer[g_n_gdefer++] = d;
}
static void gdefer_settle(Os *os) {
    for (uint32_t i = 0; i < g_n_gdefer; i++) {
        OGDefer *d = &g_gdefer[i];
        if (!gkept(d->g)) { if (d->c) (void)osig_patch_elem_op(os->e, d->c); continue; }
        if (!d->c && !d->at && d->repl) {
            /* (the global's own assignment took its old value: hole 37) */
            os->cur = NULL;
            os->dry = false;
            refuse(os, d->sp, "a global that was handed to code which may still hold it is taken by its "
                              "own assignment", d->g, NULL);
            continue;
        }
        if (!d->c && !d->at) {
            /* (a callee's discard, of a global first handed on by a function
             * walked after this one) */
            os->cur = NULL;
            os->dry = false;
            refuse(os, d->sp, "a callee or lambda discards elements of a global that was handed to "
                              "code which may still hold them", d->g, NULL);
            continue;
        }
        warn_kept(d->g, d->sp, KEPT_GIVEN);
        if (d->at) *d->at = d->repl;
    }
    free(g_gdefer);
    g_gdefer = NULL;
    g_n_gdefer = g_cap_gdefer = 0;
}
static void eop_add(Os *os, Expr *c, OVal v, uint8_t kind, Span sp) {
    if (os->n_eops == os->cap_eops) {
        os->cap_eops = os->cap_eops ? os->cap_eops * 2 : 16;
        os->eops = (OEop *)realloc(os->eops, os->cap_eops * sizeof *os->eops);
    }
    OEop q = { c, v.root, v.root == &g_groot ? v.g : NULL, kind, sp };
    os->eops[os->n_eops++] = q;
}
/* The function's walk is over: which of the element discards it met free
 * what they discard.  One does when the container has an owner this pass
 * can name and that owner was never handed on (anywhere in the function: a
 * loop runs the discard again after the hand-over below it).  A discard the
 * pass does not make itself -- a callee's, a lambda's -- cannot be taken
 * back, so the function is refused. */
static void eops_settle(Os *os, bool apply) {
    bool frees_cap = false;
    for (uint32_t i = 0; i < os->n_eops; i++) {
        OEop *q = &os->eops[i];
        Binding *r = q->root;
        bool elem = q->kind == EOP_ELEM;
        bool ok;
        if (r == &g_caproot) {
            /* (a variable this lambda captured: whoever made the lambda
             * knows whether it was handed on -- EX_CLOSURE) */
            ok = !os->gives_cap;
            if (ok) frees_cap = true;
        } else if (r == &g_groot) {
            ok = q->g && q->g != &g_gnone && !gkept(q->g);
            if (ok && apply && elem) { gdefer_add(q->c, NULL, NULL, q->g, q->sp); continue; }
            if (ok && apply) { gdefer_add(NULL, NULL, NULL, q->g, q->sp); continue; }
            if (!ok && elem && g_final && q->g && q->g != &g_gnone) warn_kept(q->g, q->sp, KEPT_GIVEN);
        } else {
            ok = r && !r->osig_given;
        }
        if (ok) {
            if (apply && elem && r != &g_groot && !(os->cur && os->cur->opaque))
                (void)osig_patch_elem_op(os->e, q->c);
            continue;
        }
        if (elem) {
            if (apply && r && r != &g_groot && r != &g_caproot) why_unfreed(os, "elements-given", r, q->sp);
            continue;
        }
        refuse(os, q->sp, r == &g_groot || !r
                              ? "a callee or lambda discards elements of a container nobody here owns"
                              : "a callee or lambda discards elements of a container that was handed "
                                "to code which may still hold them",
               r && r != &g_groot && r != &g_caproot ? r : NULL, NULL);
    }
    os->n_eops = 0;
    os->frees_cap = frees_cap;
}

/* ---- TUR-W0731: a local owner that is given up -------------------------
 *
 * A local this pass would have freed where its scope ends, and does not:
 * it was handed on (give), or its type has no free (mk_drop_x).  Nothing
 * else frees it, so it leaks, and the warning says so, once per name, at
 * the place it was handed on.
 *
 * What is recorded at the hand-over is why (the message says it), and two
 * cases that are not leaks and get no warning:
 *   GU_OWNED a lambda that leaves captured a function value out of a value
 *            nothing can name again (a `match`'s own scrutinee): the lambda
 *            is that handle's holder, and frees it (hole 33).
 *   a cell   the hidden cell of a `^mut` local a lambda captures took it
 *            over, and frees it (cell_own).
 * A function-typed parameter is not this function's to free either.
 *
 * GU_KEPT is a leak that one run of the code does not show: a lambda
 * written inside the value of a store into a global captured the local.
 * The global's lambda holds it, so LeakSanitizer sees nothing while the
 * global does -- and the second time that store runs, the first lambda is
 * freed and what it captured is not (found writing probe n546: the capture
 * matrix calls each case once).  It is said as what it is: "leaks when
 * that global is assigned again". */
enum { GU_HANDED = 1, GU_LAMBDA, GU_EITHER, GU_KEPT, GU_OWNED, GU_LEFT, GU_BACK };
typedef struct {
    const Binding *b;
    Span sp;            /* where it was handed on */
    uint8_t why;
    bool warned, noglue;
    bool real;          /* given in a walk that is kept, not only a trial */
    const void *wait;   /* the function whose end decides (gu_flush) */
} OGu;
static OGu *g_gu;
static uint32_t g_n_gu, g_cap_gu;
/* the function whose walk last recorded a GU_KEPT */
static const void *g_gu_kept_fn;
/* why the next give happens, where the site knows more than "handed on" */
static int g_gu_why;
/* walking the value of a store into a global */
static int g_store_global;
static const Binding **g_cell_owned;
static uint32_t g_n_cell_owned, g_cap_cell_owned;
/* (file, line, column) of the unnamed arguments already said */
static Span *g_gu_args;
static uint32_t g_n_gu_args, g_cap_gu_args;
/* What is said waits for the end of the pass: a program that is refused
 * gets its refusals and no word about leaks. */
typedef struct { Span at; char *msg; const Binding *b; const OsFn *home; bool wait; } OGuMsg;
static OGuMsg *g_gu_q;
static uint32_t g_n_gu_q, g_cap_gu_q;
/* (the next thing said is of this local, of a type variable of that
 * function: tvq_owns decides at the flush whether it is said) */
static const Binding *g_gu_say_b;
static const OsFn *g_gu_say_home;
/* (... or of a local the base compiler may free: said once the program is
 * emitted, unless the emitter registered that free -- egu_add) */
static bool g_gu_say_wait;
static void egu_add(const Binding *b, Span at, char *msg);
static const Binding *clink_holder(const Binding *arg);
static bool rec_fn_only(Os *os, const Type *t);
static int fn_only(Os *os, const Type *t, int depth);
static bool pin_fn_local_on(void);
static bool g_fno_open_tv;
static void gu_say(Span at, const char *fmt, ...) TUR_PRINTF_FMT(2, 3);
static void gu_say(Span at, const char *fmt, ...) {
    char buf[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_n_gu_q == g_cap_gu_q) {
        g_cap_gu_q = g_cap_gu_q ? g_cap_gu_q * 2 : 16;
        g_gu_q = (OGuMsg *)realloc(g_gu_q, g_cap_gu_q * sizeof *g_gu_q);
    }
    size_t n = strlen(buf) + 1;
    char *m = (char *)malloc(n);
    memcpy(m, buf, n);
    OGuMsg q = { at, m, g_gu_say_b, g_gu_say_home, g_gu_say_wait };
    g_gu_say_b = NULL;
    g_gu_say_home = NULL;
    g_gu_say_wait = false;
    g_gu_q[g_n_gu_q++] = q;
}

/* ---- TUR-W0731 over a value of a type variable --------------------------
 *
 * "The pass has no free for a value of type tyvar" is true of every local
 * typed by a type variable of a generic function, and it is a leak only
 * where a call makes that variable a type that owns something.  `(defn
 * use-copy [V] [(Mk V)] [^borrow a : V] : int (let [c (mk-copy a)] 1))`
 * called at `int` and at an opaque handle leaks nothing, and was warned
 * four times.  A constrained generic is never checked with its type
 * variables plain (tv_can_plain_f: its dictionary clones), so the question
 * is asked here, for the warning alone: every call of the function that
 * names it is read for what it binds each type variable to -- a ground type,
 * or a type variable of the caller, which is then asked the same -- and the
 * warning is dropped when at least one call was seen and none binds the
 * local's variable to a type this pass tracks.  A function used as a value,
 * a method, a call whose types cannot be matched: said as before.  An
 * associated type `(Elem V)` is reduced through the instance at each type V
 * is bound to.  TUR_OSIG_NO_TV_QUIET=1 for the warnings as they were. */
typedef struct { const OsFn *f; const char *tv; Type t; const OsFn *cf; const char *ctv; } OTvb;
static OTvb *g_tvb;
static uint32_t g_n_tvb, g_cap_tvb;
static const OsFn **g_tvn;          /* a call of it could not be read */
static uint32_t g_n_tvn, g_cap_tvn;
static const TypeClassInstance **g_tvi;
static uint32_t g_n_tvi, g_cap_tvi;
static OsFn *g_tvq_host;
static Os *g_tvq_os;
static bool tv_sym_eq(const char *a, const char *b) {
    return a == b || (a && b && strcmp(a, b) == 0);
}
static bool tvq_is_noisy(const OsFn *f) {
    for (uint32_t i = 0; i < g_n_tvn; i++) if (g_tvn[i] == f) return true;
    return false;
}
static void tvq_noisy(const OsFn *f) {
    if (!f || tvq_is_noisy(f)) return;
    if (g_n_tvn == g_cap_tvn) {
        g_cap_tvn = g_cap_tvn ? g_cap_tvn * 2 : 16;
        g_tvn = (const OsFn **)realloc(g_tvn, g_cap_tvn * sizeof *g_tvn);
    }
    g_tvn[g_n_tvn++] = f;
}
static void tvq_pair(const OsFn *f, const char *tv, const Type *t, const OsFn *cf, const char *ctv) {
    if (cf == f && tv_sym_eq(tv, ctv)) return;   /* (its own, in a call of itself) */
    for (uint32_t i = 0; i < g_n_tvb; i++) {
        const OTvb *q = &g_tvb[i];
        if (q->f != f || !tv_sym_eq(q->tv, tv) || q->cf != cf) continue;
        if (cf ? tv_sym_eq(q->ctv, ctv) : type_eq(q->t, *t)) return;
    }
    if (g_n_tvb >= 8192) { tvq_noisy(f); return; }
    if (g_n_tvb == g_cap_tvb) {
        g_cap_tvb = g_cap_tvb ? g_cap_tvb * 2 : 64;
        g_tvb = (OTvb *)realloc(g_tvb, g_cap_tvb * sizeof *g_tvb);
    }
    OTvb q = { f, tv, cf ? TYPE_NIL : *t, cf, ctv };
    g_tvb[g_n_tvb++] = q;
    if (g_trace) {
        const char *fnm = f->fd && f->fd->binding ? fn_name(f->fd->binding) : NULL;
        fprintf(stderr, "osig: tv-binds %s: %s := %s%s\n", fnm ? fnm : "?", tv,
                cf ? "the caller's " : "", cf ? ctv : type_name(*t));
    }
}
static void tvq_match(const OsFn *f, const Type *pt, const Type *at, int depth) {
    if (!pt || elab_type_is_ground(pt)) return;
    if (!at || depth > 16) { tvq_noisy(f); return; }
    if (borrowy(pt) && borrowy(at)) {
        tvq_match(f, pt->as.ref_borrow.target_full, at->as.ref_borrow.target_full, depth + 1);
        return;
    }
    if (borrowy(pt)) { tvq_match(f, pt->as.ref_borrow.target_full, at, depth + 1); return; }
    if (pt->kind == TY_TYVAR) {
        /* (an associated type follows its variable) */
        if (pt->as.tyvar_.assoc_of) return;
        if (!pt->as.tyvar_.name) { tvq_noisy(f); return; }
        if (at->kind == TY_TYVAR) {
            OsFn *ch = g_tvq_host ? tv_home(g_tvq_host) : NULL;
            if (!ch || !at->as.tyvar_.name || at->as.tyvar_.assoc_of) { tvq_noisy(f); return; }
            tvq_pair(f, pt->as.tyvar_.name, NULL, ch, at->as.tyvar_.name);
            return;
        }
        if (!elab_type_is_ground(at)) { tvq_noisy(f); return; }
        tvq_pair(f, pt->as.tyvar_.name, at, NULL, NULL);
        return;
    }
    if (pt->kind == TY_APP && at->kind == TY_APP) {
        tvq_match(f, pt->as.app.fn, at->as.app.fn, depth + 1);
        tvq_match(f, pt->as.app.arg, at->as.app.arg, depth + 1);
        return;
    }
    tvq_noisy(f);
}
static bool tvq_visit(const Expr *x, void *ud);
static void tvq_body(const FnDef *fd, void *ud) {
    if (!fd || !fd->body) return;
    OsFn *h0 = g_tvq_host;
    g_tvq_host = fn_find(fd);
    tvq_visit(fd->body, ud);
    g_tvq_host = h0;
}
static bool tvq_visit(const Expr *x, void *ud) {
    if (!x) return false;
    if ((x->kind == EX_FN_DEF || x->kind == EX_FN) && x->as.fn_.fn) { tvq_body(x->as.fn_.fn, ud); return false; }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure && x->as.closure_.closure->fn) {
        tvq_body(x->as.closure_.closure->fn, ud);
        return false;
    }
    if (x->kind == EX_INSTANCE_DEF && x->as.instance_def_.instance) {
        const TypeClassInstance *in = x->as.instance_def_.instance;
        if (g_n_tvi == g_cap_tvi) {
            g_cap_tvi = g_cap_tvi ? g_cap_tvi * 2 : 64;
            g_tvi = (const TypeClassInstance **)realloc(g_tvi, g_cap_tvi * sizeof *g_tvi);
        }
        g_tvi[g_n_tvi++] = in;
        for (uint32_t i = 0; i < in->n_method_impls; i++) tvq_body(in->method_impls[i], ud);
        return false;
    }
    if (x->kind == EX_CALL && !x->as.call_.ctor) {
        const Binding *fb = x->as.call_.fn_binding;
        const FnDef *fd = fb && fn_has_body(fb) ? fb->source_fn_def : NULL;
        OsFn *f = fd && fn_generic(fd) ? fn_find(fd) : NULL;
        if (f && (x->as.call_.n_args != fd->n_params || fd->is_variadic)) {
            tvq_noisy(f);
        } else if (f) {
            for (uint32_t i = 0; i < fd->n_params; i++) {
                const Expr *a = x->as.call_.args[i];
                if (!fd->params[i] || !a) { tvq_noisy(f); continue; }
                tvq_match(f, &fd->params[i]->type, &a->type, 0);
            }
            tvq_match(f, &fd->return_type, &x->type, 0);
        }
    }
    cps_visit_children(x, tvq_visit, ud);
    return false;
}
static bool tvq_owns(const OsFn *h, const char *tv, const Symbol *assoc, const OsFn **seen_f,
                     const char **seen_tv, uint32_t n_seen, bool *any) {
    if (!h || n_seen >= 16 || tvq_is_noisy(h) || h->is_method || h->addr_taken || h->is_closure || h->opaque)
        return true;
    for (uint32_t i = 0; i < n_seen; i++) if (seen_f[i] == h && tv_sym_eq(seen_tv[i], tv)) return false;
    seen_f[n_seen] = h;
    seen_tv[n_seen] = tv;
    for (uint32_t i = 0; i < g_n_tvb; i++) {
        const OTvb *q = &g_tvb[i];
        if (q->f != h || !tv_sym_eq(q->tv, tv)) continue;
        if (q->cf) {
            if (tvq_owns(q->cf, q->ctv, assoc, seen_f, seen_tv, n_seen + 1, any)) return true;
            continue;
        }
        Type t = q->t;
        if (assoc) {
            bool found = false;
            for (uint32_t k = 0; k < g_n_tvi && !found; k++) {
                const TypeClassInstance *in = g_tvi[k];
                const TypeClass *tc = in->typeclass;
                if (!tc || in->n_type_args != 1 || !type_eq(in->type_args[0], q->t)) continue;
                for (uint8_t a = 0; a < tc->n_assoc_types && a < in->n_assoc_types && !found; a++)
                    if (tc->assoc_type_names[a] &&
                        tv_sym_eq(tc->assoc_type_names[a]->name, assoc->name)) {
                        t = in->assoc_types[a];
                        found = true;
                    }
            }
            if (!found) return true;
        }
        if (!elab_type_is_ground(&t) || tracked(g_tvq_os, &t)) return true;
        *any = true;
    }
    return false;
}
/* Is the local `b`, of a type variable of the function `home`, a value that
 * owns nothing at every call seen? */
static bool tvq_quiet(const Binding *b, const OsFn *home) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_TV_QUIET") != NULL;
    if (off || !b || !home || b->type.kind != TY_TYVAR || !b->type.as.tyvar_.name) return false;
    const char *tv = b->type.as.tyvar_.name;
    const Symbol *assoc = NULL;
    if (b->type.as.tyvar_.assoc_of) {
        const Type *arg = b->type.as.tyvar_.assoc_arg;
        if (!arg || arg->kind != TY_TYVAR || !arg->as.tyvar_.name || arg->as.tyvar_.assoc_of) return false;
        assoc = b->type.as.tyvar_.assoc_of;
        tv = arg->as.tyvar_.name;
    }
    const OsFn *sf[16];
    const char *st[16];
    bool any = false;
    bool owns = tvq_owns(home, tv, assoc, sf, st, 0, &any);
    if (g_trace)
        fprintf(stderr, "osig: tv-quiet '%s' line %u: %s\n", b->name ? b->name->name : "?", (unsigned)b->span.line,
                owns ? "a call binds its type to one that may own something, or could not be read"
                : any ? "every call binds its type to one that owns nothing" : "no call seen");
    return !owns && any;
}
static void tvq_build(Os *os, Expr ***slots, uint32_t n) {
    g_n_tvb = g_n_tvn = g_n_tvi = 0;
    g_tvq_os = os;
    g_tvq_host = NULL;
    bool need = false;
    for (uint32_t i = 0; i < g_n_gu_q && !need; i++) need = g_gu_q[i].home != NULL;
    if (!need) return;
    for (uint32_t i = 0; i < n; i++) tvq_visit(*slots[i], NULL);
    /* (a function with a dictionary-passing clone is used as a value under
     * another name: its calls are not all seen) */
    for (uint32_t k = 0; k < os->e->global.n; k++) {
        const Binding *cb = os->e->global.bindings[k];
        const FnDef *cf = cb ? cb->source_fn_def : NULL;
        if (!cf || cf->n_dict_clone == 0) continue;
        for (uint32_t i = 0; i < g_n_fns; i++)
            if (g_fns[i]->fd != cf && g_fns[i]->fd->body == cf->body) tvq_noisy(g_fns[i]);
    }
}
static void gu_say_flush(bool refused) {
    for (uint32_t i = 0; i < g_n_gu_q; i++) {
        if (!refused && g_gu_q[i].home && tvq_quiet(g_gu_q[i].b, g_gu_q[i].home)) {
            free(g_gu_q[i].msg);
            continue;
        }
        if (!refused && g_gu_q[i].wait) {
            egu_add(g_gu_q[i].b, g_gu_q[i].at, g_gu_q[i].msg);
            continue;
        }
        if (!refused)
            diag_emit_with_code(DIAG_WARNING, g_gu_q[i].at, TUR_W0731_LOCAL_OWNER_GIVEN_UP, "%s", g_gu_q[i].msg);
        free(g_gu_q[i].msg);
    }
    g_n_gu_q = 0;
}
/* The locals the pass would have freed where their scope ends and has no
 * free for (a sum whose type an unfixed type variable is part of): it frees
 * no part of one, so the base compiler's own free of such a local's node
 * stands as it does with no flag (emit_expr.c, let_binding_sum_box_freeable). */
static const Binding **g_noglue;
static uint32_t g_n_noglue, g_cap_noglue;
static void noglue_add(const Binding *b) {
    for (uint32_t i = 0; i < g_n_noglue; i++) if (g_noglue[i] == b) return;
    if (g_n_noglue == g_cap_noglue) {
        g_cap_noglue = g_cap_noglue ? g_cap_noglue * 2 : 16;
        g_noglue = (const Binding **)realloc(g_noglue, g_cap_noglue * sizeof *g_noglue);
    }
    g_noglue[g_n_noglue++] = b;
}
bool osig_local_has_no_free(const Binding *b) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_NOGLUE_BASE_FREE") != NULL;
    if (off || !b) return false;
    for (uint32_t i = 0; i < g_n_noglue; i++) if (g_noglue[i] == b) return true;
    return false;
}
static void leaf_say_flush(bool refused);
static void gu_reset(void) {
    gu_say_flush(true);
    leaf_say_flush(true);
    g_n_noglue = 0;
    g_n_gu = 0;
    g_n_cell_owned = 0;
    g_n_gu_args = 0;
    g_gu_kept_fn = NULL;
    g_gu_why = 0;
    g_store_global = 0;
}
static OGu *gu_get(const Binding *b, bool make) {
    for (uint32_t i = 0; i < g_n_gu; i++) if (g_gu[i].b == b) return &g_gu[i];
    if (!make) return NULL;
    if (g_n_gu == g_cap_gu) {
        g_cap_gu = g_cap_gu ? g_cap_gu * 2 : 16;
        g_gu = (OGu *)realloc(g_gu, g_cap_gu * sizeof *g_gu);
    }
    OGu z = { b, b->span, 0, false, false, false, NULL };
    g_gu[g_n_gu] = z;
    return &g_gu[g_n_gu++];
}
static void cell_owned_add(const Binding *b) {
    for (uint32_t i = 0; i < g_n_cell_owned; i++) if (g_cell_owned[i] == b) return;
    if (g_n_cell_owned == g_cap_cell_owned) {
        g_cap_cell_owned = g_cap_cell_owned ? g_cap_cell_owned * 2 : 16;
        g_cell_owned = (const Binding **)realloc(g_cell_owned, g_cap_cell_owned * sizeof *g_cell_owned);
    }
    g_cell_owned[g_n_cell_owned++] = b;
}
static const char *gu_reason(int why) {
    return why == GU_LAMBDA || why == GU_LEFT
               ? "a lambda that may outlive it captured it here, and a lambda does not free what it "
                 "captured that way"
           : why == GU_EITHER ? "the value here may be it or another value (two branches, or a call "
                                "that hands back either argument), and neither is freed"
           : why == GU_BACK ? "the call here hands it back as a bare pointer, which the owned-sig pass "
                              "does not follow, so nothing frees it"
           : "it is stored or handed here where the owned-sig pass frees nothing (a type it has no "
             "free for, inline C, a function it has not read)";
}
/* the function whose type variables the local being said belongs to */
static const OsFn *g_gu_home;
static Os *g_gu_os;
static void gu_emit(OGu *u) {
    const Binding *b = u->b;
    /* (a hidden name is a value the reader wrote without naming it -- a
     * `match`'s scrutinee, an argument the elaborator bound ahead of its
     * call, a temporary this pass bound: it is said by its line, once per
     * line.  The cell of a `^mut` local a lambda captures is said as that
     * local.) */
    bool temp = b->name->name[0] == '_';
    u->wait = NULL;
    if (u->warned) return;
    u->warned = true;
    if (temp)
        for (uint32_t i = 0; i < g_n_gu; i++)
            if (&g_gu[i] != u && g_gu[i].warned && g_gu[i].b->name && g_gu[i].b->name->name[0] == '_' &&
                g_gu[i].b->span.line == b->span.line && g_gu[i].b->span.file_id == b->span.file_id)
                return;
    char who[96];
    if (temp && b->is_mut_cell)
        snprintf(who, sizeof who, "the `^mut` local declared at line %u (a lambda captures it)",
                 (unsigned)b->span.line);
    else if (temp) snprintf(who, sizeof who, "the value made at line %u", (unsigned)b->span.line);
    else snprintf(who, sizeof who, "'%s'", b->name->name);
    const char *tail = temp ? "(said once per line; `tur explain TUR-W0731`)"
                            : "(said once per name; `tur explain TUR-W0731`)";
    if (u->noglue) {
        if (b->type.kind == TY_TYVAR && g_gu_home) { g_gu_say_b = b; g_gu_say_home = g_gu_home; }
        /* (a by-value sum that holds itself and owns only lambdas: the base
         * compiler's spine drop frees all of one, where it writes it) */
        else if (g_gu_os && !b->is_param && !b->is_mut && !b->is_global && pin_fn_local_on() &&
                 !getenv("TUR_OSIG_NO_SPINE_DEFER") && rec_fn_only(g_gu_os, &b->type)) {
            g_gu_say_b = b;
            g_gu_say_wait = true;
        }
        /* (a sum whose type nothing fixed all of -- `(let [r (Ok k)] ..)`, a
         * `(Result int B)` -- in a function that is not generic: a heap node,
         * a boxed payload, and that payload's lambdas, which the base
         * compiler frees where it can.  TUR_OSIG_NO_OPEN_SUM_DEFER=1) */
        else if (g_gu_os && !b->is_param && !b->is_mut && !b->is_global && pin_fn_local_on() &&
                 !getenv("TUR_OSIG_NO_OPEN_SUM_DEFER") && b->type.kind == TY_APP &&
                 !elab_type_is_ground(&b->type) && g_gu_home && !fn_generic(g_gu_home->fd)) {
            g_fno_open_tv = true;
            int fo = fn_only(g_gu_os, &b->type, 0);
            g_fno_open_tv = false;
            if (fo >= 0) {
                g_gu_say_b = b;
                g_gu_say_wait = true;
            }
        }
        gu_say(b->span, "%s is not freed where its scope ends, so it leaks: the owned-sig pass has "
                        "no free for a value of %s%s %s",
               who, b->is_mut_cell ? "its type" : "type ", b->is_mut_cell ? "" : type_name(b->type), tail);
        return;
    }
    /* (a value of a type variable, whatever was done with it: tvq_quiet) */
    if (b->type.kind == TY_TYVAR && g_gu_home) { g_gu_say_b = b; g_gu_say_home = g_gu_home; }
    /* (captured by a lambda that leaves: the base compiler may make that
     * lambda's captured data the owner of a lambda, or of a struct or sum
     * that owns only lambdas -- Binding.owned_by_capture, decided after this
     * pass has run (elab_fnfield_resolve_pending), or emit_scp_env_owned,
     * decided when the glue is written, which the emitter then says.  So
     * the warning waits for the emitter.  TUR_OSIG_NO_ENV_OWNED_QUIET=1) */
    if ((u->why == GU_LAMBDA || u->why == GU_LEFT) && g_gu_os && !b->is_global && !b->is_param &&
        pin_fn_local_on() && !getenv("TUR_OSIG_NO_ENV_OWNED_QUIET") &&
        (fn_bind(b) || fn_only(g_gu_os, &b->type, 0) == 1)) {
        g_gu_say_b = b;
        g_gu_say_wait = true;
    }
    if (u->why == GU_KEPT) {
        gu_say(u->sp, "%s is never freed: a lambda stored in a global here captured it, or the struct "
                      "it is in, and holds it, so it leaks when that global is assigned again %s", who, tail);
        return;
    }
    /* (what code this pass has not read does with a value is not known:
     * said as "unless") */
    if (u->why == GU_HANDED) {
        /* (the box of a constructor's operand that an effect-declaring
         * unit binds out ahead of it, `(G (ok k) 7)`: the base compiler
         * frees it where the constructor reads it back, and says so --
         * emit_let_hoist_mark_take.  With no hoist nothing is said of that
         * operand at all.  TUR_OSIG_NO_HOIST_DEFER=1) */
        if (b->name && strncmp(b->name->name, "__ctlhoist_", 11) == 0 && !b->is_global &&
            pin_fn_local_on() && !getenv("TUR_OSIG_NO_HOIST_DEFER")) {
            g_gu_say_b = b;
            g_gu_say_wait = true;
        }
        /* (a sum or struct of lambdas named as a constructor argument of
         * the next local's value: that local's drop -- clink_note.
         * TUR_OSIG_NO_CTOR_ARG_DEFER=1) */
        else if (g_gu_os && !b->is_param && !b->is_mut && !b->is_global && pin_fn_local_on() &&
                 !getenv("TUR_OSIG_NO_CTOR_ARG_DEFER") && clink_holder(b) &&
                 elab_type_is_closure_sum(&b->type) && fn_only(g_gu_os, &b->type, 0) == 1) {
            g_gu_say_b = b;
            g_gu_say_wait = true;
        }
        gu_say(u->sp, "%s is not freed where its scope ends: %s, so it leaks unless the code it went "
                      "to frees it %s", who, gu_reason(u->why), tail);
        return;
    }
    gu_say(u->sp, "%s is not freed where its scope ends, so it leaks: %s %s", who, gu_reason(u->why), tail);
}
static bool gu_skips(Os *os, Span sp) {
    return !g_final || os->dry || !user_fn(os) || diag_file_is_stdlib(sp.file_id);
}
static void warn_given_up(Os *os, const Binding *b, Span sp, bool noglue) {
    if (gu_skips(os, sp) || !b || !b->name || b->is_global || diag_file_is_stdlib(b->span.file_id)) return;
    /* (a function value: a parameter is not this function's to free, and a
     * local HANDED on has moved -- into a spawn, a struct, inline C -- to
     * an owner that may well free it; whether it does is that owner's
     * story (n188 to n192 are clean).  Every other reason is this pass's
     * own decision: a lambda borrows a function value it captures unless
     * env_takes moved it in, which is no give.  And only a give of the
     * walk that is kept counts: a trial walk can give a lambda local that
     * the real one moves into a spawn's operand, n188.) */
    if (fn_bind(b)) {
        const OGu *f0 = gu_get(b, false);
        /* (a parameter this function owns is its own to free: the caller
         * handed it over, in a box it made for that when the argument was
         * a plain function, and a lambda that captured it here frees
         * nothing -- 16 B a call that the flag-off build does not leak) */
        if ((b->is_param && b->osig_role != ROLE_OWNER) || noglue || !f0 || f0->why == GU_HANDED ||
            !f0->real)
            return;
    }
    /* (a `^mut` local of a type with no free: the base compiler frees some
     * of those itself, and this pass cannot tell which) */
    if (noglue && b->is_mut) return;
    for (uint32_t i = 0; i < g_n_cell_owned; i++) if (g_cell_owned[i] == b) return;
    OGu *u = gu_get(b, noglue);
    if (!u || u->warned || u->why == GU_OWNED) return;
    u->noglue = noglue;
    /* (an unnamed value stored into a struct or sum: the walk does not
     * follow a value through a constructor, so whether the struct it went
     * into ends up held by a global's lambda is known only when the
     * function's walk is over -- gu_flush) */
    if (b->name->name[0] == '_' && !noglue && u->why == GU_HANDED) { u->wait = (const void *)os->cur; return; }
    g_gu_home = os->cur ? tv_home(os->cur) : NULL;
    g_gu_os = os;
    gu_emit(u);
    g_gu_home = NULL;
    g_gu_os = NULL;
}
/* The walk of `fn` is over: say what waited for it -- as held by a global's
 * lambda, if one captured something there. */
static void gu_flush(const void *fn) {
    for (uint32_t i = 0; i < g_n_gu; i++) {
        if (!g_gu[i].wait || g_gu[i].wait != fn) continue;
        if (g_gu_kept_fn == fn) g_gu[i].why = GU_KEPT;
        gu_emit(&g_gu[i]);
    }
}
/* A fresh argument nothing binds: the call's value may be it or another
 * argument, so it cannot be freed with the value, and is not freed. */
/* A constructor of no fields under any ascriptions -- `(:: (None) (Option
 * (Vec int)))` -- holds nothing to free. */
static bool holds_nothing(const Expr *x) {
    for (int d = 0; x && d < 8 && x->kind == EX_ASCRIBE; d++) x = x->as.ascribe_.inner;
    if (!x || x->kind != EX_CALL || x->as.call_.n_args || x->as.call_.fn_expr) return false;
    const Binding *fb = x->as.call_.fn_binding;
    return fb && fb->is_global && !fb->source_fn_def && !fb->closure_fn_binding;
}
static void warn_arg_given_up(Os *os, Span sp) {
    if (gu_skips(os, sp)) return;
    for (uint32_t i = 0; i < g_n_gu_args; i++)
        if (g_gu_args[i].file_id == sp.file_id && g_gu_args[i].line == sp.line && g_gu_args[i].col_start == sp.col_start)
            return;
    if (g_n_gu_args == g_cap_gu_args) {
        g_cap_gu_args = g_cap_gu_args ? g_cap_gu_args * 2 : 16;
        g_gu_args = (Span *)realloc(g_gu_args, g_cap_gu_args * sizeof *g_gu_args);
    }
    g_gu_args[g_n_gu_args++] = sp;
    /* (said as "unless": when the call hands this one back and its value is
     * then stored, the holder frees it) */
    gu_say(sp, "the value of this argument is not freed here: the call may hand back it or another "
               "argument, so it leaks unless the call's value is kept by something that frees it "
               "(said once per argument; `tur explain TUR-W0731`)");
}
/* A fresh argument the callee hands back as a bare pointer (c_erased):
 * nothing follows the pointer, so nothing frees the value. */
static void warn_arg_back(Os *os, Span sp) {
    if (gu_skips(os, sp)) return;
    for (uint32_t i = 0; i < g_n_gu_args; i++)
        if (g_gu_args[i].file_id == sp.file_id && g_gu_args[i].line == sp.line && g_gu_args[i].col_start == sp.col_start)
            return;
    if (g_n_gu_args == g_cap_gu_args) {
        g_cap_gu_args = g_cap_gu_args ? g_cap_gu_args * 2 : 16;
        g_gu_args = (Span *)realloc(g_gu_args, g_cap_gu_args * sizeof *g_gu_args);
    }
    g_gu_args[g_n_gu_args++] = sp;
    gu_say(sp, "the value of this argument is never freed, so it leaks: the call hands it back as a "
               "bare pointer, which the owned-sig pass does not follow "
               "(said once per argument; `tur explain TUR-W0731`)");
}
/* The boxes around a function parameter that this function's value is on
 * some path (the rebox rule).  When every other path hands back an owner, a
 * parameter boxed the same way, or nothing yet, the function takes those
 * parameters over and each box frees its data.  When another path hands
 * back a view, the value stays a view, as it was before the twenty-first
 * part: the caller keeps its lambda, and the box -- which nobody owns --
 * is never freed.  That is said. */
static void rebox_settle(Os *os, bool apply) {
    if (!os->n_rebox) return;
    if (os->n_view_notes <= os->n_rebox_notes) {
        for (uint32_t i = 0; i < os->n_rebox; i++)
            consume_param(os, os->rebox[i].p, os->rebox[i].sp, os->rebox[i].ty);
        return;
    }
    if (g_trace)
        fprintf(stderr, "osig: rebox-kept-view %s: %u view(s) beside %u boxed parameter(s)\n",
                fn_name(os->cur->fd->binding), (unsigned)(os->n_view_notes - os->n_rebox_notes),
                (unsigned)os->n_rebox_notes);
    if (!apply) return;
    for (uint32_t i = 0; i < os->n_rebox; i++) {
        Span sp = os->rebox[i].sp;
        const Binding *p = os->rebox[i].p;
        if (gu_skips(os, sp) || !p->name) continue;
        gu_say(sp, "the box this makes around '%s' is never freed, so a call that ends here leaks it: "
                   "the function hands back a view on another path, so its value cannot be an owner "
                   "(said once per place; `tur explain TUR-W0731`)",
               p->name->name);
    }
}
/* A `^mut` local that holds a function value is assigned in a function
 * that performs: neither this pass (mut_fn_local_shape) nor the base
 * compiler frees the lambda it held. */
static void warn_mut_fn_set(Os *os, const Binding *t, Span sp) {
    if (os->dry || !g_final || gu_skips(os, sp) || !t->name || diag_file_is_stdlib(t->span.file_id)) return;
    if (!g_free_replaced_fn || !(os->performs || (os->cur && os->cur->performs))) return;
    OGu *u = gu_get(t, true);
    if (!u || u->warned) return;
    u->warned = true;
    gu_say(sp, "the lambda '%s' holds is not freed when '%s' is assigned here, so it leaks: the "
               "owned-sig pass frees what a `^mut` local of function type held only in a function "
               "that performs no effect (said once per name; `tur explain TUR-W0731`)",
           t->name->name, t->name->name);
}
/* Hole 38.  A call's value may view two fresh arguments -- `(pick c (vec-of
 * 9 4) (vec-of 9 8 8))` -- and a view names one owner (OVal.root): the
 * other is bound beside it (cot_add) and freed where it is.  Handing the
 * view to something that keeps it gave up the named one only, so `(let [v
 * (pick ..)] (set! gf (fn [x] (+ x (vec-len v)))))` kept the first vector
 * and freed the second at the scope's end -- the one the lambda held when
 * the call picked it: a use of freed memory the pass accepted (the
 * generator's seed 217 program 232, probe n763; step 8, twenty-eighth
 * part).  The owners bound beside one are given up with it.
 * TUR_OSIG_NO_CO_GIVE=1 for the old behaviour. */
typedef struct { const Binding *primary; Binding *co; } CoLink;
static CoLink *g_colink;
static uint32_t g_n_colink, g_cap_colink;
static void colink_add(const Binding *primary, Binding *co) {
    if (!primary || !co) return;
    if (g_n_colink == g_cap_colink) {
        g_cap_colink = g_cap_colink ? g_cap_colink * 2 : 16;
        g_colink = (CoLink *)realloc(g_colink, g_cap_colink * sizeof *g_colink);
    }
    g_colink[g_n_colink].primary = primary;
    g_colink[g_n_colink++].co = co;
}
static void give_x1(Os *os, OVal v, bool mark);
static void give_x(Os *os, OVal v, bool mark) {
    give_x1(os, v, mark);
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_CO_GIVE") != NULL;
    if (off || v.k != OM_VIEW || !v.root || v.root == &g_groot || v.root == &g_caproot) return;
    for (uint32_t i = 0; i < g_n_colink; i++) {
        if (g_colink[i].primary != v.root) continue;
        OVal c = v;
        c.root = g_colink[i].co;
        give_x1(os, c, mark);
    }
}
static void give_x1(Os *os, OVal v, bool mark) {
    if (v.k != OM_VIEW || !v.root) return;
    if (v.root == &g_groot) { if (mark) gkeep(os, v.g); return; }
    if (v.root == &g_caproot) { if (mark) os->gives_cap = true; return; }
    if (v.root->osig_param_idx) { consume_param(os, v.root, g_give_span, NULL); return; }
    /* (a global, inside its own assignment) */
    if (mark && v.root->is_global) gkeep(os, v.root);
    if (v.root->osig_role == ROLE_OWNER && mark) v.root->osig_given = true;
    if (v.root->osig_role == ROLE_OWNER && !v.root->osig_captured) {
        why_unfreed(os, "given", v.root, g_give_span);
        /* (in a trial walk too: what one hands on stays handed on) */
        if (g_final) {
            OGu *u = gu_get(v.root, true);
            if (!u->warned) {
                u->sp = g_give_span;
                u->why = (uint8_t)(g_gu_why == GU_LAMBDA && g_store_global ? GU_KEPT
                                   : g_gu_why ? g_gu_why : GU_HANDED);
                if (u->why == GU_KEPT) g_gu_kept_fn = (const void *)os->cur;
                if (!os->dry) u->real = true;
                if (g_trace && !os->dry) {
                    static const char *const nm[] = { "", "handed", "lambda", "either", "kept", "owned", "left", "back" };
                    fprintf(stderr, "osig: gave %s '%s' line %u\n", nm[u->why],
                            v.root->name ? v.root->name->name : "?", (unsigned)g_give_span.line);
                }
            }
        }
    }
    if (v.root->osig_role == ROLE_OWNER && !v.root->osig_captured) {
        v.root->osig_captured = true;
        if (!os->dry) os->n_leak_given++;
    }
}
static void give(Os *os, OVal v) { give_x(os, v, true); }

/* --- a lambda that leaves its scope takes the container it captures ---
 *
 *     (defn make-acc [] : (fn [int] int)
 *       (let [v (vec-new)]
 *         (fn [x : int] : int (do (vec-push! v x) (vec-len v)))))
 *
 * Such a lambda used to give `v` up: nothing freed it.  The lambda's
 * captured data can own it instead, and free it when the lambda is freed
 * (the base emitter's Closure.owned_capture_mask) -- when the lambda is the
 * only thing left that can reach it:
 *   - `v` is a `let`-bound local of this function, and the lambda is made
 *     once per `v`: no loop, `defer` or other lambda between the two;
 *   - nothing names `v`, or a local that views it, after the lambda (in the
 *     text of the function: another branch counts);
 *   - no operand evaluated alongside the lambda reads `v` (a callee handed
 *     a view of `v` and the lambda could free the lambda first);
 *   - no lambda bound to a name has borrowed `v`, and no `defer` reads it
 *     (both run later than where they are written).
 *   - the lambda's body makes no lambda that captures `v` again (that one
 *     could outlive this one).
 * The lambda's own body cannot move or free what it captured (refused
 * elsewhere).  Uses of `v` before the lambda are fine: a view any of them
 * left is a local, and the second rule covers it. */
typedef struct {
    const Expr    *lam;
    const Binding *b;
    int            rep;        /* loops, defers entered */
    int            decl_rep;   /* ... where `b` was bound; -1 not seen */
    bool           past, bad, found;
} ETk;
static bool etk_names(const Binding *r, const Binding *b) {
    return r && (r == b || (r->osig_role == ROLE_VIEW && !r->osig_param_idx && r->osig_root == b));
}
static bool etk_closure_reaches(const struct Closure *c, const Binding *b) {
    for (uint32_t i = 0; c && i < c->n_captures; i++)
        if (etk_names(c->captures[i], b)) return true;
    return false;
}
typedef struct { const Expr *lam; bool hit; } ETkIn;
static bool etk_in_visit(const Expr *x, void *ud) {
    ETkIn *r = (ETkIn *)ud;
    if (!x || r->hit) return false;
    if (x == r->lam) { r->hit = true; return false; }
    cps_visit_children(x, etk_in_visit, ud);
    return false;
}
static bool etk_contains(const Expr *x, const Expr *lam) {
    ETkIn r = { lam, false };
    (void)etk_in_visit(x, &r);
    return r.hit;
}
typedef struct { const Binding *b; bool hit; } ETkRef;
static bool etk_ref_visit(const Expr *x, void *ud) {
    ETkRef *r = (ETkRef *)ud;
    if (!x || r->hit) return false;
    if (x->kind == EX_VAR && etk_names(x->as.var.binding, r->b)) { r->hit = true; return false; }
    if (x->kind == EX_CALL && etk_names(x->as.call_.fn_binding, r->b)) { r->hit = true; return false; }
    if (x->kind == EX_CLOSURE) {
        if (etk_closure_reaches(x->as.closure_.closure, r->b)) r->hit = true;
        return false;
    }
    if (x->kind == EX_FN_DEF || x->kind == EX_FN) {
        if (x->as.fn_.fn && etk_closure_reaches(x->as.fn_.fn->closure, r->b)) r->hit = true;
        return false;
    }
    cps_visit_children(x, etk_ref_visit, ud);
    return false;
}
/* (the operands of the node that holds the lambda, other than the one it is in) */
typedef struct { ETk *u; bool sibling; } ETkSib;
static bool etk_sib_visit(const Expr *c, void *ud) {
    ETkSib *sb = (ETkSib *)ud;
    if (!c || sb->sibling || c == sb->u->lam || etk_contains(c, sb->u->lam)) return false;
    ETkRef r = { sb->u->b, false };
    (void)etk_ref_visit(c, &r);
    if (r.hit) sb->sibling = true;
    return false;
}
static void etk_walk(ETk *u, const Expr *x);
static bool etk_visit(const Expr *c, void *ud) {
    etk_walk((ETk *)ud, c);
    return false;
}
static void etk_walk(ETk *u, const Expr *x) {
    if (!x || u->bad) return;
    if (x == u->lam) {
        if (u->decl_rep < 0 || u->rep != u->decl_rep) u->bad = true;
        u->found = u->past = true;
        return;
    }
    switch (x->kind) {
    case EX_VAR:
        if (u->past && etk_names(x->as.var.binding, u->b)) u->bad = true;
        return;
    case EX_CALL:
        /* (a function value called by its name is named in the call, not
         * in an operand) */
        if (u->past && etk_names(x->as.call_.fn_binding, u->b)) { u->bad = true; return; }
        if (!u->past && etk_contains(x, u->lam)) {
            ETkSib sb = { u, false };
            cps_visit_children(x, etk_sib_visit, &sb);
            if (sb.sibling || etk_names(x->as.call_.fn_binding, u->b)) { u->bad = true; return; }
        }
        cps_visit_children(x, etk_visit, u);
        return;
    case EX_CLOSURE:
        if (u->past && etk_closure_reaches(x->as.closure_.closure, u->b)) u->bad = true;
        return;
    case EX_FN_DEF:
    case EX_FN:
        if (u->past && x->as.fn_.fn && etk_closure_reaches(x->as.fn_.fn->closure, u->b)) u->bad = true;
        return;
    case EX_LET:
        for (uint32_t i = 0; i < x->as.let_.n; i++) {
            etk_walk(u, x->as.let_.bindings[i].init);
            if (x->as.let_.bindings[i].binding == u->b) u->decl_rep = u->rep;
        }
        etk_walk(u, x->as.let_.body);
        return;
    case EX_DO:
        for (uint32_t i = 0; i < x->as.do_.n; i++) etk_walk(u, x->as.do_.items[i]);
        return;
    case EX_DEFER: {
        /* it runs when the scope ends, wherever it is written: by then the
         * lambda may be gone */
        ETkRef r = { u->b, false };
        cps_visit_children(x, etk_ref_visit, &r);
        if (r.hit) { u->bad = true; return; }
        u->rep++;
        cps_visit_children(x, etk_visit, u);
        u->rep--;
        return;
    }
    case EX_WHILE:
        u->rep++;
        cps_visit_children(x, etk_visit, u);
        u->rep--;
        return;
    default:
        /* an operand list: nothing beside the lambda may read `b` */
        if (!u->past && etk_contains(x, u->lam)) {
            ETkSib sb = { u, false };
            cps_visit_children(x, etk_sib_visit, &sb);
            if (sb.sibling) { u->bad = true; return; }
        }
        cps_visit_children(x, etk_visit, u);
        return;
    }
}
/* Does a lambda (or a local function) made inside `x` capture `r->b`? */
static bool etk_inner_visit(const Expr *x, void *ud) {
    ETkRef *r = (ETkRef *)ud;
    if (!x || r->hit) return false;
    const struct Closure *c = x->kind == EX_CLOSURE ? x->as.closure_.closure
                            : (x->kind == EX_FN_DEF || x->kind == EX_FN) && x->as.fn_.fn
                                  ? x->as.fn_.fn->closure : NULL;
    if (x->kind == EX_CLOSURE || x->kind == EX_FN_DEF || x->kind == EX_FN) {
        for (uint32_t i = 0; c && i < c->n_captures; i++)
            if (c->captures[i] == r->b) r->hit = true;
        return false;
    }
    cps_visit_children(x, etk_inner_visit, ud);
    return false;
}
/* ---- a `^fat` function value only one lambda can reach ----------------
 *
 *   (defn mw [^fat next : (fn [ptr<void>] nil)] : ptr<void>
 *     (let [_n next] (fn [c : ptr<void>] : nil (httpd-call _n c) ...)))
 *
 * The base compiler has the lambda's captured data free a `^fat` handle it
 * captured (the capture moved it in).  This pass marks a lambda that
 * captures such a handle through a local as borrowing it (hole 33: the
 * local may view a value that still has an owner), and then nobody freed
 * `next`: the function owns it, gave it up to the lambda, and the lambda
 * borrowed it -- a leak the flag-off build does not have, in every
 * middleware of the library.  Where the handle is a parameter this
 * function owns, or a local bound to one whole, and the one lambda is all
 * that reads it -- no other mention in the function, no other lambda that
 * captures it, the lambda made at most once a call -- the base compiler's
 * reading is right again: the lambda is the handle's one holder. */
typedef struct {
    const Binding *c0, *root;
    const Expr *lam;
    uint32_t refs_root, refs_c0, caps, inner;
    struct Closure *in_cl[8];
    int rep, quiet;
    bool lam_rep, bad;
} FSole;
static bool fsole_visit(const Expr *x, void *ud) {
    FSole *s = (FSole *)ud;
    if (!x || s->bad) return false;
    if (x->kind == EX_VAR) {
        if (s->quiet) return false;
        if (x->as.var.binding == s->root) s->refs_root++;
        else if (x->as.var.binding == s->c0) s->refs_c0++;
        return false;
    }
    if (x->kind == EX_CLOSURE || x->kind == EX_FN_DEF || x->kind == EX_FN) {
        const struct Closure *c = x->kind == EX_CLOSURE ? x->as.closure_.closure
                                : x->as.fn_.fn ? x->as.fn_.fn->closure : NULL;
        for (uint32_t i = 0; c && i < c->n_captures; i++)
            if (c->captures[i] == s->c0 || c->captures[i] == s->root) {
                s->caps++;
                /* (one made inside the one lambda: see fat_sole_reader) */
                if (s->quiet) {
                    if (s->inner < 8) s->in_cl[s->inner] = (struct Closure *)c;
                    s->inner++;
                }
            }
        if (x == s->lam && s->rep) s->lam_rep = true;
        const FnDef *fd = x->kind == EX_CLOSURE ? (c ? c->fn : NULL) : x->as.fn_.fn;
        if (fd && fd->body) {
            /* (the one lambda's own reads are what it captured it for; a
             * lambda made inside it that captures the handle is counted) */
            if (x == s->lam) s->quiet++;
            s->rep += x == s->lam ? 0 : 1;
            (void)fsole_visit(fd->body, ud);
            s->rep -= x == s->lam ? 0 : 1;
            if (x == s->lam) s->quiet--;
        }
        return false;
    }
    if (x->kind == EX_WHILE || x->kind == EX_DEFER) {
        s->rep++;
        cps_visit_children(x, fsole_visit, ud);
        s->rep--;
        return false;
    }
    /* (a call through the handle names it in the call, not in an operand:
     * `(_n 2)` after the lambda is gone -- probe n580, which the flag-off
     * build gets wrong) */
    if (x->kind == EX_CALL && !s->quiet && x->as.call_.fn_binding) {
        if (x->as.call_.fn_binding == s->root) s->refs_root++;
        else if (x->as.call_.fn_binding == s->c0) s->refs_c0++;
    }
    cps_visit_children(x, fsole_visit, ud);
    return false;
}
static bool fat_sole_reader(Os *os, const Expr *lam, const Binding *c0) {
    if (!os->cur || os->cur->opaque || os->cur->is_closure || os->cur->is_method || !os->cur->fd ||
        !os->cur->fd->body || !c0 || !c0->is_fat || c0->is_global || c0->is_mut)
        return false;
    const Binding *root = c0->osig_role == ROLE_VIEW ? c0->osig_root : c0;
    if (!root || root == &g_groot || root == &g_caproot || !cur_param(os, root) || !root->is_fat ||
        root->is_borrow || root->is_mut || borrowy(&root->type))
        return false;
    if (root->osig_role != ROLE_OWNER && !root->osig_param_idx) return false;
    FSole u;
    memset(&u, 0, sizeof u);
    u.c0 = c0;
    u.root = root;
    u.lam = lam;
    (void)fsole_visit(os->cur->fd->body, &u);
    /* (the parameter is read once, by the `let` that names the local --
     * or not at all, when the lambda captured the parameter's own local) */
    if (u.bad || u.lam_rep || u.refs_c0 != 0 || u.refs_root > (c0 == root ? 0u : 1u)) return false;
    if (u.caps == 1) return true;
    /* A lambda made inside the one lambda that captures the handle too:
     *   (defn dfs-and [^fat g1 ^fat g2] (fn [k] (g1 (fn [] (g2 k)))))
     *   (defn mw [^fat next] (let [_n next]
     *     (fn [c] (catch-unwind (fn [] (httpd-call _n c))))))
     * The inner lambda borrows what the outer one captured, so the outer
     * one is still the handle's one holder -- as long as no lambda that
     * captured something of the outer one's leaves it (gives_cap: stored,
     * returned, or handed to something that keeps it).  Counted as a second
     * reader, nobody freed the handle: every goal handed to `dfs-and`, and
     * the 24 B the flag added to httpd-mw-recover (step 8, seventeenth
     * part).  The inner lambdas are marked as borrowing here, whatever
     * their own walk comes to: unmarked, each would free the handle with
     * its own captured data, under the outer one's free. */
    static int no_in = -1;
    if (no_in < 0) no_in = getenv("TUR_OSIG_NO_INNER_FAT_READER") != NULL;
    if (no_in || u.inner == 0 || u.inner > 8 || u.caps != 1 + u.inner) return false;
    const struct Closure *lc = lam->kind == EX_CLOSURE ? lam->as.closure_.closure : NULL;
    OsFn *lf = (lc && lc->fn) ? fn_register(lc->fn, true) : NULL;
    if (!lf || lf->gives_cap || lf->opaque) return false;
    if (g_final)
        for (uint32_t i = 0; i < u.inner; i++) u.in_cl[i]->fat_captures_borrowed = true;
    return true;
}

static bool cap_any(const Os *os, const Binding *b);
/* TUR_OSIG_NO_TAKE_FNSTRUCT=1: a leaving lambda does not take over a struct
 * parameter of function fields it captured (the behaviour before step 8's
 * eleventh part). */
static bool g_take_fn_structs = true;
static bool local_fn_leaf(Os *os, const Type *t);
static bool env_takes(Os *os, const Expr *lam, Binding *b) {
    if (os->dry || !os->cur || os->cur->opaque || !os->cur->fd || !os->cur->fd->body) return false;
    /* (a plain function-typed parameter this function took over -- `(defn
     * mk [f] (fn [x] (f x)))`: the {env, fn} pair, whose env the caller
     * boxed for a parameter that is taken over (hole 21).  The lambda's
     * captured data drops that env.  Not in a lambda or a method, which
     * are called through a type that cannot say "takes over") */
    bool pfn = b && fn_bind(b) && plain_fn_owned(os, b);
    if (!b || b->is_global || b->osig_param_idx || b->osig_role != ROLE_OWNER || b->osig_captured ||
        b->osig_moved != MV_NO || b->osig_fmoved || b->osig_shell || (fn_bind(b) && !pfn) ||
        cap_any(os, b))
        return false;
    /* (a container of a type parameter's values: one descriptor would have
     * to fit every type it is used at) */
    if (!pfn && !elab_type_is_ground(&b->type)) return false;
    /* (a parameter this function owns is bound before the body: the lambda
     * is made once per call when no loop or `defer` is around it) */
    ETk u = { lam, b, 0, cur_param(os, b) ? 0 : -1, false, false, false };
    etk_walk(&u, os->cur->fd->body);
    if (u.bad || !u.found) return false;
    /* a lambda made inside this one that captures `b` as well can outlive
     * this one */
    const struct Closure *lc = lam->as.closure_.closure;
    if (!lc || !lc->fn || !lc->fn->body) return false;
    ETkRef in = { b, false };
    etk_inner_visit(lc->fn->body, &in);
    if (in.hit) return false;
    if (pfn) {
        bool ok = osig_env_take_fn(os->e, lam, b);
        if (g_trace && ok)
            fprintf(stderr, "osig: lambda-takes-fn-param '%s' (line %u)\n",
                    b->name ? b->name->name : "?", (unsigned)lam->span.line);
        return ok;
    }
    if (osig_env_take(os->e, lam, b)) return true;
    /* (a by-value struct this function took over, whose owned parts are
     * function fields: `(defn wrap [o : Only] (fn [x] ((. o g) x)))`.  The
     * lambda's captured data releases each field.  Under the same limits
     * as a bare function parameter: not in a lambda or a method, not in a
     * function that performs.) */
    if (g_take_fn_structs && cur_param(os, b) && !os->cur->is_closure && !os->cur->is_method &&
        user_fn(os) && !os->performs && !os->cur->performs && local_fn_leaf(os, &b->type) &&
        osig_env_take_fnstruct(os->e, lam, b)) {
        if (g_trace)
            fprintf(stderr, "osig: lambda-takes-fn-struct '%s' (line %u)\n",
                    b->name ? b->name->name : "?", (unsigned)lam->span.line);
        return true;
    }
    return false;
}

static OVal g_erased_read;   /* see word_cast_of_leaf_read */
static bool g_erased_temp;   /* (...and its container is a fresh value that ends with the call) */
static bool word_cast_of_leaf_read(const Expr *c);
static bool alias_off_early(void) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_ALIAS_ARGS") != NULL;
    return off != 0;
}
/* Is this let-bound lambda still where it was bound? */
static bool fn_confined(const Binding *l) {
    /* (a lambda with more than one holder left its scope, whatever a loop
     * or a join restored its state to) */
    return l->osig_role == ROLE_OWNER && l->type.kind == TY_FN && !l->type.as.fn.cfnptr &&
           !l->is_poly_fn && l->osig_moved == MV_NO && !l->osig_captured && !l->osig_plain &&
           !l->osig_shared;
}
static void cap_add(Os *os, Binding *l, Binding *b, Span sp) {
    if (os->n_caps == os->cap_caps) {
        os->cap_caps = os->cap_caps ? os->cap_caps * 2 : 16;
        os->caps = (OCap *)realloc(os->caps, os->cap_caps * sizeof *os->caps);
    }
    OCap c = { l, b, sp };
    os->caps[os->n_caps++] = c;
    b->osig_lent = true;
}
/* A let-bound lambda captured `v`, a read of an element of a container:
 * the read has to be good each time the lambda is used, not only where it
 * was made.  `(let [q (mutmap-get qs 1 1) f (fn [] (vec-len q))]
 * (mutmap-set! qs 1 1 ..) (f))` read the element the `mutmap-set!` had
 * freed (fixture errors/owned-let-lambda-element-read-called-after-drop,
 * which the old flag refuses; 2027-01-01). */
static void vcap_add(Os *os, Binding *l, Binding *v, Span sp) {
    for (uint32_t i = 0; i < os->n_vcaps; i++) if (os->vcaps[i].l == l && os->vcaps[i].b == v) return;
    if (os->n_vcaps == os->cap_vcaps) {
        os->cap_vcaps = os->cap_vcaps ? os->cap_vcaps * 2 : 16;
        os->vcaps = (OCap *)realloc(os->vcaps, os->cap_vcaps * sizeof *os->vcaps);
    }
    OCap c = { l, v, sp };
    os->vcaps[os->n_vcaps++] = c;
}
static void view_check(Os *os, const Binding *b, Span sp, const Type *ty);
static void vcap_check(Os *os, const Binding *l, Span sp) {
    if (alias_off_early()) return;
    for (uint32_t i = 0; i < os->n_vcaps; i++)
        if (os->vcaps[i].l == l) view_check(os, os->vcaps[i].b, sp, &os->vcaps[i].b->type);
}
/* A lambda in scope has captured `b`. */
static bool cap_any(const Os *os, const Binding *b) {
    for (uint32_t i = 0; i < os->n_caps; i++) if (os->caps[i].b == b) return true;
    return false;
}
/* ... and that lambda may have left its scope: `b` is not freed here. */
static bool cap_pinned(const Os *os, const Binding *b) {
    for (uint32_t i = 0; i < os->n_caps; i++)
        if (os->caps[i].b == b && !fn_confined(os->caps[i].l)) return true;
    return false;
}
/* The lambdas among live[from..] (or the one lambda `only`) end here: what
 * a lambda that stayed put captured is its owner's again; what one that may
 * have left captured is given up. */
static void caps_settle(Os *os, const Binding *only, uint32_t from) {
    uint32_t w = 0, n = os->n_caps;
    for (uint32_t i = 0; i < n; i++) {
        OCap c = os->caps[i];
        bool mine = only ? c.l == only : false;
        for (uint32_t j = from; !only && j < os->n_live; j++) if (os->live[j] == c.l) mine = true;
        if (!mine) { os->caps[w++] = c; continue; }
        if (!only && fn_confined(c.l)) continue;
        OVal cv = { OM_VIEW, c.b, true, NULL, 0, false, false, NULL };
        g_give_span = c.sp;
        g_gu_why = GU_LEFT;
        give(os, cv);
        g_gu_why = 0;
    }
    os->n_caps = w;
}

/* (`co`: the other fresh arguments the same call's value may view, bound
 * inside `b` and freed with it -- cot_add) */
typedef struct {
    Binding *b; Expr *init; uint32_t live_at;
    Binding *co_b[2]; Expr *co_init[2]; uint32_t n_co;
    /* (hole 30) a plain hidden local for an operand that runs before a
     * temporary: bound in its place in the order, never freed here */
    bool spill;
} OTemp;
/* A call's value may view more than one of its arguments -- `(unwrap-or o d)`
 * is `o`'s payload or `d`.  When two of them are fresh, the reader of the
 * value has to keep both alive, and a view names one temporary (OVal.temp).
 * The others are recorded here against that one: whoever binds it binds
 * them too, in argument order, and frees them where it frees it. */
typedef struct { Expr **primary; Expr **extra; } CoTemp;
static CoTemp *g_cot;
static uint32_t g_n_cot, g_cap_cot;
static bool cot_ok(Os *os, Expr **primary, Expr **extra);
static void cot_add(Expr **primary, Expr **extra) {
    if (g_n_cot == g_cap_cot) {
        g_cap_cot = g_cap_cot ? g_cap_cot * 2 : 16;
        g_cot = (CoTemp *)realloc(g_cot, g_cap_cot * sizeof *g_cot);
    }
    g_cot[g_n_cot].primary = primary;
    g_cot[g_n_cot++].extra = extra;
}
static OTemp temp_open(Os *os, Expr **slot);
static void temp_close(Os *os, Expr **reader, OTemp t);
static void temp_close_ordered(Os *os, Expr **reader, OTemp t, Expr **ts, bool narrow);

/* Apply the context to the value a leaf produced at `slot`. */
/* `*slot` reads a field of a field of the fresh struct at `v.temp`,
 * `(.zs (.inn (mk)))`, where an owner is wanted.  One field of a fresh
 * struct moves out and the rest is freed (finish, below); a field of a
 * field is that rule once per level: the struct is bound and gives up its
 * part, the part is bound and gives up its field, and each frees what it
 * has left.  Only when every read on the way is a field of a by-value
 * struct that owns it, and each part read through is held inline. */
static bool take_nested(Os *os, Expr **slot, OVal v) {
    Expr **chain[8];
    uint32_t n = 0;
    bool reached = false;
    for (Expr **p = slot; *p && (*p)->kind == EX_GET_FIELD && n < 8;) {
        chain[n++] = p;
        Expr **in = &(*p)->as.get_field_.struct_expr;
        if (in == v.temp) { reached = true; break; }
        p = in;
    }
    if (!reached || n < 2) return false;
    for (uint32_t i = 0; i < n; i++) {
        const Expr *g = *chain[i];
        const Type *st = &g->as.get_field_.struct_expr->type;
        uint32_t fi = g->as.get_field_.field_idx;
        if (fi >= 31 || !(osig_struct_owned_fields(os->e, st) & (1u << fi))) return false;
        /* (every read but the outermost yields a part read further) */
        if (i > 0 && !osig_field_inline_part(os->e, st, fi)) return false;
    }
    OTemp ts[8];
    for (uint32_t i = n; i-- > 0;) {
        uint32_t fi = (*chain[i])->as.get_field_.field_idx;
        ts[i] = temp_open(os, &(*chain[i])->as.get_field_.struct_expr);
        ts[i].b->osig_fmoved |= 1u << fi;
    }
    for (uint32_t i = 0; i < n; i++) temp_close(os, slot, ts[i]);
    return true;
}

/* ---- a lambda whose holders are counted --------------------------------
 *
 * A let-bound lambda with more than one holder (share_fn) is marked
 * never-freed where it is bound, and leaks.  Where the pass knows of every
 * holder it counts them instead (emit_module.c, ensure_osig_pin):
 *
 *   - the name keeps one hold for its whole scope, released where the scope
 *     ends (mk_drop_x), whatever was stored in between;
 *   - each store of the name into something that owns it takes one more
 *     (`(do (tur_osig_closure_retain g) g)`, written here), and that owner's
 *     drop gives it back through the lambda's header, as any drop of a
 *     function value does;
 *   - the name leaving as its scope's or function's value takes its own
 *     hold with it: no retain, and no release at the scope's end.
 *
 * So the name never reads as moved after a store, and every later use is an
 * ordinary one: no mark, no TUR-W0726.  What it captured is still given up
 * as for any lambda that left its scope (fn_confined reads osig_shared).
 * A name given to code the pass has not read, captured by a lambda that
 * may leave, or live across a multi-shot `perform` is never released, as
 * before: its count stays up and it leaks, which is the safe side.
 *
 * Decided where the lambda is bound, on the last walk, for a name an
 * earlier walk found shared (walk_let), and for a `^fat` parameter the
 * function owns (analyze_fn).  One first found shared on the last walk is
 * marked never-freed as before.
 *
 * Where the retain is written.  Not around the variable: a `do` whose value
 * is a `^fat` parameter is typed as the handle while the parameter travels
 * as a word, and the effect backend assigns one to the other with no cast.
 * So the store queues the name (retain_pend) and the nearest expression
 * around it that is not the value itself takes the retains in front
 * (walk): the constructor, the call, the `set!`.  That expression runs the
 * store exactly once each time it runs.  A branch does not -- `(P x (if c
 * g k))` stores `g` on one path -- so a name still queued where an `if`,
 * a `match` or any form this list does not name ends is not counted after
 * all (uncount): it is marked never-freed where it is bound, as before,
 * which makes the retains already written do nothing.  So is a counted
 * name a lambda captures: that lambda's own stores of it were walked
 * without the count. */
static Expr *mk_do(Elab *e, Expr **items, uint32_t n, Type t, Span sp);
static bool share_fn(Os *os, const Binding *cb, Span sp);
static Binding *g_pend_ret[16];
static Span g_pend_ret_sp[16];
static const Expr *g_pend_ret_at[16];
static uint32_t g_n_pend_ret;
static void uncount(Os *os, Binding *b, Span sp) {
    if (!b || !b->osig_counted) return;
    (void)share_fn(os, b, sp);
    b->osig_counted = false;
}
static void retain_pend(Os *os, Binding *b, Span sp, const Expr *at) {
    if (g_n_pend_ret == 16) { uncount(os, b, sp); return; }
    g_pend_ret_sp[g_n_pend_ret] = sp;
    g_pend_ret_at[g_n_pend_ret] = at;
    g_pend_ret[g_n_pend_ret++] = b;
}
static bool retain_wrap(Os *os, Expr **slot, Binding *b, const Expr *at) {
    Elab *e = os->e;
    Span sp = (*slot)->span;
    Binding *tn = mk_local(e, "d", b->type, sp);
    scope_add(e->scope, tn);
    Expr *rt = osig_build_closure_retain(e, tn, sp);
    if (!rt) return false;
    osig_retarget(rt, tn, b);
    Expr *items[2] = { rt, *slot };
    *slot = mk_do(e, items, 2, (*slot)->type, sp);
    rwrap_add(*slot, b, at);
    if (g_trace) fprintf(stderr, "osig: retain '%s' (line %u)\n", b->name ? b->name->name : "?", (unsigned)sp.line);
    return true;
}

static OVal finish(Os *os, Expr **slot, OVal v, SCtx ctx) {
    Span sp = (*slot)->span;
    const Type *ty = &(*slot)->type;
    if (v.k == OM_BOT && v.nul && ctx == SX_RET) os->ret_null = true;
    if (v.k == OM_NONE || v.k == OM_BOT) return v;
    if (v.k == OM_OWNED && glue_only(os, ty)) {
        if (ctx == SX_RET) ret_note(os, R_OWNED, 0);
        return OV_NONE;
    }
    /* (...nor is the value of a global, a parameter or a captured variable
     * of such a type, read whole: a copy that shares the box, which a
     * `set!` of a global keeps -- TUR-W0725, fixture
     * owned-global-shared-option-leaks -- and which a lambda may hand back,
     * fixture sum-passthrough-param-not-dropped.  Only a read that reaches
     * into a container's elements is a view, and a view of nobody -- what a
     * function that hands its parameter back returns for a fresh argument
     * -- is not one either) */
    if (v.k == OM_VIEW && glue_only(os, ty) && (!v.deep || (!v.root && !v.temp))) return OV_NONE;
    if (borrowy(ty)) {
        /* a borrow owns nothing; one kept or handed back pins what it views */
        if (v.k == OM_OWNED) { OVal z = { OM_VIEW, NULL, false, NULL, 0, false, false, NULL }; v = z; }
        v.whole = false;
        v.field = 0;
        if (ctx == SX_USE || ctx == SX_ARG || ctx == SX_DISCARD) return v;
        /* (a view of a counted lambda that leaves, or is kept: the name's
         * release would end the lambda under it.  Marked instead) */
        if (v.k == OM_VIEW && v.root) uncount(os, v.root, sp);
        if (ctx == SX_RET) {
            Binding *br = v.root;
            if (br && br->osig_param_idx) { os->ret_deep |= v.deep; ret_note(os, R_VIEW, 1u << (br->osig_param_idx - 1)); }
            else if (br && br->osig_role == ROLE_OWNER)
                refuse(os, sp, "the function's value views a local that ends with it", br, ty);
            else { if (br == &g_groot) ret_g_note(os, v.g); ret_cap_note(os, v); ret_note(os, R_VIEW, 0); }
            return v;
        }
        g_give_span = sp;
        give(os, v);
        return v;
    }
    if (ctx == SX_USE || ctx == SX_ARG || ctx == SX_DISCARD) return v;
    if (ctx == SX_GIVE || ctx == SX_HAND) {
        g_give_span = sp;
        /* (a counted lambda handed to code the pass has not read) */
        if (v.k == OM_VIEW && v.root) uncount(os, v.root, sp);
        /* A parameter handed to code the pass has not read: that code may
         * keep it.  The function does not need to own it for that -- nothing
         * here would free it -- so its summary says "may be kept": the
         * caller's value is handed on there, and stays usable.  The function
         * itself frees nothing of it either (osig_given).  Not a parameter
         * stored somewhere (SX_GIVE): that is a second name for it, which
         * only an owner may give.  (A lambda or a method is called through a
         * type, which cannot say "may be kept": consume_param refuses.) */
        Binding *gp = v.k == OM_VIEW ? v.root : NULL;
        /* (a lambda lifted to a plain function is called through its type: a
         * `^fat` parameter it keeps is marked where it starts instead) */
        bool lifted_fat = os->cur && os->cur->fd->binding && os->cur->fd->binding->is_lifted_lambda &&
                          gp && gp->is_fat;
        if (ctx == SX_HAND && gp && gp->is_param && gp->type.kind == TY_TYVAR && fn_is_lambda(os->cur) &&
            tv_make_plain(os)) {
            if (g_trace)
                fprintf(stderr, "osig: tv-plain %s: lambda %s hands on '%s' (line %u)\n",
                        fn_name(tv_home(os->cur)->fd->binding), fn_name(os->cur->fd->binding),
                        gp->name ? gp->name->name : "?", (unsigned)sp.line);
            return v;
        }
        if (ctx == SX_HAND && gp && gp->osig_param_idx && gp->osig_param_idx <= 32 && os->cur &&
            !os->cur->is_closure && !os->cur->is_method && !lifted_fat && !gp->is_borrow &&
            !borrowy(&gp->type)) {
            os->pinned |= 1u << (gp->osig_param_idx - 1);
            gp->osig_given = true;
            return v;
        }
        give(os, v);
        return v;
    }
    if (v.k == OM_OWNED) {
        if (ctx == SX_RET) ret_note(os, R_OWNED, 0);
        return v;
    }
    /* A VIEW, where an owner is wanted. */
    Binding *r = v.root;
    /* (anything but the whole of a counted lambda: as above) */
    if (r && r->osig_counted && !(v.whole && r->osig_role == ROLE_OWNER)) uncount(os, r, sp);
    if (v.whole && r && r->osig_role == ROLE_OWNER) {
        /* the whole of a local owner: it moves */
        if (r->osig_captured || cap_any(os, r))
            refuse(os, sp, "a value a closure or an untyped call may still hold is moved", r, ty);
        r->osig_moved = MV_YES;
        if (!os->dry && fn_bind(r)) r->osig_fn_fate = 2;
        if (!os->dry && fn_bind(r) && g_take_slot) r->osig_fn_to_callee = true;
        if (!os->dry && !fn_bind(r)) taken_add(r);
        frees_fns_mark(os, r);
        if (ctx == SX_RET) ret_note(os, R_OWNED, 0);
        if (r->osig_counted && ctx == SX_STORE) {
            /* (one more holder; the name keeps its own) */
            if (!os->dry) retain_pend(os, r, sp, *slot);
            r->osig_moved = MV_NO;
        }
        return OV_OWNED;
    }
    if (v.field && r && r->osig_role == ROLE_OWNER && !r->osig_captured && !cap_any(os, r) &&
        v.field <= 31) {
        /* one field of a struct owner: it moves, the rest stays (views of
         * it go stale by the mask: view_check) */
        r->osig_fmoved |= 1u << (v.field - 1);
        if (!os->dry) taken_add(r);
        frees_fns_mark(os, r);
        if (ctx == SX_RET) ret_note(os, R_OWNED, 0);
        return OV_OWNED;
    }
    if (v.temp && v.field && v.field <= 31 && !r) {
        /* one field of a fresh struct: it moves out, the rest is freed */
        OTemp t = temp_open(os, v.temp);
        t.b->osig_fmoved |= 1u << (v.field - 1);
        temp_close_ordered(os, slot, t, v.temp, true);
        if (ctx == SX_RET) ret_note(os, R_OWNED, 0);
        return OV_OWNED;
    }
    if (v.whole && v.temp) {
        /* the whole of a temporary: it is the value */
        if (ctx == SX_RET) ret_note(os, R_OWNED, 0);
        return OV_OWNED;
    }
    if (v.temp && !v.field && !r && (ctx == SX_RET || ctx == SX_STORE) && take_nested(os, slot, v)) {
        /* a field of a field of a fresh struct: it moves out, and the rest
         * is freed level by level */
        if (ctx == SX_RET) ret_note(os, R_OWNED, 0);
        return OV_OWNED;
    }
    if (r && r->osig_param_idx) {
        uint32_t bit = 1u << (r->osig_param_idx - 1);
        if (ctx == SX_RET) {
            os->ret_deep |= v.deep;
            ret_note_f(os, v.whole ? R_PARAM : R_VIEW, bit, (!v.whole && !v.temp) ? v.field : 0);
            return v;
        }
        /* the function takes the parameter over: its summary says so (a
         * part of it: the next round walks the parameter as an owner, and
         * taking the part out is that walk's to allow) */
        (void)bit;
        consume_param(os, r, sp, ty);
        return OV_OWNED;
    }
    if (ctx == SX_RET) {
        if (r && r->osig_role == ROLE_OWNER) {
            refuse(os, sp, "the function's value views a local that ends with it", r, ty);
            return v;
        }
        if (r == &g_groot) ret_g_note(os, v.g);
        ret_cap_note(os, v);
        ret_note(os, R_VIEW, 0);
        return v;
    }
    if (r == &g_groot) {
        refuse(os, sp, "a value a global (or an unknown call) holds is stored where an owner is needed",
               NULL, ty);
        return v;
    }
    refuse(os, sp, v.temp ? "a part of a temporary is kept"
                 : r ? "a part of a local is stored where an owner is needed"
                     : "a value nobody here owns is stored where an owner is needed", r, ty);
    return v;
}

/* Take the base compiler's free-after-the-reader marks off a value this pass
 * now owns. */
static void unstamp(Expr *x) {
    while (x) {
        x->sum_box_drop_after = false;
        x->sum_box_drop_after_dyn = false;
        if (x->kind != EX_ASCRIBE) break;
        x = x->as.ascribe_.inner;
    }
}

/* An OWNED value at `slot` becomes a hidden owner: the slot now reads it.
 * The caller wraps the reader with temp_close. */
static bool fnv_node(const Expr *x);
static bool cot_ok(Os *os, Expr **primary, Expr **extra) {
    uint32_t n = 0;
    if (!primary || !extra || !*extra) return false;
    if (((*extra)->type.kind == TY_FN && !fnv_node(*extra)) || lambda_struct_in_effect_fn(os, &(*extra)->type))
        return false;
    if (((*primary)->type.kind == TY_FN && !fnv_node(*primary)) ||
        lambda_struct_in_effect_fn(os, &(*primary)->type))
        return false;
    for (uint32_t i = 0; i < g_n_cot; i++) if (g_cot[i].primary == primary) n++;
    return n < 2;
}
/* ---- The order of evaluation (hole 30) ----
 * temp_close binds a fresh value ahead of its reader, `(f A B)` to `(let [t
 * B] (f A t))`, so what the reader computed before it would run after it.
 * Each such operand is bound first, in order, to a plain hidden local (a
 * "spill"): `(let [s A] (let [t B] (f s t)))`.  An operand whose value cannot
 * depend on when it is read stays where it is.  Where the order cannot be
 * kept the function is refused -- on a dry walk too, which binds nothing
 * and decides the same. */
static bool osig_made(const Binding *b) {
    return b && b->name && strncmp(b->name->name, "__osig_", 7) == 0;
}
static bool order_free(const Expr *x) {
    for (int d = 0; x && d < 8; d++)
        switch (x->kind) {
        case EX_NIL_LIT: case EX_BOOL_LIT: case EX_INT_LIT: case EX_FLOAT_LIT: case EX_CSTR_LIT:
        case EX_CLOSURE: case EX_FN:
            return true;
        case EX_VAR: return x->as.var.binding && !x->as.var.binding->is_mut;
        case EX_ASCRIBE: x = x->as.ascribe_.inner; break;
        case EX_POLY_WRAP: x = x->as.poly_wrap_.inner; break;
        case EX_POLY_TO_FAT: x = x->as.poly_to_fat_.inner; break;
        case EX_FN_TO_FAT: x = x->as.fn_to_fat_.inner; break;
        case EX_GET_FIELD: {
            /* a field of a by-value struct held in an immutable local */
            const Type *st = &x->as.get_field_.struct_expr->type;
            if (st->kind != TY_ADT || !st->as.adt_.def || st->as.adt_.def->is_heap) return false;
            x = x->as.get_field_.struct_expr;
            break;
        }
        default: return false;
        }
    return false;
}
/* Is `target` reached from `x` through reads that compute nothing else? */
static bool pure_path(const Expr *x, const Expr *target) {
    for (int d = 0; x && d < 16; d++) {
        if (x == target) return true;
        if (x->kind == EX_GET_FIELD) x = x->as.get_field_.struct_expr;
        else if (x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
        else if (x->kind == EX_BYVAL_CLONE) x = x->as.byval_clone_.expr;
        else return false;
    }
    return false;
}
/* A lambda a call made, written as an argument its callee only calls
 * (step 8, fifteenth part): `(twice ((curried 0) i) 2)`.  The base compiler
 * binds such an argument to a local of its own when the callee is stamped
 * as returning a fresh closure and the parameter as not kept
 * (hoist_fresh_closure); a call through a function value has no callee to
 * carry a stamp, so nothing bound it and nothing freed it.  This pass knows
 * both facts (the value is OWNED, the callee's summary says the parameter
 * is only read), so it binds the lambda and the local's scope frees it, as
 * for one the program named (fn_local_settle).  Set around the one
 * temp_open that asks. */
static bool g_fn_temp;
/* Function values a call made, written as arguments of a call whose value is
 * one of two or more of its arguments -- `(pick c (adder 1) (adder 2))`,
 * `pick` generic: bound as a container in that place is, by whoever reads
 * the call's value (EXPERIMENT of step 8's twenty-fourth part;
 * TUR_OSIG_NO_FN_VIEW_TEMP).  The nodes, so temp_binds and cot_ok know them. */
static const Expr *g_fnv[64];
static uint32_t g_n_fnv;
static bool fnv_node(const Expr *x) {
    for (uint32_t i = 0; x && i < 64 && i < g_n_fnv; i++) if (g_fnv[i] == x) return true;
    return false;
}
static void fnv_add(const Expr *x) {
    if (fnv_node(x)) return;
    g_fnv[g_n_fnv % 64] = x;
    g_n_fnv++;
}
static bool user_fn(const Os *os);
static void fn_local_settle(Os *os, Binding *b);
/* (the call, or the `let`s the elaborator binds its head's own call to:
 * `(let [__call_head_N (curried 0)] (__call_head_N i))`; or an `if` whose
 * two arms are each such a call) */
static bool g_fat_dst;   /* the argument asked about goes to a `^fat` parameter of a function read here */
static bool fn_arg_made_by_call(const Expr *x, int depth) {
    for (int d = 0; x && x->kind == EX_LET && d < 8; d++) x = x->as.let_.body;
    if (!x || x->type.kind != TY_FN || x->type.as.fn.cfnptr) return false;
    if (x->kind == EX_IF)
        return depth < 3 && x->as.if_.else_or_null && fn_arg_made_by_call(x->as.if_.then_, depth + 1) &&
               fn_arg_made_by_call(x->as.if_.else_or_null, depth + 1);
    /* (or a `match` whose every arm is such a call, or is a lambda the arm's
     * own pattern took out of what was matched -- a handle, as anything a
     * constructor holds is: `(fatrun (match (somef 6) (Some m) m (None)
     * (adder 9)) 2)`.  Unbound, nobody freed it: the base compiler leaves
     * it to the callee's lambda, which this pass has borrow it -- 24 B with
     * the flag and none without, with nothing said: the generator's seed 121
     * program 170, probes n743 to n745; step 8, twenty-sixth part.  The
     * caller binds it only where the walk found the value owned.) */
    static int no_match = -1;
    if (no_match < 0) no_match = getenv("TUR_OSIG_NO_FN_ARG_MATCH") != NULL;
    if (!no_match && x->kind == EX_MATCH) {
        if (depth >= 3 || !x->as.match_.n_arms) return false;
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
            const Expr *b = x->as.match_.arms[i].body;
            if (!b) return false;
            if (b->kind == EX_VAR && b->as.var.binding && b->as.var.binding->is_match_binding &&
                b->type.kind == TY_FN && !b->type.as.fn.cfnptr)
                continue;
            if (!fn_arg_made_by_call(b, depth + 1)) return false;
        }
        return true;
    }
    /* (or a lambda written in place that captures, as a handle: one the
     * base compiler bound to a local of its own is a variable by now, so
     * this one it left for the callee -- a `^fat` parameter, which its
     * convention has the callee's own lambda free.  Where this pass's
     * summary says the callee only reads it, nobody did: the lambdas handed
     * to `dfs-solve` as `on-solution`, fixture sx2-dfs-driver; step 8,
     * seventeenth part.  Only there: bound on its way to a parameter that
     * is itself a parameter -- a lens handed to `over` -- the lambda lost
     * the type the callee's by-value copy is chosen by, and six
     * van-laarhoven-lens-wide fixtures printed addresses; eighteenth part) */
    static int no_lit = -1;
    if (no_lit < 0) no_lit = getenv("TUR_OSIG_NO_FAT_LAMBDA_ARG") != NULL;
    if (!no_lit && g_fat_dst && depth == 0 && x->kind == EX_CLOSURE && x->type.as.fn.boxed && x->as.closure_.closure &&
        x->as.closure_.closure->n_captures > 0 && x->as.closure_.closure->fn)
        return true;
    return x->kind == EX_CALL && !x->as.call_.ctor && x->type.as.fn.boxed;
}
/* (through a `do` to its last form: the retain this pass writes before a
 * call that takes a counted lambda -- `(do (retain g) (dyn w g))` -- is one;
 * TUR_OSIG_NO_FN_TEMP_THRU_DO) */
static const Expr *do_last(const Expr *x) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_FN_TEMP_THRU_DO") != NULL;
    for (int d = 0; !off && x && x->kind == EX_DO && x->as.do_.n && d < 3; d++) x = x->as.do_.items[x->as.do_.n - 1];
    return x;
}
static bool scope_end_once(const Os *os);
/* Is a value `x` may yield -- through a `let`, the arms of an `if` or a
 * `match` -- made by a call of a function that has a typeclass constraint? */
static bool head_calls_constrained(const Expr *x, int depth) {
    for (int d = 0; x && d < 12; d++) {
        if (x->kind == EX_LET) x = x->as.let_.body;
        else if (x->kind == EX_POLY_WRAP && x->as.poly_wrap_.inner) x = x->as.poly_wrap_.inner;
        else if (x->kind == EX_ASCRIBE && x->as.ascribe_.inner) x = x->as.ascribe_.inner;
        else break;
    }
    if (!x || depth > 4) return false;
    if (x->kind == EX_IF)
        return head_calls_constrained(x->as.if_.then_, depth + 1) ||
               head_calls_constrained(x->as.if_.else_or_null, depth + 1);
    if (x->kind == EX_MATCH) {
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
            if (head_calls_constrained(x->as.match_.arms[i].body, depth + 1)) return true;
        return false;
    }
    if (x->kind != EX_CALL) return false;
    const Binding *fb = x->as.call_.fn_binding;
    const FnDef *fd = fb ? fb->source_fn_def : NULL;
    return x->as.call_.dict_arg || (fd && (fd->constraints.n_constraints || fd->n_dict_clone));
}
static bool fn_arg_temp_ok(const Os *os, const Expr *x) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_FN_ARG_TEMP") != NULL;
    x = do_last(x);
    if (off || !x || !user_fn(os)) return false;
    /* (the scope's free is only vouched for where no continuation can run
     * the scope's end twice: scope_end_once) */
    if (!scope_end_once(os)) return false;
    /* (and not, in a function that performs, a call of a function with a
     * typeclass constraint: the continuation-passing backend has no
     * lowering for a `let` bound to one -- written by hand it is refused
     * with no flag too -- so binding it took a program that built to "this
     * effect operation has no lowering here": six generated programs of
     * 5,400, seeds 146 to 163, probe n754.  The argument stays unbound
     * there, as before step 8's twenty-seventh part.
     * TUR_OSIG_BIND_CONSTRAINED_IN_PERFORMER=1 binds it again, to see the
     * build fail.) */
    static int bind_c = -1;
    if (bind_c < 0) bind_c = getenv("TUR_OSIG_BIND_CONSTRAINED_IN_PERFORMER") != NULL;
    if (!bind_c && (os->performs || (os->cur && os->cur->performs)) && head_calls_constrained(x, 0)) return false;
    return fn_arg_made_by_call(x, 0);
}
/* The `match` under `x`, through the wrappers and `let`s a function-valued
 * argument comes in; NULL if `x` is not one. */
static const Expr *fn_arg_match(const Expr *x) {
    for (int d = 0; x && d < 12; d++) {
        if (x->kind == EX_POLY_WRAP && x->as.poly_wrap_.inner) x = x->as.poly_wrap_.inner;
        else if (x->kind == EX_ASCRIBE && x->as.ascribe_.inner && type_eq(x->type, x->as.ascribe_.inner->type))
            x = x->as.ascribe_.inner;
        else if (x->kind == EX_LET) x = x->as.let_.body;
        else break;
    }
    return x && x->kind == EX_MATCH ? x : NULL;
}
/* Does temp_open bind a value of `x`'s type (on a walk that binds)? */
static bool temp_binds(Os *os, const Expr *x) {
    if (g_fn_temp || fnv_node(x)) return true;
    /* (a function value is not hoisted: the base compiler frees a lambda
     * it can see never leaves its expression) */
    /* (nor a value of a type with no free -- `(ExprF B)`, `B` a type
     * variable: the binding would free nothing, and it takes a call out of
     * tail position) */
    /* (a sum or a struct of lambdas is bound: its free is the one a local
     * of that type gets -- local_fn_leaf.  The base compiler binds a call's
     * value that a `match` reads to a local of its own, so this is for the
     * forms it does not: `(match (Some (mk)) ...)` in a unit that declares
     * an effect, where the constructor's argument is hoisted instead) */
    return !(x->type.kind == TY_FN || lambda_struct_in_effect_fn(os, &x->type) ||
             !(osig_type_droppable(os->e, &x->type) || local_fn_leaf(os, &x->type)));
}
#define OPRE_MAX 40
typedef struct { Expr **ops[OPRE_MAX]; uint32_t n; bool bad; } OPre;
typedef struct { const Expr *node; bool hit; } OPreHas;
static bool pre_has_visit(const Expr *x, void *ud) {
    OPreHas *h = (OPreHas *)ud;
    if (!x || h->hit) return false;
    if (x == h->node) { h->hit = true; return false; }
    cps_visit_children(x, pre_has_visit, ud);
    return false;
}
/* Find the node `target` under `*xs`; `pre` gets, in the order they run, the
 * operands that run before it.  Only through forms that compute every
 * operand, in order: anything else on the way sets `bad`. */
static bool pre_find(Expr **xs, const Expr *target, OPre *pre) {
    Expr *x = xs ? *xs : NULL;
    if (!x) return false;
    if (x == target) return true;
    Expr **kids[OPRE_MAX];
    uint32_t nk = 0;
    bool more = false;   /* it has children this does not follow */
    switch (x->kind) {
    case EX_CALL:
        more = x->as.call_.fn_expr != NULL || x->as.call_.n_args > OPRE_MAX;
        for (uint32_t i = 0; i < x->as.call_.n_args && nk < OPRE_MAX; i++) kids[nk++] = &x->as.call_.args[i];
        break;
    case EX_BUILTIN:
        more = x->as.builtin.n > OPRE_MAX;
        for (uint32_t i = 0; i < x->as.builtin.n && nk < OPRE_MAX; i++) kids[nk++] = &x->as.builtin.args[i];
        break;
    case EX_MAKE_STRUCT:
        more = x->as.make_struct_.n_fields > OPRE_MAX;
        for (uint32_t i = 0; i < x->as.make_struct_.n_fields && nk < OPRE_MAX; i++)
            kids[nk++] = &x->as.make_struct_.field_values[i];
        break;
    case EX_GET_FIELD: kids[nk++] = &x->as.get_field_.struct_expr; break;
    case EX_ASCRIBE: kids[nk++] = &x->as.ascribe_.inner; break;
    /* (the wrapper a function value gets on its way into a plain
     * function-typed parameter computes nothing but what it wraps) */
    case EX_POLY_WRAP:
        if (x->as.poly_wrap_.inner) kids[nk++] = &x->as.poly_wrap_.inner;
        else more = true;
        break;
    case EX_BYVAL_CLONE: kids[nk++] = &x->as.byval_clone_.expr; break;
    case EX_MATCH: kids[nk++] = &x->as.match_.scrutinee; more = true; break;
    case EX_LET:
        if (x->as.let_.n == 1 && osig_made(x->as.let_.bindings[0].binding)) {
            /* a local this pass bound around a call below: its value ran
             * after the one looked for (walk_call keeps that so), or is the
             * one looked for */
            if (pre_find(&x->as.let_.bindings[0].init, target, pre)) return true;
            return pre_find(&x->as.let_.body, target, pre);
        }
        if (x->as.let_.n) kids[nk++] = &x->as.let_.bindings[0].init;
        more = true;
        break;
    default: more = true; break;
    }
    for (uint32_t k = 0; k < nk; k++) {
        uint32_t mark = pre->n;
        if (!pre_find(kids[k], target, pre)) continue;
        /* the operands before it at this level run before what the levels
         * below added */
        uint32_t add = 0;
        for (uint32_t j = 0; j < k; j++) if (*kids[j]) add++;
        if (pre->n + add > OPRE_MAX) { pre->bad = true; return true; }
        memmove(&pre->ops[mark + add], &pre->ops[mark], (pre->n - mark) * sizeof pre->ops[0]);
        for (uint32_t j = 0, w = mark; j < k; j++) if (*kids[j]) pre->ops[w++] = kids[j];
        pre->n += add;
        return true;
    }
    if (more) {
        OPreHas h = { target, false };
        pre_has_visit(x, &h);
        if (h.hit) {
            if (g_trace) fprintf(stderr, "osig: order-shape|%d|%u\n", (int)x->kind, (unsigned)x->span.line);
            pre->bad = true;
            return true;
        }
    }
    return false;
}
static OTemp spill_open(Os *os, Expr **slot) {
    Elab *e = os->e;
    OTemp t;
    memset(&t, 0, sizeof t);
    t.live_at = os->n_live;
    t.b = mk_local(e, "s", (*slot)->type, (*slot)->span);
    t.init = *slot;
    t.spill = true;
    /* (as a `let` the program wrote: the base compiler's marks for a value
     * read where it stands come off it, and the emitter frees nothing this
     * pass or the callee owns) */
    unstamp(t.init);
    unstack(t.init);
    *slot = mk_var(e, t.b, t.init->span);
    t.b->osig_role = ROLE_NONE;
    t.b->osig_moved = MV_YES;
    t.b->osig_fmoved = 0;
    t.b->osig_shell = false;
    t.b->osig_captured = false;
    t.b->osig_ppin = false;
    t.b->osig_param_idx = 0;
    /* (a copy of a function value: its scope frees nothing) */
    if (fn_bind(t.b)) t.b->osig_fn_fate = 2;
    if (fn_bind(t.b) && g_take_slot) t.b->osig_fn_to_callee = true;
    taken_add(t.b);
    return t;
}
static void order_refuse(Os *os, Span sp, const Expr *why) {
    refuse(os, sp, why ? "a function value is computed before a fresh value the same call reads: bind "
                         "one of them with a let"
                       : "a fresh value is read where the order of the operands before it cannot be "
                         "kept: bind it with a let",
           NULL, why ? &why->type : NULL);
}
/* What binding the operand at `op` takes: 0 nothing (it is order-free), 1 a
 * hidden local for the node at `*at`, -1 it cannot be bound (`*why`: the
 * function value in the way, when it is one). */
static int spill_plan(Expr **op, Expr ***at, const Expr **why) {
    Expr **in = op;
    *why = NULL;
    if (!*op || order_free(*op)) return 0;
    /* (a function value on its way into a parameter is wrapped for it: the
     * wrapper stays, what it wraps is bound) */
    for (int d = 0; d < 8; d++) {
        Expr *x = *in;
        if (x->kind == EX_POLY_WRAP && x->as.poly_wrap_.inner) in = &x->as.poly_wrap_.inner;
        else if (x->kind == EX_POLY_TO_FAT && x->as.poly_to_fat_.inner) in = &x->as.poly_to_fat_.inner;
        else if (x->kind == EX_FN_TO_FAT && x->as.fn_to_fat_.inner) in = &x->as.fn_to_fat_.inner;
        else break;
    }
    /* (a cast that keeps the type is read through; one that erases it is
     * how the word travels into the callee, and a local of the erased type
     * would hold the value in its other form) */
    bool erased = false;
    for (int d = 0; d < 8 && (*in)->kind == EX_ASCRIBE && (*in)->as.ascribe_.inner; d++) {
        if (!type_eq((*in)->type, (*in)->as.ascribe_.inner->type)) { erased = true; break; }
        in = &(*in)->as.ascribe_.inner;
    }
    if (erased) return -1;
    const Expr *x = *in;
    bool fnv = fnish(x) || x->type.kind == TY_FN;
    if (x->kind == EX_VAR) {
        /* a read of a mutable variable: a copy of the word, which nothing
         * frees.  (Not a function value held as anything but its own type:
         * the copy would be typed as what the wrapper makes of it.) */
        const Binding *vb = x->as.var.binding;
        if (fnv && (x->type.kind != TY_FN || x->type.as.fn.cfnptr || vb->is_poly_fn || vb->is_fat)) {
            *why = x;
            return -1;
        }
    } else if (fnv || in != op || holds_closure(&x->type, 0)) {
        /* (a function value that is computed: which of the base compiler's
         * frees of a lambda read where it stands would follow it into a
         * local is not something this pass knows) */
        *why = x;
        return -1;
    }
    if (void_type(&x->type) || x->type.kind == TY_NEVER) return -1;
    *at = in;
    return 1;
}
/* Bind the operands of `pre` that are not order-free; they go to `out` in
 * the order they run.  Refuses when one cannot be bound. */
static void spill_list(Os *os, OPre *pre, Span sp, OTemp *out, uint32_t *n, uint32_t cap) {
    if (pre->bad) { order_refuse(os, sp, NULL); return; }
    uint32_t need = 0;
    Expr **at = NULL;
    const Expr *why = NULL;
    for (uint32_t i = 0; i < pre->n; i++) {
        int k = spill_plan(pre->ops[i], &at, &why);
        if (k < 0) { order_refuse(os, sp, why); return; }
        need += (uint32_t)k;
    }
    if (*n + need > cap) { order_refuse(os, sp, NULL); return; }
    if (os->dry) return;
    for (uint32_t i = 0; i < pre->n; i++) {
        if (spill_plan(pre->ops[i], &at, &why) != 1) continue;
        if (g_trace)
            fprintf(stderr, "osig: spill|%s|%s|%u\n", type_name((*at)->type),
                    os->cur ? fn_name(os->cur->fd->binding) : "(top)", (unsigned)(*at)->span.line);
        out[(*n)++] = spill_open(os, at);
    }
}
/* A temporary is bound for operand `i` of `args` -- the operand itself, or
 * the node at `*ts` inside it: bind what runs before it.  `pend`, when set,
 * is an earlier operand's fresh value that whoever reads this call's value
 * binds (so it runs first already), at operand `pend_i`. */
static void order_before(Os *os, Expr **args, uint32_t i, uint32_t skip_m, Expr **ts, Expr **pend,
                         uint32_t pend_i, OTemp *out, uint32_t *n, uint32_t cap) {
    OPre pre;
    pre.n = 0; pre.bad = false;
    /* (nothing is bound for it: it stays where it runs) */
    if (!temp_binds(os, *ts)) return;
    for (uint32_t j = 0; j < i; j++) {
        /* (a local handed over is read last, as it is walked last) */
        if (!args[j] || (j < 32 && (skip_m & (1u << j)))) continue;
        if (pend && j == pend_i) {
            /* (what else that operand computes would run after this one) */
            if (!pure_path(args[j], *pend)) pre.bad = true;
            continue;
        }
        if (pre.n >= OPRE_MAX) { pre.bad = true; break; }
        pre.ops[pre.n++] = &args[j];
    }
    if (ts != &args[i] && !pre.bad && !pre_find(&args[i], *ts, &pre)) pre.bad = true;
    spill_list(os, &pre, (*ts)->span, out, n, cap);
}
/* Would order_before bind what runs ahead of operand `i` without refusing?
 * (For a temporary that is an improvement and not a need: where the order
 * cannot be kept, the operand is left where it stands.) */
static bool order_before_can(Expr **args, uint32_t i, uint32_t skip_m, uint32_t have, uint32_t cap) {
    uint32_t need = 0;
    Expr **at = NULL;
    const Expr *why = NULL;
    for (uint32_t j = 0; j < i; j++) {
        if (!args[j] || (j < 32 && (skip_m & (1u << j)))) continue;
        if (j >= OPRE_MAX) return false;
        int k = spill_plan(&args[j], &at, &why);
        if (k < 0) return false;
        need += (uint32_t)k;
    }
    return have + need + 1 <= cap;
}
/* May the call's value view an operand after `i`? */
static bool fn_arg_later_viewed(Os *os, const Expr *c, uint32_t i, uint32_t n, uint32_t ret_params) {
    (void)os;
    for (uint32_t j = i + 1; j < n && j < 32; j++)
        if (c->as.call_.args[j] && (ret_params & (1u << j))) return true;
    return n > 32;
}
static OTemp temp_open(Os *os, Expr **slot) {
    OTemp t;
    memset(&t, 0, sizeof t);
    t.live_at = os->n_live;
    if (os->dry || !temp_binds(os, *slot)) {
        t.b = &g_dry_owner;
        g_dry_owner.osig_role = ROLE_OWNER;
        g_dry_owner.osig_moved = MV_NO;
        g_dry_owner.osig_fmoved = 0;
        return t;
    }
    Elab *e = os->e;
    t.b = mk_local(e, "t", (*slot)->type, (*slot)->span);
    t.init = *slot;
    unstamp(t.init);
    *slot = mk_var(e, t.b, t.init->span);
    t.b->osig_role = ROLE_OWNER;
    t.b->osig_moved = MV_NO;
    t.b->osig_fmoved = 0;
    t.b->osig_shell = false;
    t.b->osig_captured = false;
    t.b->osig_ppin = false;
    t.b->osig_param_idx = 0;
    live_push(os, t.b);
    os->n_temps++;
    os->frees = true;
    for (uint32_t i = 0; i < g_n_cot && t.n_co < 2; i++) {
        if (g_cot[i].primary != slot) continue;
        Expr **xs = g_cot[i].extra;
        g_cot[i].primary = NULL;
        Binding *cb = mk_local(e, "t", (*xs)->type, (*xs)->span);
        t.co_init[t.n_co] = *xs;
        unstamp(*xs);
        *xs = mk_var(e, cb, t.co_init[t.n_co]->span);
        cb->osig_role = ROLE_OWNER;
        cb->osig_moved = MV_NO;
        cb->osig_fmoved = 0;
        cb->osig_shell = false;
        cb->osig_captured = false;
        cb->osig_ppin = false;
        cb->osig_param_idx = 0;
        live_push(os, cb);
        os->n_temps++;
        colink_add(t.b, cb);
        t.co_b[t.n_co++] = cb;
    }
    return t;
}
static void temp_close(Os *os, Expr **reader, OTemp t) {
    if (os->dry || !t.b || t.b == &g_dry_owner) return;
    Elab *e = os->e;
    if (t.spill) {
        *reader = mk_let1(e, t.b, t.init, *reader, t.init->span);
        return;
    }
    /* take it off the live list (it may not be the last) */
    for (uint32_t i = t.live_at; i < os->n_live; i++)
        if (os->live[i] == t.b) {
            memmove(&os->live[i], &os->live[i + 1], (os->n_live - i - 1) * sizeof *os->live);
            os->n_live--;
            break;
        }
    for (uint32_t c = 0; c < t.n_co; c++)
        for (uint32_t i = t.live_at; i < os->n_live; i++)
            if (os->live[i] == t.co_b[c]) {
                memmove(&os->live[i], &os->live[i + 1], (os->n_live - i - 1) * sizeof *os->live);
                os->n_live--;
                break;
            }
    Binding *bs[3];
    uint32_t nb = 0;
    /* (a lambda bound as a call's argument: its scope frees it) */
    if (fn_bind(t.b)) fn_local_settle(os, t.b);
    /* (and the lambdas bound beside it: `(app (pick 5 (adder 3) (adder 4))
     * 8)` -- probe n758) */
    for (uint32_t c = 0; c < t.n_co; c++)
        if (fn_bind(t.co_b[c])) fn_local_settle(os, t.co_b[c]);
    if (t.b->osig_moved == MV_NO) bs[nb++] = t.b;
    for (uint32_t c = 0; c < t.n_co; c++)
        if (t.co_b[c]->osig_moved == MV_NO) bs[nb++] = t.co_b[c];
    if (nb && !os->dead) place_drops(os, reader, bs, nb);
    unstack(*reader);
    for (uint32_t c = t.n_co; c-- > 0;)
        *reader = mk_let1(e, t.co_b[c], t.co_init[c], *reader, t.co_init[c]->span);
    *reader = mk_let1(e, t.b, t.init, *reader, t.init->span);
}
/* Close the temporary bound for the node at `*ts`, somewhere inside
 * `*reader` (which is not a call's own operand list): what `*reader`
 * computes before it is bound first. */
static bool under(const Expr *x, const Expr *target) {
    OPreHas h = { target, false };
    pre_has_visit(x, &h);
    return h.hit;
}
static void temp_close_ordered(Os *os, Expr **reader, OTemp t, Expr **ts, bool narrow) {
    OTemp sp[16];
    uint32_t n = 0;
    OPre pre;
    pre.n = 0; pre.bad = false;
    /* (nothing was bound: the value stays where it runs) */
    if (os->dry ? !temp_binds(os, *ts) : (!t.b || t.b == &g_dry_owner)) return;
    /* A value that is discarded, or moved out of the temporary, does not
     * need it past the statement that reads it: the temporary is bound
     * there, inside the block or branch, and not around it (where it would
     * run before the statements ahead of it, or when the branch is not
     * taken). */
    for (int d = 0; narrow && d < 32; d++) {
        Expr *x = *reader;
        Expr **next = NULL;
        if (!x || x == *ts) break;
        if (x->kind == EX_DO) {
            for (uint32_t k = 0; k < x->as.do_.n && !next; k++)
                if (x->as.do_.items[k] && under(x->as.do_.items[k], *ts)) next = &x->as.do_.items[k];
        } else if (x->kind == EX_IF) {
            if (x->as.if_.then_ && under(x->as.if_.then_, *ts)) next = &x->as.if_.then_;
            else if (x->as.if_.else_or_null && under(x->as.if_.else_or_null, *ts)) next = &x->as.if_.else_or_null;
        } else if (x->kind == EX_LET || x->kind == EX_LETREC) {
            if (x->as.let_.body && under(x->as.let_.body, *ts)) next = &x->as.let_.body;
        }
        if (!next) break;
        reader = next;
    }
    if (ts != reader && !pre_find(reader, *ts, &pre)) pre.bad = true;
    spill_list(os, &pre, (*ts)->span, sp, &n, 16);
    temp_close(os, reader, t);
    for (uint32_t i = n; i-- > 0;) temp_close(os, reader, sp[i]);
}

/* The value `d` of `*slot` is discarded where it stands.  A fresh value
 * nobody keeps is bound and freed at once, and so is the fresh value a
 * discarded view reads a part of.  Whether anything was bound. */
static bool discard_here(Os *os, Expr **slot, OVal d) {
    /* A function value a call made, dropped by a statement: `(do (adder i)
     * i)`.  temp_binds leaves function values alone (the base compiler
     * frees a lambda it can see never leaves its expression), and it sees
     * no lambda in a call: 24 B each time, nothing said, with the flag or
     * without (probe n680).  Bound and freed here, as one handed to a
     * parameter its callee only reads is (fn_arg_temp_ok, the same
     * limits).  Step 8, twenty-second part; TUR_OSIG_NO_FN_DISCARD_TEMP */
    const Expr *made = *slot;   /* (fn_arg_temp_ok looks through a `do`) */
    if (d.k == OM_OWNED && (*slot)->type.kind == TY_FN && tracked(os, &(*slot)->type) && made &&
        fn_arg_temp_ok(os, made) && !getenv("TUR_OSIG_NO_FN_DISCARD_TEMP")) {
        g_fn_temp = true;
        OTemp t = temp_open(os, slot);
        g_fn_temp = false;
        if (!os->dry && t.b && t.b != &g_dry_owner && t.b->type.kind == TY_FN) {
            t.b->type.as.fn.boxed = true;
            if ((*slot)->kind == EX_VAR && (*slot)->type.kind == TY_FN) (*slot)->type.as.fn.boxed = true;
            if (g_trace)
                fprintf(stderr, "osig: fn-discard-bound|%s|%u\n", os->cur ? fn_name(os->cur->fd->binding) : "(top)",
                        (unsigned)(*slot)->span.line);
        }
        temp_close(os, slot, t);
        return true;
    }
    if (d.k == OM_OWNED && tracked(os, &(*slot)->type)) {
        OTemp t = temp_open(os, slot);
        temp_close(os, slot, t);
        return true;
    }
    if (d.k == OM_VIEW && d.temp) {
        OTemp t = temp_open(os, d.temp);
        temp_close_ordered(os, slot, t, d.temp, true);
        return true;
    }
    return false;
}

/* A read of the view `b`: is what it views still there? */
/* ---- a lambda with more than one holder --------------------------------
 *
 * A lambda has one owner, and handing it to something that keeps it moves
 * it.  A program that uses the name again -- calls it, hands it on a second
 * time -- has two holders of one lambda and nothing that counts them.  There
 * is no rewrite to ask for (a function type cannot say "shared"), so the
 * program is not refused: the lambda is marked never-freed where it is bound
 * (tur_osig_closure_pin: every later drop of it, by any holder, does
 * nothing), it and what it captured leak, and TUR-W0726 says so once per
 * name.  Its moves stay moves (what it captured is given up as for any
 * lambda that left its scope); only the uses after them are allowed.
 *
 * A name a `let` binds to a function value held as one handle (the mark is
 * written right after the binding: walk_let), and a `^fat` parameter, which
 * arrives as such a handle (the mark is written where the function starts:
 * analyze_fn).  A struct that holds a lambda is still refused, and so are a
 * plain function-typed parameter (a {code, data} pair, whose data word can
 * be a bare code pointer with no header to mark) and a `match` binder. */
/* ---- ...unless the second holder is only a call by its own name -------
 *
 * `(let [cap (fn ..) h (Holder cap 1)] (cap 2) .. h)`: the constructor took
 * the lambda, so `h` owns it, and the name `cap` is still called.  That is
 * one holder and a borrow of its field, as long as `h` is where it was
 * bound: a local this function still owns whole (not moved, not a field
 * moved out of it, not `^mut` -- a field of a `^mut` local can be assigned,
 * which frees the lambda --, not captured, not pinned) and still in scope.
 * Then the call needs no mark and nothing leaks.  Only a call's head: a
 * second name for the lambda, or handing it on again, is a second holder.
 *
 * walk_let notes the holder (the lambda locals its binding's constructor
 * moved); a holder left over from another walk is not in `os->live`. */
static bool g_call_head;   /* the variable being walked is the head of a call */
static bool g_count_fns = true;   /* (TUR_OSIG_NO_COUNT=1 turns the count off: the mark, as before) */
static bool held_live(Os *os, const Binding *b) {
    Binding *h = b->osig_holder;
    if (!h || b->is_mut || b->is_param || !b->osig_let_bound) return false;
    if (h->osig_role != ROLE_OWNER || h->is_mut || h->is_param || h->osig_moved != MV_NO ||
        h->osig_fmoved || h->osig_captured || cap_any(os, h))
        return false;
    for (uint32_t i = 0; i < os->n_live; i++)
        if (os->live[i] == h) {
            if (g_trace && g_final && !os->dry)
                fprintf(stderr, "osig: held-live '%s' by '%s'\n", b->name ? b->name->name : "?",
                        h->name ? h->name->name : "?");
            return true;
        }
    return false;
}
/* The lambda locals a constructor names as arguments, before it is walked
 * (holder_cands), and the ones it moved, once its value is bound to `h`. */
static uint32_t holder_cands(Os *os, const Expr *init, Binding **out, uint32_t cap) {
    (void)os;
    while (init && init->kind == EX_ASCRIBE) init = init->as.ascribe_.inner;
    Expr **vs = NULL;
    uint32_t n = 0, w = 0;
    if (init && init->kind == EX_MAKE_STRUCT) {
        vs = init->as.make_struct_.field_values; n = init->as.make_struct_.n_fields;
    } else if (init && init->kind == EX_CALL && init->as.call_.ctor) {
        vs = init->as.call_.args; n = init->as.call_.n_args;
    }
    for (uint32_t i = 0; i < n && w < cap; i++) {
        const Expr *a = vs[i];
        while (a && a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
        if (!a || a->kind != EX_VAR) continue;
        Binding *b = a->as.var.binding;
        if (b && !b->is_global && b->type.kind == TY_FN && b->osig_role == ROLE_OWNER &&
            b->osig_moved == MV_NO && !b->is_mut && !b->is_param)
            out[w++] = b;
    }
    return w;
}
static void holder_note(Binding *h, Binding **cands, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        cands[i]->osig_holder = (h && h->osig_role == ROLE_OWNER && !h->is_mut &&
                                 cands[i]->osig_moved == MV_YES) ? h : NULL;
}

static const Binding **g_shared_warned;
static uint32_t g_n_shared_warned, g_cap_shared_warned;
static bool share_fn(Os *os, const Binding *cb, Span sp) {
    Binding *b = (Binding *)cb;
    if (!b || b == &g_groot || b->is_global || b->osig_role != ROLE_OWNER) return false;
    /* (a `^fat` parameter arrives as a box handle, with the header the mark
     * rewrites; a `{code, data}` pair's data word can be a bare code
     * pointer, which has none) */
    bool fat_param = b->is_param && b->is_fat && !b->is_poly_fn;
    if (b->type.kind != TY_FN || b->type.as.fn.cfnptr || b->is_poly_fn) return false;
    if (!fat_param && !b->type.as.fn.boxed) return false;
    /* (the mark is written once -- after the binding, or where the function
     * starts (osig_pin_params) -- and a `^mut` name can hold a second lambda
     * later, which nothing would mark) */
    if (b->is_mut) return false;
    if (!fat_param && (b->is_param || !b->osig_let_bound)) return false;
    b->osig_shared = true;
    /* (a counted name that reaches one of this function's callers is in a
     * shape the count does not cover -- a view of it outlives a move, a
     * path joins one that moved it: marked instead, as before the count) */
    if (b->osig_counted) {
        b->osig_counted = false;
        if (g_trace) fprintf(stderr, "osig: uncount '%s' (line %u)\n", b->name ? b->name->name : "?", (unsigned)sp.line);
    }
    if (!g_final || os->dry || diag_file_is_stdlib(sp.file_id)) return true;
    for (uint32_t i = 0; i < g_n_shared_warned; i++) if (g_shared_warned[i] == b) return true;
    if (g_n_shared_warned == g_cap_shared_warned) {
        g_cap_shared_warned = g_cap_shared_warned ? g_cap_shared_warned * 2 : 16;
        g_shared_warned = (const Binding **)realloc(g_shared_warned,
                                                    g_cap_shared_warned * sizeof *g_shared_warned);
    }
    g_shared_warned[g_n_shared_warned++] = b;
    const char *nm = b->name ? b->name->name : "?";
    diag_emit_with_code(DIAG_WARNING, sp, TUR_W0726_LAMBDA_SHARED_KEPT,
                        "'%s' is used after it was handed to something that keeps it: the "
                        "function value has two holders that cannot be counted here, so it is "
                        "never freed and what it captured leaks (said once per name; `tur "
                        "explain TUR-W0726`)", nm);
    return true;
}
/* `(do (tur_osig_closure_pin b) 0)`, or NULL. */
static Expr *mk_pin(Os *os, Binding *b, Span sp) {
    Elab *e = os->e;
    Binding *tn = mk_local(e, "d", b->type, sp);
    scope_add(e->scope, tn);
    Expr *pin = osig_build_closure_pin(e, tn, sp);
    Expr *zero = pin ? osig_build_zero(e, sp) : NULL;
    if (!pin || !zero) return NULL;
    osig_retarget(pin, tn, b);
    Expr *items[2] = { pin, zero };
    return mk_do(e, items, 2, zero->type, sp);
}

static void view_check(Os *os, const Binding *b, Span sp, const Type *ty) {
    Binding *r = b->osig_root;
    if (!r || b->osig_param_idx) return;
    if (r->osig_role == ROLE_OWNER && r->osig_moved != MV_NO && share_fn(os, r, sp))
        return;
    if (r->osig_role == ROLE_OWNER && r->osig_moved != MV_NO)
        refuse(os, sp, "a view is used after its owner was moved", r, ty);
    else if (b->osig_vgen != r->osig_gen)
        refuse(os, sp, r == &g_groot
                   ? "a view of a global is used after a global may have been assigned"
                   : "a view is used after its owner was assigned or a part of it was moved",
               r == &g_groot ? NULL : r, ty);
    else if (r->osig_role == ROLE_OWNER &&
             ((b->osig_vfield >= 1 && b->osig_vfield <= 31)
                  ? (r->osig_fmoved & (1u << (b->osig_vfield - 1)))   /* its own field went */
                  : (r->osig_fmoved & ~b->osig_vfm)))                 /* some field went since */
        refuse(os, sp, "a view is used after a part of its owner was moved out", r, ty);
    else if (b->osig_deep && b->osig_vpgen != r->osig_pgen)
        refuse(os, sp, "a view of a part is used after its container was changed", r, ty);
}

static bool g_link_walk;   /* the variable walked next is a linked argument (OPLink) */
static bool g_head_walk;   /* the variable being walked is a call's head, or a let gives it a second name */
static Binding *g_let_target;   /* the name the lambda being walked is bound to */
static bool leaf_result_held(Os *os, const Binding *fb, const Type *ft);
/* (hole 35) A lambda whose body is C: through its type its result is a new
 * value, nobody here can read the body, and a lambda has no place to say
 * whose its value is.  (FnDef.return_type can be a bare kind: the
 * expression's type is whole.) */
static void c_lambda_check(Os *os, const Expr *x, const FnDef *fd) {
    if (!fd || !fd->body || fd->body->kind != EX_INLINE_C) return;
    if (diag_file_is_stdlib(fd->body->span.file_id)) return;
    const Type *rt = x->type.kind == TY_FN ? x->type.as.fn.result_full_type : NULL;
    if (!rt) rt = &fd->return_type;
    if (rt->kind == TY_TYVAR || !tracked(os, rt)) return;
    refuse(os, fd->body->span, "a lambda written in C returns a value that has an owner", NULL, rt);
}
static OVal walk_var(Os *os, Expr **slot, SCtx ctx) {
    Expr *x = *slot;
    loop_val(x->as.var.binding);
    Binding *b = loop_fn(x->as.var.binding);
    if (!b) return OV_NONE;
    if (os->n_vcaps && !b->is_global) vcap_check(os, b, x->span);
    /* (hole 35) Through a function type a result is a new value.  C outside
     * the library that does not say so may hand back a value it still
     * holds.  (A lambda that captures nothing is a global function by
     * here; it has no place to say whose its value is.) */
    if (b->is_global && b->source_fn_def && x->type.kind == TY_FN && leaf_result_held(os, b, &x->type)) {
        bool lam = b->name && strncmp(b->name->name, "__fn_", 5) == 0;
        refuse(os, x->span,
               lam ? "a lambda written in C returns a value that has an owner"
                   : "a function written in C that does not say its value is new is used as a value",
               lam ? NULL : b, NULL);
    }
    if (b->is_global && b->source_fn_def && !b->body_is_inline_c && b->source_fn_def->body) {
        /* a named function used as a value */
        OsFn *f = fn_register(b->source_fn_def, false);
        if (f && !f->addr_taken) { f->addr_taken = true; g_changed = true; }
        if (f && !g_link_walk && !f->unlinked) { f->unlinked = true; g_changed = true; }
        g_link_walk = false;
        /* (its instantiations are no longer all seen) */
        if (f && f->tv_plain && !f->opaque) {
            opq_note(f, "it is generic and used as a value, so not every type it is called at is seen", NULL, 0);
            f->opaque = true;
            g_changed = true;
        }
        /* (it captures nothing: there is nothing to free, and any number
         * of places may hold it) */
        if (!tracked(os, &x->type)) return OV_NONE;
        OVal st = { OM_BOT, NULL, false, NULL, 0, false, true, NULL };
        if (ctx == SX_RET) os->ret_null = true;
        return st;
    }
    if (b->is_global && b->source_fn_def && x->type.kind == TY_FN) {
        /* (a library or C function by name: the same) */
        OVal st = { OM_BOT, NULL, false, NULL, 0, false, true, NULL };
        if (ctx == SX_RET) os->ret_null = true;
        return st;
    }
    /* (a function-typed parameter read as its {code, data} pair is typed a
     * plain word at the read: it is still the parameter) */
    if (!tracked(os, &x->type) && !fn_bind(b)) return OV_NONE;
    /* (a local holding a fresh value of a type only a container's glue
     * frees: nobody's here, as the value was -- glue_only) */
    if (b->osig_role == ROLE_NONE && !b->osig_param_idx && !b->is_global && glue_only(os, &b->type))
        return OV_NONE;
    OVal v = { OM_VIEW, NULL, false, NULL, 0, false, false, NULL };
    if (b->osig_role == ROLE_BOT) {
        v.k = OM_BOT;
        v.nul = b->osig_deep;   /* (a BOT binding's `deep` says it holds a null) */
        if (v.nul && ctx == SX_RET) os->ret_null = true;
        return v;
    }
    /* (a lambda read as a plain value anywhere but a call's head or an
     * argument: this pass does not say its scope frees it) */
    if (fn_bind(b) && ctx == SX_USE && !g_head_walk) b->osig_plain = true;
    /* (the count covers a call's head, a second name, an argument, a store
     * and the name leaving as a value of function type.  Read any other
     * way -- as a plain value, as the value of a function whose type the
     * pass does not track, handed to code it has not read -- the name is
     * marked instead, as it was before the count: its release at the end
     * of the scope would end the lambda under whoever read it) */
    if (b->osig_counted && !g_head_walk && ctx != SX_ARG && ctx != SX_STORE && ctx != SX_RET)
        uncount(os, b, x->span);
    if (b->osig_role == ROLE_OWNER) {
        if (b->osig_moved != MV_NO) {
            if (g_call_head && ctx == SX_USE && held_live(os, b)) {
                /* (called by its own name while the local that took it
                 * still holds it: held_live) */
            }
            else if (!share_fn(os, b, x->span)) {
                /* (why this function owns the parameter is not written
                 * anywhere: a self tail call hands it a new value) */
                bool tail_p = false;
                for (uint32_t pi = 0; os->cur && pi < os->cur->fd->n_params && pi < 32; pi++)
                    if (os->cur->fd->params[pi] == b)
                        tail_p = (os->cur->tail_owned & (1u << pi)) &&
                                 !(os->cur->fd->binding &&
                                   (os->cur->fd->binding->own_param_mask & (1u << pi)));
                if (tail_p)
                    refuse(os, x->span, "a parameter a self tail call replaces with a new value is used "
                                        "after it was handed on", b, &x->type);
                else
                    refuse(os, x->span, "used after it was moved", b, &x->type);
            }
        }
        else if (b->osig_fmoved)
            refuse(os, x->span, "used whole after a field was moved out of it", b, &x->type);
        v.root = b;
        v.whole = true;
    } else if (b->osig_role == ROLE_VIEW) {
        Binding *r = b->osig_root;
        view_check(os, b, x->span, &x->type);
        if (b->osig_param_idx) { v.root = b; v.whole = true; }
        else {
            v.root = r; v.whole = b->osig_whole; v.deep = b->osig_deep; v.field = r ? b->osig_vfield : 0;
            v.g = b->osig_gsrc;
        }
    } else if (b->is_global) {
        if (b->type.kind != TY_FN && tracked(os, &b->type)) os->g_reads = true;
        v.root = &g_groot;
        v.g = b;
    }
    return finish(os, slot, v, ctx);
}

/* A typeclass method call whose instance is not known here (the receiver is
 * a constrained type variable): it goes through a dictionary.  One whose
 * receiver is a concrete type names the instance's method, like any call. */
static bool dyn_dict(const Expr *c) {
    if (!c->as.call_.dict_arg) return false;
    const Binding *fb = loop_fn(c->as.call_.fn_binding);
    return !call_dispatch_is_static(c) || !fb || !fb->is_global || !fn_has_body(fb);
}

/* A library predicate written in C and declared to do nothing (`#fx{}`, value
 * `bool`): `map-eq-raw?`, `vec-eq?`, `set-eq?`.  Its parameters are plain
 * words (`m1 : int`), which says nothing about who keeps them -- but a
 * function with no effect whose value is a truth value has nowhere to keep
 * one.  (Only `bool`: `grid-set!` and the `-free` leaves are declared `#fx{}`
 * too, and a word-valued one may hand the argument back inside its value, as
 * the HAMT setters do.) */
static bool leaf_predicate(const Expr *c) {
    const Binding *fb = loop_fn(c->as.call_.fn_binding);
    if (dyn_dict(c) || c->as.call_.fn_expr || !fb || !fb->is_global || fb->closure_fn_binding) return false;
    if (!fb->is_from_stdlib || fn_has_body(fb) || !fb->source_fn_def || !fb->source_fn_def->body) return false;
    if (!fb->body_is_inline_c && fb->source_fn_def->body->kind != EX_INLINE_C) return false;
    if (fb->type.kind != TY_FN || fb->type.as.fn.result_kind != TY_BOOL || c->type.kind != TY_BOOL) return false;
    return fb->type.as.fn.effect_row && effect_row_is_empty(fb->type.as.fn.effect_row);
}

/* One hop (item 4 of the spike plan, first slice).  A named function handed
 * straight to a parameter its callee does nothing with but call: a call
 * through that parameter is not a call of an unknown function -- what it
 * can reach is exactly the functions the callee's callers hand it.  When
 * they agree on what they do with an argument (all take it over, all may
 * keep it, all only read it), the call hands it over that way, and a
 * function used as a value that consumes or may keep a parameter is not
 * refused for it.  Anything else that reaches the parameter (a lambda, a
 * local, a parameter passed on) reads its arguments: the function-value
 * convention.  Any doubt about a link (the callee is itself used as a
 * value, a call through the parameter cannot use the summary) refuses as
 * before. */
typedef struct { const FnDef *F; uint32_t p; bool lender, bad; uint32_t n, cap; OsFn **r; } OPLink;
static OPLink *g_pl;
static uint32_t g_n_pl, g_cap_pl;
static bool erased_fn_param(const Expr *c, uint32_t i);

static bool g_cs_null;   /* callee_summary: the callee's value can be a null */
static uint32_t g_cs_given;   /* ... and these arguments it may keep (they are given up) */
static const Binding *g_pco_b;
static bool g_pco_fault;
static const FnDef *g_pco_F;   /* ... the function it is a parameter of */
static uint32_t g_pco_p;       /* ... and its position */
static bool g_pco_lam;         /* visiting a lambda that captures it */
/* Is `a` (argument `i` of the call `c`) the parameter handed straight back
 * to the function it belongs to, at its own position (`(cata alg c)` in
 * `cata`)?  What reaches it there is what reaches it here. */
static bool pco_self_fwd(const Expr *c, uint32_t i, const Expr *a) {
    for (int d = 0; a && d < 8; d++) {
        if (a->kind == EX_POLY_WRAP) a = a->as.poly_wrap_.inner;
        else if (a->kind == EX_POLY_TO_FAT) a = a->as.poly_to_fat_.inner;
        else if (a->kind == EX_FN_TO_FAT) a = a->as.fn_to_fat_.inner;
        else break;
    }
    if (!a || a->kind != EX_VAR || a->as.var.binding != g_pco_b || !g_pco_F || i != g_pco_p) return false;
    const Binding *fb = c->as.call_.fn_binding;
    return !c->as.call_.fn_expr && !c->as.call_.ctor && fb && fb->is_global && !fb->closure_fn_binding &&
           c->as.call_.n_args == g_pco_F->n_params && fb->source_fn_def == g_pco_F;
}
static bool pco_visit(const Expr *x, void *ud) {
    if (!x || g_pco_fault) return false;
    if (x->kind == EX_VAR && x->as.var.binding == g_pco_b) { g_pco_fault = true; return false; }
    if (x->kind == EX_SET && x->as.set_.target == g_pco_b) { g_pco_fault = true; return false; }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure) {
        const struct Closure *cl = x->as.closure_.closure;
        for (uint32_t i = 0; i < cl->n_captures; i++)
            if (cl->captures[i] == g_pco_b) {
                /* (a lambda may hand it back to this function, and do
                 * nothing else with it: no call through it -- the lambda
                 * may run after this call is over -- and no other use) */
                if (g_pco_lam || !cl->fn || !cl->fn->body) { g_pco_fault = true; return false; }
                g_pco_lam = true;
                pco_visit(cl->fn->body, ud);
                g_pco_lam = false;
                return false;
            }
    }
    if (x->kind == EX_CALL && !x->as.call_.ctor) {
        const Expr *h = x->as.call_.fn_expr;
        if ((!h && x->as.call_.fn_binding == g_pco_b) ||
            (h && h->kind == EX_VAR && h->as.var.binding == g_pco_b)) {
            if (g_pco_lam) { g_pco_fault = true; return false; }
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) pco_visit(x->as.call_.args[i], ud);
            return false;
        }
        bool fwd = false;
        for (uint32_t i = 0; i < x->as.call_.n_args; i++)
            if (pco_self_fwd(x, i, x->as.call_.args[i])) fwd = true;
        if (fwd) {
            if (h) pco_visit(h, ud);
            for (uint32_t i = 0; i < x->as.call_.n_args; i++)
                if (!pco_self_fwd(x, i, x->as.call_.args[i])) pco_visit(x->as.call_.args[i], ud);
            return false;
        }
    }
    cps_visit_children(x, pco_visit, ud);
    return false;
}
/* Does an expression mention g_pco_b at all (a variable, a call head, a
 * capture)?  Sets g_pco_fault. */
static bool uses_visit(const Expr *x, void *ud) {
    if (!x || g_pco_fault) return false;
    if ((x->kind == EX_VAR && x->as.var.binding == g_pco_b) ||
        (x->kind == EX_SET && x->as.set_.target == g_pco_b) ||
        (x->kind == EX_CALL && !x->as.call_.fn_expr && x->as.call_.fn_binding == g_pco_b)) {
        g_pco_fault = true;
        return false;
    }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure) {
        const struct Closure *cl = x->as.closure_.closure;
        for (uint32_t i = 0; i < cl->n_captures; i++)
            if (cl->captures[i] == g_pco_b) { g_pco_fault = true; return false; }
    }
    cps_visit_children(x, uses_visit, ud);
    return false;
}
/* Is parameter `p` of `F` a function its body only ever calls? */
static bool param_call_only(const FnDef *F, uint32_t p) {
    if (!F || !F->body || F->is_variadic || p >= F->n_params || !F->params[p] || !fn_bind(F->params[p]))
        return false;
    g_pco_b = F->params[p];
    g_pco_fault = false;
    g_pco_F = F;
    g_pco_p = p;
    g_pco_lam = false;
    pco_visit(F->body, NULL);
    g_pco_F = NULL;
    return !g_pco_fault;
}
static OPLink *plink(const FnDef *F, uint32_t p, bool make) {
    for (uint32_t i = 0; i < g_n_pl; i++) if (g_pl[i].F == F && g_pl[i].p == p) return &g_pl[i];
    if (!make) return NULL;
    if (g_n_pl == g_cap_pl) {
        g_cap_pl = g_cap_pl ? g_cap_pl * 2 : 16;
        g_pl = (OPLink *)realloc(g_pl, g_cap_pl * sizeof *g_pl);
    }
    g_pl[g_n_pl] = (OPLink){ F, p, false, false, 0, 0, NULL };
    g_changed = true;
    return &g_pl[g_n_pl++];
}
static void plink_add(OPLink *l, OsFn *r) {
    for (uint32_t i = 0; i < l->n; i++) if (l->r[i] == r) return;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 4;
        l->r = (OsFn **)realloc(l->r, l->cap * sizeof *l->r);
    }
    l->r[l->n++] = r;
    g_changed = true;
}
static void plink_reset(void) {
    for (uint32_t i = 0; i < g_n_pl; i++) free(g_pl[i].r);
    g_n_pl = 0;
}
/* The callee a call names directly, when a link can go through it: a
 * function with a body, not itself used as a value or reached through a
 * dictionary. */
static OsFn *plink_callee(const Expr *c) {
    const Binding *fb = c->as.call_.fn_binding;
    if (dyn_dict(c) || c->as.call_.fn_expr || c->as.call_.ctor || !fb || !fb->is_global ||
        fb->closure_fn_binding || loop_fn(fb) != fb || !fn_has_body(fb))
        return NULL;
    return fn_find(fb->source_fn_def);
}
static bool plink_host_ok(const OsFn *F) {
    return F && !F->opaque && !F->addr_taken && !F->is_closure && !F->is_method;
}
/* Note what argument `i` of the direct call `c` hands to its callee's
 * parameter; true when it is a named function the link covers. */
static bool plink_note(const Expr *c, uint32_t i) {
    OsFn *F = plink_callee(c);
    if (!F || !param_call_only(F->fd, i)) return false;
    OPLink *l = plink(F->fd, i, true);
    const Expr *a = c->as.call_.args[i];
    /* (the parameter handed back to its own function: param_call_only
     * allowed it, and it adds nothing to what reaches it) */
    g_pco_b = F->fd->params[i];
    g_pco_F = F->fd;
    g_pco_p = i;
    bool self = pco_self_fwd(c, i, a);
    g_pco_F = NULL;
    if (self) return true;
    for (int d = 0; a && d < 8; d++) {
        if (a->kind == EX_POLY_WRAP) a = a->as.poly_wrap_.inner;
        else if (a->kind == EX_POLY_TO_FAT) a = a->as.poly_to_fat_.inner;
        else if (a->kind == EX_FN_TO_FAT) a = a->as.fn_to_fat_.inner;
        else break;
    }
    const Binding *b = (a && a->kind == EX_VAR) ? a->as.var.binding : NULL;
    if (b && b->is_global && fn_has_body(b) && !b->closure_fn_binding) {
        OsFn *r = fn_register(b->source_fn_def, false);
        if (r) { plink_add(l, r); return true; }
    }
    if (!l->lender) { l->lender = true; g_changed = true; }
    return false;
}
/* The summary of a call through a parameter of the function being walked
 * that its callers link (OPLink): what the functions that reach it do with
 * each argument, when they agree. */
static bool plink_summary(Os *os, const Expr *c, uint32_t *consumed) {
    const Binding *hb = c->as.call_.fn_expr
        ? (c->as.call_.fn_expr->kind == EX_VAR ? c->as.call_.fn_expr->as.var.binding : NULL)
        : c->as.call_.fn_binding;
    if (!hb || !os->cur || !os->cur->fd || c->as.call_.ctor) return false;
    const FnDef *fd = os->cur->fd;
    uint32_t p = 0;
    while (p < fd->n_params && fd->params[p] != hb) p++;
    if (p == fd->n_params) return false;
    OPLink *l = plink(fd, p, false);
    if (!l || !l->n) return false;
    uint32_t na = c->as.call_.n_args;
    bool ok = plink_host_ok(os->cur) && na <= 32 && param_call_only(fd, p);
    for (uint32_t i = 0; ok && i < na; i++)
        if (c->as.call_.args[i] && fnish(c->as.call_.args[i]) && erased_fn_param(c, i)) ok = false;
    if (!ok) {
        /* (the call reads its arguments: a function linked here that
         * takes one over must be refused) */
        if (!l->bad) { l->bad = true; g_changed = true; }
        return false;
    }
    uint32_t cons = 0, kept = 0;
    for (uint32_t j = 0; j < na; j++) {
        int mode = l->lender ? 0 : -1;   /* 0 reads, 1 may keep, 2 takes over */
        bool clash = false;
        for (uint32_t k = 0; k < l->n; k++) {
            OsFn *r = l->r[k];
            int m = 0;
            if (!r->opaque) {
                /* (arguments and parameters line up from the right: a call
                 * through a constrained rank-2 parameter passes the
                 * dictionaries first, which the function's own parameters
                 * do not list, and a dictionary-passing clone lists them) */
                int64_t at = (int64_t)j + (int64_t)r->fd->n_params - (int64_t)na;
                const Expr *aj = c->as.call_.args[j];
                if (r->fd->is_variadic || at >= 32) m = 3;
                else if (at < 0) m = (aj && (tracked(os, &aj->type) || fnish(aj))) ? 3 : 0;
                else m = (r->consumed & (1u << at)) ? 2 : (r->pinned & (1u << at)) ? 1 : 0;
            }
            if (mode < 0) mode = m;
            else if (mode != m) clash = true;
        }
        if (clash || mode == 3) {
            for (uint32_t k = 0; k < l->n; k++)
                if (!l->r[k]->link_bad) { l->r[k]->link_bad = true; g_changed = true; }
            mode = 0;
        }
        if (mode == 2) cons |= 1u << j;
        else if (mode == 1) kept |= 1u << j;
    }
    *consumed = cons;
    g_cs_given = kept;
    if (g_trace && g_final)
        fprintf(stderr, "osig: linked-call %s param %u: takes=%x keeps=%x (%u fns%s)\n",
                fn_name(fd->binding), p, cons, kept, l->n, l->lender ? ", and a lender" : "");
    return true;
}
/* Is every value use of `f` a link that holds? */
static bool plink_holds(const OsFn *f) {
    if (f->unlinked || f->link_bad) return false;
    bool any = false;
    for (uint32_t i = 0; i < g_n_pl; i++) {
        const OPLink *l = &g_pl[i];
        bool in = false;
        for (uint32_t k = 0; k < l->n; k++) if (l->r[k] == f) in = true;
        if (!in) continue;
        any = true;
        if (l->bad || !plink_host_ok(fn_find(l->F)) || !param_call_only(l->F, l->p)) return false;
    }
    return any;
}

/* The summary of a direct callee.  False: an indirect call (a function
 * value), which has the one signature a function type has. */
/* A sum with no box of its own in which exactly one constructor carries
 * anything, and carries one thing (`(Option (Vec int))`). */
static bool option_like(Os *os, const Type *t) {
    if (!t || t->kind == TY_TYVAR || !osig_type_unboxed_sum(os->e, t)) return false;
    AdtDef *d = NULL;
    Type args[16];
    uint8_t n = 0;
    if (t->kind == TY_ADT) d = t->as.adt_.def;
    else if (!type_extract_adt_app(t, &d, args, &n)) return false;
    if (!d) return false;
    uint32_t with = 0;
    for (uint32_t c = 0; c < d->n_ctors; c++) {
        if (!d->ctors[c] || d->ctors[c]->n_fields == 0) continue;
        if (d->ctors[c]->n_fields != 1) return false;
        with++;
    }
    return with == 1;
}
/* A method call through a dictionary: every instance method of a class is
 * walked as borrowing its parameters (`keeps` in analyze_fn), so when each
 * instance of this method is one this pass summarised, the call lends its
 * arguments like any other.  Its value is owned when every instance's is;
 * otherwise it may view any argument, or a global (*ret_g). */
/* The class and method slot a dictionary call goes through. */
static bool method_entry(Os *os, const Binding *fb, const TypeClass **tc, uint32_t *midx) {
    if (!fb) return false;
    for (const TypeClassInstance *in = os->e->typeclass_env.instances; in; in = in->next)
        for (uint32_t i = 0; i < in->n_method_impls; i++)
            if (in->method_impls[i] &&
                (in->method_impls[i] == fb->source_fn_def || in->method_impls[i]->binding == fb ||
                 (in->method_impls[i]->binding && in->method_impls[i]->binding->name &&
                  in->method_impls[i]->binding->name == fb->name))) {
                *tc = in->typeclass;
                *midx = i;
                return true;
            }
    return false;
}
/* The parameters a method owns: the ones any instance writes `^own`.  (The
 * class signature is where this belongs; it does not record `^own` yet.)
 * Every instance is walked as owning them, and every call hands them over. */
static uint32_t class_own(const TypeClass *tc, uint32_t midx) {
    uint32_t m = 0;
    for (uint32_t i = 0; i < g_n_fns; i++)
        if (g_fns[i]->is_method && g_fns[i]->tc == tc && g_fns[i]->midx == midx) m |= g_fns[i]->own_decl;
    return m;
}
/* The FnDef of the instance method `fb` names, when it has a body the walk
 * reads (its binding need not point at it). */
static FnDef *method_body(Os *os, const Binding *fb) {
    if (!fb) return NULL;
    for (const TypeClassInstance *in = os->e->typeclass_env.instances; in; in = in->next)
        for (uint32_t i = 0; i < in->n_method_impls; i++) {
            FnDef *m = in->method_impls[i];
            if (!m || m->binding != fb) continue;
            if (!m->body || m->body->kind == EX_INLINE_C || fb->body_is_inline_c) return NULL;
            OsFn *f = fn_find(m);
            return f && f->is_method ? m : NULL;
        }
    return NULL;
}
/* Which global a discard is from: one (`*b`), or `*top` -- more than one,
 * or one nobody can name.  (alias_args rule 3 asks.) */
static void gd_join(Binding **b, bool *top, Binding *nb, bool ntop) {
    if (ntop || !nb || nb == &g_gnone) { *top = true; return; }
    if (!*b) *b = nb;
    else if (*b != nb) *top = true;
}
static void gdisc_note(Os *os, Binding *g) {
    os->g_disc = true;
    gd_join(&os->g_disc_b, &os->g_disc_top, g, false);
}
/* What a function value handed to a callee may do when the callee calls it. */
typedef struct { Os *os; bool sets, reads, perf, disc; Binding *db; bool dtop; } OEff;
static void eff_fn(OEff *q, OsFn *f) {
    if (!f || f->calls_param) { q->sets = q->reads = q->perf = q->disc = q->dtop = true; return; }
    q->disc |= f->g_disc;
    if (f->g_disc) gd_join(&q->db, &q->dtop, f->g_disc_b, f->g_disc_top);
    q->sets |= f->g_sets;
    q->reads |= f->g_reads;
    q->perf |= f->performs;
}
static bool eff_visit(const Expr *x, void *ud) {
    OEff *q = (OEff *)ud;
    if (!x) return false;
    if (x->kind == EX_CLOSURE) {
        eff_fn(q, (x->as.closure_.closure && x->as.closure_.closure->fn)
                      ? fn_register(x->as.closure_.closure->fn, true) : NULL);
        return false;
    }
    if (x->kind == EX_FN || x->kind == EX_FN_DEF) {
        eff_fn(q, x->as.fn_.fn ? fn_register(x->as.fn_.fn, x->as.fn_.fn->closure != NULL) : NULL);
        return false;
    }
    if (x->kind == EX_VAR) {
        const Binding *b = x->as.var.binding;
        if (b && b->is_global && fn_has_body(b)) eff_fn(q, fn_register(b->source_fn_def, false));
        else if (b && b->is_global && b->source_fn_def) { /* a leaf: touches no global */ }
        else if (b && fn_bind(b) && cur_param(q->os, b)) q->os->calls_param = true;
        else if (x->type.kind == TY_FN) {
            q->sets |= g_unk_sets; q->reads |= g_unk_reads; q->perf |= g_unk_performs;
            q->disc |= g_unk_disc;
            q->dtop |= g_unk_disc;
        }
        return false;
    }
    if (x->kind == EX_CALL) {
        q->sets |= g_unk_sets; q->reads |= g_unk_reads; q->perf |= g_unk_performs;
        q->disc |= g_unk_disc;
        q->dtop |= g_unk_disc;
        return false;
    }
    cps_visit_children(x, eff_visit, ud);
    return false;
}
static bool g_dj_reads;   /* dict_join: some instance may read a tracked global */
static bool tv_word_kind(TypeKind k);
static bool holds_closure_erased(const Type *t);
/* A function whose result this pass does not follow: its summary notes
 * nothing about the value, whatever the value is.  Read off the types, so
 * the answer is the same in every round. */
/* An instance method written with no annotations has no result type of
 * its own; the class's declaration says what its callers get.  Where that
 * is a ground type this pass follows, the method's value is followed as
 * that type (TUR_OSIG_NO_METHOD_DECL_RET). */
static bool method_ret_tracked(Os *os, const OsFn *f) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_METHOD_DECL_RET") != NULL;
    if (off || !f || !f->is_method || !f->tc || f->midx >= f->tc->n_methods) return false;
    const Type *t = &f->tc->methods[f->midx].return_type;
    return elab_type_is_ground(t) && tracked(os, t);
}
static bool fn_ret_unfollowed(Os *os, const FnDef *fd) {
    if (!fd || !fd->body) return false;
    if (method_ret_tracked(os, fn_find((FnDef *)fd))) return false;
    return !tracked(os, &fd->return_type) && !tracked(os, &fd->body->type);
}
/* Can a value of the type be, or hold, a function value?  Not a number or a
 * string, and not a struct or sum with every field known and none a
 * function. */
static bool ty_can_hold_fn(const Type *t) {
    if (!t || tv_word_kind(t->kind) || t->kind == TY_CSTR) return false;
    if ((t->kind == TY_ADT || t->kind == TY_STRUCT) && elab_type_is_ground(t) && !holds_closure_erased(t))
        return false;
    return true;
}
static bool g_dj_blind;   /* an instance's result was never noted and may be an argument */
static bool g_cs_blind;   /* ... of the call callee_summary was last asked about */
static bool dict_join(Os *os, const Expr *c, uint8_t *ret, uint32_t *ret_params, bool *ret_g) {
    const Binding *fb = loop_fn(c->as.call_.fn_binding);   /* a representative instance's method */
#define DJ_NO(why) do { if (g_trace && g_final) fprintf(stderr, "osig: dict-opaque %s: %s\n", fb && fb->name ? fb->name->name : "?", why); return false; } while (0)
    if (!fb) DJ_NO("no representative");
    const TypeClass *tc = NULL;
    uint32_t midx = 0;
    if (!method_entry(os, fb, &tc, &midx)) DJ_NO("representative is no instance method");
    bool all_owned = true, any_g = false;
    g_dj_reads = false;
    g_dj_blind = false;
    /* A call the compiler resolved to one instance (`(.eq? a b)` on two
     * vectors) runs that instance and no other: only its summary counts.
     * (`fb` is that instance's method; a call through a dictionary value
     * names a representative, and joins them all.) */
    const FnDef *only = NULL;
    bool j_precise = true, j_owned = false, j_view = false;
    uint32_t j_params = 0;
    int j_ret = -1;
    if (call_dispatch_is_static(c))
        for (const TypeClassInstance *in = os->e->typeclass_env.instances; in && !only; in = in->next)
            if (in->typeclass == tc && midx < in->n_method_impls && in->method_impls[midx] &&
                (in->method_impls[midx]->binding == fb ||
                 (in->method_impls[midx]->binding && in->method_impls[midx]->binding->name &&
                  in->method_impls[midx]->binding->name == fb->name)))
                only = in->method_impls[midx];
    for (const TypeClassInstance *in = os->e->typeclass_env.instances; in; in = in->next) {
        if (in->typeclass != tc) continue;
        if (only && (midx >= in->n_method_impls || in->method_impls[midx] != only)) continue;
        if (midx >= in->n_method_impls || !in->method_impls[midx]) DJ_NO("an instance has no body for it");
        FnDef *m = in->method_impls[midx];
        OsFn *f = fn_find(m);
        if (!f) DJ_NO("an instance method was not scanned");
        if (!f->is_method) DJ_NO("an instance method is not marked as one");
        if (f->opaque) DJ_NO("an instance method is opaque");
        if (!m->body || m->body->kind == EX_INLINE_C || (m->binding && m->binding->body_is_inline_c)) {
            /* a leaf: keeps nothing; its value may view an argument */
            all_owned = false;
            j_precise = false;
            continue;
        }
        if (f->g_sets || f->g_disc || f->performs || f->inval) DJ_NO("an instance method has effects");
        if (f->calls_param) {
            /* (an instance that calls a function it is handed does what
             * that function does: as for a direct callee, read off the
             * function arguments of this call) */
            OEff q = { os, false, false, false, false, NULL, false };
            for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
                const Expr *a = c->as.call_.args[i];
                if (a && fnish(a)) eff_visit(a, &q);
            }
            if (q.sets || q.disc || q.perf) DJ_NO("a function an instance method calls has effects");
            g_dj_reads = g_dj_reads || q.reads;
        }
        if (f->ret == R_BOT && f->tr_ret && !f->ret_null && g_final) DJ_NO("an instance method's value was never seen");
        if (f->ret != R_OWNED && f->ret != R_BOT) all_owned = false;
        /* (a method whose own result type this pass does not follow, and
         * that is more than a number: `(arr [f] f)` of `Arrow [(->)]` is an
         * erased carrier there and a lambda at the call.  Nothing was noted,
         * which is not "it makes a new value": its value may be a function
         * it was handed, and the call site must not free that one
         * (g_cs_blind).  Calling the result a view of every argument was
         * right and refused thirteen fixtures that hand such a method data.
         * Step 8, eighteenth part; TUR_OSIG_NO_BLIND_RESULT) */
        if (fn_ret_unfollowed(os, m) && ty_can_hold_fn(&m->body->type))
            g_dj_blind = true;
        any_g = any_g || f->ret_g;
        g_dj_reads = g_dj_reads || f->g_reads;
        /* (the precise join: off for a leaf, above, and for an instance
         * whose value is not followed) */
        if (!method_ret_tracked(os, f) || fn_ret_unfollowed(os, m)) j_precise = false;
        else if (f->ret == R_OWNED || f->ret == R_BOT) j_owned = true;
        else {
            uint32_t rp = f->ret_params >> call_off(c);
            if (f->ret == R_MIXED) j_owned = true;
            if (!j_view) j_ret = f->ret;
            else if (j_ret != f->ret || j_params != rp) j_ret = R_VIEW;
            j_view = true;
            j_params |= rp;
        }
    }
    *ret = all_owned ? R_OWNED : R_VIEW;
    *ret_params = all_owned ? 0 : ~0u;
    *ret_g = any_g;
    /* Every instance's value is one this pass follows: the join of their
     * own summaries, as for a function called by name -- which parameters
     * the value may view, and not "any of them".  `(tagf [w f] f)`, the
     * only instance, then hands its second argument back like `(defn idf
     * [w f] f)` does, and the argument goes where the call's value goes:
     * it is not given up (probes n662 to n665 leaked that way, with
     * nothing said).  Step 8, twenty-first part;
     * TUR_OSIG_NO_METHOD_DECL_RET */
    if (g_trace && g_final)
        fprintf(stderr, "osig: dict-join %s precise=%d owned=%d view=%d params=%x ret0=%d\n",
                fb->name ? fb->name->name : "?", (int)j_precise, (int)j_owned, (int)j_view, (unsigned)j_params,
                j_ret);
    if (j_precise && j_view && !all_owned) {
        *ret = j_owned ? R_MIXED : (j_ret == R_PARAM ? R_PARAM : R_VIEW);
        *ret_params = j_params;
        if (*ret == R_PARAM && !*ret_params) *ret = R_VIEW;
    }
    return true;
}
static uint32_t g_cs_field;   /* ... and is exactly this part of the parameter it views */
/* Does the concrete type `at` give each type variable of `pt` a plain type
 * (a bare machine word: `tv_word_kind`)?  A type variable of the caller's own
 * counts when the caller is, or can be, checked with plain type variables
 * too.  A shape that cannot be matched answers no. */
/* A type a type variable may stand for and still be plain: a bare machine
 * word.  Not `!tracked`: a string or a struct owns nothing as a local, but a
 * container's drop frees its string elements, so a generic body that copies
 * an element between containers would give the string two owners. */
static bool tv_word_kind(TypeKind k) {
    switch (k) {
        case TY_NIL: case TY_BOOL: case TY_INT: case TY_FLOAT:
        case TY_INT8: case TY_INT16: case TY_INT32: case TY_INT64:
        case TY_UINT8: case TY_UINT16: case TY_UINT32: case TY_UINT64:
        case TY_FLOAT32: case TY_FLOAT64:
            return true;
        default:
            return false;
    }
}
static bool tv_bind_plain(Os *os, const Type *pt, const Type *at, int depth) {
    if (!pt || elab_type_is_ground(pt)) return true;
    if (!at || depth > 16) return false;
    while (at->kind == TY_TYVAR || pt->kind == TY_TYVAR) {
        if (pt->kind != TY_TYVAR) return false;
        if (at->kind == TY_TYVAR) {
            if (os->cur && fn_tv_plain(os->cur)) return true;
            return tv_make_plain(os);
        }
        return tv_word_kind(at->kind);
    }
    if (pt->kind == TY_APP && at->kind == TY_APP)
        return tv_bind_plain(os, pt->as.app.fn, at->as.app.fn, depth + 1) &&
               tv_bind_plain(os, pt->as.app.arg, at->as.app.arg, depth + 1);
    return false;
}
static bool tv_call_plain(Os *os, const Expr *c, const FnDef *fd) {
    if (!fd || c->as.call_.n_args != fd->n_params || fd->is_variadic) return false;
    for (uint32_t i = 0; i < fd->n_params; i++) {
        const Expr *a = c->as.call_.args[i];
        if (!fd->params[i] || !a) return false;
        if (elab_type_is_ground(&fd->params[i]->type)) continue;
        /* (every layer of a cast on the way in: a plain word outside may
         * carry a value that owns something inside) */
        for (const Expr *x = a;; x = x->as.ascribe_.inner) {
            if (!tv_bind_plain(os, &fd->params[i]->type, &x->type, 0)) return false;
            if (x->kind != EX_ASCRIBE || !x->as.ascribe_.inner) break;
        }
    }
    return tv_bind_plain(os, &fd->return_type, &c->type, 0);
}
/* A function written in C outside the library: nobody here has read it,
 * and no table names it. */
static bool user_leaf(const Binding *fb) {
    const FnDef *lf = fb ? fb->source_fn_def : NULL;
    if (!fb || fb->is_from_stdlib || !lf || !lf->body) return false;
    if (!fb->body_is_inline_c && lf->body->kind != EX_INLINE_C) return false;
    return !diag_file_is_stdlib(lf->body->span.file_id);
}
/* ... and its value is one nothing says is new (hole 35).  `ft` is the type
 * of the expression that names it (FnDef.return_type can be a bare kind). */
static bool leaf_result_held(Os *os, const Binding *fb, const Type *ft) {
    if (!user_leaf(fb) || fb->result_decl == 1) return false;
    const FnDef *lf = fb->source_fn_def;
    const Type *rt = ft && ft->kind == TY_FN ? ft->as.fn.result_full_type : NULL;
    if (rt) return rt->kind != TY_TYVAR && tracked(os, rt);
    return tracked(os, &lf->return_type) || tracked(os, &lf->body->type);
}
/* TUR-W0732: what such a function returns holds a container, nothing here
 * frees it, and the function does not say whose it is.  Once per function, at the first call
 * the kept walk meets; a refused program gets its refusals and no word of
 * leaks (as TUR-W0731: gu_say). */
static const Binding **g_leaf_warned;
static uint32_t g_n_leaf_warned, g_cap_leaf_warned;
static void leaf_say_flush(bool refused);
typedef struct { Span at; const Binding *fb; } OLeafMsg;
static OLeafMsg *g_leaf_q;
static uint32_t g_n_leaf_q, g_cap_leaf_q;
static void warn_leaf_result(Os *os, const Binding *fb, const Expr *c) {
    if (!g_final || os->dry) return;
    for (uint32_t i = 0; i < g_n_leaf_warned; i++) if (g_leaf_warned[i] == fb) return;
    if (g_n_leaf_warned == g_cap_leaf_warned) {
        g_cap_leaf_warned = g_cap_leaf_warned ? g_cap_leaf_warned * 2 : 8;
        g_leaf_warned = (const Binding **)realloc(g_leaf_warned, g_cap_leaf_warned * sizeof *g_leaf_warned);
    }
    g_leaf_warned[g_n_leaf_warned++] = fb;
    if (g_n_leaf_q == g_cap_leaf_q) {
        g_cap_leaf_q = g_cap_leaf_q ? g_cap_leaf_q * 2 : 8;
        g_leaf_q = (OLeafMsg *)realloc(g_leaf_q, g_cap_leaf_q * sizeof *g_leaf_q);
    }
    OLeafMsg q = { c->span, fb };
    g_leaf_q[g_n_leaf_q++] = q;
}
static void leaf_say_flush(bool refused) {
    for (uint32_t i = 0; i < g_n_leaf_q && !refused; i++)
        diag_emit_with_code(DIAG_WARNING, g_leaf_q[i].at, TUR_W0732_INLINE_C_RESULT_NOT_FREED,
                            "what '%s' returns is not freed here: '%s' is written in C, which "
                            "the owned-sig pass cannot read, and does not say whose its value "
                            "is, so a new container in it leaks; write `^own` before its return "
                            "type if each call makes a new one, `^borrow` if it hands back one "
                            "it still holds (said once per function; `tur explain TUR-W0732`)",
                            fn_name(g_leaf_q[i].fb), fn_name(g_leaf_q[i].fb));
    g_n_leaf_q = 0;
    g_n_leaf_warned = 0;
}
static bool callee_summary(Os *os, const Expr *c, uint32_t *consumed, uint8_t *ret,
                           uint32_t *ret_params, bool *opaque) {
    const Binding *fb = loop_fn(c->as.call_.fn_binding);
    *consumed = 0; *ret = R_VIEW; *ret_params = 0; *opaque = false;
    g_cs_null = false;
    g_cs_field = 0;
    g_cs_given = 0;
    g_cs_blind = false;
    if (dyn_dict(c)) {
        bool rg;
        const TypeClass *tc = NULL;
        uint32_t midx = 0;
        uint32_t own = method_entry(os, fb, &tc, &midx) ? class_own(tc, midx) : 0;
        if (dict_join(os, c, ret, ret_params, &rg)) { *consumed = own; g_cs_blind = g_dj_blind; return true; }
        *ret = R_VIEW; *ret_params = 0;
        *opaque = true;   /* some instance is not summarised: nothing is known */
        *consumed = own;  /* (but what the method owns is still handed over) */
        return true;
    }
    if (plink_summary(os, c, consumed)) { *ret = R_OWNED; return true; }
    if (c->as.call_.fn_expr || !fb || !fb->is_global || fb->closure_fn_binding || gvar_fn(fb)) return false;
    const char *nm = fn_name(fb);
    *consumed = fb->own_param_mask;
    if (leaf_is_free(nm)) *consumed |= 1u;
    if (leaf_is_take(nm) || leaf_is_fresh(nm)) { *ret = R_OWNED; return true; }
    if (leaf_is_read(nm)) { *ret = R_VIEW; *ret_params = 1u; return true; }
    if (leaf_is_pass(nm)) { *ret = R_PARAM; *ret_params = 1u; return true; }
    /* (an instance method a call names directly -- `pure` chosen by the
     * type it must give -- has a binding that does not point at its FnDef) */
    FnDef *bfd = fn_has_body(fb) ? fb->source_fn_def : method_body(os, fb);
    if (bfd) {
        OsFn *f = fn_register(bfd, false);
        if (!f) return true;
        /* (a generic function checked with plain type variables, called
         * with one bound to a type that may own something -- or one this
         * cannot read off the call: its one body serves this call too, so
         * it is checked for none) */
        if (f->tv_plain && !f->opaque && !tv_call_plain(os, c, f->fd)) {
            if (g_trace)
                fprintf(stderr, "osig: opaque-because %s: a call binds a type variable to a type "
                                "that may own something (line %u)\n", fn_name(fb), (unsigned)c->span.line);
            opq_note(f, "it is generic and a call binds one of its type variables to a type that may own "
                        "something", NULL, c->span.line);
            f->opaque = true;
            g_changed = true;
        }
        /* (a value the rounds never saw produced -- behind a cast, or never
         * at all -- is nobody's) */
        if (f->opaque || (g_final && f->tr_ret && f->ret == R_BOT && !f->ret_null)) {
            *opaque = true;
            *consumed = 0;
            return true;
        }
        uint32_t off = call_off(c);
        /* (a method records no `consumed`: what it owns is its class's --
         * a call resolved to one instance hands it over too) */
        uint32_t own = f->is_method ? class_own(f->tc, f->midx) : 0;
        *consumed = (*consumed | f->consumed | own) >> off;
        g_cs_given |= (f->pinned >> off) & ~*consumed;
        /* A function value handed to a parameter that is not typed as one
         * (`^fat next : int`): the callee's summary says nothing about a
         * word, so the callee may keep it. */
        for (uint32_t i = 0; i < c->as.call_.n_args && i < 32; i++) {
            const FnDef *bf = bfd;
            const Binding *bp = (bf && i + off < bf->n_params) ? bf->params[i + off] : NULL;
            const Expr *ba = c->as.call_.args[i];
            if (!ba || !fnish(ba) || (*consumed & (1u << i))) continue;
            if (!bp || (!fn_bind(bp) && !tracked(os, &bp->type))) g_cs_given |= 1u << i;
        }
        g_cs_null = f->ret_null;
        g_cs_field = (f->ret == R_VIEW && f->ret_field != FLD_MIXED) ? f->ret_field : 0;
        *ret = f->ret;
        *ret_params = f->ret_params >> off;
        /* (an instance method a call resolved by name: its parameters and
         * result are typed by the class, erased in its body, so nothing
         * was noted about a function it hands back -- as dict_join says of
         * one reached through a dictionary.  Not any function with a result
         * the pass does not follow: a `(Future int)` or a file handle is
         * not its argument, and giving the argument up there leaked a
         * lambda a spawn had finished with -- probe n190) */
        if (f->blind || (f->is_method && fn_ret_unfollowed(os, bfd))) g_cs_blind = true;
        if (*ret == R_PARAM && !*ret_params) *ret = R_VIEW;   /* (only its environment) */
        return true;
    }
    /* Inline C may keep a function value it was not declared to borrow
     * (`^borrow`: it calls it and is done) or own: the library's too.  The
     * base compiler reads inline C the same way. */
    for (uint32_t i = 0; i < c->as.call_.n_args && i < 32; i++) {
        const FnDef *lf = fb->source_fn_def;
        const Binding *lp = (lf && i < lf->n_params) ? lf->params[i] : NULL;
        const Expr *la = c->as.call_.args[i];
        if (!la || !fnish(la) || (*consumed & (1u << i))) continue;
        if (lp && (lp->is_borrow || borrowy(&lp->type))) continue;
        if (fb->type.kind == TY_FN && i < fb->type.as.fn.arity && fb->type.as.fn.arg_flags &&
            FN_ARG_FLAG(fb->type.as.fn, i, FA_BORROW))
            continue;
        g_cs_given |= 1u << i;
    }
    /* A leaf outside the library is C nobody here has read: it may keep any
     * argument it was not declared to borrow (`^borrow`) or own (`^own`).
     * Such an argument is given up -- never freed by the caller. */
    if (!fb->is_from_stdlib) {
        const FnDef *lf = fb->source_fn_def;
        for (uint32_t i = 0; i < c->as.call_.n_args && i < 32; i++) {
            const Binding *lp = (lf && i < lf->n_params) ? lf->params[i] : NULL;
            if (lf && lf->body && diag_file_is_stdlib(lf->body->span.file_id)) break;
            if ((*consumed & (1u << i)) || (lp && (lp->is_borrow || borrowy(&lp->type)))) continue;
            g_cs_given |= 1u << i;
        }
    }
    /* An inline-C or extern leaf with no table row keeps nothing beyond its
     * `^own` parameters.  Its value: a container it is declared to return is
     * one it made (the library's convention; `map-wrap` re-types a word);
     * so is any tracked value when no argument could be what it views;
     * anything else may view any argument. */
    /* (hole 35) Not outside the library.  C nobody here has read may hand
     * back a container it still holds -- a static, a registry, one of its
     * arguments -- as itself or inside the sum or struct it returns, and
     * freeing that under its holder is a use of freed memory in a program
     * that is right without this pass (`inline-c-tur-ret-heap-result`; the
     * same with `tur_some_ptr(held)`).  Unless the function says its value
     * is new (`^own` before the return type), it is nobody's: it may view
     * any argument, and nothing in it is freed here.  (The box of an
     * `(Option T)` / `(Result T E)` is the base compiler's to free, as with
     * the flag off.)  Said once per function that says nothing (TUR-W0732);
     * `^borrow` says it holds the value, and is not warned. */
    if (user_leaf(fb) && fb->result_decl != 1 && tracked(os, &c->type)) {
        if (fb->result_decl == 0) warn_leaf_result(os, fb, c);
        *ret_params = ~0u;
        return true;
    }
    if (owned_container_type(&c->type) && !(nm && strcmp(nm, "map-wrap") == 0)) {
        *ret = R_OWNED;
        return true;
    }
    if (tracked(os, &c->type) && c->type.kind != TY_TYVAR) {
        bool any = false;
        for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
            const Expr *a = c->as.call_.args[i];
            if (a && (tracked(os, &a->type) || a->type.kind == TY_PTR_VOID || a->type.kind == TY_ANY ||
                      a->type.kind == TY_INT))
                any = true;
        }
        if (!any) { *ret = R_OWNED; return true; }
    }
    *ret_params = ~0u;
    return true;
}

/* The local an argument names outright (itself, or a field of it): handing
 * it over is not a step of its own -- the call or constructor takes it once
 * every argument is computed -- so the other arguments are walked first and
 * may still read it. */
static Binding *place_root(const Expr *x) {
    while (x) {
        if (x->kind == EX_VAR) {
            Binding *b = x->as.var.binding;
            if (b && b->osig_role == ROLE_VIEW && !b->osig_param_idx && b->osig_root != &g_caproot)
                return b->osig_root;
            return b;
        }
        if (x->kind == EX_GET_FIELD) x = x->as.get_field_.struct_expr;
        else if (x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
        else if (x->kind == EX_BYVAL_CLONE) x = x->as.byval_clone_.expr;
        else return NULL;
    }
    return NULL;
}

/* An indirect call whose head takes argument `i` as a plain word. */
static bool erased_fn_param(const Expr *c, uint32_t i) {
    const Type *ht = c->as.call_.fn_expr ? &c->as.call_.fn_expr->type
                   : c->as.call_.fn_binding ? &c->as.call_.fn_binding->type : NULL;
    if (!ht || ht->kind != TY_FN || i >= ht->as.fn.arity || !ht->as.fn.arg_kinds) return false;
    TypeKind k = (TypeKind)ht->as.fn.arg_kinds[i];
    if (k == TY_INT || k == TY_ANY) return true;
    if (k == TY_PTR_VOID)
        return !(ht->as.fn.arg_full_types && ht->as.fn.arg_full_types[i] &&
                 ht->as.fn.arg_full_types[i]->kind == TY_FN);
    return false;
}

/* May the call `c` assign or read a tracked global?  May its value view one? */
static Binding *g_ce_gb;   /* ... which (OVal.g) */
static Binding *g_ce_db;   /* the global it may discard from, when g_ce_dtop is not set */
static bool     g_ce_dtop;
static void call_effects(Os *os, const Expr *c, bool *sets, bool *reads, bool *res_g, bool *perf,
                         bool *disc) {
    *sets = *reads = *res_g = *perf = *disc = false;
    g_ce_gb = NULL;
    g_ce_db = NULL;
    g_ce_dtop = false;
    const Binding *fb = loop_fn(c->as.call_.fn_binding);
    if (c->as.call_.ctor) return;
    if (dyn_dict(c)) {
        uint8_t jr;
        uint32_t jp;
        bool jg;
        if (dict_join(os, c, &jr, &jp, &jg)) {
            /* (no instance assigns or discards from a global, or performs) */
            *reads = g_dj_reads;
            *res_g = jg;
            return;
        }
        *sets = g_unk_sets; *reads = g_unk_reads; *perf = g_unk_performs; *res_g = true;
        *disc = g_unk_disc;
        g_ce_dtop = true;
        return;
    }
    if (c->as.call_.fn_expr || !fb || !fb->is_global || fb->closure_fn_binding || gvar_fn(fb)) {
        const Binding *vb = fb;
        if (c->as.call_.fn_expr)
            vb = c->as.call_.fn_expr->kind == EX_VAR ? c->as.call_.fn_expr->as.var.binding : NULL;
        *perf = g_unk_performs;
        if (vb && fn_bind(vb) && cur_param(os, vb)) { os->calls_param = true; return; }
        *sets = g_unk_sets;
        *reads = g_unk_reads;
        *disc = g_unk_disc;
        g_ce_dtop = true;
        return;
    }
    if (!fn_has_body(fb)) return;
    OsFn *f = fn_register(fb->source_fn_def, false);
    if (!f) return;
    *sets = f->g_sets;
    *reads = f->g_reads;
    *res_g = f->ret_g || f->opaque;
    /* (unread code returns what it was handed, or something new: no global
     * it was not handed) */
    g_ce_gb = f->opaque ? &g_gnone : f->ret_gb_top ? NULL : f->ret_gb ? f->ret_gb : &g_gnone;
    *perf = f->performs;
    *disc = f->g_disc;
    if (f->g_disc) gd_join(&g_ce_db, &g_ce_dtop, f->g_disc_b, f->g_disc_top);
    if (f->calls_param) {
        OEff q = { os, false, false, false, false, NULL, false };
        for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
            const Expr *a = c->as.call_.args[i];
            if (a && fnish(a)) eff_visit(a, &q);
        }
        *sets |= q.sets;
        *reads |= q.reads;
        *perf |= q.perf;
        *disc |= q.disc;
        if (q.disc) gd_join(&g_ce_db, &g_ce_dtop, q.db, q.dtop);
    }
}
/* What follows this point may run more than once (a handler that resumes
 * twice) or never: nothing live here is freed by this function.  Not when
 * no continuation of this program can be resumed twice (g_resume_once: the
 * test the effect backend makes before it keeps a colored body's frees) --
 * then what follows runs once or never, and a free there runs at most once.
 * A continuation that is never resumed leaks what it held, as before. */
static bool g_resume_once;
/* May the end of a scope of this function run twice?  Not in a function
 * that performs nothing; and not in one that does when no continuation of
 * the program can be resumed twice.  A free this pass vouches for there --
 * a lambda local's, which the base compiler writes on this pass's word --
 * runs once or never.  Until step 8's twenty-seventh part only the first
 * half was asked, so a lambda local of any function that performs, or that
 * calls a function value which might, was left to the base compiler's own
 * rules and leaked with nothing said (probe n751, the generator's seed 138
 * program 211).  TUR_OSIG_NO_VOUCH_RESUME_ONCE=1 puts the old test back. */
static bool scope_end_once(const Os *os) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_VOUCH_RESUME_ONCE") != NULL;
    if (!(os->performs || (os->cur && os->cur->performs))) return true;
    return g_resume_once && !off;
}
/* TUR-W0727: said once per name, for a name in the program's own code. */
static const Binding **g_pinned_warned;
static uint32_t g_n_pinned_warned, g_cap_pinned_warned;
/* A temporary this pass bound (temp_open): it has no name to say, so the
 * warning gives the line of the value.  Any other hidden name is the
 * elaborator's, and nothing the reader wrote. */
static bool osig_temp_name(const Binding *b) {
    return b && b->name && strncmp(b->name->name, "__osig_t", 8) == 0;
}
static bool warn_skips(Os *os, const Binding *b, Span sp) {
    return !g_final || os->dry || !b || !user_fn(os) || diag_file_is_stdlib(sp.file_id) ||
           diag_file_is_stdlib(b->span.file_id) || !b->name ||
           (b->name->name[0] == '_' && !osig_temp_name(b));
}
static void pinned_emit(const Binding *b, Span sp);
static void warn_pinned(Os *os, const Binding *b, Span sp) {
    if (warn_skips(os, b, sp)) return;
    pinned_emit(b, sp);
}
static void pinned_emit(const Binding *b, Span sp) {
    for (uint32_t i = 0; i < g_n_pinned_warned; i++) if (g_pinned_warned[i] == b) return;
    if (g_n_pinned_warned == g_cap_pinned_warned) {
        g_cap_pinned_warned = g_cap_pinned_warned ? g_cap_pinned_warned * 2 : 16;
        g_pinned_warned = (const Binding **)realloc(g_pinned_warned,
                                                    g_cap_pinned_warned * sizeof *g_pinned_warned);
    }
    g_pinned_warned[g_n_pinned_warned++] = b;
    if (osig_temp_name(b)) {
        for (uint32_t i = 0; i + 1 < g_n_pinned_warned; i++)
            if (osig_temp_name(g_pinned_warned[i]) && g_pinned_warned[i]->span.line == b->span.line &&
                g_pinned_warned[i]->span.file_id == b->span.file_id)
                return;
        diag_emit_with_code(DIAG_WARNING, sp, TUR_W0727_LIVE_ACROSS_MULTISHOT,
                            "the value made at line %u is never freed: it is live across this "
                            "`perform`, and a handler in this program may resume a continuation "
                            "twice, which would run its free twice, so it leaks (said once per "
                            "line; `tur explain TUR-W0727`)",
                            (unsigned)b->span.line);
        return;
    }
    diag_emit_with_code(DIAG_WARNING, sp, TUR_W0727_LIVE_ACROSS_MULTISHOT,
                        "'%s' is never freed: it is live across this `perform`, and a handler "
                        "in this program may resume a continuation twice, which would run its "
                        "free twice, so it leaks (said once per name; `tur explain TUR-W0727`)",
                        b->name->name);
}
/* TUR-W0730: a handler that may return without resuming its continuation
 * skips the frees written after the `perform` (they are on the
 * continuation's path), so what is live across it leaks then.  Which
 * effects have such a handler, found once per program (abort_scan): a
 * clause may abort unless its body resumes on every path (clause_resumes).
 * g_abort_any: one whose effect is not known by name (a handler value), or
 * the question for a call to a function that performs, whose summary says
 * that it performs but not what. */
static const Symbol **g_abort_effs;
static uint32_t g_n_abort_effs, g_cap_abort_effs;
static bool g_abort_any;
static const Binding **g_abort_warned;
static uint32_t g_n_abort_warned, g_cap_abort_warned;
/* Does `e` resume the continuation `k` on every path through it -- or end
 * the program (`panic`, `exit`), where a leak does not matter? */
static bool clause_resumes(const Expr *e, const Binding *k) {
    if (!e) return false;
    switch (e->kind) {
    case EX_RESUME: case EX_DISCONTINUE: {
        const Expr *ke = e->kind == EX_RESUME ? e->as.resume_.resume->k : e->as.discontinue_.discontinue->k;
        if (ke && ke->kind == EX_VAR && ke->as.var.binding == k) return true;
        if (e->kind == EX_RESUME) return clause_resumes(e->as.resume_.resume->value, k);
        return false;
    }
    case EX_PANIC: case EX_PANIC_WITH:
        return true;
    case EX_DO:
        for (uint32_t i = 0; i < e->as.do_.n; i++)
            if (clause_resumes(e->as.do_.items[i], k)) return true;
        return false;
    case EX_LET:
        for (uint32_t i = 0; i < e->as.let_.n; i++)
            if (clause_resumes(e->as.let_.bindings[i].init, k)) return true;
        return clause_resumes(e->as.let_.body, k);
    case EX_IF:
        return clause_resumes(e->as.if_.cond, k) ||
               (clause_resumes(e->as.if_.then_, k) && clause_resumes(e->as.if_.else_or_null, k));
    case EX_MATCH: {
        if (clause_resumes(e->as.match_.scrutinee, k)) return true;
        if (e->as.match_.n_arms == 0) return false;
        for (uint32_t i = 0; i < e->as.match_.n_arms; i++)
            if (!clause_resumes(e->as.match_.arms[i].body, k)) return false;
        return true;
    }
    case EX_CALL: {
        const Expr *fe = e->as.call_.fn_expr;
        /* (a multi-shot continuation called as a function) */
        if (fe && fe->kind == EX_VAR && fe->as.var.binding == k) return true;
        const Binding *fb = e->as.call_.fn_binding;
        if (fb && fb->name && (strcmp(fb->name->name, "panic") == 0 || strcmp(fb->name->name, "exit") == 0))
            return true;
        for (uint32_t i = 0; i < e->as.call_.n_args; i++)
            if (clause_resumes(e->as.call_.args[i], k)) return true;
        return false;
    }
    default:
        return false;
    }
}
static void abort_eff_add(const Symbol *eff) {
    if (!eff) { g_abort_any = true; return; }
    for (uint32_t i = 0; i < g_n_abort_effs; i++) if (g_abort_effs[i] == eff) return;
    if (g_n_abort_effs == g_cap_abort_effs) {
        g_cap_abort_effs = g_cap_abort_effs ? g_cap_abort_effs * 2 : 8;
        g_abort_effs = (const Symbol **)realloc(g_abort_effs, g_cap_abort_effs * sizeof *g_abort_effs);
    }
    g_abort_effs[g_n_abort_effs++] = eff;
}
static void abort_cases(const struct HandleExpr *h, bool named) {
    if (!h) return;
    for (uint8_t i = 0; i < h->n_cases; i++) {
        const HandleCase *c = &h->cases[i];
        /* (`^linear k` must resume exactly once; a `^multishot` one pins
         * what is live anyway: TUR-W0727) */
        if (c->cont_kind == CK_LINEAR || c->cont_kind == CK_MULTISHOT || c->resumable_payload) continue;
        if (clause_resumes(c->body, c->k_binding)) continue;
        if (getenv("TUR_OSIG_WHY"))
            fprintf(stderr, "OSIG-WHY abort-clause %s\n", c->effect_name ? c->effect_name->name : "?");
        abort_eff_add(named ? c->effect_name : NULL);
    }
}
static bool abort_visit(const Expr *c, void *ud);
static void abort_scan(const Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_HANDLE: abort_cases(e->as.handle_.handle, true); break;
    case EX_HANDLER_LIT: abort_cases(e->as.handler_lit_.handle, false); break;
    case EX_FN: if (e->as.fn_.fn) abort_scan(e->as.fn_.fn->body); return;
    case EX_CLOSURE:
        if (e->as.closure_.closure && e->as.closure_.closure->fn) abort_scan(e->as.closure_.closure->fn->body);
        return;
    case EX_FN_DEF: if (e->as.fn_def_.fn) abort_scan(e->as.fn_def_.fn->body); return;
    case EX_DEFMODULE:
        if (e->as.defmodule_.mod)
            for (uint32_t j = 0; j < e->as.defmodule_.mod->n_body; j++) abort_scan(e->as.defmodule_.mod->body[j]);
        return;
    default: break;
    }
    cps_visit_children(e, abort_visit, NULL);
}
static bool abort_visit(const Expr *c, void *ud) { (void)ud; abort_scan(c); return false; }
/* Which functions may perform an effect a handler may not resume: itself,
 * or through a callee it names (least fixpoint, abort_fns).  A call
 * through a function value, a shift, call/cc or yield counts as may. */
typedef struct { FnDef *fd; bool ab; } AbFn;
static AbFn *g_abl;
static uint32_t g_n_abl, g_cap_abl, g_ab_gen;
static uint32_t abl_entry(FnDef *fd) {
    if (fd->osig_ab_gen == g_ab_gen && fd->osig_ab_idx < g_n_abl && g_abl[fd->osig_ab_idx].fd == fd)
        return fd->osig_ab_idx;
    if (g_n_abl == g_cap_abl) {
        g_cap_abl = g_cap_abl ? g_cap_abl * 2 : 64;
        g_abl = (AbFn *)realloc(g_abl, g_cap_abl * sizeof *g_abl);
    }
    g_abl[g_n_abl] = (AbFn){ fd, false };
    fd->osig_ab_gen = g_ab_gen;
    fd->osig_ab_idx = g_n_abl;
    return g_n_abl++;
}
static bool may_abort(const Symbol *eff, const Expr *call);
static bool abl_visit(const Expr *c, void *ud);
static bool body_may_abort(const Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_PERFORM:
        if (e->as.perform_.perform && may_abort(e->as.perform_.perform->effect_name, NULL)) return true;
        break;
    case EX_SHIFT: case EX_SHIFT0: case EX_CALLCC: case EX_YIELD:
        return true;
    case EX_CALL:
        if (e->as.call_.fn_expr) return true;
        if (e->as.call_.fn_binding && e->as.call_.fn_binding->source_fn_def &&
            g_abl[abl_entry(e->as.call_.fn_binding->source_fn_def)].ab)
            return true;
        break;
    /* (a lambda's body runs where it is called: a call through a value) */
    case EX_FN: case EX_CLOSURE:
        return false;
    default: break;
    }
    bool found = false;
    cps_visit_children(e, abl_visit, &found);
    return found;
}
static bool abl_visit(const Expr *c, void *ud) {
    if (body_may_abort(c)) { *(bool *)ud = true; return true; }
    return false;
}
static void abort_fix(void) {
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t i = 0; i < g_n_abl; i++)   /* (g_n_abl may grow: a callee seen first here) */
            if (!g_abl[i].ab && body_may_abort(g_abl[i].fd->body)) { g_abl[i].ab = true; changed = true; }
    }
}
static void abort_fns(void) {
    g_ab_gen++;
    g_n_abl = 0;
    if (g_abort_any || g_n_abort_effs == 0) return;
    for (uint32_t i = 0; i < g_n_fns; i++) if (g_fns[i]->fd) (void)abl_entry(g_fns[i]->fd);
    abort_fix();
}
/* May a handler of `eff` not resume?  `eff` NULL: of what the call `call`
 * performs -- by abort_fns's table for a named callee, else yes (a
 * function value, a shift, call/cc). */
static bool may_abort(const Symbol *eff, const Expr *call) {
    if (g_abort_any) return true;
    if (g_n_abort_effs == 0) return false;
    if (eff) {
        for (uint32_t i = 0; i < g_n_abort_effs; i++) if (g_abort_effs[i] == eff) return true;
        return false;
    }
    const Binding *fb = call && call->kind == EX_CALL && !call->as.call_.fn_expr ? call->as.call_.fn_binding : NULL;
    FnDef *fd = fb ? fb->source_fn_def : NULL;
    if (!fd) return true;
    /* (a callee no walk reached, as a walk stops at its first yes: settle it) */
    bool known = fd->osig_ab_gen == g_ab_gen && fd->osig_ab_idx < g_n_abl && g_abl[fd->osig_ab_idx].fd == fd;
    uint32_t k = abl_entry(fd);
    if (!known) { abort_fix(); k = abl_entry(fd); }
    return g_abl[k].ab;
}
/* (for TUR-W0730 the value a `match` reads, which the elaborator binds to a
 * local of its own, is a value made in place too: `(match (Some (fn ..))
 * (Some m) (do .. (perform ..)) ..)` is freed after the `match`, so it
 * leaks when the handler does not resume, and nothing said so -- 24 B with
 * the flag and none without: the generator's seed 201 program 160, probe
 * n762; step 8, twenty-eighth part.  TUR_OSIG_NO_ABORT_SCRUT_WARN) */
static bool abort_temp_name(const Binding *b) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_ABORT_SCRUT_WARN") != NULL;
    return osig_temp_name(b) || (!off && b && b->name && strncmp(b->name->name, "__sc_", 5) == 0);
}
static void warn_abort(Os *os, const Binding *b, Span sp) {
    if (!g_final || os->dry || !b || !user_fn(os) || diag_file_is_stdlib(sp.file_id) ||
        diag_file_is_stdlib(b->span.file_id) || !b->name || (b->name->name[0] == '_' && !abort_temp_name(b)))
        return;
    for (uint32_t i = 0; i < g_n_abort_warned; i++) if (g_abort_warned[i] == b) return;
    if (g_n_abort_warned == g_cap_abort_warned) {
        g_cap_abort_warned = g_cap_abort_warned ? g_cap_abort_warned * 2 : 16;
        g_abort_warned = (const Binding **)realloc(g_abort_warned, g_cap_abort_warned * sizeof *g_abort_warned);
    }
    g_abort_warned[g_n_abort_warned++] = b;
    if (abort_temp_name(b)) {
        /* (two values made on one line: said once) */
        for (uint32_t i = 0; i + 1 < g_n_abort_warned; i++)
            if (abort_temp_name(g_abort_warned[i]) && g_abort_warned[i]->span.line == b->span.line &&
                g_abort_warned[i]->span.file_id == b->span.file_id)
                return;
        diag_emit_with_code(DIAG_WARNING, sp, TUR_W0730_LIVE_ACROSS_ABORT,
                            "the value made at line %u leaks if the continuation is not resumed: "
                            "it is live across this `perform`, its free comes after it, and a "
                            "handler in this program may return without resuming (said once per "
                            "line; `tur explain TUR-W0730`)",
                            (unsigned)b->span.line);
        return;
    }
    diag_emit_with_code(DIAG_WARNING, sp, TUR_W0730_LIVE_ACROSS_ABORT,
                        "'%s' leaks if the continuation is not resumed: it is live across this "
                        "`perform`, its free comes after it, and a handler in this program may "
                        "return without resuming (said once per name; `tur explain TUR-W0730`)",
                        b->name->name);
}
/* A struct of lambdas this pass pins: the base compiler frees a local's
 * lambda fields once, at the handler's boundary, after every resume has run
 * (Binding.drops_fn_fields_reaped), which is the free a handler that resumes
 * twice needs.  This pass took that free away when it bound the local
 * (bind_role) and then never freed the local: `(let [h (Holder (fn ..) 1)]
 * (perform (Pick)) ((.run h) 1))` leaked the lambda in any program with a
 * multi-shot handler, with a warning -- 10 of the 21 leak-gate fixtures
 * that leaked with the flag only.  A local pinned here, and for no other
 * reason, keeps the base compiler's free (pinheld_add, read by
 * elab_ownsig_finish): this pass frees nothing of it, moves nothing out of
 * it afterwards (a move of a captured owner is refused), and had moved
 * nothing out of it before (osig_fmoved), so the base compiler's rule is
 * the only free there is, as with the flag off.
 *
 * ...and where that free covers every field this pass would have freed
 * (pin_fn_struct: a struct whose owned fields are all functions), nothing
 * leaks and TUR-W0727 is not said.  Whether the free stands is known once
 * every function is walked, so the warning for such a local waits until
 * then (pinwarn_add, elab_ownsig_finish).
 *
 * A lambda local still gets TUR-W0727, though this pass frees a lambda
 * local in two cases only (mk_drop_x) and otherwise leaves it to the base
 * compiler, pinned or not: the base compiler frees most of them and the
 * warning is then wrong (14 of the leak gate's fixtures), but it leaks
 * some (three fixtures, with or without the flag), and this pass cannot
 * tell which.  Dropping the warning made those three leak with nothing
 * said.  Function types (plan item 4) decide it. */
static bool base_fn_marks(const Binding *b) {
    return b->drops_fn_fields || b->drops_fn_fields_reaped;
}
static bool pin_fn_struct(Os *os, const Binding *b) {
    if (!b || b->is_param || b->is_mut || fn_bind(b)) return false;
    const Type *t = &b->type;
    if (t->kind != TY_ADT || !t->as.adt_.def || !osig_type_droppable(os->e, t)) return false;
    const AdtDef *d = t->as.adt_.def;
    uint32_t owned = osig_struct_owned_fields(os->e, t);
    osig_set_fn_leaf(true);
    owned |= osig_struct_owned_fields(os->e, t);
    osig_set_fn_leaf(false);
    if (!owned || d->n_ctors != 1 || !d->ctors[0]) return false;
    for (uint32_t fi = 0; fi < d->ctors[0]->n_fields && fi < 31; fi++) {
        if (!(owned & (1u << fi))) continue;
        const Type *ft = d->ctors[0]->fields[fi].full_type;
        if (!ft || ft->kind != TY_FN) return false;
    }
    return true;
}
typedef struct { const Binding *b; Span sp; char *msg; } OPinWarn;
static OPinWarn *g_pinwarn;
static uint32_t g_n_pinwarn, g_cap_pinwarn;
static void pinwarn_add(const Binding *b, Span sp) {
    for (uint32_t i = 0; i < g_n_pinwarn; i++) if (g_pinwarn[i].b == b) return;
    if (g_n_pinwarn == g_cap_pinwarn) {
        g_cap_pinwarn = g_cap_pinwarn ? g_cap_pinwarn * 2 : 16;
        g_pinwarn = (OPinWarn *)realloc(g_pinwarn, g_cap_pinwarn * sizeof *g_pinwarn);
    }
    g_pinwarn[g_n_pinwarn].b = b;
    g_pinwarn[g_n_pinwarn++].sp = sp;
}
/* TUR-W0727 for a lambda local pinned across a `perform`: the emitter's
 * answer.  This pass frees no such local and takes no free of one away
 * (mk_drop_x: "lambda-left-to-base"), so whether it leaks is whether the
 * base compiler frees it, and that is decided where the function is
 * lowered (cps_ir.c: letraw.reap_env and its like), from the shape of every
 * use -- `(+ t (f 1))` is reaped at the handler's boundary, the tail call
 * `(f t)` is not.  The warning was said for all of them: wrong on 14 of the
 * leak gate's fixtures and right on three others
 * (effect-multishot-capturing-lambda and two more), which is why dropping
 * it was tried and put back (step 8, sixth part).  It waits now until the
 * program is emitted: the emitter names each local it registers a free for
 * (osig_note_base_free) and elab_ownsig_emit_done says the warning for the
 * rest.  A local in a function that is never emitted is not named, and is
 * warned as before.  TUR_OSIG_NO_PIN_FN_DEFER=1 says it for all of them. */
static OPinWarn *g_epin;
static uint32_t g_n_epin, g_cap_epin;
static const Binding **g_bfreed;
static uint32_t g_n_bfreed, g_cap_bfreed;
static bool pin_fn_local_on(void) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_PIN_FN_DEFER") != NULL;
    return !off;
}
static bool pin_fn_local(const Binding *b) {
    return pin_fn_local_on() && b && fn_bind(b) && !b->is_param && !b->is_mut && !b->is_global;
}
/* What a type owns: 0 nothing, 1 lambdas and nothing else, -1 anything
 * else (a container, a heap node, a type this does not read). */
/* (a type variable no parameter of the function fixes -- the `B` of an
 * unascribed `(Ok x)` in a function that is not generic -- stands for no
 * value) */
static int fn_only(Os *os, const Type *t, int depth) {
    if (!t || depth > 4) return -1;
    if (t->kind == TY_FN) return t->as.fn.cfnptr ? 0 : 1;
    if (t->kind == TY_TYVAR && g_fno_open_tv) return 0;
    if (!tracked(os, t)) return 0;
    struct AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    if (t->kind == TY_ADT && t->as.adt_.def) def = (struct AdtDef *)t->as.adt_.def;
    else if (!type_extract_adt_app(t, &def, args, &n) || !def) return -1;
    if (def->is_self_recursive || def->is_heap || def->n_ctors == 0) return -1;
    int r = 0;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        if (!c) return -1;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            if (f->drop_inner_def || f->erased_adt) return -1;
            if (!f->full_type) {
                switch (f->kind) {
                    case TY_NIL: case TY_BOOL: case TY_INT: case TY_FLOAT: case TY_CSTR: continue;
                    default: return -1;
                }
            }
            Type ft = n ? substitute_adt_app_type_owned(f->full_type, def, args) : *f->full_type;
            int fc = fn_only(os, &ft, depth + 1);
            if (n) free_struct_app_type(ft);
            if (fc < 0) return -1;
            r |= fc;
        }
    }
    return r;
}
/* A by-value sum that holds itself, and owns nothing else but lambdas: the
 * base compiler's spine drop (drop_localowned_<T>) frees every node of one
 * and each node's lambda with it. */
static bool rec_fn_only(Os *os, const Type *t) {
    if (!t || t->kind != TY_ADT || !t->as.adt_.def) return false;
    const AdtDef *def = t->as.adt_.def;
    if (!def->is_self_recursive || def->is_heap || def->is_opaque || def->n_ctors == 0) return false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        if (!c) return false;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            if (f->full_type && f->full_type->kind == TY_ADT && f->full_type->as.adt_.def == def) continue;
            if (f->erased_adt == def || f->drop_inner_def == def) continue;
            if (f->drop_inner_def || f->erased_adt) return false;
            if (!f->full_type) {
                switch (f->kind) {
                    case TY_NIL: case TY_BOOL: case TY_INT: case TY_FLOAT: case TY_CSTR: continue;
                    default: return false;
                }
            }
            if (fn_only(os, f->full_type, 1) < 0) return false;
        }
    }
    return true;
}
/* A struct or sum local whose owned parts are all lambdas, pinned across a
 * `perform`: as for a lambda local, what frees those lambdas is the base
 * compiler's -- the local's own reap, or the reap of the lambda local a
 * constructor argument named -- and the emitter says which it wrote. */
static bool pin_fn_holder(Os *os, const Binding *b) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_PIN_FN_DEFER") != NULL || getenv("TUR_OSIG_NO_PIN_HOLDER_DEFER") != NULL;
    /* (0: a sum whose payload is a struct kept in a box, `(Option Pt)`: all
     * it owns is that box, which the base compiler frees or reaps) */
    if (off || !b || fn_bind(b) || b->is_param || b->is_global || b->is_mut_cell ||
        !elab_type_is_ground(&b->type) || fn_only(os, &b->type, 0) < 0)
        return false;
    /* (a `^mut` sum of lambdas no lambda captures: the emitter registers a
     * reap of the value it is made with only where every `set!` of it
     * stores a new value, whose reap that store registers --
     * emit_let_binding_sum_closure_freeable, emit_scp_set_register_reap.
     * TUR_OSIG_NO_PIN_MUT_SUM_DEFER=1) */
    if (b->is_mut)
        return elab_type_is_closure_sum(&b->type) && !getenv("TUR_OSIG_NO_PIN_MUT_SUM_DEFER");
    return true;
}
/* ... or a by-value sum that holds itself and owns only lambdas, whose spine
 * the emitter reaps once every resume has run. */
static bool pin_rec_holder(Os *os, const Binding *b) {
    return pin_fn_local_on() && !getenv("TUR_OSIG_NO_SPINE_DEFER") && b && !b->is_param && !b->is_mut &&
           !b->is_global && !b->is_mut_cell && rec_fn_only(os, &b->type);
}
static void epin_add_x(const Binding *b, Span sp, char *msg) {
    for (uint32_t i = 0; i < g_n_epin; i++)
        if (g_epin[i].b == b && !g_epin[i].msg == !msg) { free(msg); return; }
    if (g_n_epin == g_cap_epin) {
        g_cap_epin = g_cap_epin ? g_cap_epin * 2 : 16;
        g_epin = (OPinWarn *)realloc(g_epin, g_cap_epin * sizeof *g_epin);
    }
    g_epin[g_n_epin].b = b;
    g_epin[g_n_epin].msg = msg;
    g_epin[g_n_epin++].sp = sp;
}
static void epin_add(const Binding *b, Span sp) { epin_add_x(b, sp, NULL); }
/* `(let [o (B (fn ..)) w (V o 3)] ..)`: a local named as a constructor
 * argument of the next local's value.  The pass does not follow a value
 * through a constructor; the base compiler's drop of `w` walks every field
 * that is a sum of lambdas (struct_scp_let_freeable), or hands one out as
 * the let's value and drops the rest, and says so
 * (osig_note_base_sum_fields). */
typedef struct { const Binding *arg, *holder; } OCtorLink;
static OCtorLink *g_clink;
static uint32_t g_n_clink, g_cap_clink;
static void clink_note(const Expr *init, const Binding *holder) {
    while (init && init->kind == EX_ASCRIBE) init = init->as.ascribe_.inner;
    if (!init || init->kind != EX_CALL || !init->as.call_.ctor || init->as.call_.fn_expr) return;
    for (uint32_t i = 0; i < init->as.call_.n_args; i++) {
        const Expr *a = init->as.call_.args[i];
        while (a && a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
        if (!a || a->kind != EX_VAR || !a->as.var.binding) continue;
        const Binding *ab = a->as.var.binding;
        if (ab->is_global || ab->is_param || ab->is_mut || ab == holder) continue;
        bool seen = false;
        for (uint32_t k = 0; !seen && k < g_n_clink; k++) seen = g_clink[k].arg == ab;
        if (seen) continue;
        if (g_n_clink == g_cap_clink) {
            g_cap_clink = g_cap_clink ? g_cap_clink * 2 : 16;
            g_clink = (OCtorLink *)realloc(g_clink, g_cap_clink * sizeof *g_clink);
        }
        g_clink[g_n_clink].arg = ab;
        g_clink[g_n_clink++].holder = holder;
    }
}
/* The holders that are their function's value: the `let` that binds one is
 * in result position and its body is the holder's name, so every path out
 * of it hands the holder, and what was stored into it, to the caller.
 * TUR_OSIG_NO_HOLDER_OUT=1: as before. */
typedef struct {
    const Binding *holder, *fn;       /* the holder, and the function it is the value of */
    const Binding *res[8];            /* the locals a call to `fn` is bound to */
    uint32_t n_res, calls, let_calls, refs;
    bool bad;
} OHout;
static OHout *g_hout;
static uint32_t g_n_hout, g_cap_hout;
/* (the expression a body's value is: through `do` and ascription) */
static const Expr *tail_of(const Expr *t) {
    for (int hop = 0; t && hop < 16; hop++) {
        if (t->kind == EX_ASCRIBE) t = t->as.ascribe_.inner;
        else if (t->kind == EX_DO && t->as.do_.n) t = t->as.do_.items[t->as.do_.n - 1];
        else break;
    }
    return t;
}
static void hout_note(const Expr *let, const Binding *holder, const Binding *fn) {
    const Expr *t = tail_of(let->as.let_.body);
    if (!t || t->kind != EX_VAR || t->as.var.binding != holder || !fn || getenv("TUR_OSIG_NO_HOLDER_OUT")) return;
    for (uint32_t k = 0; k < g_n_hout; k++) if (g_hout[k].holder == holder) return;
    if (g_n_hout == g_cap_hout) {
        g_cap_hout = g_cap_hout ? g_cap_hout * 2 : 16;
        g_hout = (OHout *)realloc(g_hout, g_cap_hout * sizeof *g_hout);
    }
    memset(&g_hout[g_n_hout], 0, sizeof g_hout[0]);
    g_hout[g_n_hout].holder = holder;
    g_hout[g_n_hout++].fn = fn;
}
/* Every use of the function: a call bound by a `let` to a local that is
 * never assigned is one the emitter can answer for (it says whether it
 * wrote that local's drop); any other use -- a call whose value is thrown
 * away, read through, stored or handed on, the function named as a value --
 * is not, and the warning stands. */
static bool hout_visit(const Expr *x, void *ud) {
    OHout *h = (OHout *)ud;
    if (!x) return false;
    if (x->kind == EX_VAR && x->as.var.binding == h->fn) h->refs++;
    if (x->kind == EX_CALL && x->as.call_.fn_binding == h->fn) h->calls++;
    if (x->kind == EX_CLOSURE && x->as.closure_.closure)
        for (uint32_t i = 0; i < x->as.closure_.closure->n_captures; i++)
            if (x->as.closure_.closure->captures[i] == h->fn) h->bad = true;
    if (x->kind == EX_LET)
        for (uint32_t i = 0; i < x->as.let_.n; i++) {
            const Expr *in = x->as.let_.bindings[i].init;
            const Binding *lb = x->as.let_.bindings[i].binding;
            while (in && in->kind == EX_ASCRIBE) in = in->as.ascribe_.inner;
            if (!in || in->kind != EX_CALL || in->as.call_.fn_binding != h->fn) continue;
            h->let_calls++;
            if (!lb || lb->is_mut || lb->is_mut_cell || h->n_res == 8) h->bad = true;
            else h->res[h->n_res++] = lb;
        }
    cps_visit_children(x, hout_visit, ud);
    return false;
}
static void hout_resolve(Expr **items, uint32_t n_items) {
    for (uint32_t k = 0; k < g_n_hout; k++) {
        OHout *h = &g_hout[k];
        for (uint32_t i = 0; i < g_n_fns; i++)
            if (g_fns[i]->fd && g_fns[i]->fd->body) (void)hout_visit(g_fns[i]->fd->body, h);
        for (uint32_t i = 0; i < n_items; i++)
            if (items[i] && items[i]->kind != EX_FN_DEF) (void)hout_visit(items[i], h);
        if (g_trace)
            fprintf(stderr, "osig: holder-out '%s' of %s: calls=%u let=%u refs=%u bad=%d\n",
                    h->holder->name ? h->holder->name->name : "?", fn_name(h->fn), h->calls, h->let_calls,
                    h->refs, (int)h->bad);
    }
}
static const Binding *clink_holder(const Binding *arg) {
    for (uint32_t k = 0; k < g_n_clink; k++) if (g_clink[k].arg == arg) return g_clink[k].holder;
    return NULL;
}
static const Binding **g_bhand;
static uint32_t g_n_bhand, g_cap_bhand;
void osig_note_base_sum_fields(const Binding *b) {
    if (!g_n_epin || !b) return;
    for (uint32_t i = 0; i < g_n_bhand; i++) if (g_bhand[i] == b) return;
    if (g_n_bhand == g_cap_bhand) {
        g_cap_bhand = g_cap_bhand ? g_cap_bhand * 2 : 16;
        g_bhand = (const Binding **)realloc(g_bhand, g_cap_bhand * sizeof *g_bhand);
    }
    g_bhand[g_n_bhand++] = b;
    if (g_trace) fprintf(stderr, "osig: base frees the sum fields of '%s'\n", b->name ? b->name->name : "?");
}
/* a TUR-W0731 that waits for the emitter: `msg` is said at `at` unless the
 * emitter registers a free of the whole of `b` */
static void egu_add(const Binding *b, Span at, char *msg) { epin_add_x(b, at, msg); }
void osig_note_base_free(const Binding *b) {
    if (!g_n_epin || !b) return;
    for (uint32_t i = 0; i < g_n_bfreed; i++) if (g_bfreed[i] == b) return;
    if (g_n_bfreed == g_cap_bfreed) {
        g_cap_bfreed = g_cap_bfreed ? g_cap_bfreed * 2 : 16;
        g_bfreed = (const Binding **)realloc(g_bfreed, g_cap_bfreed * sizeof *g_bfreed);
    }
    g_bfreed[g_n_bfreed++] = b;
    if (g_trace) fprintf(stderr, "osig: base frees '%s'\n", b->name ? b->name->name : "?");
}
/* The sum locals a `match` took every lambda out of: each arm either took
 * the payload (the arm's binders own it, and this pass frees or hands on
 * what they hold) or binds nothing this pass tracks.  What is left of such
 * a local is its node and its payload's box, so the base compiler's free of
 * those, written without the lambdas' release, is a free of all of it.
 * TUR_OSIG_NO_LAM_TAKEN=1: as before. */
static const Binding **g_lamtaken;
static uint32_t g_n_lamtaken, g_cap_lamtaken;
static void lamtaken_add(const Binding *b) {
    for (uint32_t i = 0; i < g_n_lamtaken; i++) if (g_lamtaken[i] == b) return;
    if (g_n_lamtaken == g_cap_lamtaken) {
        g_cap_lamtaken = g_cap_lamtaken ? g_cap_lamtaken * 2 : 16;
        g_lamtaken = (const Binding **)realloc(g_lamtaken, g_cap_lamtaken * sizeof *g_lamtaken);
    }
    g_lamtaken[g_n_lamtaken++] = b;
}
static bool lamtaken(const Binding *b) {
    for (uint32_t i = 0; i < g_n_lamtaken; i++) if (g_lamtaken[i] == b) return true;
    return false;
}
void osig_note_base_box_free(const Binding *b, bool glue) {
    if (!g_n_epin || !b) return;
    if (glue || !holds_closure(&b->type, 0) || lamtaken(b)) osig_note_base_free(b);
}
/* (a function can be lowered twice, plainly and for a handler to run: one
 * lowering that binds the local and registers no free of it is a leak on
 * that path, whatever the other does) */
static const Binding **g_bkept;
static uint32_t g_n_bkept, g_cap_bkept;
void osig_note_base_kept(const Binding *b) {
    if (!g_n_epin || !b) return;
    for (uint32_t i = 0; i < g_n_bkept; i++) if (g_bkept[i] == b) return;
    if (g_n_bkept == g_cap_bkept) {
        g_cap_bkept = g_cap_bkept ? g_cap_bkept * 2 : 16;
        g_bkept = (const Binding **)realloc(g_bkept, g_cap_bkept * sizeof *g_bkept);
    }
    g_bkept[g_n_bkept++] = b;
    if (g_trace) fprintf(stderr, "osig: base keeps '%s'\n", b->name ? b->name->name : "?");
}
static bool base_freed(const Binding *b) {
    bool freed = false;
    for (uint32_t k = 0; !freed && k < g_n_bfreed; k++) freed = g_bfreed[k] == b;
    for (uint32_t k = 0; freed && k < g_n_bkept; k++) if (g_bkept[k] == b) freed = false;
    return freed;
}
/* `(Holder cap 0)`: every lambda the local holds is a lambda local named as
 * a constructor argument, and the emitter registered a free of each.
 * `(Holder (ident cap) 0)` too: a call that only hands an argument back
 * (call_hands_back_arg) leaves the lambda its local's, and the emitter
 * frees it there.  TUR_OSIG_NO_HANDBACK_ARG=1 for that half. */
bool call_hands_back_arg(const Expr *c, uint32_t *idx); /* emit_core.c */
static bool base_freed_by_args(const Binding *b) {
    const Expr *x = b->let_init;
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    if (!x || x->kind != EX_CALL || !x->as.call_.ctor) return false;
    bool any = false;
    for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
        const Expr *a = x->as.call_.args[i];
        for (int hop = 0; a && hop < 8; hop++) {
            uint32_t hi = 0;
            if (a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
            else if (a->kind == EX_POLY_WRAP) a = a->as.poly_wrap_.inner;
            else if (a->kind == EX_CALL && a->type.kind == TY_FN && call_hands_back_arg(a, &hi) &&
                     hi < a->as.call_.n_args && !getenv("TUR_OSIG_NO_HANDBACK_ARG"))
                a = a->as.call_.args[hi];
            else break;
        }
        if (!a) return false;
        if (a->type.kind == TY_FN && !a->type.as.fn.cfnptr) {
            if (a->kind != EX_VAR || !a->as.var.binding || a->as.var.binding->is_global ||
                a->as.var.binding->is_param || !base_freed(a->as.var.binding))
                return false;
            any = true;
        } else if (a->type.kind != TY_INT && a->type.kind != TY_BOOL && a->type.kind != TY_FLOAT &&
                   a->type.kind != TY_CSTR && a->type.kind != TY_NIL) {
            return false;
        }
    }
    return any;
}
void elab_ownsig_emit_done(void) {
    for (uint32_t i = 0; i < g_n_epin; i++) {
        const Binding *b = g_epin[i].b;
        if (g_epin[i].msg) {
            if (g_trace && b->owned_by_capture)
                fprintf(stderr, "osig: env-owned '%s' line %u\n", b->name ? b->name->name : "?",
                        (unsigned)b->span.line);
            /* (stored into the struct the next local holds: that local's
             * drop, whole or with one field handed out) */
            const Binding *via = clink_holder(b);
            bool via_freed = false;
            for (uint32_t k = 0; via && !via_freed && k < g_n_bhand; k++) via_freed = g_bhand[k] == via;
            for (uint32_t k = 0; via_freed && k < g_n_bkept; k++) if (g_bkept[k] == via) via_freed = false;
            for (uint32_t k = 0; via && !via_freed && k < g_n_hout; k++) {
                const OHout *h = &g_hout[k];
                if (h->holder != via || h->bad || h->refs || !h->calls || h->calls != h->let_calls ||
                    h->n_res != h->calls)
                    continue;
                bool all = true;
                for (uint32_t r = 0; all && r < h->n_res; r++) {
                    bool hand = false;
                    for (uint32_t q = 0; !hand && q < g_n_bhand; q++) hand = g_bhand[q] == h->res[r];
                    for (uint32_t q = 0; hand && q < g_n_bkept; q++) if (g_bkept[q] == h->res[r]) hand = false;
                    all = hand;
                }
                via_freed = all;
            }
            if (!base_freed(b) && !b->owned_by_capture && !via_freed)
                diag_emit_with_code(DIAG_WARNING, g_epin[i].sp, TUR_W0731_LOCAL_OWNER_GIVEN_UP, "%s",
                                    g_epin[i].msg);
            free(g_epin[i].msg);
            continue;
        }
        if (!base_freed(b) && !(!fn_bind(b) && base_freed_by_args(b))) pinned_emit(b, g_epin[i].sp);
    }
    free(g_bkept);
    g_bkept = NULL;
    g_n_bkept = g_cap_bkept = 0;
    free(g_epin);
    g_epin = NULL;
    g_n_epin = g_cap_epin = 0;
    free(g_bfreed);
    g_bfreed = NULL;
    g_n_bfreed = g_cap_bfreed = 0;
    free(g_bhand);
    g_bhand = NULL;
    g_n_bhand = g_cap_bhand = 0;
    free(g_clink);
    g_clink = NULL;
    g_n_clink = g_cap_clink = 0;
}
static Binding **g_pinheld;
static uint32_t g_n_pinheld, g_cap_pinheld;
static void pinheld_add(Binding *b) {
    for (uint32_t i = 0; i < g_n_pinheld; i++) if (g_pinheld[i] == b) return;
    if (g_n_pinheld == g_cap_pinheld) {
        g_cap_pinheld = g_cap_pinheld ? g_cap_pinheld * 2 : 16;
        g_pinheld = (Binding **)realloc(g_pinheld, g_cap_pinheld * sizeof *g_pinheld);
    }
    g_pinheld[g_n_pinheld++] = b;
}
/* (a local this pass wrote a free of: never one whose base free stands) */
static Binding **g_pdropped;
static uint32_t g_n_pdropped, g_cap_pdropped;
static void pdropped_add(Binding *b) {
    if (g_n_pdropped == g_cap_pdropped) {
        g_cap_pdropped = g_cap_pdropped ? g_cap_pdropped * 2 : 64;
        g_pdropped = (Binding **)realloc(g_pdropped, g_cap_pdropped * sizeof *g_pdropped);
    }
    g_pdropped[g_n_pdropped++] = b;
}
/* `eff`: the effect performed, or NULL for `call`, a call to a function
 * that performs (or NULL for both: a shift, call/cc, yield). */
static void pin_live(Os *os, Span sp, const Symbol *eff, const Expr *call) {
    if (g_resume_once) {
        if (may_abort(eff, call))
            for (uint32_t i = 0; i < os->n_live; i++)
                if (os->live[i]->osig_moved == MV_NO && !os->live[i]->osig_captured)
                    warn_abort(os, os->live[i], sp);
        return;
    }
    for (uint32_t i = 0; i < os->n_live; i++)
        if (os->live[i]->osig_moved == MV_NO && !os->live[i]->osig_captured) {
            /* (a counted lambda's release would run once per resume: not
             * counted after all -- marked where it is bound, which a store
             * after this `perform` is still allowed under) */
            if (os->live[i]->osig_counted) { uncount(os, os->live[i], sp); continue; }
            /* The cell of a `^mut` local a lambda captures, of a type this
             * pass has no free for: there is no free to run twice, so there
             * is nothing to pin, and pinning it hid the one warning it gets
             * -- TUR-W0727 skips a hidden name, and the scope's end says
             * nothing of a pinned local.  `(let [^mut v (vec-of 1) f (fn []
             * (vec-len v))] (set! v (vec-of 1 2 (perform (Tick)))) (f))`
             * leaked both vectors with nothing said about `v`; the build
             * was warned only because TUR-W0727 named `f`, which is freed.
             * Left alone, the scope's end says TUR-W0731 of it as it does
             * in a program whose handlers resume once. */
            if (os->live[i]->is_mut_cell && !osig_type_droppable(os->e, &os->live[i]->type) &&
                !getenv("TUR_OSIG_NO_CELL_UNPINNED"))
                continue;
            why_unfreed(os, "live-across-perform", os->live[i], sp);
            {
                Binding *pb = os->live[i];
                if (pin_fn_struct(os, pb)) {
                    if (!warn_skips(os, pb, sp)) pinwarn_add(pb, sp);
                } else if (pin_fn_local(pb) || pin_fn_holder(os, pb) || pin_rec_holder(os, pb)) {
                    if (!warn_skips(os, pb, sp)) epin_add(pb, sp);
                } else {
                    warn_pinned(os, pb, sp);
                }
            }
            os->live[i]->osig_captured = true;
            os->live[i]->osig_ppin = true;
            if (!os->dry) os->n_leak_given++;
        }
}
static bool consuming(SCtx ctx) {
    return ctx == SX_STORE || ctx == SX_RET || ctx == SX_GIVE || ctx == SX_HAND;
}
/* A view of a global handed to a callee that may assign one. */
/* (`c_disc`: the call whose argument this is may discard a global
 * container's elements.  It was a global the call set before it walked each
 * argument -- and the walk of an argument that is itself a call set it
 * again, to that call's answer, so `(use (vec-get rows 0))` was never asked:
 * accepted, and `use` read the element after its own `vec-set!` freed it.
 * Hole 36, probes n747 to n749; step 8, twenty-sixth part.) */
static void garg_check(Os *os, bool c_sets, bool c_disc, OVal v, Span sp) {
    if (c_sets && v.k == OM_VIEW && v.root == &g_groot)
        refuse(os, sp, "a view of a global is passed to a function that may assign a global", NULL, NULL);
    else if (c_disc && v.k == OM_VIEW && v.root == &g_groot && v.deep)
        refuse(os, sp, "a view into a global container is passed to a function that may change one", NULL,
               NULL);
}

/* The callee discards parts of the argument `arg`, whose value is `v`:
 * views of its parts are stale from here on. */
static void inval_arg(Os *os, OVal v) {
    Binding *r = v.k == OM_VIEW ? v.root : NULL;
    if (r == &g_groot) { gdisc_note(os, v.g); g_groot.osig_pgen = ++g_gen_ctr; return; }
    /* a variable this lambda captured: its owner is not in sight */
    if (r == &g_caproot) { os->inval_cap = true; g_caproot.osig_pgen = ++g_gen_ctr; return; }
    if (r) {
        r->osig_pgen = ++g_gen_ctr;
        if (r->osig_param_idx && r->osig_param_idx <= 32) os->inval |= 1u << (r->osig_param_idx - 1);
        return;
    }
}

/* ALIASING.  A function's summary is made with its parameters distinct
 * from each other, from every global, and from whatever a function value
 * it calls can reach.  A call that breaks one of those has to be refused
 * where it is written, because the callee may hold a read of an element
 * while something else frees it -- a use of freed memory that 17 of the old
 * flag's error fixtures showed on 2027-01-01 (docs/reported/owned-sig-
 * accepts-programs-that-read-freed-memory.md).  Four rules, each at the
 * call:
 *
 *  1. one container handed for two parameters of a callee that discards
 *     elements through one of them (`(f u v)`, `u` a rename of `v`; a read
 *     of an element handed beside its container counts too);
 *  2. a container handed beside a lambda that discards elements of it
 *     (`(run v (fn [] (vec-pop! v)))`);
 *  3. a global container handed to a callee that may discard elements of a
 *     global by name, or a global handed for a parameter the callee
 *     discards through while it reads globals by name;
 *  4. a container some live lambda may discard from (osig_volatile), or a
 *     read of one of its elements, handed to a callee that may run a
 *     lambda it cannot name (cap_disc).
 *
 * Two globals, or two captured variables, are one container unless both
 * are named and differ.  TUR_OSIG_NO_ALIAS_ARGS=1: as before. */
static bool alias_same(OVal a, OVal b) {
    if (a.k != OM_VIEW || b.k != OM_VIEW || !a.root || a.root != b.root || a.temp || b.temp) return false;
    if (a.root == &g_groot || a.root == &g_caproot)
        return !(a.g && b.g && a.g != b.g && a.g != &g_gnone && b.g != &g_gnone);
    /* (two different fields of one struct are two containers) */
    if (a.field && b.field && a.field != b.field && !a.whole && !b.whole) return false;
    return true;
}
static bool alias_off(void) {
    static int off = -1;
    if (off < 0) off = getenv("TUR_OSIG_NO_ALIAS_ARGS") != NULL;
    return off != 0;
}
/* The lambda written as this argument, if it is one. */
static const Expr *arg_lambda(const Expr *x) {
    for (int d = 0; x && d < 8; d++) {
        if (x->kind == EX_CLOSURE) return x;
        if (x->kind == EX_POLY_WRAP) x = x->as.poly_wrap_.inner;
        else if (x->kind == EX_POLY_TO_FAT) x = x->as.poly_to_fat_.inner;
        else if (x->kind == EX_FN_TO_FAT) x = x->as.fn_to_fat_.inner;
        else return NULL;
    }
    return NULL;
}
/* May this call run a lambda the callee cannot name, which discards parts
 * of a variable it captured?  Through a function value: any lambda of the
 * program that does (g_unk_inval_cap).  By name: what the callee's summary
 * says, and what the function values handed to it may do when it calls
 * them. */
static bool call_cap_disc(Os *os, const Expr *c) {
    if (alias_off()) return false;
    const Binding *fb = loop_fn(c->as.call_.fn_binding);
    bool direct = !dyn_dict(c) && !c->as.call_.fn_expr && fb && fb->is_global && !fb->closure_fn_binding &&
                  !gvar_fn(fb);
    if (!direct) {
        const Binding *vb = fb;
        if (c->as.call_.fn_expr)
            vb = c->as.call_.fn_expr->kind == EX_VAR ? c->as.call_.fn_expr->as.var.binding : NULL;
        /* (a parameter: the caller knows what it handed) */
        if (!dyn_dict(c) && vb && fn_bind(vb) && cur_param(os, vb)) return false;
        return g_unk_inval_cap;
    }
    OsFn *f = fn_has_body(fb) ? fn_register(fb->source_fn_def, false) : NULL;
    if (f && (f->cap_disc || (f->opaque && g_unk_inval_cap))) return true;
    /* (a function with no body read here is C: it calls what it is handed,
     * unless it is one of the library's stores) */
    if (f && !f->calls_param) return false;
    if (!f && leaf_is_store(fn_name(fb))) return false;
    for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
        const Expr *a = c->as.call_.args[i];
        if (!a || !fnish(a)) continue;
        const Expr *l = arg_lambda(a);
        if (l) {
            OsFn *lf = (l->as.closure_.closure && l->as.closure_.closure->fn)
                           ? fn_register(l->as.closure_.closure->fn, true) : NULL;
            if (!lf || lf->inval_cap || lf->cap_disc || lf->opaque) return true;
            continue;
        }
        if (a->kind == EX_VAR) {
            const Binding *b = a->as.var.binding;
            if (b && b->is_global && fn_has_body(b)) {
                OsFn *gf = fn_register(b->source_fn_def, false);
                if (gf && (gf->cap_disc || (gf->opaque && g_unk_inval_cap))) return true;
                continue;
            }
            if (b && b->is_global && b->source_fn_def) continue;      /* C: calls nothing */
            if (b && fn_bind(b) && cur_param(os, b)) continue;        /* the caller's to say */
        }
        if (g_unk_inval_cap) return true;
    }
    return false;
}
static void alias_args(Os *os, const Expr *c, const OVal *al, uint32_t n, uint32_t c_inval, bool c_disc,
                       const Binding *c_db, bool c_dtop, bool c_capd) {
    if (alias_off() || os->dead) return;
    if (n > 32) n = 32;
    const Binding *fb = loop_fn(c->as.call_.fn_binding);
    bool direct = !dyn_dict(c) && !c->as.call_.fn_expr && fb && fb->is_global && !fb->closure_fn_binding &&
                  !gvar_fn(fb);
    OsFn *f = direct && fn_has_body(fb) ? fn_register(fb->source_fn_def, false) : NULL;
    bool any_fn = false;
    for (uint32_t i = 0; i < n; i++) if (c->as.call_.args[i] && fnish(c->as.call_.args[i])) any_fn = true;
    /* the callee is code that may hold a read of an element: anything but
     * a C function handed no function value */
    bool code = !direct || f || (any_fn && !leaf_is_store(fn_name(fb)));
    /* 1 */
    for (uint32_t i = 0; c_inval && i < n; i++) {
        if (!(c_inval & (1u << i)) || !c->as.call_.args[i] || !elems_tracked(os, &c->as.call_.args[i]->type))
            continue;
        for (uint32_t j = 0; j < n; j++)
            if (j != i && alias_same(al[i], al[j])) {
                refuse(os, c->as.call_.args[j]->span,
                       "one container is handed for two parameters of a call that discards elements "
                       "through one of them",
                       al[i].root != &g_groot && al[i].root != &g_caproot ? al[i].root : NULL,
                       &c->as.call_.args[i]->type);
                return;
            }
    }
    /* 2 */
    for (uint32_t j = 0; j < n; j++) {
        const Expr *l = c->as.call_.args[j] ? arg_lambda(c->as.call_.args[j]) : NULL;
        const struct Closure *cl = l ? l->as.closure_.closure : NULL;
        OsFn *lf = (cl && cl->fn) ? fn_register(cl->fn, true) : NULL;
        if (!cl || (lf && !lf->inval_cap && !lf->opaque)) continue;
        for (uint32_t k = 0; k < cl->n_captures; k++) {
            Binding *b = cl->captures[k];
            if (!b || b->is_global) continue;
            if (b->osig_role == ROLE_VIEW && !b->osig_param_idx) b = b->osig_root;
            if (!b) continue;
            for (uint32_t i = 0; i < n; i++) {
                if (i == j || al[i].k != OM_VIEW || al[i].temp || al[i].root != b || !c->as.call_.args[i]) continue;
                if (!al[i].deep && !elems_tracked(os, &c->as.call_.args[i]->type)) continue;
                refuse(os, c->as.call_.args[j]->span,
                       "a container a lambda may discard elements of is handed to a call that may run that "
                       "lambda",
                       b != &g_groot && b != &g_caproot ? b : NULL, &c->as.call_.args[i]->type);
                return;
            }
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        const Expr *a = c->as.call_.args[i];
        if (!a || al[i].k != OM_VIEW || al[i].temp || !al[i].root) continue;
        bool cont = elems_tracked(os, &a->type);
        /* 3 (a read of an element of a global: garg_check has refused it) */
        if (al[i].root == &g_groot) {
            /* (which global, when both are known: a callee that pops `H`
             * may be lent `G`) */
            bool same_g = c_dtop || !c_db || !al[i].g || al[i].g == &g_gnone || al[i].g == c_db;
            if (code && c_disc && same_g && cont && !al[i].deep) {
                refuse(os, a->span, "a global container is handed to a call that may discard elements of a "
                                    "global", NULL, &a->type);
                return;
            }
            if (f && (c_inval & (1u << i)) && f->g_reads && cont) {
                refuse(os, a->span, "a global container is handed to a function that discards elements "
                                    "through that parameter and reads a global by name", NULL, &a->type);
                return;
            }
            continue;
        }
        /* 4 */
        if (!c_capd || !(cont || al[i].deep)) continue;
        if (al[i].root == &g_caproot ? g_unk_inval_cap : al[i].root->osig_volatile) {
            refuse(os, a->span, "a container a lambda may discard elements of is handed to a call that may "
                                "run that lambda",
                   al[i].root != &g_caproot ? al[i].root : NULL, &a->type);
            return;
        }
    }
}

/* Views computed as operands, held while later operands are computed: what
 * each views must still be there when the reader runs. */
typedef struct { Binding *r; uint32_t gen, pgen; bool deep; Span sp; } OFly;
static void fly_note(OFly *fl, uint32_t *n, OVal v, Span sp) {
    if (*n >= 32 || v.k != OM_VIEW || !v.root) return;
    OFly f = { v.root, v.root->osig_gen, v.root->osig_pgen, v.deep, sp };
    fl[(*n)++] = f;
}
static void fly_check(Os *os, const OFly *fl, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        const Binding *r = fl[i].r;
        /* (an operand that views a lambda a later operand hands on: the
         * lambda is then one with two holders) */
        if (r->osig_role == ROLE_OWNER && r->osig_moved != MV_NO && r->osig_gen == fl[i].gen &&
            !(fl[i].deep && r->osig_pgen != fl[i].pgen) && share_fn(os, r, fl[i].sp))
            continue;
        if ((r->osig_role == ROLE_OWNER && r->osig_moved != MV_NO) || r->osig_gen != fl[i].gen ||
            (fl[i].deep && r->osig_pgen != fl[i].pgen))
            refuse(os, fl[i].sp, "an operand views a value a later operand moves, assigns or changes",
                   r == &g_groot || r == &g_caproot ? NULL : r, NULL);
    }
}

/* (g_threads) the container `x` names is one no other thread reads. */
static bool confined_container(const Expr *x) {
    while (x) {
        if (x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
        else if (x->kind == EX_BORROW_IMMUT) x = x->as.borrow_immut_.expr;
        else if (x->kind == EX_BORROW_MUT) x = x->as.borrow_mut_.expr;
        else break;
    }
    if (!x || x->kind != EX_VAR || !x->as.var.binding) return false;
    const Binding *b = x->as.var.binding;
    if (b->is_global) return b->is_thread_local;
    if (b->osig_role == ROLE_VIEW && !b->osig_param_idx) b = b->osig_root;
    return b && b != &g_groot && b != &g_caproot && !b->is_global && b->osig_role == ROLE_OWNER;
}
/* The boxes made around a function-typed value (EX_POLY_TO_FAT) that are a
 * value the call's head may be: called once, then dropped by the base
 * compiler (TUR_CLOSURE_DROP), with nothing else holding them. */
#define HEAD_BOXES 16
static const Expr *g_head_box[HEAD_BOXES];
static uint32_t g_n_head_box;
static void head_boxes_collect(const Expr *x) {
    if (!x || g_n_head_box == HEAD_BOXES) return;
    switch (x->kind) {
    case EX_POLY_TO_FAT: g_head_box[g_n_head_box++] = x; return;
    case EX_IF: head_boxes_collect(x->as.if_.then_); head_boxes_collect(x->as.if_.else_or_null); return;
    case EX_LET: case EX_LETREC: head_boxes_collect(x->as.let_.body); return;
    case EX_ASCRIBE: head_boxes_collect(x->as.ascribe_.inner); return;
    case EX_DO: {
        uint32_t n = x->as.do_.n;
        while (n > 0 && x->as.do_.items[n - 1] && x->as.do_.items[n - 1]->kind == EX_DEFER) n--;
        if (n) head_boxes_collect(x->as.do_.items[n - 1]);
        return;
    }
    case EX_MATCH:
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++) head_boxes_collect(x->as.match_.arms[i].body);
        return;
    default: return;
    }
}
/* The `if`s and `match`es whose value a local that is only ever called may
 * be (walk_let), and the one being joined now.  Where two branches of one
 * are different parameters this function borrows, written plain as they
 * are in a generic function, `(let [h (if c f g)] (h x))`, the value is a
 * view of one of two that only the calls read, and a parameter outlives
 * them: neither is given up for it.  (With a box around each, in a
 * function that is not generic, the box is the local's: head_box.) */
#define CALLED_JOINS 16
static const Expr *g_called_join[CALLED_JOINS];
static uint32_t g_n_called_join;
static const Expr *g_join_x;
static void called_joins_collect(const Expr *x, int depth) {
    if (!x || depth > 16 || g_n_called_join == CALLED_JOINS) return;
    switch (x->kind) {
    case EX_IF:
        g_called_join[g_n_called_join++] = x;
        called_joins_collect(x->as.if_.then_, depth + 1);
        called_joins_collect(x->as.if_.else_or_null, depth + 1);
        return;
    case EX_MATCH:
        g_called_join[g_n_called_join++] = x;
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
            called_joins_collect(x->as.match_.arms[i].body, depth + 1);
        return;
    case EX_ASCRIBE: called_joins_collect(x->as.ascribe_.inner, depth + 1); return;
    default: return;
    }
}
static bool called_join_borrowed(const Binding *r) {
    return !r || (r->osig_param_idx && !r->is_mut && !r->is_global && r != &g_groot && r != &g_caproot);
}
/* Every value `x` may be is a box around a parameter this walk borrows, a
 * lambda written there, or a named function: the three a called-only local
 * can own outright (walk_let).  Anything else -- a local, a field, a
 * parameter this function takes over -- is a view on its path, and a value
 * owned on one path and a view on another is refused. */
static bool called_local_tails_ok(const Expr *x, int depth) {
    if (!x || depth > 16) return false;
    switch (x->kind) {
    case EX_POLY_TO_FAT: {
        const Expr *in = x->as.poly_to_fat_.inner;
        return in && in->kind == EX_VAR && in->as.var.binding && in->as.var.binding->osig_param_idx &&
               !in->as.var.binding->is_mut;
    }
    case EX_CLOSURE: return true;
    case EX_FN_TO_FAT: return x->as.fn_to_fat_.static_ok && !x->as.fn_to_fat_.inner_is_fat;
    case EX_IF:
        return x->as.if_.else_or_null && called_local_tails_ok(x->as.if_.then_, depth + 1) &&
               called_local_tails_ok(x->as.if_.else_or_null, depth + 1);
    case EX_ASCRIBE: return called_local_tails_ok(x->as.ascribe_.inner, depth + 1);
    case EX_MATCH:
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
            if (!called_local_tails_ok(x->as.match_.arms[i].body, depth + 1)) return false;
        return x->as.match_.n_arms != 0;
    default: return false;
    }
}
static bool head_box(const Expr *x) {
    for (uint32_t i = 0; i < g_n_head_box; i++) if (g_head_box[i] == x) return true;
    return false;
}

/* The call whose value a `let` binds to a local that is only ever called:
 * the one place a function-valued argument the call's value may be is bound
 * for it (fn_view below).  A local that is captured, handed on, stored,
 * assigned or returned would carry the argument past the hidden local's
 * scope, and nothing follows a function value there: `(let [f (pick c (adder
 * 1) (adder 2))] (fn [x] (f x)))` read freed memory when this was tried
 * for every reader. */
static const Expr *g_fnv_for;
typedef struct { const Binding *b; bool bad; } FnvUse;
static bool fnv_use_visit(const Expr *x, void *ud) {
    FnvUse *u = (FnvUse *)ud;
    if (!x || u->bad) return false;
    if ((x->kind == EX_VAR && x->as.var.binding == u->b) || (x->kind == EX_SET && x->as.set_.target == u->b)) {
        u->bad = true;
        return false;
    }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure) {
        const struct Closure *cl = x->as.closure_.closure;
        for (uint32_t i = 0; i < cl->n_captures; i++)
            if (cl->captures[i] == u->b) { u->bad = true; return false; }
    }
    if (x->kind == EX_CALL && !x->as.call_.ctor) {
        const Expr *h = x->as.call_.fn_expr;
        if ((!h && x->as.call_.fn_binding == u->b) || (h && h->kind == EX_VAR && h->as.var.binding == u->b)) {
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) fnv_use_visit(x->as.call_.args[i], ud);
            return false;
        }
    }
    cps_visit_children(x, fnv_use_visit, ud);
    return false;
}
static bool let_local_only_called(const Expr *l, uint32_t i) {
    FnvUse u = { l->as.let_.bindings[i].binding, false };
    if (!u.b || u.b->is_mut || u.b->is_mut_cell) return false;
    for (uint32_t j = i + 1; j < l->as.let_.n && !u.bad; j++) fnv_use_visit(l->as.let_.bindings[j].init, &u);
    if (!u.bad) fnv_use_visit(l->as.let_.body, &u);
    return !u.bad;
}
static OVal walk_call(Os *os, Expr **slot, SCtx ctx) {
    Expr *c = *slot;
    uint32_t n = c->as.call_.n_args;
    OTemp temps[64];
    uint32_t n_temps = 0, viewed_i = 0;
    OVal pass = OV_NONE, viewed = OV_NONE;
    bool have_viewed = false, multi_viewed = false;
    bool tr_res = tracked(os, &c->type);

    /* the function value called, when it is one: it has to stay alive while
     * it runs */
    OVal head = OV_NONE;
    if (c->as.call_.fn_expr) {
        g_head_walk = c->as.call_.fn_expr->kind == EX_VAR;
        g_call_head = g_head_walk;
        const Expr *hb0[HEAD_BOXES];
        uint32_t nhb0 = g_n_head_box;
        memcpy(hb0, g_head_box, sizeof hb0);
        g_n_head_box = 0;
        head_boxes_collect(c->as.call_.fn_expr);
        head = walk(os, &c->as.call_.fn_expr, SX_USE);
        memcpy(g_head_box, hb0, sizeof hb0);
        g_n_head_box = nhb0;
        g_head_walk = false;
        g_call_head = false;
    }
    else if (c->as.call_.fn_binding && !c->as.call_.fn_binding->is_global) {
        /* a local function value called by name is read like any other */
        Binding *hb = c->as.call_.fn_binding;
        if (os->n_vcaps) vcap_check(os, hb, c->span);
        if (hb->osig_role == ROLE_OWNER && hb->osig_moved != MV_NO) {
            if (held_live(os, hb)) { /* (the local that took it still holds it) */ }
            else if (!share_fn(os, hb, c->span)) refuse(os, c->span, "used after it was moved", hb, &hb->type);
        }
        else if (hb->osig_role == ROLE_VIEW) {
            view_check(os, hb, c->span, &hb->type);
            if (!hb->osig_param_idx) {
                head.k = OM_VIEW; head.root = hb->osig_root; head.deep = hb->osig_deep;
            }
        }
    }

    if (c->as.call_.ctor) {
        for (int late = 0; late < 2; late++)
            for (uint32_t i = 0; i < n; i++) {
                Expr **as = &c->as.call_.args[i];
                if (!*as) continue;
                bool keep = tracked(os, &(*as)->type) || fnish(*as);
                if ((keep && place_root(*as) != NULL) != (late == 1)) continue;
                (void)walk(os, as, keep ? (tr_res ? SX_STORE : SX_GIVE) : SX_USE);
            }
        return tr_res ? finish(os, slot, OV_OWNED, ctx) : OV_NONE;
    }
    uint32_t consumed, ret_params;
    uint8_t ret;
    bool opaque;
    bool known = callee_summary(os, c, &consumed, &ret, &ret_params, &opaque);
    bool c_null = g_cs_null;
    bool c_blind = known && g_cs_blind;
    /* (a function around such a call is no better than the call: `(defn
     * via [T] [(Tag T)] [w : T f] (tagf w f))` hands `f` back wherever an
     * instance of `tagf` does.  Without this its summary read "a new
     * value", and a caller freed the lambda it had handed over while the
     * call's value still was that lambda -- step 8, nineteenth part) */
    if (c_blind && os->cur && !os->cur->blind && os->cur->fd && os->cur->fd->body &&
        !getenv("TUR_OSIG_NO_BLIND_WRAPPER") &&
        !tv_word_kind(c->type.kind) && c->type.kind != TY_CSTR &&
        !tv_word_kind(os->cur->fd->body->type.kind) && os->cur->fd->body->type.kind != TY_CSTR) {
        if (g_trace)
            fprintf(stderr, "osig: blind %s: a call in it may hand a function argument back (line %u)\n",
                    fn_name(os->cur->fd->binding), (unsigned)c->span.line);
        os->cur->blind = true;
        g_changed = true;
    }
    uint32_t c_field = g_cs_field;
    uint32_t c_given = known ? g_cs_given : 0;
    bool viewed_whole = false;
    const Type *viewed_ty = NULL;
    bool c_sets, c_reads, res_g, c_perf, c_disc;
    call_effects(os, c, &c_sets, &c_reads, &res_g, &c_perf, &c_disc);
    Binding *c_gb = g_ce_gb;
    Binding *c_db = g_ce_db;
    bool c_dtop = g_ce_dtop || (c_disc && !g_ce_db);
    if (c_disc) { os->g_disc = true; gd_join(&os->g_disc_b, &os->g_disc_top, c_db, c_dtop); }
    if (head.k == OM_VIEW && head.deep && head.root) {
        if (head.root == &g_groot && (c_disc || c_sets))
            refuse(os, c->span, "a function is called out of a global container while the call may "
                                "change one (it could free the function while it runs)", NULL, NULL);
        else if (head.root != &g_groot && head.root->osig_volatile)
            refuse(os, c->span, "a function is called out of a local container a lambda may change",
                   head.root, NULL);
    }
    if (c_perf) os->performs = true;
    if (c_sets) os->g_sets = true;
    if (c_reads) os->g_reads = true;
    bool self_tail = false;
    for (uint32_t i = 0; i < os->n_tails; i++) if (os->tails[i] == c) self_tail = true;
    bool pass_one = known && ret == R_PARAM && ret_params && !(ret_params & (ret_params - 1));
    /* the callee's value views a parameter, and the call's own type is one
     * this pass does not follow (and can hold a pointer): the view leaves
     * unseen -- see where a function argument is given up, below */
    bool c_erased = known && !tr_res && ret != R_OWNED && ret != R_BOT && !tv_word_kind(c->type.kind) &&
                    c->type.kind != TY_CSTR && !getenv("TUR_OSIG_NO_ERASED_VIEW");
    /* (... by a function written outside the library: said as a leak.  A
     * library function that returns a handle -- `future-map`,
     * `session-spawn` -- hands the argument to a runtime that frees it
     * with the handle, and saying "never freed" there was wrong in 62
     * ordinary fixtures) */
    bool c_erased_user = false;
    if (c_erased && !c->as.call_.fn_expr) {
        const Binding *eb = loop_fn(c->as.call_.fn_binding);
        c_erased_user = eb && eb->is_global && !diag_file_is_stdlib(eb->span.file_id);
    }
    bool leaf_pred = known && !opaque && leaf_predicate(c);
    Binding *aroot[32];
    memset(aroot, 0, sizeof aroot);
    /* what each argument views, for alias_args: one container handed for
     * two parameters */
    OVal al[32];
    memset(al, 0, sizeof al);
    /* the parameters the callee discards parts of */
    uint32_t c_inval = 0;
    bool res_deep = true;
    OVal ival[32];
    uint32_t n_ival = 0;
    OFly fly[32];
    uint32_t n_fly = 0;
    /* who frees what the callee discards: the operation itself, once
     * patched (leaf_disc); code already patched to (code_disc); nobody */
    bool leaf_disc = false, code_disc = false, have_a0 = false;
    OVal a0 = OV_NONE;
    {
        const Binding *fb = loop_fn(c->as.call_.fn_binding);
        bool direct = !dyn_dict(c) && !c->as.call_.fn_expr && fb && fb->is_global &&
                      !fb->closure_fn_binding && !gvar_fn(fb);
        uint8_t jr;
        uint32_t jp;
        bool jg;
        if (dyn_dict(c) && dict_join(os, c, &jr, &jp, &jg)) c_inval = 0;   /* (no instance discards) */
        else if (!direct) { c_inval = g_unk_inval ? ~0u : 0; code_disc = true; }
        else if (leaf_is_discard(fn_name(fb))) { c_inval = 1u; leaf_disc = true; }
        else if (fn_has_body(fb)) {
            OsFn *f = fn_register(fb->source_fn_def, false);
            if (f) { c_inval = f->inval >> call_off(c); res_deep = f->ret_deep || f->opaque; code_disc = !f->opaque; }
            if (f && f->frees && !f->opaque) os->frees = true;
        }
        if (direct && leaf_is_free(fn_name(fb))) os->frees = true;
    }
    /* (a named function handed straight to a parameter the callee only
     * calls: OPLink.  Every argument is noted, so that whatever else
     * reaches the parameter is known too) */
    uint32_t linked_m = 0;
    for (uint32_t i = 0; known && !opaque && i < n && i < 32; i++)
        if (c->as.call_.args[i] && plink_note(c, i + call_off(c))) linked_m |= 1u << i;
    /* (which arguments are walked last is settled before any is walked: a
     * walk may put a hidden local where an earlier operand stood -- hole 30) */
    uint32_t late_m = 0, late_gen[32];
    for (uint32_t i = 0; known && i < n && i < 32; i++) {
        Expr *a = c->as.call_.args[i];
        if (a && (consumed & (1u << i)) && tracked(os, &a->type) && place_root(a)) {
            late_m |= 1u << i;
            late_gen[i] = place_root(a)->osig_gen;
        }
    }
    for (int late = 0; late < 2; late++)
    for (uint32_t i = 0; i < n; i++) {
        Expr **as = &c->as.call_.args[i];
        if (!*as) continue;
        uint32_t bit = i < 32 ? 1u << i : 0;
        bool takes = known && (consumed & bit);
        /* (hole 21: the callee frees what it takes over, and a function
         * value's data is only freeable when it is a box) */
        if (takes && !os->dry && late == 0) osig_mark_own_slot(*as);
        Binding *pr = (late_m & bit) ? place_root(*as) : NULL;
        if (((late_m & bit) != 0) != (late == 1)) continue;
        if (pr && pr->osig_gen != late_gen[i])
            /* (it is read last, so it would hand over the new value where
             * the program hands over the old one) */
            refuse(os, (*as)->span, "an argument assigns a local an earlier argument hands over", pr, NULL);
        if (pr) {
            /* (walked last: no other argument's value may still view it) */
            for (uint32_t j = 0; j < 32; j++)
                if (aroot[j] == pr)
                    refuse(os, (*as)->span, "an argument views a local another argument hands over", pr,
                           NULL);
        }
        if ((*as)->kind == EX_ASCRIBE && (*as)->as.ascribe_.inner && !tracked(os, &(*as)->type) &&
            tracked(os, &(*as)->as.ascribe_.inner->type)) {
            /* A cast to a plain word on the way into a callee hands the
             * value to nobody -- unless the callee is known to take it as
             * what it is.  Two callees are:
             *  - a library predicate (leaf_predicate), which reads the word (a
             *    function value too, when the predicate declares it `^borrow`:
             *    the comparator `(.eq? v w)` makes for two vectors of
             *    vectors is then freed after the call);
             *  - a function with a body whose own parameter has the value's
             *    type.  A call written before the callee's definition is
             *    typed that way (`(show (thead cs))` above `(defn show [t :
             *    Tree] ...)`): the cast is how the word travels, and the
             *    callee's summary says what happens to the parameter. */
            bool through = leaf_pred && !(c_given & bit);
            const Binding *tfb = loop_fn(c->as.call_.fn_binding);
            if (!through && known && !opaque && !dyn_dict(c) && !c->as.call_.fn_expr && tfb &&
                tfb->is_global && !tfb->closure_fn_binding && fn_has_body(tfb) && !call_off(c)) {
                const FnDef *tf = tfb->source_fn_def;
                const Binding *tp = i < tf->n_params ? tf->params[i] : NULL;
                through = tp && !tf->is_variadic && tp->type.kind != TY_TYVAR &&
                          tracked(os, &tp->type) &&
                          type_eq(tp->type, (*as)->as.ascribe_.inner->type);
            }
            if (through) as = &(*as)->as.ascribe_.inner;
        }
        /* (a function value the callee hands straight back is the call's
         * value: it goes where the call's value goes, below) */
        bool fn_pass = fnish(*as) && !takes && !opaque && !(c_given & bit) && pass_one &&
                       (ret_params & bit) && tr_res;
        /* (a function value a call made, handed to a callee whose value is
         * this argument or another -- `(pick c (adder 1) (adder 2))`: as a
         * container there, the call's value views it and whoever reads the
         * value binds it.  It was given up, with nothing said: 48 B a call,
         * with the flag or without; generator seeds 112 and 113.  Step 8,
         * twenty-fourth part.) */
        bool fn_view = false;
        {
            static int no_fv = -1;
            if (no_fv < 0) no_fv = getenv("TUR_OSIG_NO_FN_VIEW_TEMP") != NULL;
            if (!no_fv && fnish(*as) && !fn_pass && known && !takes && !opaque && !(c_given & bit) && tr_res &&
                ret == R_PARAM && (ret_params & bit) && !c_blind && !c_erased && !self_tail && i < 32 &&
                !(linked_m & bit) && !n_temps && c == g_fnv_for && c->type.kind == TY_FN && c->type.as.fn.boxed) {
                Expr **vs = as;
                for (int d = 0; d < 8; d++) {
                    Expr *w = *vs;
                    if (w->kind == EX_POLY_WRAP && w->as.poly_wrap_.inner) vs = &w->as.poly_wrap_.inner;
                    else if (w->kind == EX_ASCRIBE && w->as.ascribe_.inner &&
                             type_eq(w->type, w->as.ascribe_.inner->type)) vs = &w->as.ascribe_.inner;
                    else break;
                }
                bool fat0 = g_fat_dst;
                g_fat_dst = false;
                fn_view = (*vs)->kind == EX_CALL && fn_arg_temp_ok(os, *vs);
                /* (EXPERIMENT, step 8's twenty-eighth part: or a lambda
                 * written in place that captures -- `((pick c (fn [x] (+ x
                 * a)) (fn [x] (+ x b))) 4)` gave both up, 48 B a call with
                 * the flag or without: probes n760, n764.
                 * TUR_OSIG_NO_FN_VIEW_LAMBDA) */
                if (!fn_view && !getenv("TUR_OSIG_NO_FN_VIEW_LAMBDA") && (*vs)->kind == EX_CLOSURE &&
                    (*vs)->type.kind == TY_FN && (*vs)->type.as.fn.boxed && (*vs)->as.closure_.closure &&
                    (*vs)->as.closure_.closure->n_captures > 0 && user_fn(os) && scope_end_once(os))
                    fn_view = true;
                g_fat_dst = fat0;
                if (fn_view) {
                    fnv_add(*vs);
                    as = vs;
                    if (g_trace && !os->dry)
                        fprintf(stderr, "osig: fn-arg-viewed|%s|%u\n",
                                os->cur ? fn_name(os->cur->fd->binding) : "(top)", (unsigned)(*as)->span.line);
                }
            }
        }
        if (fnish(*as) && !fn_pass && !fn_view) {
            /* one the callee's value may hold or view otherwise, or one an
             * indirect callee takes as a plain word, is given up: what it
             * captured must outlive this scope */
            bool back = known && tr_res && (ret_params & bit) && ret != R_OWNED && ret != R_BOT;
            if (!known && i < 32 && erased_fn_param(c, i)) back = true;
            /* (and one handed to a callee whose result nothing was noted
             * about, where the call's value can be or hold a function: a
             * typeclass method `(tagf [w f] f)` hands `f` back packed in a
             * new box over the caller's captured data.  The eighteenth part
             * kept an unnamed argument from being bound and freed; a named
             * local was still freed where its scope ended, under a value
             * that had left it -- step 8, nineteenth part;
             * TUR_OSIG_NO_BLIND_GIVE) */
            if (known && c_blind && ty_can_hold_fn(&c->type) && !getenv("TUR_OSIG_NO_BLIND_GIVE")) back = true;
            /* (and one the callee's value views, where the call's own type
             * is one this pass does not follow: `(defn idp [^fat f : (fn
             * [int] int)] : ptr<void> f)` hands its parameter back as a bare
             * pointer.  The summary says so -- the body's type is the
             * function's --, but nobody followed the pointer: `(let [g
             * (adder i)] (idp g))` as a function's value freed `g` under the
             * pointer that had left.  Not where the call's value is a number
             * or a string, which holds no function: a summary that says
             * "may view" of an `int` result is only being careful, and
             * giving the argument up there took fixture
             * fn-param-passed-through-fn-value from refused to leaking.
             * Probes n666..n669; step 8, twentieth part;
             * TUR_OSIG_NO_ERASED_VIEW) */
            if (c_erased && (ret_params & bit)) back = true;
            /* A plain function-typed parameter (a {code, data} pair) handed to a
             * callee nobody here has read: a lambda may keep it (keep_fat_param),
             * through a box minted over the pair that its mark does not reach
             * past -- the data is still the caller's.  So it may be kept. */
            bool pair_hand = !takes && (!known || (c_given & bit)) && plain_fn_pair(*as);
            if (pair_hand) {
                const Expr *pa = (*as)->kind == EX_POLY_TO_FAT ? (*as)->as.poly_to_fat_.inner : *as;
                Binding *gp = pa->as.var.binding;
                bool lam = os->cur && (os->cur->is_closure || os->cur->is_method ||
                                       (os->cur->fd->binding && os->cur->fd->binding->is_lifted_lambda));
                if (gp->osig_role == ROLE_OWNER) {
                    /* (taken over -- a method read as `^own` there: handed on) */
                } else if (gp->osig_param_idx && gp->osig_param_idx <= 32 && os->cur && !lam) {
                    os->pinned |= 1u << (gp->osig_param_idx - 1);
                    gp->osig_given = true;
                } else if (os->cur && os->cur->is_method) {
                    /* (an instance method: taken as written `^own`, so its
                     * callers hand the lambda over) */
                    consume_param(os, gp, (*as)->span, &gp->type);
                } else {
                    refuse(os, (*as)->span, "a borrowed parameter is kept", gp, &gp->type);
                }
            }
            /* (a callee that only may keep it: so may this function -- a
             * parameter of it is not taken over, as for a container below) */
            g_link_walk = (linked_m & bit) != 0;
            bool take0 = g_take_slot;
            g_take_slot = takes;
            /* (given up because the callee hands it back as a bare pointer:
             * said, as nothing else can free it -- probes n666 to n669) */
            bool back_erased = !takes && !opaque && c_erased_user && (ret_params & bit);
            int why0 = g_gu_why;
            if (back_erased) g_gu_why = GU_BACK;
            /* (asked of a `match` before the walk: the walk of one whose
             * arm moves the lambda out of what was matched rewrites the
             * other arms to free the rest of it, and they are no longer
             * calls to look at) */
            bool match_ok = fn_arg_match(*as) && fn_arg_temp_ok(os, fn_arg_match(*as));
            /* (an argument that is itself a call whose value is one of its
             * own arguments -- `(app (pick 5 (adder 3) (adder 4)) 8)`:
             * asked to have those bound, as a `let` whose local is only
             * called asks (g_fnv_for), where this callee only reads the
             * parameter.  Unasked they were given up with nothing said:
             * 24 B, with the flag or without; the generator's seed 167
             * program 39, probe n758; step 8, twenty-eighth part.
             * TUR_OSIG_NO_FN_ARG_VIEW_TEMP) */
            static int no_av = -1;
            if (no_av < 0) no_av = getenv("TUR_OSIG_NO_FN_ARG_VIEW_TEMP") != NULL;
            const Expr *fnv_in = NULL;
            if (!no_av && known && !takes && !opaque && !back && !pair_hand && !(c_given & bit) && !self_tail &&
                !have_viewed && !back_erased && user_fn(os)) {
                const Expr *w = *as;
                for (int d = 0; w && d < 8; d++) {
                    if (w->kind == EX_POLY_WRAP && w->as.poly_wrap_.inner) w = w->as.poly_wrap_.inner;
                    else if (w->kind == EX_ASCRIBE && w->as.ascribe_.inner &&
                             type_eq(w->type, w->as.ascribe_.inner->type)) w = w->as.ascribe_.inner;
                    else break;
                }
                if (w && w->kind == EX_CALL && !w->as.call_.ctor && w->type.kind == TY_FN && w->type.as.fn.boxed)
                    fnv_in = w;
            }
            const Expr *fnv_out = g_fnv_for;
            if (fnv_in) g_fnv_for = fnv_in;
            OVal fv = walk(os, as, takes ? SX_STORE : (opaque || back) ? SX_GIVE
                                   : ((c_given & bit) || pair_hand) ? SX_HAND : SX_ARG);
            g_fnv_for = fnv_out;
            g_gu_why = why0;
            /* (not a function value that captures nothing: it owns nothing --
             * fixture opaque-tyvar-through-wrapper-fn hands one to its own
             * inline C and is clean) */
            if (back_erased && fv.k == OM_OWNED && !fn_tails_const(*as, 0)) warn_arg_back(os, (*as)->span);
            g_take_slot = take0;
            g_link_walk = false;
            /* (the argument as it stands after the walk, which may have put
             * a hidden local in its place) */
            if (takes && !os->dry) {
                const Expr *pa = *as;
                while (pa && (pa->kind == EX_ASCRIBE || pa->kind == EX_POLY_WRAP))
                    pa = pa->kind == EX_ASCRIBE ? pa->as.ascribe_.inner : pa->as.poly_wrap_.inner;
                if (pa && pa->kind == EX_VAR && pa->as.var.binding && fn_bind(pa->as.var.binding) &&
                    !pa->as.var.binding->is_global && !pa->as.var.binding->is_param)
                    pa->as.var.binding->osig_fn_to_callee = true;
            }
            garg_check(os, c_sets, c_disc, fv, (*as)->span);
            fly_note(fly, &n_fly, fv, (*as)->span);
            /* A lambda a call made, that this callee only calls and nobody
             * else was handed: a hidden local, whose scope frees it (see
             * fn_arg_temp_ok).  Not where binding it could refuse what is
             * accepted today: an operand before it that cannot be bound in
             * order, or a later one the call's value may view (that one is
             * bound by whoever reads the value, ahead of this). */
            /* (a function value on its way into a plain function-typed
             * parameter is wrapped for it: the wrapper stays, what it
             * wraps is bound -- as hoist_fresh_closure does) */
            Expr **fs = as;
            for (int d = 0; d < 8; d++) {
                Expr *w = *fs;
                if (w->kind == EX_POLY_WRAP && w->as.poly_wrap_.inner) fs = &w->as.poly_wrap_.inner;
                else if (w->kind == EX_ASCRIBE && w->as.ascribe_.inner &&
                         type_eq(w->type, w->as.ascribe_.inner->type)) fs = &w->as.ascribe_.inner;
                else break;
            }
            g_fat_dst = false;
            {
                const Binding *db = loop_fn(c->as.call_.fn_binding);
                uint32_t pi = i + call_off(c);
                if (!dyn_dict(c) && !c->as.call_.fn_expr && db && db->is_global && !db->closure_fn_binding &&
                    fn_has_body(db) && db->source_fn_def && pi < db->source_fn_def->n_params) {
                    const Binding *dp = db->source_fn_def->params[pi];
                    g_fat_dst = dp && dp->is_fat && !dp->is_poly_fn;
                }
            }
            if (g_trace && !os->dry && user_fn(os))
                fprintf(stderr, "osig: fn-arg|%u|known %d takes %d opaque %d back %d pair %d given %d tail %d viewed %d k %d ok %d kind %d\n",
                        (unsigned)(*as)->span.line, (int)known, (int)takes, (int)opaque, (int)back, (int)pair_hand,
                        (int)((c_given & bit) != 0), (int)self_tail, (int)have_viewed, (int)fv.k,
                        (int)fn_arg_temp_ok(os, *fs), (int)(*fs)->kind);
            if (g_trace && !os->dry && user_fn(os) && fnish(*fs))
                fprintf(stderr, "osig: fn-arg-res|%u|ret %d params %x type %d tr %d\n", (unsigned)(*as)->span.line,
                        (int)ret, (unsigned)ret_params, (int)c->type.kind, (int)tr_res);
            /* (nor where the call's value may be the lambda and the summary
             * cannot say so: a value that is a view of nobody it can name --
             * `(gen-unwrap (gen-next (gen [] (yield ((fn [] x))))))` hands
             * `x` back through a generator -- of a type that can hold one.
             * `((gbody (mk false)))` then called the lambda after the call
             * that returned it had freed it: fixture
             * generator-thunk-call-site-carrier, probe n656) */
            bool res_holds = (tr_res || c->type.kind == TY_FN || c->type.kind == TY_TYVAR ||
                              c->type.kind == TY_PTR_VOID) &&
                             (ret == R_VIEW || ret == R_MIXED);
            /* (or where the summary saw no value produced at all, and the
             * call's value is more than a number: the callee's own result
             * type is one this pass does not follow -- `(arr [f] f)` of
             * `Arrow [(->)]` is declared `(a b c)` -- so it never noted that
             * the parameter is handed back.  `(arr (mk-add 7))` freed the
             * lambda the call's value was: probe n658, and with a lambda
             * written in place fixture arrow-instance-closure-capture;
             * step 8, eighteenth part) */
            static int no_blind = -1;
            if (no_blind < 0) no_blind = getenv("TUR_OSIG_NO_BLIND_RESULT") != NULL;
            if (!no_blind && (ret == R_BOT || c_blind) && !tv_word_kind(c->type.kind) && c->type.kind != TY_CSTR)
                res_holds = true;
            /* A named function, or a lambda that captures nothing, on its
             * way into a `^fat` parameter is packed into a 24-byte box.  The
             * base compiler leaves that box to the callee -- a lambda there
             * that captures the parameter frees it -- unless it has proven
             * the callee neither keeps nor drops it, and then the box is a
             * constant or lives in the call's frame (fn_to_fat_.static_ok,
             * stack_ok).  This pass has a callee's lambda borrow a parameter
             * the callee borrows (sixteenth part), so where the summary says
             * "only read" nobody was left to free the box: 24 B a call,
             * probe n657, fixtures sx2-dfs-driver and
             * self-recursive-goal-into-fat-sink.  The summary is that proof.
             * (not a self tail call: the turn's frame is the next turn's) */
            {
                static int no_sb = -1;
                if (no_sb < 0) no_sb = getenv("TUR_OSIG_NO_FAT_ARG_STACK") != NULL;
                Expr *w = *fs;
                if (!no_sb && known && !takes && !opaque && !back && !res_holds && !pair_hand && !(c_given & bit) &&
                    !(linked_m & bit) && !self_tail && fv.k == OM_OWNED && w->kind == EX_FN_TO_FAT &&
                    !w->as.fn_to_fat_.inner_is_fat && !w->as.fn_to_fat_.stack_ok && user_fn(os) &&
                    (!os->dry || os->gen_apply) && g_final) {
                    w->as.fn_to_fat_.static_ok = true;
                    w->as.fn_to_fat_.stack_ok = true;
                    if (g_trace)
                        fprintf(stderr, "osig: fat-arg-box-borrowed|%s|%u\n",
                                os->cur ? fn_name(os->cur->fd->binding) : "(top)", (unsigned)(*as)->span.line);
                }
            }
            if (known && !takes && !opaque && !back && !res_holds && !pair_hand && !(c_given & bit) && !self_tail &&
                !have_viewed && fv.k == OM_OWNED && n_temps < 24 &&
                (fn_arg_temp_ok(os, *fs) || (match_ok && fn_arg_match(*fs))) &&
                !fn_arg_later_viewed(os, c, i, n, tr_res && ret != R_OWNED && ret != R_BOT ? ret_params : 0) &&
                order_before_can(c->as.call_.args, i, late_m, n_temps, 63)) {
                g_fn_temp = true;
                /* (the wrapper computes nothing else: what runs before the
                 * lambda is the operands before this one) */
                order_before(os, c->as.call_.args, i, late_m, as, NULL, 0, temps, &n_temps, 63);
                OTemp t = temp_open(os, fs);
                g_fn_temp = false;
                temps[n_temps++] = t;
                /* (every arm is a call whose value is a handle, whatever
                 * the join around them is typed: the local holds a handle,
                 * and both backends ask that of a lambda they free) */
                if (!os->dry && t.b && t.b != &g_dry_owner && t.b->type.kind == TY_FN) {
                    t.b->type.as.fn.boxed = true;
                    if ((*fs)->kind == EX_VAR && (*fs)->type.kind == TY_FN) (*fs)->type.as.fn.boxed = true;
                }
                if (g_trace && !os->dry)
                    fprintf(stderr, "osig: fn-arg-bound|%s|%u\n", os->cur ? fn_name(os->cur->fd->binding) : "(top)",
                            (unsigned)(*as)->span.line);
            } else if (fnv_in && !res_holds && !have_viewed && fv.k == OM_VIEW && fv.temp && n_temps < 24 &&
                       !fn_arg_later_viewed(os, c, i, n, tr_res && ret != R_OWNED && ret != R_BOT ? ret_params : 0) &&
                       order_before_can(c->as.call_.args, i, late_m, n_temps, 63)) {
                /* (the temporary the argument's value views: fnv_in) */
                Expr **ts = fv.temp;
                order_before(os, c->as.call_.args, i, late_m, ts, NULL, 0, temps, &n_temps, 63);
                OTemp t = temp_open(os, ts);
                temps[n_temps++] = t;
                if (!os->dry && t.b && t.b != &g_dry_owner && t.b->type.kind == TY_FN) {
                    t.b->type.as.fn.boxed = true;
                    if ((*ts)->kind == EX_VAR && (*ts)->type.kind == TY_FN) (*ts)->type.as.fn.boxed = true;
                }
                if (g_trace && !os->dry)
                    fprintf(stderr, "osig: fn-arg-view-bound|%s|%u\n",
                            os->cur ? fn_name(os->cur->fd->binding) : "(top)", (unsigned)(*as)->span.line);
            }
            continue;
        }
        if (!tracked(os, &(*as)->type) && !fn_pass && !fn_view) { (void)walk(os, as, SX_USE); continue; }
        /* this pass decides who frees a tracked argument of a known callee:
         * the base compiler's own "free this fresh box once the reader has
         * returned" mark on it would make two owners */
        /* (only where it will free it: a fresh value of a type this pass
         * has no free for -- an erased `(Result int E)` box, `E` not yet
         * fixed -- is never bound here (temp_binds), so taking the mark off
         * left nobody to free it: `(ok? (ok 1))` leaked the box with the
         * flag and not without) */
        if ((takes || (!opaque && !(c_given & bit) && temp_binds(os, *as))) && !os->dry) unstamp(*as);
        if (takes) { (void)walk(os, as, SX_STORE); continue; }
        /* (or the callee hands it back typed as a bare pointer -- `(defn idv
         * [v : (Vec int)] : ptr<void> v)`: as handed to code nobody read.
         * `(let [v (vec-of i 2 3)] (idv v))` as a function's value freed
         * `v` under the pointer: probe n670, and n671 with the library's
         * `map-hamt`.  It costs a map whose trie is read inside the map's
         * own scope: fixture owned-maps-local-dropped-kept was clean and
         * leaks 128 B with a warning.  A bare pointer only: a getter
         * whose value is an element of a type this pass does not follow,
         * `(vec-get v 0)` of a vector of plain structs, views its argument
         * too, and that view is a copy -- with every such type here, 94
         * programs emitted different C and 24 more were refused) */
        if (opaque || (c_given & bit) ||
            (c_erased && (ret_params & bit) && c->type.kind == TY_PTR_VOID)) {
            int why0 = g_gu_why;
            bool back_erased = !opaque && !(c_given & bit) && c_erased_user;
            if (back_erased) g_gu_why = GU_BACK;
            OVal ov = walk(os, as, SX_HAND);
            if (i < 32) al[i] = ov;
            g_gu_why = why0;
            if (back_erased && ov.k == OM_OWNED && !holds_nothing(*as)) warn_arg_back(os, (*as)->span);
            garg_check(os, c_sets, c_disc, ov, (*as)->span);
            fly_note(fly, &n_fly, ov, (*as)->span);
            if ((c_inval & bit) && n_ival < 32 && elems_tracked(os, &(*as)->type)) ival[n_ival++] = ov;
            if ((c_inval & bit) && elems_tracked(os, &(*as)->type)) {
                if (i == 0) { a0 = ov; have_a0 = true; }
                if (code_disc && ov.k == OM_VIEW && !ov.temp) eop_add(os, NULL, ov, EOP_CODE, (*as)->span);
            }
            continue;
        }
        if (pass_one && (ret_params & bit) && tr_res) {
            pass = walk(os, as, ctx == SX_DISCARD ? SX_USE : ctx);
            if (i < 32) al[i] = pass;
            garg_check(os, c_sets, c_disc, pass, (*as)->span);
            if (!consuming(ctx)) fly_note(fly, &n_fly, pass, (*as)->span);
            if ((c_inval & bit) && n_ival < 32 && elems_tracked(os, &(*as)->type)) ival[n_ival++] = pass;
            if ((c_inval & bit) && elems_tracked(os, &(*as)->type)) {
                if (i == 0) { a0 = pass; have_a0 = true; }
                if (code_disc && pass.k == OM_VIEW && !pass.temp)
                    eop_add(os, NULL, pass, EOP_CODE, (*as)->span);
            }
            if (i < 32 && pass.k == OM_VIEW) aroot[i] = pass.root;
            continue;
        }
        OVal v = walk(os, as, SX_ARG);
        if (i < 32) al[i] = v;
        garg_check(os, c_sets, c_disc, v, (*as)->span);
        fly_note(fly, &n_fly, v, (*as)->span);
        if ((c_inval & bit) && n_ival < 32 && elems_tracked(os, &(*as)->type)) ival[n_ival++] = v;
        if ((c_inval & bit) && elems_tracked(os, &(*as)->type)) {
            if (i == 0) { a0 = v; have_a0 = true; }
            if (code_disc && v.k == OM_VIEW && !v.temp) eop_add(os, NULL, v, EOP_CODE, (*as)->span);
        }
        if (i < 32 && v.k == OM_VIEW) aroot[i] = v.root;
        /* (... or the local tail_args_bind bound a fresh argument to) */
        bool ta_fresh = v.k == OM_VIEW && !v.temp && v.whole && ta_local(v.root) &&
                        v.root->osig_role == ROLE_OWNER;
        if (self_tail && i < 32 && (v.k == OM_OWNED || (v.k == OM_VIEW && v.temp) || ta_fresh) &&
            i + call_off(c) < os->cur->fd->n_params && os->cur->fd->params[i + call_off(c)] &&
            os->cur->fd->params[i + call_off(c)]->osig_param_idx) {
            /* a fresh value handed to the next turn of a loop: the function
             * has to own that parameter, or the loop is not one */
            uint32_t tbit = 1u << (i + call_off(c));
            if (i + call_off(c) < 32 && !(os->cur->tail_owned & tbit)) os->cur->tail_owned |= tbit;
            consume_param(os, os->cur->fd->params[i + call_off(c)], (*as)->span, NULL);
        }
        bool views = known && tr_res && ret != R_OWNED && ret != R_BOT && (ret_params & bit);
        if (views && have_viewed) {
            /* the value may view a second argument.  A fresh one beside a
             * fresh first is bound and freed with it (cot_add); any other is
             * one this walk cannot name, and is never freed here */
            Expr **xs = v.k == OM_OWNED ? as : (v.k == OM_VIEW ? v.temp : NULL);
            multi_viewed = true;
            /* (bound together ahead of the call: nothing between the two
             * may depend on when it runs -- hole 30) */
            bool between = xs && viewed.temp && pure_path(c->as.call_.args[viewed_i], *viewed.temp) &&
                           pure_path(*as, *xs);
            for (uint32_t j = viewed_i + 1; between && j < i; j++)
                if (c->as.call_.args[j] && !order_free(c->as.call_.args[j])) between = false;
            if (between && cot_ok(os, viewed.temp, xs)) {
                if (!os->dry) cot_add(viewed.temp, xs);
                continue;
            }
            g_give_span = (*as)->span;
            g_gu_why = GU_EITHER;
            give(os, v);
            g_gu_why = 0;
            if (xs && !holds_nothing(*as)) warn_arg_given_up(os, (*as)->span);
            continue;
        }
        bool is_viewed = views && !have_viewed;
        if (is_viewed && (v.k == OM_OWNED || (v.k == OM_VIEW && v.temp))) {
            /* the value views a fresh argument: whoever reads the value
             * binds the argument (it has to outlive the call) */
            if (n_temps)
                /* (...ahead of what this call bound for an earlier one) */
                order_refuse(os, (*as)->span, NULL);
            have_viewed = true;
            viewed_i = i;
            viewed_whole = v.k == OM_OWNED;
            viewed_ty = &(*as)->type;
            viewed.k = OM_VIEW; viewed.root = NULL; viewed.whole = false; viewed.deep = false;
            viewed.field = 0;
            viewed.temp = v.k == OM_OWNED ? as : v.temp;
            continue;
        }
        if (v.k == OM_OWNED && n_temps < 24) {
            /* a fresh value the callee only reads: a hidden owner */
            order_before(os, c->as.call_.args, i, late_m, as, have_viewed ? viewed.temp : NULL, viewed_i,
                         temps, &n_temps, 63);
            OTemp t = temp_open(os, as);
            temps[n_temps++] = t;
            v.k = OM_VIEW; v.root = t.b; v.whole = true; v.temp = NULL;
        } else if (v.k == OM_VIEW && v.temp && n_temps < 24) {
            Expr **ts = v.temp;
            order_before(os, c->as.call_.args, i, late_m, ts, have_viewed ? viewed.temp : NULL, viewed_i,
                         temps, &n_temps, 63);
            OTemp t = temp_open(os, ts);
            temps[n_temps++] = t;
            v.root = t.b; v.temp = NULL;
        }
        if (is_viewed) {
            have_viewed = true;
            viewed_i = i;
            viewed = v;
            viewed_whole = v.k == OM_VIEW && v.whole && v.root && !v.temp;
            viewed_ty = &(*as)->type;
        }
    }
    fly_check(os, fly, n_fly);
    bool c_capd = call_cap_disc(os, c);
    alias_args(os, c, al, n, c_inval, c_disc, c_db, c_dtop, c_capd);
    if (c_capd) os->cap_disc = true;
    /* the callee runs once every argument is computed: what it discards is
     * gone from here on */
    for (uint32_t i = 0; i < n_ival; i++) inval_arg(os, ival[i]);
    OVal r = OV_NONE;
    r.deep = true;
    if (!tr_res && known && !opaque && n >= 1 && al[0].k == OM_VIEW && !al[0].temp && al[0].root &&
        word_cast_of_leaf_read(c)) {
        g_erased_read = al[0];
        g_erased_read.whole = false;
        g_erased_read.deep = true;
        g_erased_read.field = 0;
    } else if (!tr_res && known && !opaque && n >= 1 &&
               (al[0].k == OM_OWNED || (al[0].k == OM_VIEW && al[0].temp)) && word_cast_of_leaf_read(c))
        g_erased_temp = true;
    if (tr_res) {
        if (!known) r = OV_OWNED;                 /* a function value's result */
        else if (opaque) r.k = OM_VIEW;
        else if (ret == R_BOT) { r.k = OM_BOT; r.nul = c_null; }
        else if (ret == R_OWNED) r = OV_OWNED;
        else if (pass_one) r = pass;
        else if (ret == R_MIXED) r.k = OM_VIEW;
        else if (have_viewed) {
            r = viewed;
            r.k = OM_VIEW;
            r.whole = false;
            r.deep = res_deep;
            r.field = 0;
            /* a getter: the value is exactly one part of the argument, so it
             * can move out of an argument that ends here */
            if (multi_viewed) {
                /* (one of two arguments: not exactly a part of the first) */
            } else if (viewed_whole && viewed_ty && c_field && c_field <= 31 && !borrowy(viewed_ty) &&
                (osig_struct_owned_fields(os->e, viewed_ty) & (1u << (c_field - 1)))) {
                r.field = c_field;
                r.deep = false;
            } else if (viewed_whole && viewed_ty && c_field == FLD_PAYLOAD && !viewed.temp &&
                       option_like(os, viewed_ty)) {
                /* the one payload of a sum with no box of its own is all of it */
                r.whole = true;
                r.deep = false;
            }
            if (res_g) {
                /* ... or a global, on another path of the callee: a view of
                 * the global (it goes stale as one), and the argument it may
                 * be instead is never freed here */
                g_give_span = c->span;
                g_gu_why = GU_EITHER;
                give(os, viewed);
                g_gu_why = 0;
                r.root = &g_groot;
                r.g = c_gb;
                r.temp = NULL;
                r.whole = false;
                r.field = 0;
                r.deep = true;
            }
        } else r.k = OM_VIEW;
    }
    /* every container owns its elements: an operation that discards some
     * frees them */
    if (!(os->cur && os->cur->opaque) &&
        (!g_threads || (c->as.call_.n_args && confined_container(c->as.call_.args[0])))) {
        /* (of a container some name holds: decided when the function's walk
         * is over, eops_settle; of a fresh one: now) */
        if (leaf_disc && have_a0 && a0.k == OM_VIEW && !a0.temp) eop_add(os, c, a0, EOP_ELEM, c->span);
        else if (!os->dry) (void)osig_patch_elem_op(os->e, c);
    }
    if (c_sets || c_reads || c_disc) os->g_touch++;
    if (c_sets) g_groot.osig_gen = ++g_gen_ctr;
    if (c_disc) g_groot.osig_pgen = ++g_gen_ctr;
    /* (a lambda it runs may discard from a variable this one captured too) */
    if (c_capd) g_caproot.osig_pgen = ++g_gen_ctr;
    {
        /* a loop reads what it captured, at each call -- while it runs, so
         * after its arguments were computed (one may move what it captured)
         * and after anything it assigns or discards itself */
        const struct Closure *lcl = call_loop_closure(c);
        for (uint32_t k = 0; lcl && k < lcl->n_captures; k++) {
            Binding *cap = lcl->captures[k];
            if (!cap || cap->is_global || !tracked(os, &cap->type)) continue;
            if (cap->osig_role == ROLE_OWNER && cap->osig_moved != MV_NO)
                refuse(os, c->span, "a loop reads what it captured after it was moved", cap, &cap->type);
            else if (cap->osig_role == ROLE_VIEW)
                view_check(os, cap, c->span, &cap->type);
        }
        /* its value is the one variable it captured that it hands back:
         * what reading that variable here would be */
        const OsFn *lf = lcl ? fn_find(lcl->fn) : NULL;
        Binding *cap = (lf && tr_res && !opaque && ret_one_cap(lf)) ? lf->ret_cap : NULL;
        if (cap && r.k == OM_VIEW && !r.root && !r.temp) {
            if (cap->osig_role == ROLE_BOT) { r.k = OM_BOT; r.nul = cap->osig_deep || c_null; }
            else if (cap->osig_role == ROLE_OWNER || (cap->osig_role == ROLE_VIEW && cap->osig_param_idx)) {
                r.root = cap;
                r.whole = !lf->ret_cap_part;
                r.deep = lf->ret_cap_part;
            } else if (cap->osig_role == ROLE_VIEW) {
                r.root = cap->osig_root;
                r.g = cap->osig_gsrc;
                r.whole = !lf->ret_cap_part && cap->osig_whole;
                r.deep = lf->ret_cap_part || cap->osig_deep;
                r.field = (!lf->ret_cap_part && r.root) ? cap->osig_vfield : 0;
            }
        }
    }
    /* a callee that performs: this function's remainder is a continuation */
    if (c_perf) pin_live(os, c->span, NULL, c);
    if (r.k == OM_VIEW && !r.root && !r.temp && res_g) { r.root = &g_groot; r.g = c_gb; }
    if (!pass_one || !tr_res) r = finish(os, slot, r, ctx);
    /* The temporaries this call only read are freed after it -- unless its
     * value views one, which then has to outlive the call. */
    for (uint32_t i = n_temps; i-- > 0;) temp_close(os, slot, temps[i]);
    if (r.k == OM_VIEW && r.root == &g_dry_owner) r.root = NULL;
    return r;
}

/* The struct locals this pass frees.  The base compiler decides after this
 * pass which struct locals free their own lambda fields at the end of their
 * scope (elab_fnfield_resolve_pending); elab_ownsig_finish takes these back
 * out of that. */
static Binding **g_taken;
static uint32_t g_n_taken, g_cap_taken;
static void taken_add(Binding *b) {
    if (g_n_taken == g_cap_taken) {
        g_cap_taken = g_cap_taken ? g_cap_taken * 2 : 64;
        g_taken = (Binding **)realloc(g_taken, g_cap_taken * sizeof *g_taken);
    }
    g_taken[g_n_taken++] = b;
}
/* (hole 34) A second name for the whole of a struct local, in a function
 * that performs, where the base compiler frees such a struct's lambdas.  It
 * gives the free to one of the two names, and for a `^mut` local to both.
 * Once it has decided (this runs after it), the second name frees nothing
 * if the first still does, or if this pass took the first over. */
static Binding **g_vtaken;   /* pairs: the second name, the first */
static uint32_t g_n_vtaken, g_cap_vtaken;
static void vtaken_add(Binding *b, Binding *root) {
    if (g_n_vtaken + 2 > g_cap_vtaken) {
        g_cap_vtaken = g_cap_vtaken ? g_cap_vtaken * 2 : 32;
        g_vtaken = (Binding **)realloc(g_vtaken, g_cap_vtaken * sizeof *g_vtaken);
    }
    g_vtaken[g_n_vtaken++] = b;
    g_vtaken[g_n_vtaken++] = root;
}
/* A second name for the whole of a struct local (not the hole-34 kind): if
 * the first name's base free is left standing (pinheld) and the base
 * compiler had put the free on this name instead -- for `(let [p (idg o)]
 * ..)` it picks `p` -- this name's stands. */
static Binding **g_ptaken;   /* pairs: the second name, the first */
static uint32_t g_n_ptaken, g_cap_ptaken;
static void ptaken_add(Binding *b, Binding *root) {
    if (g_n_ptaken + 2 > g_cap_ptaken) {
        g_cap_ptaken = g_cap_ptaken ? g_cap_ptaken * 2 : 32;
        g_ptaken = (Binding **)realloc(g_ptaken, g_cap_ptaken * sizeof *g_ptaken);
    }
    g_ptaken[g_n_ptaken++] = b;
    g_ptaken[g_n_ptaken++] = root;
}
static bool pin_stands(const Binding *b) {
    bool held = false;
    for (uint32_t i = 0; !held && i < g_n_pinheld; i++) held = g_pinheld[i] == b;
    for (uint32_t i = 0; held && i < g_n_pdropped; i++) if (g_pdropped[i] == b) held = false;
    return held;
}
void elab_ownsig_finish(Elab *e) {
    (void)e;
    for (uint32_t i = 0; i + 1 < g_n_vtaken; i += 2) {
        Binding *b = g_vtaken[i], *r = g_vtaken[i + 1];
        bool r_frees = r->drops_fn_fields || r->drops_fn_fields_reaped || r->drops_fn_field_part ||
                       r->drops_fn_field_part_reaped;
        for (uint32_t k = 0; !r_frees && k < g_n_taken; k++) r_frees = g_taken[k] == r;
        if (r_frees) taken_add(b);
    }
    free(g_vtaken);
    g_vtaken = NULL;
    g_n_vtaken = g_cap_vtaken = 0;
    for (uint32_t i = 0; i < g_n_taken; i++) {
        Binding *b = g_taken[i];
        /* (pin_live: a local pinned across a `perform` keeps the base
         * compiler's free of its lambdas, and so does its second name
         * where the base compiler put the free there) */
        if (pin_stands(b)) {
            if (g_trace) fprintf(stderr, "osig: pin-held '%s'\n", b->name ? b->name->name : "?");
            continue;
        }
        bool alias_stands = false;
        for (uint32_t k = 0; !alias_stands && k + 1 < g_n_ptaken; k += 2)
            alias_stands = g_ptaken[k] == b && pin_stands(g_ptaken[k + 1]) &&
                           !base_fn_marks(g_ptaken[k + 1]) &&
                           !g_ptaken[k + 1]->drops_fn_field_part &&
                           !g_ptaken[k + 1]->drops_fn_field_part_reaped;
        for (uint32_t k = 0; alias_stands && k < g_n_pdropped; k++)
            if (g_pdropped[k] == b) alias_stands = false;
        if (alias_stands) {
            if (g_trace) fprintf(stderr, "osig: pin-held '%s' (second name)\n", b->name ? b->name->name : "?");
            continue;
        }
        b->drops_fn_fields = false;
        b->drops_fn_fields_reaped = false;
        b->drops_fn_field_part = false;
        b->drops_fn_field_part_reaped = false;
        b->fnfield_part_mask = 0;
    }
    /* TUR-W0727 for a struct of lambdas pinned across a `perform`: said
     * unless the base compiler's free of it stands, under its own name or
     * under a second name the base compiler put the free on. */
    for (uint32_t i = 0; i < g_n_pinwarn; i++) {
        const Binding *b = g_pinwarn[i].b;
        bool freed = base_fn_marks(b);
        for (uint32_t k = 0; !freed && k + 1 < g_n_ptaken; k += 2)
            freed = g_ptaken[k + 1] == b && base_fn_marks(g_ptaken[k]);
        /* (no mark of the base compiler's on it: the lambdas it holds may
         * still be freed under the names they were bound to -- the emitter's
         * answer, as for a lambda local) */
        if (!freed && pin_fn_local_on()) epin_add(b, g_pinwarn[i].sp);
        else if (!freed) pinned_emit(b, g_pinwarn[i].sp);
    }
    free(g_pinwarn);
    g_pinwarn = NULL;
    g_n_pinwarn = g_cap_pinwarn = 0;
    free(g_taken);
    g_taken = NULL;
    g_n_taken = g_cap_taken = 0;
    free(g_pinheld); free(g_pdropped); free(g_ptaken);
    free(g_rwrap); g_rwrap = NULL; g_n_rwrap = g_cap_rwrap = 0;
    g_n_pend_ret = 0;
    g_pinheld = g_pdropped = g_ptaken = NULL;
    g_n_pinheld = g_cap_pinheld = g_n_pdropped = g_cap_pdropped = g_n_ptaken = g_cap_ptaken = 0;
}

/* A binding introduced inside the walk: its role, from the value it holds. */
/* hole 22: the binding a partial application `(f v)` captures `v` through
 * (`__papc`, elab_call.c) is typed from `f`'s signature, with its type
 * variables left open -- `(? ?)` for `(Vec A)`, which `tracked` reads as
 * ground and owning nothing.  So the lambda's hold on `v` went unseen, and
 * a partial application returned out of `v`'s `let` read `v` after the
 * `let` freed it.  The value it binds says what it is. */
/* Leak A (owned-sig-mut-cell-leak-investigation): a `^mut` local a lambda
 * captures lives in a `TurMutCell` (elab_let_mut_to_cell): the `let` binds
 * the initial value, then a hidden cell `(TurMutCell v)`, and every read is
 * `(.v cell)`, every `set!` a field store.  This pass gave the initial value
 * up to the cell's constructor and freed none of it.  The cell owns its
 * container -- each `set!` drops the one it replaces, and whoever frees the
 * cell drops the last one (owned_cell_dropw / owned_cell_desc, read by the
 * emitter, which frees nothing where it does not already free the cell) --
 * when no view of a value it held can outlive the next write:
 *   - it is built from a fresh container whose elements own nothing;
 *   - each read of its value is an argument of a static call that lends it
 *     (by this pass's summary: not taken over, not kept) and whose value
 *     owns nothing, and no other argument of that call can write the cell;
 *   - each `set!` of it stores a fresh value;
 *   - each lambda over it is bound by the `let`, and is only called -- there,
 *     or by a callee that does not keep it. */
typedef struct {
    Os            *os;
    const Binding *cb;
    const Binding *lam[8];
    const Expr    *lam_x[8];
    uint32_t       n_lam;
    int            in_lam;
    bool           bad;
} CellUd;
static const Expr *cell_peel(const Expr *x) {
    while (x && x->kind == EX_ASCRIBE && x->as.ascribe_.inner) x = x->as.ascribe_.inner;
    return x;
}
static bool cell_is_read(const Expr *x, const Binding *cb) {
    x = cell_peel(x);
    if (!x || x->kind != EX_GET_FIELD) return false;
    const Expr *r = cell_peel(x->as.get_field_.struct_expr);
    return r && r->kind == EX_VAR && r->as.var.binding == cb;
}
static bool cell_lam(const CellUd *u, const Binding *b) {
    for (uint32_t i = 0; b && i < u->n_lam; i++)
        if (u->lam[i] == b) return true;
    return false;
}
static bool cell_captures(const Expr *x, const Binding *cb) {
    const struct Closure *c = x->as.closure_.closure;
    for (uint32_t i = 0; c && i < c->n_captures; i++)
        if (c->captures[i] == cb) return true;
    return false;
}
/* Can evaluating `x` write the cell? */
typedef struct { const CellUd *u; bool hit; } CellTouch;
static bool cell_touch_v(const Expr *x, void *ud) {
    CellTouch *t = (CellTouch *)ud;
    if (!x || t->hit) return true;
    if (x->kind == EX_SET_FIELD) {
        const Expr *r = cell_peel(x->as.set_field_.receiver);
        if (r && r->kind == EX_VAR && r->as.var.binding == t->u->cb) t->hit = true;
    } else if (x->kind == EX_VAR && cell_lam(t->u, x->as.var.binding)) {
        t->hit = true;
    } else if (x->kind == EX_CALL && !x->as.call_.fn_expr && cell_lam(t->u, x->as.call_.fn_binding)) {
        t->hit = true;
    } else if (x->kind == EX_CLOSURE && cell_captures(x, t->u->cb)) {
        t->hit = true;
    }
    if (t->hit) return true;
    cps_visit_children(x, cell_touch_v, ud);
    return t->hit;
}
static bool cell_touches(const CellUd *u, const Expr *x) {
    CellTouch t = { u, false };
    (void)cell_touch_v(x, &t);
    return t.hit;
}
/* A value nobody else holds: a static call whose value this pass knows to be
 * fresh. */
static bool cell_lends(Os *os, const Expr *x, uint32_t i);
/* Is local `b` of `let` `l` named anywhere but as an argument a static call
 * lends, and once as the value handed back?  (Filled in place by
 * `vec-push!` and the like, and kept by nothing.) */
typedef struct { Os *os; const Binding *b; uint32_t total, lent; } LocalUse;
/* (a bare name whose value is thrown away -- `vec-push-each__` ends its
 * pushes on the vector itself -- keeps nothing) */
static uint32_t local_disc(const Expr *x, const Binding *b) {
    x = cell_peel(x);
    if (!x) return 0;
    if (x->kind == EX_VAR) return x->as.var.binding == b;
    uint32_t n = 0;
    if (x->kind == EX_DO)
        for (uint32_t i = 0; i < x->as.do_.n; i++) n += local_disc(x->as.do_.items[i], b);
    return n;
}
static bool local_use_v(const Expr *x, void *ud) {
    LocalUse *u = (LocalUse *)ud;
    if (!x) return false;
    if (x->kind == EX_VAR && x->as.var.binding == u->b) u->total++;
    if (x->kind == EX_DO)
        for (uint32_t i = 0; i + 1 < x->as.do_.n; i++) u->lent += local_disc(x->as.do_.items[i], u->b);
    if (x->kind == EX_CALL)
        for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
            const Expr *a = cell_peel(x->as.call_.args[i]);
            if (a && a->kind == EX_VAR && a->as.var.binding == u->b && cell_lends(u->os, x, i)) u->lent++;
        }
    cps_visit_children(x, local_use_v, ud);
    return false;
}
static bool let_local_kept(Os *os, const Expr *l, const Binding *b) {
    LocalUse u = { os, b, 0, 0 };
    for (uint32_t i = 0; i < l->as.let_.n; i++) (void)local_use_v(l->as.let_.bindings[i].init, &u);
    (void)local_use_v(l->as.let_.body, &u);
    return u.total != u.lent + 1;
}
static bool cell_fresh_d(Os *os, const Expr *x, int depth);
static bool cell_fresh(Os *os, const Expr *x) { return cell_fresh_d(os, x, 0); }
static bool cell_fresh_d(Os *os, const Expr *x, int depth) {
    x = cell_peel(x);
    if (!x || depth > 16) return false;
    /* (the value of a `let`, a `do`, an `if`: `vec-of` is a `let` that
     * builds the vector and hands back its local) */
    if (x->kind == EX_DO)
        return x->as.do_.n > 0 && cell_fresh_d(os, x->as.do_.items[x->as.do_.n - 1], depth + 1);
    if (x->kind == EX_IF)
        return x->as.if_.else_or_null && cell_fresh_d(os, x->as.if_.then_, depth + 1) &&
               cell_fresh_d(os, x->as.if_.else_or_null, depth + 1);
    if (x->kind == EX_LET) {
        const Expr *b = x->as.let_.body;
        while (b && (b->kind == EX_ASCRIBE || b->kind == EX_DO)) {
            if (b->kind == EX_ASCRIBE) b = b->as.ascribe_.inner;
            else if (b->as.do_.n > 0) b = b->as.do_.items[b->as.do_.n - 1];
            else return false;
        }
        if (b && b->kind == EX_VAR) {
            /* a local of this `let`, bound to a fresh value and named
             * nowhere else but where it is filled in place */
            for (uint32_t i = 0; i < x->as.let_.n; i++)
                if (x->as.let_.bindings[i].binding == b->as.var.binding)
                    return !x->as.let_.bindings[i].binding->is_mut &&
                           !x->as.let_.bindings[i].binding->is_mut_cell &&
                           cell_fresh_d(os, x->as.let_.bindings[i].init, depth + 1) &&
                           !let_local_kept(os, x, b->as.var.binding);
            return false;
        }
        return cell_fresh_d(os, b, depth + 1);
    }
    if (x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor ||
        !call_dispatch_is_static(x))
        return false;
    uint32_t consumed = 0, rp = 0;
    uint8_t ret = R_VIEW;
    bool opaque = false;
    if (!callee_summary(os, x, &consumed, &ret, &rp, &opaque) || opaque) return false;
    return ret == R_OWNED && !g_cs_null;
}
/* Does static call `x` keep nothing of argument `i` (and is it read)? */
static bool cell_lends(Os *os, const Expr *x, uint32_t i) {
    if (x->as.call_.fn_expr || x->as.call_.ctor || !call_dispatch_is_static(x) || i >= 32)
        return false;
    const Binding *fb = loop_fn(x->as.call_.fn_binding);
    if (!fb || !fb->is_global || fb->closure_fn_binding) return false;
    uint32_t consumed = 0, rp = 0;
    uint8_t ret = R_VIEW;
    bool opaque = false;
    if (!callee_summary(os, x, &consumed, &ret, &rp, &opaque) || opaque) return false;
    return !(consumed & (1u << i)) && !(g_cs_given & (1u << i));
}
static bool cell_v(const Expr *x, void *ud) {
    CellUd *u = (CellUd *)ud;
    if (u->bad || !x) return true;
    switch (x->kind) {
    case EX_VAR:
        if (x->as.var.binding == u->cb || cell_lam(u, x->as.var.binding)) u->bad = true;
        return u->bad;
    case EX_GET_FIELD:
        if (cell_is_read(x, u->cb)) { u->bad = true; return true; }
        break;
    case EX_SET_FIELD: {
        const Expr *r = cell_peel(x->as.set_field_.receiver);
        if (r && r->kind == EX_VAR && r->as.var.binding == u->cb) {
            if (!x->as.set_field_.mut_cell_write || !cell_fresh(u->os, x->as.set_field_.value)) {
                u->bad = true;
                return true;
            }
            return cell_v(x->as.set_field_.value, ud);
        }
        break;
    }
    case EX_CALL: {
        const Expr *fe = cell_peel(x->as.call_.fn_expr);
        bool lamcall = fe ? (fe->kind == EX_VAR && cell_lam(u, fe->as.var.binding))
                          : cell_lam(u, x->as.call_.fn_binding);
        if (!lamcall && fe && cell_v(fe, ud)) return true;
        bool has_read = false;
        for (uint32_t i = 0; i < x->as.call_.n_args; i++)
            if (cell_is_read(x->as.call_.args[i], u->cb)) has_read = true;
        for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
            const Expr *a = x->as.call_.args[i];
            if (has_read && !cell_is_read(a, u->cb) && cell_touches(u, a)) {
                u->bad = true;
                return true;
            }
            /* a lambda over the cell handed to a callee that keeps nothing
             * of it: run there and nowhere after */
            const Expr *pa = cell_peel(a);
            while (pa && (pa->kind == EX_FN_TO_FAT || pa->kind == EX_POLY_TO_FAT || pa->kind == EX_POLY_WRAP))
                pa = cell_peel(pa->kind == EX_FN_TO_FAT ? pa->as.fn_to_fat_.inner
                             : pa->kind == EX_POLY_TO_FAT ? pa->as.poly_to_fat_.inner
                             : pa->as.poly_wrap_.inner);
            bool lam_arg = pa && ((pa->kind == EX_VAR && cell_lam(u, pa->as.var.binding)) ||
                                  (pa->kind == EX_CLOSURE && cell_captures(pa, u->cb)));
            if (lam_arg) {
                if (lamcall || !cell_lends(u->os, x, i)) { u->bad = true; return true; }
                if (pa->kind == EX_VAR) continue;
                const struct Closure *c = pa->as.closure_.closure;
                if (u->in_lam || !c->fn || !c->fn->body || c->is_shift_receiver || c->is_effect_payload) {
                    u->bad = true;
                    return true;
                }
                u->in_lam++;
                bool r = cell_v(c->fn->body, ud);
                u->in_lam--;
                if (r) return true;
                continue;
            }
            if (cell_is_read(a, u->cb)) {
                if (lamcall || fe || !cell_lends(u->os, x, i) || tracked(u->os, &x->type)) {
                    u->bad = true;
                    return true;
                }
                continue;
            }
            if (cell_v(a, ud)) return true;
        }
        return x->as.call_.dict_arg ? cell_v(x->as.call_.dict_arg, ud) : false;
    }
    case EX_CLOSURE: {
        if (!cell_captures(x, u->cb)) break;
        bool mine = false;
        for (uint32_t i = 0; i < u->n_lam; i++)
            if (u->lam_x[i] == x) mine = true;
        const struct Closure *c = x->as.closure_.closure;
        if (!mine || u->in_lam || !c->fn || !c->fn->body || c->is_shift_receiver || c->is_effect_payload) {
            u->bad = true;
            return true;
        }
        u->in_lam++;
        bool r = cell_v(c->fn->body, ud);
        u->in_lam--;
        return r;
    }
    case EX_LET:
        /* a lambda over the cell a nested `let` binds (the temporary a
         * literal argument is bound to) is one of the lambdas */
        if (!u->in_lam)
            for (uint32_t j = 0; j < x->as.let_.n; j++) {
                const Expr *li = cell_peel(x->as.let_.bindings[j].init);
                const Binding *lb = x->as.let_.bindings[j].binding;
                if (!li || li->kind != EX_CLOSURE || !lb || !cell_captures(li, u->cb)) continue;
                if (u->n_lam == 8 || lb->is_mut || lb->is_mut_cell) { u->bad = true; return true; }
                u->lam[u->n_lam] = lb;
                u->lam_x[u->n_lam++] = li;
            }
        break;
    case EX_SHIFT: case EX_SHIFT0: case EX_CALLCC: case EX_CLONEABLE_SHIFT:
    case EX_INLINE_C: case EX_ASYNC:
        u->bad = true;
        return true;
    default:
        break;
    }
    cps_visit_children(x, cell_v, ud);
    return u->bad;
}
static void cell_own(Os *os, Expr *l, uint32_t k) {
    LetBinding *bs = l->as.let_.bindings;
    Binding *cb = bs[k].binding;
    if (!cb || !cb->is_mut_cell || cb->is_letrec_binding || cb->owned_cell_dropw || k == 0) return;
    Binding *v = bs[k - 1].binding;
    const Expr *ci = cell_peel(bs[k].init);
    if (!v || !ci || ci->kind != EX_CALL || !ci->as.call_.ctor || ci->as.call_.n_args != 1) return;
    const Expr *ca = cell_peel(ci->as.call_.args[0]);
    if (!ca || ca->kind != EX_VAR || ca->as.var.binding != v) return;
    if (!elab_type_is_ground(&v->type)) return;
    /* Where a continuation of the program can be resumed twice the emitter
     * writes no drop for an owning cell (emit_mut_cell_box_free:
     * cps_owned_drops_kept), anywhere in the program: the cell is then no
     * owner, and saying it was one left its container to leak with nothing
     * said -- 112 B in mut-aggregate-captured-by-lambda-effects, hidden
     * behind a TUR-W0727 that named a lambda the base compiler frees. */
    if (!g_resume_once && !getenv("TUR_OSIG_NO_CELL_OWN_ONCE")) {
        if (g_trace)
            fprintf(stderr, "osig: cell-declines %s: a continuation may be resumed twice\n",
                    v->name ? v->name->name : "?");
        return;
    }
    int64_t desc = osig_cell_desc(&v->type);
    if (!desc || !cell_fresh(os, bs[k - 1].init)) {
        if (g_trace)
            fprintf(stderr, "osig: cell-declines %s: %s\n", v->name ? v->name->name : "?",
                    desc ? "its value is not fresh" : "its elements own");
        return;
    }
    CellUd u;
    memset(&u, 0, sizeof u);
    u.os = os;
    u.cb = cb;
    for (uint32_t j = k + 1; j < l->as.let_.n; j++) {
        const Expr *li = cell_peel(bs[j].init);
        const Binding *lb = bs[j].binding;
        if (!li || li->kind != EX_CLOSURE || !lb || !cell_captures(li, cb)) continue;
        if (u.n_lam == 8 || lb->is_mut || lb->is_mut_cell) return;
        u.lam[u.n_lam] = lb;
        u.lam_x[u.n_lam++] = li;
    }
    for (uint32_t j = k + 1; j < l->as.let_.n && !u.bad; j++) (void)cell_v(bs[j].init, &u);
    if (!u.bad) (void)cell_v(l->as.let_.body, &u);
    if (u.bad) {
        if (g_trace) fprintf(stderr, "osig: cell-declines %s: a use\n", v->name ? v->name->name : "?");
        return;
    }
    Binding *dw = scope_lookup(&os->e->global, intern_cstr(os->e->st, "tur-owned-drop-word"));
    if (!dw || !dw->is_global) return;
    if (g_trace)
        fprintf(stderr, "osig: cell-owns %s (%s) line %u\n", v->name ? v->name->name : "?",
                type_name(v->type), (unsigned)l->span.line);
    cb->owned_cell_dropw = dw;
    cb->owned_cell_desc = desc;
    cell_owned_add(v);
}
static bool papc_bind(const Binding *b) {
    return b && b->name && strncmp(b->name->name, "__papc", 6) == 0;
}
/* Is `x` a partial application: a `let` of its captured arguments around
 * the lambda (elab_call.c)? */
static bool pap_let(const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    if (!x || x->kind != EX_LET || x->as.let_.n == 0) return false;
    for (uint32_t i = 0; i < x->as.let_.n; i++)
        if (!papc_bind(x->as.let_.bindings[i].binding)) return false;
    const Expr *b = x->as.let_.body;
    while (b && b->kind == EX_ASCRIBE) b = b->as.ascribe_.inner;
    return b && b->kind == EX_CLOSURE;
}
static bool papc_tracked(Os *os, const Binding *b) {
    return b && b->name && strncmp(b->name->name, "__papc", 6) == 0 && b->let_init &&
           tracked(os, &b->let_init->type);
}
/* (set around the bind_role of a `let` local whose value is a `handle`, an
 * `await` or a `perform`) */
static bool g_bind_ctl_init;
static void bind_role(Os *os, Binding *b, OVal v) {
    b->osig_moved = MV_NO;
    b->osig_fmoved = 0;
    b->osig_shell = false;
    b->osig_root = NULL;
    b->osig_whole = false;
    b->osig_param_idx = 0;
    b->osig_captured = false;
    b->osig_ppin = false;
    b->osig_given = false;
    b->osig_gsrc = NULL;
    b->osig_plain = false;
    b->osig_lent = false;
    b->osig_volatile = false;
    /* (a partial application's captured argument is typed from the
     * callee's open signature, often as nothing this pass can track: it is
     * still the value it binds -- hole 22) */
    /* (nor is a second name for the whole of a `^fat` parameter typed as
     * nothing but a pointer -- fn_bind's hole 29 -- which the local is typed
     * as too: `(defn b-comp [^fat f ^fat g] (let [fv f gv g] (fn [x] (gv (fv
     * x)))))` keeps both parameters, and read as keeping neither its callers
     * freed the lambdas they passed while the one it returned still called
     * them -- fixture arrow-instance-vs-bare, probe n656) */
    bool fat_alias = !fn_bind(b) && b->type.kind == TY_PTR_VOID && v.k == OM_VIEW && v.whole && v.root &&
                     v.root->is_param && fn_bind(v.root);
    if (!tracked(os, &b->type) && !fn_bind(b) && !papc_tracked(os, b) && !fat_alias) {
        b->osig_role = ROLE_NONE;
        return;
    }
    /* (a fresh value of a type only a container's glue frees: the base
     * compiler's, as with no flag -- glue_only) */
    if (v.k == OM_NONE && glue_only(os, &b->type)) {
        b->osig_role = ROLE_NONE;
        return;
    }
    /* (a struct of a type this pass frees: its owner frees its lambda
     * fields, whichever name the base compiler would have picked -- for
     * `(let [g h] ...)` it picks `g`, this pass keeps `h`) */
    /* (hole 34) ...and in a function that performs, where such a struct is
     * otherwise left to the base compiler, a second name for the whole of a
     * value that already has one is still no owner: the base compiler reads
     * `(let [g (ident h)] ...)` as a fresh struct when `h` is `^mut`, and
     * registered the one lambda for a free under both names. */
    /* ...but not a struct bound to a value this pass knows no owner of --
     * the value of a `handle`, an `await`, a `perform`: it is a view of
     * nobody here, which this pass never frees, so taking the base
     * compiler's free away left nobody to free it.  `(let [c (handle
     * (counter 5) ..)] ((.inc c)))` leaked both lambdas with nothing said
     * (fixture closure-moved-into-result-struct-cps, probe n583).  The
     * base compiler's rule for the local stands, as with the flag off. */
    /* (Only those three forms.  A call's value can be a view of nobody too
     * -- a generic callee this pass could not read -- and still be one of
     * its arguments, which this pass frees under its own name: the base
     * compiler's free of `p` in `(let [o (Only ..) p (idg3 o)] ..)` then
     * ran beside this pass's free of `o`.  The forced-on suite caught that
     * in fnfield-struct-through-let-bound-generic-identity-kept.) */
    bool nobody = g_bind_ctl_init && v.k == OM_VIEW && !v.root && !v.g;
    if (!os->dry && b->type.kind != TY_FN && osig_type_droppable(os->e, &b->type) && !nobody) {
        if (!lambda_struct_in_effect_fn(os, &b->type)) {
            taken_add(b);
            if (v.k == OM_VIEW && v.whole && v.root && v.root != &g_groot && v.root != &g_caproot &&
                !v.root->osig_param_idx)
                ptaken_add(b, v.root);
        } else if (v.k == OM_VIEW && v.whole && v.root) vtaken_add(b, v.root);
    }
    /* (a `^mut` local of function type bound to a named function: it owns
     * whatever a later `set!` gives it, so it is an owner from the start.
     * The free goes through the header, which leaves a named function's
     * constant box alone, and does nothing on a null.) */
    if (v.k == OM_BOT && fn_bind(b) && mut_fn_local_shape(os, b)) {
        b->osig_role = ROLE_OWNER;
        live_push(os, b);
        return;
    }
    if (v.k == OM_BOT) { b->osig_role = ROLE_BOT; b->osig_deep = v.nul; return; }
    if (v.k == OM_OWNED && !borrowy(&b->type)) {
        b->osig_role = ROLE_OWNER;
        live_push(os, b);
    } else {
        b->osig_role = ROLE_VIEW;
        b->osig_root = v.k == OM_VIEW ? v.root : NULL;
        b->osig_gsrc = v.k == OM_VIEW ? v.g : NULL;
        b->osig_whole = v.k == OM_VIEW && v.whole;
        b->osig_vfield = (v.k == OM_VIEW && !v.whole && !v.temp && v.root) ? v.field : 0;
        b->osig_vfm = b->osig_root ? b->osig_root->osig_fmoved : 0;
        b->osig_vgen = b->osig_root ? b->osig_root->osig_gen : 0;
        b->osig_vpgen = b->osig_root ? b->osig_root->osig_pgen : 0;
        b->osig_deep = v.k == OM_VIEW && v.deep;
        if (b->osig_root && b->osig_deep && b->osig_root->osig_volatile)
            refuse(os, b->span, "a view of a part is kept of a local a lambda may change", b->osig_root,
                   &b->type);
    }
}

/* The scope of the function-valued local `b` ends: who frees its lambda.
 * (scope_end, and temp_close for a lambda bound as a call's argument.) */
static void fn_local_settle(Os *os, Binding *b) {
    /* (a `^mut` local that holds a lambda: every free of it is
     * this pass's, mk_drop_x; neither backend frees it) */
    if (fn_bind(b) && mut_fn_local_free_ok(os, b)) {
        b->osig_fn_fate = 2;
        b->osig_fn_to_callee = true;
        return;
    }
    if (!fn_bind(b) || b->osig_fn_fate == 2 || b->osig_fn_fate == 3) return;
    /* (one with more than one holder is nobody's to free here: the
     * base compiler's scope-end free does not go through the header
     * the mark replaced) */
    if (b->osig_shared) { b->osig_fn_fate = 2; return; }
    bool owned_here = b->osig_role == ROLE_OWNER && b->osig_moved == MV_NO &&
                      !b->osig_captured && b->type.kind == TY_FN && !b->is_poly_fn;
    b->osig_fn_fate = (owned_here && !b->osig_plain) ? 1 : 0;
    if (g_trace)
        fprintf(stderr, "osig: fn-fate '%s' = %d (role %d moved %d captured %d plain %d kind %d poly %d)\n",
                b->name ? b->name->name : "?", (int)b->osig_fn_fate, (int)b->osig_role,
                (int)b->osig_moved, (int)b->osig_captured, (int)b->osig_plain,
                (int)b->type.kind, (int)b->is_poly_fn);
    /* The free goes through the lambda's header, which knows what
     * its captured data needs released: right for any lambda whose
     * one owner this is.  One that keeps a lambda its caller also
     * holds found that lambda marked never-freed (share_fn, the
     * parameter's pin), so releasing it does nothing. */
    b->osig_fn_vouched = b->osig_fn_fate == 1 && !b->is_mut && user_fn(os) && scope_end_once(os);
}

/* The scope of live[from..] ends after `*bodyp`: free what it still owns. */
static void scope_end(Os *os, uint32_t from, Expr **bodyp, Span sp) {
    caps_settle(os, NULL, from);
    if (!os->dead)
        for (uint32_t i = from; i < os->n_live; i++)
            if (os->live[i]->osig_moved == MV_NO) {
                os->frees = true;
                tv_owner_unfreed(os, os->live[i], sp);
            }
    /* A lambda this scope still owns, that no path handed on: its scope
     * frees it.  The base compiler writes that free (it knows what a
     * lambda's captured data needs released, and where the early exits
     * are); whether the lambda left its scope is this pass's answer, not a
     * second analysis that has to agree with it. */
    if (!os->dry)
        for (uint32_t i = from; i < os->n_live; i++) fn_local_settle(os, os->live[i]);
    if (!os->dry && !os->dead) {
        Binding *bs[64];
        uint32_t nd = 0;
        for (uint32_t i = os->n_live; i-- > from && nd < 64;) {
            Binding *b = os->live[i];
            if (b->osig_moved != MV_NO) continue;
            bs[nd++] = b;
        }
        (void)sp;
        place_drops(os, bodyp, bs, nd);
    }
    os->n_live = from;
}

/* The value of a scope whose owners are live[from..]: the whole of one of
 * them leaves as the value; a part of one cannot. */
static OVal scope_value(Os *os, uint32_t from, OVal bv, Span sp, const Type *ty) {
    if (bv.k != OM_VIEW || !bv.root || bv.root->osig_role != ROLE_OWNER) return bv;
    bool mine = false;
    for (uint32_t i = from; i < os->n_live; i++) if (os->live[i] == bv.root) mine = true;
    if (!mine) return bv;
    caps_settle(os, NULL, from);
    if (bv.root->osig_captured) {
        /* pinned (never freed here): what views it may go anywhere */
        bv.root = NULL;
        bv.whole = false;
        bv.field = 0;
        return bv;
    }
    if (bv.whole && st_get(bv.root) == 0 && !bv.root->osig_captured) {
        bv.root->osig_moved = MV_YES;
        if (!os->dry && fn_bind(bv.root)) bv.root->osig_fn_fate = 2;
        if (!os->dry && !fn_bind(bv.root)) taken_add(bv.root);
        frees_fns_mark(os, bv.root);
        return OV_OWNED;
    }
    if (bv.field && bv.field <= 31 && !bv.temp && !bv.root->osig_captured &&
        bv.root->osig_moved == MV_NO && !(bv.root->osig_fmoved & (1u << (bv.field - 1)))) {
        /* one field of a struct that ends here: it moves out as the value */
        bv.root->osig_fmoved |= 1u << (bv.field - 1);
        if (!os->dry) taken_add(bv.root);
        frees_fns_mark(os, bv.root);
        return OV_OWNED;
    }
    refuse(os, sp, "the value of a scope views a local that ends with it", bv.root, ty);
    bv.root = NULL;
    bv.whole = false;
    return bv;
}

/* ---- trial answers, remembered ------------------------------------------
 *
 * A `let` (let_needs_take) and a `match` on a named owner (match_needs_take)
 * each walk their body dry to choose how to walk it for real.  Nested, the
 * walks multiply: the trial of an outer form walks the inner form, which
 * runs its own trial, and the outer form's real walk runs it again.
 *
 * A trial's answer is remembered for the rest of the function's walk, by
 * the form and by the state it can read: the context, and the state of
 * every local it mentions that is bound outside it (its owner's state too,
 * for a view; what a lambda it mentions has borrowed; every live local, if
 * it holds a `return`).  The same form in the same state gets the same
 * answer without a walk.
 *
 * The answer only chooses between two walks that are each a whole check, so
 * a wrong one can refuse a program or pick the other placement; it cannot
 * make the pass accept what a walk refuses.  TUR_OSIG_TRIAL_CHECK=1 runs
 * the trial anyway on every remembered answer and reports a difference;
 * TUR_OSIG_TRIAL_MEMO=0 remembers nothing. */
typedef struct { const Expr *x; uint64_t key; uint32_t ans; bool used; } OTrial;
static OTrial  *g_trials;
static uint32_t g_n_trials, g_cap_trials;
static uint32_t g_tk_stamp;
static int      g_trial_mode = -1;   /* 0 off, 1 on, 2 on and checked */
static uint64_t g_trial_hit, g_trial_run, g_trial_bad;

static int trial_mode(void) {
    if (g_trial_mode < 0) {
        const char *off = getenv("TUR_OSIG_TRIAL_MEMO");
        const char *chk = getenv("TUR_OSIG_TRIAL_CHECK");
        g_trial_mode = (off && off[0] == '0') ? 0 : (chk && chk[0] == '1') ? 2 : 1;
    }
    return g_trial_mode;
}
static void trials_reset(void) {
    if (g_n_trials) memset(g_trials, 0, g_cap_trials * sizeof *g_trials);
    g_n_trials = 0;
}
static inline uint64_t tk_mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}
static OTrial *trial_entry(const Expr *x, uint64_t key) {
    if (!g_cap_trials) {
        g_cap_trials = 256;
        g_trials = (OTrial *)calloc(g_cap_trials, sizeof *g_trials);
    }
    uint32_t i = (uint32_t)tk_mix((uint64_t)(uintptr_t)x, key) & (g_cap_trials - 1);
    while (g_trials[i].used && !(g_trials[i].x == x && g_trials[i].key == key)) i = (i + 1) & (g_cap_trials - 1);
    return &g_trials[i];
}
static void trial_put(const Expr *x, uint64_t key, uint32_t ans) {
    if ((g_n_trials + 1) * 2 > g_cap_trials) {
        OTrial *old = g_trials;
        uint32_t oc = g_cap_trials;
        g_cap_trials = oc ? oc * 2 : 256;
        g_trials = (OTrial *)calloc(g_cap_trials, sizeof *g_trials);
        for (uint32_t i = 0; i < oc; i++)
            if (old[i].used) *trial_entry(old[i].x, old[i].key) = old[i];
        free(old);
    }
    OTrial *t = trial_entry(x, key);
    if (!t->used) g_n_trials++;
    t->x = x; t->key = key; t->ans = ans; t->used = true;
}

typedef struct { Os *os; uint64_t h; uint32_t stamp; bool ret; } TKey;
static uint64_t tk_state(const Binding *b) {
    uint64_t v = st_get(b);
    v = v * 31 + b->osig_role;
    v = v * 31 + (b->osig_whole ? 1 : 0) + (b->osig_shell ? 2 : 0) + (b->osig_deep ? 4 : 0) +
        (b->osig_volatile ? 8 : 0) + (b->osig_captured ? 16 : 0) + (b->osig_given ? 32 : 0) +
        (b->osig_shared ? 64 : 0) + (b->osig_plain ? 128 : 0) + (b->osig_lent ? 256 : 0) +
        (b->osig_gkept ? 512 : 0) + ((uint64_t)b->osig_fn_fate << 12) + (b->osig_fn_vouched ? 1024 : 0);
    v = v * 31 + b->osig_vfield;
    v = v * 31 + b->osig_param_idx;
    return v;
}
static void tk_bind(TKey *k, const Binding *b) {
    if (!b || b->osig_tk_mark == k->stamp) return;
    k->h = tk_mix(k->h, (uint64_t)(uintptr_t)b);
    k->h = tk_mix(k->h, tk_state(b));
    k->h = tk_mix(k->h, (uint64_t)(uintptr_t)b->osig_gsrc);
    const Binding *r = b->osig_root;
    if (r) {
        /* a view: its owner's state, and whether the view is stale */
        k->h = tk_mix(k->h, (uint64_t)(uintptr_t)r);
        k->h = tk_mix(k->h, tk_state(r));
        k->h = tk_mix(k->h, (b->osig_vgen != r->osig_gen ? 1 : 0) + (b->osig_vpgen != r->osig_pgen ? 2 : 0) +
                            ((uint64_t)(b->osig_vfm ^ r->osig_fmoved) << 2));
    }
    /* a lambda: what it has borrowed */
    for (uint32_t i = 0; i < k->os->n_caps; i++)
        if (k->os->caps[i].l == b && k->os->caps[i].b) {
            k->h = tk_mix(k->h, (uint64_t)(uintptr_t)k->os->caps[i].b);
            k->h = tk_mix(k->h, tk_state(k->os->caps[i].b));
        }
}
static bool tk_mark_visit(const Expr *x, void *ud) {
    TKey *k = (TKey *)ud;
    if (!x) return false;
    if (x->kind == EX_LET || x->kind == EX_LETREC) {
        for (uint32_t i = 0; i < x->as.let_.n; i++)
            if (x->as.let_.bindings[i].binding) x->as.let_.bindings[i].binding->osig_tk_mark = k->stamp;
    } else if (x->kind == EX_MATCH) {
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
            const MatchArm *arm = &x->as.match_.arms[i];
            for (uint32_t j = 0; j < arm->pattern.n_bindings; j++)
                if (arm->pattern.bindings[j]) arm->pattern.bindings[j]->osig_tk_mark = k->stamp;
            if (arm->pattern.var_binding) arm->pattern.var_binding->osig_tk_mark = k->stamp;
        }
    } else if (x->kind == EX_RETURN) k->ret = true;
    else if (x->kind == EX_CLOSURE) return false;
    cps_visit_children(x, tk_mark_visit, ud);
    return false;
}
static bool tk_hash_visit(const Expr *x, void *ud) {
    TKey *k = (TKey *)ud;
    if (!x) return false;
    if (x->kind == EX_VAR) { tk_bind(k, x->as.var.binding); return false; }
    if (x->kind == EX_CLOSURE) {
        if (x->as.closure_.closure)
            for (uint32_t i = 0; i < x->as.closure_.closure->n_captures; i++)
                tk_bind(k, x->as.closure_.closure->captures[i]);
        return false;
    }
    if (x->kind == EX_SET) tk_bind(k, x->as.set_.target);
    else if (x->kind == EX_CALL && !x->as.call_.ctor) tk_bind(k, x->as.call_.fn_binding);
    cps_visit_children(x, tk_hash_visit, ud);
    return false;
}
/* The key of a trial of `x` asked now: `salt` says which trial. */
static uint64_t trial_key(Os *os, const Expr *x, uint64_t salt) {
    TKey k;
    k.os = os;
    k.h = tk_mix(0x243F6A8885A308D3ull, salt);
    k.stamp = ++g_tk_stamp;
    k.ret = false;
    (void)tk_mark_visit(x, &k);
    (void)tk_hash_visit(x, &k);
    k.h = tk_mix(k.h, (os->dead ? 1 : 0) + (os->in_generic ? 2 : 0) + (os->cur && os->cur->opaque ? 4 : 0) +
                      (g_final ? 8 : 0) + ((uint64_t)os->ret << 8));
    if (k.ret)
        for (uint32_t i = 0; i < os->n_live; i++) {
            k.h = tk_mix(k.h, (uint64_t)(uintptr_t)os->live[i]);
            k.h = tk_mix(k.h, tk_state(os->live[i]));
        }
    return k.h;
}
static void trial_report(Os *os, const Expr *x, const char *what, uint32_t kept, uint32_t fresh) {
    g_trial_bad++;
    fprintf(stderr, "osig: trial-memo MISMATCH %s at %u:%u in %s: remembered %u, walked %u\n", what,
            x->span.line, x->span.col_start,
            os->cur && os->cur->fd->binding && os->cur->fd->binding->name ? os->cur->fd->binding->name->name : "?",
            kept, fresh);
}

/* `(let [o (T2 f g)] (match o (T2 a b) b ...))` where its reader only
 * borrows it -- another `let`'s init, an argument: the value is a part of a
 * local that ends with this scope, which only an owner can take out.  When
 * the scope's value is such a `match` and borrowing it would be refused, the
 * scope asks for an owner instead, as a function's result does, if that is
 * not refused too.  (Only a `match` on a local of this very scope: each
 * walks its scope twice more.  Not in the library, as for walk_match's
 * noglue.) */
static uint32_t scope_trial_walk(Os *os, Expr *l, uint32_t from, SCtx ctx) {
    uint32_t n = os->n_live, nc0 = os->n_caps, ne0 = os->n_eops;
    uint32_t *st = snap(os);
    OCap *caps0 = (OCap *)malloc((nc0 + 1) * sizeof *caps0);
    if (nc0) memcpy(caps0, os->caps, nc0 * sizeof *caps0);
    bool dry0 = os->dry, dead0 = os->dead, op0 = os->cur->opaque, ch0 = g_changed;
    uint32_t ref0 = os->refusals, rp0 = os->ret_params, cons0 = os->consumed, pin0 = os->pinned;
    bool ga0 = os->gen_apply;
    os->dry = true;
    os->gen_apply = false;
    os->refusals = 0;
    OVal v = walk(os, &l->as.let_.body, ctx);
    (void)scope_value(os, from, v, l->span, &l->type);
    uint32_t got = os->refusals;
    os->dry = dry0; os->dead = dead0; os->refusals = ref0;
    os->gen_apply = ga0;
    os->ret_params = rp0; os->consumed = cons0; os->pinned = pin0;
    os->cur->opaque = op0;
    g_changed = ch0;
    os->n_live = n;
    os->n_eops = ne0;
    os->n_caps = nc0;
    if (nc0) memcpy(os->caps, caps0, nc0 * sizeof *caps0);
    restore(os, st, n);
    free(st);
    free(caps0);
    return got;
}
static uint32_t scope_trial(Os *os, Expr *l, uint32_t from, SCtx ctx) {
    int mode = trial_mode();
    if (!mode) return scope_trial_walk(os, l, from, ctx);
    uint64_t key = trial_key(os, l, 0x100 + (uint64_t)ctx);
    OTrial *t = trial_entry(l, key);
    if (t->used) {
        uint32_t ans = t->ans;
        g_trial_hit++;
        if (mode == 2) {
            uint32_t fresh = scope_trial_walk(os, l, from, ctx);
            if ((fresh != 0) != (ans != 0)) { trial_report(os, l, "let", ans, fresh); ans = fresh; }
        }
        return ans;
    }
    g_trial_run++;
    uint32_t got = scope_trial_walk(os, l, from, ctx);
    trial_put(l, key, got);
    return got;
}
static bool let_needs_take(Os *os, Expr *l, uint32_t from, SCtx ctx) {
    if ((ctx != SX_USE && ctx != SX_ARG) || !os->cur || os->cur->opaque || !user_fn(os) || os->in_generic ||
        !tracked(os, &l->type) || borrowy(&l->type))
        return false;
    const Expr *t = l->as.let_.body;
    for (int d = 0; t && d < 16; d++) {
        if (t->kind == EX_LET) t = t->as.let_.body;
        else if (t->kind == EX_DO && t->as.do_.n) t = t->as.do_.items[t->as.do_.n - 1];
        else break;
    }
    if (!t || t->kind != EX_MATCH) return false;
    const Expr *sc = t->as.match_.scrutinee;
    if (sc && sc->kind == EX_GET_FIELD) sc = sc->as.get_field_.struct_expr;
    if (!sc || sc->kind != EX_VAR) return false;
    bool mine = false;
    for (uint32_t i = 0; i < l->as.let_.n; i++)
        if (l->as.let_.bindings[i].binding == sc->as.var.binding) mine = true;
    return mine && scope_trial(os, l, from, ctx) && !scope_trial(os, l, from, SX_STORE);
}
static OVal walk_let(Os *os, Expr **slot, SCtx ctx) {
    Expr *l = *slot;
    Elab *e = os->e;
    uint32_t live0 = os->n_live;
    LetBinding *extra = NULL;
    uint32_t n_extra = 0;
    uint32_t *extra_at = NULL;
    /* (a partial application's own `let` of its captures: the name its
     * lambda is bound to, if any, is the lambda's) */
    Binding *pap_lt = pap_let(l) ? g_let_target : NULL;
    if (!os->dry && !os->in_generic)
        for (uint32_t k = 1; k < l->as.let_.n; k++) cell_own(os, l, k);
    for (uint32_t i = 0; i < l->as.let_.n; i++) {
        LetBinding *lb = &l->as.let_.bindings[i];
        if (!lb->binding) continue;
        OVal v = OV_NONE;
        bool lam = lb->init && (lb->init->kind == EX_CLOSURE || pap_let(lb->init)) &&
                   lb->binding->type.kind == TY_FN &&
                   !lb->binding->type.as.fn.cfnptr && !lb->binding->is_poly_fn;
        /* (a partial application's captured argument: its binding is typed
         * from the callee's open signature, the value it binds is not --
         * lam_ret_word reads it) */
        if (lb->init && !lb->binding->let_init && lb->binding->name &&
            strncmp(lb->binding->name->name, "__papc", 6) == 0)
            lb->binding->let_init = lb->init;
        if (lb->init && g_final && !os->dry && !lb->binding->is_mut) {
            clink_note(lb->init, lb->binding);
            if (l->kind == EX_LET && os->cur && os->cur->fd && !os->cur->is_closure && !os->cur->is_method &&
                tail_of(os->cur->fd->body) == l)
                hout_note(l, lb->binding, os->cur->fd->binding);
        }
        Binding *hc[8];
        uint32_t n_hc = 0;
        if (lb->init) {
            /* (a lambda bound to a name lends what it captures while it
             * stays there; a second name for one is a view of it) */
            g_let_target = lam ? lb->binding : NULL;
            g_head_walk = lb->init->kind == EX_VAR;
            /* (a call's head, bound out by the elaborator: called once, in
             * the body, and dropped there -- elab_call_head_expr_inner) */
            bool chead = lb->binding->name && strncmp(lb->binding->name->name, "__call_head", 11) == 0;
            /* (and a local the program names that is only ever called,
             * `(let [h (if c f g)] (h 10))`: the box around either
             * parameter is the local's, freed where its scope ends, and
             * frees only itself.  Without this the two parameters were
             * joined as a view of one of two, which gives both up: the
             * function took both over and freed neither, 48 B a call that
             * the flag-off build does not leak when a caller passes a
             * lambda (probe n786).  Only where every branch is such a
             * parameter, a lambda written there or a named function
             * (called_local_tails_ok).  TUR_OSIG_NO_CALLED_LOCAL_BOX=1) */
            if (!chead && lb->binding->type.kind == TY_FN && !lb->binding->type.as.fn.cfnptr &&
                !lb->binding->is_poly_fn && (lb->init->kind == EX_IF || lb->init->kind == EX_MATCH) &&
                called_local_tails_ok(lb->init, 0) && let_local_only_called(l, i) &&
                !getenv("TUR_OSIG_NO_CALLED_LOCAL_BOX"))
                chead = true;
            const Expr *cj0[CALLED_JOINS];
            uint32_t ncj0 = g_n_called_join;
            memcpy(cj0, g_called_join, sizeof cj0);
            g_n_called_join = 0;
            if (fn_bind(lb->binding) && !lb->binding->is_mut && !lb->binding->is_mut_cell &&
                (lb->init->kind == EX_IF || lb->init->kind == EX_MATCH) && let_local_only_called(l, i) &&
                !getenv("TUR_OSIG_NO_CALLED_LOCAL_JOIN"))
                called_joins_collect(lb->init, 0);
            const Expr *hb0[HEAD_BOXES];
            uint32_t nhb0 = g_n_head_box;
            if (chead) {
                memcpy(hb0, g_head_box, sizeof hb0);
                g_n_head_box = 0;
                head_boxes_collect(lb->init);
            }
            n_hc = holder_cands(os, lb->init, hc, 8);
            const Expr *fnv0 = g_fnv_for;
            g_fnv_for = NULL;
            if (lb->binding->type.kind == TY_FN && lb->init->kind == EX_CALL && !lb->init->as.call_.ctor &&
                let_local_only_called(l, i))
                g_fnv_for = lb->init;
            v = walk(os, &lb->init, SX_USE);
            g_fnv_for = fnv0;
            memcpy(g_called_join, cj0, sizeof cj0);
            g_n_called_join = ncj0;
            if (chead) {
                memcpy(g_head_box, hb0, sizeof hb0);
                g_n_head_box = nhb0;
            }
            g_head_walk = false;
            g_let_target = NULL;
            if (v.k == OM_VIEW && v.temp) {
                /* a view of a temporary: the temporary is bound first --
                 * after what the value computes before it (hole 30) */
                OTemp osp[16];
                uint32_t n_osp = 0;
                {
                    OPre pre;
                    pre.n = 0; pre.bad = false;
                    if (v.temp != &lb->init && !pre_find(&lb->init, *v.temp, &pre)) pre.bad = true;
                    spill_list(os, &pre, (*v.temp)->span, osp, &n_osp, 16);
                }
                for (uint32_t k = 0; k < n_osp; k++) {
                    extra = (LetBinding *)realloc(extra, (n_extra + 1) * sizeof *extra);
                    extra_at = (uint32_t *)realloc(extra_at, (n_extra + 1) * sizeof *extra_at);
                    extra[n_extra].binding = osp[k].b;
                    extra[n_extra].init = osp[k].init;
                    extra_at[n_extra++] = i;
                    osp[k].b->let_init = osp[k].init;
                }
                if (os->dry) { v.root = NULL; v.whole = false; }
                else {
                    Binding *t = mk_local(e, "t", (*v.temp)->type, lb->init->span);
                    extra = (LetBinding *)realloc(extra, (n_extra + 1) * sizeof *extra);
                    extra_at = (uint32_t *)realloc(extra_at, (n_extra + 1) * sizeof *extra_at);
                    extra[n_extra].binding = t;
                    extra[n_extra].init = *v.temp;
                    extra_at[n_extra++] = i;
                    t->let_init = *v.temp;
                    *v.temp = mk_var(e, t, lb->init->span);
                    bind_role(os, t, OV_OWNED);
                    v.root = t;
                    os->n_temps++;
                    /* (...and the other fresh arguments the value may view,
                     * after it: cot_add) */
                    for (uint32_t ci = 0; ci < g_n_cot; ci++) {
                        if (g_cot[ci].primary != v.temp) continue;
                        Expr **xs = g_cot[ci].extra;
                        g_cot[ci].primary = NULL;
                        Binding *ct = mk_local(e, "t", (*xs)->type, lb->init->span);
                        extra = (LetBinding *)realloc(extra, (n_extra + 1) * sizeof *extra);
                        extra_at = (uint32_t *)realloc(extra_at, (n_extra + 1) * sizeof *extra_at);
                        extra[n_extra].binding = ct;
                        extra[n_extra].init = *xs;
                        extra_at[n_extra++] = i;
                        ct->let_init = *xs;
                        *xs = mk_var(e, ct, lb->init->span);
                        bind_role(os, ct, OV_OWNED);
                        colink_add(t, ct);
                        os->n_temps++;
                    }
                }
                v.temp = NULL;
            }
        }
        lb->binding->osig_let_bound = true;
        {
            const Expr *ci = lb->init;
            while (ci && ci->kind == EX_ASCRIBE) ci = ci->as.ascribe_.inner;
            g_bind_ctl_init = ci && (ci->kind == EX_HANDLE || ci->kind == EX_AWAIT ||
                                     ci->kind == EX_PERFORM);
            bind_role(os, lb->binding, v);
            g_bind_ctl_init = false;
            holder_note(lb->binding, hc, n_hc);
            {
                /* (a lambda an earlier walk found more than one holder of:
                 * counted from here -- retain_wrap) */
                Binding *cb = lb->binding;
                cb->osig_counted = g_final && !os->dry && g_count_fns && cb->osig_shared &&
                                   cb->osig_role == ROLE_OWNER && cb->type.kind == TY_FN &&
                                   !cb->type.as.fn.cfnptr && cb->type.as.fn.boxed && !cb->is_poly_fn &&
                                   !cb->is_mut && !cb->is_param && user_fn(os);
            }
        }
        if (lam && lb->binding->osig_role != ROLE_OWNER) caps_settle(os, lb->binding, 0);
    }
    SCtx bctx = !pap_lt && let_needs_take(os, l, live0, ctx) ? SX_STORE : ctx;
    if (pap_lt) g_let_target = pap_lt;
    OVal bv = walk(os, &l->as.let_.body, bctx);
    g_let_target = NULL;
    bv = scope_value(os, live0, bv, l->span, &l->type);
    scope_end(os, live0, &l->as.let_.body, l->span);
    /* A lambda bound here that turned out to have more than one holder is
     * marked never-freed right after it is bound, before a later binding's
     * value can hand it to something that drops it: `p (do (pin g) 0)`. */
    uint32_t n_temps = n_extra;   /* (the marks go ahead of the temporaries bound at the same place) */
    for (uint32_t i = 0; !os->dry && i < l->as.let_.n; i++) {
        Binding *sb = l->as.let_.bindings[i].binding;
        if (!sb || !sb->osig_shared || sb->osig_counted) continue;
        Expr *pin = mk_pin(os, sb, l->span);
        if (!pin) { refuse(os, l->span, "used after it was moved", sb, &sb->type); continue; }
        Binding *pb = mk_local(e, "p", pin->type, l->span);
        pb->let_init = pin;
        extra = (LetBinding *)realloc(extra, (n_extra + 1) * sizeof *extra);
        extra_at = (uint32_t *)realloc(extra_at, (n_extra + 1) * sizeof *extra_at);
        extra[n_extra].binding = pb;
        extra[n_extra].init = pin;
        extra_at[n_extra++] = i + 1;   /* (before the next binding, or last) */
    }
    if (!os->dry && n_extra) {
        uint32_t total = l->as.let_.n + n_extra;
        LetBinding *nbs = (LetBinding *)arena_alloc(e->arena, total * sizeof *nbs);
        uint32_t w = 0;
        for (uint32_t i = 0; i < l->as.let_.n; i++) {
            for (uint32_t j = n_temps; j < n_extra; j++) if (extra_at[j] == i) nbs[w++] = extra[j];
            for (uint32_t j = 0; j < n_temps; j++) if (extra_at[j] == i) nbs[w++] = extra[j];
            nbs[w++] = l->as.let_.bindings[i];
        }
        for (uint32_t j = n_temps; j < n_extra; j++) if (extra_at[j] == l->as.let_.n) nbs[w++] = extra[j];
        l->as.let_.bindings = nbs;
        l->as.let_.n = total;
    }
    free(extra);
    free(extra_at);
    return bv;
}

/* ---- joins ------------------------------------------------------------- */

typedef struct { Expr **slot; uint32_t *st; bool dead; OVal v; } OArm;

/* Every arm leaves each owner in one state: an arm that kept one another arm
 * moved frees it there. */
static void join_arms(Os *os, OArm *arms, uint32_t k, uint32_t n, Span sp) {
    uint32_t alive = 0;
    for (uint32_t a = 0; a < k; a++) if (!arms[a].dead) alive++;
    /* (an arm whose value views a counted lambda: where that value goes is
     * not followed past the join, and a store no longer shows as a move
     * another arm made.  Marked instead) */
    for (uint32_t a = 0; a < k; a++)
        if (!arms[a].dead && arms[a].v.k == OM_VIEW && arms[a].v.root) uncount(os, arms[a].v.root, sp);
    for (uint32_t i = 0; i < n && i < os->n_live && alive; i++) {
        Binding *b = os->live[i];
        uint32_t u = 0;
        for (uint32_t a = 0; a < k; a++) if (!arms[a].dead) u |= arms[a].st[i];
        for (uint32_t a = 0; a < k; a++) {
            uint32_t m = arms[a].st[i];
            if (arms[a].dead || m == u || (m & ST_WHOLE)) continue;
            if (arms[a].v.k == OM_VIEW && arms[a].v.root == b) {
                if (!((u & ST_WHOLE) && share_fn(os, b, sp)))
                    refuse(os, sp, "one path moves a local another path's value still views", b, NULL);
                continue;
            }
            if (!(m & ST_WHOLE)) tv_owner_unfreed(os, b, sp);
            if (os->dry) continue;
            /* this arm still holds what another gave away: it frees that */
            st_set(b, m);
            os->force_mask = (u & ST_WHOLE) ? 0 : (u & ~m);
            g_join_drop = (u & ST_WHOLE) != 0;
            place_drops(os, arms[a].slot, &b, 1);
            g_join_drop = false;
            os->force_mask = 0;
        }
        st_set(b, u);
    }
    os->dead = alive == 0;
}

/* Join two branch values that reach the same reader. */
static OVal join_val(Os *os, OVal a, OVal b, bool a_dead, bool b_dead, Span sp, const Type *ty) {
    if (a.k == OM_BOT && b.k == OM_BOT && !a_dead && !b_dead) { a.nul = a.nul || b.nul; return a; }
    if (a_dead || a.k == OM_BOT) return b;
    if (b_dead || b.k == OM_BOT) return a;
    if (a.k == OM_NONE) return b;
    if (b.k == OM_NONE) return a;
    if (a.k == OM_OWNED && b.k == OM_OWNED) return a;
    if (a.k == OM_VIEW && b.k == OM_VIEW) {
        if (a.temp || b.temp) {
            refuse(os, sp, "a view of a temporary leaves a branch", NULL, ty);
            a.temp = NULL;
        }
        bool called = false;
        for (uint32_t i = 0; !called && g_join_x && i < g_n_called_join; i++)
            called = g_called_join[i] == g_join_x;
        if (a.root != b.root && called && !a.temp && !b.temp && !a.g && !b.g &&
            called_join_borrowed(a.root) && called_join_borrowed(b.root)) {
            a.root = NULL;
            a.whole = false;
        } else if (a.root != b.root) {
            /* a view of one of two: neither is freed here */
            g_give_span = sp;
            g_gu_why = GU_EITHER;
            give(os, a);
            give(os, b);
            g_gu_why = 0;
            a.root = NULL;
            a.whole = false;
        }
        a.whole = a.whole && b.whole;
        a.deep = a.deep || b.deep;
        if (a.field != b.field) a.field = 0;
        if (a.g != b.g) a.g = NULL;
        return a;
    }
    refuse(os, sp, "a value is owned on one path and borrowed on another", NULL, ty);
    OVal v = { OM_VIEW, NULL, false, NULL, 0, false, false, NULL };
    return v;
}
/* In a consuming context each arm's leaf was finished on its own; the join
 * has nothing left to decide. */
static bool generic_visit(const Expr *c, void *ud);

/* Does every part of the matched constructor that may own memory have a
 * binder?  (A part with none cannot be taken out, so the arm cannot take.) */
static bool arm_binds_all(Os *os, const MatchArm *arm) {
    const CtorDef *c = arm->pattern.ctor;
    if (!c) return false;
    for (uint32_t j = 0; j < arm->pattern.n_bindings && j < c->n_fields; j++) {
        if (arm->pattern.bindings[j]) continue;
        const Type *ft = c->fields[j].full_type;
        if (ft && tracked(os, ft) && !borrowy(ft)) return false;
    }
    return true;
}

/* The arms of the match `x` over the value `sv`.  `take`: the scrutinee is an
 * owner this match spends -- an arm's binders own what they bind, and the
 * node it sat in (`boxed`) is freed after the arm. */
static bool g_match_noglue;   /* walk_match to match_arms: the scrutinee is a sum with no free */
/* A constructor that holds nothing to free: no fields, or plain numbers. */
static bool ctor_holds_nothing(const CtorDef *c) {
    if (!c) return false;
    for (uint32_t i = 0; i < c->n_fields; i++) {
        const CtorField *f = &c->fields[i];
        if (f->full_type || f->erased_adt || f->drop_inner_def) return false;
        if (f->kind != TY_INT && f->kind != TY_BOOL && f->kind != TY_FLOAT) return false;
    }
    return true;
}
/* Does arm `i` of the match `x` only see values that hold nothing: its
 * constructor does, or it is a wildcard and so does every constructor no
 * unguarded arm before it names? */
static bool arm_holds_nothing(const Expr *x, uint32_t i) {
    const MatchArm *arm = &x->as.match_.arms[i];
    const MatchPattern *p = &arm->pattern;
    if (p->is_var || p->var_binding || p->is_literal) return false;
    if (p->ctor) return ctor_holds_nothing(p->ctor);
    if (!p->is_wildcard) return false;
    const Type *t = &x->as.match_.scrutinee->type;
    const AdtDef *d = t->kind == TY_ADT ? t->as.adt_.def : NULL;
    if (!d) return false;
    for (uint32_t ci = 0; ci < d->n_ctors; ci++) {
        bool named = false;
        for (uint32_t j = 0; j < i && !named; j++)
            named = x->as.match_.arms[j].pattern.ctor == d->ctors[ci] && !x->as.match_.arms[j].guard;
        if (!named && !ctor_holds_nothing(d->ctors[ci])) return false;
    }
    return true;
}
static OVal match_arms(Os *os, Expr *x, OVal sv, bool take, bool boxed, SCtx ctx) {
    uint32_t n = os->n_live;
    /* A sum left to the base compiler (osig_sum_left_to_base: stored by
     * value, no node of its own): in an arm of a taking match whose
     * constructor holds nothing, nothing of the scrutinee is left.  It is
     * spent there, as it is in an arm that took its parts, so no free is
     * owed and none is said to be missing (probe n797).
     * TUR_OSIG_NO_EMPTY_ARM_SPENT=1: as before. */
    /* The scrutinee is a local that is never assigned and was bound to a
     * constructor call, `(let [r (Ok ..)] (match r ..))`: an arm for another
     * constructor never runs, so no free is owed on it and none is said to
     * be missing there.  TUR_OSIG_NO_KNOWN_CTOR=1: as before. */
    const CtorDef *known = NULL;
    {
        const Expr *sx = x->as.match_.scrutinee;
        while (sx && sx->kind == EX_ASCRIBE) sx = sx->as.ascribe_.inner;
        const Binding *sb = sx && sx->kind == EX_VAR ? sx->as.var.binding : NULL;
        const Expr *in = sb && !sb->is_mut && !sb->is_mut_cell && !sb->is_global && !sb->is_param
                             ? sb->let_init : NULL;
        while (in && in->kind == EX_ASCRIBE) in = in->as.ascribe_.inner;
        if (in && in->kind == EX_CALL && in->as.call_.ctor && !getenv("TUR_OSIG_NO_KNOWN_CTOR"))
            known = in->as.call_.ctor;
    }
    bool m_noglue = g_match_noglue;
    bool lam_all = take && m_noglue && sv.k == OM_VIEW && sv.root && sv.root != &g_dry_owner &&
                   !getenv("TUR_OSIG_NO_LAM_TAKEN");
    const Type *msty = x->as.match_.scrutinee ? &x->as.match_.scrutinee->type : NULL;
    bool base_sum = take && msty && msty->kind == TY_ADT && osig_sum_left_to_base(msty->as.adt_.def) &&
                    !getenv("TUR_OSIG_NO_EMPTY_ARM_SPENT");
    uint32_t k = x->as.match_.n_arms;
    uint32_t *before = snap(os);
    bool dead0 = os->dead;
    OArm *arms = (OArm *)calloc(k + 1, sizeof *arms);
    OVal r = OV_NONE;
    bool have = false, all_dead = true;
    for (uint32_t i = 0; i < k; i++) {
        MatchArm *arm = &x->as.match_.arms[i];
        restore(os, before, n);
        os->dead = dead0;
        if (known && arm->pattern.ctor && arm->pattern.ctor != known && arm->pattern.ctor->name != known->name)
            os->dead = true;
        uint32_t live_arm = os->n_live;
        bool takes = take && arm_binds_all(os, arm);
        bool took = false;
        for (uint32_t j = 0; j < arm->pattern.n_bindings; j++) {
            Binding *pb = arm->pattern.bindings[j];
            if (!pb) continue;
            OVal pv = { OM_VIEW, sv.k == OM_VIEW ? sv.root : NULL, false, NULL, 0,
                        sv.k == OM_VIEW && sv.deep, false, sv.k == OM_VIEW ? sv.g : NULL };
            /* (a scrutinee not seen produced yet -- a callee a later round
             * reads: so is its payload.  As a view of nobody it would stay
             * one, and the function's value with it) */
            if (sv.k == OM_BOT && !sv.nul && !g_final) pv.k = OM_BOT;
            if (takes && tracked(os, &pb->type) && !borrowy(&pb->type)) {
                pv = OV_OWNED;
                took = true;
                if ((boxed || local_frees_fns(os, sv.root)) && !os->dry && fn_bind(pb))
                    pb->osig_fn_fate = 3;
            }
            else if (sv.k == OM_VIEW && sv.whole && sv.root && !sv.temp && arm->pattern.ctor &&
                     arm->pattern.ctor->n_fields == 1 && tracked(os, &pb->type) && !borrowy(&pb->type))
                pv.field = FLD_PAYLOAD;   /* the constructor's one payload */
            bind_role(os, pb, pv);
        }
        if (arm->pattern.var_binding) {
            OVal pv = sv;
            pv.temp = NULL;
            pv.field = 0;
            if (pv.k != OM_VIEW) pv = OV_NONE;
            bind_role(os, arm->pattern.var_binding, pv);
        }
        /* this arm's binders own the payload: the scrutinee is spent */
        if (took) { st_set(sv.root, ST_WHOLE); if (sv.root != &g_dry_owner) frees_fns_mark(os, sv.root); }
        else if (lam_all) {
            /* (an arm that took nothing: it must bind nothing tracked) */
            if (arm->pattern.is_var || arm->pattern.var_binding || arm->pattern.is_wildcard ||
                arm->pattern.is_literal || !arm->pattern.ctor)
                lam_all = false;
            for (uint32_t j = 0; lam_all && j < arm->pattern.n_bindings; j++) {
                const Binding *pb = arm->pattern.bindings[j];
                if (pb && (tracked(os, &pb->type) || pb->type.kind == TY_FN || holds_closure(&pb->type, 0)))
                    lam_all = false;
            }
        }
        if (arm->guard) (void)walk(os, &arm->guard, SX_USE);
        OVal a = walk(os, &arm->body, ctx);
        a = scope_value(os, live_arm, a, x->span, &x->type);
        scope_end(os, live_arm, &arm->body, x->span);
        /* (at the arm's end, not its start: the arm may still read the
         * scrutinee, `(End) (size c)`) */
        if (base_sum && !took && sv.root && !os->dead && st_get(sv.root) == 0 &&
            arm_holds_nothing(x, i))
            st_set(sv.root, ST_WHOLE);
        if (took && boxed && !os->dry && !os->dead && sv.root != &g_dry_owner) {
            sv.root->osig_shell = true;
            place_drops(os, &arm->body, &sv.root, 1);
            sv.root->osig_shell = false;
        }
        arms[i].slot = &arm->body;
        arms[i].st = snap(os);
        arms[i].dead = os->dead;
        arms[i].v = a;
        if (!os->dead) {
            if (!have) { r = a; have = true; }
            else if (!consuming(ctx)) {
                g_join_x = x;
                r = join_val(os, r, a, false, false, x->span, &x->type);
                g_join_x = NULL;
            }
            else if (r.k != OM_OWNED) r = a;
            all_dead = false;
        }
    }
    join_arms(os, arms, k, n, x->span);
    if (lam_all && k && !os->dry && g_final) lamtaken_add(sv.root);
    for (uint32_t i = 0; i < k; i++) free(arms[i].st);
    free(arms);
    free(before);
    if (k == 0) os->dead = dead0;
    if (all_dead && k) r.k = OM_BOT;
    return r;
}

/* Would the arms be refused with the scrutinee only borrowed? */
static bool match_needs_take_walk(Os *os, Expr *x, OVal sv, SCtx ctx) {
    uint32_t n = os->n_live, nc0 = os->n_caps;
    uint32_t *st = snap(os);
    bool dry0 = os->dry, dead0 = os->dead, op0 = os->cur ? os->cur->opaque : false, ch0 = g_changed;
    uint32_t ref0 = os->refusals, rp0 = os->ret_params, cons0 = os->consumed;
    uint32_t fld0 = os->ret_fld;
    bool any0 = os->ret_any, null0 = os->ret_null;
    uint8_t ret0 = os->ret;
    bool ga0 = os->gen_apply;
    os->dry = true;
    os->gen_apply = false;
    os->refusals = 0;
    (void)match_arms(os, x, sv, false, false, ctx);
    bool need = os->refusals != 0;
    os->dry = dry0; os->dead = dead0; os->refusals = ref0;
    os->gen_apply = ga0;
    os->ret = ret0; os->ret_params = rp0; os->consumed = cons0;
    os->ret_fld = fld0; os->ret_any = any0; os->ret_null = null0;
    if (os->cur) os->cur->opaque = op0;
    g_changed = ch0;
    os->n_live = n;
    os->n_caps = nc0;
    restore(os, st, n);
    free(st);
    return need;
}

static bool match_needs_take(Os *os, Expr *x, OVal sv, SCtx ctx) {
    int mode = trial_mode();
    if (!mode) return match_needs_take_walk(os, x, sv, ctx);
    uint64_t salt = 0x200 + (uint64_t)ctx;
    salt = tk_mix(salt, (uint64_t)sv.k + (sv.whole ? 16 : 0) + (sv.deep ? 32 : 0) + (sv.nul ? 64 : 0) +
                        (sv.temp ? 128 : 0) + ((uint64_t)sv.field << 8));
    salt = tk_mix(salt, (uint64_t)(uintptr_t)sv.root);
    salt = tk_mix(salt, (uint64_t)(uintptr_t)sv.g);
    if (sv.root) salt = tk_mix(salt, tk_state(sv.root));
    uint64_t key = trial_key(os, x, salt);
    OTrial *t = trial_entry(x, key);
    if (t->used) {
        bool ans = t->ans != 0;
        g_trial_hit++;
        if (mode == 2) {
            bool fresh = match_needs_take_walk(os, x, sv, ctx);
            if (fresh != ans) { trial_report(os, x, "match", ans, fresh); ans = fresh; }
        }
        return ans;
    }
    g_trial_run++;
    bool need = match_needs_take_walk(os, x, sv, ctx);
    trial_put(x, key, need ? 1 : 0);
    return need;
}

static OVal walk_match(Os *os, Expr **slot, SCtx ctx) {
    Expr *x = *slot;
    OVal sv = walk(os, &x->as.match_.scrutinee, SX_USE);
    const Type *sty = &x->as.match_.scrutinee->type;
    bool str = tracked(os, sty);
    OTemp tmp;
    memset(&tmp, 0, sizeof tmp);
    Expr **tmp_ts = &x->as.match_.scrutinee;
    bool have_tmp = false;
    /* A fresh scrutinee is owned by the match: a hidden owner. */
    if (str && (sv.k == OM_OWNED || (sv.k == OM_VIEW && sv.temp))) {
        Expr **ts = sv.k == OM_OWNED ? &x->as.match_.scrutinee : sv.temp;
        tmp_ts = ts;
        bool whole = sv.k == OM_OWNED;
        tmp = temp_open(os, ts);
        have_tmp = true;
        sv.k = OM_VIEW; sv.root = tmp.b; sv.whole = whole; sv.temp = NULL; sv.field = 0;
    }
    /* An owner's payload can be taken out arm by arm: a fresh scrutinee
     * always is; a named owner is when the arms need to own a part. */
    bool unboxed = str && sty->kind != TY_TYVAR && osig_type_unboxed_sum(os->e, sty);
    bool boxed = str && !unboxed && sty->kind != TY_TYVAR && osig_type_boxed_sum(os->e, sty);
    /* A sum this pass has no free for (its payload is a lambda, or a struct
     * of one: osig_type_droppable): nobody frees the scrutinee, so an arm
     * that needs to own its payload may take it, and the node stays unfreed,
     * as it would have.  Not in the library: a library function this
     * makes checked would start to say it consumes what callers read
     * again (`st-length`'s stream, read twice by `logic-unify-basic`). */
    bool noglue = str && !unboxed && !boxed && sty->kind != TY_TYVAR && user_fn(os) &&
                  !osig_type_droppable(os->e, sty) && holds_closure(sty, 0);
    bool cand = (unboxed || boxed || noglue) && sv.k == OM_VIEW && sv.whole && sv.root &&
                sv.root->osig_role == ROLE_OWNER && !sv.root->osig_captured && !cap_any(os, sv.root) &&
                st_get(sv.root) == 0;
    bool take = cand && ((have_tmp && !noglue) || match_needs_take(os, x, sv, ctx));
    if (!take && !have_tmp && (unboxed || boxed || noglue) && user_fn(os) &&
        x->as.match_.scrutinee->kind == EX_GET_FIELD && sv.k == OM_VIEW && !sv.whole && !sv.deep &&
        !sv.temp && sv.field >= 1 && sv.field <= 31 && sv.root && sv.root->osig_role == ROLE_OWNER &&
        !sv.root->osig_captured && !cap_any(os, sv.root) && sv.root->osig_moved == MV_NO &&
        !(sv.root->osig_fmoved & (1u << (sv.field - 1))) && match_needs_take(os, x, sv, ctx)) {
        /* `(match (.b w) (B h) h ...)`: one field of a struct this function
         * owns, whose arms need to own a part.  The field moves out, as it
         * would as a value (finish), and is then a fresh scrutinee. */
        sv.root->osig_fmoved |= 1u << (sv.field - 1);
        if (!os->dry) taken_add(sv.root);
        frees_fns_mark(os, sv.root);
        tmp = temp_open(os, &x->as.match_.scrutinee);
        have_tmp = true;
        sv.root = tmp.b; sv.whole = true; sv.field = 0;
        take = true;
    }
    if (g_trace && g_final && noglue) fprintf(stderr, "osig: noglue-match line %u take=%d\n", (unsigned)x->span.line, take);
    bool mng0 = g_match_noglue;
    g_match_noglue = noglue;
    OVal r = match_arms(os, x, sv, take, boxed, ctx);
    g_match_noglue = mng0;
    if (have_tmp) {
        if (r.k == OM_VIEW && r.root == tmp.b && tmp.b != &g_dry_owner) {
            refuse(os, x->span, "the value of a `match` views its temporary scrutinee", NULL, &x->type);
            r.root = NULL;
        }
        if (r.k == OM_VIEW && r.root == &g_dry_owner) r.root = NULL;
        temp_close_ordered(os, slot, tmp, tmp_ts, false);
    }
    return r;
}

/* Is `c` a call whose value its summary says is fresh -- every function it
 * can reach hands back a value it owns (a dictionary method each of whose
 * instances builds its result)?  A cast that types that call's word (an
 * erased method result read back as `(ExprF B)`) then holds the only owner
 * of it, as the call would if its type were not erased. */
/* A read of an element whose type the callee has erased to a word -- the
 * `(reinterpret int -> A (vec-get v i))` a generic function's body is
 * written as -- is still a view of the container.  Read as a view of
 * nobody, `(defn get-it [A] [v : (Vec A) i : int] : A (vec-get v i))`
 * handed its callers a value nothing could make stale: `(let [a (get-it v
 * 0)] (vec-set! v 0 ..) (vec-len a))` read the freed element (probe n836;
 * fixture errors/owned-returns-read-kept; 2027-01-01).  walk_call leaves
 * the view here for the cast that wraps it.  TUR_OSIG_NO_ALIAS_ARGS=1: as
 * before. */
static bool word_cast_of_leaf_read(const Expr *c) {
    if (alias_off_early() || !c || c->kind != EX_CALL || c->as.call_.ctor || c->as.call_.fn_expr) return false;
    const Binding *fb = loop_fn(c->as.call_.fn_binding);
    return fb && fb->is_global && !fb->closure_fn_binding && leaf_is_read(fn_name(fb));
}
static bool word_cast_of_fresh_call(Os *os, const Expr *c) {
    /* (through the `let`s a lifted lambda argument is bound by: their
     * value is their body's) */
    for (int d = 0; c && (c->kind == EX_LET || c->kind == EX_LETREC) && d < 4; d++) c = c->as.let_.body;
    if (!c || c->kind != EX_CALL || c->as.call_.ctor) return false;
    uint32_t cons = 0, rp = 0;
    uint8_t ret = R_VIEW;
    bool opq = false;
    bool ok = callee_summary(os, c, &cons, &ret, &rp, &opq) && !opq &&
              /* (a value not seen yet -- a recursive call in the first
               * rounds -- may still turn out owned; the last round asks for
               * owned) */
              (ret == R_OWNED || (ret == R_BOT && !g_final)) && !rp &&
              !g_cs_null;
    if (g_trace && g_final)
        fprintf(stderr, "osig: word-cast-of-call line %u: %s\n", (unsigned)c->span.line,
                ok ? "fresh, owned here" : "not known fresh");
    return ok;
}
static OVal walk_kind(Os *os, Expr **slot, SCtx ctx);
static OVal walk(Os *os, Expr **slot, SCtx ctx) {
    uint32_t n0 = g_n_pend_ret;
    OVal v = walk_kind(os, slot, ctx);
    if (g_n_pend_ret > n0 && *slot) {
        /* the retains of the stores under this expression (retain_pend) */
        switch ((*slot)->kind) {
        case EX_VAR: case EX_ASCRIBE: case EX_FN_TO_FAT: case EX_POLY_TO_FAT: case EX_POLY_WRAP:
            break;   /* (the value itself: the expression around it takes them) */
        case EX_CALL: case EX_MAKE_STRUCT: case EX_DO: case EX_LET: case EX_SET: case EX_SET_FIELD:
            for (uint32_t i = g_n_pend_ret; i-- > n0;) {
                Binding *b = g_pend_ret[i];
                if (b->osig_counted && !retain_wrap(os, slot, b, g_pend_ret_at[i]))
                    uncount(os, b, g_pend_ret_sp[i]);
            }
            g_n_pend_ret = n0;
            break;
        default:
            for (uint32_t i = n0; i < g_n_pend_ret; i++) uncount(os, g_pend_ret[i], g_pend_ret_sp[i]);
            g_n_pend_ret = n0;
            break;
        }
    }
    return v;
}
static OVal walk_kind(Os *os, Expr **slot, SCtx ctx) {
    Expr *x = *slot;
    if (!x) return OV_NONE;
    switch (x->kind) {
    case EX_VAR:  return walk_var(os, slot, ctx);
    case EX_CALL: return walk_call(os, slot, ctx);
    case EX_LET:  return walk_let(os, slot, ctx);
    case EX_LETREC: {
        /* Loops called by name (loop_fn, settled before the rounds by
         * loops_settle): one that captures nothing is a name for a
         * file-scope function; one that captures is read as its lifted
         * function.  Neither is a value here -- a use as one anywhere made
         * it no loop -- and the letrec is its body. */
        uint32_t nb = x->as.let_.n;
        bool plain = nb > 0;
        for (uint32_t i = 0; plain && i < nb; i++) {
            Binding *lb = x->as.let_.bindings[i].binding;
            Expr *in = x->as.let_.bindings[i].init;
            if (!lb || !in) { plain = false; break; }
            if (in->kind == EX_VAR) {
                Binding *g = loop_fn(lb);
                plain = g != lb && loop_fn(in->as.var.binding) == g;
                continue;
            }
            if (!lb->osig_loop_ok || lb->osig_loop_val) { plain = false; break; }
            /* One over a tracked capture may only read it: it hands none
             * on, frees or discards no part of one, and its value is a
             * view of none or of exactly one, by name (ret_one_cap: the
             * call is then a read of that variable).  What
             * the rounds find is checked here; a loop that fails is no
             * loop from then on, and the rounds start over without what
             * its callers took from it. */
            const struct Closure *cl = in->as.closure_.closure;
            bool tr_cap = false;
            for (uint32_t k = 0; k < cl->n_captures; k++)
                if (cl->captures[k] && cl->captures[k]->osig_counted) uncount(os, cl->captures[k], x->span);
            for (uint32_t k = 0; k < cl->n_captures; k++)
                if (cl->captures[k] && !cl->captures[k]->is_global && tracked(os, &cl->captures[k]->type))
                    tr_cap = true;
            OsFn *pf = fn_find(cl->fn);
            if (tr_cap && pf && (pf->gives_cap || pf->frees_cap || pf->inval_cap || pf->opaque ||
                                 (pf->tr_ret && (pf->ret == R_VIEW || pf->ret == R_MIXED) &&
                                  !ret_one_cap(pf)))) {
                if (g_trace)
                    fprintf(stderr, "osig: no-loop %s: what it captures does not stay the caller's\n",
                            fn_name(lb));
                lb->osig_loop_ok = false;
                lb->osig_loop_val = true;
                pf->is_closure = true;
                g_loop_flip = true;
                g_changed = true;
                plain = false;
            }
        }
        if (!plain && nb == 1 && x->as.let_.bindings[0].binding && x->as.let_.bindings[0].init &&
            x->as.let_.bindings[0].init->kind == EX_CLOSURE && x->as.let_.bindings[0].init->as.closure_.closure) {
            /* One lambda that does not name itself (a lifted lambda
             * argument, `(fmap xs (fn [c] ...))`): no recursion is bound,
             * so it is a `let` of the lambda -- which borrows what it
             * captured until it is seen to leave. */
            const struct Closure *cl = x->as.let_.bindings[0].init->as.closure_.closure;
            bool self = false;
            for (uint32_t k = 0; k < cl->n_captures; k++)
                if (cl->captures[k] == x->as.let_.bindings[0].binding) self = true;
            if (!self && cl->fn && cl->fn->body) {
                g_pco_b = x->as.let_.bindings[0].binding;
                g_pco_fault = false;
                uses_visit(cl->fn->body, NULL);
                self = g_pco_fault;
            }
            if (!self) return walk_let(os, slot, ctx);
        }
        if (!plain) goto generic;
        for (uint32_t i = 0; i < nb; i++) {
            Expr *in = x->as.let_.bindings[i].init;
            if (in->kind == EX_VAR)
                (void)fn_register(loop_fn(x->as.let_.bindings[i].binding)->source_fn_def, false);
        }
        return walk(os, &x->as.let_.body, ctx);
    }
    case EX_MATCH: return walk_match(os, slot, ctx);
    case EX_ASCRIBE:
        if (tracked(os, &x->type) && x->as.ascribe_.inner &&
            (x->as.ascribe_.inner->kind == EX_NIL_LIT ||
             (x->as.ascribe_.inner->kind == EX_INT_LIT && x->as.ascribe_.inner->as.i == 0))) {
            /* the null of a tracked type (`(:: 0 (Cons A))`): nothing to own */
            OVal bot = { OM_BOT, NULL, false, NULL, 0, false, true, NULL };
            return finish(os, slot, bot, ctx);
        }
        if (tracked(os, &x->type) && !tracked(os, &x->as.ascribe_.inner->type) &&
            x->as.ascribe_.inner->type.kind != TY_FN) {
            /* a cast that makes a tracked value out of a plain word: where it
             * came from cannot be read off the code, so nothing is assumed
             * about the function */
            if (word_cast_of_fresh_call(os, x->as.ascribe_.inner)) {
                (void)walk(os, &x->as.ascribe_.inner, SX_USE);
                return finish(os, slot, OV_OWNED, ctx);
            }
            OVal z = { OM_VIEW, &g_groot, false, NULL, 0, true, false, &g_gnone };
            const Expr *in = x->as.ascribe_.inner;
            if (in->kind == EX_VAR && in->as.var.binding && !in->as.var.binding->is_mut &&
                cur_param(os, in->as.var.binding))
                /* ... except a parameter of this function typed a plain word
                 * (an instance method written `(eq? [x y] ... (:: x (Vec A)))`):
                 * the word is the caller's argument, so the value is one
                 * nobody here owns -- it can be read, and not kept */
                return finish(os, slot, z, ctx);
            os->gen_ctx = SX_USE;
            os->gen_give = true;
            generic_visit(x->as.ascribe_.inner, os);
            if (os->cur && !os->cur->opaque) {
                if (g_trace)
                    fprintf(stderr, "osig: opaque-because %s: a cast makes a tracked value out of a word "
                                    "(line %u)\n", fn_name(os->cur->fd->binding), (unsigned)x->span.line);
                opq_note(os->cur, "a cast makes a value the pass tracks out of a plain pointer or integer, and "
                                  "where that came from cannot be read off the code", NULL, x->span.line);
                os->cur->opaque = true;
                g_changed = true;
            }
            return finish(os, slot, z, ctx);
        }
        /* (an ascription that erases the type hands the value to nobody) */
        return walk(os, &x->as.ascribe_.inner,
                    tracked(os, &x->type) || !tracked(os, &x->as.ascribe_.inner->type) ? ctx : SX_HAND);
    case EX_BYVAL_CLONE: return walk(os, &x->as.byval_clone_.expr, ctx);
    case EX_REINTERPRET:
        /* a compiler-written bit cast: only the one from a word to a tracked
         * value of a fresh call is read (as the cast above); the rest stay
         * with the generic walk */
        if (x->as.reinterpret_.expr && !x->as.reinterpret_.retain && tracked(os, &x->type) &&
            !tracked(os, &x->as.reinterpret_.expr->type) && x->as.reinterpret_.expr->type.kind != TY_FN &&
            word_cast_of_fresh_call(os, x->as.reinterpret_.expr)) {
            (void)walk(os, &x->as.reinterpret_.expr, SX_USE);
            return finish(os, slot, OV_OWNED, ctx);
        }
        if (x->as.reinterpret_.expr && !x->as.reinterpret_.retain && tracked(os, &x->type) &&
            !tracked(os, &x->as.reinterpret_.expr->type) && x->as.reinterpret_.expr->type.kind != TY_FN &&
            word_cast_of_leaf_read(x->as.reinterpret_.expr)) {
            OVal ev = { OM_VIEW, NULL, false, NULL, 0, false, false, NULL };
            g_erased_read.k = OM_NONE;
            g_erased_temp = false;
            (void)walk(os, &x->as.reinterpret_.expr, SX_USE);
            if (g_erased_read.k == OM_VIEW) ev = g_erased_read;
            bool of_temp = g_erased_temp;
            g_erased_read.k = OM_NONE;
            g_erased_temp = false;
            if (of_temp) {
                /* the element of a fresh container, which is freed when the
                 * read returns: `(map-get (map-assoc (map-new) 1 x) 1)` at
                 * a type the map boxes handed back freed memory (fixture
                 * generic-map-assoc-sig-tyvar-value, with the flag forced
                 * on; probe n847) */
                refuse(os, x->span, "a part of a temporary is kept", NULL, &x->type);
                return OV_NONE;
            }
            return finish(os, slot, ev, ctx);
        }
        goto generic;
    case EX_BUILTIN: {
        /* An operator that computes a plain value from its operands: they are
         * read where they stand, and a fresh one is freed after it. */
        const BuiltinSpec *bs = x->as.builtin.spec;
        bool plain = bs && !tracked(os, &x->type) &&
                     (bs->shape == BS_BIN_INFIX || bs->shape == BS_VARIADIC_FOLD ||
                      bs->shape == BS_PREFIX_UNARY || bs->shape == BS_DIV_CHECK ||
                      bs->shape == BS_PRINTLN_INT || bs->shape == BS_PRINTLN_FLOAT ||
                      bs->shape == BS_PRINTLN_BOOL || bs->shape == BS_PRINTLN_CSTR ||
                      bs->shape == BS_PRINTLN_UINT);
        if (!plain) goto generic;
        OTemp bt[48];
        uint32_t nb = 0;
        OFly fly[32];
        uint32_t n_fly = 0;
        for (uint32_t i = 0; i < x->as.builtin.n; i++) {
            Expr **as = &x->as.builtin.args[i];
            if (!*as) continue;
            /* a comparison keeps nothing: an operand cast down to a word
             * for it (the null test `(= (:: l :int) 0)`) is only read */
            if (x->type.kind == TY_BOOL)
                while ((*as)->kind == EX_ASCRIBE && (*as)->as.ascribe_.inner &&
                       !tracked(os, &(*as)->type) && (*as)->type.kind != TY_FN &&
                       tracked(os, &(*as)->as.ascribe_.inner->type))
                    as = &(*as)->as.ascribe_.inner;
            if (!tracked(os, &(*as)->type)) { (void)walk(os, as, SX_USE); continue; }
            OVal v = walk(os, as, SX_ARG);
            fly_note(fly, &n_fly, v, (*as)->span);
            if (v.k == OM_OWNED && nb < 24) {
                order_before(os, x->as.builtin.args, i, 0, as, NULL, 0, bt, &nb, 47);
                bt[nb++] = temp_open(os, as);
            } else if (v.k == OM_VIEW && v.temp && nb < 24) {
                order_before(os, x->as.builtin.args, i, 0, v.temp, NULL, 0, bt, &nb, 47);
                bt[nb++] = temp_open(os, v.temp);
            }
        }
        fly_check(os, fly, n_fly);
        for (uint32_t i = nb; i-- > 0;) temp_close(os, slot, bt[i]);
        return OV_NONE;
    }
    case EX_BORROW_IMMUT:
    case EX_BORROW_MUT: {
        /* a borrow is a view of what it borrows */
        Expr **in = x->kind == EX_BORROW_IMMUT ? &x->as.borrow_immut_.expr : &x->as.borrow_mut_.expr;
        OVal v = walk(os, in, SX_USE);
        if (v.k == OM_NONE || v.k == OM_BOT) return v;
        if (v.k == OM_OWNED) { v.k = OM_VIEW; v.root = NULL; v.whole = true; v.temp = in; }
        v.field = 0;
        return finish(os, slot, v, ctx);
    }
    case EX_DEREF:
        if (borrowy(&x->as.deref_.expr->type)) {
            /* reading through a borrow: a view, never the whole (nothing
             * moves out of a borrow) */
            OVal v = walk(os, &x->as.deref_.expr, SX_USE);
            if (!tracked(os, &x->type) || v.k == OM_BOT) return v.k == OM_BOT ? v : OV_NONE;
            if (v.k != OM_VIEW) { OVal z = { OM_VIEW, NULL, false, NULL, 0, false, false, NULL }; v = z; }
            v.whole = false;
            v.field = 0;
            return finish(os, slot, v, ctx);
        }
        goto generic;
    case EX_DO: {
        OVal v = OV_NONE;
        uint32_t last = x->as.do_.n;
        while (last > 0 && x->as.do_.items[last - 1] &&
               x->as.do_.items[last - 1]->kind == EX_DEFER) last--;
        for (uint32_t i = 0; i < x->as.do_.n; i++) {
            Expr **is = &x->as.do_.items[i];
            if (!*is) continue;
            if (i + 1 == last) { v = walk(os, is, ctx); continue; }
            (void)discard_here(os, is, walk(os, is, SX_DISCARD));
        }
        return v;
    }
    case EX_IF: {
        (void)walk(os, &x->as.if_.cond, SX_USE);
        uint32_t n = os->n_live;
        uint32_t *before = snap(os);
        bool dead0 = os->dead;
        OArm arms[2];
        bool has_else = x->as.if_.else_or_null != NULL;
        /* An `if` with one arm (`when`) yields nothing: the arm's value is
         * discarded there.  (With two, the arms have one type, and whoever
         * reads the `if` owns its value.) */
        OVal a = walk(os, &x->as.if_.then_, has_else ? ctx : SX_DISCARD);
        if (!has_else && !os->dead && discard_here(os, &x->as.if_.then_, a)) a = OV_NONE;
        arms[0].slot = &x->as.if_.then_;
        arms[0].st = snap(os);
        arms[0].dead = os->dead;
        arms[0].v = a;
        restore(os, before, n);
        os->dead = dead0;
        OVal b = OV_NONE;
        if (has_else) b = walk(os, &x->as.if_.else_or_null, ctx);
        arms[1].slot = &x->as.if_.else_or_null;
        arms[1].st = snap(os);
        arms[1].dead = os->dead;
        arms[1].v = b;
        bool td = arms[0].dead, ed = arms[1].dead;
        join_arms(os, arms, 2, n, x->span);
        free(arms[0].st);
        free(arms[1].st);
        free(before);
        if (!has_else) return OV_NONE;
        if (td && ed) { OVal bot = { OM_BOT, NULL, false, NULL, 0, false, false, NULL }; return bot; }
        if (consuming(ctx)) return td ? b : ed ? a : (a.k == OM_OWNED ? a : b);
        g_join_x = x;
        OVal jv = join_val(os, a, b, td, ed, x->span, &x->type);
        g_join_x = NULL;
        return jv;
    }
    case EX_WHILE: {
        /* once dry: a move of an outer owner in one turn is a use after a
         * move in the next */
        uint32_t n = os->n_live;
        uint32_t *before = snap(os);
        bool dry0 = os->dry, dead0 = os->dead;
        uint32_t ref0 = os->refusals;
        bool ga0 = os->gen_apply;
        os->dry = true;
        os->gen_apply = false;
        (void)walk(os, &x->as.while_.cond, SX_USE);
        OVal bd = walk(os, &x->as.while_.body, SX_DISCARD);
        os->dry = dry0;
        os->gen_apply = ga0;
        uint32_t in_turn = os->refusals - ref0;
        os->refusals = ref0;
        bool marked = false;
        for (uint32_t i = 0; i < n; i++)
            if (st_get(os->live[i]) != before[i]) {
                /* (a lambda handed on in every turn has as many holders) */
                if (!(before[i] & ST_WHOLE) && st_get(os->live[i]) == ST_WHOLE &&
                    share_fn(os, os->live[i], x->span)) {
                    marked = true;
                    continue;
                }
                refuse(os, x->span, !(before[i] & ST_WHOLE) ? "a local is moved inside a loop"
                                                       : "a moved local is assigned inside a loop",
                       os->live[i], NULL);
            }
        /* Inside a dry walk the turn just walked is the walk below: the
         * same state, the same mode.  It stands, unless it marked a lambda
         * shared, which the second walk would have seen from its start.
         * (Nested loops otherwise double the walks at every level.) */
        if (dry0 && !marked && trial_mode()) {
            os->refusals += in_turn;
        } else {
            restore(os, before, n);
            os->dead = dead0;
            (void)walk(os, &x->as.while_.cond, SX_USE);
            bd = walk(os, &x->as.while_.body, SX_DISCARD);
        }
        if (bd.k == OM_OWNED && tracked(os, &x->as.while_.body->type)) {
            OTemp t = temp_open(os, &x->as.while_.body);
            temp_close(os, &x->as.while_.body, t);
        }
        restore(os, before, n);
        os->dead = dead0;
        free(before);
        return OV_NONE;
    }
    case EX_RETURN: {
        if (x->as.return_.value) (void)walk(os, &x->as.return_.value, SX_RET);
        for (uint32_t i = 0; !os->dead && i < os->n_live; i++)
            if (os->live[i]->osig_moved == MV_NO) tv_owner_unfreed(os, os->live[i], x->span);
        if (!os->dry && !os->dead) {
            /* this path frees what it still owns */
            Elab *e = os->e;
            Expr *items[66];
            uint32_t k = 0;
            for (uint32_t i = os->n_live; i-- > 0 && k < 64;) {
                Binding *b = os->live[i];
                if (b->osig_moved != MV_NO) continue;
                Expr *d = mk_drop(os, b, x->span);
                if (d) items[k++] = d;
            }
            if (k) {
                items[k++] = x;
                Expr *blk = mk_do(e, items, k, x->type, x->span);
                Expr *val = x->as.return_.value;
                if (val && val->kind != EX_VAR && !void_type(&val->type)) {
                    Binding *r = mk_local(e, "r", val->type, x->span);
                    x->as.return_.value = mk_var(e, r, x->span);
                    blk = mk_let1(e, r, val, blk, x->span);
                }
                *slot = blk;
            }
        }
        os->dead = true;
        return OV_NONE;
    }
    case EX_SET: {
        Binding *t = x->as.set_.target;
        if (!t || !x->as.set_.value) return OV_NONE;
        if (!tracked(os, &t->type) || (glue_only(os, &t->type) && t->is_global)) {
            if (t->is_global && g_final && (!os->dry || os->in_generic)) {
                if (osig_type_boxes_payload(os->e, &t->type)) warn_kept(t, x->span, KEPT_SHARED);
                else if (osig_type_reaches_container(os->e, &t->type))
                    warn_kept(t, x->span, KEPT_NO_FREE);
                /* (a function value inside, behind a box the sum keeps -- a
                 * sum of a struct that holds a lambda: nothing frees it) */
                else if (holds_closure_erased(&t->type)) warn_kept(t, x->span, KEPT_SHARED);
                /* (and what a thread leaves in it: TUR-W0728) */
                if (!os->dry && g_threads && t->is_thread_local && t->is_mut &&
                    (osig_type_boxes_payload(os->e, &t->type) ||
                     osig_type_reaches_container(os->e, &t->type) || holds_closure_erased(&t->type)))
                    warn_tl_exit(t, x->span);
            }
            OVal gv = walk(os, &x->as.set_.value, SX_USE);
            /* (a read of a container's element put in a global of a type the
             * container frees through glue: the container still frees it) */
            if (gv.k == OM_VIEW && gv.deep && gv.root && !gv.temp && glue_only(os, &t->type))
                refuse(os, x->as.set_.value->span,
                       gv.root == &g_groot
                           ? "a value a global (or an unknown call) holds is stored where an owner is needed"
                           : "a part of a local is stored where an owner is needed",
                       gv.root == &g_groot || gv.root == &g_caproot ? NULL : gv.root, &t->type);
            return OV_NONE;
        }
        os->frees = true;   /* (the value it held) */
        if (t->osig_role == ROLE_OWNER) {
            (void)walk(os, &x->as.set_.value, SX_STORE);
            if (t->osig_moved == MV_NO && !os->dry && !cap_any(os, t)) {
                /* it still holds a value: that one is freed first (unless a
                 * lambda in scope captured it: the lambda has the old one) */
                Elab *e = os->e;
                g_drop_replaced = 1;
                Expr *d = mk_drop(os, t, x->span);
                g_drop_replaced = 0;
                if (!d && fn_bind(t) && t->is_mut && !t->is_param && !t->osig_shared)
                    warn_mut_fn_set(os, t, x->span);
                if (d) {
                    setdrop_add(t);
                    Expr *val = x->as.set_.value;
                    Binding *nv = mk_local(e, "n", val->type, x->span);
                    x->as.set_.value = mk_var(e, nv, x->span);
                    Expr *items[2] = { d, x };
                    *slot = mk_let1(e, nv, val, mk_do(e, items, 2, x->type, x->span), x->span);
                }
            }
            st_set(t, 0);
            t->osig_gen = ++g_gen_ctr;
            return OV_NONE;
        }
        if (t->is_global && t->osig_role == ROLE_NONE && !borrowy(&t->type)) {
            /* Inside its own assignment a global is an owner like a local:
             * the new value may take it, or parts of it, over.  What is left
             * of the old value is freed before the new one is stored.  While
             * it is taken apart nothing else may look at a global. */
            os->g_sets = true;
            t->osig_role = ROLE_OWNER;
            t->osig_captured = false;
            t->osig_ppin = false;
            t->osig_shell = false;
            t->osig_param_idx = 0;
            st_set(t, 0);
            uint32_t at = os->n_live;
            live_push(os, t);
            uint32_t touch0 = os->g_touch;
            g_store_global++;
            (void)walk(os, &x->as.set_.value, SX_STORE);
            g_store_global--;
            uint32_t st = st_get(t);
            for (uint32_t i = at; i < os->n_live; i++)
                if (os->live[i] == t) {
                    memmove(&os->live[i], &os->live[i + 1], (os->n_live - i - 1) * sizeof *os->live);
                    os->n_live--;
                    break;
                }
            if (st != 0 && os->g_touch != touch0)
                refuse(os, x->span, "a global is taken apart while a call may read or assign a global", t,
                       &t->type);
            /* (hole 37: the new value took the old one, or a part of it,
             * and whatever took it may free it -- `(set! gk (match (. (St
             * (None) gk) o) ..))` frees the struct once `.o` is read.  A
             * lambda that captured a view of the global earlier then reads
             * freed memory: the generator's seed 184 program 194, probe
             * n757; step 8, twenty-eighth part.  A plain `(set! gk (mk 0))`
             * there keeps the old value and says so; this cannot, the taker
             * owns it.  Decided once every function is walked, as the kept
             * free below is: a later function may be the one that hands the
             * global on.  TUR_OSIG_NO_GTAKE_KEPT_REFUSAL=1 for the old
             * behaviour.) */
            if (st != 0 && !os->dry && !getenv("TUR_OSIG_NO_GTAKE_KEPT_REFUSAL"))
                gdefer_add(NULL, NULL, x, t, x->span);
            /* (what is kept is said, once per global) */
            if (g_final && !(st & ST_WHOLE) && (!os->dry || os->in_generic)) {
                if (g_threads && !t->is_thread_local) warn_kept(t, x->span, KEPT_THREADS);
                else if (os->dry) warn_kept(t, x->span, KEPT_FORM);
                /* (a bare function value: freed under the rule of a sum of
                 * one -- no lambda may be running from it -- else kept) */
                else if (fn_bind(t) && !bare_fn_global_free_ok(t)) warn_kept(t, x->span, KEPT_SHARED);
                else if ((!global_droppable(os, t) && !bare_fn_global_free_ok(t)) ||
                         lambda_struct_in_effect_fn(os, &t->type))
                    warn_kept(t, x->span,
                              holds_closure(&t->type, 0) && osig_type_droppable_fn(os->e, &t->type)
                                  ? KEPT_SHARED : KEPT_NO_FREE);
                /* (a struct one field of which is a sum that boxes a plain
                 * struct: the other fields are freed, that box is not) */
                else if (osig_type_boxes_payload(os->e, &t->type))
                    warn_kept(t, x->span, KEPT_SHARED);
            }
            /* (and what a thread leaves in a thread-local one, when its
             * exit does not free it: TUR-W0728) */
            if (g_final && !os->dry && g_threads && t->is_thread_local && t->is_mut &&
                (osig_type_owns(os->e, &t->type) || holds_closure(&t->type, 0)) &&
                !osig_tl_exit_frees_all(t))
                warn_tl_exit(t, x->span);
            if (!os->dry && !(st & ST_WHOLE) && g_threads && !t->is_thread_local) {
                why_unfreed(os, "global-kept-threads", t, x->span);
            } else if (!os->dry && !(st & ST_WHOLE) && gkept(t)) {
                /* (handed to code that may still hold it) */
                warn_kept(t, x->span, KEPT_GIVEN);
                why_unfreed(os, "global-kept-given", t, x->span);
            } else if (!os->dry && !(st & ST_WHOLE)) {
                Elab *e = os->e;
                g_drop_replaced = 2;
                /* (hole 31: kept, and said above, when it holds a lambda
                 * that may be running) */
                Expr *d = holds_closure(&t->type, 0) && !fn_global_free_ok(t) && !fn_bind(t)
                              ? NULL : mk_drop(os, t, x->span);
                g_drop_replaced = 0;
                if (d && fn_var_after_ok(x->as.set_.value)) {
                    /* (the new value is a function-valued local nothing
                     * assigns: it reads the same after the free of the old
                     * one, and a hidden local bound to a function value is
                     * one the continuation-passing backend does not lower
                     * -- `(set! gf m10)` in an `if` arm of a function that
                     * calls one that performs stopped building: the
                     * generator's seed 205 program 262, probe n761; as
                     * run_after, step 8's twenty-eighth part) */
                    Expr *val = x->as.set_.value;
                    Expr *items[2] = { d, x };
                    Expr *blk = mk_do(e, items, 2, x->type, x->span);
                    *slot = blk;
                    gdefer_add(NULL, &blk->as.do_.items[0], mk_var(e, val->as.var.binding, x->span), t, x->span);
                } else if (d) {
                    Expr *val = x->as.set_.value;
                    Binding *nv = mk_local(e, "n", val->type, x->span);
                    x->as.set_.value = mk_var(e, nv, x->span);
                    Expr *items[2] = { d, x };
                    Expr *blk = mk_do(e, items, 2, x->type, x->span);
                    *slot = mk_let1(e, nv, val, blk, x->span);
                    /* (a function walked later may hand the global on) */
                    gdefer_add(NULL, &blk->as.do_.items[0], mk_var(e, nv, x->span), t, x->span);
                }
            }
            st_set(t, 0);
            t->osig_captured = false;
            t->osig_ppin = false;
            t->osig_role = ROLE_NONE;
            g_groot.osig_gen = ++g_gen_ctr;
            return OV_NONE;
        }
        if (t->osig_role == ROLE_VIEW && !t->osig_param_idx && t->osig_root != &g_caproot) {
            OVal v = walk(os, &x->as.set_.value, SX_USE);
            if (v.k == OM_OWNED)
                refuse(os, x->span, "an owned value is assigned to a local that views another", t, &t->type);
            else if (v.k == OM_VIEW && v.root != t->osig_root) {
                OVal old = { OM_VIEW, t->osig_root, false, NULL, 0, false, false, NULL };
                g_give_span = x->span;
                give(os, old);
                give(os, v);
                t->osig_root = NULL;
                t->osig_whole = false;
            }
            return OV_NONE;
        }
        /* a captured variable, a parameter: it keeps the value, and what it
         * held is not freed */
        if (t->is_global) { os->g_sets = true; g_groot.osig_gen = ++g_gen_ctr; }
        if (t->is_global && g_final && (!os->dry || os->in_generic))
            warn_kept(t, x->span, g_threads && !t->is_thread_local ? KEPT_THREADS : KEPT_SHARED);
        /* (the name now holds a value some other name owns: an element
         * operation through it frees nothing) */
        if (!t->is_global) {
            if (t->osig_role == ROLE_VIEW && !t->osig_param_idx && t->osig_root == &g_caproot)
                os->gives_cap = true;
            else t->osig_given = true;
        }
        if (!t->is_global && fn_bind(t) && t->is_mut && !t->is_param && !t->is_mut_cell &&
            t->osig_role == ROLE_BOT)
            warn_mut_fn_set(os, t, x->span);
        (void)walk(os, &x->as.set_.value, t->is_global ? SX_STORE : SX_GIVE);
        return OV_NONE;
    }
    case EX_GET_FIELD: {
        Expr *se = x->as.get_field_.struct_expr;
        bool str = tracked(os, &se->type);
        OVal s;
        Binding *sb = se->kind == EX_VAR ? se->as.var.binding : NULL;
        if (sb && str && (sb->osig_role == ROLE_OWNER || sb->osig_role == ROLE_VIEW)) {
            /* a field of a named struct: read past the whole-value check (a
             * struct some fields of which moved still has the others) */
            OVal z = { OM_VIEW, NULL, false, NULL, 0, false, false, NULL };
            s = z;
            if (sb->osig_role == ROLE_OWNER || sb->osig_param_idx) { s.root = sb; s.whole = true; }
            else { s.root = sb->osig_root; s.whole = sb->osig_whole; view_check(os, sb, x->span, &x->type); }
            if (s.root && s.root->osig_role == ROLE_OWNER && s.root->osig_moved != MV_NO)
                refuse(os, x->span, "used after it was moved", s.root, &x->type);
        } else {
            s = walk(os, &x->as.get_field_.struct_expr, SX_USE);
        }
        if (s.k == OM_BOT) return s;
        uint32_t fi = x->as.get_field_.field_idx;
        bool own_field = s.k == OM_VIEW && s.whole && s.root && fi < 31 &&
                         (owned_fields(os, &se->type) & (1u << fi));
        if (own_field && s.root->osig_role == ROLE_OWNER && (s.root->osig_fmoved & (1u << fi)))
            refuse(os, x->span, "a field is used after it was moved out", s.root, &x->type);
        if (!tracked(os, &x->type)) {
            /* a plain field of a fresh struct: the struct is freed after */
            if (s.k == OM_OWNED && str) {
                OTemp t = temp_open(os, &x->as.get_field_.struct_expr);
                temp_close(os, slot, t);
            }
            return OV_NONE;
        }
        OVal v = { OM_VIEW, s.k == OM_VIEW ? s.root : NULL, false, s.k == OM_VIEW ? s.temp : NULL, 0,
                   s.k == OM_VIEW && s.deep, false, s.k == OM_VIEW ? s.g : NULL };
        if (s.k == OM_OWNED) {
            v.temp = &x->as.get_field_.struct_expr;
            if (fi < 31 && (owned_fields(os, &se->type) & (1u << fi))) v.field = fi + 1;
        }
        if (own_field) v.field = fi + 1;
        return finish(os, slot, v, ctx);
    }
    case EX_SET_FIELD: {
        /* A field of a global struct, named outright, whose value has one
         * owner (a container, a sum or struct of containers): the store is
         * an assignment of that part of the global, and frees what the
         * field held, as a `set!` of the whole global frees its fields.
         * The global is an owner while the new value is computed, so the
         * new value may take the old one over (and nothing else of the
         * global); every view of a global ends at the store. */
        {
            Expr *rc = x->as.set_field_.receiver;
            Binding *g = rc && rc->kind == EX_VAR ? rc->as.var.binding : NULL;
            uint32_t fi = x->as.set_field_.field_idx;
            const Type *vt = x->as.set_field_.value ? &x->as.set_field_.value->type : NULL;
            /* (a value that holds lambdas: freed only when no lambda can be
             * running out of the global when the field is replaced -- the
             * rule of a whole-global `set!`, fn_global_free_ok) */
            bool lamf = g && vt && g->is_global && holds_closure(vt, 0) && fn_global_free_ok(g) &&
                        !lambda_struct_in_effect_fn(os, &g->type);
            uint32_t fowned = 0;
            if (g && vt && g->is_global) {
                if (lamf) osig_set_fn_leaf(true);
                fowned = osig_struct_owned_fields(os->e, &g->type);
                if (lamf) osig_set_fn_leaf(false);
            }
            if (g && vt && g->is_global && g->osig_role == ROLE_NONE && !borrowy(&g->type) &&
                !x->as.set_field_.mut_cell_write && !x->as.set_field_.receiver_is_rc &&
                !os->in_generic && tracked(os, &g->type) && fi < 31 && (fowned & (1u << fi)) &&
                (lamf || (vt->kind != TY_FN && !fnish(x->as.set_field_.value) && !holds_closure(vt, 0))) &&
                !osig_type_boxes_payload(os->e, vt) &&
                (lamf ? (vt->kind == TY_FN && !vt->as.fn.cfnptr) || osig_type_droppable_fn(os->e, vt)
                      : osig_type_droppable(os->e, vt)) &&
                !(g_threads && !g->is_thread_local)) {
                os->frees = true;
                os->g_sets = true;
                g->osig_role = ROLE_OWNER;
                g->osig_captured = false;
                g->osig_ppin = false;
                g->osig_shell = false;
                g->osig_param_idx = 0;
                st_set(g, 0);
                uint32_t at = os->n_live;
                live_push(os, g);
                uint32_t touch0 = os->g_touch;
                (void)walk(os, &x->as.set_field_.value, SX_STORE);
                uint32_t st = st_get(g);
                for (uint32_t i = at; i < os->n_live; i++)
                    if (os->live[i] == g) {
                        memmove(&os->live[i], &os->live[i + 1], (os->n_live - i - 1) * sizeof *os->live);
                        os->n_live--;
                        break;
                    }
                if (st != 0 && os->g_touch != touch0)
                    refuse(os, x->span, "a global is taken apart while a call may read or assign a global", g,
                           &g->type);
                if (st & ~(1u << fi))
                    refuse(os, x->span, "a store into one field of a global moves another part of the "
                                        "global out", g, &g->type);
                else if (!os->dry && st == 0 && gkept(g)) {
                    warn_kept(g, x->span, KEPT_GIVEN);
                    why_unfreed(os, "global-field-kept-given", g, x->span);
                } else if (!os->dry && st == 0) {
                    Elab *e = os->e;
                    os->force_mask = 1u << fi;
                    g_drop_replaced = 2;
                    Expr *d = mk_drop(os, g, x->span);
                    g_drop_replaced = 0;
                    os->force_mask = 0;
                    if (d) {
                        Expr *val = x->as.set_field_.value;
                        Binding *nv = mk_local(e, "n", val->type, x->span);
                        x->as.set_field_.value = mk_var(e, nv, x->span);
                        Expr *items[2] = { d, x };
                        Expr *blk = mk_do(e, items, 2, x->type, x->span);
                        *slot = mk_let1(e, nv, val, blk, x->span);
                        gdefer_add(NULL, &blk->as.do_.items[0], mk_var(e, nv, x->span), g, x->span);
                    }
                }
                st_set(g, 0);
                g->osig_captured = false;
                g->osig_ppin = false;
                g->osig_role = ROLE_NONE;
                g_groot.osig_gen = ++g_gen_ctr;
                return OV_NONE;
            }
        }
        /* (any other field of a global struct: the value the field held is
         * kept, and that is said) */
        if (g_final && (!os->dry || os->in_generic) && x->as.set_field_.value &&
            !x->as.set_field_.mut_cell_write) {
            Binding *rb = place_root(x->as.set_field_.receiver);
            const Type *ft = &x->as.set_field_.value->type;
            if (rb && rb->is_global &&
                (tracked(os, ft) || fnish(x->as.set_field_.value) ||
                 osig_type_boxes_payload(os->e, ft) || osig_type_reaches_container(os->e, ft)))
                warn_kept(rb, x->span, g_threads && !rb->is_thread_local ? KEPT_THREADS : KEPT_FIELD);
        }
        (void)walk(os, &x->as.set_field_.receiver, SX_USE);
        if (x->as.set_field_.value) {
            const Type *vt = &x->as.set_field_.value->type;
            (void)walk(os, &x->as.set_field_.value,
                       (tracked(os, vt) || fnish(x->as.set_field_.value)) ? SX_STORE : SX_USE);
        }
        return OV_NONE;
    }
    case EX_MAKE_STRUCT: {
        bool tr = tracked(os, &x->type);
        for (int late = 0; late < 2; late++)
            for (uint32_t i = 0; i < x->as.make_struct_.n_fields; i++) {
                Expr **fs = &x->as.make_struct_.field_values[i];
                if (!*fs) continue;
                bool keep = tracked(os, &(*fs)->type) || fnish(*fs);
                if ((keep && place_root(*fs) != NULL) != (late == 1)) continue;
                (void)walk(os, fs, keep ? (tr ? SX_STORE : SX_GIVE) : SX_USE);
            }
        return tr ? finish(os, slot, OV_OWNED, ctx) : OV_NONE;
    }
    case EX_CLOSURE: {
        struct Closure *cl = x->as.closure_.closure;
        /* A closure handed to a callee that only calls it borrows what it
         * captures.  Any other closure may outlive the scope: what it
         * captures is never freed here. */
        Binding *lt = g_let_target;
        g_let_target = NULL;
        bool spawned = g_async_operand == x;
        g_async_operand = NULL;
        /* a lambda that hands on what it captured (its summary cannot say
         * which variable: each is taken to be), or that frees elements of
         * it: the variable's owner has to know */
        for (uint32_t i = 0; cl && i < cl->n_captures; i++) loop_val(cl->captures[i]);
        /* (a counted lambda a lambda captures: not counted after all) */
        for (uint32_t i = 0; cl && i < cl->n_captures; i++)
            if (cl->captures[i] && cl->captures[i]->osig_counted) uncount(os, cl->captures[i], x->span);
        /* (a lambda that captures, inside the value of a store into a
         * global: whatever it captured -- a struct this pass does not
         * track included -- the global holds from here on: gu_flush) */
        if (cl && cl->n_captures && g_store_global && g_final) g_gu_kept_fn = (const void *)os->cur;
        OsFn *cf0 = (cl && cl->fn) ? fn_register(cl->fn, true) : NULL;
        if (cl) c_lambda_check(os, x, cl->fn);
        for (uint32_t i = 0; cf0 && (cf0->gives_cap || cf0->frees_cap) && i < cl->n_captures; i++) {
            Binding *c0 = cl->captures[i];
            if (!c0 || c0->is_global || fn_bind(c0) || !tracked(os, &c0->type)) continue;
            OVal cv = { OM_VIEW, c0, true, NULL, 0, false, false, NULL };
            if (c0->osig_role == ROLE_VIEW && !c0->osig_param_idx) {
                cv.root = c0->osig_root;
                cv.g = c0->osig_gsrc;
                cv.whole = c0->osig_whole;
            } else if (c0->osig_role != ROLE_OWNER && !c0->osig_param_idx) continue;
            if (cf0->gives_cap) { g_give_span = x->span; give(os, cv); }
            if (cf0->frees_cap && elems_tracked(os, &c0->type)) eop_add(os, NULL, cv, EOP_CODE, x->span);
        }
        uint32_t env_took = 0, env_gave = 0;
        for (uint32_t i = 0; cl && ctx != SX_ARG && i < cl->n_captures; i++) {
            Binding *b = cl->captures[i];
            if (!b) continue;
            if (lt && b != lt && b->osig_role == ROLE_VIEW && !b->osig_param_idx && b->osig_root && b->osig_deep)
                vcap_add(os, lt, b, x->span);
            if (b->osig_role == ROLE_VIEW && !b->osig_param_idx) b = b->osig_root;
            /* (a view of a global that a lambda which may outlive this
             * expression keeps: the global may still be read through it
             * after a `set!` replaces its value, so the global is kept, as
             * for any part of it handed on) */
            if (b == &g_groot) {
                OVal cv = { OM_VIEW, b, true, NULL, 0, false, false, cl->captures[i]->osig_gsrc };
                g_give_span = x->span;
                give_x(os, cv, true);
                continue;
            }
            /* (a view of what this lambda itself captured, kept by a lambda
             * that is stored or returned: it may run after the owner -- the
             * one that made this lambda -- has freed it, so that owner has
             * to know it was handed on) */
            if (b == &g_caproot && consuming(ctx)) { os->gives_cap = true; continue; }
            if (!b || (b->osig_role != ROLE_OWNER && !b->osig_param_idx)) continue;
            if (b->osig_param_idx && !fn_bind(b) && !tracked(os, &b->type)) continue;
            /* (a function-typed parameter an `async` operand captures: the
             * spawn may keep it, so the function may -- see EX_ASYNC) */
            if (spawned && cl->captures[i] == b && fn_bind(b) && b->osig_param_idx &&
                b->osig_param_idx <= 32 && os->cur && !os->cur->is_closure &&
                !os->cur->is_method && !b->is_borrow && !borrowy(&b->type)) {
                os->pinned |= 1u << (b->osig_param_idx - 1);
                b->osig_given = true;
                continue;
            }
            /* (bound to a name: it borrows this until it is seen to leave) */
            /* (a function-typed parameter too: this function does not free
             * it, so the lambda borrowing it is all there is to know) */
            /* (and a lambda held in a local: the lambda that captured it
             * borrows it too.  Marking it handed on instead made it "left
             * its scope", so what IT captured was given up and never freed:
             * `(let [v (mkh 3)] (let [f (fn .. (. v f) ..)] (let [g (fn ..
             * (f y))] (g 1))))` leaked v's lambda, which the base compiler
             * frees -- found by the capture matrix, run 62) */
            if (lt && b != lt && (!fn_bind(b) || cl->captures[i] == b) &&
                !b->osig_captured && b != &g_groot && b != &g_caproot) {
                cap_add(os, lt, b, x->span);
                continue;
            }
            /* (a container this function owns -- a local, or a parameter it
             * consumes -- that only this lambda can reach from here on: the
             * lambda's captured data owns it, and frees it) */
            if (cl->captures[i] == b && env_takes(os, x, b)) {
                /* (it has moved, to the lambda: a path that makes no such
                 * lambda still owns it, and frees it -- join_arms) */
                b->osig_moved = MV_YES;
                os->n_env_takes++;
                if (i < 32) env_took |= 1u << i;
                continue;
            }
            /* (a lambda is code this pass reads: what it captured is not
             * freed here, and that is all) */
            if (g_trace && !os->dry && g_final && fn_bind(b))
                fprintf(stderr, "osig: lambda-gives-up-fn '%s' param=%d fat=%d poly=%d kind=%d boxed=%d role=%d pidx=%u (line %u)\n",
                        b->name ? b->name->name : "?", (int)b->is_param, (int)b->is_fat, (int)b->is_poly_fn,
                        (int)b->type.kind, b->type.kind == TY_FN ? (int)b->type.as.fn.boxed : -1,
                        (int)b->osig_role, (unsigned)b->osig_param_idx, (unsigned)x->span.line);
            OVal cv = { OM_VIEW, b, true, NULL, 0, false, false, NULL };
            g_give_span = x->span;
            g_gu_why = GU_LAMBDA;
            give_x(os, cv, false);
            g_gu_why = 0;
            if (i < 32) env_gave |= 1u << i;
        }
        /* (hole 33) A function value held in a local -- one a `match` took
         * out of a sum, say -- that this lambda captures.  The base emitter
         * has the lambda's captured data free every such handle when the
         * lambda is freed, as if capturing it moved it in.  This pass moved
         * it in only where env_takes said so; anywhere else the local, or
         * the value it views, still has its owner, and both freed it:
         *   (match (T2 (adder 1) (adder 2))
         *     (T2 a b) (let [f (fn [x] (+ x (a 4)))] (f 1)) ...)
         * So such a lambda is marked as borrowing those handles (the mark
         * the base compiler puts on a catch boundary's thunk).  One case
         * keeps the base's reading: a lambda that leaves, capturing a view
         * of a value nothing can name again (a `match`'s own scrutinee) --
         * that value was given up above, so the lambda is the handle's only
         * holder.  The mark is the whole lambda's: one that owns one handle
         * and borrows another cannot be written down, and is refused. */
        if (cl) {
            uint32_t lent = 0, took = 0, n_sole = 0;
            const Binding *soles[8];
            for (uint32_t i = 0; i < cl->n_captures; i++) {
                const Binding *c0 = cl->captures[i];
                /* (a parameter this function only borrows is borrowed by the
                 * lambda too.  It was left out here, so the lambda freed the
                 * caller's handle with its own captured data while the
                 * summary told the caller it still owned it: `(defn use
                 * [^fat f ..] (run (fn [] (f a))))` called on a named local
                 * freed it twice -- fixtures self-recursive-goal-into-fat-
                 * sink and sx2-dfs-driver once an unnamed argument was bound
                 * too, probe n656) */
                static int no_bp = -1;
                if (no_bp < 0) no_bp = getenv("TUR_OSIG_NO_BORROWED_FAT_PARAM") != NULL;
                if (!c0 || c0->is_global || !c0->is_fat || (c0->osig_param_idx && no_bp)) continue;
                if (c0->closure_fn_binding && cl->fn && cl->fn->binding &&
                    c0->closure_fn_binding == cl->fn->binding)
                    continue;
                if (c0->osig_role != ROLE_VIEW && c0->osig_role != ROLE_OWNER) continue;
                const Binding *r0 = c0->osig_role == ROLE_VIEW ? c0->osig_root : NULL;
                bool hidden_root = r0 && r0->name && strncmp(r0->name->name, "__", 2) == 0 &&
                                   !osig_temp_name(r0);
                /* (... or a parameter this function owns that only this
                 * lambda reads: fat_sole_reader) */
                bool sole = i < 32 && n_sole < 8 && (env_gave & (1u << i)) && !hidden_root &&
                            fat_sole_reader(os, x, c0);
                if (i < 32 && ((env_took & (1u << i)) || ((env_gave & (1u << i)) && (hidden_root || sole)))) {
                    took++;
                    /* (the lambda is that handle's holder now, and frees it:
                     * the value it came out of was not given up for nothing) */
                    if (g_final && r0 && hidden_root && (env_gave & (1u << i))) {
                        OGu *u = gu_get(r0, false);
                        if (u && !u->warned) u->why = GU_OWNED;
                    }
                    if (sole) soles[n_sole++] = c0->osig_role == ROLE_VIEW ? c0->osig_root : c0;
                } else
                    lent++;
            }
            /* (the mark is the whole lambda's: where another handle is
             * still borrowed -- `(fn [k] (g1 (fn [] (g2 k))))`, whose inner
             * lambda captures `g2` too -- the sole ones are borrowed with
             * it, as before this rule, and not refused for it) */
            if (n_sole && lent) {
                took -= n_sole;
                lent += n_sole;
                n_sole = 0;
            }
            if (g_trace && n_sole && !os->dry && g_final)
                fprintf(stderr, "osig: lambda-takes-fat %u handle(s) (line %u)\n", (unsigned)n_sole,
                        (unsigned)x->span.line);
            for (uint32_t k = 0; g_final && k < n_sole; k++) {
                OGu *u = gu_get(soles[k], false);
                if (u && !u->warned) u->why = GU_OWNED;
            }
            if (lent && took)
                refuse(os, x->span, "a lambda owns one function value it captured and borrows another: "
                       "bind the lambda's result outside it, or capture one of them", NULL, NULL);
            else if (lent && (!os->dry || os->gen_apply) && g_final)
                cl->fat_captures_borrowed = true;
            if (g_trace && (!os->dry || os->gen_apply) && g_final && (lent || took) && getenv("TUR_OSIG_TRACE_LIB"))
                fprintf(stderr, "osig: lambda-fat lent %u took %u (line %u)\n", (unsigned)lent, (unsigned)took,
                        (unsigned)x->span.line);
        }
        OsFn *cf = cf0;
        /* a lambda that discards parts of what it captured: views of those
         * parts are stale, and none may be kept while it can still run */
        for (uint32_t i = 0; cf && cf->inval_cap && i < cl->n_captures; i++) {
            Binding *b = cl->captures[i];
            if (!b || b->is_global) continue;
            if (b->osig_role == ROLE_VIEW && !b->osig_param_idx) b = b->osig_root;
            if (!b) continue;
            if (b == &g_groot) { gdisc_note(os, cl->captures[i]->osig_gsrc); g_groot.osig_pgen = ++g_gen_ctr; continue; }
            if (b == &g_caproot) { os->inval_cap = true; g_caproot.osig_pgen = ++g_gen_ctr; continue; }
            if (b->osig_role == ROLE_NONE && !b->osig_param_idx) continue;
            b->osig_pgen = ++g_gen_ctr;
            if (ctx != SX_ARG) b->osig_volatile = true;
            if (b->osig_param_idx && b->osig_param_idx <= 32) os->inval |= 1u << (b->osig_param_idx - 1);
        }
        if (!tracked(os, &x->type)) return OV_NONE;
        /* a lambda that captures is a fresh value with one owner; one that
         * captures nothing is a constant */
        if (cl && cl->n_captures > 0) return finish(os, slot, OV_OWNED, ctx);
        OVal st = { OM_BOT, NULL, false, NULL, 0, false, true, NULL };
        if (ctx == SX_RET) os->ret_null = true;
        return st;
    }
    case EX_FN_DEF:
    case EX_FN: {
        if (x->as.fn_.fn) fn_register(x->as.fn_.fn, x->as.fn_.fn->closure != NULL);
        if (x->kind == EX_FN) c_lambda_check(os, x, x->as.fn_.fn);
        if (x->kind != EX_FN || !tracked(os, &x->type)) return OV_NONE;
        OVal st = { OM_BOT, NULL, false, NULL, 0, false, true, NULL };
        if (ctx == SX_RET) os->ret_null = true;
        return st;
    }
    case EX_FN_TO_FAT: case EX_POLY_TO_FAT: case EX_POLY_WRAP: {
        /* A function value changing representation: the value is still the
         * one inside.  Two of the three make a box:
         *   poly-to-fat   a fresh box around a parameter's {code, data}
         *                 pair; when the parameter is handed over with it,
         *                 the box frees the data too (owns_env);
         *   fn-to-fat     around a plain function: a constant box, or a
         *                 fresh one that is its own owner. */
        Expr **in = x->kind == EX_FN_TO_FAT ? &x->as.fn_to_fat_.inner
                  : x->kind == EX_POLY_TO_FAT ? &x->as.poly_to_fat_.inner
                  : &x->as.poly_wrap_.inner;
        /* A named function's box is a constant with a no-op drop header, and
         * this pass frees what owns one: `(let [^mut g inc1] ... (set! g
         * (mk 2)))` drops it.  gcc, with tur_closure_drop inlined (the whole
         * preamble in one unit), follows the constant's address into that
         * drop's free() branch -- never taken -- and reports
         * -Wfree-nonheap-object.  Hand the box out opaque, as a type-variable
         * slot does (expr.h, opaque_static); it emits no instruction. */
        if (x->kind == EX_FN_TO_FAT) x->as.fn_to_fat_.opaque_static = true;
        if (!*in) goto generic;
        if (!((*in)->type.kind == TY_FN && tracked(os, &(*in)->type)) &&
            !((*in)->kind == EX_VAR && fn_bind((*in)->as.var.binding)))
            goto generic;
        bool keepc = ctx == SX_STORE || ctx == SX_RET || ctx == SX_GIVE || ctx == SX_HAND;
        OVal iv = walk(os, in, keepc ? ctx : ctx == SX_ARG ? SX_ARG : SX_USE);
        if (x->kind == EX_POLY_WRAP) return iv;
        if (x->kind == EX_FN_TO_FAT && x->as.fn_to_fat_.inner_is_fat) return iv;
        if (iv.k == OM_OWNED) {
            if (x->kind == EX_POLY_TO_FAT && !os->dry && (ctx == SX_STORE || ctx == SX_RET))
                x->as.poly_to_fat_.owns_env = true;
            return iv;
        }
        /* A box around a parameter of this function, as the function's
         * value: `(defn idf [f : (fn [int] int)] : (fn [int] int) f)`.  The
         * box is new and the caller's lambda is not it, so a caller that
         * let its lambda go with the call's value (fn_pass) freed the box
         * and never the lambda: 24 B a call, nothing said, with a plain
         * function and with a typeclass method alike (probes n662 to
         * n665).  The function takes the parameter over instead, as one
         * that returns a lambda written over it does (ninth part), and the
         * box frees the data (owns_env, the next round).  Step 8,
         * twenty-first part; TUR_OSIG_NO_REBOX_OWNS */
        if (iv.k == OM_VIEW && x->kind == EX_POLY_TO_FAT && ctx == SX_RET && iv.root &&
            iv.root->osig_param_idx && !iv.temp && (*in)->kind == EX_VAR &&
            ((*in)->as.var.binding == iv.root ||
             /* (or a local that is the parameter whole, `(let [h f] h)`:
              * probe n678; TUR_OSIG_NO_REBOX_ALIAS) */
             (iv.whole && !iv.field && (*in)->as.var.binding && !(*in)->as.var.binding->is_mut &&
              !(*in)->as.var.binding->is_global && !getenv("TUR_OSIG_NO_REBOX_ALIAS"))) &&
            !getenv("TUR_OSIG_NO_REBOX_OWNS")) {
            /* (not yet, in a plain function: another path of it may hand
             * back a view -- an element of another parameter, a global --
             * and a function whose value is an owner on one path and a view
             * on another has to own what it views, which refused
             * `(match o (Some f) f (None) d)` called twice with one `o`
             * (probe n488, fixture errors/owned-vec-read-returned).  Settled
             * at the function's end: rebox_settle; TUR_OSIG_NO_REBOX_DEFER) */
            Binding *rp = iv.root;
            OsFn *cf = os->cur;
            if (cf && !cf->is_method && !cf->is_closure && !(cf->fd->binding && cf->fd->binding->is_lifted_lambda) &&
                !rp->is_borrow && !borrowy(&rp->type) && rp->type.kind != TY_TYVAR && os->n_rebox < 8 &&
                !getenv("TUR_OSIG_NO_REBOX_DEFER")) {
                os->rebox[os->n_rebox].p = rp;
                os->rebox[os->n_rebox].sp = x->span;
                os->rebox[os->n_rebox].ty = &x->type;
                os->n_rebox++;
                os->n_rebox_notes++;
                return iv;
            }
            consume_param(os, rp, x->span, &x->type);
            return iv;
        }
        /* (a box around a parameter of this function, that the head of a
         * call is: the box is the call's, and only frees itself -- its data
         * is the parameter's, which outlives the call; so the value is
         * owned, as a lambda written there would be) */
        if (iv.k == OM_VIEW && x->kind == EX_POLY_TO_FAT && ctx == SX_USE && head_box(x) &&
            !x->as.poly_to_fat_.owns_env && iv.root && iv.root->osig_param_idx && !iv.temp)
            return OV_OWNED;
        if (iv.k == OM_VIEW) return iv;
        if (x->kind == EX_FN_TO_FAT && x->as.fn_to_fat_.static_ok) return iv;   /* a constant box */
        return finish(os, slot, OV_OWNED, ctx);
    }
    case EX_ASYNC: {
        /* `(async f)` is elaborated as `(async (fn [] (f)))`: a lambda,
         * written as the operand, that captures `f`.  The spawn may keep
         * that lambda (a body that parks is resumed later) or may have run
         * it to the end (a settled body); which one is the backend's choice,
         * made at emission.  So a function-typed parameter it captures is
         * not taken over here: it "may be kept", as if handed to code this
         * pass has not read (g_async_operand, read by EX_CLOSURE).  The
         * caller keeps its lambda, never frees it on this pass's word, and
         * the base compiler's rule for a settled spawn
         * (emit_param_spawn_settled_nonretain) decides whether its scope
         * frees it -- the rule it uses with the flag off.  Taking it over
         * left nobody to free it (probe n188). */
        Expr *op = x->as.async_.fn_expr;
        while (op && op->kind == EX_ASCRIBE) op = op->as.ascribe_.inner;
        if (!x->as.async_.on_thread && op && op->kind == EX_CLOSURE) g_async_operand = op;
        /* ...and the parameter itself as the operand, which is how a `^fat`
         * one arrives (a plain one is wrapped in a lambda, above):
         * `(defn run-fat [^fat f : (fn [] int)] : int (await (async f)))`.
         * Read as given away it was "consumed", the caller dropped the base
         * compiler's free of its lambda, and this function frees nothing
         * it hands to a spawn: 24 B a call, nothing said (fixture
         * async-fn-param-spawn-awaited, probe n584). */
        if (!x->as.async_.on_thread && op && op->kind == EX_VAR && op->as.var.binding) {
            Binding *b = op->as.var.binding;
            if (b->is_param && fn_bind(b) && b->osig_param_idx && b->osig_param_idx <= 32 && os->cur &&
                !os->cur->is_closure && !os->cur->is_method && !b->is_borrow && !borrowy(&b->type) &&
                !b->is_mut) {
                os->pinned |= 1u << (b->osig_param_idx - 1);
                b->osig_given = true;
                if (!tracked(os, &x->type)) return OV_NONE;
                OVal av = { OM_VIEW, NULL, false, NULL, 0, false, false, NULL };
                return finish(os, slot, av, ctx);
            }
        }
        goto generic;
    }
    case EX_DEFER:
        if (!x->as.defer_.is_drop_glue) {
            os->gen_ctx = SX_USE;
            os->gen_give = true;
            generic_visit(x->as.defer_.body, os);
        }
        return OV_NONE;
    case EX_PERFORM: case EX_SHIFT: case EX_SHIFT0: case EX_CALLCC: case EX_YIELD:
    case EX_CLONEABLE_SHIFT: case EX_SERIAL_SHIFT: {
        os->performs = true;
        pin_live(os, x->span, x->kind == EX_PERFORM && x->as.perform_.perform
                                  ? x->as.perform_.perform->effect_name : NULL, NULL);
        SCtx saved = os->gen_ctx;
        bool sg = os->gen_give;
        /* A `perform` whose operands are all words: each is read before
         * the effect is performed and nothing of it is kept, so it is
         * walked through its slot like an operator's operand, and a fresh
         * value read inside it is bound and freed there --
         * `(perform (Ask (vec-len (vec-of 1 2))))` leaked the vector, and
         * nothing said so (probe n530).  An operand of a tracked type is
         * the handler's to keep: the walk below, which gives it up. */
        PerformExpr *pf = x->kind == EX_PERFORM ? x->as.perform_.perform : NULL;
        bool words = pf != NULL;
        for (uint32_t i = 0; pf && i < pf->n_args; i++)
            if (!pf->args[i] || tracked(os, &pf->args[i]->type) || pf->args[i]->type.kind == TY_FN)
                words = false;
        if (words) {
            for (uint32_t i = 0; i < pf->n_args; i++) (void)walk(os, &pf->args[i], SX_USE);
        } else {
            os->gen_ctx = SX_USE;
            os->gen_give = true;
            cps_visit_children(x, generic_visit, os);
            os->gen_ctx = saved;
            os->gen_give = sg;
        }
        if (!tracked(os, &x->type)) return OV_NONE;
        OVal v = { OM_VIEW, NULL, false, NULL, 0, false, false, NULL };
        return finish(os, slot, v, ctx);
    }
    case EX_INLINE_C:
    case EX_NIL_LIT: case EX_BOOL_LIT: case EX_INT_LIT: case EX_FLOAT_LIT: case EX_CSTR_LIT:
        return OV_NONE;
    case EX_DEFAULT_OF: {
        /* the zero value of a type: for a tracked one, its null */
        if (!tracked(os, &x->type)) return OV_NONE;
        OVal bot = { OM_BOT, NULL, false, NULL, 0, false, true, NULL };
        return finish(os, slot, bot, ctx);
    }
    default:
    generic: {
        /* Any other form: its operands are read; a tracked value it yields
         * is a view of nobody (never freed here, never movable). */
        SCtx saved = os->gen_ctx;
        bool wrapper = x->kind == EX_FN_TO_FAT || x->kind == EX_POLY_WRAP ||
                       x->kind == EX_POLY_TO_FAT || x->kind == EX_CAST;
        /* a form that only reads its operands; any other may keep them */
        bool reads = x->kind == EX_BUILTIN || x->kind == EX_PANIC || x->kind == EX_PANIC_WITH ||
                     x->kind == EX_DEREF || wrapper;
        bool sg = os->gen_give;
        os->gen_parent = (int)x->kind;
        os->gen_ctx = (wrapper && ctx == SX_ARG) ? SX_ARG : SX_USE;
        os->gen_give = !reads;
        cps_visit_children(x, generic_visit, os);
        os->gen_ctx = saved;
        os->gen_give = sg;
        /* A panic ends the path, as a return does: the emitted C leaves the
         * function right after it (`if (tur_panicking) return`), and a
         * panic is only ever caught around a thunk, never inside the
         * function that raised it.  Nothing is freed on the way out: that
         * is so of every panic that passes through a function, raised here
         * or in a callee. */
        if (x->kind == EX_PANIC || x->kind == EX_PANIC_WITH) os->dead = true;
        if (!tracked(os, &x->type)) return OV_NONE;
        OVal v = { OM_VIEW, NULL, false, NULL, 0, false, false, NULL };
        return finish(os, slot, v, ctx);
    }
    }
}

static bool generic_visit(const Expr *c, void *ud) {
    Os *os = (Os *)ud;
    Expr *copy = (Expr *)c;
    if (!c) return false;
    bool dry0 = os->dry;
    uint32_t ref0 = os->refusals;
    SCtx gc = os->gen_ctx;
    /* no slot to rewrite through: read it without changing it */
    uint32_t n = os->n_live;
    uint32_t *before = snap(os);
    bool gg = os->gen_give;
    bool ga0 = os->gen_apply;
    os->gen_apply = ga0 || !dry0;
    os->dry = true;
    os->in_generic++;
    OVal v = walk(os, &copy, gc);
    os->in_generic--;
    os->dry = dry0;
    os->gen_apply = ga0;
    os->gen_ctx = gc;
    os->gen_give = gg;
    if (gg && c->kind != EX_CLOSURE) { g_give_span = c->span; give(os, v); }
    bool moved = false;
    for (uint32_t i = 0; i < n && i < os->n_live; i++)
        if (st_get(os->live[i]) != before[i]) moved = true;
    restore(os, before, n);
    free(before);
    if (moved || os->refusals != ref0) {
        os->refusals = ref0;
        if (g_trace && !os->dry) fprintf(stderr, "osig: generic-refuse parent-kind=%d child-kind=%d\n", os->gen_parent, (int)c->kind);
        refuse(os, c->span, moved ? "an owner is moved inside a form this spike does not rewrite"
                                  : "ownership cannot be placed inside a form this spike does not rewrite",
               NULL, NULL);
    }
    return false;
}

/* Which letrec-bound lambdas are loops (loop_fn): one never read as a value
 * (scan_visit saw every read) that captures only what its env reads in
 * place -- no counted, `^fat`, `^mut`, function or Drop value, and no inline
 * C that touches the env.  A loop is checked as a function, not a lambda. */
static void loops_settle(Os *os) {
    for (uint32_t j = 0; j < g_n_letrecs; j++) {
        const Expr *x = g_letrecs[j];
        for (uint32_t i = 0; i < x->as.let_.n; i++) {
            Binding *lb = x->as.let_.bindings[i].binding;
            const Expr *in = x->as.let_.bindings[i].init;
            if (!lb) continue;
            lb->osig_loop_ok = false;
            const struct Closure *cl = in && in->kind == EX_CLOSURE ? in->as.closure_.closure : NULL;
            if (!cl || !cl->fn) continue;
            bool ok = !lb->osig_loop_val && lb->closure_fn_binding &&
                      lb->closure_fn_binding->source_fn_def == cl->fn &&
                      !cl->is_shift_receiver && !cl->is_effect_payload &&
                      !(cl->n_captures && closure_body_inline_c_touches_env(cl));
            for (uint32_t k = 0; ok && k < cl->n_captures; k++) {
                const Binding *cap = cl->captures[k];
                if (!cap) { ok = false; break; }
                if (cap->is_global) continue;
                if (cap->is_fat || cap->is_mut_cell || fn_bind(cap) || cap->type.kind == TY_FN ||
                    cap->type.kind == TY_RC || (cl->capture_drop_insts && cl->capture_drop_insts[k]))
                    ok = false;
            }
            lb->osig_loop_ok = ok;
            OsFn *lf = fn_register(cl->fn, !ok);
            if (lf) lf->is_closure = !ok;
            if (ok && g_trace) fprintf(stderr, "osig: loop %s\n", fn_name(lb));
        }
    }
    (void)os;
}

/* ---- one function ----------------------------------------------------- */

/* The self calls in tail position under `x`. */
static void tails_collect(Os *os, const Expr *x) {
    if (!x) return;
    switch (x->kind) {
    case EX_CALL: {
        const Binding *fb = loop_fn(x->as.call_.fn_binding);
        if (!x->as.call_.ctor && !x->as.call_.fn_expr && fb && os->cur &&
            fb->source_fn_def == os->cur->fd && os->n_tails < 64)
            os->tails[os->n_tails++] = x;
        return;
    }
    case EX_IF: tails_collect(os, x->as.if_.then_); tails_collect(os, x->as.if_.else_or_null); return;
    case EX_LET: case EX_LETREC: tails_collect(os, x->as.let_.body); return;
    case EX_ASCRIBE: tails_collect(os, x->as.ascribe_.inner); return;
    case EX_DO: {
        uint32_t n = x->as.do_.n;
        while (n > 0 && x->as.do_.items[n - 1] && x->as.do_.items[n - 1]->kind == EX_DEFER) n--;
        if (n) tails_collect(os, x->as.do_.items[n - 1]);
        return;
    }
    case EX_MATCH:
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++) tails_collect(os, x->as.match_.arms[i].body);
        return;
    default: return;
    }
}

/* --- may a caller free the lambda this function hands back? ---
 *
 * A caller that still owns a lambda a call gave it frees it where its scope
 * ends.  Freeing a lambda runs its captured data's own free, and the base
 * compiler writes that: it releases a counted (`rc`) capture, a `^fat`
 * function-value capture and a capture with a Drop instance, then the box.
 * The pass knows of none of those -- the library's `comp` hands back
 * `(fn [x] (g (f x)))`, whose free releases `f` and `g`, the caller's own
 * lambdas -- so it vouches only for a function whose every value is a lambda
 * written there, whose free releases the box and what this pass gave it
 * (osig_env_take), or a lambda that captures nothing (a constant box, whose
 * free does nothing).  The base compiler frees the rest by its own rule
 * (returns_fresh_closure), as before. */
#define RL_MAX 16
typedef struct { const struct Closure *c[RL_MAX]; uint32_t n; bool bad; } RetLams;
static bool rl_return_visit(const Expr *x, void *ud) {
    if (!x || *(bool *)ud) return false;
    if (x->kind == EX_RETURN) { *(bool *)ud = true; return false; }
    if (x->kind == EX_CLOSURE || x->kind == EX_FN_DEF || x->kind == EX_FN) return false;
    cps_visit_children(x, rl_return_visit, ud);
    return false;
}
static void rl_leaves(RetLams *r, const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    if (!x || r->bad) { r->bad = true; return; }
    switch (x->kind) {
    case EX_IF:
        rl_leaves(r, x->as.if_.then_);
        rl_leaves(r, x->as.if_.else_or_null);
        return;
    case EX_LET: rl_leaves(r, x->as.let_.body); return;
    case EX_DO: {
        uint32_t n = x->as.do_.n;
        while (n > 0 && x->as.do_.items[n - 1] && x->as.do_.items[n - 1]->kind == EX_DEFER) n--;
        if (!n) { r->bad = true; return; }
        rl_leaves(r, x->as.do_.items[n - 1]);
        return;
    }
    case EX_MATCH:
        if (!x->as.match_.n_arms) r->bad = true;
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++) rl_leaves(r, x->as.match_.arms[i].body);
        return;
    case EX_CLOSURE:
        if (!x->as.closure_.closure || r->n == RL_MAX) { r->bad = true; return; }
        r->c[r->n++] = x->as.closure_.closure;
        return;
    case EX_FN: return;   /* (captures nothing: a constant) */
    case EX_CALL:
        /* (an element taken out of a container: the container's own free
         * of it is the one the caller's is) */
        if (!x->as.call_.ctor && !x->as.call_.fn_expr && leaf_is_take(fn_name(loop_fn(x->as.call_.fn_binding))))
            return;
        r->bad = true;
        return;
    case EX_FN_TO_FAT:
        /* (a plain function's constant box) */
        if (!x->as.fn_to_fat_.static_ok || x->as.fn_to_fat_.stack_ok) r->bad = true;
        return;
    default:
        r->bad = true;
        return;
    }
}
static void ret_lambdas_collect(RetLams *r, const FnDef *fd) {
    r->n = 0;
    r->bad = fd->return_type.kind != TY_FN && fd->body->type.kind != TY_FN;
    if (r->bad) return;
    bool has_return = false;
    (void)rl_return_visit(fd->body, &has_return);
    if (has_return) { r->bad = true; return; }
    rl_leaves(r, fd->body);
}
static bool ret_lambdas_settle(const RetLams *r) {
    if (r->bad) return false;
    for (uint32_t k = 0; k < r->n; k++) {
        const struct Closure *c = r->c[k];
        if (!c->fn || c->is_shift_receiver || c->is_effect_payload) return false;
        if (c->n_captures && closure_body_inline_c_touches_env(c)) return false;
        for (uint32_t i = 0; i < c->n_captures; i++) {
            const Binding *cap = c->captures[i];
            if (!cap) return false;
            if (cap->is_global) continue;
            if (c->capture_drop_insts && c->capture_drop_insts[i]) return false;
            if (i < 32 && (c->owned_capture_mask & (1u << i))) continue;   /* this pass's */
            if (cap->type.kind == TY_RC || cap->is_fat || cap->is_mut_cell) return false;
        }
    }
    return true;
}

/* A lambda whose body is one call of a generic global -- what a partial
 * application `(vec-get v)` is built as -- is typed from the callee's
 * signature: its value's type is the callee's type variable, unbound.  Bind
 * it from the arguments the lambda passes (every layer of a cast on each),
 * and answer whether it is a machine word (tv_word_kind), so the lambda
 * hands back nothing a view could reach.  One shape, nothing else: a
 * conflict, a variable left unbound or any other type answers no. */
static bool tv_find(const Type *pt, const Type *at, const char *nm, const Type **out, int depth) {
    if (!pt || !at || depth > 16) return true;
    if (borrowy(pt) && pt->as.ref_borrow.target_full) pt = pt->as.ref_borrow.target_full;
    if (borrowy(at) && at->as.ref_borrow.target_full) at = at->as.ref_borrow.target_full;
    if (pt->kind == TY_TYVAR) {
        if (!pt->as.tyvar_.name || strcmp(pt->as.tyvar_.name, nm) != 0) return true;
        if (at->kind == TY_TYVAR || at->kind == TY_UNKNOWN) return true;   /* (says nothing) */
        if (*out && (*out)->kind != at->kind) return false;
        *out = at;
        return true;
    }
    if (pt->kind == TY_APP && at->kind == TY_APP)
        return tv_find(pt->as.app.fn, at->as.app.fn, nm, out, depth + 1) &&
               tv_find(pt->as.app.arg, at->as.app.arg, nm, out, depth + 1);
    return true;
}
static bool lam_ret_word(const FnDef *fd) {
    if (!fd || !fd->body) return false;
    if (fd->return_type.kind != TY_UNKNOWN && fd->return_type.kind != TY_TYVAR) return false;
    const Expr *b = fd->body;
    while (b->kind == EX_ASCRIBE && b->as.ascribe_.inner) b = b->as.ascribe_.inner;
    if (b->kind != EX_CALL || b->as.call_.fn_expr || b->as.call_.dict_arg) return false;
    const Binding *fb = loop_fn(b->as.call_.fn_binding);
    if (!fb || !fb->is_global || !fb->source_fn_def) return false;
    const FnDef *cd = fb->source_fn_def;
    /* (FnDef.return_type can be a bare kind: the binding's type names it) */
    const Type *cr = &cd->return_type;
    if (fb->type.kind == TY_FN && fb->type.as.fn.result_full_type) cr = fb->type.as.fn.result_full_type;
    if (cr->kind != TY_TYVAR || !cr->as.tyvar_.name) return false;
    if (cd->is_variadic || b->as.call_.n_args != cd->n_params) return false;
    const Type *bound = NULL;
    for (uint32_t i = 0; i < cd->n_params; i++) {
        if (!cd->params[i] || !b->as.call_.args[i]) return false;
        for (const Expr *x = b->as.call_.args[i];; x = x->as.ascribe_.inner) {
            if (!tv_find(&cd->params[i]->type, &x->type, cr->as.tyvar_.name, &bound, 0)) return false;
            if (x->kind != EX_ASCRIBE || !x->as.ascribe_.inner) break;
        }
        const Expr *a = b->as.call_.args[i];
        while (a->kind == EX_ASCRIBE && a->as.ascribe_.inner) a = a->as.ascribe_.inner;
        const Binding *ab = a->kind == EX_VAR ? a->as.var.binding : NULL;
        if (ab && ab->let_init && ab->name && strncmp(ab->name->name, "__papc", 6) == 0)
            for (const Expr *x = ab->let_init;; x = x->as.ascribe_.inner) {
                if (!tv_find(&cd->params[i]->type, &x->type, cr->as.tyvar_.name, &bound, 0)) return false;
                if (x->kind != EX_ASCRIBE || !x->as.ascribe_.inner) break;
            }
    }
    return bound && tv_word_kind(bound->kind);
}
static void analyze_fn(Os *os, OsFn *f, bool apply) {
    FnDef *fd = f->fd;
    Binding *fb = fd->binding;
    if (!fd->body || fd->body->kind == EX_INLINE_C || (fb && fb->body_is_inline_c)) return;
    /* (a dynamic dialect's values are the collector's) */
    if (!f->opaque && lang_span_is_dynamic(fd->body->span)) { f->opaque = true; g_changed = true; }
    if (apply && f->opaque) return;
    trials_reset();
    os->cur = f;
    os->dry = !apply;
    os->gen_apply = false;
    os->dead = false;
    os->ret = R_BOT;
    os->ret_params = 0;
    bool keeps = f->is_closure || f->is_method;   /* called through a type: borrows */
    /* (a method owns what its class's instances write `^own`, no more) */
    os->consumed = f->is_method ? class_own(f->tc, f->midx) : keeps ? 0 : f->consumed;
    /* (hole 32) A parameter this function now owns is one its callers must
     * not free.  The base compiler's own answer to "does this slot keep what
     * it is handed" (nonretain_param_mask and its boxed twin) was computed
     * from the body before this pass gave the parameter an owner, and is read
     * again when each caller is emitted: the CPS path registers a lambda
     * handed to a "keeps nothing" slot for a free at the handler's exit, which
     * freed `(u (lenf v))` a second time where `u` does `(match (Some p) ...)`
     * -- the `Some` owns `p` here and its drop frees it.  The direct emitter
     * already read the pass's answer (osig_fn_fate); clearing the bits makes
     * every reader agree. */
    if (apply && g_final && fd->binding && os->consumed) {
        fd->binding->nonretain_param_mask &= ~os->consumed;
        fd->binding->nonretain_box_param_mask &= ~os->consumed;
    }
    os->g_sets = os->g_reads = os->calls_param = os->ret_g = os->performs = false;
    os->pinned = 0;
    os->ret_gb = os->ret_cap = NULL;
    os->ret_cap_top = os->ret_cap_part = false;
    os->ret_gb_top = os->gives_cap = os->frees_cap = false;
    os->n_eops = 0;
    os->inval = 0;
    os->inval_cap = os->g_disc = os->ret_deep = false;
    os->g_disc_b = NULL;
    os->g_disc_top = false;
    os->cap_disc = false;
    os->ret_null = false;
    os->frees = false;
    os->ret_fld = 0;
    os->ret_any = false;
    os->n_rebox = os->n_view_notes = os->n_rebox_notes = 0;
    os->g_touch = 0;
    os->refusals = 0;
    os->n_live = 0;
    os->n_caps = 0;
    os->n_vcaps = 0;
    os->gen_ctx = SX_USE;
    os->gen_give = false;
    os->n_tails = 0;
    if (!f->tails_bound) {
        f->tails_bound = true;
        if (!f->is_closure && !f->is_method && user_fn(os)) tail_args_bind(os, &fd->body, fd);
    }
    if (!keeps) tails_collect(os, fd->body);
    /* captures are views of nobody here */
    if (fd->closure)
        for (uint32_t i = 0; i < fd->closure->n_captures; i++) {
            Binding *c = fd->closure->captures[i];
            if (!c) continue;
            /* (one that is a view of a part, where the lambda is made, is one
             * here: it goes stale with what this lambda discards) */
            bool deep = c->osig_role == ROLE_VIEW && c->osig_deep;
            c->osig_role = ROLE_NONE; c->osig_root = NULL; c->osig_param_idx = 0;
            /* (a sum a container frees through glue is followed only as a
             * read of an element: captured whole, it is a copy, as before
             * -- fixture sum-passthrough-param-not-dropped) */
            if ((tracked(os, &c->type) && (deep || !glue_only(os, &c->type))) || fn_bind(c)) {
                c->osig_role = ROLE_VIEW; c->osig_vfield = 0;
                c->osig_root = &g_caproot;
                c->osig_gsrc = c;
                c->osig_deep = deep;
                c->osig_whole = true;
                c->osig_vgen = g_caproot.osig_gen;
                c->osig_vpgen = g_caproot.osig_pgen;
            }
        }
    for (uint32_t i = 0; i < fd->n_params; i++) {
        Binding *p = fd->params[i];
        if (!p) continue;
        p->osig_moved = MV_NO;
        p->osig_fmoved = 0;
        p->osig_shell = false;
        p->osig_root = NULL;
        p->osig_whole = false;
        p->osig_captured = false;
        p->osig_ppin = false;
        p->osig_given = false;
        p->osig_gsrc = NULL;
        p->osig_param_idx = 0;
        p->osig_role = ROLE_NONE;
        p->osig_volatile = false;
        p->osig_counted = false;
        if (i >= 32) continue;
        if (!tracked(os, &p->type) && !fn_bind(p)) continue;
        if ((os->consumed & (1u << i)) && !(f->is_method && (p->is_borrow || borrowy(&p->type)))) {
            p->osig_role = ROLE_OWNER;
            live_push(os, p);
            /* (a `^fat` parameter this function owns and an earlier walk
             * found two holders of: counted, not marked -- retain_wrap) */
            p->osig_counted = apply && g_final && !os->dry && g_count_fns && p->osig_shared && p->is_fat &&
                              !p->is_poly_fn && !p->is_mut && !p->is_borrow && p->type.kind == TY_FN &&
                              !p->type.as.fn.cfnptr && !f->is_closure && !f->is_method && user_fn(os);
        } else {
            p->osig_role = ROLE_VIEW; p->osig_vfield = 0;
            p->osig_param_idx = i + 1;
        }
    }
    /* (FnDef.return_type can be a bare kind; the body's type is whole) */
    bool tr_ret = tracked(os, &fd->return_type) || tracked(os, &fd->body->type) || method_ret_tracked(os, f);
    if (tr_ret && f->is_closure && lam_ret_word(fd)) tr_ret = false;
    f->tr_ret = tr_ret;
    /* (read before the walk rewrites the body, settled after it has said
     * what each lambda's captured data owns) */
    RetLams rl = { { NULL }, 0, true };
    if (apply && fb && !keeps) ret_lambdas_collect(&rl, fd);
    uint32_t rl_ref0 = os->n_refused;
    uint32_t pend0 = g_n_pend_ret;
    OVal bv = walk(os, &fd->body, tr_ret ? SX_RET : SX_DISCARD);
    for (uint32_t i = pend0; i < g_n_pend_ret; i++) uncount(os, g_pend_ret[i], g_pend_ret_sp[i]);
    g_n_pend_ret = pend0;
    /* (the function's value views a counted lambda and its type is not one
     * the pass tracks: nothing said the view leaves) */
    if (!tr_ret && bv.k == OM_VIEW && bv.root) uncount(os, bv.root, fd->body->span);
    if (!tr_ret && bv.k == OM_OWNED && tracked(os, &fd->body->type)) {
        OTemp t = temp_open(os, &fd->body);
        temp_close(os, &fd->body, t);
    }
    /* a function value's result is owned: a closure cannot hand back a view */
    if (f->is_closure && tr_ret && fd->return_type.kind != TY_TYVAR &&
        (os->ret == R_PARAM || os->ret == R_VIEW || os->ret == R_MIXED))
        refuse(os, fd->body->span, "a lambda's value must be owned (it hands back a view)", NULL,
               &fd->return_type);
    if (apply && tr_ret && !f->is_closure && os->ret == R_MIXED)
        refuse(os, fd->body->span, "the function's value is owned on one path and a view on another", fb,
               &fd->body->type);
    /* consumed parameters are this function's to free */
    scope_end(os, 0, &fd->body, fd->body->span);
    rebox_settle(os, apply);
    eops_settle(os, apply);
    if (g_final && !os->dry) gu_flush((const void *)os->cur);
    if (apply) {
        if (fb) fb->osig_ret_lambda_ok = os->n_refused == rl_ref0 && ret_lambdas_settle(&rl);
        /* a `^fat` parameter with two holders (share_fn) is marked where the
         * function starts, before anything can hand it on */
        for (uint32_t i = 0; !os->dry && i < fd->n_params; i++) {
            Binding *p = fd->params[i];
            if (!p || !p->osig_shared || !p->is_param || p->osig_counted) continue;
            Expr *pin = mk_pin(os, p, fd->body->span);
            if (!pin) continue;
            Expr *items[2] = { pin, fd->body };
            fd->body = mk_do(os->e, items, 2, fd->body->type, fd->body->span);
        }
        return;
    }
    if ((os->g_sets && !f->g_sets) || (os->g_reads && !f->g_reads) ||
        (os->calls_param && !f->calls_param) || (os->ret_g && !f->ret_g) ||
        (os->performs && !f->performs) || (os->inval & ~f->inval) ||
        (os->inval_cap && !f->inval_cap) || (os->g_disc && !f->g_disc) ||
        (os->cap_disc && !f->cap_disc) ||
        (os->g_disc && !f->g_disc_top &&
         (os->g_disc_top || !os->g_disc_b || (f->g_disc_b && f->g_disc_b != os->g_disc_b) || !f->g_disc_b)) ||
        (os->ret_deep && !f->ret_deep)) {
        if (os->g_disc) {
            if (os->g_disc_top || !os->g_disc_b) f->g_disc_top = true;
            else gd_join(&f->g_disc_b, &f->g_disc_top, os->g_disc_b, false);
        }
        f->cap_disc |= os->cap_disc;
        f->performs |= os->performs;
        f->inval |= os->inval;
        f->inval_cap |= os->inval_cap;
        f->g_disc |= os->g_disc;
        f->ret_deep |= os->ret_deep;
        f->g_sets |= os->g_sets;
        f->g_reads |= os->g_reads;
        f->calls_param |= os->calls_param;
        f->ret_g |= os->ret_g;
        g_changed = true;
    }
    if (tr_ret && os->ret_null && !f->ret_null) { f->ret_null = true; g_changed = true; }
    if (os->frees && !f->frees) { f->frees = true; g_changed = true; }
    {
        /* (a function called through a type borrows -- except a `^fat` parameter
         * it marks where it starts, which it may keep: keep_fat_param) */
        uint32_t pin_add = keeps ? (os->pinned & rt_pin_mask(fd)) : os->pinned;
        if (pin_add & ~f->pinned) { f->pinned |= pin_add; g_changed = true; }
    }
    if ((os->gives_cap && !f->gives_cap) || (os->frees_cap && !f->frees_cap)) {
        f->gives_cap |= os->gives_cap;
        f->frees_cap |= os->frees_cap;
        g_changed = true;
    }
    if (tr_ret && (os->ret_cap || os->ret_cap_top)) {
        Binding *cur = f->ret_cap;
        bool top = f->ret_cap_top || os->ret_cap_top;
        if (os->ret_cap) gb_merge(&cur, &top, os->ret_cap);
        if (cur != f->ret_cap || top != f->ret_cap_top || (os->ret_cap_part && !f->ret_cap_part)) {
            f->ret_cap = cur;
            f->ret_cap_top = top;
            f->ret_cap_part |= os->ret_cap_part;
            g_changed = true;
        }
    }
    if (os->ret_g) {
        Binding *cur = f->ret_gb;
        bool top = f->ret_gb_top || os->ret_gb_top;
        if (os->ret_gb) gb_merge(&cur, &top, os->ret_gb);
        if (cur != f->ret_gb || top != f->ret_gb_top) {
            f->ret_gb = cur;
            f->ret_gb_top = top;
            g_changed = true;
        }
    }
    {
        /* (one way: not known -> a part -> mixed) */
        uint32_t rf = (tr_ret && os->ret == R_VIEW && os->ret_any && os->ret_params &&
                       !(os->ret_params & (os->ret_params - 1))) ? os->ret_fld : FLD_MIXED;
        if (!os->ret_any && os->ret == R_BOT) rf = f->ret_field;   /* nothing seen yet */
        if (rf != f->ret_field) {
            f->ret_field = f->ret_field == 0 ? rf : FLD_MIXED;
            g_changed = true;
        }
    }
    uint8_t ret = tr_ret ? os->ret : R_BOT;
    uint32_t rp = tr_ret ? os->ret_params : 0;
    uint32_t cons = keeps ? 0 : os->consumed;
    /* Owned on one path and a part of a parameter on another: the function
     * needs to own that parameter.  (The value is recomputed from scratch:
     * `consumed` only grows, so this happens at most once per parameter.) */
    if (tr_ret && ret == R_MIXED && !keeps) {
        uint32_t fresh = 0;
        for (uint32_t i = 0; i < fd->n_params && i < 32; i++)
            if ((rp & (1u << i)) && fd->params[i] && !fd->params[i]->is_borrow &&
                !(f->consumed & (1u << i)))
                fresh |= 1u << i;
        if (fresh) {
            f->consumed |= fresh | cons;
            f->ret = R_BOT;
            f->ret_params = 0;
            g_changed = true;
            return;
        }
    }
    if (cons & ~f->consumed) {
        /* a newly consumed parameter changes what the body's value is */
        f->consumed |= cons;
        f->ret = R_BOT;
        f->ret_params = 0;
        g_changed = true;
        return;
    }
    /* monotone: masks only grow, the value kind only climbs */
    if (ret < f->ret) ret = f->ret;
    rp |= f->ret_params;
    cons |= f->consumed;
    if (ret != f->ret || rp != f->ret_params || cons != f->consumed) {
        f->ret = ret;
        f->ret_params = rp;
        f->consumed = cons;
        g_changed = true;
    }
}

/* The program's top-level forms: code like any function body's, with no
 * parameters and no value.  A `def` keeps its initialiser. */
static void analyze_top(Os *os, Expr ***slots, uint32_t n_items, bool apply) {
    trials_reset();
    os->cur = NULL;
    os->dry = !apply;
    os->gen_apply = false;
    os->dead = false;
    os->ret = R_BOT;
    os->ret_params = 0;
    os->consumed = 0;
    os->refusals = 0;
    os->n_live = 0;
    os->n_caps = 0;
    os->n_vcaps = 0;
    os->gen_ctx = SX_USE;
    os->gen_give = false;
    os->g_touch = 0;
    os->n_tails = 0;
    os->n_eops = 0;
    os->gives_cap = false;
    for (uint32_t i = 0; i < n_items; i++) {
        Expr **slot = slots[i];
        Expr *x = *slot;
        if (!x || diag_file_is_stdlib(x->span.file_id) || lang_span_is_dynamic(x->span)) continue;
        if (x->kind == EX_FN_DEF || x->kind == EX_INSTANCE_DEF) continue;
        if (x->kind == EX_DEF) {
            Binding *b = x->as.def_.binding;
            if (!x->as.def_.init) continue;
            bool tr = b && tracked(os, &b->type) && !borrowy(&b->type) && !glue_only(os, &b->type);
            (void)walk(os, &x->as.def_.init, tr ? SX_STORE : SX_GIVE);
            continue;
        }
        (void)discard_here(os, slot, walk(os, slot, SX_DISCARD));
    }
    eops_settle(os, apply);
    os->n_live = 0;
    os->n_caps = 0;
    os->n_vcaps = 0;
}

/* Every top-level form the emitter writes: the entry file's, and the ones
 * registered at file scope along the way (imported modules, instances and
 * their methods, nested and generated functions), a module spread into its
 * body. */
typedef struct { Expr ***v; uint32_t n, cap; } OSlots;
static void slots_add(OSlots *sl, Expr **slot) {
    Expr *x = *slot;
    if (!x) return;
    if (x->kind == EX_DEFMODULE && x->as.defmodule_.mod) {
        DefModule *m = x->as.defmodule_.mod;
        for (uint32_t j = 0; j < m->n_body; j++) slots_add(sl, &m->body[j]);
        return;
    }
    for (uint32_t i = 0; i < sl->n; i++) if (*sl->v[i] == x) return;
    if (sl->n == sl->cap) {
        sl->cap = sl->cap ? sl->cap * 2 : 256;
        sl->v = (Expr ***)realloc(sl->v, sl->cap * sizeof *sl->v);
    }
    sl->v[sl->n++] = slot;
}

/* A body this pass leaves as it found it frees nothing and expects nothing
 * it holds to be freed under it: every function it calls by name has to be
 * left as it was found too. */
static const OsFn *g_opq_from;
static bool opq_visit(const Expr *x, void *ud) {
    if (!x) return false;
    if (x->kind == EX_FN_DEF || x->kind == EX_FN || x->kind == EX_CLOSURE) return false;
    /* (a global an unread body names: that body may hold it, or a part) */
    if (x->kind == EX_VAR && x->as.var.binding && x->as.var.binding->is_global && ud)
        gkeep((Os *)ud, x->as.var.binding);
    if (x->kind == EX_CALL) {
        const Binding *fb = loop_fn(x->as.call_.fn_binding);
        if (!x->as.call_.fn_expr && fb && fb->is_global && !fb->closure_fn_binding && fn_has_body(fb)) {
            OsFn *f = fn_register(fb->source_fn_def, false);
            /* (only one that can free what its caller still holds: a
             * parameter it was not declared to own, an element it discards,
             * a global's old value) */
            bool hazard = f && ((f->frees && (f->consumed & ~fb->own_param_mask)) || f->inval ||
                                f->g_disc || f->g_sets);
            /* (and a generic function checked with plain type variables:
             * this call's instantiation is not checked) */
            if (f && !f->opaque && f->tv_plain) hazard = true;
            if (f && !f->opaque && hazard) {
                opq_note(f, "a function that is not checked calls it, and it may free what that caller "
                            "still holds",
                         g_opq_from && g_opq_from->fd->binding && g_opq_from->fd->binding->name
                             ? g_opq_from->fd->binding->name->name : "a top-level form", 0);
                f->opaque = true;
                g_changed = true;
                if (g_trace)
                    fprintf(stderr, "osig: opaque-because %s: called by %s, which is not checked\n",
                            fn_name(fb),
                            g_opq_from && g_opq_from->fd->binding ? fn_name(g_opq_from->fd->binding)
                                                                  : "a top-level form");
            }
        }
    }
    if (x->kind == EX_CALL && dyn_dict(x) && ud) {
        /* a method reached through a dictionary: no instance may discard
         * elements or replace a global's value under this caller */
        const TypeClass *tc = NULL;
        uint32_t midx = 0;
        if (method_entry((Os *)ud, x->as.call_.fn_binding, &tc, &midx))
            for (uint32_t i = 0; i < g_n_fns; i++) {
                OsFn *f = g_fns[i];
                if (!f->is_method || f->tc != tc || f->midx != midx || f->opaque) continue;
                if (f->inval || f->g_disc || f->g_sets) {
                    opq_note(f, "a function that is not checked calls it through its class, and it may free "
                                "what that caller still holds",
                             g_opq_from && g_opq_from->fd->binding && g_opq_from->fd->binding->name
                                 ? g_opq_from->fd->binding->name->name : NULL, 0);
                    f->opaque = true;
                    g_changed = true;
                }
            }
    }
    cps_visit_children(x, opq_visit, ud);
    return false;
}

/* The free of the value a `^thread-local` global holds when its thread
 * ends, for a global whose type the block free (owned_place_exit_leaf and
 * the descriptors) does not cover: a function of its own, built here and
 * called from the emitted block free once the global was set on that
 * thread.  Nothing runs on the thread any more, so neither a call in
 * progress through the global nor a handler matters (fn_global_free_ok's
 * questions); what does is that nothing else holds a part of the value
 * (gkept), and that a free is built for the type. */
static void tl_exit_build(Os *os, Expr **const *v, uint32_t n) {
    Elab *e = os->e;
    Arena *a = e->arena;
    for (uint32_t i = 0; i < n; i++) {
        Expr *x = *v[i];
        if (!x || x->kind != EX_DEF) continue;
        Binding *g = x->as.def_.binding;
        if (!g || !g->is_global || !g->is_thread_local || !g->is_mut || !g->name) continue;
        if (diag_file_is_stdlib(g->span.file_id) || borrowy(&g->type)) continue;
        if (!tracked(os, &g->type)) continue;
        /* (a value handed on is not freed at the thread's exit: TUR-W0728,
         * here since a global no `set!` assigns has no other site to say it) */
        if (gkept(g)) {
            if (osig_type_owns(e, &g->type) || holds_closure(&g->type, 0)) warn_tl_exit(g, g->span);
            continue;
        }
        if (osig_tl_exit_frees_all(g)) continue;
        if (osig_type_boxes_payload(e, &g->type)) continue;
        /* (a function value it holds is a part: nothing else holds it) */
        bool bare_fn = g->type.kind == TY_FN && !g->type.as.fn.cfnptr;
        if (!bare_fn && !osig_type_droppable_fn(e, &g->type)) continue;
        bool fnl = true;
        Span sp = g->span;
        char nm[48];
        snprintf(nm, sizeof nm, "__osig_tlx_%u", (unsigned)elab_fresh_id(e));
        Form *df[5] = { form_sym(a, sp, intern_cstr(e->st, "defn")), form_sym(a, sp, intern_cstr(e->st, nm)),
                        form_vec(a, sp, NULL, 0), form_keyword(a, sp, intern_cstr(e->st, "int")),
                        form_int(a, sp, 0) };
        uint32_t nfsd = e->n_file_scope_defs;
        Expr *dx = elab_form(e, form_list(a, sp, df, 5));
        if (!dx || dx->kind != EX_FN_DEF || !dx->as.fn_def_.fn || !dx->as.fn_def_.fn->binding ||
            !dx->as.fn_def_.fn->body)
            continue;
        FnDef *fd = dx->as.fn_def_.fn;
        uint32_t fmoved = g->osig_fmoved;
        bool shell = g->osig_shell, capd = g->osig_captured;
        g->osig_fmoved = 0;
        g->osig_shell = false;
        g->osig_captured = false;
        g->osig_ppin = false;
        Os o2;
        memset(&o2, 0, sizeof o2);
        o2.e = e;
        g_drop_replaced = 2;
        if (fnl) osig_set_fn_leaf(true);
        Expr *d = NULL;
        if (bare_fn) {
            /* (a lambda the global holds: through its header, which leaves
             * a named function's constant box alone) */
            Binding *tn = mk_local(e, "d", g->type, sp);
            scope_add(e->scope, tn);
            d = osig_build_closure_drop(e, tn, sp);
            /* (through a local: the global is a pointer in C) */
            if (d) d = mk_let1(e, tn, mk_var(e, g, sp), d, sp);
        } else {
            d = mk_drop_x(&o2, g, sp);
        }
        if (fnl) osig_set_fn_leaf(false);
        g_drop_replaced = 0;
        g->osig_fmoved = fmoved;
        g->osig_shell = shell;
        g->osig_captured = capd;
        free(o2.live);
        free(o2.caps);
        free(o2.eops);
        if (!d) continue;
        Expr *its[2] = { d, fd->body };
        fd->body = mk_do(e, its, 2, fd->body->type, sp);
        if (e->n_file_scope_defs == nfsd) elab_register_file_def(e, dx);
        if (g_n_tlx == g_cap_tlx) {
            g_cap_tlx = g_cap_tlx ? g_cap_tlx * 2 : 8;
            g_tlx = (TlExit *)realloc(g_tlx, g_cap_tlx * sizeof *g_tlx);
        }
        g_tlx[g_n_tlx].g = g;
        g_tlx[g_n_tlx].fn = fd->binding;
        g_n_tlx++;
        if (g_trace) fprintf(stderr, "osig: thread-exit free of '%s' (%s)\n", g->name->name, nm);
    }
}

void elab_ownsig_program(Elab *e, Expr **items, uint32_t n_items) {
    osig_closure_drop_setup(e);
    experiment_warn_if_used("owned-sig");
    g_trace = getenv("TUR_OSIG_TRACE") != NULL;
    g_count_fns = getenv("TUR_OSIG_NO_COUNT") == NULL;
    g_take_fn_params = getenv("TUR_OSIG_NO_TAKE_FN") == NULL;
    g_free_replaced_fn = getenv("TUR_OSIG_NO_SET_FREE") == NULL;
    osig_set_positional(getenv("TUR_OSIG_NO_POSITIONAL") == NULL);
    g_take_fn_structs = getenv("TUR_OSIG_NO_TAKE_FNSTRUCT") == NULL;
    g_uncovered_rule = getenv("TUR_OSIG_NO_UNCOVERED") == NULL;
    g_n_fns = 0;
    /* (warnings a unit left waiting, on a path that emitted nothing: their
     * bindings are that unit's and gone) */
    for (uint32_t i = 0; i < g_n_epin; i++) free(g_epin[i].msg);
    g_n_epin = g_n_bfreed = g_n_bkept = g_n_bhand = g_n_clink = 0;
    g_n_hout = 0;
    g_n_lamtaken = 0;
    gu_reset();
    g_unk_sets = g_unk_reads = false;
    g_final = false;
    g_unk_performs = false;
    g_unk_inval = false;
    g_unk_inval_cap = false;
    g_unk_disc = false;
    memset(&g_groot, 0, sizeof g_groot);
    memset(&g_gnone, 0, sizeof g_gnone);
    g_all_gkept = false;
    g_n_gdefer = 0;
    memset(&g_caproot, 0, sizeof g_caproot);
    OSlots sl = { NULL, 0, 0 };
    for (uint32_t i = 0; i < n_items; i++) slots_add(&sl, &items[i]);
    for (uint32_t i = 0; i < e->n_file_scope_defs; i++) slots_add(&sl, &e->file_scope_defs[i]);
    g_n_letrecs = 0;
    g_loop_flip = false;
    for (uint32_t i = 0; i < sl.n; i++) {
        const Expr *dx = *sl.v[i];
        if (dx && dx->kind == EX_DEF && dx->as.def_.binding) dx->as.def_.binding->osig_gdef = true;
    }
    for (uint32_t i = 0; i < sl.n; i++) scan_visit(*sl.v[i], NULL);
    g_n_kept_warned = 0;
    g_n_pinned_warned = 0;
    g_n_tl_warned = 0;
    g_n_tlx = 0;
    g_n_setdrop = 0;
    g_n_cot = 0;
    g_n_colink = 0;
    g_resume_once = cps_compile_is_whole_program();
    for (uint32_t i = 0; i < sl.n && g_resume_once; i++)
        if (cps_item_has_multishot(*sl.v[i])) g_resume_once = false;
    g_n_abort_effs = 0;
    g_abort_any = false;
    g_n_abort_warned = 0;
    for (uint32_t i = 0; i < sl.n; i++) abort_scan(*sl.v[i]);
    abort_fns();
    plink_reset();
    g_link_walk = false;
    g_threads = false;
    for (uint32_t i = 0; i < g_n_fns && !g_threads; i++)
        if (g_fns[i]->fd && g_fns[i]->fd->binding &&
            cps_file_is_thread_module(g_fns[i]->fd->binding->span.file_id))
            g_threads = true;
    Os os;
    memset(&os, 0, sizeof os);
    os.e = e;
    loops_settle(&os);
    uint32_t rounds = 0, restarts = 0, opq_seen = 0, loop_restarts = 0;
  again:
    rounds = 0;
    do {
        g_changed = false;
        for (uint32_t i = 0; i < g_n_fns; i++) analyze_fn(&os, g_fns[i], false);
        analyze_top(&os, sl.v, sl.n, false);
        for (uint32_t i = 0; i < g_n_fns; i++) {
            OsFn *f = g_fns[i];
            if (!f->opaque || !f->fd->body || f->fd->body->kind == EX_INLINE_C) continue;
            g_opq_from = f;
            opq_visit(f->fd->body, &os);
        }
        g_opq_from = NULL;
        for (uint32_t i = 0; i < sl.n; i++) {
            const Expr *x = *sl.v[i];
            if (x && x->kind != EX_FN_DEF && x->kind != EX_INSTANCE_DEF && lang_span_is_dynamic(x->span))
                opq_visit(x, &os);
        }
        /* a call through a function value or a dictionary may reach any
         * lambda, method, or function used as a value */
        for (uint32_t i = 0; i < g_n_fns; i++) {
            OsFn *f = g_fns[i];
            if (!(f->is_closure || f->is_method || f->addr_taken)) continue;
            if (f->g_sets && !g_unk_sets) {
                g_unk_sets = true; g_changed = true;
                if (g_trace) fprintf(stderr, "osig: unknown-calls-set-globals because %s\n", fn_name(f->fd->binding));
            }
            if (f->g_reads && !g_unk_reads) {
                g_unk_reads = true; g_changed = true;
                if (g_trace) fprintf(stderr, "osig: unknown-calls-read-globals because %s\n", fn_name(f->fd->binding));
            }
            if (f->performs && !g_unk_performs) { g_unk_performs = true; g_changed = true; }
            if (f->inval && !g_unk_inval) { g_unk_inval = true; g_changed = true; }
            if (f->is_closure && (f->inval_cap || f->opaque) && !g_unk_inval_cap) {
                g_unk_inval_cap = true; g_changed = true;
            }
            if (f->g_disc && !g_unk_disc) { g_unk_disc = true; g_changed = true; }
        }
        rounds++;
    } while (g_changed && rounds < 40);
    /* What a function hands over and what its value is only ever grow, round
     * by round.  A fact a caller took from a callee that a later round found
     * it could not check ("it takes this argument over") is then stale: the
     * unchecked callee takes nothing over, it may keep anything.  So when
     * the rounds turned up functions that cannot be checked, the facts are
     * cleared -- the unchecked marks stay, and so does everything that only
     * makes the pass free less -- and the rounds run again, until a run
     * finds no new one.  (Bounded: the marks only grow.) */
    {
        uint32_t n_opq = 0;
        for (uint32_t i = 0; i < g_n_fns; i++) if (g_fns[i]->opaque) n_opq++;
        bool flip = g_loop_flip && loop_restarts < 64;
        if ((n_opq != opq_seen && restarts < 6) || flip) {
            if (flip) loop_restarts++;
            else restarts++;
            g_loop_flip = false;
            opq_seen = n_opq;
            for (uint32_t i = 0; i < g_n_fns; i++) {
                OsFn *f = g_fns[i];
                if (f->opaque) continue;
                f->consumed = f->fd->binding ? f->fd->binding->own_param_mask : 0;
                f->pinned = 0;
                f->ret = R_BOT;
                f->ret_params = 0;
                f->ret_field = 0;
                f->ret_null = false;
                f->ret_cap = NULL;
                f->ret_cap_top = f->ret_cap_part = false;
            }
            goto again;
        }
    }
    uint32_t n_opaque = 0;
    g_final = true;
    /* A dictionary-passing clone shares its original's body and is emitted
     * from it under another name.  The rewrite below can put a new node at
     * the top of the body (a `let` for a temporary, the drops at its end), so
     * each clone is pointed at what its original's body became. */
    Expr **body0 = (Expr **)arena_alloc(e->arena, (g_n_fns ? g_n_fns : 1) * sizeof *body0);
    for (uint32_t i = 0; i < g_n_fns; i++) body0[i] = g_fns[i]->fd->body;
    gset_collect(&os);
    for (uint32_t i = 0; i < g_n_fns; i++) {
        OsFn *f = g_fns[i];
        Binding *fb = f->fd->binding;
        if (f->opaque) {
            n_opaque++;
            if (g_trace && fb && fb->name) fprintf(stderr, "osig: opaque %s\n", fb->name->name);
            continue;
        }
        /* a function used as a value is called through its type */
        if (f->addr_taken && !f->is_closure) {
            bool view_ret = f->fd->return_type.kind != TY_TYVAR &&
                            (f->ret == R_PARAM || f->ret == R_VIEW || f->ret == R_MIXED);
            uint32_t rt_pin = rt_pin_mask(f->fd);   /* (pinned where it starts) */
            if (((f->consumed || (f->pinned & ~rt_pin)) && !plink_holds(f)) || view_ret) {
                os.cur = f;
                os.dry = false;
                refuse(&os, f->fd->body->span,
                       f->consumed ? "a function that consumes a parameter is used as a value"
                       : f->pinned ? "a function that may keep a parameter is used as a value"
                                   : "a function whose value is a view is used as a value",
                       fb, NULL);
                continue;
            }
        }
        analyze_fn(&os, f, true);
        /* TUR_OSIG_DUMP=<function>: print that function's body as this pass
         * leaves it, frees and hidden locals written in, to stderr. */
        if (fb && fb->name && f->fd->body && getenv("TUR_OSIG_DUMP") &&
            !strcmp(getenv("TUR_OSIG_DUMP"), fb->name->name)) {
            Buf db;
            buf_init(&db);
            expr_print(&db, f->fd->body);
            fprintf(stderr, "osig: dump %s\n%.*s\n", fb->name->name, (int)db.len, db.data ? db.data : "");
            buf_free(&db);
        }
        if (g_trace && fb && fb->name && (!fb->is_from_stdlib || getenv("TUR_OSIG_TRACE")[0] == '2'))
            fprintf(stderr, "osig: %-28s ret=%u params=%x consumed=%x kept=%x inval=%x part=%d%s%s%s%s%s%s%s%s\n",
                    fb->name->name, f->ret, f->ret_params, f->consumed, f->pinned, f->inval, (int)f->ret_field,
                    f->g_sets ? " g-sets" : "", f->g_reads ? " g-reads" : "", f->g_disc ? " g-disc" : "",
                    f->calls_param ? " calls-param" : "", f->ret_g ? " ret-g" : "",
                    f->performs ? " performs" : "", f->inval_cap ? " inval-cap" : "",
                    f->ret_deep ? " ret-deep" : "");
    }
    analyze_top(&os, sl.v, sl.n, true);
    gdefer_settle(&os);
    if (g_threads) tl_exit_build(&os, sl.v, sl.n);
    tl_exit_warn();
    /* TUR-W0733: a function of the program that is left unchecked says so.
     * Nothing in it is freed by this pass, and what it hands to checked code
     * is taken as a value nobody owns: with nothing said, a user who turned
     * the flag on could not tell such a function from a checked one.  Probe
     * n661 leaked more with the flag than without, in silence, for this: a
     * lambda left its unchecked maker as a `ptr<void>` and was never freed,
     * and the handle it holds -- which the lambda inside it frees early with
     * no flag, wrongly -- stayed with it. */
    {
        static int no_w = -1;
        if (no_w < 0) no_w = getenv("TUR_OSIG_NO_UNCHECKED_WARNING") != NULL;
        for (uint32_t i = 0; !no_w && os.n_refused == 0 && i < g_n_fns; i++) {
            const OsFn *f = g_fns[i];
            const Binding *fb = f->fd ? f->fd->binding : NULL;
            if (!f->opaque || !f->opq_why || !fb || !fb->name || fb->is_from_stdlib || !f->fd->body ||
                diag_file_is_stdlib(f->fd->body->span.file_id) || diag_file_is_stdlib(fb->span.file_id))
                continue;
            /* (an instance's method is named by its class: its own name is
             * a mangled one; other compiler-made functions are not named) */
            char who[160];
            if (f->is_method && f->tc && f->tc->name && f->midx < f->tc->n_methods &&
                f->tc->methods[f->midx].name)
                snprintf(who, sizeof who, "the method '%.60s' of an instance of '%.60s'",
                         f->tc->methods[f->midx].name->name, f->tc->name->name);
            else if (strncmp(fb->name->name, "__", 2) == 0)
                continue;
            else
                snprintf(who, sizeof who, "'%.120s'", fb->name->name);
            char at[80] = "";
            if (f->opq_who && f->opq_line)
                snprintf(at, sizeof at, " ('%.40s', line %u)", f->opq_who, (unsigned)f->opq_line);
            else if (f->opq_who)
                snprintf(at, sizeof at, " ('%.40s')", f->opq_who);
            else if (f->opq_line)
                snprintf(at, sizeof at, " (line %u)", (unsigned)f->opq_line);
            diag_emit_with_code(DIAG_WARNING, fb->span, TUR_W0733_FN_NOT_CHECKED,
                                "%s is not checked by the owned-sig pass: %s%s%s. The pass frees nothing "
                                "in it, and what it hands back is taken as a value nobody owns, so what it "
                                "makes or is handed can leak (said once per function; "
                                "`tur explain TUR-W0733`)",
                                who, f->opq_why, at,
                                f->opq_tv ? ", and the value is of one of its type variables, which one body "
                                            "cannot own at every type it is called at" : "");
        }
    }
    for (uint32_t k = 0; k < e->global.n; k++) {
        Binding *cb = e->global.bindings[k];
        FnDef *cf = cb ? cb->source_fn_def : NULL;
        if (!cf || cf->n_dict_clone == 0) continue;
        for (uint32_t i = 0; i < g_n_fns; i++)
            if (cf->body == body0[i] && g_fns[i]->fd != cf) { cf->body = g_fns[i]->fd->body; break; }
    }
    if (os.n_refused == 0) tvq_build(&os, sl.v, sl.n);
    hout_resolve(items, n_items);
    gu_say_flush(os.n_refused != 0);
    leaf_say_flush(os.n_refused != 0);
    if (g_trace)
        for (uint32_t i = 0; i < g_n_fns; i++) {
            OsFn *f = g_fns[i];
            if (!f->opaque && f->ret == R_BOT && f->fd->binding && f->fd->binding->name &&
                f->fd->body->kind != EX_INLINE_C && tracked(&os, &f->fd->return_type))
                fprintf(stderr, "osig: bot-ret %s\n", f->fd->binding->name->name);
        }
    if (g_trace)
        fprintf(stderr, "osig: fns=%u rounds=%u opaque=%u drops=%u temps=%u refused=%u "
                        "unfreed: captured=%u no-glue=%u given=%u\n",
                g_n_fns, rounds, n_opaque, os.n_drops, os.n_temps, os.n_refused,
                os.n_leak_capture, os.n_leak_nodrop, os.n_leak_given);
    if (g_trace || trial_mode() == 2 || getenv("TUR_OSIG_TRIAL_STATS"))
        fprintf(stderr, "osig: trials walked=%llu remembered=%llu mismatched=%llu\n",
                (unsigned long long)g_trial_run, (unsigned long long)g_trial_hit,
                (unsigned long long)g_trial_bad);
    free(g_trials);
    g_trials = NULL;
    g_n_trials = g_cap_trials = 0;
    for (uint32_t i = 0; i < g_n_fns; i++) free(g_fns[i]);
    g_n_fns = 0;
    free(os.live);
    free(os.caps);
    free(os.vcaps);
    free(os.eops);
    free(sl.v);
}
