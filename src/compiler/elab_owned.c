/* elab_owned.c -- containers that own their elements (owned-containers-plan).
 *
 * Behind `--enable=owned-containers` (g_opt_owned_containers).  Without the
 * flag nothing in this file runs and nothing changes.
 *
 * PHASE P1 (this file, today): a `let` that binds a FRESH `(Vec A)` whose
 * elements own nothing drops it at scope exit, when a walk proves the handle
 * does not leave the `let`.  It rejects nothing and leaks on doubt: every
 * answer this walk is unsure of is "the handle may leave", which keeps
 * today's behaviour (no free).
 *
 * The three questions, and where each is answered:
 *
 *   1. Is the element type one that owns nothing?   owned_vec_elem_owns_nothing
 *      A scalar, a `cstr`, or a plain by-value struct of those.  For such an
 *      element `vec-free` already releases everything the container holds (the
 *      buffer, and the per-element box of a by-value struct), and a read out of
 *      it is a copy that shares nothing with what the free releases.  A
 *      closure, an `rc`, a container, a recursive spine or a `:heap` node is an
 *      OWNING element and waits for P2's moves.
 *
 *   2. Is the initialiser fresh -- a container nobody else holds?
 *      owned_vec_init_is_fresh.  `vec-new` and `vec-empty-like__` (what
 *      `vec-of` expands to) are; a block (`let` / `do` / `if`) is when the
 *      value it yields is; a call is when its callee was inferred to return a
 *      fresh one (owned_vec_returns_fresh, below).
 *
 *   3. Does the handle stay in the `let`?   ov_ok
 *      Every mention of the local (or of a local bound to it) is a position
 *      that does not keep the word: an argument to a callee whose trusted
 *      `#reads` / `#writes` frame names that parameter (the stdlib vec
 *      operations, which are inline C), or to a Turmeric callee whose body was
 *      inferred not to keep it (owned_vec_nonretain_mask).  The value of a
 *      sub-expression may be the handle only where that value is discarded.
 *      Anything else -- returned, stored, captured, aliased into a field, put
 *      in another container, handed to an unknown callee -- is "may leave".
 *      An explicit `vec-free` of the local leaves the drop to the program.
 *
 * The drop is the scope-exit drop glue every other owned local uses: a
 * `(defer (vec-free-o v ...))` appended to the let's body (is_drop_glue), so a
 * `return` out of the body runs it too (emit_frame_run_pending_drops).
 */
#include "elab_internal.h"
#include "diag.h"
#include "globals.h"
#include "cps.h"          /* cps_visit_children */
#include "runtime/experiments.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------- *
 * Types
 * ------------------------------------------------------------------------- */

/* The stdlib `Vec` (stdlib/vec.tur): a `:heap` struct `Vec [A]` with three
 * fields.  `*elem` (optional) receives A. */
static bool ov_type_is_vec(const Type *t, Type *elem) {
    if (!t) return false;
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    if (!type_extract_adt_app(t, &def, args, &n) || !def || !def->name) return false;
    if (!def->is_heap || strcmp(def->name, "Vec") != 0 || n != 1) return false;
    if (elem) *elem = args[0];
    return true;
}

bool owned_vec_type(const Type *t) {
    return ov_type_is_vec(t, NULL);
}

static bool ov_scalar_kind(TypeKind k) {
    switch (k) {
        case TY_NIL: case TY_BOOL: case TY_INT: case TY_FLOAT:
        case TY_INT8: case TY_INT16: case TY_INT32: case TY_INT64:
        case TY_UINT8: case TY_UINT16: case TY_UINT32: case TY_UINT64:
        case TY_FLOAT32: case TY_FLOAT64: case TY_CSTR:
            return true;
        default:
            return false;
    }
}

/* Does a value of `t` own nothing a copy of it would share?  Conservative:
 * an unrecognised type owns something. */
