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
 * What a free of a given TYPE takes is elab_owned.c's (osig_build_drop); this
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { R_BOT = 0, R_OWNED, R_PARAM, R_VIEW, R_MIXED };
enum { ROLE_NONE = 0, ROLE_OWNER, ROLE_VIEW };
enum { MV_NO = 0, MV_YES = 2 };

typedef enum { OM_NONE = 0, OM_BOT, OM_OWNED, OM_VIEW } OMode;
typedef enum { SX_USE = 0, SX_ARG, SX_STORE, SX_RET, SX_DISCARD, SX_GIVE } SCtx;

typedef struct {
    OMode    k;
    Binding *root;   /* VIEW: the owner or parameter viewed; NULL = nobody here */
    bool     whole;  /* VIEW: of the whole of root (an alias), not a part */
    Expr   **temp;   /* VIEW of an OWNED temporary not bound yet: its slot */
} OVal;

typedef struct OsFn {
    FnDef   *fd;
    bool     is_closure;
    bool     opaque;      /* a body the walk could not type: nothing is assumed */
    bool     addr_taken;
    uint8_t  ret;
    uint32_t ret_params;
    uint32_t consumed;
} OsFn;

typedef struct {
    Elab    *e;
    bool     dry;
    OsFn    *cur;
    bool     dead;
    uint8_t  ret;
    uint32_t ret_params;
    uint32_t consumed;
    uint32_t refusals;
    SCtx     gen_ctx;
    bool     gen_give;
    Binding **live;  uint32_t n_live, cap_live;
    uint32_t n_drops, n_temps, n_refused, n_leak_capture, n_leak_nodrop, n_leak_given;
} Os;

static OsFn  **g_fns;
static uint32_t g_n_fns, g_cap_fns;
static bool    g_changed;
static bool    g_trace;
static Binding g_dry_owner;   /* stands for a hidden temporary on a dry walk */

static const OVal OV_NONE = { OM_NONE, NULL, false, NULL };
static const OVal OV_OWNED = { OM_OWNED, NULL, false, NULL };

/* ---- tables: the declarations of the inline-C leaves ------------------- */

static const char *fn_name(const Binding *fb) { return (fb && fb->name) ? fb->name->name : NULL; }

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
    static const char *const t[] = { "vec-free-o", "mutmap-free-o", "map-free", "set-free", NULL };
    return name_in(nm, t);
}

/* ---- types ------------------------------------------------------------ */

static bool tracked(Os *os, const Type *t) {
    if (!t) return false;
    return t->kind == TY_TYVAR || osig_type_owns(os->e, t);
}
static bool void_type(const Type *t) { return t->kind == TY_NIL; }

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
static bool fn_has_body(const Binding *fb) {
    return fb && fb->source_fn_def && fb->source_fn_def->body && !fb->body_is_inline_c &&
           fb->source_fn_def->body->kind != EX_INLINE_C;
}

static bool scan_visit(const Expr *x, void *ud) {
    if (!x) return false;
    if ((x->kind == EX_FN_DEF || x->kind == EX_FN) && x->as.fn_.fn) {
        bool had = fn_find(x->as.fn_.fn) != NULL;
        if (fn_register(x->as.fn_.fn, x->as.fn_.fn->closure != NULL) && !had)
            scan_visit(x->as.fn_.fn->body, ud);
        return false;
    }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure && x->as.closure_.closure->fn) {
        bool had = fn_find(x->as.closure_.closure->fn) != NULL;
        if (fn_register(x->as.closure_.closure->fn, true) && !had)
            scan_visit(x->as.closure_.closure->fn->body, ud);
        return false;
    }
    cps_visit_children(x, scan_visit, ud);
    return false;
}

/* ---- the owners in scope, and their state ------------------------------ */

static void live_push(Os *os, Binding *b) {
    if (os->n_live == os->cap_live) {
        os->cap_live = os->cap_live ? os->cap_live * 2 : 64;
        os->live = (Binding **)realloc(os->live, os->cap_live * sizeof *os->live);
    }
    os->live[os->n_live++] = b;
}
static uint8_t *snap(Os *os) {
    uint8_t *s = (uint8_t *)malloc(os->n_live + 1);
    for (uint32_t i = 0; i < os->n_live; i++) s[i] = os->live[i]->osig_moved;
    return s;
}
static void restore(Os *os, const uint8_t *s, uint32_t n) {
    for (uint32_t i = 0; i < n && i < os->n_live; i++) os->live[i]->osig_moved = s[i];
}

/* ---- diagnostics ------------------------------------------------------ */

static void refuse(Os *os, Span sp, const char *why, const Binding *b, const Type *t) {
    os->refusals++;
    /* A refusal over a value of a type parameter, or inside the library, says
     * the function is not one this walk can summarise, not that the program
     * is wrong: the function becomes opaque (its callers assume nothing). */
    bool lib = os->cur && os->cur->fd->binding && os->cur->fd->binding->is_from_stdlib;
    if (os->cur && !os->cur->opaque && (lib || (t && t->kind == TY_TYVAR))) {
        os->cur->opaque = true;
        g_changed = true;
    }
    if (os->dry) return;
    if (os->cur && os->cur->opaque) return;
    os->n_refused++;
    diag_emit_with_code(DIAG_ERROR, sp, TUR_E0724_OWNER_NOT_PLACED,
                        "owner not placed: %s%s%s%s", why,
                        b && b->name ? " ('" : "", b && b->name ? b->name->name : "",
                        b && b->name ? "')" : "");
}

