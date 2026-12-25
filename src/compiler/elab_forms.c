/* elab_forms.c -- control-flow and basic expression forms (let/if/do/while/case/...). */
#include "elab_internal.h"
#include "lang_dialects.h"   /* saffron-lang-plan S3: lang_span_is_dynamic */
#include "experiments.h"     /* loop-invariants-plan: experiment_warn_if_used */
#include "cps.h"             /* cps_visit_children -- gen_sets_binding */

/* emit_core.c: is `b` used as a value, not only called, within `e`? */
bool closure_binding_escapes(const Expr *e, const Binding *b);
static void tail_lin_borrows(const Expr *x, Binding **out, uint8_t *n, int depth);
/* emit_core.c: does `e` contain an inline-C block anywhere? */
bool expr_subtree_has_inline_c(const Expr *e);
/* emit_core.c: may a copy of the closure-owning struct `h` outlive `scope`? */
bool fnfield_struct_escapes(const Expr *scope, const Binding *h, const Expr *ignore);
bool fnfield_struct_escapes_reaped(const Expr *scope, const Binding *h,
                                   const Expr *ignore);
/* emit_core.c: the escape walks' "a perform is no escape" mode. */
bool esc_perform_ok_swap(bool v);
void fnfield_struct_param_uses(const Expr *body, const Binding *p,
                               bool *reads, bool *result_only);
bool fnfield_struct_leaves_only_as_result(const Expr *body, const Binding *h);
bool expr_contains_inline_c_block(const Expr *e);
bool closure_let_binding_escapes(const Expr *let, uint32_t idx);
bool closure_let_binding_escapes_reaped(const Expr *let, uint32_t idx);
bool closure_capture_can_be_owned(const Expr *let, uint32_t idx, const Expr *lam);
bool closure_cell_capture_can_be_owned(const Expr *lam, const Binding *cell);
bool emit_scp_capture_type(Type t);                              /* emit_expr.c */
bool call_hands_back_arg(const Expr *c, uint32_t *idx);

/* ---- file-local helper forward declarations ---- */
static Expr *elab_set_deref(Elab *e, const Form *call, const Form *deref_form);

/* byvalue-struct-field-leak: resolve a let-binding type to the by-value ADT
 * (single-variant record product) whose owned rc/ref fields need a scope-exit
 * release, or NULL when the type is not such a product.
 *
 * A bare by-value struct/record local carrying an `rc`/`ref`/`weak` field
 * (needs_drop_glue) never invokes drop glue on its own -- only the
 * `rc/of`-wrapped path does, through the control block's drop_fn.  So its owned
 * fields leak at scope exit.  This gate mirrors the emit-side predicate for
 * `emit_adt_byval_drop_glue`: a non-:heap, drop-gluey, single-ctor product laid
 * out by value (adt_is_byvalue_product for a bare TY_ADT, or
 * adt_app_is_byvalue_product for a concrete TY_APP monomorph).  A :heap ADT is a
 * typed pointer whose fields are released elsewhere, so it is excluded. */
static const AdtDef *elab_byval_drop_adt(Type t) {
    const AdtDef *def = NULL;
    if (t.kind == TY_ADT) {
        def = t.as.adt_.def;
        if (!def || !adt_is_byvalue_product(def)) return NULL;
    } else if (t.kind == TY_APP) {
        def = type_adt_app_def(&t);
        if (!def || !adt_app_is_byvalue_product(t)) return NULL;
    } else {
        return NULL;
    }
    if (!def->needs_drop_glue || def->is_heap) return NULL;
    if (def->n_ctors != 1) return NULL;
    return def;
}

/* byvalue-recursive-adt-boxes-are-never-freed: resolve a let-binding type to the
 * by-value ADT whose recursive SPINE needs a scope-exit free, or NULL.
 *
 * The twin of elab_byval_drop_adt above and deliberately not a relaxation of it:
 * that one refuses a multi-variant ADT because its callers index `ctors[0]`
 * directly, and a recursive ADT is a sum by construction (it needs a base case),
 * so every type this exists for is multi-variant.  The recursive-field marking
 * (elab_structs.c) has already applied the `:copy` and `:heap` exclusions and
 * the direct-self-reference test -- a field pointing `drop_inner_def` at its own
 * def is the whole condition, so it is not restated here. */
bool localowned_binding_is_confined(const Expr *body, const Binding *b,
                                    bool result_cannot_carry);
bool localowned_capturing_closure_confined(const Expr *init, const Binding *lb,
                                           const Binding *b,
                                           const Expr *const *rest,
                                           uint32_t n_rest);   /* emit_core.c */

const AdtDef *elab_byval_localowned_adt(Type t) {
    const AdtDef *def = NULL;
    if (t.kind == TY_ADT)      def = t.as.adt_.def;
    else if (t.kind == TY_APP) def = type_adt_app_def(&t);
    else                       return NULL;
    if (!def || def->is_heap || !def->needs_drop_glue) return NULL;
    /* A def on the int64 carrier is not a by-value aggregate, whatever its
     * fields say: a recursive defdata that holds a container is a node, and
     * its `drop_inner_def` self-reference, recorded while its ctors were
     * elaborated, does not make it one. */
    if (t.kind == TY_ADT && !adt_is_byvalue_product(def)) return NULL;
    /* A parametric monomorph's glue carries a mangled per-instantiation name;
     * threading that through is separate work, as the sibling nested-aggregate
     * rule already records. */
    if (def->n_type_params != 0) return NULL;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++)
        for (uint32_t fi = 0; fi < def->ctors[ci]->n_fields; fi++)
            if (def->ctors[ci]->fields[fi].drop_inner_def == def ||
                def->ctors[ci]->fields[fi].kind == TY_ANY)
                return def;
    return NULL;
}

/* byval-adt-lend-across-mutual-recursion.
 *
 * Pass 2 elaborates a callee with a by-value recursive ADT parameter before
 * its callers (fwd_gen_order), so a caller reads the callee's inferred mask
 * and LENDS its local where the callee keeps nothing of it.  A cycle cannot
 * be ordered: its first member sees the others' forward declarations, mask 0,
 * and a call that would lend MOVED -- the let then did not free the spine,
 * the callee (non-retaining after all) did not discharge it either, and
 * nobody freed it (48 B in 2 allocations for a `p1`/`p2` pair).
 *
 * So such a move is recorded as tentative: the local is poisoned for later
 * uses exactly as a move or lend poisons it (the static answer does not wait),
 * but ownership is decided once every mask is final.  A let whose local was
 * only ever tentatively moved (or lent) waits too, with the guards that do
 * not read a mask already checked; the confinement walk, which does read
 * them, runs again at the end. */
typedef struct AdtLendPendingMove {
    struct AdtLendPendingMove *next;
    Binding  *b;
    Binding  *callee;
    uint32_t  param;
} AdtLendPendingMove;
typedef struct AdtLendPendingLet {
    struct AdtLendPendingLet *next;
    Binding    *b;
    const Expr *body;
    bool        result_cannot_carry;
    LetBinding *later;      /* the let's bindings after `b` (arena copy) */
    uint32_t    n_later;
} AdtLendPendingLet;

bool localowned_scalar_kind(TypeKind k) {
    switch (k) {
        case TY_NIL: case TY_BOOL: case TY_INT: case TY_FLOAT: case TY_SYM:
        case TY_INT8: case TY_INT16: case TY_INT32: case TY_INT64:
        case TY_UINT8: case TY_UINT16: case TY_UINT32: case TY_UINT64:
        case TY_FLOAT32: case TY_FLOAT64:
            return true;
        default:
            return false;
    }
}

/* Every alias of the let local `lb` stays in its scope: the body, whose value
 * may carry one out only when `scalar_result`, and the inits bound after it,
 * each of whose values lives on in its binding unless that is a non-pointer
 * scalar. */
/* Is `init` a borrow `(& x)` / `(&mut x)` whose place is rooted at `lb`
 * (`x` is `lb` or a field path of it)? */
static bool localowned_init_borrows(const Expr *init, const Binding *lb) {
    while (init && init->kind == EX_ASCRIBE) init = init->as.ascribe_.inner;
    if (!init || (init->kind != EX_BORROW_IMMUT && init->kind != EX_BORROW_MUT))
        return false;
    const Expr *x = init->kind == EX_BORROW_IMMUT ? init->as.borrow_immut_.expr
                                                  : init->as.borrow_mut_.expr;
    while (x && (x->kind == EX_ASCRIBE || x->kind == EX_GET_FIELD))
        x = x->kind == EX_ASCRIBE ? x->as.ascribe_.inner : x->as.get_field_.struct_expr;
    return x && x->kind == EX_VAR && x->as.var.binding == lb;
}

bool localowned_scope_confined(const Binding *lb, const Expr *body,
                               bool scalar_result, const LetBinding *later,
                               uint32_t n_later) {
    for (uint32_t j = 0; j < n_later; j++) {
        const Expr *init = later[j].init;
        if (!init) continue;
        const Binding *jb = later[j].binding;
        bool jscalar = jb && localowned_scalar_kind(jb->type.kind);
        if (localowned_binding_is_confined(init, lb, jscalar)) continue;
        /* borrowed-recursive-local-never-dropped: `(let [p .. r (& p)] ..)`
         * -- the borrow points into p's storage, so it is confined when r
         * itself is: every later init and the body keep nothing r reaches
         * (the same walk, rooted at r, where `(f r)` asks f's borrow mask). */
        if (jb && (jb->type.kind == TY_REF_IMMUT || jb->type.kind == TY_REF_MUT) &&
            localowned_init_borrows(init, lb)) {
            bool ok = true;
            for (uint32_t k = j + 1; k < n_later && ok; k++) {
                const Binding *kb = later[k].binding;
                ok = !later[k].init ||
                     localowned_binding_is_confined(later[k].init, jb,
                                                    kb && localowned_scalar_kind(kb->type.kind));
            }
            if (ok && localowned_binding_is_confined(body, jb, scalar_result)) continue;
            return false;
        }
        /* A lambda capturing the local that stays in the scope: its body
         * keeps nothing of the spine and every later use of it is a call. */
        const Expr *rest[64];
        uint32_t nr = 0;
        for (uint32_t k = j + 1; k < n_later && nr < 63; k++)
            rest[nr++] = later[k].init;
        if (n_later - j - 1 > 63) return false;
        rest[nr++] = body;
        if (!localowned_capturing_closure_confined(init, jb, lb, rest, nr))
            return false;
    }
    return localowned_binding_is_confined(body, lb, scalar_result);
}

/* byvalue-recursive-fresh-scrutinee-leaks: `(match (build 3) (Cons h t) h
 * (Nil) 0)` -- a by-value recursive value a user function returns, or a
 * constructor written in place builds, matched where it is made -- had no
 * local whose scope frees its spine, so every node leaked (and every
 * closure of a `(Link (fn ...) Ch)` chain).  The scrutinee is bound to a
 * hidden `let`, `(let [__lo_scrut_N (build 3)] (match __lo_scrut_N ...))`,
 * and the drop flagged under the guard a named local gets: every alias -- a
 * match binder -- stays in the match, whose value may carry one out only
 * when it is a non-pointer scalar.  Otherwise the match is left as it was
 * (a leak, as before).  Compiled only: the interpreter frees nothing.  The
 * match as it should be stored. */
Expr *elab_hoist_localowned_scrutinee(Elab *e, Expr *m) {
    if (!m || m->kind != EX_MATCH || g_interpret_mode) return m;
    Expr *sc = m->as.match_.scrutinee;
    const Expr *ps = sc;
    while (ps && ps->kind == EX_ASCRIBE) ps = ps->as.ascribe_.inner;
    if (!ps || ps->kind != EX_CALL || ps->as.call_.fn_expr) return m;
    if (!ps->as.call_.ctor) {
        const Binding *fb = ps->as.call_.fn_binding;
        if (fb && fb->source_binding) fb = fb->source_binding;
        if (!fb || !fb->source_fn_def || !call_dispatch_is_static(ps)) return m;
    }
    if (!elab_byval_localowned_adt(sc->type)) return m;
    Span sp = m->span;
    char nm[40];
    snprintf(nm, sizeof nm, "__lo_scrut_%u", elab_fresh_id(e));
    Binding *tb = binding_new(e, intern_cstr(e->st, nm), sc->type, false, false, sp);
    Expr *v = expr_new(e->arena, EX_VAR, sc->type, sp);
    v->as.var.binding = tb;
    m->as.match_.scrutinee = v;
    if (is_binding_consumed(m, tb) || is_binding_widened_to_any(m, tb) ||
        !localowned_scope_confined(tb, m, localowned_scalar_kind(m->type.kind), NULL, 0)) {
        m->as.match_.scrutinee = sc;
        return m;
    }
    tb->drops_local_owned = true;
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    memset(lb, 0, sizeof *lb);
    lb->binding = tb;
    lb->init = sc;
    Expr *let = expr_new(e->arena, EX_LET, m->type, sp);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = m;
    return let;
}

void elab_adt_lend_note_move(Elab *e, Binding *b, Binding *callee,
                             uint32_t param, Span use_span) {
    b->lent_pending = true;
    if (!b->is_moved) {
        b->is_moved = true;
        b->moved_at = use_span;
    }
    AdtLendPendingMove *m =
        (AdtLendPendingMove *)arena_alloc(e->arena, sizeof(AdtLendPendingMove));
    m->b = b;
    m->callee = callee;
    m->param = param;
    m->next = e->adt_lend_pending_moves;
    e->adt_lend_pending_moves = m;
}

void elab_adt_lend_note_let(Elab *e, Binding *b, const Expr *body,
                            bool result_cannot_carry, const LetBinding *later,
                            uint32_t n_later) {
    AdtLendPendingLet *l =
        (AdtLendPendingLet *)arena_alloc(e->arena, sizeof(AdtLendPendingLet));
    l->b = b;
    l->body = body;
    l->result_cannot_carry = result_cannot_carry;
    l->later = NULL;
    l->n_later = n_later;
    if (n_later) {
        l->later = (LetBinding *)arena_alloc(e->arena, n_later * sizeof(LetBinding));
        memcpy(l->later, later, n_later * sizeof(LetBinding));
    }
    l->next = e->adt_lend_pending_lets;
    e->adt_lend_pending_lets = l;
}

void elab_adt_lend_resolve_pending(Elab *e) {
    AdtLendPendingMove *mvs = e->adt_lend_pending_moves;
    AdtLendPendingLet  *lets = e->adt_lend_pending_lets;
    e->adt_lend_pending_moves = NULL;
    e->adt_lend_pending_lets = NULL;
    /* The guards of the call-site lend (elab_call.c), against the callee's
     * final type and mask.  A callee never inferred (no body seen) keeps
     * every move a move. */
    for (AdtLendPendingMove *m = mvs; m; m = m->next) {
        const Binding *fb = m->callee;
        bool lend = fb && fb->nonretain_inferred && !fb->closure_fn_binding &&
                    m->param < 32 && fb->type.kind == TY_FN &&
                    (fb->nonretain_ptr_param_mask & (1u << m->param)) &&
                    effect_row_is_empty(fb->type.as.fn.effect_row);
        if (lend) m->b->lent_to_nonretaining = true;
        else      m->b->moved_owning = true;
    }
    for (AdtLendPendingLet *l = lets; l; l = l->next) {
        Binding *lb = l->b;
        if (lb->moved_owning) continue;
        if (!localowned_scope_confined(lb, l->body, l->result_cannot_carry,
                                       l->later, l->n_later))
            continue;
        lb->drops_local_owned = true;
    }
}

/* rc-field-read-into-var-double-free: peel type ascriptions and return the
 * EX_GET_FIELD when `init` reads an owning `rc<T>` FIELD directly (e.g.
 * `(.r o)` / `(:: (.r o) rc<int>)`), or NULL otherwise.
 *
 * Reading an `rc` field is a shared-ownership borrow: the source struct still
 * owns that field (a by-value local releases it via its scope-exit field
 * auto-drop, an `rc/of`-wrapped struct via its control-block drop glue, a
 * borrowed parameter via its caller).  Binding the raw word into a new
 * rc-managed local therefore aliases the control block WITHOUT incrementing the
 * strong count, yet that new binding gets its own scope-exit decrement -- two
 * decrements against one +1 count => double free.  The caller wraps such an init
 * in EX_RC_CLONE so the read clones (increments) the count, making the new
 * binding a genuine second owner that balances its own decrement. */
static Expr *elab_rc_field_read_init(Expr *init) {
    Expr *cur = init;
    while (cur && cur->kind == EX_ASCRIBE)
        cur = cur->as.ascribe_.inner;
    if (cur && cur->kind == EX_GET_FIELD && cur->type.kind == TY_RC)
        return cur;
    return NULL;
}

/* byvalue-recursive-shared-copies-leak: the struct-sized twin of the rule
 * above.  A by-value product with an `rc` field -- `(defstruct S [r : rc<int>
 * n : int])` -- is released field by field when a let-local of it leaves scope
 * (the auto-drop in elab_let), so every such local must hold its own +1 on each
 * rc field.  A copy of a value someone else owns holds none, and the move
 * checker lets one be taken from three places that keep owning it:
 *
 *   (defn id-b [^borrow x : S] : S x)           ; out of a ^borrow
 *   (defn get-g [] : S g)                       ; out of a global
 *   (vec-get v 0)                               ; out of a container
 *
 * plus a match binder of any of those.  Each local initialised from one (or
 * from a call returning one) decremented a count it never took: ASan
 * heap-use-after-free in rc_strong_decrement, all four shapes.
 *
 * The fix is at the copy: where a SHARED VIEW flows into a position that owns
 * -- a let-local, a function's result, a `return` -- it is cloned, taking a +1
 * on each rc field, so the owner it becomes is a real one.  A function's result
 * is therefore always owned, which is the convention every caller already
 * assumes.  Only non-generic products: a monomorph's field layout is named per
 * instantiation, and nothing here has needed one yet. */
static const AdtDef *elab_byval_product_with(Type t, TypeKind k) {
    const AdtDef *ad = elab_byval_drop_adt(t);
    if (!ad || t.kind != TY_ADT || ad->n_type_params != 0) return NULL;
    const CtorDef *ctor = ad->ctors[0];
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++)
        if (ctor->fields[fi].kind == k) return ad;
    return NULL;
}

const AdtDef *elab_rc_product_adt(Type t) {
    return elab_byval_product_with(t, TY_RC);
}

const AdtDef *elab_ref_product_adt(Type t) {
    const AdtDef *ad = elab_byval_product_with(t, TY_REF);
    return ad ? ad : elab_byval_product_with(t, TY_LREF);
}

/* A container read hands back a copy of an element the container still
 * holds -- the same list own_carry_for_result retains an `rc` result for. */
static bool elab_call_reads_container_element(const Expr *x) {
    const Binding *fb = x->as.call_.fn_binding;
    if (x->as.call_.fn_expr || !fb || !fb->name) return false;
    const char *nm = fb->name->name;
    return strcmp(nm, "vec-get") == 0 || strcmp(nm, "vec-get-byval") == 0 ||
           strcmp(nm, "vec-get-checked") == 0 || strcmp(nm, "map-get-eq-o") == 0;
}

bool elab_expr_is_shared_view(const Expr *x) {
    while (x) {
        switch (x->kind) {
            case EX_ASCRIBE:   x = x->as.ascribe_.inner; continue;
            /* A field of a shared view is shared.  A field of an OWNED value is
             * not claimed either way: the parent's drop releases only its own
             * direct rc/ref fields, so a nested product's are not doubled. */
            case EX_GET_FIELD: x = x->as.get_field_.struct_expr; continue;
            case EX_VAR: {
                const Binding *b = x->as.var.binding;
                return b && (b->is_borrow || b->is_global || b->shared_view);
            }
            case EX_CALL:
                return elab_call_reads_container_element(x);
            /* rc-field-read-through-a-reference-uncounted: what a deref reads
             * -- through a `&T` parameter, a `ref`, a `ptr`, an rc's payload --
             * is owned by what it points into, never by the reader. */
            case EX_DEREF:
                return true;
            default:
                return false;
        }
    }
    return false;
}

/* (let [__shv v] (do (rc/clone (.r1 __shv)) ... __shv)) */
static Expr *elab_clone_rc_fields(Elab *e, Expr *v, const AdtDef *ad) {
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    char nm[48];
    snprintf(nm, sizeof nm, "__shv_%u", elab_fresh_id(e));
    const Symbol *sym = symtab_intern(e->st, strslice(nm, (uint32_t)strlen(nm)));
    Binding *tb = binding_new(e, sym, v->type, false, false, v->span);
    memset(lb, 0, sizeof(*lb));
    lb->binding = tb;
    lb->init = v;

    const CtorDef *ctor = ad->ctors[0];
    uint32_t n_rc = 0;
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++)
        if (ctor->fields[fi].kind == TY_RC) n_rc++;
    Expr **items = (Expr **)arena_alloc(e->arena, (n_rc + 1) * sizeof(Expr *));
    uint32_t j = 0;
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
        if (ctor->fields[fi].kind != TY_RC) continue;
        Type fld_ty = ctor->fields[fi].full_type ? *ctor->fields[fi].full_type
                                                 : type_from_kind(TY_RC);
        Expr *tv = expr_new(e->arena, EX_VAR, v->type, v->span);
        tv->as.var.binding = tb;
        Expr *gf = expr_new(e->arena, EX_GET_FIELD, fld_ty, v->span);
        gf->as.get_field_.struct_expr = tv;
        gf->as.get_field_.field_idx = fi;
        gf->as.get_field_.adt_def = ad;
        gf->as.get_field_.adt_ctor = ctor;
        Expr *cl = expr_new(e->arena, EX_RC_CLONE, fld_ty, v->span);
        cl->as.rc_clone_.expr = gf;
        cl->as.rc_clone_.elide = false;
        items[j++] = cl;
    }
    Expr *res = expr_new(e->arena, EX_VAR, v->type, v->span);
    res->as.var.binding = tb;
    items[j++] = res;
    Expr *d = expr_new(e->arena, EX_DO, v->type, v->span);
    d->as.do_.items = items;
    d->as.do_.n = j;
    Expr *let = expr_new(e->arena, EX_LET, v->type, v->span);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = d;
    return let;
}

/* Clone every shared-view LEAF of `v` -- the value positions of an if / match /
 * do / let are followed, so `(if c x (S ...))` clones only the `x` branch and a
 * fresh value is never counted twice.  Sets *had_shared when anything was. */
Expr *elab_clone_shared_rc_product(Elab *e, Expr *v, bool *had_shared) {
    if (!v) return v;
    const AdtDef *ad = elab_rc_product_adt(v->type);
    if (!ad) return v;
    switch (v->kind) {
        case EX_IF:
            v->as.if_.then_ = elab_clone_shared_rc_product(e, v->as.if_.then_, had_shared);
            if (v->as.if_.else_or_null)
                v->as.if_.else_or_null =
                    elab_clone_shared_rc_product(e, v->as.if_.else_or_null, had_shared);
            return v;
        case EX_MATCH:
            for (uint32_t i = 0; i < v->as.match_.n_arms; i++)
                v->as.match_.arms[i].body =
                    elab_clone_shared_rc_product(e, v->as.match_.arms[i].body, had_shared);
            return v;
        case EX_DO:
            if (v->as.do_.n > 0)
                v->as.do_.items[v->as.do_.n - 1] = elab_clone_shared_rc_product(
                    e, v->as.do_.items[v->as.do_.n - 1], had_shared);
            return v;
        case EX_LET:
        case EX_LETREC:
            v->as.let_.body = elab_clone_shared_rc_product(e, v->as.let_.body, had_shared);
            return v;
        default:
            if (!elab_expr_is_shared_view(v)) return v;
            if (had_shared) *had_shared = true;
            return elab_clone_rc_fields(e, v, ad);
    }
}

/* byvalue-recursive-shared-copies-leak: clone at the borrow.
 *
 * A SHARED VIEW of a by-value recursive ADT -- a ^borrow, a global, a
 * container element, a binder of one -- handed to a parameter that CONSUMES
 * it (by value, not proven non-retaining) is a move out of something that
 * keeps owning it; Rust refuses it.  Before this the ownership provenance
 * (emit_core.c) answered by making the callee's parameter unowned for EVERY
 * caller, so one borrowing call site cost every owning caller the spine the
 * callee would have discharged, and the borrowing caller's own local leaked
 * too, since the hand-off read as an escape.
 *
 * So the argument becomes a deep copy: `(let [__shs v] <clone __shs>)`.  The
 * copy is a fresh owner -- the provenance calls an EX_BYVAL_CLONE owned -- so
 * the parameter stays owned, and the confinement walks read the operand
 * (box_uses_confined, the strict escape walk), so the view's owner is no
 * longer refused its free.  The `let` hands the operand's representation to
 * the let-init machinery, so the clone node only ever names a plain local.
 * The binding is built here, not through elab_let, so it carries no
 * scope-exit drop: it is a view, and its owner frees what it points at. */
Expr *elab_clone_shared_spine(Elab *e, Expr *v) {
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    char nm[48];
    snprintf(nm, sizeof nm, "__shs_%u", elab_fresh_id(e));
    const Symbol *sym = symtab_intern(e->st, strslice(nm, (uint32_t)strlen(nm)));
    Binding *tb = binding_new(e, sym, v->type, false, false, v->span);
    memset(lb, 0, sizeof(*lb));
    lb->binding = tb;
    lb->init = v;
    Expr *tv = expr_new(e->arena, EX_VAR, v->type, v->span);
    tv->as.var.binding = tb;
    Expr *cl = expr_new(e->arena, EX_BYVAL_CLONE, v->type, v->span);
    cl->as.byval_clone_.expr = tv;
    Expr *let = expr_new(e->arena, EX_LET, v->type, v->span);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = cl;
    return let;
}

/* rc-global-read-moves-out-of-the-global: an `rc` handle read out of a shared
 * view -- a global, a `^borrow`, a binder of one, or a field of one -- holds
 * no count of its own: the view's owner releases it.  Where it becomes an
 * owner (a let-local, a function's result, a `return`) it takes a +1, so the
 * owner's release balances.  Before this a `(let [x g])` of an rc global
 * MOVED out of the global -- the let's auto-drop released the global's own
 * count, and the next read of the global was a use-after-free -- and
 * `(defn get [] : rc<T> g)` handed its caller a count nobody had taken.
 *
 * Every value position is followed (if / match / do / let), as for a
 * product.  `field_left` leaves a let-init that IS a field read to the
 * rc-field-read-into-var-double-free loop in elab_let, which clones it unless
 * the field is moved out explicitly. */
Expr *elab_clone_shared_rc(Elab *e, Expr *v, bool field_left) {
    if (!v || v->type.kind != TY_RC) return v;
    switch (v->kind) {
        case EX_IF:
            v->as.if_.then_ = elab_clone_shared_rc(e, v->as.if_.then_, false);
            if (v->as.if_.else_or_null)
                v->as.if_.else_or_null =
                    elab_clone_shared_rc(e, v->as.if_.else_or_null, false);
            return v;
        case EX_MATCH:
            for (uint32_t i = 0; i < v->as.match_.n_arms; i++)
                v->as.match_.arms[i].body =
                    elab_clone_shared_rc(e, v->as.match_.arms[i].body, false);
            return v;
        case EX_DO:
            if (v->as.do_.n > 0)
                v->as.do_.items[v->as.do_.n - 1] =
                    elab_clone_shared_rc(e, v->as.do_.items[v->as.do_.n - 1], false);
            return v;
        case EX_LET:
        case EX_LETREC:
            v->as.let_.body = elab_clone_shared_rc(e, v->as.let_.body, false);
            return v;
        default: {
            const Expr *x = v;
            while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
            if (!x || (field_left && x->kind == EX_GET_FIELD)) return v;
            if (x->kind != EX_VAR && x->kind != EX_GET_FIELD) return v;
            if (!elab_expr_is_shared_view(x)) return v;
            Expr *cl = expr_new(e->arena, EX_RC_CLONE, v->type, v->span);
            cl->as.rc_clone_.expr = v;
            cl->as.rc_clone_.elide = false;
            return cl;
        }
    }
}

/* A read of an rc-typed shared-view binding -- one elab_clone_shared_rc
 * clones where it becomes an owner, so it is not moved out. */
bool elab_rc_shared_view_var(const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    if (!x || x->kind != EX_VAR || x->type.kind != TY_RC) return false;
    const Binding *b = x->as.var.binding;
    return b && (b->is_global || b->is_borrow || b->shared_view);
}

/* The first value position of `v` that produces a shared view, or NULL.  (The
 * ref-field question: a `ref` cannot be cloned, so a value that may hold one
 * it does not own must leave that field to its owner.) */
static const Expr *elab_shared_view_leaf(const Expr *v) {
    if (!v) return NULL;
    const Expr *r = NULL;
    switch (v->kind) {
        case EX_IF:
            r = elab_shared_view_leaf(v->as.if_.then_);
            return r ? r : elab_shared_view_leaf(v->as.if_.else_or_null);
        case EX_MATCH:
            for (uint32_t i = 0; i < v->as.match_.n_arms && !r; i++)
                r = elab_shared_view_leaf(v->as.match_.arms[i].body);
            return r;
        case EX_DO:
            return v->as.do_.n > 0
                ? elab_shared_view_leaf(v->as.do_.items[v->as.do_.n - 1]) : NULL;
        case EX_LET:
        case EX_LETREC:
            return elab_shared_view_leaf(v->as.let_.body);
        default:
            return elab_expr_is_shared_view(v) ? v : NULL;
    }
}

/* The let-init / result hook: clone the rc fields of a shared view where it
 * becomes an owner.  A `ref` field has no count to take, so a let-local that
 * may hold a borrowed one is marked shared_view (its auto-drop leaves the
 * field to the real owner), and a RESULT that may hold one -- the caller would
 * free it, and so would the owner -- is TUR-E0108, Rust's "cannot move out of
 * a borrow". */
Expr *elab_own_byval_copy(Elab *e, Expr *v, Binding *local) {
    if (!v) return v;
    /* rc-global-read-moves-out-of-the-global: the bare-handle twin. */
    if (v->type.kind == TY_RC) return elab_clone_shared_rc(e, v, local != NULL);
    if (elab_byval_product_with(v->type, TY_REF) ||
        elab_byval_product_with(v->type, TY_LREF)) {
        const Expr *leaf = elab_shared_view_leaf(v);
        if (leaf && local) {
            local->shared_view = true;
        } else if (leaf) {
            const AdtDef *ad = elab_byval_drop_adt(v->type);
            diag_emit_with_code(
                DIAG_ERROR, leaf->span, TUR_E0108_REF_FIELD_MOVED_OUT_OF_BORROW,
                "returns a copy of a '%s' it does not own (a ^borrow, a global, "
                "a container element, or a binder of one): the caller would free "
                "its owning `ref` field, and so would the value's real owner. "
                "Return a new value (copy the box with `(ref (deref ...))`), or take "
                "the parameter by value",
                ad && ad->name ? ad->name : "struct");
        }
    }
    return elab_clone_shared_rc_product(e, v, NULL);
}

/* local-struct-drop: does field `fi` own a BOXED fn-field?  Such a field holds a
 * heap fat-closure handle (`{shim, fn}` box, or a capturing env) that the struct
 * drop glue frees via `free((void *)f)`.  A by-value local carrying one is freed
 * at scope exit by the direct emitter (Binding.drops_fn_fields), NOT an injected
 * defer -- a `(drop! (.fn o))` defer reads a fat-fn field the CPS backend's
 * continuation-capture admission rejects, evicting a colored fn.  An UNboxed
 * fn-field is a bare fn pointer (not heap) and is skipped. */
static bool elab_field_is_boxed_fnfield(const CtorDef *ctor, uint32_t fi) {
    return ctor->fields[fi].kind == TY_FN && ctor->fields[fi].full_type &&
           ctor->fields[fi].full_type->kind == TY_FN &&
           ctor->fields[fi].full_type->as.fn.boxed;
}

/* struct-temporary-fn-field-box-leaks: does a by-value value of type `t`
 * own a BOXED fn-field -- the case local-struct-drop frees at a `let`'s scope
 * exit?  Exported for the field-call path, which hoists an unbound owning
 * receiver into a `let` so the same release reaches it. */
bool elab_type_owns_boxed_fnfield(Type t) {
    const AdtDef *ad = elab_byval_drop_adt(t);
    if (!ad) return false;
    const CtorDef *ctor = ad->ctors[0];
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++)
        if (elab_field_is_boxed_fnfield(ctor, fi)) return true;
    return false;
}

/* fnfield-struct-local-freed-while-returned: does the value of `e` carry `b`
 * out -- the struct itself, one of its fields, or something built from either?
 *
 * local-struct-drop frees a by-value struct local's closures when its `let`
 * ends.  That is only right for a local that dies there.  `(let [h (H n (fn
 * ...))] h)` -- every constructor function written with a `let` -- hands the
 * struct to the caller, whose own binder owns it from then on; freeing here
 * left the caller calling a freed closure.  Returning the value does not set
 * `is_moved`, and is_binding_consumed looks for an explicit `drop!`, so
 * neither guard saw it.
 *
 * Tail positions only, plus any `return`: a use that reads a field and calls
 * it, or lends the struct to a function whose result is a plain scalar, keeps
 * the local confined.  A call or constructor in a carrying position counts
 * when it takes the struct (or a field) as a direct argument and its result
 * can hold it -- `(Ok h)`, `(pick h g)`.  A `let` that rebinds it is followed
 * through the alias.  Conservative the safe way: answering yes costs a leak,
 * answering no where the value does leave is the use-after-free. */
bool fnfield_result_can_carry(Type t) {
    switch (t.kind) {
        case TY_NIL: case TY_BOOL: case TY_INT: case TY_FLOAT: case TY_SYM:
        case TY_INT8: case TY_INT16: case TY_INT32: case TY_INT64:
        case TY_UINT8: case TY_UINT16: case TY_UINT32: case TY_UINT64:
        case TY_FLOAT32: case TY_FLOAT64: case TY_CSTR: case TY_NEVER:
            return false;
        default:
            return true;
    }
}
static bool fnfield_value_carries(const Expr *e, const Binding *b, int depth) {
    if (!e || depth > 64) return false;
    switch (e->kind) {
        case EX_ASCRIBE:
            return fnfield_value_carries(e->as.ascribe_.inner, b, depth + 1);
        case EX_VAR:
            return e->as.var.binding == b;
        case EX_GET_FIELD:
            return fnfield_result_can_carry(e->type) &&
                   fnfield_value_carries(e->as.get_field_.struct_expr, b, depth + 1);
        case EX_DO:
            return e->as.do_.n > 0 &&
                   fnfield_value_carries(e->as.do_.items[e->as.do_.n - 1], b, depth + 1);
        case EX_LET:
        case EX_LETREC:
            if (fnfield_value_carries(e->as.let_.body, b, depth + 1)) return true;
            for (uint32_t i = 0; i < e->as.let_.n; i++)
                if (e->as.let_.bindings[i].binding &&
                    fnfield_value_carries(e->as.let_.bindings[i].init, b, depth + 1) &&
                    fnfield_value_carries(e->as.let_.body,
                                          e->as.let_.bindings[i].binding, depth + 1))
                    return true;
            return false;
        case EX_IF:
            return fnfield_value_carries(e->as.if_.then_, b, depth + 1) ||
                   fnfield_value_carries(e->as.if_.else_or_null, b, depth + 1);
        case EX_MATCH:
            for (uint32_t i = 0; i < e->as.match_.n_arms; i++)
                if (fnfield_value_carries(e->as.match_.arms[i].body, b, depth + 1))
                    return true;
            return false;
        case EX_CALL:
            if (!fnfield_result_can_carry(e->type)) return false;
            for (uint32_t i = 0; i < e->as.call_.n_args; i++)
                if (fnfield_value_carries(e->as.call_.args[i], b, depth + 1)) return true;
            return false;
        case EX_MAKE_STRUCT:
            for (uint32_t i = 0; i < e->as.make_struct_.n_fields; i++)
                if (fnfield_value_carries(e->as.make_struct_.field_values[i], b, depth + 1))
                    return true;
            return false;
        default:
            return false;
    }
}
static bool fnfield_return_carries(const Expr *e, const Binding *b);
static bool fnfield_return_carries_visit(const Expr *c, void *ud) {
    return fnfield_return_carries(c, (const Binding *)ud);
}
/* A `return` anywhere in the scope whose value carries `b`. */
static bool fnfield_return_carries(const Expr *e, const Binding *b) {
    if (!e) return false;
    if (e->kind == EX_RETURN && fnfield_value_carries(e->as.return_.value, b, 0))
        return true;
    return cps_visit_children(e, fnfield_return_carries_visit, (void *)b);
}
static bool fnfield_local_leaves_scope(const Expr *body, const Binding *b) {
    return fnfield_value_carries(body, b, 0) || fnfield_return_carries(body, b);
}

/* fnfield-moved-struct-lent-to-reader-leaks: is every by-value use of the
 * move-only struct `b` in `x` either a field read or a whole argument of a
 * statically dispatched call (not a constructor) whose result is a scalar?  Then a move of `b` was
 * only ever a hand-off to a callee, which frees none of its parameter's
 * closures; whether that callee keeps the struct is the escape walk's
 * question (fnfield_struct_escapes reads nonretain_fnfield_param_mask), so
 * the binder can stay the owner.  Anything else -- a `let` of `b`, a
 * constructor argument, a capture, a `defer`, inline C, `set!` -- answers
 * no: a move there hands the closures to a new owner. */
static bool fnfield_moves_are_call_args(const Expr *x, const Binding *b);
static bool fnfield_moves_visit(const Expr *c, void *ud) {
    return !fnfield_moves_are_call_args(c, (const Binding *)ud);
}
static bool fnfield_moves_are_call_args(const Expr *x, const Binding *b) {
    if (!x) return true;
    switch (x->kind) {
        case EX_VAR:
            return x->as.var.binding != b;
        case EX_GET_FIELD: {
            const Expr *se = x->as.get_field_.struct_expr;
            while (se && se->kind == EX_ASCRIBE) se = se->as.ascribe_.inner;
            if (se && se->kind == EX_VAR && se->as.var.binding == b) return true;
            break;
        }
        case EX_CALL:
            if (!x->as.call_.fn_expr && !x->as.call_.ctor && x->as.call_.fn_binding &&
                call_dispatch_is_static(x)) {
                for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                    const Expr *a = x->as.call_.args[i];
                    while (a && a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
                    /* ...and whose result cannot hand it back: `(idd o)`
                     * returning its parameter would give the closures to
                     * the result's binder too. */
                    if (a && a->kind == EX_VAR && a->as.var.binding == b) {
                        /* (fnfield-struct-handed-on-still-leaks a7: a factory
                         * whose fresh closure captures the struct and only
                         * reads it holds no closure of it the binder does not
                         * own; the escape walk then asks how long that result
                         * lives: esc_factory_call_args) */
                        const Binding *fb = x->as.call_.fn_binding;
                        if (fb && !fb->returns_fresh_closure && fb->source_binding)
                            fb = fb->source_binding;
                        bool captured_only = fb && i < 32 && fb->returns_fresh_closure &&
                                             (fb->fresh_closure_captured_struct_params &
                                              (1u << i));
                        /* (fnfield-struct-handed-on-still-leaks: a parameter
                         * the callee only reads -- `b` of
                         * `(defn pick [A] [a : A b : A] : A a)` -- is never
                         * its result, whatever the result's type; nor is one
                         * it reads across a perform, which the reaped mask
                         * allows and the escape walks decide per backend) */
                        const Binding *rb = x->as.call_.fn_binding;
                        bool read_only = rb && i < 32 &&
                                         ((rb->nonretain_fnfield_param_mask |
                                           rb->nonretain_fnfield_reaped_param_mask) &
                                          (1u << i));
                        if (fnfield_result_can_carry(x->type) && !captured_only && !read_only)
                            return false;
                        continue;
                    }
                    if (!fnfield_moves_are_call_args(a, b)) return false;
                }
                return fnfield_moves_are_call_args(x->as.call_.dict_arg, b);
            }
            break;
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            if (!c) return false;
            for (uint32_t i = 0; i < c->n_captures; i++)
                if (c->captures[i] == b) return false;
            break;
        }
        case EX_FN_DEF: {
            const struct Closure *c = x->as.fn_def_.fn ? x->as.fn_def_.fn->closure : NULL;
            if (c)
                for (uint32_t i = 0; i < c->n_captures; i++)
                    if (c->captures[i] == b) return false;
            break;
        }
        case EX_DEFER:
            for (uint8_t i = 0; i < x->as.defer_.n_captures; i++)
                if (x->as.defer_.captures[i] == b) return false;
            break;
        case EX_INLINE_C:
            return false;
        case EX_SET:
            if (x->as.set_.target == b) return false;
            break;
        default:
            break;
    }
    return !cps_visit_children(x, fnfield_moves_visit, (void *)b);
}

/* fnfield-struct-binder-frees-borrowed-closure: does `e` produce a struct whose
 * boxed closure fields belong to whoever binds it?
 *
 * local-struct-drop frees a let local's closures at scope end.  It used to
 * decide that from the binding's TYPE alone, so it also freed closures the
 * local only borrowed: a copy of a `^copy` struct (`(let [g h] ...)`), a
 * `^copy` struct a callee handed back (`(pick h 3)`), and a struct built from
 * a closure parameter (`(H 1 f)`, f the caller's).  Each was a use-after-free
 * or double free.  This asks the INIT instead.
 *
 * A closure word is owned when it was minted here: a lambda literal, a
 * function name boxed into a fat handle (EX_FN_TO_FAT mallocs the `{shim, fn}`
 * box, or hands out a static one whose drop is a no-op), or a call to a
 * returns_fresh_closure function.  A variable, a field read or any other call
 * names a closure someone else owns.
 *
 * A struct value is owned when it is a constructor applied to owned closures
 * in every boxed fn field, a call to a returns_fresh_fnfield function (or one
 * fresh through a parameter whose argument is), a move-only local that owned
 * its value (the move hands it over), or a branch / let / do whose every
 * value path is one of those.  A `^copy` local is a copy, never the owner --
 * except as a function's result (`tail`), where the local's own free was
 * withheld because the value leaves (fnfield_local_leaves_scope), so the
 * caller's binder takes it over.
 *
 * `params` / `need`: the stamp walk over a function body, where returning a
 * move-only by-value parameter is fresh exactly when the caller's argument is.
 *
 * A false answer costs a leak; a wrong true is the use-after-free. */
/* How many times `b` is named in `e` -- as a variable or a lambda's capture
 * (a lambda's body is a boundary; its capture list says what it names).  A
 * direct call `(b x)` carries `b` in the call's fn_binding, not as a variable,
 * so an invocation is not counted: calling the closure does not keep it.
 * Every other way a body can hold `b` counts as more than one, so the caller
 * never trusts the answer: an inline-C block or a `defer` or nested `defn`
 * capturing it, or a `set!` of it (the struct would then hold another word). */
typedef struct { const Binding *b; int n; } FnfieldUseUd;
static bool fnfield_use_visit(const Expr *x, void *ud) {
    FnfieldUseUd *u = (FnfieldUseUd *)ud;
    switch (x->kind) {
        case EX_VAR:
            if (x->as.var.binding == u->b) u->n++;
            return u->n > 1;
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            if (c)
                for (uint32_t i = 0; i < c->n_captures; i++)
                    if (c->captures[i] == u->b) u->n++;
            return u->n > 1;
        }
        case EX_FN_DEF: {
            const struct Closure *c = x->as.fn_def_.fn ? x->as.fn_def_.fn->closure : NULL;
            if (c)
                for (uint32_t i = 0; i < c->n_captures; i++)
                    if (c->captures[i] == u->b) u->n += 2;
            return u->n > 1;
        }
        case EX_DEFER:
            for (uint8_t i = 0; i < x->as.defer_.n_captures; i++)
                if (x->as.defer_.captures[i] == u->b) u->n += 2;
            break;
        case EX_INLINE_C: {
            const InlineC *ic = x->as.inline_c_.inline_c;
            if (ic)
                for (uint8_t i = 0; i < ic->n_captures; i++)
                    if (ic->captures[i] == u->b) u->n += 2;
            break;
        }
        case EX_SET:
            if (x->as.set_.target == u->b) u->n += 2;
            break;
        default:
            break;
    }
    if (u->n > 1) return true;
    return cps_visit_children(x, fnfield_use_visit, ud);
}

/* `x` with ascriptions and hand-back calls peeled (call_hands_back_arg,
 * emit_core.c: `(ident f)` evaluates to `f`'s word): the expression whose
 * word `x` evaluates to.  `*pure` is cleared when a peeled call has an
 * argument besides the handed-back one that is not a name, a literal or a
 * lambda (fnfield_move_pure_arg). */
static bool fnfield_move_pure_arg(const Expr *a);
static const Expr *fnfield_peel_handback(const Expr *x, bool *pure) {
    for (int d = 0; x && d < 16; d++) {
        while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
        uint32_t hi = 0;
        if (!x || !call_hands_back_arg(x, &hi)) return x;
        for (uint32_t i = 0; pure && i < x->as.call_.n_args; i++)
            if (i != hi && !fnfield_move_pure_arg(x->as.call_.args[i])) *pure = false;
        x = x->as.call_.args[hi];
    }
    return NULL;
}

static bool fnfield_closure_is_fresh(const Expr *a, Binding **params,
                                     uint32_t n_params, uint32_t *need,
                                     const Expr *fn_body) {
    for (int depth = 0; a && depth < 64; depth++) {
        /* fn-value-through-if-or-match-loses-its-representation: a join whose
         * every arm the join boxed -- `(H 1 (if c f a2))` -- hands the field a
         * fresh box (or a static one, whose drop is the no-op keep glue). */
        if (a->kind != EX_ASCRIBE && elab_fn_join_yields_own_box(a)) return true;
        switch (a->kind) {
            case EX_ASCRIBE: a = a->as.ascribe_.inner; continue;
            case EX_CLOSURE: return true;
            /* A poly `{env, fn}` pair (an unboxed fn parameter, a method
             * closure) re-packed as a fat handle: the `{shim, fn, env}` box is
             * minted here and owns nothing, so whoever holds it frees just
             * the box -- the env stays its owner's. */
            case EX_POLY_TO_FAT: return true;
            case EX_FN_TO_FAT:
                /* inner_is_fat: a wrapper box (which owns nothing) or the
                 * inner handle passed through -- owned only if that is. */
                if (!a->as.fn_to_fat_.inner_is_fat) return true;
                a = a->as.fn_to_fat_.inner;
                continue;
            case EX_CALL: {
                /* closure-stored-beyond-its-let-has-no-owner: `(ident f)`
                 * is `f`'s word, as fresh as `f` is. */
                uint32_t hi = 0;
                if (call_hands_back_arg(a, &hi)) {
                    a = a->as.call_.args[hi];
                    continue;
                }
                return !a->as.call_.ctor && a->as.call_.fn_binding &&
                       a->as.call_.fn_binding->returns_fresh_closure;
            }
            case EX_VAR: {
                /* The stamp walk: a closure PARAMETER stored in the result is
                 * the caller's argument, so the call is fresh when that is --
                 * `(defn parser-new [h] (Parser (raw) h))`.  Only when the
                 * body names it exactly once: a second use could store it
                 * elsewhere, or put it in two fields (one free each). */
                const Binding *b = a->as.var.binding;
                for (uint32_t i = 0; b && params && need && fn_body &&
                                     i < n_params && i < 32; i++) {
                    if (params[i] != b) continue;
                    if (b->type.kind != TY_FN) return false;
                    /* An inline-C block can name the parameter by its C name,
                     * which no AST walk sees (elab_infer_nonretain_masks
                     * refuses such a body for the same reason). */
                    if (expr_subtree_has_inline_c(fn_body)) return false;
                    FnfieldUseUd u = { b, 0 };
                    fnfield_use_visit(fn_body, &u);
                    if (u.n != 1) return false;
                    *need |= (1u << i);
                    return true;
                }
                return false;
            }
            default:
                return false;
        }
    }
    return false;
}

static bool fnfield_struct_is_copy(Type t) {
    const AdtDef *ad = elab_byval_drop_adt(t);
    return !ad || ad->is_copy;
}

/* fnfield-struct-handed-on-still-leaks (a3): does `fb` return a bare type
 * variable, `(defn idg [A] [x : A] : A x)`? */
static bool fnfield_fn_returns_tyvar(const Binding *fb) {
    return fb && fb->type.kind == TY_FN && fb->type.as.fn.result_full_type &&
           fb->type.as.fn.result_full_type->kind == TY_TYVAR;
}
/* ...and of `need`, the parameters typed by that same variable. */
static uint32_t fnfield_tyvar_params(const Binding *fb, Binding **params,
                                     uint32_t n_params, uint32_t need) {
    const Type *rt = fb->type.as.fn.result_full_type;
    uint32_t m = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++) {
        if (!(need & (1u << i)) || !params[i]) continue;
        const Type *pt = &params[i]->type;
        if (pt->kind == TY_TYVAR && pt->as.tyvar_.name && rt->as.tyvar_.name &&
            strcmp(pt->as.tyvar_.name, rt->as.tyvar_.name) == 0)
            m |= 1u << i;
    }
    return m == need ? m : 0;
}
/* fnfield-struct-handed-on-still-leaks (`pickp`): set while the walk answers
 * for the CPS reap (elab_fnfield_init_is_fresh_reaped): a generic that
 * performs before it hands back its argument still hands it back. */
static bool g_fnfield_fresh_reaped = false;
static bool fnfield_fresh_walk(const Expr *e, bool tail, Binding **params,
                               uint32_t n_params, uint32_t *need,
                               const Expr *fn_body, int depth);
/* closure-stored-beyond-its-let-has-no-owner: is every value clause body `e`
 * of a deep `handle` can produce fresh?  A `(resume k v)` of the clause's own
 * `k` in a tail position is the value the resumed body goes on to produce --
 * the handle's result again -- so it is fresh when the body is, which the
 * caller has checked.  Anything else is asked as any other value is. */
static bool fnfield_clause_fresh(const Expr *e, const Binding *k, bool tail,
                                 Binding **params, uint32_t n_params, uint32_t *need,
                                 const Expr *fn_body, int depth) {
    if (!e || depth > 64) return false;
    switch (e->kind) {
        case EX_ASCRIBE:
            return fnfield_clause_fresh(e->as.ascribe_.inner, k, tail, params, n_params,
                                        need, fn_body, depth + 1);
        case EX_DO:
            return e->as.do_.n > 0 &&
                   fnfield_clause_fresh(e->as.do_.items[e->as.do_.n - 1], k, tail,
                                        params, n_params, need, fn_body, depth + 1);
        case EX_LET:
        case EX_LETREC:
            return fnfield_clause_fresh(e->as.let_.body, k, tail, params, n_params,
                                        need, fn_body, depth + 1);
        case EX_IF:
            return e->as.if_.else_or_null &&
                   fnfield_clause_fresh(e->as.if_.then_, k, tail, params, n_params,
                                        need, fn_body, depth + 1) &&
                   fnfield_clause_fresh(e->as.if_.else_or_null, k, tail, params,
                                        n_params, need, fn_body, depth + 1);
        case EX_MATCH:
            if (e->as.match_.n_arms == 0) return false;
            for (uint32_t i = 0; i < e->as.match_.n_arms; i++)
                if (!fnfield_clause_fresh(e->as.match_.arms[i].body, k, tail, params,
                                          n_params, need, fn_body, depth + 1))
                    return false;
            return true;
        case EX_RESUME: {
            const Expr *kv = e->as.resume_.resume ? e->as.resume_.resume->k : NULL;
            while (kv && kv->kind == EX_ASCRIBE) kv = kv->as.ascribe_.inner;
            return k && kv && kv->kind == EX_VAR && kv->as.var.binding == k;
        }
        default:
            return fnfield_fresh_walk(e, tail, params, n_params, need, fn_body,
                                      depth + 1);
    }
}

bool elab_owned_take_hands_over(const Expr *x);
static bool fnfield_fresh_walk(const Expr *e, bool tail, Binding **params,
                               uint32_t n_params, uint32_t *need,
                               const Expr *fn_body, int depth) {
    if (!e || depth > 64) return false;
    /* owned-containers-plan P7: a take of a struct a container owned
     * (vec-pop!, mutmap-take!, ...) hands the caller its closures. */
    if (g_opt_owned_containers && elab_owned_take_hands_over(e)) return true;
    switch (e->kind) {
        /* fnfield-struct-handed-on-still-leaks (idg2): a carrier reinterpret
         * hands the same word on -- a generic's call of another generic. */
        case EX_REINTERPRET:
            if (e->as.reinterpret_.retain) return false;
            return fnfield_fresh_walk(e->as.reinterpret_.expr, tail, params, n_params, need,
                                      fn_body, depth + 1);
        /* closure-stored-beyond-its-let-has-no-owner: a deep `handle`'s value
         * is its body's or one of its clauses' (fnfield_clause_fresh). */
        case EX_HANDLE: {
            const HandleExpr *h = e->as.handle_.handle;
            if (!h || !h->body || h->shallow) return false;
            if (!fnfield_fresh_walk(h->body, tail, params, n_params, need, fn_body,
                                    depth + 1))
                return false;
            for (uint8_t i = 0; i < h->n_cases; i++)
                if (!fnfield_clause_fresh(h->cases[i].body, h->cases[i].k_binding, tail,
                                          params, n_params, need, fn_body, depth + 1))
                    return false;
            return true;
        }
        case EX_ASCRIBE:
            return fnfield_fresh_walk(e->as.ascribe_.inner, tail, params, n_params,
                                      need, fn_body, depth + 1);
        case EX_DO:
            return e->as.do_.n > 0 &&
                   fnfield_fresh_walk(e->as.do_.items[e->as.do_.n - 1], tail, params,
                                      n_params, need, fn_body, depth + 1);
        case EX_LET:
        case EX_LETREC: {
            uint32_t need0 = need ? *need : 0;
            if (fnfield_fresh_walk(e->as.let_.body, tail, params, n_params, need,
                                   fn_body, depth + 1))
                return true;
            if (need) *need = need0;
            /* fnfield-struct-handed-on-still-leaks (idg3): `(let [y (idg2 x)]
             * y)` -- the value is a binding of this `let` that nothing else
             * names, so it is whatever that binding's init is. */
            if (e->kind != EX_LET) return false;
            const Expr *t = e->as.let_.body;
            while (t && (t->kind == EX_ASCRIBE || (t->kind == EX_DO && t->as.do_.n > 0)))
                t = t->kind == EX_ASCRIBE ? t->as.ascribe_.inner
                                          : t->as.do_.items[t->as.do_.n - 1];
            const Binding *y = (t && t->kind == EX_VAR) ? t->as.var.binding : NULL;
            if (!y || y->is_mut || y->is_mut_cell || y->is_global || y->is_param)
                return false;
            for (uint32_t j = 0; j < e->as.let_.n; j++) {
                if (e->as.let_.bindings[j].binding != y) continue;
                FnfieldUseUd u = { y, 0 };
                (void)fnfield_use_visit(e->as.let_.body, &u);
                for (uint32_t k = 0; k < e->as.let_.n; k++)
                    if (u.n <= 1 && e->as.let_.bindings[k].init)
                        (void)fnfield_use_visit(e->as.let_.bindings[k].init, &u);
                if (u.n != 1) return false;
                return fnfield_fresh_walk(e->as.let_.bindings[j].init, false, params,
                                          n_params, need, fn_body, depth + 1);
            }
            return false;
        }
        case EX_IF:
            return e->as.if_.else_or_null &&
                   fnfield_fresh_walk(e->as.if_.then_, tail, params, n_params, need,
                                      fn_body, depth + 1) &&
                   fnfield_fresh_walk(e->as.if_.else_or_null, tail, params, n_params,
                                      need, fn_body, depth + 1);
        case EX_MATCH:
            if (e->as.match_.n_arms == 0) return false;
            for (uint32_t i = 0; i < e->as.match_.n_arms; i++)
                if (!fnfield_fresh_walk(e->as.match_.arms[i].body, tail, params,
                                        n_params, need, fn_body, depth + 1))
                    return false;
            return true;
        case EX_VAR: {
            const Binding *b = e->as.var.binding;
            if (!b) return false;
            for (uint32_t i = 0; params && need && i < n_params && i < 32; i++) {
                if (params[i] != b) continue;
                /* (a type variable's copy question is the caller's: its
                 * argument check reads the instantiated struct) */
                if (b->type.kind != TY_TYVAR && fnfield_struct_is_copy(b->type))
                    return false;
                *need |= (1u << i);
                return true;
            }
            if (!b->fnfield_owner) return false;
            /* fnfield-read-out-of-owning-struct-freed-with-it: the stamp walk
             * hands the caller this local's closures, so nothing but the
             * result may keep them -- `(set! saved (.handler h))` before
             * returning `h` would leave `saved` holding what the caller
             * frees. */
            if (fn_body && !fnfield_struct_leaves_only_as_result(fn_body, b))
                return false;
            if (!fnfield_struct_is_copy(b->type)) return true;
            return tail && !b->drops_fn_fields;
        }
        case EX_CALL: {
            const CtorDef *ctor = e->as.call_.ctor;
            if (ctor) {
                const AdtDef *ad = elab_byval_drop_adt(e->type);
                if (!ad || ad->ctors[0] != ctor ||
                    e->as.call_.n_args != ctor->n_fields)
                    return false;
                for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
                    if (!elab_field_is_boxed_fnfield(ctor, fi)) continue;
                    /* closure-stored-beyond-its-let-has-no-owner: a lambda
                     * moved into THIS call is the call's own. */
                    const Expr *mv = fnfield_peel_handback(e->as.call_.args[fi], NULL);
                    if (mv && mv->kind == EX_VAR && mv->as.var.binding &&
                        mv->as.var.binding->fnfield_moved_into == e)
                        continue;
                    if (!fnfield_closure_is_fresh(e->as.call_.args[fi], params,
                                                  n_params, need, fn_body))
                        return false;
                }
                return true;
            }
            const Binding *fb = e->as.call_.fn_binding;
            if (!fb || e->as.call_.dict_arg) return false;
            if (fb->returns_fresh_fnfield) return true;
            uint32_t m = fb->fresh_fnfield_via_param_mask;
            /* fnfield-struct-handed-on-still-leaks (a3): a generic identity,
             * `(idg o)`, hands back the struct it is given -- but a generic
             * body is not move-checked at its type variable, so it may also
             * have stored it: only the parameters it keeps nowhere but its
             * result count (resalias_fnfield_param_mask). */
            if (fnfield_fn_returns_tyvar(fb))
                m &= g_fnfield_fresh_reaped ? fb->resalias_fnfield_reaped_param_mask
                                            : fb->resalias_fnfield_param_mask;
            if (!m) return false;
            for (uint32_t i = 0; i < 32; i++) {
                if (!(m & (1u << i))) continue;
                if (i >= e->as.call_.n_args) return false;
                const Expr *arg = e->as.call_.args[i];
                bool fn_param = fb->type.kind == TY_FN && i < fb->type.as.fn.arity &&
                                fb->type.as.fn.arg_kinds &&
                                fb->type.as.fn.arg_kinds[i] == TY_FN;
                /* closure-stored-beyond-its-let-has-no-owner: a lambda moved
                 * into THIS call (fnfield_decide_far_move) is the call's own. */
                const Expr *mv = fn_param ? arg : NULL;
                while (mv && mv->kind == EX_ASCRIBE) mv = mv->as.ascribe_.inner;
                if (mv && mv->kind == EX_VAR && mv->as.var.binding &&
                    mv->as.var.binding->fnfield_moved_into == e)
                    continue;
                bool ok = fn_param
                    ? fnfield_closure_is_fresh(arg, params, n_params, need, fn_body)
                    : fnfield_fresh_walk(arg, false, params, n_params, need,
                                         fn_body, depth + 1);
                if (!ok) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

/* let-bound-closure-shared-with-fnfield-struct-leaks: does constructor call
 * `c` hold closure parameter `p` in a boxed fn-field, directly or through a
 * fresh fat box over it? */
static bool fnfield_ctor_holds_param(const Expr *c, const Binding *p) {
    while (c && c->kind == EX_ASCRIBE) c = c->as.ascribe_.inner;
    if (!c || c->kind != EX_CALL || !c->as.call_.ctor) return false;
    const CtorDef *ctor = c->as.call_.ctor;
    const AdtDef *ad = elab_byval_drop_adt(c->type);
    if (!ad || ad->ctors[0] != ctor || c->as.call_.n_args != ctor->n_fields)
        return false;
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
        if (!elab_field_is_boxed_fnfield(ctor, fi)) continue;
        const Expr *a = c->as.call_.args[fi];
        while (a) {
            if (a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
            else if (a->kind == EX_POLY_TO_FAT) a = a->as.poly_to_fat_.inner;
            else if (a->kind == EX_POLY_WRAP) a = a->as.poly_wrap_.inner;
            else break;
        }
        if (a && a->kind == EX_VAR && a->as.var.binding == p) return true;
    }
    return false;
}
typedef struct { const Binding *b; const Expr *init; } FnfieldFindInit;
static bool fnfield_find_init_visit(const Expr *x, void *ud) {
    FnfieldFindInit *f = (FnfieldFindInit *)ud;
    if (!x) return false;
    if (x->kind == EX_LET || x->kind == EX_LETREC)
        for (uint32_t i = 0; i < x->as.let_.n; i++)
            if (x->as.let_.bindings[i].binding == f->b) {
                f->init = x->as.let_.bindings[i].init;
                return true;
            }
    return cps_visit_children(x, fnfield_find_init_visit, ud);
}
/* Is a tail value of `body` the struct holding `p`: a constructor call, or a
 * local bound to one that leaves only as the result? */
static bool fnfield_tail_holds_param(const Expr *t, const Binding *p,
                                     const Expr *body, int depth) {
    if (!t || depth > 64) return false;
    switch (t->kind) {
        case EX_ASCRIBE:
            return fnfield_tail_holds_param(t->as.ascribe_.inner, p, body, depth + 1);
        case EX_DO:
            return t->as.do_.n > 0 &&
                   fnfield_tail_holds_param(t->as.do_.items[t->as.do_.n - 1], p,
                                            body, depth + 1);
        case EX_LET:
        case EX_LETREC:
            return fnfield_tail_holds_param(t->as.let_.body, p, body, depth + 1);
        case EX_IF:
            return fnfield_tail_holds_param(t->as.if_.then_, p, body, depth + 1) ||
                   fnfield_tail_holds_param(t->as.if_.else_or_null, p, body, depth + 1);
        case EX_MATCH:
            for (uint32_t i = 0; i < t->as.match_.n_arms; i++)
                if (fnfield_tail_holds_param(t->as.match_.arms[i].body, p, body,
                                             depth + 1))
                    return true;
            return false;
        case EX_CALL: {
            if (t->as.call_.ctor) return fnfield_ctor_holds_param(t, p);
            /* `(defn wrap-wrap [f] (wrap f))`: handed on to a function whose
             * result holds it the same way. */
            const Binding *fb = t->as.call_.fn_binding;
            if (!fb || t->as.call_.fn_expr || t->as.call_.dict_arg ||
                !fb->fnfield_ret_param_mask)
                return false;
            for (uint32_t i = 0; i < t->as.call_.n_args && i < 32; i++) {
                if (!(fb->fnfield_ret_param_mask & (1u << i))) continue;
                const Expr *a = t->as.call_.args[i];
                while (a) {
                    if (a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
                    else if (a->kind == EX_POLY_WRAP) a = a->as.poly_wrap_.inner;
                    else break;
                }
                if (a && a->kind == EX_VAR && a->as.var.binding == p) return true;
            }
            return false;
        }
        case EX_VAR: {
            const Binding *h = t->as.var.binding;
            if (!h || h->is_param || h->is_global || h->is_mut) return false;
            FnfieldFindInit f = { h, NULL };
            fnfield_find_init_visit(body, &f);
            if (!f.init || !fnfield_ctor_holds_param(f.init, p)) return false;
            return fnfield_struct_leaves_only_as_result(body, h);
        }
        default:
            return false;
    }
}
/* Every mention of `b`, a call of it included (`(b x)` carries it in the
 * call's fn_binding, which the use count above leaves out on purpose), and
 * how many of them are such a call. */
typedef struct { const Binding *b; int n; int calls; } FnfieldCallUseUd;
static bool fnfield_call_use_visit(const Expr *x, void *ud) {
    FnfieldCallUseUd *u = (FnfieldCallUseUd *)ud;
    if (x->kind == EX_CALL && x->as.call_.fn_binding == u->b) {
        u->n++;
        u->calls++;
    }
    switch (x->kind) {
        case EX_VAR: case EX_CLOSURE: case EX_FN_DEF: case EX_DEFER:
        case EX_INLINE_C: case EX_SET: {
            FnfieldUseUd uu = { u->b, 0 };
            (void)fnfield_use_visit(x, &uu);
            u->n += uu.n;
            if (x->kind == EX_VAR || x->kind == EX_CLOSURE || x->kind == EX_FN_DEF)
                return false;
            break;
        }
        default:
            break;
    }
    return cps_visit_children(x, fnfield_call_use_visit, ud);
}

/* closure-stored-beyond-its-let-has-no-owner: the mention of `p` through
 * which constructor call `c` holds it (fnfield_ctor_holds_param), or NULL. */
static const Expr *fnfield_ctor_param_node(const Expr *c, const Binding *p) {
    while (c && c->kind == EX_ASCRIBE) c = c->as.ascribe_.inner;
    if (!c || c->kind != EX_CALL || !c->as.call_.ctor) return NULL;
    const CtorDef *ctor = c->as.call_.ctor;
    const AdtDef *ad = elab_byval_drop_adt(c->type);
    if (!ad || ad->ctors[0] != ctor || c->as.call_.n_args != ctor->n_fields) return NULL;
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
        if (!elab_field_is_boxed_fnfield(ctor, fi)) continue;
        const Expr *a = c->as.call_.args[fi];
        while (a) {
            if (a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
            else if (a->kind == EX_POLY_TO_FAT) a = a->as.poly_to_fat_.inner;
            else if (a->kind == EX_POLY_WRAP) a = a->as.poly_wrap_.inner;
            else break;
        }
        if (a && a->kind == EX_VAR && a->as.var.binding == p) return a;
    }
    return NULL;
}
/* Every mention of `p` through which a tail value of `body` holds it, as
 * fnfield_tail_holds_param finds one -- on EVERY branch, not the first:
 * `(if c (borrowed k f) (direct k f))` holds `f` through two mentions, one
 * per path.  Distinct nodes only; false when the walk gives up. */
#define FNFIELD_HOLD_MAX 16
typedef struct { const Expr *v[FNFIELD_HOLD_MAX]; uint32_t n; bool full; } FnfieldHolds;
static void fnfield_hold_add(FnfieldHolds *h, const Expr *x) {
    if (!x) return;
    for (uint32_t i = 0; i < h->n; i++) if (h->v[i] == x) return;
    if (h->n < FNFIELD_HOLD_MAX) h->v[h->n++] = x; else h->full = true;
}
static void fnfield_tail_hold_nodes(const Expr *t, const Binding *p, const Expr *body,
                                    FnfieldHolds *h, int depth) {
    if (!t || depth > 64) return;
    switch (t->kind) {
        case EX_ASCRIBE:
            fnfield_tail_hold_nodes(t->as.ascribe_.inner, p, body, h, depth + 1);
            return;
        case EX_DO:
            if (t->as.do_.n > 0)
                fnfield_tail_hold_nodes(t->as.do_.items[t->as.do_.n - 1], p, body, h, depth + 1);
            return;
        case EX_LET: case EX_LETREC:
            fnfield_tail_hold_nodes(t->as.let_.body, p, body, h, depth + 1);
            return;
        case EX_IF:
            fnfield_tail_hold_nodes(t->as.if_.then_, p, body, h, depth + 1);
            fnfield_tail_hold_nodes(t->as.if_.else_or_null, p, body, h, depth + 1);
            return;
        case EX_MATCH:
            for (uint32_t i = 0; i < t->as.match_.n_arms; i++)
                fnfield_tail_hold_nodes(t->as.match_.arms[i].body, p, body, h, depth + 1);
            return;
        case EX_CALL: {
            if (t->as.call_.ctor) { fnfield_hold_add(h, fnfield_ctor_param_node(t, p)); return; }
            const Binding *fb = t->as.call_.fn_binding;
            if (!fb || t->as.call_.fn_expr || t->as.call_.dict_arg ||
                !fb->fnfield_ret_param_mask)
                return;
            for (uint32_t i = 0; i < t->as.call_.n_args && i < 32; i++) {
                if (!(fb->fnfield_ret_param_mask & (1u << i))) continue;
                const Expr *a = t->as.call_.args[i];
                while (a) {
                    if (a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
                    else if (a->kind == EX_POLY_WRAP) a = a->as.poly_wrap_.inner;
                    else break;
                }
                if (a && a->kind == EX_VAR && a->as.var.binding == p) fnfield_hold_add(h, a);
            }
            return;
        }
        case EX_VAR: {
            const Binding *hb = t->as.var.binding;
            if (!hb || hb->is_param || hb->is_global || hb->is_mut) return;
            FnfieldFindInit f = { hb, NULL };
            fnfield_find_init_visit(body, &f);
            const Expr *node = f.init ? fnfield_ctor_param_node(f.init, p) : NULL;
            if (node && fnfield_struct_leaves_only_as_result(body, hb))
                fnfield_hold_add(h, node);
            return;
        }
        default:
            return;
    }
}
/* Binding.fnfield_ret_param_mask for a body over `params`. */
static uint32_t fnfield_ret_param_mask_of(Binding **params, uint32_t n_params,
                                          const Expr *body) {
    if (!params || !body || expr_contains_inline_c_block(body)) return 0;
    uint32_t m = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++) {
        const Binding *p = params[i];
        /* a closure parameter: fn-typed, or the poly carrier one rides */
        if (!p || p->is_mut || !(p->type.kind == TY_FN || p->is_poly_fn)) continue;
        FnfieldUseUd u = { p, 0 };
        fnfield_use_visit(body, &u);
        if (u.n == 1) {
            if (fnfield_tail_holds_param(body, p, body, 0)) m |= 1u << i;
            continue;
        }
        /* closure-stored-beyond-its-let-has-no-owner: named more than once,
         * but every mention is one through which a tail holds it -- one per
         * path of an `if` or a `match`.  fnfield_use_visit stops counting
         * once it passes 1, so count every mention here. */
        if (u.n < 2) continue;
        FnfieldCallUseUd all = { p, 0, 0 };
        fnfield_call_use_visit(body, &all);
        if (all.calls != 0) continue;
        FnfieldHolds h;
        memset(&h, 0, sizeof h);
        fnfield_tail_hold_nodes(body, p, body, &h, 0);
        if (!h.full && h.n >= 2 && (int)h.n == all.n) m |= 1u << i;
    }
    return m;
}

/* closure-stored-beyond-its-let-has-no-owner (a parameter the callee's result
 * takes over): does evaluating `x` return exactly once, to its own
 * continuation?
 *
 * The question a caller asks before it hands a lambda's env to the struct a
 * constructor function returned.  A body that could perform, or reach a
 * re-entrant continuation (`call/cc` is inline C), may return twice: two
 * structs, each with a box over the one env, and two frees of it.  So the walk
 * admits only what plainly cannot: values, constructors, lambdas, the control
 * forms over those, printing and arithmetic, anything proven pure
 * (rt_expr_is_pure), a static call of a global Turmeric defn whose own body
 * passes, and a direct call of one of the function's own parameters (recorded
 * in `called_params`: the caller checks what it passed there).  Any other
 * call through a value, a dictionary or a rank-2 parameter, an inline-C body,
 * a `perform`, a loop and every form not listed answer no.  Recursion is assumed to pass (a greatest
 * fixed point: a "no" only ever enters through a concrete leaf). */
#define FNFIELD_ONCE_DEPTH 16
typedef struct {
    const Binding *stack[FNFIELD_ONCE_DEPTH];
    uint32_t       depth;
    int            budget;
    /* The function whose body the walk started in, and which of its
     * parameters that body calls directly: `(f 1)` returns once exactly when
     * the argument the caller passed does, which the caller checks. */
    const FnDef   *root;
    uint32_t       called_params;
} FnfieldOnce;
static bool fnfield_returns_once(FnfieldOnce *o, const Expr *x) {
    if (!x) return true;
    if (--o->budget < 0) return false;
    switch (x->kind) {
        case EX_NIL_LIT: case EX_BOOL_LIT: case EX_INT_LIT: case EX_FLOAT_LIT:
        case EX_CSTR_LIT: case EX_SYM_LIT: case EX_VAR: case EX_CLOSURE:
            return true;
        case EX_ASCRIBE:     return fnfield_returns_once(o, x->as.ascribe_.inner);
        case EX_POLY_TO_FAT: return fnfield_returns_once(o, x->as.poly_to_fat_.inner);
        case EX_POLY_WRAP:   return fnfield_returns_once(o, x->as.poly_wrap_.inner);
        case EX_FN_TO_FAT:   return fnfield_returns_once(o, x->as.fn_to_fat_.inner);
        case EX_GET_FIELD:   return fnfield_returns_once(o, x->as.get_field_.struct_expr);
        case EX_DO:
            for (uint32_t i = 0; i < x->as.do_.n; i++)
                if (!fnfield_returns_once(o, x->as.do_.items[i])) return false;
            return true;
        case EX_LET:
            for (uint32_t i = 0; i < x->as.let_.n; i++)
                if (!fnfield_returns_once(o, x->as.let_.bindings[i].init)) return false;
            return fnfield_returns_once(o, x->as.let_.body);
        case EX_IF:
            return fnfield_returns_once(o, x->as.if_.cond) &&
                   fnfield_returns_once(o, x->as.if_.then_) &&
                   fnfield_returns_once(o, x->as.if_.else_or_null);
        case EX_MATCH:
            if (!fnfield_returns_once(o, x->as.match_.scrutinee)) return false;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (!fnfield_returns_once(o, x->as.match_.arms[i].guard) ||
                    !fnfield_returns_once(o, x->as.match_.arms[i].body))
                    return false;
            return true;
        /* Printing, and the arithmetic the purity walk admits, over operands
         * that return once. */
        case EX_BUILTIN: {
            if (!x->as.builtin.spec) return false;
            switch (x->as.builtin.spec->shape) {
                case BS_PRINTLN_INT: case BS_PRINTLN_FLOAT: case BS_PRINTLN_BOOL:
                case BS_PRINTLN_CSTR: case BS_PRINTLN_UINT: case BS_PRINTLN_FLOAT32:
                case BS_BIN_INFIX: case BS_VARIADIC_FOLD: case BS_PREFIX_UNARY:
                case BS_AND_SC: case BS_OR_SC: case BS_DIV_CHECK:
                    break;
                default:
                    return false;
            }
            for (uint32_t i = 0; i < x->as.builtin.n; i++)
                if (!fnfield_returns_once(o, x->as.builtin.args[i])) return false;
            return true;
        }
        case EX_CALL: {
            for (uint32_t i = 0; i < x->as.call_.n_args; i++)
                if (!fnfield_returns_once(o, x->as.call_.args[i])) return false;
            if (x->as.call_.ctor) return !x->as.call_.fn_expr && !x->as.call_.dict_arg;
            /* A direct call of one of the root function's own parameters,
             * written in its own body: as good as the argument is. */
            if (o->root && o->depth == 1 && !x->as.call_.fn_expr && !x->as.call_.dict_arg &&
                x->as.call_.fn_binding && x->as.call_.fn_binding->is_param) {
                for (uint32_t i = 0; i < o->root->n_params && i < 32; i++)
                    if (o->root->params[i] == x->as.call_.fn_binding) {
                        o->called_params |= 1u << i;
                        return true;
                    }
                return false;
            }
            if (x->as.call_.fn_expr || x->as.call_.dict_arg || x->as.call_.is_poly_call ||
                !call_dispatch_is_static(x))
                return false;
            const Binding *fb = x->as.call_.fn_binding;
            if (!fb || !fb->is_global || fb->body_is_inline_c) return false;
            const FnDef *fd = fb->source_fn_def;
            if (!fd || !fd->body) return false;
            for (uint32_t i = 0; i < o->depth; i++)
                if (o->stack[i] == fb) return true;
            if (o->depth >= FNFIELD_ONCE_DEPTH) return false;
            o->stack[o->depth++] = fb;
            bool ok = fnfield_returns_once(o, fd->body);
            o->depth--;
            return ok;
        }
        default:
            return rt_expr_is_pure(x);
    }
}

/* A call of global Turmeric defn `fb` returns exactly once -- provided each
 * parameter in `*called` (the ones its body calls directly; none admitted when
 * `called` is NULL) is handed a function that does. */
static bool fnfield_callee_returns_once(const Binding *fb, uint32_t *called) {
    if (called) *called = 0;
    if (!fb || !fb->is_global || fb->body_is_inline_c) return false;
    const FnDef *fd = fb->source_fn_def;
    if (!fd || !fd->body) return false;
    FnfieldOnce o;
    memset(&o, 0, sizeof o);
    o.stack[o.depth++] = fb;
    o.budget = 2048;
    o.root = called ? fd : NULL;
    if (!fnfield_returns_once(&o, fd->body)) return false;
    if (called) *called = o.called_params;
    return true;
}
/* Does calling the function value `a` -- a lambda, a `let`-bound lambda or a
 * global defn -- return exactly once?  Its body may call nothing it was
 * handed. */
static bool fnfield_fn_value_returns_once(const Expr *a) {
    while (a && (a->kind == EX_ASCRIBE || a->kind == EX_POLY_WRAP ||
                 a->kind == EX_FN_TO_FAT || a->kind == EX_POLY_TO_FAT))
        a = a->kind == EX_ASCRIBE     ? a->as.ascribe_.inner
          : a->kind == EX_POLY_WRAP   ? a->as.poly_wrap_.inner
          : a->kind == EX_FN_TO_FAT   ? a->as.fn_to_fat_.inner
                                      : a->as.poly_to_fat_.inner;
    if (!a) return false;
    const FnDef *fd = NULL;
    if (a->kind == EX_CLOSURE && a->as.closure_.closure) {
        fd = a->as.closure_.closure->fn;
    } else if (a->kind == EX_VAR && a->as.var.binding) {
        const Binding *b = a->as.var.binding;
        if (b->is_global) return fnfield_callee_returns_once(b, NULL);
        if (b->is_param || b->is_mut || b->is_mut_cell || !b->closure_fn_binding)
            return false;
        fd = b->closure_fn_binding->source_fn_def;
    }
    if (!fd || !fd->body) return false;
    FnfieldOnce o;
    memset(&o, 0, sizeof o);
    o.budget = 2048;
    return fnfield_returns_once(&o, fd->body);
}

/* closure-stored-beyond-its-let-has-no-owner (fix direction 5, the caller's
 * half): does the struct that call `c` returns take closure argument `i` over?
 *
 *     (defn wrap [f : (fn [int] int)] : Holder (Holder f 1))
 *     (wrap (fn [x : int] : int (+ x k)))
 *
 * `wrap` keeps `f` nowhere but the struct it returns
 * (Binding.fnfield_ret_param_mask), behind the re-pack box a `(fn ...)`
 * parameter is stored through.  That box is the struct's own, and it owned
 * nothing: the env stayed "the caller's", and a lambda written at the call
 * has no binder to be the caller.  So when the argument is a fresh lambda,
 * the caller hands its env to that box after the call (the emitter's
 * adopt_pending), and the struct's owner frees both.
 *
 * Yes when:
 *   - `c` is a static call of a global Turmeric defn, not variadic, whose
 *     result is a by-value struct with a boxed closure field;
 *   - the callee's result holds parameter `i` and nothing else of the callee
 *     does (the mask; a body with inline C has none);
 *   - the callee does not merely call it (nonretain_param_mask: the let hoist
 *     frees that argument already);
 *   - the callee returns exactly once (fnfield_returns_once), so one call
 *     cannot leave two boxes over one env.
 *
 * The emitter adds what only it knows: the argument is a capturing lambda
 * literal, and the handle it finds in the result is a re-pack box holding
 * that env (checked at run time; a `^fat` parameter is stored as the handle
 * itself, which the struct already owns through
 * fresh_fnfield_via_param_mask). */
bool elab_call_result_takes_closure_arg(const Expr *c, uint32_t i) {
    while (c && c->kind == EX_ASCRIBE) c = c->as.ascribe_.inner;
    if (!c || c->kind != EX_CALL || c->as.call_.ctor || c->as.call_.fn_expr ||
        c->as.call_.dict_arg || c->as.call_.is_poly_call || i >= 32 ||
        i >= c->as.call_.n_args || !call_dispatch_is_static(c))
        return false;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global || fb->body_is_inline_c || fb->type.kind != TY_FN ||
        fb->type.as.fn.is_variadic)
        return false;
    const FnDef *fd = fb->source_fn_def;
    if (!fd || !fd->body || !fd->params || fd->n_params != c->as.call_.n_args)
        return false;
    if (!(fb->fnfield_ret_param_mask & (1u << i)) ||
        (fb->nonretain_param_mask & (1u << i)))
        return false;
    /* owned-containers-plan P6: a consumed parameter's env is owned by the
     * box the callee moved it into (poly_to_fat_.owns_env), not the struct. */
    if (g_opt_owned_containers && (fb->own_param_mask & (1u << i))) return false;
    /* Only a parameter carried as a { env, fn } pair is re-packed.  A `^fat`
     * one, or one of a type the backend passes as a fat handle, is stored as
     * the handle it is. */
    if (!fd->params[i] || fd->params[i]->is_fat || !fd->params[i]->is_poly_fn)
        return false;
    if (!elab_type_owns_boxed_fnfield(c->type)) return false;
    /* The callee may call the functions it was handed -- `(let [n (f 1)]
     * (Holder f n))` -- when each of those returns once too. */
    uint32_t called = 0;
    if (!fnfield_callee_returns_once(fb, &called)) return false;
    for (uint32_t j = 0; j < c->as.call_.n_args && j < 32; j++)
        if ((called & (1u << j)) && !fnfield_fn_value_returns_once(c->as.call_.args[j]))
            return false;
    return true;
}

bool elab_fnfield_init_is_fresh(const Expr *init) {
    return fnfield_fresh_walk(init, false, NULL, 0, NULL, NULL, 0);
}
/* ...the same question for the CPS backend's reap, which runs after every
 * resume: a callee that keeps the struct nowhere but its result, a `perform`
 * in its body aside (resalias_fnfield_reaped_param_mask), hands it back. */
static bool elab_fnfield_init_is_fresh_reaped(const Expr *init) {
    bool sv = g_fnfield_fresh_reaped;
    g_fnfield_fresh_reaped = true;
    bool r = fnfield_fresh_walk(init, false, NULL, 0, NULL, NULL, 0);
    g_fnfield_fresh_reaped = sv;
    return r;
}

typedef struct FnfieldPendingLet {
    struct FnfieldPendingLet *next;
    Binding    *b;
    const Expr *init;
    const Expr *scope;      /* the `let` to walk for copies, or NULL */
    bool        guards_ok;  /* every other condition for the free */
    bool        eager_owner;
} FnfieldPendingLet;
typedef struct FnfieldPendingParams {
    struct FnfieldPendingParams *next;
    Binding    *b;
    Binding   **params;
    uint32_t    n_params;
    const Expr *body;
    uint32_t    candidates;
    uint32_t    eager_mask;
    uint32_t    eager_resalias;
    uint32_t    eager_reaped;
    uint32_t    eager_resalias_reaped;
} FnfieldPendingParams;
typedef struct FnfieldPendingFn {
    struct FnfieldPendingFn *next;
    Binding    *b;
    Binding   **params;
    uint32_t    n_params;
    const Expr *body;
    bool        eager_fresh;
    uint32_t    eager_mask;
} FnfieldPendingFn;

void elab_fnfield_note_let(Elab *e, Binding *b, const Expr *init,
                           const Expr *scope, bool guards_ok) {
    if (!e || !e->arena || !b || !init) return;
    FnfieldPendingLet *n =
        (FnfieldPendingLet *)arena_alloc(e->arena, sizeof(FnfieldPendingLet));
    n->b = b;
    n->init = init;
    n->scope = scope;
    n->guards_ok = guards_ok;
    n->eager_owner = b->fnfield_owner;
    n->next = e->fnfield_pending_lets;
    e->fnfield_pending_lets = n;
}

/* closure-struct-handed-straight-to-reader-leaks: the temp a call binds a
 * fresh closure-owning struct argument to, `(call (Cb 2 (fn ..)))` read as
 * `(let [t (Cb 2 (fn ..))] (call t))` (elab_call.c), owns the struct's
 * closures exactly as that `let`'s binder would: its init gave them to it,
 * the call is a hand-off to a callee that frees none of them, and the escape
 * walk -- again at the end of the program, with every callee's masks in --
 * decides whether the callee keeps them.  `scope` is that `let`. */
void elab_fnfield_own_arg_temp(Elab *e, Binding *b, const Expr *init, const Expr *scope) {
    const AdtDef *ad = elab_byval_drop_adt(b->type);
    if (!ad || !scope || scope->kind != EX_LET || !elab_type_owns_boxed_fnfield(b->type))
        return;
    const Expr *body = scope->as.let_.body;
    b->fnfield_owner = elab_fnfield_init_is_fresh(init);
    bool guards_ok = false;
    if (fnfield_moves_are_call_args(body, b) && !is_binding_consumed(body, b) &&
        !fnfield_local_leaves_scope(body, b)) {
        const CtorDef *ctor = ad->ctors[0];
        for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
            if (!elab_field_is_boxed_fnfield(ctor, fi)) continue;
            if (is_field_consumed(body, b, fi)) continue;
            guards_ok = true;
            break;
        }
    }
    elab_fnfield_note_let(e, b, init, scope, guards_ok);
    if (guards_ok && b->fnfield_owner && !fnfield_struct_escapes(scope, b, init))
        b->drops_fn_fields = true;
    if (guards_ok && (b->fnfield_owner || elab_fnfield_init_is_fresh_reaped(init)) &&
        !fnfield_struct_escapes_reaped(scope, b, init))
        b->drops_fn_fields_reaped = true;
}

/* closure-stored-beyond-its-let-has-no-owner (a parameter the callee's result
 * takes over): mark every re-pack box written as a constructor's boxed
 * closure-field argument in `x` (poly_to_fat_.field_sink), so its header
 * names it and a caller can hand it an env.  Run over the body of a function
 * that returns a closure-owning struct. */
static bool fnfield_mark_field_boxes_visit(const Expr *x, void *ud) {
    if (x->kind == EX_CALL && x->as.call_.ctor) {
        const CtorDef *ctor = x->as.call_.ctor;
        for (uint32_t fi = 0; fi < x->as.call_.n_args && fi < ctor->n_fields; fi++) {
            if (!elab_field_is_boxed_fnfield(ctor, fi)) continue;
            Expr *a = x->as.call_.args[fi];
            while (a && a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
            if (a && a->kind == EX_POLY_TO_FAT) a->as.poly_to_fat_.field_sink = true;
        }
    }
    return cps_visit_children(x, fnfield_mark_field_boxes_visit, ud);
}

/* fn-param-boxed-into-returned-holder-kept (a lambda written at a sum factory
 * call): name the re-pack box a TAIL constructor of a by-value sum writes over
 * a closure parameter, `(defn mk [f] (B f))`, as fnfield_mark_field_boxes_visit
 * does for a struct, so a caller that minted a lambda's env for `f` can hand
 * it to the box (__tur_polybox_adopt).  The named header frees the box alone,
 * exactly as the NULL one it replaces. */
static void sum_mark_tail_repack_boxes(Expr *t, int depth) {
    while (t && t->kind == EX_ASCRIBE) t = t->as.ascribe_.inner;
    if (!t || depth > 64) return;
    switch (t->kind) {
        case EX_DO:
            if (t->as.do_.n > 0)
                sum_mark_tail_repack_boxes(t->as.do_.items[t->as.do_.n - 1], depth + 1);
            return;
        case EX_LET:
        case EX_LETREC:
            sum_mark_tail_repack_boxes(t->as.let_.body, depth + 1);
            return;
        case EX_IF:
            sum_mark_tail_repack_boxes(t->as.if_.then_, depth + 1);
            sum_mark_tail_repack_boxes(t->as.if_.else_or_null, depth + 1);
            return;
        case EX_MATCH:
            for (uint32_t i = 0; i < t->as.match_.n_arms; i++)
                sum_mark_tail_repack_boxes(t->as.match_.arms[i].body, depth + 1);
            return;
        case EX_CALL: {
            const CtorDef *c = t->as.call_.ctor;
            const AdtDef *ad = c ? c->adt : NULL;
            if (!ad || ad->is_heap || ad->is_opaque || ad->n_ctors < 2) return;
            for (uint32_t k = 0; k < t->as.call_.n_args; k++) {
                Expr *a = t->as.call_.args[k];
                while (a && a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
                if (!a || a->kind != EX_POLY_TO_FAT || a->as.poly_to_fat_.stack_ok) continue;
                const Expr *in = a->as.poly_to_fat_.inner;
                while (in && in->kind == EX_ASCRIBE) in = in->as.ascribe_.inner;
                if (in && in->kind == EX_VAR && in->as.var.binding &&
                    in->as.var.binding->is_param)
                    a->as.poly_to_fat_.field_sink = true;
            }
            return;
        }
        default:
            return;
    }
}

void elab_stamp_fnfield_freshness(Elab *e, Binding *b, Binding **params,
                                  uint32_t n_params, const Expr *body) {
    if (!b) return;
    if (body && !expr_subtree_has_inline_c(body)) sum_mark_tail_repack_boxes((Expr *)body, 0);
    b->returns_fresh_fnfield = false;
    b->fresh_fnfield_via_param_mask = 0;
    b->fnfield_ret_param_mask = 0;
    /* fnfield-struct-handed-on-still-leaks (a3): a function whose result is
     * a type variable may hand back a closure-owning struct it was given --
     * the parameters of that variable it returns.  Only that: it cannot
     * build one. */
    bool tyvar = fnfield_fn_returns_tyvar(b);
    if (!tyvar &&
        (b->type.kind != TY_FN || !b->type.as.fn.result_full_type ||
         !elab_type_owns_boxed_fnfield(*b->type.as.fn.result_full_type)))
        return;
    if (body && !tyvar) (void)fnfield_mark_field_boxes_visit(body, NULL);
    /* A self-recursive producer reads its own flag at the self-call: decide
     * it as a greatest fixed point, as elab_stamp_sum_freshness does. */
    uint32_t need = 0;
    b->returns_fresh_fnfield = true;
    bool fresh = fnfield_fresh_walk(body, true, params, n_params, &need, body, 0);
    b->returns_fresh_fnfield = false;
    if (!(fresh && need == 0)) {
        need = 0;
        fresh = fnfield_fresh_walk(body, true, params, n_params, &need, body, 0);
    }
    b->returns_fresh_fnfield = fresh && need == 0 && !tyvar;
    b->fresh_fnfield_via_param_mask = fresh ? (tyvar ? fnfield_tyvar_params(b, params, n_params, need) : need) : 0;
    b->fnfield_ret_param_mask = tyvar ? 0 : fnfield_ret_param_mask_of(params, n_params, body);
    if (e && e->arena && body) {
        FnfieldPendingFn *n =
            (FnfieldPendingFn *)arena_alloc(e->arena, sizeof(FnfieldPendingFn));
        n->b = b;
        n->params = params;
        n->n_params = n_params;
        n->body = body;
        n->eager_fresh = b->returns_fresh_fnfield;
        n->eager_mask = b->fresh_fnfield_via_param_mask;
        n->next = e->fnfield_pending_fns;
        e->fnfield_pending_fns = n;
    }
}

/* fnfield-owner-struct-copy-outlives-scope: which parameters of `b` are
 * closure-owning by-value structs its body only reads
 * (Binding.nonretain_fnfield_param_mask), or keeps nowhere but its result
 * (resalias_fnfield_param_mask)?  A type-variable parameter is a candidate
 * too -- `(defn ident [x] x)` hands back whatever struct it is given.  A
 * greatest fixed point, so a self-call that passes the parameter on does not
 * count against it: start with every candidate set and clear the bits the
 * walk contradicts.  A body with inline C keeps no bits -- C can store the
 * struct where no walk sees. */
static uint32_t fnfield_param_candidates(Binding **params, uint32_t n_params) {
    uint32_t m = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++)
        if (params[i] && (elab_type_owns_boxed_fnfield(params[i]->type) ||
                          params[i]->type.kind == TY_TYVAR))
            m |= 1u << i;
    return m;
}
static bool fnfield_param_refine(Binding *b, Binding **params, uint32_t n_params,
                                 const Expr *body) {
    bool changed = false;
    for (uint32_t i = 0; i < n_params && i < 32; i++) {
        uint32_t bit = 1u << i;
        if (!(b->resalias_fnfield_param_mask & bit) || !params[i]) continue;
        bool reads = false, result_only = false;
        fnfield_struct_param_uses(body, params[i], &reads, &result_only);
        if (!reads && (b->nonretain_fnfield_param_mask & bit)) {
            b->nonretain_fnfield_param_mask &= ~bit;
            changed = true;
        }
        if (!result_only) {
            b->resalias_fnfield_param_mask &= ~bit;
            b->nonretain_fnfield_param_mask &= ~bit;
            changed = true;
        }
    }
    return changed;
}
/* fnfield-struct-handed-on-still-leaks: the reaped mask's step, once
 * nonretain_fnfield_param_mask is settled.  Its candidates are the struct
 * parameters that mask clears (a type variable only ever hands its struct
 * back, which this mask does not model); a self-call reads the candidate. */
static bool fnfield_param_refine_reaped(Binding *b, Binding **params,
                                        uint32_t n_params, const Expr *body) {
    bool changed = false;
    for (uint32_t i = 0; i < n_params && i < 32; i++) {
        uint32_t bit = 1u << i;
        if (!(b->nonretain_fnfield_reaped_param_mask & bit) ||
            (b->nonretain_fnfield_param_mask & bit) || !params[i])
            continue;
        if (fnfield_struct_escapes_reaped(body, params[i], NULL)) {
            b->nonretain_fnfield_reaped_param_mask &= ~bit;
            changed = true;
        }
    }
    return changed;
}
/* ...and the reaped twin of resalias_fnfield_param_mask: the parameters
 * kept nowhere but the result when a `perform` is no escape. */
static bool fnfield_param_refine_resalias_reaped(Binding *b, Binding **params,
                                                 uint32_t n_params, const Expr *body) {
    bool changed = false;
    for (uint32_t i = 0; i < n_params && i < 32; i++) {
        uint32_t bit = 1u << i;
        if (!(b->resalias_fnfield_reaped_param_mask & bit) ||
            (b->resalias_fnfield_param_mask & bit) || !params[i])
            continue;
        if (!fnfield_struct_leaves_only_as_result(body, params[i])) {
            b->resalias_fnfield_reaped_param_mask &= ~bit;
            changed = true;
        }
    }
    return changed;
}
static uint32_t fnfield_reaped_candidates(Binding **params, uint32_t n_params,
                                          uint32_t cand) {
    uint32_t m = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++)
        if ((cand & (1u << i)) && params[i] && params[i]->type.kind != TY_TYVAR)
            m |= 1u << i;
    return m;
}
void elab_stamp_fnfield_param_mask(Elab *e, Binding *b, Binding **params,
                                   uint32_t n_params, const Expr *body) {
    if (!b) return;
    b->nonretain_fnfield_param_mask = 0;
    b->resalias_fnfield_param_mask = 0;
    b->nonretain_fnfield_reaped_param_mask = 0;
    b->resalias_fnfield_reaped_param_mask = 0;
    uint32_t cand = fnfield_param_candidates(params, n_params);
    if (!cand || !body || expr_contains_inline_c_block(body)) return;
    b->nonretain_fnfield_param_mask = cand;
    b->resalias_fnfield_param_mask = cand;
    for (int r = 0; r < 64 && fnfield_param_refine(b, params, n_params, body); r++)
        ;
    b->nonretain_fnfield_reaped_param_mask =
        b->nonretain_fnfield_param_mask | fnfield_reaped_candidates(params, n_params, cand);
    for (int r = 0; r < 64 && fnfield_param_refine_reaped(b, params, n_params, body); r++)
        ;
    b->resalias_fnfield_reaped_param_mask = cand;
    for (int r = 0; r < 64 &&
                    fnfield_param_refine_resalias_reaped(b, params, n_params, body); r++)
        ;
    if (e && e->arena) {
        FnfieldPendingParams *n =
            (FnfieldPendingParams *)arena_alloc(e->arena, sizeof(FnfieldPendingParams));
        n->b = b;
        n->params = params;
        n->n_params = n_params;
        n->body = body;
        n->candidates = cand;
        n->eager_mask = b->nonretain_fnfield_param_mask;
        n->eager_resalias = b->resalias_fnfield_param_mask;
        n->eager_reaped = b->nonretain_fnfield_reaped_param_mask;
        n->eager_resalias_reaped = b->resalias_fnfield_reaped_param_mask;
        n->next = e->fnfield_pending_params;
        e->fnfield_pending_params = n;
    }
}

/* closure-stored-beyond-its-let-has-no-owner: a `let`-bound lambda that ends
 * up in a struct which outlives the `let` has no owner -- the `let` may not
 * free it (the struct still calls it), and the struct did not mint it.  When
 * the struct is the lambda's ONLY destination, let it take the lambda over:
 *
 *     (let [cap (fn ...)          ;; binding i
 *           h   (Holder cap 1)]   ;; binding i+1: the only mention of cap
 *       (keep h))
 *
 * is then owned exactly as `(let [h (Holder (fn ...) 1)] (keep h))` is: `h`
 * is the owner (its init is fresh), frees it if no copy outlives its scope,
 * and hands it to the caller's binder when returned.  `cap`'s own free is off
 * (Binding.fnfield_moved_into), so one party frees it, never two.
 *
 * Exactly that equivalence is what is checked:
 *   - binding i is a lambda literal, binding i+1 a by-value constructor call
 *     with `cap` in exactly one boxed closure field;
 *   - nothing is evaluated between them that could perform: the
 *     constructor's other arguments are names, literals, lambdas or proven
 *     pure (rt_expr_is_pure: arithmetic, a call of a function that computes
 *     a value and touches nothing), so a multi-shot resume cannot run the
 *     constructor twice over one lambda;
 *   - the struct then owns `cap`'s field: as a whole when every other
 *     closure field is fresh too, else that field alone (partial ownership,
 *     Binding.fnfield_part_mask) beside a caller's closure;
 *   - `cap` is named nowhere else in the `let` -- not called, captured,
 *     rebound or `set!`;
 *   - `cap` escapes anyway, by the more permissive walk (a `perform` is
 *     not an escape on the CPS path): a struct that stays in the `let`
 *     already lets `cap`'s own `let` free it (EscAlias), and that is left
 *     alone. */
typedef struct FnfieldPendingMove {
    struct FnfieldPendingMove *next;
    const Expr *let;
    uint32_t    idx;
    const Expr *lam;   /* non-NULL: a capture candidate -- this lambda's env
                        * may own binding idx (closure_capture_can_be_owned) */
    const Expr *ctor;  /* non-NULL: `lam` is the first of the lambdas in this
                        * constructor (the `let`'s result) that capture the
                        * `^mut` cell binding idx (fnfield_decide_cell_share) */
    bool        far;   /* lambda binding idx, wherever its one mention is
                        * (fnfield_decide_far_move) */
    bool        cell1; /* `^mut` cell binding idx and its one capturing
                        * lambda, wherever that is (fnfield_decide_cell_single) */
} FnfieldPendingMove;

static const Expr *fnfield_peel_ascribe(const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    return x;
}
static bool fnfield_move_pure_arg(const Expr *a) {
    a = fnfield_peel_ascribe(a);
    if (!a) return false;
    switch (a->kind) {
        case EX_VAR: case EX_NIL_LIT: case EX_BOOL_LIT: case EX_INT_LIT:
        case EX_FLOAT_LIT: case EX_CSTR_LIT: case EX_SYM_LIT: case EX_CLOSURE:
            return true;
        case EX_FN_TO_FAT:
            return fnfield_move_pure_arg(a->as.fn_to_fat_.inner);
        case EX_POLY_TO_FAT:
            return fnfield_move_pure_arg(a->as.poly_to_fat_.inner);
        default:
            return false;
    }
}

static bool fnfield_lambda_captures(const Expr *x, const Binding *b) {
    if (!x || x->kind != EX_CLOSURE || !x->as.closure_.closure) return false;
    const struct Closure *cc = x->as.closure_.closure;
    for (uint32_t i = 0; i < cc->n_captures; i++)
        if (cc->captures[i] == b) return true;
    return false;
}
/* closure-stored-beyond-its-let-has-no-owner: the constructor call that is
 * `let`'s result (ascriptions and one-item `do`s peeled), or NULL. */
static const Expr *fnfield_let_result_ctor(const Expr *let) {
    const Expr *x = let->as.let_.body;
    for (int d = 0; x && d < 16; d++) {
        x = fnfield_peel_ascribe(x);
        if (x && x->kind == EX_DO && x->as.do_.n == 1) { x = x->as.do_.items[0]; continue; }
        break;
    }
    return (x && x->kind == EX_CALL && x->as.call_.ctor) ? x : NULL;
}
/* The index of binding `b` in `let`, or UINT32_MAX. */
static uint32_t fnfield_let_index_of(const Expr *let, const Binding *b) {
    for (uint32_t j = 0; b && j < let->as.let_.n; j++)
        if (let->as.let_.bindings[j].binding == b) return j;
    return UINT32_MAX;
}
/* Is binding j of `let` a lambda literal (a candidate to move)? */
static bool fnfield_let_binds_lambda(const Expr *let, uint32_t j) {
    const Binding *b = let->as.let_.bindings[j].binding;
    const Expr *init = fnfield_peel_ascribe(let->as.let_.bindings[j].init);
    return b && init && init->kind == EX_CLOSURE && b->type.kind == TY_FN &&
           !b->is_letrec_binding;
}
/* The smallest index of a lambda binding of `let` that constructor `c` names
 * as an argument, or UINT32_MAX. */
static uint32_t fnfield_body_ctor_first_lambda(const Expr *let, const Expr *c) {
    uint32_t first = UINT32_MAX;
    for (uint32_t a = 0; a < c->as.call_.n_args; a++) {
        const Expr *av = fnfield_peel_handback(c->as.call_.args[a], NULL);
        if (!av || av->kind != EX_VAR) continue;
        uint32_t j = fnfield_let_index_of(let, av->as.var.binding);
        if (j != UINT32_MAX && fnfield_let_binds_lambda(let, j) && j < first) first = j;
    }
    return first;
}

/* closure-stored-beyond-its-let-has-no-owner (a shared `^mut` cell): the
 * lambda in argument `fi` of constructor call `c` (the result of `let`) that
 * captures `cell` -- the argument itself, or the lambda a binding of `let`
 * named there was bound to (when `need_moved`, only one moved into `c`) --
 * or NULL. */
static const Expr *fnfield_field_cell_lambda(const Expr *let, const Expr *c, uint32_t fi,
                                             const Binding *cell, bool need_moved) {
    const Expr *a = fnfield_peel_ascribe(c->as.call_.args[fi]);
    if (!a) return NULL;
    if (a->kind == EX_CLOSURE) return fnfield_lambda_captures(a, cell) ? a : NULL;
    if (a->kind != EX_VAR || !let) return NULL;
    uint32_t j = fnfield_let_index_of(let, a->as.var.binding);
    if (j == UINT32_MAX || !fnfield_let_binds_lambda(let, j)) return NULL;
    if (need_moved && a->as.var.binding->fnfield_moved_into != c) return NULL;
    const Expr *init = fnfield_peel_ascribe(let->as.let_.bindings[j].init);
    return fnfield_lambda_captures(init, cell) ? init : NULL;
}
/* The first such lambda in field order, or NULL. */
static const Expr *fnfield_cell_share_first(const Expr *let, const Expr *c,
                                            const Binding *cell) {
    for (uint32_t fi = 0; fi < c->as.call_.n_args; fi++) {
        const Expr *l = fnfield_field_cell_lambda(let, c, fi, cell, false);
        if (l) return l;
    }
    return NULL;
}

/* Does a `let` in `x` bind anything from `h` -- an init that names it? */
typedef struct { const Binding *h; bool found; } FnfieldRebindUd;
static bool fnfield_rebind_visit(const Expr *x, void *ud) {
    FnfieldRebindUd *r = (FnfieldRebindUd *)ud;
    if (x->kind == EX_LET || x->kind == EX_LETREC) {
        for (uint32_t j = 0; j < x->as.let_.n && !r->found; j++) {
            FnfieldUseUd uu = { r->h, 0 };
            if (x->as.let_.bindings[j].init)
                (void)fnfield_use_visit(x->as.let_.bindings[j].init, &uu);
            if (uu.n > 0) r->found = true;
        }
        if (r->found) return true;
    }
    return cps_visit_children(x, fnfield_rebind_visit, ud);
}

/* The lambda literal that is `let`'s value -- through one-item `do`s and
 * nested `let`s whose inits cannot perform -- or whatever stands there. */
static const Expr *fnfield_let_result_lambda(const Expr *let) {
    const Expr *lam = let->as.let_.body;
    for (int d = 0; lam && d < 16; d++) {
        lam = fnfield_peel_ascribe(lam);
        if (lam && lam->kind == EX_DO && lam->as.do_.n == 1) {
            lam = lam->as.do_.items[0];
            continue;
        }
        if (lam && lam->kind == EX_LET) {
            bool pure = true;
            for (uint32_t j = 0; j < lam->as.let_.n; j++)
                if (!fnfield_move_pure_arg(lam->as.let_.bindings[j].init)) pure = false;
            if (!pure) return NULL;
            lam = lam->as.let_.body;
            continue;
        }
        break;
    }
    return lam;
}

void elab_fnfield_note_moves(Elab *e, const Expr *let) {
    if (!e || !e->arena || !let || let->kind != EX_LET || let->as.let_.n < 1) return;
    /* One candidate per `^mut` cell, for a single capturing lambda anywhere
     * (fnfield_decide_cell_single, decided after every other capture). */
    for (uint32_t i = 0; i < let->as.let_.n; i++) {
        const Binding *cb = let->as.let_.bindings[i].binding;
        if (!cb || !cb->is_mut_cell || cb->is_letrec_binding) continue;
        FnfieldPendingMove *n =
            (FnfieldPendingMove *)arena_alloc(e->arena, sizeof(FnfieldPendingMove));
        n->let = let;
        n->idx = i;
        n->lam = NULL;
        n->ctor = NULL;
        n->far = false;
        n->cell1 = true;
        n->next = e->fnfield_pending_moves;
        e->fnfield_pending_moves = n;
    }
    /* One candidate per lambda binding, for the destinations the two shapes
     * below do not cover (fnfield_decide_far_move, decided after them). */
    for (uint32_t i = 0; i < let->as.let_.n; i++) {
        if (!fnfield_let_binds_lambda(let, i)) continue;
        FnfieldPendingMove *n =
            (FnfieldPendingMove *)arena_alloc(e->arena, sizeof(FnfieldPendingMove));
        n->let = let;
        n->idx = i;
        n->lam = NULL;
        n->ctor = NULL;
        n->far = true;
        n->cell1 = false;
        n->next = e->fnfield_pending_moves;
        e->fnfield_pending_moves = n;
    }
    for (uint32_t i = 0; i + 1 < let->as.let_.n; i++) {
        const Binding *cb = let->as.let_.bindings[i].binding;
        const Expr *ci = fnfield_peel_ascribe(let->as.let_.bindings[i].init);
        const Expr *ni = fnfield_peel_ascribe(let->as.let_.bindings[i + 1].init);
        if (!cb || !ci || ci->kind != EX_CLOSURE || cb->type.kind != TY_FN) continue;
        if (!ni || ni->kind != EX_CALL || !ni->as.call_.ctor) continue;
        bool names = false;
        for (uint32_t a = 0; a < ni->as.call_.n_args; a++) {
            const Expr *av = fnfield_peel_handback(ni->as.call_.args[a], NULL);
            if (av && av->kind == EX_VAR && av->as.var.binding == cb) names = true;
        }
        if (!names) continue;
        FnfieldPendingMove *n =
            (FnfieldPendingMove *)arena_alloc(e->arena, sizeof(FnfieldPendingMove));
        n->let = let;
        n->idx = i;
        n->lam = NULL;
        n->ctor = NULL;
        n->far = false;
        n->cell1 = false;
        n->next = e->fnfield_pending_moves;
        e->fnfield_pending_moves = n;
    }
    /* ...and the constructor the `let` returns, holding lambdas bound by the
     * `let` -- `(let [f (fn ...) g (fn ...)] (Pair f g))`
     * (fnfield_decide_body_move). One entry for the `let`. */
    {
        const Expr *rc = fnfield_let_result_ctor(let);
        if (rc && fnfield_body_ctor_first_lambda(let, rc) != UINT32_MAX) {
            FnfieldPendingMove *n =
                (FnfieldPendingMove *)arena_alloc(e->arena, sizeof(FnfieldPendingMove));
            n->let = let;
            n->idx = fnfield_body_ctor_first_lambda(let, rc);
            n->lam = NULL;
            n->ctor = rc;
            n->far = false;
            n->cell1 = false;
            n->next = e->fnfield_pending_moves;
            e->fnfield_pending_moves = n;
        }
    }
    /* closure-stored-beyond-its-let-has-no-owner (env ownership): binding i a
     * lambda or a closure-owning struct, and the very next thing evaluated a
     * lambda literal that captures it -- binding i+1's init, or, for the last
     * binding, the `let`'s result (through nested `let`s whose inits cannot
     * perform). */
    for (uint32_t i = 0; i < let->as.let_.n; i++) {
        const Binding *cb = let->as.let_.bindings[i].binding;
        /* A `^mut` cell only as the last binding, captured by the `let`'s
         * result: the lambda takes it out of the `let`, so the cell's own
         * scope-end free (let_binding_mut_cell_freeable) can never fire. */
        bool cell = cb && cb->is_mut_cell && i + 1 == let->as.let_.n;
        if (!cb || !(cell || cb->type.kind == TY_FN ||
                     elab_type_owns_boxed_fnfield(cb->type) ||
                     emit_scp_capture_type(cb->type)))
            continue;
        /* Not a `letrec` member, and not a lambda that captures a sibling: two
         * members capturing each other would each own the other (a cycle, so
         * a double free). */
        if (cb->is_letrec_binding) continue;
        {
            const Expr *ci = fnfield_peel_ascribe(let->as.let_.bindings[i].init);
            bool knot = false;
            if (ci && ci->kind == EX_CLOSURE && ci->as.closure_.closure) {
                const struct Closure *kc = ci->as.closure_.closure;
                for (uint32_t ki = 0; ki < kc->n_captures && !knot; ki++)
                    for (uint32_t j = 0; j < let->as.let_.n; j++)
                        if (kc->captures[ki] == let->as.let_.bindings[j].binding)
                            knot = true;
            }
            if (knot) continue;
        }
        const Expr *lam = NULL;
        if (i + 1 < let->as.let_.n) {
            lam = fnfield_peel_ascribe(let->as.let_.bindings[i + 1].init);
            /* closure-sum-field-handed-out-leaks (`cap`): a closure-sum local
             * followed only by plain bindings -- `(let [o (Some ..) z 2] (fn
             * ..))`, the shape two nested `let`s can be flattened into --
             * and captured by the `let`'s result. */
            if (emit_scp_capture_type(cb->type) &&
                !(lam && lam->kind == EX_CLOSURE && fnfield_lambda_captures(lam, cb))) {
                bool plain = true;
                for (uint32_t j = i + 1; j < let->as.let_.n && plain; j++) {
                    const Expr *ij = fnfield_peel_ascribe(let->as.let_.bindings[j].init);
                    if (!fnfield_move_pure_arg(ij) || ij->kind == EX_CLOSURE ||
                        ij->kind == EX_VAR)
                        plain = false;
                }
                if (plain) lam = fnfield_let_result_lambda(let);
            }
        } else {
            lam = fnfield_let_result_lambda(let);
        }
        /* A `^mut` cell whose capturers are lambdas written in the closure
         * fields of the struct the `let` returns -- `(Counter (fn ...) (fn
         * ...))`: the first of them is the candidate, and the constructor
         * rides along (fnfield_decide_cell_share). */
        const Expr *share = NULL;
        if (cell && lam && lam->kind == EX_CALL && lam->as.call_.ctor) {
            const Expr *first = fnfield_cell_share_first(let, lam, cb);
            if (first) { share = lam; lam = first; }
        }
        if (!lam || lam->kind != EX_CLOSURE || !lam->as.closure_.closure) continue;
        bool captures = false;
        const struct Closure *cc = lam->as.closure_.closure;
        for (uint32_t ci = 0; ci < cc->n_captures; ci++)
            if (cc->captures[ci] == cb) captures = true;
        if (!captures) continue;
        FnfieldPendingMove *n =
            (FnfieldPendingMove *)arena_alloc(e->arena, sizeof(FnfieldPendingMove));
        n->let = let;
        n->idx = i;
        n->lam = lam;
        n->ctor = share;
        n->far = false;
        n->cell1 = false;
        n->next = e->fnfield_pending_moves;
        e->fnfield_pending_moves = n;
    }
    /* A `^mut` cell bound BEFORE other bindings, captured by lambdas that end
     * up in the constructor the `let` returns -- written there, or bound by
     * the `let` and moved in (fnfield_decide_body_move):
     * `(let [^mut n 0 inc (fn ...) get (fn ...)] (Counter inc get))`. */
    {
        const Expr *rc = fnfield_let_result_ctor(let);
        for (uint32_t i = 0; rc && i + 1 < let->as.let_.n; i++) {
            const Binding *cb = let->as.let_.bindings[i].binding;
            if (!cb || !cb->is_mut_cell || cb->is_letrec_binding) continue;
            const Expr *first = fnfield_cell_share_first(let, rc, cb);
            if (!first) continue;
            FnfieldPendingMove *n =
                (FnfieldPendingMove *)arena_alloc(e->arena, sizeof(FnfieldPendingMove));
            n->let = let;
            n->idx = i;
            n->lam = first;
            n->ctor = rc;
            n->far = false;
            n->cell1 = false;
            n->next = e->fnfield_pending_moves;
            e->fnfield_pending_moves = n;
        }
    }
}

/* Mentions of `b` in `x`, the subtree `skip` left out. */
typedef struct { const Binding *b; int n; const Expr *skip; } FnfieldSkipUd;
static bool fnfield_skip_visit(const Expr *x, void *ud) {
    FnfieldSkipUd *u = (FnfieldSkipUd *)ud;
    if (x == u->skip) return false;
    if (x->kind == EX_CALL && x->as.call_.fn_binding == u->b) u->n++;
    switch (x->kind) {
        case EX_VAR: case EX_CLOSURE: case EX_FN_DEF: case EX_DEFER:
        case EX_INLINE_C: case EX_SET: {
            FnfieldUseUd uu = { u->b, 0 };
            (void)fnfield_use_visit(x, &uu);
            u->n += uu.n;
            if (x->kind == EX_VAR || x->kind == EX_CLOSURE || x->kind == EX_FN_DEF)
                return u->n > 0;
            break;
        }
        default:
            break;
    }
    if (u->n > 0) return true;
    return cps_visit_children(x, fnfield_skip_visit, ud);
}

/* closure-stored-beyond-its-let-has-no-owner (a shared `^mut` cell): the
 * `let`'s result is constructor call `m->ctor`, and some of its arguments are
 * lambdas capturing the cell -- a counter's `inc` and `get`:
 *
 *     (let [^mut n 0]
 *       (Counter (fn [] (do (set! n (+ n 1)) n)) (fn [] n)))
 *
 * No single lambda is the `let`'s result, so none could own the cell, and it
 * leaked.  But a struct's closure fields are released together, by one
 * drop_fnfields_<T> of whichever binder owns it, and none is released alone:
 * a field read out is an alias of the struct, not an owner.  So ONE of them
 * may own the cell for all of them, and the others' envs never touch it when
 * they go.  The first capturing lambda takes it.
 *
 * What makes "released together" true here:
 *   - every capturer of the cell is a lambda written directly as an argument
 *     of the constructor, in a boxed closure field -- the fields the drop
 *     releases.  The cell is named nowhere else in the `let`;
 *   - the constructor builds the by-value single-constructor struct whose
 *     fields those are;
 *   - its other arguments are pure (they could not perform), so a multi-shot
 *     resume cannot build two structs around one cell;
 *   - each capturer passes what one owning lambda would
 *     (closure_capture_can_be_owned: no nested capture of the cell, no inline
 *     C touching its env, a result that cannot view the capture). */
typedef struct { const Binding *b; int n; const Expr *const *skips; uint32_t n_skips; } FnfieldSkipSetUd;
static bool fnfield_skip_set_visit(const Expr *x, void *ud) {
    FnfieldSkipSetUd *u = (FnfieldSkipSetUd *)ud;
    for (uint32_t i = 0; i < u->n_skips; i++)
        if (x == u->skips[i]) return false;
    switch (x->kind) {
        case EX_VAR: case EX_CLOSURE: case EX_FN_DEF: case EX_DEFER:
        case EX_INLINE_C: case EX_SET: {
            FnfieldUseUd uu = { u->b, 0 };
            (void)fnfield_use_visit(x, &uu);
            u->n += uu.n;
            if (x->kind == EX_VAR || x->kind == EX_CLOSURE || x->kind == EX_FN_DEF)
                return u->n > 0;
            break;
        }
        default:
            break;
    }
    if (x->kind == EX_CALL && x->as.call_.fn_binding == u->b) u->n++;
    if (u->n > 0) return true;
    return cps_visit_children(x, fnfield_skip_set_visit, ud);
}
static void fnfield_decide_cell_share(const FnfieldPendingMove *m) {
    const Expr *let = m->let;
    const Expr *c = m->ctor;
    Binding *cb = let->as.let_.bindings[m->idx].binding;
    if (!cb || !cb->is_mut_cell || cb->owned_by_capture || cb->is_letrec_binding) return;
    const CtorDef *ctor = c->as.call_.ctor;
    const AdtDef *ad = elab_byval_drop_adt(c->type);
    if (!ad || ad->ctors[0] != ctor || c->as.call_.n_args != ctor->n_fields ||
        c->as.call_.n_args > 32 || c->as.call_.fn_expr || c->as.call_.dict_arg)
        return;
    /* Nothing evaluated after the cell, up to the constructor, could perform:
     * the later bindings are lambdas (moved in) or pure. */
    for (uint32_t j = m->idx + 1; j < let->as.let_.n; j++) {
        const Expr *init = let->as.let_.bindings[j].init;
        if (!fnfield_move_pure_arg(init) && !rt_expr_is_pure(init)) return;
    }
    const Expr *caps[32];
    uint32_t n_caps = 0;
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
        const Expr *l = fnfield_field_cell_lambda(let, c, fi, cb, true);
        if (l) {
            if (!elab_field_is_boxed_fnfield(ctor, fi)) return;
            if (!closure_cell_capture_can_be_owned(l, cb)) return;
            for (uint32_t k = 0; k < n_caps; k++) if (caps[k] == l) return;
            caps[n_caps++] = l;
            continue;
        }
        if (!fnfield_move_pure_arg(c->as.call_.args[fi]) &&
            !rt_expr_is_pure(c->as.call_.args[fi]))
            return;
    }
    if (n_caps == 0 || caps[0] != m->lam) return;
    /* Named nowhere in the `let` outside those lambdas -- the constructor's
     * other arguments, the other bindings and whatever wraps the constructor
     * included.  A lambda bound by the `let` that captures the cell but was
     * not moved in is seen here, and refuses it. */
    FnfieldSkipSetUd u = { cb, 0, caps, n_caps };
    for (uint32_t j = 0; j < let->as.let_.n && u.n == 0; j++)
        if (j != m->idx) fnfield_skip_set_visit(let->as.let_.bindings[j].init, &u);
    if (u.n == 0) fnfield_skip_set_visit(let->as.let_.body, &u);
    if (u.n != 0) return;
    struct Closure *oc = m->lam->as.closure_.closure;
    for (uint32_t i = 0; i < oc->n_captures && i < 32; i++)
        if (oc->captures[i] == cb) oc->owned_capture_mask |= 1u << i;
    cb->owned_by_capture = true;
}

static void fnfield_decide_capture(const FnfieldPendingMove *m) {
    if (m->ctor) { fnfield_decide_cell_share(m); return; }
    const Expr *let = m->let;
    Binding *cb = let->as.let_.bindings[m->idx].binding;
    if (!cb || cb->owned_by_capture || cb->fnfield_moved_into) return;
    /* Named nowhere in the `let` outside the capturing lambda. */
    FnfieldSkipUd u = { cb, 0, m->lam };
    for (uint32_t j = 0; j < let->as.let_.n && u.n == 0; j++)
        if (j != m->idx) fnfield_skip_visit(let->as.let_.bindings[j].init, &u);
    if (u.n == 0) fnfield_skip_visit(let->as.let_.body, &u);
    if (u.n != 0) return;
    /* closure-sum-field-handed-out-leaks (`cap`): a sum-of-closures local, or
     * a struct local with closure-sum fields, captured by the lambda that is
     * the `let`'s value -- which its own drop never frees.  Only the candidate
     * here: the closures' effect rows are not known yet, so the emitter
     * decides (emit_scp_env_owned) for the env's glue and the local's drop
     * alike. */
    if (emit_scp_capture_type(cb->type)) {
        if (m->lam == fnfield_let_result_lambda(let) && !cb->is_mut && !cb->is_mut_cell) {
            cb->scp_env_let = let;
            cb->scp_env_idx = m->idx;
            cb->scp_env_lam = m->lam;
        }
        return;
    }
    if (!closure_capture_can_be_owned(let, m->idx, m->lam)) return;
    struct Closure *c = m->lam->as.closure_.closure;
    for (uint32_t i = 0; i < c->n_captures && i < 32; i++)
        if (c->captures[i] == cb) c->owned_capture_mask |= 1u << i;
    cb->owned_by_capture = true;
    cb->drops_fn_fields = false;
    cb->drops_fn_fields_reaped = false;
}

/* closure-stored-beyond-its-let-has-no-owner: the `let`'s result is
 * constructor call `m->ctor`, and some of its arguments are lambdas the `let`
 * binds:
 *
 *     (let [f (fn [x : int] : int (+ x k))]
 *       (Holder f 1))
 *
 * The struct leaves with the `let`'s value, so `f`'s own `let` may not free
 * it, and the struct did not mint it -- nobody did.  Move each such lambda
 * into the constructor, as the next binding's constructor takes one
 * (fnfield_decide_move): the struct is then owned exactly as
 * `(Holder (fn ...) 1)` would be, by whoever receives the `let`'s value.
 *
 * All of them or none, since the struct is the owner only when every closure
 * field is its own:
 *   - each is named exactly once in the whole `let` -- that argument -- and
 *     sits in a boxed closure field;
 *   - the constructor's other arguments are pure, and every other closure
 *     field is fresh;
 *   - nothing evaluated after the first of them, up to the constructor, could
 *     perform: the later bindings' inits are pure (a multi-shot resume would
 *     otherwise build two structs around one lambda);
 *   - each escapes by the more permissive walk, so its own `let` would not
 *     free it anyway. */
static void fnfield_decide_body_move(const FnfieldPendingMove *m) {
    const Expr *let = m->let;
    const Expr *c = m->ctor;
    const CtorDef *ctor = c->as.call_.ctor;
    const AdtDef *ad = elab_byval_drop_adt(c->type);
    if (!ad || ad->ctors[0] != ctor || c->as.call_.n_args != ctor->n_fields ||
        c->as.call_.n_args > 32 || c->as.call_.fn_expr || c->as.call_.dict_arg)
        return;
    uint32_t idx[32];
    uint32_t n_mv = 0, first = UINT32_MAX;
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
        const Expr *a = c->as.call_.args[fi];
        bool pure = true;
        const Expr *av = fnfield_peel_handback(a, &pure);
        uint32_t j = (av && av->kind == EX_VAR)
            ? fnfield_let_index_of(let, av->as.var.binding) : UINT32_MAX;
        if (j != UINT32_MAX && fnfield_let_binds_lambda(let, j)) {
            const Binding *b = let->as.let_.bindings[j].binding;
            if (!pure || !elab_field_is_boxed_fnfield(ctor, fi) ||
                b->fnfield_moved_into || b->owned_by_capture)
                return;
            for (uint32_t k = 0; k < n_mv; k++) if (idx[k] == j) return;
            idx[n_mv++] = j;
            if (j < first) first = j;
            continue;
        }
        if (!fnfield_move_pure_arg(a) && !rt_expr_is_pure(a)) return;
        if (elab_field_is_boxed_fnfield(ctor, fi) &&
            !fnfield_closure_is_fresh(a, NULL, 0, NULL, NULL))
            return;
    }
    if (n_mv == 0) return;
    for (uint32_t j = first + 1; j < let->as.let_.n; j++) {
        const Expr *init = let->as.let_.bindings[j].init;
        if (!fnfield_move_pure_arg(init) && !rt_expr_is_pure(init)) return;
    }
    for (uint32_t k = 0; k < n_mv; k++) {
        const Binding *b = let->as.let_.bindings[idx[k]].binding;
        FnfieldCallUseUd u = { b, 0, 0 };
        for (uint32_t j = 0; j < let->as.let_.n; j++)
            if (j != idx[k]) fnfield_call_use_visit(let->as.let_.bindings[j].init, &u);
        fnfield_call_use_visit(let->as.let_.body, &u);
        if (u.n != 1 || u.calls != 0) return;
        if (!closure_let_binding_escapes_reaped(let, idx[k])) return;
    }
    for (uint32_t k = 0; k < n_mv; k++)
        let->as.let_.bindings[idx[k]].binding->fnfield_moved_into = c;
}

static void fnfield_decide_move(const FnfieldPendingMove *m) {
    if (m->ctor) { fnfield_decide_body_move(m); return; }
    const Expr *let = m->let;
    uint32_t i = m->idx;
    Binding *cb = let->as.let_.bindings[i].binding;
    const Binding *hb = let->as.let_.bindings[i + 1].binding;
    const Expr *c = fnfield_peel_ascribe(let->as.let_.bindings[i + 1].init);
    if (!cb || !hb || !c || cb->fnfield_moved_into || cb->is_letrec_binding) return;
    const AdtDef *ad = elab_byval_drop_adt(hb->type);
    const CtorDef *ctor = c->as.call_.ctor;
    if (!ad || ad->ctors[0] != ctor || c->as.call_.n_args != ctor->n_fields ||
        c->as.call_.fn_expr || c->as.call_.dict_arg)
        return;
    uint32_t at = UINT32_MAX;
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
        const Expr *a = c->as.call_.args[fi];
        /* `(Holder (ident cap) 1)` puts `cap` in the field as `(Holder cap 1)`
         * does (call_hands_back_arg); the call's other arguments must be as
         * pure as the constructor's. */
        bool pure = true;
        const Expr *av = fnfield_peel_handback(a, &pure);
        if (av && av->kind == EX_VAR && av->as.var.binding == cb) {
            if (at != UINT32_MAX || !pure || !elab_field_is_boxed_fnfield(ctor, fi))
                return;
            at = fi;
            continue;
        }
        /* Another closure field need not be fresh: a struct beside a
         * caller's closure owns just the fields it was built from
         * (Binding.fnfield_part_mask), and frees, or hands out, those. */
        if (!fnfield_move_pure_arg(a) && !rt_expr_is_pure(a)) return;
    }
    if (at == UINT32_MAX) return;
    /* `cap` named once in the whole `let` -- that argument -- apart from
     * direct calls `(cap x)` after the struct is built (the constructor's
     * other arguments are pure, so none is in there).  Such a call reaches the
     * env the struct now holds, as `((.run h) x)` would, and keeps nothing.
     *
     * It must not run after the struct's closures are freed.  This `let`'s
     * own frees come after its body, and a binding of this `let` that takes
     * `h` over encloses everything after it.  What could free them earlier
     * is a `let` NESTED in the scope whose binding takes `h` over -- a
     * let-bound move of a move-only struct is an owner (fnfield_fresh_walk),
     * as is a call-head temp `((.run (keep h)) 1)` -- after which `h` is not
     * named again, but `cap` still could be called.  `((.run h) x)` would be
     * a use after the move there; `(cap x)` is not.  So calls are allowed
     * only when no nested `let` binds anything from `h`. */
    FnfieldCallUseUd u = { cb, 0, 0 };
    for (uint32_t j = 0; j < let->as.let_.n; j++)
        if (j != i) fnfield_call_use_visit(let->as.let_.bindings[j].init, &u);
    fnfield_call_use_visit(let->as.let_.body, &u);
    if (u.n - u.calls != 1) return;
    if (u.calls > 0) {
        FnfieldRebindUd r = { hb, false };
        for (uint32_t j = i + 2; j < let->as.let_.n && !r.found; j++)
            fnfield_rebind_visit(let->as.let_.bindings[j].init, &r);
        if (!r.found) fnfield_rebind_visit(let->as.let_.body, &r);
        if (r.found) return;
    }
    /* The more permissive of the two walks the closure's own `let` may use: a
     * CPS `let` frees through the reap list, where a `perform` is not an
     * escape (cps_closure_env_freeable).  Escaping even there, no `let` would
     * free it. */
    if (!closure_let_binding_escapes_reaped(let, i)) return;
    cb->fnfield_moved_into = c;
}

/* closure-stored-beyond-its-let-has-no-owner: the move, wherever the lambda's
 * one mention is.
 *
 * The two shapes above take a lambda into the constructor in the NEXT binding
 * or the one the `let` returns.  The reasoning never needed the constructor
 * to be there: `(let [cap (fn ...) ...] BODY)` is `BODY` with the lambda
 * written where `cap` is named, when `cap` is named exactly once and nothing
 * evaluated between the binding and that mention could run it twice.  So:
 *
 *     (let [cap (fn ...)  n (+ k 1)  h (Holder cap n)] ...)   ;; further down
 *     (let [cap (fn ...)] (let [h (Holder cap 1)] (keep h)))  ;; a nested let
 *     (let [cap (fn ...)] (keep (Holder cap 1)))              ;; an argument
 *     (let [cap (fn ...)] (wrap cap))                         ;; a ctor function
 *
 * each put `cap` in a struct that would own a lambda written there.
 *
 * fnfield_far_holder finds the call that takes `cap` in, walking only what is
 * evaluated exactly once on the way: later bindings, the body, a `do`'s
 * items, a nested `let`, and the argument of a call whose result is fresh
 * when that argument is (fresh_fnfield_via_param_mask: `(keep (Holder ..))`).
 * Everything evaluated before the mention must be pure -- a name, a literal,
 * a lambda, or proven so (rt_expr_is_pure) -- and so must the holder's other
 * arguments.  An `if`, a `match`, a loop or a lambda around the mention is
 * not followed (a branch not taken would leak; a loop would build two
 * structs).  The holder is:
 *   - a by-value struct constructor with `cap` in one boxed closure field;
 *   - a call storing a closure parameter's handle in the struct it returns
 *     (fresh_fnfield_via_param_mask on a closure parameter: `^fat`), which
 *     the fresh walk then reads as its own, when the callee returns exactly
 *     once (fnfield_returns_once);
 *   - a call whose result takes the parameter over behind a re-pack box
 *     (elab_call_result_takes_closure_arg); the emitter hands it the env.
 *
 * `cap` must be named once in the whole `let`, not called (a call after the
 * struct's owner freed it would be a use after free; the adjacent shape above
 * has the argument for when it is safe), and must escape by the more
 * permissive walk, so its own `let` would not free it.  The masks read here
 * are the ones stamped as each callee was elaborated.  Every defn is in by
 * the time this runs, so a callee defined further down has its stamp; a bit
 * only the end-of-program fixed point adds is not seen, which costs the leak
 * this would have fixed. */
static int fnfield_mentions(const Expr *x, const Binding *cb) {
    FnfieldCallUseUd u = { cb, 0, 0 };
    if (x) (void)fnfield_call_use_visit(x, &u);
    return u.n;
}
static bool fnfield_far_pure(const Expr *x) {
    return !x || fnfield_move_pure_arg(x) || rt_expr_is_pure(x);
}
static const Expr *fnfield_far_holder(const Expr *x, const Binding *cb, int depth) {
    x = fnfield_peel_ascribe(x);
    if (!x || depth > 32) return NULL;
    switch (x->kind) {
        case EX_DO:
            for (uint32_t i = 0; i < x->as.do_.n; i++) {
                const Expr *it = x->as.do_.items[i];
                if (fnfield_mentions(it, cb)) return fnfield_far_holder(it, cb, depth + 1);
                if (!fnfield_far_pure(it)) return NULL;
            }
            return NULL;
        case EX_LET:
            for (uint32_t j = 0; j < x->as.let_.n; j++) {
                const Expr *init = x->as.let_.bindings[j].init;
                if (fnfield_mentions(init, cb))
                    return fnfield_far_holder(init, cb, depth + 1);
                if (!fnfield_far_pure(init)) return NULL;
            }
            return fnfield_far_holder(x->as.let_.body, cb, depth + 1);
        case EX_CALL: {
            if (x->as.call_.fn_expr || x->as.call_.dict_arg) return NULL;
            const CtorDef *ctor = x->as.call_.ctor;
            if (ctor) {
                const AdtDef *ad = elab_byval_drop_adt(x->type);
                if (!ad || ad->ctors[0] != ctor || x->as.call_.n_args != ctor->n_fields)
                    return NULL;
                uint32_t at = UINT32_MAX;
                for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
                    const Expr *a = x->as.call_.args[fi];
                    bool pure = true;
                    const Expr *av = fnfield_peel_handback(a, &pure);
                    if (av && av->kind == EX_VAR && av->as.var.binding == cb) {
                        if (at != UINT32_MAX || !pure ||
                            !elab_field_is_boxed_fnfield(ctor, fi))
                            return NULL;
                        at = fi;
                        continue;
                    }
                    if (!fnfield_far_pure(a) || fnfield_mentions(a, cb)) return NULL;
                }
                return at != UINT32_MAX ? x : NULL;
            }
            if (x->as.call_.is_poly_call || !call_dispatch_is_static(x)) return NULL;
            const Binding *fb = x->as.call_.fn_binding;
            if (!fb || fb->type.kind != TY_FN || !fb->type.as.fn.arg_kinds) return NULL;
            uint32_t at = UINT32_MAX;
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                if (!fnfield_mentions(a, cb)) {
                    if (!fnfield_far_pure(a)) return NULL;
                    continue;
                }
                if (at != UINT32_MAX) return NULL;
                at = i;
            }
            if (at == UINT32_MAX || at >= 32 || at >= fb->type.as.fn.arity) return NULL;
            const bool fn_param = fb->type.as.fn.arg_kinds[at] == TY_FN;
            const bool via = (fb->fresh_fnfield_via_param_mask & (1u << at)) != 0;
            const Expr *a = x->as.call_.args[at];
            while (a && (a->kind == EX_ASCRIBE || a->kind == EX_POLY_WRAP))
                a = a->kind == EX_ASCRIBE ? a->as.ascribe_.inner : a->as.poly_wrap_.inner;
            if (a && a->kind == EX_VAR && a->as.var.binding == cb) {
                /* The handle itself goes into the result; the callee must
                 * not be able to build two results around it. */
                if (via && fn_param && fnfield_peel_ascribe(x->as.call_.args[at]) == a)
                    return fnfield_callee_returns_once(fb, NULL) ? x : NULL;
                return elab_call_result_takes_closure_arg(x, at) ? x : NULL;
            }
            if (via && !fn_param)
                return fnfield_far_holder(x->as.call_.args[at], cb, depth + 1);
            return NULL;
        }
        default:
            return NULL;
    }
}
static void fnfield_decide_far_move(const FnfieldPendingMove *m) {
    const Expr *let = m->let;
    uint32_t i = m->idx;
    Binding *cb = let->as.let_.bindings[i].binding;
    if (!cb || cb->fnfield_moved_into || cb->owned_by_capture || cb->is_letrec_binding ||
        cb->is_mut || cb->is_mut_cell)
        return;
    /* Named once in the whole `let`, and never called. */
    FnfieldCallUseUd u = { cb, 0, 0 };
    for (uint32_t j = 0; j < let->as.let_.n; j++)
        if (j != i) (void)fnfield_call_use_visit(let->as.let_.bindings[j].init, &u);
    (void)fnfield_call_use_visit(let->as.let_.body, &u);
    if (u.n != 1 || u.calls != 0) return;
    const Expr *holder = NULL;
    bool found = false;
    for (uint32_t j = i + 1; j < let->as.let_.n && !found; j++) {
        const Expr *init = let->as.let_.bindings[j].init;
        if (fnfield_mentions(init, cb)) {
            holder = fnfield_far_holder(init, cb, 0);
            found = true;
        } else if (!fnfield_far_pure(init)) {
            return;
        }
    }
    if (!found) holder = fnfield_far_holder(let->as.let_.body, cb, 0);
    if (!holder) return;
    if (!closure_let_binding_escapes_reaped(let, i)) return;
    cb->fnfield_moved_into = holder;
}

/* closure-stored-beyond-its-let-has-no-owner (a `^mut` cell and its one
 * lambda): a cell captured by a lambda that leaves its `let` had an owner
 * only when that lambda was the `let`'s result, or sat in the struct the
 * `let` returns.  Anywhere else -- bound and handed on, written as an
 * argument -- the cell's own `let` cannot free it (the lambda still reads
 * it) and nothing else did: 8 B a call.
 *
 * Where the lambda goes never mattered.  What makes its env a sound owner is
 * that it is the cell's ONLY holder and is built exactly once per cell:
 *   - one lambda captures the cell, and the cell is named nowhere else in the
 *     `let` (the common checks, closure_cell_capture_can_be_owned, add: no
 *     capture of it inside that lambda, no inline C touching the env, a
 *     result that cannot view it);
 *   - the lambda is evaluated exactly once on the way from the cell's
 *     binding (fnfield_cell_lambda_at): a later binding's init or the body,
 *     through a `do`, a nested `let` and the arguments of a call, with
 *     everything else evaluated there pure -- so neither a loop nor a
 *     multi-shot resume can build two envs over one cell.  An `if`, a `match`
 *     or a loop around it is not followed: on a path that builds no lambda
 *     the cell would have no owner at all.
 *
 * Whoever drops the env then frees the cell: the lambda's own `let`, a struct
 * it was moved into, a caller it was returned to.  If nothing drops the env,
 * both leak, as the cell alone did.  That includes a lambda its own `let`
 * frees: the cell's scope-end free (mut-cell-is-never-freed) asked for that
 * env to be freed too, and every env is freed through its glue, so the cell
 * goes exactly when it did -- and now also on the CPS path, whose reap frees
 * the env and never freed the cell. */
static const Expr *fnfield_cell_lambda_at(const Expr *x, const Binding *cell, int depth) {
    while (x && (x->kind == EX_ASCRIBE || x->kind == EX_POLY_WRAP ||
                 x->kind == EX_FN_TO_FAT || x->kind == EX_POLY_TO_FAT))
        x = x->kind == EX_ASCRIBE     ? x->as.ascribe_.inner
          : x->kind == EX_POLY_WRAP   ? x->as.poly_wrap_.inner
          : x->kind == EX_FN_TO_FAT   ? x->as.fn_to_fat_.inner
                                      : x->as.poly_to_fat_.inner;
    if (!x || depth > 32) return NULL;
    switch (x->kind) {
        case EX_CLOSURE:
            return fnfield_lambda_captures(x, cell) ? x : NULL;
        case EX_DO:
            for (uint32_t i = 0; i < x->as.do_.n; i++) {
                const Expr *it = x->as.do_.items[i];
                if (fnfield_mentions(it, cell))
                    return fnfield_cell_lambda_at(it, cell, depth + 1);
                if (!fnfield_far_pure(it)) return NULL;
            }
            return NULL;
        case EX_LET:
            for (uint32_t j = 0; j < x->as.let_.n; j++) {
                const Expr *init = x->as.let_.bindings[j].init;
                if (fnfield_mentions(init, cell))
                    return fnfield_cell_lambda_at(init, cell, depth + 1);
                if (!fnfield_far_pure(init)) return NULL;
            }
            return fnfield_cell_lambda_at(x->as.let_.body, cell, depth + 1);
        case EX_CALL: {
            if (x->as.call_.fn_expr && fnfield_mentions(x->as.call_.fn_expr, cell))
                return NULL;
            if (x->as.call_.fn_expr && !fnfield_far_pure(x->as.call_.fn_expr)) return NULL;
            uint32_t at = UINT32_MAX;
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                if (!fnfield_mentions(a, cell)) {
                    if (!fnfield_far_pure(a)) return NULL;
                    continue;
                }
                if (at != UINT32_MAX) return NULL;
                at = i;
            }
            if (at == UINT32_MAX) return NULL;
            return fnfield_cell_lambda_at(x->as.call_.args[at], cell, depth + 1);
        }
        default:
            return NULL;
    }
}
static void fnfield_decide_cell_single(const FnfieldPendingMove *m) {
    const Expr *let = m->let;
    uint32_t i = m->idx;
    Binding *cb = let->as.let_.bindings[i].binding;
    if (!cb || !cb->is_mut_cell || cb->owned_by_capture || cb->is_letrec_binding) return;
    const Expr *lam = NULL;
    bool found = false;
    for (uint32_t j = i + 1; j < let->as.let_.n && !found; j++) {
        const Expr *init = let->as.let_.bindings[j].init;
        if (fnfield_mentions(init, cb)) {
            lam = fnfield_cell_lambda_at(init, cb, 0);
            found = true;
        } else if (!fnfield_far_pure(init)) {
            return;
        }
    }
    if (!found) lam = fnfield_cell_lambda_at(let->as.let_.body, cb, 0);
    if (!lam || lam->kind != EX_CLOSURE || !lam->as.closure_.closure) return;
    /* Named nowhere in the `let` outside that lambda. */
    FnfieldSkipUd u = { cb, 0, lam };
    for (uint32_t j = 0; j < let->as.let_.n && u.n == 0; j++)
        if (j != i) fnfield_skip_visit(let->as.let_.bindings[j].init, &u);
    if (u.n == 0) fnfield_skip_visit(let->as.let_.body, &u);
    if (u.n != 0) return;
    if (!closure_cell_capture_can_be_owned(lam, cb)) return;
    struct Closure *oc = lam->as.closure_.closure;
    for (uint32_t k = 0; k < oc->n_captures && k < 32; k++)
        if (oc->captures[k] == cb) oc->owned_capture_mask |= 1u << k;
    cb->owned_by_capture = true;
}

/* fnfield-struct-binder-frees-borrowed-closure (forward references): the
 * answers above are read as each let and each defn is elaborated, so a caller
 * written before its callee saw "not fresh" -- the callee had no stamp yet --
 * and its struct's closures leaked.  Mutual recursion had the same problem
 * from both sides, and a self-recursive function that threads a parameter
 * through (`(if done m (spin m (- n 1)))`) lost its mask to the fallback.
 *
 * Once the program is in, decide all of them together as one greatest fixed
 * point: start every noted function at "fresh" and every noted let at
 * "owner", then lower whatever a walk does not confirm until nothing moves.
 * A function's answer only ever goes fresh -> fresh-through-more-parameters
 * -> not fresh, and a let's owner -> not, so this terminates.  It is sound
 * for the reason the single-function case is: a returned value comes out of
 * a finite chain of calls ending in a path with no call, and the walk checked
 * that every such path mints the closures or takes them from an owner.
 *
 * An answer that was already yes stays yes (it was derived from less), and a
 * let that turns owner here gets the scope-end free its other guards already
 * allowed.  The emitters read the flags after this. */
static void fnfield_resolve_ownership(FnfieldPendingLet *lets, FnfieldPendingFn *fns);
void elab_fnfield_resolve_pending(Elab *e) {
    FnfieldPendingLet    *lets = e->fnfield_pending_lets;
    FnfieldPendingFn     *fns  = e->fnfield_pending_fns;
    FnfieldPendingParams *pfs  = e->fnfield_pending_params;
    e->fnfield_pending_lets = NULL;
    e->fnfield_pending_fns = NULL;
    e->fnfield_pending_params = NULL;
    /* fnfield-owner-struct-copy-outlives-scope: the read-only struct
     * parameters, for the whole program at once (a callee defined further
     * down had no mask yet).  Start every candidate set, clear what a walk
     * contradicts, repeat.  A bit that was set on the way in stays set. */
    if (pfs) {
        for (FnfieldPendingParams *p = pfs; p; p = p->next) {
            p->b->nonretain_fnfield_param_mask = p->candidates;
            p->b->resalias_fnfield_param_mask = p->candidates;
        }
        bool pc = true;
        for (int r = 0; pc && r < 4096; r++) {
            pc = false;
            for (FnfieldPendingParams *p = pfs; p; p = p->next)
                if (fnfield_param_refine(p->b, p->params, p->n_params, p->body))
                    pc = true;
        }
        for (FnfieldPendingParams *p = pfs; p; p = p->next) {
            if (pc) {
                p->b->nonretain_fnfield_param_mask = p->eager_mask;
                p->b->resalias_fnfield_param_mask = p->eager_resalias;
            } else {
                p->b->nonretain_fnfield_param_mask |= p->eager_mask;
                p->b->resalias_fnfield_param_mask |= p->eager_resalias;
            }
        }
        /* fnfield-struct-handed-on-still-leaks: the reaped mask, over the
         * settled one, the same way. */
        for (FnfieldPendingParams *p = pfs; p; p = p->next)
            p->b->nonretain_fnfield_reaped_param_mask =
                p->b->nonretain_fnfield_param_mask |
                fnfield_reaped_candidates(p->params, p->n_params, p->candidates);
        bool rc = true;
        for (int r = 0; rc && r < 4096; r++) {
            rc = false;
            for (FnfieldPendingParams *p = pfs; p; p = p->next)
                if (fnfield_param_refine_reaped(p->b, p->params, p->n_params, p->body))
                    rc = true;
        }
        for (FnfieldPendingParams *p = pfs; p; p = p->next) {
            if (rc)
                p->b->nonretain_fnfield_reaped_param_mask =
                    p->b->nonretain_fnfield_param_mask | p->eager_reaped;
            else
                p->b->nonretain_fnfield_reaped_param_mask |=
                    p->b->nonretain_fnfield_param_mask | p->eager_reaped;
        }
        /* ...and the reaped resalias mask, over the settled resalias one. */
        for (FnfieldPendingParams *p = pfs; p; p = p->next)
            p->b->resalias_fnfield_reaped_param_mask = p->candidates;
        bool ac = true;
        for (int r = 0; ac && r < 4096; r++) {
            ac = false;
            for (FnfieldPendingParams *p = pfs; p; p = p->next)
                if (fnfield_param_refine_resalias_reaped(p->b, p->params, p->n_params,
                                                         p->body))
                    ac = true;
        }
        for (FnfieldPendingParams *p = pfs; p; p = p->next) {
            if (ac)
                p->b->resalias_fnfield_reaped_param_mask =
                    p->b->resalias_fnfield_param_mask | p->eager_resalias_reaped;
            else
                p->b->resalias_fnfield_reaped_param_mask |=
                    p->b->resalias_fnfield_param_mask | p->eager_resalias_reaped;
        }
    }
    FnfieldPendingMove *mvs = e->fnfield_pending_moves;
    e->fnfield_pending_moves = NULL;
    for (FnfieldPendingMove *m = mvs; m; m = m->next)
        if (!m->lam && !m->far && !m->cell1) fnfield_decide_move(m);
    for (FnfieldPendingMove *m = mvs; m; m = m->next)
        if (m->far) fnfield_decide_far_move(m);
    fnfield_resolve_ownership(lets, fns);
    /* closure-stored-beyond-its-let-has-no-owner: env ownership, once every
     * owner and every scope-end free is decided. */
    for (FnfieldPendingMove *m = mvs; m; m = m->next)
        if (m->lam) fnfield_decide_capture(m);
    for (FnfieldPendingMove *m = mvs; m; m = m->next)
        if (m->cell1) fnfield_decide_cell_single(m);
}

/* closure-stored-beyond-its-let-has-no-owner (partial ownership): the boxed
 * closure fields of by-value struct type `t`, as a mask (bit fi). */
static uint32_t fnfield_all_mask(Type t) {
    const AdtDef *ad = elab_byval_drop_adt(t);
    if (!ad) return 0;
    const CtorDef *ctor = ad->ctors[0];
    uint32_t m = 0;
    for (uint32_t fi = 0; ctor && fi < ctor->n_fields && fi < 32; fi++)
        if (elab_field_is_boxed_fnfield(ctor, fi)) m |= 1u << fi;
    return m;
}
/* closure-sum-field-handed-out-leaks: mentions of `b` in `x` other than a
 * read of one of its plain scalar fields, `(.n w)`, or a call through one of
 * its closure fields -- uses the struct keeps nothing for.  A capture or inline C counts as two
 * (elab_binding_mention_count). */
typedef struct { const Binding *b; uint32_t n; } FnfldScalarReads;
static bool fnfld_scalar_read_visit(const Expr *c, void *ud) {
    FnfldScalarReads *u = (FnfldScalarReads *)ud;
    if (c->kind == EX_CLOSURE || c->kind == EX_FN_DEF) return false;
    /* ...and a call through one of its closure fields, `((.f w) 1)`: an
     * invocation keeps nothing either. */
    if (c->kind == EX_CALL && c->as.call_.fn_expr &&
        c->as.call_.fn_expr->kind == EX_GET_FIELD) {
        const Expr *se = c->as.call_.fn_expr->as.get_field_.struct_expr;
        while (se && se->kind == EX_ASCRIBE) se = se->as.ascribe_.inner;
        if (se && se->kind == EX_VAR && se->as.var.binding == u->b) {
            u->n++;
            for (uint32_t i = 0; i < c->as.call_.n_args; i++)
                if (c->as.call_.args[i]) fnfld_scalar_read_visit(c->as.call_.args[i], ud);
            return false;
        }
    }
    /* ...which the elaborator spells `(let [__call_head_N (.f w)] (__call_head_N
     * 1))` (elab_call_head_expr_inner): the head binding is only called. */
    if (c->kind == EX_LET && c->as.let_.n == 1 && c->as.let_.bindings[0].binding &&
        c->as.let_.bindings[0].binding->name &&
        strncmp(c->as.let_.bindings[0].binding->name->name, "__call_head", 11) == 0) {
        const Expr *hi = c->as.let_.bindings[0].init;
        while (hi && hi->kind == EX_ASCRIBE) hi = hi->as.ascribe_.inner;
        const Expr *se = (hi && hi->kind == EX_GET_FIELD) ? hi->as.get_field_.struct_expr : NULL;
        while (se && se->kind == EX_ASCRIBE) se = se->as.ascribe_.inner;
        if (se && se->kind == EX_VAR && se->as.var.binding == u->b) {
            u->n++;
            if (c->as.let_.body) fnfld_scalar_read_visit(c->as.let_.body, ud);
            return false;
        }
    }
    if (c->kind == EX_GET_FIELD) {
        const Expr *se = c->as.get_field_.struct_expr;
        while (se && se->kind == EX_ASCRIBE) se = se->as.ascribe_.inner;
        if (se && se->kind == EX_VAR && se->as.var.binding == u->b) {
            switch (c->type.kind) {
                case TY_INT: case TY_INT64: case TY_FLOAT: case TY_FLOAT64:
                case TY_FLOAT32: case TY_BOOL:
                    u->n++;
                    break;
                default:
                    break;
            }
            return false;
        }
    }
    cps_visit_children(c, fnfld_scalar_read_visit, ud);
    return false;
}
uint32_t elab_fnfield_handout_mentions(const Expr *x, const Binding *b) {
    if (!x) return 0;
    uint32_t all = elab_binding_mention_count(x, b);
    FnfldScalarReads u = { b, 0 };
    fnfld_scalar_read_visit(x, &u);
    return all > u.n ? all - u.n : 0;
}

/* closure-sum-field-handed-out-leaks (`get-g`): the `let` `scope` binds `b`
 * to a constructor of lambdas and its value is a read of one of `b`'s
 * closure fields, `(let [w (F2 (fn ..) (fn ..))] (.g w))`, `b`'s only
 * mention but reads of its plain scalar fields.  That field goes out (the
 * function returns a fresh closure: returns_fresh_closure), and nothing
 * else holds the others.  The field handed out, or UINT32_MAX. */
static uint32_t fnfield_tail_handout_field(const Expr *scope, const Binding *b,
                                           const Expr *init) {
    if (!scope || scope->kind != EX_LET || !init) return UINT32_MAX;
    const Expr *c = init;
    while (c && c->kind == EX_ASCRIBE) c = c->as.ascribe_.inner;
    if (!c || c->kind != EX_CALL || !c->as.call_.ctor ||
        c->as.call_.n_args != c->as.call_.ctor->n_fields)
        return UINT32_MAX;
    const CtorDef *ctor = c->as.call_.ctor;
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
        if (!elab_field_is_boxed_fnfield(ctor, fi)) continue;
        const Expr *a = c->as.call_.args[fi];
        while (a && a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
        if (!a || a->kind != EX_CLOSURE) return UINT32_MAX;
    }
    uint32_t j = UINT32_MAX;
    for (uint32_t k = 0; k < scope->as.let_.n; k++)
        if (scope->as.let_.bindings[k].binding == b) { j = k; break; }
    if (j == UINT32_MAX) return UINT32_MAX;
    const Expr *t = scope->as.let_.body;
    for (int d = 0; t && d < 64; d++) {
        if (t->kind == EX_ASCRIBE) t = t->as.ascribe_.inner;
        else if (t->kind == EX_DO && t->as.do_.n > 0) t = t->as.do_.items[t->as.do_.n - 1];
        else if (t->kind == EX_LET) t = t->as.let_.body;
        else break;
    }
    if (!t || t->kind != EX_GET_FIELD || t->type.kind != TY_FN) return UINT32_MAX;
    const Expr *se = t->as.get_field_.struct_expr;
    while (se && se->kind == EX_ASCRIBE) se = se->as.ascribe_.inner;
    if (!se || se->kind != EX_VAR || se->as.var.binding != b) return UINT32_MAX;
    uint32_t fi = t->as.get_field_.field_idx;
    if (fi >= 32 || fi >= ctor->n_fields || !elab_field_is_boxed_fnfield(ctor, fi))
        return UINT32_MAX;
    uint32_t n = elab_fnfield_handout_mentions(scope->as.let_.body, b);
    for (uint32_t k = j + 1; k < scope->as.let_.n; k++)
        n += elab_fnfield_handout_mentions(scope->as.let_.bindings[k].init, b);
    return n == 1 ? fi : UINT32_MAX;
}

/* Which boxed closure fields of the struct `e` evaluates to are fresh on
 * every path -- the field-wise twin of fnfield_fresh_walk, for a value that
 * is not fresh as a whole.  A constructor's field is fresh when its argument
 * is (fnfield_closure_is_fresh) or was moved into it; a local is worth its
 * own mask; a call is worth its callee's.  Parameters count for nothing
 * here.  `fn_body`, for a function's result: a local handed out must leave
 * only as the result, as fnfield_fresh_walk asks. */
static uint32_t fnfield_part_walk(const Expr *e, bool tail, const Expr *fn_body, int depth) {
    if (!e || depth > 64) return 0;
    switch (e->kind) {
        case EX_ASCRIBE:
            return fnfield_part_walk(e->as.ascribe_.inner, tail, fn_body, depth + 1);
        case EX_DO:
            return e->as.do_.n > 0
                ? fnfield_part_walk(e->as.do_.items[e->as.do_.n - 1], tail, fn_body, depth + 1)
                : 0;
        case EX_LET: case EX_LETREC:
            return fnfield_part_walk(e->as.let_.body, tail, fn_body, depth + 1);
        case EX_IF:
            if (!e->as.if_.else_or_null) return 0;
            return fnfield_part_walk(e->as.if_.then_, tail, fn_body, depth + 1) &
                   fnfield_part_walk(e->as.if_.else_or_null, tail, fn_body, depth + 1);
        case EX_MATCH: {
            if (e->as.match_.n_arms == 0) return 0;
            uint32_t m = UINT32_MAX;
            for (uint32_t i = 0; i < e->as.match_.n_arms && m; i++)
                m &= fnfield_part_walk(e->as.match_.arms[i].body, tail, fn_body, depth + 1);
            return m;
        }
        case EX_VAR: {
            const Binding *b = e->as.var.binding;
            if (!b) return 0;
            uint32_t m = b->fnfield_owner ? fnfield_all_mask(b->type) : b->fnfield_part_mask;
            if (!m) return 0;
            if (fn_body && !fnfield_struct_leaves_only_as_result(fn_body, b)) return 0;
            if (!fnfield_struct_is_copy(b->type)) return m;
            return (tail && !b->drops_fn_fields && !b->drops_fn_field_part) ? m : 0;
        }
        case EX_CALL: {
            const CtorDef *ctor = e->as.call_.ctor;
            if (ctor) {
                const AdtDef *ad = elab_byval_drop_adt(e->type);
                if (!ad || ad->ctors[0] != ctor || e->as.call_.n_args != ctor->n_fields)
                    return 0;
                uint32_t m = 0;
                for (uint32_t fi = 0; fi < ctor->n_fields && fi < 32; fi++) {
                    if (!elab_field_is_boxed_fnfield(ctor, fi)) continue;
                    const Expr *mv = fnfield_peel_handback(e->as.call_.args[fi], NULL);
                    if ((mv && mv->kind == EX_VAR && mv->as.var.binding &&
                         mv->as.var.binding->fnfield_moved_into == e) ||
                        fnfield_closure_is_fresh(e->as.call_.args[fi], NULL, 0, NULL, NULL))
                        m |= 1u << fi;
                }
                return m;
            }
            const Binding *fb = e->as.call_.fn_binding;
            if (!fb || e->as.call_.dict_arg || e->as.call_.fn_expr) return 0;
            if (fb->returns_fresh_fnfield) return fnfield_all_mask(e->type);
            return fb->fresh_fnfield_part_mask & fnfield_all_mask(e->type);
        }
        default:
            return 0;
    }
}
/* Settle every partial mask together, as the whole-struct answers were: start
 * each at "every field", lower what a walk does not confirm, repeat.  A mask
 * only ever loses bits, so this terminates; a run that does not settle keeps
 * none. */
static void fnfield_resolve_partial(FnfieldPendingLet *lets, FnfieldPendingFn *fns) {
    for (FnfieldPendingFn *f = fns; f; f = f->next) {
        const Type *rt = (f->b->type.kind == TY_FN) ? f->b->type.as.fn.result_full_type : NULL;
        f->b->fresh_fnfield_part_mask =
            (f->b->returns_fresh_fnfield || !rt) ? 0 : fnfield_all_mask(*rt);
    }
    for (FnfieldPendingLet *l = lets; l; l = l->next)
        l->b->fnfield_part_mask = l->b->fnfield_owner ? 0 : fnfield_all_mask(l->b->type);
    bool changed = true;
    for (int r = 0; changed && r < 4096; r++) {
        changed = false;
        for (FnfieldPendingLet *l = lets; l; l = l->next) {
            if (l->b->fnfield_owner || !l->b->fnfield_part_mask) continue;
            uint32_t m = fnfield_part_walk(l->init, false, NULL, 0) & l->b->fnfield_part_mask;
            if (m != l->b->fnfield_part_mask) { l->b->fnfield_part_mask = m; changed = true; }
        }
        for (FnfieldPendingFn *f = fns; f; f = f->next) {
            if (f->b->returns_fresh_fnfield || !f->b->fresh_fnfield_part_mask) continue;
            uint32_t m = fnfield_part_walk(f->body, true, f->body, 0) &
                         f->b->fresh_fnfield_part_mask;
            if (m != f->b->fresh_fnfield_part_mask) {
                f->b->fresh_fnfield_part_mask = m;
                changed = true;
            }
        }
    }
    if (changed) {
        for (FnfieldPendingFn *f = fns; f; f = f->next) f->b->fresh_fnfield_part_mask = 0;
        for (FnfieldPendingLet *l = lets; l; l = l->next) l->b->fnfield_part_mask = 0;
    }
}

static void fnfield_resolve_ownership(FnfieldPendingLet *lets, FnfieldPendingFn *fns) {
    if (!lets && !fns) return;
    for (FnfieldPendingFn *f = fns; f; f = f->next) {
        f->b->returns_fresh_fnfield = true;
        f->b->fresh_fnfield_via_param_mask = 0;
    }
    for (FnfieldPendingLet *l = lets; l; l = l->next) l->b->fnfield_owner = true;

    bool changed = true;
    int rounds = 0;
    for (; changed && rounds < 4096; rounds++) {
        changed = false;
        for (FnfieldPendingLet *l = lets; l; l = l->next) {
            if (l->b->fnfield_owner && !elab_fnfield_init_is_fresh(l->init)) {
                l->b->fnfield_owner = false;
                changed = true;
            }
        }
        for (FnfieldPendingFn *f = fns; f; f = f->next) {
            Binding *b = f->b;
            if (!b->returns_fresh_fnfield && !b->fresh_fnfield_via_param_mask)
                continue;   /* already at the bottom */
            uint32_t need = 0;
            bool fresh = fnfield_fresh_walk(f->body, true, f->params, f->n_params,
                                            &need, f->body, 0);
            bool nf = fresh && need == 0;
            uint32_t nm = fresh ? need : 0;
            if (fnfield_fn_returns_tyvar(b)) {   /* (a3: parameters only) */
                nf = false;
                nm = fnfield_tyvar_params(b, f->params, f->n_params, nm);
            }
            if (nf != b->returns_fresh_fnfield ||
                nm != b->fresh_fnfield_via_param_mask) {
                b->returns_fresh_fnfield = nf;
                b->fresh_fnfield_via_param_mask = nm;
                changed = true;
            }
        }
    }
    if (changed) {
        /* Did not settle: keep only what was decided on the way in. */
        for (FnfieldPendingFn *f = fns; f; f = f->next) {
            f->b->returns_fresh_fnfield = f->eager_fresh;
            f->b->fresh_fnfield_via_param_mask = f->eager_mask;
        }
        for (FnfieldPendingLet *l = lets; l; l = l->next)
            l->b->fnfield_owner = l->eager_owner;
        return;
    }
    /* Binding.fnfield_ret_param_mask, once the masks it reads have settled;
     * a caller of a constructor function reads the callee's bits, so repeat
     * until no bit moves. */
    for (int r = 0; r < 64; r++) {
        bool moved = false;
        for (FnfieldPendingFn *f = fns; f; f = f->next) {
            uint32_t m = fnfield_ret_param_mask_of(f->params, f->n_params, f->body);
            if (m != f->b->fnfield_ret_param_mask) {
                f->b->fnfield_ret_param_mask = m;
                moved = true;
            }
        }
        if (!moved) break;
    }
    for (FnfieldPendingLet *l = lets; l; l = l->next) {
        if (l->eager_owner) l->b->fnfield_owner = true;
        if (l->b->fnfield_owner && l->guards_ok && !l->b->drops_fn_fields &&
            !(l->scope && fnfield_struct_escapes(l->scope, l->b, l->init)))
            l->b->drops_fn_fields = true;
        /* fnfield-struct-handed-on-still-leaks (`pickp`): the CPS reap also
         * owns what a callee that performs before handing it back returns. */
        if ((l->b->fnfield_owner || elab_fnfield_init_is_fresh_reaped(l->init)) &&
            l->guards_ok && !l->b->drops_fn_fields_reaped &&
            !l->b->owned_by_capture &&
            !(l->scope && fnfield_struct_escapes_reaped(l->scope, l->b, l->init)))
            l->b->drops_fn_fields_reaped = true;
    }
    /* closure-stored-beyond-its-let-has-no-owner (partial ownership): a binder
     * that owns some of its closure fields frees those -- only through a
     * scope the copy walk can see, and never when the body moves a field
     * out. */
    fnfield_resolve_partial(lets, fns);
    /* closure-sum-field-handed-out-leaks (`get-g`): a binder whose `let`
     * hands one closure field out frees the others. */
    for (FnfieldPendingLet *l = lets; l; l = l->next) {
        Binding *b = l->b;
        if (!b->fnfield_owner || b->drops_fn_fields || b->drops_fn_field_part ||
            b->owned_by_capture || b->is_mut || b->is_mut_cell)
            continue;
        uint32_t keep = fnfield_tail_handout_field(l->scope, b, l->init);
        if (keep == UINT32_MAX) continue;
        uint32_t m = fnfield_all_mask(b->type) & ~(1u << keep);
        if (!m) continue;
        b->fnfield_part_mask = m;
        b->drops_fn_field_part = true;
        b->drops_fn_field_part_reaped = true;
    }
    for (FnfieldPendingLet *l = lets; l; l = l->next) {
        Binding *b = l->b;
        if (b->fnfield_owner || !b->fnfield_part_mask || !l->guards_ok ||
            b->owned_by_capture || !l->scope || l->scope->kind != EX_LET)
            continue;
        bool consumed = false;
        for (uint32_t fi = 0; fi < 32 && !consumed; fi++)
            if ((b->fnfield_part_mask & (1u << fi)) &&
                is_field_consumed(l->scope->as.let_.body, b, fi))
                consumed = true;
        if (consumed) continue;
        if (!fnfield_struct_escapes(l->scope, b, l->init)) b->drops_fn_field_part = true;
        if (!fnfield_struct_escapes_reaped(l->scope, b, l->init))
            b->drops_fn_field_part_reaped = true;
    }
}

/* ---- internal define splicing ---- */

/* splice_body_def_head -- is `f` a body-position binding form, and under which
 * spelling was it written?  Returns the head symbol (`define` or `def`) so the
 * caller's diagnostics can quote what the user actually typed, or NULL.
 *
 * def/define consolidation D1: `def` in a body position means what `define`
 * means -- a binding scoped over the rest of the body.  At the top level `def`
 * keeps its global-binding meaning, so a body window that IS the global scope
 * (a top-level `(do ...)`) leaves `def` alone and lets elab_def see it. */
static const Symbol *splice_body_def_head(Elab *e, const Form *f) {
    if (f->tag != F_LIST || f->as.list.len < 1) return NULL;
    Form *head = f->as.list.items[0];
    if (head->tag != F_SYM) return NULL;
    const Symbol *s = head->as.sym;
    if (s == e->sym_define) return s;
    if (s == e->sym_def && e->scope != &e->global) return s;
    return NULL;
}

/* splice_internal_defines -- rewrite a body window that may contain
 * (define name init) / (def name init) forms into nested let expressions.
 *
 * Returns NULL when no such form is present so callers can keep their existing
 * fast path unchanged (true no-op guarantee -- zero codegen drift).
 *
 * When defines are present, always returns a non-NULL Form* (a let or do)
 * that the caller should elaborate with elab_form.  On parse error, emits a
 * diagnostic and returns form_nil; the caller still calls elab_form on it,
 * which returns a typed nil (preventing double-error from fallthrough).
 *
 * Desugaring:
 *   (define x 1)         =>  (let [x 1]        <rest>)
 *   (define ^mut x 1)    =>  (let [^mut x 1]   <rest>)
 *   (def x : float 7.1)  =>  (let [x : float 7.1] <rest>)
 */
Form *splice_internal_defines(Elab *e, Form **items, uint32_t n, Span span) {
    /* definition-forms-gaps 3: every body window passes through here before
     * its first form is elaborated, so this is where the `defn`s nested in it
     * are declared -- all of them, before any body, as Pass 1 declares the
     * top-level ones -- so two nested defns can call each other.  A nested
     * defn lands at file scope (elab_defn); the declaration is that global
     * binding, and is idempotent. */
    if (e->scope != &e->global) {
        for (uint32_t i = 0; i < n; i++) {
            Form *f = items[i];
            if (f && f->tag == F_LIST && f->as.list.len >= 3 &&
                f->as.list.items[0]->tag == F_SYM &&
                f->as.list.items[0]->as.sym == e->sym_defn)
                elab_pre_declare_toplevel_defn(e, e->arena, f);
        }
    }
    /* Pre-scan: bail out fast when no defines are present. */
    bool has_define = false;
    for (uint32_t i = 0; i < n; i++) {
        if (splice_body_def_head(e, items[i])) { has_define = true; break; }
    }
    if (!has_define) return NULL;

    /* Find the first define and build (let [^ann... name init] <tail>). */
    for (uint32_t i = 0; i < n; i++) {
        Form *f = items[i];
        const Symbol *head_sym = splice_body_def_head(e, f);
        if (!head_sym) continue;
        const char *kw = head_sym->name;  /* quote the spelling the user wrote */

        /* Parse: (define [^ann...] name [: type] init) */
        Form **dargs  = f->as.list.items + 1;  /* skip the head */
        uint32_t dlen = f->as.list.len - 1;
        if (dlen < 2) {
            diag_emit(DIAG_ERROR, f->span,
                      "%s requires (%s name init)", kw, kw);
            return form_nil(e->arena, f->span);
        }

        /* Consume annotation symbols before the binding name.
         * Mirrors the annotation loop in elab_let (elab_forms.c).
         * D3/§3.5(c): ^persistent and ^deprecated are static-storage /
         * top-level concepts with no local meaning.  ^persistent used to be
         * accepted here and quietly demoted to an ordinary let binding --
         * i.e. it silently did not do what it said.  Both are now named
         * rejections. */
        uint32_t ann_end = 0;
        {
            uint32_t j = 0;
            while (j < dlen) {
                Form *cur = dargs[j];
                if (cur->tag != F_SYM) break;
                const Symbol *s = cur->as.sym;
                if (s == e->sym_caret_persistent || s == e->sym_caret_deprecated) {
                    diag_emit(DIAG_ERROR, cur->span,
                              "%s: '%s' has no meaning on a body binding "
                              "(it is a top-level `def` annotation); "
                              "move the binding to the top level or drop the annotation",
                              kw, s->name);
                    return form_nil(e->arena, f->span);
                }
                if (s == e->sym_caret_mut       ||
                    s == e->sym_caret_linear     ||
                    s == e->sym_caret_unique     ||
                    s == e->sym_caret_affine     ||
                    s == e->sym_caret_relevant) {
                    j++;
                } else {
                    break;
                }
            }
            ann_end = j;
        }
        uint32_t name_idx = ann_end;
        if (name_idx >= dlen) {
            diag_emit(DIAG_ERROR, f->span,
                      "%s requires (%s name init)", kw, kw);
            return form_nil(e->arena, f->span);
        }
        Form *name_form = dargs[name_idx];
        if (name_form->tag != F_SYM) {
            diag_emit(DIAG_ERROR, name_form->span,
                      "%s: binding name must be a symbol", kw);
            return form_nil(e->arena, f->span);
        }

        /* D3/§3.5(a): optional `: type` / `:type` ascription between the name
         * and the init, matching top-level `def` and the `[name : type init]`
         * shape elab_let already accepts.  Only a type when something follows
         * it -- otherwise `(define x :some-keyword)` would lose its init. */
        Form *type_form = NULL;
        uint32_t init_idx = name_idx + 1;
        if (init_idx + 1 < dlen) {
            Form *maybe_ann = dargs[init_idx];
            if (maybe_ann->tag == F_KEYWORD || maybe_ann->tag == F_TYPE_ANN) {
                type_form = maybe_ann;
                init_idx++;
            }
        }
        if (init_idx >= dlen) {
            diag_emit(DIAG_ERROR, f->span,
                      "%s requires an initial value", kw);
            return form_nil(e->arena, f->span);
        }
        if (init_idx != dlen - 1) {
            diag_emit(DIAG_ERROR, f->span,
                      "%s: expected (%s name [: type] init); got extra forms",
                      kw, kw);
            return form_nil(e->arena, f->span);
        }

        /* Build the let binding vector: [^ann... name [: type] init] */
        uint32_t bvec_len = ann_end + (type_form ? 3 : 2);
        Form **bvec_items = (Form **)arena_alloc(e->arena, bvec_len * sizeof(Form *));
        uint32_t bvi = 0;
        for (uint32_t a = 0; a < ann_end; a++) bvec_items[bvi++] = dargs[a];
        bvec_items[bvi++] = name_form;
        if (type_form) bvec_items[bvi++] = type_form;
        bvec_items[bvi++] = dargs[init_idx];
        Form *bvec = form_vec(e->arena, f->span, bvec_items, bvec_len);

        /* Build body from remaining items, recursively splicing. */
        uint32_t tail_n = n - (i + 1);
        Form   **tail   = items + i + 1;
        Form    *body_form;
        if (tail_n == 0) {
            body_form = form_nil(e->arena, span);
        } else {
            Form *spliced_tail = splice_internal_defines(e, tail, tail_n, span);
            if (spliced_tail) {
                body_form = spliced_tail;
            } else if (tail_n == 1) {
                body_form = tail[0];
            } else {
                Form **do_items = (Form **)arena_alloc(e->arena, (tail_n + 1) * sizeof(Form *));
                do_items[0] = form_sym(e->arena, span, e->sym_do);
                for (uint32_t k = 0; k < tail_n; k++) do_items[k + 1] = tail[k];
                body_form = form_list(e->arena, span, do_items, tail_n + 1);
            }
        }

        /* (let [bvec] body_form). */
        Form *let_items[3];
        let_items[0] = form_sym(e->arena, f->span, e->sym_let);
        let_items[1] = bvec;
        let_items[2] = body_form;
        Form *let_form = form_list(e->arena, f->span, let_items, 3);

        /* Items BEFORE the first define are still part of the body and must
         * still run.  Dropping them (the pre-D1 behaviour) silently deleted
         * every statement above the first internal define -- e.g. the
         * (println "before") in
         *   (defn main [] : int (println "before") (define x 1) (println x) 0)
         * never executed. */
        if (i == 0) return let_form;
        Form **pre_items = (Form **)arena_alloc(e->arena, (i + 2) * sizeof(Form *));
        pre_items[0] = form_sym(e->arena, span, e->sym_do);
        for (uint32_t k = 0; k < i; k++) pre_items[k + 1] = items[k];
        pre_items[i + 1] = let_form;
        return form_list(e->arena, span, pre_items, i + 2);
    }

    /* has_define was true but we processed no defines -- shouldn't happen.
     * Return NULL to take the safe caller path. */
    return NULL;
}

/* closure-drop-glue (automatic R3a): a let-binding whose type is a MOVE-ONLY
 * (non-Clone) Drop-instance OPAQUE newtype -- e.g. httpd's `Handler` -- carries a
 * heap fat-closure onion it solely owns.  Such a binding gets the same scope-exit
 * auto-drop the TY_REF (rc/ref) path gets, but dispatched through the type's Drop
 * instance (which routes to TUR_CLOSURE_DROP) instead of the `drop!`->free
 * builtin (a bare free of the past-header fat pointer is the interior-free abort).
 *
 * Restricted, in the conservative "only ever greenlight a drop" spirit, to:
 *   - an opaque ADT with a Drop instance and NO Clone instance (sole-owner, so a
 *     single scope-exit release is correct -- a Clone/refcounted type like String
 *     balances via capture retain/release, not a let scope-exit drop), and
 *   - an initializer that is a genuine fresh-producing CALL (optionally ascribed),
 *     so the binding owns a fresh value rather than aliasing a borrowed handle.
 * The per-binding move/consume filtering (is_moved / is_linear_consumed /
 * is_binding_consumed) is applied by the injection loops exactly as for TY_REF, so
 * a Handler handed to a consumer (server constructor / httpd-call) that moves it is
 * NOT double-dropped.  Returns the resolved Drop instance (for the method binding)
 * or NULL when the binding is not a closure-drop opaque. */
/* Does `init` yield a value nobody else owns -- a call's result, or a block
 * (`let` / `do`) whose value is a local of its own scope that was itself
 * initialised that way?  The inner scope does not drop a local it hands out as
 * its value, so the binding that receives it is its owner, as it is of a
 * call's result.  `(let [a (let [t (mk)] t)] ...)` is the block shape a macro
 * that fills a value before returning it expands to (stdlib/numvec.tur's
 * `-of`); requiring a bare call left `a` undropped
 * (affine-let-init-yielding-moved-local-skips-scope-drop).  A local bound to
 * an outer variable is not fresh, and neither is anything else: those keep
 * their owner where it is. */
static bool init_yields_fresh_owner(const Expr *init, const LetBinding *locals,
                                    uint32_t n_locals, uint32_t depth) {
    if (!init || depth > 32) return false;
    while (init && init->kind == EX_ASCRIBE) init = init->as.ascribe_.inner;
    if (!init) return false;
    switch (init->kind) {
    case EX_CALL:
        /* A `(defn ^borrow f ...)` call is a view, owned elsewhere. */
        return !elab_expr_is_borrowed_view(init);
    case EX_DO: {
        /* The block's value is its last item before the drop glue a let
         * appends for its other locals (`(defer (<Drop.drop> u))`). */
        uint32_t n = init->as.do_.n;
        while (n > 0 && init->as.do_.items[n - 1] &&
               init->as.do_.items[n - 1]->kind == EX_DEFER &&
               init->as.do_.items[n - 1]->as.defer_.is_drop_glue)
            n--;
        return n > 0 && init_yields_fresh_owner(init->as.do_.items[n - 1],
                                                locals, n_locals, depth + 1);
    }
    case EX_LET:
        /* The body sees this let's bindings; an outer block's do not reach
         * past it, so they are dropped from the set rather than merged. */
        return init_yields_fresh_owner(init->as.let_.body, init->as.let_.bindings,
                                       init->as.let_.n, depth + 1);
    case EX_VAR:
        for (uint32_t i = 0; i < n_locals; i++)
            if (locals[i].binding && locals[i].binding == init->as.var.binding)
                return init_yields_fresh_owner(locals[i].init, NULL, 0, depth + 1);
        return false;
    case EX_IF: {
        /* Fresh when every arm that yields a value yields a fresh one:
         * `(if c (mk 1) (bump (mk 2)))`.  An arm that leaves instead
         * (`return`, a panic) yields nothing and does not vote.  With no
         * else the missing arm yields nil, which is not an owner. */
        const Expr *arms[2] = { init->as.if_.then_, init->as.if_.else_or_null };
        bool any = false;
        if (!arms[1]) return false;
        for (int a = 0; a < 2; a++) {
            const Expr *x = arms[a];
            if (x->type.kind == TY_NEVER || x->kind == EX_RETURN ||
                x->kind == EX_PANIC || x->kind == EX_PANIC_WITH)
                continue;
            if (!init_yields_fresh_owner(x, locals, n_locals, depth + 1))
                return false;
            any = true;
        }
        return any;
    }
    default:
        return false;
    }
}

/* The Drop instance of a move-only (Drop, no Clone) opaque `t` when `init`
 * yields a fresh value of it -- the value the receiver then solely owns and
 * must drop -- else NULL. */
struct TypeClassInstance *elab_fresh_sole_owner_drop_inst(Elab *e, const Type *t,
                                                          const Expr *init) {
    if (!t || !init) return NULL;
    /* fresh-producing initializer: a call, or a block yielding a fresh local */
    if (!init_yields_fresh_owner(init, NULL, 0, 0)) return NULL;
    return elab_sole_owner_drop_inst(e, t);
}

/* The type half of the above: the Drop instance of `t` when it is a
 * move-only (Drop, no Clone) opaque, else NULL. */
struct TypeClassInstance *elab_sole_owner_drop_inst(Elab *e, const Type *t) {
    if (!t) return NULL;
    /* opaque ADT newtype only */
    if (t->kind != TY_ADT || !t->as.adt_.def || !t->as.adt_.def->is_opaque)
        return NULL;
    /* Drop instance present, Clone instance absent (move-only sole owner) */
    const Symbol *drop_name  = intern_cstr(e->st, "Drop");
    const Symbol *clone_name = intern_cstr(e->st, "Clone");
    TypeClass *drop_tc  = typeclass_env_lookup_typeclass(&e->typeclass_env, drop_name);
    TypeClass *clone_tc = typeclass_env_lookup_typeclass(&e->typeclass_env, clone_name);
    if (!drop_tc) return NULL;
    struct TypeClassInstance *di =
        typeclass_env_lookup_instance(&e->typeclass_env, drop_tc, (Type *)t, 1);
    if (!di || di->n_method_impls == 0 || !di->method_impls[0] ||
        !di->method_impls[0]->binding)
        return NULL;
    if (clone_tc &&
        typeclass_env_lookup_instance(&e->typeclass_env, clone_tc, (Type *)t, 1))
        return NULL;   /* Clone == shared refcount owner; not a sole-owner drop */
    return di;
}

static struct TypeClassInstance *binding_closure_drop_inst(Elab *e, Binding *b,
                                                           Expr *init) {
    return b ? elab_fresh_sole_owner_drop_inst(e, &b->type, init) : NULL;
}

/* generic-affine-local-never-dropped: is `b` a local whose type is a named
 * type variable of the enclosing generic, initialised fresh?  Its Drop instance
 * (if any) is a fact of each specialization, not of the body, so the decision
 * is deferred to the emitter (elab_spec_drop_glue_defer).  Cheap pre-check;
 * elab_spec_drop_uses_ok is the body-side half. */
static bool binding_is_spec_drop_candidate(const Binding *b, const Expr *init) {
    return b && !b->is_global && b->type.kind == TY_TYVAR &&
           b->type.as.tyvar_.name && !b->type.as.tyvar_.assoc_of &&
           init_yields_fresh_owner(init, NULL, 0, 0);
}

/* Every mention of `b` in `x` is a direct argument at a `^borrow` parameter of
 * a call to a named function.  A value of a type variable is not move-tracked
 * (is_moved is set only for affine types, and the body does not know the
 * specialization's type is one), so any other use -- returned, stored, bound,
 * captured, or passed to an owning parameter -- may have handed it on, and a
 * scope-exit drop could then free it under its new owner.  Anything this walk
 * does not recognise and that mentions `b` refuses: the rule only ever
 * greenlights a drop it can see is the sole release. */
static bool spec_drop_uses_ok(const Expr *x, Binding *b, uint32_t depth) {
    if (!x) return true;
    if (depth > 64) return false;
    switch (x->kind) {
    case EX_VAR:
        return x->as.var.binding != b;
    case EX_CALL: {
        const Binding *fb = x->as.call_.fn_binding;
        const Type *ft = fb ? &fb->type : NULL;
        bool direct = ft && ft->kind == TY_FN && ft->as.fn.arg_flags &&
                      !fb->closure_fn_binding && !x->as.call_.ctor;
        for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
            const Expr *a = x->as.call_.args[i];
            const Expr *s = a;
            while (s && s->kind == EX_ASCRIBE) s = s->as.ascribe_.inner;
            if (s && s->kind == EX_VAR && s->as.var.binding == b) {
                if (!direct || i >= ft->as.fn.arity) return false;
                if (FN_ARG_FLAG(ft->as.fn, i, FA_BORROW)) continue;
                /* A dictionary dispatch's fn_binding is a representative
                 * instance method; the promise is the CLASS signature's. */
                const Expr *d = x->as.call_.dict_arg;
                const TypeClassInstance *di =
                    d && d->kind == EX_DICT ? d->as.dict_.instance : NULL;
                const TypeClass *tc = di ? di->typeclass : NULL;
                bool borrowed = false;
                for (uint8_t m = 0; tc && m < di->n_method_impls &&
                                    m < tc->n_methods && !borrowed; m++)
                    if (di->method_impls[m] && di->method_impls[m]->binding == fb)
                        borrowed = i < 32 &&
                                   (tc->methods[m].borrow_param_mask & (1u << i));
                if (!borrowed) return false;
                continue;
            }
            if (!spec_drop_uses_ok(a, b, depth + 1)) return false;
        }
        /* The callee position and anything else the call carries. */
        Expr saved = *x;
        saved.as.call_.n_args = 0;
        uint32_t nf = 0;
        Binding **fv = collect_free_vars(&saved, NULL, 0, NULL, 0, &nf);
        bool hit = false;
        for (uint32_t k = 0; k < nf && !hit; k++) hit = fv[k] == b;
        free(fv);
        return !hit;
    }
    case EX_DO:
        for (uint32_t i = 0; i < x->as.do_.n; i++)
            if (!spec_drop_uses_ok(x->as.do_.items[i], b, depth + 1)) return false;
        return true;
    case EX_BUILTIN:
        /* `(+ (peek c) 1)`: the operands are walked; `b` itself as an operand
         * refuses (EX_VAR above). */
        for (uint32_t i = 0; i < x->as.builtin.n; i++)
            if (!spec_drop_uses_ok(x->as.builtin.args[i], b, depth + 1)) return false;
        return true;
    case EX_LET:
    case EX_LETREC:
        /* `(let [n (na-len c)] ...)` reads it; `(let [d c] ...)` is a bare
         * EX_VAR init and refuses. */
        for (uint32_t i = 0; i < x->as.let_.n; i++)
            if (!spec_drop_uses_ok(x->as.let_.bindings[i].init, b, depth + 1))
                return false;
        return spec_drop_uses_ok(x->as.let_.body, b, depth + 1);
    case EX_WHILE:
        return spec_drop_uses_ok(x->as.while_.cond, b, depth + 1) &&
               spec_drop_uses_ok(x->as.while_.body, b, depth + 1);
    case EX_SET:
        return x->as.set_.target != b &&
               spec_drop_uses_ok(x->as.set_.value, b, depth + 1);
    case EX_ASCRIBE:
        return spec_drop_uses_ok(x->as.ascribe_.inner, b, depth + 1);
    case EX_HANDLE: {
        /* `(unsafe (na-ref-unchecked c i))` is a handle around the body; the
         * clauses must not mention `b` at all. */
        const HandleExpr *h = x->as.handle_.handle;
        if (!h) return true;
        for (uint8_t i = 0; i < h->n_cases; i++) {
            uint32_t nf = 0;
            Binding **fv = collect_free_vars(h->cases[i].body, NULL, 0, NULL, 0, &nf);
            bool hit = false;
            for (uint32_t k = 0; k < nf && !hit; k++) hit = fv[k] == b;
            free(fv);
            if (hit) return false;
        }
        return spec_drop_uses_ok(h->body, b, depth + 1);
    }
    case EX_IF:
        return spec_drop_uses_ok(x->as.if_.cond, b, depth + 1) &&
               spec_drop_uses_ok(x->as.if_.then_, b, depth + 1) &&
               spec_drop_uses_ok(x->as.if_.else_or_null, b, depth + 1);
    default: {
        uint32_t nf = 0;
        Binding **fv = collect_free_vars(x, NULL, 0, NULL, 0, &nf);
        bool hit = false;
        for (uint32_t k = 0; k < nf && !hit; k++) hit = fv[k] == b;
        free(fv);
        return !hit;
    }
    }
}

/* The let body's value must not be `b` either: the do's last item is checked
 * by spec_drop_uses_ok as a bare EX_VAR, which refuses. */
static bool elab_spec_drop_uses_ok(const Expr *body, Binding *b) {
    return spec_drop_uses_ok(body, b, 0);
}

/* `(defer nil)` flagged drop glue with `spec_drop_of = b`: the emitter resolves
 * `b`'s type in each specialization and, when that type is a move-only Drop
 * opaque, runs its Drop method there (emit_defer_body); elsewhere it is a
 * no-op.  The capture is `b` itself, so the thunk's env carries it. */
static Expr *elab_spec_drop_glue_defer(Elab *e, Binding *b, Span span) {
    Expr *defer_expr = expr_new(e->arena, EX_DEFER, TYPE_NIL, span);
    defer_expr->as.defer_.body = expr_new(e->arena, EX_NIL_LIT, TYPE_NIL, span);
    Binding **caps = (Binding **)arena_alloc(e->arena, sizeof(Binding *));
    caps[0] = b;
    defer_expr->as.defer_.captures = caps;
    defer_expr->as.defer_.n_captures = 1;
    defer_expr->as.defer_.is_drop_glue = true;
    defer_expr->as.defer_.spec_drop_of = b;
    return defer_expr;
}

/* `(defer (<Drop.drop> b))`, flagged drop glue: the scope-exit release of a
 * move-only Drop opaque local, through its instance's method. */
/* ---- matched-drop-payload-of-temporary-never-dropped: Drop fields ----
 *
 * A by-value struct whose field is a move-only Drop opaque -- `(defstruct Box1
 * [r : Res n : int])` -- is itself move-only (the field's affinity makes it
 * unique), but nothing ran the field's Drop: no drop glue covers a field of a
 * Drop type, so `(let [b (Box1 (mk 3) 1)] ..)` kept `Res` alive on both
 * engines.  A local initialised fresh now gets `(defer (<Drop.drop> (.r b)))`
 * per such field, under the guards the rc-field auto-drop uses, plus one of
 * its own: the move checker does not track a field moved out of the struct
 * (`(rel (.r b))` is accepted, even twice), so any use of the field other
 * than a `^borrow` argument -- and any use of `b` itself other than a field
 * read or a `^borrow` argument -- counts as handing it on, and the local
 * keeps its hands off.  Refusing costs the old leak; guessing would cost a
 * double Drop. */
typedef struct { const Binding *b; uint32_t fi; Elab *e; } DropFieldUseUd;
/* DropFieldUseUd.fi for a struct root whose every owning field is watched (a
 * match binder of `Box1`): any field read that can own a Drop value hands it
 * on.  Needs `e`. */
#define DROP_FI_ANY (UINT32_MAX - 1u)
static bool drop_field_use_escapes(const Expr *x, const DropFieldUseUd *u);

static const AdtDef *sum_drop_def(const Type *t);
static bool sum_may_hold_drop(Elab *e, const Type *t, const AdtDef *ad);
static Expr *sum_drop_defer_path(Elab *e, Binding *b, const char *const *path,
                                 uint32_t np, const Type *t, const AdtDef *ad,
                                 Span span);

/* A non-generic, single-constructor by-value struct. */
static const AdtDef *plain_struct_def(const Type *t) {
    if (!t || t->kind != TY_ADT) return NULL;
    const AdtDef *ad = t->as.adt_.def;
    if (!ad || ad->n_ctors != 1 || ad->is_heap || ad->is_opaque ||
        ad->n_type_params > 0 || !adt_is_byvalue_product(ad) || !ad->ctors[0])
        return NULL;
    return ad;
}

/* Can a value of `t` own a move-only Drop value: be one, be a sum that may
 * hold one, or be a plain struct with a field that can -- `Box1`, or `Outer`
 * holding a `Box1`?  Bounded, as a sum's payload may name the struct again. */
static int g_owns_drop_depth = 0;
static bool type_owns_drop_deep(Elab *e, const Type *t) {
    if (!t || g_owns_drop_depth > 6) return false;
    if (elab_sole_owner_drop_inst(e, t)) return true;
    g_owns_drop_depth++;
    bool r = false;
    const AdtDef *sd = sum_drop_def(t);
    if (sd) {
        r = sum_may_hold_drop(e, t, sd);
    } else {
        const AdtDef *ad = plain_struct_def(t);
        for (uint32_t fi = 0; ad && fi < ad->ctors[0]->n_fields && !r; fi++)
            r = type_owns_drop_deep(e, ad->ctors[0]->fields[fi].full_type);
    }
    g_owns_drop_depth--;
    return r;
}

bool elab_type_owns_drop_deep(Elab *e, const Type *t) {
    return type_owns_drop_deep(e, t);
}

/* A non-generic by-value struct with a field that owns a move-only Drop value
 * -- `Box1` [r : Res], or `Outer` [b : Box1] -- held as a sum's payload,
 * `(Option Box1)`, bound by a match binder, or a struct local's field.
 * Owning the struct is owning those fields: its drop is theirs. */
static const AdtDef *struct_drop_fields_def(Elab *e, const Type *t) {
    const AdtDef *ad = plain_struct_def(t);
    if (!ad) return NULL;
    for (uint32_t fi = 0; fi < ad->ctors[0]->n_fields; fi++)
        if (type_owns_drop_deep(e, ad->ctors[0]->fields[fi].full_type)) return ad;
    return NULL;
}

/* A fresh copy of `place`: a variable, or a chain of field reads over one. */
static Expr *drop_place_clone(Elab *e, const Expr *place) {
    if (!place) return NULL;
    Expr *c = expr_new(e->arena, place->kind, place->type, place->span);
    if (place->kind == EX_VAR) {
        c->as.var.binding = place->as.var.binding;
        return c;
    }
    if (place->kind != EX_GET_FIELD) return NULL;
    c->as.get_field_ = place->as.get_field_;
    c->as.get_field_.struct_expr = drop_place_clone(e, place->as.get_field_.struct_expr);
    return c->as.get_field_.struct_expr ? c : NULL;
}

/* The release of everything `place` -- `root`, or a chain of field reads over
 * it named by `path` -- owns, at type `t`: `(<Drop.drop> place)` for a Drop
 * value; the scope drop's match for a sum (on a field path, or on `root`
 * itself, which must be in scope); and, for a plain struct, the same over
 * each field that owns one, in a `do`.  NULL: nothing to release, or no
 * part that can be built, which is left to leak as before. */
static Expr *deep_drop_of(Elab *e, Binding *root, const Expr *place, const Type *t,
                          const char *const *path, uint32_t np, Span span, int depth) {
    if (!t || !place || depth > 6) return NULL;
    struct TypeClassInstance *di = elab_sole_owner_drop_inst(e, t);
    if (di) {
        Expr *call = expr_new(e->arena, EX_CALL, TYPE_NIL, span);
        call->as.call_.fn_binding = di->method_impls[0]->binding;
        call->as.call_.n_args = 1;
        call->as.call_.args = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
        call->as.call_.args[0] = drop_place_clone(e, place);
        return call->as.call_.args[0] ? call : NULL;
    }
    const AdtDef *sd = sum_drop_def(t);
    if (sd) {
        /* The match is elaborated from a form naming `root`; a match binder
         * -- the struct a sum's payload is -- is not in the scope the drop
         * is built in, so it is put in a scope of its own for the while. */
        Scope tmp;
        bool pushed = root && root->name && scope_lookup(e->scope, root->name) != root;
        if (pushed) {
            scope_init(&tmp, e->scope);
            scope_add(&tmp, root);
            e->scope = &tmp;
        }
        Expr *d = sum_drop_defer_path(e, root, path, np, t, sd, span);
        if (pushed) {
            e->scope = tmp.parent;
            scope_free(&tmp);
        }
        return (d && d->kind == EX_DEFER) ? d->as.defer_.body : NULL;
    }
    const AdtDef *ad = plain_struct_def(t);
    if (!ad || np >= 8) return NULL;
    const CtorDef *ctor = ad->ctors[0];
    Expr **its = (Expr **)arena_alloc(e->arena, (ctor->n_fields + 1) * sizeof(Expr *));
    uint32_t n = 0;
    const char *sub_path[8];
    for (uint32_t k = 0; k < np; k++) sub_path[k] = path[k];
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
        const Type *ft = ctor->fields[fi].full_type;
        if (!ft || !ctor->fields[fi].name || !type_owns_drop_deep(e, ft)) continue;
        Expr *gf = expr_new(e->arena, EX_GET_FIELD, *ft, span);
        gf->as.get_field_.struct_expr = drop_place_clone(e, place);
        gf->as.get_field_.field_idx = fi;
        gf->as.get_field_.adt_def = ad;
        gf->as.get_field_.adt_ctor = ctor;
        if (!gf->as.get_field_.struct_expr) continue;
        sub_path[np] = ctor->fields[fi].name;
        Expr *sub = deep_drop_of(e, root, gf, ft, sub_path, np + 1, span, depth + 1);
        if (sub) its[n++] = sub;
    }
    if (n == 0) return NULL;
    its[n++] = expr_new(e->arena, EX_NIL_LIT, TYPE_NIL, span);
    Expr *d = expr_new(e->arena, EX_DO, TYPE_NIL, span);
    d->as.do_.items = its;
    d->as.do_.n = n;
    return d;
}

/* `(defer <deep drop of (.fi b)>)`: the scope drop of a struct local's field
 * that is itself a struct owning a Drop value (deep_drop_of). */
static Expr *drop_field_deep_defer(Elab *e, Binding *b, const AdtDef *ad,
                                   const CtorDef *ctor, uint32_t fi, const Type *ft,
                                   Span span) {
    if (!ctor->fields[fi].name) return NULL;
    Expr *v = expr_new(e->arena, EX_VAR, b->type, span);
    v->as.var.binding = b;
    Expr *gf = expr_new(e->arena, EX_GET_FIELD, *ft, span);
    gf->as.get_field_.struct_expr = v;
    gf->as.get_field_.field_idx = fi;
    gf->as.get_field_.adt_def = ad;
    gf->as.get_field_.adt_ctor = ctor;
    const char *path[1] = { ctor->fields[fi].name };
    Expr *body = deep_drop_of(e, b, gf, ft, path, 1, span, 0);
    if (!body) return NULL;
    Expr *d = expr_new(e->arena, EX_DEFER, TYPE_NIL, span);
    d->as.defer_.body = body;
    Binding **caps = (Binding **)arena_alloc(e->arena, sizeof(Binding *));
    caps[0] = b;
    d->as.defer_.captures = caps;
    d->as.defer_.n_captures = 1;
    d->as.defer_.is_drop_glue = true;
    return d;
}

/* Does match binder `rb` own a Drop value -- itself, or a Drop field of a
 * struct it is -- that its arm hands on rather than only lends? */
static bool binder_drop_escapes(Elab *e, const Binding *rb, const Expr *body,
                                const Expr *guard) {
    if (elab_sole_owner_drop_inst(e, &rb->type)) {
        DropFieldUseUd u = { rb, UINT32_MAX, NULL };
        return drop_field_use_escapes(body, &u) || drop_field_use_escapes(guard, &u);
    }
    const AdtDef *ad = struct_drop_fields_def(e, &rb->type);
    if (!ad) return false;
    if (rb->is_moved) return true;
    for (uint32_t fi = 0; fi < ad->ctors[0]->n_fields; fi++) {
        const Type *ft = ad->ctors[0]->fields[fi].full_type;
        if (!ft || !type_owns_drop_deep(e, ft)) continue;
        DropFieldUseUd u = { rb, fi, e };
        if (drop_field_use_escapes(body, &u) || drop_field_use_escapes(guard, &u))
            return true;
    }
    return false;
}

/* The drop of what binder `rb` owns: `(<Drop.drop> rb)`, or, for a struct,
 * `(do (<Drop.drop> (.f rb)) ...)` over its Drop fields.  NULL: nothing. */
static Expr *binder_drop_call(Elab *e, Binding *rb, Span span) {
    Expr *v = expr_new(e->arena, EX_VAR, rb->type, span);
    v->as.var.binding = rb;
    return deep_drop_of(e, rb, v, &rb->type, NULL, 0, span, 0);
}
static bool drop_field_use_visit(const Expr *x, void *ud) {
    return drop_field_use_escapes(x, (const DropFieldUseUd *)ud);
}
/* The root of a chain of field reads, and the field read straight off it. */
static const Expr *drop_field_chain_root(const Expr *x, uint32_t *first) {
    while (x && x->kind == EX_GET_FIELD) {
        if (first) *first = x->as.get_field_.field_idx;
        x = x->as.get_field_.struct_expr;
    }
    return x;
}
static bool drop_field_is_view_of(const Expr *a, const DropFieldUseUd *u) {
    if (!a) return false;
    if (a->kind == EX_VAR) return a->as.var.binding == u->b;
    if (a->kind != EX_GET_FIELD) return false;
    const Expr *r = drop_field_chain_root(a, NULL);
    return r && r->kind == EX_VAR && r->as.var.binding == u->b;
}
static bool drop_field_use_escapes(const Expr *x, const DropFieldUseUd *u) {
    if (!x) return false;
    switch (x->kind) {
    case EX_VAR:
        return x->as.var.binding == u->b;
    case EX_GET_FIELD: {
        const Expr *s = x->as.get_field_.struct_expr;
        if (s && s->kind == EX_VAR && s->as.var.binding == u->b)
            return u->fi == DROP_FI_ANY
                       ? (u->e && type_owns_drop_deep(u->e, &x->type))
                       : x->as.get_field_.field_idx == u->fi;   /* another field: a read */
        /* A deeper read, `(.n (.b o))`, under field fi hands on only what
         * the value it selects can own: a scalar beside a Drop field is a
         * read. */
        uint32_t first = UINT32_MAX;
        const Expr *r = drop_field_chain_root(x, &first);
        if (u->e && r && r->kind == EX_VAR && r->as.var.binding == u->b)
            return (first == u->fi || u->fi == DROP_FI_ANY) &&
                   type_owns_drop_deep(u->e, &x->type);
        return drop_field_use_escapes(s, u);
    }
    case EX_CALL: {
        const Binding *fb = x->as.call_.fn_binding;
        const Type *ft = fb ? &fb->type : NULL;
        bool direct = !x->as.call_.fn_expr && !x->as.call_.ctor && ft &&
                      ft->kind == TY_FN && ft->as.fn.arg_flags &&
                      !fb->closure_fn_binding;
        for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
            const Expr *a = x->as.call_.args[i];
            if (drop_field_is_view_of(a, u) && direct && i < ft->as.fn.arity &&
                FN_ARG_FLAG(ft->as.fn, i, FA_BORROW))
                continue;
            if (drop_field_use_escapes(a, u)) return true;
        }
        return drop_field_use_escapes(x->as.call_.fn_expr, u);
    }
    case EX_CLOSURE: {
        const struct Closure *c = x->as.closure_.closure;
        for (uint32_t i = 0; c && i < c->n_captures; i++)
            if (c->captures[i] == u->b) return true;
        return false;
    }
    case EX_FN:
    case EX_FN_DEF:
        return false;
    case EX_MATCH: {
        /* A match on a sum local (u->e set) reads it when each binder that
         * could own a Drop payload is only lent in its arm: the local still
         * owns the payload at its scope exit. */
        const Expr *sc = x->as.match_.scrutinee;
        while (sc && sc->kind == EX_ASCRIBE) sc = sc->as.ascribe_.inner;
        /* So does a match on the struct local's sum-typed field itself,
         * `(match (.o b) (Some r) (peek r) ...)`. */
        bool own_field = u->fi != UINT32_MAX && sc && sc->kind == EX_GET_FIELD &&
                         sc->as.get_field_.field_idx == u->fi &&
                         sc->as.get_field_.struct_expr &&
                         sc->as.get_field_.struct_expr->kind == EX_VAR &&
                         sc->as.get_field_.struct_expr->as.var.binding == u->b;
        if (!(u->e && sc && (own_field ||
                             (sc->kind == EX_VAR && sc->as.var.binding == u->b))))
            return cps_visit_children(x, drop_field_use_visit, (void *)u);
        for (uint32_t ai = 0; ai < x->as.match_.n_arms; ai++) {
            const MatchArm *a = &x->as.match_.arms[ai];
            if (a->pattern.is_var && a->pattern.var_binding) return true;
            for (uint32_t bi = 0; bi < a->pattern.n_bindings; bi++) {
                Binding *rb = a->pattern.bindings[bi];
                if (!rb || (!elab_sole_owner_drop_inst(u->e, &rb->type) &&
                            !struct_drop_fields_def(u->e, &rb->type)))
                    continue;
                if (rb->is_moved || binder_drop_escapes(u->e, rb, a->body, a->guard))
                    return true;
            }
            if (drop_field_use_escapes(a->guard, u) ||
                drop_field_use_escapes(a->body, u))
                return true;
        }
        return false;
    }
    default:
        return cps_visit_children(x, drop_field_use_visit, (void *)u);
    }
}

/* byval-owning-field-captured-by-escaping-closure: a by-value struct local
 * (or parameter) whose `rc`/`ref` field its scope exit releases, captured by a
 * lambda that outlives the scope -- `(let [h (Hold 1 (ref 9))] (fn []
 * (deref (.r h))))` -- left the lambda's copy reading what the drop freed
 * (ASan heap-use-after-free, both field kinds).  A lambda handed straight to a
 * parameter that only calls it (`^borrow`, or the callee's inferred
 * nonretain_param_mask) dies with the call; any other capture keeps the old
 * answer, no release: a leak, never a use-after-free. */
typedef struct {
    const Binding *b;
    const Binding *alias[8];   /* let locals bound to a lambda capturing b */
    uint32_t n_alias;
} ByvalCapUd;
static bool byval_capture_escapes_visit(const Expr *x, void *ud);
static const Expr *byval_peel_lambda(const Expr *x) {
    for (;;) {
        if (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
        else if (x && x->kind == EX_FN_TO_FAT) x = x->as.fn_to_fat_.inner;
        else if (x && x->kind == EX_POLY_TO_FAT) x = x->as.poly_to_fat_.inner;
        else if (x && x->kind == EX_POLY_WRAP) x = x->as.poly_wrap_.inner;
        else return x;
    }
}
static bool byval_is_alias(const ByvalCapUd *u, const Binding *v) {
    for (uint32_t i = 0; v && i < u->n_alias; i++)
        if (u->alias[i] == v) return true;
    return false;
}
/* Does `x` (peeled) carry the root: a lambda capturing it, or an alias? */
static bool byval_carries_root(const Expr *x, const ByvalCapUd *u) {
    x = byval_peel_lambda(x);
    if (!x) return false;
    if (x->kind == EX_VAR) return byval_is_alias(u, x->as.var.binding);
    if (x->kind != EX_CLOSURE || !x->as.closure_.closure) return false;
    const struct Closure *c = x->as.closure_.closure;
    for (uint32_t i = 0; i < c->n_captures; i++)
        if (c->captures[i] == u->b || byval_is_alias(u, c->captures[i])) return true;
    return false;
}
static bool byval_capture_escapes_visit(const Expr *x, void *ud) {
    ByvalCapUd *u = (ByvalCapUd *)ud;
    if (!x) return false;
    if (x->kind == EX_CLOSURE || x->kind == EX_VAR) return byval_carries_root(x, u);
    if (x->kind == EX_FN || x->kind == EX_FN_DEF) return false;
    if (x->kind == EX_LET) {
        for (uint32_t j = 0; j < x->as.let_.n; j++) {
            const LetBinding *lb = &x->as.let_.bindings[j];
            const Expr *in = byval_peel_lambda(lb->init);
            if (in && in->kind == EX_CLOSURE && byval_carries_root(in, u)) {
                if (u->n_alias >= 8) return true;
                u->alias[u->n_alias++] = lb->binding;
                continue;
            }
            if (byval_capture_escapes_visit(lb->init, ud)) return true;
        }
        return byval_capture_escapes_visit(x->as.let_.body, ud);
    }
    if (x->kind == EX_CALL && !x->as.call_.fn_expr && !x->as.call_.ctor) {
        const Binding *fb = x->as.call_.fn_binding;
        const Binding *src = fb && fb->source_binding ? fb->source_binding : fb;
        const Type *ft = fb ? &fb->type : NULL;
        for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
            const Expr *a = x->as.call_.args[i];
            if (byval_carries_root(a, u)) {
                bool lent = false;
                if (ft && ft->kind == TY_FN && ft->as.fn.arg_flags &&
                    i < ft->as.fn.arity && FN_ARG_FLAG(ft->as.fn, i, FA_BORROW))
                    lent = true;
                if (!lent && src && src->nonretain_inferred && i < 32 &&
                    (src->nonretain_param_mask & (1u << i)))
                    lent = true;
                if (!lent) return true;
                continue;
            }
            if (byval_capture_escapes_visit(a, ud)) return true;
        }
        return byval_capture_escapes_visit(x->as.call_.dict_arg, ud);
    }
    return cps_visit_children(x, byval_capture_escapes_visit, ud);
}
bool elab_byval_capture_escapes(const Expr *x, const Binding *b) {
    ByvalCapUd u;
    memset(&u, 0, sizeof u);
    u.b = b;
    return byval_capture_escapes_visit(x, &u);
}
static bool byval_capture_escapes_let(const Expr *body, const LetBinding *binds,
                                      uint32_t n_binds, uint32_t k) {
    const Binding *b = binds[k].binding;
    if (elab_byval_capture_escapes(body, b)) return true;
    for (uint32_t j = k + 1; j < n_binds; j++)
        if (elab_byval_capture_escapes(binds[j].init, b)) return true;
    return false;
}

/* matched-drop-payload-of-temporary-never-dropped: a match binder that takes
 * a move-only Drop payload out of a scrutinee TEMPORARY -- `(match (mk-opt k)
 * (Some r) (peek r) (None) 0)` -- is the payload's only owner, as a `let`
 * local bound to the same value would be.  Each such binder the arm only
 * lends (a `^borrow` argument) is dropped at the arm's end.  A binder the
 * arm uses in any other way has handed the payload on, and keeps the old
 * answer (no drop). */
static Expr *drop_binder_defer(Elab *e, Binding *rb, Span span) {
    Expr *call = binder_drop_call(e, rb, span);
    if (!call) return NULL;
    Expr *d = expr_new(e->arena, EX_DEFER, TYPE_NIL, span);
    d->as.defer_.body = call;
    Binding **caps = (Binding **)arena_alloc(e->arena, sizeof(Binding *));
    caps[0] = rb;
    d->as.defer_.captures = caps;
    d->as.defer_.n_captures = 1;
    d->as.defer_.is_drop_glue = true;
    return d;
}

void elab_match_drop_owned_binders(Elab *e, const Expr *scrutinee,
                                   MatchArm *arms, uint32_t n_arms) {
    if (!e || !scrutinee || !arms) return;
    if (!init_yields_fresh_owner(scrutinee, NULL, 0, 0)) return;
    for (uint32_t ai = 0; ai < n_arms; ai++) {
        MatchArm *a = &arms[ai];
        if (!a->body || !a->pattern.ctor || a->pattern.n_bindings == 0) continue;
        if (a->body->type.kind == TY_NEVER || elab_tail_leaves(a->body)) continue;
        Expr *drops[16];
        uint32_t n = 0;
        for (uint32_t bi = 0; bi < a->pattern.n_bindings && n < 16; bi++) {
            Binding *rb = a->pattern.bindings[bi];
            if (!rb || rb->is_moved || rb->is_global) continue;
            if (!elab_sole_owner_drop_inst(e, &rb->type) &&
                !struct_drop_fields_def(e, &rb->type))
                continue;
            if (binder_drop_escapes(e, rb, a->body, a->guard)) continue;
            Expr *d = drop_binder_defer(e, rb, a->body->span);
            if (d) drops[n++] = d;
        }
        if (n == 0) continue;
        Expr **items = (Expr **)arena_alloc(e->arena, (n + 1) * sizeof(Expr *));
        items[0] = a->body;
        memcpy(items + 1, drops, n * sizeof(Expr *));
        Expr *d = expr_new(e->arena, EX_DO, a->body->type, a->body->span);
        d->as.do_.items = items;
        d->as.do_.n = n + 1;
        a->body = elab_body_under_scope_drops(e, d, a->body->span);
    }
}

/* matched-drop-payload-of-temporary-never-dropped: a `let` local of a SUM
 * whose payload is a move-only Drop value -- `(let [o (Has (mk 3))] ..)`,
 * `(let [o (mk-opt 7)] ..)` -- that the body only lends (a `^borrow`
 * argument) still owns that payload at scope exit, so the scope drops it:
 * `(defer (match o (Has __sd) (<Drop.drop> __sd) (Nope) nil))`.  The match is
 * elaborated from a form, in the `let`'s scope, with its diagnostics captured
 * and the local's state put back -- it is the compiler's, not a use; a form
 * that does not elaborate (a constructor not in scope by its bare name) is
 * no drop.  A local the body matches on, or hands on, keeps the old answer:
 * a match binder may take the payload. */
static const AdtDef *sum_drop_def(const Type *t) {
    const AdtDef *ad = NULL;
    if (t->kind == TY_ADT) ad = t->as.adt_.def;
    else if (t->kind == TY_APP) ad = type_adt_app_def(t);
    if (!ad || ad->n_ctors < 2 || ad->n_ctors > 16 || ad->is_heap || ad->is_opaque)
        return NULL;
    return ad;
}

/* Can a payload of `t` hold a move-only Drop value?  A field of a plain sum,
 * or a type argument of an applied one.  Cheap; the elaborated match below
 * decides per binder. */
static bool sum_may_hold_drop(Elab *e, const Type *t, const AdtDef *ad) {
    if (t->kind == TY_APP) {
        for (const Type *x = t; x && x->kind == TY_APP; x = x->as.app.fn)
            if (x->as.app.arg && (elab_sole_owner_drop_inst(e, x->as.app.arg) ||
                                  struct_drop_fields_def(e, x->as.app.arg)))
                return true;
        return false;
    }
    for (uint32_t ci = 0; ci < ad->n_ctors; ci++)
        for (uint32_t fi = 0; ad->ctors[ci] && fi < ad->ctors[ci]->n_fields; fi++) {
            const Type *ft = ad->ctors[ci]->fields[fi].full_type;
            if (ft && (elab_sole_owner_drop_inst(e, ft) || struct_drop_fields_def(e, ft)))
                return true;
        }
    return false;
}

/* `(defer (match <scrut> (C __sd ...) (<Drop.drop> __sd) ...))`: the scope
 * drop of a sum's Drop payload.  `scrut` is the local `b` itself, or, with
 * `field` set, `(.field b)` -- a struct local's field of sum type `t`. */
static Expr *sum_drop_defer_path(Elab *e, Binding *b, const char *const *path,
                                 uint32_t np, const Type *t, const AdtDef *ad,
                                 Span span) {
    if (!sum_may_hold_drop(e, t, ad)) return NULL;
    if (!b->name || scope_lookup(e->scope, b->name) != b) return NULL;
    Form **items = (Form **)arena_alloc(e->arena, (2 + 2 * ad->n_ctors) * sizeof(Form *));
    uint32_t n = 0;
    items[n++] = form_sym(e->arena, span, e->sym_match);
    {
        Form *cur = form_sym(e->arena, span, b->name);
        for (uint32_t k = 0; k < np; k++) {
            char acc[128];
            if (!path[k] ||
                snprintf(acc, sizeof acc, ".%s", path[k]) >= (int)sizeof acc)
                return NULL;
            Form **get = (Form **)arena_alloc(e->arena, 2 * sizeof(Form *));
            get[0] = form_sym(e->arena, span, intern_cstr(e->st, acc));
            get[1] = cur;
            cur = form_list(e->arena, span, get, 2);
        }
        items[n++] = cur;
    }
    for (uint32_t ci = 0; ci < ad->n_ctors; ci++) {
        const CtorDef *c = ad->ctors[ci];
        if (!c || !c->name) return NULL;
        Form **pat = (Form **)arena_alloc(e->arena, (1 + c->n_fields) * sizeof(Form *));
        pat[0] = form_sym(e->arena, span, intern_cstr(e->st, c->name));
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            char nm[48];
            snprintf(nm, sizeof nm, "__sd_%u", elab_fresh_id(e));
            pat[1 + fi] = form_sym(e->arena, span, intern_cstr(e->st, nm));
        }
        items[n++] = form_list(e->arena, span, pat, 1 + c->n_fields);
        items[n++] = form_nil(e->arena, span);
    }
    Form *mf = form_list(e->arena, span, items, n);
    Binding saved = *b;
    diag_push_capture();
    Expr *m = elab_form(e, mf);
    uint32_t errs = diag_pop_capture();
    *b = saved;
    if (!m || errs || m->kind != EX_MATCH) return NULL;
    bool any = false;
    for (uint32_t ai = 0; ai < m->as.match_.n_arms; ai++) {
        MatchArm *a = &m->as.match_.arms[ai];
        Expr *calls[16];
        uint32_t nc = 0;
        for (uint32_t bi = 0; bi < a->pattern.n_bindings && nc < 16; bi++) {
            Binding *rb = a->pattern.bindings[bi];
            Expr *call = rb ? binder_drop_call(e, rb, span) : NULL;
            if (!call) continue;
            calls[nc++] = call;
        }
        if (nc == 0) continue;
        any = true;
        Expr **its = (Expr **)arena_alloc(e->arena, (nc + 1) * sizeof(Expr *));
        memcpy(its, calls, nc * sizeof(Expr *));
        its[nc] = a->body;
        Expr *d = expr_new(e->arena, EX_DO, a->body->type, span);
        d->as.do_.items = its;
        d->as.do_.n = nc + 1;
        a->body = d;
    }
    if (!any) return NULL;
    Expr *d = expr_new(e->arena, EX_DEFER, TYPE_NIL, span);
    d->as.defer_.body = m;
    Binding **caps = (Binding **)arena_alloc(e->arena, sizeof(Binding *));
    caps[0] = b;
    d->as.defer_.captures = caps;
    d->as.defer_.n_captures = 1;
    d->as.defer_.is_drop_glue = true;
    return d;
}

static Expr *sum_drop_defer_at(Elab *e, Binding *b, const char *field, const Type *t,
                               const AdtDef *ad, Span span) {
    const char *path[1] = { field };
    return sum_drop_defer_path(e, b, path, field ? 1 : 0, t, ad, span);
}

static Expr *sum_drop_defer(Elab *e, Binding *b, const AdtDef *ad, Span span) {
    return sum_drop_defer_at(e, b, NULL, &b->type, ad, span);
}

/* `(defer (<Drop.drop> (.fi b)))`, the scope-exit drop of `b`'s Drop field. */
static Expr *drop_field_defer(Elab *e, Binding *b, const AdtDef *ad, const CtorDef *ctor,
                              uint32_t fi, const Type *ft, struct TypeClassInstance *di,
                              Span span) {
    Expr *var_expr = expr_new(e->arena, EX_VAR, b->type, span);
    var_expr->as.var.binding = b;
    Expr *gf = expr_new(e->arena, EX_GET_FIELD, *ft, span);
    gf->as.get_field_.struct_expr = var_expr;
    gf->as.get_field_.field_idx = fi;
    gf->as.get_field_.adt_def = ad;
    gf->as.get_field_.adt_ctor = ctor;
    Expr *call = expr_new(e->arena, EX_CALL, TYPE_NIL, span);
    call->as.call_.fn_binding = di->method_impls[0]->binding;
    call->as.call_.n_args = 1;
    call->as.call_.args = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
    call->as.call_.args[0] = gf;
    Expr *d = expr_new(e->arena, EX_DEFER, TYPE_NIL, span);
    d->as.defer_.body = call;
    Binding **caps = (Binding **)arena_alloc(e->arena, sizeof(Binding *));
    caps[0] = b;
    d->as.defer_.captures = caps;
    d->as.defer_.n_captures = 1;
    d->as.defer_.is_drop_glue = true;
    return d;
}

/* matched-drop-payload-of-temporary-never-dropped (a payload moved on one
 * path only): `b`'s Drop field escapes somewhere in the `let` body, so the
 * scope cannot drop it -- but when every escape sits in the arms of the
 * body's tail `if` / `match`, an arm that neither hands the field on nor
 * names the struct whole still owns it at its end.  Such an arm becomes
 * `(do <arm> (defer <drop>))`, as elab_branch_with_scope_drop releases a
 * Drop local another arm handed on.  An arm that escapes is walked into when
 * it is a join of its own; anything else -- an arm that leaves, an `if`
 * with no else, a struct named in a scrutinee -- is left to leak, as before.
 * A drop goes only on a path that never hands the field on, so it is never
 * a second one. */
typedef struct {
    Binding *b; const AdtDef *ad; const CtorDef *ctor;
    uint32_t fi; const Type *ft; struct TypeClassInstance *di; Span span;
    bool sum;   /* drop the whole sum local (sum_drop_defer), not field fi */
    bool deep;  /* field fi is a struct owning a Drop value (drop_field_deep_defer) */
    bool binder;   /* b is a match binder: drop what it owns (drop_binder_defer) */
} DropFieldArmMk;
static bool drop_field_into_arms(Elab *e, Expr **slot, const DropFieldUseUd *u,
                                 const DropFieldArmMk *mk, int depth) {
    Expr *x = slot ? *slot : NULL;
    if (!x || depth > 16) return false;
    if (!drop_field_use_escapes(x, u)) {
        if (x->type.kind == TY_NEVER || elab_tail_leaves(x)) return false;
        Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
        items[0] = x;
        items[1] = mk->binder ? drop_binder_defer(e, mk->b, mk->span)
                 : mk->sum ? (mk->fi == UINT32_MAX
                                  ? sum_drop_defer(e, mk->b, mk->ad, mk->span)
                                  : sum_drop_defer_at(e, mk->b, mk->ctor->fields[mk->fi].name,
                                                      mk->ft, mk->ad, mk->span))
                           : mk->deep ? drop_field_deep_defer(e, mk->b, mk->ad, mk->ctor,
                                                              mk->fi, mk->ft, mk->span)
                           : drop_field_defer(e, mk->b, mk->ad, mk->ctor, mk->fi, mk->ft,
                                              mk->di, mk->span);
        if (!items[1]) return false;
        /* Before this drop the field leaked on every path, and no ^multishot
         * program was refused for it: under a multi-resuming handler CPS
         * strips it again rather than TUR-E0500 refusing the program. */
        items[1]->as.defer_.resume_once_drop = true;
        Expr *d = expr_new(e->arena, EX_DO, x->type, mk->span);
        d->as.do_.items = items;
        d->as.do_.n = 2;
        *slot = d;
        return true;
    }
    bool any = false;
    switch (x->kind) {
    case EX_IF:
        if (!x->as.if_.else_or_null || drop_field_use_escapes(x->as.if_.cond, u))
            return false;
        any |= drop_field_into_arms(e, &x->as.if_.then_, u, mk, depth + 1);
        any |= drop_field_into_arms(e, &x->as.if_.else_or_null, u, mk, depth + 1);
        return any;
    case EX_MATCH: {
        /* A match on the sum local itself: its arms' binders hold the payload.
         * Each binder that owns a Drop value is walked on its own, as a root:
         * the paths of its arm that never hand it on drop it, and an arm that
         * lends it throughout drops it at its end.  An arm binding the whole
         * value, or naming the local, is left alone. */
        const Expr *sc = x->as.match_.scrutinee;
        while (sc && sc->kind == EX_ASCRIBE) sc = sc->as.ascribe_.inner;
        if (mk->sum && !mk->binder && mk->fi == UINT32_MAX && sc &&
            sc->kind == EX_VAR && sc->as.var.binding == mk->b) {
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                MatchArm *a = &x->as.match_.arms[i];
                if (a->pattern.is_var && a->pattern.var_binding) continue;
                if (drop_field_use_escapes(a->guard, u) ||
                    drop_field_use_escapes(a->body, u))
                    continue;
                for (uint32_t bi = 0; bi < a->pattern.n_bindings; bi++) {
                    Binding *rb = a->pattern.bindings[bi];
                    if (!rb) continue;
                    bool whole = elab_sole_owner_drop_inst(e, &rb->type) != NULL;
                    if (!whole && !struct_drop_fields_def(e, &rb->type)) continue;
                    DropFieldUseUd ub = { rb, whole ? UINT32_MAX : DROP_FI_ANY, e };
                    if (rb->is_moved || drop_field_use_escapes(a->guard, &ub)) continue;
                    DropFieldArmMk mb = *mk;
                    mb.b = rb;
                    mb.binder = true;
                    any |= drop_field_into_arms(e, &a->body, &ub, &mb, depth + 1);
                }
            }
            return any;
        }
        if (drop_field_use_escapes(x->as.match_.scrutinee, u)) return false;
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
            if (drop_field_use_escapes(x->as.match_.arms[i].guard, u)) return false;
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
            any |= drop_field_into_arms(e, &x->as.match_.arms[i].body, u, mk, depth + 1);
        return any;
    }
    case EX_DO: {
        uint32_t n = x->as.do_.n;
        if (n == 0) return false;
        const Expr *last = x->as.do_.items[n - 1];
        if (!last || last->kind == EX_DEFER) return false;
        for (uint32_t i = 0; i + 1 < n; i++)
            if (drop_field_use_escapes(x->as.do_.items[i], u)) return false;
        return drop_field_into_arms(e, &x->as.do_.items[n - 1], u, mk, depth + 1);
    }
    case EX_LET:
        for (uint32_t i = 0; i < x->as.let_.n; i++)
            if (drop_field_use_escapes(x->as.let_.bindings[i].init, u)) return false;
        return drop_field_into_arms(e, &x->as.let_.body, u, mk, depth + 1);
    default:
        return false;
    }
}

/* matched-drop-payload-of-temporary-never-dropped (`set!`): store `set` (an
 * EX_SET) only after `drop` -- the drop-glue `(defer ...)` releasing the
 * value it overwrites -- and only after the new value is computed: it may
 * perform, or read the old value through a borrow.
 *   (let [__setv value] (do (do nil (defer <drop>)) (set! b __setv)))
 * The defer trails its own `do` (the `nil` is the value a CPS-threaded block
 * needs), so it fires as that block ends, i.e. at once.
 * It is a resume_once_drop: a continuation resumed twice would run it twice
 * on a value the runs share, so CPS strips it from a program that may, the
 * interpreter skips it after a multi-shot resume, and TUR-E0500 does not
 * count it -- the old value leaks there, as every overwrite did before. */
Expr *elab_set_drop_old_first(Elab *e, Expr *set, Expr *drop) {
    if (!set || set->kind != EX_SET || !drop || drop->kind != EX_DEFER) return set;
    drop->as.defer_.resume_once_drop = true;
    Expr **one = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
    one[0] = expr_new(e->arena, EX_NIL_LIT, TYPE_NIL, set->span);
    one[1] = drop;
    Expr *dd = expr_new(e->arena, EX_DO, TYPE_NIL, set->span);
    dd->as.do_.items = one;
    dd->as.do_.n = 2;
    drop = dd;
    Expr *value = set->as.set_.value;
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    memset(lb, 0, sizeof(*lb));
    char nm[48];
    snprintf(nm, sizeof nm, "__setv_%u", elab_fresh_id(e));
    const Symbol *sym = symtab_intern(e->st, strslice(nm, (uint32_t)strlen(nm)));
    Binding *tb = binding_new(e, sym, value->type, false, false, value->span);
    lb->binding = tb;
    lb->init = value;
    Expr *st = expr_new(e->arena, EX_SET, TYPE_NIL, set->span);
    st->as.set_ = set->as.set_;
    Expr *tv = expr_new(e->arena, EX_VAR, value->type, value->span);
    tv->as.var.binding = tb;
    st->as.set_.value = tv;
    Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
    items[0] = drop;
    items[1] = st;
    Expr *d = expr_new(e->arena, EX_DO, TYPE_NIL, set->span);
    d->as.do_.items = items;
    d->as.do_.n = 2;
    Expr *let = expr_new(e->arena, EX_LET, TYPE_NIL, set->span);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = d;
    return let;
}

/* A struct or sum local whose scope exit drops what it owns -- its Drop
 * fields, or the Drop payload of the sum it is -- with no escape anywhere in
 * its body owns, at every `set!` of it in that body, the whole old value.
 * That `set!` used to overwrite it without a drop; it now releases the part
 * `mk` names first (elab_set_drop_old_first).  A lambda that set!s the local
 * captures it, which is an escape, so no `set!` here is inside one. */
typedef struct {
    Elab *e; Binding *b; int kind;   /* 0: sum local, 1: sum field, 2: Drop field,
                                      * 3: a struct field owning one (deep) */
    const AdtDef *ad; const CtorDef *ctor; uint32_t fi; const Type *ft;
    struct TypeClassInstance *di; Span span;
} SetDropOldUd;
static bool set_drop_old_visit(const Expr *cx, void *ud) {
    SetDropOldUd *u = (SetDropOldUd *)ud;
    Expr *x = (Expr *)cx;
    if (!x || x->kind == EX_FN || x->kind == EX_FN_DEF || x->kind == EX_CLOSURE)
        return false;
    if (x->kind != EX_SET || x->as.set_.target != u->b)
        return cps_visit_children(x, set_drop_old_visit, ud);
    (void)set_drop_old_visit(x->as.set_.value, ud);
    Expr *d = u->kind == 0 ? sum_drop_defer(u->e, u->b, u->ad, u->span)
            : u->kind == 1 ? sum_drop_defer_at(u->e, u->b, u->ctor->fields[u->fi].name,
                                               u->ft, u->ad, u->span)
            : u->kind == 3 ? drop_field_deep_defer(u->e, u->b, u->ad, u->ctor, u->fi,
                                                   u->ft, u->span)
                           : drop_field_defer(u->e, u->b, u->ad, u->ctor, u->fi, u->ft,
                                              u->di, u->span);
    if (!d || d->kind != EX_DEFER) return false;
    Expr *w = elab_set_drop_old_first(u->e, x, d);
    if (w != x) *x = *w;
    return false;
}

Expr *elab_drop_field_scope_drops(Elab *e, LetBinding *binds, uint32_t n_binds,
                                  const bool *moved_during_init, Expr *body,
                                  Span span) {
    Expr *drops[32];
    uint32_t n_drops = 0;
    for (uint32_t k = 0; k < n_binds && n_drops < 32; k++) {
        Binding *b = binds[k].binding;
        if (!b || b->is_global || b->shared_view || b->is_borrow) continue;
        const AdtDef *sd = sum_drop_def(&b->type);
        if (sd) {
            if ((moved_during_init && moved_during_init[k]) || b->is_moved ||
                is_binding_consumed(body, b) ||
                !init_yields_fresh_owner(binds[k].init, binds, n_binds, 0))
                continue;
            DropFieldUseUd u = { b, UINT32_MAX, e };
            bool esc = drop_field_use_escapes(body, &u);
            for (uint32_t j = 0; j < n_binds && !esc; j++)
                if (j != k) esc = drop_field_use_escapes(binds[j].init, &u);
            if (esc) {
                bool sib = false;
                for (uint32_t j = 0; j < n_binds && !sib; j++)
                    if (j != k && drop_field_use_escapes(binds[j].init, &u)) sib = true;
                if (!sib) {
                    DropFieldArmMk mk = { b, sd, NULL, UINT32_MAX, NULL, NULL, span, true,
                                          false, false };
                    (void)drop_field_into_arms(e, &body, &u, &mk, 0);
                }
                continue;
            }
            Expr *d = sum_drop_defer(e, b, sd, span);
            if (d) {
                drops[n_drops++] = d;
                if (b->is_mut) {
                    SetDropOldUd su = { e, b, 0, sd, NULL, 0, NULL, NULL, span };
                    (void)set_drop_old_visit(body, &su);
                }
            }
            continue;
        }
        if (b->type.kind != TY_ADT) continue;
        const AdtDef *ad = b->type.as.adt_.def;
        if (!ad || ad->n_ctors != 1 || ad->is_heap || ad->is_opaque ||
            ad->n_type_params > 0 || !adt_is_byvalue_product(ad))
            continue;
        if ((moved_during_init && moved_during_init[k]) || b->is_moved ||
            is_binding_consumed(body, b))
            continue;
        if (!init_yields_fresh_owner(binds[k].init, binds, n_binds, 0)) continue;
        const CtorDef *ctor = ad->ctors[0];
        for (uint32_t fi = 0; fi < ctor->n_fields && n_drops < 32; fi++) {
            const Type *ft = ctor->fields[fi].full_type;
            struct TypeClassInstance *di = ft ? elab_sole_owner_drop_inst(e, ft) : NULL;
            /* A field that is a sum holding a Drop payload, `(Option Res)`:
             * dropped through a match on the field, as a sum local is. */
            const AdtDef *fsd = (!di && ft && ctor->fields[fi].name) ? sum_drop_def(ft) : NULL;
            if (fsd && !sum_may_hold_drop(e, ft, fsd)) fsd = NULL;
            /* A field that is itself a struct owning a Drop value, `Outer`'s
             * `Box1`: released leaf by leaf (drop_field_deep_defer). */
            bool deep = !di && !fsd && ft && struct_drop_fields_def(e, ft);
            if (!di && !fsd && !deep) continue;
            DropFieldUseUd u = { b, fi, e };
            bool sib = false;
            for (uint32_t j = 0; j < n_binds && !sib; j++)
                if (j != k && drop_field_use_escapes(binds[j].init, &u)) sib = true;
            if (sib) continue;
            if (drop_field_use_escapes(body, &u)) {
                DropFieldArmMk mk = { b, fsd ? fsd : ad, ctor, fi, ft, di, span,
                                      fsd != NULL, deep, false };
                (void)drop_field_into_arms(e, &body, &u, &mk, 0);
                continue;
            }
            Expr *d = fsd  ? sum_drop_defer_at(e, b, ctor->fields[fi].name, ft, fsd, span)
                    : deep ? drop_field_deep_defer(e, b, ad, ctor, fi, ft, span)
                           : drop_field_defer(e, b, ad, ctor, fi, ft, di, span);
            if (d) {
                drops[n_drops++] = d;
                if (b->is_mut) {
                    SetDropOldUd su = { e, b, fsd ? 1 : deep ? 3 : 2, fsd ? fsd : ad, ctor,
                                        fi, ft, di, span };
                    (void)set_drop_old_visit(body, &su);
                }
            }
        }
    }
    if (n_drops == 0) return body;
    if (body->kind != EX_DO) {
        Expr **items = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
        items[0] = body;
        Expr *w = expr_new(e->arena, EX_DO, body->type, span);
        w->as.do_.items = items;
        w->as.do_.n = 1;
        body = w;
    }
    body = elab_body_under_scope_drops(e, body, span);
    uint32_t new_n = body->as.do_.n + n_drops;
    Expr **items = (Expr **)arena_alloc(e->arena, new_n * sizeof(Expr *));
    memcpy(items, body->as.do_.items, body->as.do_.n * sizeof(Expr *));
    memcpy(items + body->as.do_.n, drops, n_drops * sizeof(Expr *));
    body->as.do_.items = items;
    body->as.do_.n = new_n;
    return body;
}

Expr *elab_drop_glue_defer(Elab *e, Binding *b, struct TypeClassInstance *di,
                           Span span) {
    Binding *dm = di->method_impls[0]->binding;
    Expr *var_expr = expr_new(e->arena, EX_VAR, b->type, span);
    var_expr->as.var.binding = b;

    Expr *drop_call = expr_new(e->arena, EX_CALL, TYPE_NIL, span);
    drop_call->as.call_.fn_binding = dm;
    drop_call->as.call_.n_args = 1;
    drop_call->as.call_.args = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
    drop_call->as.call_.args[0] = var_expr;

    Expr *defer_expr = expr_new(e->arena, EX_DEFER, TYPE_NIL, span);
    defer_expr->as.defer_.body = drop_call;
    uint32_t n_free = 0;
    Binding **free_vars = collect_free_vars(drop_call, NULL, 0, NULL, 0, &n_free);
    Binding **captures = NULL;
    uint8_t n_captures = 0;
    if (n_free > 0) {
        captures = (Binding **)arena_alloc(e->arena, n_free * sizeof(Binding *));
        memcpy(captures, free_vars, n_free * sizeof(Binding *));
        n_captures = (uint8_t)n_free;
    }
    free(free_vars);
    defer_expr->as.defer_.captures = captures;
    defer_expr->as.defer_.n_captures = n_captures;
    defer_expr->as.defer_.is_drop_glue = true;
    return defer_expr;
}

/* defer-reads-local-after-its-scope-exit-drop: the body a `let` appends its
 * scope-exit drops to.
 *
 * A `do` fires its defers last-registered-first, and the drops are appended
 * after the body, so in one `do` they ran BEFORE every `(defer ...)` the body
 * declared -- a defer that read the local read a freed cell.  The bindings
 * are older than anything in the body; their release is the last thing the
 * scope does.  So when the body declares a defer of its own it becomes the
 * single item of an outer `do`, and the drops go on that one: the inner
 * block's defers fire as it ends, on every kind of exit, and the drops after
 * them.  A body with no defer of its own is returned as it is. */
Expr *elab_body_under_scope_drops(Elab *e, Expr *body, Span span) {
    if (!body || body->kind != EX_DO) return body;
    bool own_defer = false;
    for (uint32_t i = 0; i < body->as.do_.n && !own_defer; i++) {
        const Expr *it = body->as.do_.items[i];
        own_defer = it && it->kind == EX_DEFER && !it->as.defer_.is_drop_glue;
    }
    if (!own_defer) return body;
    Expr **items = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
    items[0] = body;
    Expr *outer = expr_new(e->arena, EX_DO, body->type, span);
    outer->as.do_.items = items;
    outer->as.do_.n = 1;
    return outer;
}

/* affine-drop-handle-consumed-in-one-branch-double-frees: `branch` is an arm
 * of an `if` / `match` that did not hand the Drop-owning local `b` on, while
 * a sibling arm did.  After the join nothing can tell the two paths apart, so
 * the let cannot decide `b`'s scope-exit drop: dropping it frees it twice on
 * the path that moved it, and not dropping it leaks it on this one.  So this
 * arm releases it, and the join then reads `b` as moved.  The arm keeps its
 * value and type; the drop is the same `(defer (<Drop.drop> b))` glue the let
 * would have appended, in the same trailing position. */
static void return_owes_drop(Elab *e, Expr *ret, Binding *b, Expr *drop_call);
static bool binding_in(Binding *const *v, uint32_t n, const Binding *b);

Expr *elab_branch_with_scope_drop(Elab *e, Expr *branch, Binding *b, Span span) {
    /* An arm that is a `return` never reaches a trailing defer, so the
     * `return` runs the drop itself (return_.owed_drops).  Not when this
     * `return` is the one that hands `b` on: reached through a nested arm
     * below, the arm as a whole kept `b` while this path did not. */
    if (branch->kind == EX_RETURN) {
        if (binding_in(branch->as.return_.moved, branch->as.return_.n_moved, b))
            return branch;
        Expr *glue = elab_drop_glue_defer(e, b, b->scope_drop_inst, span);
        return_owes_drop(e, branch, b, glue->as.defer_.body);
        return branch;
    }
    /* do-ending-in-return-is-not-seen-as-leaving: an arm that does something
     * and then leaves -- `(do (log) (return 0))`, a `let` whose body returns,
     * an inner `if` / `match` every arm of which leaves -- never reaches a
     * drop appended after it either.  The drop goes on the exit itself, each
     * exit of a nested join. */
    if (branch->type.kind != TY_NEVER && elab_tail_leaves(branch)) {
        if (branch->kind == EX_LET) {
            branch->as.let_.body =
                elab_branch_with_scope_drop(e, branch->as.let_.body, b, span);
            return branch;
        }
        if (branch->kind == EX_DO) {
            uint32_t n = branch->as.do_.n;
            while (n > 0 && branch->as.do_.items[n - 1] &&
                   branch->as.do_.items[n - 1]->kind == EX_DEFER &&
                   branch->as.do_.items[n - 1]->as.defer_.is_drop_glue)
                n--;
            if (n > 0) {
                branch->as.do_.items[n - 1] =
                    elab_branch_with_scope_drop(e, branch->as.do_.items[n - 1], b, span);
                return branch;
            }
        }
        if (branch->kind == EX_IF && branch->as.if_.else_or_null) {
            branch->as.if_.then_ =
                elab_branch_with_scope_drop(e, branch->as.if_.then_, b, span);
            branch->as.if_.else_or_null =
                elab_branch_with_scope_drop(e, branch->as.if_.else_or_null, b, span);
            return branch;
        }
        if (branch->kind == EX_MATCH) {
            for (uint32_t a = 0; a < branch->as.match_.n_arms; a++)
                branch->as.match_.arms[a].body =
                    elab_branch_with_scope_drop(e, branch->as.match_.arms[a].body,
                                                b, span);
            return branch;
        }
    }
    /* An arm that panics (or is otherwise `!`) never reaches a trailing
     * defer either.  Its unwind fires what the frame holds, so the drop is
     * registered AHEAD of the arm: the arm still owns `b` throughout (it did
     * not hand it on), and a `catch-unwind` that resumes the program then
     * finds it released (caught-panic-skips-scope-exit-drops).  Only when
     * the arm uses `b` at most as a `^borrow` argument: a nested arm that
     * hands `b` on and then leaves does not count as consuming it at this
     * arm's end, and a leading drop would release it a second time there. */
    if (branch->type.kind == TY_NEVER || branch->kind == EX_PANIC ||
        branch->kind == EX_PANIC_WITH) {
        if (!spec_drop_uses_ok(branch, b, 0)) return branch;
        Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
        items[0] = elab_drop_glue_defer(e, b, b->scope_drop_inst, span);
        items[1] = branch;
        Expr *d = expr_new(e->arena, EX_DO, branch->type, span);
        d->as.do_.items = items;
        d->as.do_.n = 2;
        return d;
    }
    Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
    items[0] = branch;
    items[1] = elab_drop_glue_defer(e, b, b->scope_drop_inst, span);
    Expr *d = expr_new(e->arena, EX_DO, branch->type, span);
    d->as.do_.items = items;
    d->as.do_.n = 2;
    return d;
}

/* Does control never fall out of the end of `x`?  A `return`, a panic or a
 * `!`-typed expression leaves; so does a `do` or `let` body whose last item
 * leaves, and an `if` / `match` every arm of which leaves (an `if` with no
 * else, and a `^non-exhaustive` match, fall through on the missing path).
 * The scope-exit drops a `let` appends after its body are skipped: they sit
 * behind a last item that already left.
 *
 * Every join asks this one question -- the move check and linear check of an
 * `if`, a `match`'s ArmMoves / ArmLinear and its result type, a `while` body
 * (do-ending-in-return-is-not-seen-as-leaving: they used to ask the arm's top
 * node only, so `(do (rel h) (return 0))` was merged as an arm that carries
 * on).  emit_tail_leaves is the emitter's copy. */
bool elab_tail_leaves(const Expr *x) {
    while (x) {
        if (x->type.kind == TY_NEVER || x->kind == EX_RETURN ||
            x->kind == EX_PANIC || x->kind == EX_PANIC_WITH)
            return true;
        if (x->kind == EX_LET) { x = x->as.let_.body; continue; }
        if (x->kind == EX_IF) {
            if (!x->as.if_.else_or_null || !elab_tail_leaves(x->as.if_.then_))
                return false;
            x = x->as.if_.else_or_null;
            continue;
        }
        if (x->kind == EX_MATCH) {
            if (x->as.match_.n_arms == 0 || x->as.match_.non_exhaustive)
                return false;
            for (uint32_t a = 0; a < x->as.match_.n_arms; a++)
                if (!elab_tail_leaves(x->as.match_.arms[a].body)) return false;
            return true;
        }
        if (x->kind != EX_DO) return false;
        uint32_t n = x->as.do_.n;
        while (n > 0 && x->as.do_.items[n - 1] &&
               x->as.do_.items[n - 1]->kind == EX_DEFER &&
               x->as.do_.items[n - 1]->as.defer_.is_drop_glue)
            n--;
        if (n == 0) return false;
        x = x->as.do_.items[n - 1];
    }
    return false;
}

bool elab_expr_is_borrowed_view(const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    if (!x || x->kind != EX_CALL) return false;
    const Binding *fb = x->as.call_.fn_binding;
    for (int hop = 0; fb && hop < 4; hop++, fb = fb->source_binding)
        if (fb->returns_borrowed_view) return true;
    return false;
}

bool elab_fresh_linear_unowned(Elab *e, const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    if (!x || x->kind != EX_CALL || !ty_carries_linear(x->type)) return false;
    if (elab_expr_is_borrowed_view(x)) return false;
    return elab_fresh_sole_owner_drop_inst(e, &x->type, x) == NULL;
}

void elab_note_discarded_linear(Elab *e, Expr *const *items, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        /* discarded-partial-application-is-silent: a statement that is a
         * call with too few arguments builds a closure nobody calls -- the
         * function never runs. */
        const Expr *pap = items[i];
        while (pap && pap->kind == EX_ASCRIBE) pap = pap->as.ascribe_.inner;
        if (pap && pap->from_pap)
            diag_emit_with_code(DIAG_WARNING, items[i]->span,
                                TUR_W0047_DISCARDED_PARTIAL_APPLICATION,
                                "this call passes too few arguments: it builds a "
                                "partial application of type %s and discards it, "
                                "so the function never runs",
                                type_name(pap->type));
        if (!items[i] || !elab_fresh_linear_unowned(e, items[i])) continue;
        diag_emit_with_code(DIAG_ERROR, items[i]->span, TUR_E0100_LINEAR_DROPPED,
                            "linear value of type %s is discarded here without "
                            "being consumed -- bind it and consume it",
                            type_name(items[i]->type));
    }
}

void arm_moves_begin(Elab *e, ArmMoves *am, uint32_t n_arms) {
    memset(am, 0, sizeof(*am));
    am->n_arms = n_arms;
    am->n = move_state_snapshot_bindings(e->scope, &am->b, &am->moved_before);
    am->usage_before = usage_state_capture_current(am->b, am->n);
    uint32_t na = n_arms ? n_arms : 1;
    am->arm_moved  = (bool **)calloc(na, sizeof(bool *));
    am->arm_usage  = (UsageState **)calloc(na, sizeof(UsageState *));
    am->arm_leaves = (bool *)calloc(na, sizeof(bool));
    if (!am->arm_moved || !am->arm_usage || !am->arm_leaves) {
        fprintf(stderr, "tur: oom\n");
        abort();
    }
}

void arm_moves_enter(ArmMoves *am) {
    if (!am->b) return;
    move_state_restore(am->b, am->moved_before, am->n);
    usage_state_restore(am->b, am->usage_before, am->n);
}

void arm_moves_leave(ArmMoves *am, uint32_t ai, const Expr *body) {
    if (!am->b || ai >= am->n_arms) return;
    free(am->arm_moved[ai]);
    free(am->arm_usage[ai]);
    am->arm_moved[ai] = move_state_capture_current(am->b, am->n);
    am->arm_usage[ai] = usage_state_capture_current(am->b, am->n);
    am->arm_leaves[ai] = body && elab_tail_leaves(body);
    arm_moves_enter(am);
}

static void arm_moves_note_drop(ArmMoves *am, uint32_t ai, Binding *b) {
    if (am->n_drops == am->cap_drops) {
        am->cap_drops = am->cap_drops ? am->cap_drops * 2 : 8;
        am->drop_binding = (Binding **)realloc(am->drop_binding,
                                               am->cap_drops * sizeof(Binding *));
        am->drop_arm = (uint32_t *)realloc(am->drop_arm,
                                           am->cap_drops * sizeof(uint32_t));
        if (!am->drop_binding || !am->drop_arm) {
            fprintf(stderr, "tur: oom\n");
            abort();
        }
    }
    am->drop_binding[am->n_drops] = b;
    am->drop_arm[am->n_drops] = ai;
    am->n_drops++;
}

void arm_moves_merge(ArmMoves *am) {
    if (!am->b) return;
    for (uint32_t i = 0; i < am->n; i++) {
        Binding *mb = am->b[i];
        bool before = am->moved_before[i];
        /* Voters are the arms that reach the code after the match. */
        bool any_voter = false, all_moved = true;
        bool any_consumed = false, all_consumed = true;
        UsageState usage = am->usage_before[i];
        for (uint32_t ai = 0; ai < am->n_arms; ai++) {
            if (!am->arm_moved[ai]) continue;
            if (am->arm_usage[ai][i] > usage && !am->arm_leaves[ai])
                usage = am->arm_usage[ai][i];
            if (am->arm_leaves[ai]) continue;
            any_voter = true;
            if (!am->arm_moved[ai][i]) all_moved = false;
            if (elab_path_consumed(mb, before, am->arm_moved[ai][i],
                                   am->usage_before[i], am->arm_usage[ai][i]))
                any_consumed = true;
            else
                all_consumed = false;
        }
        mb->is_moved = before || (any_voter && all_moved);
        if (g_opt_owned_containers) {
            bool some = false;
            for (uint32_t ai = 0; ai < am->n_arms && !some; ai++)
                some = am->arm_moved[ai] && !am->arm_leaves[ai] && am->arm_moved[ai][i];
            elab_owned_join_moved(mb, before, some);
        }
        if (usage_state_is_per_path(mb)) mb->usage_state = usage;
        if (before || !mb->scope_drop_inst || !any_consumed) continue;
        /* Some arm that continues handed it on.  Every arm that did not --
         * continuing or leaving -- still owns it and releases it. */
        (void)all_consumed;
        for (uint32_t ai = 0; ai < am->n_arms; ai++) {
            if (!am->arm_moved[ai]) continue;
            if (elab_path_consumed(mb, before, am->arm_moved[ai][i],
                                   am->usage_before[i], am->arm_usage[ai][i]))
                continue;
            arm_moves_note_drop(am, ai, mb);
        }
        mb->is_moved = true;
    }
}

void arm_moves_apply(Elab *e, ArmMoves *am, MatchArm *arms, Span span) {
    for (uint32_t k = 0; k < am->n_drops; k++) {
        MatchArm *arm = &arms[am->drop_arm[k]];
        if (arm->body)
            arm->body = elab_branch_with_scope_drop(e, arm->body,
                                                    am->drop_binding[k], span);
    }
}

void arm_moves_free(ArmMoves *am) {
    if (am->arm_moved)
        for (uint32_t ai = 0; ai < am->n_arms; ai++) free(am->arm_moved[ai]);
    if (am->arm_usage)
        for (uint32_t ai = 0; ai < am->n_arms; ai++) free(am->arm_usage[ai]);
    free(am->arm_moved);
    free(am->arm_usage);
    free(am->arm_leaves);
    free(am->moved_before);
    free(am->usage_before);
    free(am->b);
    free(am->drop_binding);
    free(am->drop_arm);
    memset(am, 0, sizeof(*am));
}

void arm_linear_begin(Elab *e, ArmLinear *al, uint32_t n_arms) {
    memset(al, 0, sizeof(*al));
    al->n_arms = n_arms;
    al->n = linear_state_snapshot_bindings(e->scope, &al->b, &al->before);
    uint32_t na = n_arms ? n_arms : 1;
    al->arm = (bool **)calloc(na, sizeof(bool *));
    al->arm_leaves = (bool *)calloc(na, sizeof(bool));
    if (!al->arm || !al->arm_leaves) {
        fprintf(stderr, "tur: oom\n");
        abort();
    }
}

void arm_linear_enter(ArmLinear *al) {
    if (al->b) linear_state_restore(al->b, al->before, al->n);
}

void arm_linear_leave(ArmLinear *al, uint32_t ai, const Expr *body) {
    if (!al->b || ai >= al->n_arms) return;
    free(al->arm[ai]);
    al->arm[ai] = linear_state_capture_current(al->b, al->n);
    al->arm_leaves[ai] = elab_tail_leaves(body);
    arm_linear_enter(al);
}

bool arm_linear_merge(ArmLinear *al, Span span) {
    if (!al->b) return true;
    /* The first arm that carries on is the reference; an arm that leaves
     * never reaches the merge and does not vote. */
    int ref = -1;
    for (uint32_t ai = 0; ai < al->n_arms && ref < 0; ai++)
        if (al->arm[ai] && !al->arm_leaves[ai]) ref = (int)ai;
    bool ok = true;
    for (uint32_t i = 0; i < al->n; i++) {
        if (ref < 0 || al->before[i]) {
            al->b[i]->is_linear_consumed = al->before[i];
            continue;
        }
        bool want = al->arm[ref][i];
        for (uint32_t ai = (uint32_t)ref + 1; ai < al->n_arms; ai++) {
            if (!al->arm[ai] || al->arm_leaves[ai] || al->arm[ai][i] == want) continue;
            diag_emit_with_code(DIAG_ERROR, span, TUR_E0104_LINEAR_BRANCH_MISMATCH,
                                "linear value '%s' consumed in some match arms but "
                                "not others -- consume it in all arms or none",
                                al->b[i]->name->name);
            ok = false;
            break;
        }
        al->b[i]->is_linear_consumed = want;
    }
    return ok;
}

void arm_linear_free(ArmLinear *al) {
    if (al->arm)
        for (uint32_t ai = 0; ai < al->n_arms; ai++) free(al->arm[ai]);
    free(al->arm);
    free(al->arm_leaves);
    free(al->before);
    free(al->b);
    memset(al, 0, sizeof(*al));
}

/* ---- special forms ---- */

/* The parametric ADT a form constructs, when the form is literally a
 * constructor call of one -- `(Empty)`, `(none)`, `(Some x)`.  NULL otherwise. */
static const AdtDef *ctor_call_parametric_adt(Elab *e, const Form *f) {
    if (!e || !f || f->tag != F_LIST || f->as.list.len < 1) return NULL;
    if (f->as.list.items[0]->tag != F_SYM) return NULL;
    CtorDef *c = elab_lookup_ctor(e, f->as.list.items[0]->as.sym);
    if (!c || !c->adt || c->adt->n_type_params == 0) return NULL;
    return c->adt;
}

/* Use-site look-ahead for an UNANNOTATED let binding whose initializer is a
 * bare parametric constructor.
 *
 * `(let [e (Empty)] ... (getv e))` against `getv [b : (Box int)]` has no
 * expected type at the initializer and no annotation to supply one, so
 * `(Empty)` defaults to the bare TY_ADT and emits the carrier `ctor_Empty()`
 * while every consumer reads the `(Box int)` monomorph.  Annotating the binding
 * already fixes it; this finds the same answer without the annotation.
 *
 * Search `f` for a call that passes `name` in a parameter slot declared as a
 * concrete application of `adt`, and return that parameter's type.  Bounded on
 * purpose: syntactic, depth-capped, confined to the let's own text, and gated
 * on the ADT matching, so the type it finds can only ground the constructor to
 * a family it already belongs to.  Same shape as the sibling-argument
 * look-ahead in elab_call.c (poly-hof-constrained-arg-baked-carrier), which
 * resolves a param's tyvars by elaborating siblings early. */
static const Type *let_use_site_app_type(Elab *e, const Form *f,
                                         const Symbol *name, const AdtDef *adt,
                                         uint32_t depth) {
    if (!f || depth == 0) return NULL;
    if (f->tag == F_LIST && f->as.list.len >= 1 &&
        f->as.list.items[0]->tag == F_SYM) {
        Binding *fb = scope_lookup(e->scope, f->as.list.items[0]->as.sym);
        if (fb && fb->type.kind == TY_FN && fb->type.as.fn.arg_full_types) {
            for (uint32_t k = 0; k + 1 < f->as.list.len; k++) {
                const Form *a = f->as.list.items[k + 1];
                if (a->tag != F_SYM || a->as.sym != name) continue;
                uint32_t idx = fb->closure_fn_binding ? k + 1 : k;
                if (idx >= fb->type.as.fn.arity) continue;
                const Type *pt = fb->type.as.fn.arg_full_types[idx];
                if (pt && pt->kind == TY_APP && type_adt_app_def(pt) == adt &&
                    type_app_is_concrete_adt(pt))
                    return pt;
            }
        }
    }
    if (f->tag == F_LIST || f->tag == F_VEC) {
        for (uint32_t k = 0; k < f->as.list.len; k++) {
            const Type *r = let_use_site_app_type(e, f->as.list.items[k], name,
                                                  adt, depth - 1);
            if (r) return r;
        }
    }
    return NULL;
}

/* let-init-takes-enclosing-expected-type: is `name` what the form `f`
 * yields -- `f` itself, the tail of a `do`, either branch of an `if`, or the
 * tail of a `let` that does not bind the name again? */
static bool let_tail_is_name(const Form *f, const Symbol *name, int depth) {
    if (!f || depth > 16) return false;
    if (f->tag == F_SYM) return f->as.sym == name;
    if (f->tag != F_LIST || f->as.list.len < 2 || f->as.list.items[0]->tag != F_SYM)
        return false;
    const char *h = f->as.list.items[0]->as.sym->name;
    Form *const *it = f->as.list.items;
    uint32_t n = f->as.list.len;
    if (strcmp(h, "do") == 0) return let_tail_is_name(it[n - 1], name, depth + 1);
    if (strcmp(h, "if") == 0)
        return n >= 3 && (let_tail_is_name(it[2], name, depth + 1) ||
                          (n >= 4 && let_tail_is_name(it[3], name, depth + 1)));
    if (strcmp(h, "let") == 0 || strcmp(h, "let*") == 0) {
        if (n < 3) return false;
        const Form *bv = it[1];
        if (bv->tag == F_VEC || bv->tag == F_LIST)
            for (uint32_t k = 0; k < bv->as.list.len; k++)
                if (bv->as.list.items[k]->tag == F_SYM && bv->as.list.items[k]->as.sym == name)
                    return false;
        return let_tail_is_name(it[n - 1], name, depth + 1);
    }
    return false;
}

/* any-struct-box-leak-per-widen (the early-exit case): move an `any` binding's
 * drop from scope exit to its single consuming call.
 *
 * The scope-exit drop is a TRAILING free -- emitted after the body -- so a
 * `return` or a TCO'd tail call in that body jumps straight past it and the box
 * leaks.  (The closure-env and catch-box frees have the same shape and the same
 * hole; this does not fix those.)  But when the binding is used EXACTLY ONCE,
 * and that use is an argument a callee neither retains nor outlives, the drop
 * does not need the scope at all: the box is dead the moment that call returns,
 * which is a point every path through the body reaches before it can exit.
 *
 * `catch_box_binding_escapes_except` does the counting.  Excluding the one use
 * we found, the binding must not appear anywhere else -- so "exactly once" is
 * established by the same conservative walk that decides escape, not by a
 * separate occurrence counter that could disagree with it.
 *
 * The binding is then flagged so the scope-exit rule skips it; both firing
 * would free the box twice. */
bool any_box_binding_escapes_except(const Expr *e, const Binding *b,
                                    const Expr *ignore);
bool expr_is_fresh_any_closure(const Expr *x);

static const Expr *any_find_sole_drop_use(const Expr *e, const Binding *b);

static void any_let_move_drop_to_use(Expr *let_e) {
    if (!let_e || !let_e->as.let_.bindings) return;
    for (uint32_t i = 0; i < let_e->as.let_.n; i++) {
        LetBinding *lb = &let_e->as.let_.bindings[i];
        if (!lb->binding || !lb->init) continue;
        if (lb->binding->type.kind != TY_ANY) continue;
        if (!any_expr_is_owned_temp(lb->init, 8)) continue;
        /* dynamic-returned-closure-env-is-never-freed: a fresh closure's drop
         * releases its env through the header, which only the scope-exit
         * channel spells (let_binding_widen_drop_stmt); the at-use drop is
         * `__tur_any_drop`, which a "fn" payload passes through untouched.
         * Leave it at scope exit, where early exits fire it too. */
        if (expr_is_fresh_any_closure(lb->init)) continue;
        const Expr *use = any_find_sole_drop_use(let_e->as.let_.body, lb->binding);
        if (!use) continue;
        if (any_box_binding_escapes_except(let_e->as.let_.body, lb->binding, use))
            continue;
        /* A sibling binding's initializer could also reach it. */
        bool other = false;
        for (uint32_t j = 0; j < let_e->as.let_.n && !other; j++)
            if (j != i && any_box_binding_escapes_except(
                              let_e->as.let_.bindings[j].init, lb->binding, NULL))
                other = true;
        if (other) continue;
        ((Expr *)use)->any_drop_after = true;
        lb->binding->any_dropped_at_use = true;
    }
}

/* The first argument position holding a bare reference to `b` whose parameter is
 * droppable -- non-retaining and effect-free, the same pair every other `any`
 * drop rule uses. */
static const Expr *any_find_sole_drop_use(const Expr *e, const Binding *b) {
    if (!e) return NULL;
    const Expr *r = NULL;
    switch (e->kind) {
        case EX_CALL: {
            const Binding *fb = e->as.call_.fn_binding;
            if (fb && !e->as.call_.fn_expr && fb->type.kind == TY_FN
                && effect_row_is_empty(fb->type.as.fn.effect_row)) {
                for (uint32_t i = 0; i < e->as.call_.n_args && i < 32; i++) {
                    const Expr *a = e->as.call_.args[i];
                    while (a && a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
                    /* Return the ASCRIBE-PEELED node: it is what the escape
                     * walk encounters, so it is what `ignore` must match, and
                     * it is what emit_value's hook fires on. */
                    if (a && a->kind == EX_VAR && a->as.var.binding == b
                        && (fb->nonretain_ptr_param_mask & (1u << i)))
                        return a;
                }
            }
            for (uint32_t i = 0; i < e->as.call_.n_args; i++)
                if ((r = any_find_sole_drop_use(e->as.call_.args[i], b))) return r;
            return any_find_sole_drop_use(e->as.call_.fn_expr, b);
        }
        case EX_BUILTIN:
            for (uint32_t i = 0; i < e->as.builtin.n; i++)
                if ((r = any_find_sole_drop_use(e->as.builtin.args[i], b))) return r;
            return NULL;
        case EX_IF:
            /* Only the CONDITION is unconditional.  A use inside an arm runs on
             * one path and not the other, so moving the drop there would leak on
             * the path that skips it -- and the scope-exit rule has already been
             * suppressed by then.  The drop has to dominate every exit, which is
             * what restricting the search to unconditional positions buys. */
            return any_find_sole_drop_use(e->as.if_.cond, b);
        case EX_DO:
            for (uint32_t i = 0; i < e->as.do_.n; i++)
                if ((r = any_find_sole_drop_use(e->as.do_.items[i], b))) return r;
            return NULL;
        case EX_LET:
        case EX_LETREC:
            for (uint32_t i = 0; i < e->as.let_.n; i++)
                if ((r = any_find_sole_drop_use(e->as.let_.bindings[i].init, b))) return r;
            return any_find_sole_drop_use(e->as.let_.body, b);
        case EX_REINTERPRET: return any_find_sole_drop_use(e->as.reinterpret_.expr, b);
        case EX_ASCRIBE: return any_find_sole_drop_use(e->as.ascribe_.inner, b);
        case EX_RETURN:  return any_find_sole_drop_use(e->as.return_.value, b);
        default: return NULL;
    }
}

/* let-bound-generic-call-result-in-generic-truncates: inside a generic body, a
 * call to a generic whose declared result is a bare type variable, instantiated
 * to one of the ENCLOSING signature's own type variables -- `(gid x)` with
 * `x : A` inside `(defn wrap [A] ...)` -- is typed as the int64 carrier by
 * elab_call.c (it collapses a bare-tyvar result to `int` plus a reinterpret
 * back, and a reinterpret cannot size a tyvar, so none is added).  Passed
 * straight to another call that is harmless: emit re-targets what it can see.
 * Bound by a `let`, the binding took the `int`, so in a float spec the double
 * the spec returned was VALUE-converted into an int64_t (9.75 -> 9), and at a
 * by-value aggregate the C did not compile.
 *
 * Give the binding the tyvar instead, through an explicit reinterpret typed
 * `A` that emit lowers per clone (emit_expr.c, the EX_REINTERPRET tyvar arm).
 * The binding then behaves exactly like an `A`-typed parameter, a path every
 * consumer already handles.  Only the binding changes: typing the CALL itself
 * `A` was tried and broke emitter paths that rely on the carrier `int` for a
 * call in argument position (the report records which).
 *
 * The tyvar must be one the enclosing signature quantifies (`sig_tyvars`):
 * outside a generic, `(unwrap-or (none) 42)` also binds its result to a type
 * variable -- the unbound one `(none)` minted -- and that must stay `int`. */
static Expr *let_bridge_sig_tyvar_result(Elab *e, Expr *init) {
    if (!init || init->kind != EX_CALL || init->type.kind != TY_INT)
        return init;
    const Binding *fb = init->as.call_.fn_binding;
    if (!fb || fb->type.kind != TY_FN) return init;
    const Type *rft = fb->type.as.fn.result_full_type;
    if (!rft || rft->kind != TY_TYVAR || !rft->as.tyvar_.name) return init;
    for (uint32_t k = 0; k < init->as.call_.n_abi_bindings; k++) {
        const AbiTypeBinding *ab = &init->as.call_.abi_bindings[k];
        if (!ab->name || strcmp(ab->name, rft->as.tyvar_.name) != 0) continue;
        if (ab->type.kind != TY_TYVAR || !ab->type.as.tyvar_.name) return init;
        bool in_sig = false;
        for (uint8_t si = 0; si < e->n_sig_tyvars && !in_sig; si++)
            in_sig = e->sig_tyvars[si] &&
                     strcmp(e->sig_tyvars[si], ab->type.as.tyvar_.name) == 0;
        if (!in_sig) return init;
        Expr *r = expr_new(e->arena, EX_REINTERPRET, ab->type, init->span);
        r->as.reinterpret_.expr = init;
        r->as.reinterpret_.source_kind = TY_INT;
        r->as.reinterpret_.target_kind = TY_TYVAR;
        r->as.reinterpret_.retain = false;
        return r;
    }
    return init;
}

/* ---- compiled-closure-copies-a-captured-mut --------------------------------
 *
 * A compiled closure COPIES each variable it captures into its env when the
 * closure is built; the interpreter's closures share the frame.  So a `^mut`
 * that a lambda captures and something then `set!`s gave two answers:
 *
 *   (let [^mut acc 0]
 *     (apply3 (fn [x : int] : nil (set! acc (+ acc x))))
 *     acc)                       ; compiled 0, interpreted 6
 *
 * and a lambda that only WRITES the variable did not capture it at all (a cc
 * error naming an undeclared local).  Shared capture is the semantics the
 * interpreter, `set!`, and `#lang r7rs` (scheme_lower.c's R10 assignment
 * conversion) all agree on, so the compiled path is brought to it here, for
 * every dialect: such a variable lives in a heap cell (`TurMutCell`,
 * stdlib/pair.tur) bound under a hidden name, and the variable's own name
 * becomes an alias whose reads elaborate as `(.v <cell>)` and whose `set!`s
 * as field writes.  Each closure then captures the cell POINTER -- an
 * ordinary heap pointer every capture path already carries -- and all of them
 * see one location.
 *
 * Which variables: a pure `^mut` (no other substructural annotation) whose
 * name appears inside a `fn` in the rest of the `let` -- a later initializer
 * or the body -- and whose type is a scalar (numbers, bool, cstr, sym) or an
 * `any`.  The scan is syntactic and over-approximates (a shadowing binding
 * inside the lambda still counts), which only costs a cell.  A lambda a MACRO
 * introduces is not seen, and keeps the copying behaviour; so do pointer,
 * ref and linear types (and aggregates cell_elem_type_ok refuses), whose
 * scope-exit ownership a cell would have to take over.  An rc's it does take
 * over: the cell owns the local's count (elab_let_mut_to_cell). */
static bool cell_form_is_listy(const Form *f) {
    return f && (f->tag == F_LIST || f->tag == F_VEC || f->tag == F_MAP ||
                 f->tag == F_SET || f->tag == F_MAP_LITERAL ||
                 f->tag == F_SET_LITERAL);
}

static bool cell_vec_binds(const Form *v, const Symbol *n) {
    if (!v || v->tag != F_VEC) return false;
    for (uint32_t k = 0; k < v->as.list.len; k++)
        if (v->as.list.items[k]->tag == F_SYM && v->as.list.items[k]->as.sym == n)
            return true;
    return false;
}

/* Does `n` occur free inside a `fn` somewhere in `f`? */
static bool cell_fn_mentions(Elab *e, const Form *f, const Symbol *n,
                             bool in_fn, int depth) {
    if (!f || depth > 256) return false;
    if (f->tag == F_SYM) return in_fn && f->as.sym == n;
    if (!cell_form_is_listy(f)) return false;
    uint32_t len = f->as.list.len;
    if (f->tag == F_LIST && len >= 1 && f->as.list.items[0]->tag == F_SYM) {
        const Symbol *h = f->as.list.items[0]->as.sym;
        if (h == e->sym_quote) return false;
        /* A `gen` body is a capturing scope as well: its state struct holds
         * what it names, so a `^mut` it reads or sets must be the shared cell
         * too, as for a `fn` (the interpreter has always shared it).  So is a
         * `defer` body: it runs when its block ends and must read the
         * variable as it is then, not a snapshot taken at registration
         * (defer-semantics-plan Part B). */
        if (h == e->sym_gen || h == e->sym_defer) in_fn = true;
        if (h == e->sym_fn || h == e->sym_lambda) {
            for (uint32_t k = 1; k < len && k <= 2; k++) {
                if (f->as.list.items[k]->tag == F_VEC) {
                    if (cell_vec_binds(f->as.list.items[k], n)) return false;
                    break;
                }
            }
            in_fn = true;
        }
    }
    for (uint32_t k = 0; k < len; k++)
        if (cell_fn_mentions(e, f->as.list.items[k], n, in_fn, depth + 1))
            return true;
    return false;
}

/* aggregate-mut-captured-by-lambda-copied-compiled: a struct or sum of
 * plain data -- no ref, rc, weak, `any`, pointer or heap node anywhere inside
 * (and no container unless `cont`), not recursive, no substructural
 * annotation -- so a cell may hold it.  A closure field is admitted (since
 * 2026-12-10): the struct is moved into the cell, and what a `set!` replaces,
 * and the cell's last value, leak, as a bare closure in the cell does. */
static bool cell_plain_data_type(const Type *t, const AdtDef **stack, int depth,
                                 bool cont) {
    if (!t || depth > 8) return false;
    /* A container handle nested in the struct or sum is one word too (the
     * cell holds a bare one already); `cont` admits it. */
    if (cont && (t->kind == TY_ADT || t->kind == TY_APP) && owned_container_type(t))
        return true;
    switch (t->kind) {
        case TY_INT: case TY_INT8: case TY_INT16: case TY_INT32: case TY_INT64:
        case TY_UINT8: case TY_UINT16: case TY_UINT32: case TY_UINT64:
        case TY_FLOAT: case TY_FLOAT32: case TY_FLOAT64:
        case TY_BOOL: case TY_CSTR: case TY_SYM: case TY_NIL: case TY_TYVAR:
            return true;
        /* A closure field: the cell holds the struct, and what a `set!`
         * replaces leaks, as a bare closure in the cell does
         * (cell_elem_type_ok's TY_FN). */
        case TY_FN:
            return depth > 0;
        /* aggregate-mut-captured-by-lambda-copied-compiled: an `rc` or `ref`
         * field of a struct the cell holds.  The local moves into the cell,
         * so its own scope-exit field drop does not run; what a `set!`
         * replaces, and the cell's last value, leak (the cell has no glue
         * for a struct yet).  A leak, never a free of what the lambda reads. */
        case TY_RC: case TY_REF: case TY_LREF:
            return depth > 0;
        case TY_ADT: case TY_APP: {
            AdtDef *def = NULL;
            Type args[16];
            uint8_t n = 0;
            if (t->kind == TY_ADT) def = t->as.adt_.def;
            else if (!type_extract_adt_app(t, &def, args, &n)) return false;
            /* (drop glue is admitted: its other sources -- an rc, ref,
             * weak or `any` field, a recursive field, an owning nested
             * aggregate -- are refused field by field below, which leaves
             * the closure fields a struct frees) */
            if (!def || def->is_heap || def->is_opaque ||
                def->is_linear || def->is_affine || def->n_ctors == 0)
                return false;
            for (int k = 0; k < depth; k++)
                if (stack[k] == def) return false;
            stack[depth] = def;
            for (uint8_t a = 0; a < n; a++)
                if (!cell_plain_data_type(&args[a], stack, depth + 1, cont)) return false;
            for (uint32_t c = 0; c < def->n_ctors; c++) {
                const CtorDef *cd = def->ctors[c];
                if (!cd) return false;
                for (uint32_t fi = 0; fi < cd->n_fields; fi++) {
                    const Type *ft = cd->fields[fi].full_type;
                    Type st;
                    if (!ft) {
                        /* A scalar field records only its storage kind. */
                        st.kind = cd->fields[fi].kind;
                        if (st.kind == TY_ADT || st.kind == TY_APP || st.kind == TY_TYVAR)
                            return false;
                        ft = &st;
                    }
                    if (!cell_plain_data_type(ft, stack, depth + 1, cont)) return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}

/* A move-only struct or sum that is move-only only by default: plain data,
 * so a move of it frees nothing and the cell may hold it. */
static bool cell_plain_data_unique(Type t) {
    if (t.kind != TY_ADT && t.kind != TY_APP) return false;
    const AdtDef *stack[9];
    return cell_plain_data_type(&t, stack, 0, true);
}

static bool cell_elem_type_ok(Type t) {
    switch (t.kind) {
        case TY_INT: case TY_INT8: case TY_INT16: case TY_INT32: case TY_INT64:
        case TY_UINT8: case TY_UINT16: case TY_UINT32: case TY_UINT64:
        case TY_FLOAT: case TY_FLOAT32: case TY_FLOAT64:
        case TY_BOOL: case TY_CSTR: case TY_SYM: case TY_ANY:
            return true;
        case TY_ADT:
            /* closure-set-of-captured-mut-opaque-undeclared: a `defopaque`
             * handle is one word with nothing for scope exit to release (the
             * same as a cstr), so it joins.  Without the cell, a closure that
             * only WRITES it does not capture it at all -- `(set! kept (mk))`
             * inside a lambda named the outer local, undeclared there.  An
             * opaque that carries drop glue keeps the copying behaviour, like
             * every other owning type. */
            if (t.as.adt_.def && t.as.adt_.def->is_opaque &&
                !t.as.adt_.def->needs_drop_glue)
                return true;
            /* aggregate-mut-captured-by-lambda-copied-compiled: a container
             * handle (Vec, Set, Map, MutableMap) is one word too. */
            /* A struct or sum of plain data and container handles: nothing
             * at scope exit releases it on the flag-off build, and under
             * --enable=owned-containers the cell's containers are not
             * dropped (owned-container-in-mut-cell-never-dropped) -- a leak,
             * never a free of what the lambda still reads. */
            {
                const AdtDef *stack[9];
                return cell_plain_data_type(&t, stack, 0, true);
            }
        case TY_APP: {
            const AdtDef *stack[9];
            return cell_plain_data_type(&t, stack, 0, true);
        }
        case TY_FN:
            /* aggregate-mut-captured-by-lambda-copied-compiled: a closure
             * joins, so a lambda reads the value the local holds NOW, as the
             * interpreter does.  What a `set!` through the cell replaces, and
             * the cell's last value, leak: the cell carries no drop glue for
             * an env yet.  A leak, never a free of a closure the lambda may
             * still call. */
            return true;
        case TY_RC:
            return true;
        case TY_REF:
            /* aggregate-mut-captured-by-lambda-copied-compiled: a `ref` box
             * joins, so a lambda derefs the box the local holds NOW.  The
             * local's box moves into the cell; the cell frees what a `set!`
             * replaces and its last box only while every read of it is a
             * `deref` (elab_ref_cell_lent_only) -- a read that copies the box
             * out keeps both (a leak, never a double free). */
            return true;
        default:
            return false;
    }
}

/* aggregate-mut-captured-by-lambda-copied-compiled: does the `^mut` cell
 * binding `cb` hold an rc?  The cell owns one count of it. */
static bool elab_mut_cell_holds_rc(const Binding *cb) {
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    Type t = cb->type;
    return type_extract_adt_app(&t, &def, args, &n) && n == 1 &&
           args[0].kind == TY_RC;
}

/* aggregate-mut-captured-by-lambda-copied-compiled: does the `^mut` cell
 * binding `cb` hold a `ref` box? */
static bool elab_mut_cell_holds_ref(const Binding *cb) {
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    Type t = cb->type;
    return type_extract_adt_app(&t, &def, args, &n) && n == 1 &&
           args[0].kind == TY_REF;
}

/* ...and is every use of it a lend?  A read of the cell, `(.v cell)`, only
 * as the operand of `deref` or `set-deref!` (the int is copied out, the box
 * stays put), and a write only `(set! r (ref ...))` of a fresh box -- in the
 * `let` and in every lambda that captures the cell, wherever that lambda
 * goes (the cell lives as long as the last closure over it, and its free is
 * the env's then).  Then nothing but the cell ever holds a box, so the cell
 * frees what a `set!` replaces and its last box.  Any other use -- a read
 * bound, passed, returned or stored, a write of a box from elsewhere, a
 * continuation capture -- leaves both to leak. */
typedef struct { const Binding *cb; bool bad; } RefCellUd;
static const Expr *ref_cell_peel(const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    return x;
}
static bool ref_cell_is_read(const Expr *x, const Binding *cb) {
    x = ref_cell_peel(x);
    if (!x || x->kind != EX_GET_FIELD) return false;
    const Expr *r = ref_cell_peel(x->as.get_field_.struct_expr);
    return r && r->kind == EX_VAR && r->as.var.binding == cb;
}
static bool ref_cell_v(const Expr *x, void *ud) {
    RefCellUd *u = (RefCellUd *)ud;
    if (u->bad || !x) return u->bad;
    switch (x->kind) {
        case EX_VAR:
            if (x->as.var.binding == u->cb) u->bad = true;
            return u->bad;
        case EX_DEREF:
            if (ref_cell_is_read(x->as.deref_.expr, u->cb)) return false;
            break;
        case EX_SET_DEREF:
            if (ref_cell_is_read(x->as.set_deref_.ref, u->cb))
                return ref_cell_v(x->as.set_deref_.value, ud);
            break;
        case EX_SET_FIELD: {
            const Expr *r = ref_cell_peel(x->as.set_field_.receiver);
            if (r && r->kind == EX_VAR && r->as.var.binding == u->cb) {
                const Expr *v = ref_cell_peel(x->as.set_field_.value);
                if (!x->as.set_field_.mut_cell_write || !v || v->kind != EX_REF) {
                    u->bad = true;
                    return true;
                }
                return ref_cell_v(v, ud);
            }
            break;
        }
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            bool cap = false;
            for (uint32_t i = 0; c && i < c->n_captures; i++)
                if (c->captures[i] == u->cb) cap = true;
            if (!cap) break;
            if (!c->fn || !c->fn->body) {
                u->bad = true;
                return true;
            }
            if (ref_cell_v(c->fn->body, ud)) return true;
            break;
        }
        case EX_SHIFT: case EX_SHIFT0: case EX_CALLCC: case EX_CLONEABLE_SHIFT:
        case EX_INLINE_C:
            u->bad = true;
            return true;
        default:
            break;
    }
    return cps_visit_children(x, ref_cell_v, ud);
}
static void elab_ref_cell_lent_only(LetBinding *binds, uint32_t n_binds, uint32_t k,
                                    const Expr *body) {
    Binding *cb = binds[k].binding;
    if (!cb || !cb->is_mut_cell || cb->is_letrec_binding || !elab_mut_cell_holds_ref(cb))
        return;
    RefCellUd u = {cb, false};
    for (uint32_t j = k + 1; j < n_binds && !u.bad; j++) (void)ref_cell_v(binds[j].init, &u);
    if (!u.bad) (void)ref_cell_v(body, &u);
    cb->ref_cell_frees = !u.bad;
}

/* A read of an rc cell's value that the cell's own `let` hands out as its
 * result: the cell releases its count when the `let` ends, so the result
 * takes one of its own.  Walks the value tails. */
static void elab_rc_cell_tail_clone(Elab *e, Expr **slot, const Binding *cb, int d) {
    Expr *x = slot ? *slot : NULL;
    if (!x || d > 64) return;
    switch (x->kind) {
        case EX_ASCRIBE:
            elab_rc_cell_tail_clone(e, &x->as.ascribe_.inner, cb, d + 1);
            return;
        case EX_DO:
            if (x->as.do_.n)
                elab_rc_cell_tail_clone(e, &x->as.do_.items[x->as.do_.n - 1], cb, d + 1);
            return;
        case EX_IF:
            elab_rc_cell_tail_clone(e, &x->as.if_.then_, cb, d + 1);
            elab_rc_cell_tail_clone(e, &x->as.if_.else_or_null, cb, d + 1);
            return;
        case EX_LET:
        case EX_LETREC:
            elab_rc_cell_tail_clone(e, &x->as.let_.body, cb, d + 1);
            return;
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                elab_rc_cell_tail_clone(e, &x->as.match_.arms[i].body, cb, d + 1);
            return;
        case EX_GET_FIELD: {
            const Expr *r = x->as.get_field_.struct_expr;
            while (r && r->kind == EX_ASCRIBE) r = r->as.ascribe_.inner;
            if (x->type.kind == TY_RC && r && r->kind == EX_VAR &&
                r->as.var.binding == cb) {
                Expr *clone = expr_new(e->arena, EX_RC_CLONE, x->type, x->span);
                clone->as.rc_clone_.expr = x;
                clone->as.rc_clone_.elide = false;
                *slot = clone;
            }
            return;
        }
        default:
            return;
    }
}

/* The `(.v <cell>)` read every use of an aliased name elaborates as. */
Form *elab_mut_cell_read_form(Elab *e, const Binding *alias, Span span) {
    Form **items = (Form **)arena_alloc(e->arena, 2 * sizeof(Form *));
    items[0] = form_sym(e->arena, span, intern_cstr(e->st, ".v"));
    items[1] = form_sym(e->arena, span, alias->cell_hidden_sym);
    return form_list(e->arena, span, items, 2);
}

/* After binding `b` (the `^mut` NAME) has been bound to its initializer as an
 * ordinary let binding, turn it into the cell form: `b` keeps the initial
 * value (no longer mutable, and shadowed), a hidden binding holds `(TurMutCell
 * <name>)`, and the name is re-bound as the alias.  False when the cell type
 * is not in scope (a :no-stdlib build) -- the binding then stays as it was. */
static bool elab_let_mut_to_cell(Elab *e, Scope *inner, LetBinding **binds,
                                 bool **moved, uint32_t *n_binds, uint32_t *cap,
                                 Binding *b, const Symbol *name, Span name_span,
                                 bool *ok) {
    *ok = true;
    const Symbol *cell_ty = intern_cstr(e->st, "TurMutCell");
    if (!scope_lookup(e->scope, cell_ty)) return false;
    char hidden[48];
    snprintf(hidden, sizeof hidden, "__tur_mutcell_%u", b->id);
    const Symbol *hidden_sym = intern_cstr(e->st, hidden);
    Form **items = (Form **)arena_alloc(e->arena, 2 * sizeof(Form *));
    items[0] = form_sym(e->arena, name_span, cell_ty);
    items[1] = form_sym(e->arena, name_span, name);
    Expr *cell_init = elab_form(e, form_list(e->arena, name_span, items, 2));
    if (!cell_init) { *ok = false; return false; }
    /* An rc local's count moves into the cell (the cell constructor takes it
     * over, own_carry_for_arg), so the local's own scope-exit release must
     * not run: the cell's set! releases what it replaces, its free the last
     * (emit_mut_cell_box_free). */
    if (b->type.kind == TY_RC || b->type.kind == TY_REF) (void)binding_mark_moved(b, name_span);
    b->is_mut = false;
    Binding *cb = binding_new(e, hidden_sym, cell_init->type, false, false, name_span);
    cb->is_mut_cell = true;
    scope_add(inner, cb);
    if (*n_binds == *cap) {
        *cap = *cap ? *cap * 2 : 4;
        *binds = (LetBinding *)realloc(*binds, *cap * sizeof(LetBinding));
        *moved = (bool *)realloc(*moved, *cap * sizeof(bool));
        if (!*binds || !*moved) { fprintf(stderr, "tur: oom\n"); abort(); }
    }
    (*binds)[*n_binds].binding = cb;
    (*binds)[*n_binds].init = cell_init;
    (*moved)[*n_binds] = false;
    (*n_binds)++;
    Binding *alias = binding_new(e, name, b->type, true, false, name_span);
    alias->cell_hidden_sym = hidden_sym;
    scope_add(inner, alias);
    return true;
}

/* P5: may `(let OB (let IB ...))` be elaborated as one `let`?  Not when
 * the outer vector holds a `^mut` cell or the inner one binds a lambda: a
 * cell is released when its own `let` ends and a fn-typed binding takes its
 * whole `let` off the tail path, so which `let` each sits in decides whether
 * a `^tailcall` under them is accepted (errors/tailcall-let-release-live). */
static bool elab_let_merge_ok(Elab *e, const Form *ob, const Form *ib) {
    for (uint32_t i = 0; i < ob->as.list.len; i++) {
        const Form *f = ob->as.list.items[i];
        if (f->tag == F_SYM && f->as.sym == e->sym_caret_mut) return false;
    }
    for (uint32_t i = 0; i < ib->as.list.len; i++) {
        const Form *f = ib->as.list.items[i];
        if (f->tag == F_LIST && f->as.list.len > 0 && f->as.list.items[0]->tag == F_SYM &&
            (f->as.list.items[0]->as.sym == e->sym_fn ||
             f->as.list.items[0]->as.sym == e->sym_lambda))
            return false;
    }
    return true;
}

/* Does the statement `f` hold a `defer`?  A statement merged into a binding
 * (elab_let's nested-let merge) runs inside a binding's init, so a `defer`
 * would fire at the end of the binding's `do`, not of the outer `let`.  A
 * macro other than `when`, `unless` and `cond` may expand to one.  (A
 * `return` or `?` is fine there: a `return` in an init runs the drops of the
 * locals bound before it -- return-in-let-init-skips-earlier-drops.) */
static bool elab_form_may_defer(Elab *e, const Form *f, int d) {
    if (!f || d > 64) return true;
    if (f->tag == F_SYM)
        return f->as.sym == e->sym_defer;
    if (f->tag == F_LIST || f->tag == F_VEC) {
        if (f->tag == F_LIST && f->as.list.len > 0 && f->as.list.items[0]->tag == F_SYM) {
            const Symbol *h = f->as.list.items[0]->as.sym;
            if (h != e->sym_when && h != e->sym_unless &&
                h != intern_cstr(e->st, "cond") && elab_lookup_macro(e, h))
                return true;
        }
        for (uint32_t i = 0; i < f->as.list.len; i++)
            if (elab_form_may_defer(e, f->as.list.items[i], d + 1)) return true;
    }
    return false;
}

/* Does the form `f` name any symbol of the binding vector `vec` (other than
 * `_`)?  An over-approximation: a binding's name, or a symbol of its init. */
/* owned-unwrap-or-fresh-default-leaks: an argument `(Some x)` / `(some x)`,
 * `x` one of `names` (the plain bindings of the enclosing vector ahead of
 * here), of a call of a global function -- `r (hp (Some v))` -- is bound in
 * the vector first, `__ov_so_N (Some v)`: an optional container local over
 * an earlier local of its own `let` owns it (ov_optc_fresh_over_locals), and
 * a call over that local is the shape the owned pass already frees.  The
 * constructor is pure over a name no `set!` reaches, so it may run earlier.
 * Only through calls of global functions and the arithmetic operators, never
 * into a lambda or a form. */
static Form *elab_ov_lift_some(Elab *e, Form *f, const Symbol *const *names, uint32_t n_names,
                               const Form *ob, Form **nb, uint32_t *nn, uint32_t cap, int d) {
    if (!f || f->tag != F_LIST || f->as.list.len < 2 || d > 4) return f;
    const Form *hd = f->as.list.items[0];
    if (!hd || hd->tag != F_SYM || !hd->as.sym) return f;
    for (uint32_t q = 0; q < ob->as.list.len; q++)
        if (ob->as.list.items[q] && ob->as.list.items[q]->tag == F_SYM &&
            ob->as.list.items[q]->as.sym == hd->as.sym)
            return f;
    const Binding *hb = scope_lookup(e->scope, hd->as.sym);
    /* (or an arithmetic or comparison operator, every argument evaluated) */
    static const char *const ops[] = { "+", "-", "*", "/", "mod", "<", ">", "<=", ">=", "=",
                                       "not=", "not" };
    bool op = false;
    for (uint32_t q = 0; !hb && q < sizeof ops / sizeof ops[0]; q++)
        op = op || strcmp(hd->as.sym->name, ops[q]) == 0;
    if (!op && (!hb || !hb->is_global || hb->type.kind != TY_FN)) return f;
    Form **it = NULL;
    for (uint32_t j = 1; j < f->as.list.len; j++) {
        Form *a = f->as.list.items[j];
        Form *na = a;
        const Form *ah = a && a->tag == F_LIST && a->as.list.len == 2 ? a->as.list.items[0] : NULL;
        const Form *ax = ah ? a->as.list.items[1] : NULL;
        bool some = ah && ah->tag == F_SYM && ah->as.sym &&
                    (strcmp(ah->as.sym->name, "Some") == 0 ||
                     strcmp(ah->as.sym->name, "some") == 0) &&
                    ax && ax->tag == F_SYM && ax->as.sym;
        if (some) {
            const Binding *sb = scope_lookup(e->scope, ah->as.sym);
            bool named = false;
            for (uint32_t q = 0; q < n_names; q++) named = named || names[q] == ax->as.sym;
            for (uint32_t q = 0; q < ob->as.list.len; q++)
                if (ob->as.list.items[q] && ob->as.list.items[q]->tag == F_SYM &&
                    ob->as.list.items[q]->as.sym == ah->as.sym)
                    named = false;
            if (named && (!sb || sb->is_global) && *nn + 2 <= cap) {
                char nm[40];
                snprintf(nm, sizeof nm, "__ov_so_%u", elab_fresh_id(e));
                Form *os = form_sym(e->arena, a->span, intern_cstr(e->st, nm));
                nb[(*nn)++] = os;
                nb[(*nn)++] = a;
                na = os;
            }
        } else if (a && a->tag == F_LIST) {
            na = elab_ov_lift_some(e, a, names, n_names, ob, nb, nn, cap, d + 1);
        }
        if (na != a) {
            if (!it) {
                it = (Form **)arena_alloc(e->arena, f->as.list.len * sizeof(Form *));
                memcpy(it, f->as.list.items, f->as.list.len * sizeof(Form *));
            }
            it[j] = na;
        }
    }
    return it ? form_list(e->arena, f->span, it, f->as.list.len) : f;
}

static bool elab_form_names_any_of(Elab *e, const Form *f, const Form *vec, int d) {
    if (!f || d > 64) return true;
    if (f->tag == F_SYM) {
        for (uint32_t i = 0; i < vec->as.list.len; i += 2) {
            const Form *n = vec->as.list.items[i];
            if (n->tag == F_SYM && n->as.sym == f->as.sym &&
                n->as.sym != intern_cstr(e->st, "_"))
                return true;
        }
        return false;
    }
    if (f->tag == F_LIST || f->tag == F_VEC) {
        for (uint32_t i = 0; i < f->as.list.len; i++)
            if (elab_form_names_any_of(e, f->as.list.items[i], vec, d + 1)) return true;
    }
    return false;
}

Expr *elab_let(Elab *e, const Form *call) {
    /* (let [b1 i1 b2 i2 ...] body...)
     * Named-let: (let name [p1 v1 ...] body...) -- desugar to letrec */
    if (call->as.list.len < 2) {
        diag_emit(DIAG_ERROR, call->span, "let requires a binding vector");
        return NULL;
    }
    /* Dispatch to named-let when item[1] is a symbol and item[2] is a vector. */
    if (call->as.list.len >= 4 &&
        call->as.list.items[1]->tag == F_SYM &&
        call->as.list.items[2]->tag == F_VEC) {
        return elab_named_let(e, call);
    }
    /* owned-containers-plan P7: a stdlib macro's `let` that binds a global
     * container is counted for its scope (elab_owned_place_rewrite_let). */
    if (g_opt_owned_containers) {
        Form *rw = elab_owned_place_rewrite_let(e, (Form *)call);
        if (rw) {
            const Form *saved = elab_owned_place_skip_set(call);
            Expr *r = elab_form(e, rw);
            (void)elab_owned_place_skip_set(saved);
            return r;
        }
        /* P5: a `let` whose whole body is another `let`, `(let [s (make)]
         * (let [t (add s 1)] ...))`, is the one `let` of both binding
         * vectors -- the same scopes, in the same order, ending at the same
         * place -- so the hand-off from `s` to `t` is decided as it is in
         * `(let [s (make) t (add s 1)] ...)`: the inner `let` would otherwise
         * settle `t` before the outer one knows `s` hands its struct on. */
        /* Statements ahead of the inner `let`, `(let [s (make)] (log 1) (let
         * [t (add s 1)] ...))`, run where they ran: each becomes a hidden
         * binding `__ov_stmt_N (do STMT 0)` between the two vectors. */
        /* With statements, only where it can matter: an inner binding names
         * an outer local (otherwise the two `let`s decide alike). */
        /* (owned-unwrap-or-fresh-default-leaks: a body ending in `(unwrap-or
         * o D)` becomes the `let` it is rewritten to here, so its default
         * joins this `let`'s vector as a hand-written one would.  Only when
         * no name of this vector is one the rewrite looks up.) */
        /* (owned-match-handoff-let-bound-leaks: `(let [.. v (match ..)] v)`,
         * the last binding's value the `let`'s, is `(let [..] (match ..))`:
         * the tail whose arms hand on a payload or a default local is the
         * shape the conditional hand-off settles.) */
        if (call->as.list.len == 3 && call->as.list.items[1]->tag == F_VEC &&
            call->as.list.items[1]->as.list.len >= 2 &&
            call->as.list.items[1]->as.list.len % 2 == 0 &&
            call->as.list.items[2]->tag == F_SYM) {
            const Form *ob = call->as.list.items[1];
            uint32_t n0 = ob->as.list.len;
            const Form *nm = ob->as.list.items[n0 - 2];
            Form *init = ob->as.list.items[n0 - 1];
            const Form *hd = init && init->tag == F_LIST && init->as.list.len >= 3
                                 ? init->as.list.items[0] : NULL;
            bool plain = true;
            for (uint32_t q = 0; q + 2 < n0; q += 2) {
                const Form *bn = ob->as.list.items[q];
                if (!bn || bn->tag != F_SYM || !bn->as.sym || bn->as.sym->name[0] == '^' ||
                    strcmp(bn->as.sym->name, ":") == 0 || bn->as.sym == nm->as.sym ||
                    (hd && hd->tag == F_SYM && bn->as.sym == hd->as.sym))
                    plain = false;
            }
            if (n0 >= 3) {
                const Form *pv = ob->as.list.items[n0 - 3];
                if (pv && pv->tag == F_SYM && pv->as.sym && strcmp(pv->as.sym->name, ":") == 0)
                    plain = false;
            }
            if (plain && nm->tag == F_SYM && nm->as.sym && nm->as.sym->name[0] != '^' &&
                nm->as.sym == call->as.list.items[2]->as.sym && hd && hd->tag == F_SYM &&
                hd->as.sym && (strcmp(hd->as.sym->name, "match") == 0 ||
                               strcmp(hd->as.sym->name, "unwrap-or") == 0)) {
                /* (the one binding: the init is the whole `let`) */
                if (n0 == 2) return elab_form(e, init);
                Form **bi = (Form **)arena_alloc(e->arena, (n0 - 2) * sizeof(Form *));
                memcpy(bi, ob->as.list.items, (n0 - 2) * sizeof(Form *));
                Form *li[3] = { call->as.list.items[0], form_vec(e->arena, ob->span, bi, n0 - 2),
                                init };
                call = form_list(e->arena, call->span, li, 3);
            }
        }
        /* (owned-match-handoff-let-bound-leaks: the `let`'s one body form a
         * call of a function, `(vec-len (unwrap-or o D))` with `o` bound in
         * this vector, binds that argument here first, `__ov_uwa_N (unwrap-or
         * o D)`, for the splice below: the arguments ahead of it are atoms,
         * so nothing runs in another order.) */
        if (call->as.list.len == 3 && call->as.list.items[1]->tag == F_VEC &&
            call->as.list.items[2]->tag == F_LIST && call->as.list.items[1]->as.list.len < 30) {
            const Form *ob = call->as.list.items[1];
            Form *tc = call->as.list.items[2];
            const Form *hd = tc->as.list.len >= 2 ? tc->as.list.items[0] : NULL;
            const Binding *hb = hd && hd->tag == F_SYM && hd->as.sym
                                    ? scope_lookup(e->scope, hd->as.sym) : NULL;
            bool fn_ok = hb && hb->is_global && hb->type.kind == TY_FN;
            for (uint32_t q = 0; fn_ok && q < ob->as.list.len; q++)
                if (ob->as.list.items[q] && ob->as.list.items[q]->tag == F_SYM &&
                    ob->as.list.items[q]->as.sym == hd->as.sym)
                    fn_ok = false;
            for (uint32_t j = 1; fn_ok && j < tc->as.list.len; j++) {
                Form *a = tc->as.list.items[j];
                if (!a) break;
                bool uw = a->tag == F_LIST && a->as.list.len == 3 &&
                          a->as.list.items[0]->tag == F_SYM && a->as.list.items[0]->as.sym &&
                          strcmp(a->as.list.items[0]->as.sym->name, "unwrap-or") == 0 &&
                          a->as.list.items[1]->tag == F_SYM;
                bool bound = false;
                for (uint32_t q = 0; uw && q < ob->as.list.len; q++)
                    bound = bound || (ob->as.list.items[q]->tag == F_SYM &&
                                      ob->as.list.items[q]->as.sym == a->as.list.items[1]->as.sym);
                if (uw && bound) {
                    char nm[40];
                    snprintf(nm, sizeof nm, "__ov_uwa_%u", elab_fresh_id(e));
                    Form *as = form_sym(e->arena, a->span, intern_cstr(e->st, nm));
                    uint32_t n0 = ob->as.list.len;
                    Form **bi = (Form **)arena_alloc(e->arena, (n0 + 2) * sizeof(Form *));
                    memcpy(bi, ob->as.list.items, n0 * sizeof(Form *));
                    bi[n0] = as;
                    bi[n0 + 1] = a;
                    Form **ti = (Form **)arena_alloc(e->arena, tc->as.list.len * sizeof(Form *));
                    memcpy(ti, tc->as.list.items, tc->as.list.len * sizeof(Form *));
                    ti[j] = as;
                    Form *li[3] = { call->as.list.items[0], form_vec(e->arena, ob->span, bi, n0 + 2),
                                    form_list(e->arena, tc->span, ti, tc->as.list.len) };
                    call = form_list(e->arena, call->span, li, 3);
                    break;
                }
                bool atom = a->tag == F_INT || a->tag == F_FLOAT || a->tag == F_STR ||
                            a->tag == F_BOOL || a->tag == F_KEYWORD || a->tag == F_NIL ||
                            (a->tag == F_SYM && a->as.sym && a->as.sym->name[0] != '^');
                if (!atom) break;
            }
        }
        /* (owned-match-handoff-let-bound-leaks: a binding `v (unwrap-or o
         * D)` is spliced into this vector as the `let` it is rewritten to,
         * `__ov_uwd_N D v (match o (Some x) x (None) __ov_uwd_N)`: the
         * default is then a local of this `let`, dropped where the arm takes
         * `o`'s payload, and `v` owns whichever it holds.  Only over a vector
         * of plain `name init` / `name : T init` bindings, ahead of the
         * binding naming none of the names the rewrite looks up.) */
        if (call->as.list.len >= 3 && call->as.list.items[1]->tag == F_VEC &&
            call->as.list.items[1]->as.list.len <= 32) {
            const Form *ob = call->as.list.items[1];
            Form *nb[256];
            const Symbol *names[16];
            uint32_t nn = 0, i = 0, n_names = 0;
            bool changed = false, plain = true;
            while (i < ob->as.list.len && plain) {
                Form *nm = ob->as.list.items[i];
                /* (room: a lift stops at 200, a binding and its splice add 8) */
                if (nn > 160 || !nm || nm->tag != F_SYM || !nm->as.sym ||
                    nm->as.sym->name[0] == '^') {
                    plain = false;
                    break;
                }
                const char *nms = nm->as.sym->name;
                bool ann = i + 1 < ob->as.list.len && ob->as.list.items[i + 1] &&
                           ob->as.list.items[i + 1]->tag == F_SYM &&
                           ob->as.list.items[i + 1]->as.sym &&
                           strcmp(ob->as.list.items[i + 1]->as.sym->name, ":") == 0;
                uint32_t vi = ann ? i + 3 : i + 1;
                if (vi >= ob->as.list.len) {
                    plain = false;
                    break;
                }
                Form *init = ob->as.list.items[vi];
                {
                    uint32_t nn0 = nn;
                    Form *li = elab_ov_lift_some(e, init, names, n_names, ob, nb, &nn, 200, 0);
                    if (li != init) {
                        init = li;
                        changed = true;
                    } else {
                        nn = nn0;
                    }
                }
                /* (`o` a call, bound here by the rewrite, or a name bound
                 * ahead in this vector: its own hand-off is settled before
                 * `v`'s, which reads it -- ov_mixed_leaves.  An outer `let`'s
                 * local is settled after: over one the splice leaked more.) */
                bool here = false;
                if (init && init->tag == F_LIST && init->as.list.len == 3) {
                    const Form *o = init->as.list.items[1];
                    here = o && o->tag != F_SYM;
                    for (uint32_t q = 0; !here && o && q < i; q++)
                        here = ob->as.list.items[q] && ob->as.list.items[q]->tag == F_SYM &&
                               ob->as.list.items[q]->as.sym == o->as.sym;
                    /* (or a parameter of the function: no enclosing scope
                     * settles it later) */
                    bool shadowed = false;
                    for (uint32_t q = 0; !here && o && o->tag == F_SYM && q < ob->as.list.len; q++)
                        shadowed = shadowed || (ob->as.list.items[q] &&
                                                ob->as.list.items[q]->tag == F_SYM &&
                                                ob->as.list.items[q]->as.sym == o->as.sym);
                    if (!here && !shadowed && o && o->tag == F_SYM && o->as.sym) {
                        const Binding *ob_ = scope_lookup(e->scope, o->as.sym);
                        here = ob_ && ob_->is_param && !ob_->owned_lambda_param &&
                               !ob_->is_mut && !ob_->is_mut_cell;
                    }
                }
                Form *uw = here ? elab_owned_unwrap_or_rewrite_at(e, init, ob, i) : NULL;
                if (uw && uw->tag == F_LIST && uw->as.list.len == 3 &&
                    uw->as.list.items[0]->tag == F_SYM &&
                    uw->as.list.items[0]->as.sym == e->sym_let &&
                    uw->as.list.items[1]->tag == F_VEC) {
                    const Form *lv = uw->as.list.items[1];
                    for (uint32_t q = 0; q < lv->as.list.len; q++) nb[nn++] = lv->as.list.items[q];
                    init = uw->as.list.items[2];
                    changed = true;
                }
                for (uint32_t q = i; q < vi; q++) nb[nn++] = ob->as.list.items[q];
                nb[nn++] = init;
                i = vi + 1;
                if (n_names < 16) names[n_names++] = nm->as.sym;
                else plain = false;
                /* (a name the rewrite reads is rebound past here: stop) */
                if (strcmp(nms, "unwrap-or") == 0 || strcmp(nms, "Some") == 0 ||
                    strcmp(nms, "None") == 0) {
                    plain = false;
                    break;
                }
            }
            /* (and the `let`'s one body form, over every name of the vector) */
            Form *tail = NULL;
            if (plain && call->as.list.len == 3) {
                Form *t0 = call->as.list.items[2];
                tail = elab_ov_lift_some(e, t0, names, n_names, ob, nb, &nn, 250, 0);
                if (tail != t0) changed = true;
                else tail = NULL;
            }
            if (plain && changed) {
                Form **bi = (Form **)arena_alloc(e->arena, nn * sizeof(Form *));
                memcpy(bi, nb, nn * sizeof(Form *));
                uint32_t nl = call->as.list.len;
                Form **li = (Form **)arena_alloc(e->arena, nl * sizeof(Form *));
                memcpy(li, call->as.list.items, nl * sizeof(Form *));
                if (tail) li[2] = tail;
                li[1] = form_vec(e->arena, ob->span, bi, nn);
                call = form_list(e->arena, call->span, li, nl);
            }
        }
        if (call->as.list.len >= 3 && call->as.list.items[1]->tag == F_VEC) {
            const Form *ob = call->as.list.items[1];
            Form *last = call->as.list.items[call->as.list.len - 1];
            bool shadow = false;
            for (uint32_t i = 0; i < ob->as.list.len && !shadow; i++) {
                const Form *f = ob->as.list.items[i];
                if (f->tag != F_SYM || !f->as.sym) continue;
                const char *nm = f->as.sym->name;
                shadow = strcmp(nm, "unwrap-or") == 0 || strcmp(nm, "Some") == 0 ||
                         strcmp(nm, "None") == 0;
            }
            Form *uw = shadow ? NULL : elab_owned_unwrap_or_rewrite(e, last, ob);
            if (uw && uw->tag == F_LIST && uw->as.list.len == 3 &&
                uw->as.list.items[0]->tag == F_SYM &&
                uw->as.list.items[0]->as.sym == e->sym_let) {
                uint32_t nl = call->as.list.len;
                Form **li = (Form **)arena_alloc(e->arena, nl * sizeof(Form *));
                memcpy(li, call->as.list.items, nl * sizeof(Form *));
                li[nl - 1] = uw;
                call = form_list(e->arena, call->span, li, nl);
            }
        }
        uint32_t n_st = call->as.list.len >= 3 ? call->as.list.len - 3 : 0;
        bool st_ok = n_st <= 4;
        for (uint32_t q = 0; st_ok && q < n_st; q++)
            if (elab_form_may_defer(e, call->as.list.items[2 + q], 0)) st_ok = false;
        if (call->as.list.len >= 3 && st_ok && call->as.list.items[1]->tag == F_VEC) {
            const Form *in = call->as.list.items[call->as.list.len - 1];
            if (in->tag == F_LIST && in->as.list.len >= 3 &&
                in->as.list.items[0]->tag == F_SYM &&
                in->as.list.items[0]->as.sym == e->sym_let &&
                in->as.list.items[1]->tag == F_VEC &&
                (n_st == 0 ||
                 elab_form_names_any_of(e, in->as.list.items[1], call->as.list.items[1], 0)) &&
                call->as.list.items[1]->as.list.len + 2 * n_st +
                        in->as.list.items[1]->as.list.len <= 24 &&
                elab_let_merge_ok(e, call->as.list.items[1], in->as.list.items[1])) {
                const Form *ob = call->as.list.items[1], *ib = in->as.list.items[1];
                uint32_t nb = ob->as.list.len + 2 * n_st + ib->as.list.len;
                Form **bi = (Form **)arena_alloc(e->arena, (nb ? nb : 1) * sizeof(Form *));
                memcpy(bi, ob->as.list.items, ob->as.list.len * sizeof(Form *));
                static uint32_t s_stmt_n;
                for (uint32_t q = 0; q < n_st; q++) {
                    const Form *st = call->as.list.items[2 + q];
                    char nm[32];
                    snprintf(nm, sizeof nm, "__ov_stmt_%u", s_stmt_n++);
                    Form *dz[3] = { form_sym(e->arena, st->span, e->sym_do), (Form *)st,
                                    form_int(e->arena, st->span, 0) };
                    bi[ob->as.list.len + 2 * q] =
                        form_sym(e->arena, st->span, intern_cstr(e->st, nm));
                    bi[ob->as.list.len + 2 * q + 1] = form_list(e->arena, st->span, dz, 3);
                }
                memcpy(bi + ob->as.list.len + 2 * n_st, ib->as.list.items,
                       ib->as.list.len * sizeof(Form *));
                uint32_t nl = in->as.list.len;
                Form **li = (Form **)arena_alloc(e->arena, nl * sizeof(Form *));
                li[0] = call->as.list.items[0];
                li[1] = form_vec(e->arena, ob->span, bi, nb);
                for (uint32_t q = 2; q < nl; q++) li[q] = in->as.list.items[q];
                return elab_let(e, form_list(e->arena, call->span, li, nl));
            }
        }
    }
    Form *bindings_form = call->as.list.items[1];
    if (bindings_form->tag != F_VEC) {
        diag_emit(DIAG_ERROR, bindings_form->span,
                  "let bindings must be a vector [name init ...]");
        return NULL;
    }

    /* Parse bindings: walk left-to-right, optional ^mut / ^persistent prefix per entry. */
    LetBinding *binds = NULL;
    bool       *binding_moved_during_init = NULL; /* tracks moves of preceding bindings during each init elaboration */
    uint32_t    n_binds = 0, cap = 0;
    /* early-return-before-later-consume-leaks: the returns this let's inits
     * and body reach start here. */
    const uint32_t ret_log_start = e->n_ret_log;
    /* partial-application-of-borrow-param-consumes-affine-arg: bindings whose
     * initializer is a partial application that left a `^borrow` argument
     * unspent (elab_partial_apply), checked once the body is elaborated. */
    struct { uint32_t idx; uint32_t n; Binding *borrowed[8]; } pap_recs[8];
    uint32_t n_pap_recs = 0;
    uint32_t pending_pap_n = 0;
    Binding *pending_pap[8];
    Scope       inner;
    scope_init(&inner, e->scope);
    e->scope = &inner;

    int rc = 0;
    uint32_t i = 0;
    while (i < bindings_form->as.list.len) {
        Form *cur = bindings_form->as.list.items[i];
        bool is_mut = false;
        bool is_persistent = false;
        bool is_linear_ann = false;
        bool is_unique_ann = false;
        bool is_affine_ann = false;   /* ST0 */
        bool is_relevant_ann = false; /* ST0 */
        bool is_fat_ann = false;      /* vec-get-typed-fat-closure-readback */
        /* Phase P3 / LT0 / UT0 / UT2 / ST0: Consume binding annotations in any order.
         * Accepted: ^mut, ^persistent, ^linear, ^unique, ^affine, ^relevant, ^fat
         * -- may appear in any combination before the binding name,
         * e.g. [^affine v ...]. */
        {
            bool keep_going = true;
            while (keep_going && cur->tag == F_SYM) {
                if (cur->as.sym == e->sym_caret_mut) {
                    is_mut = true;
                } else if (cur->as.sym == e->sym_caret_persistent) {
                    is_persistent = true;
                } else if (cur->as.sym == e->sym_caret_linear) {
                    is_linear_ann = true;
                } else if (cur->as.sym == e->sym_caret_unique) {
                    is_unique_ann = true;
                } else if (cur->as.sym == e->sym_caret_affine) {
                    is_affine_ann = true;
                } else if (cur->as.sym == e->sym_caret_relevant) {
                    is_relevant_ann = true;
                } else if (cur->as.sym == e->sym_caret_fat) {
                    is_fat_ann = true;
                } else if (cur->as.sym == e->sym_caret_multishot) {
                    /* MS2: ^multishot is only valid on handler continuation bindings */
                    diag_emit_with_code(DIAG_ERROR, cur->span,
                        TUR_E0501_MULTISHOT_ANN_OUTSIDE_HANDLER,
                        "'^multishot' annotation is only valid on a handler continuation, "
                        "not on a let binding");
                    rc = -1; keep_going = false; break;
                } else {
                    break; /* Not an annotation -- this is the binding name */
                }
                i++;
                if (i >= bindings_form->as.list.len) {
                    diag_emit(DIAG_ERROR, cur->span,
                              "trailing annotation '%s' with no binding name",
                              cur->as.sym->name);
                    rc = -1; keep_going = false; break;
                }
                cur = bindings_form->as.list.items[i];
            }
        }
        /* SS0b: Vector destructuring: (let [[a b] init] ...) */
        if (cur->tag == F_VEC) {
            Form *vec_pat = cur;
            Span  vec_span = cur->span;
            i++;
            if (i >= bindings_form->as.list.len) {
                diag_emit(DIAG_ERROR, vec_span,
                          "let vector destructuring is missing its initializer");
                rc = -1; break;
            }
            Form *init_form_v = bindings_form->as.list.items[i++];
            Expr *init_v = elab_form(e, init_form_v);
            if (!init_v) { rc = -1; break; }
            /* control-forms-gaps item 7: this form destructures a SESSION pair
             * (a channel endpoint pair, a recv result, a make-protocol role set).
             * For anything else the loop below gave the first name the whole
             * value's type and the rest `int`, so `(let [[a b] (vec-of 7 8)] a)`
             * bound `a` to the vector.  Say so rather than mis-bind. */
            if (init_v->type.kind != TY_SESSION_PAIR &&
                init_v->type.kind != TY_SESSION_RECV_PAIR &&
                init_v->type.kind != TY_UNKNOWN) {
                diag_emit(DIAG_ERROR, vec_span,
                          "let vector destructuring `[a b]` is defined only for "
                          "session pairs (make-session, recv, make-protocol); it "
                          "does not take a vector or list apart -- read elements "
                          "with (vec-get v 0), (vec-get v 1)");
                rc = -1; break;
            }
            /* Create one binding per name in the pattern vector with placeholder types.
             * The actual types will be verified by codegen (SS2); for SS0b the
             * type-level operations (send/recv/offer/choose-*) already emit their
             * own diagnostics before returning. */
            uint32_t n_elems = vec_pat->as.list.len;
            /* A session pair has exactly two endpoints and a recv pair a value
             * and an endpoint; a make-protocol pair has one endpoint per role.
             * Any other pattern length used to bind the surplus names as ints
             * or drop the missing roles, and the only diagnostic was TUR-E0100
             * for the endpoints that were named. */
            if (init_v->type.kind == TY_SESSION_PAIR ||
                init_v->type.kind == TY_SESSION_RECV_PAIR) {
                Type *fst_t = init_v->type.as.session_.fst;
                bool role_pair = init_v->type.kind == TY_SESSION_PAIR &&
                                 fst_t && fst_t->kind == TY_ROLE;
                uint32_t want = role_pair
                    ? (uint32_t)fst_t->as.role_.global_type->as.global_.n_roles
                    : 2;
                if (n_elems != want) {
                    const char *what =
                        role_pair ? "make-protocol gives one endpoint per role"
                        : init_v->type.kind == TY_SESSION_PAIR
                            ? "make-session gives two endpoints"
                            : "recv gives the value and the advanced endpoint";
                    diag_emit_with_code(DIAG_ERROR, vec_span, TUR_E0002_ARITY_MISMATCH,
                                        "%s: the pattern binds %u name%s, expected %u",
                                        what, (unsigned)n_elems,
                                        n_elems == 1 ? "" : "s", (unsigned)want);
                    rc = -1; break;
                }
            }
            /* SS2: For session pair types we track the first binding so vi=1 can
             * reference vi=0's C name via __TUR_CAP_0__. */
            uint32_t first_bind_idx = n_binds;
            for (uint32_t vi = 0; vi < n_elems; vi++) {
                Form *vname_f = vec_pat->as.list.items[vi];
                if (vname_f->tag != F_SYM) {
                    diag_emit(DIAG_ERROR, vname_f->span,
                              "vector destructuring elements must be symbols");
                    rc = -1; break;
                }
                /* Determine the type for this element. */
                Type elem_type;
                if (init_v->type.kind == TY_SESSION_PAIR ||
                    init_v->type.kind == TY_SESSION_RECV_PAIR) {
                    Type *fst_t = init_v->type.as.session_.fst;
                    /* SS8: N-role make-protocol pairs: get elem_type from global_t directly */
                    if (init_v->type.kind == TY_SESSION_PAIR && fst_t && fst_t->kind == TY_ROLE) {
                        Type *global_t = fst_t->as.role_.global_type;
                        if ((int)vi < global_t->as.global_.n_roles) {
                            elem_type = type_role(global_t, global_t->as.global_.roles[vi],
                                                  global_t->as.global_.body);
                            elem_type.copy_kind = CK_LINEAR;
                        } else {
                            elem_type = type_from_kind(TY_INT);
                        }
                    } else if (vi == 0 && fst_t) {
                        elem_type = *fst_t;
                    } else if (vi == 1 && init_v->type.as.session_.snd) {
                        elem_type = *init_v->type.as.session_.snd;
                    } else {
                        elem_type = type_from_kind(TY_INT);
                    }
                } else {
                    elem_type = (vi == 0) ? init_v->type : type_from_kind(TY_INT);
                }
                Binding *vb = binding_new(e, vname_f->as.sym, elem_type, false, false, vname_f->span);
                if (ty_carries_linear(elem_type)) {
                    vb->is_linear = true;
                }
                scope_add(&inner, vb);
                if (n_binds == cap) {
                    cap = cap ? cap * 2 : 4;
                    binds = (LetBinding *)realloc(binds, cap * sizeof(LetBinding));
                    if (!binds) { fprintf(stderr, "tur: oom\n"); abort(); }
                    binding_moved_during_init = (bool *)realloc(binding_moved_during_init, cap * sizeof(bool));
                    if (!binding_moved_during_init) { fprintf(stderr, "tur: oom\n"); abort(); }
                }
                /* SS2: For session pair types, create separate EX_INLINE_C inits
                 * so each binding gets its own expression (avoids double evaluation). */
                Expr *elem_init = init_v; /* default: share the original init */
                if (init_v->type.kind == TY_SESSION_PAIR) {
                    Type *fst = init_v->type.as.session_.fst;
                    bool is_role_pair = (fst && fst->kind == TY_ROLE);
                    Expr *ic_expr = expr_new(e->arena, EX_INLINE_C, elem_type, vec_span);
                    InlineC *ic = (InlineC *)arena_alloc(e->arena, sizeof(InlineC));
                    memset(ic, 0, sizeof(InlineC));
                    ic->return_type = elem_type;
                    ic->val_exprs = NULL; ic->n_val_exprs = 0;
                    ic->captures = NULL; ic->n_captures = 0;
                    if (is_role_pair) {
                        /* SS7: make-protocol destructuring:
                         *   vi=0: tur_make_roles(N, 0) -- allocates router + role 0
                         *   vi=k: tur_get_role(__TUR_VAL_0__, k) -- peer role on same router */
                        int n_roles = fst->as.role_.global_type->as.global_.n_roles;
                        if (vi == 0) {
                            Buf code_buf; buf_init(&code_buf);
                            buf_printf(&code_buf, "tur_make_roles(%d, 0)", n_roles);
                            char *code_str = (char *)arena_alloc(e->arena, code_buf.len + 1);
                            memcpy(code_str, code_buf.data, code_buf.len);
                            code_str[code_buf.len] = '\0';
                            ic->code = strslice(code_str, (uint32_t)code_buf.len);
                            buf_free(&code_buf);
                        } else {
                            /* vi > 0: tur_get_role(__TUR_VAL_0__, vi) referencing vi=0's binding */
                            Buf code_buf; buf_init(&code_buf);
                            buf_printf(&code_buf, "tur_get_role(__TUR_VAL_0__, %d)", (int)vi);
                            char *code_str = (char *)arena_alloc(e->arena, code_buf.len + 1);
                            memcpy(code_str, code_buf.data, code_buf.len);
                            code_str[code_buf.len] = '\0';
                            ic->code = strslice(code_str, (uint32_t)code_buf.len);
                            buf_free(&code_buf);
                            /* Reference vi=0's binding as __TUR_VAL_0__ */
                            ic->val_exprs = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
                            Expr *r0_var = expr_new(e->arena, EX_VAR,
                                                    binds[first_bind_idx].binding->type, vec_span);
                            r0_var->as.var.binding = binds[first_bind_idx].binding;
                            ic->val_exprs[0] = r0_var;
                            ic->n_val_exprs = 1;
                        }
                    } else {
                        /* Existing make-session logic */
                        if (vi == 0) {
                            /* SS2: Pass protocol name for debug tag: tur_session_new(TUR_DBGPROTO("...")) */
                            Buf code_buf;
                            buf_init(&code_buf);
                            buf_puts(&code_buf, "tur_session_new(TUR_DBGPROTO(\"");
                            /* init_v->type is TY_SESSION_PAIR; fst is Session[P]; fst->fst is P */
                            Type *sess_p = init_v->type.as.session_.fst;
                            if (sess_p && sess_p->as.session_.fst) {
                                type_print(&code_buf, *sess_p->as.session_.fst);
                            } else {
                                buf_puts(&code_buf, "?");
                            }
                            buf_puts(&code_buf, "\"))");
                            char *code_str = (char *)arena_alloc(e->arena, code_buf.len + 1);
                            memcpy(code_str, code_buf.data, code_buf.len);
                            code_str[code_buf.len] = '\0';
                            ic->code = strslice(code_str, (uint32_t)code_buf.len);
                            buf_free(&code_buf);
                        } else {
                            static const char ref_code[] = "__TUR_VAL_0__";
                            ic->code = strslice(ref_code, sizeof(ref_code) - 1);
                            ic->val_exprs = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
                            Expr *chan_var = expr_new(e->arena, EX_VAR,
                                                      binds[first_bind_idx].binding->type, vec_span);
                            chan_var->as.var.binding = binds[first_bind_idx].binding;
                            ic->val_exprs[0] = chan_var;
                            ic->n_val_exprs = 1;
                        }
                    }
                    ic_expr->as.inline_c_.inline_c = ic;
                    elem_init = ic_expr;
                } else if (init_v->type.kind == TY_SESSION_RECV_PAIR) {
                    /* recv / recv-timeout / recv-from destructuring.
                     * Case A -- plain recv (EX_INLINE_C, code is recv-pair sentinel):
                     *   vi=0: tur_session_recv(__TUR_VAL_0__)
                     *   vi=1: __TUR_VAL_0__ (channel ptr)
                     * Case B -- recv-timeout Left arm (init_v is EX_VAR of type RecvPair):
                     *   vi=0: tur__rtv_ (value stashed by tur_session_recv_timeout)
                     *   vi=1: __TUR_VAL_0__ (the arm var = channel ptr)
                     * Case C -- recv-timeout inline_c
                     *   (code starts with "tur_session_recv_timeout"):
                     *   vi=0: tur__rtv_
                     *   vi=1: __TUR_VAL_0__ (channel)
                     * Case D -- SS7 recv-from (EX_INLINE_C, snd type is TY_ROLE):
                     *   vi=0: tur_router_recv(__TUR_VAL_0__, from_idx)
                     *   vi=1: __TUR_VAL_0__ (role channel ptr) */
                    Type *recv_snd = init_v->type.as.session_.snd;
                    bool is_role_recv = (recv_snd && recv_snd->kind == TY_ROLE
                                         && init_v->kind == EX_INLINE_C);
                    bool is_recv_timeout_var = (!is_role_recv && init_v->kind == EX_VAR);
                    bool is_recv_timeout_ic = false;
                    Binding *chan_b = NULL;
                    if (!is_role_recv && !is_recv_timeout_var && init_v->kind == EX_INLINE_C) {
                        InlineC *orig_ic = init_v->as.inline_c_.inline_c;
                        is_recv_timeout_ic = (orig_ic->code.len > 24 &&
                            memcmp(orig_ic->code.p, "tur_session_recv_timeout", 24) == 0);
                        chan_b = (orig_ic->n_val_exprs > 0 && orig_ic->val_exprs[0]
                            && orig_ic->val_exprs[0]->kind == EX_VAR)
                            ? orig_ic->val_exprs[0]->as.var.binding : NULL;
                    }
                    bool is_recv_timeout = is_recv_timeout_var || is_recv_timeout_ic;
                    Expr *ic_expr = expr_new(e->arena, EX_INLINE_C, elem_type, vec_span);
                    InlineC *ic = (InlineC *)arena_alloc(e->arena, sizeof(InlineC));
                    memset(ic, 0, sizeof(InlineC));
                    ic->return_type = elem_type;
                    ic->captures = NULL; ic->n_captures = 0;
                    if (is_role_recv) {
                        /* SS7: recv-from destructuring:
                         *   vi=0: the tur_router_recv(...) code embedded by elab_recv_from
                         *   vi=1: __TUR_VAL_0__ (same role channel pointer) */
                        InlineC *orig_ic = init_v->as.inline_c_.inline_c;
                        Binding *role_b = (orig_ic->n_val_exprs > 0 && orig_ic->val_exprs[0]
                            && orig_ic->val_exprs[0]->kind == EX_VAR)
                            ? orig_ic->val_exprs[0]->as.var.binding : NULL;
                        if (vi == 0) {
                            /* session-payloads-are-int64-only: convert the
                             * router's int64 word back to the payload type. */
                            const char *wrapped = session_payload_from_word(
                                e, elem_type, orig_ic->code.p, orig_ic->code.len);
                            ic->code = strslice(wrapped, (uint32_t)strlen(wrapped));
                            if (role_b) {
                                ic->val_exprs = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
                                Expr *role_var = expr_new(e->arena, EX_VAR, role_b->type, vec_span);
                                role_var->as.var.binding = role_b;
                                ic->val_exprs[0] = role_var;
                                ic->n_val_exprs = 1;
                            } else { ic->val_exprs = NULL; ic->n_val_exprs = 0; }
                        } else {
                            /* vi=1: same void* role channel pointer */
                            static const char ref_role[] = "__TUR_VAL_0__";
                            ic->code = strslice(ref_role, sizeof(ref_role) - 1);
                            if (role_b) {
                                ic->val_exprs = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
                                Expr *role_var = expr_new(e->arena, EX_VAR, role_b->type, vec_span);
                                role_var->as.var.binding = role_b;
                                ic->val_exprs[0] = role_var;
                                ic->n_val_exprs = 1;
                            } else { ic->val_exprs = NULL; ic->n_val_exprs = 0; }
                        }
                    } else if (vi == 0) {
                        if (is_recv_timeout) {
                            /* SS3c: value is in tur__rtv_ thread-local;
                             * converted back from the int64 word to the payload
                             * type (session-payloads-are-int64-only). */
                            static const char rtv_code[] = "tur__rtv_";
                            const char *wrapped = session_payload_from_word(
                                e, elem_type, rtv_code, sizeof(rtv_code) - 1);
                            ic->code = strslice(wrapped, (uint32_t)strlen(wrapped));
                            ic->val_exprs = NULL; ic->n_val_exprs = 0;
                        } else {
                            static const char recv_code[] = "tur_session_recv(__TUR_VAL_0__)";
                            /* Converted back from the int64 word to the
                             * payload type (session-payloads-are-int64-only):
                             * a double is bit-reinterpreted, a pointer cast
                             * through intptr_t.  The interpreter peels the
                             * wrapper before its prefix match. */
                            const char *wrapped = session_payload_from_word(
                                e, elem_type, recv_code, sizeof(recv_code) - 1);
                            ic->code = strslice(wrapped, (uint32_t)strlen(wrapped));
                            if (chan_b) {
                                ic->val_exprs = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
                                Expr *chan_var = expr_new(e->arena, EX_VAR, chan_b->type, vec_span);
                                chan_var->as.var.binding = chan_b;
                                ic->val_exprs[0] = chan_var;
                                ic->n_val_exprs = 1;
                            } else { ic->val_exprs = NULL; ic->n_val_exprs = 0; }
                        }
                    } else {
                        /* vi=1: the channel pointer */
                        static const char ref_code2[] = "__TUR_VAL_0__";
                        ic->code = strslice(ref_code2, sizeof(ref_code2) - 1);
                        if (is_recv_timeout_var) {
                            /* init_v IS the arm variable (a void* channel pointer) */
                            ic->val_exprs = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
                            ic->val_exprs[0] = init_v;  /* EX_VAR for the arm binding */
                            ic->n_val_exprs = 1;
                        } else if (chan_b) {
                            ic->val_exprs = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
                            Expr *chan_var = expr_new(e->arena, EX_VAR, chan_b->type, vec_span);
                            chan_var->as.var.binding = chan_b;
                            ic->val_exprs[0] = chan_var;
                            ic->n_val_exprs = 1;
                        } else { ic->val_exprs = NULL; ic->n_val_exprs = 0; }
                    }
                    ic_expr->as.inline_c_.inline_c = ic;
                    elem_init = ic_expr;
                }
                binds[n_binds].binding = vb;
                binds[n_binds].init = elem_init;
                binding_moved_during_init[n_binds] = false;
                n_binds++;
            }
            continue;
        }
        if (cur->tag != F_SYM) {
            diag_emit(DIAG_ERROR, cur->span,
                      "let binding name must be a symbol, got %s",
                      cur->tag == F_INT ? "an integer" :
                      cur->tag == F_STR ? "a string"   :
                      cur->tag == F_KEYWORD ? "a keyword" : "non-symbol");
            rc = -1; break;
        }
        const Symbol *name = cur->as.sym;
        Span name_span = cur->span;
        i++;
        /* Optional type annotation between name and init:
         *   fused:  (let [x :int 5] ...)
         *   spaced: (let [x : int 5] ...)
         * Spaced (F_TYPE_ANN) is unambiguous and always consumed.  Fused
         * (F_KEYWORD) overlaps with keyword *values* (e.g. a macro template
         * `(let [__k ~k] ...)` where `k` is bound to `:foo`), so only consume
         * a bare keyword when it resolves to a known TypeKind.  Anything else
         * is treated as the initializer. */
        const Form *type_ann_form = NULL;
        if (i < bindings_form->as.list.len) {
            Form *maybe_ann = bindings_form->as.list.items[i];
            if (maybe_ann->tag == F_TYPE_ANN) {
                type_ann_form = maybe_ann;
                i++;
            } else if (maybe_ann->tag == F_KEYWORD &&
                       maybe_ann->as.sym != NULL &&
                       typekind_from_symbol(maybe_ann->as.sym->name) != TY_UNKNOWN) {
                type_ann_form = maybe_ann;
                i++;
            }
        }
        if (i >= bindings_form->as.list.len) {
            diag_emit(DIAG_ERROR, cur->span,
                      "let binding for '%s' is missing its initializer",
                      name->name);
            rc = -1; break;
        }
        Form *init_form = bindings_form->as.list.items[i++];

        /* Task 1 (Prereq 1): Snapshot move-state of preceding bindings before elaborating this init.
         * This lets us detect which preceding bindings are moved during this init's elaboration. */
        bool *moved_snapshot = NULL;
        if (n_binds > 0) {
            moved_snapshot = (bool *)malloc(n_binds * sizeof(bool));
            if (!moved_snapshot) { fprintf(stderr, "tur: oom\n"); abort(); }
            for (uint32_t j = 0; j < n_binds; j++) {
                moved_snapshot[j] = binds[j].binding->is_moved;
            }
        }

        /* Phase P3: flag ^persistent RHS so map-new can lower to hamt/new */
        bool prev_in_persistent_let = e->in_persistent_let;
        if (is_persistent) e->in_persistent_let = true;
        /* generic-return-type-not-inferred-from-context: when the binding
         * carries a type annotation, push it onto the expected-type channel
         * so a generic `(call ...)` whose `[A]` lives only on the result
         * can bind A to the annotation.  Skip ^fat (it re-types the binding
         * after the fact and the annotation is not a return-position type). */
        Type *prev_expected = e->expected_type;
        Type *let_init_expected = NULL;
        if (type_ann_form && !is_fat_ann) {
            let_init_expected = fn_type_from_form(e, type_ann_form, NULL, NULL, 0);
            if (let_init_expected) e->expected_type = let_init_expected;
        }
        /* let-init-takes-enclosing-expected-type: the type expected of the
         * let -- a function's declared result -- is its value's, so an init
         * takes it only when its local is that value (`(let [m (mutmap-new)]
         * ... m)`, whose uses before the end need it).  A scratch `(vec-new)`
         * beside it, in a function returning `(Vec int)`, took `(Vec int)`
         * and refused its own pushes of a float.  (A call argument clears it
         * the same way.) */
        if (!let_init_expected && e->expected_type &&
            !(call->as.list.len >= 3 &&
              let_tail_is_name(call->as.list.items[call->as.list.len - 1], name, 0)))
            e->expected_type = NULL;
        /* No annotation, and the initializer is a bare parametric constructor:
         * look ahead to a use in this let's own text for the family.  See
         * let_use_site_app_type. */
        if (!let_init_expected && !is_fat_ann) {
            const AdtDef *cadt = ctor_call_parametric_adt(e, init_form);
            if (cadt) {
                const Type *found = NULL;
                for (uint32_t bi = i; !found && bi < bindings_form->as.list.len; bi++)
                    found = let_use_site_app_type(e, bindings_form->as.list.items[bi],
                                                  name, cadt, 8);
                for (uint32_t bi = 2; !found && bi < call->as.list.len; bi++)
                    found = let_use_site_app_type(e, call->as.list.items[bi],
                                                  name, cadt, 8);
                if (found) e->expected_type = (Type *)found;
            }
        }
        const struct Form *prev_pap_form = e->pap_borrow_form;
        uint32_t prev_pap_n = e->n_pap_borrowed;
        Binding *prev_pap[8];
        memcpy(prev_pap, e->pap_borrowed, sizeof prev_pap);
        e->pap_borrow_form = init_form;
        e->n_pap_borrowed = 0;
        const struct Form *prev_once_ok = e->once_fn_ok_form;
        e->once_fn_ok_form = init_form;   /* a call-once closure may be bound */
        Expr *init = elab_form(e, init_form);
        e->once_fn_ok_form = prev_once_ok;
        pending_pap_n = e->n_pap_borrowed;
        memcpy(pending_pap, e->pap_borrowed, sizeof pending_pap);
        e->pap_borrow_form = prev_pap_form;
        e->n_pap_borrowed = prev_pap_n;
        memcpy(e->pap_borrowed, prev_pap, sizeof prev_pap);
        e->expected_type = prev_expected;
        /* refined-function-types-plan F3 (D4c): an annotated `let` is a
         * coercion site -- a function value bound at a refined function type
         * is checked against it (a lambda literal was, just now, against the
         * expected type pushed above). */
        if (init && let_init_expected)
            rt_check_fn_coercion(e, init_form, let_init_expected, init_form->span,
                                 "its declared type");
        /* A projection the annotation reduced hinted this init alone
         * (associated-type-unusable-nullary-and-generic, half 1). */
        e->assoc_hint_valid = false;
        e->in_persistent_let = prev_in_persistent_let;

        /* Task 2 (Prereq 1): Capture which preceding bindings were newly moved during this init elaboration. */
        if (moved_snapshot) {
            for (uint32_t j = 0; j < n_binds; j++) {
                if (!moved_snapshot[j] && binds[j].binding->is_moved) {
                    binding_moved_during_init[j] = true;
                }
            }
            free(moved_snapshot);
        }
        /* rc-drop-in-later-init-double-released: an explicit disposal of a
         * preceding binding -- `(rc/drop r)`, `(ref/from-rc r)`, `(drop! r)`
         * -- inside this init does not set is_moved, and the scope-exit
         * auto-drops look for it only in the BODY (is_binding_consumed), so
         * `(let [r (rc/of 1) z (do (rc/drop r) 0)] ...)` released `r` twice.
         * owned-containers' let merge produces exactly that shape from a
         * statement between two nested lets (`__ov_stmt_N`). */
        if (init) {
            for (uint32_t j = 0; j < n_binds; j++)
                if (!binding_moved_during_init[j] &&
                    is_binding_consumed(init, binds[j].binding))
                    binding_moved_during_init[j] = true;
        }

        if (!init) { rc = -1; break; }

        /* fat-let-of-thin-fn-stores-code-pointer: `^fat` promises a fat
         * `{ thunk, env }` handle, and the binding is fat-dispatched and
         * handed to fat sinks as one -- but a captureless lambda or a named
         * defn is a bare code pointer, and was stored as it was.  The first
         * fat call read the function's own machine code as slot 0: a SIGSEGV
         * with no diagnostic, where the interpreter answered.  Box it here,
         * as the `^fat` argument and `^mut` fn-cell sites already do.  Only a
         * value that is provably thin: a lifted captureless lambda or a defn
         * referenced by name. */
        if (is_fat_ann && init->kind == EX_VAR && init->as.var.binding) {
            const Binding *ib = init->as.var.binding;
            if (ib->is_global && !ib->is_fat && !ib->is_poly_fn &&
                (ib->is_lifted_lambda || ib->source_fn_def) &&
                init->type.kind == TY_FN && !init->type.as.fn.boxed &&
                !init->type.as.fn.cfnptr)
                init = elab_fn_value_to_fat(e, init);
        }

        /* let-binding-void-call-emits-invalid-c: a `:void` init has no value to
         * name.  Left to run, the emitter writes `void x = ...;` -- "variable
         * has incomplete type 'void'", a cc error with no .tur attribution,
         * several frames from anything the author wrote.  EVERY :void init
         * fails that way today (checked: void defn call, while, println, and a
         * non-first binding), so rejecting here breaks nothing that currently
         * compiles -- it only moves the report to the binding that caused it.
         *
         * Sequencing a side effect in a binding list is a natural thing to
         * reach for when the `let` body must end in a particular value (an
         * `it` body that has to yield a bool, say), so the message names `do`
         * as the fix rather than only stating the rule. */
        /* r7rs-lang-plan R8: in a dynamic file every expression has a value --
         * Scheme's `(let ((r (display x))) ...)` binds the unspecified value
         * (and `guard` lowers its body to exactly that binding).  Widen the
         * nil to `any`, the same widen a nil argument in value position
         * already gets, rather than refusing the binding. */
        if (init->type.kind == TY_NIL && lang_span_is_dynamic(init_form->span)) {
            Expr *w = elab_coerce_to_any(e, init);
            if (w) init = w;
        }
        if (init->type.kind == TY_NIL) {
            diag_emit_with_code(DIAG_ERROR, init_form->span,
                TUR_E0023_BIND_VOID_EXPRESSION,
                "cannot bind '%s' to an expression of type :void; "
                "sequence it with `do` instead of binding it",
                name && name->name ? name->name : "_");
            rc = -1; break;
        }

        /* Verify the optional type annotation against the elaborated init type.
         * For now we compare TypeKind for the common primitive cases (int,
         * float, bool, cstr, nil/void, ptr) -- enough to reject obvious
         * mistakes like `(let [x : int "hello"] ...)`.  Complex types
         * (structs, ADTs, arrows) parse but skip the equality check;
         * downstream typing rules still apply to the init expression. */
        bool ann_is_any = false;
        if (type_ann_form) {
            /* ilp32-tvar-float-payload-truncated: an annotated binding of an
             * unascribed TVar word checks it as the `ptr<void>` the read used
             * to be typed; an unannotated one keeps the word. */
            init = elab_tvar_word_to_slot(e, init, TY_PTR_VOID);
            Type *ann_ty = fn_type_from_form(e, type_ann_form, NULL, NULL, 0);
            if (ann_ty) {
                ann_is_any = (ann_ty->kind == TY_ANY);
                /* bare-fat-param-non-int-result (Phase A4): a declared-typed
                 * binding whose init's tail is a bare-^fat int64 call carries no
                 * recorded result type; infer it from the annotation and re-stamp
                 * the call before the kind-match check below.  See
                 * docs/archive/history/bare-fat-result-type-inference-plan.md. */
                if (kind_is_non_int_register_class(ann_ty->kind) &&
                    retype_bare_fat_tail_calls(init, ann_ty->kind) &&
                    init->type.kind == TY_INT) {
                    init->type = type_from_kind(ann_ty->kind);
                }
                TypeKind ak = ann_ty->kind, ik = init->type.kind;
                bool primitive = (ak == TY_INT || ak == TY_FLOAT ||
                                  ak == TY_BOOL || ak == TY_CSTR ||
                                  ak == TY_NIL || ak == TY_PTR_VOID);
                if (primitive && ak != ik) {
                    diag_emit(DIAG_ERROR, type_ann_form->span,
                        "let binding '%s': type annotation does not match "
                        "initializer (annotated %s, got %s)",
                        name->name,
                        typekind_to_string(ak), typekind_to_string(ik));
                    rc = -1; break;
                }
                /* typed-ptr-pointee-not-checked-at-calls: `ptr<Foo>` and
                 * `ptr<Bar>` (likewise `rc<S>` / `rc<U>`) are one TypeKind, so
                 * the compare above passed `[x : ptr<Foo> (mk-bar)]`.  Calls and
                 * returns ask handle_targets_conflict; a `let` annotation is a
                 * claim about the initializer in the same way. */
                if (handle_targets_conflict(ann_ty, &init->type)) {
                    Buf ab; buf_init(&ab); type_print(&ab, *ann_ty); buf_putc(&ab, '\0');
                    Buf ib; buf_init(&ib); type_print(&ib, init->type); buf_putc(&ib, '\0');
                    diag_emit_with_code(DIAG_ERROR, type_ann_form->span,
                        TUR_E0001_TYPE_MISMATCH,
                        "let binding '%s': type annotation does not match "
                        "initializer (annotated %s, got %s)",
                        name->name, ab.data, ib.data);
                    buf_free(&ab); buf_free(&ib);
                    rc = -1; break;
                }
                /* committed-applied-let-annotation: an applied annotation was
                 * parsed and then not compared at all, so `[o : (Option int)
                 * (some 7.1)]`, `[o : (Vec int) (some 1)]` and `[o : (Option
                 * int) 7]` were accepted -- the binding silently took the
                 * initializer's type, or an int where an Option was claimed. */
                /* declared-tyvars-are-not-rigid: `[b : B a]` with `a : A` is
                 * the same swap one level down, and `[p : P a]` the ground
                 * case the primitive compare above does not reach. */
                if (!primitive && (applied_type_conflict(*ann_ty, init->type) ||
                                   rigid_tyvar_conflict(e->sig_tyvars, e->n_sig_tyvars,
                                                        *ann_ty, init->type,
                                                        e->unsafe_depth > 0))) {
                    Buf ab; buf_init(&ab); type_print(&ab, *ann_ty); buf_putc(&ab, '\0');
                    Buf ib; buf_init(&ib); type_print(&ib, init->type); buf_putc(&ib, '\0');
                    diag_emit_with_code(DIAG_ERROR, type_ann_form->span,
                        TUR_E0001_TYPE_MISMATCH,
                        "let binding '%s': type annotation does not match "
                        "initializer (annotated %s, got %s)",
                        name->name, ab.data, ib.data);
                    buf_free(&ab); buf_free(&ib);
                    rc = -1; break;
                }
            }
            /* gadt-length-index-not-enforced: an annotated GADT index is a
             * claim about the initializer -- `[v : (Vec (Succ Zero)) (VNil)]`
             * is false. */
            const Form *got = NULL;
            if (gadt_claim_disagrees(e, type_ann_form, init, &got)) {
                const Form *ann = type_ann_form;
                while (ann && ann->tag == F_TYPE_ANN && ann->as.list.len == 1)
                    ann = ann->as.list.items[0];
                Buf cb; buf_init(&cb); form_print(&cb, ann); buf_putc(&cb, '\0');
                Buf gb; buf_init(&gb); form_print(&gb, got); buf_putc(&gb, '\0');
                diag_emit_with_code(DIAG_ERROR, type_ann_form->span,
                    TUR_E0001_TYPE_MISMATCH,
                    "let binding '%s': annotated %s, but the initializer has type %s",
                    name->name, cb.data, gb.data);
                buf_free(&cb); buf_free(&gb);
                rc = -1; break;
            }
        }

        /* Phase 11: Move tracking - if init is a CK_MOVE binding reference, poison it.
         * rc-global-read-moves-out-of-the-global: not an rc global or
         * borrow -- the local takes a count of its own (elab_own_byval_copy). */
        /* owned-containers-plan P7: a sum place's `set!` rewrite snapshots
         * the old value, `[__ov_place_old G]`, to free what it holds once
         * the store is done.  That read is not a move of the place. */
        bool ov_old_snapshot = g_ov_place_set_target &&
                               init->kind == EX_VAR &&
                               init->as.var.binding == g_ov_place_set_target &&
                               strcmp(name->name, "__ov_place_old") == 0;
        if (init->kind == EX_VAR && type_is_move(init->as.var.binding->type) &&
            !elab_rc_shared_view_var(init) && !ov_old_snapshot) {
            binding_mark_moved(init->as.var.binding, init_form->span);
        }

        /* UT1: Alias tracking.
         * (a) When a CK_COPY (non-unique) binding is copied into a new binding,
         *     mark the source as AS_ALIASED so that passing it as ^unique later
         *     is caught (TUR_E0200).
         * (b) When a ^unique binding is transferred (moved), propagate is_unique
         *     to the destination so uniqueness is preserved through rebinding. */
        if (init->kind == EX_VAR) {
            Binding *src = init->as.var.binding;
            if (!src->is_unique && type_is_copy(src->type)) {
                /* CK_COPY binding copied into new name — record alias */
                src->alias_state = AS_ALIASED;
                src->alias_name  = name;
            }
        }

        /* any-coercion-not-driven-by-expected-type: an `: any` annotation is a
         * WIDENING REQUEST, not just a claim to check.
         *
         * The binding below takes `init->type`, and the annotation above is only
         * consulted for a mismatch check that skips non-primitives -- so
         * `(let [x : any 42] ...)` bound `x` at `int` and the annotation did
         * nothing at all.  `type-of` then rejected `x` for not being an `any`,
         * which reads as a type error when it is really a missing coercion.
         *
         * Widen here, AFTER the move/alias tracking above: those inspect
         * `init->kind == EX_VAR`, and coercing earlier would wrap the init in
         * EX_UNION_INJECT and silently switch both off for every `: any`
         * binding. */
        if (ann_is_any && init->type.kind != TY_ANY &&
            init->type.kind != TY_NEVER) {
            init = elab_coerce_to_any(e, init);
            if (!init) { rc = -1; break; }
        }
        /* fn-cell-set-with-capturing-closure-segfaults: a `^mut` FUNCTION cell
         * is fat from the start.  A cell initialised with a non-capturing
         * lambda was spelled as a thin function pointer, and a later `set!` of
         * a capturing closure -- a fat `{thunk, env}` box, whose declared fn
         * type is equal to the cell's -- stored the box's address where a code
         * pointer was expected; the next call jumped into the box.  Both
         * representations are legitimate values of the cell's type, so the
         * cell takes the one that can hold either: its init is shimmed to fat
         * (a link-time constant for a lifted lambda, so no allocation) and the
         * binding is marked boxed, which is what makes every call through it
         * dispatch through slot 0 and every later `set!` normalise its value
         * the same way.  An immutable binding is never re-pointed and keeps
         * the thin spelling. */
        if (is_mut && init->type.kind == TY_FN && !init->type.as.fn.boxed) {
            /* A fn PARAMETER is already fat by the parameter protocol
             * (fn_param_type_is_fat_normalized) although its type is not
             * marked boxed; shimming it again would box a box.  Such an init
             * keeps today's spelling (see
             * docs/archive/let-alias-of-fn-param-call-undeclared.md for what
             * that spelling does). */
            const Expr *ip = init;
            while (ip && ip->kind == EX_ASCRIBE) ip = ip->as.ascribe_.inner;
            bool init_is_fat_param = ip && ip->kind == EX_VAR && ip->as.var.binding &&
                (ip->as.var.binding->is_fat ||
                 (ip->as.var.binding->is_param &&
                  fn_param_type_is_fat_normalized(&ip->as.var.binding->type)));
            if (!init_is_fat_param) {
                Expr *fat = elab_fn_value_to_fat(e, init);
                if (fat != init) init = fat;
            }
        }

        /* ilp32-tvar-float-payload-truncated: a `^mut` cell takes later
         * `set!`s of its own type, and an unascribed TVar word has none to
         * offer them, so the cell is the `ptr<void>` the read used to be
         * typed.  An immutable binding keeps the whole word. */
        if (is_mut) init = elab_tvar_word_to_slot(e, init, TY_PTR_VOID);

        /* let-bound-generic-call-result-in-generic-truncates: see
         * let_bridge_sig_tyvar_result.  After every init rewrite above, so an
         * annotation-driven widen or fn shim is never second-guessed. */
        init = let_bridge_sig_tyvar_result(e, init);

        /* vec-of-bare-nullary-ctor: an unannotated local bound to a nullary
         * constructor of a parametric sum that nothing pinned -- `(None)`,
         * `(Fail)` -- is the open application, `(Option A)`, as `(none)` is
         * and as `(Err "x")` is `(Result A cstr)`.  Left at the bare sum it
         * reached no grounding: `vec-of` binds its first element so, and
         * `(vec-of (None) (Some 3))` was a `(Vec Option)` that a `(Vec
         * (Option int))` parameter refused (and an unannotated `let` of it
         * ICE'd).  Open, the local is a return-only generic call's
         * (ng_open_poly_local), which a later push, argument or `set!`
         * grounds, retyping the constructor before it is emitted. */
        if (!type_ann_form && !is_fat_ann && init && init->kind == EX_CALL &&
            init->as.call_.n_args == 0 && init->as.call_.ctor &&
            !e->in_construct_template && !e->toplevel_dynamic &&
            !lang_span_is_dynamic(init_form->span)) {
            const CtorDef *c = init->as.call_.ctor;
            AdtDef *cd = c->adt;
            if (cd && cd->n_type_params > 0 && cd->n_type_params <= 8 &&
                !cd->is_refined && c->n_fields == 0 && !c->result_type_form &&
                init->type.kind == TY_ADT && init->type.as.adt_.def == cd) {
                Type app = elab_open_app_of_adt(e, cd, init->span);
                app.copy_kind = init->type.copy_kind;
                app.substruct = init->type.substruct;
                init->type = app;
            }
        }

        Binding *b = binding_new(e, name, init->type, is_mut, false, name_span);
        /* refined-function-types-plan D1: a binding annotated at a refined
         * function type holds the value AT that type, so calls through it are
         * checked against the annotation (rt_elab_refined_fn_call).  Only the
         * side-car moves; the type the value has is untouched. */
        if (let_init_expected && type_fn_refinements_of(let_init_expected) &&
            b->type.kind == TY_FN &&
            b->type.as.fn.arity == let_init_expected->as.fn.arity) {
            b->type.as.fn.refine = let_init_expected->as.fn.refine;
        }
        /* borrow-checks-gaps: a binding that holds a borrow remembers the
         * place, so an assignment to it is refused while `b` is live
         * (elab_borrow_check_write, from elab_set / elab_set_field). */
        {
            const Expr *bp = init;
            while (bp && bp->kind == EX_ASCRIBE) bp = bp->as.ascribe_.inner;
            const Expr *place = NULL;
            if (bp && bp->kind == EX_BORROW_IMMUT) place = bp->as.borrow_immut_.expr;
            else if (bp && bp->kind == EX_BORROW_MUT) place = bp->as.borrow_mut_.expr;
            if (place && borrow_place_root(place)) {
                b->borrow_of = borrow_place_root(place);
                b->borrow_place = place;
                b->borrow_bound_at = ++e->borrow_clock;
            }
        }
        /* perform-does-not-typecheck-its-arguments: an UNANNOTATED `let` bound
         * directly to a carrier-defaulted parameter inherits that provenance --
         * its TY_INT is the same "one untyped word", one indirection along.
         * Without this, `(fn [msg] (let [m msg] (perform (Log m))))` would look
         * like a declared int and be reported, while the `msg` spelling one
         * line up is correctly declined.  An annotated binding declares its own
         * type and never inherits. */
        if (!type_ann_form) {
            const Expr *ip = init;
            while (ip) {
                if (ip->kind == EX_ASCRIBE)          ip = ip->as.ascribe_.inner;
                else if (ip->kind == EX_CAST)        ip = ip->as.cast_.expr;
                else if (ip->kind == EX_REINTERPRET) ip = ip->as.reinterpret_.expr;
                else break;
            }
            if (ip && ip->kind == EX_VAR && ip->as.var.binding &&
                ip->as.var.binding->type_is_carrier_default)
                b->type_is_carrier_default = true;
        }
        /* SZ8 projection-size recovery: retain a type-annotation Form so a
         * downstream call passing `b` (or a field projection of it) can recover
         * its static size index.  Prefer an explicit binding annotation; else
         * inherit the initializer call's declared return-type Form (e.g.
         * `a (mk-2)` where `mk-2 : (SizedBuf (Static 2))`). */
        if (type_ann_form) {
            b->decl_type_form = type_ann_form;
        } else {
            /* declared-size-index-never-checked-against-value (B): route
             * through the shared recovery so an ASCRIBED init
             * (`b (:: (mk) (SizedBuf (Static 4)))`) pins the binding's index
             * exactly as a call init does. */
            b->decl_type_form = sz_recover_type_form(e, init);
        }
        /* TY4: borrow-escape at a let binding.  If the init is a borrow of a
         * referent that lives in a deeper (shorter-lived) scope than this
         * binding, the borrow would outlive the value it points to. */
        {
            const Binding *ref = borrow_referent_binding(init);
            if (ref && !ref->is_global && ref->scope_depth > b->scope_depth) {
                diag_emit_with_code(DIAG_ERROR, init->span,
                    TUR_E0105_BORROW_ESCAPES_SCOPE,
                    "`%s` borrows `%s`, which does not live long enough "
                    "(the borrow outlives the value it points to)",
                    name->name, ref->name->name);
                rc = -1;
                break;
            }
        }
        b->is_persistent = is_persistent;
        /* LT0: Mark binding as linear if annotated with ^linear or if initializer
         * type has CK_LINEAR (e.g., returned from a function returning lref<T>). */
        if (is_linear_ann || init->type.copy_kind == CK_LINEAR) {
            b->is_linear = true;
            /* Upgrade copy_kind to CK_LINEAR on the binding's type */
            b->type.copy_kind = CK_LINEAR;
        } else if (ty_carries_linear(init->type)) {
            /* A container holding a linear value: `(Option H)`, `(Duo H)`. */
            b->is_linear = true;
        }
        {
            char what[160];
            snprintf(what, sizeof what, "'%s'", name->name);
            if (!elab_check_linear_phantom_slot(&init->type, init->span, what))
                rc = -1;
        }
        /* UT0: Mark binding as unique if annotated with ^unique.
         *
         * closure-capture-escapes-linearity: also when the initializer is a
         * CLOSURE that inherited CK_UNIQUE from a captured unique value it
         * consumes (elab_fns.c).  Deliberately narrower than the CK_LINEAR case
         * above, which accepts any initializer type: CK_UNIQUE is carried by
         * ordinary `ref<T>` values too, so inferring from it in general would
         * silently make every `(let [r (ref 7)] ...)` unique -- a much larger
         * behaviour change than this report calls for.  A TY_FN is the only
         * shape that can pick up CK_UNIQUE the new way. */
        if (is_unique_ann
            || (init->type.kind == TY_FN && init->type.copy_kind == CK_UNIQUE)) {
            b->is_unique = true;
            b->type.copy_kind = CK_UNIQUE;
        }
        /* ST0: Mark binding as affine if annotated with ^affine */
        if (is_affine_ann) {
            b->is_affine = true;
            b->type.substruct = SK_AFFINE;
        }
        /* ST0: Mark binding as relevant if annotated with ^relevant */
        if (is_relevant_ann) {
            b->is_relevant = true;
            b->type.substruct = SK_RELEVANT;
        }
        /* vec-get-typed-fat-closure-readback: ^fat re-types a :ptr<void> fat-box
         * init (the standard shape produced by a fat-closure-returning helper,
         * e.g. an SF-fold's (chain-loop ...) result) into a directly-callable
         * fat closure.  The fn-type annotation supplies the call signature;
         * is_fat routes (out args) through the fat-dispatch path -- exactly the
         * syntax the "declare it as a fat closure parameter (^fat out :(fn ...))"
         * help text recommends.  Without the annotation, a bare ^fat keeps the
         * init's :ptr<void> type but is still fat-callable. */
        if (is_fat_ann) {
            b->is_fat = true;
            if (type_ann_form) {
                Type *fat_ty = fn_type_from_form(e, type_ann_form, NULL, NULL, 0);
                if (fat_ty && fat_ty->kind == TY_FN) {
                    b->type = *fat_ty;
                }
            }
        }
        /* UT1: Propagate is_unique through ownership transfer (let [y x] where x is ^unique) */
        if (!is_unique_ann &&
            init->kind == EX_VAR && init->as.var.binding->is_unique) {
            b->is_unique = true;
            /* copy_kind is already CK_UNIQUE, inherited from init->type */
        }
        /* UT2: Infer uniqueness from the initializer's type.  When the RHS is a
         * uniquely-owned value (CK_UNIQUE -- e.g. a ref<T> factory result or a
         * call whose return type is ^unique) and the binding carries no explicit
         * ^unique annotation, promote the type-level uniqueness signal onto the
         * binding so the UT1 alias / use-after-consume checks (TUR-E0200 /
         * TUR-E0201) apply.  This makes hand-annotating ^unique unnecessary in
         * the common "let-bind a unique factory result" shape.
         *
         * A ref obtained from `ref/from-rc` is excluded.  The original reason
         * given -- "it shares the rc's payload ... a non-owning view, not a
         * unique owner" -- is FALSE: tur_ref_from_rc destroys the control block
         * and hands the payload over, so the ref is its sole owner.  Believing
         * otherwise at the sibling site suppressed the scope-exit auto-drop and
         * leaked the payload (fixed; see
         * docs/archive/history/ref-from-rc-orphans-the-payload.md).
         *
         * The exclusion is kept here anyway, and the stated cost -- "marking it
         * unique would reject legitimate re-reads" -- is also wrong: a re-read
         * is already rejected as use-after-move (TUR-E0005), uniqueness or not.
         * It is kept because removing it is not currently observable. Checked:
         * the full suite is 2694/0 either way, aliasing is caught by
         * move-checking with or without it, an explicit `(drop! r)` does not
         * double-free, and a `^unique ^mut` parameter accepts the ref both
         * ways.  `type_ref` sets CK_UNIQUE, so the branch IS reachable -- the
         * binding simply disagrees with its own type's copy_kind.  Since
         * `is_unique` only gates additional alias diagnostics, the exclusion
         * can at worst MISS a diagnostic, never invent one.  Left as-is rather
         * than changed on a premise nobody can currently test. */
        if (!is_unique_ann && !b->is_unique &&
            ty_is_unique(init->type) &&
            init->kind != EX_REF_FROM_RC) {
            b->is_unique = true;
            b->type.copy_kind = CK_UNIQUE;
        }
        /* ST1: Propagate affine/relevant through ownership transfer (let [y x] where x is ^affine/^relevant) */
        if (!is_affine_ann && !is_relevant_ann &&
                init->kind == EX_VAR) {
            Binding *src = init->as.var.binding;
            if (src->is_affine) {
                b->is_affine = true;
                b->type.substruct = SK_AFFINE;
            }
            if (src->is_relevant) {
                b->is_relevant = true;
                b->type.substruct = SK_RELEVANT;
            }
        }
        /* ST3: Propagate affine/relevant through expression type (e.g. from must-use macro
         * returning an EX_LET whose type carries SK_RELEVANT). Only fires when not already
         * set by the EX_VAR propagation above. */
        if (!is_affine_ann && !is_relevant_ann &&
                !b->is_affine && !b->is_relevant && init->kind != EX_VAR) {
            if (init->type.substruct == SK_RELEVANT) {
                b->is_relevant = true;
                b->type.substruct = SK_RELEVANT;
            } else if (init->type.substruct == SK_AFFINE) {
                b->is_affine = true;
                b->type.substruct = SK_AFFINE;
            }
        }
        /* ST2: ref<T> bindings are inferred as SK_LINEAR unless an explicit
         * substructural annotation is already present. */
        if (!is_linear_ann && !is_affine_ann && !is_relevant_ann
                && !b->is_linear && init && init->type.kind == TY_REF) {
            b->is_linear = true;
            b->type.substruct = SK_LINEAR;
        }
        scope_add(&inner, b);

        if (n_binds == cap) {
            cap = cap ? cap * 2 : 4;
            binds = (LetBinding *)realloc(binds, cap * sizeof(LetBinding));
            if (!binds) { fprintf(stderr, "tur: oom\n"); abort(); }
            binding_moved_during_init = (bool *)realloc(binding_moved_during_init, cap * sizeof(bool));
            if (!binding_moved_during_init) { fprintf(stderr, "tur: oom\n"); abort(); }
        }
        
        /* RT1: a `let` bound directly to a lambda literal inherits that
         * lambda's contract parameters, so `(let [f (fn [x : Pos] ...)] (f 0))`
         * checks its argument the way a call to a named function does.  Read
         * straight off the init expression's FnDef rather than chasing the
         * closure-binding graph: a non-capturing lambda has no closure box, so
         * closure_fn_binding is not set for it and that route would miss
         * exactly the simplest case. */
        {
            /* A non-capturing lambda is returned as an EX_VAR naming its lifted
             * thunk binding; a capturing one as an EX_FN_DEF.  Both carry the
             * contract parameters on the FnDef's binding. */
            const Binding *lam = NULL;
            if (init && init->kind == EX_VAR)
                lam = init->as.var.binding;
            else if (init && init->kind == EX_FN_DEF && init->as.fn_def_.fn)
                lam = init->as.fn_def_.fn->binding;
            if (lam && lam->refine_param_preds) {
                b->refine_param_preds = lam->refine_param_preds;
                b->refine_param_vars  = lam->refine_param_vars;
                b->refine_param_names = lam->refine_param_names;
                b->n_refine_params    = lam->n_refine_params;
            }
        }

        /* Propagate closure metadata through lets so a binding produced by a
         * closure literal or a closure-returning call remains callable with the
         * underlying thunk signature.
         *
         * fat-let-of-thin-fn-stores-code-pointer: not through a `^fat x : (fn
         * ...)` binding.  The annotation IS the call signature (it re-types
         * the binding above), and a call through it is a fat dispatch at that
         * signature.  Recording the producing lambda instead made `(h 7.1)`
         * call the lambda directly at the GENERIC lambda's types -- `(>>> f
         * g)`'s `(fn [x : A] : C ...)` -- so 7.1 was passed as its carrier
         * bits to the spec clone's `double` parameter and the result printed
         * as an int (-9223372036854775808, where the interpreter said 16.7). */
        bool fat_ann_typed = is_fat_ann && type_ann_form && b->type.kind == TY_FN;
        /* mut-closure-local-reassigned-calls-first-lambda: not through a `^mut`
         * binding either.  A `set!` may retarget it, and every call through a
         * binding that records its producing lambda is a DIRECT call of that
         * lambda's code -- `(set! g (fn ...))` then `(g 10)` ran the first
         * lambda over the second one's env (15 where the interpreter said 20).
         * A `^mut` closure local is called by fat dispatch, as a parameter is. */
        if (init && !fat_ann_typed && !b->is_mut) {
            /* curried-fn-typed-param: distinguish "init *is* a closure value"
             * from "init names a *function* that returns a closure".  When the
             * init is an EX_VAR naming a plain function (TY_FN, no
             * closure_fn_binding of its own) that merely *returns* a closure,
             * the alias is still that function -- propagate
             * returns_closure_fn_binding, NOT closure_fn_binding.  Marking the
             * alias as a closure value would make elab_call_fn swap in the
             * inner thunk's type and subtract a hidden env param from its
             * arity, so (f 1) on a curried (fn [int] (fn [int] int)) would
             * wrongly resolve to the inner result kind instead of (fn [int]
             * int). */
            if (init->kind == EX_VAR && init->as.var.binding &&
                init->as.var.binding->type.kind == TY_FN &&
                !init->as.var.binding->closure_fn_binding &&
                init->as.var.binding->returns_closure_fn_binding) {
                b->returns_closure_fn_binding =
                    init->as.var.binding->returns_closure_fn_binding;
            } else {
                Binding *closure_b = expr_closure_fn_binding(init);
                if (closure_b) {
                    /* let-bound SF (let-bound-sf-loses-outer-arg-type): the same
                     * "is a closure value" vs "returns a closure" distinction the
                     * EX_VAR branch above makes also applies to a *call* init.
                     * When init is a call to a function whose return *value* is a
                     * thin (non-boxed) function pointer that itself returns a
                     * closure -- e.g. (make-sf) returning the outer
                     * (fn [sig] (fn [t] ...)) lambda -- closure_b describes what
                     * that thin fn *returns* when called, not what the call result
                     * *is*.  Recording it as closure_fn_binding would make
                     * elab_call_fn swap in the inner env+arg thunk type for `b`,
                     * dropping b's real first parameter (the outer `sig`) and
                     * reading the inner arg in its place.  Route it to
                     * returns_closure_fn_binding instead so a chained call
                     * (sf input) still sees its result as a closure while `b`
                     * keeps its declared outer signature.  A call whose callee
                     * returns a genuine fat closure *box* (e.g. (adder 10), where
                     * adder's body is a capturing lambda) still flows to
                     * closure_fn_binding -- the call result IS the closure value. */
                    if (init->kind == EX_CALL && init->as.call_.fn_binding &&
                        !init->as.call_.fn_binding->returns_boxed_closure) {
                        b->returns_closure_fn_binding = closure_b;
                    } else {
                        b->closure_fn_binding = closure_b;
                        /* generic-closure-return-type-app (Defect B): remember
                         * WHICH call produced the closure value, so the invoke
                         * can target the producing spec's inner-body clone
                         * instead of the shared generic base thunk -- same
                         * stash as the call-head temp in elab_call.c. */
                        if (init->kind == EX_CALL)
                            b->closure_head_init = init;
                    }
                }
            }
        }
        if (init && init->kind == EX_CALL) b->let_init = init;
        else if (init && init->kind == EX_LET && init->as.let_.body &&
                 init->as.let_.body->kind == EX_CALL)
            b->let_init_wrapped = init;
        /* Phase HRT4: propagate poly fn metadata through let-bindings.
         * (let [g f] ...) where f is is_poly_fn → g inherits is_poly_fn.
         * (let [g id] ...) where id is a global TY_FN → g.source_binding = id. */
        if (init && init->kind == EX_VAR) {
            Binding *init_b = init->as.var.binding;
            /* closure-representation-unification (Phase 0): propagate the ^fat
             * marker through a let alias so (let [gv g] ... (gv x)) on a
             * fn-typed ^fat parameter still fat-dispatches instead of taking the
             * thin ER2 path (which casts the fat box to a bare fn pointer and
             * crashes).  A bare ^fat alias is :ptr<void> and fat-dispatches
             * regardless, but carrying is_fat keeps the two forms consistent. */
            /* fn-value-carrier-fat-seam-residuals (nominal-param alias): the
             * marker also has to carry for a param that is fat by NORMALIZATION
             * rather than by annotation.  `f : (fn [int] Pair2)` holds a fat
             * handle at runtime -- the callee's invoke dispatches fat, keyed on
             * `fn_param_type_is_fat_normalized` -- but `is_fat` is false on it,
             * because that flag records the `^fat` ANNOTATION.
             *
             * Without this, `(let [g f] ... (h g ...))` re-shims the alias into
             * a SECOND `__tur_fatshim` box, and the consumer reads the inner
             * handle's first word as code:
             *
             *   (defn use3 [f : (fn [int] Pair2)] : int
             *     (let [g f] (.a (apply2 g 5))))        ;; SEGV; without the
             *                                           ;; alias it is fine
             *
             * The call-site pass-through already knows about both kinds -- its
             * comment even says "a ^fat parameter (or a let-alias of one)" --
             * but its normalized arm requires `is_param`, which an alias is not.
             * Carrying the fact on the alias fixes it for every guard keyed on
             * `is_fat` rather than for that one call site.
             *
             * The question "is this parameter a fat handle?" is asked of the
             * representation chokepoint, not re-derived here: repr_of_binding
             * is the function that decides the PARAM's own representation, and
             * an alias has to agree with its param by construction -- that
             * disagreement is exactly the re-shim above.  (The repr-decision
             * ratchet pins the re-derivation sites for the same reason.) */
            if (init_b->is_fat ||
                (init_b->is_param &&
                 repr_of_binding(init_b, REPR_POS_PARAM) == REPR_FAT_HANDLE)) {
                b->is_fat = true;
            }
            if (init_b->is_poly_fn) {
                b->is_poly_fn = true;
                b->poly_type  = init_b->poly_type;
            } else if (init_b->type.kind == TY_FN) {
                /* Follow any existing source chain to the root global fn. */
                Binding *root = init_b->source_binding ? init_b->source_binding : init_b;
                /* pr-386 regression fix (docs/archive/history/pr-386-source-binding-
                 * alias-breaks-closure-and-with-resource.md): never chain to a
                 * lifted-lambda __fn_N helper.  source_binding means "the user
                 * typed a global function name as the init"; a captureless
                 * closure-returning lambda is callable only through the
                 * closure-dispatch protocol on this let binding, and chaining
                 * to __fn_N makes (f x) emit a direct call whose result is the
                 * int64 carrier rather than a function pointer. */
                /* (not a `^mut` global: that is a variable, and the alias
                 * is a copy of the value it held at the `let`, not a second
                 * name that would read the global at each call --
                 * let-alias-of-mut-global-fn-reads-the-global) */
                if (root->is_global && !root->is_lifted_lambda && !root->is_mut) b->source_binding = root;
                /* any-fn-widen-through-local-binding-leaks: the widen-only
                 * alias, which DOES chain to a lifted lambda (see the field's
                 * note in expr.h).  Immutable bindings only. */
                if (!b->is_mut) {
                    Binding *wroot = init_b->widen_fn_alias ? init_b->widen_fn_alias
                                                            : init_b;
                    if (wroot->is_global && !wroot->closure_fn_binding && !wroot->is_mut &&
                        !wroot->is_param && !wroot->is_poly_fn && !wroot->is_fat)
                        b->widen_fn_alias = wroot;
                }
            }
        }
        
        /* A `ref/from-rc` result used to be marked is_nonowning_ref here, on the
         * reasoning that it "shares the rc payload and cannot auto-drop".  The
         * runtime contract is the opposite: rc.h documents tur_ref_from_rc as
         * DESTROYING the control block, and its body nulls `cb->value` before
         * `free(cb)`, so the payload survives with the returned ref as its only
         * owner.  Nothing shared it and nothing freed it --
         * docs/archive/rc-ref-conversion-and-weak-upgrade-leak.md.
         *
         * It is therefore an ordinary owning ref, exactly like a fresh
         * `(ref ...)`: deref is non-consuming and the scope-exit auto-drop
         * below discharges the obligation.  The fixture guarding this path says
         * the same thing in its own header -- "ownership transfers to the
         * caller ... the caller owns the resulting ref" -- and what it asserts
         * is that the CONSUMED rc gets no auto-drop, which is a different
         * binding and still holds. */

        /* async-await-payload-is-int64-only: a binding initialised by an
         * `(async ..)` remembers the thunk's payload type for its `await`.
         * generator-yield-payload-is-int64-only: one initialised by a
         * `(gen-next g)` remembers the element kind for its `gen-unwrap`. */
        {
            const Expr *ai = init;
            while (ai && ai->kind == EX_ASCRIBE) ai = ai->as.ascribe_.inner;
            if (ai && ai->kind == EX_ASYNC) b->async_payload = &ai->as.async_.payload;
            if (ai && ai->kind == EX_GEN_NEXT && ai->as.gen_next_.gen_expr &&
                ai->as.gen_next_.gen_expr->type.kind == TY_GENERATOR) {
                b->gen_elem_kind = ai->as.gen_next_.gen_expr->type.as.generator_.element_kind;
                b->gen_elem_tyvar = ai->as.gen_next_.gen_expr->type.as.generator_.element_tyvar;
                b->gen_elem_type = ai->as.gen_next_.gen_expr->type.as.generator_.element;
                b->gen_elem_set  = true;
            }
        }
        /* byvalue-recursive-shared-copies-leak: a local is an owner, so a
         * shared view it is initialised from gets its own counts. */
        init = elab_own_byval_copy(e, init, b);
        /* linear-values-without-a-binding-are-not-checked: a local holding a
         * `(defn ^borrow f ...)` view is a borrow, as a `^borrow` parameter is
         * -- lent freely, never consumed (TUR-E0109), never owed a consume. */
        if (elab_expr_is_borrowed_view(init)) b->is_borrow = true;
        /* linear-value-borrowed-by-closure-outlives-its-consume: a local
         * holding a lambda that lends ^linear captures is good only while they
         * are, which each use of the local checks.  Another name for such a
         * local lends what it does, and so does an `if` / `match` / `do` that
         * yields one. */
        {
            Binding *lb[16];
            uint8_t nlb = 0;
            tail_lin_borrows(init, lb, &nlb, 0);
            if (nlb) {
                b->lin_borrows = (Binding **)arena_alloc(e->arena,
                                                         nlb * sizeof(Binding *));
                memcpy(b->lin_borrows, lb, nlb * sizeof(Binding *));
                b->n_lin_borrows = nlb;
            }
        }
        if (pending_pap_n) {
            if (n_pap_recs < 8) {
                pap_recs[n_pap_recs].idx = n_binds;
                pap_recs[n_pap_recs].n = pending_pap_n;
                memcpy(pap_recs[n_pap_recs].borrowed, pending_pap, sizeof pending_pap);
                n_pap_recs++;
            } else {
                /* No room to check it: spend the arguments after all. */
                for (uint32_t q = 0; q < pending_pap_n; q++) {
                    if (pending_pap[q]->is_affine || pending_pap[q]->owned_drop_param)
                        pending_pap[q]->usage_state = USAGE_USED_ONCE;
                    if (pending_pap[q]->is_linear) pending_pap[q]->is_linear_consumed = true;
                }
            }
            pending_pap_n = 0;
        }
        /* owned-containers-plan P5: a fresh container handed to a parameter
         * the callee's returned lambda views gets a local of its own, bound
         * just ahead of this one, for the scope walk to drop. */
        /* ...and one handed to a parameter the callee may hand back, `(let
         * [v (take-it (maybe 7))] ...)`, which v then is. */
        if (g_opt_owned_containers) {
            LetBinding hb;
            if (b->type.kind == TY_FN ? elab_owned_view_arg_hoist(e, init, &hb)
                                      : elab_owned_returns_arg_hoist(e, init, &hb)) {
                scope_add(&inner, hb.binding);
                binds[n_binds] = hb;
                binding_moved_during_init[n_binds] = false;
                n_binds++;
                if (n_binds == cap) {
                    cap = cap * 2;
                    binds = (LetBinding *)realloc(binds, cap * sizeof(LetBinding));
                    if (!binds) { fprintf(stderr, "tur: oom\n"); abort(); }
                    binding_moved_during_init =
                        (bool *)realloc(binding_moved_during_init, cap * sizeof(bool));
                    if (!binding_moved_during_init) { fprintf(stderr, "tur: oom\n"); abort(); }
                }
            }
        }
        binds[n_binds].binding = b;
        binds[n_binds].init = init;
        binding_moved_during_init[n_binds] = false; /* new binding, not yet moved during init */
        /* What the scope-exit pass below will ask of this binding, recorded
         * now so a branch join inside the body can ask it too. */
        b->scope_drop_inst = binding_closure_drop_inst(e, b, init);
        /* owned-containers-plan R2: a local bound to a borrowed read. */
        elab_owned_note_let_init(b, init);
        /* fnfield-struct-binder-frees-borrowed-closure: decided now, before the
         * body, so a binder in the body initialised from this one can ask. */
        if (elab_byval_drop_adt(b->type))
            b->fnfield_owner = elab_fnfield_init_is_fresh(init);
        n_binds++;

        /* compiled-closure-copies-a-captured-mut: a `^mut` a lambda in the
         * rest of this let captures moves into a shared heap cell. */
        if (is_mut && !is_persistent && !is_linear_ann && !is_unique_ann &&
            !is_affine_ann && !is_relevant_ann && !is_fat_ann &&
            (!b->is_linear || b->type.kind == TY_REF) && !b->is_global &&
            (!b->is_unique || cell_plain_data_unique(b->type) ||
             b->type.kind == TY_RC || b->type.kind == TY_REF) &&
            cell_elem_type_ok(b->type)) {
            bool captured = false;
            for (uint32_t bi = i; !captured && bi < bindings_form->as.list.len; bi++)
                captured = cell_fn_mentions(e, bindings_form->as.list.items[bi],
                                            name, false, 0);
            for (uint32_t bi = 2; !captured && bi < call->as.list.len; bi++)
                captured = cell_fn_mentions(e, call->as.list.items[bi], name,
                                            false, 0);
            bool ok = true;
            if (captured)
                (void)elab_let_mut_to_cell(e, &inner, &binds,
                                           &binding_moved_during_init, &n_binds,
                                           &cap, b, name, name_span, &ok);
            if (!ok) { rc = -1; break; }
        }
    }

    /* Phase 5: Check if any binding is a ref and needs auto-defer drop.
     * Theme 1 (ref<T> deref/auto-drop): linear refs participate in auto-drop
     * too -- the injected (defer (drop! r)) is the single ownership discharge
     * at scope exit.  The precise per-binding filtering (moved / explicitly
     * consumed / consumed-by-use) happens in the count + injection loops below
     * where the elaborated body is available; here we only decide whether to
     * wrap the body in a `do` so defers can be appended, so over-detecting a
     * ref that ends up not needing a drop is harmless (n_refs == 0 -> no-op). */

    bool has_ref_bindings = false;
    for (uint32_t k = 0; k < n_binds; k++) {
        if (binds[k].binding->type.kind == TY_REF) {
            has_ref_bindings = true;
            break;
        }
        /* closure-drop-glue (automatic R3a): a move-only Drop-instance opaque
         * (Handler) also needs the do-wrap so its scope-exit drop can be
         * appended.  Over-detecting is harmless (the injection loop re-checks). */
        if (binding_closure_drop_inst(e, binds[k].binding, binds[k].init)) {
            has_ref_bindings = true;
            break;
        }
        /* generic-affine-local-never-dropped: a fresh type-variable local may
         * be a Drop opaque in some specialization. */
        if (binding_is_spec_drop_candidate(binds[k].binding, binds[k].init)) {
            has_ref_bindings = true;
            break;
        }
    }

    /* The binding_moved_during_init array (built during the binding loop) records which
     * bindings were moved during init elaboration of subsequent bindings in this let form.
     * Combined with is_moved (which also captures body-phase moves), this gives complete
     * move-state tracking across all elaboration phases. */

    Expr *body = NULL;
    /* return-in-let-init-skips-earlier-drops: the returns logged from here on
     * are the body's; those before it, an init's. */
    const uint32_t ret_body_start = e->n_ret_log;
    if (rc == 0) {
        uint32_t body_count = call->as.list.len - 2;
        if (body_count == 0) {
            body = e_nil(e, call->span);
        } else {
            /* Internal defines in let body: splice into nested let forms. */
            Form *spliced = splice_internal_defines(e,
                                call->as.list.items + 2, body_count, call->span);
            if (spliced) {
                body = elab_form(e, spliced);
                if (!body) rc = -1;
            } else if (body_count == 1) {
                body = elab_form(e, call->as.list.items[2]);
                if (!body) rc = -1;
            } else {
                Expr **items = (Expr **)arena_alloc(e->arena, body_count * sizeof(Expr *));
                for (uint32_t k = 0; k < body_count; k++) {
                    items[k] = elab_body_stmt(e, call->as.list.items[2 + k]);
                    if (!items[k]) { rc = -1; break; }
                }
                /* defer-of-linear-consume-counts-at-registration: a binding a
                 * statement-level `defer` consumes is spent here, where the
                 * defer runs.  One the body consumed as well is consumed
                 * twice. */
                for (uint32_t k = 0; rc == 0 && k < n_binds; k++)
                    if (!elab_deferred_borrow_stays(binds[k].binding,
                                                    items[body_count - 1]))
                        rc = -1;
                for (uint32_t k = 0; k < n_binds; k++)
                    if (!elab_spend_deferred_linear(binds[k].binding, rc == 0))
                        rc = -1;
                if (rc == 0) {
                    elab_note_discarded_linear(e, items, body_count - 1);
                    body = expr_new(e->arena, EX_DO, items[body_count - 1]->type, call->span);
                    body->as.do_.items = items;
                    body->as.do_.n = body_count;
                }
            }
        }

        /* partial-application-of-borrow-param-consumes-affine-arg: a closure
         * that borrows an argument through a `^borrow` slot is sound while it
         * stays inside this let (called, never stored, returned or captured)
         * and the argument is not consumed here -- the argument outlives the
         * let, and the closure's env never drops it. */
        for (uint32_t r = 0; rc == 0 && body && r < n_pap_recs; r++) {
            Binding *clo = binds[pap_recs[r].idx].binding;
            bool escapes = closure_binding_escapes(body, clo);
            for (uint32_t k = pap_recs[r].idx + 1; !escapes && k < n_binds; k++)
                if (binds[k].init) escapes = closure_binding_escapes(binds[k].init, clo);
            for (uint32_t q = 0; q < pap_recs[r].n; q++) {
                Binding *ab = pap_recs[r].borrowed[q];
                bool consumed = ab->is_moved ||
                    (ab->is_affine && ab->usage_state != USAGE_UNUSED) ||
                    (ab->is_linear && ab->is_linear_consumed);
                if (!escapes && !consumed) continue;
                const char *an = ab->name ? ab->name->name : "?";
                const char *cn = clo->name ? clo->name->name : "?";
                diag_emit_with_code(DIAG_ERROR, binds[pap_recs[r].idx].init->span,
                    TUR_E0150_AFFINE_USED_TWICE,
                    escapes
                      ? "partial application '%s' borrows '%s' through a ^borrow "
                        "parameter, and '%s' is used here as a value (returned, "
                        "stored or captured), so the borrow could outlive '%s'; "
                        "call the function saturated instead"
                      : "partial application '%s' borrows '%s' through a ^borrow "
                        "parameter, and '%s' is consumed while '%s' is in scope; "
                        "call the function saturated instead",
                    cn, an, escapes ? cn : an, escapes ? an : cn);
                rc = -1;
                break;
            }
        }

        /* fn-param-at-type-variable-slot-boxed-per-call, the let-bound
         * shape: `(let [f (ident d)] (f 10))`.  A fn parameter boxed for a
         * type-variable slot by a callee that only hands it back is dead when
         * the let ends if the local holding the result is only ever INVOKED
         * -- never returned, stored, captured or passed on, here or in a later
         * binding's init -- so its box may live on the stack, as it does for
         * `((ident d) 10)`. */
        for (uint32_t r = 0; rc == 0 && body && r < n_binds; r++) {
            Binding *lb = binds[r].binding;
            Expr *init = binds[r].init;
            while (init && init->kind == EX_ASCRIBE) init = init->as.ascribe_.inner;
            if (!lb || !init || init->kind != EX_CALL) continue;
            bool any_box = false;
            for (uint32_t a = 0; a < init->as.call_.n_args; a++)
                if (init->as.call_.args[a] &&
                    init->as.call_.args[a]->kind == EX_POLY_TO_FAT) any_box = true;
            if (!any_box) continue;
            bool escapes = closure_binding_escapes(body, lb);
            for (uint32_t k = r + 1; !escapes && k < n_binds; k++)
                if (binds[k].init) escapes = closure_binding_escapes(binds[k].init, lb);
            if (!escapes) {
                mark_invoked_passthrough_boxes_stack(init);
                continue;
            }
            /* fn-param-boxed-into-local-holder-kept: the local holds a sum
             * the call builds around the box, `(let [o (Some f)] (match o
             * (Some h) (h 10) (None) 0))` -- dead when the let ends if the
             * local is only ever matched by arms that only invoke what they
             * bind. */
            mark_sum_local_boxes_stack(init, body, lb, binds + r + 1, n_binds - r - 1);
        }

        /* EXG4-1/EXG4-4: ownership transfer through let-tail position.
         *
         * If the body's tail expression is a direct EX_VAR of one of this
         * let's own bindings, the let's result IS that binding's value.
         * Whoever consumes the let's result (an outer let init, a function
         * return, a call arg, etc.) takes ownership.  Mark the binding as
         * moved so the auto-drop pass below skips it -- the consumer is
         * responsible for the eventual drop.
         *
         * Without this, the inner let auto-drops the rc-block before its
         * value escapes, producing use-after-free at the consumer site
         * (e.g. `(let [outer (let [e (pack ...)] e)] ...)`).  Only fires
         * for move-typed bindings; copy types are unaffected. */
        if (rc == 0 && body && n_binds > 0) {
            Expr *cur = body;
            while (cur) {
                if (cur->kind == EX_VAR) {
                    Binding *bv = cur->as.var.binding;
                    for (uint32_t k = 0; k < n_binds; k++) {
                        if (binds[k].binding == bv &&
                            type_is_move(bv->type) &&
                            !bv->is_moved) {
                            binding_mark_moved(bv, cur->span);
                            break;
                        }
                    }
                    break;
                } else if (cur->kind == EX_DO) {
                    if (cur->as.do_.n == 0) break;
                    cur = cur->as.do_.items[cur->as.do_.n - 1];
                } else if (cur->kind == EX_LET) {
                    cur = cur->as.let_.body;
                } else {
                    break;
                }
            }
        }

        /* Phase 5: If we have ref bindings and the body is a single expression
         * (not a do), wrap it in a do so we can add defers */
        if (has_ref_bindings && body && body->kind != EX_DO) {
            Expr **items = (Expr **)arena_alloc(e->arena, 1 * sizeof(Expr *));
            items[0] = body;
            body = expr_new(e->arena, EX_DO, body->type, call->span);
            body->as.do_.items = items;
            body->as.do_.n = 1;
        }
        
        /* Phase 5: Inject defers for ref bindings into the do body */
        if (has_ref_bindings && body && body->kind == EX_DO) {
            /* We need to add defer expressions to the do body */
            /* generic-affine-local-never-dropped: which type-variable locals
             * get a per-specialization drop (decided once, used by both loops). */
            bool *spec_drop_ok = (bool *)arena_alloc(e->arena,
                                                     (n_binds ? n_binds : 1) * sizeof(bool));
            for (uint32_t k = 0; k < n_binds; k++) {
                Binding *sb = binds[k].binding;
                spec_drop_ok[k] = binding_is_spec_drop_candidate(sb, binds[k].init) &&
                                  !binding_moved_during_init[k] && !sb->is_moved &&
                                  !sb->is_linear_consumed &&
                                  !is_binding_consumed(body, sb) &&
                                  elab_spec_drop_uses_ok(body, sb);
                /* A later binding's init may take it too. */
                for (uint32_t j = k + 1; j < n_binds && spec_drop_ok[k]; j++)
                    spec_drop_ok[k] = spec_drop_uses_ok(binds[j].init, sb, 0);
            }
            /* early-return-before-later-consume-leaks: a local this let will
             * not drop because the body handed it on may still be owned on a
             * path that left early, before the hand-off.  That `return` saw
             * no drop pending; it releases the local itself.  Only a hand-off
             * the flags recorded counts (a use only is_binding_consumed sees
             * cannot be placed before or after the `return`), and before the
             * injection below, which marks an auto-dropped ref consumed. */
            for (uint32_t k = 0; k < n_binds && e->n_ret_log > ret_log_start; k++) {
                Binding *lb = binds[k].binding;
                bool kind_ok = lb->type.kind == TY_REF ||
                               (lb->scope_drop_inst &&
                                binding_closure_drop_inst(e, lb, binds[k].init));
                if (!kind_ok) continue;
                if (binding_moved_during_init[k] || lb->is_moved || lb->is_linear_consumed)
                    elab_returns_release(e, ret_log_start, lb, call->span);
                /* return-in-let-init-skips-earlier-drops: one this let drops
                 * at scope exit is released by that drop only on a `return`
                 * from the body, whose do-emitter notes it pending.  A
                 * `return` from a later binding's init -- `(let [r (ref 5) h
                 * (? (halve n))] ...)` -- leaves before the body is reached,
                 * so it releases the local itself.  (A `return` before the
                 * local is bound does not hold it: `return_.owned`.) */
                else if (!is_binding_consumed(body, lb))
                    elab_returns_release_upto(e, ret_log_start, ret_body_start, lb,
                                              call->span);
            }
            /* First, collect all ref binding names that need drops (excluding moved ones) */
            uint32_t n_refs = 0;
            for (uint32_t k = 0; k < n_binds; k++) {
                /* Skip refs that were moved during init or body elaboration - avoid use-after-move defer */
                /* Theme 1: a linear ref consumed by a non-drop path (e.g. `(return r)`
                 * or a tail move) has is_linear_consumed set and must NOT also auto-drop
                 * -- that would double-free / free an escaping ref.  A deref'd ref has
                 * been un-marked (see elab_deref) so it still auto-drops here.
                 *
                 * `ref/from-rc` results USED to be excluded here, on the reasoning
                 * that "they don't own the data".  That is backwards: rc.h documents
                 * tur_ref_from_rc as destroying the control block, and its body nulls
                 * `cb->value` before `free(cb)` -- so the payload survives and the
                 * returned ref is its only owner.  Excluding it meant nothing ever
                 * freed the payload (rc-ref-conversion-and-weak-upgrade-leak).  The
                 * fixture guarding this path agrees in its own header: "ownership
                 * transfers to the caller ... the caller owns the resulting ref" --
                 * what it asserts is that the consumed RC gets no auto-drop, which is
                 * a different binding and still holds. */
                if (binds[k].binding->type.kind == TY_REF &&
                    !binding_moved_during_init[k] &&
                    !binds[k].binding->is_moved &&
                    !binds[k].binding->is_linear_consumed &&
                    !is_binding_consumed(body, binds[k].binding)) {
                    n_refs++;
                }
                /* closure-drop-glue (automatic R3a): count a move-only Drop opaque
                 * (Handler) binding not moved/consumed by scope exit -- same move
                 * filters as the ref path, so a handed-off Handler is not dropped. */
                else if (binding_closure_drop_inst(e, binds[k].binding, binds[k].init) &&
                         !binding_moved_during_init[k] &&
                         !binds[k].binding->is_moved &&
                         /* A ^linear type with a Drop instance: its explicit
                          * consumption is the release, as a move is for an
                          * affine one.  Without this every consumed linear
                          * handle was dropped again at scope exit. */
                         !binds[k].binding->is_linear_consumed &&
                         !is_binding_consumed(body, binds[k].binding)) {
                    n_refs++;
                }
                else if (spec_drop_ok[k]) {
                    n_refs++;
                }
            }
            
            if (n_refs > 0) {
                /* Create new items array with space for defers */
                body = elab_body_under_scope_drops(e, body, call->span);
                uint32_t new_n = body->as.do_.n + n_refs;
                Expr **new_items = (Expr **)arena_alloc(e->arena, new_n * sizeof(Expr *));
                
                /* Copy existing items */
                memcpy(new_items, body->as.do_.items, body->as.do_.n * sizeof(Expr *));
                
                /* Add defer expressions for each ref binding at the end */
                /* Note: defers execute in LIFO order, so we add them in order and they'll
                 * fire in reverse order. But since we're adding them at the end of the
                 * items array, they'll be after the actual body expressions, which is
                 * what we want for scope-exit behavior. */
                uint32_t defer_idx = body->as.do_.n;
                for (uint32_t k = 0; k < n_binds; k++) {
                    /* Skip refs moved during init or body elaboration - avoid use-after-move defer */
                    /* Theme 1: mirror the count-loop guard (see above), including the
                     * dropped ref/from-rc exclusion. */
                    if (binds[k].binding->type.kind == TY_REF &&
                        !binding_moved_during_init[k] &&
                        !binds[k].binding->is_moved &&
                        !binds[k].binding->is_linear_consumed &&
                        !is_binding_consumed(body, binds[k].binding)) {
                        /* Theme 1: the injected auto-drop IS this linear ref's single
                         * ownership discharge -- mark it consumed so the LT1 scope-exit
                         * check (below) treats the must-consume obligation as satisfied
                         * rather than reporting TUR-E0100. */
                        binds[k].binding->is_linear_consumed = true;
                        /* Create (defer (drop! binding_name)) expression */
                        /* Create a variable reference to the binding */
                        Expr *var_expr = expr_new(e->arena, EX_VAR, binds[k].binding->type, call->span);
                        var_expr->as.var.binding = binds[k].binding;
                        
                        /* Look up the drop! builtin spec and create a BUILTIN expression */
                        const BuiltinSpec *spec = builtin_lookup(e->sym_drop, binds[k].binding->type, 1);
                        if (!spec) {
                            diag_emit(DIAG_ERROR, call->span,
                                      "internal error: drop! builtin not found for ref<T>");
                            rc = -1;
                            break;
                        }
                        
                        /* Create the drop! builtin call */
                        Expr *drop_call = expr_new(e->arena, EX_BUILTIN, TYPE_NIL, call->span);
                        drop_call->as.builtin.spec = spec;
                        drop_call->as.builtin.n = 1;
                        drop_call->as.builtin.args = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
                        drop_call->as.builtin.args[0] = var_expr;
                        
                        /* Create the defer expression */
                        Expr *defer_expr = expr_new(e->arena, EX_DEFER, TYPE_NIL, call->span);
                        defer_expr->as.defer_.body = drop_call;
                        /* Capture analysis for defer body */
                        /* Collect free variables in the defer body (the drop! call references the binding) */
                        uint32_t n_free = 0;
                        Binding **free_vars = collect_free_vars(drop_call, NULL, 0, NULL, 0, &n_free);
                        
                        Binding **captures = NULL;
                        uint8_t n_captures = 0;
                        if (n_free > 0) {
                            captures = (Binding **)arena_alloc(e->arena, n_free * sizeof(Binding *));
                            memcpy(captures, free_vars, n_free * sizeof(Binding *));
                            n_captures = (uint8_t)n_free;
                        }
                        free(free_vars);
                        
                        defer_expr->as.defer_.captures = captures;
                        defer_expr->as.defer_.n_captures = n_captures;
                        defer_expr->as.defer_.is_drop_glue = true;

                        new_items[defer_idx++] = defer_expr;
                    }
                    /* closure-drop-glue (automatic R3a): a move-only Drop opaque
                     * (Handler) -- inject `(defer (<Drop.drop> b))`, dispatching
                     * through the Drop instance's method (TUR_CLOSURE_DROP) rather
                     * than drop!->free (a bare free of a headered onion aborts). */
                    else {
                        struct TypeClassInstance *di =
                            binding_closure_drop_inst(e, binds[k].binding, binds[k].init);
                        if (di && !binding_moved_during_init[k] &&
                            !binds[k].binding->is_moved &&
                            !binds[k].binding->is_linear_consumed &&
                            !is_binding_consumed(body, binds[k].binding)) {
                            new_items[defer_idx++] =
                                elab_drop_glue_defer(e, binds[k].binding, di, call->span);
                        } else if (!di && spec_drop_ok[k]) {
                            new_items[defer_idx++] =
                                elab_spec_drop_glue_defer(e, binds[k].binding, call->span);
                        }
                    }
                }

                /* Update the body with new items */
                body->as.do_.items = new_items;
                body->as.do_.n = new_n;
            }
        }
    }

    /* Phase 5b / EXG1-5: RC auto-drop injection with consumption detection.
     * Inject (defer (rc/drop x)) for let-bound rc/of values that are:
     * 1. Not consumed by ref/from-rc (which would transfer ownership and cause double-free)
     * 2. Not explicitly dropped via (rc/drop x)
     * 3. Not moved to another binding
     *
     * EXG1-5: constrained existentials (`(exists [a] [(C a) ...] T)`) are
     * allocated through rc_cb_alloc by emit_expr.c, so their bindings need
     * the same scope-exit decrement.  We piggy-back on the same EX_RC_DROP
     * mechanism: at codegen time the binding's value is a void* that
     * implicitly converts to RcControlBlock* for rc_strong_decrement.
     * Unconstrained existentials (no witnesses) are unchanged — they do
     * not allocate, so they need no drop. */
    bool has_rc_bindings = false;
    for (uint32_t k = 0; k < n_binds; k++) {
        Type bt = binds[k].binding->type;
        /* EXG6: linear existentials use the plain malloc emit path and
         * are freed at the open site, so they do NOT participate in the
         * rc-based scope-exit auto-drop. */
        bool is_rc_managed = bt.kind == TY_RC ||
            (bt.kind == TY_EXISTS && bt.as.forall_.n_constraints > 0
             && !bt.as.forall_.is_linear);
        if (is_rc_managed) {
            has_rc_bindings = true;
            break;
        }
    }

    /* If we have rc bindings, wrap body in do if needed and inject defers */
    if (has_rc_bindings && body && body->kind != EX_DO) {
        Expr **items = (Expr **)arena_alloc(e->arena, 1 * sizeof(Expr *));
        items[0] = body;
        body = expr_new(e->arena, EX_DO, body->type, call->span);
        body->as.do_.items = items;
        body->as.do_.n = 1;
    }

    if (has_rc_bindings && body && body->kind == EX_DO) {
        /* rc-field-read-into-var-double-free: BEFORE injecting the scope-exit
         * auto-drops below (which mutate `body` to add `(defer (rc/drop x))` and
         * would then read as consumption), clone-on-read every rc binding whose
         * init borrows an `rc` field (`saved (.r o)`).  Reading an rc field is a
         * shared-ownership borrow: the source struct still releases that field (a
         * by-value local via its field auto-drop, an rc/of struct via its
         * control-block drop glue, a borrowed parameter via its caller), so the
         * raw word copy aliases the control block WITHOUT a strong-count bump --
         * yet the new binding is disposed exactly once (its scope-exit auto-drop,
         * an explicit `(rc/drop saved)`, or a move into a consumer), double-freeing
         * the block.  Wrapping the init in EX_RC_CLONE makes the read increment the
         * count, so the binding is a genuine second owner whose +1 balances that
         * one disposal.  This is orthogonal to the auto-drop's moved/consumed
         * filter: a consumed or moved binding is still disposed once and still
         * needs the clone.  The ONE exception is when the source field is itself
         * explicitly moved out (`(rc/drop (.f o))` / `(drop! (.f o))`), which
         * suppresses the source-side release -- cloning then would over-count, so
         * skip it. */
        for (uint32_t k = 0; k < n_binds; k++) {
            Type bt = binds[k].binding->type;
            bool is_rc_managed = bt.kind == TY_RC ||
                (bt.kind == TY_EXISTS && bt.as.forall_.n_constraints > 0
                 && !bt.as.forall_.is_linear);
            if (!is_rc_managed) continue;
            Expr *fld = elab_rc_field_read_init(binds[k].init);
            if (!fld) continue;
            /* rc-field-of-temp-struct-never-released: a field of a struct a
             * call returns is that temporary's own count, which nothing else
             * releases -- the local takes it over. */
            if (elab_rc_field_of_owned_temp(fld)) continue;
            /* Skip when the source field is explicitly moved out: the source no
             * longer releases it, so the raw copy is already the sole owner. */
            const Expr *recv = fld->as.get_field_.struct_expr;
            if (recv && recv->kind == EX_VAR && recv->as.var.binding &&
                is_field_consumed(body, recv->as.var.binding,
                                  fld->as.get_field_.field_idx))
                continue;
            Expr *clone = expr_new(e->arena, EX_RC_CLONE, binds[k].init->type,
                                   binds[k].init->span);
            clone->as.rc_clone_.expr = binds[k].init;
            clone->as.rc_clone_.elide = false;
            binds[k].init = clone;
        }

        /* Count rc bindings that need auto-drop (excluding consumed/moved ones) */
        uint32_t n_rc_drops = 0;
        for (uint32_t k = 0; k < n_binds; k++) {
            Type bt = binds[k].binding->type;
            bool is_rc_managed = bt.kind == TY_RC ||
                (bt.kind == TY_EXISTS && bt.as.forall_.n_constraints > 0
                 && !bt.as.forall_.is_linear);
            if (is_rc_managed &&
                !binding_moved_during_init[k] &&
                !binds[k].binding->is_moved &&
                !is_binding_consumed(body, binds[k].binding)) {
                n_rc_drops++;
                /* set-bang-rc-release: this binding owns a continuous +1 from
                 * its init to the auto-drop injected below, so every `(set! b v)`
                 * in the body must release what it overwrites -- otherwise only
                 * the FINAL value is ever released and each assignment leaks a
                 * block.  Gated on exactly the auto-drop predicate above so the
                 * two can never disagree: a hand-managed binding gets neither. */
                elab_set_rc_release(e->arena, body, binds[k].binding);
            }
        }

        if (n_rc_drops > 0) {
            /* Create new items array with space for rc drop defers */
            body = elab_body_under_scope_drops(e, body, call->span);
            uint32_t new_n = body->as.do_.n + n_rc_drops;
            Expr **new_items = (Expr **)arena_alloc(e->arena, new_n * sizeof(Expr *));

            /* Copy existing items */
            memcpy(new_items, body->as.do_.items, body->as.do_.n * sizeof(Expr *));

            /* Add defer expressions for each unconsumed rc binding */
            uint32_t defer_idx = body->as.do_.n;
            for (uint32_t k = 0; k < n_binds; k++) {
                /* Skip RC bindings that are moved or consumed */
                Type bt = binds[k].binding->type;
                bool is_rc_managed = bt.kind == TY_RC ||
                    (bt.kind == TY_EXISTS && bt.as.forall_.n_constraints > 0
                     && !bt.as.forall_.is_linear);
                if (is_rc_managed &&
                    !binding_moved_during_init[k] &&
                    !binds[k].binding->is_moved &&
                    !is_binding_consumed(body, binds[k].binding)) {
                    
                    /* Create a variable reference to the rc binding */
                    Expr *var_expr = expr_new(e->arena, EX_VAR, binds[k].binding->type, call->span);
                    var_expr->as.var.binding = binds[k].binding;
                    
                    /* Create the rc/drop expression */
                    Expr *rc_drop_expr = expr_new(e->arena, EX_RC_DROP, TYPE_NIL, call->span);
                    rc_drop_expr->as.rc_drop_.expr = var_expr;
                    
                    /* Create the defer expression wrapping the rc/drop */
                    Expr *defer_expr = expr_new(e->arena, EX_DEFER, TYPE_NIL, call->span);
                    defer_expr->as.defer_.body = rc_drop_expr;
                    
                    /* Capture analysis */
                    uint32_t n_free = 0;
                    Binding **free_vars = collect_free_vars(rc_drop_expr, NULL, 0, NULL, 0, &n_free);
                    
                    Binding **captures = NULL;
                    uint8_t n_captures = 0;
                    if (n_free > 0) {
                        captures = (Binding **)arena_alloc(e->arena, n_free * sizeof(Binding *));
                        memcpy(captures, free_vars, n_free * sizeof(Binding *));
                        n_captures = (uint8_t)n_free;
                    }
                    free(free_vars);
                    
                    defer_expr->as.defer_.captures = captures;
                    defer_expr->as.defer_.n_captures = n_captures;
                    defer_expr->as.defer_.is_drop_glue = true;
                    
                    new_items[defer_idx++] = defer_expr;
                }
            }
            
            /* Update the body with new items */
            body->as.do_.items = new_items;
            body->as.do_.n = new_n;
        }
    }

    /* byvalue-struct-field-leak: a *bare* by-value ADT/record local carrying
     * owning rc/ref fields is never released at scope exit -- the drop glue that
     * frees those fields (`drop_glue_tur_adt_<T>`) is only wired up on the
     * `rc/of`-wrapped path, through the control block's drop_fn.  Mirror the
     * rc-drop injection above and emit one scope-exit defer per owning field:
     * `(defer (rc/drop (.f o)))` for an rc field, `(defer (drop! (.f o)))` for a
     * ref field.  Guarded by the same moved / consumed filters so a local that
     * escapes (returned, moved into a call, or explicitly consumed) is not
     * double-dropped.  This path is disjoint from the rc-binding path above: a
     * value wrapped in `rc/of` binds at type TY_RC and is handled there.
     *
     * `weak` fields are intentionally left to leak their control-block weak
     * count: a weak reference is non-owning (it holds no payload), there is no
     * scope-exit `weak`-decrement primitive to reuse here, and the reported
     * defect is specifically about *owning* fields.  The rc/of drop-glue path
     * still decrements weak fields via rc_weak_decrement. */
    /* Reject the unsound consume-in-handler-case shape BEFORE injecting any
     * per-field auto-drop.  A handler case that drops an owning field of one of
     * these captured by-value locals (`(rc/drop (.f o))` / `(drop! (.f o))`
     * inside a `handle` here) would double-release the field against the
     * scope-exit auto-drop below (and a multi-shot resume would drop it N
     * times).  is_field_consumed handles the straight-line case (suppress the
     * auto-drop); the handler-case case cannot be balanced locally, so it is a
     * hard error (TUR-E0107) rather than a silent double-drop / eviction to a
     * miscompiling fallback. */
    if (rc == 0) {
        for (uint32_t k = 0; k < n_binds; k++) {
            const AdtDef *ad = elab_byval_drop_adt(binds[k].binding->type);
            if (!ad) continue;
            if (binding_moved_during_init[k] || binds[k].binding->is_moved ||
                is_binding_consumed(body, binds[k].binding))
                continue;
            const CtorDef *ctor = ad->ctors[0];
            for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
                TypeKind fk = ctor->fields[fi].kind;
                if (fk != TY_RC && fk != TY_REF && fk != TY_LREF)
                    continue;
                if (is_field_consumed_in_handler(body, binds[k].binding, fi)) {
                    const char *fname = ctor->fields[fi].name
                                            ? ctor->fields[fi].name : "<field>";
                    const char *oname = binds[k].binding->name
                                            ? binds[k].binding->name->name : "<local>";
                    diag_emit_with_code(
                        DIAG_ERROR, binds[k].binding->span,
                        TUR_E0107_CAPTURED_FIELD_CONSUMED_IN_HANDLER,
                        "handler case consumes owning field '.%s' of captured "
                        "by-value value '%s'; the field would be dropped both by "
                        "the handler case and by '%s's scope-exit auto-drop (and a "
                        "multi-shot resume would drop it more than once). Borrow "
                        "the field instead (read it, do not drop it), or move "
                        "ownership out of '%s' before the handle.",
                        fname, oname, oname, oname);
                    rc = -1;
                }
            }
        }
    }

    bool has_byval_drop_bindings = false;
    for (uint32_t k = 0; k < n_binds; k++) {
        if (elab_byval_drop_adt(binds[k].binding->type)) {
            has_byval_drop_bindings = true;
            break;
        }
    }

    if (has_byval_drop_bindings && body && body->kind != EX_DO) {
        Expr **items = (Expr **)arena_alloc(e->arena, 1 * sizeof(Expr *));
        items[0] = body;
        body = expr_new(e->arena, EX_DO, body->type, call->span);
        body->as.do_.items = items;
        body->as.do_.n = 1;
    }

    /* local-struct-drop (fn-field): flag every eligible by-value local that owns
     * a boxed fn-field so the DIRECT emitter frees that box at scope exit.  Same
     * moved/consumed/escape guards as the rc/ref auto-drop injection below, so a
     * struct that escapes (returned / moved / consumed) is never flagged (no
     * double-free).  Deliberately NOT injected as a defer -- see
     * Binding.drops_fn_fields -- so a colored fn stays CPS-admissible. */
    /* fnfield-owner-struct-copy-outlives-scope: the `let` as one node (its
     * final one is built below), so the copy walk sees the body and every
     * sibling init together.  Arena-held: the end-of-program pass walks it
     * again with every function's masks in. */
    Expr *fnfield_scope = NULL;
    for (uint32_t k = 0; k < n_binds; k++) {
        const AdtDef *ad = elab_byval_drop_adt(binds[k].binding->type);
        if (!ad) continue;
        if (!fnfield_scope && elab_type_owns_boxed_fnfield(binds[k].binding->type)) {
            LetBinding *lbs = (LetBinding *)arena_alloc(e->arena,
                                                        n_binds * sizeof(LetBinding));
            memcpy(lbs, binds, n_binds * sizeof(LetBinding));
            fnfield_scope = expr_new(e->arena, EX_LET,
                                     body ? body->type : binds[k].binding->type,
                                     call->span);
            fnfield_scope->as.let_.bindings = lbs;
            fnfield_scope->as.let_.n = n_binds;
            fnfield_scope->as.let_.body = body;
        }
        bool guards_ok = false;
        /* fnfield-moved-struct-lent-to-reader-leaks: a move-only struct
         * handed whole to a function is moved, but the callee frees none of
         * its closures -- so when every move is such a hand-off the binder
         * is still their only owner, and the escape walk below decides
         * whether a callee keeps them. */
        bool moved_k = binding_moved_during_init[k] || binds[k].binding->is_moved;
        if (moved_k && fnfield_scope && elab_type_owns_boxed_fnfield(binds[k].binding->type)) {
            bool calls_only = fnfield_moves_are_call_args(body, binds[k].binding);
            for (uint32_t j = 0; calls_only && j < n_binds; j++)
                if (j != k && !fnfield_moves_are_call_args(binds[j].init, binds[k].binding))
                    calls_only = false;
            if (calls_only) moved_k = false;
        }
        if (!(moved_k || is_binding_consumed(body, binds[k].binding)) &&
            !fnfield_local_leaves_scope(body, binds[k].binding)) {
            const CtorDef *ctor = ad->ctors[0];
            for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
                if (!elab_field_is_boxed_fnfield(ctor, fi)) continue;
                if (is_field_consumed(body, binds[k].binding, fi)) continue;
                guards_ok = true;
                break;
            }
        }
        /* fnfield-struct-binder-frees-borrowed-closure: only a binder whose
         * init gave it the closures frees them.  Noted either way: a callee
         * not elaborated yet answers "not fresh" for now, and the
         * end-of-program pass asks again (elab_fnfield_resolve_pending). */
        if (elab_type_owns_boxed_fnfield(binds[k].binding->type))
            elab_fnfield_note_let(e, binds[k].binding, binds[k].init,
                                  fnfield_scope, guards_ok);
        /* fnfield-owner-struct-copy-outlives-scope: and no copy of it outlives
         * the `let` -- captured by a lambda, stored, kept by a callee. */
        if (guards_ok && binds[k].binding->fnfield_owner && fnfield_scope &&
            !fnfield_struct_escapes(fnfield_scope, binds[k].binding, binds[k].init))
            binds[k].binding->drops_fn_fields = true;
        /* closure-stored-beyond-its-let-has-no-owner: and the CPS backend's
         * answer, where a `perform` in the `let` is no escape (its reap runs
         * after every resume). */
        if (guards_ok && fnfield_scope &&
            (binds[k].binding->fnfield_owner ||
             (elab_type_owns_boxed_fnfield(binds[k].binding->type) &&
              elab_fnfield_init_is_fresh_reaped(binds[k].init))) &&
            !fnfield_struct_escapes_reaped(fnfield_scope, binds[k].binding,
                                           binds[k].init))
            binds[k].binding->drops_fn_fields_reaped = true;
    }

    /* byvalue-recursive-adt-boxes-are-never-freed: the same flagging for a
     * by-value RECURSIVE local, whose spine of boxes is freed at scope exit.
     *
     * A separate loop rather than a branch in the one above, because it cannot
     * share `elab_byval_drop_adt`: that helper refuses `n_ctors != 1` (its
     * callers read `ctors[0]` directly) and a recursive ADT is a sum by
     * construction -- it needs a base case -- so every type this exists for
     * would be refused.  The guards are the same three, and they are what makes
     * the free sound: a local that was moved into a call, moved during its own
     * initialisation, or explicitly consumed has handed ownership on, and the
     * new owner's scope frees the spine instead. */
    for (uint32_t k = 0; k < n_binds; k++) {
        const AdtDef *ad = elab_byval_localowned_adt(binds[k].binding->type);
        if (!ad) continue;
        /* Residue 1: a local whose only "move" was a LEND -- every use that
         * poisoned it passed it to a callee proven non-retaining -- still owns
         * its spine here, and nothing else will free it.  A real move anywhere
         * (moved_owning is sticky across branches) keeps the old answer. */
        Binding *lb = binds[k].binding;
        /* byval-adt-lend-across-mutual-recursion: a tentative move (a callee
         * whose mask was not final at the call) is not a real one yet. */
        bool moved_for_real = lb->is_moved &&
                              !((lb->lent_to_nonretaining || lb->lent_pending) &&
                                !lb->moved_owning);
        if (binding_moved_during_init[k] || is_binding_consumed(body, lb))
            continue;
        /* cps-recursive-sum-spine-never-dropped (a local lent to a performing
         * callee): `(let [s (build 3)] (handle (sum-ticks s) ..))` reads as a
         * real move -- `sum-ticks` performs, so its nonretain mask leaves the
         * parameter out.  The CPS backend may still reap the spine when the
         * callee's own_cps_lend_mask says it keeps nothing, which is only
         * final at emit time; the strict walk it asks then treats every other
         * hand-off as an escape.  So such a local stays a candidate for that
         * reap alone (spine_reap_cps_lend), never for a direct drop. */
        bool cps_lend_cand = moved_for_real && !g_interpret_mode;
        if (moved_for_real && !cps_lend_cand)
            continue;
        /* any-widen-deep-drop-frees-borrowed-children: a FOURTH hand-off, a
         * widen to `any` stored into an owning aggregate, which the guards
         * above do not see.
         *
         *     (let [inner (Cons 1 (Nil))
         *           outer (Cons inner (Nil))]   ;; `inner` widened into an :any field
         *       ...)
         *
         * The widen copies `inner`'s header into a fresh box, but the copy's
         * `tl` still points at the `(Nil)` box `inner`'s own spine owns.
         * `outer`'s scope-exit `drop_localowned_` walks the `:any` field,
         * `__tur_any_drop` runs the payload's glue and frees `inner`'s spine
         * -- which `inner`'s own scope-exit drop then frees again.  Suppressing
         * here is the safe half of the trade (`inner`'s spine leaks when
         * nothing else claims it).  The sibling inits are searched as well as
         * the body: the widening constructor is usually a LATER BINDING of the
         * same `let`, which `body` alone does not cover. */
        {
            bool widened = is_binding_widened_to_any(body, lb);
            for (uint32_t j = 0; j < n_binds && !widened; j++)
                if (j != k && binds[j].init &&
                    is_binding_widened_to_any(binds[j].init, lb))
                    widened = true;
            if (widened) continue;
        }
        /* fn-cell-set-with-capturing-closure-segfaults, found while closing
         * it: the guards above see the LOCAL, not its aliases.  A match
         * binder of `xs` carries a pointer into the spine, and if the body
         * stores it -- `(set! g-fn (fn [] (llen t)))`, a closure capturing
         * `t` into a global cell -- the drop at scope exit frees what the
         * closure will read (measured: the call printed 1 for a 2-link
         * tail).  Ask the strict alias-aware walk the parameter inference
         * already uses: every alias must stay confined to the body, and the
         * scope's value may carry one out only if it is a non-pointer scalar.
         * Refusing costs a leak; the old answer cost a use-after-free. */
        {
            TypeKind bk = body ? body->type.kind : TY_UNKNOWN;
            bool scalar_result = localowned_scalar_kind(bk);
            /* byval-spine-drop-past-early-exit (found while narrowing it):
             * the LATER inits of this `let` are in the local's scope too.
             *
             *     (let [xs (Cons i (Cons 7 (Nil)))
             *           ys (match xs (Cons h t) (Cons 100 t) (Nil) (Nil))]
             *       (sum ys))
             *
             * `ys` keeps `t`, a pointer into `xs`'s spine, and the walk saw
             * only the body, so both scope-exit drops ran: `ys`'s freed the
             * cells it shares with `xs`, then `xs`'s freed them again
             * (ASan heap-use-after-free in drop_glue).  A sibling init's
             * value is bound and lives to the scope's end, so it is
             * confined only when its binding is a non-pointer scalar. */
            LetBinding *later = (k + 1 < n_binds) ? &binds[k + 1] : NULL;
            uint32_t n_later = (k + 1 < n_binds) ? n_binds - k - 1 : 0;
            /* byval-adt-lend-across-mutual-recursion: a local handed to a
             * callee whose mask is not final waits for the end of the
             * program, when the move is known to be a lend or not and the
             * walk reads every callee's final mask. */
            if (cps_lend_cand) {
                lb->spine_reap_cps_lend = true;
                continue;
            }
            if (lb->lent_pending) {
                elab_adt_lend_note_let(e, lb, body, scalar_result, later, n_later);
                continue;
            }
            if (!localowned_scope_confined(lb, body, scalar_result, later, n_later)) {
                /* cps-recursive-sum-spine-never-dropped: a `perform` in the
                 * scope reads as an escape (a multi-shot resume re-runs the
                 * tail past a scope-exit free).  The CPS backend frees through
                 * the entry boundary's reap list instead, after every resume,
                 * so ask again with a perform no escape -- only its arguments
                 * can carry the spine out.  Compiled only. */
                if (!g_interpret_mode) {
                    bool sv = esc_perform_ok_swap(true);
                    bool ok = localowned_scope_confined(lb, body, scalar_result,
                                                        later, n_later);
                    esc_perform_ok_swap(sv);
                    if (ok) lb->drops_local_owned_reaped = true;
                    else lb->spine_reap_cps_lend = true;
                }
                continue;
            }
        }
        binds[k].binding->drops_local_owned = true;
    }

    if (has_byval_drop_bindings && body && body->kind == EX_DO) {
        /* Count owning fields across every eligible by-value local. */
        uint32_t n_field_drops = 0;
        bool *byval_cap_esc = (bool *)arena_alloc(e->arena, (n_binds ? n_binds : 1) * sizeof(bool));
        memset(byval_cap_esc, 0, (n_binds ? n_binds : 1) * sizeof(bool));
        for (uint32_t k = 0; k < n_binds; k++) {
            const AdtDef *ad = elab_byval_drop_adt(binds[k].binding->type);
            if (!ad) continue;
            if (binding_moved_during_init[k] || binds[k].binding->is_moved ||
                is_binding_consumed(body, binds[k].binding))
                continue;
            byval_cap_esc[k] = byval_capture_escapes_let(body, binds, n_binds, k);
            if (byval_cap_esc[k]) {
                /* byval-struct-captured-by-escaping-lambda: the one lambda
                 * that keeps it may own it, and release the fields. */
                const Expr *later[64];
                uint32_t nl = 0;
                for (uint32_t j = k + 1; j < n_binds && nl < 64; j++)
                    later[nl++] = binds[j].init;
                if (n_binds - k - 1 <= 64)
                    (void)elab_byval_env_take(binds[k].binding, ad, later, nl, body);
                continue;
            }
            const CtorDef *ctor = ad->ctors[0];
            for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
                TypeKind fk = ctor->fields[fi].kind;
                if (fk != TY_RC && fk != TY_REF && fk != TY_LREF)
                    continue;
                /* byvalue-recursive-shared-copies-leak: a `ref` field of a
                 * shared view belongs to its real owner (it cannot be cloned
                 * the way an rc field is). */
                if (fk != TY_RC && binds[k].binding->shared_view)
                    continue;
                /* Skip a field the body already drops explicitly -- the
                 * scope-exit auto-drop would double-free it. */
                if (is_field_consumed(body, binds[k].binding, fi))
                    continue;
                n_field_drops++;
            }
        }

        if (n_field_drops > 0) {
            body = elab_body_under_scope_drops(e, body, call->span);
            uint32_t new_n = body->as.do_.n + n_field_drops;
            Expr **new_items =
                (Expr **)arena_alloc(e->arena, new_n * sizeof(Expr *));
            memcpy(new_items, body->as.do_.items,
                   body->as.do_.n * sizeof(Expr *));
            uint32_t defer_idx = body->as.do_.n;

            for (uint32_t k = 0; k < n_binds; k++) {
                const AdtDef *ad = elab_byval_drop_adt(binds[k].binding->type);
                if (!ad) continue;
                if (binding_moved_during_init[k] || binds[k].binding->is_moved ||
                    is_binding_consumed(body, binds[k].binding))
                    continue;
                if (byval_cap_esc[k]) continue;   /* must match the count */
                const CtorDef *ctor = ad->ctors[0];
                for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
                    TypeKind fk = ctor->fields[fi].kind;
                    if (fk != TY_RC && fk != TY_REF && fk != TY_LREF)
                        continue;
                    if (fk != TY_RC && binds[k].binding->shared_view)
                        continue;   /* must match the counting loop above */
                    /* Skip a field the body already drops explicitly (must match
                     * the counting loop above, or new_items over/underflows). */
                    if (is_field_consumed(body, binds[k].binding, fi))
                        continue;

                    /* (.f o) -- read the owning field off the by-value local. */
                    Type fld_ty = ctor->fields[fi].full_type
                                      ? *ctor->fields[fi].full_type
                                      : type_from_kind(fk);
                    Expr *var_expr = expr_new(e->arena, EX_VAR,
                                              binds[k].binding->type, call->span);
                    var_expr->as.var.binding = binds[k].binding;
                    Expr *get_field =
                        expr_new(e->arena, EX_GET_FIELD, fld_ty, call->span);
                    get_field->as.get_field_.struct_expr = var_expr;
                    get_field->as.get_field_.field_idx = fi;
                    get_field->as.get_field_.adt_def = ad;
                    get_field->as.get_field_.adt_ctor = ctor;

                    /* rc field -> (rc/drop (.f o)); ref field -> (drop! (.f o)).
                     * Both mirror exactly what drop_glue_tur_adt_<T> emits for the
                     * field (rc_strong_decrement + drain, or free). */
                    Expr *drop_body = NULL;
                    if (fk == TY_RC) {
                        drop_body =
                            expr_new(e->arena, EX_RC_DROP, TYPE_NIL, call->span);
                        drop_body->as.rc_drop_.expr = get_field;
                    } else {
                        const BuiltinSpec *spec =
                            builtin_lookup(e->sym_drop, fld_ty, 1);
                        if (!spec) {
                            diag_emit(DIAG_ERROR, call->span,
                                      "internal error: drop! builtin not found "
                                      "for by-value ADT owning field");
                            rc = -1;
                            break;
                        }
                        drop_body = expr_new(e->arena, EX_BUILTIN, TYPE_NIL,
                                             call->span);
                        drop_body->as.builtin.spec = spec;
                        drop_body->as.builtin.n = 1;
                        drop_body->as.builtin.args =
                            (Expr **)arena_alloc(e->arena, sizeof(Expr *));
                        drop_body->as.builtin.args[0] = get_field;
                    }

                    Expr *defer_expr =
                        expr_new(e->arena, EX_DEFER, TYPE_NIL, call->span);
                    defer_expr->as.defer_.body = drop_body;

                    /* Capture analysis: the drop body references the local. */
                    uint32_t n_free = 0;
                    Binding **free_vars =
                        collect_free_vars(drop_body, NULL, 0, NULL, 0, &n_free);
                    Binding **captures = NULL;
                    uint8_t n_captures = 0;
                    if (n_free > 0) {
                        captures = (Binding **)arena_alloc(
                            e->arena, n_free * sizeof(Binding *));
                        memcpy(captures, free_vars, n_free * sizeof(Binding *));
                        n_captures = (uint8_t)n_free;
                    }
                    free(free_vars);
                    defer_expr->as.defer_.captures = captures;
                    defer_expr->as.defer_.n_captures = n_captures;
                    defer_expr->as.defer_.is_drop_glue = true;

                    new_items[defer_idx++] = defer_expr;
                }
                if (rc != 0) break;
            }

            body->as.do_.items = new_items;
            body->as.do_.n = new_n;
        }
    }

    /* matched-drop-payload-of-temporary-never-dropped: a by-value struct
     * local owning a field of a move-only Drop type runs the field's Drop at
     * scope exit, as a local of that type would. */
    if (rc == 0 && body)
        body = elab_drop_field_scope_drops(e, binds, n_binds,
                                           binding_moved_during_init, body,
                                           call->span);

    /* owned-containers-plan P1: a fresh Vec local that does not leave the
     * let is dropped at scope exit (--enable=owned-containers). */
    if (rc == 0 && body && g_opt_owned_containers)
        body = elab_owned_container_scope_drops(e, binds, n_binds,
                                                binding_moved_during_init, body,
                                                call->span);

    /* LT1: At scope exit, verify all linear bindings were consumed */
    if (rc == 0) {
        for (uint32_t k = 0; k < n_binds; k++) {
            Binding *lb = binds[k].binding;
            if (lb->is_linear && !lb->is_linear_consumed && !lb->is_moved &&
                !lb->is_borrow) {
                diag_emit_with_code(DIAG_ERROR, lb->span,
                                    TUR_E0100_LINEAR_DROPPED,
                                    "linear value '%s' dropped without being consumed",
                                    lb->name->name);
                rc = -1;
            }
        }
    }

    /* ST1: At scope exit, verify all relevant bindings were used at least once */
    if (rc == 0) {
        for (uint32_t k = 0; k < n_binds; k++) {
            Binding *lb = binds[k].binding;
            if (lb->is_relevant && lb->usage_state == USAGE_UNUSED && !lb->is_moved) {
                diag_emit_with_code(DIAG_ERROR, lb->span,
                                    TUR_E0151_RELEVANT_DROPPED,
                                    "relevant value '%s' dropped without being used",
                                    lb->name->name);
                rc = -1;
            }
        }
    }

    /* borrow-checks-gaps: settle the writes this let's borrows were waiting
     * on; nothing can use them after this point. */
    if (e->n_borrow_pending) {
        Binding **hs = n_binds ? (Binding **)malloc(n_binds * sizeof(Binding *)) : NULL;
        for (uint32_t k = 0; k < n_binds; k++) hs[k] = binds[k].binding;
        if (elab_borrow_pending_flush(e, hs, n_binds, rc == 0)) rc = -1;
        free(hs);
    }

    /* Pop scope before returning. */
    e->scope = inner.parent;
    scope_free(&inner);

    /* Clean up move-state tracking memory */
    if (binding_moved_during_init) {
        free(binding_moved_during_init);
    }

    if (rc != 0) { free(binds); return NULL; }

    Expr *out = expr_new(e->arena, EX_LET, body->type, call->span);
    LetBinding *bcopy = NULL;
    if (n_binds > 0) {
        bcopy = (LetBinding *)arena_alloc(e->arena, n_binds * sizeof(LetBinding));
        memcpy(bcopy, binds, n_binds * sizeof(LetBinding));
    }
    free(binds);
    out->as.let_.bindings = bcopy;
    out->as.let_.n = n_binds;
    out->as.let_.body = body;
    for (uint32_t k = 0; k < n_binds; k++)
        if (bcopy[k].binding && bcopy[k].binding->is_mut_cell &&
            elab_mut_cell_holds_rc(bcopy[k].binding))
            elab_rc_cell_tail_clone(e, &out->as.let_.body, bcopy[k].binding, 0);
    for (uint32_t k = 0; k < n_binds; k++)
        elab_ref_cell_lent_only(bcopy, n_binds, k, out->as.let_.body);
    any_let_move_drop_to_use(out);
    elab_fnfield_note_moves(e, out);
    /* fn-value-through-if-or-match-loses-its-representation: `(let [g f] g)`
     * over a carrier parameter yields the fat box, which every consumer of a
     * non-binding fn value can read. */
    elab_fn_tail_carrier_to_fat(e, out);
    return out;
}

Expr *elab_do(Elab *e, const Form *call) {
    /* (do body...) — value of last expr; (do) is nil. */
    uint32_t n = call->as.list.len - 1;
    if (n == 0) return e_nil(e, call->span);

    /* Internal defines: splice (define name init) into nested let forms. */
    {
        Form *spliced = splice_internal_defines(e, call->as.list.items + 1, n, call->span);
        if (spliced) return elab_form(e, spliced);
    }

    Expr **items = (Expr **)arena_alloc(e->arena, n * sizeof(Expr *));
    for (uint32_t i = 0; i < n; i++) {
        items[i] = elab_form(e, call->as.list.items[1 + i]);
        if (!items[i]) return NULL;
    }
    
    /* Phase R6: Warn on discarded result values */
    if (g_warn_unused_result) {
        /* Check if this is an ignore! pattern: (do <expr> nil) */
        bool is_ignore_pattern = (n == 2 && items[1]->kind == EX_NIL_LIT);
        
        for (uint32_t i = 0; i < n - 1; i++) {
            /* All items except the last have their values discarded */
            if (items[i]->type.kind == TY_PTR_VOID) {
                /* This is a ptr<void> value being discarded - likely a Result */
                /* Skip warning if this is the ignore! pattern: (do expr nil) */
                if (!is_ignore_pattern || i != 0) {
                    diag_emit(DIAG_WARNING, items[i]->span,
                              "discarded result value of type ptr<void>; use ignore! to suppress this warning");
                }
            }
        }
    }
    
    elab_note_discarded_linear(e, items, n - 1);
    Expr *out = expr_new(e->arena, EX_DO, items[n - 1]->type, call->span);
    out->as.do_.items = items;
    out->as.do_.n = n;
    /* fn-value-through-if-or-match-loses-its-representation: see elab_let. */
    elab_fn_tail_carrier_to_fat(e, out);
    return out;
}

/* elab_letstar -- (let* [b1 i1 b2 i2 ...] body...)
 *
 * Sequential-binding let: each binding sees the bindings that precede it.
 * Desugars to a right-nested chain of single-binding `let` forms and delegates
 * to elab_let, so all of let's machinery (annotations, vector destructuring,
 * move/alias tracking, typed inits) carries over unchanged.
 *
 *   (let* [a 1 b (+ a 1)] body)
 *     => (let [a 1] (let [b (+ a 1)] body))
 *
 * A single binding "unit" is: zero or more `^`-prefixed annotation symbols,
 * followed by a name symbol OR a vector destructuring pattern, followed by one
 * initializer form.  This mirrors how elab_let parses each entry.
 */
Expr *elab_letstar(Elab *e, const Form *call) {
    /* let-star-redundant-with-sequential-let: deprecated (TUR-D0006) in the
     * Turmeric dialects, where `let` is already sequential.  An r7rs source
     * keeps its own `let*` (lower_letstar turns the Scheme form into nested
     * lets before this point); a vector-form one written there still lands
     * here, and stays silent. */
    {
        const SourceFile *sf = diag_source_file(call->span.file_id);
        if (!sf || sf->lang != LANG_R7RS)
            diag_emit_with_code(elab_deprecation_level(),
                                call->as.list.items[0]->span, TUR_D0006_LET_STAR,
                                "'let*' is deprecated; write 'let', which already "
                                "binds in order");
    }
    if (call->as.list.len < 2) {
        diag_emit(DIAG_ERROR, call->span, "let* requires a binding vector");
        return NULL;
    }
    Form *bindings = call->as.list.items[1];
    if (bindings->tag != F_VEC) {
        diag_emit(DIAG_ERROR, bindings->span,
                  "let* bindings must be a vector [name init ...]");
        return NULL;
    }
    Span     sp     = call->span;
    uint32_t n_body = call->as.list.len - 2;
    Form   **body   = call->as.list.items + 2;
    uint32_t blen   = bindings->as.list.len;

    /* Split the binding vector into units, recording (start,len) ranges. */
    typedef struct { uint32_t start; uint32_t len; } LsUnit;
    LsUnit  *units   = (blen == 0) ? NULL
                       : (LsUnit *)arena_alloc(e->arena, blen * sizeof(LsUnit));
    uint32_t n_units = 0;
    uint32_t i = 0;
    while (i < blen) {
        uint32_t start = i;
        /* Consume leading `^`-prefixed annotation symbols (^mut, ^linear, ...). */
        while (i < blen &&
               bindings->as.list.items[i]->tag == F_SYM &&
               bindings->as.list.items[i]->as.sym->len > 0 &&
               bindings->as.list.items[i]->as.sym->name[0] == '^') {
            i++;
        }
        if (i >= blen) {
            diag_emit(DIAG_ERROR, bindings->as.list.items[start]->span,
                      "let* trailing annotation with no binding name");
            return NULL;
        }
        i++; /* the name symbol or destructuring pattern */
        /* Optional type annotation between name and init (mirrors elab_let).
         * F_TYPE_ANN is unambiguous; F_KEYWORD only consumed if it names a
         * known type (otherwise it's a keyword value, e.g. macro-expanded). */
        if (i < blen) {
            Form *maybe_ann = bindings->as.list.items[i];
            if (maybe_ann->tag == F_TYPE_ANN) {
                i++;
            } else if (maybe_ann->tag == F_KEYWORD &&
                       maybe_ann->as.sym != NULL &&
                       typekind_from_symbol(maybe_ann->as.sym->name) != TY_UNKNOWN) {
                i++;
            }
        }
        if (i >= blen) {
            diag_emit(DIAG_ERROR, bindings->as.list.items[i - 1]->span,
                      "let* binding is missing its initializer");
            return NULL;
        }
        i++; /* the initializer form */
        units[n_units].start = start;
        units[n_units].len   = i - start;
        n_units++;
    }

    Form *sym_let_f = form_sym(e->arena, sp, e->sym_let);

    /* No bindings: (let* [] body...) == (let [] body...). */
    if (n_units == 0) {
        Form  *empty_bv  = form_vec(e->arena, sp, NULL, 0);
        uint32_t len     = 2 + n_body;
        Form **items     = (Form **)arena_alloc(e->arena, len * sizeof(Form *));
        items[0] = sym_let_f;
        items[1] = empty_bv;
        for (uint32_t k = 0; k < n_body; k++) items[2 + k] = body[k];
        return elab_let(e, form_list(e->arena, sp, items, len));
    }

    /* Build the nested let chain from the innermost unit outward. */
    Form *inner = NULL;
    for (int u = (int)n_units - 1; u >= 0; u--) {
        uint32_t ustart = units[u].start;
        uint32_t ulen   = units[u].len;
        Form **bv_items = (Form **)arena_alloc(e->arena, ulen * sizeof(Form *));
        for (uint32_t k = 0; k < ulen; k++) {
            bv_items[k] = bindings->as.list.items[ustart + k];
        }
        Form *bv = form_vec(e->arena, sp, bv_items, ulen);

        uint32_t  let_len;
        Form    **let_items;
        if (u == (int)n_units - 1) {
            /* Innermost let carries the original body forms. */
            let_len   = 2 + n_body;
            let_items = (Form **)arena_alloc(e->arena, let_len * sizeof(Form *));
            for (uint32_t k = 0; k < n_body; k++) let_items[2 + k] = body[k];
        } else {
            /* Outer lets wrap the next-inner let as their single body form. */
            let_len      = 3;
            let_items    = (Form **)arena_alloc(e->arena, let_len * sizeof(Form *));
            let_items[2] = inner;
        }
        let_items[0] = sym_let_f;
        let_items[1] = bv;
        inner = form_list(e->arena, sp, let_items, let_len);
    }
    return elab_let(e, inner);
}

/* ---- letrec and named let ---- */

/* elab_letrec -- (letrec [f1 i1 f2 i2 ...] body...)
 *
 * Two-pass binding: all names are pre-registered in the inner scope before
 * any initializer is elaborated, enabling self-recursion and mutual recursion
 * between fn-valued bindings.  Non-fn inits that reference their own name will
 * see the TY_UNKNOWN placeholder and type-check against it, producing a
 * type-mismatch error rather than silent undefined behaviour.
 *
 * Restrictions in v1:
 *   - Binding annotations (^linear, ^unique, ^affine, ^relevant, ^mut) are
 *     rejected.  Substructural recursive locals can be top-level defns.
 *   - Vector destructuring is not supported.
 */
/* Is `f` a `(fn [...] ...)` / `(lambda [...] ...)` literal? */
static bool letrec_form_is_fn_literal(Elab *e, const Form *f) {
    if (!f || f->tag != F_LIST || f->as.list.len < 3) return false;
    const Form *h = f->as.list.items[0];
    return h->tag == F_SYM && (h->as.sym == e->sym_fn || h->as.sym == e->sym_lambda) &&
           f->as.list.items[1]->tag == F_VEC;
}

/* Walk a member's init form for symbol references.  Sets *refs_local when a
 * symbol resolves to a local outside the group (a parameter or let binding of
 * the enclosing function), and refs[j] when it names group member j.  Purely
 * syntactic, so it over-approximates: a name an inner binder shadows still
 * counts -- see letrec_predict_closures for why that is safe. */
static void letrec_scan_refs(Elab *e, const Form *f, Binding **group, uint32_t n,
                             const Symbol *const *own_params, uint32_t n_own,
                             bool *refs_local, bool *refs) {
    if (!f) return;
    switch (f->tag) {
        case F_SYM: {
            for (uint32_t i = 0; i < n_own; i++)
                if (own_params[i] == f->as.sym) return;
            Binding *b = scope_lookup(e->scope, f->as.sym);
            if (!b || b->is_global) return;
            for (uint32_t j = 0; j < n; j++) {
                if (group[j] == b) { refs[j] = true; return; }
            }
            *refs_local = true;
            return;
        }
        case F_QUOTE: case F_TYPE_ANN: case F_KEYWORD: case F_CBLOCK:
            return;
        case F_LIST: case F_VEC: case F_MAP: case F_SET: case F_MAP_LITERAL:
        case F_SET_LITERAL: case F_READER_COND: case F_RANGE_VAR:
        case F_QUASIQUOTE: case F_UNQUOTE: case F_UNQUOTE_SPLICING:
        case F_CONTRACT_TYPE:
            for (uint32_t i = 0; i < f->as.list.len; i++)
                letrec_scan_refs(e, f->as.list.items[i], group, n, own_params,
                                 n_own, refs_local, refs);
            return;
        default:
            return;
    }
}

/* letrec-mutual-recursion-between-capturing-closures: mark each `fn` member
 * predicted to capture (letrec_predicted_closure).  A member captures when its
 * init names a local outside the group, names a NON-fn member (a value member
 * is an ordinary local, always captured), or calls a member that captures --
 * the last to a fixpoint, since capturing a closure makes the caller one.
 *
 * Over-approximation is the safe direction.  A member predicted to capture that
 * ends up captureless is lifted to a global, and its sibling's capture of it is
 * skipped at the env struct and at the fill (the Edge-1 is_global skip in
 * EX_CLOSURE emission).  Under-approximation is the bug this fixes. */
static void letrec_predict_closures(Elab *e, Binding **group, Form **inits, uint32_t n) {
    bool *is_fn   = (bool *)calloc(n, sizeof(bool));
    bool *local   = (bool *)calloc(n, sizeof(bool));
    bool *refs    = (bool *)calloc((size_t)n * n, sizeof(bool));
    if (!is_fn || !local || !refs) { fprintf(stderr, "tur: oom\n"); abort(); }
    for (uint32_t k = 0; k < n; k++) is_fn[k] = letrec_form_is_fn_literal(e, inits[k]);
    for (uint32_t k = 0; k < n; k++) {
        if (!is_fn[k]) continue;
        /* The lambda's own parameter names are not references out of it. */
        const Form *pv = inits[k]->as.list.items[1];
        const Symbol **own = (const Symbol **)calloc(pv->as.list.len + 1, sizeof(Symbol *));
        if (!own) { fprintf(stderr, "tur: oom\n"); abort(); }
        uint32_t n_own = 0;
        for (uint32_t i = 0; i < pv->as.list.len; i++)
            if (pv->as.list.items[i]->tag == F_SYM) own[n_own++] = pv->as.list.items[i]->as.sym;
        for (uint32_t i = 2; i < inits[k]->as.list.len; i++)
            letrec_scan_refs(e, inits[k]->as.list.items[i], group, n, own, n_own,
                             &local[k], &refs[(size_t)k * n]);
        free(own);
        for (uint32_t j = 0; j < n; j++)
            if (j != k && refs[(size_t)k * n + j] && !is_fn[j]) local[k] = true;
    }
    for (bool changed = true; changed; ) {
        changed = false;
        for (uint32_t k = 0; k < n; k++) {
            if (!is_fn[k] || local[k]) continue;
            for (uint32_t j = 0; j < n; j++) {
                if (j != k && refs[(size_t)k * n + j] && local[j]) {
                    local[k] = true; changed = true; break;
                }
            }
        }
    }
    for (uint32_t k = 0; k < n; k++)
        if (is_fn[k] && local[k]) group[k]->letrec_predicted_closure = true;
    free(is_fn); free(local); free(refs);
}

Expr *elab_letrec(Elab *e, const Form *call) {
    if (call->as.list.len < 3) {
        diag_emit(DIAG_ERROR, call->span,
                  "letrec requires a binding vector and a body: (letrec [name init ...] body...)");
        return NULL;
    }
    Form *bvec = call->as.list.items[1];
    if (bvec->tag != F_VEC) {
        diag_emit(DIAG_ERROR, bvec->span,
                  "letrec bindings must be a vector [name init ...]");
        return NULL;
    }
    uint32_t blen = bvec->as.list.len;
    if (blen % 2 != 0) {
        diag_emit(DIAG_ERROR, bvec->span,
                  "letrec binding vector must have an even number of forms (name init pairs)");
        return NULL;
    }
    uint32_t n_entries = blen / 2;

    /* Temporary per-binding metadata, freed before return. */
    typedef struct { const Symbol *name; Span span; Form *init_form; } LrEntry;
    LrEntry *entries = (LrEntry *)malloc(n_entries * sizeof(LrEntry));
    if (!entries) { fprintf(stderr, "tur: oom\n"); abort(); }
    Binding **pre_b = (Binding **)malloc(n_entries * sizeof(Binding *));
    if (!pre_b) { fprintf(stderr, "tur: oom\n"); abort(); }

    Scope inner;
    scope_init(&inner, e->scope);
    e->scope = &inner;
    int rc = 0;

    /* Parse binding vector: reject annotations, collect name/init pairs. */
    for (uint32_t k = 0; k < n_entries && rc == 0; k++) {
        Form *name_f = bvec->as.list.items[k * 2];
        Form *init_f = bvec->as.list.items[k * 2 + 1];
        /* Reject substructural / mutability annotations that make no sense in
         * a pre-registered binding group. */
        if (name_f->tag == F_SYM && (
            name_f->as.sym == e->sym_caret_mut       ||
            name_f->as.sym == e->sym_caret_linear    ||
            name_f->as.sym == e->sym_caret_unique    ||
            name_f->as.sym == e->sym_caret_affine    ||
            name_f->as.sym == e->sym_caret_relevant  ||
            name_f->as.sym == e->sym_caret_persistent)) {
            diag_emit(DIAG_ERROR, name_f->span,
                      "letrec does not support binding annotations ('^%s'); "
                      "use a top-level defn for annotated recursive bindings",
                      name_f->as.sym->name);
            rc = -1; break;
        }
        if (name_f->tag != F_SYM) {
            diag_emit(DIAG_ERROR, name_f->span,
                      "letrec binding name must be a symbol");
            rc = -1; break;
        }
        /* Duplicate name check. */
        for (uint32_t j = 0; j < k; j++) {
            if (entries[j].name == name_f->as.sym) {
                diag_emit(DIAG_ERROR, name_f->span,
                          "letrec: '%s' is bound twice in the same binding group",
                          name_f->as.sym->name);
                rc = -1; break;
            }
        }
        if (rc != 0) break;
        entries[k].name      = name_f->as.sym;
        entries[k].span      = name_f->span;
        entries[k].init_form = init_f;
    }

    /* Pass A -- pre-register all names with placeholder types.
     * If the init is a (fn ...) literal, peek at arity and return type to build
     * a TY_FN stub so callers see the right arity during init elaboration.
     * Otherwise fall back to TY_UNKNOWN. */
    for (uint32_t k = 0; k < n_entries && rc == 0; k++) {
        Form *init_f = entries[k].init_form;
        Type placeholder = TYPE_UNKNOWN;
        if (init_f->tag == F_LIST && init_f->as.list.len >= 3) {
            Form *ih = init_f->as.list.items[0];
            if (ih->tag == F_SYM &&
                (ih->as.sym == e->sym_fn || ih->as.sym == e->sym_lambda)) {
                Form *params_f = init_f->as.list.items[1];
                if (params_f->tag == F_VEC) {
                    /* Same `^`-marker-aware scan as the defmodule/top-level
                     * forward-decl pre-pass: a `(fn [^fat g ...] ...)` literal
                     * must not count its ^fat marker as a parameter slot. */
                    TypeKind *arg_kinds = NULL;
                    uint32_t arity = fwd_decl_scan_params(e->arena, params_f, &arg_kinds);
                    /* named-let-unannotated-binding-typed-int: a named let's
                     * loop (the one member) takes its unannotated parameters'
                     * types from its initial values, so its own self call sees
                     * them too -- not the int placeholder (`(loop (* x 2.0))`
                     * on a float `x` was refused as mixed-width). */
                    const Type *const *nlt =
                        (n_entries == 1 && e->nl_n_param_types == arity) ? e->nl_param_types : NULL;
                    if (nlt && arg_kinds)
                        for (uint32_t pi = 0; pi < arity; pi++)
                            if (nlt[pi]) arg_kinds[pi] = nlt[pi]->kind;
                    /* Peek at the return-type keyword at index 2 (fn [params] :ret body).
                     *
                     * r7rs-lang-plan R6 (docs/archive/r7rs-compiled-dynamic-shapes.md
                     * section 1): in a DYNAMIC file the unannotated default is
                     * `any`, exactly as elab_defn pins a Saffron signature.  The
                     * `int` placeholder made the recursive call inside a named
                     * let / `do` / letrec lambda type `int` while the lambda
                     * itself returned `any`, and the emitter wrapped the tagged
                     * result in an int tag ("aggregate value used where an
                     * integer was expected" from cc).  Pass B below pins the
                     * lambda's own return to match. */
                    TypeKind ret_kind = lang_span_is_dynamic(init_f->span) ? TY_ANY : TY_INT;
                    if (init_f->as.list.len >= 4) {
                        Form *ret_f = init_f->as.list.items[2];
                        /* Accept spaced `: T` (F_TYPE_ANN{F_SYM/F_KEYWORD}) too. */
                        if (ret_f->tag == F_TYPE_ANN && ret_f->as.list.len == 1 &&
                            (ret_f->as.list.items[0]->tag == F_SYM ||
                             ret_f->as.list.items[0]->tag == F_KEYWORD)) {
                            ret_f = ret_f->as.list.items[0];
                        } else if (ret_f->tag == F_TYPE_ANN && ret_f->as.list.len == 1 &&
                                   ret_f->as.list.items[0]->tag == F_NIL) {
                            /* forward-referenced-nil-call-bound-to-auto-type: a
                             * bare `nil` in type position reads as F_NIL, so the
                             * unwrap above misses it and `: nil` collapsed to the
                             * TY_INT placeholder.  Same gap as the defmodule
                             * pre-pass (elab_module.c). */
                            ret_kind = TY_NIL;
                            ret_f = NULL;
                        }
                        if (ret_f && (ret_f->tag == F_KEYWORD || ret_f->tag == F_SYM)) {
                            const char *rn = ret_f->as.sym->name;
                            uint32_t   rl = ret_f->as.sym->len;
                            if      (rl == 3 && memcmp(rn, "int",  3) == 0) ret_kind = TY_INT;
                            else if (rl == 4 && memcmp(rn, "bool", 4) == 0) ret_kind = TY_BOOL;
                            else if (rl == 4 && memcmp(rn, "void", 4) == 0) ret_kind = TY_NIL;
                            else if (rl == 3 && memcmp(rn, "nil",  3) == 0) ret_kind = TY_NIL;
                            else if (rl == 4 && memcmp(rn, "cstr", 4) == 0) ret_kind = TY_CSTR;
                            /* W1 follow-on (float carrier): `float` is an inline
                             * carrier scalar, not a struct/app/ADT, so the override
                             * block below (which only fires for those kinds) never
                             * reached it -- a `:float` self-recursive letrec
                             * collapsed to the int64 carrier exactly like a Box did.
                             * The self-call then typed `int` (spurious then=float
                             * else=int mismatch); ascribing the call to `:float` to
                             * silence that produced an int->double union truncation
                             * at the carrier-decode site (emit_core.c), so it
                             * type-checked but returned 0.0 at runtime.  Resolve the
                             * scalar here, matching the top-level forward-decl pass
                             * (elab_module.c) and #460's RR1.  `float64` is an alias
                             * for `float`.  `float32` lives in a separate register
                             * class (xmm vs gp) and is still policed by the E0707
                             * guard, so it is left out of this scalar fast-path. */
                            else if (rl == 5 && memcmp(rn, "float",   5) == 0) ret_kind = TY_FLOAT;
                            else if (rl == 7 && memcmp(rn, "float64", 7) == 0) ret_kind = TY_FLOAT;
                            /* Stage 2 (macro-system-direction-plan): Syntax is
                             * a simple scalar-class kind (a copyable Form*
                             * handle); without this a `: Syntax` self-recursive
                             * letrec fn -- the canonical defmacro* field-walker
                             * -- collapses to the int carrier and the self-call
                             * trips a spurious then=Syntax else=int mismatch. */
                            else if (rl == 6 && memcmp(rn, "Syntax",  6) == 0) ret_kind = TY_SYNTAX;
                            else if (rl == 3 && memcmp(rn, "any",     3) == 0) ret_kind = TY_ANY;
                        }
                    }
                    /* named-let-unannotated-binding-typed-int: the loop's
                     * result, from the expected type at the named let. */
                    const Type *nlr = (n_entries == 1) ? e->nl_ret_type : NULL;
                    e->nl_ret_type = NULL;
                    bool nlr_scalar = nlr && nlr->kind != TY_ADT && nlr->kind != TY_APP;
                    if (nlr_scalar && ret_kind == TY_INT && init_f->as.list.len >= 3)
                        ret_kind = nlr->kind;
                    placeholder = type_fn(arg_kinds, (uint8_t)arity, ret_kind);
                    if (nlr && !nlr_scalar) {
                        placeholder.as.fn.result_kind      = nlr->kind;
                        placeholder.as.fn.result_full_type = (Type *)nlr;
                    }
                    if (nlt) {
                        Type **aft = NULL;
                        for (uint32_t pi = 0; pi < arity; pi++) {
                            if (!nlt[pi] || (nlt[pi]->kind != TY_ADT && nlt[pi]->kind != TY_APP))
                                continue;
                            if (!aft) {
                                aft = (Type **)arena_alloc(e->arena, arity * sizeof(Type *));
                                memset(aft, 0, arity * sizeof(Type *));
                            }
                            aft[pi] = (Type *)nlt[pi];
                        }
                        if (aft) placeholder.as.fn.arg_full_types = aft;
                    }
                    /* r7rs-lang-plan R7: a variadic lambda's rest shape. */
                    fwd_decl_apply_variadic(e, e->arena, &placeholder, params_f);
                    /* forward-call-with-rc-argument-rejected */
                    fwd_decl_apply_ref_params(e, e->arena, &placeholder, params_f);
                    /* W1 (letrec self-recursion): the scalar ret_kind peek
                     * above resolves only int/bool/void/nil/cstr and collapses
                     * every other declared return -- a :copy struct, a (Vec T),
                     * an ADT -- to the int64 carrier (TY_INT).  A self-recursive
                     * `fn` bound here reads that carrier placeholder when its own
                     * call inside the body is type-checked (Pass B, below), so the
                     * recursive call comes back typed `int`; an `if` whose other
                     * arm is the real return type then fails with a spurious
                     * branch mismatch (then=Box else=int).  Resolve the declared
                     * return form fully and stamp the carrier-lowered result onto
                     * the placeholder, mirroring #460's RR1 fix for top-level
                     * defn.  Only carrier kinds (struct / type-app / ADT) override
                     * the scalar fast-path; a bare F_LIST at index 2 is a body
                     * form (e.g. `(go ...)`), not a return annotation, so the
                     * F_KEYWORD/F_SYM/F_TYPE_ANN gate skips it. */
                    if (init_f->as.list.len >= 4) {
                        Form *ret_form = init_f->as.list.items[2];
                        if (ret_form->tag == F_KEYWORD ||
                            ret_form->tag == F_SYM ||
                            ret_form->tag == F_TYPE_ANN) {
                            Type *rft = fn_type_from_form(e, ret_form,
                                                          NULL, NULL, 0);
                            /* structdef-retirement DS-C: the TY_STRUCT disjunct
                             * is dead -- a return type is never TY_STRUCT. */
                            if (rft && (rft->kind == TY_APP ||
                                        rft->kind == TY_ADT)) {
                                placeholder.as.fn.result_kind      = rft->kind;
                                placeholder.as.fn.result_full_type = rft;
                            }
                        }
                    }
                }
            }
        }
        Binding *b = binding_new(e, entries[k].name, placeholder,
                                 false, false, entries[k].span);
        /* Edge 1: mark every letrec/named-let group member so collect_free_vars
         * recognizes a call to it (gate accept) and the active self-exclude
         * group can keep a direct self/mutual recursive call out of the capture
         * set while a nested-closure reference is captured. */
        b->is_letrec_binding = true;
        scope_add(&inner, b);
        pre_b[k] = b;
    }

    /* letrec-mutual-recursion-between-capturing-closures: predict, before any
     * init is elaborated, which `fn` members will CAPTURE.  A call to a group
     * member from a sibling's top-level body is left to the recursion
     * machinery only while that member is not known to be a closure -- and a
     * LATER member has no init yet when an earlier one is elaborated, so a call
     * to it was never captured and the lifted body named an undeclared local.
     * With the prediction, collect_free_vars captures it, and the emitter ties
     * the knot (the earlier env's slot is patched once the later member is
     * bound).  Over-predicting is harmless: a member that turns out captureless
     * is lifted to a global, and a capture of a global member is skipped at
     * both the env struct and its fill (Edge 1). */
    if (rc == 0 && n_entries > 1) {
        Form **inits = (Form **)malloc(n_entries * sizeof(Form *));
        if (!inits) { fprintf(stderr, "tur: oom\n"); abort(); }
        for (uint32_t k = 0; k < n_entries; k++) inits[k] = entries[k].init_form;
        letrec_predict_closures(e, pre_b, inits, n_entries);
        free(inits);
    }

    /* Pass B -- elaborate each init inside the inner scope, then patch the
     * pre-registered binding's type with the actual elaborated type. */
    LetBinding *binds = NULL;
    uint32_t n_binds = 0;
    if (rc == 0) {
        binds = (LetBinding *)malloc(n_entries * sizeof(LetBinding));
        if (!binds) { fprintf(stderr, "tur: oom\n"); abort(); }
    }
    for (uint32_t k = 0; k < n_entries && rc == 0; k++) {
        /* Edge 1: publish the whole group as the self-exclude set just for this
         * init's elaboration.  elab_fn snapshots+clears it on entry (so only the
         * init's own top-level lambda excludes the group; nested closures see an
         * empty group).  pre_b is the group array and stays live through Pass B.
         * Cleared right after so it never leaks into the body (Pass C) or into a
         * sibling value init -- a lambda there must capture group members. */
        e->letrec_self_group   = pre_b;
        e->letrec_self_group_n = n_entries;
        /* r7rs-lang-plan R6: pin an unannotated lambda init's return to `any`
         * in a dynamic file, so the lambda agrees with the `any` placeholder
         * Pass A gave its callers.  Without this a nil-tailed body (the loop
         * that ends in `display`) inferred `nil` while the group's other
         * members called it as `any`.  The rewrite is at the Form level:
         * `(fn [params] body...)` becomes `(fn [params] : any body...)`. */
        Form *init_form = entries[k].init_form;
        if (init_form->tag == F_LIST && init_form->as.list.len >= 3 &&
            lang_span_is_dynamic(init_form->span)) {
            Form *ih = init_form->as.list.items[0];
            Form *rf = init_form->as.list.items[2];
            bool annotated = (rf->tag == F_TYPE_ANN || rf->tag == F_KEYWORD ||
                              (rf->tag == F_SYM && rf->as.sym->name[0] == ':'));
            if (ih->tag == F_SYM &&
                (ih->as.sym == e->sym_fn || ih->as.sym == e->sym_lambda) &&
                init_form->as.list.items[1]->tag == F_VEC && !annotated) {
                uint32_t len = init_form->as.list.len;
                Form **items = (Form **)arena_alloc(e->arena, (len + 1) * sizeof(Form *));
                items[0] = init_form->as.list.items[0];
                items[1] = init_form->as.list.items[1];
                Form *any_sym = form_sym(e->arena, init_form->span,
                                         symtab_intern(e->st, strslice("any", 3)));
                items[2] = form_type_ann(e->arena, init_form->span, any_sym);
                for (uint32_t j = 2; j < len; j++) items[j + 1] = init_form->as.list.items[j];
                init_form = form_list(e->arena, init_form->span, items, len + 1);
            }
        }
        pre_b[k]->letrec_elaborating = true;
        const struct Form *prev_once_ok = e->once_fn_ok_form;
        e->once_fn_ok_form = init_form;   /* a call-once closure may be bound */
        Expr *init = elab_form(e, init_form);
        e->once_fn_ok_form = prev_once_ok;
        pre_b[k]->letrec_elaborating = false;
        e->letrec_self_group   = NULL;
        e->letrec_self_group_n = 0;
        if (!init) { rc = -1; break; }
        /* Patch the pre-registered binding with the real type. */
        pre_b[k]->type = init->type;
        /* For fn-valued bindings, mark as global so the emitter uses direct
         * calls (C function name) rather than cast-and-call through a local
         * pointer -- enabling self-recursion and mutual recursion. */
        /* For no-capture fn bindings (EX_VAR pointing to a file-scope static fn),
         * mark as global so callers emit direct C function calls, enabling
         * self-recursion and mutual recursion without closure overhead. */
        if (init->kind == EX_VAR && init->type.kind == TY_FN) {
            Binding *fn_b = init->as.var.binding;
            char *fn_c_name = elab_mangle_binding_name(fn_b);
            pre_b[k]->is_global = true;
            pre_b[k]->c_export_name = arena_strdup(e->arena, fn_c_name, strlen(fn_c_name));
            free(fn_c_name);
            /* A direct call to the C function: its own type, carrier
             * parameters included (elab_fn_value_type gives the VALUE's). */
            if (fn_b && fn_b->type.kind == TY_FN && fn_b->is_global)
                pre_b[k]->type = fn_b->type;
        }
        /* Propagate closure metadata (mirrors elab_let). */
        Binding *cl = expr_closure_fn_binding(init);
        if (cl) pre_b[k]->closure_fn_binding = cl;
        /* Phase HRT4: poly fn metadata propagation. */
        if (init->kind == EX_VAR) {
            Binding *ib = init->as.var.binding;
            if (ib->is_poly_fn) {
                pre_b[k]->is_poly_fn = true;
                pre_b[k]->poly_type  = ib->poly_type;
            } else if (ib->type.kind == TY_FN) {
                Binding *root = ib->source_binding ? ib->source_binding : ib;
                if (root->is_global && !root->is_mut) pre_b[k]->source_binding = root;
            }
        }
        binds[n_binds].binding = pre_b[k];
        binds[n_binds].init    = init;
        n_binds++;
    }

    /* Pass C -- elaborate body. */
    Expr *body = NULL;
    if (rc == 0) {
        uint32_t body_count = call->as.list.len - 2;
        if (body_count == 0) {
            body = e_nil(e, call->span);
        } else {
            Form *spliced = splice_internal_defines(e,
                                call->as.list.items + 2, body_count, call->span);
            if (spliced) {
                body = elab_form(e, spliced);
                if (!body) rc = -1;
            } else if (body_count == 1) {
                body = elab_form(e, call->as.list.items[2]);
                if (!body) rc = -1;
            } else {
                Expr **items = (Expr **)arena_alloc(e->arena, body_count * sizeof(Expr *));
                for (uint32_t k = 0; k < body_count && rc == 0; k++) {
                    items[k] = elab_form(e, call->as.list.items[2 + k]);
                    if (!items[k]) rc = -1;
                }
                if (rc == 0) {
                    body = expr_new(e->arena, EX_DO, items[body_count-1]->type, call->span);
                    body->as.do_.items = items;
                    body->as.do_.n = body_count;
                }
            }
        }
    }

    e->scope = inner.parent;
    scope_free(&inner);
    free(entries);
    free(pre_b);

    if (rc != 0) {
        free(binds);
        return NULL;
    }

    Expr *out = expr_new(e->arena, EX_LETREC, body->type, call->span);
    LetBinding *bcopy = (LetBinding *)arena_alloc(e->arena, n_binds * sizeof(LetBinding));
    memcpy(bcopy, binds, n_binds * sizeof(LetBinding));
    free(binds);
    out->as.let_.bindings = bcopy;
    out->as.let_.n        = n_binds;
    out->as.let_.body     = body;
    return out;
}

/* named-let-unannotated-binding-typed-int: can an unannotated loop parameter
 * take type `t` from its initial value?  A closed float/cstr/bool or a nominal
 * type: an int keeps the carrier default it always had, and a type still open
 * (`(map-new)` : (Map K V)) or a function value is left to it too. */
static bool nl_type_closed(const Type *t, int d) {
    if (!t || d > 16) return false;
    switch (t->kind) {
        case TY_TYVAR: return false;
        case TY_APP:
            return nl_type_closed(t->as.app.fn, d + 1) &&
                   nl_type_closed(t->as.app.arg, d + 1);
        case TY_ADT:    return t->as.adt_.def != NULL;
        case TY_STRUCT: return false;   /* a def-less placeholder */
        default:        return true;
    }
}

/* Does `t` name the type variable spelled `nm`? */
static bool nl_has_tyvar(const Type *t, const char *nm, size_t n, int d) {
    if (!t || d > 16) return false;
    if (t->kind == TY_TYVAR)
        return t->as.tyvar_.name && strlen(t->as.tyvar_.name) == n &&
               memcmp(t->as.tyvar_.name, nm, n) == 0;
    if (t->kind == TY_APP)
        return nl_has_tyvar(t->as.app.fn, nm, n, d + 1) ||
               nl_has_tyvar(t->as.app.arg, nm, n, d + 1);
    return false;
}

/* `printed` (an open type as type_print wrote it) with every word that names
 * one of its type variables replaced by `int` -- the annotation example the
 * open-init help shows: (Map K V) -> (Map int int). */
static void nl_example_type(Buf *out, const char *printed, const Type *t) {
    const char *p = printed;
    while (*p) {
        if (isalpha((unsigned char)*p) || *p == '_') {
            const char *w = p;
            while (isalnum((unsigned char)*p) || *p == '_' || *p == '-') p++;
            size_t n = (size_t)(p - w);
            if (nl_has_tyvar(t, w, n, 0)) buf_puts(out, "int");
            else buf_write(out, w, n);
        } else {
            buf_putc(out, *p++);
        }
    }
}

static const Type *nl_init_param_type(Elab *e, const Type *t) {
    if (!t) return NULL;
    switch (t->kind) {
        case TY_FLOAT: case TY_FLOAT32: case TY_CSTR: case TY_BOOL:
        case TY_ADT: case TY_APP:
            break;
        default:
            return NULL;
    }
    if (!nl_type_closed(t, 0)) return NULL;
    Type *c = (Type *)arena_alloc(e->arena, sizeof(Type));
    *c = *t;
    return c;
}

/* The type a named let's loop returns, read off one of its non-recursive
 * tail positions: a loop variable whose type is known (from its initial value
 * or a keyword annotation) or a literal.  NULL when none says -- the int
 * placeholder then stands, as it always did.  Only `if` and `do` are
 * descended: a `let` or `match` could rebind a loop variable's name. */
static const Type *nl_peek_result(Elab *e, const Form *f, const Symbol *loop_sym,
                                  Form *const *names, const Type *const *types,
                                  uint32_t n, int d) {
    if (!f || d > 32) return NULL;
    switch (f->tag) {
        case F_FLOAT: { Type t = TYPE_FLOAT; return nl_init_param_type(e, &t); }
        case F_STR:   { Type t = TYPE_CSTR;  return nl_init_param_type(e, &t); }
        case F_BOOL:  { Type t = TYPE_BOOL;  return nl_init_param_type(e, &t); }
        case F_SYM:
            for (uint32_t i = 0; i < n; i++)
                if (names[i] && names[i]->as.sym == f->as.sym) return types[i];
            return NULL;
        case F_LIST: {
            if (f->as.list.len < 2) return NULL;
            const Form *h = f->as.list.items[0];
            if (h->tag != F_SYM || h->as.sym == loop_sym) return NULL;
            if (h->as.sym == e->sym_if && f->as.list.len >= 3) {
                for (uint32_t k = 2; k < f->as.list.len && k < 4; k++) {
                    const Type *t = nl_peek_result(e, f->as.list.items[k], loop_sym,
                                                   names, types, n, d + 1);
                    if (t) return t;
                }
                return NULL;
            }
            if (h->as.sym == e->sym_do)
                return nl_peek_result(e, f->as.list.items[f->as.list.len - 1], loop_sym,
                                      names, types, n, d + 1);
            return NULL;
        }
        default:
            return NULL;
    }
}

/* Put the elaborated initial value `x` where the call `(loop ...)` reads the
 * placeholder `tb` (the call was elaborated over the placeholder so the value
 * is elaborated once, outside the loop's scope). */
static bool nl_splice(Expr **slot, const Binding *tb, Expr *x, int d) {
    Expr *y = slot ? *slot : NULL;
    if (!y || d > 64) return false;
    switch (y->kind) {
        case EX_VAR:
            if (y->as.var.binding != tb) return false;
            *slot = x;
            return true;
        case EX_CALL:
            for (uint32_t i = 0; i < y->as.call_.n_args; i++)
                if (nl_splice(&y->as.call_.args[i], tb, x, d + 1)) return true;
            return false;
        case EX_ASCRIBE:
            return nl_splice(&y->as.ascribe_.inner, tb, x, d + 1);
        case EX_DO:
            for (uint32_t i = 0; i < y->as.do_.n; i++)
                if (nl_splice(&y->as.do_.items[i], tb, x, d + 1)) return true;
            return false;
        case EX_LET: case EX_LETREC:
            for (uint32_t i = 0; i < y->as.let_.n; i++)
                if (nl_splice(&y->as.let_.bindings[i].init, tb, x, d + 1)) return true;
            return nl_splice(&y->as.let_.body, tb, x, d + 1);
        default:
            return false;
    }
}

/* elab_named_let -- (let name [p1 v1 p2 v2 ...] body...)
 *
 * Desugars to:
 *   (letrec [name (fn [p1 p2 ...] body...)]
 *     (name v1 v2 ...))
 *
 * Type annotations carry through verbatim: [n :int 10 ...] becomes (fn [n :int] ...).
 *
 * named-let-unannotated-binding-typed-int: an UNannotated binding takes its
 * initial value's type, as a `let` binding does -- `[x 7.1]` is a float,
 * `[p (P 1 2)]` a P -- where it used to be the int carrier every unannotated
 * lambda parameter gets, which refused the body's first float or field use.
 * A non-literal initial value is elaborated first, in the enclosing scope (so
 * it cannot see the loop's own name, as in Scheme), and spliced into the
 * call; its type reaches the lambda through Elab.nl_param_types. */
Expr *elab_named_let(Elab *e, const Form *call) {
    /* call: (let <sym> [p1 v1 ...] body...) */
    Form *loop_name_f = call->as.list.items[1]; /* F_SYM checked by caller */
    const Symbol *loop_sym = loop_name_f->as.sym;
    Form *bvec = call->as.list.items[2]; /* F_VEC checked by caller */
    Span sp = call->span;
    Arena *a = e->arena;

    if (call->as.list.len < 4) {
        diag_emit(DIAG_ERROR, sp,
                  "named let requires a body: (let %s [...] body...)", loop_sym->name);
        return NULL;
    }

    /* Walk the binding vector, separating param specs from initial values.
     * Format: [name1 [:type1] init1  name2 [:type2] init2 ...]
     * fn_param_items: the items that go inside (fn [...] ...)
     * init_items:     the initial call arguments for (name v1 v2 ...) */
    uint32_t blen = bvec->as.list.len;
    Form **fn_param_items = (Form **)arena_alloc(a, blen * sizeof(Form *));
    Form **init_items     = (Form **)arena_alloc(a, blen * sizeof(Form *));
    bool  *annotated      = (bool *)arena_alloc(a, blen * sizeof(bool));
    Form **bind_names     = (Form **)arena_alloc(a, blen * sizeof(Form *));
    Form **bind_anns      = (Form **)arena_alloc(a, blen * sizeof(Form *));
    uint32_t n_params = 0, n_inits = 0;

    uint32_t bi = 0;
    while (bi < blen) {
        Form *cur = bvec->as.list.items[bi];
        if (cur->tag != F_SYM) {
            diag_emit(DIAG_ERROR, cur->span,
                      "named let: binding name must be a symbol");
            return NULL;
        }
        fn_param_items[n_params++] = cur;  /* the param name */
        bi++;
        annotated[n_inits] = false;
        bind_names[n_inits] = cur;
        bind_anns[n_inits]  = NULL;
        /* Optional :type annotation -- accept both fused `:type` (F_KEYWORD)
         * and spaced `: type` (F_TYPE_ANN); fn elaboration handles both. */
        if (bi < blen &&
            (bvec->as.list.items[bi]->tag == F_KEYWORD ||
             bvec->as.list.items[bi]->tag == F_TYPE_ANN)) {
            bind_anns[n_inits] = bvec->as.list.items[bi];
            fn_param_items[n_params++] = bvec->as.list.items[bi++];
            annotated[n_inits] = true;
        }
        /* Mandatory initializer */
        if (bi >= blen) {
            diag_emit(DIAG_ERROR, cur->span,
                      "named let: missing initializer for parameter '%s'", cur->as.sym->name);
            return NULL;
        }
        init_items[n_inits++] = bvec->as.list.items[bi++];
    }

    /* Build (fn [fn_param_items...] body...) */
    uint32_t body_count = call->as.list.len - 3; /* items after the bvec */
    uint32_t fn_len = 2 + body_count;             /* fn + params_vec + body... */
    Form **fn_items_arr = (Form **)arena_alloc(a, fn_len * sizeof(Form *));
    fn_items_arr[0] = form_sym(a, sp, e->sym_fn);
    fn_items_arr[1] = form_vec(a, sp, fn_param_items, n_params);
    for (uint32_t i = 0; i < body_count; i++)
        fn_items_arr[2 + i] = call->as.list.items[3 + i];
    Form *fn_form = form_list(a, sp, fn_items_arr, fn_len);

    /* Build letrec binding vector [loop_sym fn_form] */
    Form *lr_bvec_arr[2];
    lr_bvec_arr[0] = form_sym(a, sp, loop_sym);
    lr_bvec_arr[1] = fn_form;
    Form *lr_bvec = form_vec(a, sp, lr_bvec_arr, 2);

    /* named-let-unannotated-binding-typed-int: type each unannotated binding
     * from its initial value.  A symbol names a binding whose type is read
     * as is; a literal or a form is elaborated here, once, in the enclosing
     * scope, and a placeholder local stands in for it in the call below until
     * the value is spliced back.  An int literal needs neither (the carrier
     * default IS its type), and neither does a Saffron file, whose
     * unannotated parameters are `any`. */
    const Type **nl_types = NULL;
    const Type **nl_open = NULL;   /* an initial value whose type is open */
    Expr     **nl_pre = NULL;
    Binding  **nl_tmp = NULL;
    uint32_t   n_pre = 0;
    Scope      nl_scope;
    bool       nl_scope_on = false;
    if (saffron_default_param_kind(sp) == TY_INT) {
        for (uint32_t i = 0; i < n_inits; i++) {
            if (annotated[i]) continue;
            Form *init = init_items[i];
            const Type *it = NULL;
            if (init->tag == F_INT || init->tag == F_NIL || init->tag == F_KEYWORD ||
                init->tag == F_CBLOCK)
                continue;
            if (init->tag == F_SYM) {
                if (init->as.sym == loop_sym) continue;
                Binding *vb = scope_lookup(e->scope, init->as.sym);
                if (vb) it = nl_init_param_type(e, &vb->type);
                /* `[m m0]` over a local whose type is still open: the same
                 * help as an open form below, should the loop fail. */
                if (vb && !it && vb->type.kind == TY_APP && !nl_type_closed(&vb->type, 0)) {
                    if (!nl_open) {
                        nl_open = (const Type **)arena_alloc(a, n_inits * sizeof(Type *));
                        memset(nl_open, 0, n_inits * sizeof(Type *));
                    }
                    nl_open[i] = &vb->type;
                }
            } else {
                Expr *x = elab_form(e, init);
                if (!x) {
                    if (nl_scope_on) { e->scope = nl_scope.parent; scope_free(&nl_scope); }
                    return NULL;
                }
                if (!nl_scope_on) {
                    scope_init(&nl_scope, e->scope);
                    nl_scope_on = true;
                    nl_pre = (Expr **)arena_alloc(a, n_inits * sizeof(Expr *));
                    nl_tmp = (Binding **)arena_alloc(a, n_inits * sizeof(Binding *));
                }
                char nm[48];
                snprintf(nm, sizeof nm, "__nl_init_%u", e->nl_init_counter++);
                Binding *tb = binding_new(e, intern_cstr(e->st, nm), x->type,
                                          false, false, init->span);
                scope_add(&nl_scope, tb);
                nl_pre[n_pre] = x;
                nl_tmp[n_pre] = tb;
                n_pre++;
                init_items[i] = form_sym(a, init->span, tb->name);
                it = nl_init_param_type(e, &x->type);
                if (!it && x->type.kind == TY_APP && !nl_type_closed(&x->type, 0)) {
                    if (!nl_open) {
                        nl_open = (const Type **)arena_alloc(a, n_inits * sizeof(Type *));
                        memset(nl_open, 0, n_inits * sizeof(Type *));
                    }
                    nl_open[i] = &x->type;
                }
            }
            if (it) {
                if (!nl_types) {
                    nl_types = (const Type **)arena_alloc(a, n_inits * sizeof(Type *));
                    memset(nl_types, 0, n_inits * sizeof(Type *));
                }
                nl_types[i] = it;
            }
        }
    }

    /* Build call form (loop_sym init_items...) */
    uint32_t call_len = 1 + n_inits;
    Form **call_items_arr = (Form **)arena_alloc(a, call_len * sizeof(Form *));
    call_items_arr[0] = form_sym(a, sp, loop_sym);
    for (uint32_t i = 0; i < n_inits; i++) call_items_arr[1 + i] = init_items[i];
    Form *call_form = form_list(a, sp, call_items_arr, call_len);

    /* Build (letrec lr_bvec call_form) */
    Form *lr_arr[3];
    lr_arr[0] = form_sym(a, sp, e->sym_letrec);
    lr_arr[1] = lr_bvec;
    lr_arr[2] = call_form;
    Form *letrec_form = form_list(a, sp, lr_arr, 3);

    if (nl_scope_on) e->scope = &nl_scope;
    if (nl_types) {
        e->nl_param_types = nl_types;
        e->nl_n_param_types = n_inits;
    }
    /* The loop has no return annotation of its own; the expected type at the
     * named let, when there is one, is its result.  Without it a loop whose
     * value is a float or a struct was refused (`then=float else=int`):
     * its self call was typed by the int placeholder. */
    if (saffron_default_param_kind(sp) == TY_INT) {
        if (e->expected_type)
            e->nl_ret_type = nl_init_param_type(e, e->expected_type);
        if (!e->nl_ret_type && body_count >= 1) {
            /* A loop variable's type: from its initial value, or from a
             * primitive keyword annotation (`[x : float 7.1]`). */
            const Type **vt = (const Type **)arena_alloc(a, (n_inits + 1) * sizeof(Type *));
            for (uint32_t i = 0; i < n_inits; i++) {
                vt[i] = nl_types ? nl_types[i] : NULL;
                const Form *an = bind_anns[i];
                if (an && an->tag == F_TYPE_ANN && an->as.list.len == 1)
                    an = an->as.list.items[0];
                if (!vt[i] && an && (an->tag == F_KEYWORD || an->tag == F_SYM)) {
                    const char *kn = an->as.sym->name;
                    Type kt = TYPE_INT;
                    bool ok = true;
                    if      (strcmp(kn, "float") == 0 || strcmp(kn, "float64") == 0) kt = TYPE_FLOAT;
                    else if (strcmp(kn, "cstr") == 0) kt = TYPE_CSTR;
                    else if (strcmp(kn, "bool") == 0) kt = TYPE_BOOL;
                    else ok = false;
                    if (ok) vt[i] = nl_init_param_type(e, &kt);
                }
                /* Any other annotation -- `m : (Map int int)`, `p : Pos` --
                 * resolved quietly: the lambda resolves (and reports) it
                 * again.  A type variable of the enclosing function is not in
                 * scope here, so such a type stays open and keeps the int
                 * placeholder, as before. */
                if (!vt[i] && an && an->tag != F_KEYWORD &&
                    !(an->tag == F_SYM && an->as.sym->name[0] == ':')) {
                    diag_push_capture();
                    Type *rt = fn_type_from_form(e, an, NULL, NULL, 0);
                    uint32_t nerr = diag_pop_capture();
                    if (rt && nerr == 0) vt[i] = nl_init_param_type(e, rt);
                }
            }
            e->nl_ret_type = nl_peek_result(e, call->as.list.items[call->as.list.len - 1],
                                            loop_sym, bind_names, vt, n_inits, 0);
        }
    }
    bool nl_had_err = diag_had_error();
    Expr *out = elab_form(e, letrec_form);
    e->nl_param_types = NULL;
    e->nl_n_param_types = 0;
    e->nl_ret_type = NULL;
    if (nl_scope_on) {
        e->scope = nl_scope.parent;
        scope_free(&nl_scope);
    }
    /* A loop variable whose initial value's type is still open --
     * `[m (map-new)]`, (Map K V) -- cannot be typed from it and keeps the int
     * default; when the loop then fails, say what to write. */
    if ((!out || (!nl_had_err && diag_had_error())) && nl_open) {
        for (uint32_t i = 0; i < n_inits; i++) {
            if (!nl_open[i]) continue;
            Buf tb; buf_init(&tb);
            type_print(&tb, *nl_open[i]);
            Buf ex; buf_init(&ex);
            nl_example_type(&ex, tb.data ? tb.data : "", nl_open[i]);
            diag_emit(DIAG_HELP, bind_names[i]->span,
                      "loop variable '%s' is typed int: its initial value's type %s "
                      "is still open; annotate it with concrete element types, "
                      "e.g. `%s : %s` (a type variable there does not pin it)",
                      bind_names[i]->as.sym->name, tb.data ? tb.data : "?",
                      bind_names[i]->as.sym->name, ex.data ? ex.data : "?");
            buf_free(&ex);
            buf_free(&tb);
        }
    }
    if (!out) return out;
    if (n_pre == 0) {
        elab_owned_named_loop(e, out);
        return out;
    }

    /* Splice each pre-elaborated value into the call; one the call did not
     * keep where the walk can see it is bound by a `let` around the loop
     * instead, so the placeholder is never left unbound. */
    LetBinding *rest = NULL;
    uint32_t n_rest = 0;
    for (uint32_t k = 0; k < n_pre; k++) {
        if (nl_splice(&out, nl_tmp[k], nl_pre[k], 0)) continue;
        if (!rest) rest = (LetBinding *)arena_alloc(a, n_pre * sizeof(LetBinding));
        rest[n_rest].binding = nl_tmp[k];
        rest[n_rest].init    = nl_pre[k];
        n_rest++;
    }
    /* (with the values in the call: its fresh one may be freed after it) */
    elab_owned_named_loop(e, out);
    if (n_rest == 0) return out;
    Expr *wrap = expr_new(a, EX_LET, out->type, sp);
    wrap->as.let_.bindings = rest;
    wrap->as.let_.n        = n_rest;
    wrap->as.let_.body     = out;
    return wrap;
}

/* TY3: recognize a flow-narrowing guard in an `if` condition Form.
 *
 * Two supported shapes, both yielding (variable symbol, type-name symbol):
 *   (is? x T)              -- the dedicated type-test predicate
 *   (= (type-of x) "T")    -- type-of compared against a string literal
 *
 * On a match, *out_var receives x's Symbol and *out_type receives T's Symbol
 * (interned from the string literal in the type-of shape), and returns true.
 * Only direct, single-variable tests narrow; negation/conjunction do not (see
 * TY3.3).  Recognition is purely syntactic on the un-elaborated Form. */
static bool if_guard_narrowing(Elab *e, const Form *cond,
                               const Symbol **out_var, Form **out_type) {
    if (!cond || cond->tag != F_LIST || cond->as.list.len < 1) return false;
    Form *head = cond->as.list.items[0];
    if (head->tag != F_SYM) return false;

    /* Shape 1: (is? x T), where T is a bare name OR an APPLIED type form.
     *
     * The applied form used to be refused here (`tf->tag == F_SYM` only), so
     * `(if (is? x (Option float)) ...)` tested the tag and then narrowed
     * nothing -- the body still saw `x : any` and a method call on it was a
     * "cannot dispatch on an `any` receiver" diagnostic. The author had to
     * repeat the target in an explicit `(cast x (Option float))` that the
     * guard had already proved. `(is? x Circle)` narrowed on the same line,
     * so the two shapes behaved differently with nothing saying why.
     *
     * `is?` and `cast` have shared one target resolver since
     * any-narrowing-broken-for-parametric-receivers was fixed, so an applied
     * target already resolves for both; passing the FORM through rather than a
     * Symbol is all that was missing. */
    if (head->as.sym == e->sym_is_q && cond->as.list.len == 3) {
        Form *xf = cond->as.list.items[1];
        Form *tf = cond->as.list.items[2];
        if (xf->tag == F_SYM && (tf->tag == F_SYM || tf->tag == F_LIST)) {
            *out_var  = xf->as.sym;
            *out_type = tf;
            return true;
        }
        return false;
    }

    /* Shape 2: (= (type-of x) "T") */
    const Symbol *sym_eq = symtab_intern(e->st, strslice("=", 1));
    if (head->as.sym == sym_eq && cond->as.list.len == 3) {
        Form *lhs = cond->as.list.items[1];
        Form *rhs = cond->as.list.items[2];
        /* lhs must be (type-of x) with x a bare symbol */
        if (lhs->tag != F_LIST || lhs->as.list.len != 2) return false;
        Form *lhead = lhs->as.list.items[0];
        Form *xf    = lhs->as.list.items[1];
        if (lhead->tag != F_SYM || lhead->as.sym != e->sym_type_of) return false;
        if (xf->tag != F_SYM) return false;
        /* rhs must be a string literal naming the type */
        if (rhs->tag != F_STR) return false;
        *out_var  = xf->as.sym;
        /* Shape 2's target is a STRING naming the type; rebuild it as the
         * symbol form the cast expects, so both shapes hand back a Form. */
        *out_type = form_sym(e->arena, rhs->span,
                             symtab_intern(e->st, rhs->as.s));
        return true;
    }

    return false;
}

/* TY3: wrap a branch Form so the narrowed variable is rebound to the unboxed
 * value: <branch>  =>  (let [x (cast x T)] <branch>).  Reuses the TY2 checked
 * cast, so a use of x at type T inside the branch type-checks and the runtime
 * tag is verified.  Returns the original branch if any piece cannot be built. */
static Form *if_narrow_branch(Elab *e, Form *branch,
                              const Symbol *var, Form *type_form, Span sp) {
    Arena *a = e->arena;
    /* (cast x T) -- T spliced as a FORM, so an applied target like
     * `(Option float)` survives; it used to be re-synthesised from a Symbol,
     * which is why only a bare name could reach here. */
    Form *cast_items[3];
    cast_items[0] = form_sym(a, sp, e->sym_cast);
    cast_items[1] = form_sym(a, sp, var);
    cast_items[2] = type_form;
    Form *cast_f = form_list(a, sp, cast_items, 3);
    /* binding vector [x (cast x T)] */
    Form *bvec_items[2] = { form_sym(a, sp, var), cast_f };
    Form *bvec = form_vec(a, sp, bvec_items, 2);
    /* (let [x (cast x T)] branch) */
    Form *let_items[3] = { form_sym(a, sp, e->sym_let), bvec, branch };
    return form_list(a, sp, let_items, 3);
}

/* vec-get-typed-fat-closure-readback: is this expression a fat-closure value --
 * i.e. a directly-callable ^fat fn binding, or a boxed TY_FN closure value?
 * Such a value is representationally a void* fat box, so it unifies with a
 * :ptr<void> branch in an `if`.  A thin (unboxed) bare fn pointer is NOT a fat
 * box, so it is excluded to preserve the raw-pointer-vs-closure split. */
static bool expr_is_fat_closure_value(const Expr *x) {
    if (!x) return false;
    if (x->kind == EX_VAR && x->as.var.binding && x->as.var.binding->is_fat)
        return true;
    if (x->type.kind == TY_FN && x->type.as.fn.boxed)
        return true;
    return false;
}

/* fn-value-carrier-fat-seam-residuals (cell 2): is this expression a VAR of a
 * carrier (tur_poly_fn_t) fn param -- the by-value poly carrier, whose elab
 * type is spelled ptr<void>?  Peeks through ascriptions.  Used by the
 * if-branch unifier to admit carrier-vs-boxed-fn joins by inserting the
 * poly-to-fat conversion on this arm. */
static bool expr_is_poly_carrier_fn_var(const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    return x && x->kind == EX_VAR && x->as.var.binding &&
           x->as.var.binding->is_poly_fn && x->as.var.binding->is_param;
}

/* vec-of-bare-nullary-ctor: ground an `if` arm that names a local still open
 * in its constructor's parameters -- `x` of `(let [x (None)] ...)`, or of
 * `(vec-new)` -- to its sibling's grounded type (elab_ground_open_poly_local
 * does the binding and its initializer).  False when `arm` is no such local
 * or the sibling does not ground it. */
static bool if_ground_open_local_arm(Elab *e, Expr *arm, const Type *other) {
    if (!arm || arm->kind != EX_VAR || !arm->as.var.binding || !other) return false;
    Binding *vb = arm->as.var.binding;
    if (!type_eq(arm->type, vb->type)) return false;
    if (!elab_ground_open_poly_local(e, vb, other)) return false;
    arm->type = vb->type;
    return true;
}

/* Two carrier fn-parameter arms whose declared fn types differ. */
static bool if_carrier_arms_disagree(const Expr *a, const Expr *b) {
    if (!expr_is_poly_carrier_fn_var(a) || !expr_is_poly_carrier_fn_var(b))
        return false;
    while (a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
    while (b->kind == EX_ASCRIBE) b = b->as.ascribe_.inner;
    const Type *ta = a->as.var.binding->poly_type;
    const Type *tb = b->as.var.binding->poly_type;
    return ta && tb && ta->kind == TY_FN && tb->kind == TY_FN && !type_eq(*ta, *tb);
}

/* M2b: if-branch tyvar tolerance.
 *
 * The strict `type_eq` used for if-branch parity treats `(Option A)` (A bare
 * tyvar) and `(Option int)` as distinct.  After M2b polymorphized `(none)` /
 * `(some x)` over A, the natural pattern
 *
 *   (if cond (none) (some x))
 *
 * fails: then-branch is `(Option A)`, else-branch is `(Option int)`, and they
 * don't unify even though A := int trivially makes them agree.
 *
 * Walk both types structurally; whenever one side carries a bare TY_TYVAR
 * where the other side has a concrete kind, accept it.  When both sides
 * agree everywhere else, pick the more-concrete side as the if result
 * (so downstream callers see `Option int`, not `Option A`).  Returns false
 * if the types disagree in any non-tyvar position.
 *
 * Scope: only used inside if-branch comparison; the rest of the elaborator
 * keeps strict `type_eq` semantics.  Mirrors the spec-resolver pattern used
 * in elab_make_struct for unbound result tyvars. */
static bool type_eq_tyvar_tolerant(Type a, Type b, Type *out_concrete) {
    if (a.kind == TY_TYVAR && b.kind != TY_TYVAR) {
        if (out_concrete) *out_concrete = b;
        return true;
    }
    if (b.kind == TY_TYVAR && a.kind != TY_TYVAR) {
        if (out_concrete) *out_concrete = a;
        return true;
    }
    if (a.kind != b.kind) return false;
    if (a.kind == TY_APP) {
        if (!a.as.app.fn || !b.as.app.fn || !a.as.app.arg || !b.as.app.arg)
            return false;
        Type fn_concrete = *a.as.app.fn;
        Type arg_concrete = *a.as.app.arg;
        if (!type_eq_tyvar_tolerant(*a.as.app.fn, *b.as.app.fn, &fn_concrete))
            return false;
        if (!type_eq_tyvar_tolerant(*a.as.app.arg, *b.as.app.arg, &arg_concrete))
            return false;
        if (out_concrete) *out_concrete = a;  /* shape preserved, args refined */
        /* Rebuild a fresh TY_APP with the concrete sub-types woven in. */
        if (out_concrete) {
            Type out = a;
            /* Best-effort: drop the recovered args back through static buffers
             * the same way type_app does at elab time would be cleaner, but
             * for the if-result we just preserve `a`'s shape — the use site
             * only consults the result type's outermost kind for ABI
             * decisions, and the inner tyvar gets resolved per call site
             * downstream through ordinary spec resolution. */
            out.as.app.fn = a.as.app.fn;
            out.as.app.arg = a.as.app.arg;
            (void)fn_concrete;
            (void)arg_concrete;
            *out_concrete = out;
        }
        return true;
    }
    if (a.kind == TY_TYVAR) {
        /* Both sides are tyvars; accept (existing type_eq already does). */
        if (out_concrete) *out_concrete = a;
        return true;
    }
    return type_eq(a, b);
}

static bool if_branches_unify_via_tyvar(Type then_ty, Type else_ty, Type *out) {
    Type result = then_ty;
    /* fmap-over-underdetermined-constructor-is-a-defless-shell: a branch
     * whose constructor left a parameter OPEN is the carrier, as the bare ADT
     * it used to be typed as was.  Two such branches over one ADT --
     * `(if c (Ok 1.5) (Err 3))` -- join to that bare ADT, as they did.  An
     * open branch beside a concrete one was a mismatch against the bare ADT
     * and stays one: the tolerant walk below would read the open slot as a
     * wildcard and keep the carrier shape over a by-value peer. */
    if (type_has_open_slot(&then_ty) || type_has_open_slot(&else_ty)) {
        AdtDef *td = (then_ty.kind == TY_APP) ? type_adt_app_def(&then_ty)
                   : (then_ty.kind == TY_ADT) ? then_ty.as.adt_.def : NULL;
        AdtDef *ed = (else_ty.kind == TY_APP) ? type_adt_app_def(&else_ty)
                   : (else_ty.kind == TY_ADT) ? else_ty.as.adt_.def : NULL;
        bool then_open = then_ty.kind == TY_ADT || type_has_open_slot(&then_ty);
        bool else_open = else_ty.kind == TY_ADT || type_has_open_slot(&else_ty);
        if (td && td == ed && then_open && else_open) {
            if (out) *out = type_adt(td);
            return true;
        }
        return false;
    }
    if (!type_eq_tyvar_tolerant(then_ty, else_ty, &result)) return false;
    /* Prefer the side with no bare tyvars at the outermost position. */
    if (then_ty.kind == TY_TYVAR && else_ty.kind != TY_TYVAR) result = else_ty;
    else if (else_ty.kind == TY_TYVAR && then_ty.kind != TY_TYVAR) result = then_ty;
    else result = then_ty;
    if (out) *out = result;
    return true;
}

/* saffron-lang-plan D7: refuse a feature whose whole content is a static
 * guarantee, in a file whose default type is `any`.
 *
 * `feature` names it as the source spells it (`with-region`, `defgadt`,
 * `^linear`); `why` is the one clause that says what the guarantee rests on,
 * so the message is specific rather than a shared "not supported here".
 *
 * Returns true when it rejected, so a caller can bail on the same line.  False
 * outside a Saffron file, which is every existing call path -- a Turmeric
 * module in the same project keeps all of these.
 *
 * Deliberately NOT a surface scan of the form tree.  Each call site sits where
 * the compiler has already RESOLVED what it is looking at (a binding, a
 * special-form dispatch, a parsed parameter attribute), so a local named
 * `with-region` or a macro that expands to one is judged by what it elaborates
 * to, not by how it is spelled. */
bool saffron_reject_static_only(Elab *e, Span span, const char *feature,
                                const char *why) {
    (void)e;
    if (!lang_span_is_dynamic(span)) return false;
    diag_emit_with_code(DIAG_ERROR, span, TUR_E0312_SAFFRON_STATIC_ONLY,
                        "`%s` is not available in a `#lang saffron` file: %s",
                        feature, why);
    diag_emit(DIAG_NOTE, span,
              "the restriction is per file -- move this into a Turmeric module "
              "and call across the boundary; see `tur explain TUR-E0312`");
    return true;
}

/* saffron-lang-plan D4: wrap an `any`-typed expression in the truthiness
 * operator so it can feed a C-level `bool` slot.
 *
 * Only nil and `false` are falsy; everything else -- 0, "", an empty vector --
 * is truthy, which is why this is a runtime tag decision and not a comparison.
 * Lowered as a dynamic operator rather than a second node kind: it is exactly
 * what EX_DYN_OP is for.  The reserved name is not a builtin, so the
 * interpreter answers it before consulting the builtin table.
 *
 * Returns the expression unchanged when it is not an `any` in a Saffron file,
 * so callers can apply it unconditionally.
 *
 * SHARED, because there is more than one bool slot a Saffron `any` can reach:
 * an `if`/`when` condition, and a `#refine{...}` contract predicate, whose
 * `tur-contract-check` takes a `bool`.  The contract path had no wrap, so a
 * refinement over `any` emitted `tur_contract_check(<tur_tagged_t>, ...)` --
 * uncompilable C, on a path the interpreter ran correctly. */
Expr *elab_saffron_truthy(Elab *e, Expr *cond, Span site) {
    if (!cond || cond->type.kind != TY_ANY) return cond;
    /* saffron-dynamic-surface-pass M10: the FORM's span counts too -- a
     * macro-expanded condition (`(if (map-get m k) ...)`) carries the
     * stdlib's span, and was "if condition must be bool, got any" even in a
     * Saffron file. */
    if (!lang_span_is_dynamic(cond->span) && !lang_span_is_dynamic(site) &&
        !e->toplevel_dynamic) return cond;
    /* r7rs-lang-plan R2: a Scheme file decides by Scheme's rule -- only `#f`
     * is false -- and the two rules disagree on exactly one value, `nil`.
     * Same three-way test as the dynamic gate above, for the same
     * macro-expansion reason. */
    bool scheme = lang_span_is_scheme(cond->span) || lang_span_is_scheme(site) ||
                  e->toplevel_scheme;
    const char *opn = scheme ? SCHEME_TRUTHY_OP : SAFFRON_TRUTHY_OP;
    Expr **targs = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
    targs[0] = cond;
    Expr *t = expr_new(e->arena, EX_DYN_OP, TYPE_BOOL, cond->span);
    t->as.dyn_op_.op     = symtab_intern(e->st, strslice(opn, (uint32_t)strlen(opn)));
    t->as.dyn_op_.args   = targs;
    t->as.dyn_op_.n_args = 1;
    return elab_hoist_control_operands(e, t);
}

/* True when `f` is a call whose head names a return-only-dispatch typeclass
 * method with no shadowing binding (e.g. `(pure x)`, `(empty)`) -- a method
 * whose instance can only be selected from an expected result type.  Used by
 * elab_if to let a concrete sibling arm supply that type. */
static bool if_form_is_return_dispatch(Elab *e, const Form *f) {
    if (!f || f->tag != F_LIST || f->as.list.len < 1) return false;
    const Form *head = f->as.list.items[0];
    if (head->tag != F_SYM) return false;
    return elab_symbol_is_return_dispatch_method(e, head->as.sym);
}

Expr *elab_if(Elab *e, const Form *call) {
    if (call->as.list.len != 3 && call->as.list.len != 4) {
        diag_emit(DIAG_ERROR, call->span,
                  "if expects (if cond then) or (if cond then else); got %u argument(s)",
                  call->as.list.len - 1);
        return NULL;
    }

    /* TY3: flow-sensitive narrowing.  Detect a type-test guard on the raw
     * condition Form *before* elaborating it.  Two effects:
     *   1. The `(= (type-of x) "T")` shape is rewritten to `(is? x T)` so the
     *      condition elaborates to a tag comparison (plain `=` has no cstr
     *      overload).  The `(is? x T)` shape is already in that form.
     *   2. When x is `any`-typed, the then-branch is wrapped in
     *      (let [x (cast x T)] ...) so a use of x at type T type-checks
     *      without an explicit cast; the TY2 checked cast verifies the runtime
     *      tag on entry to the branch.
     * (TY3.3: only the direct then-branch on an `any` variable narrows; the
     * else-complement is left to a future phase -- the `any` complement is not
     * a single type, and union variables already narrow via `match`.) */
    Form *cond_form = call->as.list.items[1];
    Form *then_form = call->as.list.items[2];
    Form *else_form = (call->as.list.len == 4) ? call->as.list.items[3] : NULL;
    {
        const Symbol *gv = NULL; Form *gt = NULL;
        if (if_guard_narrowing(e, cond_form, &gv, &gt)) {
            /* Rewrite the condition to the canonical (is? x T) test form. */
            Form *is_items[3] = { form_sym(e->arena, call->span, e->sym_is_q),
                                  form_sym(e->arena, call->span, gv),
                                  gt };
            cond_form = form_list(e->arena, call->span, is_items, 3);
            Binding *vb = scope_lookup(e->scope, gv);
            if (vb && vb->type.kind == TY_ANY) {
                then_form = if_narrow_branch(e, then_form, gv, gt, call->span);
            }
        }
    }

    Expr *cond = elab_form(e, cond_form);
    if (!cond) return NULL;
    /* saffron-lang-plan S3/D4: truthiness.  A Saffron `if` accepts a dynamic
     * condition and decides it at runtime, where Turmeric requires a `bool`.
     *
     * The rule D4 settles: **`false` and `nil` are falsy; `0`, `""` and the
     * empty container are truthy.**  That is the Lisp/Clojure convention rather
     * than the C one, and it is the right default here for a specific reason --
     * Turmeric's `if` already demands a bool, so there is no legacy
     * int-truthiness to stay compatible with, and the C rule would silently
     * turn `(if (vec-len v) ...)` into a bug on an empty vector.
     *
     * Lowered as a dynamic operator rather than a second node kind: it is
     * exactly what EX_DYN_OP is for, a decision the value's own tag makes at
     * runtime.  The reserved name is not a builtin, so the interpreter answers
     * it before consulting the builtin table. */
    cond = elab_saffron_truthy(e, cond, call->span);
    /* r7rs-lang-plan R2: in a Scheme file a condition of any STATIC type is
     * legal, and its truth is known at compile time -- only `#f` is false, so
     * a statically-int (or -string, or -Cons) condition is always true, and a
     * statically-nil one never is.  Saffron's local inference keeps a literal
     * concrete (D3), which is why `(let ((x 5)) (if x ...))` reaches here with
     * an int; the condition still runs, for its effects. */
    if (!type_eq(cond->type, TYPE_BOOL) &&
        (lang_span_is_scheme(cond->span) || lang_span_is_scheme(call->span) ||
         e->toplevel_scheme)) {
        Expr *lit = expr_new(e->arena, EX_BOOL_LIT, TYPE_BOOL, cond->span);
        lit->as.b = (cond->type.kind != TY_NIL);
        Expr **seq = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
        seq[0] = cond;
        seq[1] = lit;
        Expr *d = expr_new(e->arena, EX_DO, TYPE_BOOL, cond->span);
        d->as.do_.items = seq;
        d->as.do_.n = 2;
        d->as.do_.tail_drop_hoist = false;
        cond = d;
    }
    if (!type_eq(cond->type, TYPE_BOOL)) {
        diag_emit(DIAG_ERROR, cond->span,
                  "if condition must be bool, got %s", type_name(cond->type));
        return NULL;
    }

    /* return-directed-methods-pure-empty-inference (fix direction #2): with no
     * outer expected type and exactly one branch a return-directed method call
     * (its typeclass instance is selectable only from an expected result type,
     * e.g. `(pure x)` / `(empty)`), probe the concrete sibling branch to
     * discover the join type and thread it as the expected type for both arms.
     * Without this `(if c (pure 1) known-opt)` cannot ground `pure` even though
     * the sibling arm pins the container.  The probe runs under a diag capture
     * frame with move/linear state snapshot+restore, so a failed or
     * side-effecting probe leaves no trace. */
    Type *saved_if_expected = e->expected_type;
    Type sibling_ty = TYPE_UNKNOWN;
    bool have_sibling_ty = false;
    if (!e->expected_type && else_form) {
        bool then_rd = if_form_is_return_dispatch(e, then_form);
        bool else_rd = if_form_is_return_dispatch(e, else_form);
        Form *probe = NULL;
        if (then_rd && !else_rd)      probe = else_form;
        else if (else_rd && !then_rd) probe = then_form;
        if (probe) {
            Binding **pmb = NULL; bool *pbs = NULL;
            uint32_t pnmb = move_state_snapshot_bindings(e->scope, &pmb, &pbs);
            Binding **plb = NULL; bool *plbf = NULL;
            uint32_t pnl = linear_state_snapshot_bindings(e->scope, &plb, &plbf);
            diag_push_capture();
            Expr *pe = elab_form(e, probe);
            uint32_t perr = diag_pop_capture();
            move_state_restore(pmb, pbs, pnmb);
            linear_state_restore(plb, plbf, pnl);
            free(pmb); free(pbs); free(plb); free(plbf);
            if (pe && perr == 0 && pe->type.kind != TY_UNKNOWN &&
                pe->type.kind != TY_NEVER && pe->type.kind != TY_NIL) {
                sibling_ty = pe->type;
                have_sibling_ty = true;
            }
        }
    }

    Binding **move_bindings = NULL;
    bool *before_states = NULL;
    uint32_t n_move_bindings = move_state_snapshot_bindings(e->scope, &move_bindings, &before_states);
    /* The ST1 usage counts of the same bindings, rewound and merged with the
     * move state, plus the scope-exit drops the join hands to an arm
     * (affine-drop-handle-consumed-in-one-branch-double-frees). */
    UsageState *usage_before = usage_state_capture_current(move_bindings, n_move_bindings);
    UsageState *usage_then = NULL;
    Binding **drop_in_then = NULL, **drop_in_else = NULL;
    uint32_t n_drop_in_then = 0, n_drop_in_else = 0;

    /* LT1: Snapshot linear consumption state before branches. */
    Binding **lin_bindings = NULL;
    bool *lin_before = NULL;
    uint32_t n_lin = 0;
    n_lin = linear_state_snapshot_bindings(e->scope, &lin_bindings, &lin_before);

    if (have_sibling_ty) e->expected_type = &sibling_ty;
    Expr *then_ = elab_form(e, then_form);
    if (have_sibling_ty) e->expected_type = saved_if_expected;
    if (!then_) {
        free(move_bindings);
        free(before_states);
        free(usage_before);
        free(lin_bindings);
        free(lin_before);
        return NULL;
    }
    bool *then_states = move_state_capture_current(move_bindings, n_move_bindings);
    usage_then = usage_state_capture_current(move_bindings, n_move_bindings);
    /* do-ending-in-return-is-not-seen-as-leaving: a branch leaves when its
     * tail does, not only when its top node is the `return`. */
    bool then_diverges = elab_tail_leaves(then_);

    /* LT1: Capture linear consumption state after then-branch. */
    bool *lin_then = NULL;
    if (n_lin > 0) {
        lin_then = linear_state_capture_current(lin_bindings, n_lin);
    }

    /* Rewind to pre-branch move-state before elaborating else branch. */
    move_state_restore(move_bindings, before_states, n_move_bindings);
    usage_state_restore(move_bindings, usage_before, n_move_bindings);

    /* LT1: Rewind linear consumption state before elaborating else branch. */
    if (n_lin > 0) {
        linear_state_restore(lin_bindings, lin_before, n_lin);
    }

    Expr *else_ = NULL;
    Type result_t = TYPE_NIL;
    if (call->as.list.len == 4) {
        if (have_sibling_ty) e->expected_type = &sibling_ty;
        else_ = elab_form(e, else_form);
        if (have_sibling_ty) e->expected_type = saved_if_expected;
        if (!else_) {
            move_state_restore(move_bindings, before_states, n_move_bindings);
            free(then_states);
            free(usage_then);
            free(usage_before);
            free(move_bindings);
            free(before_states);
            free(lin_then);
            free(lin_bindings);
            free(lin_before);
            return NULL;
        }
        /* ilp32-tvar-float-payload-truncated: an arm that is a TVar word
         * (type_tvar_word) joined with an arm of another type is the
         * `ptr<void>` the read used to be typed, so the join is what it was.
         * Two word arms stay a word. */
        if (type_is_tvar_word(&then_->type) != type_is_tvar_word(&else_->type) &&
            then_->type.kind != TY_NEVER && else_->type.kind != TY_NEVER) {
            then_ = elab_tvar_word_to_slot(e, then_, TY_PTR_VOID);
            else_ = elab_tvar_word_to_slot(e, else_, TY_PTR_VOID);
        }
        bool *else_states = move_state_capture_current(move_bindings, n_move_bindings);
        UsageState *usage_else = usage_state_capture_current(move_bindings, n_move_bindings);
        bool else_diverges = elab_tail_leaves(else_);
        drop_in_then = (Binding **)calloc(n_move_bindings ? n_move_bindings : 1, sizeof(Binding *));
        drop_in_else = (Binding **)calloc(n_move_bindings ? n_move_bindings : 1, sizeof(Binding *));
        if (!drop_in_then || !drop_in_else) { fprintf(stderr, "tur: oom\n"); abort(); }

        /* A move is guaranteed after if/else only if it was present before,
         * or both branches moved the binding.  A diverging branch cannot
         * reach the code after the `if`, so it does not vote: the state there
         * is the other branch's.  (It used to vote, so a value moved on the
         * only path that continues read as unmoved and was dropped again.)
         *
         * A local that owes a scope-exit drop and was handed on by exactly
         * one branch is released by the other, and reads as moved from here
         * on -- see elab_branch_with_scope_drop. */
        for (uint32_t i = 0; i < n_move_bindings; i++) {
            Binding *mb = move_bindings[i];
            bool tm = then_states[i], em = else_states[i];
            UsageState tu = usage_then[i], eu = usage_else[i];
            bool tc = elab_path_consumed(mb, before_states[i], tm, usage_before[i], tu);
            bool ec = elab_path_consumed(mb, before_states[i], em, usage_before[i], eu);
            bool owes = mb->scope_drop_inst && !before_states[i];
            bool pp = usage_state_is_per_path(mb);
            if (then_diverges && !else_diverges) {
                mb->is_moved = em;
                if (pp) mb->usage_state = eu;
                /* The leaving branch still owns what the other handed on. */
                if (owes && ec && !tc) {
                    drop_in_then[n_drop_in_then++] = mb;
                    mb->is_moved = true;
                }
                continue;
            }
            if (else_diverges && !then_diverges) {
                mb->is_moved = tm;
                if (pp) mb->usage_state = tu;
                if (owes && tc && !ec) {
                    drop_in_else[n_drop_in_else++] = mb;
                    mb->is_moved = true;
                }
                continue;
            }
            mb->is_moved = before_states[i] || (tm && em);
            elab_owned_join_moved(mb, before_states[i], tm || em);
            if (pp) mb->usage_state = tu > eu ? tu : eu;
            if (then_diverges || !owes || tc == ec) continue;
            if (tc) drop_in_else[n_drop_in_else++] = mb;
            else    drop_in_then[n_drop_in_then++] = mb;
            mb->is_moved = true;
        }
        free(else_states);
        free(usage_else);

        /* A branch that diverges — its top-level expression is a return,
         * throw, panic, panic-with, or has `!` (TYPE_NEVER) type — is
         * compatible with any other branch.  The if's result type is then
         * the non-diverging branch's type.  This lets `(? expr)` lower to
         * `(if cond (return ...) ok-val)` even when the two branch types
         * differ. */
        bool then_div = then_diverges;
        bool else_div = else_diverges;

        /* LT1: Capture linear state after else, check for branch mismatch, merge. */
        if (n_lin > 0) {
            bool *lin_else = linear_state_capture_current(lin_bindings, n_lin);
            bool lin_ok = true;
            for (uint32_t i = 0; i < n_lin; i++) {
                if (lin_before[i]) continue; /* already consumed before if; fine */
                /* Skip mismatch check for diverging branches. */
                if (!then_div && !else_div && lin_then[i] != lin_else[i]) {
                    diag_emit_with_code(DIAG_ERROR, call->span,
                                        TUR_E0104_LINEAR_BRANCH_MISMATCH,
                                        "linear value '%s' consumed in one branch but not the other"
                                        " -- consume it in both branches or neither",
                                        lin_bindings[i]->name->name);
                    lin_ok = false;
                }
                /* Merge: use surviving branch's consumed state. */
                bool merged;
                if (then_div && else_div) {
                    merged = false; /* both diverge; treat as unconsumed */
                } else if (then_div) {
                    merged = lin_else[i];
                } else if (else_div) {
                    merged = lin_then[i];
                } else {
                    merged = lin_then[i] && lin_else[i];
                }
                lin_bindings[i]->is_linear_consumed = merged;
            }
            free(lin_else);
            if (!lin_ok) {
                free(drop_in_then);
                free(drop_in_else);
                free(usage_then);
                free(usage_before);
                free(then_states);
                free(move_bindings);
                free(before_states);
                free(lin_then);
                free(lin_bindings);
                free(lin_before);
                return NULL;
            }
        }

        if (then_div && else_div) {
            result_t = then_->type;  /* both diverge; pick either */
        } else if ((then_div || else_div) &&
                   elab_fn_join_to_fat(e, (Expr **const[]){ &then_, &else_ }, 2,
                                       &result_t)) {
            /* fn-value-through-if-or-match-loses-its-representation: the one
             * arm that yields a value is a carrier fn parameter, which is not
             * a binding once it is the `if`'s value -- it was boxed. */
        } else if (then_div) {
            result_t = else_->type;
        } else if (else_div) {
            result_t = then_->type;
        } else if (then_->type.kind == TY_ANY || else_->type.kind == TY_ANY ||
                   (e->expected_type && e->expected_type->kind == TY_ANY &&
                    !type_eq(then_->type, else_->type))) {
            /* TY2.2: branch widening to `any`.  When one branch is `any`, box
             * the other (a narrower subtype) so both arms share the tagged
             * representation and the if yields `any`.
             *
             * any-coercion-not-driven-by-expected-type: an `any` EXPECTATION
             * does the same.  Only a branch already carrying `any` used to
             * trigger this, so `(defn f [b] : any (if b (Some 7.1) 42))` fell
             * through to the mismatch diagnostic below -- reported as a type
             * error when both arms would widen to the very type the signature
             * declares.  The union guide describes widening as happening at "an
             * `if` branch facing an `any` sibling", and that clause was doing
             * all the work; the declared return is just as good a target.
             *
             * Gated on the arms actually DISAGREEING: when they already share a
             * type there is nothing to reconcile here, and the return-position
             * widen boxes the result once at the tail rather than once per arm
             * -- so this stays inert for programs that were already fine. */
            then_ = elab_coerce_to_any(e, then_);
            else_ = elab_coerce_to_any(e, else_);
            result_t = then_->type;
        } else if (elab_fn_join_to_fat(e, (Expr **const[]){ &then_, &else_ }, 2,
                                       &result_t)) {
            /* fn-value-through-if-or-match-loses-its-representation: the arms
             * are function values of one signature in different
             * representations -- a carrier parameter beside a defn, two
             * carriers, a `^fat` parameter beside anything.  Each arm was
             * converted to the fat box and the `if` is typed `boxed`, so a
             * call, a let, an argument and a field all read one layout. */
        } else if (!type_eq(then_->type, else_->type) &&
                   ((then_->type.kind == TY_PTR_VOID &&
                     expr_is_poly_carrier_fn_var(then_) &&
                     else_->type.kind == TY_FN && else_->kind != EX_VAR &&
                     (else_->type.as.fn.boxed ||
                      fn_param_type_is_fat_normalized(&else_->type))) ||
                    (else_->type.kind == TY_PTR_VOID &&
                     expr_is_poly_carrier_fn_var(else_) &&
                     then_->type.kind == TY_FN && then_->kind != EX_VAR &&
                     (then_->type.as.fn.boxed ||
                      fn_param_type_is_fat_normalized(&then_->type))))) {
            /* fn-value-carrier-fat-seam-residuals (cell 2): one arm is a
             * CARRIER fn param (a by-value tur_poly_fn_t, spelled ptr<void>),
             * the other a fat-normalized fn result of the same family --
             * e.g. `(if (= n 0) v (f3 (- n 1) v))` where the recursion's
             * result is the stage-2 boxed fn type.  The values are
             * convertible (the poly-to-fat bridge exists); a reject here is
             * the unifier not knowing that.  Insert the conversion on the
             * carrier arm AT THE JOIN -- context-independent, so the fix
             * holds whether or not this if sits in a tail the stage-2
             * normalizer would visit -- and adopt the fn type for the if.
             * Scoped to a carrier-param VAR arm against a boxed or
             * fat-normalizable (concrete, effect-free) fn type; tyvar and
             * effect-row'd signatures keep their conventions and still
             * mismatch loudly. */
            bool carrier_is_then = then_->type.kind == TY_PTR_VOID;
            Expr **carm = carrier_is_then ? &then_ : &else_;
            Type ft = carrier_is_then ? else_->type : then_->type;
            ft.as.fn.boxed = true;
            Type *sink = (Type *)arena_alloc(e->arena, sizeof(Type));
            *sink = ft;
            Expr *conv = expr_new(e->arena, EX_POLY_TO_FAT, TYPE_PTR_VOID,
                                  (*carm)->span);
            conv->as.poly_to_fat_.inner = *carm;
            conv->as.poly_to_fat_.sink_fn_type = sink;
            *carm = conv;
            result_t = ft;
        } else if ((expr_is_fat_closure_value(then_) && else_->type.kind == TY_PTR_VOID) ||
                   (expr_is_fat_closure_value(else_) && then_->type.kind == TY_PTR_VOID)) {
            /* vec-get-typed-fat-closure-readback: a fat-closure value (a directly
             * callable ^fat fn binding, representationally a void* box) and a
             * :ptr<void> are the same representation.  This is the natural shape
             * of an SF-fold base case: `(if done sig (loop ... (apply ...)))`
             * where `sig` is a ^fat parameter (TY_FN) and the recursive arm
             * returns the threaded :ptr<void> fat box.  Widen both arms to
             * :ptr<void> so the if elaborates instead of reporting a spurious
             * "then=(fn ...) else=ptr<void>" mismatch; the caller re-types the
             * result with `^fat` (or `::`) to call it again.  Calling a raw
             * :ptr<void> directly stays an error (CRU B-4). */
            result_t = TYPE_PTR_VOID;
        } else if (then_->type.kind == TY_FN && else_->type.kind == TY_FN &&
                   then_->type.as.fn.boxed != else_->type.as.fn.boxed &&
                   type_eq(then_->type, else_->type)) {
            /* if-joins-closure-and-thin-fn: one arm a capturing closure (a fat
             * `{ thunk, env }` box), the other a thin code pointer (a
             * non-capturing lambda, a defn by name).  Same function type, two
             * representations, and the join's C slot holds either -- so the
             * thin one, called through the fat protocol, read its code as an
             * env and crashed (`((if c (lambda () c) (lambda () 0)))` in
             * `#lang r7rs`, SRFI 48's format with a port).  Box the thin arm
             * (elab_fn_value_to_fat, a static box) and adopt the fat type. */
            then_ = elab_fn_value_to_fat(e, then_);
            else_ = elab_fn_value_to_fat(e, else_);
            result_t = then_->type.as.fn.boxed ? then_->type : else_->type;
        } else if (!type_eq(then_->type, else_->type) &&
                   (elab_retype_nullary_ctor_arm(then_, else_->type) ||
                    elab_retype_nullary_ctor_arm(else_, then_->type))) {
            /* none-arm-not-grounded-by-sibling-some-arm: `(if c (None) (Some
             * x))` -- a nullary constructor, typed as the bare ADT for want
             * of an argument, beside an application of the same ADT.  It was
             * "if branches have mismatched types: then=Option else=(Option
             * T)".  The constructor takes its sibling's type, the one an
             * expected type would have pinned; any other bare-typed branch
             * still mismatches. */
            result_t = then_->type;
        } else if (!type_eq(then_->type, else_->type) &&
                   (if_ground_open_local_arm(e, then_, &else_->type) ||
                    if_ground_open_local_arm(e, else_, &then_->type))) {
            /* vec-of-bare-nullary-ctor: `(let [x (None)] (if c x (Some 3)))`
             * -- an arm naming a local still open in its constructor's
             * parameters beside a grounded sibling.  The local, its
             * initializer and the arm take the sibling's type, as the same
             * local passed to a parameter of that type does. */
            result_t = then_->type;
        } else if (!type_eq(then_->type, else_->type) &&
                   (lang_span_is_dynamic(call->span) || e->toplevel_dynamic) &&
                   !if_branches_unify_via_tyvar(then_->type, else_->type, &result_t)) {
            /* saffron-dynamic-surface-pass (low): in a Saffron file an `if`
             * whose arms disagree JOINS TO `any` -- `(defn pick [c] (if c 1
             * "one"))` is the ordinary dynamic-language shape, and it was a
             * static "then=int else=cstr" because the widen above fires only
             * when an arm or the expectation already IS `any`; an unannotated
             * Saffron defn pins its return to `any` after the body is
             * elaborated, so the expectation was not there to see.  Placed
             * after every other reconciliation (the fn-carrier seams, the
             * tyvar unify) so those keep their typed answers, and keyed on
             * the dialect the same way the truthiness rule is (the form's own
             * span, or the top-level form's dialect when a macro hides it).
             * Typed Turmeric keeps the diagnostic below. */
            then_ = elab_coerce_to_any(e, then_);
            else_ = elab_coerce_to_any(e, else_);
            result_t = then_->type;
        } else if ((!type_eq(then_->type, else_->type)
                    && !if_branches_unify_via_tyvar(then_->type, else_->type, &result_t))
                   /* fn-value-through-if-or-match-loses-its-representation: two
                    * carrier fn parameters are both `ptr<void>`, so `type_eq`
                    * held for `f : (fn [int] int)` beside `g : (fn [float]
                    * float)` and the join was refused later as "not callable".
                    * Their declared types are what disagree. */
                   || if_carrier_arms_disagree(then_, else_)
                   /* declared-tyvars-are-not-rigid: `(if c a b)` with `a : A`
                    * and `b : B`, or `(if c a 1)`, joined -- two variables are
                    * `type_eq` by kind and the tolerant walk reads a variable
                    * as a wildcard.  The enclosing signature's variables match
                    * only themselves; `#{Unsafe}` keeps the carrier bridge. */
                   || (!(lang_span_is_dynamic(call->span) || e->toplevel_dynamic) &&
                       rigid_tyvar_conflict(e->sig_tyvars, e->n_sig_tyvars,
                                            then_->type, else_->type,
                                            e->unsafe_depth > 0))) {
            free(drop_in_then);
            free(drop_in_else);
            free(usage_then);
            free(usage_before);
            free(then_states);
            free(move_bindings);
            free(before_states);
            free(lin_then);
            free(lin_bindings);
            free(lin_before);
            /* type_name() heap-allocates (strdup) for composite kinds (fn,
             * handler, union, ...) and no one frees it -- a LeakSanitizer-visible
             * leak on every if-branch mismatch involving a function type. Print
             * into owned buffers we free here, matching the leak-clean pattern in
             * elab_call.c's arg-mismatch diagnostic. */
            /* fn-value-through-if-or-match-loses-its-representation: a carrier
             * fn parameter's type reads `ptr<void>`; name the function type it
             * was declared with, which is what the user wrote and compares. */
            const Expr *tcv = then_, *ecv = else_;
            while (tcv && tcv->kind == EX_ASCRIBE) tcv = tcv->as.ascribe_.inner;
            while (ecv && ecv->kind == EX_ASCRIBE) ecv = ecv->as.ascribe_.inner;
            const Type *tpt = (expr_is_poly_carrier_fn_var(then_) &&
                               tcv->as.var.binding->poly_type)
                                  ? tcv->as.var.binding->poly_type : &then_->type;
            const Type *ept = (expr_is_poly_carrier_fn_var(else_) &&
                               ecv->as.var.binding->poly_type)
                                  ? ecv->as.var.binding->poly_type : &else_->type;
            Buf then_buf; buf_init(&then_buf);
            type_print(&then_buf, *tpt);
            buf_putc(&then_buf, '\0');
            Buf else_buf; buf_init(&else_buf);
            type_print(&else_buf, *ept);
            buf_putc(&else_buf, '\0');
            diag_emit(DIAG_ERROR, call->span,
                      "if branches have mismatched types: then=%s else=%s",
                      then_buf.data, else_buf.data);
            buf_free(&then_buf);
            buf_free(&else_buf);
            return NULL;
        } else {
            result_t = then_->type;
            /* if-arm-typed-from-unresolved-first-arm: `(if c (none) (some
             * i))` -- the arms are `type_eq` only because the then arm's open
             * `A` reads as a wildcard; take the type it grounds to against
             * the else arm, as `match` does (elab_ground_arm_join). */
            {
                Type gj;
                if (elab_ground_arm_join(e, then_->type, else_->type, &gj))
                    result_t = gj;
            }
            /* UT2 (U3): phi downgrade at an if/match join.  The join of two
             * arms that agree on type but disagree on uniqueness is *shared*:
             * unique ∧ unique → unique, but unique ∧ shared → shared (a safe
             * weakening -- the result may be aliased through the shared arm, so
             * it cannot be treated as uniquely owned).  Adopt the non-unique
             * arm's copy_kind so a downstream let does not infer uniqueness
             * (UT2).  The user can re-annotate `^unique` to force the stricter
             * discipline. */
            {
                bool then_uniq = ty_is_unique(then_->type);
                bool else_uniq = ty_is_unique(else_->type);
                if (then_uniq && !else_uniq)
                    result_t.copy_kind = else_->type.copy_kind;
                else if (!then_uniq && else_uniq)
                    result_t.copy_kind = then_->type.copy_kind;
            }
        }
    } else {
        /* Without else, then-branch moves are not guaranteed after the if. */
        move_state_restore(move_bindings, before_states, n_move_bindings);
        for (uint32_t i = 0; !then_diverges && i < n_move_bindings; i++)
            elab_owned_join_moved(move_bindings[i], before_states[i], then_states[i]);
        /* ...which leaves a local the then-branch handed on with no single
         * answer at scope exit either.  The missing else is the path that
         * still owns it, so it is given one that releases it. */
        if (!then_diverges) {
            for (uint32_t i = 0; i < n_move_bindings; i++) {
                Binding *mb = move_bindings[i];
                if (before_states[i] || !mb->scope_drop_inst) continue;
                if (!elab_path_consumed(mb, before_states[i], then_states[i],
                                        usage_before[i], usage_then[i]))
                    continue;
                if (!else_) else_ = e_nil(e, call->span);
                else_ = elab_branch_with_scope_drop(e, else_, mb, call->span);
                mb->is_moved = true;
            }
        }
        /* LT1: the missing else is a path that consumes nothing, so a
         * then-branch that carries on must consume nothing either -- the same
         * agreement the two-armed form is held to.  Restoring the pre-if
         * state alone answered "is it certainly consumed" and left "who
         * releases it" open: a `ref<T>` the branch handed on was still
         * dropped at scope exit (a double free), and a ^linear value could
         * be consumed again after the `if`
         * (docs/archive/ref-moved-in-if-without-else-double-frees.md).  A
         * then-branch that leaves does not reach the join, so it may consume
         * what it likes -- including one that does something first and then
         * returns, which `then_diverges` (the top node only) does not see. */
        if (n_lin > 0) {
            bool lin_ok = true;
            bool then_leaves = then_diverges;
            for (uint32_t i = 0; !then_leaves && i < n_lin; i++) {
                if (lin_before[i] || !lin_then[i]) continue;
                diag_emit_with_code(DIAG_ERROR, call->span,
                                    TUR_E0104_LINEAR_BRANCH_MISMATCH,
                                    "linear value '%s' consumed in an `if` / `when` with"
                                    " no else branch -- consume it in an else branch"
                                    " too, or in neither",
                                    lin_bindings[i]->name->name);
                lin_ok = false;
            }
            linear_state_restore(lin_bindings, lin_before, n_lin);
            if (!lin_ok) {
                free(drop_in_then);
                free(drop_in_else);
                free(usage_then);
                free(usage_before);
                free(then_states);
                free(move_bindings);
                free(before_states);
                free(lin_then);
                free(lin_bindings);
                free(lin_before);
                return NULL;
            }
        }
    }

    for (uint32_t i = 0; i < n_drop_in_then; i++)
        then_ = elab_branch_with_scope_drop(e, then_, drop_in_then[i], call->span);
    for (uint32_t i = 0; i < n_drop_in_else; i++)
        else_ = elab_branch_with_scope_drop(e, else_, drop_in_else[i], call->span);
    free(drop_in_then);
    free(drop_in_else);
    free(then_states);
    free(usage_then);
    free(usage_before);
    free(move_bindings);
    free(before_states);
    free(lin_then);
    free(lin_bindings);
    free(lin_before);

    /* If no else, the if is a statement-style branch with type nil
     * (matches Clojure's behavior of returning nil for a missing else). */
    Expr *out = expr_new(e->arena, EX_IF, result_t, call->span);
    out->as.if_.cond = cond;
    out->as.if_.then_ = then_;
    out->as.if_.else_or_null = else_;
    return out;
}

/* Phase 6: Threading macro ->  */
/* (-> x (f a) (g b)) expands to (g (f x a) b) */
Expr *elab_thread(Elab *e, const Form *call) {
    if (call->as.list.len < 2) {
        diag_emit(DIAG_ERROR, call->span,
                  "-> requires at least one argument");
        return NULL;
    }
    
    /* Start with the initial value as a Form */
    Form *current = call->as.list.items[1];
    
    /* Process remaining forms */
    for (uint32_t i = 2; i < call->as.list.len; i++) {
        Form *form = call->as.list.items[i];
        if (form->tag == F_SYM) {
            /* (-> x f) -> (f x) */
            current = form_list(e->arena, call->span,
                (Form *[]){form, current}, 2);
        } else if (form->tag == F_LIST) {
            /* (-> x (f a b)) -> (f x a b) */
            /* Prepend current to the list arguments */
            uint32_t n = form->as.list.len;
            Form **new_items = (Form **)arena_alloc(e->arena, (n + 1) * sizeof(Form *));
            new_items[0] = form->as.list.items[0]; /* function name */
            new_items[1] = current; /* insert current as first arg */
            for (uint32_t j = 1; j < n; j++) {
                new_items[j + 1] = form->as.list.items[j];
            }
            current = form_list(e->arena, call->span, new_items, n + 1);
        } else {
            diag_emit(DIAG_ERROR, form->span,
                      "-> expected symbol or list, got %s",
                      form->tag == F_VEC ? "vector" : "other");
            return NULL;
        }
    }
    
    /* Elaborate the final form */
    return elab_form(e, current);
}

/* Phase 6: Threading macro ->>  */
/* (->> x (f a) (g b)) expands to (g b (f x a)) - value as last arg */
Expr *elab_thread_last(Elab *e, const Form *call) {
    if (call->as.list.len < 2) {
        diag_emit(DIAG_ERROR, call->span,
                  "->> requires at least one argument");
        return NULL;
    }
    
    /* Start with the initial value as a Form */
    Form *current = call->as.list.items[1];
    
    /* Process remaining forms */
    for (uint32_t i = 2; i < call->as.list.len; i++) {
        Form *form = call->as.list.items[i];
        if (form->tag == F_SYM) {
            /* (->> x f) -> (f x) - same as -> for single arg */
            current = form_list(e->arena, call->span,
                (Form *[]){form, current}, 2);
        } else if (form->tag == F_LIST) {
            /* (->> x (f a b)) -> (f a b x) - append current as last arg */
            uint32_t n = form->as.list.len;
            Form **new_items = (Form **)arena_alloc(e->arena, (n + 1) * sizeof(Form *));
            for (uint32_t j = 0; j < n; j++) {
                new_items[j] = form->as.list.items[j];
            }
            new_items[n] = current; /* append current as last arg */
            current = form_list(e->arena, call->span, new_items, n + 1);
        } else {
            diag_emit(DIAG_ERROR, form->span,
                      "->> expected symbol or list, got %s",
                      form->tag == F_VEC ? "vector" : "other");
            return NULL;
        }
    }
    
    /* Elaborate the final form */
    return elab_form(e, current);
}

/* Phase DS3: (set! (.field s) v) - struct field write.
 *
 * Accepts two receiver shapes:
 *   - TY_STRUCT (direct struct value): the receiver binding must be `^mut`.
 *   - TY_RC where struct_def is set (rc<Struct>): no `^mut` required
 *     (interior mutability through the rc wrapper).
 *
 * For rc-typed fields, the prior value's strong count is decremented before
 * the new pointer is stored (the new value already carries its own +1).
 * For move-only non-rc values the source binding is marked moved. */
static Expr *elab_set_field(Elab *e, const Form *call, Form *target) {
    /* target shape: (.field receiver-form) */
    Form *head_form = target->as.list.items[0];
    const char *fname = head_form->as.sym->name + 1; /* skip leading '.' */

    Expr *receiver = elab_form(e, target->as.list.items[1]);
    if (!receiver) return NULL;

    /* Resolve the receiver's record ADT -- directly or through the rc wrapper.
     * CONV-S1 seam 4 / structdef-retirement DS-C: a defstruct receiver is a
     * single-variant record ADT, never a StructDef. */
    const AdtDef *adt = NULL;
    const CtorDef *adt_ctor = NULL;
    bool receiver_is_rc = false;
    /* end-to-end-monomorphization: a :heap receiver is a typed pointer to a
     * shared heap header -- mutation through it is interior (like rc), so no
     * `^mut` on the local binding is required, and the field write derefs. */
    /* borrow-deref-field-write-lost: `(set! (.f a) v)` on `a : &mut T` writes
     * through the borrow, as `(set! (.f @a) v)` does; a write through a `&T`
     * -- named or `@`-read, at any depth of `.field` -- is refused (it used to
     * land in a copy and vanish on the compiled path). */
    if ((receiver->type.kind == TY_REF_MUT || receiver->type.kind == TY_REF_IMMUT) &&
        receiver->type.as.ref_borrow.target_full) {
        Expr *d = expr_new(e->arena, EX_DEREF, *receiver->type.as.ref_borrow.target_full,
                           receiver->span);
        d->as.deref_.expr = receiver;
        receiver = d;
    }
    {
        const Expr *w = receiver;
        while (w && (w->kind == EX_ASCRIBE || w->kind == EX_GET_FIELD))
            w = w->kind == EX_ASCRIBE ? w->as.ascribe_.inner : w->as.get_field_.struct_expr;
        if (w && w->kind == EX_DEREF && w->as.deref_.expr &&
            w->as.deref_.expr->type.kind == TY_REF_IMMUT) {
            diag_emit(DIAG_ERROR, target->span,
                      "set! (.%s ...): cannot write through an immutable borrow `%s` "
                      "-- take it as `&mut`",
                      fname, type_name(w->as.deref_.expr->type));
            return NULL;
        }
    }
    bool receiver_is_heap = type_is_heap_struct(receiver->type) ||
                            type_is_heap_adt(receiver->type);
    Type rt = receiver->type;
    /* structdef-retirement DS-C: the TY_STRUCT receiver arm, the TY_APP
     * struct_defs scan, and the rc<Struct> (rc.struct_def) arm are all dead --
     * a struct receiver is a record ADT (or an ADT app / rc<ADT>) now.  `def`
     * (StructDef*) stays NULL; every receiver resolves through `adt`. */
    if (rt.kind == TY_ADT && rt.as.adt_.def) {
        adt = rt.as.adt_.def;
    } else if (rt.kind == TY_APP) {
        /* CONV-S1 seam 4: a lowered parametric record struct is a record ADT app
         * (`(Box int)`); resolve its base AdtDef. */
        const Type *adt_base = &rt;
        while (adt_base && adt_base->kind == TY_APP && adt_base->as.app.fn)
            adt_base = adt_base->as.app.fn;
        if (adt_base && adt_base->kind == TY_ADT && adt_base->as.adt_.def)
            adt = adt_base->as.adt_.def;
    } else if (rt.kind == TY_RC && rt.as.rc.adt_def) {
        /* CONV-S1 seam 4: rc<Name> where Name is a lowered single-variant
         * record ADT (a defstruct-as-defadt struct).  Resolve the field through
         * the rc wrapper's adt_def mirror, the by-value analog of the
         * struct_def branch above. */
        adt = rt.as.rc.adt_def;
        receiver_is_rc = true;
    } else if (rt.kind == TY_REF_MUT) {
        /* &mut Struct -- field write through a mutable borrow is not yet
         * supported (structdef-retirement DS-C: the dead TY_STRUCT probe here is
         * removed). */
        diag_emit(DIAG_ERROR, target->span,
                  "set! through &mut Struct is not yet supported -- "
                  "use a ^mut struct binding or rc<Struct> instead");
        return NULL;
    } else {
        diag_emit(DIAG_ERROR, target->span,
                  "set! (.field s): receiver must be a struct or rc<Struct>, got %s",
                  type_name(rt));
        return NULL;
    }

    /* CONV-S1 seam 4: a lowered receiver resolved to a record ADT, not a struct.
     * It must be a single-variant record product (the shape a defstruct lowers
     * to); find the field in its sole record constructor. */
    if (adt) {
        if (!(adt->n_ctors == 1 && adt->ctors[0]->is_record)) {
            diag_emit(DIAG_ERROR, target->span,
                      "set! (.field s): receiver must be a struct or rc<Struct>, got %s",
                      type_name(rt));
            return NULL;
        }
        adt_ctor = adt->ctors[0];
    } else {
        diag_emit(DIAG_ERROR, target->span,
                  "set! (.field s): receiver must be a struct or rc<Struct>, got %s",
                  type_name(rt));
        return NULL;
    }

    /* Find the field by name on the lowered record-ADT constructor. */
    uint32_t fi = 0;
    uint32_t n_fields = adt_ctor->n_fields;
    for (; fi < n_fields; fi++) {
        const char *fn = adt_ctor->fields[fi].name;
        if (fn && strcmp(fn, fname) == 0) break;
    }
    if (fi >= n_fields) {
        diag_emit(DIAG_ERROR, head_form->span,
                  "set! (.%s s): type '%s' has no field '%s'",
                  fname, adt->name, fname);
        return NULL;
    }

    /* Direct-struct receivers require ^mut on the binding.  Through-rc and
     * through a :heap typed pointer are interior-mutable so any binding is fine. */
    if (!receiver_is_rc && !receiver_is_heap && receiver->kind == EX_VAR) {
        Binding *rb = receiver->as.var.binding;
        if (rb->is_moved) {
            diag_emit_with_code(DIAG_ERROR, target->span, TUR_E0005_USE_AFTER_MOVE,
                                "use-after-move: cannot set! field of '%s' because it was moved",
                                rb->name->name);
            return NULL;
        }
        if (!rb->is_mut) {
            diag_emit(DIAG_ERROR, target->span,
                      "set! (.%s ...): '%s' is immutable; use ^mut at the binding site",
                      fname, rb->name->name);
            return NULL;
        }
    }
    /* borrow-checks-gaps: a field write while a `let` holds a live borrow of
     * an overlapping place -- the field, a field inside it, or the whole
     * struct. */
    if (!receiver_is_rc && !receiver_is_heap) {
        Expr probe = {0};
        probe.kind = EX_GET_FIELD;
        probe.as.get_field_.struct_expr = receiver;
        probe.as.get_field_.field_idx = fi;
        const Binding *root = borrow_place_root(receiver);
        if (root) {
            size_t n = strlen(fname) + strlen(root->name->name) + 12;
            char *what = (char *)arena_alloc(e->arena, n);
            snprintf(what, n, "`.%s` of `%s`", fname, root->name->name);
            if (!elab_borrow_check_write(e, &probe, target->span, what)) return NULL;
        }
    }

    /* Record-ADT field type, with type-arg substitution for a parametric
     * receiver (`(Box int)` -> field A becomes int), mirroring the read side
     * (elab_typeclasses.c get-field).  structdef-retirement DS-C: the former
     * TY_STRUCT `def` path (elab_struct_field_use_type) is dead. */
    Type expected_field;
    {
        const CtorField *cf = &adt_ctor->fields[fi];
        expected_field = cf->full_type ? *cf->full_type
                                       : type_from_kind(cf->kind);
        /* struct-field-of-carrier-sum-reads-as-int: a field of a sum on the
         * int64 carrier holds its word, and is read back as the sum
         * (elab_typeclasses.c get-field); a store gives it the sum. */
        if (!cf->full_type && cf->erased_adt && cf->kind == TY_INT &&
            cf->erased_adt->n_type_params == 0 && cf->erased_adt->n_ctors > 1)
            expected_field = type_adt((AdtDef *)cf->erased_adt);
        if (cf->full_type && adt->n_type_params > 0 && rt.kind == TY_APP) {
            Type *type_args = (Type *)arena_alloc(e->arena,
                                  adt->n_type_params * sizeof(Type));
            if (elab_adt_type_extract_args(&rt, adt, type_args))
                expected_field = adt_field_instantiate_type(e, adt,
                                     cf->full_type, type_args);
        }
    }
    /* Elaborate the value and type-check against the field.  r7rs-lang-plan
     * R3 (a Saffron gap too): an `any` field takes any value, so a concrete
     * one is widened through `(:: v any)` in a dynamic file, exactly as a
     * `set!` into an `any` cell is. */
    Form *value_form = call->as.list.items[2];
    if (expected_field.kind == TY_ANY &&
        (lang_span_is_dynamic(call->span) || e->toplevel_dynamic)) {
        Form **asc = (Form **)arena_alloc(e->arena, 3 * sizeof(Form *));
        asc[0] = form_sym(e->arena, value_form->span, e->sym_ascribe);
        asc[1] = value_form;
        asc[2] = form_sym(e->arena, value_form->span,
                          symtab_intern(e->st, strslice("any", 3)));
        value_form = form_list(e->arena, value_form->span, asc, 3);
    }
    /* refined-function-types-plan F3 (D4c): a store into a field of refined
     * function type is a coercion site.  A lambda value is checked as it is
     * elaborated, against the field type pushed as its expected type -- pushed
     * only under the gate, so nothing else about this store changes. */
    bool rf_field = g_opt_refined_fn_types && type_fn_refinements_of(&expected_field);
    Type *rf_saved_expected = e->expected_type;
    if (rf_field) e->expected_type = &expected_field;
    /* set-bang-open-constructor-refused: a constructor whose type arguments
     * only the field decides -- `None`, `(vec-new)` -- takes them from it, as
     * a `set!` of a binding does. */
    if (expected_field.kind == TY_ADT || expected_field.kind == TY_APP)
        e->expected_type = &expected_field;
    Expr *value = elab_form(e, value_form);
    e->expected_type = rf_saved_expected;
    if (!value) return NULL;
    if (expected_field.kind == TY_FN) {
        char slot[160];
        snprintf(slot, sizeof slot, "the function type of field '%s'", fname);
        rt_check_fn_coercion(e, call->as.list.items[2], &expected_field,
                             call->as.list.items[2]->span, slot);
    }
    if (value->type.kind != TY_PTR_VOID && !type_eq(value->type, expected_field)) {
        diag_emit(DIAG_ERROR, value->span,
                  "set! (.%s ...): value type %s does not match field type %s",
                  fname, type_name(value->type), type_name(expected_field));
        return NULL;
    }
    /* owned-containers-plan P7: what a struct place's optional struct field
     * is given must be an owner. */
    if (g_opt_owned_containers && !elab_owned_check_field_value(receiver, fi, value))
        return NULL;
    /* set-closure-field-stores-bare-fn: a boxed closure field holds a fat
     * handle, so a bare fn stored into it is boxed as a constructor
     * argument would be. */
    if (expected_field.kind == TY_FN)
        elab_box_fn_value_for_field(e, &value, &expected_field);

    /* Move-at-set for rc-managed payloads, mirroring the DS2 scan
     * in elab_make_struct. */
    /* rc-global-read-moves-out-of-the-global: an rc global or borrow is
     * cloned below instead, and keeps its count. */
    bool rc_view_value = elab_rc_shared_view_var(value);
    if (value->kind == EX_VAR && value->as.var.binding && !rc_view_value) {
        TypeKind vk = value->type.kind;
        if (vk == TY_RC || vk == TY_WEAK || vk == TY_EXISTS) {
            (void)binding_mark_moved(value->as.var.binding, value->span);
        }
    }

    /* set-bang-rc-release: an rc field write RELEASES the field's previous
     * pointer (see emit_set_field_stmt), so the incoming value has to carry its
     * own +1 or the field ends up owning a reference nobody took.  The move-at-set
     * above covers a bare variable, and `(rc/of ...)` / `(rc/clone ...)` carry one
     * by construction -- but a bare rc FIELD READ carries nothing:
     * `(set! (.next a) (.next b))` copied the word straight across, leaving
     * `a.next` and `b.next` aliasing one block that BOTH would later release.
     * Wrap it, exactly as the let-init and `(set! var ...)` paths do for the same
     * borrow shape. */
    if (expected_field.kind == TY_RC) {
        Expr *inner = value;
        while (inner && inner->kind == EX_ASCRIBE)
            inner = inner->as.ascribe_.inner;
        if (inner && ((inner->kind == EX_GET_FIELD && inner->type.kind == TY_RC &&
                       !elab_rc_field_of_owned_temp(inner)) ||
                      rc_view_value)) {
            Expr *clone = expr_new(e->arena, EX_RC_CLONE, value->type, value->span);
            clone->as.rc_clone_.expr = value;
            clone->as.rc_clone_.elide = false;
            value = clone;
        }
    }

    /* turi-immutable-struct-args-copied-per-call: this type is written, so
     * the interpreter must keep copying its by-value arguments. */
    ((AdtDef *)adt)->field_written = true;
    Expr *out = expr_new(e->arena, EX_SET_FIELD, TYPE_NIL, call->span);
    out->as.set_field_.mut_cell_write = false;
    out->as.set_field_.receiver = receiver;
    out->as.set_field_.value = value;
    out->as.set_field_.field_idx = fi;
    out->as.set_field_.adt_def = adt;
    out->as.set_field_.adt_ctor = adt_ctor;
    out->as.set_field_.receiver_is_rc = receiver_is_rc;
    return out;
}

Expr *elab_set(Elab *e, const Form *call) {
    if (call->as.list.len != 3) {
        diag_emit(DIAG_ERROR, call->span, "set! takes (set! name value)");
        return NULL;
    }
    Form *target = call->as.list.items[1];

    /* Phase 12: Handle (set! (@ r) value) - mutation through mutable borrow */
    if (target->tag == F_LIST && target->as.list.len == 2
        && target->as.list.items[0]->tag == F_SYM
        && target->as.list.items[0]->as.sym == e->sym_deref) {
        return elab_set_deref(e, call, target);
    }

    /* Phase DS3: (set! (.field s) v) -- struct field write. */
    if (target->tag == F_LIST && target->as.list.len == 2
        && target->as.list.items[0]->tag == F_SYM
        && target->as.list.items[0]->as.sym->len > 1
        && target->as.list.items[0]->as.sym->name[0] == '.') {
        /* owned-containers-plan P7: a store into a struct place's optional
         * struct field frees the payload box it replaces. */
        if (g_opt_owned_containers) {
            Form *rw = elab_owned_field_set_rewrite(e, call, target);
            if (rw) return elab_form(e, rw);
        }
        return elab_set_field(e, call, target);
    }

    if (target->tag != F_SYM) {
        diag_emit(DIAG_ERROR, target->span,
                  "set! target must be a symbol, (@ borrow), or (.field struct)");
        return NULL;
    }
    Binding *b = scope_lookup(e->scope, target->as.sym);
    /* compiled-closure-copies-a-captured-mut: a `^mut` moved into a shared
     * cell is written through the cell's field. */
    if (b && b->cell_hidden_sym) {
        Form *ftarget = elab_mut_cell_read_form(e, b, target->span);
        Form **items = (Form **)arena_alloc(e->arena, 3 * sizeof(Form *));
        items[0] = call->as.list.items[0];
        items[1] = ftarget;
        items[2] = call->as.list.items[2];
        Form *fcall = form_list(e->arena, call->span, items, 3);
        Expr *w = elab_set_field(e, fcall, ftarget);
        if (w && w->kind == EX_SET_FIELD) {
            w->as.set_field_.mut_cell_write = true;
            /* An rc cell owns one count, and its write releases the value it
             * replaces (emit_set_field_stmt), so the new value needs a count
             * of its own: a read of a field or of a shared view (a global, a
             * borrow) keeps its count where it is, and is cloned. */
            Expr *v = w->as.set_field_.value;
            Expr *inner = v;
            while (inner && inner->kind == EX_ASCRIBE) inner = inner->as.ascribe_.inner;
            if (v && b->type.kind == TY_RC && inner &&
                ((inner->kind == EX_GET_FIELD && inner->type.kind == TY_RC &&
                  !elab_rc_field_of_owned_temp(inner)) ||
                 elab_rc_shared_view_var(inner))) {
                Expr *clone = expr_new(e->arena, EX_RC_CLONE, v->type, v->span);
                clone->as.rc_clone_.expr = v;
                clone->as.rc_clone_.elide = false;
                w->as.set_field_.value = clone;
            }
        }
        return w;
    }
    if (!b) {
        diag_emit(DIAG_ERROR, target->span,
                  "set!: '%s' is not bound", target->as.sym->name);
        return NULL;
    }

    /* DV1: If the target is a dynamic var, dispatch to dynvar set path */
    if (b->is_dynvar && b->dynvar_entry) {
        DynVarEntry *entry = b->dynvar_entry;

        /* TUR-E0605: set! on dynvar inside atomically is disallowed */
        if (elab_in_atomically) {
            diag_emit_with_code(DIAG_ERROR, target->span, TUR_E0605_DYNVAR_SET_IN_ATOMIC,
                                "set!: cannot mutate dynamic var '%s' inside an "
                                "atomically block (mutation cannot be rolled back on retry)",
                                entry->name->name);
            return NULL;
        }

        /* TUR-E0601: no active binding frame for this var */
        bool frame_active = false;
        for (uint32_t i = 0; i < e->n_active_dynvar_bindings; i++) {
            if (e->active_dynvar_bindings[i] == entry->name) {
                frame_active = true;
                break;
            }
        }
        if (!frame_active) {
            diag_emit_with_code(DIAG_ERROR, target->span, TUR_E0601_DYNVAR_SET_NO_BINDING,
                                "set!: '%s' has no active binding frame on this thread; "
                                "wrap in (binding [%s ...] ...) first",
                                entry->name->name, entry->name->name);
            return NULL;
        }

        /* The var's declared type is the value's expected type, as for a
         * `binding` override (elab_binding). */
        Type *prev_expected = e->expected_type;
        e->expected_type = &entry->value_type;
        Expr *value = elab_form(e, call->as.list.items[2]);
        e->expected_type = prev_expected;
        if (!value) return NULL;

        /* TUR-E0602: type must match declared value type */
        if (value->type.kind != entry->value_type.kind) {
            diag_emit_with_code(DIAG_ERROR, value->span, TUR_E0602_DYNVAR_TYPE_MISMATCH,
                                "set!: '%s' declared as '%s' but value has type '%s'",
                                entry->name->name, type_name(entry->value_type),
                                type_name(value->type));
            return NULL;
        }

        Expr *out = expr_new(e->arena, EX_DYNVAR_SET, TYPE_NIL, call->span);
        out->as.dynvar_set_.entry = entry;
        out->as.dynvar_set_.value = value;
        return out;
    }

    /* owned-containers-plan P6: a `set!` of a place (a `^mut` global that
     * owns the closure it holds) drops the value it overwrites, deferred
     * while a call through the place runs. */
    /* owned-containers-plan P7: R2 refuses a use that does not lend a
     * container place once the place is also reassigned. */
    /* (a place declared without `^mut` -- ov_container_place_kind -- is
     * never reassigned: its `set!` gets the base language's error below) */
    if (g_opt_owned_containers && b->owned_place_kind && b->is_mut && call->as.list.len == 3 &&
        !(call->as.list.items[2] && call->as.list.items[2]->tag == F_SYM &&
          call->as.list.items[2]->as.sym &&
          strcmp(call->as.list.items[2]->as.sym->name, "__ov_place_new") == 0))
        elab_owned_note_container_set(b, call->span);
    if (g_opt_owned_containers && b->owned_place_id && b->is_mut) {
        Form *rw = elab_owned_place_rewrite_set(e, call, b);
        if (rw) {
            const Binding *saved = g_ov_place_set_target;
            g_ov_place_set_target = b;
            Expr *r = elab_form(e, rw);
            g_ov_place_set_target = saved;
            return r;
        }
    }

    /* Phase 11: Check if target binding has been moved */
    /* owned-containers-plan: a `^mut` local moved by the owned-containers
     * rules (freed with vec-free, or pushed into a `^own` slot) may be given a
     * new value -- `(vec-free open) (set! open (fresh))` -- which makes it
     * live again once the value is elaborated. */
    bool own_revive = b->is_moved && b->own_moved && b->is_mut &&
                      g_opt_owned_containers;
    if (b->is_moved && !own_revive) {
        diag_emit_with_code(DIAG_ERROR, target->span, TUR_E0005_USE_AFTER_MOVE,
                            "use-after-move: cannot set! '%s' because it was moved",
                            b->name->name);
        return NULL;
    }
    if (!b->is_mut) {
        diag_emit(DIAG_ERROR, target->span,
                  "set!: '%s' is immutable; use ^mut at the binding site to allow it",
                  b->name->name);
        return NULL;
    }
    /* borrow-checks-gaps: N readers XOR 1 writer covers the assignment too,
     * for a live borrow a `let` holds. */
    {
        Expr probe = {0};
        probe.kind = EX_VAR;
        probe.type = b->type;
        probe.as.var.binding = b;
        size_t n = strlen(b->name->name) + 3;
        char *what = (char *)arena_alloc(e->arena, n);
        snprintf(what, n, "`%s`", b->name->name);
        if (!elab_borrow_check_write(e, &probe, target->span, what)) return NULL;
    }
    /* G3 (mutable-globals-plan §4.3): an exported global is READ-ONLY outside
     * its defining module.  A module that exports a counter for reading should
     * not thereby export it for writing -- the same argument `:sealed` makes
     * about an opaque's representation.
     *
     * Only bites across a real module boundary: a global with no defining
     * module (every single-file program) and a write from inside the owning
     * module are both untouched.  The permission lives at the definition site,
     * `(export (mut g))`, so the decision sits with the code that owns the
     * invariant rather than with whoever wants to write it. */
    if (b->is_global && !b->is_export_mut &&
        b->defining_module_name != NULL &&
        b->defining_module_name != e->current_module_name) {
        diag_emit(DIAG_ERROR, target->span,
                  "set!: '%s' is owned by module '%s' and is exported read-only; "
                  "call a setter that module exports, or have it export the global "
                  "as `(export (mut %s))`",
                  b->name->name, b->defining_module_name->name, b->name->name);
        return NULL;
    }
    /* r7rs-lang-plan R2 (a Saffron gap too): a `^mut x : any` cell takes any
     * value, so a concrete one is widened through the same `(:: v any)`
     * ascription a call argument gets, instead of "value type cstr does not
     * match binding type any".  Only in a dynamic file, and only into an
     * `any` cell -- a typed cell keeps the exact check below. */
    Form *value_form = call->as.list.items[2];
    if (b->type.kind == TY_ANY &&
        (lang_span_is_dynamic(call->span) || e->toplevel_dynamic)) {
        Form **asc = (Form **)arena_alloc(e->arena, 3 * sizeof(Form *));
        asc[0] = form_sym(e->arena, value_form->span, e->sym_ascribe);
        asc[1] = value_form;
        asc[2] = form_sym(e->arena, value_form->span,
                          symtab_intern(e->st, strslice("any", 3)));
        value_form = form_list(e->arena, value_form->span, asc, 3);
    }
    /* The target's ownership state before the value is elaborated: the value
     * may consume the target itself, as `(set! acc (step acc))` does. */
    bool lin_consumed_before = b->is_linear_consumed;
    UsageState usage_before_set = b->usage_state;
    bool moved_before_set = b->is_moved;
    /* set-bang-open-constructor-refused: the binding's type is the value's
     * expected type, as an annotated `let`'s is its initializer's, so a
     * constructor whose type arguments only the destination decides --
     * `None`, `(vec-new)` -- takes them from it. */
    Type *set_prev_expected = e->expected_type;
    if (b->type.kind == TY_ADT || b->type.kind == TY_APP) e->expected_type = &b->type;
    /* owned-containers-plan P7: a deep sum place pushed under its own new
     * value is not moved by that (elab_owned_place_self_move) -- here too,
     * where no rewrite runs (the interpreter). */
    const Binding *saved_self = g_ov_place_self_value;
    const Binding *saved_target = g_ov_place_set_target;
    if (g_opt_owned_containers && b->owned_place_id) {
        g_ov_place_self_value = b;
        /* The interpreter skips the rewrite, so the place is the target of
         * its own plain `set!`: a by-value rebuild of it there is lent, as
         * the compiled rewrite lends it (elab_owned_global_struct_lent). */
        if (g_interpret_mode) g_ov_place_set_target = b;
    }
    Expr *value = elab_form(e, value_form);
    g_ov_place_self_value = saved_self;
    g_ov_place_set_target = saved_target;
    e->expected_type = set_prev_expected;
    if (!value) return NULL;
    if (own_revive) {
        b->is_moved = false;
        b->owned_maybe_moved = false;
    }
    /* owned-containers-plan P6, R1: what a place is given must be an owner. */
    if (g_opt_owned_containers && b->owned_place_id &&
        !elab_owned_check_place_value(b, value))
        return NULL;
    /* owned-containers-plan P7, R1: a `^mut` global no place frees, which
     * keeps what it is given and leaks what it lets go of. */
    if (g_opt_owned_containers && !b->owned_place_id && b->is_global &&
        !elab_owned_check_leaky_set_value(b, value))
        return NULL;
    /* ilp32-tvar-float-payload-truncated: an unascribed TVar word stored into
     * a cell is the `ptr<void>` the read used to be typed. */
    if (!type_is_tvar_word(&b->type))
        value = elab_tvar_word_to_slot(e, value, TY_PTR_VOID);
    /* let-bound-generic-call-result-in-generic-truncates: a `^mut` cell whose
     * init the `let` retyped to the enclosing signature's own `A` takes a later
     * generic-call value through the same bridge, or `(set! y (gid x))` would
     * compare the call's carrier `int` against the cell's `A` and refuse it. */
    if (b->type.kind == TY_TYVAR)
        value = let_bridge_sig_tyvar_result(e, value);
    /* fn-param-set-into-fn-global-fails-cc: a closure parameter rides the
     * two-word poly carrier (`tur_poly_fn_t`), and a fn-typed global or
     * closure cell holds the one-word fat handle, so `(set! keep f)` emitted a
     * struct-to-pointer assignment cc refused.  Box it into a fat handle, as a
     * constructor's fn-field argument is (EX_POLY_TO_FAT, typed with the
     * target's signature): the box's drop header is NULL, so it holds the
     * caller's closure without owning it. */
    if (b->type.kind == TY_FN && b->type.as.fn.boxed && !b->type.as.fn.cfnptr &&
        !b->is_poly_fn) {
        const Expr *pv = value;
        while (pv && pv->kind == EX_ASCRIBE) pv = pv->as.ascribe_.inner;
        const Binding *pb = (pv && pv->kind == EX_VAR) ? pv->as.var.binding : NULL;
        if (pb && pb->is_poly_fn && pb->poly_type && pb->poly_type->kind == TY_FN &&
            !pb->poly_type->as.fn.cfnptr &&
            pb->poly_type->as.fn.arity <= TUR_FAT_SHIM_MAX_ARITY &&
            pb->poly_type->as.fn.arity == b->type.as.fn.arity &&
            pb->poly_type->as.fn.result_kind == b->type.as.fn.result_kind) {
            bool kinds_ok = true;
            for (uint32_t k = 0; k < b->type.as.fn.arity && kinds_ok; k++)
                kinds_ok = b->type.as.fn.arg_kinds[k] == pb->poly_type->as.fn.arg_kinds[k];
            if (kinds_ok) {
                Type *bt = (Type *)arena_alloc(e->arena, sizeof(Type));
                *bt = b->type;
                Expr *conv = expr_new(e->arena, EX_POLY_TO_FAT, *bt, value->span);
                conv->as.poly_to_fat_.inner = value;
                conv->as.poly_to_fat_.sink_fn_type = bt;
                value = conv;
                /* owned-containers-plan P6: stored into a place, a consumed
                 * parameter's box owns the closure it wraps, so the place's
                 * drop frees both (R1 above made the value an owner). */
                if (g_opt_owned_containers && b->owned_place_id)
                    elab_owned_box_takes_env(value);
            }
        }
    }
    /* open-container-local-passed-before-push, at a `set!`: `(set! out
     * (vec-of 7 8))` into a `^mut out (vec-new)` whose own push comes later
     * stores a `(Vec int)` into a `(Vec A)`.  The stored value grounds the
     * local, as a parameter of concrete type does. */
    if (!type_eq(value->type, b->type))
        (void)elab_ground_open_poly_local(e, b, &value->type);
    /* set-bang-of-local-with-open-type-refused, the converse: `(set! cur v)`
     * with `v` a `(vec-new)` local still `(Vec A)` and `cur : (Vec int)`.
     * The binding grounds the local, as a parameter of concrete type does
     * an argument (and as the same constructor written inline already is). */
    if (!type_eq(value->type, b->type) && value->kind == EX_VAR &&
        value->as.var.binding &&
        elab_ground_open_poly_local(e, value->as.var.binding, &b->type))
        value->type = value->as.var.binding->type;
    if (!type_eq(value->type, b->type)) {
        diag_emit(DIAG_ERROR, value->span,
                  "set!: value type %s does not match binding type %s",
                  type_name(value->type), type_name(b->type));
        return NULL;
    }
    /* fn-cell-set-with-capturing-closure-segfaults: `type_eq` does not see the
     * representation.  A fat cell (a `^mut` fn cell is one, see the `let`
     * path) takes a thin value through the same shim its init took; a cell
     * that stayed thin -- initialised from a thin fn VALUE the `let` could
     * not re-spell, such as a parameter -- cannot hold a capturing closure,
     * and the store is refused here rather than segfaulting at the call. */
    if (b->is_poly_fn && value->type.kind == TY_FN) {
        /* let-alias-of-fn-param-call-undeclared: a cell that ALIASES a
         * polymorphic fn parameter is a `tur_poly_fn_t` value -- a
         * representation neither a lambda literal nor a closure box has (the
         * store was `incompatible types when assigning to type
         * 'tur_poly_fn_t'`, thin and capturing alike).  Refuse it statically;
         * a cell meant to be re-pointed is bound from a lambda literal. */
        diag_emit(DIAG_ERROR, value->span,
                  "set!: '%s' aliases a polymorphic function parameter and "
                  "cannot be re-pointed; bind a `^mut` cell from a lambda "
                  "literal instead",
                  b->name->name);
        return NULL;
    }
    if (b->type.kind == TY_FN && value->type.kind == TY_FN) {
        if (b->type.as.fn.boxed && !value->type.as.fn.boxed) {
            value = elab_fn_value_to_fat(e, value);
        } else if (!b->type.as.fn.boxed && value->type.as.fn.boxed) {
            diag_emit(DIAG_ERROR, value->span,
                      "set!: '%s' holds a bare function pointer and cannot take a "
                      "capturing closure; initialise it with a capturing lambda, "
                      "or bind it with `^mut` from a lambda literal so it is a "
                      "closure cell",
                      b->name->name);
            return NULL;
        }
    }

    /* Phase 11: Move tracking - if value is a CK_MOVE binding reference, poison it.
     * rc-global-read-moves-out-of-the-global: not an rc global or borrow --
     * a target that releases takes a count of its own (elab_set_rc_release). */
    if (value->kind == EX_VAR && type_is_move(value->as.var.binding->type) &&
        !elab_rc_shared_view_var(value)) {
        binding_mark_moved(value->as.var.binding, value->span);
    }

    /* A global its own new value consumed -- `(set! g (Link f g))`, `(set! g
     * (step g))` -- holds that value once the store runs, as a local's `set!`
     * starts it over; it stayed moved, so the next read was TUR-E0005
     * (global-of-move-only-type-passed-by-value-moves-it). */
    if (b->is_global && b->is_moved && !moved_before_set && !b->is_linear &&
        !(value->kind == EX_VAR && value->as.var.binding == b))
        b->is_moved = false;

    /* linear-values-without-a-binding-are-not-checked (3): an assignment
     * gives the cell a value nobody has consumed yet.  The checker used to
     * keep the old value's "consumed" mark on it, so `(set! h (bump h))` left
     * `h` unusable and a loop could not accumulate into an owned value.
     *
     * ^linear: the old value must be consumed by now -- before the `set!`,
     * or by the value expression itself -- or it is being overwritten with
     * no consumer, which is the TUR-E0100 a scope exit would report. */
    bool drop_old = false;
    if (b->is_linear && !b->is_global && b->type.kind != TY_REF) {
        /* (A `ref<T>` is only INFERRED linear and is auto-dropped at scope
         * exit, so it keeps its old rule: `(set! a b)` is a plain store.) */
        if (!b->is_linear_consumed) {
            diag_emit_with_code(DIAG_ERROR, target->span, TUR_E0100_LINEAR_DROPPED,
                                "set!: linear value '%s' is overwritten without "
                                "being consumed -- consume the old value first, or "
                                "in the new value's own expression",
                                b->name->name);
            return NULL;
        }
        (void)lin_consumed_before;
        b->is_linear_consumed = false;
        b->is_moved = false;
        b->usage_state = USAGE_UNUSED;
    } else if (b->scope_drop_inst &&
               elab_path_consumed(b, false, b->is_moved, usage_before_set,
                                  b->usage_state) &&
               init_yields_fresh_owner(value, NULL, 0, 0)) {
        /* A Drop-owning local whose value expression handed the old value on
         * and yields a fresh one: the cell owns that, and the scope exit
         * drops it.  (An old value that was NOT handed on is still
         * overwritten without a drop.) */
        b->is_moved = false;
        b->usage_state = USAGE_UNUSED;
    } else if (b->scope_drop_inst && !b->is_global && !moved_before_set &&
               usage_before_set == b->usage_state && !b->is_moved) {
        drop_old = true;
    }

    Expr *out = expr_new(e->arena, EX_SET, TYPE_NIL, call->span);
    out->as.set_.target = b;
    out->as.set_.value = value;
    /* matched-drop-payload-of-temporary-never-dropped: a Drop-owning `^mut`
     * local whose old value the new value's expression did not hand on still
     * owns that old value -- a `set!` after a move is refused (TUR-E0150 /
     * TUR-E0005), so here it is live.  The store used to overwrite it with no
     * drop, and the scope exit released only the last value.  So the new
     * value is computed first (it may perform, or read the old value through
     * a borrow), then the old one is dropped, then the store runs:
     *   (let [__setv value] (do (<Drop.drop> b) (set! b __setv))) */
    if (drop_old)
        out = elab_set_drop_old_first(
            e, out, elab_drop_glue_defer(e, b, b->scope_drop_inst, call->span));
    /* rc-count-kept-by-fresh-arg-and-global-set: a `^mut` rc global holds a
     * count of its own (elab_def clones a shared-view initializer), so its
     * `set!` releases what it overwrites -- decided after Pass 2, once the
     * program is known never to `rc/drop` it by hand. */
    if (b->is_global && b->is_mut && b->type.kind == TY_RC) {
        if (e->n_pending_spine_clones == e->cap_pending_spine_clones) {
            e->cap_pending_spine_clones = e->cap_pending_spine_clones
                ? e->cap_pending_spine_clones * 2 : 16;
            e->pending_spine_clones = (PendingSpineClone *)realloc(
                e->pending_spine_clones,
                e->cap_pending_spine_clones * sizeof(PendingSpineClone));
            if (!e->pending_spine_clones) { fprintf(stderr, "tur: oom\n"); abort(); }
        }
        PendingSpineClone *pc = &e->pending_spine_clones[e->n_pending_spine_clones++];
        memset(pc, 0, sizeof *pc);
        pc->fn = b;
        pc->rc_global_set = true;
        pc->call = out;
    }
    return out;
}

/* loop-invariants-plan: is `f` the `:invariant` keyword? */
static bool while_is_invariant_kw(const Elab *e, const Form *f) {
    return f && f->tag == F_KEYWORD && f->as.sym == e->kw_invariant;
}

/* The source location a loop-invariant panic names, as `file:line:col`.
 * Basename only: the message is program output, and an absolute build path
 * would make it differ between checkouts. */
static const char *while_loc_str(Elab *e, Span sp) {
    Span t = diag_translate_span(sp);
    const char *path = diag_file_path(t.file_id);
    const char *base = path ? path : "<input>";
    for (const char *q = base; *q; q++)
        if (*q == '/' || *q == '\\') base = q + 1;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s:%u:%u", base, (unsigned)t.line,
             (unsigned)t.col_start);
    return arena_strdup(e->arena, buf, strlen(buf));
}

typedef struct WhileLinear {
    Binding **b;
    bool     *before, *after_cond;
    uint32_t  n;
} WhileLinear;
static Expr *elab_while_inner(Elab *e, const Form *call, WhileLinear *wl);

/* borrow-checks-gaps: a `while`'s condition and body run again after each
 * other, which program order does not show (elab_borrow_check_write). */
Expr *elab_while(Elab *e, const Form *call) {
    /* The linear values in scope, and whether each was consumed before the
     * loop and after its condition's first evaluation (elab_while_inner). */
    WhileLinear wl;
    memset(&wl, 0, sizeof(wl));
    wl.n = linear_state_snapshot_bindings(e->scope, &wl.b, &wl.before);
    wl.after_cond = linear_state_capture_current(wl.b, wl.n);
    elab_borrow_loop_push(e);
    Expr *out = elab_while_inner(e, call, &wl);
    elab_borrow_loop_pop(e);
    free(wl.b);
    free(wl.before);
    free(wl.after_cond);
    return out;
}

static Expr *elab_while_inner(Elab *e, const Form *call, WhileLinear *wl) {
    if (call->as.list.len < 2) {
        diag_emit(DIAG_ERROR, call->span, "while requires a condition");
        return NULL;
    }
    Expr *cond = elab_form(e, call->as.list.items[1]);
    if (!cond) return NULL;
    for (uint32_t i = 0; i < wl->n; i++)
        wl->after_cond[i] = wl->b[i]->is_linear_consumed;
    /* saffron-dynamic-surface-pass (low): `while` is the THIRD bool slot a
     * Saffron `any` can reach, after the `if`/`when` condition and the
     * `#refine{...}` predicate.  It had no wrap, so `if/when/and/or` applied
     * truthiness and `while` alone answered "while condition must be bool,
     * got any" -- a loop could not be driven by a dynamic value in a dialect
     * whose every value is one. */
    cond = elab_saffron_truthy(e, cond, call->span);
    if (!type_eq(cond->type, TYPE_BOOL)) {
        diag_emit(DIAG_ERROR, cond->span,
                  "while condition must be bool, got %s", type_name(cond->type));
        return NULL;
    }

    /* loop-invariants-plan LI0: `(while c :invariant p body...)`.  The keyword
     * is accepted only DIRECTLY after the condition and at most once -- the
     * `:pre`/`:post` scan shape, narrowed to one slot.  Before this, a stray
     * keyword in a `while` body was an ordinary (ignored) value statement, so
     * `:invariant p` would have silently evaluated `p` each iteration and
     * checked nothing; rejecting it anywhere but the annotation slot is what
     * keeps a misplaced one from reading as a working invariant.
     *
     * The annotation always PARSES and is always VALIDATED (a pure `bool`); the
     * `loop-invariants` gate withholds only the acting. */
    uint32_t body_start = 2;
    const Form *inv_form = NULL;
    Expr *inv_e = NULL;
    if (call->as.list.len > 2 && while_is_invariant_kw(e, call->as.list.items[2])) {
        if (call->as.list.len < 4) {
            diag_emit(DIAG_ERROR, call->as.list.items[2]->span,
                      "while: `:invariant` must be followed by a predicate");
            return NULL;
        }
        inv_form = call->as.list.items[3];
        body_start = 4;
    }
    for (uint32_t k = body_start; k < call->as.list.len; k++) {
        if (!while_is_invariant_kw(e, call->as.list.items[k])) continue;
        diag_emit(DIAG_ERROR, call->as.list.items[k]->span,
                  inv_form && k == body_start
                      ? "while: at most one `:invariant` per loop -- combine the "
                        "predicates with `and`"
                      : "while: `:invariant` must directly follow the loop "
                        "condition");
        return NULL;
    }
    if (inv_form) {
        inv_e = elab_loop_invariant_pred(e, inv_form, inv_form->span);
        if (!inv_e) return NULL;
    }
    bool li_on = inv_form != NULL;

    /* affine-drop-handle-consumed-in-one-branch-double-frees, the loop
     * shape: a Drop-owning local of an enclosing scope that the body hands on
     * is handed on again by the next iteration, and not at all by a loop that
     * never runs -- a double free and a leak from one program.  No single
     * scope-exit answer covers both, so the move is refused here. */
    Binding **loop_bindings = NULL;
    bool *loop_moved_before = NULL;
    uint32_t n_loop_bindings =
        move_state_snapshot_bindings(e->scope, &loop_bindings, &loop_moved_before);
    UsageState *loop_usage_before =
        usage_state_capture_current(loop_bindings, n_loop_bindings);

    uint32_t n = call->as.list.len - body_start;
    Expr *body = NULL;
    bool body_ok = true;
    if (n == 0) body = e_nil(e, call->span);
    else if (n == 1) {
        body = elab_form(e, call->as.list.items[body_start]);
        if (!body) body_ok = false;
    } else {
        Expr **items = (Expr **)arena_alloc(e->arena, n * sizeof(Expr *));
        for (uint32_t i = 0; body_ok && i < n; i++) {
            items[i] = elab_form(e, call->as.list.items[body_start + i]);
            if (!items[i]) body_ok = false;
        }
        if (body_ok) {
            elab_note_discarded_linear(e, items, n);
            body = expr_new(e->arena, EX_DO, TYPE_NIL, call->span);
            body->as.do_.items = items;
            body->as.do_.n = n;
        }
    }
    if (body_ok && n == 1) elab_note_discarded_linear(e, &body, 1);
    if (body_ok) {
        /* A body that always leaves the function runs at most once. */
        bool leaves = elab_tail_leaves(body);
        for (uint32_t i = 0; !leaves && i < n_loop_bindings; i++) {
            Binding *lb = loop_bindings[i];
            /* closure-returning-affine-capture-drops-it-twice: so is a
             * call-once closure (one whose body consumes a captured ^affine
             * or ^unique value, typed CK_UNIQUE by elab_fn) called in the
             * body -- each iteration's call hands the capture out again. */
            bool once_fn = lb->is_unique && lb->type.kind == TY_FN;
            if ((!lb->scope_drop_inst && !lb->own_moved && !once_fn) ||
                loop_moved_before[i])
                continue;
            if (!elab_path_consumed(lb, loop_moved_before[i], lb->is_moved,
                                    loop_usage_before[i], lb->usage_state))
                continue;
            if (once_fn)
                diag_emit_with_code(DIAG_ERROR, call->span, TUR_E0201_UNIQUE_COPY,
                                    "'%s' consumes a value it captured, so it may be "
                                    "called at most once -- it is called inside this "
                                    "loop's body, and a second iteration would call it "
                                    "again; call it before or after the loop",
                                    lb->name->name);
            else
            diag_emit_with_code(DIAG_ERROR, call->span, TUR_E0005_USE_AFTER_MOVE,
                                "use-after-move: '%s' is moved inside this loop's body, "
                                "so a second iteration would use it after the move -- "
                                "move it before or after the loop",
                                lb->name->name);
            if (!span_is_unknown(lb->moved_at))
                diag_emit(DIAG_NOTE, lb->moved_at, "moved here");
            body_ok = false;
        }
        /* The same for linear consumption, which the move state above does
         * not carry: a `ref<T>` or ^linear value the condition or the body
         * consumes is consumed once per iteration and not at all by a loop
         * that never runs -- a ref was freed on every pass
         * (docs/archive/linear-consumption-not-reconciled-at-loops-and-literal-match.md).
         * A body that leaves runs at most once, after exactly one evaluation
         * of the condition, so what the condition consumed stands and what
         * the body consumed belongs to the path that left. */
        bool lin_leaves = leaves;
        for (uint32_t i = 0; body_ok && !lin_leaves && i < wl->n; i++) {
            if (wl->before[i] || !wl->b[i]->is_linear_consumed) continue;
            diag_emit_with_code(DIAG_ERROR, call->span,
                                TUR_E0101_LINEAR_USE_AFTER_CONSUME,
                                "linear value '%s' is consumed inside this loop, so a "
                                "second iteration would consume it again and a loop "
                                "that never runs would not consume it -- consume it "
                                "before or after the loop",
                                wl->b[i]->name->name);
            body_ok = false;
        }
        if (body_ok)
            for (uint32_t i = 0; i < wl->n; i++)
                wl->b[i]->is_linear_consumed = wl->after_cond[i];
        /* ...and so does what it moved: the code after the loop is reached
         * only when the body never ran, so a value the body handed on is
         * still here -- `(while c (return (sink r)))` and then `@r`
         * (do-ending-in-return-is-not-seen-as-leaving). */
        if (body_ok && leaves) {
            move_state_restore(loop_bindings, loop_moved_before, n_loop_bindings);
            usage_state_restore(loop_bindings, loop_usage_before, n_loop_bindings);
        }
    }
    free(loop_bindings);
    free(loop_moved_before);
    free(loop_usage_before);
    if (!body_ok) return NULL;

    /* LI1: the invariant is a contract first.  Checked on entry and as the
     * last statement of every iteration (re-establishment), injected as
     * ordinary Exprs so the compiled and interpreted paths agree for free.
     * A static proof (LI2, decided by the enclosing defn) overwrites the slot
     * with nil -- the same elision a proved `:pre`/`:post` gets. */
    Expr **entry_slot = NULL, **body_slot = NULL;
    Expr *entry_do = NULL;
    if (li_on && rt_contracts_emitted()) {
        const char *loc = while_loc_str(e, call->span);
        char msg[384];
        snprintf(msg, sizeof(msg), "Loop invariant failed on entry to the while "
                 "loop at %s", loc);
        Expr *entry_chk = li_contract_check(
            e, inv_e, arena_strdup(e->arena, msg, strlen(msg)), inv_form->span);
        Expr *body_pred = entry_chk ? elab_loop_invariant_pred(e, inv_form,
                                                               inv_form->span)
                                    : NULL;
        snprintf(msg, sizeof(msg), "Loop invariant not re-established by the "
                 "body of the while loop at %s", loc);
        Expr *body_chk = body_pred ? li_contract_check(
            e, body_pred, arena_strdup(e->arena, msg, strlen(msg)),
            inv_form->span) : NULL;
        if (entry_chk && body_chk) {
            Expr **bi = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
            bi[0] = body;
            bi[1] = body_chk;
            Expr *nb = expr_new(e->arena, EX_DO, TYPE_NIL, call->span);
            nb->as.do_.items = bi;
            nb->as.do_.n = 2;
            body = nb;
            body_slot = &bi[1];

            Expr **ei = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
            ei[0] = entry_chk;
            entry_do = expr_new(e->arena, EX_DO, TYPE_NIL, call->span);
            entry_do->as.do_.items = ei;
            entry_do->as.do_.n = 2;
            entry_slot = &ei[0];
        }
    }

    Expr *out = expr_new(e->arena, EX_WHILE, TYPE_NIL, call->span);
    out->as.while_.cond = cond;
    out->as.while_.body = body;
    out->as.while_.invariant = inv_form;
    if (li_on) {
        LoopInvSite *site = li_register_site(e, call, call->as.list.items[1],
                                             inv_form, body_start, call->span,
                                             out);
        if (site) {
            site->entry_check = entry_slot;
            site->body_check  = body_slot;
            /* The elaborated predicate, for the one contract-position gate
             * that decides whether eliding those two checks is observable
             * (li_elision_observable). */
            site->pred_e      = inv_e;
        }
    }
    if (entry_do) {
        entry_do->as.do_.items[1] = out;
        return entry_do;
    }
    return out;
}

/* case desugars to (let [g disc] (if (= g v1) e1 (if (= g v2) e2 ... eN))).
 * Syntax: (case val v1 e1 v2 e2 ... :else eN) */
Expr *elab_case(Elab *e, const Form *call) {
    if (call->as.list.len < 2) {
        diag_emit(DIAG_ERROR, call->span,
                  "case requires (case val v1 e1 ...), got empty call");
        return NULL;
    }
    uint32_t n = call->as.list.len - 2; /* clause forms after discriminant */
    if ((n & 1) != 0) {
        diag_emit(DIAG_ERROR, call->span,
                  "case expects pairs of (value expr) after discriminant; got %u clause forms", n);
        return NULL;
    }

    /* Generate a gensym for the discriminant to avoid multiple evaluation. */
    char disc_name[32];
    snprintf(disc_name, sizeof(disc_name), "case_disc_%u", e->next_gensym_id++);
    const Symbol *disc_sym = symtab_intern(e->st, strslice(disc_name, (uint32_t)strlen(disc_name)));
    Form *disc_sym_f = form_sym(e->arena, call->span, disc_sym);

    /* Intern = symbol for building (= g vi) tests */
    const Symbol *sym_eq = symtab_intern(e->st, strslice("=", 1));
    Form *sym_eq_f = form_sym(e->arena, call->span, sym_eq);

    /* Intern 'if' and ':else' for building the nested if tree */
    Form *sym_if_f  = form_sym(e->arena, call->span, e->sym_if);

    /* Build the nested if tree right-to-left */
    Form *acc = form_nil(e->arena, call->span);
    for (int i = (int)n - 2; i >= 0; i -= 2) {
        Form *val  = call->as.list.items[2 + i];
        Form *body = call->as.list.items[2 + i + 1];

        /* The fallback clause is spelled `:else` or bare `else` -- one clause,
         * two spellings, matching `cond`.  A bare `else` used to reach the
         * `(= disc else)` test below and die as TUR-E0003 `unbound symbol
         * 'else'`, so no program that compiled before changes meaning. */
        if ((val->tag == F_KEYWORD || val->tag == F_SYM) && val->as.sym == e->kw_else) {
            acc = body;
            continue;
        }

        /* Build (= disc_sym val) */
        Form *eq_items[3] = { sym_eq_f, disc_sym_f, val };
        Form *test_f = form_list(e->arena, val->span, eq_items, 3);

        /* Build (if test body acc) */
        Form *if_items[4] = { sym_if_f, test_f, body, acc };
        acc = form_list(e->arena, val->span, if_items, 4);
    }

    /* Wrap in (let [disc_sym disc_expr] acc) */
    Form *disc_f = call->as.list.items[1];
    Form *bind_vec_items[2] = { disc_sym_f, disc_f };
    Form *bind_vec = form_vec(e->arena, call->span, bind_vec_items, 2);
    Form *sym_let_f = form_sym(e->arena, call->span, e->sym_let);
    Form *let_items[3] = { sym_let_f, bind_vec, acc };
    Form *let_form = form_list(e->arena, call->span, let_items, 3);

    return elab_form(e, let_form);
}

/* Elaborate forms [start..len) of `call` as one implicit body block.
 * A single form elaborates to itself; two or more are wrapped in an EX_DO so
 * every consumer that wants one `Expr *` (capture analysis, the reset/defer
 * lowerings) keeps working unchanged. */
Expr *elab_implicit_do(Elab *e, const Form *call, uint32_t start) {
    uint32_t n = call->as.list.len - start;
    if (n == 0) return e_nil(e, call->span);
    if (n == 1) return elab_form(e, call->as.list.items[start]);
    Expr **items = (Expr **)arena_alloc(e->arena, n * sizeof(Expr *));
    for (uint32_t i = 0; i < n; i++) {
        items[i] = elab_form(e, call->as.list.items[start + i]);
        if (!items[i]) return NULL;
    }
    Expr *out = expr_new(e->arena, EX_DO, items[n - 1]->type, call->span);
    out->as.do_.items = items;
    out->as.do_.n     = n;
    return out;
}

/* defer-of-linear-consume-counts-at-registration: elaborate one statement
 * of a `let` / function body, recording that it is one so a `defer` written
 * there knows it is registered on every path (elab_defer). */
Expr *elab_body_stmt(Elab *e, Form *stmt) {
    const Form *saved_stmt  = e->let_stmt_form;
    Scope      *saved_scope = e->let_stmt_scope;
    e->let_stmt_form  = stmt;
    e->let_stmt_scope = e->scope;
    Expr *out = elab_form(e, stmt);
    e->let_stmt_form  = saved_stmt;
    e->let_stmt_scope = saved_scope;
    return out;
}

/* The other half: `b`'s scope has run its body.  A binding a statement-level
 * `defer` consumes is spent here, where the defer runs; one the body consumed
 * as well is consumed twice (TUR-E0101, reported when `report`).  Returns
 * false after reporting. */
bool elab_spend_deferred_linear(Binding *b, bool report) {
    if (!b || !b->is_linear_deferred) return true;
    b->is_linear_deferred = false;
    bool twice = b->is_linear_consumed || b->is_moved;
    b->is_linear_consumed = true;
    if (!twice || !report) return true;
    diag_emit_with_code(DIAG_ERROR, b->linear_defer_span,
        TUR_E0101_LINEAR_USE_AFTER_CONSUME,
        "linear value '%s' is consumed by this defer, which runs at scope "
        "exit, and is consumed before that as well",
        b->name->name);
    return false;
}

/* linear-value-borrowed-by-closure-outlives-its-consume: `b` holds a lambda
 * that lends ^linear captures (Binding.lin_borrows), and is named
 * here -- called, or used as a value.  The closure reads each of them when it
 * runs, so one consumed by now is a use after the consume.  Returns false
 * after reporting. */
bool elab_closure_borrows_live(const Binding *b, Span span) {
    if (!b) return true;
    for (uint8_t k = 0; k < b->n_lin_borrows; k++) {
        const Binding *lb = b->lin_borrows[k];
        if (!lb) continue;
        if (!lb->is_moved && !lb->is_linear_consumed) continue;
        diag_emit_with_code(DIAG_ERROR, span,
            TUR_E0101_LINEAR_USE_AFTER_CONSUME,
            "closure '%s' borrows the linear value '%s', which is consumed "
            "before this use",
            b->name ? b->name->name : "?",
            lb->name ? lb->name->name : "?");
        return false;
    }
    return true;
}

/* The ^linear bindings the closure `x` evaluates to may lend: those of a
 * lambda (Closure.lin_borrows) or of a local holding one, through the tail
 * positions of an `if`, `match`, `do` or `let`.  Appends to `out` (16 at
 * most), skipping repeats. */
static void tail_lin_borrows(const Expr *x, Binding **out, uint8_t *n, int depth) {
    if (!x || depth > 64) return;
    Binding **src = NULL;
    uint8_t nsrc = 0;
    switch (x->kind) {
        case EX_ASCRIBE:
            tail_lin_borrows(x->as.ascribe_.inner, out, n, depth + 1);
            return;
        case EX_FN_TO_FAT:
            tail_lin_borrows(x->as.fn_to_fat_.inner, out, n, depth + 1);
            return;
        case EX_DO:
            if (x->as.do_.n)
                tail_lin_borrows(x->as.do_.items[x->as.do_.n - 1], out, n, depth + 1);
            return;
        case EX_LET:
        case EX_LETREC:
            tail_lin_borrows(x->as.let_.body, out, n, depth + 1);
            return;
        case EX_IF:
            tail_lin_borrows(x->as.if_.then_, out, n, depth + 1);
            tail_lin_borrows(x->as.if_.else_or_null, out, n, depth + 1);
            return;
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                tail_lin_borrows(x->as.match_.arms[i].body, out, n, depth + 1);
            return;
        case EX_VAR:
            if (x->as.var.binding) {
                src  = x->as.var.binding->lin_borrows;
                nsrc = x->as.var.binding->n_lin_borrows;
            }
            break;
        case EX_CLOSURE:
            if (x->as.closure_.closure) {
                src  = x->as.closure_.closure->lin_borrows;
                nsrc = x->as.closure_.closure->n_lin_borrows;
            }
            break;
        default:
            return;
    }
    for (uint8_t k = 0; k < nsrc; k++) {
        bool seen = !src[k];
        for (uint8_t q = 0; !seen && q < *n; q++) seen = out[q] == src[k];
        if (!seen && *n < 16) out[(*n)++] = src[k];
    }
}

/* ...and the scope's own value: may `tail` evaluate to a lambda that lends
 * `b`?  Asked where a statement-level `defer` consumes `b` at the exit of the
 * scope `tail` is the value of -- the closure leaves, `b` does not. */
static bool tail_closure_lends(const Expr *tail, const Binding *b) {
    Binding *lb[16];
    uint8_t nlb = 0;
    tail_lin_borrows(tail, lb, &nlb, 0);
    for (uint8_t k = 0; k < nlb; k++)
        if (lb[k] == b) return true;
    return false;
}

bool elab_deferred_borrow_stays(const Binding *b, const Expr *tail) {
    if (!b || !b->is_linear_deferred || !tail_closure_lends(tail, b))
        return true;
    diag_emit_with_code(DIAG_ERROR, tail->span,
        TUR_E0105_BORROW_ESCAPES_SCOPE,
        "this closure borrows the linear value '%s', which a defer consumes "
        "when this scope exits, so the closure would run after the consume",
        b->name ? b->name->name : "?");
    return false;
}

/* Phase 4: defer — (defer body ...)
 * Records a body to be evaluated at scope exit, in LIFO order.
 * For now, only valid inside let/do/defn/while bodies.
 * The body is elaborated but its value is discarded (defer always evaluates to nil).
 * v1 lowering (effects-plan.md §6.10): performs capture analysis for thunk lifting.
 * Nested defers are not yet supported.
 *
 * The body is VARIADIC.  It used to read items[1] and nothing else, so
 * `(defer a b)` compiled clean and silently dropped `b` on both the compiled
 * path and under `--interpret`.  Forms 2..n now join an implicit `do`, which
 * collect_free_vars below walks exactly as it walked a hand-written one.
 */
Expr *elab_defer(Elab *e, const Form *call) {
    if (call->as.list.len < 2) {
        diag_emit(DIAG_ERROR, call->span, "defer requires an expression");
        return NULL;
    }
    /* Phase M5: module-level defer (top-level scope) is allowed.
     * The body runs at process exit via atexit(). No captures — at global
     * scope all referenced names are already global bindings. */
    if (e->scope == &e->global) {
        Expr *body = elab_implicit_do(e, call, 1);
        if (!body) return NULL;
        Expr *out = expr_new(e->arena, EX_DEFER, TYPE_NIL, call->span);
        out->as.defer_.body       = body;
        out->as.defer_.captures   = NULL;
        out->as.defer_.n_captures = 0;
        return out;
    }
    /* defer-of-linear-consume-counts-at-registration: this defer is a
     * statement of the enclosing `let`, so it is registered on every path and
     * fires when that `let` ends.  What it consumes of the `let`'s own linear
     * bindings is consumed THEN: the value stays usable (borrowed) for the
     * rest of the body, and the `let` spends it once the body is done. */
    bool stmt_of_let = e->let_stmt_form == call && e->let_stmt_scope == e->scope;
    e->let_stmt_form = NULL;
    uint32_t n_own = stmt_of_let ? e->scope->n : 0;
    bool *own_before = NULL;
    if (n_own > 0) {
        own_before = (bool *)arena_alloc(e->arena, n_own * sizeof(bool));
        for (uint32_t i = 0; i < n_own; i++)
            own_before[i] = e->scope->bindings[i]->is_linear_consumed;
    }
    /* Elaborate the body (forms 1..n as one implicit do) */
    Expr *body = elab_implicit_do(e, call, 1);
    if (!body) return NULL;
    for (uint32_t i = 0; i < n_own && i < e->scope->n; i++) {
        Binding *ob = e->scope->bindings[i];
        if (!ob->is_linear || own_before[i] || !ob->is_linear_consumed) continue;
        if (ob->is_linear_deferred) {
            diag_emit_with_code(DIAG_ERROR, call->span,
                TUR_E0101_LINEAR_USE_AFTER_CONSUME,
                "linear value '%s' is consumed by an earlier defer of this scope",
                ob->name->name);
            return NULL;
        }
        ob->is_linear_consumed = false;
        ob->is_linear_deferred = true;
        ob->linear_defer_span  = call->span;
    }

    /* v1 lowering: Collect free variables (captures) for thunk lifting.
     * Per effects-plan.md §6.10.1, defers are entries in a list-on-frame.
     * For defers that reference local variables, we need to capture them
     * in an env struct (same pattern as closures in Phase 3).
     * 
     * For defer thunks (unlike closure thunks), there are no "params" — all
     * non-global bindings referenced in the defer body need to be captured
     * since the thunk is a separate function at file scope.
     * We pass empty params to collect_free_vars so all non-global bindings
     * are treated as free variables (captures). */
    Binding **captures = NULL;
    uint8_t n_captures = 0;
    
    /* Collect free variables in the defer body - pass empty params
     * so all non-global bindings are captured */
    uint32_t n_free = 0;
    Binding **free_vars = collect_free_vars(body, NULL, 0, NULL, 0, &n_free);
    
    if (n_free > 0) {
        /* Store captures in the defer expression (arena-allocated, lives for compilation) */
        captures = (Binding **)arena_alloc(e->arena, n_free * sizeof(Binding *));
        memcpy(captures, free_vars, n_free * sizeof(Binding *));
        n_captures = (uint8_t)n_free;
    }
    
    free(free_vars);
    
    /* Create EX_DEFER expression with capture info */
    Expr *out = expr_new(e->arena, EX_DEFER, TYPE_NIL, call->span);
    out->as.defer_.body = body;
    out->as.defer_.captures = captures;
    out->as.defer_.n_captures = n_captures;
    return out;
}

/* Phase 3/4: return — (return) or (return expr)
 * Early return from a function, firing all defers in the scope chain.
 * 
 * Grammar: (return) or (return expr)
 * The return value type must match the function's return type.
 * 
 * Per effects-plan.md §6.10: "return: walk every enclosing frame, fire defers 
 * per frame, then function-exit." The codegen emits tur_frame_fire_chain to 
 * walk the parent chain and fire all defers before returning.
 */
/* proper-tail-calls T1 (docs/archive/proper-tail-calls-plan.md, T-D1):
 * `(^tailcall <call>)`, or its prefix spelling `^tailcall <call>`.
 *
 * The annotation carries no semantics -- it elaborates to the call itself,
 * unchanged -- it only turns "did this become a tail call?" into a question the
 * compiler answers.  The check lives in the emitter (emit_fns.c), next to the
 * `tco_mark` / `emit_tail` pair that decides it, so the annotation and the
 * lowering cannot drift apart; here we only mark the node.
 *
 * An ascription between the marker and the call is transparent: `^tailcall`
 * binds to the call underneath it, which is where the tail position is. */
Expr *elab_tailcall(Elab *e, const Form *call) {
    if (call->as.list.len != 2) {
        diag_emit_with_code(DIAG_ERROR, call->span, TUR_E0716_TAILCALL_NOT_TAIL,
                            "`^tailcall` takes exactly one call: "
                            "`^tailcall (f x)`");
        return NULL;
    }
    /* owned-containers-plan P6: a call through a place under `^tailcall`
     * cannot be counted (elab_owned_place_rewrite_call). */
    const Form *saved_tail = g_ov_place_tail_form;
    g_ov_place_tail_form = call->as.list.items[1];
    Expr *inner = elab_form(e, call->as.list.items[1]);
    g_ov_place_tail_form = saved_tail;
    if (!inner) return NULL;

    Expr *target = inner;
    while (target->kind == EX_ASCRIBE) target = target->as.ascribe_.inner;
    /* T6 (T-D6): a DYNAMIC call -- a call through an `any` in the dynamic
     * dialect -- is a call too, and in tail position it bounces to a
     * trampoline, so the annotation asks the same question of it. */
    if (target->kind == EX_DYN_CALL) {
        target->as.dyn_call_.wants_tailcall = true;
        return inner;
    }
    if (target->kind != EX_CALL) {
        diag_emit_with_code(DIAG_ERROR, call->span, TUR_E0716_TAILCALL_NOT_TAIL,
                            "`^tailcall` must annotate a function call; "
                            "a tail call is a call, and there is nothing here "
                            "to place in tail position");
        return NULL;
    }
    target->as.call_.wants_tailcall = true;
    return inner;
}

Expr *elab_return(Elab *e, const Form *call) {
    /* return is only valid inside function bodies */
    if (e->scope == &e->global) {
        diag_emit(DIAG_ERROR, call->span,
                  "return is not allowed at module top level");
        return NULL;
    }
    
    /* Check number of arguments */
    if (call->as.list.len > 2) {
        diag_emit(DIAG_ERROR, call->span,
                  "return takes at most one argument: (return) or (return expr)");
        return NULL;
    }
    
    Expr *value = NULL;
    if (call->as.list.len == 2) {
        /* (return expr) */
        /* return-value-typed-by-enclosing-argument: the value goes to the
         * function's caller, not to whatever the `return` sits inside.  A
         * `(? r)` written as a call argument lowers to a `return` there, and
         * elaborating its `(Err ...)` under the CALLEE's parameter type built
         * the untyped carrier, so the function returned an int64 where its
         * `(Result T E)` struct was declared (a C type error). */
        Type *saved_expected = e->expected_type;
        e->expected_type = e->ret_expected_type;
        value = elab_form(e, call->as.list.items[1]);
        e->expected_type = saved_expected;
        if (!value) return NULL;

        /* Phase 11: returning a move-only binding transfers ownership (an rc
         * global or borrow is cloned instead, below). */
        if (value->kind == EX_VAR && type_is_move(value->as.var.binding->type) &&
            !elab_rc_shared_view_var(value)) {
            binding_mark_moved(value->as.var.binding, value->span);
        }
        /* byvalue-recursive-shared-copies-leak: a result is owned by the
         * caller, so a shared view returned here is cloned. */
        value = elab_own_byval_copy(e, value, NULL);
        /* The enclosing function's `:post` / refined return, which the
         * whole-body wrap cannot see a `return` reach. */
        value = rt_check_returned_value(e, value, call->span);
    }
    
    /* Create EX_RETURN expression */
    /* The type will be determined by the function's return type during type checking.
     * For now, use the value's type or NIL if no value. */
    Type return_type = value ? value->type : TYPE_NIL;
    Expr *out = expr_new(e->arena, EX_RETURN, return_type, call->span);
    out->as.return_.value = value;
    out->as.return_.moved = NULL;
    out->as.return_.n_moved = 0;
    /* Which Drop-owning locals this path has already handed on -- see
     * return_.moved.  Two passes: count, then fill.
     *
     * A `ref<T>` local is on the list under the two flags its let reads to
     * decide the scope-exit `drop!` (elab_let: is_moved, is_linear_consumed).
     * The let decides once, after the whole body, so a ref handed on only on
     * the path that returns here still has its drop pending at this `return`
     * -- which then freed it a second time
     * (docs/archive/ref-moved-in-if-without-else-double-frees.md). */
    for (int pass = 0; pass < 2; pass++) {
        uint32_t n = 0;
        for (const Scope *cur = e->scope; cur && cur != &e->global; cur = cur->parent) {
            for (uint32_t i = 0; i < cur->n; i++) {
                Binding *b = cur->bindings[i];
                bool gone;
                if (b->scope_drop_inst)
                    gone = elab_path_consumed(b, false, b->is_moved, USAGE_UNUSED,
                                              b->usage_state);
                else
                    gone = b->type.kind == TY_REF &&
                           (b->is_moved || b->is_linear_consumed);
                if (!gone) continue;
                if (pass == 1) out->as.return_.moved[n] = b;
                n++;
            }
        }
        if (n == 0) break;
        if (pass == 0)
            out->as.return_.moved =
                (Binding **)arena_alloc(e->arena, n * sizeof(Binding *));
        else
            out->as.return_.n_moved = n;
    }
    /* early-return-before-later-consume-leaks: and which ones it still owns
     * -- the same two kinds, not yet handed on.  Only this function's own:
     * a `return` in a lambda leaves the lambda, and the enclosing function's
     * locals are not its to release. */
    for (int pass = 0; pass < 2; pass++) {
        uint32_t n = 0;
        for (const Scope *cur = e->scope;
             cur && cur != &e->global && cur != e->fn_entry_outer_scope;
             cur = cur->parent) {
            for (uint32_t i = 0; i < cur->n; i++) {
                Binding *b = cur->bindings[i];
                bool owns;
                if (b->scope_drop_inst)
                    owns = !elab_path_consumed(b, false, b->is_moved, USAGE_UNUSED,
                                               b->usage_state);
                else
                    owns = b->type.kind == TY_REF && !b->is_moved &&
                           !b->is_linear_consumed;
                if (!owns) continue;
                if (pass == 1) out->as.return_.owned[n] = b;
                n++;
            }
        }
        if (n == 0) break;
        if (pass == 0)
            out->as.return_.owned =
                (Binding **)arena_alloc(e->arena, n * sizeof(Binding *));
        else
            out->as.return_.n_owned = n;
    }
    if (out->as.return_.n_owned > 0) {
        if (e->n_ret_log == e->cap_ret_log) {
            uint32_t cap = e->cap_ret_log ? e->cap_ret_log * 2 : 32;
            Expr **grown = (Expr **)arena_alloc(e->arena, cap * sizeof(Expr *));
            if (e->n_ret_log)
                memcpy(grown, e->ret_log, e->n_ret_log * sizeof(Expr *));
            e->ret_log = grown;
            e->cap_ret_log = cap;
        }
        e->ret_log[e->n_ret_log++] = out;
    }
    return out;
}

/* `(drop! b)` for a `ref<T>` local: the release a let appends at scope exit. */
static Expr *elab_ref_drop_call(Elab *e, Binding *b, Span span) {
    const BuiltinSpec *spec = builtin_lookup(e->sym_drop, b->type, 1);
    if (!spec) return NULL;
    Expr *var_expr = expr_new(e->arena, EX_VAR, b->type, span);
    var_expr->as.var.binding = b;
    Expr *drop_call = expr_new(e->arena, EX_BUILTIN, TYPE_NIL, span);
    drop_call->as.builtin.spec = spec;
    drop_call->as.builtin.n = 1;
    drop_call->as.builtin.args = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
    drop_call->as.builtin.args[0] = var_expr;
    return drop_call;
}

static bool binding_in(Binding *const *v, uint32_t n, const Binding *b) {
    for (uint32_t i = 0; i < n; i++)
        if (v[i] == b) return true;
    return false;
}

/* Record that `ret` releases `b` itself: the drop call joins owed_drops, and
 * `b` joins `moved` so a scope-exit drop still pending at this `return` is not
 * run for it as well. */
static void return_owes_drop(Elab *e, Expr *ret, Binding *b, Expr *drop_call) {
    uint32_t n = ret->as.return_.n_owed;
    Expr **owed = (Expr **)arena_alloc(e->arena, (n + 1) * sizeof(Expr *));
    if (n) memcpy(owed, ret->as.return_.owed_drops, n * sizeof(Expr *));
    owed[n] = drop_call;
    ret->as.return_.owed_drops = owed;
    ret->as.return_.n_owed = n + 1;
    if (binding_in(ret->as.return_.moved, ret->as.return_.n_moved, b)) return;
    uint32_t m = ret->as.return_.n_moved;
    Binding **mv = (Binding **)arena_alloc(e->arena, (m + 1) * sizeof(Binding *));
    if (m) memcpy(mv, ret->as.return_.moved, m * sizeof(Binding *));
    mv[m] = b;
    ret->as.return_.moved = mv;
    ret->as.return_.n_moved = m + 1;
}

/* return-in-let-init-skips-earlier-drops: `ret` runs `drop_call` before it
 * leaves (owed_drops), for an owner whose scope drop is not pending yet. */
void elab_return_owe(Elab *e, Expr *ret, Expr *drop_call) {
    if (!ret || ret->kind != EX_RETURN || !drop_call) return;
    uint32_t n = ret->as.return_.n_owed;
    for (uint32_t i = 0; i < n; i++)
        if (ret->as.return_.owed_drops[i] == drop_call) return;
    Expr **owed = (Expr **)arena_alloc(e->arena, (n + 1) * sizeof(Expr *));
    if (n) memcpy(owed, ret->as.return_.owed_drops, n * sizeof(Expr *));
    owed[n] = drop_call;
    ret->as.return_.owed_drops = owed;
    ret->as.return_.n_owed = n + 1;
}

void elab_returns_release(Elab *e, uint32_t log_start, Binding *b, Span span) {
    elab_returns_release_upto(e, log_start, e->n_ret_log, b, span);
}

/* elab_returns_release over the returns logged in [log_start, log_end). */
void elab_returns_release_upto(Elab *e, uint32_t log_start, uint32_t log_end, Binding *b,
                               Span span) {
    for (uint32_t i = log_start; i < log_end && i < e->n_ret_log; i++) {
        Expr *ret = e->ret_log[i];
        if (!binding_in(ret->as.return_.owned, ret->as.return_.n_owned, b)) continue;
        /* Handed on by the value, or already released here by a join. */
        if (binding_in(ret->as.return_.moved, ret->as.return_.n_moved, b)) continue;
        Expr *drop_call;
        if (b->scope_drop_inst)
            drop_call = elab_drop_glue_defer(e, b, b->scope_drop_inst, span)
                            ->as.defer_.body;
        else if (b->type.kind == TY_REF)
            drop_call = elab_ref_drop_call(e, b, span);
        else
            drop_call = NULL;
        if (!drop_call) continue;
        return_owes_drop(e, ret, b, drop_call);
    }
}

/* Phase R1: ? operator — (? expr)
 *
 * Lowers to:
 *   (let [__q_N expr]
 *     (if (err? __q_N)
 *         (return (err (err-val __q_N)))
 *         (ok-val __q_N)))
 *
 * Requires `err?`, `err`, `err-val`, and `ok-val` to be in scope (the fixture
 * defines these alongside the result-shaped type).  Must appear inside a
 * function body.  The if branches have types `!` (from `return`) and the
 * unwrapped ok type; `elab_if` accepts NEVER as compatible with any type and
 * propagates the other branch's type as the result.
 */
static Form *question_call1(Elab *e, Span span, Form *f, Form *a) {
    Form *items[2] = { f, a };
    return form_list(e->arena, span, items, 2);
}

/* The static type of a `?` operand when it is a typed `Result` / `Option`:
 * "Result", "Option", or NULL (anything else, or not known without elaborating
 * it).  Only a variable and a call of a named function are read -- the operand
 * is elaborated once, by the lowering. */
static const char *question_operand_sum(Elab *e, const Form *inner) {
    Type t;
    memset(&t, 0, sizeof t);
    t.kind = TY_UNKNOWN;
    if (inner->tag == F_SYM) {
        Binding *b = scope_lookup(e->scope, inner->as.sym);
        if (b) t = b->type;
    } else if (inner->tag == F_LIST && inner->as.list.len >= 1 &&
               inner->as.list.items[0]->tag == F_SYM) {
        Binding *b = scope_lookup(e->scope, inner->as.list.items[0]->as.sym);
        if (b && b->type.kind == TY_FN && b->type.as.fn.result_full_type)
            t = *b->type.as.fn.result_full_type;
    }
    /* `(Result int cstr)` is an application: peel it to the constructor's ADT. */
    while (t.kind == TY_APP && t.as.app.fn) t = *t.as.app.fn;
    if (t.kind != TY_ADT || !t.as.adt_.def || !t.as.adt_.def->name) return NULL;
    if (strcmp(t.as.adt_.def->name, "Result") == 0) return "Result";
    if (strcmp(t.as.adt_.def->name, "Option") == 0) return "Option";
    return NULL;
}

Expr *elab_question(Elab *e, const Form *call) {
    if (e->fn_body_depth == 0) {
        diag_emit(DIAG_ERROR, call->span,
                  "? operator is only allowed inside a function body");
        return NULL;
    }
    if (call->as.list.len != 2) {
        diag_emit(DIAG_ERROR, call->span,
                  "? operator requires exactly one argument: (? expr)");
        return NULL;
    }

    Form *inner = call->as.list.items[1];
    Span span = call->span;

    /* R1: reject a `?` applied to a literal scalar up front.  A literal can
     * never be a Result value, and -- being a literal -- it can never be a
     * moved-from binding, so inspecting it here is side-effect free (no risk
     * of double-evaluating an owned operand).  Computed non-Result operands
     * are still caught downstream by the TUR-E0001 arg-type check on
     * __tur-q-is-err?; this branch just gives the canonical mistake a clearer,
     * `?`-specific message. */
    switch (inner->tag) {
        case F_INT: case F_FLOAT: case F_BOOL:
        case F_NIL: case F_STR: case F_KEYWORD: {
            const char *what =
                inner->tag == F_INT     ? "int"     :
                inner->tag == F_FLOAT   ? "float"   :
                inner->tag == F_BOOL    ? "bool"    :
                inner->tag == F_STR     ? "cstr"    :
                inner->tag == F_KEYWORD ? "keyword" : "nil";
            diag_emit_with_code(DIAG_ERROR, inner->span, TUR_E0001_TYPE_MISMATCH,
                                "? operator requires a Result value, got %s", what);
            return NULL;
        }
        default:
            break;
    }

    /* Fresh symbol __q_N to avoid multiple evaluation of expr. */
    char q_name[32];
    snprintf(q_name, sizeof(q_name), "__q_%u", e->next_gensym_id++);
    const Symbol *q_sym = symtab_intern(e->st,
        strslice(q_name, (uint32_t)strlen(q_name)));
    Form *q_sym_f = form_sym(e->arena, span, q_sym);

    /* A operand statically typed `(Result T E)` or `(Option T)` -- the language's
     * own by-value sums -- lowers to a `match` on it.  The helpers below read the
     * layout of the old pointer-carried Result (`struct { int tag; int64_t
     * payload; } *`), so a typed value failed their `ptr<void>` argument check
     * and `?` could not be used on the type error-handling-guide documents it
     * for.  The match is plain Turmeric, so it runs under --interpret too.
     *
     * (match e (Ok __qv) __qv (Err __qe) (return (Err __qe))), or
     * (match e (Some __qv) __qv (None) (return (None))).  The `return` arm is
     * TY_NEVER and joins with the other.  A `match` arm that binds the
     * payload is also what the owned pass reads as handing it out
     * (owned-question-payload-leaks): an `if` over `ok-val` of a `let`-bound
     * copy left the payload to nobody. */
    {
        const char *kind = question_operand_sum(e, inner);
        if (kind) {
            bool is_res = strcmp(kind, "Result") == 0;
            #define QSYM(n) form_sym(e->arena, span, intern_cstr(e->st, (n)))
            char v_name[32], e_name[32];
            snprintf(v_name, sizeof v_name, "__qv_%u", e->next_gensym_id++);
            snprintf(e_name, sizeof e_name, "__qe_%u", e->next_gensym_id++);
            Form *qv = QSYM(v_name);
            Form *ok_pat = question_call1(e, span, QSYM(is_res ? "Ok" : "Some"), qv);
            Form *fail_pat, *fail_val;
            if (is_res) {
                Form *qe = QSYM(e_name);
                fail_pat = question_call1(e, span, QSYM("Err"), qe);
                fail_val = question_call1(e, span, QSYM("Err"), qe);
            } else {
                Form *_n[1] = { QSYM("None") };
                fail_pat = form_list(e->arena, span, _n, 1);
                Form *_n2[1] = { QSYM("None") };
                fail_val = form_list(e->arena, span, _n2, 1);
            }
            Form *ret_f = question_call1(e, span, form_sym(e->arena, span, e->sym_return),
                                         fail_val);
            Form *mi[6] = { form_sym(e->arena, span, e->sym_match), inner, ok_pat, qv,
                            fail_pat, ret_f };
            #undef QSYM
            (void)q_sym_f;
            return elab_form(e, form_list(e->arena, span, mi, 6));
        }
        /* Any other compound operand -- an `if`, a `match`, a `let`, a call of a
         * local lambda -- has a type only once it is elaborated, so bind it
         * first: (let [__q_N inner] (? __q_N)).  The inner `?` reads the
         * local's type, so a typed Result/Option takes the `match` above and
         * the old pointer-carried Result still reaches the helpers below; the
         * operand is elaborated once either way.  Before, such an operand
         * always went to the helpers, whose `ptr<void>` check refused a typed
         * value (TUR-E0001 on `(? (if c (f) (g)))`). */
        if (inner->tag == F_LIST) {
            Form *qi[2] = { form_sym(e->arena, span, e->sym_question), q_sym_f };
            Form *bv[2] = { q_sym_f, inner };
            Form *li[3] = { form_sym(e->arena, span, e->sym_let),
                            form_vec(e->arena, span, bv, 2),
                            form_list(e->arena, span, qi, 2) };
            return elab_form(e, form_list(e->arena, span, li, 3));
        }
    }

    /* The ? lowering routes through two stdlib helpers --
     * __tur-q-is-err? and __tur-q-ok-val (defined in stdlib/result.tur) --
     * that wrap the unsafe err? / ok-val calls inside (unsafe ...). This
     * keeps the unsafe audit surface for ? to a single pair of named
     * functions and means user call sites of ? do not need their own
     * (unsafe ...) wrapper. Update both lowering and the stdlib helpers
     * together if the internal result representation changes. */
    const Symbol *sym_is_err = symtab_intern(e->st,
        strslice("__tur-q-is-err?", 15));
    const Symbol *sym_ok_val = symtab_intern(e->st,
        strslice("__tur-q-ok-val", 14));

    Form *is_err_f  = form_sym(e->arena, span, sym_is_err);
    Form *ok_val_f  = form_sym(e->arena, span, sym_ok_val);
    Form *if_f      = form_sym(e->arena, span, e->sym_if);
    Form *let_f     = form_sym(e->arena, span, e->sym_let);
    Form *return_f  = form_sym(e->arena, span, e->sym_return);

    /* (__tur-q-is-err? __q) */
    Form *test_items[2] = { is_err_f, q_sym_f };
    Form *test_form = form_list(e->arena, span, test_items, 2);

    /* (return __q) -- __q is already the err Result; propagate it as-is. */
    Form *return_items[2] = { return_f, q_sym_f };
    Form *return_form = form_list(e->arena, span, return_items, 2);

    /* (__tur-q-ok-val __q) */
    Form *ok_val_items[2] = { ok_val_f, q_sym_f };
    Form *ok_val_form = form_list(e->arena, span, ok_val_items, 2);

    /* (if (__tur-q-is-err? __q) (return __q) (__tur-q-ok-val __q)) */
    Form *if_items[4] = { if_f, test_form, return_form, ok_val_form };
    Form *if_form = form_list(e->arena, span, if_items, 4);

    /* (let [__q expr] if_form) */
    Form *bind_vec_items[2] = { q_sym_f, inner };
    Form *bind_vec = form_vec(e->arena, span, bind_vec_items, 2);
    Form *let_items[3] = { let_f, bind_vec, if_form };
    Form *let_form = form_list(e->arena, span, let_items, 3);

    return elab_form(e, let_form);
}

/* Phase 12: Borrow traits */

/* Elaborate (set! (@ r) value) - mutation through a mutable borrow.
 *
 * Called when elab_set detects a deref-assignment target: (set! (@ r) value).
 * Only &mut T is allowed as the borrow; &T produces an immutable-borrow diagnostic.
 */
static Expr *elab_set_deref(Elab *e, const Form *call, const Form *deref_form) {
    /* Elaborate the borrow expression r */
    Expr *ref = elab_form(e, deref_form->as.list.items[1]);
    if (!ref) return NULL;

    /* Must be &mut T */
    if (ref->type.kind == TY_REF_IMMUT) {
        diag_emit(DIAG_ERROR, deref_form->span,
                  "cannot assign through immutable borrow; use `&mut T` for mutation");
        return NULL;
    }
    if (ref->type.kind != TY_REF_MUT) {
        diag_emit(DIAG_ERROR, deref_form->span,
                  "set! via @ requires a &mut T borrow, got %s",
                  type_name(ref->type));
        return NULL;
    }

    /* Elaborate the value */
    Expr *value = elab_form(e, call->as.list.items[2]);
    if (!value) return NULL;

    /* Type-check: value must match the inner type -- the borrow's full
     * target when it recorded one: a `&mut (Vec int)` targets a type
     * application, whose bare kind no value's type equals. */
    Type inner_type = ref->type.as.ref_borrow.target_full
                          ? *ref->type.as.ref_borrow.target_full
                          : type_from_kind(ref->type.as.ref_borrow.target);
    if (!type_eq(value->type, inner_type)) {
        diag_emit(DIAG_ERROR, value->span,
                  "set! type mismatch: cannot assign %s through &mut %s borrow",
                  type_name(value->type), type_name(inner_type));
        return NULL;
    }

    Expr *out = expr_new(e->arena, EX_SET_DEREF, TYPE_NIL, call->span);
    out->as.set_deref_.ref = ref;
    out->as.set_deref_.value = value;
    return out;
}

/* GF1: Walk an elaborated expression tree and collect all EX_LET bindings.
 * Used to find yield-live variables for generator struct field promotion. */
static void collect_let_bindings_walk(const Expr *body,
                                      Binding ***out_arr, uint32_t *n_out,
                                      uint32_t *cap_out) {
    if (!body) return;
    const Expr **stk = (const Expr **)malloc(256 * sizeof(const Expr *));
    int sp = 0;
    stk[sp++] = body;
    while (sp > 0) {
        const Expr *cur = stk[--sp];
        if (!cur) continue;
        switch (cur->kind) {
            case EX_LET:
                for (uint32_t i = 0; i < cur->as.let_.n; i++) {
                    Binding *b = cur->as.let_.bindings[i].binding;
                    if (b) {
                        if (*n_out >= *cap_out) {
                            *cap_out = *cap_out ? *cap_out * 2 : 8;
                            *out_arr = (Binding **)realloc(*out_arr, *cap_out * sizeof(Binding *));
                        }
                        (*out_arr)[(*n_out)++] = b;
                        if (cur->as.let_.bindings[i].init)
                            stk[sp++] = cur->as.let_.bindings[i].init;
                    }
                }
                if (cur->as.let_.body) stk[sp++] = cur->as.let_.body;
                break;
            case EX_IF:
                if (cur->as.if_.cond)         stk[sp++] = cur->as.if_.cond;
                if (cur->as.if_.then_)        stk[sp++] = cur->as.if_.then_;
                if (cur->as.if_.else_or_null) stk[sp++] = cur->as.if_.else_or_null;
                break;
            case EX_DO:
                for (uint32_t i = 0; i < cur->as.do_.n; i++)
                    stk[sp++] = cur->as.do_.items[i];
                break;
            case EX_WHILE:
                stk[sp++] = cur->as.while_.cond;
                stk[sp++] = cur->as.while_.body;
                break;
            case EX_YIELD:
                if (cur->as.yield_.value) stk[sp++] = cur->as.yield_.value;
                break;
            case EX_CALL:
                for (uint32_t i = 0; i < cur->as.call_.n_args; i++)
                    stk[sp++] = cur->as.call_.args[i];
                break;
            case EX_RETURN:
                if (cur->as.return_.value) stk[sp++] = cur->as.return_.value;
                break;
            default:
                break;
        }
    }
    free(stk);
}

/* CF5: recursively scan a Form tree for any reference to a given symbol. */
static bool form_contains_sym(const Form *f, const Symbol *sym) {
    if (!f) return false;
    if (f->tag == F_SYM) return f->as.sym == sym;
    if (f->tag == F_LIST || f->tag == F_VEC || f->tag == F_MAP || f->tag == F_SET) {
        for (uint32_t i = 0; i < f->as.list.len; i++)
            if (form_contains_sym(f->as.list.items[i], sym)) return true;
    }
    return false;
}

/* GF1: (gen [] body...) -- create a generator expression.
 *
 * The form (gen [] body) compiles to a heap-allocated C state-machine struct
 * with a _next function.  All let bindings in the body are promoted to struct
 * fields (conservative yield-live analysis).  Captures (free variables) are
 * passed to the _create function and stored in the struct. */
static bool gen_sets_binding(const Expr *x, const Binding *b);
static bool gen_sets_binding_visit(const Expr *c, void *ud) {
    return gen_sets_binding(c, (const Binding *)ud);
}
/* Does `x` assign `b` (outside nested closures)? */
static bool gen_sets_binding(const Expr *x, const Binding *b) {
    if (!x) return false;
    if (x->kind == EX_SET && x->as.set_.target == b) return true;
    return cps_visit_children(x, gen_sets_binding_visit, (void *)b);
}

Expr *elab_gen(Elab *e, const Form *call) {
    if (call->as.list.len < 3) {
        diag_emit(DIAG_ERROR, call->span,
                  "gen requires a capture vector and at least one body form: (gen [] body)");
        return NULL;
    }
    /* v1: no nested generators */
    if (e->gen_ctx) {
        diag_emit(DIAG_ERROR, call->span,
                  "nested generators are not supported in v1");
        return NULL;
    }

    Form *cap_vec = call->as.list.items[1];
    if (cap_vec->tag != F_VEC) {
        diag_emit(DIAG_ERROR, cap_vec->span,
                  "gen second argument must be an empty capture vector []");
        return NULL;
    }
    if (cap_vec->as.list.len != 0) {
        diag_emit(DIAG_ERROR, cap_vec->span,
                  "gen capture vector must be empty in v1 (captures are computed automatically)");
        return NULL;
    }

    /* Generate unique struct/fn names */
    uint32_t gen_id = e->gen_counter++;
    const char *fn_name_raw = e->current_fn_name ? e->current_fn_name->name : "top";
    /* Mangle fn_name to a valid C identifier: replace hyphens/slashes/dots with '_'. */
    size_t fn_name_len = strlen(fn_name_raw);
    char *fn_name_buf = (char *)alloca(fn_name_len + 1);
    for (size_t _i = 0; _i < fn_name_len; _i++) {
        char _c = fn_name_raw[_i];
        fn_name_buf[_i] = ((_c >= 'a' && _c <= 'z') || (_c >= 'A' && _c <= 'Z') ||
                           (_c >= '0' && _c <= '9') || _c == '_') ? _c : '_';
    }
    fn_name_buf[fn_name_len] = '\0';
    const char *fn_name = fn_name_buf;

    GenDef *def = (GenDef *)arena_alloc(e->arena, sizeof(GenDef));
    memset(def, 0, sizeof(GenDef));
    snprintf(def->struct_name, sizeof(def->struct_name), "__gen_%s_%u_t", fn_name, gen_id);
    snprintf(def->next_fn,     sizeof(def->next_fn),    "__gen_%s_%u_next", fn_name, gen_id);
    snprintf(def->create_fn,   sizeof(def->create_fn),  "__gen_%s_%u_create", fn_name, gen_id);

    /* CF5: detect recursive generator -- enclosing function calls itself in body. */
    bool gen_is_recursive = false;
    if (e->current_fn_name) {
        for (uint32_t i = 2; i < call->as.list.len; i++) {
            if (form_contains_sym(call->as.list.items[i], e->current_fn_name)) {
                gen_is_recursive = true;
                break;
            }
        }
    }

    /* Push gen context */
    GenContext gctx;
    memset(&gctx, 0, sizeof(gctx));
    gctx.parent = e->gen_ctx;
    gctx.is_recursive = gen_is_recursive;
    e->gen_ctx = &gctx;

    /* Push a new scope for the gen body */
    Scope body_scope;
    scope_init(&body_scope, e->scope);
    e->scope = &body_scope;

    /* Elaborate body forms */
    uint32_t n_body = call->as.list.len - 2;
    Expr *body_expr = NULL;
    if (n_body == 1) {
        body_expr = elab_form(e, call->as.list.items[2]);
    } else {
        Expr **items = (Expr **)arena_alloc(e->arena, n_body * sizeof(Expr *));
        for (uint32_t i = 0; i < n_body; i++) {
            items[i] = elab_form(e, call->as.list.items[i + 2]);
            if (!items[i]) {
                e->scope = body_scope.parent;
                e->gen_ctx = gctx.parent;
                return NULL;
            }
        }
        body_expr = expr_new(e->arena, EX_DO, items[n_body-1]->type, call->span);
        body_expr->as.do_.items = items;
        body_expr->as.do_.n     = n_body;
    }
    if (!body_expr) {
        e->scope = body_scope.parent;
        e->gen_ctx = gctx.parent;
        return NULL;
    }

    /* Pop scope and gen context */
    e->scope   = body_scope.parent;
    e->gen_ctx = gctx.parent;

    def->n_yield_points = gctx.n_yields;
    def->element_kind   = gctx.element_kind_set ? gctx.element_kind : TY_INT;
    def->body           = body_expr;

    /* Collect free variables (captures) from the elaborated body */
    uint32_t n_caps = 0;
    Binding **caps = collect_free_vars(body_expr, NULL, 0, NULL, 0, &n_caps);
    def->captures   = caps ? (Binding **)arena_alloc(e->arena, n_caps * sizeof(Binding *)) : NULL;
    if (def->captures && caps)
        memcpy(def->captures, caps, n_caps * sizeof(Binding *));
    free(caps);
    def->n_captures = n_caps;

    /* The state struct holds a COPY of every captured variable.  A `^mut`
     * of a type cell_elem_type_ok accepts -- a number, a container, a
     * closure, an rc, a struct or sum of those -- is already a shared cell by
     * now (elab_let_mut_to_cell), so only a captured `^mut` of another type
     * (a bare `ref`, a pointer) reaches here; assigning it would change the
     * generator's copy and nothing else, so it is refused. */
    for (uint32_t ci = 0; ci < n_caps; ci++) {
        const Binding *cb = def->captures[ci];
        if (cb && cb->is_mut && gen_sets_binding(body_expr, cb)) {
            diag_emit(DIAG_ERROR, call->span,
                      "gen body assigns the captured ^mut variable '%s' of type %s: "
                      "a generator keeps its own copy of what it captures, so the "
                      "assignment would never reach the variable (a ^mut number, "
                      "container, closure, rc, or struct or sum of those is "
                      "shared with a gen; a bare ref or pointer is not -- hold "
                      "the state in a struct or vector the gen mutates through)",
                      cb->name ? cb->name->name : "?", type_name(cb->type));
            return NULL;
        }
    }

    /* Collect all let bindings for struct field promotion */
    Binding **let_binds  = NULL;
    uint32_t  n_let      = 0;
    uint32_t  cap_let    = 0;
    collect_let_bindings_walk(body_expr, &let_binds, &n_let, &cap_let);

    /* Build struct_bindings = captures ++ let_bindings (de-duplicated) */
    uint32_t total = n_caps + n_let;
    Binding **sb = NULL;
    uint32_t n_sb = 0;
    if (total > 0) {
        sb = (Binding **)arena_alloc(e->arena, total * sizeof(Binding *));
        /* Add captures first */
        for (uint32_t i = 0; i < n_caps; i++) sb[n_sb++] = def->captures[i];
        /* Add let bindings (skip if already in captures) */
        for (uint32_t i = 0; i < n_let; i++) {
            bool dup = false;
            for (uint32_t j = 0; j < n_caps; j++) {
                if (def->captures[j] == let_binds[i]) { dup = true; break; }
            }
            if (!dup) sb[n_sb++] = let_binds[i];
        }
    }
    free(let_binds);
    def->struct_bindings   = sb;
    def->n_struct_bindings = n_sb;

    /* Build result type: TY_GENERATOR */
    Type gen_type;
    memset(&gen_type, 0, sizeof(gen_type));
    if (gctx.element_kind_set) {
        /* generator-type-plan: the generator's type carries the first yield's
         * full type, so a struct element reads back as that struct and a
         * `(Generator T)` parameter can be checked against it. */
        gen_type = type_generator(e->arena, gctx.element_type);
    } else {
        gen_type.kind = TY_GENERATOR;
        gen_type.copy_kind = CK_COPY;
        gen_type.hkt_kind  = KIND_STAR;
    }
    gen_type.as.generator_.element_kind = def->element_kind;
    gen_type.as.generator_.element_tyvar = gctx.element_tyvar;

    Expr *out = expr_new(e->arena, EX_GEN, gen_type, call->span);
    out->as.gen_.def = def;
    return out;
}

/* GF1: (yield expr) -- yield a value inside a gen body. */
/* Yield payloads that share a carrier: every integer width reads back through
 * the same 64-bit word, so they may mix; any other kind must match the first
 * yield exactly. */
static int gen_yield_family(TypeKind k) {
    switch (k) {
        case TY_INT: case TY_INT64: case TY_UINT64: case TY_INT32:
        case TY_UINT32: case TY_INT16: case TY_UINT16: case TY_INT8:
        case TY_UINT8:
            return -1;
        case TY_FLOAT: case TY_FLOAT64:
            return -2;
        default:
            return (int)k;
    }
}

Expr *elab_yield(Elab *e, const Form *call) {
    if (!e->gen_ctx) {
        if (e->gen_hidden_by_fn)
            diag_emit(DIAG_ERROR, call->span,
                      "'yield' inside a 'fn' literal: the fn is its own function, "
                      "not part of the enclosing 'gen' body, so there is no generator "
                      "for it to suspend; yield from the gen body itself");
        else
            diag_emit(DIAG_ERROR, call->span,
                      "yield is only valid inside a gen body");
        return NULL;
    }
    /* CF5 (TUR-E0702): yield inside a match arm is unsupported in v1. */
    if (e->in_match_arm) {
        diag_emit_with_code(DIAG_ERROR, call->span, TUR_E0702_YIELD_IN_MATCH_ARM,
            "'yield' is not supported inside a 'match' arm (1.0 limitation); "
            "this requires the post-1.0 CPS pass.");
        return NULL;
    }
    /* CF5 (TUR-E0703): yield inside a recursive generator is unsupported in v1. */
    if (e->gen_ctx->is_recursive) {
        diag_emit_with_code(DIAG_ERROR, call->span, TUR_E0703_YIELD_IN_RECURSIVE_GEN,
            "'yield' is not supported inside a recursive generator (1.0 limitation); "
            "this requires the post-1.0 CPS pass.");
        return NULL;
    }
    if (call->as.list.len != 2) {
        diag_emit(DIAG_ERROR, call->span,
                  "yield requires exactly one argument: (yield expr)");
        return NULL;
    }
    Expr *value = elab_form(e, call->as.list.items[1]);
    if (!value) return NULL;

    /* Later yields must carry the first yield's type: the generator's element
     * is read back as that one kind, so another kind would be reinterpreted
     * (2.5 read as an int printed its bit pattern). */
    if (e->gen_ctx->element_kind_set) {
        TypeKind first = e->gen_ctx->element_kind;
        TypeKind now   = value->type.kind;
        /* generator-type-plan: a struct / ADT / container element is read
         * back at the first yield's full type, so the kind agreeing is not
         * enough -- a `P` then a `Q` would read the `Q` as a `P`. */
        bool full_differs =
            first == now &&
            (now == TY_ADT || now == TY_STRUCT || now == TY_APP) &&
            !type_eq(e->gen_ctx->element_type, value->type);
        if (first != TY_TYVAR && now != TY_TYVAR &&
            first != TY_UNKNOWN && now != TY_UNKNOWN &&
            (gen_yield_family(first) != gen_yield_family(now) || full_differs)) {
            diag_emit(DIAG_ERROR, value->span,
                      "'yield' of %s in a generator whose first yield is %s: "
                      "every yield of one generator must have the same type",
                      type_name(value->type), type_name(e->gen_ctx->element_type));
            return NULL;
        }
    }

    /* Record element kind on first yield */
    if (!e->gen_ctx->element_kind_set) {
        e->gen_ctx->element_kind     = value->type.kind;
        e->gen_ctx->element_type     = value->type;
        e->gen_ctx->element_kind_set = true;
        /* generator-in-generic: remember WHICH tyvar, when it is one the
         * enclosing signature quantifies -- the kind alone collapsed the
         * element to `int` at gen-unwrap. */
        if (value->type.kind == TY_TYVAR && value->type.as.tyvar_.name)
            for (uint8_t si = 0; si < e->n_sig_tyvars; si++)
                if (e->sig_tyvars[si] &&
                    strcmp(e->sig_tyvars[si], value->type.as.tyvar_.name) == 0) {
                    e->gen_ctx->element_tyvar = value->type.as.tyvar_.name;
                    break;
                }
    }

    uint32_t yid = ++e->gen_ctx->n_yields;

    Expr *out = expr_new(e->arena, EX_YIELD, TYPE_NIL, call->span);
    out->as.yield_.value    = value;
    out->as.yield_.yield_id = yid;
    return out;
}

/* GF1: (gen-next g) -- advance a generator; returns ptr<void> (some/none). */
Expr *elab_gen_next(Elab *e, const Form *call) {
    if (call->as.list.len != 2) {
        diag_emit(DIAG_ERROR, call->span,
                  "gen-next requires exactly one argument: (gen-next g)");
        return NULL;
    }
    Expr *gen_expr = elab_form(e, call->as.list.items[1]);
    if (!gen_expr) return NULL;
    if (gen_expr->type.kind != TY_GENERATOR) {
        diag_emit(DIAG_ERROR, gen_expr->span,
                  "gen-next expects a generator value, got %s",
                  type_name(gen_expr->type));
        return NULL;
    }

    Type ptr_type;
    memset(&ptr_type, 0, sizeof(ptr_type));
    ptr_type.kind      = TY_PTR_VOID;
    ptr_type.copy_kind = CK_COPY;
    ptr_type.hkt_kind  = KIND_STAR;

    Expr *out = expr_new(e->arena, EX_GEN_NEXT, ptr_type, call->span);
    out->as.gen_next_.gen_expr = gen_expr;
    /* Only a `(gen-next (gen [] ...))` names its definition; a generator
     * reached through a variable or a parameter does not (reading `gen_` off
     * any other node read another union member). */
    out->as.gen_next_.def      = gen_expr->kind == EX_GEN ? gen_expr->as.gen_.def : NULL;
    return out;
}

/* generator-yield-payload-is-int64-only: (gen-unwrap p) -- read the yielded
 * value out of a gen-next result, at the generator's element type.
 *
 * `gen-unwrap` was a stdlib inline-C reader declared `: int`, so the slot's
 * type reached the SIGNATURE: a yielded 7.25 printed 7, a cstr printed its
 * address, and nothing objected.  The element kind is on the generator's type
 * (`TY_GENERATOR.element_kind`, recorded at the first `yield`), and the read
 * reaches it through the `(gen-next g)` it consumes or the let binding that
 * holds one -- the same provenance rule the await uses, and the shape every
 * stdlib macro (`gen-for-each`, `gen-collect`, `yield*`) expands to.  A
 * word-shaped element (a scalar class, cstr, ptr<void>, :Sym) is read at its
 * type; anything else, or an opaque pointer, keeps the `int` read the stdlib
 * reader gave.  The slot holds the value's BITS (emit_stmt's EX_YIELD stores
 * a float's IEEE-754 pattern, not an int conversion), so the read is a
 * reinterpret, never a value conversion. */
Expr *elab_gen_unwrap(Elab *e, const Form *call) {
    Expr *p = elab_form(e, call->as.list.items[1]);
    if (!p) return NULL;
    TypeKind elem = TY_INT;
    bool have = false;
    const Expr *src = p;
    while (src && src->kind == EX_ASCRIBE) src = src->as.ascribe_.inner;
    const char *elem_tyvar = NULL;
    const Type *elem_full = NULL;
    if (src && src->kind == EX_GEN_NEXT && src->as.gen_next_.gen_expr &&
        src->as.gen_next_.gen_expr->type.kind == TY_GENERATOR) {
        elem = src->as.gen_next_.gen_expr->type.as.generator_.element_kind;
        elem_tyvar = src->as.gen_next_.gen_expr->type.as.generator_.element_tyvar;
        elem_full = src->as.gen_next_.gen_expr->type.as.generator_.element;
        have = true;
    } else if (src && src->kind == EX_VAR && src->as.var.binding &&
               src->as.var.binding->gen_elem_set) {
        elem = src->as.var.binding->gen_elem_kind;
        elem_tyvar = src->as.var.binding->gen_elem_tyvar;
        elem_full = src->as.var.binding->gen_elem_type;
        have = true;
    }
    /* generator-in-generic: an element typed with the enclosing signature's
     * own tyvar reads as that tyvar -- the emitter bridges it per clone and
     * the interpreter hands back the yielded value -- instead of collapsing
     * to the `int` read below (7.1's bits printed as 4.61968e+18). */
    if (have && elem == TY_TYVAR && elem_tyvar) {
        Expr *tout = expr_new(e->arena, EX_GEN_UNWRAP,
                              type_tyvar_named(elem_tyvar), call->span);
        tout->as.gen_unwrap_.ptr_expr = p;
        tout->as.gen_unwrap_.elem     = TY_TYVAR;
        return tout;
    }
    Type rt = TYPE_UNKNOWN;
    bool have_rt = false;
    if (have) {
        switch (elem) {
            case TY_BOOL: case TY_FLOAT: case TY_FLOAT64: case TY_FLOAT32:
            case TY_CSTR: case TY_PTR_VOID: case TY_SYM:
            case TY_INT: case TY_INT64: case TY_UINT64: case TY_INT32:
            case TY_UINT32: case TY_INT16: case TY_UINT16: case TY_INT8:
            case TY_UINT8:
                /* The full type keeps what the kind drops (a typed
                 * `ptr<T>`'s pointee, a sized integer's spelling). */
                if (elem_full && elem_full->kind == elem) {
                    rt = *elem_full;
                    have_rt = true;
                }
                break;
            /* generator-type-plan: a struct, ADT, container or function
             * element is a carrier word in the slot (a by-value aggregate is
             * boxed by the yield, as a container element is); the read
             * bridges it back at the element's own type, so `(.a ...)` on a
             * struct yield finds the field. */
            case TY_ADT: case TY_STRUCT: case TY_APP: case TY_FN:
                if (elem_full && elem_full->kind == elem) {
                    rt = *elem_full;
                    have_rt = true;
                    break;
                }
                elem = TY_INT;
                break;
            default:
                elem = TY_INT;
                break;
        }
    }
    Expr *out = expr_new(e->arena, EX_GEN_UNWRAP,
                         have_rt ? rt : type_from_kind(elem), call->span);
    out->as.gen_unwrap_.ptr_expr = p;
    out->as.gen_unwrap_.elem     = elem;
    return out;
}

/* GF1: (gen-done? g) -- true if the generator is exhausted. */
Expr *elab_gen_done(Elab *e, const Form *call) {
    if (call->as.list.len != 2) {
        diag_emit(DIAG_ERROR, call->span,
                  "gen-done? requires exactly one argument: (gen-done? g)");
        return NULL;
    }
    Expr *gen_expr = elab_form(e, call->as.list.items[1]);
    if (!gen_expr) return NULL;
    if (gen_expr->type.kind != TY_GENERATOR) {
        diag_emit(DIAG_ERROR, gen_expr->span,
                  "gen-done? expects a generator value, got %s",
                  type_name(gen_expr->type));
        return NULL;
    }

    Type bool_type;
    memset(&bool_type, 0, sizeof(bool_type));
    bool_type.kind      = TY_BOOL;
    bool_type.copy_kind = CK_COPY;
    bool_type.hkt_kind  = KIND_STAR;

    Expr *out = expr_new(e->arena, EX_GEN_DONE, bool_type, call->span);
    out->as.gen_done_.gen_expr = gen_expr;
    return out;
}