static bool ov_owns_nothing(Type t, int depth) {
    if (depth > 8) return false;
    if (ov_scalar_kind(t.kind)) return true;
    if (t.kind != TY_ADT || !t.as.adt_.def) return false;
    const AdtDef *def = t.as.adt_.def;
    /* A `:heap` node is shared memory; an opaque handle hides what it owns;
     * a sum's arms are boxes of their own. */
    if (def->is_heap || def->is_opaque || def->n_ctors != 1 || !def->ctors[0])
        return false;
    const CtorDef *c = def->ctors[0];
    for (uint32_t i = 0; i < c->n_fields; i++) {
        const CtorField *f = &c->fields[i];
        if (f->full_type) {
            if (!ov_owns_nothing(*f->full_type, depth + 1)) return false;
        } else if (!ov_scalar_kind(f->kind)) {
            return false;
        }
    }
    return true;
}

bool owned_vec_elem_owns_nothing(const Type *vec_type) {
    Type a;
    if (!ov_type_is_vec(vec_type, &a)) return false;
    return ov_owns_nothing(a, 0);
}

/* ------------------------------------------------------------------------- *
 * The walk: does the handle stay?
 * ------------------------------------------------------------------------- */

#define OV_MAX_ALIAS 32

typedef struct {
    const Binding *v;
    const Binding *alias[OV_MAX_ALIAS];
    uint32_t       n_alias;
    bool           overflow;
    bool           saw_free;   /* an explicit vec-free of the handle */
} OvWalk;

static bool ov_is_v(const OvWalk *w, const Binding *b) {
    if (!b) return false;
    if (b == w->v) return true;
    for (uint32_t i = 0; i < w->n_alias; i++)
        if (w->alias[i] == b) return true;
    return false;
}

static const Expr *ov_peel(const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    return x;
}

static bool ov_is_v_var(const OvWalk *w, const Expr *x) {
    x = ov_peel(x);
    return x && x->kind == EX_VAR && ov_is_v(w, x->as.var.binding);
}

static const char *ov_fn_name(const Binding *fb) {
    return (fb && fb->name) ? fb->name->name : NULL;
}

/* Does the static callee `fb` keep nothing of argument `i`?  An inline-C
 * body is taken at its frame's word (`#reads` / `#writes` name the
 * parameter); a Turmeric body at its inferred mask.  `vec-free-o` frees what
 * it is handed and is the caller's explicit drop, never a lend. */
static bool ov_callee_lends(const Binding *fb, uint32_t i) {
    if (!fb || i >= 32) return false;
    const char *nm = ov_fn_name(fb);
    if (nm && strcmp(nm, "vec-free-o") == 0) return false;
    if (fb->body_is_inline_c) {
        if (i < 64 && (fb->reads_params_mask & ((uint64_t)1 << i))) return true;
        if (fb->writes_declared && (fb->writes_param_mask & (1u << i))) return true;
        return false;
    }
    return (fb->owned_vec_nonretain_mask & (1u << i)) != 0;
}

static bool ov_ok(OvWalk *w, const Expr *x, bool value_free);

typedef struct { OvWalk *w; bool ok; } OvVisit;
static bool ov_visit_strict(const Expr *c, void *ud) {
    OvVisit *u = (OvVisit *)ud;
    if (!ov_ok(u->w, c, /*value_free=*/false)) { u->ok = false; return true; }
    return false;
}

/* Does any node under `x` name the handle?  (A capture counts.) */
typedef struct { const OvWalk *w; bool found; } OvMention;
static bool ov_mention_visit(const Expr *c, void *ud);
static bool ov_mentions(const OvWalk *w, const Expr *x) {
    if (!x) return false;
    switch (x->kind) {
        case EX_VAR: return ov_is_v(w, x->as.var.binding);
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            if (!c) return true;
            for (uint32_t i = 0; i < c->n_captures; i++)
                if (ov_is_v(w, c->captures[i])) return true;
            return false;
        }
        case EX_INLINE_C: return true;
        case EX_FN: case EX_FN_DEF: return false;
        default: break;
    }
    OvMention u = { w, false };
    cps_visit_children(x, ov_mention_visit, &u);
    return u.found;
}
static bool ov_mention_visit(const Expr *c, void *ud) {
    OvMention *u = (OvMention *)ud;
    if (ov_mentions(u->w, c)) { u->found = true; return true; }
    return false;
}