static void why_unfreed(Os *os, const char *why, const Binding *b, Span sp);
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
static Expr *mk_drop(Os *os, Binding *b, Span sp) {
    Elab *e = os->e;
    if (b->osig_captured) { os->n_leak_capture++; return NULL; }
    if (!osig_type_droppable(e, &b->type)) {
        os->n_leak_nodrop++;
        why_unfreed(os, "no-glue", b, sp);
        return NULL;
    }
    Binding *tmp = mk_local(e, "d", b->type, sp);
    scope_add(e->scope, tmp);
    Expr *call = osig_build_drop(e, tmp, sp);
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
    case EX_LET: untail(x->as.let_.body); break;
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
    } else {
        untail(x);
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
    const Binding *fb = x->as.call_.fn_binding;
    return fb && os->cur && fb->source_fn_def == os->cur->fd;
}
static bool tail_has_call(Os *os, const Expr *x) {
    if (!x) return false;
    switch (x->kind) {
    case EX_CALL: return is_self_tail(os, x);
    case EX_IF: return tail_has_call(os, x->as.if_.then_) || tail_has_call(os, x->as.if_.else_or_null);
    case EX_LET: return tail_has_call(os, x->as.let_.body);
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
static Expr *mk_drop(Os *os, Binding *b, Span sp);
/* The owners `bs` end after `*slot`'s value is computed: free them there.
 * Where the value is a tail call to this function that reads none of them,
 * they are freed BEFORE it (its arguments first), so the call stays a tail
 * call -- a loop written as recursion must not grow the stack. */
static void place_drops(Os *os, Expr **slot, Binding **bs, uint32_t n) {
    Elab *e = os->e;
    Expr *x = *slot;
    if (n == 0) return;
    if (x && x->type.kind == TY_NEVER) return;
    if (x && tail_has_call(os, x)) {
        switch (x->kind) {
        case EX_IF:
            if (x->as.if_.else_or_null) {
                place_drops(os, &x->as.if_.then_, bs, n);
                place_drops(os, &x->as.if_.else_or_null, bs, n);
                return;
            }
            break;
        case EX_LET: place_drops(os, &x->as.let_.body, bs, n); return;
        case EX_ASCRIBE: place_drops(os, &x->as.ascribe_.inner, bs, n); return;
        case EX_DO: {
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
            bool reads = false;
            for (uint32_t i = 0; i < n && !reads; i++) {
                ORef r = { bs[i], false };
                for (uint32_t a = 0; a < x->as.call_.n_args && !r.hit; a++) {
                    const Expr *arg = x->as.call_.args[a];
                    /* (a plain value is computed before the free) */
                    if (arg && (arg->type.kind == TY_FN || tracked(os, &arg->type)))
                        refs_visit(arg, &r);
                }
                reads = r.hit;
            }
            if (reads) break;
            uint32_t na = x->as.call_.n_args;
            Expr **items = (Expr **)malloc((n + 1) * sizeof(Expr *));
            uint32_t k = 0;
            for (uint32_t i = 0; i < n; i++) {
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
                for (uint32_t a = 0; a < na; a++) {
                    Expr *arg = x->as.call_.args[a];
                    Binding *ab = mk_local(e, "a", arg->type, arg->span);
                    ab->let_init = arg;
                    l->as.let_.bindings[a].binding = ab;
                    l->as.let_.bindings[a].init = arg;
                    x->as.call_.args[a] = mk_var(e, ab, arg->span);
                }
                l->as.let_.n = na;
                l->as.let_.body = body;
                body = l;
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
    run_after(os, slot, drops, k);
    free(drops);
}

/* ---- the walk --------------------------------------------------------- */

static OVal walk(Os *os, Expr **slot, SCtx ctx);

static void ret_note(Os *os, uint8_t k, uint32_t params) {
    if (os->ret == R_BOT) { os->ret = k; os->ret_params = params; return; }
    if (os->ret == R_MIXED) { os->ret_params |= params; return; }
    bool a_own = os->ret == R_OWNED, b_own = k == R_OWNED;
    if (a_own != b_own) { os->ret = R_MIXED; os->ret_params |= params; return; }
    if (a_own) return;
    if (k == R_VIEW) os->ret = R_VIEW;
    os->ret_params |= params;
}

/* Give a value up without saying to whom: it is never freed here. */
static void refuse(Os *os, Span sp, const char *why, const Binding *b, const Type *t);
/* The function needs to own parameter `p` (or a part of it): its summary
 * says so, and the next round walks it as an owner. */
static void consume_param(Os *os, Binding *p, Span sp, const Type *ty) {
    if (p->is_borrow || (os->cur && os->cur->is_closure)) {
        refuse(os, sp, "a borrowed parameter is kept", p, ty);
        return;
    }
    os->consumed |= 1u << (p->osig_param_idx - 1);
}
static Span g_give_span;
static bool user_fn(const Os *os) {
    return os->cur && !(os->cur->fd->binding && os->cur->fd->binding->is_from_stdlib) &&
           !diag_file_is_stdlib(os->cur->fd->body->span.file_id);
}
static void why_unfreed(Os *os, const char *why, const Binding *b, Span sp) {
    if (os->dry || !g_trace || !user_fn(os)) return;
    fprintf(stderr, "osig: unfreed %s '%s' line %u\n", why, b && b->name ? b->name->name : "?",
            (unsigned)sp.line);
}
static void give(Os *os, OVal v) {
    if (v.k != OM_VIEW || !v.root) return;
    if (v.root->osig_param_idx) { consume_param(os, v.root, g_give_span, NULL); return; }
    if (v.root->osig_role == ROLE_OWNER && !v.root->osig_captured)
        why_unfreed(os, "given", v.root, g_give_span);
    if (v.root->osig_role == ROLE_OWNER && !v.root->osig_captured) {
        v.root->osig_captured = true;
        if (!os->dry) os->n_leak_given++;
    }
}

/* Apply the context to the value a leaf produced at `slot`. */
static OVal finish(Os *os, Expr **slot, OVal v, SCtx ctx) {
    Span sp = (*slot)->span;
    const Type *ty = &(*slot)->type;
    if (v.k == OM_NONE || v.k == OM_BOT) return v;
    if (ctx == SX_USE || ctx == SX_ARG || ctx == SX_DISCARD) return v;
    if (ctx == SX_GIVE) { g_give_span = sp; give(os, v); return v; }
    if (v.k == OM_OWNED) {
        if (ctx == SX_RET) ret_note(os, R_OWNED, 0);
        return v;
    }
    /* A VIEW, where an owner is wanted. */
    Binding *r = v.root;
    if (v.whole && r && r->osig_role == ROLE_OWNER) {
        /* the whole of a local owner: it moves */
        if (r->osig_captured)
            refuse(os, sp, "a value a closure or an untyped call may still hold is moved", r, ty);
        r->osig_moved = MV_YES;
        if (ctx == SX_RET) ret_note(os, R_OWNED, 0);
        return OV_OWNED;
    }
    if (v.whole && v.temp) {
        /* the whole of a temporary: it is the value */
        if (ctx == SX_RET) ret_note(os, R_OWNED, 0);
        return OV_OWNED;
    }
    if (r && r->osig_param_idx) {
        uint32_t bit = 1u << (r->osig_param_idx - 1);
        if (ctx == SX_RET) {
            ret_note(os, v.whole ? R_PARAM : R_VIEW, bit);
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
        ret_note(os, R_VIEW, 0);
        return v;
    }
    refuse(os, sp, v.temp ? "a part of a temporary is kept"
                 : r ? "a part of a local is stored where an owner is needed"
                     : "a value nobody here owns is stored where an owner is needed", r, ty);
    return v;
}

/* An OWNED value at `slot` becomes a hidden owner: the slot now reads it.
 * The caller wraps the reader with temp_close. */
typedef struct { Binding *b; Expr *init; uint32_t live_at; } OTemp;

static OTemp temp_open(Os *os, Expr **slot) {
    OTemp t = { NULL, NULL, os->n_live };
    if (os->dry) {
        t.b = &g_dry_owner;
        g_dry_owner.osig_role = ROLE_OWNER;
        g_dry_owner.osig_moved = MV_NO;
        return t;
    }
    Elab *e = os->e;
    t.b = mk_local(e, "t", (*slot)->type, (*slot)->span);
    t.init = *slot;
    *slot = mk_var(e, t.b, t.init->span);
    t.b->osig_role = ROLE_OWNER;
    t.b->osig_moved = MV_NO;
    t.b->osig_captured = false;
    t.b->osig_param_idx = 0;
    live_push(os, t.b);
    os->n_temps++;
    return t;
}
static void temp_close(Os *os, Expr **reader, OTemp t) {
    if (os->dry || !t.b || t.b == &g_dry_owner) return;
    Elab *e = os->e;
    /* take it off the live list (it may not be the last) */
    for (uint32_t i = t.live_at; i < os->n_live; i++)
        if (os->live[i] == t.b) {
            memmove(&os->live[i], &os->live[i + 1], (os->n_live - i - 1) * sizeof *os->live);
            os->n_live--;
            break;
        }
    if (t.b->osig_moved == MV_NO && !os->dead) place_drops(os, reader, &t.b, 1);
    *reader = mk_let1(e, t.b, t.init, *reader, t.init->span);
}

static OVal walk_var(Os *os, Expr **slot, SCtx ctx) {
    Expr *x = *slot;
    Binding *b = x->as.var.binding;
    if (!b) return OV_NONE;
    if (b->is_global && b->source_fn_def && !b->body_is_inline_c && b->source_fn_def->body) {
        /* a named function used as a value */
        OsFn *f = fn_register(b->source_fn_def, false);
        if (f && !f->addr_taken) { f->addr_taken = true; g_changed = true; }
        return OV_NONE;
    }
    if (x->type.kind == TY_FN) {
        /* a function value kept or handed back: its parameter is retained */
        if (b->osig_param_idx && (ctx == SX_STORE || ctx == SX_RET || ctx == SX_GIVE))
            consume_param(os, b, x->span, NULL);
        return OV_NONE;
    }
    if (!tracked(os, &x->type)) return OV_NONE;
    OVal v = { OM_VIEW, NULL, false, NULL };
    if (b->osig_role == ROLE_OWNER) {
        if (b->osig_moved != MV_NO) refuse(os, x->span, "used after it was moved", b, &x->type);
        v.root = b;
        v.whole = true;
    } else if (b->osig_role == ROLE_VIEW) {
        Binding *r = b->osig_root;
        if (r && r->osig_role == ROLE_OWNER && r->osig_moved != MV_NO)
            refuse(os, x->span, "a view is used after its owner was moved", r, &x->type);
        if (b->osig_param_idx) { v.root = b; v.whole = true; }
        else { v.root = r; v.whole = b->osig_whole; }
    }
    return finish(os, slot, v, ctx);
}

/* The summary of a direct callee.  False: an indirect call (a function
 * value), which has the one signature a function type has. */
static bool callee_summary(const Expr *c, uint32_t *consumed, uint8_t *ret,
                           uint32_t *ret_params, bool *opaque) {
    const Binding *fb = c->as.call_.fn_binding;
    *consumed = 0; *ret = R_VIEW; *ret_params = 0; *opaque = false;
    if (c->as.call_.dict_arg) { *opaque = true; return true; }   /* a method: nothing is known */
    if (c->as.call_.fn_expr || !fb || !fb->is_global || fb->closure_fn_binding) return false;
    const char *nm = fn_name(fb);
    *consumed = fb->own_param_mask;
    if (leaf_is_free(nm)) *consumed |= 1u;
    if (leaf_is_take(nm) || leaf_is_fresh(nm)) { *ret = R_OWNED; return true; }
    if (leaf_is_read(nm)) { *ret = R_VIEW; *ret_params = 1u; return true; }
    if (leaf_is_pass(nm)) { *ret = R_PARAM; *ret_params = 1u; return true; }
    if (fn_has_body(fb)) {
        OsFn *f = fn_register(fb->source_fn_def, false);
        if (!f) return true;
        if (f->opaque) { *opaque = true; *consumed = 0; return true; }
        *consumed |= f->consumed;
        *ret = f->ret;
        *ret_params = f->ret_params;
        return true;
    }
    /* an inline-C or extern leaf with no table row: it makes nothing fresh,
     * keeps nothing beyond its `^own` parameters, and its value may view
     * any argument */
    *ret_params = ~0u;
    return true;
}

static OVal walk_call(Os *os, Expr **slot, SCtx ctx) {
    Expr *c = *slot;
    uint32_t n = c->as.call_.n_args;
    OTemp temps[16];
    uint32_t n_temps = 0;
    OVal pass = OV_NONE, viewed = OV_NONE;
    bool have_viewed = false;
    bool tr_res = tracked(os, &c->type);

    if (c->as.call_.fn_expr) (void)walk(os, &c->as.call_.fn_expr, SX_USE);

    if (c->as.call_.ctor) {
        for (uint32_t i = 0; i < n; i++) {
            Expr **as = &c->as.call_.args[i];
            if (!*as) continue;
            bool keep = tracked(os, &(*as)->type) || (*as)->type.kind == TY_FN;
            (void)walk(os, as, keep ? (tr_res ? SX_STORE : SX_GIVE) : SX_USE);
        }
        return tr_res ? finish(os, slot, OV_OWNED, ctx) : OV_NONE;
    }
    uint32_t consumed, ret_params;
    uint8_t ret;
    bool opaque;
    bool known = callee_summary(c, &consumed, &ret, &ret_params, &opaque);
    bool pass_one = known && ret == R_PARAM && ret_params && !(ret_params & (ret_params - 1));
    for (uint32_t i = 0; i < n; i++) {
        Expr **as = &c->as.call_.args[i];
        if (!*as) continue;
        uint32_t bit = i < 32 ? 1u << i : 0;
        bool takes = known && (consumed & bit);
        if ((*as)->type.kind == TY_FN) {
            (void)walk(os, as, opaque ? SX_GIVE : takes ? SX_STORE : SX_ARG);
            continue;
        }
        if (!tracked(os, &(*as)->type)) { (void)walk(os, as, SX_USE); continue; }
        if (opaque) { (void)walk(os, as, SX_GIVE); continue; }
        if (takes) { (void)walk(os, as, SX_STORE); continue; }
        if (pass_one && (ret_params & bit) && tr_res) {
            pass = walk(os, as, ctx == SX_DISCARD ? SX_USE : ctx);
            continue;
        }
        OVal v = walk(os, as, SX_ARG);
        bool views = known && tr_res && ret != R_OWNED && ret != R_BOT && (ret_params & bit);
        if (views && have_viewed) {
            /* the value may view a second argument: one this walk cannot
             * name, so that argument is never freed here */
            g_give_span = (*as)->span;
            give(os, v);
            continue;
        }
        bool is_viewed = views && !have_viewed;
        if (is_viewed && (v.k == OM_OWNED || (v.k == OM_VIEW && v.temp))) {
            /* the value views a fresh argument: whoever reads the value
             * binds the argument (it has to outlive the call) */
            have_viewed = true;
            viewed.k = OM_VIEW; viewed.root = NULL; viewed.whole = false;
            viewed.temp = v.k == OM_OWNED ? as : v.temp;
            continue;
        }
        if (v.k == OM_OWNED && n_temps < 16) {
            /* a fresh value the callee only reads: a hidden owner */
            OTemp t = temp_open(os, as);
            temps[n_temps++] = t;
            v.k = OM_VIEW; v.root = t.b; v.whole = true; v.temp = NULL;
        } else if (v.k == OM_VIEW && v.temp && n_temps < 16) {
            OTemp t = temp_open(os, v.temp);
            temps[n_temps++] = t;
            v.root = t.b; v.temp = NULL;
        }
        if (is_viewed) { have_viewed = true; viewed = v; }
    }
    OVal r = OV_NONE;
    if (tr_res) {
        if (!known) r = OV_OWNED;                 /* a function value's result */
        else if (opaque) r.k = OM_VIEW;
        else if (ret == R_BOT) r.k = OM_BOT;
        else if (ret == R_OWNED) r = OV_OWNED;
        else if (pass_one) r = pass;
        else if (ret == R_MIXED) r.k = OM_VIEW;
        else if (have_viewed) {
            r = viewed;
            r.k = OM_VIEW;
            r.whole = false;
        } else r.k = OM_VIEW;
    }
    if (!pass_one || !tr_res) r = finish(os, slot, r, ctx);
    /* The temporaries this call only read are freed after it -- unless its
     * value views one, which then has to outlive the call. */
    for (uint32_t i = n_temps; i-- > 0;) temp_close(os, slot, temps[i]);
    if (r.k == OM_VIEW && r.root == &g_dry_owner) r.root = NULL;
    return r;
}

/* A binding introduced inside the walk: its role, from the value it holds. */
static void bind_role(Os *os, Binding *b, OVal v) {
    b->osig_moved = MV_NO;
    b->osig_root = NULL;
    b->osig_whole = false;
    b->osig_param_idx = 0;
    b->osig_captured = false;
    if (!tracked(os, &b->type)) { b->osig_role = ROLE_NONE; return; }
    if (v.k == OM_OWNED) {
        b->osig_role = ROLE_OWNER;
        live_push(os, b);
    } else {
        b->osig_role = ROLE_VIEW;
        b->osig_root = v.k == OM_VIEW ? v.root : NULL;
        b->osig_whole = v.k == OM_VIEW && v.whole;
    }
}

/* The scope of live[from..] ends after `*bodyp`: free what it still owns. */
static void scope_end(Os *os, uint32_t from, Expr **bodyp, Span sp) {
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
    if (bv.whole && bv.root->osig_moved == MV_NO && !bv.root->osig_captured) {
        bv.root->osig_moved = MV_YES;
        return OV_OWNED;
    }
    refuse(os, sp, "the value of a scope views a local that ends with it", bv.root, ty);
    bv.root = NULL;
    bv.whole = false;
    return bv;
}

static OVal walk_let(Os *os, Expr **slot, SCtx ctx) {
    Expr *l = *slot;
    Elab *e = os->e;
    uint32_t live0 = os->n_live;
    LetBinding *extra = NULL;
    uint32_t n_extra = 0;
    uint32_t *extra_at = NULL;
    for (uint32_t i = 0; i < l->as.let_.n; i++) {
        LetBinding *lb = &l->as.let_.bindings[i];
        if (!lb->binding) continue;
        OVal v = OV_NONE;
        if (lb->init) {
            v = walk(os, &lb->init, SX_USE);
            if (v.k == OM_VIEW && v.temp) {
                /* a view of a temporary: the temporary is bound first */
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
                }
                v.temp = NULL;
            }
        }
        bind_role(os, lb->binding, v);
    }
    OVal bv = walk(os, &l->as.let_.body, ctx);
    bv = scope_value(os, live0, bv, l->span, &l->type);
    scope_end(os, live0, &l->as.let_.body, l->span);
    if (!os->dry && n_extra) {
        uint32_t total = l->as.let_.n + n_extra;
        LetBinding *nbs = (LetBinding *)arena_alloc(e->arena, total * sizeof *nbs);
        uint32_t w = 0;
        for (uint32_t i = 0; i < l->as.let_.n; i++) {
            for (uint32_t j = 0; j < n_extra; j++) if (extra_at[j] == i) nbs[w++] = extra[j];
            nbs[w++] = l->as.let_.bindings[i];
        }
        l->as.let_.bindings = nbs;
        l->as.let_.n = total;
    }
    free(extra);
    free(extra_at);
    return bv;
}

/* ---- joins ------------------------------------------------------------- */

typedef struct { Expr **slot; uint8_t *st; bool dead; OVal v; } OArm;

/* Every arm leaves each owner in one state: an arm that kept one another arm
 * moved frees it there. */
static void join_arms(Os *os, OArm *arms, uint32_t k, uint32_t n, Span sp) {
    uint32_t alive = 0;
    for (uint32_t a = 0; a < k; a++) if (!arms[a].dead) alive++;
    for (uint32_t i = 0; i < n && i < os->n_live && alive; i++) {
        Binding *b = os->live[i];
        bool any = false, all = true;
        for (uint32_t a = 0; a < k; a++) {
            if (arms[a].dead) continue;
            if (arms[a].st[i] != MV_NO) any = true; else all = false;
        }
        b->osig_moved = any ? MV_YES : MV_NO;
        if (!any || all) continue;
        for (uint32_t a = 0; a < k; a++) {
            if (arms[a].dead || arms[a].st[i] != MV_NO) continue;
            if (arms[a].v.k == OM_VIEW && arms[a].v.root == b) {
                refuse(os, sp, "one path moves a local another path's value still views", b, NULL);
                continue;
            }
            if (os->dry) continue;
            place_drops(os, arms[a].slot, &b, 1);
        }
    }
    os->dead = alive == 0;
}

/* Join two branch values that reach the same reader. */
static OVal join_val(Os *os, OVal a, OVal b, bool a_dead, bool b_dead, Span sp, const Type *ty) {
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
        if (a.root != b.root) {
            /* a view of one of two: neither is freed here */
            g_give_span = sp;
            give(os, a);
            give(os, b);
            a.root = NULL;
            a.whole = false;
        }
        a.whole = a.whole && b.whole;
        return a;
    }
    refuse(os, sp, "a value is owned on one path and borrowed on another", NULL, ty);
    OVal v = { OM_VIEW, NULL, false, NULL };
    return v;
}
/* In a consuming context each arm's leaf was finished on its own; the join
 * has nothing left to decide. */
static bool consuming(SCtx ctx) { return ctx == SX_STORE || ctx == SX_RET || ctx == SX_GIVE; }

static bool generic_visit(const Expr *c, void *ud);

static OVal walk_match(Os *os, Expr **slot, SCtx ctx) {
    Expr *x = *slot;
    OVal sv = walk(os, &x->as.match_.scrutinee, SX_USE);
    const Type *sty = &x->as.match_.scrutinee->type;
    bool str = tracked(os, sty);
    OTemp tmp = { NULL, NULL, 0 };
    bool have_tmp = false;
    /* A fresh scrutinee is owned by the match: a hidden owner. */
    if (str && (sv.k == OM_OWNED || (sv.k == OM_VIEW && sv.temp))) {
        Expr **ts = sv.k == OM_OWNED ? &x->as.match_.scrutinee : sv.temp;
        bool whole = sv.k == OM_OWNED;
        tmp = temp_open(os, ts);
        have_tmp = true;
        sv.k = OM_VIEW; sv.root = tmp.b; sv.whole = whole; sv.temp = NULL;
    }
    /* Its payload can be taken out arm by arm when the sum has no box. */
    bool take = have_tmp && sv.whole && sty->kind != TY_TYVAR && osig_type_unboxed_sum(os->e, sty);
    uint32_t n = os->n_live;
    uint32_t k = x->as.match_.n_arms;
    uint8_t *before = snap(os);
    bool dead0 = os->dead;
    OArm *arms = (OArm *)calloc(k + 1, sizeof *arms);
    OVal r = OV_NONE;
    bool have = false, all_dead = true;
    for (uint32_t i = 0; i < k; i++) {
        MatchArm *arm = &x->as.match_.arms[i];
        restore(os, before, n);
        os->dead = dead0;
        uint32_t live_arm = os->n_live;
        bool took = false;
        for (uint32_t j = 0; j < arm->pattern.n_bindings; j++) {
            Binding *pb = arm->pattern.bindings[j];
            if (!pb) continue;
            OVal pv = { OM_VIEW, sv.k == OM_VIEW ? sv.root : NULL, false, NULL };
            if (take && tracked(os, &pb->type)) { pv = OV_OWNED; took = true; }
            bind_role(os, pb, pv);
        }
        if (arm->pattern.var_binding) {
            OVal pv = sv;
            pv.temp = NULL;
            if (pv.k != OM_VIEW) pv = OV_NONE;
            bind_role(os, arm->pattern.var_binding, pv);
        }
        /* this arm's binders own the payload: the scrutinee is spent */
        if (took && tmp.b) tmp.b->osig_moved = MV_YES;
        if (arm->guard) (void)walk(os, &arm->guard, SX_USE);
        OVal a = walk(os, &arm->body, ctx);
        a = scope_value(os, live_arm, a, x->span, &x->type);
        scope_end(os, live_arm, &arm->body, x->span);
        arms[i].slot = &arm->body;
        arms[i].st = snap(os);
        arms[i].dead = os->dead;
        arms[i].v = a;
        if (!os->dead) {
            if (!have) { r = a; have = true; }
            else if (!consuming(ctx)) r = join_val(os, r, a, false, false, x->span, &x->type);
            else if (r.k != OM_OWNED) r = a;
            all_dead = false;
        }
    }
    join_arms(os, arms, k, n, x->span);
    for (uint32_t i = 0; i < k; i++) free(arms[i].st);
    free(arms);
    free(before);
    if (k == 0) os->dead = dead0;
    if (all_dead && k) r.k = OM_BOT;
    if (have_tmp) {
        if (r.k == OM_VIEW && r.root == tmp.b && tmp.b != &g_dry_owner) {
            refuse(os, x->span, "the value of a `match` views its temporary scrutinee", NULL, &x->type);
            r.root = NULL;
        }
        if (r.k == OM_VIEW && r.root == &g_dry_owner) r.root = NULL;
        temp_close(os, slot, tmp);
    }
    return r;
}

static OVal walk(Os *os, Expr **slot, SCtx ctx) {
    Expr *x = *slot;
    if (!x) return OV_NONE;
    switch (x->kind) {
    case EX_VAR:  return walk_var(os, slot, ctx);
    case EX_CALL: return walk_call(os, slot, ctx);
    case EX_LET:  return walk_let(os, slot, ctx);
    case EX_MATCH: return walk_match(os, slot, ctx);
    case EX_ASCRIBE:
        /* (an ascription that erases the type hands the value to nobody) */
        return walk(os, &x->as.ascribe_.inner,
                    tracked(os, &x->type) || !tracked(os, &x->as.ascribe_.inner->type) ? ctx : SX_GIVE);
    case EX_BYVAL_CLONE: return walk(os, &x->as.byval_clone_.expr, ctx);
    case EX_DO: {
        OVal v = OV_NONE;
        uint32_t last = x->as.do_.n;
        while (last > 0 && x->as.do_.items[last - 1] &&
               x->as.do_.items[last - 1]->kind == EX_DEFER) last--;
        for (uint32_t i = 0; i < x->as.do_.n; i++) {
            Expr **is = &x->as.do_.items[i];
            if (!*is) continue;
            if (i + 1 == last) { v = walk(os, is, ctx); continue; }
            OVal d = walk(os, is, SX_DISCARD);
            /* a fresh value nobody keeps: bound, and freed at once */
            if (d.k == OM_OWNED && tracked(os, &(*is)->type)) {
                OTemp t = temp_open(os, is);
                temp_close(os, is, t);
            } else if (d.k == OM_VIEW && d.temp) {
                OTemp t = temp_open(os, d.temp);
                temp_close(os, is, t);
            }
        }
        return v;
    }
    case EX_IF: {
        (void)walk(os, &x->as.if_.cond, SX_USE);
        uint32_t n = os->n_live;
        uint8_t *before = snap(os);
        bool dead0 = os->dead;
        OArm arms[2];
        OVal a = walk(os, &x->as.if_.then_, ctx);
        arms[0].slot = &x->as.if_.then_;
        arms[0].st = snap(os);
        arms[0].dead = os->dead;
        arms[0].v = a;
        restore(os, before, n);
        os->dead = dead0;
        OVal b = OV_NONE;
        bool has_else = x->as.if_.else_or_null != NULL;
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
        if (td && ed) { OVal bot = { OM_BOT, NULL, false, NULL }; return bot; }
        if (consuming(ctx)) return td ? b : ed ? a : (a.k == OM_OWNED ? a : b);
        return join_val(os, a, b, td, ed, x->span, &x->type);
    }
    case EX_WHILE: {
        /* once dry: a move of an outer owner in one turn is a use after a
         * move in the next */
        uint32_t n = os->n_live;
        uint8_t *before = snap(os);
        bool dry0 = os->dry, dead0 = os->dead;
        uint32_t ref0 = os->refusals;
        os->dry = true;
        (void)walk(os, &x->as.while_.cond, SX_USE);
        (void)walk(os, &x->as.while_.body, SX_DISCARD);
        os->dry = dry0;
        os->refusals = ref0;
        for (uint32_t i = 0; i < n; i++)
            if (os->live[i]->osig_moved != before[i]) {
                refuse(os, x->span, before[i] == MV_NO ? "a local is moved inside a loop"
                                                       : "a moved local is assigned inside a loop",
                       os->live[i], NULL);
            }
        restore(os, before, n);
        os->dead = dead0;
        (void)walk(os, &x->as.while_.cond, SX_USE);
        OVal bd = walk(os, &x->as.while_.body, SX_DISCARD);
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
        if (!tracked(os, &t->type)) { (void)walk(os, &x->as.set_.value, SX_USE); return OV_NONE; }
        if (t->osig_role == ROLE_OWNER) {
            (void)walk(os, &x->as.set_.value, SX_STORE);
            if (t->osig_moved == MV_NO && !os->dry) {
                /* it still holds a value: that one is freed first */
                Elab *e = os->e;
                Expr *d = mk_drop(os, t, x->span);
                if (d) {
                    Expr *val = x->as.set_.value;
                    Binding *nv = mk_local(e, "n", val->type, x->span);
                    x->as.set_.value = mk_var(e, nv, x->span);
                    Expr *items[2] = { d, x };
                    *slot = mk_let1(e, nv, val, mk_do(e, items, 2, x->type, x->span), x->span);
                }
            }
            t->osig_moved = MV_NO;
            return OV_NONE;
        }
        if (t->osig_role == ROLE_VIEW && !t->osig_param_idx) {
            OVal v = walk(os, &x->as.set_.value, SX_USE);
            if (v.k == OM_OWNED)
                refuse(os, x->span, "an owned value is assigned to a local that views another", t, &t->type);
            else if (v.k == OM_VIEW && v.root != t->osig_root) {
                OVal old = { OM_VIEW, t->osig_root, false, NULL };
                g_give_span = x->span;
                give(os, old);
                give(os, v);
                t->osig_root = NULL;
                t->osig_whole = false;
            }
            return OV_NONE;
        }
        /* a global, a captured variable, a parameter: it keeps the value,
         * and what it held is not freed */
        (void)walk(os, &x->as.set_.value, t->is_global ? SX_STORE : SX_GIVE);
        return OV_NONE;
    }
    case EX_GET_FIELD: {
        OVal s = walk(os, &x->as.get_field_.struct_expr, SX_USE);
        bool str = tracked(os, &x->as.get_field_.struct_expr->type);
        if (!tracked(os, &x->type)) {
            /* a plain field of a fresh struct: the struct is freed after */
            if (s.k == OM_OWNED && str) {
                OTemp t = temp_open(os, &x->as.get_field_.struct_expr);
                temp_close(os, slot, t);
            }
            return OV_NONE;
        }
        OVal v = { OM_VIEW, s.k == OM_VIEW ? s.root : NULL, false, s.k == OM_VIEW ? s.temp : NULL };
        if (s.k == OM_OWNED) v.temp = &x->as.get_field_.struct_expr;
        return finish(os, slot, v, ctx);
    }
    case EX_SET_FIELD: {
        (void)walk(os, &x->as.set_field_.receiver, SX_USE);
        if (x->as.set_field_.value) {
            const Type *vt = &x->as.set_field_.value->type;
            (void)walk(os, &x->as.set_field_.value,
                       (tracked(os, vt) || vt->kind == TY_FN) ? SX_STORE : SX_USE);
        }
        return OV_NONE;
    }
    case EX_MAKE_STRUCT: {
        bool tr = tracked(os, &x->type);
        for (uint32_t i = 0; i < x->as.make_struct_.n_fields; i++) {
            Expr **fs = &x->as.make_struct_.field_values[i];
            if (!*fs) continue;
            bool keep = tracked(os, &(*fs)->type) || (*fs)->type.kind == TY_FN;
            (void)walk(os, fs, keep ? (tr ? SX_STORE : SX_GIVE) : SX_USE);
        }
        return tr ? finish(os, slot, OV_OWNED, ctx) : OV_NONE;
    }
    case EX_CLOSURE: {
        struct Closure *cl = x->as.closure_.closure;
        /* A closure handed to a callee that only calls it borrows what it
         * captures.  Any other closure may outlive the scope: what it
         * captures is never freed here. */
        for (uint32_t i = 0; cl && ctx != SX_ARG && i < cl->n_captures; i++) {
            Binding *b = cl->captures[i];
            if (!b) continue;
            if (b->osig_role == ROLE_VIEW && !b->osig_param_idx) b = b->osig_root;
            if (!b || (b->osig_role != ROLE_OWNER && !b->osig_param_idx)) continue;
            if (b->osig_param_idx && b->type.kind != TY_FN && !tracked(os, &b->type)) continue;
            /* (a captured parameter: the closure keeps it, so the function
             * consumes it) */
            OVal cv = { OM_VIEW, b, true, NULL };
            g_give_span = x->span;
            give(os, cv);
        }
        if (cl && cl->fn) fn_register(cl->fn, true);
        return OV_NONE;
    }
    case EX_FN_DEF:
    case EX_FN:
        if (x->as.fn_.fn) fn_register(x->as.fn_.fn, x->as.fn_.fn->closure != NULL);
        return OV_NONE;
    case EX_DEFER:
        if (!x->as.defer_.is_drop_glue) {
            os->gen_ctx = SX_USE;
            os->gen_give = true;
            generic_visit(x->as.defer_.body, os);
        }
        return OV_NONE;
    case EX_PERFORM: case EX_SHIFT: case EX_SHIFT0: case EX_CALLCC: case EX_YIELD:
    case EX_CLONEABLE_SHIFT: case EX_SERIAL_SHIFT: {
        /* What follows may run more than once (a handler that resumes
         * twice) or never: nothing live here is freed by this function. */
        for (uint32_t i = 0; i < os->n_live; i++)
            if (os->live[i]->osig_moved == MV_NO && !os->live[i]->osig_captured) {
                why_unfreed(os, "live-across-perform", os->live[i], x->span);
                os->live[i]->osig_captured = true;
                if (!os->dry) os->n_leak_given++;
            }
        SCtx saved = os->gen_ctx;
        bool sg = os->gen_give;
        os->gen_ctx = SX_USE;
        os->gen_give = true;
        cps_visit_children(x, generic_visit, os);
        os->gen_ctx = saved;
        os->gen_give = sg;
        if (!tracked(os, &x->type)) return OV_NONE;
        OVal v = { OM_VIEW, NULL, false, NULL };
        return finish(os, slot, v, ctx);
    }
    case EX_INLINE_C:
    case EX_NIL_LIT: case EX_BOOL_LIT: case EX_INT_LIT: case EX_FLOAT_LIT: case EX_CSTR_LIT:
        return OV_NONE;
    default: {
        /* Any other form: its operands are read; a tracked value it yields
         * is a view of nobody (never freed here, never movable). */
        SCtx saved = os->gen_ctx;
        bool wrapper = x->kind == EX_FN_TO_FAT || x->kind == EX_POLY_WRAP ||
                       x->kind == EX_POLY_TO_FAT || x->kind == EX_CAST;
        /* a form that only reads its operands; any other may keep them */
        bool reads = x->kind == EX_BUILTIN || x->kind == EX_PANIC || x->kind == EX_PANIC_WITH ||
                     x->kind == EX_DEREF || wrapper;
        bool sg = os->gen_give;
        os->gen_ctx = (wrapper && ctx == SX_ARG) ? SX_ARG : SX_USE;
        os->gen_give = !reads;
        cps_visit_children(x, generic_visit, os);
        os->gen_ctx = saved;
        os->gen_give = sg;
        if (!tracked(os, &x->type)) return OV_NONE;
        OVal v = { OM_VIEW, NULL, false, NULL };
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
    uint8_t *before = snap(os);
    bool gg = os->gen_give;
    os->dry = true;
    OVal v = walk(os, &copy, gc);
    os->dry = dry0;
    os->gen_ctx = gc;
    os->gen_give = gg;
    if (gg && c->kind != EX_CLOSURE) { g_give_span = c->span; give(os, v); }
    bool moved = false;
    for (uint32_t i = 0; i < n && i < os->n_live; i++)
        if (os->live[i]->osig_moved != before[i]) moved = true;
    restore(os, before, n);
    free(before);
    if (moved || os->refusals != ref0) {
        os->refusals = ref0;
        refuse(os, c->span, moved ? "an owner is moved inside a form this spike does not rewrite"
                                  : "ownership cannot be placed inside a form this spike does not rewrite",
               NULL, NULL);
    }
    return false;
}

/* ---- one function ----------------------------------------------------- */

static void analyze_fn(Os *os, OsFn *f, bool apply) {
    FnDef *fd = f->fd;
    Binding *fb = fd->binding;
    if (!fd->body || fd->body->kind == EX_INLINE_C || (fb && fb->body_is_inline_c)) return;
    if (apply && f->opaque) return;
    os->cur = f;
    os->dry = !apply;
    os->dead = false;
    os->ret = R_BOT;
    os->ret_params = 0;
    os->consumed = f->is_closure ? 0 : f->consumed;
    os->refusals = 0;
    os->n_live = 0;
    os->gen_ctx = SX_USE;
    os->gen_give = false;
    /* captures are views of nobody here */
    if (fd->closure)
        for (uint32_t i = 0; i < fd->closure->n_captures; i++) {
            Binding *c = fd->closure->captures[i];
            if (c) { c->osig_role = ROLE_NONE; c->osig_root = NULL; c->osig_param_idx = 0; }
        }
    for (uint32_t i = 0; i < fd->n_params; i++) {
        Binding *p = fd->params[i];
        if (!p) continue;
        p->osig_moved = MV_NO;
        p->osig_root = NULL;
        p->osig_whole = false;
        p->osig_captured = false;
        p->osig_param_idx = 0;
        p->osig_role = ROLE_NONE;
        if (i >= 32) continue;
        if (p->type.kind == TY_FN) { p->osig_param_idx = i + 1; continue; }
        if (!tracked(os, &p->type)) continue;
        if (os->consumed & (1u << i)) {
            p->osig_role = ROLE_OWNER;
            live_push(os, p);
        } else {
            p->osig_role = ROLE_VIEW;
            p->osig_param_idx = i + 1;
        }
    }
    /* (FnDef.return_type can be a bare kind; the body's type is whole) */
    bool tr_ret = tracked(os, &fd->return_type) || tracked(os, &fd->body->type);
    OVal bv = walk(os, &fd->body, tr_ret ? SX_RET : SX_DISCARD);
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
    if (apply) return;
    uint8_t ret = tr_ret ? os->ret : R_BOT;
    uint32_t rp = tr_ret ? os->ret_params : 0;
    uint32_t cons = f->is_closure ? 0 : os->consumed;
    /* Owned on one path and a part of a parameter on another: the function
     * needs to own that parameter.  (The value is recomputed from scratch:
     * `consumed` only grows, so this happens at most once per parameter.) */
    if (tr_ret && ret == R_MIXED && !f->is_closure) {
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

void elab_ownsig_program(Elab *e, Expr **items, uint32_t n_items) {
    experiment_warn_if_used("owned-sig");
    g_trace = getenv("TUR_OSIG_TRACE") != NULL;
    g_n_fns = 0;
    for (uint32_t i = 0; i < n_items; i++) scan_visit(items[i], NULL);
    Os os;
    memset(&os, 0, sizeof os);
    os.e = e;
    uint32_t rounds = 0;
    do {
        g_changed = false;
        for (uint32_t i = 0; i < g_n_fns; i++) analyze_fn(&os, g_fns[i], false);
        rounds++;
    } while (g_changed && rounds < 40);
    uint32_t n_opaque = 0;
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
            if (f->consumed || view_ret) {
                os.cur = f;
                os.dry = false;
                refuse(&os, f->fd->body->span,
                       f->consumed ? "a function that consumes a parameter is used as a value"
                                   : "a function whose value is a view is used as a value",
                       fb, NULL);
                continue;
            }
        }
        analyze_fn(&os, f, true);
        if (g_trace && fb && fb->name && !fb->is_from_stdlib)
            fprintf(stderr, "osig: %-28s ret=%u params=%x consumed=%x rk=%d rtr=%d bk=%d btr=%d\n", fb->name->name,
                    f->ret, f->ret_params, f->consumed, (int)f->fd->return_type.kind,
                    (int)tracked(&os, &f->fd->return_type), (int)f->fd->body->type.kind,
                    (int)tracked(&os, &f->fd->body->type));
    }
    if (g_trace)
        fprintf(stderr, "osig: fns=%u rounds=%u opaque=%u drops=%u temps=%u refused=%u "
                        "unfreed: captured=%u no-glue=%u given=%u\n",
                g_n_fns, rounds, n_opaque, os.n_drops, os.n_temps, os.n_refused,
                os.n_leak_capture, os.n_leak_nodrop, os.n_leak_given);
    for (uint32_t i = 0; i < g_n_fns; i++) free(g_fns[i]);
    g_n_fns = 0;
    free(os.live);
}