/* `value_free`: this expression's VALUE is discarded (or read by something
 * that keeps nothing), so it may BE the handle.  False: the value is bound,
 * returned, stored or passed on, so it must not be. */
static bool ov_ok(OvWalk *w, const Expr *x, bool value_free) {
    if (!x) return true;
    switch (x->kind) {
        case EX_VAR:
            return !ov_is_v(w, x->as.var.binding) || value_free;
        case EX_ASCRIBE:
            return ov_ok(w, x->as.ascribe_.inner, value_free);
        case EX_INT_LIT: case EX_FLOAT_LIT: case EX_CSTR_LIT:
        case EX_FN: case EX_FN_DEF:
            return true;
        case EX_INLINE_C:
            /* A C body names locals by text; nothing can tell what it keeps. */
            return false;
        case EX_CLOSURE: {
            /* P1 is conservative: a lambda that captures the handle may be
             * called after the scope ends. */
            const struct Closure *c = x->as.closure_.closure;
            if (!c) return false;
            for (uint32_t i = 0; i < c->n_captures; i++)
                if (ov_is_v(w, c->captures[i])) return false;
            return true;
        }
        case EX_DO:
            for (uint32_t i = 0; i < x->as.do_.n; i++) {
                bool last = (i + 1 == x->as.do_.n);
                if (!ov_ok(w, x->as.do_.items[i], last ? value_free : true))
                    return false;
            }
            return true;
        case EX_LET:
        case EX_LETREC: {
            uint32_t saved = w->n_alias;
            bool ok = true;
            for (uint32_t i = 0; ok && i < x->as.let_.n; i++) {
                const Expr *init = x->as.let_.bindings[i].init;
                const Binding *lb = x->as.let_.bindings[i].binding;
                if (x->kind == EX_LET && lb && ov_is_v_var(w, init)) {
                    /* A local bound to the handle is the handle: follow it. */
                    if (w->n_alias == OV_MAX_ALIAS) { w->overflow = true; ok = false; break; }
                    w->alias[w->n_alias++] = lb;
                    continue;
                }
                if (!ov_ok(w, init, /*value_free=*/false)) ok = false;
            }
            if (ok) ok = ov_ok(w, x->as.let_.body, value_free);
            w->n_alias = saved;
            return ok;
        }
        case EX_IF:
            return ov_ok(w, x->as.if_.cond, true) &&
                   ov_ok(w, x->as.if_.then_, value_free) &&
                   ov_ok(w, x->as.if_.else_or_null, value_free);
        case EX_MATCH: {
            /* Destructuring the handle hands out its fields (the data
             * pointer): strict. */
            if (!ov_ok(w, x->as.match_.scrutinee, false)) return false;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (!ov_ok(w, x->as.match_.arms[i].guard, true) ||
                    !ov_ok(w, x->as.match_.arms[i].body, value_free))
                    return false;
            return true;
        }
        case EX_WHILE:
            return ov_ok(w, x->as.while_.cond, true) &&
                   ov_ok(w, x->as.while_.body, true);
        case EX_SET:
            /* Reassigning the handle: the container the scope frees would no
             * longer be the one it built. */
            if (ov_is_v(w, x->as.set_.target)) return false;
            return ov_ok(w, x->as.set_.value, false);
        case EX_RETURN:
            return ov_ok(w, x->as.return_.value, false);
        case EX_DEFER:
            /* A user defer runs at scope exit, AFTER the drop appended below
             * (defers run last-in first-out). */
            if (x->as.defer_.is_drop_glue) return ov_ok(w, x->as.defer_.body, true);
            return !ov_mentions(w, x->as.defer_.body);
        case EX_CALL: {
            if (x->as.call_.fn_expr) {
                /* An indirect callee may keep anything it is handed. */
                if (!ov_ok(w, x->as.call_.fn_expr, false)) return false;
                for (uint32_t i = 0; i < x->as.call_.n_args; i++)
                    if (!ov_ok(w, x->as.call_.args[i], false)) return false;
                return ov_ok(w, x->as.call_.dict_arg, false);
            }
            const Binding *fb = x->as.call_.fn_binding;
            bool fb_static = fb && fb->is_global && call_dispatch_is_static(x) &&
                             !x->as.call_.ctor;
            const char *nm = ov_fn_name(fb);
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                if (ov_is_v_var(w, a)) {
                    if (fb_static && i == 0 && nm && strcmp(nm, "vec-free-o") == 0) {
                        w->saw_free = true;
                        continue;
                    }
                    if (!fb_static || !ov_callee_lends(fb, i)) return false;
                    /* A callee that keeps nothing may still hand the handle
                     * back as its result -- only a result of the container's
                     * own type can be it. */
                    if (!value_free && ov_type_is_vec(&x->type, NULL)) return false;
                    continue;
                }
                if (!ov_ok(w, a, false)) return false;
            }
            return ov_ok(w, x->as.call_.dict_arg, false);
        }
        default: {
            /* Everything else: the handle may not be any operand's value. */
            OvVisit u = { w, true };
            cps_visit_children(x, ov_visit_strict, &u);
            return u.ok;
        }
    }
}

/* Does `scope` (the inits after the binding, then the body) keep `v` in the
 * let?  `body_value_free`: the let's own value may be the handle (the caller
 * asks this for "the let yields its local").  Sets *saw_free. */
static bool ov_scope_ok(const Binding *v, const Expr *const *later, uint32_t n_later,
                        const Expr *body, bool body_value_free, bool *saw_free) {
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    for (uint32_t i = 0; i < n_later; i++)
        if (!ov_ok(&w, later[i], false)) return false;
    if (!ov_ok(&w, body, body_value_free)) return false;
    if (w.overflow) return false;
    if (saw_free) *saw_free = w.saw_free;
    return true;
}

/* ------------------------------------------------------------------------- *
 * Freshness
 * ------------------------------------------------------------------------- */

static bool ov_fresh(const Expr *x, int depth);

/* The items of a `do` before the scope-exit drop glue a let appends. */
static uint32_t ov_do_value_items(const Expr *d) {
    uint32_t k = d->as.do_.n;
    while (k > 0 && d->as.do_.items[k - 1] &&
           d->as.do_.items[k - 1]->kind == EX_DEFER &&
           d->as.do_.items[k - 1]->as.defer_.is_drop_glue)
        k--;
    return k;
}

/* Does the let `x` yield a fresh container: a local of its own, initialised
 * fresh, that it keeps nowhere else? */
static bool ov_let_yields_fresh(const Expr *x, int depth) {
    const Expr *body = x->as.let_.body;
    const Expr *tail = ov_peel(body);
    while (tail && tail->kind == EX_DO && tail->as.do_.n > 0) {
        uint32_t n = ov_do_value_items(tail);
        if (n == 0) break;
        tail = ov_peel(tail->as.do_.items[n - 1]);
    }
    if (tail && tail->kind == EX_VAR) {
        for (uint32_t i = 0; i < x->as.let_.n; i++) {
            const Binding *lb = x->as.let_.bindings[i].binding;
            if (lb != tail->as.var.binding) continue;
            if (!ov_fresh(x->as.let_.bindings[i].init, depth + 1)) return false;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t j = i + 1; j < x->as.let_.n; j++) {
                if (nl == 64) return false;
                later[nl++] = x->as.let_.bindings[j].init;
            }
            bool freed = false;
            return ov_scope_ok(lb, later, nl, body, /*body_value_free=*/true, &freed) &&
                   !freed;
        }
        return false;
    }
    /* The block's value is computed by its body; this let's locals are not it. */
    return ov_fresh(body, depth + 1);
}

static bool ov_fresh(const Expr *x, int depth) {
    if (!x || depth > 32) return false;
    x = ov_peel(x);
    if (!x) return false;
    switch (x->kind) {
        case EX_CALL: {
            if (x->as.call_.fn_expr || x->as.call_.ctor) return false;
            const Binding *fb = x->as.call_.fn_binding;
            const char *nm = ov_fn_name(fb);
            if (!fb || !fb->is_global || !nm) return false;
            if (strcmp(nm, "vec-new") == 0 || strcmp(nm, "vec-empty-like__") == 0)
                return true;
            return fb->owned_vec_returns_fresh;
        }
        case EX_DO: {
            uint32_t n = ov_do_value_items(x);
            return n > 0 && ov_fresh(x->as.do_.items[n - 1], depth + 1);
        }
        case EX_LET:
            return ov_let_yields_fresh(x, depth);
        case EX_IF: {
            const Expr *arms[2] = { x->as.if_.then_, x->as.if_.else_or_null };
            if (!arms[1]) return false;
            bool any = false;
            for (int a = 0; a < 2; a++) {
                const Expr *y = arms[a];
                if (y->type.kind == TY_NEVER || y->kind == EX_RETURN ||
                    y->kind == EX_PANIC || y->kind == EX_PANIC_WITH)
                    continue;
                if (!ov_fresh(y, depth + 1)) return false;
                any = true;
            }
            return any;
        }
        default:
            return false;
    }
}

bool owned_vec_init_is_fresh(const Expr *init) {
    return ov_fresh(init, 0);
}

/* ------------------------------------------------------------------------- *
 * Per-function inference (run with the other non-retain masks)
 * ------------------------------------------------------------------------- */

static bool ov_param_candidate(const Binding *p) {
    if (!p) return false;
    return ov_type_is_vec(&p->type, NULL) || p->type.kind == TY_TYVAR;
}

void owned_vec_infer_masks(Binding *b, Binding *const *params, uint32_t n_params,
                           const Expr *body) {
    if (!b) return;
    b->owned_vec_nonretain_mask = 0;
    b->owned_vec_returns_fresh = false;
    if (!g_opt_owned_containers || !body || b->body_is_inline_c) return;
    /* A greatest fixed point, as the other masks: a body that hands its
     * parameter to its own recursive call keeps the bit. */
    uint32_t m = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++)
        if (ov_param_candidate(params[i])) m |= 1u << i;
    uint32_t prev;
    do {
        prev = m;
        b->owned_vec_nonretain_mask = m;
        for (uint32_t i = 0; i < n_params && i < 32; i++) {
            if (!(m & (1u << i))) continue;
            bool freed = false;
            if (!ov_scope_ok(params[i], NULL, 0, body, false, &freed) || freed)
                m &= ~(1u << i);
        }
    } while (m != prev);
    b->owned_vec_nonretain_mask = m;
    const Type *rt = (b->type.kind == TY_FN && b->type.as.fn.result_full_type)
                         ? b->type.as.fn.result_full_type : &body->type;
    if (ov_type_is_vec(rt, NULL))
        b->owned_vec_returns_fresh = ov_fresh(body, 0);
}

/* ------------------------------------------------------------------------- *
 * The let's scope-exit drop
 * ------------------------------------------------------------------------- */

/* `(vec-free-o v (+ (tur-vec-elem-wide? v) (* 2 (tur-vec-elem-rc? v))))` --
 * what `(vec-free v)` expands to, without its alias `let`. */
static Expr *ov_drop_call(Elab *e, const Binding *v, Span span) {
    Arena *a = e->arena;
    const Symbol *vs = v->name;
    Form *wide_items[2] = { form_sym(a, span, intern_cstr(e->st, "tur-vec-elem-wide?")),
                            form_sym(a, span, vs) };
    Form *rc_items[2] = { form_sym(a, span, intern_cstr(e->st, "tur-vec-elem-rc?")),
                          form_sym(a, span, vs) };
    Form *mul_items[3] = { form_sym(a, span, intern_cstr(e->st, "*")),
                           form_int(a, span, 2),
                           form_list(a, span, rc_items, 2) };
    Form *add_items[3] = { form_sym(a, span, intern_cstr(e->st, "+")),
                           form_list(a, span, wide_items, 2),
                           form_list(a, span, mul_items, 3) };
    Form *call_items[3] = { form_sym(a, span, intern_cstr(e->st, "vec-free-o")),
                            form_sym(a, span, vs),
                            form_list(a, span, add_items, 3) };
    return elab_form(e, form_list(a, span, call_items, 3));
}

Expr *elab_owned_container_scope_drops(Elab *e, LetBinding *binds, uint32_t n_binds,
                                       const bool *moved_during_init, Expr *body,
                                       Span span) {
    if (!g_opt_owned_containers || !body || n_binds == 0) return body;
    /* The frees are the compiled program's and the JIT's.  The interpreter
     * tracks and sweeps its collections itself (plan, "Three engines"), and a
     * trailing drop takes a multi-shot handler off its work-stack path. */
    if (g_interpret_mode) return body;
    Expr *drops[16];
    uint32_t n_drops = 0;
    for (uint32_t k = 0; k < n_binds && n_drops < 16; k++) {
        Binding *v = binds[k].binding;
        if (!v || !v->name || v->is_global) continue;
        if (!ov_type_is_vec(&v->type, NULL)) continue;
        experiment_warn_if_used("owned-containers");
        if (!owned_vec_elem_owns_nothing(&v->type)) continue;
        if ((moved_during_init && moved_during_init[k]) || v->is_moved) continue;
        if (!owned_vec_init_is_fresh(binds[k].init)) continue;
        const Expr *later[64];
        uint32_t nl = 0;
        bool fits = true;
        for (uint32_t j = k + 1; j < n_binds; j++) {
            if (nl == 64) { fits = false; break; }
            later[nl++] = binds[j].init;
        }
        if (!fits) continue;
        bool freed = false;
        if (!ov_scope_ok(v, later, nl, body, /*body_value_free=*/false, &freed) || freed)
            continue;
        /* The name must still find this binding (a later binding of the same
         * let may shadow it). */
        if (scope_lookup(e->scope, v->name) != v) continue;
        Expr *call = ov_drop_call(e, v, span);
        if (!call) continue;
        Expr *d = expr_new(e->arena, EX_DEFER, TYPE_NIL, span);
        d->as.defer_.body = call;
        uint32_t n_free = 0;
        Binding **fv = collect_free_vars(call, NULL, 0, NULL, 0, &n_free);
        if (n_free > 0) {
            d->as.defer_.captures = (Binding **)arena_alloc(e->arena,
                                                             n_free * sizeof(Binding *));
            memcpy(d->as.defer_.captures, fv, n_free * sizeof(Binding *));
            d->as.defer_.n_captures = (uint8_t)n_free;
        }
        free(fv);
        d->as.defer_.is_drop_glue = true;
        d->as.defer_.owned_container_drop = true;
        drops[n_drops++] = d;
    }
    if (n_drops == 0) return body;
    if (body->kind != EX_DO) {
        Expr **items = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
        items[0] = body;
        Expr *d = expr_new(e->arena, EX_DO, body->type, span);
        d->as.do_.items = items;
        d->as.do_.n = 1;
        body = d;
    }
    body = elab_body_under_scope_drops(e, body, span);
    uint32_t n = body->as.do_.n;
    Expr **items = (Expr **)arena_alloc(e->arena, (n + n_drops) * sizeof(Expr *));
    memcpy(items, body->as.do_.items, n * sizeof(Expr *));
    for (uint32_t i = 0; i < n_drops; i++) items[n + i] = drops[i];
    body->as.do_.items = items;
    body->as.do_.n = n + n_drops;
    return body;
}
