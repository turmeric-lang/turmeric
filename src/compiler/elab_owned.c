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
 *
 * P5 widens the same walk from `Vec` to a table of container kinds
 * (ov_container_kind): `MutableMap`, `Map` and `Set` locals with scalar keys
 * are dropped with their own free (mutmap-free-o, map-free, set-free), and a
 * `MutableMap`'s closure values follow a `Vec`'s closure elements through
 * R1, R2 and the element drop.  See ov_drop_eligible for which element types.
 */
#include "elab_internal.h"
#include "diag.h"
#include "globals.h"
#include "cps.h"          /* cps_visit_children */
#include "runtime/experiments.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Every owned move (a local or parameter handed to an owner) is stamped with
 * a sequence number, so a lambda can tell which of its captures its own body
 * moved (elab_owned_check_capture_moves). */
static uint32_t g_ov_move_seq;
static void ov_stamp(Binding *b) { if (b) b->own_moved_seq = ++g_ov_move_seq; }
#define OV_MOVED(b)    ((b)->own_moved = true, ov_stamp((Binding *)(b)))
#define OV_CONSUMED(b) ((b)->own_consumed_param = true, ov_stamp((Binding *)(b)))

/* P5: R1 moved local `b` into an owner at argument node `a` (the path move
 * hand-off, ov_move_handoff, finds it again). */
static void ov_note_move(Binding *b, const Expr *a) {
    if (!b || !a) return;
    if (b->owned_n_moves < 4) b->owned_moves[b->owned_n_moves++] = a;
    else b->owned_n_moves = 5;
}

/* Set while a scope-exit drop call is elaborated (ov_drop_call), so the
 * free it calls is not taken for the program's own explicit free. */
static bool g_ov_building_drop;

static bool ov_sym_is(const Symbol *s, const char *nm) {
    return s && strcmp(s->name, nm) == 0;
}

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

/* P5: the stdlib containers the rules cover -- each a `:heap` struct over one
 * handle (stdlib/vec.tur, mutmap.tur, map.tur, set.tur).  `*val` receives the
 * element type (a Vec's or Set's A, a map's V), `*key` a map's K. */
typedef enum { OC_NONE = 0, OC_VEC, OC_MUTMAP, OC_MAP, OC_SET } OvKind;

static OvKind ov_container_kind(const Type *t, Type *val, Type *key) {
    if (!t) return OC_NONE;
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    if (!type_extract_adt_app(t, &def, args, &n) || !def || !def->name || !def->is_heap)
        return OC_NONE;
    OvKind k = OC_NONE;
    if (n == 1 && strcmp(def->name, "Vec") == 0) k = OC_VEC;
    else if (n == 1 && strcmp(def->name, "Set") == 0) k = OC_SET;
    else if (n == 2 && strcmp(def->name, "MutableMap") == 0) k = OC_MUTMAP;
    else if (n == 2 && strcmp(def->name, "Map") == 0) k = OC_MAP;
    if (k == OC_NONE) return k;
    if (val) *val = args[n - 1];
    if (key && n == 2) *key = args[0];
    return k;
}

static bool ov_is_container(const Type *t) {
    return ov_container_kind(t, NULL, NULL) != OC_NONE;
}

static bool ov_drop_eligible(const Type *t, OvKind *kind, bool *closures);
static bool ov_owning_elem_type(const Type *t);

/* A by-value struct (one constructor, not generic, not a `:heap` node or an
 * opaque handle) whose fields can hold containers: its def, or NULL. */
static const AdtDef *ov_byval_struct(const Type *t) {
    if (!t || t->kind != TY_ADT) return NULL;
    const AdtDef *def = t->as.adt_.def;
    if (!def || def->is_heap || def->is_opaque || def->n_type_params != 0 ||
        def->n_ctors != 1 || !def->ctors[0])
        return NULL;
    return def;
}

/* Field `fi` of `def` is a named container field the scope-exit drop may free
 * (*kind).  Its elements are never dropped through a field: a borrow read out
 * of a field's container is checked only against explicit drop operations
 * (R2 for a container that is not a local), so a callee that replaced an
 * element behind it could not be seen. */
static bool ov_struct_field_container(const AdtDef *def, uint32_t fi, OvKind *kind) {
    const CtorDef *c = def->ctors[0];
    if (fi >= c->n_fields || !c->fields[fi].name || !c->fields[fi].full_type) return false;
    bool closures;
    return ov_drop_eligible(c->fields[fi].full_type, kind, &closures);
}

/* P7: field `fi` of `def` is an optional container, `(Option (Vec int))`:
 * one word, the container's own pointer or 0 (a niche option).  A struct
 * place owns the container, as it owns a container field's. */
static bool ov_optc_inner(const Type *t, Type *inner);
static bool ov_struct_field_optc(const AdtDef *def, uint32_t fi) {
    if (!def) return false;
    const CtorDef *c = def->ctors[0];
    if (fi >= c->n_fields || !c->fields[fi].name || !c->fields[fi].full_type ||
        c->fields[fi].drop_inner_def)
        return false;
    return ov_optc_inner(c->fields[fi].full_type, NULL);
}

/* P7: field `fi` of `def` holds a sum whose constructors hold containers
 * (ov_csum_def): a defdata, stored as its node's word (the field's type is
 * erased to the carrier, erased_adt naming the sum), or a `(Result C E)`.
 * A struct place owns the containers, and the node, as a sum place does.
 * Its type in *out. */
static const AdtDef *ov_csum_def(const Type *t);
static bool ov_struct_field_csum(const AdtDef *def, uint32_t fi, Type *out) {
    if (!def) return false;
    const CtorDef *c = def->ctors[0];
    if (fi >= c->n_fields || !c->fields[fi].name || c->fields[fi].drop_inner_def) return false;
    const CtorField *f = &c->fields[fi];
    Type t;
    if (f->full_type)
        t = *f->full_type;
    else if (f->erased_adt && f->kind == TY_INT)
        t = type_adt((AdtDef *)f->erased_adt);
    else
        return false;
    if (!ov_csum_def(&t)) return false;
    if (out) *out = t;
    return true;
}

/* P7 S3: field `fi` of `def` holds a closure (a boxed function value). */
static bool ov_struct_closure_field(const AdtDef *def, uint32_t fi);

/* A by-value struct holding a container, directly or through a nested
 * by-value struct: what a `set!` of a global would leak.  (A struct of
 * closures alone keeps today's behaviour; see ov_struct_place_type.) */
static bool ov_def_holds_owner(const AdtDef *def, int depth);
static bool ov_struct_holds_owner(const Type *t, int depth) {
    return ov_def_holds_owner(ov_byval_struct(t), depth);
}

static bool ov_def_holds_owner(const AdtDef *def, int depth) {
    if (!def || depth > 8 || def->is_heap || def->is_opaque || def->n_ctors != 1 ||
        !def->ctors[0])
        return false;
    const CtorDef *c = def->ctors[0];
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        const Type *ft = c->fields[fi].full_type;
        /* A nested struct with drop glue (a closure field, say) is stored
         * boxed and keeps its def here, not in full_type
         * (closure-struct-field-boxed-reads-as-int). */
        if (ov_struct_field_csum(def, fi, NULL)) return true;   /* P7 */
        if (!ft) {
            if (c->fields[fi].drop_inner_def &&
                ov_def_holds_owner(c->fields[fi].drop_inner_def, depth + 1))
                return true;
            continue;
        }
        if (ov_is_container(ft) || ov_optc_inner(ft, NULL) ||
            ov_struct_holds_owner(ft, depth + 1))
            return true;
    }
    return false;
}

/* P7 S3: field `fi` of `def` holds a closure (a boxed function value). */
static bool ov_struct_closure_field(const AdtDef *def, uint32_t fi) {
    if (!def) return false;
    const CtorDef *c = def->ctors[0];
    if (fi >= c->n_fields || !c->fields[fi].name || !c->fields[fi].full_type) return false;
    const Type *ft = c->fields[fi].full_type;
    return ft->kind == TY_FN && !ft->as.fn.cfnptr;
}

static bool ov_struct_has_container(const Type *t) {
    const AdtDef *def = ov_byval_struct(t);
    if (!def) return false;
    OvKind k;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++)
        if (ov_struct_field_container(def, fi, &k)) return true;
    return false;
}

/* P7: does a value of `t` reach a container -- itself one, or through a
 * by-value struct's fields, a sum's or a node's payload (a defdata with a
 * Vec in an arm, an `(Option (Vec int))`), or a field a struct erased to its
 * int64 carrier (CtorField.erased_adt)?  What a `set!` of a global that is
 * not a place would leak with the value it drops, so TUR-E0722 refuses it.
 * `path` holds the defs being walked, so a recursive one is walked once. */
static bool ov_reaches_container_t(const Type *t, const AdtDef **path, int depth);
static bool ov_reaches_container_d(const AdtDef *def, const Type *args, uint8_t n,
                                   const AdtDef **path, int depth) {
    if (!def || depth >= 8) return false;
    for (int i = 0; i < depth; i++)
        if (path[i] == def) return false;
    path[depth] = def;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        for (uint32_t fi = 0; c && fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            if (f->erased_adt &&
                ov_reaches_container_d(f->erased_adt, NULL, 0, path, depth + 1))
                return true;
            if (f->drop_inner_def &&
                ov_reaches_container_d(f->drop_inner_def, NULL, 0, path, depth + 1))
                return true;
            if (!f->full_type) continue;
            if (n > 0) {
                Type sub = substitute_adt_app_type_owned(f->full_type, def, args);
                bool r = ov_reaches_container_t(&sub, path, depth + 1);
                free_struct_app_type(sub);
                if (r) return true;
            } else if (ov_reaches_container_t(f->full_type, path, depth + 1)) {
                return true;
            }
        }
    }
    return false;
}
static bool ov_reaches_container_t(const Type *t, const AdtDef **path, int depth) {
    if (!t || depth >= 8) return false;
    if (ov_is_container(t)) return true;
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    if (type_extract_adt_app(t, &def, args, &n) && def)
        return ov_reaches_container_d(def, args, n, path, depth);
    if (t->kind == TY_ADT && t->as.adt_.def)
        return ov_reaches_container_d(t->as.adt_.def, NULL, 0, path, depth);
    return false;
}
static bool ov_type_reaches_container(const Type *t) {
    const AdtDef *path[8];
    return ov_reaches_container_t(t, path, 0);
}
static bool ov_def_reaches_container(const AdtDef *def) {
    const AdtDef *path[8];
    return ov_reaches_container_d(def, NULL, 0, path, 0);
}

/* P7: does a value of `t` hold a closure in a sum's constructor -- `(Run
 * (fn ...))`, `(Some f)`, through the sums and structs it holds?  A struct's
 * own closure field is a struct place's business (P7 S3); in a sum nothing
 * but a sum place (OV_CSUM_PLACE) frees it, so a `set!` of a global that is
 * no place would leak it, and TUR-E0722 refuses it. */
static bool ov_csum_type_closure(const Type *ft);
static bool ov_csum_type_cstruct(const Type *ft);
static bool ov_nested_cstruct(const Type *t);
static const AdtDef *ov_nested_part(const Type *t, int depth);
static bool ov_reaches_sum_closure_t(const Type *t, bool in_sum, const AdtDef **path,
                                     int depth);
static bool ov_reaches_sum_closure_d(const AdtDef *def, const Type *args, uint8_t n,
                                     bool in_sum, const AdtDef **path, int depth) {
    if (!def || depth >= 8 || def->is_heap || def->is_opaque) return false;
    for (int i = 0; i < depth; i++)
        if (path[i] == def) return false;
    path[depth] = def;
    in_sum = in_sum || def->n_ctors >= 2;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        for (uint32_t fi = 0; c && fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            if (f->erased_adt &&
                ov_reaches_sum_closure_d(f->erased_adt, NULL, 0, in_sum, path, depth + 1))
                return true;
            if (f->drop_inner_def &&
                ov_reaches_sum_closure_d(f->drop_inner_def, NULL, 0, in_sum, path, depth + 1))
                return true;
            if (!f->full_type) continue;
            Type sub = n > 0 ? substitute_adt_app_type_owned(f->full_type, def, args)
                             : *f->full_type;
            bool r = (in_sum && ov_csum_type_closure(&sub)) ||
                     ov_reaches_sum_closure_t(&sub, in_sum, path, depth + 1);
            if (n > 0) free_struct_app_type(sub);
            if (r) return true;
        }
    }
    return false;
}
static bool ov_reaches_sum_closure_t(const Type *t, bool in_sum, const AdtDef **path,
                                     int depth) {
    if (!t || depth >= 8) return false;
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    if (type_extract_adt_app(t, &def, args, &n) && def)
        return ov_reaches_sum_closure_d(def, args, n, in_sum, path, depth);
    if (t->kind == TY_ADT && t->as.adt_.def)
        return ov_reaches_sum_closure_d(t->as.adt_.def, NULL, 0, in_sum, path, depth);
    return false;
}
static bool ov_type_reaches_sum_closure(const Type *t) {
    const AdtDef *path[8];
    return ov_reaches_sum_closure_t(t, false, path, 0);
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

/* P7: how a by-value sum's payload is held, field by field, once its type
 * arguments are put in -- the question both ov_scalar_sum and
 * ov_glued_sum ask.  A sum is laid out as a tag and a union, copied whole,
 * and a container rides it in a box of its own (the wide by-value element
 * box vec-free frees):
 *   0  owns nothing a copy would share -- a scalar, or a plain struct (one
 *      that owns nothing itself) stored inline in the union, as a
 *      non-generic defdata stores `(Click [pos : Pos])`;
 *   1  a plain struct an Option or a Result holds through a pointer
 *      (adt_field_is_ros_pointer_box) -- a box of its own, which the base
 *      compiler's drop of a local frees (boxed_struct_payload_walk) and a
 *      container's glue frees too (P7, ov_glued_sum);
 *   2  anything else: a generic sum's wide int64 box, a closure, a
 *      container, a struct that owns something -- nothing frees it yet. */
static bool ov_owns_nothing(Type t, int depth);
static int ov_sum_field_class(const AdtDef *def, const CtorField *f,
                              const Type *args, uint8_t n, int depth) {
    if (f->drop_inner_def) return 2;
    const Type *ft = f->full_type;
    if (!ft) return ov_scalar_kind(f->kind) ? 0 : 2;
    Type sub = *ft;
    bool param = false;
    if (ft->kind == TY_TYVAR) {
        bool found = false;
        for (uint8_t p = 0; ft->as.tyvar_.name && p < def->n_type_params && p < n; p++)
            if (def->type_params[p] &&
                strcmp(def->type_params[p], ft->as.tyvar_.name) == 0) {
                sub = args[p];
                found = true;
                break;
            }
        if (!found) return 2;
        param = true;
    }
    if (ov_scalar_kind(sub.kind)) return 0;
    if (!ov_owns_nothing(sub, depth + 1)) return 2;
    if (adt_field_is_ros_pointer_box(def, &sub)) return 1;
    /* A type argument wider than a word rides an int64 box in a generic
     * sum's union (adt_field_is_wide_box), which nothing frees. */
    if (param && adt_field_is_wide_box(def, &sub)) return 2;
    return 0;
}

/* The sum `t` names (not a `:heap` node, an opaque handle or a recursive
 * sum), and the field classes of its arms, or false when `t` is not one. */
static bool ov_sum_classes(const Type *t, bool *any_box, bool *any_other, int depth) {
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    *any_box = *any_other = false;
    if (depth > 8) return false;
    if (!type_extract_adt_app(t, &def, args, &n) || !def) {
        if (t->kind != TY_ADT || !t->as.adt_.def) return false;
        def = (AdtDef *)t->as.adt_.def;
        n = 0;
    }
    if (def->is_heap || def->is_opaque || def->is_self_recursive || def->n_ctors < 1)
        return false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        if (!c) return false;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            int k = ov_sum_field_class(def, &c->fields[fi], args, n, depth);
            if (k == 1) *any_box = true;
            else if (k == 2) *any_other = true;
        }
    }
    return true;
}

/* P7: a by-value sum -- `(Option int)`, `(Result int cstr)`, a defdata of
 * scalars or of plain structs held inline -- that owns nothing a copy of it
 * would share. */
static bool ov_scalar_sum_d(const Type *t, int depth) {
    bool box = false, other = false;
    return ov_sum_classes(t, &box, &other, depth) && !box && !other;
}

/* P7: a by-value sum whose payload holds a plain struct through a pointer
 * -- `(Option Pos)`, `(Result Pos cstr)` -- and nothing else that owns
 * memory.  An element of one is a box (the container's) holding the sum,
 * whose payload is a box of its own: the container frees both through the
 * program's glue for the type (ov_glue_id, kind 5 of the descriptor, which
 * tur-owned-drop-word hands to `__tur_owned_glue`). */
static bool ov_glued_sum(const Type *t) {
    bool box = false, other = false;
    return t && ov_sum_classes(t, &box, &other, 0) && box && !other;
}

/* P7: a glued sum each of whose constructors holds one payload box at most,
 * so the live constructor's box names the value (`tur-owned-box-word` folds
 * a field of one to it): a struct place's field of one is a leaf. */
static bool ov_glued_sum_one_box(const Type *t) {
    if (!ov_glued_sum(t)) return false;
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    if (!type_extract_adt_app(t, &def, args, &n) || !def) {
        if (t->kind != TY_ADT || !t->as.adt_.def) return false;
        def = (AdtDef *)t->as.adt_.def;
        n = 0;
    }
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        uint32_t nb = 0;
        for (uint32_t fi = 0; fi < def->ctors[ci]->n_fields; fi++)
            if (ov_sum_field_class(def, &def->ctors[ci]->fields[fi], args, n, 0) == 1) nb++;
        if (nb > 1) return false;
    }
    return true;
}

static bool ov_sum_fresh(const Expr *x, int d);

/* P7: a by-value sum applied to a type variable -- `(Option A)` in a
 * generic helper such as unwrap.  An instance that makes it a glued sum
 * holds a plain struct in its payload, so matching one keeps nothing (its
 * arms copy the struct out); the lend inference asks it of such a
 * parameter, and the answer is only consulted for a glued argument. */
static bool ov_sum_over_tyvars(const Type *t) {
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    if (!t || !type_extract_adt_app(t, &def, args, &n) || !def) return false;
    if (def->is_heap || def->is_opaque || def->is_self_recursive || def->n_ctors < 1)
        return false;
    for (uint8_t i = 0; i < n; i++)
        if (args[i].kind == TY_TYVAR) return true;
    return false;
}

/* The glue registry: each type a container frees through glue, by id.  The
 * emitter writes `__tur_owned_glue` from it (emit_owned_glue_dispatch). */
#define OV_GLUE_MAX 1024
static Type g_ov_glue_types[OV_GLUE_MAX];
static int g_ov_glue_n;
static int64_t ov_glue_id(const Type *t) {
    for (int i = 0; i < g_ov_glue_n; i++)
        if (type_eq(g_ov_glue_types[i], *t)) return i;
    if (g_ov_glue_n >= OV_GLUE_MAX) return -1;
    g_ov_glue_types[g_ov_glue_n] = *t;
    return g_ov_glue_n++;
}
int elab_owned_glue_count(void) { return g_ov_glue_n; }
/* (For the emitter: the glue at `i` is a deep sum's node, walked by its
 * table -- `__tur_owned_sum_glue`, not `__tur_owned_glue`.) */
static bool ov_dsum_elem(const Type *t);
bool elab_owned_glue_is_dsum(int i) {
    return i >= 0 && i < g_ov_glue_n && ov_dsum_elem(&g_ov_glue_types[i]);
}
const Type *elab_owned_glue_type(int i) {
    return (i >= 0 && i < g_ov_glue_n) ? &g_ov_glue_types[i] : NULL;
}
/* P7: a struct of containers a Vec or MutableMap element may be (defined
 * after ov_container_desc, whose descriptors its glue frees by). */
static bool ov_cstruct_elem(const Type *t);
static bool ov_csum_type_plain_struct(const Type *ft);

/* P5/P7: a deep sum's node a Vec or MutableMap element may be
 * (ov_dsum_elem, defined with ov_dsum_def). */
static bool ov_dsum_elem(const Type *t);
static const char *ov_dsum_value_refusal(const Expr *a);

/* A type a container frees through glue: a glued sum, a struct of
 * containers (ov_cstruct_elem), or a deep sum's node (ov_dsum_elem). */
static bool ov_glue_type(const Type *t) {
    return t && (ov_glued_sum(t) || ov_cstruct_elem(t) || ov_dsum_elem(t));
}

/* The descriptor of a type freed through glue: kind 5, the glue id from bit
 * 8; 0 when it is not one (or the registry is full).  Bit 3 (flag 1) says
 * the element's box is a Map's -- `tur_hamt_box_key`, released by its count
 * -- rather than a malloc'd Vec or MutableMap element box.  A deep sum's
 * node is kind 6: the element is the node itself (no box), which the glue
 * walks and frees (`__tur_owned_sum_glue`); a Map's value of one is not
 * owned (0). */
static int64_t ov_glue_desc_as(const Type *t, bool hamt_box) {
    if (!ov_glue_type(t)) return 0;
    bool dsum = !ov_glued_sum(t) && !ov_cstruct_elem(t);
    if (dsum && hamt_box) return 0;
    int64_t id = ov_glue_id(t);
    if (id < 0) return 0;
    return dsum ? (6 | (id << 8)) : (5 | (hamt_box ? 8 : 0) | (id << 8));
}
static int64_t ov_glue_desc(const Type *t) { return ov_glue_desc_as(t, false); }

/* Does a value of `t` own nothing a copy of it would share?  Conservative:
 * an unrecognised type owns something. */
static bool ov_owns_nothing(Type t, int depth) {
    if (depth > 8) return false;
    if (ov_scalar_kind(t.kind)) return true;
    if (t.kind == TY_APP) return ov_scalar_sum_d(&t, depth);
    if (t.kind != TY_ADT || !t.as.adt_.def) return false;
    const AdtDef *def = t.as.adt_.def;
    /* A sum whose arms hold only scalars (P7); any other sum's arms may be
     * boxes of their own. */
    if (def->n_ctors != 1) return ov_scalar_sum_d(&t, depth);
    /* A `:heap` node is shared memory; an opaque handle hides what it owns. */
    if (def->is_heap || def->is_opaque || !def->ctors[0])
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
    /* P5's field mode: the handle is field `sfield` of the struct local `sv`
     * (`v` is NULL; the aliases are locals bound to a read of that field).
     * A mention of `sv` itself is allowed only as a field read or a
     * discarded value: a struct holding a container is a unique value, so
     * handing it anywhere moves it. */
    const Binding *sv;
    uint32_t       sfield;
    /* P7 S4: the handle is a container of a nested part of `sv`, at the
     * path `spath` (field indices, outermost first); 0 is field mode. */
    uint8_t        spath[4];
    uint8_t        spath_n;
    /* P7 S2: nodes the walk takes as given -- the struct a rebuild returns,
     * and its container fields where its result's constructor takes them
     * (ov_infer_rebuild checks those itself). */
    const Expr    *exempt[OV_MAX_ALIAS];
    uint32_t       n_exempt;
    /* P7: `v` is a `&C` parameter that borrows the handle: `@v` is the
     * handle, `v` itself the handle lent on by reference. */
    bool           v_ref;
    /* P5: the call elab_owned_hoist_fresh_args bound its fresh arguments
     * ahead of (`arghoist`, the `let`): its arguments are walked as the
     * values they were bound to. */
    const Expr    *arghoist;
    const Expr    *arghoist_call;
    /* P5: `v` is a `^mut` container local whose elements own nothing
     * (ov_mut_set_type): `(set! v NEW)` of a fresh NEW, with no alias of `v`
     * live, replaces the scope's container with another it owns.  Recorded
     * in `sets`; the caller frees the old value there (ov_mut_set_patch). */
    bool           mut_set_ok;
    Expr          *sets[OV_MAX_ALIAS];
    uint32_t       n_sets;
    /* The `let` locals and `match` scrutinees in scope that may borrow an
     * element of `v` (ov_elem_borrow): a `set!` under one frees nothing, as
     * the free of the replaced container could leave it dangling. */
    uint32_t       n_eborrow;
    const Expr    *eb_call;   /* the call whose arguments n_eborrow counts */
    /* P5: `(return v)` of the handle hands it out as the function's value
     * (a `let` that yields its local: ov_let_yields_fresh) -- the function's
     * own freshness then checks that return (ov_vret_visit). */
    bool           ret_free;
    /* P5: computing owned_result_views_mask -- a lambda over the handle in
     * the body's value position (a function's result) may be it when its
     * body lends the handle, and so may a call that returns one
     * (`lam_view`).  `view_call`: the call ov_view_call_lends asks about,
     * whose views parameters the handle may fill. */
    bool           lam_view;
    const Expr    *view_call;
    /* P5: the lambda whose env takes the handle (ov_env_takes), taken as
     * given while the uses before it are walked. */
    const Expr    *env_lam;
    /* P5: the early-return hand-off -- `(when found (return (Some v)))`.
     * A `return` whose value is the handle, or a constructor holding it
     * once, hands it to the function's value (ov_ret_hands); the scope drop
     * is skipped on that path (return_.moved) and runs on every other.
     * The returns go to `rets`. */
    bool           ret_hand;
    Expr          *rets[8];
    uint32_t       n_rets;
    /* P5: the moves of a `^mut` container local the next statement re-makes
     * -- `(vec-push! out cur) (set! cur (vec-new))` -- taken as given, the
     * reset recorded nowhere (the old value is its new owner's). */
    const Expr    *reinit[4];
    uint32_t       n_reinit;
    /* ...and the statements that move it on some paths only, whose other
     * paths drop it at their leaves (ov_reinit_cond_patch). */
    Expr          *reinit_cond[4];
    uint32_t       n_reinit_cond;
    /* P5 (field mode, a freshness walk): the drops of `sv`'s containers the
     * conditional hand-off put on the paths that do not hand this one on --
     * after a leaf's value, around a `return`'s (ov_sv_cond_handoff) -- are
     * taken as given: such a path never yields the handle. */
    bool           sv_own_drops;
} OvWalk;
static bool g_ov_ret_free;
/* Set by a caller of ov_scope_ok_sets that wants the moves the walk took as
 * re-made at once (OvWalk.reinit, .reinit_cond). */
typedef struct {
    uint32_t n;
    Expr    *cond[4];
    uint32_t n_cond;
} OvReinitOut;
static OvReinitOut *g_ov_reinit_out;
/* ov_scope_ok_sets: take early-return hand-offs, into this (NULL: not). */
typedef struct { Expr *rets[8]; uint32_t n; } OvRetHands;
static OvRetHands *g_ov_ret_hands;

/* P5: may a `^mut` local of container type `t` take a `set!` of a fresh
 * owner?  Any container kind may.  When its elements own something -- a
 * closure, a container, a boxed sum, a struct of containers -- a read of one
 * is a borrow the free of the replaced container could leave dangling, so
 * the walk frees nothing at a `set!` with one in scope (n_eborrow). */
static bool ov_owning_elem_type(const Type *t);

/* The `set!` under a `(let [__ov_mut_old v] (set! v NEW) DROP)` that
 * ov_mut_set_patch made of it, or NULL. */
static const Expr *ov_mut_set_patched(const Expr *x) {
    if (!x || x->kind != EX_LET || x->as.let_.n != 1) return NULL;
    const Binding *ob = x->as.let_.bindings[0].binding;
    const Expr *in = x->as.let_.bindings[0].init;
    const Expr *d = x->as.let_.body;
    if (!ob || !ob->name || strcmp(ob->name->name, "__ov_mut_old") != 0 || !in ||
        in->kind != EX_VAR || !d || d->kind != EX_DO || d->as.do_.n < 2)
        return NULL;
    const Expr *s = d->as.do_.items[0];
    return (s && s->kind == EX_SET && s->as.set_.target == in->as.var.binding) ? s : NULL;
}

/* P5: `set!` nodes whose value is a fresh local of an inner `let` handed over
 * as that `let`'s last act, `(let [nx (step cur)] ... (set! cur nx))`
 * (ov_note_set_from_local): the local keeps nothing else, so the value is a
 * fresh owner for the target's walk as `(step cur)` would be. */
#define OV_MVSET_MAX 256
typedef struct { const Expr *set; const Binding *target, *local; } OvMvSet;
static const Expr *ov_peel(const Expr *x);
static OvMvSet g_ov_mvset[OV_MVSET_MAX];
static uint32_t g_ov_mvset_n;
/* The local a noted `set!` hands over, or NULL; the node is checked against
 * what was noted, not only its address. */
static const Binding *ov_set_value_local(const Expr *x) {
    if (!x || x->kind != EX_SET) return NULL;
    const Expr *val = ov_peel(x->as.set_.value);
    return (val && val->kind == EX_VAR) ? val->as.var.binding : NULL;
}
static bool ov_mvset_has(const Expr *x) {
    const Binding *u = ov_set_value_local(x);
    if (!u) return false;
    for (uint32_t i = 0; i < g_ov_mvset_n; i++)
        if (g_ov_mvset[i].set == x && g_ov_mvset[i].target == x->as.set_.target &&
            g_ov_mvset[i].local == u)
            return true;
    return false;
}
static void ov_mvset_add(const Expr *x) {
    const Binding *u = ov_set_value_local(x);
    if (!u || ov_mvset_has(x)) return;
    if (g_ov_mvset_n == OV_MVSET_MAX) {
        /* Oldest out: a function's own sets are noted just before its
         * outer lets ask.  A forgotten one is a leak, never a free. */
        memmove(g_ov_mvset, g_ov_mvset + 1, (OV_MVSET_MAX - 1) * sizeof g_ov_mvset[0]);
        g_ov_mvset_n--;
    }
    g_ov_mvset[g_ov_mvset_n].set = x;
    g_ov_mvset[g_ov_mvset_n].target = x->as.set_.target;
    g_ov_mvset[g_ov_mvset_n].local = u;
    g_ov_mvset_n++;
}

static bool ov_mut_set_type(const Binding *v) {
    if (!v || !v->is_mut || v->is_global || v->is_param) return false;
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    OvKind k = ov_container_kind(&v->type, &val, &key);
    return k != OC_NONE;
}

/* Is `x` the struct of a field-mode walk?  A `&T` parameter's struct is read
 * through its deref, `(. @s f)`. */
static bool ov_is_sv_var(const OvWalk *w, const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    if (x && x->kind == EX_DEREF) {
        x = x->as.deref_.expr;
        while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    }
    return w->sv && x && x->kind == EX_VAR && x->as.var.binding == w->sv;
}

/* P7 S2: is `x` the field-mode struct handed on by reference -- `(& sv)`, or
 * the `&T` parameter itself? */
static bool ov_is_sv_ref(const OvWalk *w, const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    if (!w->sv || !x) return false;
    if (x->kind == EX_BORROW_IMMUT) {
        const Expr *in = x->as.borrow_immut_.expr;
        while (in && in->kind == EX_ASCRIBE) in = in->as.ascribe_.inner;
        return in && in->kind == EX_VAR && in->as.var.binding == w->sv;
    }
    return x->kind == EX_VAR && x->as.var.binding == w->sv &&
           x->as.var.binding->type.kind == TY_REF_IMMUT;
}

static bool ov_is_exempt(const OvWalk *w, const Expr *x) {
    for (uint32_t i = 0; i < w->n_exempt; i++)
        if (w->exempt[i] == x) return true;
    return false;
}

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

/* The value ov_ret_drops gives a `return` that leaves without container
 * locals: `(do DROP X)`, one layer per local it drops, `(do D1 (do D2 X))`
 * for two.  Returns X; `*own` says whether one layer is the drop of `v`.
 * (A layer that is not `v`'s names only its own local.) */
static bool ov_drop_captures(const Expr *d, const Binding *b);
static const Expr *ov_ret_drop_inner(const Expr *x, const Binding *v, bool *own) {
    *own = false;
    for (int d = 0; d < 32 && x && x->kind == EX_DO && x->as.do_.n == 2 &&
                    x->as.do_.items[0] && x->as.do_.items[0]->kind == EX_DEFER &&
                    x->as.do_.items[0]->as.defer_.owned_container_drop;
         d++) {
        if (v && ov_drop_captures(x->as.do_.items[0], v)) *own = true;
        x = ov_peel(x->as.do_.items[1]);
    }
    return x;
}

/* A Turmeric function whose value is one of its parameters, unchanged
 * (stdlib/map.tur's tur-map-kcheck: the typed identity the map accessor
 * macros wrap their map argument in, so a wrong-typed key is refused): that
 * parameter's index + 1, or 0. */
static uint32_t ov_identity_param(const Binding *fb) {
    if (!fb || !fb->is_global || fb->body_is_inline_c) return 0;
    const FnDef *fd = fb->source_fn_def;
    if (!fd || !fd->body) return 0;
    const Expr *b = ov_peel(fd->body);
    while (b && b->kind == EX_DO && b->as.do_.n == 1) b = ov_peel(b->as.do_.items[0]);
    if (!b || b->kind != EX_VAR || !b->as.var.binding) return 0;
    for (uint32_t i = 0; i < fd->n_params; i++)
        if (fd->params[i] && fd->params[i] == b->as.var.binding) return i + 1;
    return 0;
}

/* `x` through one-argument typed identities, `(idv (.tag o))`: the argument
 * is the value. */
static const Expr *ov_peel_identity(const Expr *x) {
    x = ov_peel(x);
    for (int g = 0; x && g < 4 && x->kind == EX_CALL && !x->as.call_.fn_expr &&
                    !x->as.call_.ctor && x->as.call_.n_args == 1 && call_dispatch_is_static(x) &&
                    ov_identity_param(x->as.call_.fn_binding) == 1;
         g++)
        x = ov_peel(x->as.call_.args[0]);
    return x;
}

static bool ov_mentions(const OvWalk *w, const Expr *x);
extern const Binding *g_ov_place_set_target;
bool elab_owned_check_place_value(const Binding *g, const Expr *value);
static bool ov_container_place_def(Binding *b, const Expr *init, bool had_forward_refs);
static bool ov_container_place_value_ok(const Binding *g, const Expr *value);
static Form *ov_container_place_rewrite_set(Elab *e, const Form *call, const Binding *b);
static Form *ov_struct_place_rewrite_set(Elab *e, const Form *call, const Binding *b);
static Form *ov_container_place_rewrite_call(Elab *e, Form *call);
static void ov_container_places_r2(Elab *e, const Expr *body, bool value_free);
static Arena *g_ov_arena;   /* the R2 walk's, for the discard patch */
static Elab  *g_ov_elab;
static const char *ov_kind_noun(OvKind k);
static OvKind ov_container_place_kind(const Binding *b);
static bool g_ov_any_container_place;
/* P7 S1: owned_place_kind of a struct global that owns its containers. */
#define OV_STRUCT_PLACE 8
/* P7: owned_place_kind of a global of a glued sum, `(Option Pos)`, that owns
 * its payload box (ov_sum_place_type). */
#define OV_SUM_PLACE 9
/* P7: owned_place_kind of a global of an optional container, `(Option (Vec
 * int))` -- an Option carried as its payload pointer (the niche form), so
 * the global's word is the container or 0 (ov_optc_inner). */
#define OV_OPTC_PLACE 10
/* P7: owned_place_kind of a global of a carrier sum whose constructors hold
 * containers -- `(defdata Mode (Idle) (Drag (Vec int) int))`, a malloc'd node
 * the global's word points at (ov_csum_def). */
#define OV_CSUM_PLACE 11
/* P7: owned_place_kind of a global of a carrier sum that holds itself (a
 * list, a tree) or another sum of containers -- `(defdata L (Cons (Vec
 * int) L) (Nil))` -- freed by a walk of its nodes (ov_dsum_def). */
#define OV_DSUM_PLACE 12
static const AdtDef *ov_dsum_def(const Type *t);
static bool ov_dsum_fresh(const Expr *x);
static bool ov_dsum_fresh_over_locals(const LetBinding *binds, uint32_t n_binds, uint32_t k,
                                      const Expr *body);
static bool ov_struct_fresh_over_locals(const LetBinding *binds, uint32_t n_binds, uint32_t k,
                                        const Expr *body);
static bool ov_dsum_binder_type(const Type *t);
static bool ov_dsum_place_value_ok(const Binding *g, const Expr *value);
static Form *ov_dsum_place_rewrite_set(Elab *e, const Form *call, const Binding *b);
/* The push depth R1 of the last deep sum place's `set!` value found, which
 * elab_owned_note_let_init hands to the rewrite's `__ov_place_d`. */
static int64_t g_ov_dsum_depth;
static const AdtDef *ov_csum_def(const Type *t);
static bool ov_csum_fresh(const Expr *x, int d);
static bool ov_csum_exit_ok(const Type *t);
static bool ov_struct_csum_exit_ok(const AdtDef *def);
static bool ov_csum_place_value_ok(const Binding *g, const Expr *value);
static bool ov_csum_binder(const Binding *b);
static bool ov_optc_inner(const Type *t, Type *inner);
static bool ov_optc_fresh(const Expr *x, int d);
static bool ov_optc_place_value_ok(const Binding *g, const Expr *value);
static Form *ov_optc_place_rewrite_set(Elab *e, const Form *call, const Binding *b);
static Form *ov_sym_target(Elab *e, const void *ud, Span span);
static Form *ov_type_form(Elab *e, const Type *t, Span sp, int d);
static bool ov_sum_place_type(const Type *t);
static bool ov_sum_place_value_ok(const Binding *g, const Expr *value);
static Form *ov_sum_place_rewrite_set(Elab *e, const Form *call, const Binding *b);
static const AdtDef *ov_struct_place_def(const Binding *b);
static const AdtDef *ov_struct_place_type(const Type *t);
static bool ov_counted_wrapper(const Expr *x);
static const Expr *ov_peel_fn_arg(const Expr *a);
static bool ov_fresh_fn(const Expr *x, int depth);
static const Expr *ov_projection_body(const Expr *c);
static const Expr *ov_part_projection_body(const Expr *c);

/* P5: the field a `^borrow` getter call `x` of the walk's struct `sv` reads,
 * `(tag-of o)` -- that field read, `(.tag o)` -- + 1, or 0. */
static uint32_t ov_sv_projection(const OvWalk *w, const Expr *x) {
    if (!w->sv || !x || x->kind != EX_CALL) return 0;
    const Expr *g = ov_projection_body(x);
    if (!g || !ov_is_sv_var(w, x->as.call_.args[0]) || g->as.get_field_.field_idx > 255)
        return 0;
    return g->as.get_field_.field_idx + 1;
}

/* P7 S4: the path of the field read `x` out of the walk's struct `sv` --
 * `(. (. @s f0) f1)` -- outermost first, or 0 when it is not one. */
static uint32_t ov_sv_chain(const OvWalk *w, const Expr *x, uint8_t *out) {
    uint8_t rev[4];
    uint32_t n = 0;
    x = ov_peel(x);
    /* (the control hoist's `let` of a read's receiver in a unit with an
     * effect, `(let [__ctlhoist_N (inn-of o)] (.ys __ctlhoist_N))`, is the
     * read `(.ys (inn-of o))`: its local is the receiver, by value) */
    const Binding *sub_b = NULL;
    const Expr *sub_init = NULL;
    for (int guard = 0; x && n < 4 && guard < 8; guard++) {
        if (elab_let_is_ctl_hoist(x) && x->as.let_.n == 1 && x->as.let_.body && !sub_b) {
            sub_b = x->as.let_.bindings[0].binding;
            sub_init = x->as.let_.bindings[0].init;
            x = ov_peel(x->as.let_.body);
            continue;
        }
        uint32_t fi;
        const Expr *se;
        const Expr *g;
        if (x->kind == EX_GET_FIELD) {
            fi = x->as.get_field_.field_idx;
            se = x->as.get_field_.struct_expr;
        } else if (x->kind == EX_CALL &&
                   /* P5: a getter of the struct's part, `(inn-of o)`, or (the
                    * last step) of its container, `(ys-of (inn-of o))`, is
                    * that field read. */
                   ((g = ov_part_projection_body(x)) != NULL ||
                    (n == 0 && (g = ov_projection_body(x)) != NULL))) {
            fi = g->as.get_field_.field_idx;
            se = x->as.call_.args[0];
        } else {
            break;
        }
        if (fi > 255) return 0;
        rev[n++] = (uint8_t)fi;
        if (sub_b) {
            const Expr *pse = ov_peel(se);
            if (pse && pse->kind == EX_VAR && pse->as.var.binding == sub_b) {
                se = sub_init;
                sub_b = NULL;
                sub_init = NULL;
            }
        }
        if (ov_is_sv_var(w, se)) {
            /* (not past a hoisted receiver the read does not read) */
            if (sub_b) return 0;
            for (uint32_t i = 0; i < n; i++) out[i] = rev[n - 1 - i];
            return n;
        }
        x = ov_peel(se);
    }
    return 0;
}

/* Is `x` the handle: the local (or a local bound to it), or a call to an
 * identity function on it whose other arguments do not name it. */
static bool ov_is_v_var(const OvWalk *w, const Expr *x) {
    x = ov_peel(x);
    if (!x) return false;
    /* P7: through a `&C` parameter, `@v`. */
    if (w->v_ref && x->kind == EX_DEREF) {
        const Expr *in = ov_peel(x->as.deref_.expr);
        return in && in->kind == EX_VAR && ov_is_v(w, in->as.var.binding) &&
               in->as.var.binding->type.kind == TY_REF_IMMUT;
    }
    if (x->kind == EX_VAR)
        return ov_is_v(w, x->as.var.binding) &&
               !(w->v_ref && x->as.var.binding->type.kind == TY_REF_IMMUT);
    if (x->kind == EX_GET_FIELD && w->spath_n) {
        uint8_t p[4];
        uint32_t n = ov_sv_chain(w, x, p);
        return n == w->spath_n && memcmp(p, w->spath, n) == 0;
    }
    if ((x->kind == EX_CALL || x->kind == EX_LET) && w->spath_n) {
        /* P5: through a part's getter, `(.ys (inn-of o))`, `(ys-of (inn-of o))`
         * (or the control hoist's `let` of one: ov_sv_chain). */
        uint8_t p[4];
        uint32_t n = ov_sv_chain(w, x, p);
        if (n) return n == w->spath_n && memcmp(p, w->spath, n) == 0;
    }
    if (x->kind == EX_GET_FIELD) {
        /* P7: a container field of a by-value struct of containers that is
         * the handle (a carrier sum's binder, or a parameter of one) is the
         * container the handle holds. */
        const Expr *se = ov_peel(x->as.get_field_.struct_expr);
        if (se && se->kind == EX_VAR && ov_is_v(w, se->as.var.binding) &&
            ov_csum_type_cstruct(&se->as.var.binding->type) &&
            (ov_is_container(&x->type) || ov_csum_type_closure(&x->type)))
            return true;
        return ov_is_sv_var(w, x->as.get_field_.struct_expr) &&
               x->as.get_field_.field_idx == w->sfield;
    }
    {
        /* P5: `(tag-of o)` is `(.tag o)`. */
        uint32_t pf = ov_sv_projection(w, x);
        if (pf) return w->spath_n ? (w->spath_n == 1 && w->spath[0] == pf - 1)
                                  : pf - 1 == w->sfield;
    }
    if (x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor ||
        !call_dispatch_is_static(x))
        return false;
    uint32_t k = ov_identity_param(x->as.call_.fn_binding);
    if (!k || k - 1 >= x->as.call_.n_args || !ov_is_v_var(w, x->as.call_.args[k - 1]))
        return false;
    for (uint32_t i = 0; i < x->as.call_.n_args; i++)
        if (i != k - 1 && ov_mentions(w, x->as.call_.args[i]))
            return false;
    return true;
}

/* P7: is `x` the handle lent by reference -- `(& v)`, or the `&C` parameter
 * of a v_ref walk itself? */
static bool ov_is_v_ref(const OvWalk *w, const Expr *x) {
    x = ov_peel(x);
    if (!x) return false;
    if (x->kind == EX_BORROW_IMMUT) return ov_is_v_var(w, x->as.borrow_immut_.expr);
    return w->v_ref && x->kind == EX_VAR && ov_is_v(w, x->as.var.binding) &&
           x->as.var.binding->type.kind == TY_REF_IMMUT;
}

static const char *ov_fn_name(const Binding *fb) {
    return (fb && fb->name) ? fb->name->name : NULL;
}

/* The operations that hand an element's ownership OUT of a container. */
static bool ov_take_op_name(const char *nm) {
    return nm && (strcmp(nm, "vec-pop!") == 0 || strcmp(nm, "vec-remove!") == 0 ||
                  strcmp(nm, "vec-replace!") == 0 || strcmp(nm, "mutmap-take!") == 0);
}

/* P7: is `x` a take (vec-pop!, vec-remove!, vec-replace!, mutmap-take!) of
 * a struct of containers (ov_cstruct_elem) a container owned?  It hands the
 * caller everything the struct holds: its containers (ov_struct_field_drops'
 * `whole`), and its closures, which the base compiler's fn-field drop then
 * frees with the local (elab_forms.c fnfield_fresh_walk). */
static bool ov_cstruct_elem(const Type *t);
static const Expr *ov_peel_fn_arg(const Expr *a);
static const char *ov_fn_name(const Binding *b);
bool elab_owned_take_hands_over(const Expr *x) {
    if (!g_opt_owned_containers || !x) return false;
    const Expr *c = ov_peel_fn_arg(x);
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || c->as.call_.ctor) return false;
    const Binding *fb = c->as.call_.fn_binding;
    return fb && fb->is_global && ov_take_op_name(ov_fn_name(fb)) &&
           (ov_cstruct_elem(&x->type) || ov_cstruct_elem(&c->type));
}

/* The reads that hand out an element's own handle: a borrow (R2). */
static bool ov_read_op_name(const char *nm) {
    /* P7: a persistent Map owns its closures too (hamt.c counts them), so
     * `map-get` (the macro, and the bridge it expands to) is a borrow. */
    return nm && (strcmp(nm, "vec-get") == 0 || strcmp(nm, "mutmap-get") == 0 ||
                  strcmp(nm, "map-get") == 0 || strcmp(nm, "map-get-eq-o") == 0 ||
                  strcmp(nm, "mutmap-slot-value") == 0);
}

/* P7: the argument a call reads an element out of -- argument 0 of a read
 * operation (vec-get, map-get, ...), or the parameter a function's value is
 * a read of (owned_returns_read_param) -- or -1 when the call is not a read.
 * A function whose body is not checked yet is noted (owned_seen_unchecked):
 * this caller takes its value for an owner, so it must not become a read. */
static int ov_call_read_arg(const Expr *c) {
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr) return -1;
    Binding *fb = (Binding *)c->as.call_.fn_binding;
    if (!fb || !fb->is_global) return -1;
    if (ov_read_op_name(fb->name ? fb->name->name : NULL)) return 0;
    if (!fb->owned_reads_checked) {
        fb->owned_seen_unchecked = true;
        return -1;
    }
    if (fb->owned_returns_read_param > 0 &&
        (uint32_t)(fb->owned_returns_read_param - 1) < c->as.call_.n_args)
        return fb->owned_returns_read_param - 1;
    return -1;
}

/* The operations that free a whole container: the caller's explicit drop
 * (vec-free expands to vec-free-o). */
static bool ov_free_op_name(const char *nm) {
    return nm && (strcmp(nm, "vec-free-o") == 0 || strcmp(nm, "mutmap-free") == 0 ||
                  strcmp(nm, "mutmap-free-o") == 0 || strcmp(nm, "map-free") == 0 ||
                  strcmp(nm, "set-free") == 0);
}

/* The operations that drop or replace an element already in a container
 * (the internal `-o` helpers are what vec-set! / vec-drop-last! / vec-free
 * expand to).  `mutmap-set!` counts: it replaces the value of a key that is
 * already there. */
static bool ov_drop_op_name(const char *nm) {
    return nm && (ov_take_op_name(nm) || strcmp(nm, "vec-set-o!") == 0 ||
                  strcmp(nm, "vec-drop-last-o!") == 0 ||
                  strcmp(nm, "vec-free-o") == 0 || strcmp(nm, "mutmap-set!") == 0 ||
                  strcmp(nm, "mutmap-delete!") == 0 || strcmp(nm, "mutmap-free") == 0 ||
                  strcmp(nm, "mutmap-free-o") == 0 || strcmp(nm, "map-free") == 0);
}

/* The stdlib operations whose result is a container nobody else holds: the
 * constructors, and the persistent map / set operations, each of which
 * mallocs a new wrapper over a root reference of its own (tur_hamt_set and
 * tur_hamt_del hand back an owned reference even when nothing changed). */
static bool ov_fresh_ctor_name(const char *nm) {
    static const char *const names[] = {
        "vec-new", "vec-empty-like__", "mutmap-new",
        "map-new", "map-assoc-eq-o", "map-dissoc-eq-o", "map-assoc-eq",
        "map-dissoc-eq", "map-merge",
        "set-new", "set-add-eq-o", "set-del-eq-o", "set-union", "set-intersect",
        "set-diff",
    };
    if (!nm) return false;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strcmp(nm, names[i]) == 0) return true;
    return false;
}

static bool ov_call_is_fresh_ctor(const Expr *x) {
    x = ov_peel(x);
    if (!x || x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor) return false;
    const Binding *fb = x->as.call_.fn_binding;
    return fb && fb->is_global && ov_fresh_ctor_name(ov_fn_name(fb));
}

/* Does the static callee `fb` keep nothing of argument `i`?  An inline-C
 * body is taken at its frame's word (`#reads` / `#writes` name the
 * parameter); a Turmeric body at its inferred mask.  A free operation frees
 * what it is handed and is the caller's explicit drop, never a lend. */
static bool ov_callee_lends(const Binding *fb, uint32_t i) {
    if (!fb || i >= 32) return false;
    const char *nm = ov_fn_name(fb);
    if (ov_free_op_name(nm)) return false;
    if (fb->body_is_inline_c) {
        if (i < 64 && (fb->reads_params_mask & ((uint64_t)1 << i))) return true;
        if (fb->writes_declared && (fb->writes_param_mask & (1u << i))) return true;
        return false;
    }
    return (fb->owned_vec_nonretain_mask & (1u << i)) != 0;
}

/* P7: set while owned_vec_infer_masks computes owned_payload_nonretain_mask:
 * a `match` binder of a type-variable payload is then the handle itself. */
static bool g_ov_payload_alias;

/* P7: an argument of type `at` hands its payload in -- an `(Option C)` of a
 * container, whose `Some` binder is the container itself, or (computing the
 * payload mask) a sum over type variables. */
static bool ov_payload_owner_arg(const Type *at) {
    if (!at) return false;
    return ov_optc_inner(at, NULL) || ov_csum_def(at) || ov_dsum_def(at) ||
           (g_ov_payload_alias && ov_sum_over_tyvars(at));
}

/* ov_callee_lends for argument `i` of type `at`: a payload handed in must be
 * lent too (`unwrap` returns its argument's payload: for an `(Option (Vec
 * int))` that is the container). */
static bool ov_callee_lends_arg(const Binding *fb, uint32_t i, const Type *at) {
    if (!ov_callee_lends(fb, i)) return false;
    if (!ov_payload_owner_arg(at) || fb->body_is_inline_c) return true;
    return (fb->owned_payload_nonretain_mask & (1u << i)) != 0;
}

/* ov_callee_lends_arg, or a container the callee may hand back as its value
 * (owned_vec_returns_param_mask): the caller then takes the call's value for
 * the handle. */
static bool ov_callee_lends_or_returns_arg(const Binding *fb, uint32_t i, const Type *at) {
    if (ov_callee_lends_arg(fb, i, at)) return true;
    /* (or an optional container, whose payload the callee may hand back:
     * `(take-it o)`, `(unwrap o)`) */
    return fb && i < 32 && !fb->body_is_inline_c && at &&
           ((ov_is_container(at) && !ov_payload_owner_arg(at)) || ov_optc_inner(at, NULL)) &&
           (fb->owned_vec_returns_param_mask & (1u << i)) != 0;
}

/* P7: a deep sum (ov_dsum_def) parameter `i` of `fb` the owned analysis lends.
 * A caller walks what it lent after the call -- a local's scope drop, a fresh
 * argument's hoist -- so the base's own pass (emit_core.c own_compute) must not
 * read the parameter as consumed: its match would discharge the sub-spines
 * the caller's walk frees again (heap-use-after-free). */
bool elab_owned_param_lent_dsum(const Binding *fb, uint32_t i, const Type *t) {
    if (!g_opt_owned_containers || g_interpret_mode || !fb || !t || i >= 32) return false;
    if (fb->body_is_inline_c || !ov_dsum_def(t)) return false;
    return ov_callee_lends_arg(fb, i, t);
}

static bool ov_ok(OvWalk *w, const Expr *x, bool value_free);
static uint32_t ov_holder_fields(OvWalk *w, const Expr *init, const Binding *lb, int *fs,
                                 uint32_t room);
static bool ov_ctor_local_slots(OvWalk *w, const Expr *c, const AdtDef *def,
                                const AdtDef *root, uint8_t *path, uint32_t depth, int *fs,
                                uint32_t *n, uint32_t room);
/* P5: a slot of a struct for a container -- a top-level field `fi` (code
 * fi), or a container of a nested inline part (code OV_SLOT_LEAF + its
 * index among ov_struct_leaves). */
#define OV_SLOT_LEAF 64
static bool ov_slot_path(const AdtDef *def, int code, uint8_t *path, uint32_t *n);
static int ov_masked_call_field(const Expr *x, const Binding *v, const AdtDef *def,
                                const Expr **at);
static uint32_t ov_masked_call_fields(const Expr *x, const Binding *v, const AdtDef *def,
                                      int *fs, const Expr **ats, uint32_t room);
static bool ov_holder_walk(const Binding *t, uint32_t fi, const LetBinding *rest,
                           uint32_t n_rest, const Expr *body);
static bool ov_scope_has_tail_use_later(const Binding *v, const LetBinding *lb,
                                        uint32_t n_later, const Expr *body);
static int ov_part_alias_walk(OvWalk *w, const Expr *init, const Binding *lb,
                              const LetBinding *rest, uint32_t n_rest, const Expr *body,
                              bool rename);
static const Symbol *g_ov_cur_fn;
/* The parameters of the function elab_owned_check_reads is checking (P7:
 * a call through one of them, ov_arg_lends_fn); none elsewhere. */
static Binding *const *g_ov_cur_params;
static uint32_t g_ov_cur_n_params;
/* ...and the function itself (its owned_held_* facts), or NULL. */
static Binding *g_ov_cur_fnb;

/* P5: is `init` a call that may hand the handle (or its payload) back as
 * its value -- `(take-it v)`, `(unwrap v)`, `(add v 1)`, a function whose
 * owned_vec_returns_param_mask has the handle's position?  A local bound to
 * it is then the handle, as one bound to the handle itself is: what it does
 * is what the handle does.  With `walk`, the call's other arguments must
 * keep nothing of the handle. */
static bool ov_returns_call_alias(OvWalk *w, const Expr *init, bool walk) {
    const Expr *x = ov_peel(init);
    if (!x || x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor ||
        !call_dispatch_is_static(x) || x->as.call_.wants_tailcall)
        return false;
    const Binding *fb = x->as.call_.fn_binding;
    if (!fb || !fb->is_global || fb->body_is_inline_c || !fb->owned_vec_returns_param_mask ||
        (g_ov_cur_fn && fb->name == g_ov_cur_fn))
        return false;
    if (!ov_is_container(&x->type) && !ov_optc_inner(&x->type, NULL)) return false;
    int hj = -1;
    for (uint32_t i = 0; i < x->as.call_.n_args && i < 32 && hj < 0; i++) {
        const Expr *ra = x->as.call_.args[i];
        if ((fb->owned_vec_returns_param_mask & (1u << i)) && ov_is_v_var(w, ra) &&
            ov_callee_lends_or_returns_arg(fb, i, &ra->type))
            hj = (int)i;
    }
    if (hj < 0) return false;
    if (!walk) return true;
    for (uint32_t i = 0; i < x->as.call_.n_args; i++)
        if ((int)i != hj && !ov_ok(w, x->as.call_.args[i], false)) return false;
    return ov_ok(w, x->as.call_.dict_arg, false);
}

/* P5: does `ret` hand the handle to the function's value -- `(return v)`, or
 * a constructor holding it once, `(return (Some v))`, whose other arguments
 * keep nothing of it?  Recorded in w->rets: the scope drop the caller adds is
 * skipped on that path (return_.moved), and the function's own freshness
 * reads the return as handing the local over (ov_vret_visit). */
static const Expr *ov_unhoist_ctor(const Expr *x, const Expr **hoist);
static const Expr *ov_unhoist_arg(const Expr *hoist, const Expr *a);
static bool ov_struct_depth1_containers(const AdtDef *sd);
/* `(Found v n)`: a struct of containers built over the handle, one of its
 * fields the handle once; its other fields keep nothing of it.  0 no, 1 yes,
 * -1 it keeps the handle some other way. */
static int ov_ret_struct_hands(OvWalk *w, const Expr *a) {
    const Expr *ih = NULL;
    const Expr *sc = ov_unhoist_ctor(ov_peel(a), &ih);
    const AdtDef *sd = sc && sc->kind == EX_CALL ? ov_byval_struct(&sc->type) : NULL;
    if (!sd || sc->as.call_.ctor != sd->ctors[0] || !ov_struct_depth1_containers(sd))
        return 0;
    int hit = 0;
    for (uint32_t fi = 0; fi < sc->as.call_.n_args; fi++) {
        const Expr *fa = ov_unhoist_arg(ih, sc->as.call_.args[fi]);
        if (ov_is_v_var(w, fa)) {
            if (hit) return -1;
            hit = 1;
            continue;
        }
        if (!ov_ok(w, fa, false)) return -1;
    }
    return hit;
}
static const Expr *ov_ret_drop_inner(const Expr *x, const Binding *v, bool *own);
static bool ov_ret_hands(OvWalk *w, const Expr *ret) {
    if (!w->v || w->sv || w->v_ref || w->n_rets == 8) return false;
    /* (under the drops ov_ret_drops gave it for other locals) */
    bool own = false;
    const Expr *rv = ov_ret_drop_inner(ov_peel(ret->as.return_.value), w->v, &own);
    if (!rv || own) return false;
    if (rv->kind != EX_VAR) {
        const Expr *c = rv, *lt = NULL;
        if (c->kind == EX_LET && elab_let_is_ctl_hoist(c)) {
            lt = c;
            c = ov_peel(c->as.let_.body);
        }
        if (!c || c->kind != EX_CALL || !c->as.call_.ctor) return false;
        uint32_t n = lt ? lt->as.let_.n : c->as.call_.n_args;
        bool hit = false;
        for (uint32_t i = 0; i < n; i++) {
            const Expr *a = lt ? lt->as.let_.bindings[i].init : c->as.call_.args[i];
            int sh = ov_is_v_var(w, a) ? 1 : ov_ret_struct_hands(w, a);
            if (sh < 0) return false;
            if (sh) {
                if (hit) return false;   /* two owners of one container */
                hit = true;
                continue;
            }
            if (!ov_ok(w, a, false)) return false;
        }
        if (!hit) return false;
        for (uint32_t i = 0; lt && i < c->as.call_.n_args; i++)
            if (!ov_ok(w, c->as.call_.args[i], false)) return false;
    } else if (!ov_is_v_var(w, rv)) {
        return false;
    }
    w->rets[w->n_rets++] = (Expr *)ret;
    return true;
}

/* Record on `ret` that its value takes `v` over (return_.owned_hands). */
static void ov_ret_note_hand(Elab *e, Expr *ret, Binding *v) {
    uint32_t n = ret->as.return_.n_owned_hands;
    for (uint32_t i = 0; i < n; i++)
        if (ret->as.return_.owned_hands[i] == v) return;
    Binding **hs = (Binding **)arena_alloc(e->arena, (n + 1) * sizeof(Binding *));
    if (n) memcpy(hs, ret->as.return_.owned_hands, n * sizeof(Binding *));
    hs[n] = v;
    ret->as.return_.owned_hands = hs;
    ret->as.return_.n_owned_hands = n + 1;
}
static uint32_t ov_do_value_items(const Expr *d);
static const Expr *ov_arg_hoist_call(const Expr *x);
static bool ov_ctor_lends(OvWalk *w, const Expr *a, bool *found, int depth);
static const Expr *ov_unhoist_arg(const Expr *hoist, const Expr *a);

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
        case EX_VAR:
            return ov_is_v(w, x->as.var.binding) ||
                   (w->sv && x->as.var.binding == w->sv);
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            if (!c) return true;
            for (uint32_t i = 0; i < c->n_captures; i++)
                if (ov_is_v(w, c->captures[i]) || (w->sv && c->captures[i] == w->sv))
                    return true;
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

/* P7: a tentative lend.  fwd_gen_order elaborates a callee with an owning
 * parameter before its callers, but a cycle cannot be ordered: its first
 * member sees the others' forward declarations, whose lend facts are not
 * inferred yet.  So while a scope-drop walk runs (g_ov_tent set), a local
 * handed to such a callee counts as lent, and the lend is recorded with the
 * drop the walk allows.  Once every body is inferred,
 * elab_owned_resolve_tentative_lends checks each one against the callee's
 * final facts; a drop with one the callee does not grant is emptied, which
 * is the move the call was before.  The cycle's other members see this one
 * inferred, as before. */
#define OV_MAX_TENT 8
typedef struct {
    const Binding *callee;
    uint32_t       param;
    bool           whole_struct;   /* owned_struct_lend_mask, not the container masks */
    Type           at;
} OvTent;
typedef struct {
    OvTent   t[OV_MAX_TENT];
    uint32_t n;
} OvTentSet;
static OvTentSet *g_ov_tent;

typedef struct OvTentPending {
    struct OvTentPending *next;
    Expr                 *drop;    /* the EX_DEFER the walk allowed */
    uint32_t              n;
    OvTent                t[OV_MAX_TENT];
} OvTentPending;

/* A Turmeric function whose lend facts are not inferred yet but will be: a
 * global defn reached before its body. */
static bool ov_callee_uninferred(const Binding *fb) {
    return fb && fb->is_global && !fb->nonretain_inferred && !fb->body_is_inline_c &&
           !fb->is_extern_c && !fb->closure_fn_binding && !fb->is_param &&
           !fb->is_instance_method;
}

static bool ov_tent_take(const Binding *fb, uint32_t i, bool whole_struct, const Type *at) {
    if (!g_ov_tent || i >= 32 || !ov_callee_uninferred(fb) || g_ov_tent->n == OV_MAX_TENT)
        return false;
    OvTent *t = &g_ov_tent->t[g_ov_tent->n++];
    t->callee = fb;
    t->param = i;
    t->whole_struct = whole_struct;
    if (at) t->at = *at;
    else memset(&t->at, 0, sizeof t->at);
    return true;
}

static void ov_tent_register(Elab *e, Expr *drop, const OvTentSet *s) {
    if (!s || s->n == 0 || !drop) return;
    OvTentPending *p = (OvTentPending *)arena_alloc(e->arena, sizeof *p);
    memset(p, 0, sizeof *p);
    p->drop = drop;
    p->n = s->n;
    memcpy(p->t, s->t, s->n * sizeof s->t[0]);
    p->next = (OvTentPending *)e->owned_tent_pending;
    e->owned_tent_pending = p;
}

static bool ov_callee_lends_or_returns_arg(const Binding *fb, uint32_t i, const Type *at);

void elab_owned_resolve_tentative_lends(Elab *e) {
    OvTentPending *p = (OvTentPending *)e->owned_tent_pending;
    e->owned_tent_pending = NULL;
    for (; p; p = p->next) {
        bool ok = true;
        for (uint32_t k = 0; k < p->n && ok; k++) {
            const OvTent *t = &p->t[k];
            const Binding *fb = t->callee;
            if (!fb->nonretain_inferred) ok = false;
            else if (t->whole_struct) ok = (fb->owned_struct_lend_mask & (1u << t->param)) != 0;
            else ok = ov_callee_lends_or_returns_arg(fb, t->param, &t->at);
        }
        if (ok || !p->drop || p->drop->kind != EX_DEFER) continue;
        /* In place: a `return` from a later init may run the same call
         * (ov_owe_init_returns), and it is cancelled there too. */
        Expr *nil = expr_new(e->arena, EX_NIL_LIT, TYPE_NIL, p->drop->span);
        if (p->drop->as.defer_.body) *p->drop->as.defer_.body = *nil;
        else p->drop->as.defer_.body = nil;
        p->drop->as.defer_.n_captures = 0;
    }
}

/* `value_free`: this expression's VALUE is discarded (or read by something
 * that keeps nothing), so it may BE the handle.  False: the value is bound,
 * returned, stored or passed on, so it must not be. */
/* P5: a `set!` of the walk's `^mut` local `v` (or, in field mode, of its
 * struct `sv`) that the scope may take: no alias of the handle live, no
 * explicit free before it, and a fresh value -- a fresh container
 * (owned_vec_init_is_fresh, or a local handed over: ov_mvset_has), or for a
 * struct a fresh struct or a rebuild over the struct itself, whose source is
 * then the value's to take (exempt).  1: taken (the value walked); 2:
 * taken, but a borrow of an element is in scope, so the replaced container
 * is not freed (no record); 0: refused; -1: not such a `set!` (the
 * caller's usual rule applies). */
static bool ov_struct_whole_fresh(const Expr *x, const AdtDef *def, int depth);
static bool ov_rebuild_src_nodes(const Expr *x, const Binding *a, const AdtDef *def,
                                 const Expr **nodes, uint32_t *n, int depth);
/* P5: may `x`, bound by a `let` or matched, be (or hold) a borrow of an
 * element of the walk's `^mut` container -- an owning value, not fresh,
 * that names it?  A read (`(map-get g a)`), a field of one, a callee that
 * returns one: none is told apart, so any such value counts. */
static bool ov_elem_borrow(const OvWalk *w, const Expr *x) {
    if (!w->mut_set_ok || !w->v || !x) return false;
    if (!ov_owning_elem_type(&x->type)) return false;
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    OvKind k = ov_container_kind(&w->v->type, &val, &key);
    if (!ov_owning_elem_type(&val) &&
        !((k == OC_MAP || k == OC_MUTMAP) && ov_owning_elem_type(&key)))
        return false;
    if (owned_vec_init_is_fresh(x)) return false;
    return ov_mentions(w, x);
}

static int ov_mut_set_accept(OvWalk *w, const Expr *x) {
    if (!w->mut_set_ok || !x || x->kind != EX_SET) return -1;
    const Expr *val = x->as.set_.value;
    if (w->v && x->as.set_.target == w->v) {
        if (w->n_alias || w->saw_free ||
            !(owned_vec_init_is_fresh(val) || ov_mvset_has(x)))
            return -1;
        if (!ov_ok(w, val, false)) return 0;
        /* A borrow of an element in scope: the replaced container is left
         * as it was (a leak, as before), and the scope frees the last. */
        return w->n_eborrow ? 2 : 1;
    }
    if (w->sv && !w->spath_n && x->as.set_.target == w->sv) {
        const AdtDef *def = ov_byval_struct(&w->sv->type);
        if (!def || w->n_alias || w->saw_free) return -1;
        const Expr *nodes[8];
        uint32_t nn = 0;
        if (!ov_struct_whole_fresh(val, def, 0) &&
            !ov_rebuild_src_nodes(val, w->sv, def, nodes, &nn, 0))
            return -1;
        if (w->n_exempt + nn > OV_MAX_ALIAS) { w->overflow = true; return 0; }
        uint32_t ne = w->n_exempt;
        for (uint32_t q = 0; q < nn; q++) w->exempt[w->n_exempt++] = nodes[q];
        bool ok = ov_ok(w, val, false);
        w->n_exempt = ne;
        return ok ? 1 : 0;
    }
    return -1;
}

/* P5: is `b` a reset of the walk's `^mut` container local -- `(set! v NEW)`
 * of a fresh NEW that cannot panic, `v` itself (no alias live) and no
 * explicit free seen? */
static bool ov_reinit_quiet(const Expr *x, int d);
static bool ov_reinit_set(const OvWalk *w, const Expr *b) {
    b = ov_peel(b);
    return w->mut_set_ok && w->v && b && b->kind == EX_SET && b->as.set_.target == w->v &&
           !w->n_alias && !w->saw_free && owned_vec_init_is_fresh(b->as.set_.value) &&
           ov_reinit_quiet(b->as.set_.value, 0);
}

/* The move of `v` (an R1 move, Binding.owned_moves) the statement `a` is --
 * an argument of a store primitive's call, `(vec-push! out v)` -- or NULL.
 * (A store primitive stores last: nothing that could panic runs after the
 * container is the owner's.) */
static const char *ov_fn_name(const Binding *fb);
static const Expr *ov_reinit_move(const Binding *v, const Expr *a) {
    if (!v || v->owned_n_moves == 0 || v->owned_n_moves > 4) return NULL;
    a = ov_peel(a);
    if (!a || a->kind != EX_CALL || a->as.call_.fn_expr || a->as.call_.ctor) return NULL;
    const Binding *fb = a->as.call_.fn_binding;
    const char *nm = ov_fn_name(fb);
    if (!fb || !fb->is_global || !nm ||
        !(strcmp(nm, "vec-push!") == 0 || strcmp(nm, "mutmap-set!") == 0 ||
          strcmp(nm, "mutmap-set-o!") == 0 || strcmp(nm, "vec-set!") == 0 ||
          strcmp(nm, "vec-set-o!") == 0 || strcmp(nm, "vec-insert!") == 0))
        return NULL;
    const Expr *m = NULL;
    for (uint32_t k = 0; k < a->as.call_.n_args; k++)
        for (uint32_t i = 0; i < v->owned_n_moves; i++)
            if (ov_peel(a->as.call_.args[k]) == v->owned_moves[i]) {
                if (m) return NULL;   /* (moved twice) */
                m = v->owned_moves[i];
            }
    return m;
}

/* Is `x` a value that cannot panic -- a literal, a variable, a stdlib
 * constructor over such values (and what `vec-of` expands to)?  The reset
 * of ov_reinit_run runs while its local's old value is the owner's, and a
 * panic there would fire the scope's drop of it. */
static bool ov_reinit_quiet(const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 8) return false;
    switch (x->kind) {
        case EX_NIL_LIT: case EX_BOOL_LIT: case EX_INT_LIT: case EX_FLOAT_LIT:
        case EX_CSTR_LIT: case EX_VAR:
            return true;
        case EX_LET:
            for (uint32_t i = 0; i < x->as.let_.n; i++)
                if (!ov_reinit_quiet(x->as.let_.bindings[i].init, d + 1)) return false;
            return ov_reinit_quiet(x->as.let_.body, d + 1);
        case EX_DO:
            for (uint32_t i = 0; i < x->as.do_.n; i++)
                if (!ov_reinit_quiet(x->as.do_.items[i], d + 1)) return false;
            return true;
        case EX_CALL: {
            if (x->as.call_.fn_expr || x->as.call_.ctor) return false;
            const Binding *fb = x->as.call_.fn_binding;
            const char *nm = ov_fn_name(fb);
            if (!fb || !fb->is_global || !nm ||
                !(strcmp(nm, "vec-new") == 0 || strcmp(nm, "vec-empty-like__") == 0 ||
                  strcmp(nm, "vec-push!") == 0 || strcmp(nm, "mutmap-new") == 0 ||
                  strcmp(nm, "map-new") == 0 || strcmp(nm, "set-new") == 0))
                return false;
            for (uint32_t k = 0; k < x->as.call_.n_args; k++)
                if (!ov_reinit_quiet(x->as.call_.args[k], d + 1)) return false;
            return true;
        }
        default:
            return false;
    }
}

/* Could control leave `x` other than by its value -- a `return` (a `?`), a
 * continuation captured, an effect performed, a transaction retried? */
static bool ov_reinit_exits_visit(const Expr *c, void *ud) {
    (void)ud;
    switch (c->kind) {
        case EX_RETURN: case EX_SHIFT: case EX_SHIFT0: case EX_CALLCC:
        case EX_CLONEABLE_SHIFT: case EX_PERFORM: case EX_RETRY: case EX_CHECK:
            return true;
        case EX_FN: case EX_FN_DEF: case EX_CLOSURE:
            return false;
        default:
            return cps_visit_children(c, ov_reinit_exits_visit, NULL);
    }
}
static bool ov_reinit_exits(const Expr *x) {
    return x && ov_reinit_exits_visit(x, NULL);
}

/* Does `x` hold one of the R1 moves of `v`? */
typedef struct { const Binding *v; bool hit; } OvHasMove;
static bool ov_has_move_visit(const Expr *c, void *ud) {
    OvHasMove *f = (OvHasMove *)ud;
    for (uint32_t i = 0; i < f->v->owned_n_moves && i < 4; i++)
        if (c == f->v->owned_moves[i]) { f->hit = true; return true; }
    return cps_visit_children(c, ov_has_move_visit, ud);
}
static bool ov_has_move_of(const Binding *v, const Expr *x) {
    OvHasMove f = { v, false };
    if (x && v->owned_n_moves) ov_has_move_visit(x, &f);
    return f.hit;
}

/* P5: the paths of a statement that moves the `^mut` container local `v` on
 * some of them (ov_reinit_run's conditional form): each ends in a move by a
 * store primitive -- its last act -- or holds no move at all, and then ends
 * at a leaf (`keep`, dropped after it) or an `if` with no `else` (`els`). */
typedef struct {
    const Binding *v;
    const Expr    *moves[4];
    uint32_t       n_moves;
    Expr         **keep[8];
    uint32_t       n_keep;
    Expr          *els[8];
    uint32_t       n_els;
} OvCondReinit;
static bool ov_cond_reinit_paths(OvCondReinit *c, Expr **slot, int d) {
    Expr *x = *slot;
    if (!x || d > 10) return false;
    const Expr *m = ov_reinit_move(c->v, x);
    if (m) {
        if (c->n_moves == 4) return false;
        c->moves[c->n_moves++] = m;
        return true;
    }
    switch (x->kind) {
        case EX_IF:
            if (ov_has_move_of(c->v, x->as.if_.cond) ||
                !ov_cond_reinit_paths(c, &x->as.if_.then_, d + 1))
                return false;
            if (x->as.if_.else_or_null)
                return ov_cond_reinit_paths(c, &x->as.if_.else_or_null, d + 1);
            if (c->n_els == 8) return false;
            c->els[c->n_els++] = x;
            return true;
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            if (nv == 0) return false;
            for (uint32_t i = 0; i < x->as.do_.n; i++)
                if (i + 1 != nv && ov_has_move_of(c->v, x->as.do_.items[i])) return false;
            return ov_cond_reinit_paths(c, &x->as.do_.items[nv - 1], d + 1);
        }
        case EX_LET:
            if (elab_let_is_ctl_hoist(x)) break;
            for (uint32_t i = 0; i < x->as.let_.n; i++)
                if (ov_has_move_of(c->v, x->as.let_.bindings[i].init)) return false;
            return ov_cond_reinit_paths(c, &x->as.let_.body, d + 1);
        case EX_MATCH:
            if (x->as.match_.n_arms == 0 || ov_has_move_of(c->v, x->as.match_.scrutinee))
                return false;
            for (uint32_t a = 0; a < x->as.match_.n_arms; a++)
                if (ov_has_move_of(c->v, x->as.match_.arms[a].guard) ||
                    !ov_cond_reinit_paths(c, &x->as.match_.arms[a].body, d + 1))
                    return false;
            return true;
        default:
            break;
    }
    if (ov_has_move_of(c->v, x)) return false;
    /* (a path that leaves keeps it for the scope's drop) */
    if (x->type.kind == TY_NEVER || x->kind == EX_RETURN || x->kind == EX_PANIC ||
        x->kind == EX_PANIC_WITH)
        return true;
    if (c->n_keep == 8) return false;
    c->keep[c->n_keep++] = slot;
    return true;
}

/* The conditional form's analysis of the statement `x` (NULL when it is not
 * one: it must branch, and move `v`). */
static bool ov_cond_reinit_of(OvCondReinit *c, const Binding *v, Expr *x) {
    memset(c, 0, sizeof *c);
    c->v = v;
    if (!x || !(x->kind == EX_IF || x->kind == EX_DO || x->kind == EX_LET ||
                x->kind == EX_MATCH))
        return false;
    if (!ov_has_move_of(v, x)) return false;
    Expr *tmp = x;
    return ov_cond_reinit_paths(c, &tmp, 0) && c->n_moves > 0;
}

/* P5: two statements of a `do`, items[i] and items[i+1]: a move of the
 * walk's `^mut` container local into an owner by a store primitive, and a
 * reset of it at once -- `(vec-push! out cur) (set! cur (vec-new))`.  The
 * local owns a container at every point but between the two, where nothing
 * can panic (a panic fires the scope's drop) or leave, so the move is taken
 * as given and the reset frees nothing (what it replaces is the owner's
 * now).  The move may be a branch's: `(when c (vec-push! out cur))`, each
 * path of it ending in a move or naming none (ov_cond_reinit_paths) -- the
 * others then drop the local at their leaves (ov_reinit_cond_patch).  `nv`:
 * the `do`'s value items.  Returns i + 1 (the pair walked), 0 when items[i]
 * starts no such pair, -1 when refused. */
static int ov_reinit_run(OvWalk *w, Expr *const *items, uint32_t nv, uint32_t i) {
    if (!w->mut_set_ok || !w->v || i + 1 >= nv) return 0;
    if (!ov_reinit_set(w, items[i + 1])) return 0;
    OvCondReinit c;
    const Expr *m = ov_reinit_move(w->v, items[i]);
    if (m) {
        memset(&c, 0, sizeof c);
        c.moves[c.n_moves++] = m;
    } else if (!ov_cond_reinit_of(&c, w->v, items[i]) ||
               w->n_reinit_cond == 4) {
        return 0;
    }
    if (ov_reinit_exits(items[i])) return 0;
    const Expr *b = ov_peel(items[i + 1]);
    if (w->n_exempt + c.n_moves > OV_MAX_ALIAS) { w->overflow = true; return -1; }
    uint32_t ne = w->n_exempt;
    for (uint32_t q = 0; q < c.n_moves; q++) w->exempt[w->n_exempt++] = c.moves[q];
    bool ok = ov_ok(w, items[i], /*value_free=*/true);
    w->n_exempt = ne;
    /* (an explicit free of it after the move would free the owner's) */
    if (!ok || w->saw_free || w->n_alias) return -1;
    if (!ov_ok(w, b->as.set_.value, false)) return -1;
    for (uint32_t q = 0; q < c.n_moves; q++) {
        bool dup = false;
        for (uint32_t r = 0; r < w->n_reinit && !dup; r++) dup = w->reinit[r] == c.moves[q];
        if (!dup && w->n_reinit < 4) w->reinit[w->n_reinit++] = c.moves[q];
    }
    if (!m) {
        bool dup = false;
        for (uint32_t r = 0; r < w->n_reinit_cond && !dup; r++) dup = w->reinit_cond[r] == items[i];
        if (!dup) w->reinit_cond[w->n_reinit_cond++] = items[i];
    }
    return (int)(i + 1);
}

/* Is the move `m` of the `^mut` container local `v` one the next statement
 * of its `do` re-makes (ov_reinit_run's shape, syntactically; the walk
 * checks the rest)? */
typedef struct { const Binding *v; const Expr *m; bool hit; } OvReinitFind;
static bool ov_reinit_find_visit(const Expr *c, void *ud) {
    OvReinitFind *f = (OvReinitFind *)ud;
    if (f->hit || !c) return false;
    if (c->kind == EX_DO) {
        uint32_t nv = ov_do_value_items(c);
        for (uint32_t i = 0; i + 1 < nv; i++) {
            if (ov_reinit_move(f->v, c->as.do_.items[i]) != f->m) {
                OvCondReinit cr;
                bool in = false;
                if (ov_cond_reinit_of(&cr, f->v, c->as.do_.items[i]))
                    for (uint32_t q = 0; q < cr.n_moves && !in; q++) in = cr.moves[q] == f->m;
                if (!in) continue;
            }
            const Expr *b = ov_peel(c->as.do_.items[i + 1]);
            if (b && b->kind == EX_SET && b->as.set_.target == f->v &&
                owned_vec_init_is_fresh(b->as.set_.value) && ov_reinit_quiet(b->as.set_.value, 0)) {
                f->hit = true;
                return false;
            }
            break;
        }
    }
    cps_visit_children(c, ov_reinit_find_visit, ud);
    return false;
}
static bool ov_move_reinit_paired(const Binding *v, const Expr *m, const Expr *const *later,
                                  uint32_t nl, const Expr *body) {
    OvReinitFind f = { v, m, false };
    for (uint32_t i = 0; i < nl && !f.hit; i++) ov_reinit_find_visit(later[i], &f);
    if (!f.hit) ov_reinit_find_visit(body, &f);
    return f.hit;
}
/* Does `x` name the binding `b` -- read it, `set!` it, capture it -- or hold
 * inline C, which could? */
typedef struct { const Binding *b; bool sets_only; bool hit; } OvNamesB;
static bool ov_names_b_visit(const Expr *c, void *ud) {
    OvNamesB *f = (OvNamesB *)ud;
    if (f->hit) return true;
    if (!c) return false;
    switch (c->kind) {
        case EX_VAR:
            if (!f->sets_only && c->as.var.binding == f->b) f->hit = true;
            break;
        case EX_SET:
            if (c->as.set_.target == f->b) f->hit = true;
            break;
        case EX_CLOSURE: {
            const struct Closure *cl = c->as.closure_.closure;
            if (!cl) { f->hit = true; break; }
            for (uint32_t i = 0; i < cl->n_captures && !f->sets_only; i++)
                if (cl->captures[i] == f->b) f->hit = true;
            break;
        }
        case EX_INLINE_C:
            f->hit = true;
            break;
        default:
            break;
    }
    if (f->hit) return true;
    return cps_visit_children(c, ov_names_b_visit, ud);
}
static bool ov_names_b(const Binding *b, const Expr *x, bool sets_only) {
    OvNamesB f = { b, sets_only, false };
    if (x) ov_names_b_visit(x, &f);
    return f.hit;
}

/* Is `b` a reset of `v` that ov_reinit_run takes -- `(set! v NEW)` of a quiet
 * fresh NEW (syntactically; the walk checks the rest)? */
static bool ov_reinit_is_reset(const Binding *v, const Expr *b) {
    b = ov_peel(b);
    return b && b->kind == EX_SET && b->as.set_.target == v &&
           owned_vec_init_is_fresh(b->as.set_.value) && ov_reinit_quiet(b->as.set_.value, 0);
}

/* Do the statements `between` leave the reset value `val` as it was: nothing
 * there assigns a variable it reads, and none of those is a cell or a global
 * that a call there could assign? */
typedef struct { Expr *const *between; uint32_t n; bool ok; } OvResetStable;
static bool ov_reset_stable_visit(const Expr *c, void *ud) {
    OvResetStable *f = (OvResetStable *)ud;
    if (!f->ok) return true;
    if (c && c->kind == EX_VAR) {
        const Binding *vb = c->as.var.binding;
        if (!vb || vb->is_global || vb->is_mut_cell) { f->ok = false; return true; }
        for (uint32_t q = 0; q < f->n; q++)
            if (ov_names_b(vb, f->between[q], /*sets_only=*/true)) { f->ok = false; return true; }
    }
    return c ? cps_visit_children(c, ov_reset_stable_visit, ud) : false;
}

/* P5: `(vec-push! out cur) (set! c (+ c 1)) (set! cur (vec-new))` -- a move of
 * the `^mut` container local `v` and its reset with statements between.
 * Between the two the local would hold the owner's container, and a panic
 * there would fire the scope's drop of it, so ov_reinit_run takes only the
 * adjacent pair.  When nothing between names the local, none of it can
 * leave (a `return` there would see the fresh container where the program
 * had the moved one), it assigns nothing the reset reads, and the reset is
 * not the `do`'s value unless what it passes over is the same kind of unit,
 * the reset is moved up next to the move: the program computes the same
 * values, and the local owns a fresh container at every point between. */
static void ov_reinit_hoist_do(const Binding *v, Expr *d) {
    uint32_t nv = ov_do_value_items(d);
    Expr **it = d->as.do_.items;
    for (uint32_t i = 0; i + 2 < nv; i++) {
        OvCondReinit cr;
        if (!ov_reinit_move(v, it[i]) && !ov_cond_reinit_of(&cr, v, it[i])) continue;
        if (ov_reinit_is_reset(v, it[i + 1])) continue;
        for (uint32_t j = i + 1; j < nv; j++) {
            if (!ov_reinit_is_reset(v, it[j])) {
                if (ov_names_b(v, it[j], false) || ov_reinit_exits(it[j])) break;
                continue;
            }
            if (j == nv - 1 && it[j - 1]->type.kind != it[j]->type.kind) break;
            OvResetStable st = { it + i + 1, j - i - 1, true };
            ov_reset_stable_visit(ov_peel(it[j])->as.set_.value, &st);
            if (!st.ok) break;
            Expr *r = it[j];
            for (uint32_t q = j; q > i + 1; q--) it[q] = it[q - 1];
            it[i + 1] = r;
            break;
        }
    }
}
static bool ov_reinit_hoist_visit(const Expr *c, void *ud) {
    if (!c) return false;
    if (c->kind == EX_DO) ov_reinit_hoist_do((const Binding *)ud, (Expr *)c);
    cps_visit_children(c, ov_reinit_hoist_visit, ud);
    return false;
}
static void ov_reinit_hoist(const Binding *v, const Expr *const *later, uint32_t nl,
                            const Expr *body) {
    if (!v->is_mut || v->is_mut_cell || v->owned_n_moves == 0 || v->owned_n_moves > 4)
        return;
    for (uint32_t i = 0; i < nl; i++) ov_reinit_hoist_visit(later[i], (void *)v);
    ov_reinit_hoist_visit(body, (void *)v);
}

/* Is every move of the `^mut` container local `v` re-made at once? */
static bool ov_moves_all_reinit(const Binding *v, const Expr *const *later, uint32_t nl,
                                const Expr *body) {
    if (!v->is_mut || v->is_mut_cell || v->owned_n_moves == 0 || v->owned_n_moves > 4)
        return false;
    for (uint32_t i = 0; i < v->owned_n_moves; i++)
        if (!ov_move_reinit_paired(v, v->owned_moves[i], later, nl, body)) return false;
    return true;
}

/* P5: a lambda that captures the handle lends it while it is called -- when
 * nothing calls it after the scope ends.  The caller has checked that: the
 * lambda is an argument to a parameter the callee only calls
 * (nonretain_param_mask, `^borrow`), or a local whose every use is a call or
 * such an argument (closure_binding_escapes).  Here, the lambda's body: it
 * may use the handle as the scope may, but not as its result -- a lambda's
 * result outlives the call.  A `^mut` capture is a cell the lambda could
 * reassign, so it does not lend.  Returns false when the lambda does not
 * capture the handle (the caller walks it as before). */
bool closure_binding_escapes(const Expr *e, const Binding *b);
bool closure_let_binding_escapes(const Expr *let, uint32_t idx);
static bool ov_lam_lends(OvWalk *w, const Expr *lam) {
    lam = ov_peel_fn_arg(lam);
    if (!lam || lam->kind != EX_CLOSURE || w->v_ref) return false;
    const struct Closure *c = lam->as.closure_.closure;
    if (!c || !c->fn || !c->fn->body) return false;
    if (c->is_shift_receiver || c->is_effect_payload) return false;
    bool hit = false;
    for (uint32_t i = 0; i < c->n_captures; i++) {
        const Binding *cb = c->captures[i];
        if (!cb || !(ov_is_v(w, cb) || (w->sv && cb == w->sv))) continue;
        if (cb->is_mut || cb->is_mut_cell) return false;
        hit = true;
    }
    if (!hit) return false;
    bool rf = w->ret_free, ms = w->mut_set_ok, sf = w->saw_free, rh = w->ret_hand;
    uint32_t na = w->n_alias;
    w->ret_free = false;
    w->ret_hand = false;   /* a lambda's `return` leaves the lambda */
    w->mut_set_ok = false;
    w->saw_free = false;
    bool ok = ov_ok(w, c->fn->body, /*value_free=*/false);
    /* An explicit free in the body would run once per call. */
    if (w->saw_free) ok = false;
    w->ret_free = rf;
    w->ret_hand = rh;
    w->mut_set_ok = ms;
    w->saw_free = sf;
    w->n_alias = na;
    return ok && !w->overflow;
}

/* Is the static call `x`'s parameter `i` one the callee only calls? */
static bool ov_param_only_called(const Expr *x, uint32_t i) {
    const Binding *fb = x->as.call_.fn_binding;
    if (x->as.call_.fn_expr || !fb || !fb->is_global || !call_dispatch_is_static(x) ||
        x->as.call_.ctor)
        return false;
    if (fb->type.kind == TY_FN && i < fb->type.as.fn.arity && fb->type.as.fn.arg_flags &&
        FN_ARG_FLAG(fb->type.as.fn, i, FA_BORROW))
        return true;
    return i < 32 && fb->nonretain_inferred && (fb->nonretain_param_mask & (1u << i));
}

/* P5: the same for a call that returns such a lambda -- `(make-sum v)`, the
 * handle given to a parameter in the callee's owned_result_views_mask.  The
 * call is walked as any other, with the handle accepted in those slots.
 * Returns false when the handle fills none (the caller walks it as before). */
static bool ov_view_call_lends(OvWalk *w, const Expr *call) {
    call = ov_peel_fn_arg(call);
    if (!call || call->kind != EX_CALL || call->as.call_.fn_expr || w->v_ref) return false;
    const Binding *fb = call->as.call_.fn_binding;
    if (!fb || !fb->is_global || !fb->owned_result_views_mask) return false;
    bool hit = false;
    for (uint32_t i = 0; i < call->as.call_.n_args && i < 32; i++)
        if ((fb->owned_result_views_mask & (1u << i)) && ov_is_v_var(w, call->as.call_.args[i]))
            hit = true;
    if (!hit) return false;
    const Expr *sv = w->view_call;
    w->view_call = call;
    bool ok = ov_ok(w, call, /*value_free=*/false);
    w->view_call = sv;
    return ok;
}

/* A lambda over the handle, or a call returning one (ov_view_call_lends). */
static bool ov_lam_or_view_lends(OvWalk *w, const Expr *x) {
    const Expr *p = ov_peel_fn_arg(x);
    if (p && p->kind == EX_CALL) return ov_view_call_lends(w, p);
    return ov_lam_lends(w, x);
}

/* ...and a `let`'s binding `i` bound to such a lambda, which the rest of the
 * `let` only calls or lends so. */
static bool ov_lam_let_lends(OvWalk *w, const Expr *let, uint32_t i) {
    const Expr *lam = ov_peel_fn_arg(let->as.let_.bindings[i].init);
    const Binding *lb = let->as.let_.bindings[i].binding;
    if (let->kind != EX_LET || !lam || !lb ||
        !(lam->kind == EX_CLOSURE || (lam->kind == EX_CALL && lb->type.kind == TY_FN)))
        return false;
    if (closure_let_binding_escapes(let, i)) return false;
    return ov_lam_or_view_lends(w, lam);
}

/* The bindings the scope walk's `later` inits belong to (the scope's own
 * `let`), so a lambda bound there is asked the same. */
static const LetBinding *g_ov_scope_lb;
static uint32_t g_ov_scope_nl;
static bool ov_lam_later_lends(OvWalk *w, const Expr *const *later, uint32_t n, uint32_t i,
                               const Expr *body) {
    if (!g_ov_scope_lb || i >= g_ov_scope_nl || g_ov_scope_lb[i].init != later[i])
        return false;
    const Binding *lb = g_ov_scope_lb[i].binding;
    const Expr *lam = ov_peel_fn_arg(later[i]);
    if (!lb || !lam ||
        !(lam->kind == EX_CLOSURE || (lam->kind == EX_CALL && lb->type.kind == TY_FN)))
        return false;
    for (uint32_t j = i + 1; j < n; j++)
        if (closure_binding_escapes(later[j], lb)) return false;
    if (closure_binding_escapes(body, lb)) return false;
    return ov_lam_or_view_lends(w, lam);
}

static bool ov_ok(OvWalk *w, const Expr *x, bool value_free) {
    if (!x) return true;
    if (w->n_exempt && ov_is_exempt(w, x)) return true;
    /* P5: a call's arguments run in order, so one that borrows an element
     * of the handle is held while a later one runs -- a `set!` there frees
     * nothing (n_eborrow). */
    if (x->kind == EX_CALL && w->mut_set_ok && x != w->eb_call) {
        bool eb = false;
        for (uint32_t i = 0; !eb && i + 1 < x->as.call_.n_args; i++)
            eb = ov_elem_borrow(w, x->as.call_.args[i]);
        if (eb) {
            const Expr *sc = w->eb_call;
            w->eb_call = x;
            w->n_eborrow++;
            bool r = ov_ok(w, x, value_free);
            w->n_eborrow--;
            w->eb_call = sc;
            return r;
        }
    }
    switch (x->kind) {
        case EX_VAR:
            if (w->sv && x->as.var.binding == w->sv) return value_free;
            return !ov_is_v(w, x->as.var.binding) || value_free;
        case EX_GET_FIELD:
            {
                /* P7: a field of a carrier sum's binder of a struct of
                 * containers (ov_csum_binder), or of such a parameter: a
                 * container is the handle, a plain field a value of its own. */
                const Expr *se = ov_peel(x->as.get_field_.struct_expr);
                const Binding *sb = (se && se->kind == EX_VAR) ? se->as.var.binding : NULL;
                if (sb && ov_is_v(w, sb) && ov_csum_type_cstruct(&sb->type))
                    return !(ov_is_container(&x->type) || ov_csum_type_closure(&x->type)) ||
                           value_free;
                /* P7: down a chain of field reads of such a parameter nesting
                 * parts of containers, `(.ys (.inn p))`: a container or a part
                 * of them is the handle. */
                for (int g = 0; se && se->kind == EX_GET_FIELD && g < 8; g++)
                    se = ov_peel(se->as.get_field_.struct_expr);
                sb = (se && se->kind == EX_VAR) ? se->as.var.binding : NULL;
                if (sb && ov_is_v(w, sb) && !w->sv && ov_nested_cstruct(&sb->type))
                    return !(ov_is_container(&x->type) || ov_csum_type_closure(&x->type) ||
                             ov_nested_part(&x->type, 1) || ov_csum_def(&x->type)) ||
                           value_free;
            }
            if (w->spath_n) {
                /* P7 S4: the handle at its path, or a nested part holding it
                 * read out whole, is kept unless its value is discarded; any
                 * other field is a value of its own. */
                uint8_t p[4];
                uint32_t n = ov_sv_chain(w, x, p);
                if (n) {
                    if (n <= w->spath_n && memcmp(p, w->spath, n) == 0) return value_free;
                    return true;
                }
                break;
            }
            if (ov_is_sv_var(w, x->as.get_field_.struct_expr))
                /* The container field is the handle; any other field is a
                 * value of its own. */
                return x->as.get_field_.field_idx != w->sfield || value_free;
            break;
        case EX_SET_FIELD:
            if (w->spath_n && (ov_is_sv_var(w, x->as.set_field_.receiver) ||
                               ov_sv_chain(w, x->as.set_field_.receiver, (uint8_t[4]){0}))) {
                /* P7 S4: a store into the handle's path (or above it). */
                uint8_t p[5];
                uint32_t n = ov_is_sv_var(w, x->as.set_field_.receiver)
                                 ? 0 : ov_sv_chain(w, x->as.set_field_.receiver, p);
                if (n < 4 && x->as.set_field_.field_idx <= 255) {
                    p[n++] = (uint8_t)x->as.set_field_.field_idx;
                    if (n <= w->spath_n && memcmp(p, w->spath, n) == 0) return false;
                }
                return ov_ok(w, x->as.set_field_.value, false);
            }
            if (ov_is_sv_var(w, x->as.set_field_.receiver))
                return x->as.set_field_.field_idx != w->sfield &&
                       ov_ok(w, x->as.set_field_.value, false);
            break;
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
            if (w->env_lam == x) return true;
            /* (P5: computing owned_result_views_mask, the function's own
             * result -- a lambda whose body lends the handle.) */
            if (w->lam_view && value_free && ov_lam_lends(w, x)) return true;
            for (uint32_t i = 0; i < c->n_captures; i++)
                if (ov_is_v(w, c->captures[i]) || (w->sv && c->captures[i] == w->sv))
                    return false;
            return true;
        }
        case EX_DO: {
            /* The block's value is its last item before the scope-exit drop
             * glue a let appends (an inner owned local's drop is not it). */
            uint32_t nv = ov_do_value_items(x);
            for (uint32_t i = 0; i < x->as.do_.n; i++) {
                if (i + 1 < nv) {
                    int r = ov_reinit_run(w, x->as.do_.items, nv, i);
                    if (r < 0) return false;
                    if (r > 0) { i = (uint32_t)r; continue; }
                }
                bool val = (i + 1 == nv);
                if (!ov_ok(w, x->as.do_.items[i], val ? value_free : true))
                    return false;
            }
            return true;
        }
        case EX_LET:
        case EX_LETREC: {
            /* P5: a `set!` ov_mut_set_patch rewrote is walked as the `set!`;
             * the free of the container it replaced is the scope's own. */
            const Expr *ms = ov_mut_set_patched(x);
            if (ms) {
                /* Already patched: checked as one, never recorded again. */
                int acc = ov_mut_set_accept(w, ms);
                if (acc >= 0) return acc != 0;
                return ov_ok(w, ms, value_free);
            }
            /* P5: the arguments elab_owned_hoist_fresh_args bound ahead of a
             * call are walked as that call's arguments, where they are. */
            const Expr *hc = ov_arg_hoist_call(x);
            if (hc) {
                const Expr *sl = w->arghoist, *sc = w->arghoist_call;
                w->arghoist = x;
                w->arghoist_call = hc;
                bool ok = ov_ok(w, x->as.let_.body, value_free);
                w->arghoist = sl;
                w->arghoist_call = sc;
                return ok;
            }
            uint32_t saved = w->n_alias, saved_eb = w->n_eborrow;
            bool ok = true;
            for (uint32_t i = 0; ok && i < x->as.let_.n; i++) {
                const Expr *init = x->as.let_.bindings[i].init;
                const Binding *lb = x->as.let_.bindings[i].binding;
                /* A binding of an exempt move -- a place rewrite's
                 * `__ov_place_new` -- holds its new owner's value. */
                if (w->n_exempt && init && ov_is_exempt(w, ov_peel(init))) continue;
                if (x->kind == EX_LET && lb &&
                    (ov_is_v_var(w, init) || ov_returns_call_alias(w, init, true))) {
                    /* A local bound to the handle is the handle: follow it.
                     * (So is one bound to a call that may hand it back.) */
                    if (w->n_alias == OV_MAX_ALIAS) { w->overflow = true; ok = false; break; }
                    w->alias[w->n_alias++] = lb;
                    continue;
                }
                /* P5: a lambda over the handle the rest only calls. */
                if (ov_lam_let_lends(w, x, i)) continue;
                /* P5: a local of a nested part on the handle's path. */
                if (x->kind == EX_LET) {
                    int pa = ov_part_alias_walk(w, init, lb, x->as.let_.bindings + i + 1,
                                                x->as.let_.n - i - 1, x->as.let_.body, false);
                    if (pa == 0) { ok = false; continue; }
                    if (pa == 1) continue;
                }
                /* P5: a struct local built over the handle, `(let [t (Bag 1
                 * kids)] ...)`, holds it for the rest of the `let`. */
                if (x->kind == EX_LET) {
                    int hfs[4];
                    uint32_t nh = ov_holder_fields(w, init, lb, hfs, 4);
                    if (nh) {
                        for (uint32_t h = 0; h < nh; h++)
                            if (!ov_holder_walk(lb, (uint32_t)hfs[h], x->as.let_.bindings + i + 1,
                                                x->as.let_.n - i - 1, x->as.let_.body))
                                ok = false;
                        continue;
                    }
                }
                if (!ov_ok(w, init, /*value_free=*/false)) ok = false;
                if (ok && ov_elem_borrow(w, init)) w->n_eborrow++;
            }
            if (ok) ok = ov_ok(w, x->as.let_.body, value_free);
            w->n_alias = saved;
            w->n_eborrow = saved_eb;
            return ok;
        }
        case EX_IF:
            return ov_ok(w, x->as.if_.cond, true) &&
                   ov_ok(w, x->as.if_.then_, value_free) &&
                   ov_ok(w, x->as.if_.else_or_null, value_free);
        case EX_MATCH: {
            /* Destructuring the handle hands out its fields (the data
             * pointer): strict.  P7: a glued sum's arms copy its payload
             * struct out (a plain struct, which owns nothing), so matching
             * one keeps nothing -- unless an arm binds the whole value. */
            bool glued_scrut = false;
            {
                const Expr *sc = ov_peel(x->as.match_.scrutinee);
                if (sc && ((sc->kind == EX_VAR && ov_is_v(w, sc->as.var.binding)) ||
                           (w->v_ref && sc->kind == EX_DEREF && ov_is_v_var(w, sc))) &&
                    (ov_glued_sum(&sc->type) || ov_sum_over_tyvars(&sc->type))) {
                    glued_scrut = true;
                    for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                        if (x->as.match_.arms[i].pattern.is_var) glued_scrut = false;
                }
            }
            /* P7: an optional container's arms bind its container: each
             * binder is the handle for its arm.  So, computing the payload
             * mask, is a sum over type variables' binder of a type-variable
             * payload (the payload may be a container). */
            {
                const Expr *sc = ov_peel(x->as.match_.scrutinee);
                bool optc = sc && ov_optc_inner(&sc->type, NULL);
                /* (a carrier sum's container binders, OV_CSUM_PLACE's; a deep
                 * sum's node binders too, OV_DSUM_PLACE's) */
                bool dsum = sc && ov_dsum_def(&sc->type);
                bool csum = sc && (ov_csum_def(&sc->type) || dsum);
                if (sc && ov_is_v_var(w, sc) &&
                    (optc || csum || (g_ov_payload_alias && ov_sum_over_tyvars(&sc->type)))) {
                    for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                        const MatchPattern *pt = &x->as.match_.arms[i].pattern;
                        uint32_t saved = w->n_alias;
                        if (pt->is_var && pt->var_binding) {
                            if (w->n_alias == OV_MAX_ALIAS) { w->overflow = true; return false; }
                            w->alias[w->n_alias++] = pt->var_binding;
                        }
                        for (uint32_t j = 0; pt->bindings && j < pt->n_bindings; j++) {
                            if (!pt->bindings[j]) continue;
                            if (csum ? !(ov_csum_binder(pt->bindings[j]) ||
                                         (dsum && ov_dsum_binder_type(&pt->bindings[j]->type)))
                                     : (!optc && pt->bindings[j]->type.kind != TY_TYVAR))
                                continue;
                            if (w->n_alias == OV_MAX_ALIAS) { w->overflow = true; return false; }
                            w->alias[w->n_alias++] = pt->bindings[j];
                        }
                        bool ok = ov_ok(w, x->as.match_.arms[i].guard, true) &&
                                  ov_ok(w, x->as.match_.arms[i].body, value_free);
                        w->n_alias = saved;
                        if (!ok) return false;
                    }
                    return true;
                }
            }
            if (!glued_scrut && !ov_ok(w, x->as.match_.scrutinee, false)) return false;
            /* (Its binders may borrow an element of the handle.) */
            uint32_t saved_eb = w->n_eborrow;
            if (ov_elem_borrow(w, x->as.match_.scrutinee)) w->n_eborrow++;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (!ov_ok(w, x->as.match_.arms[i].guard, true) ||
                    !ov_ok(w, x->as.match_.arms[i].body, value_free)) {
                    w->n_eborrow = saved_eb;
                    return false;
                }
            w->n_eborrow = saved_eb;
            return true;
        }
        case EX_WHILE:
            return ov_ok(w, x->as.while_.cond, true) &&
                   ov_ok(w, x->as.while_.body, true);
        case EX_SET:
            /* P5: a `^mut` container local reassigned a fresh owner, with no
             * alias of it live to keep the old one: the caller frees the old
             * value at the `set!` (ov_mut_set_patch), the scope the last. */
            {
                int ms = ov_mut_set_accept(w, x);
                if (ms >= 0) {
                    if (!ms) return false;
                    if (ms == 2) return true;
                    for (uint32_t i = 0; i < w->n_sets; i++)
                        if (w->sets[i] == x) return true;
                    if (w->n_sets == OV_MAX_ALIAS) { w->overflow = true; return false; }
                    w->sets[w->n_sets++] = (Expr *)x;
                    return true;
                }
            }
            /* Reassigning the handle: the container the scope frees would no
             * longer be the one it built. */
            if (ov_is_v(w, x->as.set_.target) || (w->sv && x->as.set_.target == w->sv))
                return false;
            return ov_ok(w, x->as.set_.value, false);
        case EX_RETURN: {
            const Expr *rv = ov_peel(x->as.return_.value);
            /* ov_ret_drops: `(return (do DROP X))` drops the local as it
             * leaves without it -- its own drop, not a use: X is the value.
             * Another local's drop there, a layer of its own, names only
             * that local. */
            if (w->v) {
                bool own = false;
                const Expr *in = ov_ret_drop_inner(rv, w->v, &own);
                if (own) return ov_ok(w, in, false);
                rv = in;
            }
            if (w->sv && w->sv_own_drops) {
                bool own = false;
                const Expr *in = ov_ret_drop_inner(rv, w->sv, &own);
                if (own) return ov_ok(w, in, false);
            }
            if (w->ret_free && w->v && rv && rv->kind == EX_VAR && rv->as.var.binding == w->v)
                return true;
            if (w->ret_hand && ov_ret_hands(w, x)) return true;
            return ov_ok(w, x->as.return_.value, false);
        }
        case EX_DEFER:
            /* A user defer runs at scope exit, AFTER the drop appended below
             * (defers run last-in first-out). */
            if (x->as.defer_.is_drop_glue && w->sv && w->sv_own_drops &&
                x->as.defer_.owned_container_drop && ov_drop_captures(x, w->sv))
                return true;
            if (x->as.defer_.is_drop_glue) return ov_ok(w, x->as.defer_.body, true);
            return !ov_mentions(w, x->as.defer_.body);
        case EX_CALL: {
            if (x->as.call_.fn_expr) {
                /* An indirect callee may keep anything it is handed.  (P7 S3:
                 * calling the handle itself -- a struct's closure field --
                 * keeps nothing.) */
                if (!ov_is_v_var(w, x->as.call_.fn_expr) &&
                    /* P5: a lambda over the handle a call returns, called
                     * at once -- `((make-sum v) 5)`. */
                    !ov_view_call_lends(w, x->as.call_.fn_expr) &&
                    !ov_ok(w, x->as.call_.fn_expr, false))
                    return false;
                for (uint32_t i = 0; i < x->as.call_.n_args; i++)
                    if (!ov_ok(w, x->as.call_.args[i], false)) return false;
                return ov_ok(w, x->as.call_.dict_arg, false);
            }
            {
                /* P5: a `^borrow` getter of the struct, `(tag-of o)`, is the
                 * field read `(.tag o)` (EX_GET_FIELD above): the handle at
                 * its field is kept unless the value is discarded or lent
                 * (the caller's own ov_is_v_var), any other field is not. */
                uint32_t pf = ov_sv_projection(w, x);
                if (pf) {
                    if (w->spath_n) return w->spath[0] == pf - 1 ? value_free : true;
                    return pf - 1 != w->sfield || value_free;
                }
                /* ...and a getter of its part, `(inn-of o)`, the read `(.inn
                 * o)`: the part holding the handle is kept unless its value
                 * is discarded; another part is a value of its own. */
                uint8_t pp[4];
                uint32_t pn = w->sv ? ov_sv_chain(w, x, pp) : 0;
                if (pn) {
                    if (w->spath_n)
                        return (pn <= w->spath_n && memcmp(pp, w->spath, pn) == 0)
                                   ? value_free : true;
                    return pp[0] != w->sfield || value_free;
                }
            }
            const Binding *fb = x->as.call_.fn_binding;
            bool fb_static = fb && fb->is_global && call_dispatch_is_static(x) &&
                             !x->as.call_.ctor;
            const char *nm = ov_fn_name(fb);
            const Expr *hoist = (x == w->arghoist_call) ? w->arghoist : NULL;
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                if (hoist) a = ov_unhoist_arg(hoist, a);
                if (w->n_exempt && ov_is_exempt(w, a)) continue;
                /* P7 S2: the struct lent by reference to a `&T` parameter
                 * the callee only lends. */
                if (ov_is_sv_ref(w, a)) {
                    if (fb_static && i < 32 && (fb->owned_struct_lend_mask & (1u << i)))
                        continue;
                    return false;
                }
                /* P5: the struct itself, handed by value to a parameter the
                 * callee only lends -- a move in the base language, so it
                 * is not read again, but its containers stay this scope's
                 * to free. */
                if (ov_is_sv_var(w, a) && ov_peel(a)->kind == EX_VAR) {
                    if (fb_static && i < 32 && (fb->owned_struct_lend_mask & (1u << i)))
                        continue;
                    if (fb_static && ov_tent_take(fb, i, true, NULL)) continue;
                    return false;
                }
                /* P5: a nested part holding the handle, read out whole and
                 * handed by value to a parameter the callee only lends --
                 * `(show (. o inner))` -- lends the handle with it. */
                if (w->spath_n && fb_static && i < 32 &&
                    (fb->owned_struct_lend_mask & (1u << i))) {
                    uint8_t pp[4];
                    uint32_t pn = ov_sv_chain(w, a, pp);
                    if (pn && pn < w->spath_n && memcmp(pp, w->spath, pn) == 0) continue;
                }
                /* P5: a struct built over the handle -- `(rs (S 3 v))` --
                 * handed straight to a parameter the callee only lends is a
                 * temporary the call lends, and the handle with it. */
                if (fb_static && i < 32 && ov_byval_struct(&a->type) && ov_mentions(w, a)) {
                    bool found = false;
                    if (ov_ctor_lends(w, a, &found, 0) && found &&
                        ((fb->owned_struct_lend_mask & (1u << i)) ||
                         ov_tent_take(fb, i, true, NULL)))
                        continue;
                }
                /* P7: the handle lent by reference, `(& v)`, to a `&C`
                 * parameter the callee only lends. */
                if (ov_is_v_ref(w, a)) {
                    if (fb_static && i < 32 && (fb->owned_struct_lend_mask & (1u << i)))
                        continue;
                    return false;
                }
                if (ov_is_v_var(w, a)) {
                    if (fb_static && i == 0 && ov_free_op_name(nm)) {
                        w->saw_free = true;
                        continue;
                    }
                    /* P5: a parameter the callee's returned lambda views
                     * (owned_result_views_mask), where the caller has checked
                     * that the lambda is only called in scope -- or, computing
                     * that mask, is this function's own result. */
                    if (fb_static && i < 32 && (fb->owned_result_views_mask & (1u << i)) &&
                        (w->view_call == x || (w->lam_view && value_free)))
                        continue;
                    if (!fb_static || (!ov_callee_lends_or_returns_arg(fb, i, &a->type) &&
                                       !ov_tent_take(fb, i, false, &a->type)))
                        return false;
                    /* A callee that keeps nothing may still hand the handle
                     * back as its result -- only a result of a container type
                     * can be it, and not one a constructor (or a persistent
                     * map / set operation) made fresh. */
                    if (!value_free && ov_is_container(&x->type) && !ov_call_is_fresh_ctor(x) &&
                        /* P5: nor can a function that returns a container it
                         * built on every path -- `(let [toks (lex src)] ...)`. */
                        !fb->owned_vec_returns_fresh &&
                        /* ...nor a Turmeric callee that lends this argument:
                         * its own walk took its value for never the
                         * argument -- a builder recursing over its input,
                         * `(go s (+ i 1) out)`, lends `s` (a greatest fixed
                         * point, as the mask is). */
                        !(!fb->body_is_inline_c && ov_callee_lends_arg(fb, i, &a->type)) &&
                        /* P7 N: a read or take hands out an element, not the
                         * container. */
                        !((int)i == ov_call_read_arg(x) || (i == 0 && ov_take_op_name(nm))))
                        return false;
                    continue;
                }
                /* A closure handed to a fn-typed parameter the callee only
                 * calls (closure-drop-glue S1c), through the fat/poly wrap
                 * the call site adds: lent. */
                if (fb_static && i < 32 && fb->nonretain_inferred &&
                    (fb->nonretain_param_mask & (1u << i))) {
                    const Expr *pa = ov_peel_fn_arg(a);
                    if (pa && ov_is_v_var(w, pa)) continue;
                }
                /* P5: a lambda over the handle, to such a parameter. */
                if (ov_param_only_called(x, i) && ov_lam_or_view_lends(w, a)) continue;
                /* A container-valued argument this callee lends -- `(vec-len
                 * (g v))` with `g` handing `v` back, or the builder chain
                 * `(add (add v 1) 2)` as a statement -- may BE the handle
                 * when this call's own value is discarded or a plain scalar,
                 * so it can neither be the handle nor borrow an element of
                 * it (a closure read out of it is a borrow R2 does not see
                 * through the inner call). */
                bool arg_free = fb_static && a && ov_is_container(&a->type) &&
                                ov_callee_lends_or_returns_arg(fb, i, &a->type) &&
                                (value_free || localowned_scalar_kind(x->type.kind));
                if (!ov_ok(w, a, arg_free)) return false;
            }
            return ov_ok(w, x->as.call_.dict_arg, false);
        }
        default:
            break;
    }
    /* Everything else: the handle may not be any operand's value. */
    OvVisit u = { w, true };
    cps_visit_children(x, ov_visit_strict, &u);
    return u.ok;
}

/* Does `scope` (the inits after the binding, then the body) keep `v` in the
 * let?  `body_value_free`: the let's own value may be the handle (the caller
 * asks this for "the let yields its local").  Sets *saw_free. */
/* P5: the `let` bindings `later` are the inits of, while a struct local's
 * field walks run (elab_owned_container_scope_drops): a later binding of the
 * same `let` bound to the field, `(let [s (make) xs (. s items)] ...)`, is
 * the handle, as a nested `let`'s is. */
static const LetBinding *g_ov_later_lb;
static uint32_t g_ov_later_n; /* how many g_ov_later_lb has */
static bool ov_scope_walk(OvWalk *w, const Expr *const *later, uint32_t n_later,
                          const Expr *body, bool body_value_free, bool *saw_free) {
    for (uint32_t i = 0; i < n_later; i++) {
        /* (A container local's rename, `(let [xs (vec-new) ys xs] ...)`, is
         * it too -- not a `^mut` one, whose `set!` would free it.) */
        const Binding *lb = ((w->sv || w->v) && g_ov_later_lb && i < g_ov_later_n &&
                             g_ov_later_lb[i].init == later[i])
                                ? g_ov_later_lb[i].binding : NULL;
        if (lb && !w->sv && (lb->is_mut || lb->is_mut_cell)) lb = NULL;
        if (lb && ov_is_v_var(w, later[i])) {
            if (w->n_alias == OV_MAX_ALIAS) { w->overflow = true; return false; }
            w->alias[w->n_alias++] = lb;
            continue;
        }
        /* P5: a later binding of a call that may hand the handle back,
         * `(let [__ov_arg_N (maybe 7) v (take-it __ov_arg_N)] ...)` (the
         * hidden local elab_owned_returns_arg_hoist binds), is the handle. */
        const Binding *rb = (g_ov_later_lb && i < g_ov_later_n &&
                             g_ov_later_lb[i].init == later[i])
                                ? g_ov_later_lb[i].binding : NULL;
        if (rb && ov_returns_call_alias(w, later[i], true)) {
            if (w->n_alias == OV_MAX_ALIAS) { w->overflow = true; return false; }
            w->alias[w->n_alias++] = rb;
            continue;
        }
        if (ov_lam_later_lends(w, later, n_later, i, body)) continue;
        /* P5: a later binding of a nested part on the handle's path. */
        if (rb && i < g_ov_later_n) {
            uint32_t nr = n_later < g_ov_later_n ? n_later : g_ov_later_n;
            int pa = ov_part_alias_walk(w, later[i], rb, g_ov_later_lb + i + 1, nr - i - 1,
                                        body, false);
            if (pa == 0) return false;
            if (pa == 1) continue;
        }
        /* P5: a later binding of a struct built over the handle holds it for
         * the rest of the `let` (ov_holder_walk). */
        if (rb && i < g_ov_later_n) {
            int hfs[4];
            uint32_t nh = ov_holder_fields(w, later[i], rb, hfs, 4);
            if (nh) {
                uint32_t nr = n_later < g_ov_later_n ? n_later : g_ov_later_n;
                for (uint32_t h = 0; h < nh; h++)
                    if (!ov_holder_walk(rb, (uint32_t)hfs[h], g_ov_later_lb + i + 1, nr - i - 1,
                                        body))
                        return false;
                continue;
            }
        }
        if (!ov_ok(w, later[i], false)) return false;
        if (ov_elem_borrow(w, later[i])) w->n_eborrow++;
    }
    if (!ov_ok(w, body, body_value_free)) return false;
    if (w->overflow) return false;
    if (saw_free) *saw_free = w->saw_free;
    return true;
}

/* P5: is `init` a constructor of the by-value struct local `lb` that takes
 * the handle itself as one container field and keeps nothing of it in the
 * others -- `(let [t (Bag 1 kids)] ...)`?  The field's index, or -1.  The
 * struct holds the handle where the handle's own scope can still see it
 * (ov_holder_walk); in the base language the constructor moves the local,
 * a move ov_moved_by_alias reads as this hold. */
static uint32_t ov_holder_fields(OvWalk *w, const Expr *init, const Binding *lb, int *fs,
                                 uint32_t room) {
    /* (Not a `^mut` handle: a `set!` of it while the struct still holds the
     * old container would free that under the struct.) */
    if (!w->v || w->sv || w->v_ref || w->spath_n || !lb || lb->is_mut || lb->is_mut_cell ||
        w->v->is_mut || w->v->is_mut_cell || w->mut_set_ok)
        return 0;
    const AdtDef *def = ov_byval_struct(&lb->type);
    const Expr *c = ov_peel(init);
    if (!def || !c || c->kind != EX_CALL || c->as.call_.fn_expr) return 0;
    /* ...or a call of a function that builds the struct over it, `(let [t
     * (wrap kids)] ...)`, which holds it as one field on every path
     * (owned_struct_param_fields) and only lends its other arguments. */
    if (!c->as.call_.ctor) {
        const Expr *ats[4];
        uint32_t n = ov_masked_call_fields(c, w->v, def, fs, ats, room < 4 ? room : 4);
        if (!n) return 0;
        for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
            bool held = false;
            for (uint32_t j = 0; j < n; j++) held |= c->as.call_.args[i] == ats[j];
            if (held) continue;
            if (!ov_ok(w, c->as.call_.args[i], false)) return 0;
        }
        return n;
    }
    uint8_t path[4];
    uint32_t n = 0;
    if (!ov_ctor_local_slots(w, c, def, def, path, 0, fs, &n, room)) return 0;
    return n;
}

/* The slots of `root` the constructor tree `c` (of `def`, at `path[0..depth)`)
 * writes the handle into -- a field, or a nested inline part's container
 * (OV_SLOT_LEAF + its leaf index) -- added to fs[*n]; false when it writes
 * it anywhere else, or another argument keeps it.  (P5: written into more
 * than one, `(H v v)`, `(Outer (Inner v) v)`: held by each -- the struct
 * frees none of them, the handle's scope once.) */
static int ov_leaf_code(const AdtDef *def, const uint8_t *path, uint32_t n);
static const AdtDef *ov_field_part(const AdtDef *def, uint32_t fi, int depth);
static const AdtDef *ov_field_boxed(const AdtDef *def, uint32_t fi);
static bool ov_ctor_local_slots(OvWalk *w, const Expr *c, const AdtDef *def,
                                const AdtDef *root, uint8_t *path, uint32_t depth, int *fs,
                                uint32_t *n, uint32_t room) {
    if (depth >= 4 || !c || c->kind != EX_CALL || c->as.call_.fn_expr ||
        c->as.call_.ctor != def->ctors[0] || c->as.call_.n_args != def->ctors[0]->n_fields)
        return false;
    for (uint32_t fi = 0; fi < c->as.call_.n_args && fi < 64; fi++) {
        const Expr *fa = ov_peel(c->as.call_.args[fi]);
        OvKind k;
        path[depth] = (uint8_t)fi;
        if (fa && fa->kind == EX_VAR && ov_is_v_var(w, fa)) {
            if (*n >= room || !ov_struct_field_container(def, fi, &k)) return false;
            int code = depth == 0 ? (int)fi : ov_leaf_code(root, path, depth + 1);
            if (code < 0) return false;
            fs[(*n)++] = code;
            continue;
        }
        const AdtDef *pd = ov_field_part(def, fi, 1);
        if (pd && !ov_field_boxed(def, fi) && fa && fa->kind == EX_CALL &&
            fa->as.call_.ctor == pd->ctors[0] && ov_mentions(w, fa)) {
            if (!ov_ctor_local_slots(w, fa, pd, root, path, depth + 1, fs, n, room))
                return false;
            continue;
        }
        if (!ov_ok(w, c->as.call_.args[fi], false)) return false;
    }
    return true;
}

/* P5: does the struct local `t`, holding the handle as field `fi`, stay in
 * the rest of its `let` -- the later bindings `rest`, then `body` -- as a
 * struct of containers does (P5's field mode: field `fi` is the handle; `t`
 * itself only read through fields, discarded, or lent)?  Then the handle's
 * scope drop, after `t`'s scope, frees it.  Not when `t` is in a tail call
 * the emitter may loop (ov_scope_has_tail_use), nor freed by hand. */
static bool ov_holder_walk(const Binding *t, uint32_t fi, const LetBinding *rest,
                           uint32_t n_rest, const Expr *body) {
    if (ov_scope_has_tail_use_later(t, rest, n_rest, body)) return false;
    OvWalk w2;
    memset(&w2, 0, sizeof w2);
    w2.sv = t;
    w2.sfield = fi;
    /* (A nested part's container: the walk follows its path.) */
    if (fi >= OV_SLOT_LEAF) {
        uint32_t pn = 0;
        if (!ov_slot_path(ov_byval_struct(&t->type), (int)fi, w2.spath, &pn)) return false;
        w2.spath_n = pn;
        w2.sfield = UINT32_MAX;
    }
    for (uint32_t j = 0; j < n_rest; j++) {
        const Expr *init = rest[j].init;
        const Binding *lb = rest[j].binding;
        if (lb && !lb->is_mut && !lb->is_mut_cell && ov_is_v_var(&w2, init)) {
            if (w2.n_alias == OV_MAX_ALIAS) return false;
            w2.alias[w2.n_alias++] = lb;
            continue;
        }
        /* (a local of the nested part that holds it, `i (. t inn)`) */
        int pa = ov_part_alias_walk(&w2, init, lb, rest + j + 1, n_rest - j - 1, body, false);
        if (pa == 0) return false;
        if (pa == 1) continue;
        if (!ov_ok(&w2, init, false)) return false;
        if (ov_elem_borrow(&w2, init)) w2.n_eborrow++;
    }
    if (!ov_ok(&w2, body, false)) return false;
    return !w2.overflow && !w2.saw_free;
}

/* P5: is `init` a read of a nested part on the handle's path, `(. o inn)`
 * of the walk at `(. (. o inn) ys)`, bound to the local `lb` -- a copy of
 * the part, whose own field at the rest of the path is the handle?  1 when
 * the rest of its `let` (`rest`, then `body`) only lends it there (a walk of
 * `lb` at that path, as ov_holder_walk walks a holder), 0 when it does more,
 * -1 when `init` is no such read.  `lb`'s copy goes with its scope, inside
 * the handle's.  `rename`: (within such a walk) a local bound to the part
 * itself, `j i`, is one too. */
static int ov_part_alias_walk(OvWalk *w, const Expr *init, const Binding *lb,
                              const LetBinding *rest, uint32_t n_rest, const Expr *body,
                              bool rename) {
    if (!w->sv || !lb || lb->is_mut || lb->is_mut_cell || !ov_byval_struct(&lb->type))
        return -1;
    uint8_t p[4];
    uint32_t n = 0;
    const Expr *pi = ov_peel(init);
    if (rename && pi && pi->kind == EX_VAR && ov_is_sv_var(w, pi) &&
        ov_byval_struct(&lb->type) == ov_byval_struct(&w->sv->type)) {
        n = 0;
    } else {
        if (w->spath_n < 2) return -1;
        n = ov_sv_chain(w, init, p);
        if (n == 0 || n >= w->spath_n || memcmp(p, w->spath, n) != 0) return -1;
    }
    uint32_t total = w->spath_n ? w->spath_n : 1;
    if (ov_scope_has_tail_use_later(lb, rest, n_rest, body)) return 0;
    OvWalk w2;
    memset(&w2, 0, sizeof w2);
    w2.sv = lb;
    if (!w->spath_n) {
        w2.sfield = w->sfield;        /* (a rename in field mode) */
    } else if (total - n == 1) {
        w2.sfield = w->spath[n];
    } else {
        w2.sfield = UINT32_MAX;
        w2.spath_n = (uint8_t)(total - n);
        memcpy(w2.spath, w->spath + n, w2.spath_n);
    }
    for (uint32_t q = 0; q < w->n_exempt && w2.n_exempt < OV_MAX_ALIAS; q++)
        w2.exempt[w2.n_exempt++] = w->exempt[q];
    for (uint32_t j = 0; j < n_rest; j++) {
        const Expr *ri = rest[j].init;
        const Binding *rb = rest[j].binding;
        if (rb && !rb->is_mut && !rb->is_mut_cell && ov_is_v_var(&w2, ri)) {
            if (w2.n_alias == OV_MAX_ALIAS) return 0;
            w2.alias[w2.n_alias++] = rb;
            continue;
        }
        int pa = ov_part_alias_walk(&w2, ri, rb, rest + j + 1, n_rest - j - 1, body, true);
        if (pa == 0) return 0;
        if (pa == 1) continue;
        if (!ov_ok(&w2, ri, false)) return 0;
        if (ov_elem_borrow(&w2, ri)) w2.n_eborrow++;
    }
    if (!ov_ok(&w2, body, false)) return 0;
    return (!w2.overflow && !w2.saw_free) ? 1 : 0;
}

static bool ov_scope_ok(const Binding *v, const Expr *const *later, uint32_t n_later,
                        const Expr *body, bool body_value_free, bool *saw_free) {
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    return ov_scope_walk(&w, later, n_later, body, body_value_free, saw_free);
}

/* The same, letting a `^mut` local of a type ov_mut_set_type accepts take a
 * `set!` of a fresh owner; the `set!` nodes go to `sets` (OV_MAX_ALIAS
 * room), their count to *n_sets. */
static bool ov_scope_ok_sets(const Binding *v, const Expr *const *later, uint32_t n_later,
                             const Expr *body, bool body_value_free, bool *saw_free,
                             Expr **sets, uint32_t *n_sets) {
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    w.mut_set_ok = ov_mut_set_type(v);
    w.ret_free = g_ov_ret_free;
    w.ret_hand = g_ov_ret_hands != NULL;
    bool ok = ov_scope_walk(&w, later, n_later, body, body_value_free, saw_free);
    if (g_ov_reinit_out) {
        g_ov_reinit_out->n = ok ? w.n_reinit : 0;
        g_ov_reinit_out->n_cond = ok ? w.n_reinit_cond : 0;
        if (ok) memcpy(g_ov_reinit_out->cond, w.reinit_cond, w.n_reinit_cond * sizeof(Expr *));
    }
    if (n_sets) *n_sets = ok ? w.n_sets : 0;
    if (ok && sets) memcpy(sets, w.sets, w.n_sets * sizeof(Expr *));
    if (g_ov_ret_hands) {
        g_ov_ret_hands->n = ok ? w.n_rets : 0;
        if (ok) memcpy(g_ov_ret_hands->rets, w.rets, w.n_rets * sizeof(Expr *));
    }
    return ok;
}

/* The same question for field `field` of the struct `sv` (P5's field mode). */
static bool ov_scope_ok_field(const Binding *sv, uint32_t field, const Expr *const *later,
                              uint32_t n_later, const Expr *body, bool *saw_free) {
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.sv = sv;
    w.sfield = field;
    return ov_scope_walk(&w, later, n_later, body, /*body_value_free=*/false, saw_free);
}

/* Does a call in TAIL position of `x` -- or the value of any `return` under
 * it -- that may become a backedge mention the handle?  A `^tailcall`, or a
 * call to the function being defined, which the emitter loops.  A scope-exit
 * drop of a value the call's arguments read cannot move ahead of the call:
 * it would turn a `^tailcall` into TUR-E0716 and quietly cost an unannotated
 * loop its constant stack.  So the drop is not added; the container leaks,
 * as before.  (Any other tail call reading the value is emitted as a call
 * followed by the drop, as for every other owned local.) */
static const Symbol *g_ov_cur_fn;
typedef struct { OvWalk *w; bool found; } OvRet;
static bool ov_tail_mentions(OvWalk *w, const Expr *x);
static bool ov_ret_visit(const Expr *c, void *ud) {
    OvRet *u = (OvRet *)ud;
    if (c->kind == EX_RETURN && ov_tail_mentions(u->w, c->as.return_.value)) {
        u->found = true;
        return true;
    }
    if (c->kind == EX_LET || c->kind == EX_LETREC) {
        /* follow aliases into the nested scope */
        uint32_t saved = u->w->n_alias;
        for (uint32_t i = 0; i < c->as.let_.n; i++) {
            const Binding *lb = c->as.let_.bindings[i].binding;
            if (lb &&
                (ov_is_v_var(u->w, c->as.let_.bindings[i].init) ||
                 ov_returns_call_alias(u->w, c->as.let_.bindings[i].init, false)) &&
                u->w->n_alias < OV_MAX_ALIAS)
                u->w->alias[u->w->n_alias++] = lb;
        }
        bool stop = cps_visit_children(c, ov_ret_visit, ud);
        u->w->n_alias = saved;
        return stop;
    }
    return cps_visit_children(c, ov_ret_visit, ud);
}
/* A value a drop cannot invalidate once it has been computed: a machine
 * number or a bool (emit_fns.c's tco_plain_scalar). */
static bool ov_plain_scalar_kind(TypeKind k) {
    switch (k) {
        case TY_BOOL: case TY_INT: case TY_FLOAT:
        case TY_INT8: case TY_INT16: case TY_INT32: case TY_INT64:
        case TY_UINT8: case TY_UINT16: case TY_UINT32: case TY_UINT64:
        case TY_FLOAT32: case TY_FLOAT64:
            return true;
        default:
            return false;
    }
}
static bool ov_tail_mentions(OvWalk *w, const Expr *x) {
    if (!x) return false;
    switch (x->kind) {
        case EX_ASCRIBE: return ov_tail_mentions(w, x->as.ascribe_.inner);
        case EX_DO: {
            uint32_t n = x->as.do_.n;
            while (n > 0 && x->as.do_.items[n - 1] &&
                   x->as.do_.items[n - 1]->kind == EX_DEFER)
                n--;
            return n > 0 && ov_tail_mentions(w, x->as.do_.items[n - 1]);
        }
        case EX_LET:
        case EX_LETREC: {
            uint32_t saved = w->n_alias;
            for (uint32_t i = 0; i < x->as.let_.n; i++) {
                const Binding *lb = x->as.let_.bindings[i].binding;
                if (lb &&
                    (ov_is_v_var(w, x->as.let_.bindings[i].init) ||
                     ov_returns_call_alias(w, x->as.let_.bindings[i].init, false)) &&
                    w->n_alias < OV_MAX_ALIAS)
                    w->alias[w->n_alias++] = lb;
            }
            bool r = ov_tail_mentions(w, x->as.let_.body);
            w->n_alias = saved;
            return r;
        }
        case EX_IF:
            return ov_tail_mentions(w, x->as.if_.then_) ||
                   ov_tail_mentions(w, x->as.if_.else_or_null);
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (ov_tail_mentions(w, x->as.match_.arms[i].body)) return true;
            return false;
        case EX_CALL: {
            const Binding *fb = x->as.call_.fn_binding;
            bool self = !x->as.call_.fn_expr && fb && g_ov_cur_fn && fb->name == g_ov_cur_fn;
            /* A `^tailcall` to another function cannot have a drop's frame
             * open around it (TUR-E0716): no drop, whatever it reads. */
            if (x->as.call_.wants_tailcall && !self) return true;
            if (!self) return false;
            if (x->as.call_.fn_expr && ov_mentions(w, x->as.call_.fn_expr)) return true;
            /* A self call is a backedge: the emitter evaluates its arguments
             * into temporaries and fires the open drops before it jumps
             * (proper-tail-calls T4).  An argument that is a plain number --
             * `(go (+ k 1) (+ acc (bfs g 0)))` -- has read what it needs of
             * the handle by then and holds nothing of it. */
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                if (a && ov_mentions(w, a) && !ov_plain_scalar_kind(a->type.kind)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* Does `x` reach a backedge -- a `^tailcall` or a call to the function
 * being defined, which the emitter loops -- in tail position, or as the value
 * of a `return` under it?  A drop that the scope's uses of the dropped local
 * keep live (a `match` on it: tco_drop_use_ok, emit_fns.c) takes the loop off
 * its backedge, so an optional container or sum local's drop is not added
 * over one. */
static bool ov_tail_backedge(const Expr *x, int d) {
    if (!x || d > 64) return false;
    switch (x->kind) {
        case EX_ASCRIBE: return ov_tail_backedge(x->as.ascribe_.inner, d + 1);
        case EX_RETURN: return ov_tail_backedge(x->as.return_.value, d + 1);
        case EX_DO: {
            uint32_t n = x->as.do_.n;
            while (n > 0 && x->as.do_.items[n - 1] &&
                   x->as.do_.items[n - 1]->kind == EX_DEFER)
                n--;
            return n > 0 && ov_tail_backedge(x->as.do_.items[n - 1], d + 1);
        }
        case EX_LET: case EX_LETREC: return ov_tail_backedge(x->as.let_.body, d + 1);
        case EX_IF:
            return ov_tail_backedge(x->as.if_.then_, d + 1) ||
                   ov_tail_backedge(x->as.if_.else_or_null, d + 1);
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (ov_tail_backedge(x->as.match_.arms[i].body, d + 1)) return true;
            return false;
        case EX_CALL: {
            const Binding *fb = x->as.call_.fn_binding;
            return x->as.call_.wants_tailcall || (fb && g_ov_cur_fn && fb->name == g_ov_cur_fn);
        }
        default:
            return false;
    }
}
static bool ov_ret_backedge_visit(const Expr *c, void *ud) {
    if (c->kind == EX_RETURN && ov_tail_backedge(c->as.return_.value, 0)) {
        *(bool *)ud = true;
        return true;
    }
    return cps_visit_children(c, ov_ret_backedge_visit, ud);
}
static bool ov_has_backedge(const Expr *body) {
    if (ov_tail_backedge(body, 0)) return true;
    bool found = false;
    ov_ret_backedge_visit(body, &found);
    return found;
}

static bool ov_scope_has_tail_use(const Binding *v, const Expr *body) {
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    if (ov_tail_mentions(&w, body)) return true;
    w.n_alias = 0;
    OvRet u = { &w, false };
    ov_ret_visit(body, &u);
    return u.found;
}

/* The same, for a local whose later bindings `lb` (n_later of them) may be
 * bound to a call that hands it back (ov_returns_call_alias): those are it. */
static bool ov_scope_has_tail_use_later(const Binding *v, const LetBinding *lb,
                                        uint32_t n_later, const Expr *body) {
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    for (uint32_t i = 0; lb && i < n_later && w.n_alias < OV_MAX_ALIAS; i++)
        if (lb[i].binding && ov_returns_call_alias(&w, lb[i].init, false))
            w.alias[w.n_alias++] = lb[i].binding;
    uint32_t na = w.n_alias;
    if (ov_tail_mentions(&w, body)) return true;
    w.n_alias = na;
    OvRet u = { &w, false };
    ov_ret_visit(body, &u);
    return u.found;
}

/* ------------------------------------------------------------------------- *
 * Freshness
 * ------------------------------------------------------------------------- */

static bool ov_fresh(const Expr *x, int depth);
static bool ov_csum_local_type(const Type *t);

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
static bool ov_let_leaves_yield_fresh(const Expr *x, const Expr *body, int depth);
static void ov_sv_exempt_hand_rets(OvWalk *w, const LetBinding *lb, const Expr *const *later,
                                   uint32_t nl, const Expr *body);
/* P5: the binding of the `let` `x` that binding `bi` renames, through a
 * chain of them -- `(let [xs (vec-of 1) ys xs zs ys] ...)` gives `xs` for
 * `zs`: a non-`^mut` container local bound to an earlier one of the same
 * type is that local (ov_scope_walk follows it). */
static uint32_t ov_let_rename_root(const Expr *x, uint32_t bi) {
    for (int hops = 0; hops < 8 && bi < x->as.let_.n; hops++) {
        const Binding *b = x->as.let_.bindings[bi].binding;
        if (!b || !ov_is_container(&b->type) || b->is_mut || b->is_mut_cell) break;
        const Expr *iv = ov_peel(x->as.let_.bindings[bi].init);
        uint32_t j = bi;
        for (uint32_t q = 0; iv && iv->kind == EX_VAR && q < bi; q++)
            if (x->as.let_.bindings[q].binding == iv->as.var.binding) { j = q; break; }
        if (j == bi || !type_eq(x->as.let_.bindings[j].binding->type, b->type)) break;
        bi = j;
    }
    return bi;
}

static uint32_t ov_struct_leaf_paths(const AdtDef *def, uint8_t (*paths)[4], uint8_t *lens);
static bool ov_struct_deep_fresh(const Expr *x, const AdtDef *def, int depth);
static bool ov_def_has_nested_container(const AdtDef *def);
static bool ov_cstruct_part_fields(const AdtDef *pd, int depth);
/* P5: the value item of `d`, a `do` of statements ending in the value --
 * `(do (println k) t)` -- when the statements before it only lend the `let`
 * `x`'s last binding, if they name it at all: the walks may take its read
 * for that value (handed on whole), or NULL. */
static bool ov_names_b(const Binding *b, const Expr *x, bool sets_only);
static const Expr *ov_stmts_alias_value(const Expr *x, const Expr *d) {
    if (!x || !d || d->kind != EX_DO || x->as.let_.n < 2) return NULL;
    uint32_t nv = ov_do_value_items(d);
    const Binding *last = x->as.let_.bindings[x->as.let_.n - 1].binding;
    if (nv < 2 || nv > 65 || !last || last->is_mut || last->is_mut_cell) return NULL;
    /* (the drop glue after the value never names it; a statement before it
     * that does only lends it -- the walk over it as a local) */
    bool named = false;
    for (uint32_t q = 0; q < d->as.do_.n; q++) {
        if (q == nv - 1 || !ov_names_b(last, d->as.do_.items[q], false)) continue;
        if (q >= nv) return NULL;
        named = true;
    }
    if (named) {
        const Expr *stmts[64];
        for (uint32_t q = 0; q + 1 < nv; q++) stmts[q] = d->as.do_.items[q];
        bool freed = false;
        OvTentSet *st = g_ov_tent;
        g_ov_tent = NULL;
        bool ok = ov_scope_ok(last, stmts, nv - 1, d->as.do_.items[nv - 1],
                              /*body_value_free=*/true, &freed);
        g_ov_tent = st;
        if (!ok || freed) return NULL;
    }
    /* (through the drop glue a hand-off trailed it with, `(do t DROP)`:
     * another local's, never naming it) */
    const Expr *val = ov_peel(d->as.do_.items[nv - 1]);
    for (int g = 0; g < 4 && val && val->kind == EX_DO && ov_do_value_items(val) == 1; g++) {
        for (uint32_t q = 1; q < val->as.do_.n; q++)
            if (ov_names_b(last, val->as.do_.items[q], false)) return NULL;
        val = ov_peel(val->as.do_.items[0]);
    }
    return val;
}

static bool ov_let_yields_fresh(const Expr *x, int depth) {
    const Expr *body = x->as.let_.body;
    const Expr *tail = ov_peel(body);
    while (tail && tail->kind == EX_DO && tail->as.do_.n > 0) {
        uint32_t n = ov_do_value_items(tail);
        if (n == 0) break;
        tail = ov_peel(tail->as.do_.items[n - 1]);
    }
    /* P5: through a one-argument identity function, `(idv (.tag o))`, and
     * the `let`'s last binding bound to a field read, `(let [o (mk) t (.tag
     * o)] t)`, when the body is just that: the read is the value, so the
     * field walks below take it for the body and that binding for no later
     * one.  (The scope-exit drops trailing it free only what their own walks
     * found the value does not hold.) */
    const Expr *vbody = body;
    bool skip_last = false;
    {
        const Expr *vb = ov_peel(body);
        while (vb && vb->kind == EX_DO && ov_do_value_items(vb) == 1)
            vb = ov_peel(vb->as.do_.items[0]);
        /* (after statements that do not name it, `(do (println k) t)`: the
         * walks take the whole body, where the name is no read of theirs) */
        const Expr *sva = ov_stmts_alias_value(x, vb);
        if (sva) vb = ov_peel(sva);
        const Expr *t2 = vb;
        bool sub = false, sk = false;
        for (int g = 0; g < 4 && t2; g++) {
            if (t2->kind == EX_CALL && !t2->as.call_.fn_expr && !t2->as.call_.ctor &&
                t2->as.call_.n_args == 1 && call_dispatch_is_static(t2) &&
                ov_identity_param(t2->as.call_.fn_binding) == 1) {
                vb = t2->as.call_.args[0];
                t2 = ov_peel(vb);
                sub = true;
                continue;
            }
            uint32_t nb = x->as.let_.n;
            const Binding *last = nb > 1 ? x->as.let_.bindings[nb - 1].binding : NULL;
            const Expr *li = last ? ov_peel(x->as.let_.bindings[nb - 1].init) : NULL;
            if (!sk && t2->kind == EX_VAR && last && t2->as.var.binding == last &&
                !last->is_mut && !last->is_mut_cell && li &&
                (li->kind == EX_GET_FIELD || (li->kind == EX_CALL && ov_projection_body(li)))) {
                vb = x->as.let_.bindings[nb - 1].init;
                t2 = li;
                sk = sub = true;
                continue;
            }
            break;
        }
        if (sub && (!sva || sk) && t2 && ov_is_container(&t2->type) &&
            (t2->kind == EX_GET_FIELD || (t2->kind == EX_CALL && ov_projection_body(t2)))) {
            tail = t2;
            vbody = sva ? body : vb;
            skip_last = sk;
        }
    }
    const uint32_t n_lb = x->as.let_.n - (skip_last ? 1 : 0);
    if (tail && tail->kind == EX_VAR) {
        for (uint32_t i = 0; i < x->as.let_.n; i++) {
            const Binding *lb = x->as.let_.bindings[i].binding;
            if (lb != tail->as.var.binding) continue;
            /* A rename of an earlier container local of the same `let`,
             * `(let [xs (vec-of 1) ys xs] ys)`, is that local: the walk over
             * it follows the new name (ov_scope_walk's later bindings). */
            i = ov_let_rename_root(x, i);
            lb = x->as.let_.bindings[i].binding;
            if (!ov_fresh(x->as.let_.bindings[i].init, depth + 1)) return false;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t j = i + 1; j < x->as.let_.n; j++) {
                if (nl == 64) return false;
                later[nl++] = x->as.let_.bindings[j].init;
            }
            bool freed = false;
            /* A `^mut` local reassigned only fresh owners is still one
             * (each `set!` frees what it replaces: ov_mut_set_patch); a
             * `(return v)` hands it out as the function's value, which the
             * function's own freshness checks (ov_vret_visit). */
            bool sr = g_ov_ret_free;
            const LetBinding *sll = g_ov_later_lb;
            uint32_t sln = g_ov_later_n;
            g_ov_ret_free = true;
            g_ov_later_lb = x->as.let_.bindings + i + 1;
            g_ov_later_n = nl;
            bool ok = ov_scope_ok_sets(lb, later, nl, body, /*body_value_free=*/true, &freed,
                                       NULL, NULL);
            g_ov_ret_free = sr;
            g_ov_later_lb = sll;
            g_ov_later_n = sln;
            return ok && !freed;
        }
        return false;
    }
    /* P5: a container field of a struct local of this `let`, `(let [o (H
     * (vec-of 1) (vec-of 2))] (.tag o))`: the struct holds it fresh (a fresh
     * constructor argument there, or a value that owns the whole struct)
     * and the rest of the `let` only lends that field -- `o`'s scope frees
     * its other fields (ov_struct_field_drops) and leaves this one to the
     * value.  A `^borrow` getter of it, `(tag-of o)`, is that field read. */
    const Expr *gtail = tail && tail->kind == EX_CALL ? ov_projection_body(tail) : NULL;
    /* (Not the control hoist's own `let`, `(let [__ctlhoist_N (mk)] (.tag
     * __ctlhoist_N))` in a unit with an effect: it was made after the owned
     * pass, so its local frees none of the struct's other fields.) */
    if (elab_let_is_ctl_hoist(x) && tail &&
        (tail->kind == EX_GET_FIELD || gtail))
        return false;
    /* ...or a container leaf of a nested part of one, `(. (. o inn) ys)`:
     * the struct and its parts fresh, and the rest of the `let` lending that
     * leaf (the walk at its path). */
    if (tail && (tail->kind == EX_GET_FIELD || gtail) && ov_is_container(&tail->type)) {
        /* (through getters of the parts on the way, `(.ys (inn-of o))`,
         * `(ys-of (inn-of o))`: the same reads -- ov_sv_chain) */
        const Expr *se = tail;
        uint32_t depth_n = 0;
        while (se && depth_n < 4) {
            if (se->kind == EX_GET_FIELD)
                se = ov_peel(se->as.get_field_.struct_expr);
            else if (se->kind == EX_CALL &&
                     (ov_part_projection_body(se) || (depth_n == 0 && gtail)))
                se = ov_peel(se->as.call_.args[0]);
            else
                break;
            depth_n++;
        }
        const Binding *sb = se && se->kind == EX_VAR ? se->as.var.binding : NULL;
        for (uint32_t i = 0; depth_n >= 2 && sb && i < n_lb; i++) {
            const Binding *lb = x->as.let_.bindings[i].binding;
            if (lb != sb) continue;
            const AdtDef *def = ov_byval_struct(&lb->type);
            if (!def || lb->is_mut || lb->is_mut_cell || !ov_def_has_nested_container(def))
                return false;
            OvWalk w;
            memset(&w, 0, sizeof w);
            w.sv = lb;
            w.sv_own_drops = true;
            uint8_t path[4];
            uint32_t pn = ov_sv_chain(&w, tail, path);
            if (pn != depth_n) return false;
            /* (a leaf the struct's drop frees: a container of a part) */
            uint8_t paths[32][4], lens[32];
            uint32_t np = ov_struct_leaf_paths(def, paths, lens);
            bool leaf = false;
            for (uint32_t li = 0; li < np && !leaf; li++)
                leaf = lens[li] == pn && memcmp(paths[li], path, pn) == 0;
            if (!leaf) return false;
            const Expr *init = x->as.let_.bindings[i].init;
            if (!ov_struct_whole_fresh(init, def, 0) || !ov_struct_deep_fresh(init, def, 0))
                return false;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t j = i + 1; j < n_lb; j++) {
                if (nl == 64) return false;
                later[nl++] = x->as.let_.bindings[j].init;
            }
            memcpy(w.spath, path, pn);
            w.spath_n = (uint8_t)pn;
            /* (a `return` of it hands it on too) */
            ov_sv_exempt_hand_rets(&w, x->as.let_.bindings + i + 1, later, nl, vbody);
            bool freed = false;
            /* (the later bindings by name: an alias of a part, `(let [o (mk0)
             * i (.inn o)] (.ys (.inn o)))`, is walked as one) */
            const LetBinding *sll = g_ov_later_lb;
            uint32_t sln = g_ov_later_n;
            g_ov_later_lb = x->as.let_.bindings + i + 1;
            g_ov_later_n = nl;
            bool ok = ov_scope_walk(&w, later, nl, vbody, /*body_value_free=*/true, &freed);
            g_ov_later_lb = sll;
            g_ov_later_n = sln;
            return ok && !freed && !w.n_sets;
        }
        if (depth_n >= 2) return false;
    }
    if (tail && (tail->kind == EX_GET_FIELD || gtail)) {
        const Expr *se = ov_peel(gtail ? tail->as.call_.args[0] : tail->as.get_field_.struct_expr);
        const Binding *sb = se && se->kind == EX_VAR ? se->as.var.binding : NULL;
        uint32_t fi = gtail ? gtail->as.get_field_.field_idx : tail->as.get_field_.field_idx;
        for (uint32_t i = 0; sb && i < n_lb; i++) {
            const Binding *lb = x->as.let_.bindings[i].binding;
            if (lb != sb) continue;
            const AdtDef *def = ov_byval_struct(&lb->type);
            OvKind k;
            if (!def || lb->is_mut || lb->is_mut_cell || !ov_struct_field_container(def, fi, &k) ||
                ov_struct_field_optc(def, fi) || ov_struct_closure_field(def, fi))
                return false;
            const Expr *hoist;
            const Expr *c = ov_unhoist_ctor(x->as.let_.bindings[i].init, &hoist);
            bool fresh = false;
            if (c && c->kind == EX_CALL && !c->as.call_.fn_expr &&
                c->as.call_.ctor == def->ctors[0] && fi < c->as.call_.n_args &&
                c->as.call_.n_args == def->ctors[0]->n_fields)
                fresh = ov_fresh(ov_unhoist_arg(hoist, c->as.call_.args[fi]), depth + 1);
            else if (!(c && c->kind == EX_CALL && c->as.call_.ctor))
                /* (a call that makes the whole struct fresh, or a value that
                 * owns it all -- a rebuild's hand-off `let`, `(keep (mk))`) */
                fresh = ov_struct_whole_fresh(x->as.let_.bindings[i].init, def, 0);
            if (!fresh) return false;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t j = i + 1; j < n_lb; j++) {
                if (nl == 64) return false;
                later[nl++] = x->as.let_.bindings[j].init;
            }
            OvWalk w;
            memset(&w, 0, sizeof w);
            w.sv = lb;
            w.sv_own_drops = true;
            w.sfield = fi;
            ov_sv_exempt_hand_rets(&w, x->as.let_.bindings + i + 1, later, nl, vbody);
            bool freed = false;
            const LetBinding *sll = g_ov_later_lb;
            uint32_t sln = g_ov_later_n;
            g_ov_later_lb = x->as.let_.bindings + i + 1;
            g_ov_later_n = nl;
            bool ok = ov_scope_walk(&w, later, nl, vbody, /*body_value_free=*/true, &freed);
            g_ov_later_lb = sll;
            g_ov_later_n = sln;
            return ok && !freed && !w.n_sets;
        }
        return false;
    }
    /* The block's value is computed by its body; this let's locals are not it.
     * P5: ...or one of them on some of its leaves, a fresh value on the rest
     * -- `(let [v (vec-of 1)] (if c v (vec-of 9)))`, the other leaves
     * dropping `v` (ov_cond_handoff). */
    return ov_let_leaves_yield_fresh(x, body, depth + 1);
}

/* P5: an inline part of a struct local of this `let` as its value, `(let [o
 * (mk0)] (.inn o))` (the field read hoist's shape for `(.inn (mk0))`): the
 * struct and its parts fresh, and the rest of the `let` lending every
 * container under that part (the walk at each leaf path) -- `o`'s scope frees
 * the rest and leaves these to the value, a struct of type `pd` that owns
 * them all.  A struct of plain values, containers and parts of them only. */
static bool ov_let_yields_part(const Expr *x, const AdtDef *pd, int depth) {
    if (!x || x->kind != EX_LET || !pd || depth > 16 || elab_let_is_ctl_hoist(x)) return false;
    const Expr *body = x->as.let_.body;
    const Expr *tail = ov_peel(body);
    while (tail && tail->kind == EX_DO && tail->as.do_.n > 0) {
        uint32_t n = ov_do_value_items(tail);
        if (n == 0) break;
        tail = ov_peel(tail->as.do_.items[n - 1]);
    }
    /* (through a one-argument identity function, `(idi (.inn o))`, and the
     * `let`'s last binding bound to the read, `(let [o (mk0) i (.inn o)]
     * i)`, when the body is just that: the same value, so the walks below
     * take the read itself for the body, and the binding for no later one) */
    /* (the scope-exit drops trailing it free only what their own walks
     * found the value does not hold) */
    const Expr *vbody = ov_peel(body);
    while (vbody && vbody->kind == EX_DO && ov_do_value_items(vbody) == 1)
        vbody = ov_peel(vbody->as.do_.items[0]);
    /* (and after statements that do not name the binding: ov_stmts_alias_value) */
    const Expr *sva = ov_stmts_alias_value(x, vbody);
    if (sva) vbody = ov_peel(sva);
    const Expr *tail0 = tail;
    bool skip_last = false, subst = false;
    for (int g = 0; g < 4 && tail && tail == ov_peel(vbody); g++, subst = true) {
        if (tail->kind == EX_CALL && !tail->as.call_.fn_expr && !tail->as.call_.ctor &&
            tail->as.call_.n_args == 1 && call_dispatch_is_static(tail) &&
            ov_identity_param(tail->as.call_.fn_binding) == 1) {
            vbody = tail->as.call_.args[0];
            tail = ov_peel(vbody);
            continue;
        }
        uint32_t nb = x->as.let_.n;
        const Binding *last = nb > 1 ? x->as.let_.bindings[nb - 1].binding : NULL;
        if (!skip_last && tail->kind == EX_VAR && last && tail->as.var.binding == last &&
            !last->is_mut && !last->is_mut_cell) {
            vbody = x->as.let_.bindings[nb - 1].init;
            tail = ov_peel(vbody);
            skip_last = true;
            continue;
        }
        subst = g > 0;
        break;
    }
    if (sva && !skip_last) { tail = tail0; subst = false; }
    if (!subst || sva) vbody = body;
    /* (or a getter of the part, `(inn-of o)`: the same read) */
    if (!tail || ov_byval_struct(&tail->type) != pd ||
        !(tail->kind == EX_GET_FIELD || ov_part_projection_body(tail)))
        return false;
    const Expr *se = tail;
    uint32_t depth_n = 0;
    while (se && depth_n < 3) {
        if (se->kind == EX_GET_FIELD)
            se = ov_peel(se->as.get_field_.struct_expr);
        else if (ov_part_projection_body(se))
            se = ov_peel(se->as.call_.args[0]);
        else
            break;
        depth_n++;
    }
    const Binding *sb = se && se->kind == EX_VAR ? se->as.var.binding : NULL;
    for (uint32_t i = 0; sb && i < x->as.let_.n; i++) {
        const Binding *lb = x->as.let_.bindings[i].binding;
        if (lb != sb) continue;
        const AdtDef *def = ov_byval_struct(&lb->type);
        if (!def || lb->is_mut || lb->is_mut_cell || !ov_def_has_nested_container(def) ||
            !ov_cstruct_part_fields(def, 0))
            return false;
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.sv = lb;
        uint8_t path[4];
        uint32_t pn = ov_sv_chain(&w, tail, path);
        if (pn != depth_n || pn > 3) return false;
        /* (inline parts all the way down to it) */
        const AdtDef *d = def;
        for (uint32_t k = 0; k < pn; k++) {
            if (ov_field_boxed(d, path[k])) return false;
            d = ov_field_part(d, path[k], 1);
            if (!d) return false;
        }
        if (d != pd) return false;
        const Expr *init = x->as.let_.bindings[i].init;
        if (!ov_struct_whole_fresh(init, def, depth + 1) ||
            !ov_struct_deep_fresh(init, def, depth + 1))
            return false;
        const Expr *later[64];
        uint32_t nl = 0;
        for (uint32_t j = i + 1; j < x->as.let_.n - (skip_last ? 1 : 0); j++) {
            if (nl == 64) return false;
            later[nl++] = x->as.let_.bindings[j].init;
        }
        /* (the alias the body names is no struct local of this `let`) */
        if (skip_last && i + 1 >= x->as.let_.n) return false;
        uint8_t paths[32][4], lens[32];
        uint32_t np = ov_struct_leaf_paths(def, paths, lens), under = 0;
        for (uint32_t li = 0; li < np; li++) {
            if (lens[li] <= pn || memcmp(paths[li], path, pn) != 0) continue;
            OvWalk lw;
            memset(&lw, 0, sizeof lw);
            lw.sv = lb;
            lw.sv_own_drops = true;
            lw.sfield = UINT32_MAX;
            memcpy(lw.spath, paths[li], lens[li]);
            lw.spath_n = lens[li];
            ov_sv_exempt_hand_rets(&lw, x->as.let_.bindings + i + 1, later, nl, vbody);
            bool freed = false;
            const LetBinding *sll = g_ov_later_lb;
            uint32_t sln = g_ov_later_n;
            g_ov_later_lb = x->as.let_.bindings + i + 1;
            g_ov_later_n = nl;
            bool ok = ov_scope_walk(&lw, later, nl, vbody, /*body_value_free=*/true, &freed);
            g_ov_later_lb = sll;
            g_ov_later_n = sln;
            if (!ok || freed || lw.n_sets) return false;
            under++;
        }
        return under > 0;
    }
    return false;
}

static const Binding *ov_take_value(const MatchArm *arm, const Expr *y, uint32_t *field);
/* P5: arm `arm`'s value `y` of a match ov_fresh reads: through its `do`s
 * and both arms of each `if`, each leaf a container the arm takes of its
 * binders (ov_take_value; not under a guard) or a fresh one.  1 fresh, 0
 * not, -1 every leaf diverges. */
static int ov_arm_value_fresh(const MatchArm *arm, const Expr *y, int depth) {
    if (!y || depth > 32) return 0;
    if (y->type.kind == TY_NEVER || y->kind == EX_RETURN || y->kind == EX_PANIC ||
        y->kind == EX_PANIC_WITH)
        return -1;
    if (ov_take_value(arm, y, NULL)) return arm->guard ? 0 : 1;
    const Expr *x = ov_peel(y);
    if (x && x->kind == EX_DO) {
        uint32_t n = ov_do_value_items(x);
        return n ? ov_arm_value_fresh(arm, x->as.do_.items[n - 1], depth + 1) : 0;
    }
    if (x && x->kind == EX_IF && x->as.if_.else_or_null) {
        int a = ov_arm_value_fresh(arm, x->as.if_.then_, depth + 1);
        int b = ov_arm_value_fresh(arm, x->as.if_.else_or_null, depth + 1);
        if (!a || !b) return 0;
        return (a < 0 && b < 0) ? -1 : 1;
    }
    return ov_fresh(y, depth) ? 1 : 0;
}

/* P5: the `return` whose value ov_fresh is reading: the locals it takes
 * over (return_.owned_hands) are fresh there. */
static const Expr *g_ov_fresh_ret;
/* P5: while owned_vec_returns_fresh_or_param is computed, the function's
 * parameters and the ones it may hand back (owned_vec_returns_param_mask):
 * ov_fresh takes one of those as fresh, and a `match` on one -- a caller
 * whose arguments there are fresh gets a fresh value back. */
static Binding *const *g_ov_fresh_params;
static uint32_t g_ov_fresh_np, g_ov_fresh_pmask;
/* (P7: ...and the part parameters taken for owners of theirs while
 * owned_part_param_mask is computed) */
static uint32_t g_ov_fresh_part_pmask;
static bool ov_fresh_part_param(const Binding *b) {
    for (uint32_t i = 0; g_ov_fresh_params && b && i < g_ov_fresh_np && i < 32; i++)
        if (g_ov_fresh_params[i] == b) return (g_ov_fresh_part_pmask & (1u << i)) != 0;
    return false;
}
/* ...and the function itself: a call of it hands back one of its arguments
 * there (the greatest fixed point the masks are), so a builder that recurses
 * on its accumulator, `(if (< i n) (do (vec-push! acc i) (go acc (+ i 1)))
 * acc)`, hands back a parameter or a fresh one. */
static const Binding *g_ov_fresh_self;
static bool ov_fresh_param(const Binding *b) {
    for (uint32_t i = 0; g_ov_fresh_params && b && i < g_ov_fresh_np && i < 32; i++)
        if (g_ov_fresh_params[i] == b) return (g_ov_fresh_pmask & (1u << i)) != 0;
    return false;
}
static bool ov_optc_fresh(const Expr *x, int depth);
static bool ov_fresh(const Expr *x, int depth) {
    if (!x || depth > 32) return false;
    x = ov_peel(x);
    if (!x) return false;
    if (g_ov_fresh_ret && x->kind == EX_VAR)
        for (uint32_t i = 0; i < g_ov_fresh_ret->as.return_.n_owned_hands; i++)
            if (g_ov_fresh_ret->as.return_.owned_hands[i] == x->as.var.binding) return true;
    if (g_ov_fresh_params && x->kind == EX_VAR && ov_fresh_param(x->as.var.binding))
        return true;
    switch (x->kind) {
        case EX_CALL: {
            if (x->as.call_.fn_expr || x->as.call_.ctor) return false;
            const Binding *fb = x->as.call_.fn_binding;
            const char *nm = ov_fn_name(fb);
            if (!fb || !fb->is_global || !nm) return false;
            if (ov_fresh_ctor_name(nm)) return true;
            /* P7: a container element taken out of the container that owned
             * it -- `(vec-remove! vv 0)`, `(vec-pop! vv)` -- which R1 moved
             * in whole and gives up whole. */
            if (ov_take_op_name(nm) && ov_is_container(&x->type)) return true;
            /* An identity function's value is its argument (tur-map-kcheck,
             * which map-assoc wraps its map in). */
            if (call_dispatch_is_static(x)) {
                uint32_t k = ov_identity_param(fb);
                if (k && k - 1 < x->as.call_.n_args)
                    return ov_fresh(x->as.call_.args[k - 1], depth + 1);
                if (g_ov_fresh_params && g_ov_fresh_self && fb == g_ov_fresh_self &&
                    g_ov_fresh_pmask && x->as.call_.n_args == g_ov_fresh_np) {
                    bool all = true;
                    for (uint32_t i = 0; all && i < x->as.call_.n_args && i < 32; i++)
                        if (g_ov_fresh_pmask & (1u << i)) {
                            const Expr *pa = ov_peel(x->as.call_.args[i]);
                            all = (ov_is_container(&x->as.call_.args[i]->type) ||
                                   (pa && ov_is_container(&pa->type))) &&
                                  ov_fresh(x->as.call_.args[i], depth + 1);
                        }
                    if (all) return true;
                }
                /* P5: one that hands back a parameter or a fresh one, each
                 * such argument fresh here. */
                if (fb->owned_vec_returns_fresh_or_param && fb->owned_vec_returns_param_mask &&
                    !x->as.call_.wants_tailcall && !(g_ov_cur_fn && fb->name == g_ov_cur_fn)) {
                    bool all = true;
                    for (uint32_t i = 0; all && i < x->as.call_.n_args && i < 32; i++) {
                        if (!(fb->owned_vec_returns_param_mask & (1u << i))) continue;
                        const Expr *a = x->as.call_.args[i];
                        /* (an erasing ascription may carry the argument in) */
                        const Expr *pa = ov_peel(a);
                        all = ov_optc_inner(&a->type, NULL)
                                  ? ov_optc_fresh(a, depth + 1)
                                  : (ov_is_container(&a->type) ||
                                     (pa && ov_is_container(&pa->type))) &&
                                        ov_fresh(a, depth + 1);
                    }
                    for (uint32_t i = x->as.call_.n_args; i < 32; i++)
                        if (fb->owned_vec_returns_param_mask & (1u << i)) all = false;
                    if (all) return true;
                }
            }
            return fb->owned_vec_returns_fresh;
        }
        case EX_DO: {
            uint32_t n = ov_do_value_items(x);
            return n > 0 && ov_fresh(x->as.do_.items[n - 1], depth + 1);
        }
        case EX_LET:
            return ov_let_yields_fresh(x, depth);
        case EX_MATCH: {
            /* P5: a `match` on a fresh optional container (or a carrier sum
             * of containers), each arm's value fresh or the arm's own
             * container binder -- `(match (maybe-vec n) (Some v) v None
             * (vec-new))`: the container it hands out is the scrutinee's,
             * which nothing else holds. */
            /* So is a local of one whose scope drops it on every other leaf
             * (ov_take_handoff), the scrutinee elab_owned_hoist_fresh_scrutinee
             * binds among them; and the arm may take a container field of a
             * struct it binds, `(Ok p) (.toks p)`. */
            const Expr *sc = ov_peel(x->as.match_.scrutinee);
            if (!sc) return false;
            if (sc->kind == EX_VAR) {
                if (!sc->as.var.binding || (!sc->as.var.binding->owned_take_handoff &&
                                            !ov_fresh_param(sc->as.var.binding)))
                    return false;
            } else if (ov_optc_inner(&sc->type, NULL) ? !ov_optc_fresh(sc, 0)
                                                       : !(ov_csum_local_type(&sc->type) &&
                                                           ov_csum_fresh(sc, 0))) {
                return false;
            }
            bool any = false;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const MatchArm *arm = &x->as.match_.arms[i];
                const Expr *y = arm->body;
                if (!y) return false;
                if (y->type.kind == TY_NEVER || y->kind == EX_RETURN ||
                    y->kind == EX_PANIC || y->kind == EX_PANIC_WITH)
                    continue;
                int af = ov_arm_value_fresh(arm, y, depth + 1);
                if (af < 0) continue;
                if (!af) return false;
                any = true;
            }
            return any;
        }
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

static bool ov_nested_cstruct(const Type *t);
static bool ov_param_candidate(const Binding *p) {
    if (!p) return false;
    return ov_is_container(&p->type) || ov_glued_sum(&p->type) ||
           ov_sum_over_tyvars(&p->type) || p->type.kind == TY_TYVAR ||
           ov_optc_inner(&p->type, NULL) || ov_csum_def(&p->type) || ov_dsum_def(&p->type) ||
           /* a by-value struct of containers: a carrier sum's binder of one
            * is handed to it whole (ov_csum_binder) */
           ov_csum_type_cstruct(&p->type) ||
           /* (P7: one nesting parts of containers, an element read of which
            * is lent to it the same way) */
           ov_nested_cstruct(&p->type);
}

static bool owned_infer_returns_fresh_fn(const Binding *b, const Expr *body);
static bool ov_may_drop_elems(const Binding *c, const Expr *x);
static bool ov_deep_drops_param(const Binding *self, const Binding *p, uint32_t cur,
                                const Expr *body);
static bool ov_is_copier(const Symbol *fn);
static uint32_t ov_fnres_mask(const Symbol *fn);

/* ---- P7 S2: a struct lent by reference, and a function that rebuilds it ----
 *
 * A struct place is handed whole to a function by reference, `(render (& g))`
 * to `[s : &State]` (handing the struct itself moves it).  Three facts about
 * a function, each inferred from its body:
 *
 *   owned_struct_lend_mask  a `&T` parameter is only lent: each container
 *                           field read is lent (P5's field walk), the struct
 *                           handed on only to other such parameters.
 *   owned_rebuilds          its result is the struct rebuilt over fresh
 *                           containers or the container fields of one `&T`
 *                           parameter, each at most once, so the free at
 *                           `(set! g (step (& g) dt))` keeps what it hands
 *                           back.
 *   owned_sets_places       the places a call of it may reassign: a rebuild
 *                           that reassigned g itself would park a free of the
 *                           containers it is about to hand back. */

/* The struct a `&T` parameter borrows, when T is one a struct place may
 * have. */
static const AdtDef *ov_nested_part(const Type *t, int depth);
static const AdtDef *ov_field_part(const AdtDef *def, uint32_t fi, int depth);
static const AdtDef *ov_field_boxed(const AdtDef *def, uint32_t fi);
static const AdtDef *ov_ref_struct_param(const Binding *p) {
    if (!p || p->type.kind != TY_REF_IMMUT || !p->type.as.ref_borrow.target_full)
        return NULL;
    return ov_struct_place_type(p->type.as.ref_borrow.target_full);
}

/* P5: the struct a by-value parameter holds, when it is one whose containers
 * a caller's scope-exit drop frees (a struct a place may have).  Handing such
 * a struct whole to a function moves it in the base language, so the caller
 * cannot read it afterwards -- but the CONTAINERS stay the caller's to free
 * when the callee only lends them (owned_struct_lend_mask). */
static const AdtDef *ov_byval_struct_param(const Binding *p) {
    if (!p || !p->is_param || p->type.kind != TY_ADT) return NULL;
    return ov_struct_place_type(&p->type);
}

/* Does `body` only lend the struct `p` borrows (or, by value, holds)?  `ex`:
 * nodes taken as given (a rebuild's, checked by ov_rb_tail). */
static uint32_t ov_struct_leaf_paths(const AdtDef *def, uint8_t (*paths)[4], uint8_t *lens);
static bool ov_ref_param_lent(const Binding *p, const Expr *body, const Expr *const *ex,
                              uint32_t n_ex) {
    const AdtDef *def = ov_ref_struct_param(p);
    if (!def) def = ov_byval_struct_param(p);
    if (!def || n_ex > OV_MAX_ALIAS) return false;
    /* P7 S4: a container of a nested part, by its path. */
    {
        uint8_t paths[32][4], lens[32];
        uint32_t np = ov_struct_leaf_paths(def, paths, lens);
        for (uint32_t li = 0; li < np; li++) {
            if (lens[li] < 2) continue;
            OvWalk w;
            memset(&w, 0, sizeof w);
            w.sv = p;
            w.sfield = UINT32_MAX;
            memcpy(w.spath, paths[li], lens[li]);
            w.spath_n = lens[li];
            for (uint32_t i = 0; i < n_ex; i++) w.exempt[w.n_exempt++] = ex[i];
            bool freed = false;
            if (!ov_scope_walk(&w, NULL, 0, body, false, &freed) || freed) return false;
        }
    }
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++) {
        OvKind k;
        if (!ov_struct_field_container(def, fi, &k) && !ov_struct_closure_field(def, fi) &&
            !ov_struct_field_optc(def, fi) && !ov_struct_field_csum(def, fi, NULL))
            continue;
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.sv = p;
        w.sfield = fi;
        for (uint32_t i = 0; i < n_ex; i++) w.exempt[w.n_exempt++] = ex[i];
        bool freed = false;
        if (!ov_scope_walk(&w, NULL, 0, body, false, &freed) || freed) return false;
    }
    return true;
}

typedef struct {
    const AdtDef  *def;               /* the result's struct */
    const Binding *src;               /* the `&T` parameter it takes fields of */
    const Expr    *exempt[OV_MAX_ALIAS];
    uint32_t       n_exempt;
    const Expr    *lets[16];          /* the tail `let`s around the position */
    uint32_t       n_lets;
    bool           shallow;           /* (P5) a tail whose nested parts are not
                                       * known fresh or the source's */
} OvRb;

static bool ov_rb_exempt(OvRb *r, const Expr *x) {
    if (r->n_exempt >= OV_MAX_ALIAS) return false;
    r->exempt[r->n_exempt++] = x;
    return true;
}

static bool ov_rb_src(OvRb *r, const Binding *p) {
    if (!r->src) r->src = p;
    return r->src == p;
}

/* The `&T` parameter `p` of the result's struct type that `x` names. */
static const Binding *ov_rb_param(const OvRb *r, const Expr *x) {
    x = ov_peel(x);
    if (!x || x->kind != EX_VAR || !x->as.var.binding || !x->as.var.binding->is_param ||
        ov_ref_struct_param(x->as.var.binding) != r->def)
        return NULL;
    return x->as.var.binding;
}

/* The source struct `d` is: `@p` for a `&T` parameter p, or (P5) a by-value
 * parameter p of the result's struct type itself -- a builder that hands its
 * struct back, `(do (vec-push! (. s items) x) s)`. */
static const Binding *ov_rb_struct_src(const OvRb *r, const Expr *d) {
    d = ov_peel(d);
    if (!d) return NULL;
    if (d->kind == EX_DEREF) return ov_rb_param(r, d->as.deref_.expr);
    if (d->kind == EX_VAR && d->as.var.binding && d->as.var.binding->is_param &&
        !d->as.var.binding->is_mut && ov_byval_struct_param(d->as.var.binding) == r->def)
        return d->as.var.binding;
    return NULL;
}

/* `(. @p f)` (or `(. p f)`): p, with f's index in *fi. */
static const Binding *ov_rb_param_field(const OvRb *r, const Expr *a, uint32_t *fi) {
    a = ov_peel_fn_arg(a);
    if (!a || a->kind != EX_GET_FIELD) return NULL;
    const Binding *p = ov_rb_struct_src(r, a->as.get_field_.struct_expr);
    if (p) *fi = a->as.get_field_.field_idx;
    return p;
}

/* Take field `fi` of `p` once per constructor call. */
static bool ov_rb_take(OvRb *r, const Binding *p, uint32_t fi, uint64_t *used, const Expr *at) {
    if (!ov_rb_src(r, p) || fi >= 64 || (*used & ((uint64_t)1 << fi))) return false;
    *used |= (uint64_t)1 << fi;
    return ov_rb_exempt(r, at);
}

/* P7 S4: `(. (. @p f0) f1)`: p, with the path in `path` / *n. */
static const Binding *ov_rb_param_path(const OvRb *r, const Expr *a, uint8_t *path,
                                       uint32_t *n) {
    a = ov_peel_fn_arg(a);
    uint8_t rev[4];
    uint32_t k = 0;
    while (a && a->kind == EX_GET_FIELD && k < 4) {
        if (a->as.get_field_.field_idx > 255) return NULL;
        rev[k++] = (uint8_t)a->as.get_field_.field_idx;
        a = ov_peel(a->as.get_field_.struct_expr);
    }
    if (!a || k == 0) return NULL;
    const Binding *p = ov_rb_struct_src(r, a);
    if (!p) return NULL;
    for (uint32_t i = 0; i < k; i++) path[i] = rev[k - 1 - i];
    *n = k;
    return p;
}

/* P7 S4: take every container of `p` under the path, once per constructor
 * call (`used_leaves`, by the source struct's leaf index). */
static uint32_t ov_struct_leaf_paths(const AdtDef *def, uint8_t (*paths)[4], uint8_t *lens);
static bool ov_rb_take_path(OvRb *r, const Binding *p, const uint8_t *path, uint32_t n,
                            uint64_t *used_leaves, const Expr *at) {
    if (!ov_rb_src(r, p)) return false;
    uint8_t paths[32][4], lens[32];
    uint32_t np = ov_struct_leaf_paths(r->def, paths, lens);
    bool any = false;
    for (uint32_t li = 0; li < np; li++) {
        if (lens[li] < n || memcmp(paths[li], path, n) != 0) continue;
        if (*used_leaves & ((uint64_t)1 << li)) return false;
        *used_leaves |= (uint64_t)1 << li;
        any = true;
    }
    return any && ov_rb_exempt(r, at);
}

/* A container argument of the result's constructor: fresh, a field of the
 * source, or a local of a tail `let` bound to either (a fresh one kept
 * nowhere but here).  The interpreter's elaboration binds a constructor's
 * arguments in such a `let`. */
/* A value of a leaf of `kind` nothing else holds: 0 a container, 1 a
 * closure, 2 (P7) an optional container, 3 (P7) a sum whose constructors
 * hold containers. */
static bool ov_optc_fresh(const Expr *x, int d);
static bool ov_csum_fresh(const Expr *x, int d);
static bool ov_rb_fresh(const Expr *x, int kind) {
    return kind == 1 ? ov_fresh_fn(x, 0) : kind == 2 ? ov_optc_fresh(x, 0)
         : kind == 3 ? ov_csum_fresh(x, 0) : ov_fresh(x, 0);
}

static bool ov_rb_ctor_arg(OvRb *r, const Expr *a, int kind, uint64_t *used,
                           uint64_t *used_leaves, const Binding **locals,
                           uint32_t *n_locals) {
    uint32_t fi = 0;
    const Binding *p;
    {
        /* A container or closure: one of the source's, by its path (P7 S4;
         * a closure is a leaf too, so one is taken once at any depth). */
        uint8_t path[4];
        uint32_t pn = 0;
        p = ov_rb_param_path(r, a, path, &pn);
        if (p) return ov_rb_take_path(r, p, path, pn, used_leaves, a);
    }
    p = ov_rb_param_field(r, a, &fi);
    if (p) return ov_rb_take(r, p, fi, used, a);
    if (ov_rb_fresh(a, kind)) return true;
    const Expr *pa = ov_peel_fn_arg(a);
    if (!pa || pa->kind != EX_VAR || !pa->as.var.binding) return false;
    const Binding *lb = pa->as.var.binding;
    for (uint32_t li = r->n_lets; li-- > 0;) {
        const Expr *lt = r->lets[li];
        for (uint32_t j = 0; j < lt->as.let_.n; j++) {
            if (lt->as.let_.bindings[j].binding != lb) continue;
            for (uint32_t q = 0; q < *n_locals; q++)
                if (locals[q] == lb) return false;
            if (*n_locals >= 16) return false;
            locals[(*n_locals)++] = lb;
            const Expr *init = lt->as.let_.bindings[j].init;
            {
                uint8_t path[4];
                uint32_t pn = 0;
                p = ov_rb_param_path(r, init, path, &pn);
                if (p) return ov_rb_take_path(r, p, path, pn, used_leaves, a);
            }
            p = ov_rb_param_field(r, init, &fi);
            if (p) return ov_rb_take(r, p, fi, used, a);   /* the field walk follows the alias */
            if (!ov_rb_fresh(init, kind)) return false;
            OvWalk w;
            memset(&w, 0, sizeof w);
            w.v = lb;
            w.exempt[w.n_exempt++] = a;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t k = j + 1; k < lt->as.let_.n; k++) {
                if (nl == 64) return false;
                later[nl++] = lt->as.let_.bindings[k].init;
            }
            bool freed = false;
            return ov_scope_walk(&w, later, nl, lt->as.let_.body, false, &freed) && !freed;
        }
    }
    return false;
}

/* The fields of a constructor call `x` of `def` (the result's struct, or one
 * of its nested parts): each container fresh or the source's (by its path),
 * each closure fresh or the source's, each nested part its own constructor
 * (again) or the source's (by its path). */
static bool ov_rb_ctor_fields(OvRb *r, const AdtDef *def, const Expr *x, uint64_t *used,
                              uint64_t *used_leaves, const Binding **locals,
                              uint32_t *nloc, int depth) {
    if (depth > 4) return false;
    for (uint32_t fi = 0; fi < x->as.call_.n_args; fi++) {
        OvKind k;
        const Expr *a = x->as.call_.args[fi];
        /* P7 S3: a closure field -- the struct's own, or (P7) a boxed
         * part's. */
        bool cl = ov_struct_closure_field(def, fi);
        const AdtDef *nd = ov_field_part(def, fi, 1);
        if (nd) {
            /* P7 S4: a nested part -- the source's, by its path, or its own
             * constructor.  The interpreter's elaboration binds a
             * constructor's arguments in a `let` around it, so an argument
             * may be a local of a tail `let`, and the constructor may sit in
             * a `let` of its own. */
            const Expr *pa = ov_peel(a);
            if (pa && pa->kind == EX_VAR && pa->as.var.binding) {
                const Expr *init = NULL;
                for (uint32_t li = r->n_lets; li-- > 0 && !init;) {
                    const Expr *lt = r->lets[li];
                    for (uint32_t j = 0; j < lt->as.let_.n; j++)
                        if (lt->as.let_.bindings[j].binding == pa->as.var.binding)
                            init = lt->as.let_.bindings[j].init;
                }
                if (!init) return false;
                pa = ov_peel(init);
            }
            uint8_t path[4];
            uint32_t pn = 0;
            const Binding *p = ov_rb_param_path(r, pa, path, &pn);
            if (p) {
                if (!ov_rb_take_path(r, p, path, pn, used_leaves, a)) return false;
                continue;
            }
            bool pushed = false;
            if (pa && pa->kind == EX_LET && r->n_lets < 16) {
                r->lets[r->n_lets++] = pa;
                pushed = true;
                pa = ov_peel(pa->as.let_.body);
            }
            bool ok = pa && pa->kind == EX_CALL && pa->as.call_.ctor &&
                      pa->type.kind == TY_ADT && pa->type.as.adt_.def == nd &&
                      pa->as.call_.n_args == nd->ctors[0]->n_fields &&
                      ov_rb_ctor_fields(r, nd, pa, used, used_leaves, locals, nloc, depth + 1);
            if (pushed) r->n_lets--;
            if (!ok) return false;
            continue;
        }
        bool opt = !cl && ov_struct_field_optc(def, fi);
        bool csum = !cl && !opt && ov_struct_field_csum(def, fi, NULL);
        if (!cl && !opt && !csum && !ov_struct_field_container(def, fi, &k)) continue;
        if (!ov_rb_ctor_arg(r, a, cl ? 1 : opt ? 2 : csum ? 3 : 0, used, used_leaves, locals,
                            nloc))
            return false;
    }
    return true;
}

/* Every value `x` yields is the result's struct rebuilt (above), or the
 * source's own struct, `@s`. */
static bool ov_part_args_fresh(const Expr *c, const Binding *fb, int depth);
static bool ov_rb_tail(OvRb *r, const Expr *x, int depth) {
    x = ov_peel(x);
    if (!x || depth > 32) return false;
    switch (x->kind) {
        case EX_LET: {
            /* `@w` handed back whole takes a count of each of its rc
             * handles: `(let [__shv_N @w] (do (rc/clone (. __shv_N h)) ...
             * __shv_N))` (elab_clone_rc_fields). */
            if (x->as.let_.n == 1 && x->as.let_.bindings[0].binding &&
                x->as.let_.bindings[0].binding->name &&
                strncmp(x->as.let_.bindings[0].binding->name->name, "__shv_", 6) == 0) {
                const Expr *v = ov_peel(x->as.let_.body);
                if (v && v->kind == EX_DO && ov_do_value_items(v) > 0)
                    v = ov_peel(v->as.do_.items[ov_do_value_items(v) - 1]);
                if (v && v->kind == EX_VAR && v->as.var.binding == x->as.let_.bindings[0].binding)
                    return ov_rb_tail(r, x->as.let_.bindings[0].init, depth + 1);
            }
            /* P5: a part of a fresh struct local, the rest freed there --
             * `(.inn (mk0))` as the field read hoist binds it -- is fresh. */
            if (r->def && ov_let_yields_part(x, r->def, depth + 1)) return true;
            if (r->n_lets >= 16) return false;
            r->lets[r->n_lets++] = x;
            /* P7: `(let [... o (T ...)] o)` -- the value is the last binding,
             * which nothing else in the `let` can name. */
            const Expr *lv = ov_peel(x->as.let_.body);
            uint32_t nb = x->as.let_.n;
            const Binding *last = nb ? x->as.let_.bindings[nb - 1].binding : NULL;
            bool ok = (lv && lv->kind == EX_VAR && last && !last->is_mut &&
                       lv->as.var.binding == last)
                          ? ov_rb_tail(r, x->as.let_.bindings[nb - 1].init, depth + 1)
                          : ov_rb_tail(r, x->as.let_.body, depth + 1);
            r->n_lets--;
            return ok;
        }
        case EX_DO: {
            uint32_t n = ov_do_value_items(x);
            return n > 0 && ov_rb_tail(r, x->as.do_.items[n - 1], depth + 1);
        }
        case EX_IF: {
            const Expr *arms[2] = { x->as.if_.then_, x->as.if_.else_or_null };
            if (!arms[1]) return false;
            for (int a = 0; a < 2; a++) {
                const Expr *y = arms[a];
                if (y->kind == EX_PANIC || y->kind == EX_PANIC_WITH) continue;
                if (!ov_rb_tail(r, y, depth + 1)) return false;
            }
            return true;
        }
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const Expr *y = x->as.match_.arms[i].body;
                if (y && (y->kind == EX_PANIC || y->kind == EX_PANIC_WITH)) continue;
                if (!ov_rb_tail(r, y, depth + 1)) return false;
            }
            return x->as.match_.n_arms > 0;
        case EX_DEREF:
        case EX_VAR: {
            /* (P5) A local that hands its whole fresh struct on to this
             * value (ov_struct_whole_xfer) is a fresh one. */
            if (x->kind == EX_VAR && x->as.var.binding && x->as.var.binding->owned_whole_xfer &&
                !x->as.var.binding->is_param &&
                ov_byval_struct(&x->as.var.binding->type) == r->def) {
                if (!x->as.var.binding->owned_xfer_deep) r->shallow = true;
                return true;
            }
            /* `@s`, or (P5) a by-value `s` handed back whole. */
            const Binding *p = ov_rb_struct_src(r, x);
            return p && ov_rb_src(r, p) && ov_rb_exempt(r, x);
        }
        case EX_CALL: {
            if (!x->as.call_.ctor) {
                /* P5: another rebuild's call -- a builder chain handed back,
                 * `(add (add (make) 1) 2)`: fresh (its param 0), or rebuilt
                 * from a by-value source that is again such a value. */
                const Binding *fb = x->as.call_.fn_binding;
                /* P5: a call of a function that builds the struct over the
                 * containers it is handed (owned_sum_param_mask), each of
                 * them one a constructor written here could take --
                 * `(let [v (vec-of 1) h (wrap v)] h)`. */
                if (!x->as.call_.fn_expr && fb && fb->is_global && !fb->owned_rebuilds &&
                    fb->owned_sum_param_mask && call_dispatch_is_static(x) &&
                    x->type.kind == TY_ADT && x->type.as.adt_.def == r->def) {
                    uint64_t used = 0, used_leaves = 0;
                    const Binding *locals[16];
                    uint32_t nloc = 0;
                    for (uint32_t i = 0; i < 32; i++) {
                        if (!(fb->owned_sum_param_mask & (1u << i))) continue;
                        if (i >= x->as.call_.n_args ||
                            !ov_rb_ctor_arg(r, x->as.call_.args[i], 0, &used, &used_leaves,
                                            locals, &nloc))
                            return false;
                    }
                    if (!fb->owned_struct_deep &&
                        !(fb->owned_part_param_mask && ov_part_args_fresh(x, fb, 0)))
                        r->shallow = true;
                    return true;
                }
                /* P7: an element taken out of a container, which owned it
                 * all, nested parts too -- `(vec-remove! vs 0)`. */
                if (!x->as.call_.fn_expr && fb && fb->is_global &&
                    ov_take_op_name(ov_fn_name(fb)) && ov_cstruct_elem(&x->type) &&
                    x->type.kind == TY_ADT && x->type.as.adt_.def == r->def)
                    return true;
                /* P7: one built over part parameters alone, each argument
                 * there a part whose containers are fresh. */
                if (!x->as.call_.fn_expr && fb && fb->is_global && !fb->owned_rebuilds &&
                    fb->owned_part_param_mask && call_dispatch_is_static(x) &&
                    x->type.kind == TY_ADT && x->type.as.adt_.def == r->def)
                    return ov_part_args_fresh(x, fb, 0);
                if (x->as.call_.fn_expr || !fb || !fb->is_global || !fb->owned_rebuilds ||
                    !call_dispatch_is_static(x) || x->type.kind != TY_ADT ||
                    x->type.as.adt_.def != r->def)
                    return false;
                if (!fb->owned_struct_deep) r->shallow = true;
                if (fb->owned_rebuild_param == 0) return true;
                uint32_t k = fb->owned_rebuild_param - 1u;
                const Expr *a = k < x->as.call_.n_args ? x->as.call_.args[k] : NULL;
                return a && a->type.kind == TY_ADT && ov_rb_tail(r, a, depth + 1);
            }
            if (x->type.kind != TY_ADT || x->type.as.adt_.def != r->def ||
                x->as.call_.n_args != r->def->ctors[0]->n_fields)
                return false;
            uint64_t used = 0, used_leaves = 0;
            const Binding *locals[16];
            uint32_t nloc = 0;
            return ov_rb_ctor_fields(r, r->def, x, &used, &used_leaves, locals, &nloc, 0);
        }
        default:
            return false;
    }
}

/* A `return` under `x` (not in a lambda it writes): a value ov_rb_tail does
 * not see. */
static bool ov_has_return_visit(const Expr *c, void *ud) {
    (void)ud;
    if (c->kind == EX_RETURN) return true;
    if (c->kind == EX_FN || c->kind == EX_FN_DEF || c->kind == EX_CLOSURE) return false;
    return cps_visit_children(c, ov_has_return_visit, NULL);
}

/* P5: is `rv`, the value of a `return` in the function body `root`, a local
 * of a `let` in it initialised fresh that the `let` keeps nowhere else --
 * the `(return v)` of `(let [v (vec-new)] (when c (return v)) ... v)`? */
static const Expr *ov_let_value(const Expr *x);
typedef struct { const Binding *u; const Expr *let; uint32_t i; } OvFindLet;
static bool ov_find_let_visit(const Expr *c, void *ud) {
    OvFindLet *f = (OvFindLet *)ud;
    if (c->kind == EX_LET) {
        for (uint32_t i = 0; i < c->as.let_.n; i++)
            if (c->as.let_.bindings[i].binding == f->u) {
                f->let = c;
                f->i = i;
                return true;
            }
    }
    return cps_visit_children(c, ov_find_let_visit, ud);
}
static bool ov_local_returned_fresh(const Expr *root, const Expr *rv) {
    rv = ov_peel(rv);
    if (!rv || rv->kind != EX_VAR || !rv->as.var.binding) return false;
    const Binding *u = rv->as.var.binding;
    if (u->is_param || u->is_global) return false;
    OvFindLet f = { u, NULL, 0 };
    (void)ov_find_let_visit(root, &f);
    if (!f.let) return false;
    const Expr *x = f.let;
    if (!ov_fresh(x->as.let_.bindings[f.i].init, 0)) return false;
    const Expr *later[64];
    uint32_t nl = 0;
    for (uint32_t j = f.i + 1; j < x->as.let_.n; j++) {
        if (nl == 64) return false;
        later[nl++] = x->as.let_.bindings[j].init;
    }
    const Expr *tail = ov_let_value(x->as.let_.body);
    bool vf = tail && tail->kind == EX_VAR && tail->as.var.binding == u;
    bool freed = false;
    bool sr = g_ov_ret_free;
    g_ov_ret_free = true;
    bool ok = ov_scope_ok_sets(u, later, nl, x->as.let_.body, vf, &freed, NULL, NULL);
    g_ov_ret_free = sr;
    return ok && !freed;
}
static bool ov_field_returned_fresh(const Expr *root, const Expr *ret);
typedef struct { const Expr *root; bool ok; } OvVr;
static bool ov_vret_visit(const Expr *c, void *ud) {
    OvVr *u = (OvVr *)ud;
    if (c->kind == EX_RETURN) {
        g_ov_fresh_ret = c;
        bool f = ov_fresh(c->as.return_.value, 0);
        g_ov_fresh_ret = NULL;
        if (!f && !ov_local_returned_fresh(u->root, c->as.return_.value) &&
            !ov_field_returned_fresh(u->root, c)) {
            u->ok = false;
            return true;
        }
    }
    return cps_visit_children(c, ov_vret_visit, ud);
}

/* P5: is every `return` in `body` (outside the lambdas it writes) an
 * optional container (`optc`) or carrier sum nothing else holds -- fresh,
 * or a constructor over the locals it takes over (ov_ret_hands)? */
typedef struct { bool optc; bool ok; } OvRetSum;
static bool ov_optc_fresh(const Expr *x, int d);
static bool ov_csum_fresh(const Expr *x, int d);
static bool ov_ret_sum_visit(const Expr *c, void *ud) {
    OvRetSum *u = (OvRetSum *)ud;
    if (c->kind == EX_FN || c->kind == EX_FN_DEF || c->kind == EX_CLOSURE) return false;
    if (c->kind == EX_RETURN) {
        g_ov_fresh_ret = c;
        bool f = u->optc ? ov_optc_fresh(c->as.return_.value, 0)
                         : ov_csum_fresh(c->as.return_.value, 0);
        g_ov_fresh_ret = NULL;
        if (!f) {
            u->ok = false;
            return true;
        }
    }
    return cps_visit_children(c, ov_ret_sum_visit, ud);
}
static bool ov_rets_sum_fresh(const Expr *body, bool optc) {
    OvRetSum u = { optc, true };
    (void)ov_ret_sum_visit(body, &u);
    return u.ok;
}

static bool ov_struct_deep_fresh(const Expr *x, const AdtDef *def, int depth);
static bool ov_def_has_nested_container(const AdtDef *def);
static void ov_infer_rebuild(Binding *b, Binding *const *params, uint32_t n_params,
                             const Expr *body) {
    const Type *rt = (b->type.kind == TY_FN && b->type.as.fn.result_full_type)
                         ? b->type.as.fn.result_full_type : &body->type;
    OvRb r;
    memset(&r, 0, sizeof r);
    r.def = ov_struct_place_type(rt);
    /* P7: a struct of containers and closures, which a sum place holds
     * (ov_csum_type_cstruct) -- one of closures alone is no struct place */
    if (!r.def && ov_csum_type_cstruct(rt)) r.def = ov_byval_struct(rt);
    if (!r.def || ov_has_return_visit(body, NULL) || !ov_rb_tail(&r, body, 0)) return;
    uint32_t k = 0;
    if (r.src) {
        for (uint32_t i = 0; i < n_params && i < 32; i++)
            if (params[i] == r.src) k = i + 1;
        if (!k || !ov_ref_param_lent(r.src, body, r.exempt, r.n_exempt)) return;
    }
    b->owned_rebuilds = true;
    b->owned_rebuild_param = (uint8_t)k;
    /* A fresh one whose nested parts are fresh too (its own calls are, the
     * greatest fixed point). */
    if (k == 0 && ov_def_has_nested_container(r.def)) {
        b->owned_struct_deep = true;
        b->owned_struct_deep = ov_struct_deep_fresh(body, r.def, 0);
    }
    /* One over a source: every container it holds, its parts' too, fresh or
     * the source's (ov_rb_ctor_fields) -- unless a tail hands on a value
     * that is not known so (`shallow`; the calls' own flags as they stand,
     * this one's taken as set: the greatest fixed point). */
    if (k > 0 && ov_def_has_nested_container(r.def)) {
        b->owned_struct_deep = true;
        OvRb r2;
        memset(&r2, 0, sizeof r2);
        r2.def = r.def;
        b->owned_struct_deep = ov_rb_tail(&r2, body, 0) && !r2.shallow && r2.src == r.src;
    }
}

/* The places a call may reassign, as a bit set (bit id & 63; all bits when
 * it can run code the walk cannot see). */
#define OV_SETS_ALL (~(uint64_t)0)
typedef struct { const Binding *self; uint64_t m; } OvSets;

static void ov_sets_callee(OvSets *s, const Binding *fb) {
    if (!fb || fb == s->self) return;
    /* A local function value, or a global that holds a closure. */
    if (!fb->is_global || fb->is_mut ||
        (fb->type.kind == TY_FN && fb->type.as.fn.boxed)) {
        s->m = OV_SETS_ALL;
        return;
    }
    const FnDef *fd = fb->source_fn_def;
    if (fb->body_is_inline_c || !fd || !fd->body) return;   /* C, or a builtin */
    if (!fb->owned_sets_known) { s->m = OV_SETS_ALL; return; }
    s->m |= fb->owned_sets_places;
}

static void ov_sets_walk(OvSets *s, const Expr *x);
static bool ov_sets_visit(const Expr *c, void *ud) {
    OvSets *s = (OvSets *)ud;
    ov_sets_walk(s, c);
    return s->m == OV_SETS_ALL;
}

static void ov_sets_walk(OvSets *s, const Expr *x) {
    if (!x || s->m == OV_SETS_ALL) return;
    switch (x->kind) {
        case EX_SET:
            if (x->as.set_.target && x->as.set_.target->owned_place_id)
                s->m |= (uint64_t)1 << (x->as.set_.target->owned_place_id & 63);
            break;
        case EX_CALL:
            if (x->as.call_.fn_expr) { s->m = OV_SETS_ALL; return; }
            if (!x->as.call_.ctor) {
                if (!call_dispatch_is_static(x)) { s->m = OV_SETS_ALL; return; }
                ov_sets_callee(s, x->as.call_.fn_binding);
            }
            break;
        case EX_VAR:
            /* A function handed on as a value may be called. */
            if (x->as.var.binding && x->as.var.binding->type.kind == TY_FN)
                ov_sets_callee(s, x->as.var.binding);
            break;
        case EX_PERFORM: case EX_RESUME: case EX_DISCONTINUE: case EX_CALLCC:
        case EX_SHIFT: case EX_SHIFT0: case EX_CLONEABLE_SHIFT: case EX_SERIAL_SHIFT:
        case EX_AWAIT: case EX_YIELD: case EX_DYN_CALL: case EX_DYN_METHOD:
        case EX_CPS_CONT_APP: case EX_INLINE_C:
            s->m = OV_SETS_ALL;
            return;
        default:
            break;
    }
    cps_visit_children(x, ov_sets_visit, s);
}

/* P7: the places a call may take an element out of, as a bit set (bit id &
 * 63; all bits when it can run code the walk cannot see): a take op on the
 * global (or a `let` alias of it), the global handed to a parameter that may
 * take one, and its callees'.  The global's own discards and its `set!` are
 * parked while a read of it is counted; a take hands the element out, and
 * the taker frees it.  A call through a parameter is the caller's to answer
 * (owned_takes_callp): `(vec-each xs (fn [x] ...))` takes what the lambda
 * does. */
typedef struct {
    const Binding  *self;
    uint64_t        m;
    uint32_t        callp;
    Binding *const *params;
    uint32_t        n_params;
    const Binding  *al[16];      /* `let` aliases of a place ... */
    const Binding  *alp[16];     /* ... and the place each names */
    uint32_t        n_al;
    int             depth;
} OvTakes;

/* `a` names a container place (a global, or a struct place's container
 * field), or a `let` alias of one -- through a typed identity: that place. */
static const Binding *ov_takes_place_of(const OvTakes *t, const Expr *a) {
    a = ov_peel(a);
    for (int g = 0; a && a->kind == EX_CALL && !a->as.call_.fn_expr && !a->as.call_.ctor &&
                    call_dispatch_is_static(a) && g < 4; g++) {
        uint32_t k = ov_identity_param(a->as.call_.fn_binding);
        if (!k || k - 1 >= a->as.call_.n_args) break;
        a = ov_peel(a->as.call_.args[k - 1]);
    }
    for (int d = 0; a && a->kind == EX_GET_FIELD && d < 8; d++)
        a = ov_peel(a->as.get_field_.struct_expr);
    if (!a || a->kind != EX_VAR || !a->as.var.binding) return NULL;
    const Binding *b = a->as.var.binding;
    if (b->is_global) return b->owned_place_id ? b : NULL;
    for (uint32_t i = 0; t && i < t->n_al; i++)
        if (t->al[i] == b) return t->alp[i];
    return NULL;
}

static void ov_takes_callee(OvTakes *t, const Binding *fb) {
    if (!fb || fb == t->self) return;
    if (!fb->is_global || fb->is_mut || (fb->type.kind == TY_FN && fb->type.as.fn.boxed)) {
        t->m = OV_SETS_ALL;
        return;
    }
    const FnDef *fd = fb->source_fn_def;
    if (fb->body_is_inline_c || !fd || !fd->body) return;
    if (!fb->owned_sets_known) { t->m = OV_SETS_ALL; return; }
    t->m |= fb->owned_takes_places;
}

/* May the static call `x` take an element out of what its argument `i` (a
 * container place, or its alias) holds?  Its discards are the place's
 * (parked); a take, or a parameter that may take, hands one out.  The same
 * answer ov_call_drops_direct gives a local's container, but for those. */
static bool ov_call_arg_may_take(const Expr *x, uint32_t i) {
    if (x->as.call_.fn_expr) return true;
    const Binding *fb = x->as.call_.fn_binding;
    const char *nm = ov_fn_name(fb);
    if (!fb) return true;
    if (ov_take_op_name(nm)) return true;
    /* (a place's discards -- and the `-o` forms its rewrite calls -- are
     * parked; a persistent operation, or a read, leaves its elements be) */
    if (ov_drop_op_name(nm) || ov_free_op_name(nm) || ov_fresh_ctor_name(nm) ||
        ov_read_op_name(nm))
        return false;
    if (nm && (strcmp(nm, "vec-push!") == 0 || strcmp(nm, "vec-set!") == 0 ||
               strcmp(nm, "vec-drop-last!") == 0 || strcmp(nm, "mutmap-set-o!") == 0 ||
               strcmp(nm, "mutmap-delete-o!") == 0))
        return false;
    if (call_dispatch_is_static(x) && !x->as.call_.ctor && ov_identity_param(fb) == i + 1)
        return false;
    if (fb->body_is_inline_c)
        return !(i < 64 && (fb->reads_params_mask & ((uint64_t)1 << i)));
    if (i < 32 && (fb->owned_vec_keeps_elems_mask & (1u << i))) return false;
    return true;
}

static int ov_takes_param_idx(const OvTakes *t, const Binding *b) {
    for (uint32_t k = 0; b && k < t->n_params && k < 32; k++)
        if (t->params[k] == b) return (int)k;
    return -1;
}

/* The parameters (bit i) of static callee `fb` it calls. */
static uint32_t ov_callee_callp(const OvTakes *t, const Binding *fb) {
    if (!fb || !fb->is_global || fb->body_is_inline_c || fb == t->self || !fb->owned_sets_known)
        return 0;
    return fb->owned_takes_callp;
}

static void ov_takes_walk(OvTakes *t, const Expr *x);

/* A function value `a` that a callee calls: what calling it may take. */
static void ov_takes_fn_arg(OvTakes *t, const Expr *a) {
    const Expr *p = ov_peel_fn_arg(a);
    const FnDef *fd = NULL;
    if (p && p->kind == EX_VAR && p->as.var.binding) {
        const Binding *b = p->as.var.binding;
        int k = ov_takes_param_idx(t, b);
        if (k >= 0) { t->callp |= 1u << k; return; }
        if (b->is_lifted_lambda) fd = b->source_fn_def;
        else { ov_takes_callee(t, b); return; }
    } else if (p && p->kind == EX_CLOSURE && p->as.closure_.closure) {
        fd = p->as.closure_.closure->fn;
    }
    if (!fd || !fd->body || t->depth > 8) { t->m = OV_SETS_ALL; return; }
    t->depth++;
    ov_takes_walk(t, fd->body);
    t->depth--;
}

static bool ov_takes_visit(const Expr *c, void *ud) {
    OvTakes *t = (OvTakes *)ud;
    ov_takes_walk(t, c);
    return t->m == OV_SETS_ALL;
}

static void ov_takes_walk(OvTakes *t, const Expr *x) {
    if (!x || t->m == OV_SETS_ALL) return;
    switch (x->kind) {
        case EX_LET:
            for (uint32_t i = 0; i < x->as.let_.n; i++) {
                const Binding *lb = x->as.let_.bindings[i].binding;
                const Expr *in = ov_peel(x->as.let_.bindings[i].init);
                /* (not the old value a place's `set!` binds: the rewrite's) */
                const Binding *pg = (in && in->kind == EX_VAR && lb && lb->name &&
                                     strncmp(lb->name->name, "__ov_", 5) != 0)
                                        ? ov_takes_place_of(t, in) : NULL;
                if (pg && t->n_al < 16) {
                    t->al[t->n_al] = lb;
                    t->alp[t->n_al++] = pg;
                }
            }
            break;
        case EX_CALL: {
            if (x->as.call_.ctor) break;
            const Expr *fx = x->as.call_.fn_expr;
            if (fx) {
                /* A call through a parameter: the caller's to answer. */
                const Expr *pf = ov_peel_fn_arg(fx);
                int k = (pf && pf->kind == EX_VAR) ? ov_takes_param_idx(t, pf->as.var.binding)
                                                   : -1;
                if (k < 0) { t->m = OV_SETS_ALL; return; }
                t->callp |= 1u << k;
                for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                    const Binding *pg = ov_takes_place_of(t, x->as.call_.args[i]);
                    if (pg) t->m |= (uint64_t)1 << (pg->owned_place_id & 63);
                    ov_takes_walk(t, x->as.call_.args[i]);
                }
                return;
            }
            const Binding *fb = x->as.call_.fn_binding;
            /* `(f n)` of a parameter `f` is a call through it, too. */
            int fk = ov_takes_param_idx(t, fb);
            if (fk >= 0) {
                t->callp |= 1u << fk;
                for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                    const Binding *pg = ov_takes_place_of(t, x->as.call_.args[i]);
                    if (pg) t->m |= (uint64_t)1 << (pg->owned_place_id & 63);
                    ov_takes_walk(t, x->as.call_.args[i]);
                }
                return;
            }
            if (!call_dispatch_is_static(x)) { t->m = OV_SETS_ALL; return; }
            uint32_t cp = ov_callee_callp(t, fb);
            for (uint32_t i = 0; i < x->as.call_.n_args && t->m != OV_SETS_ALL; i++) {
                const Expr *a = x->as.call_.args[i];
                const Binding *pg = ov_takes_place_of(t, a);
                if (pg && ov_call_arg_may_take(x, i))
                    t->m |= (uint64_t)1 << (pg->owned_place_id & 63);
                const Expr *pa = ov_peel_fn_arg(a);
                /* (a `(fn ...)` parameter is typed as its carrier) */
                bool fnv = pa && (pa->kind == EX_CLOSURE ||
                                  (pa->kind == EX_VAR && pa->as.var.binding &&
                                   (pa->as.var.binding->type.kind == TY_FN ||
                                    pa->as.var.binding->is_poly_fn)));
                /* What the callee calls, whatever it is. */
                if (i < 32 && (cp & (1u << i))) { ov_takes_fn_arg(t, a); continue; }
                /* A parameter handed back to this function itself, a
                 * self-recursion: it may be called. */
                if (fnv && fb == t->self && pa->kind == EX_VAR &&
                    ov_takes_param_idx(t, pa->as.var.binding) >= 0) {
                    t->callp |= 1u << ov_takes_param_idx(t, pa->as.var.binding);
                    continue;
                }
                ov_takes_walk(t, a);
            }
            ov_takes_callee(t, fb);
            return;
        }
        case EX_VAR:
            /* A function handed on as a value may be called. */
            if (x->as.var.binding && (x->as.var.binding->type.kind == TY_FN ||
                                      x->as.var.binding->is_poly_fn)) {
                int k = ov_takes_param_idx(t, x->as.var.binding);
                if (k >= 0) t->callp |= 1u << k;
                else ov_takes_callee(t, x->as.var.binding);
            }
            break;
        case EX_PERFORM: case EX_RESUME: case EX_DISCONTINUE: case EX_CALLCC:
        case EX_SHIFT: case EX_SHIFT0: case EX_CLONEABLE_SHIFT: case EX_SERIAL_SHIFT:
        case EX_AWAIT: case EX_YIELD: case EX_DYN_CALL: case EX_DYN_METHOD:
        case EX_CPS_CONT_APP: case EX_INLINE_C:
            t->m = OV_SETS_ALL;
            return;
        default:
            break;
    }
    cps_visit_children(x, ov_takes_visit, t);
}

/* P7: a `&C` parameter that borrows a container, an optional container or a
 * glued sum -- what `(& g)` of a container, optional or sum place (or of a
 * struct place's leaf) hands a function. */
static bool ov_ref_container_param(const Binding *p) {
    if (!p || p->type.kind != TY_REF_IMMUT || !p->type.as.ref_borrow.target_full) return false;
    const Type *t = p->type.as.ref_borrow.target_full;
    return ov_is_container(t) || ov_optc_inner(t, NULL) || ov_glued_sum(t) ||
           ov_csum_def(t) || ov_dsum_def(t);
}

/* Does `body` only lend what the `&C` parameter `p` borrows?  The walk
 * follows `@p` as the handle. */
static bool ov_ref_container_lent(const Binding *p, const Expr *body) {
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = p;
    w.v_ref = true;
    bool freed = false;
    return ov_scope_walk(&w, NULL, 0, body, false, &freed) && !freed;
}

static void ov_infer_struct_masks(Binding *b, Binding *const *params, uint32_t n_params,
                                  const Expr *body) {
    OvSets s = { b, 0 };
    ov_sets_walk(&s, body);
    b->owned_sets_places = s.m;
    OvTakes tk;
    memset(&tk, 0, sizeof tk);
    tk.self = b;
    tk.params = params;
    tk.n_params = n_params;
    ov_takes_walk(&tk, body);
    b->owned_takes_places = tk.m;
    b->owned_takes_callp = tk.callp;
    b->owned_sets_known = true;
    uint32_t m = 0, prev;
    for (uint32_t i = 0; i < n_params && i < 32; i++)
        if (ov_ref_struct_param(params[i]) || ov_ref_container_param(params[i]) ||
            ov_byval_struct_param(params[i]))
            m |= 1u << i;
    do {
        prev = m;
        b->owned_struct_lend_mask = m;
        for (uint32_t i = 0; i < n_params && i < 32; i++)
            if ((m & (1u << i)) &&
                !(ov_ref_struct_param(params[i]) || ov_byval_struct_param(params[i])
                      ? ov_ref_param_lent(params[i], body, NULL, 0)
                      : ov_ref_container_lent(params[i], body)))
                m &= ~(1u << i);
    } while (m != prev);
    b->owned_struct_lend_mask = m;
    ov_infer_rebuild(b, params, n_params, body);
}

/* P7: does `x` only lend rc parameter `p` -- read its count, read a plain
 * value through it, take a count of its own, or lend it on to a callee that
 * does the same?  Under the rc calling convention the callee owns the
 * parameter and releases nothing it does not hand on, so a `let` of it (whose
 * scope exit releases it), a return, a store or a capture keeps it. */
static bool ov_rc_plain_read(const Type *t, int d);
static bool ov_rc_is_p(const Binding *p, const Expr *x) {
    x = ov_peel(x);
    return x && x->kind == EX_VAR && x->as.var.binding == p;
}
typedef struct { const Binding *p; bool ok; } OvRcLend;
static bool ov_rc_lend_ok(const Binding *p, const Expr *x);
static bool ov_rc_lend_visit(const Expr *c, void *ud) {
    OvRcLend *u = (OvRcLend *)ud;
    if (!ov_rc_lend_ok(u->p, c)) { u->ok = false; return true; }
    return false;
}
static bool ov_rc_lend_ok(const Binding *p, const Expr *x) {
    if (!x) return true;
    switch (x->kind) {
        case EX_VAR:
            return x->as.var.binding != p;
        case EX_RC_COUNT:
            if (ov_rc_is_p(p, x->as.rc_count_.expr)) return true;
            break;
        case EX_RC_CLONE:
            if (ov_rc_is_p(p, x->as.rc_clone_.expr)) return true;
            break;
        case EX_DEREF:
            if (ov_rc_is_p(p, x->as.deref_.expr)) return ov_rc_plain_read(&x->type, 0);
            break;
        case EX_GET_FIELD: {
            const Expr *y = ov_peel(x);
            for (int d = 0; y && y->kind == EX_GET_FIELD && d < 8; d++)
                y = ov_peel(y->as.get_field_.struct_expr);
            if (y && y->kind == EX_DEREF && ov_rc_is_p(p, y->as.deref_.expr))
                return ov_rc_plain_read(&x->type, 0);
            break;
        }
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            if (!c) return false;
            for (uint32_t i = 0; i < c->n_captures; i++)
                if (c->captures[i] == p) return false;
            return true;
        }
        case EX_FN: case EX_FN_DEF:
            return true;
        case EX_INLINE_C:
            return false;
        case EX_CALL: {
            const Binding *fb = (!x->as.call_.fn_expr && call_dispatch_is_static(x))
                                    ? x->as.call_.fn_binding : NULL;
            if (!ov_rc_lend_ok(p, x->as.call_.fn_expr)) return false;
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                if (ov_rc_is_p(p, a)) {
                    if (!fb || x->as.call_.ctor || !ov_callee_lends(fb, i)) return false;
                    continue;
                }
                if (!ov_rc_lend_ok(p, a)) return false;
            }
            return ov_rc_lend_ok(p, x->as.call_.dict_arg);
        }
        default:
            break;
    }
    OvRcLend u = { p, true };
    cps_visit_children(x, ov_rc_lend_visit, &u);
    return u.ok;
}

static void owned_vec_infer_masks_body(Binding *b, Binding *const *params, uint32_t n_params,
                                       const Expr *body);

/* ---- P5: a deep sum built over a parameter's container ------------------ *
 * `(defn parse-sum [toks i terms] (if done (Sum terms) (do (vec-push! terms
 * x) (parse-sum toks (+ i 1) terms))))` returns a tree that holds the Vec it
 * was handed: fresh where that argument is (owned_sum_param_mask).  Sound
 * when, path by path, the value takes the container at most once -- into a
 * constructor, or handed on to the function's own call at the same place --
 * and every other occurrence only lends it. */

/* A direct argument `i` of call `x` that lends `p` and hands nothing of it
 * back: a static call's lent slot (not a constructor, not `self`) whose value
 * is no container or sum, or an element read of it. */
static bool ov_p_lend_arg(const Binding *self, const Expr *x, uint32_t i) {
    const Binding *fb = (!x->as.call_.fn_expr && !x->as.call_.ctor &&
                         call_dispatch_is_static(x))
                            ? x->as.call_.fn_binding : NULL;
    if (!fb || !fb->is_global || fb == self || !ov_callee_lends(fb, i)) return false;
    if ((int)i == ov_call_read_arg(x)) return true;
    return !ov_is_container(&x->type) && !ov_dsum_def(&x->type) && !ov_csum_def(&x->type) &&
           !ov_optc_inner(&x->type, NULL);
}

typedef struct { const Binding *p; const Binding *self; bool ok; int d; } OvPLend;
static bool ov_p_lent_only(const Binding *p, const Binding *self, const Expr *x, int d);
static bool ov_p_lent_visit(const Expr *c, void *ud) {
    OvPLend *u = (OvPLend *)ud;
    if (!ov_p_lent_only(u->p, u->self, c, u->d + 1)) {
        u->ok = false;
        return true;
    }
    return false;
}
/* Every occurrence of `p` in `x` lent (ov_p_lend_arg); none in a lambda. */
static bool ov_p_lent_only(const Binding *p, const Binding *self, const Expr *x, int d) {
    if (!x) return true;
    if (d > 96) return false;
    switch (x->kind) {
        case EX_VAR:
            return x->as.var.binding != p;
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            if (!c) return false;
            for (uint32_t i = 0; i < c->n_captures; i++)
                if (c->captures[i] == p) return false;
            return true;
        }
        case EX_FN: case EX_FN_DEF:
            return true;
        case EX_CALL:
            if (!ov_p_lent_only(p, self, x->as.call_.fn_expr, d + 1)) return false;
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                const Expr *pa = ov_peel(a);
                if (pa && pa->kind == EX_VAR && pa->as.var.binding == p) {
                    if (!ov_p_lend_arg(self, x, i)) return false;
                    continue;
                }
                if (!ov_p_lent_only(p, self, a, d + 1)) return false;
            }
            return ov_p_lent_only(p, self, x->as.call_.dict_arg, d + 1);
        default: {
            OvPLend u = { p, self, true, d };
            cps_visit_children(x, ov_p_lent_visit, &u);
            return u.ok;
        }
    }
}

/* A value expression (a leaf of the body's tail tree): the occurrences of
 * `p` that move it into the value -- a constructor's argument, or `self`'s
 * argument `idx` -- counted in *n; every other one lent. */
typedef struct { const Binding *p; uint32_t idx; const Binding *self; int *n; bool ok; int d; }
    OvPLeaf;
static bool ov_p_leaf(const Binding *p, uint32_t idx, const Binding *self, const Expr *x,
                      int *n, int d);
static bool ov_p_leaf_visit(const Expr *c, void *ud) {
    OvPLeaf *u = (OvPLeaf *)ud;
    if (!ov_p_leaf(u->p, u->idx, u->self, c, u->n, u->d + 1)) {
        u->ok = false;
        return true;
    }
    return false;
}
static bool ov_p_leaf(const Binding *p, uint32_t idx, const Binding *self, const Expr *x,
                      int *n, int d) {
    if (!x) return true;
    if (d > 96) return false;
    if (x->kind != EX_CALL) {
        if (x->kind == EX_VAR || x->kind == EX_CLOSURE || x->kind == EX_FN ||
            x->kind == EX_FN_DEF)
            return ov_p_lent_only(p, self, x, d);
        OvPLeaf u = { p, idx, self, n, true, d };
        cps_visit_children(x, ov_p_leaf_visit, &u);
        return u.ok;
    }
    if (!ov_p_lent_only(p, self, x->as.call_.fn_expr, d + 1) ||
        !ov_p_lent_only(p, self, x->as.call_.dict_arg, d + 1))
        return false;
    const Binding *fb = (!x->as.call_.fn_expr && call_dispatch_is_static(x))
                            ? x->as.call_.fn_binding : NULL;
    for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
        const Expr *a = x->as.call_.args[i];
        const Expr *pa = ov_peel(a);
        if (pa && pa->kind == EX_VAR && pa->as.var.binding == p) {
            if (x->as.call_.ctor || (fb && fb == self && i == idx)) {
                (*n)++;
                continue;
            }
            /* ...or another function's argument it builds its value over
             * (owned_sum_param_mask): `(defn mk [v] (wrap v))`.  (The body
             * is then checked fresh with `p` taken for fresh, which a
             * call whose value leaves this one out fails.) */
            if (fb && fb != self && fb->is_global && i < 32 &&
                ((!fb->owned_rebuilds && (fb->owned_sum_param_mask & (1u << i))) ||
                 (fb->owned_part_param_mask & (1u << i)))) {
                (*n)++;
                continue;
            }
            if (!ov_p_lend_arg(self, x, i)) return false;
            continue;
        }
        if (!ov_p_leaf(p, idx, self, a, n, d + 1)) return false;
    }
    return true;
}

/* `(let [... h X] h)` -- a `let` whose value is its last binding, which
 * nothing else in it can name: that binding's init X, or NULL. */
static const Expr *ov_let_last_value(const Expr *x) {
    if (!x || x->kind != EX_LET || x->as.let_.n == 0 || elab_let_is_ctl_hoist(x)) return NULL;
    const Expr *lv = ov_peel(x->as.let_.body);
    const Binding *last = x->as.let_.bindings[x->as.let_.n - 1].binding;
    if (!lv || lv->kind != EX_VAR || !last || last->is_mut || last->is_mut_cell ||
        lv->as.var.binding != last)
        return NULL;
    return x->as.let_.bindings[x->as.let_.n - 1].init;
}

/* The body's tail tree: conditions, scrutinees, `let` inits and statements
 * only lend `p`; each leaf takes it at most once. */
static bool ov_p_into_value(const Binding *p, uint32_t idx, const Binding *self, const Expr *x,
                            int d) {
    if (!x || d > 64) return false;
    switch (x->kind) {
        case EX_ASCRIBE:
            return ov_p_into_value(p, idx, self, x->as.ascribe_.inner, d + 1);
        case EX_IF:
            return ov_p_lent_only(p, self, x->as.if_.cond, d + 1) &&
                   ov_p_into_value(p, idx, self, x->as.if_.then_, d + 1) &&
                   (!x->as.if_.else_or_null ||
                    ov_p_into_value(p, idx, self, x->as.if_.else_or_null, d + 1));
        case EX_DO: {
            uint32_t n = x->as.do_.n;
            if (n == 0) return true;
            for (uint32_t k = 0; k + 1 < n; k++)
                if (!ov_p_lent_only(p, self, x->as.do_.items[k], d + 1)) return false;
            return ov_p_into_value(p, idx, self, x->as.do_.items[n - 1], d + 1);
        }
        case EX_LET: case EX_LETREC: {
            /* `(let [... h X] h)`: X is the value (ov_let_last_value). */
            const Expr *lx = x->kind == EX_LET ? ov_let_last_value(x) : NULL;
            for (uint32_t k = 0; k < x->as.let_.n; k++) {
                const Expr *in = x->as.let_.bindings[k].init;
                if (in == lx) {
                    if (!ov_p_into_value(p, idx, self, in, d + 1)) return false;
                    continue;
                }
                if (!ov_p_lent_only(p, self, in, d + 1)) return false;
            }
            return ov_p_into_value(p, idx, self, x->as.let_.body, d + 1);
        }
        case EX_MATCH:
            if (!ov_p_lent_only(p, self, x->as.match_.scrutinee, d + 1)) return false;
            for (uint32_t a = 0; a < x->as.match_.n_arms; a++) {
                const MatchArm *arm = &x->as.match_.arms[a];
                if (!ov_p_lent_only(p, self, arm->guard, d + 1) ||
                    !ov_p_into_value(p, idx, self, arm->body, d + 1))
                    return false;
            }
            return true;
        default: {
            int n = 0;
            return ov_p_leaf(p, idx, self, x, &n, d + 1) && n <= 1;
        }
    }
}

/* owned_sum_param_mask for `b`, whose body is not a fresh deep sum on its
 * own: the container parameters (not lent -- `lent`) it builds the value
 * over, if the body is a fresh deep sum with those taken for fresh. */
static uint32_t ov_sum_param_mask(Binding *b, Binding *const *params, uint32_t n_params,
                                  const Expr *body, uint32_t lent) {
    uint32_t cand = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++) {
        const Binding *p = params[i];
        if (!p || p->is_mut || p->is_mut_cell || p->is_borrow || (lent & (1u << i))) continue;
        if (!ov_is_container(&p->type) || ov_payload_owner_arg(&p->type)) continue;
        if (!ov_p_into_value(p, i, b, body, 0)) continue;
        cand |= 1u << i;
    }
    if (!cand) return 0;
    /* (its own calls are such calls: the greatest fixed point) */
    b->owned_sum_param_mask = cand;
    Binding *const *sp = g_ov_fresh_params;
    uint32_t snp = g_ov_fresh_np, spm = g_ov_fresh_pmask;
    const Binding *sself = g_ov_fresh_self;
    g_ov_fresh_params = params;
    g_ov_fresh_np = n_params;
    g_ov_fresh_pmask = cand;
    g_ov_fresh_self = NULL;
    bool ok = ov_dsum_fresh(body);
    g_ov_fresh_params = sp;
    g_ov_fresh_np = snp;
    g_ov_fresh_pmask = spm;
    g_ov_fresh_self = sself;
    b->owned_sum_param_mask = 0;
    return ok ? cand : 0;
}

static int ov_leaf_code(const AdtDef *def, const uint8_t *path, uint32_t n);

/* The slot of `def` the constructor tree `c` writes the parameter `p`
 * itself into, through its nested inline parts' constructors: -1 when
 * none, -2 when more than one or not a container's. */
static int ov_ctor_param_slot(const Expr *c, const Binding *p, const AdtDef *def,
                              const AdtDef *root, uint8_t *path, uint32_t depth) {
    if (depth >= 4 || !c || c->kind != EX_CALL || c->as.call_.fn_expr ||
        c->as.call_.ctor != def->ctors[0] || c->as.call_.n_args != def->ctors[0]->n_fields)
        return -1;
    int hit = -1;
    for (uint32_t f = 0; f < c->as.call_.n_args && f < 64; f++) {
        const Expr *a = ov_peel(c->as.call_.args[f]);
        path[depth] = (uint8_t)f;
        int h = -1;
        OvKind k;
        if (a && a->kind == EX_VAR && a->as.var.binding == p) {
            if (!ov_struct_field_container(def, f, &k)) return -2;
            h = depth == 0 ? (int)f : ov_leaf_code(root, path, depth + 1);
            if (h < 0) return -2;
        } else {
            const AdtDef *pd = ov_field_part(def, f, 1);
            if (pd && !ov_field_boxed(def, f)) h = ov_ctor_param_slot(a, p, pd, root, path, depth + 1);
        }
        if (h == -2) return -2;
        if (h >= 0) {
            if (hit >= 0) return -2;
            hit = h;
        }
    }
    return hit;
}

/* Is the parameter `p` the same slot `*fi` (a field, or a nested part's
 * container: ov_ctor_param_slot) of the struct `def` at every leaf of `x`
 * -- each leaf a full constructor of it with `p` itself written there
 * (through `do`s, `let` bodies, and the arms of an `if` or `match`)? */
static bool ov_param_field_at_leaves(const Expr *x, const Binding *p, const AdtDef *def,
                                     int *fi, int d) {
    if (!x || d > 8) return false;
    switch (x->kind) {
        case EX_DO: {
            uint32_t n = x->as.do_.n;
            return n > 0 && ov_param_field_at_leaves(x->as.do_.items[n - 1], p, def, fi, d + 1);
        }
        case EX_LET: {
            /* `(let [... h X] h)`: the value is the last binding's. */
            const Expr *lv = ov_peel(x->as.let_.body);
            uint32_t nb = x->as.let_.n;
            const Binding *last = nb ? x->as.let_.bindings[nb - 1].binding : NULL;
            if (lv && lv->kind == EX_VAR && last && !last->is_mut && !last->is_mut_cell &&
                lv->as.var.binding == last)
                return ov_param_field_at_leaves(x->as.let_.bindings[nb - 1].init, p, def, fi,
                                                d + 1);
            return ov_param_field_at_leaves(x->as.let_.body, p, def, fi, d + 1);
        }
        case EX_IF:
            return x->as.if_.else_or_null &&
                   ov_param_field_at_leaves(x->as.if_.then_, p, def, fi, d + 1) &&
                   ov_param_field_at_leaves(x->as.if_.else_or_null, p, def, fi, d + 1);
        case EX_MATCH:
            for (uint32_t a = 0; a < x->as.match_.n_arms; a++)
                if (!ov_param_field_at_leaves(x->as.match_.arms[a].body, p, def, fi, d + 1))
                    return false;
            return x->as.match_.n_arms > 0;
        default:
            break;
    }
    const Expr *c = ov_peel(x);
    /* ...or a call of another that holds it as one field (`(wrap xs)`). */
    if (c && c->kind == EX_CALL && !c->as.call_.ctor) {
        int f = ov_masked_call_field(c, p, def, NULL);
        if (f < 0 || (*fi >= 0 && *fi != f)) return false;
        *fi = f;
        return true;
    }
    uint8_t path[4];
    int hit = ov_ctor_param_slot(c, p, def, def, path, 0);
    if (hit < 0 || (*fi >= 0 && *fi != hit)) return false;
    *fi = hit;
    return true;
}

/* P5: is `x` a call of a function that builds its struct result `def` over
 * the container local `v` handed to it -- `(wrap v)`, wrap's parameter
 * there in owned_sum_param_mask and one field throughout
 * (owned_struct_param_fields)?  That field's index, or -1.  Its slot in
 * the call's arguments in `*at` (once only: another argument naming `v`
 * is -1). */
static uint32_t ov_masked_call_fields(const Expr *x, const Binding *v, const AdtDef *def,
                                      int *fs, const Expr **ats, uint32_t room) {
    const Expr *c = ov_peel(x);
    if (!def || !c || c->kind != EX_CALL || c->as.call_.fn_expr || c->as.call_.ctor ||
        !call_dispatch_is_static(c))
        return 0;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global || fb->owned_rebuilds || !fb->owned_sum_param_mask ||
        !fb->owned_struct_param_fields || ov_byval_struct(&c->type) != def)
        return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
        const Expr *a = ov_peel(c->as.call_.args[i]);
        if (!a || a->kind != EX_VAR || a->as.var.binding != v) continue;
        if (n >= room || i >= 8 || !(fb->owned_sum_param_mask & (1u << i))) return 0;
        uint32_t f = (uint32_t)((fb->owned_struct_param_fields >> (8 * i)) & 0xFF);
        OvKind k;
        uint8_t path[4];
        uint32_t pn = 0;
        if (!f || (f - 1 < OV_SLOT_LEAF ? !ov_struct_field_container(def, f - 1, &k)
                                        : !ov_slot_path(def, (int)f - 1, path, &pn)))
            return 0;
        for (uint32_t j = 0; j < n; j++)
            if (fs[j] == (int)f - 1) return 0;
        fs[n] = (int)f - 1;
        if (ats) ats[n] = c->as.call_.args[i];
        n++;
    }
    return n;
}
static int ov_masked_call_field(const Expr *x, const Binding *v, const AdtDef *def,
                                const Expr **at) {
    int f;
    const Expr *a = NULL;
    if (ov_masked_call_fields(x, v, def, &f, &a, 1) != 1) return -1;
    if (at) *at = a;
    return f;
}

/* ...and for a struct of containers it returns: `(defn wrap [xs] (Holder xs
 * (vec-len xs)))` builds its value over the container it was handed, so a
 * call whose argument there is fresh is a fresh struct (ov_struct_whole_fresh).
 * The same rule, a struct for the deep sum. */
static bool ov_struct_whole_fresh(const Expr *x, const AdtDef *def, int depth);
static bool ov_struct_deep_fresh(const Expr *x, const AdtDef *def, int depth);
static bool ov_def_has_nested_container(const AdtDef *def);
static uint32_t ov_struct_param_mask(Binding *b, Binding *const *params, uint32_t n_params,
                                     const Expr *body, const AdtDef *def, uint32_t lent) {
    uint32_t cand = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++) {
        const Binding *p = params[i];
        if (!p || p->is_mut || p->is_mut_cell || p->is_borrow || (lent & (1u << i))) continue;
        if (!ov_is_container(&p->type) || ov_payload_owner_arg(&p->type)) continue;
        if (!ov_p_into_value(p, i, b, body, 0)) continue;
        cand |= 1u << i;
    }
    if (!cand) return 0;
    b->owned_sum_param_mask = cand;
    Binding *const *sp = g_ov_fresh_params;
    uint32_t snp = g_ov_fresh_np, spm = g_ov_fresh_pmask;
    const Binding *sself = g_ov_fresh_self;
    g_ov_fresh_params = params;
    g_ov_fresh_np = n_params;
    g_ov_fresh_pmask = cand;
    g_ov_fresh_self = NULL;
    bool ok = ov_struct_whole_fresh(body, def, 0);
    /* (deep: its own calls are deep, the greatest fixed point again) */
    b->owned_struct_deep = true;
    bool deep = ok && ov_def_has_nested_container(def) && ov_struct_deep_fresh(body, def, 0);
    g_ov_fresh_params = sp;
    g_ov_fresh_np = snp;
    g_ov_fresh_pmask = spm;
    g_ov_fresh_self = sself;
    b->owned_sum_param_mask = 0;
    b->owned_struct_deep = deep;
    if (!ok) return 0;
    for (uint32_t i = 0; i < n_params && i < 8; i++) {
        if (!(cand & (1u << i))) continue;
        int fi = -1;
        if (ov_param_field_at_leaves(body, params[i], def, &fi, 0) && fi >= 0 && fi < 255)
            b->owned_struct_param_fields |= (uint64_t)(fi + 1) << (8 * i);
    }
    return cand;
}

/* P7: a by-value struct a part of containers may be (the fields
 * ov_cstruct_part takes), as a parameter's type. */
static bool ov_cstruct_part_fields(const AdtDef *pd, int depth);
static bool ov_part_type(const Type *t) {
    const AdtDef *d = t ? ov_byval_struct(t) : NULL;
    return d && !d->is_copy && ov_cstruct_part_fields(d, 1);
}

/* owned_part_param_mask for `b`, whose value `def` nests parts of
 * containers: the part parameters (not lent) it builds the value over, if
 * the body makes its top level fresh and every part fresh with those taken
 * for owners of theirs (its container parameters, owned_sum_param_mask,
 * for fresh). */
static uint32_t ov_part_param_mask(Binding *b, Binding *const *params, uint32_t n_params,
                                   const Expr *body, const AdtDef *def, uint32_t lent) {
    uint32_t cand = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++) {
        const Binding *p = params[i];
        if (!p || p->is_mut || p->is_mut_cell || p->is_borrow || (lent & (1u << i))) continue;
        if (!ov_part_type(&p->type)) continue;
        if (!ov_p_into_value(p, i, b, body, 0)) continue;
        cand |= 1u << i;
    }
    if (!cand) return 0;
    Binding *const *sp = g_ov_fresh_params;
    uint32_t snp = g_ov_fresh_np, spm = g_ov_fresh_pmask, sppm = g_ov_fresh_part_pmask;
    const Binding *sself = g_ov_fresh_self;
    g_ov_fresh_params = params;
    g_ov_fresh_np = n_params;
    g_ov_fresh_pmask = b->owned_sum_param_mask;
    g_ov_fresh_part_pmask = cand;
    g_ov_fresh_self = NULL;
    b->owned_part_param_mask = cand;   /* (its own calls: the greatest fixed point) */
    bool ok = (b->owned_rebuilds || ov_struct_whole_fresh(body, def, 0)) &&
              ov_struct_deep_fresh(body, def, 0);
    g_ov_fresh_params = sp;
    g_ov_fresh_np = snp;
    g_ov_fresh_pmask = spm;
    g_ov_fresh_part_pmask = sppm;
    g_ov_fresh_self = sself;
    b->owned_part_param_mask = 0;
    return ok ? cand : 0;
}

void owned_vec_infer_masks(Binding *b, Binding *const *params, uint32_t n_params,
                           const Expr *body) {
    if (!b) return;
    b->owned_vec_nonretain_mask = 0;
    b->owned_vec_returns_param_mask = 0;
    b->owned_result_views_mask = 0;
    b->owned_payload_nonretain_mask = 0;
    b->owned_vec_returns_fresh = false;
    b->owned_vec_returns_fresh_or_param = false;
    b->owned_returns_fresh_sum = false;
    b->owned_sum_param_mask = 0;
    b->owned_struct_param_fields = 0;
    b->owned_struct_deep = false;
    b->owned_part_param_mask = 0;
    b->owned_returns_fresh_fn = false;
    b->owned_vec_keeps_elems_mask = 0;
    b->owned_copies_tyvar_elem = false;
    b->owned_copier_fnres_mask = 0;
    b->owned_struct_lend_mask = 0;
    b->owned_rebuilds = false;
    b->owned_rebuild_param = 0;
    b->owned_sets_known = false;
    b->owned_sets_places = 0;
    b->owned_takes_places = 0;
    b->owned_takes_callp = 0;
    b->owned_deep_drops_mask = 0;
    if (!g_opt_owned_containers || !body || b->body_is_inline_c) return;
    /* The function the calls in `body` are self-calls of (ov_fresh): this
     * one, not the last one a check ran in. */
    const Symbol *saved_cur = g_ov_cur_fn;
    g_ov_cur_fn = b->name;
    owned_vec_infer_masks_body(b, params, n_params, body);
    g_ov_cur_fn = saved_cur;
}

static void owned_vec_infer_masks_body(Binding *b, Binding *const *params, uint32_t n_params,
                                       const Expr *body) {
    ov_infer_struct_masks(b, params, n_params, body);
    b->owned_returns_fresh_fn = owned_infer_returns_fresh_fn(b, body);
    b->owned_copies_tyvar_elem = ov_is_copier(b->name);
    b->owned_copier_fnres_mask = ov_fnres_mask(b->name);
    /* P4: the parameters the body consumed through a `^own` slot. */
    for (uint32_t i = 0; i < n_params && i < 32; i++)
        if (params[i] && params[i]->own_consumed_param) b->own_param_mask |= 1u << i;
    {
        uint32_t k = 0, kp;
        for (uint32_t i = 0; i < n_params && i < 32; i++)
            if (params[i]) {
                OvKind pk = ov_container_kind(&params[i]->type, NULL, NULL);
                /* (A persistent Map or Set too: R2 borrows its container
                 * values, and only a free of it drops one.) */
                if (pk == OC_VEC || pk == OC_MUTMAP || pk == OC_MAP || pk == OC_SET)
                    k |= 1u << i;
            }
        do {
            kp = k;
            b->owned_vec_keeps_elems_mask = k;
            for (uint32_t i = 0; i < n_params && i < 32; i++)
                if ((k & (1u << i)) && ov_may_drop_elems(params[i], body))
                    k &= ~(1u << i);
        } while (k != kp);
        b->owned_vec_keeps_elems_mask = k;
    }
    /* The deep drops: a least fixed point, so a body that hands its parameter
     * to its own recursive call drops nothing by that alone. */
    {
        uint32_t dd = 0, dp;
        int guard = 0;
        do {
            dp = dd;
            uint32_t nd = 0;
            for (uint32_t i = 0; i < n_params && i < 32; i++)
                if (params[i] && ov_deep_drops_param(b, params[i], dp, body)) nd |= 1u << i;
            dd = nd | dp;
        } while (dd != dp && ++guard < 33);
        b->owned_deep_drops_mask = dd;
    }
    /* A greatest fixed point, as the other masks: a body that hands its
     * parameter to its own recursive call keeps the bit. */
    uint32_t m = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++)
        if (ov_param_candidate(params[i]) || (params[i] && params[i]->type.kind == TY_RC))
            m |= 1u << i;
    /* P7: and the payload mask -- the same walk, a type-variable payload's
     * `match` binder taken for the parameter (ov_callee_lends_arg).  The two
     * are one fixed point: a recursive call that hands on a parameter whose
     * payload owns something (a deep sum's rest, `(total r)`) asks for both
     * bits. */
    uint32_t pm = m, mprev, pmprev;
    do {
        mprev = m;
        pmprev = pm;
        b->owned_payload_nonretain_mask = pm;
        uint32_t prev;
        do {
            prev = m;
            b->owned_vec_nonretain_mask = m;
            for (uint32_t i = 0; i < n_params && i < 32; i++) {
                if (!(m & (1u << i))) continue;
                /* P7: an rc handle parameter (a struct place's rc field lent). */
                if (params[i]->type.kind == TY_RC) {
                    if (!ov_rc_lend_ok(params[i], body)) m &= ~(1u << i);
                    continue;
                }
                bool freed = false;
                if (!ov_scope_ok(params[i], NULL, 0, body, false, &freed) || freed)
                    m &= ~(1u << i);
            }
        } while (m != prev);
        b->owned_vec_nonretain_mask = m;
        pm &= m;
        uint32_t pprev;
        bool saved_pa = g_ov_payload_alias;
        g_ov_payload_alias = true;
        do {
            pprev = pm;
            b->owned_payload_nonretain_mask = pm;
            for (uint32_t i = 0; i < n_params && i < 32; i++) {
                if (!(pm & (1u << i)) || params[i]->type.kind == TY_RC) continue;
                bool freed = false;
                if (!ov_scope_ok(params[i], NULL, 0, body, false, &freed) || freed)
                    pm &= ~(1u << i);
            }
        } while (pm != pprev);
        g_ov_payload_alias = saved_pa;
    } while (m != mprev || pm != pmprev);
    b->owned_vec_nonretain_mask = m;
    b->owned_payload_nonretain_mask = pm;
    /* P5: a container parameter the body only lends or hands back as its
     * value -- a greatest fixed point too (a builder that calls itself).  An
     * optional container's payload handed back counts as the parameter --
     * `(match o (Some v) v (None) ...)`, and `unwrap`'s type-variable payload
     * (a caller's optional container's container) -- for a parameter whose
     * payload the body keeps (the payload mask's walk). */
    {
        const Type *frt = (b->type.kind == TY_FN && b->type.as.fn.result_full_type)
                              ? b->type.as.fn.result_full_type : &body->type;
        uint32_t r = 0, rprev, rpay = 0;
        bool saved_pa = g_ov_payload_alias;
        for (uint32_t i = 0; i < n_params && i < 32; i++) {
            if (!params[i]) continue;
            const Type *pt = &params[i]->type;
            if (!(m & (1u << i)) && ov_is_container(pt) && !ov_payload_owner_arg(pt)) {
                r |= 1u << i;
                continue;
            }
            if (params[i]->is_mut || params[i]->is_mut_cell) continue;
            g_ov_payload_alias = true;
            bool pay = !(pm & (1u << i)) && ov_payload_owner_arg(pt);
            g_ov_payload_alias = saved_pa;
            if (pay && ((ov_optc_inner(pt, NULL) && ov_is_container(frt)) ||
                        (ov_sum_over_tyvars(pt) && frt->kind == TY_TYVAR))) {
                r |= 1u << i;
                rpay |= 1u << i;
            }
        }
        do {
            rprev = r;
            b->owned_vec_returns_param_mask = r;
            for (uint32_t i = 0; i < n_params && i < 32; i++) {
                if (!(r & (1u << i))) continue;
                bool freed = false;
                g_ov_payload_alias = (rpay & (1u << i)) != 0 || saved_pa;
                bool ok = ov_scope_ok(params[i], NULL, 0, body, /*body_value_free=*/true, &freed);
                g_ov_payload_alias = saved_pa;
                if (!ok || freed) r &= ~(1u << i);
            }
        } while (r != rprev);
        b->owned_vec_returns_param_mask = r;
    }
    const Type *rt = (b->type.kind == TY_FN && b->type.as.fn.result_full_type)
                         ? b->type.as.fn.result_full_type : &body->type;
    /* P5: a container parameter kept nowhere but by the lambda this
     * function returns, whose body only lends it (or by a call returning
     * one).  Not a fixed point: a recursive call is not yet known to lend. */
    if (rt->kind == TY_FN) {
        uint32_t vm = 0;
        for (uint32_t i = 0; i < n_params && i < 32; i++) {
            if (!params[i] || (m & (1u << i)) ||
                (b->owned_vec_returns_param_mask & (1u << i)) ||
                !ov_is_container(&params[i]->type) || ov_payload_owner_arg(&params[i]->type) ||
                params[i]->is_mut || params[i]->is_mut_cell)
                continue;
            OvWalk w;
            memset(&w, 0, sizeof w);
            w.v = params[i];
            w.lam_view = true;
            bool freed = false;
            if (ov_scope_walk(&w, NULL, 0, body, /*body_value_free=*/true, &freed) && !freed)
                vm |= 1u << i;
        }
        b->owned_result_views_mask = vm;
    }
    if (ov_is_container(rt)) {
        /* Every value it hands back: the body's, and each `return`'s. */
        OvVr vr = { body, true };
        b->owned_vec_returns_fresh = ov_fresh(body, 0) && (ov_vret_visit(body, &vr), vr.ok);
        /* P5: ...or one of the parameters it may hand back. */
        if (!b->owned_vec_returns_fresh && b->owned_vec_returns_param_mask) {
            g_ov_fresh_params = params;
            g_ov_fresh_np = n_params;
            g_ov_fresh_pmask = b->owned_vec_returns_param_mask;
            g_ov_fresh_self = b;
            OvVr vr2 = { body, true };
            b->owned_vec_returns_fresh_or_param =
                ov_fresh(body, 0) && (ov_vret_visit(body, &vr2), vr2.ok);
            g_ov_fresh_self = NULL;
            g_ov_fresh_params = NULL;
            g_ov_fresh_np = g_ov_fresh_pmask = 0;
        }
    }
    /* P5: a function that builds the optional container it returns. */
    if (ov_optc_inner(rt, NULL)) {
        if (ov_rets_sum_fresh(body, true))
            b->owned_returns_fresh_sum = ov_optc_fresh(body, 0);
    }
    /* P7: a function that builds the glued sum it returns. */
    else if (ov_glued_sum_one_box(rt) && !ov_has_return_visit(body, NULL))
        b->owned_returns_fresh_sum = ov_sum_fresh(body, 0);
    /* P7: a function that builds the carrier sum it returns. */
    else if (ov_csum_def(rt) && ov_rets_sum_fresh(body, false))
        b->owned_returns_fresh_sum = ov_csum_fresh(body, 0);
    /* P7: ...or the deep sum: a greatest fixed point, so a builder that
     * recurses -- `(Cons (vec-new) (build (- n 1)))` -- takes its own calls
     * for fresh. */
    else if (ov_dsum_def(rt) && !ov_has_return_visit(body, NULL)) {
        b->owned_returns_fresh_sum = true;
        b->owned_returns_fresh_sum = ov_dsum_fresh(body);
        /* ...or one it builds over containers it was handed. */
        if (!b->owned_returns_fresh_sum)
            b->owned_sum_param_mask =
                ov_sum_param_mask(b, params, n_params, body, b->owned_vec_nonretain_mask);
    }
    /* P5: a struct of containers it builds over containers it was handed --
     * not a rebuild, whose value is fresh or its source's already. */
    else if (!b->owned_rebuilds && !ov_has_return_visit(body, NULL)) {
        const AdtDef *sd = ov_struct_place_type(rt);
        if (!sd && ov_csum_type_cstruct(rt)) sd = ov_byval_struct(rt);
        if (sd)
            b->owned_sum_param_mask = ov_struct_param_mask(b, params, n_params, body, sd,
                                                           b->owned_vec_nonretain_mask);
    }
    /* P7: a struct nesting parts of containers built over part parameters,
     * `(defn mko [i : Inner] (Outer i (vec-of 1)))`. */
    {
        const AdtDef *nd = ov_byval_struct(rt);
        if (nd && ov_def_has_nested_container(nd) && !b->owned_struct_deep &&
            (!b->owned_rebuilds || b->owned_rebuild_param == 0) &&
            !ov_has_return_visit(body, NULL))
            b->owned_part_param_mask =
                ov_part_param_mask(b, params, n_params, body, nd, b->owned_struct_lend_mask);
    }
}

/* ------------------------------------------------------------------------- *
 * R3: an explicit `vec-free` consumes the local
 * ------------------------------------------------------------------------- */

/* `(vec-free v)` releases what `v` names, so the plan's R3 makes it an early
 * drop that CONSUMES `v`: the binding is marked moved, a later use is the
 * ordinary use-after-move error (TUR-E0005, path-sensitive through `if` and
 * `match` like every move), and P1's scope-exit drop is skipped for it.  A
 * local or a parameter alike: a use after the free is a use of freed memory
 * either way.  Called after the macro's expansion was elaborated; the stdlib
 * macro's own alias `let` is why this cannot be read off the expansion. */
void elab_owned_note_explicit_free(Elab *e, const Symbol *macro_name, const Form *call) {
    if (!g_opt_owned_containers || !macro_name || !call) return;
    if (strcmp(macro_name->name, "vec-free") != 0) return;
    if (call->tag != F_LIST || call->as.list.len != 2) return;
    const Form *arg = call->as.list.items[1];
    if (!arg || arg->tag != F_SYM) return;
    Binding *b = scope_lookup(e->scope, arg->as.sym);
    if (!b || b->is_global || !ov_type_is_vec(&b->type, NULL)) return;
    /* own_moved: a loop body that frees an outer local without giving it a
     * new value is refused, and a `set!` may give it one. */
    OV_MOVED(b);
    binding_mark_moved(b, call->span);
}

/* ------------------------------------------------------------------------- *
 * R1: a `^own` argument must be an owner the caller gives up
 * ------------------------------------------------------------------------- */

/* Does a value of `t` own memory a copy of it would share?  P2 starts with
 * closures (the element type real code stores: route tables, reactors,
 * spawned bodies); the other owning element types (a by-value struct with a
 * closure field, a recursive spine, a container) join as their drops do. */
static bool ov_owning_type(const Type *t) {
    return t && t->kind == TY_FN && !t->as.fn.cfnptr;
}

/* The argument under the wrappers a call puts around a function value it
 * hands to a type-variable or ^fat slot. */
static const Expr *ov_peel_fn_arg(const Expr *a) {
    for (int guard = 0; a && guard < 16; guard++) {
        switch (a->kind) {
            case EX_ASCRIBE:     a = a->as.ascribe_.inner; break;
            case EX_FN_TO_FAT:   a = a->as.fn_to_fat_.inner; break;
            case EX_POLY_TO_FAT: a = a->as.poly_to_fat_.inner; break;
            case EX_POLY_WRAP:   a = a->as.poly_wrap_.inner; break;
            case EX_REINTERPRET: a = a->as.reinterpret_.expr; break;
            default:             return a;
        }
    }
    return a;
}

/* P7: why the local `b` -- a container, a glued sum or a struct of
 * containers about to be moved into another owner -- does not own its value:
 * a `let` bound it to a global's, a parameter's, a struct field's or another
 * container's element, which still holds it and frees it in its turn.  NULL
 * when it may own it (a fresh value, a take, a call's result).  A closure
 * local is not asked: a named function's every use mints its own handle. */
static const char *ov_local_shares(const Binding *b, int depth) {
    if (!b || depth > 16 || !b->owned_init) return NULL;
    const Expr *x = ov_peel_fn_arg(b->owned_init);
    if (!x) return NULL;
    if (x->kind == EX_VAR && x->as.var.binding) {
        const Binding *s = x->as.var.binding;
        if (s->is_global) return "it is bound to a global's value, which the global still owns";
        /* A `defn` parameter moved through its alias is consumed, as one
         * moved itself is (P4: the move marks it, owned_alias_of); a lambda's
         * or a borrowed one is its caller's. */
        if (s->is_param && (s->owned_lambda_param || s->is_borrow))
            return "it is bound to a parameter, which the caller still owns";
        if (s->is_param) return NULL;
        if (s->owned_is_read)
            return "it is bound to a borrowed read of a container's element, which "
                   "that container owns";
        return ov_local_shares(s, depth + 1);
    }
    /* ...or a `^borrow` getter of one, `(tag-of o)` (ov_projection_body). */
    if (x->kind == EX_GET_FIELD || x->kind == EX_DEREF || ov_projection_body(x))
        return "it is bound to a struct's field, which the struct still owns";
    if (x->kind == EX_CALL && !x->as.call_.fn_expr && ov_call_read_arg(x) >= 0)
        return "it is bound to another container's element, which that container owns";
    return NULL;
}

static const char *ov_own_arg_refusal(const Expr *a, Span at);
static const Expr *ov_csum_arg_value(const Expr *a, const Expr *lt);
static bool ov_borrow_value(const Expr *x);

/* P7: why the struct of containers `c` -- a value about to be moved into a
 * container, not a local -- does not own its containers, or NULL when it
 * does: built here (each container argument an owner the caller gives up,
 * moved by R1 in its turn), taken out of a container, or returned by a
 * function that builds it over fresh ones (ov_infer_rebuild, from no
 * parameter). */
static bool ov_struct_whole_fresh(const Expr *x, const AdtDef *def, int depth);
static const char *ov_cstruct_local_refusal(const Binding *b, Span at, int depth);
static const AdtDef *ov_cstruct_part(const AdtDef *d, uint32_t fi, int depth);
static const char *ov_cstruct_value_refusal(const Expr *a, Span at);

/* P7: why the inline part `a` a struct of containers is built with -- about
 * to be moved into a container with it -- does not own its containers, or
 * NULL when it does (a local is moved).  An element struct is any other
 * one's (ov_own_arg_refusal); a narrower one is checked the same way here. */
static const char *ov_part_arg_refusal(const Expr *a, Span at) {
    const Expr *p = ov_peel_fn_arg(a);
    if (!p) return "it is not a value this call can take";
    if (ov_cstruct_elem(&p->type)) return ov_own_arg_refusal(a, at);
    if (p->kind != EX_VAR) return ov_cstruct_value_refusal(a, at);
    Binding *b = p->as.var.binding;
    if (!b) return "it is not a value this call can take";
    if (b->is_global) return "it is a global, which keeps it";
    if (b->is_param) return "it is a parameter, which the caller still owns";
    if (b->is_borrow) return "it is a borrowed view, owned elsewhere";
    if (b->owned_is_read)
        return "it is a borrowed read of a container's element, which that container owns";
    const char *why = ov_local_shares(b, 0);
    if (why) return why;
    why = ov_cstruct_local_refusal(b, at, 0);
    if (why) return why;
    return ov_own_arg_refusal(a, at);   /* (moves it) */
}

/* P5: does the value `x` write one local into two slots of the struct it
 * builds -- `(H v v)`, `(mk2 v v)`, `(Outer (Inner v) v)`: a constructor's
 * arguments, a builder's parameters its value holds (owned_sum_param_mask,
 * owned_part_param_mask, a rebuild's source), down the parts?  An owner of
 * that struct would free the container twice.  `seen` collects the locals. */
static bool ov_value_slot_dup(const Expr *x, const Binding **seen, uint32_t *n, int depth) {
    const Expr *p = ov_peel_fn_arg(x);
    if (!p || depth > 8) return false;
    if (p->kind == EX_VAR) {
        const Binding *b = p->as.var.binding;
        if (!b || b->is_global) return false;
        /* (only what an owner frees: a container, a closure, a struct of them) */
        const AdtDef *bd = ov_byval_struct(&b->type);
        if (!ov_is_container(&b->type) && !ov_csum_type_closure(&b->type) &&
            !ov_optc_inner(&b->type, NULL) && !(bd && !bd->is_copy))
            return false;
        for (uint32_t i = 0; i < *n; i++)
            if (seen[i] == b) return true;
        if (*n < 32) seen[(*n)++] = b;
        return false;
    }
    const Expr *lt = NULL;
    const Expr *hoist = NULL;
    const Expr *c = ov_unhoist_ctor(p, &hoist);
    if (c && c->kind == EX_LET && !hoist) {   /* the interpreter's argument `let` */
        const Expr *bd = ov_peel(c->as.let_.body);
        if (bd && bd->kind == EX_CALL && bd->as.call_.ctor) {
            lt = c;
            c = bd;
        }
    }
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr) return false;
    uint64_t mask = ~(uint64_t)0;
    if (!c->as.call_.ctor) {
        const Binding *fb = c->as.call_.fn_binding;
        if (!fb || !fb->is_global || !call_dispatch_is_static(c)) return false;
        mask = fb->owned_sum_param_mask | fb->owned_part_param_mask;
        if (fb->owned_rebuilds && fb->owned_rebuild_param)
            mask |= 1ull << (fb->owned_rebuild_param - 1u);
    }
    for (uint32_t i = 0; i < c->as.call_.n_args && i < 64; i++) {
        if (!(mask & (1ull << i))) continue;
        const Expr *a = ov_unhoist_arg(hoist, c->as.call_.args[i]);
        if (lt) a = ov_csum_arg_value(a, lt);
        const Expr *pa = ov_peel_fn_arg(a);
        /* (a scalar slot holds no container) */
        if (!pa || ov_scalar_kind(pa->type.kind)) continue;
        if (ov_value_slot_dup(a, seen, n, depth + 1)) return true;
    }
    return false;
}

static const char *ov_cstruct_value_refusal(const Expr *a, Span at) {
    {
        const Binding *seen[32];
        uint32_t ns = 0;
        if (ov_value_slot_dup(a, seen, &ns, 0))
            return "it writes one local into two of its fields (`(H v v)`), so the "
                   "container would free it twice";
    }
    const Expr *c = ov_peel(a);
    const Expr *lt = NULL;
    /* P5: a block whose value is one -- each branch of an `if`, or a `let`
     * of a local that hands its whole struct on to the value,
     * `(let [s (make)] (add s 1))` (ov_struct_whole_xfer). */
    if (c && (c->kind == EX_IF || c->kind == EX_DO ||
              (c->kind == EX_LET && !elab_let_is_ctl_hoist(c))) &&
        ov_byval_struct(&c->type) && ov_struct_whole_fresh(c, ov_byval_struct(&c->type), 0) &&
        (!ov_def_has_nested_container(ov_byval_struct(&c->type)) ||
         ov_struct_deep_fresh(c, ov_byval_struct(&c->type), 0)))
        return NULL;
    if (c && c->kind == EX_LET) {   /* the interpreter's argument `let` */
        lt = c;
        c = ov_peel(c->as.let_.body);
        if (!c || c->kind != EX_CALL || !c->as.call_.ctor) c = NULL;
    }
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr)
        return "it is not a struct known to own its containers (one built here, or "
               "returned by a function that builds it over fresh ones)";
    const char *nm = ov_fn_name(c->as.call_.fn_binding);
    if ((nm && strcmp(nm, "vec-get-byval") == 0) || ov_call_read_arg(c) >= 0)
        return "it is another container's element, which that container owns";
    const AdtDef *sd = ov_byval_struct(&c->type);
    if (c->as.call_.ctor && sd && c->as.call_.ctor == sd->ctors[0]) {
        for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
            const Expr *fa = c->as.call_.args[i];
            /* P7: an inline part of containers, which the glue frees in
             * place: an owner of them all the caller gives up. */
            if (fa && ov_cstruct_part(sd, i, 1)) {
                const char *why = ov_part_arg_refusal(ov_csum_arg_value(fa, lt), at);
                if (why) {
                    static char pbuf[512];
                    snprintf(pbuf, sizeof pbuf,
                             "field %u of the struct it builds is not a struct of "
                             "containers it can give up: %s", i + 1, why);
                    return pbuf;
                }
                continue;
            }
            /* (a closure field too: the container drops it with the struct) */
            bool clo = ov_struct_closure_field(sd, i);
            if (!fa || (!ov_is_container(&ov_peel_fn_arg(fa)->type) && !clo)) continue;
            /* A defn's own parameter given to the field is consumed, as it is
             * when handed straight to a `^own` slot (P4): its callers owe it
             * an owner, and the struct's owner drops it. */
            const Expr *fv = ov_peel_fn_arg(ov_csum_arg_value(fa, lt));
            if (fv && fv->kind == EX_VAR && fv->as.var.binding) {
                Binding *pb = fv->as.var.binding;
                if (pb->is_param && !pb->owned_lambda_param && !pb->is_borrow &&
                    !pb->is_global && !pb->is_mut) {
                    OV_CONSUMED(pb);
                    OV_MOVED(pb);
                    binding_mark_moved(pb, at);
                    ov_note_move(pb, fv);
                    if (clo) {
                        /* The field's box around the { env, fn } pair takes
                         * the env over, so the struct's drop frees it. */
                        elab_owned_box_takes_env((Expr *)fa);
                        elab_owned_box_takes_env((Expr *)ov_csum_arg_value(fa, lt));
                    }
                    continue;
                }
            }
            const char *why = ov_own_arg_refusal(ov_csum_arg_value(fa, lt), at);
            if (why) {
                static char buf[512];
                snprintf(buf, sizeof buf,
                         "field %u of the struct it builds is not a %s it can give "
                         "up: %s", i + 1, clo ? "closure" : "container", why);
                return buf;
            }
        }
        return NULL;
    }
    const Binding *fb = c->as.call_.fn_binding;
    if (fb && fb->is_global && ov_take_op_name(nm)) return NULL;
    /* P7: one nesting parts of containers -- from a function that makes
     * them fresh or hands on its source's (owned_struct_deep). */
    if (sd && ov_def_has_nested_container(sd) && fb && !c->as.call_.ctor &&
        !fb->owned_struct_deep) {
        if (!fb->is_global || !call_dispatch_is_static(c) || !fb->owned_part_param_mask)
            return "it nests a struct of containers, and the function it comes from is "
                   "not known to build that part fresh";
        /* P7: one built over part parameters: each such argument an owner
         * of its containers the caller gives up. */
        for (uint32_t i = 0; i < 32; i++) {
            if (!(fb->owned_part_param_mask & (1u << i))) continue;
            if (i >= c->as.call_.n_args) return "it is not a struct known to own its containers";
            const char *why = ov_part_arg_refusal(c->as.call_.args[i], at);
            if (why) {
                static char pbuf2[512];
                snprintf(pbuf2, sizeof pbuf2,
                         "argument %u of '%s', which the struct it returns holds, is not "
                         "a struct of containers it can give up: %s", i + 1,
                         nm ? nm : "?", why);
                return pbuf2;
            }
        }
        if (!fb->owned_rebuilds && !fb->owned_sum_param_mask) return NULL;
    }
    if (fb && fb->is_global && !c->as.call_.ctor && call_dispatch_is_static(c) &&
        fb->owned_rebuilds && sd && c->type.kind == TY_ADT && c->type.as.adt_.def == sd) {
        if (fb->owned_rebuild_param == 0) return NULL;
        /* P5: a builder handing back the struct it is given by value --
         * `(add (make) 1)` -- owns what that struct owned. */
        uint32_t k = fb->owned_rebuild_param - 1;
        const Expr *ka = k < c->as.call_.n_args ? c->as.call_.args[k] : NULL;
        if (ka && ka->type.kind == TY_ADT && ov_byval_struct(&ka->type) == sd)
            return ov_own_arg_refusal(ka, at);
    }
    /* P5: one built over the containers it is handed -- `(wrap xs)` -- owns
     * what it is handed: each such argument an owner the caller gives up. */
    if (fb && fb->is_global && !c->as.call_.ctor && call_dispatch_is_static(c) &&
        !fb->owned_rebuilds && fb->owned_sum_param_mask && sd && c->type.kind == TY_ADT &&
        c->type.as.adt_.def == sd) {
        for (uint32_t i = 0; i < 32; i++) {
            if (!(fb->owned_sum_param_mask & (1u << i))) continue;
            if (i >= c->as.call_.n_args) return "it is not a struct known to own its containers";
            const char *why = ov_own_arg_refusal(c->as.call_.args[i], at);
            if (why) {
                static char buf[512];
                snprintf(buf, sizeof buf,
                         "argument %u of '%s', which the struct it returns holds, is not "
                         "a container it can give up: %s", i + 1, nm ? nm : "?", why);
                return buf;
            }
        }
        return NULL;
    }
    return "it is not a struct known to own its containers (one built here, or "
           "returned by a function that builds it over fresh ones)";
}

/* P7: why the struct-of-containers local `b` does not own the containers it
 * holds, or NULL when it does: bound (through other locals) to a value
 * ov_cstruct_value_refusal accepts, which that check moves out of what it
 * was built from. */
static const char *ov_cstruct_local_refusal(const Binding *b, Span at, int depth) {
    if (!b || depth > 16) return "it is not a struct known to own its containers";
    if (b->is_mut)
        return "it is a `^mut` local, which a `set!` may point at another struct's "
               "containers";
    if (b->owned_field_lent)
        return "a `let` holds one of its containers or closures (`(let [xs (. r "
               "items)] ...)`), which would share what the container now owns";
    if (!b->owned_init)
        return "it is not a struct known to own its containers (a `let` of one built "
               "here, or returned by a function that builds it over fresh ones)";
    const Expr *x = ov_peel_fn_arg(b->owned_init);
    if (x && x->kind == EX_VAR && x->as.var.binding && !x->as.var.binding->is_global &&
        !x->as.var.binding->is_param && !x->as.var.binding->owned_is_read)
        return ov_cstruct_local_refusal(x->as.var.binding, at, depth + 1);
    return ov_cstruct_value_refusal(b->owned_init, at);
}

/* P5: `a` is a container field of a constructor arm's binder of a struct of
 * containers, whose match is on a fresh carrier sum -- `(match (parse k) (Ok
 * p) (vec-push! kept (.toks p)) ...)` -- or on a `let` local of one: nothing
 * else holds it, so it moves out.  The binder is moved (a later use is
 * TUR-E0005, but for a read of a scalar field: elab_owned_taken_binder_read),
 * and the local with it; the take hand-off (ov_take_leaves) then frees what
 * else the scrutinee held. */
static bool ov_struct_depth1_containers(const AdtDef *sd);
static bool ov_csum_local_type(const Type *t);
static bool ov_csum_fresh(const Expr *x, int d);
static bool ov_binder_field_take(const Expr *a, Span at) {
    const Expr *pa = ov_peel(a);
    if (!pa || pa->kind != EX_GET_FIELD) return false;
    const Expr *se = ov_peel(pa->as.get_field_.struct_expr);
    Binding *pb = (se && se->kind == EX_VAR) ? se->as.var.binding : NULL;
    if (!pb || !pb->owned_binder_scrut || pb->is_moved || pb->own_moved) return false;
    const AdtDef *sd = ov_csum_type_cstruct(&pb->type) ? ov_byval_struct(&pb->type) : NULL;
    OvKind k;
    if (!sd || !ov_struct_depth1_containers(sd) ||
        !ov_struct_field_container(sd, pa->as.get_field_.field_idx, &k))
        return false;
    const Expr *sc = ov_peel(pb->owned_binder_scrut);
    if (!sc || !ov_csum_local_type(&sc->type)) return false;
    Binding *sb = NULL;
    if (sc->kind == EX_VAR) {
        sb = sc->as.var.binding;
        if (!sb || sb->is_global || sb->is_param || sb->is_borrow || sb->is_mut ||
            sb->owned_is_read || sb->is_moved || !sb->owned_init ||
            !ov_csum_fresh(sb->owned_init, 0))
            return false;
    } else if (!ov_csum_fresh(sc, 0)) {
        return false;
    }
    OV_MOVED(pb);
    pb->owned_binder_taken = pa;
    binding_mark_moved(pb, at);
    if (sb) {
        OV_MOVED(sb);
        binding_mark_moved(sb, at);
    }
    return true;
}

/* P5: `(.n p)` after `(vec-push! kept (.toks p))` took a container field of
 * the match binder `p` (ov_binder_field_take): the take moved that field,
 * not the scalars beside it, so a read of one of those is still the
 * binder's.  The binder to read past its move, or NULL.  Only a scalar
 * field: another container of it is what the arm's leftover drop frees. */
static bool ov_span_same(Span a, Span b) {
    return a.file_id == b.file_id && a.off_start == b.off_start && a.off_end == b.off_end;
}

/* P5: aliases move together, both ways.  A `let` alias of a local --
 * `(let [xs (vec-of 1) ys xs] ...)` -- is that local, so once `xs` was moved
 * (pushed into an owner, stored, handed on), `ys` is a use after the move
 * too: two owners of one container otherwise (`(vec-of xs ys)` freed it
 * twice).  Moving the alias already marks the local (owned_alias_of).  A
 * move-typed rename marks its source moved at the rename itself, which is
 * no move of the alias; that is the one move skipped. */
bool elab_owned_alias_check_not_moved(const Binding *b, Span use_span, const char *use_desc) {
    if (!g_opt_owned_containers || !b) return true;
    const Binding *cur = b;
    int guard = 0;
    /* The rename that moved the nearest source marked every source above it
     * moved there too (owned_alias_of): that one move is skipped up the
     * chain. */
    Span skip = { 0 };
    bool have_skip = false;
    for (const Binding *r = b->owned_alias_of; r && !r->is_global && guard < 32;
         cur = r, r = r->owned_alias_of, guard++) {
        if (!r->is_moved || span_is_unknown(r->moved_at)) continue;
        if (have_skip && ov_span_same(skip, r->moved_at)) continue;
        const Expr *ci = cur->owned_init;
        if (ci && (ov_span_same(ci->span, r->moved_at) ||
                   (ov_peel(ci) && ov_span_same(ov_peel(ci)->span, r->moved_at)))) {
            skip = r->moved_at;
            have_skip = true;
            continue;
        }
        experiment_warn_if_used("owned-containers");
        diag_emit_with_code(DIAG_ERROR, use_span, TUR_E0005_USE_AFTER_MOVE,
                            "use-after-move: %s '%s' is a `let` alias of '%s', which was "
                            "moved and cannot be used again",
                            use_desc, ov_fn_name(b),
                            r->name ? r->name->name : "?");
        diag_emit(DIAG_NOTE, r->moved_at, "moved here");
        return false;
    }
    return true;
}

Binding *elab_owned_taken_binder_read(Elab *e, const Form *recv, const char *field,
                                      uint32_t len) {
    if (!g_opt_owned_containers || !recv || recv->tag != F_SYM || !field) return NULL;
    Binding *b = scope_lookup(e->scope, recv->as.sym);
    if (!b || !b->owned_binder_taken || !b->is_moved) return NULL;
    /* Read in the arm's own function: a lambda would capture all of it. */
    bool local = false;
    for (const Scope *cur = e->scope; cur && cur != e->fn_entry_outer_scope && !local;
         cur = cur->parent)
        for (uint32_t i = 0; i < cur->n && !local; i++) local = cur->bindings[i] == b;
    if (!local) return NULL;
    const AdtDef *sd = ov_byval_struct(&b->type);
    if (!sd || sd->n_ctors != 1) return NULL;
    const CtorDef *c = sd->ctors[0];
    uint32_t taken = b->owned_binder_taken->as.get_field_.field_idx;
    for (uint32_t i = 0; i < c->n_fields; i++) {
        const char *fn = c->fields[i].name;
        if (!fn || strlen(fn) != len || strncmp(fn, field, len) != 0) continue;
        if (i == taken) return NULL;
        TypeKind k = c->fields[i].kind;
        const Type *ft = c->fields[i].full_type;
        bool scalar = k == TY_INT || k == TY_BOOL || kind_is_float_class(k);
        return scalar && (!ft || ft->kind == k) ? b : NULL;
    }
    return NULL;
}

/* Why `a` is not an owner the caller can give up, or NULL when it is.  A
 * local that is one is marked moved (its later uses are TUR-E0005). */
static const char *ov_own_arg_refusal(const Expr *a, Span at) {
    a = ov_peel_fn_arg(a);
    if (!a) return "it is not a value this call can take";
    /* P7: a struct of containers moved into a container (ov_cstruct_elem) --
     * one built here over owners, or a local (moved, below). */
    if (ov_cstruct_elem(&a->type) && a->kind != EX_VAR)
        return ov_cstruct_value_refusal(a, at);
    /* P7 N: a container moved into another -- a fresh one, or a local (moved,
     * below). */
    if (ov_is_container(&a->type) && a->kind != EX_VAR) {
        const Expr *c = ov_peel(a);
        if (c && c->kind == EX_CALL && !c->as.call_.fn_expr) {
            const char *nm = ov_fn_name(c->as.call_.fn_binding);
            if ((nm && strcmp(nm, "vec-get-byval") == 0) || ov_call_read_arg(c) >= 0)
                return "it is another container's element, which that container owns";
            if (c->as.call_.fn_binding && c->as.call_.fn_binding->is_global &&
                ov_take_op_name(nm))
                return NULL;
        }
        if (ov_fresh(a, 0)) return NULL;
        if (ov_binder_field_take(a, at)) return NULL;
        /* P7: `(. (vec-get rows i) items)`, a container field of a read. */
        if (ov_borrow_value(a))
            return "it is held by another container's element, which that container owns";
        return "it is not a container known to be fresh (a constructor such as "
               "vec-new, or a function that returns a new one)";
    }
    /* P7: a glued sum moved into a container -- one built here or returned
     * fresh (the base compiler's own notion, which decides that a local
     * bound to it is dropped), or a local (moved, below). */
    if (ov_glued_sum(&a->type) && a->kind != EX_VAR) {
        const Expr *c = ov_peel(a);
        if (c && c->kind == EX_CALL && !c->as.call_.fn_expr) {
            const char *nm = ov_fn_name(c->as.call_.fn_binding);
            if ((nm && strcmp(nm, "vec-get-byval") == 0) || ov_call_read_arg(c) >= 0)
                return "it is another container's element, which that container owns";
            if (c->as.call_.fn_binding && c->as.call_.fn_binding->is_global &&
                ov_take_op_name(nm))
                return NULL;
        }
        if (c && c->kind == EX_CALL && (c->as.call_.ctor || call_returns_fresh_sum_box(c)))
            return NULL;
        return "it is not a value known to be fresh (a constructor such as "
               "some, or a function that returns a new one)";
    }
    /* P5/P7: a deep sum's node moved into a container -- a constructor over
     * fresh parts, a call that builds one, or a local (moved, below). */
    if (ov_dsum_elem(&a->type) && a->kind != EX_VAR) {
        const Expr *c = ov_peel(a);
        if (c && c->kind == EX_CALL && !c->as.call_.fn_expr) {
            const char *nm = ov_fn_name(c->as.call_.fn_binding);
            if ((nm && strcmp(nm, "vec-get-byval") == 0) || ov_call_read_arg(c) >= 0)
                return "it is another container's element, which that container owns";
            if (c->as.call_.fn_binding && c->as.call_.fn_binding->is_global &&
                ov_take_op_name(nm))
                return NULL;
        }
        return ov_dsum_value_refusal(a);
    }
    /* P7: a closure field of a read, `(. (vec-get v i) f)` (or as the
     * interpreter hoists it, a `let` of the read). */
    if ((a->kind == EX_GET_FIELD || a->kind == EX_LET) && ov_borrow_value(a))
        return "it is held by another container's element, which that container owns";
    switch (a->kind) {
        case EX_CLOSURE:
        case EX_FN:
            return NULL;   /* a lambda written here */
        case EX_VAR: {
            Binding *b = a->as.var.binding;
            if (!b) return "it is not a value this call can take";
            if (b->is_global) {
                /* A named function: each use mints its own handle. */
                if (b->source_fn_def && !b->is_mut) return NULL;
                return "it is a global, which keeps it";
            }
            if (b->is_param)
                return "it is a parameter, which the caller still owns";
            if (b->is_borrow)
                return "it is a borrowed view, owned elsewhere";
            if (b->owned_is_read)
                return "it is a borrowed read of a container's element, which "
                       "that container owns (take it out with vec-pop!, "
                       "vec-remove!, vec-replace! or mutmap-take!)";
            /* P7: a container (or a glued sum, or a struct of containers) a
             * `let` took from a global, a parameter, a field or an element is
             * that holder's still. */
            if (ov_is_container(&b->type) || ov_glued_sum(&b->type) ||
                ov_cstruct_elem(&b->type) || ov_dsum_elem(&b->type)) {
                const char *why = ov_local_shares(b, 0);
                if (why) return why;
            }
            /* ...and a struct of containers owns them only when it was built
             * over owners, which its move moves in their turn. */
            if (ov_cstruct_elem(&b->type)) {
                const char *why = ov_cstruct_local_refusal(b, at, 0);
                if (why) return why;
            }
            OV_MOVED(b);
            binding_mark_moved(b, at);
            ov_note_move(b, a);
            /* The local it was bound from is the same closure. */
            for (Binding *r = b->owned_alias_of; r && !r->is_global; r = r->owned_alias_of) {
                if (r->is_param && !r->owned_lambda_param) OV_CONSUMED(r);
                OV_MOVED(r);
                binding_mark_moved(r, at);
                ov_note_move(r, a);
            }
            return NULL;
        }
        case EX_CALL: {
            if (a->as.call_.fn_expr) return "it is the result of an unknown call";
            const Binding *fb = a->as.call_.fn_binding;
            const char *nm = fb && fb->name ? fb->name->name : NULL;
            if ((nm && strcmp(nm, "vec-get-byval") == 0) || ov_call_read_arg(a) >= 0)
                return "it is another container's element, which that container owns";
            if (fb && fb->is_global && ov_take_op_name(nm)) return NULL;
            if (!fb || !fb->is_global)
                return "it is the result of a call not known to return a fresh closure";
            if (fb->owned_returns_fresh_fn) return NULL;
            if (fb->returns_fresh_closure) {
                /* A box the callee made on this call -- which may hold the
                 * closures it was handed (`(defn ident [f] f)` boxes `f`).
                 * Those must be owners the caller gives up as well. */
                uint32_t held = fb->fresh_closure_captured_params;
                for (uint32_t i = 0; i < a->as.call_.n_args && i < 32; i++) {
                    if (!(held & (1u << i))) continue;
                    if (ov_own_arg_refusal(a->as.call_.args[i], at))
                        return "it holds a closure argument of the call that is not "
                               "an owner either";
                }
                return NULL;
            }
            return "it is the result of a call not known to return a fresh closure";
        }
        default:
            return "it is not a value this call can take";
    }
}

/* ------------------------------------------------------------------------- *
 * Which calls return a fresh closure
 * ------------------------------------------------------------------------- */

static bool ov_fresh_fn(const Expr *x, int depth);

/* A `let` yields a fresh closure when its body does, or when its value is one
 * of its own locals initialised fresh and kept nowhere else in it. */
static bool ov_let_yields_fresh_fn(const Expr *x, int depth) {
    const Expr *body = x->as.let_.body;
    const Expr *tail = ov_peel_fn_arg(body);
    while (tail && tail->kind == EX_DO && tail->as.do_.n > 0) {
        uint32_t n = ov_do_value_items(tail);
        if (n == 0) break;
        tail = ov_peel_fn_arg(tail->as.do_.items[n - 1]);
    }
    if (tail && tail->kind == EX_VAR) {
        for (uint32_t i = 0; i < x->as.let_.n; i++) {
            const Binding *lb = x->as.let_.bindings[i].binding;
            if (lb != tail->as.var.binding) continue;
            if (lb->is_mut || !ov_fresh_fn(x->as.let_.bindings[i].init, depth + 1))
                return false;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t j = i + 1; j < x->as.let_.n; j++) {
                if (nl == 64) return false;
                later[nl++] = x->as.let_.bindings[j].init;
            }
            bool freed = false;
            return ov_scope_ok(lb, later, nl, body, /*body_value_free=*/true, &freed);
        }
    }
    return ov_fresh_fn(body, depth + 1);
}

static bool ov_fresh_fn(const Expr *x, int depth) {
    if (!x || depth > 32) return false;
    x = ov_peel_fn_arg(x);
    if (!x) return false;
    switch (x->kind) {
        case EX_FN:
            return true;
        case EX_CLOSURE: {
            /* A lambda whose env holds another closure shares that one with
             * whoever owns it, so it is not a fresh owner as a whole. */
            const struct Closure *c = x->as.closure_.closure;
            if (!c) return false;
            for (uint32_t i = 0; i < c->n_captures; i++) {
                const Binding *cb = c->captures[i];
                if (!cb || cb->is_fat || cb->is_poly_fn || ov_owning_type(&cb->type))
                    return false;
            }
            return true;
        }
        case EX_VAR: {
            const Binding *b = x->as.var.binding;
            return b && b->is_global && b->source_fn_def && !b->is_mut;
        }
        case EX_CALL: {
            if (x->as.call_.fn_expr || x->as.call_.ctor) return false;
            const Binding *fb = x->as.call_.fn_binding;
            return fb && fb->is_global &&
                   (fb->owned_returns_fresh_fn || ov_take_op_name(ov_fn_name(fb)) ||
                    (fb->returns_fresh_closure && !fb->fresh_closure_captured_params));
        }
        case EX_DO: {
            uint32_t n = ov_do_value_items(x);
            return n > 0 && ov_fresh_fn(x->as.do_.items[n - 1], depth + 1);
        }
        case EX_LET:
            return ov_let_yields_fresh_fn(x, depth);
        case EX_IF: {
            const Expr *arms[2] = { x->as.if_.then_, x->as.if_.else_or_null };
            if (!arms[1]) return false;
            bool any = false;
            for (int a = 0; a < 2; a++) {
                const Expr *y = arms[a];
                if (y->type.kind == TY_NEVER || y->kind == EX_RETURN ||
                    y->kind == EX_PANIC || y->kind == EX_PANIC_WITH)
                    continue;
                if (!ov_fresh_fn(y, depth + 1)) return false;
                any = true;
            }
            return any;
        }
        case EX_MATCH: {
            bool any = false;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const Expr *y = x->as.match_.arms[i].body;
                if (y->type.kind == TY_NEVER || y->kind == EX_RETURN ||
                    y->kind == EX_PANIC || y->kind == EX_PANIC_WITH)
                    continue;
                if (!ov_fresh_fn(y, depth + 1)) return false;
                any = true;
            }
            return any;
        }
        default:
            return false;
    }
}

/* Every `return` under `x` hands out a fresh closure too. */
static bool ov_returns_fresh_visit(const Expr *c, void *ud) {
    if (c->kind == EX_RETURN && !ov_fresh_fn(c->as.return_.value, 0)) {
        *(bool *)ud = false;
        return true;
    }
    return cps_visit_children(c, ov_returns_fresh_visit, ud);
}

static bool owned_infer_returns_fresh_fn(const Binding *b, const Expr *body) {
    if (!b || b->type.kind != TY_FN) return false;
    const Type *rt = b->type.as.fn.result_full_type;
    bool fn_result = rt ? ov_owning_type(rt) : ov_owning_type(&body->type);
    if (!fn_result || !ov_fresh_fn(body, 0)) return false;
    bool ok = true;
    ov_returns_fresh_visit(body, &ok);
    return ok;
}

/* P4: the generic functions whose body copies an element of type-variable
 * type into a `^own` slot, by name, recorded while the body is elaborated
 * and stamped on the binding at its end (owned_vec_infer_masks). */
#define OV_MAX_COPIERS 256
static const Symbol *g_ov_copiers[OV_MAX_COPIERS];
static uint32_t g_ov_n_copiers;
static void ov_note_copier(const Symbol *fn) {
    if (!fn) return;
    /* vec-remove! shifts each element down one slot and then shrinks the Vec
     * without freeing: every handle ends where exactly one was.  A move
     * inside one owner, not a copy between two. */
    if (ov_take_op_name(fn->name)) return;
    for (uint32_t i = 0; i < g_ov_n_copiers; i++)
        if (g_ov_copiers[i] == fn) return;
    if (g_ov_n_copiers < OV_MAX_COPIERS) g_ov_copiers[g_ov_n_copiers++] = fn;
}
static bool ov_is_copier(const Symbol *fn) {
    for (uint32_t i = 0; fn && i < g_ov_n_copiers; i++)
        if (g_ov_copiers[i] == fn) return true;
    return false;
}

/* P7: the generic functions that hand an element of type-variable type to a
 * `^borrow` slot of one of their own function parameters -- `(f (vec-get v
 * i))` in a `vmap` -- by name, with the parameters as a mask.  The call lends
 * the element, but the function value may return it, so a call of the
 * generic function whose function argument's result may own something, with
 * an owning element, is refused (ov_check_fnres_call). */
static struct { const Symbol *fn; uint32_t mask; } g_ov_fnres[OV_MAX_COPIERS];
static uint32_t g_ov_n_fnres;
static void ov_note_fnres_copier(const Symbol *fn, uint32_t j) {
    if (!fn || j >= 32) return;
    for (uint32_t i = 0; i < g_ov_n_fnres; i++)
        if (g_ov_fnres[i].fn == fn) { g_ov_fnres[i].mask |= 1u << j; return; }
    if (g_ov_n_fnres < OV_MAX_COPIERS) {
        g_ov_fnres[g_ov_n_fnres].fn = fn;
        g_ov_fnres[g_ov_n_fnres++].mask = 1u << j;
    }
}
/* The copiers among them that hand the element to a function value's slot
 * that is not `^borrow` (the refusal's hint). */
static const Symbol *g_ov_fnslot[OV_MAX_COPIERS];
static uint32_t g_ov_n_fnslot;
static void ov_note_fnslot_copier(const Symbol *fn) {
    if (!fn) return;
    for (uint32_t i = 0; i < g_ov_n_fnslot; i++)
        if (g_ov_fnslot[i] == fn) return;
    if (g_ov_n_fnslot < OV_MAX_COPIERS) g_ov_fnslot[g_ov_n_fnslot++] = fn;
}
static bool ov_is_fnslot_copier(const Symbol *fn) {
    for (uint32_t i = 0; fn && i < g_ov_n_fnslot; i++)
        if (g_ov_fnslot[i] == fn) return true;
    return false;
}
static uint32_t ov_fnres_mask(const Symbol *fn) {
    for (uint32_t i = 0; fn && i < g_ov_n_fnres; i++)
        if (g_ov_fnres[i].fn == fn) return g_ov_fnres[i].mask;
    return 0;
}

/* Does the function type `ft` return a value that owns nothing -- a scalar,
 * a string, a plain struct -- so that it cannot carry an element it was
 * lent? */
static bool ov_fn_result_owns_nothing(const Type *ft) {
    if (!ft || ft->kind != TY_FN) return false;
    const Type *rt = ft->as.fn.result_full_type;
    if (rt) return ov_owns_nothing(*rt, 0);
    return ov_scalar_kind(ft->as.fn.result_kind);
}

/* Is `pa` a read of a container element of type-variable type -- directly,
 * or through a local bound to one? */
static bool ov_is_tyvar_read(const Expr *pa) {
    if (!pa) return false;
    if (pa->kind == EX_VAR) return pa->as.var.binding && pa->as.var.binding->owned_tyvar_read;
    if (pa->kind != EX_CALL || pa->as.call_.fn_expr) return false;
    /* The read itself is typed as the carrier word under the reinterpret
     * that makes it an `A`; the caller checks the type variable. */
    return ov_call_read_arg(pa) >= 0;
}

/* The concrete type a call gives the callee's parameter type `pt` -- itself
 * a type variable, or a `(Vec A)` whose element is one -- or NULL. */
static const Type *ov_instantiated_elem(const Type *pt, const Expr *arg, Type *tmp) {
    if (!pt || !arg) return NULL;
    if (pt->kind == TY_TYVAR) return &arg->type;
    Type pe;
    OvKind pk = ov_container_kind(pt, &pe, NULL);
    if ((pk == OC_VEC || pk == OC_MUTMAP) && pe.kind == TY_TYVAR &&
        ov_container_kind(&arg->type, tmp, NULL) == pk)
        return tmp;
    return NULL;
}

/* A call to a generic element copier: refused when it makes the copied type
 * an owning one; passed on when the caller is generic itself. */
static bool ov_check_copier_call(Elab *e, const Expr *x, const Binding *fb) {
    const FnDef *fd = fb->source_fn_def;
    if (!fd) return true;
    for (uint32_t i = 0; i < x->as.call_.n_args && i < fd->n_params; i++) {
        const Binding *p = fd->params[i];
        if (!p) continue;
        Type tmp;
        const Type *it = ov_instantiated_elem(&p->type, x->as.call_.args[i], &tmp);
        if (!it) continue;
        if (it->kind == TY_TYVAR) {
            ov_note_copier(e->current_fn_name);
            continue;
        }
        if (!ov_owning_elem_type(it)) continue;
        experiment_warn_if_used("owned-containers");
        const char *what = ov_owning_type(it) ? "closure"
                           : ov_is_container(it) ? "container"
                           : ov_cstruct_elem(it) ? "struct holding containers"
                                                 : "value holding a boxed struct";
        char msg[640];
        snprintf(msg, sizeof msg,
                 "'%s' keeps or copies an element it reads out of a "
                 "container (its code is generic over the element type), "
                 "and this call makes the element a %s, which the "
                 "container owns -- two holders of one %s; take the "
                 "element out (vec-pop!, vec-remove!, vec-replace!) "
                 "instead of keeping a read, or share it with rc<T>",
                 fb->name ? fb->name->name : "?", what, what);
        if (ov_is_fnslot_copier(fb->name)) {
            char help[512];
            snprintf(help, sizeof help,
                     "'%s' hands the element to a function parameter whose slot "
                     "is not ^borrow, so that function may keep it.  If it only "
                     "reads the element, declare the slot ^borrow -- (fn "
                     "[^borrow A] B) -- and pass a function whose parameter is "
                     "^borrow: the element is then lent, as long as the function "
                     "returns a value that owns nothing.",
                     fb->name ? fb->name->name : "?");
            DiagSuggestion sug = { help, NULL, NULL };
            diag_emit_with_suggestion_code(DIAG_ERROR, x->as.call_.args[i]->span,
                                           TUR_E0719_OWN_ARG_NOT_AN_OWNER, msg, &sug);
        } else {
            diag_emit_with_code(DIAG_ERROR, x->as.call_.args[i]->span,
                                TUR_E0719_OWN_ARG_NOT_AN_OWNER, "%s", msg);
        }
        return false;
    }
    return true;
}

static const Symbol *g_ov_body_fn;
static Binding *const *g_ov_body_params;
static uint32_t g_ov_body_np;
void elab_owned_body_params(const Symbol *fn_name, Binding *const *params,
                            uint32_t n_params) {
    g_ov_body_fn = fn_name;
    g_ov_body_params = params;
    g_ov_body_np = params ? n_params : 0;
}

/* The parameter bindings of the function value `a` -- a lambda, or a global
 * function named -- or NULL. */
static const FnDef *ov_fn_value_def(const Expr *a) {
    a = ov_peel_fn_arg(a);
    if (!a) return NULL;
    if (a->kind == EX_FN) return a->as.fn_.fn;
    if (a->kind == EX_CLOSURE && a->as.closure_.closure) return a->as.closure_.closure->fn;
    if (a->kind == EX_VAR && a->as.var.binding && a->as.var.binding->is_global)
        return a->as.var.binding->source_fn_def;
    return NULL;
}

/* P7: a call to a generic function that lends an element of type-variable
 * type to its function parameter `j` (ov_note_fnres_copier).  Fine when the
 * function argument returns a value that owns nothing, or lends only
 * elements that own nothing; refused when the element owns something -- the
 * result may be the element itself, and the generic function keeps it --
 * and passed on when the caller is generic itself. */
static bool ov_check_fnres_call(Elab *e, const Expr *x, const Binding *fb) {
    const FnDef *fd = fb->source_fn_def;
    for (uint32_t j = 0; j < x->as.call_.n_args && j < 32; j++) {
        if (!(fb->owned_copier_fnres_mask & (1u << j))) continue;
        const Expr *a = x->as.call_.args[j];
        const Expr *pa = ov_peel_fn_arg(a);
        if (!pa) continue;
        if (ov_fn_result_owns_nothing(&pa->type)) continue;
        /* The caller hands on a function parameter of its own: the caller
         * lends what the callee lends, on the same condition, which its own
         * callers check against the function they pass. */
        if (pa->kind == EX_VAR && pa->as.var.binding && pa->as.var.binding->is_param &&
            e->current_fn_name && e->current_fn_name == g_ov_body_fn) {
            bool fwd = false;
            for (uint32_t k = 0; k < g_ov_body_np && k < 32; k++)
                if (g_ov_body_params[k] == pa->as.var.binding) {
                    ov_note_fnres_copier(e->current_fn_name, k);
                    fwd = true;
                    break;
                }
            if (fwd) continue;
        }
        /* The elements it is lent: its own `^borrow` parameters' types, or
         * else the instances of the callee's element type variables. */
        bool owning = false, open = false, known = false;
        const FnDef *ad = ov_fn_value_def(a);
        if (ad && pa->type.kind == TY_FN && pa->type.as.fn.arg_flags) {
            known = true;
            for (uint32_t k = 0; k < ad->n_params && k < pa->type.as.fn.arity; k++) {
                if (!FN_ARG_FLAG(pa->type.as.fn, k, FA_BORROW) || !ad->params[k]) continue;
                const Type *pt = &ad->params[k]->type;
                if (pt->kind == TY_TYVAR) open = true;
                else if (!ov_owns_nothing(*pt, 0)) owning = true;
            }
        }
        if (!known && fd) {
            for (uint32_t i = 0; i < x->as.call_.n_args && i < fd->n_params; i++) {
                const Binding *p = fd->params[i];
                if (!p) continue;
                Type tmp;
                const Type *it = ov_instantiated_elem(&p->type, x->as.call_.args[i], &tmp);
                if (!it) continue;
                known = true;
                if (it->kind == TY_TYVAR) open = true;
                else if (!ov_owns_nothing(*it, 0)) owning = true;
            }
        }
        if (!known) owning = true;
        if (!owning && open) {
            ov_note_copier(e->current_fn_name);
            continue;
        }
        if (!owning) continue;
        experiment_warn_if_used("owned-containers");
        diag_emit_with_code(DIAG_ERROR, a->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                            "'%s' lends an element it reads out of a container to "
                            "this function and keeps what it returns, and this "
                            "function returns a value that may hold the element "
                            "(its result type owns memory) -- two holders of one "
                            "element; return a value that owns nothing (a "
                            "scalar, a string, a plain struct), take the element "
                            "out (vec-pop!, vec-remove!, vec-replace!), or share "
                            "it with rc<T>",
                            fb->name ? fb->name->name : "?");
        return false;
    }
    return true;
}

/* P6, the parameter box.  A `(fn ...)` parameter arrives as an { env, fn }
 * pair, and a slot that holds a closure word gets a box around the pair
 * (EX_POLY_TO_FAT).  That box owned nothing, so a container or a place that
 * dropped it freed the box and leaked the closure.  Where the parameter is
 * MOVED -- handed to a `^own` slot, stored into a place -- the caller gave it
 * up (P4: the parameter is consumed, so its callers pass an owner), and the
 * box takes the env over.  `a` is the moved value; the parameter may be
 * reached through `let` aliases, which move with it. */
void elab_owned_box_takes_env(Expr *a) {
    if (!g_opt_owned_containers || !a) return;
    Expr *box = NULL;
    Expr *x = a;
    for (int guard = 0; x && guard < 16; guard++) {
        if (x->kind == EX_POLY_TO_FAT) { box = x; x = x->as.poly_to_fat_.inner; }
        else if (x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
        else if (x->kind == EX_REINTERPRET) x = x->as.reinterpret_.expr;
        else break;
    }
    if (!box || !x || x->kind != EX_VAR) return;
    for (const Binding *vb = x->as.var.binding; vb && !vb->is_global;
         vb = vb->owned_alias_of) {
        if (vb->is_param) {
            if (!vb->owned_lambda_param && !vb->is_borrow)
                box->as.poly_to_fat_.owns_env = true;
            return;
        }
    }
}

/* P6, the parameter box, from the caller's side: an argument packed into an
 * { env, fn } pair for a consumed `(fn ...)` parameter (EX_POLY_WRAP).  The
 * callee drops its env, so the env must be a box: poly_wrap_.own_slot makes
 * the emitter box a bare function pointer instead of carrying it as is. */
static void ov_mark_own_slot(Expr *a) {
    for (int guard = 0; a && guard < 16; guard++) {
        if (a->kind == EX_POLY_WRAP) { a->as.poly_wrap_.own_slot = true; return; }
        if (a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
        else if (a->kind == EX_REINTERPRET) a = a->as.reinterpret_.expr;
        else return;
    }
}

/* P5: a rebuild handed straight to a `^own` slot -- `(vec-push! g (add o
 * 2))`, over a local `o` the slot just moved, or over a fresh struct, `(add
 * (mk0) 2)` -- frees what it replaced of its source after building the value
 * (ov_rebuild_leftovers), as a rebuild in a `let`'s value does: `o`'s old
 * `tag` leaked before. */
static bool ov_rebuild_leftovers(Elab *e, Expr **slot, Binding *v, int depth, Span sp);
static void ov_own_arg_leftovers(Elab *e, Expr *call, uint32_t i) {
    if (g_interpret_mode || !call || call->kind != EX_CALL || i >= call->as.call_.n_args) return;
    Expr **slot = &call->as.call_.args[i];
    while (*slot && (*slot)->kind == EX_ASCRIBE) slot = &(*slot)->as.ascribe_.inner;
    Expr *c = *slot;
    if (!c || c->kind != EX_CALL || c->as.call_.ctor || c->as.call_.fn_expr) return;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global || !fb->owned_rebuilds || fb->owned_rebuild_param == 0 ||
        fb->owned_rebuild_param > c->as.call_.n_args)
        return;
    const Expr *src = ov_peel(c->as.call_.args[fb->owned_rebuild_param - 1u]);
    Binding *v = (src && src->kind == EX_VAR) ? src->as.var.binding : NULL;
    if (v && (v->is_global || v->is_param || v->is_mut || v->is_borrow || v->owned_is_read ||
              !v->is_moved))
        return;
    /* A local the slot moved owns its parts' containers too when it was
     * bound to a value that made each fresh (the move checked as much,
     * ov_cstruct_value_refusal): those the rebuild replaced go as well. */
    bool saved = v ? v->owned_xfer_deep : false;
    const AdtDef *def = ov_byval_struct(&c->type);
    if (v && def && ov_def_has_nested_container(def) && v->owned_init &&
        ov_struct_deep_fresh(v->owned_init, def, 0))
        v->owned_xfer_deep = true;
    (void)ov_rebuild_leftovers(e, slot, v, 0, c->span);
    if (v) v->owned_xfer_deep = saved;
}

bool elab_owned_check_own_args(Elab *e, Expr *call_expr, const Binding *fb) {
    if (!g_opt_owned_containers || !fb || !call_expr) return true;
    const Expr *x = ov_peel(call_expr);
    if (!x || x->kind != EX_CALL) return true;
    {
        /* R3 for the other containers: `(map-free m)`, `(set-free s)` and
         * `(mutmap-free mm)` are early drops that consume the local, as
         * `(vec-free v)` does (elab_owned_note_explicit_free). */
        const char *nm = ov_fn_name(fb);
        if (!g_ov_building_drop && fb->is_global && ov_free_op_name(nm) &&
            strcmp(nm, "vec-free-o") != 0 && x->as.call_.n_args >= 1) {
            const Expr *a0 = ov_peel(x->as.call_.args[0]);
            Binding *b0 = (a0 && a0->kind == EX_VAR) ? a0->as.var.binding : NULL;
            if (b0 && !b0->is_global && ov_is_container(&b0->type)) {
                OV_MOVED(b0);
                binding_mark_moved(b0, x->span);
            }
        }
    }
    if (fb->owned_copies_tyvar_elem && !ov_check_copier_call(e, x, fb)) return false;
    if (fb->owned_copier_fnres_mask && !ov_check_fnres_call(e, x, fb)) return false;
    if (!fb->own_param_mask) return true;
    bool ok = true;
    for (uint32_t i = 0; i < x->as.call_.n_args && i < 32; i++) {
        if (!(fb->own_param_mask & (1u << i))) continue;
        const Expr *a = x->as.call_.args[i];
        if (!a) continue;
        ov_mark_own_slot((Expr *)a);
        const Expr *pa = ov_peel_fn_arg(a);
        /* P4: a read of a type-variable element handed to a `^own` slot is a
         * copy from one owner into another for any owning instance. */
        if ((a->type.kind == TY_TYVAR || (pa && pa->type.kind == TY_TYVAR)) &&
            ov_is_tyvar_read(pa)) {
            ov_note_copier(e->current_fn_name);
            continue;
        }
        /* P4, declared at the leaves and inferred above them: a defn's own
         * parameter handed on to a `^own` slot -- a closure, or a type
         * variable some instance makes one -- is consumed by this function.
         * Its callers owe it an owner (owned_vec_infer_masks stamps the
         * bit); in the body it is moved. */
        if (pa && pa->kind == EX_VAR && pa->as.var.binding) {
            Binding *pb = pa->as.var.binding;
            bool owning = ov_owning_elem_type(&a->type) || ov_owning_elem_type(&pa->type);
            if (pb->is_param && !pb->owned_lambda_param && !pb->is_borrow &&
                !pb->is_global && (owning || pb->type.kind == TY_TYVAR)) {
                OV_CONSUMED(pb);
                if (owning) {
                    experiment_warn_if_used("owned-containers");
                    OV_MOVED(pb);
                    binding_mark_moved(pb, a->span);
                    ov_note_move(pb, a);
                }
                elab_owned_box_takes_env((Expr *)a);
                continue;
            }
        }
        if (!ov_owning_elem_type(&a->type) && !(pa && ov_owning_elem_type(&pa->type)))
            continue;
        experiment_warn_if_used("owned-containers");
        const char *why = ov_own_arg_refusal(a, a->span);
        if (!why) {
            /* A local moved here: a `let` alias of a consumed parameter
             * hands its box the env, as the parameter itself would. */
            elab_owned_box_takes_env((Expr *)a);
            ov_own_arg_leftovers(e, (Expr *)x, i);
            continue;
        }
        /* A macro's own local -- `vec-of` binds its first element to `__vw`
         * -- is reported at, and by, the expression the user wrote. */
        const Expr *at_x = a;
        const Binding *nb = (pa && pa->kind == EX_VAR) ? pa->as.var.binding : NULL;
        for (int k = 0; k < 4 && nb && nb->name && strncmp(nb->name->name, "__", 2) == 0 &&
                        nb->owned_init;
             k++) {
            const Expr *ix = ov_peel_fn_arg(nb->owned_init);
            if (!ix) break;
            at_x = ix;
            nb = ix->kind == EX_VAR ? ix->as.var.binding : NULL;
        }
        const char *an = (nb && nb->name && strncmp(nb->name->name, "__", 2) != 0)
                             ? nb->name->name : NULL;
        /* The stdlib's `-o` twins carry the `owned` word the user never
         * writes: name the operation as written. */
        const char *cn = fb->name ? fb->name->name : "?";
        static const char *const twins[][2] = {
            {"vec-set-o!", "vec-set!"},       {"vec-drop-last-o!", "vec-drop-last!"},
            {"vec-free-o", "vec-free"},       {"mutmap-set-o!", "mutmap-set!"},
            {"mutmap-delete-o!", "mutmap-delete!"}, {"mutmap-free-o", "mutmap-free"},
        };
        for (size_t t = 0; t < sizeof twins / sizeof twins[0]; t++)
            if (strcmp(cn, twins[t][0]) == 0) cn = twins[t][1];
        diag_emit_with_code(DIAG_ERROR, at_x->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                            "%s%s%sargument %u of '%s' is `^own` -- the call takes "
                            "ownership of it -- but %s; move a value you own here "
                            "(create it here, or use the local once), or share it "
                            "with rc<T>",
                            an ? "'" : "", an ? an : "", an ? "': " : "",
                            i + 1, cn, why);
        ok = false;
    }
    return ok;
}

uint32_t elab_owned_move_seq(void) { return g_ov_move_seq; }

/* A lambda that moves a container (or a closure, or a struct of them) it
 * captures into an owner -- `(fn [x] (vec-push! outer v))` -- hands the same
 * value over on every call, and nothing bounds how many calls there are: two
 * holders of one value, freed twice.  The move is refused; a lambda may move
 * its own parameters and locals, and a value it makes. */
void elab_owned_check_capture_moves(Binding *const *captures, uint32_t n_captures,
                                    uint32_t seq0) {
    if (!g_opt_owned_containers) return;
    for (uint32_t i = 0; i < n_captures; i++) {
        Binding *cb = captures[i];
        if (!cb || cb->is_global || cb->own_moved_seq <= seq0) continue;
        /* The compiler's own `__ov_*` lambdas (a place's parked free) run
         * once, by construction. */
        if (cb->name && strncmp(cb->name->name, "__ov_", 5) == 0) continue;
        diag_emit_with_code(DIAG_ERROR, cb->moved_at, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                            "'%s' is captured by a lambda that hands it to an owner -- "
                            "a lambda may be called more than once, and each call "
                            "would hand over the same value; build a fresh one "
                            "inside the lambda, or share it with rc<T>",
                            cb->name ? cb->name->name : "?");
        cb->own_moved_seq = 0;   /* once, not again for an enclosing lambda */
    }
}

/* ------------------------------------------------------------------------- *
 * The let's scope-exit drop
 * ------------------------------------------------------------------------- */

/* May the scope-exit drop free a local of type `t`, and does it drop the
 * closure elements with it (`*closures`)?
 *   - a Vec whose elements own nothing (vec-free-o releases a by-value box),
 *     are closures (P2's element drop) or containers (P7 N);
 *   - a MutableMap whose keys are scalars and whose values are scalars,
 *     closures or containers;
 *   - a Map whose keys are scalars and whose values are scalars, plain
 *     by-value structs (each rides a box the HAMT counts), closures or
 *     containers (counted per entry, P7 M and N): each free releases the
 *     table by refcount, and an entry what it owns;
 *   - a Set whose elements are scalars.  A boxed set element (a struct) is
 *     left out: set-intersect copies those words into a new HAMT without a
 *     reference of its own. */
/* P7 N: the descriptor stdlib/vec.tur's tur-owned-drop-word frees a
 * container of type `t` by, or 0 when its free cannot be described.  One
 * byte per level, the outermost lowest: bits 0-2 the kind (1 Vec, 2
 * MutableMap, 3 Map, 4 Set), bits 3-7 what the elements own (1 a by-value
 * box, 4 a closure, 8 a container, described by the next byte).  A Map or
 * Set frees through its HAMT, which releases what its entries own itself
 * (a Map's closures included).  Five levels fit the `owned` word's bits from
 * 24 up. */
/* P7: a MutableMap whose values are by-value structs, each riding a box
 * the carrier bridge mallocs at the store (the predicate vec-free's
 * tur-vec-elem-wide? folds by): the map's frees and discards free them. */
static bool ov_mm_boxed_vals(const Type *t) {
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    if (ov_container_kind(t, &val, &key) != OC_MUTMAP) return false;
    if (ov_scalar_kind(val.kind) || (!ov_owns_nothing(val, 0) && val.kind != TY_ANY))
        return false;
    return !type_is_heap_struct(val) && !type_is_heap_adt(val) &&
           type_is_boxed_container_elem(val);
}

/* P7: a persistent Map's key or a Set's element the container may own: a
 * scalar, or a value that owns nothing else -- a plain struct, which its
 * MapKey boxes (mk-owned?).  The HAMT holds a count on each boxed key by the
 * key ops it stamps, and set-union / set-intersect / set-diff / map-merge
 * take a count of their own for each key they copy (tur_hamt_set_from), so
 * freeing a version releases only the keys no other version holds.  (A
 * MutableMap's key is a word it compares by identity: scalars only.) */
static bool ov_hamt_key_ok(Type key) {
    return ov_scalar_kind(key.kind) || ov_owns_nothing(key, 0);
}

/* P7: an `any` element is a tagged value a container stores and hands back
 * by copy (CK_COPY), in an element box of the container's own (repr_of's
 * BOXED_AGG, as a plain struct's).  What its payload points to -- a widen's
 * box -- is the `any` value's and no container's (let_binding_any_freeable),
 * so freeing the container frees its storage and those element boxes, and
 * nothing a copy still reads. */
static bool ov_any_word(const Type *t) {
    return t && t->kind == TY_ANY;
}

static int64_t ov_container_desc(const Type *t, int depth) {
    if (!t || depth >= 5) return 0;
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    OvKind k = ov_container_kind(t, &val, &key);
    int64_t fl = 0, sub = 0;
    switch (k) {
        case OC_VEC:
        case OC_MUTMAP:
            if (k == OC_MUTMAP && !ov_scalar_kind(key.kind)) return 0;
            if (ov_owning_type(&val)) fl = 4;
            else if (ov_is_container(&val)) {
                sub = ov_container_desc(&val, depth + 1);
                if (!sub) return 0;
                fl = 8;
            } else if (ov_glue_type(&val)) {
                /* P7: each element's box and its payload's (a glued sum) or
                 * its containers (a struct of them), through glue. */
                sub = ov_glue_desc(&val);
                if (!sub) return 0;
                fl = 8;
            } else if (k == OC_VEC && ov_owns_nothing(val, 0)) {
                /* The element-box predicate vec-free's tur-vec-elem-wide?
                 * folds by (emit_expr.c). */
                fl = (!type_is_heap_struct(val) && !type_is_heap_adt(val) &&
                      type_is_boxed_container_elem(val)) ? 1 : 0;
            } else if (k == OC_MUTMAP && ov_owns_nothing(val, 0)) {
                /* A by-value struct value rides a box only the map holds. */
                fl = ov_mm_boxed_vals(t) ? 1 : 0;
            } else if (ov_any_word(&val)) {
                /* The tagged value rides an element box the container
                 * holds alone (a read copies it out), as a plain struct's. */
                fl = (k == OC_VEC ? type_is_boxed_container_elem(val) : ov_mm_boxed_vals(t))
                         ? 1 : 0;
            } else {
                return 0;
            }
            return (k == OC_VEC ? 1 : 2) | (fl << 3) | (sub << 8);
        case OC_MAP:
            if (!ov_hamt_key_ok(key)) return 0;
            /* Containers as values are counted per entry by the HAMT, and
             * dropped by their own descriptor with the last entry. */
            if (ov_is_container(&val)) return ov_container_desc(&val, depth + 1) ? 3 : 0;
            /* P7: a glued sum's box is counted as a container is, and freed
             * with its payload by its glue. */
            if (ov_glue_type(&val)) return ov_glue_desc_as(&val, true) ? 3 : 0;
            /* A plain by-value struct value rides a box the HAMT counts; an
             * rc value is released by its rc ops. */
            return (ov_owning_type(&val) || ov_owns_nothing(val, 0) || val.kind == TY_RC ||
                    ov_any_word(&val))
                       ? 3 : 0;
        case OC_SET:
            return ov_hamt_key_ok(val) ? 4 : 0;
        default:
            return 0;
    }
}

/* P7 N: the descriptor of a container VALUE a persistent Map is handed
 * (map-assoc's probe, folded by the emitter: hamt.c counts the entries
 * holding it and frees it by this descriptor with the last), or 0. */
int64_t elab_owned_value_desc(const Type *t) {
    /* A Map value's box is the HAMT's (map-assoc's tur_hamt_box_key). */
    if (t && ov_glue_type(t)) return ov_glue_desc_as(t, true);
    return (t && ov_is_container(t)) ? ov_container_desc(t, 1) : 0;
}

/* P7 N: the descriptor of the elements of a Vec, MutableMap or Map of type
 * `t` that are containers it owns, or 0 when its elements are not containers
 * (or not ones it can free).  (A Map's are freed through the HAMT's count,
 * not by a bit of an operation's `owned` word.) */
static int64_t ov_elem_desc(const Type *t) {
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    OvKind k = ov_container_kind(t, &val, &key);
    if (k != OC_VEC && k != OC_MUTMAP && k != OC_MAP) return 0;
    if (k == OC_MUTMAP && !ov_scalar_kind(key.kind)) return 0;
    if (k == OC_MAP && !ov_hamt_key_ok(key)) return 0;
    /* A glued sum or a struct of containers (P7). */
    if (ov_glue_type(&val)) return ov_glue_desc_as(&val, k == OC_MAP);
    return ov_is_container(&val) ? ov_container_desc(&val, 1) : 0;
}

/* P7: a struct of containers a Vec or MutableMap may own as its element --
 * `(defstruct Row [n : int items : (Vec int)])`: a by-value struct (one
 * constructor, not `:heap`, opaque or generic) whose fields are plain values,
 * plain structs and containers, at least one, each of which has a descriptor.
 * The element is a box of the container's own (a struct wider than a word),
 * holding a copy that shares those containers, so the container owns them:
 * its free and its discards drop each one by its descriptor through the
 * program's glue for the struct (kind 5, `__tur_owned_glue`), then the box.
 * A push moves the struct in (R1: built here over owners it gives up, or a
 * local bound to such a value), and a read of one borrows (R2) -- a container
 * field of the read borrows with it, any other field is a copy.  (A closure
 * field, a `^copy` struct or one a word wide keeps today's behaviour.) */
/* P7: the structs ov_cstruct_elem is deciding.  A struct that holds a
 * container of itself -- `(defstruct Tree [val : int kids : (Vec Tree)])` --
 * asks about itself again on the way (its field's descriptor needs its own
 * glue); the answer it is computing is assumed, so the glue frees a tree by
 * recursing through it, and the question terminates. */
#define OV_CSTRUCT_DEPTH 16
static const AdtDef *g_ov_cstruct_visiting[OV_CSTRUCT_DEPTH];
static int g_ov_cstruct_nv;
static bool ov_cstruct_elem_d(const Type *t);
static bool ov_cstruct_elem(const Type *t) {
    const AdtDef *d = t ? ov_byval_struct(t) : NULL;
    if (d)
        for (int i = 0; i < g_ov_cstruct_nv; i++)
            if (g_ov_cstruct_visiting[i] == d) return true;
    if (g_ov_cstruct_nv >= OV_CSTRUCT_DEPTH) return false;
    g_ov_cstruct_visiting[g_ov_cstruct_nv++] = d;
    bool r = ov_cstruct_elem_d(t);
    g_ov_cstruct_nv--;
    return r;
}
/* P7: field `fi` of the element struct `d` is an inline part a container's
 * glue frees through (its fields walked in place, `__g->inn.ys`): a by-value
 * struct stored inline whose fields are plain values, plain structs,
 * containers with a descriptor and such parts again -- no closure, optional
 * or sum among them.  Its def, or NULL. */
static bool ov_cstruct_part_fields(const AdtDef *pd, int depth);
static const AdtDef *ov_cstruct_part(const AdtDef *d, uint32_t fi, int depth) {
    if (!d || depth > 3 || fi >= d->ctors[0]->n_fields || ov_field_boxed(d, fi)) return NULL;
    const CtorField *f = &d->ctors[0]->fields[fi];
    if (f->drop_inner_def || f->erased_adt || !f->full_type) return NULL;
    const AdtDef *pd = ov_field_part(d, fi, 1);
    if (!pd || pd == d || pd->is_copy || !ov_def_has_nested_container(d)) return NULL;
    return ov_cstruct_part_fields(pd, depth) ? pd : NULL;
}
static bool ov_cstruct_part_fields(const AdtDef *pd, int depth) {
    if (!pd || depth > 3 || pd->n_ctors != 1 || !pd->ctors[0]) return false;
    const CtorDef *c = pd->ctors[0];
    bool any = false;
    for (uint32_t i = 0; i < c->n_fields; i++) {
        const CtorField *g = &c->fields[i];
        if (!g->name || g->drop_inner_def || g->erased_adt) return false;
        const Type *gt = g->full_type;
        if (!gt) {
            if (ov_scalar_kind(g->kind)) continue;
            return false;
        }
        if (ov_scalar_kind(gt->kind) || ov_csum_type_plain_struct(gt)) continue;
        if (ov_cstruct_part(pd, i, depth + 1)) { any = true; continue; }
        OvKind k;
        if (ov_struct_closure_field(pd, i) || ov_struct_field_optc(pd, i) ||
            !ov_struct_field_container(pd, i, &k) || k == OC_NONE ||
            !ov_is_container(gt) || ov_container_desc(gt, 1) == 0)
            return false;
        any = true;
    }
    return any;
}

/* P7: a struct nesting such parts, beside containers, closures and plain
 * values of its own. */
static bool ov_nested_cstruct(const Type *t) {
    const AdtDef *d = ov_byval_struct(t);
    if (!d || !ov_def_has_nested_container(d)) return false;
    const CtorDef *c = d->ctors[0];
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        const CtorField *f = &c->fields[fi];
        if (!f->name || f->drop_inner_def || f->erased_adt) return false;
        const Type *ft = f->full_type;
        if (!ft) {
            if (ov_scalar_kind(f->kind)) continue;
            return false;
        }
        if (ov_scalar_kind(ft->kind) || ov_csum_type_plain_struct(ft)) continue;
        if (ov_cstruct_part(d, fi, 1)) continue;
        OvKind k;
        if (ov_struct_field_container(d, fi, &k) && k != OC_NONE) continue;
        if (ov_struct_closure_field(d, fi) && ov_csum_type_closure(ft) && !d->is_copy) continue;
        return false;
    }
    return true;
}

static bool ov_cstruct_elem_d(const Type *t) {
    if (!t || (!ov_csum_type_cstruct(t) && !ov_nested_cstruct(t))) return false;
    /* (ov_csum_type_cstruct admits scalars, plain structs, containers and
     * boxed closures alone, so a struct's drop glue here is its closures'.) */
    const AdtDef *d = ov_byval_struct(t);
    if (!d || d->is_copy) return false;
    if (type_is_heap_struct(*t) || type_is_heap_adt(*t) || !type_is_boxed_container_elem(*t))
        return false;
    const CtorDef *c = d->ctors[0];
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        const Type *ft = c->fields[fi].full_type;
        if (!ft || ov_scalar_kind(ft->kind) || ov_csum_type_plain_struct(ft)) continue;
        /* P7: a closure field, dropped by the glue as the struct's own drop
         * glue would (TUR_CLOSURE_DROP). */
        if (ov_struct_closure_field(d, fi) && ov_csum_type_closure(ft)) continue;
        /* P7: an inline part of containers, walked in place. */
        if (ov_cstruct_part(d, fi, 1)) continue;
        if (!ov_is_container(ft) || ov_container_desc(ft, 1) == 0) return false;
    }
    return true;
}

/* P7: field `fi` of the struct `d` a container's glue walks (an element
 * struct, or one of its inline parts): -1 past its last field, else 0 with
 * what the field holds -- *desc the descriptor of its container (0: nothing
 * to free; -1: a closure, TUR_CLOSURE_DROP), or *part the def of an inline
 * part whose fields the glue walks in place. */
int elab_owned_cstruct_field(const AdtDef *d, uint32_t fi, int64_t *desc, const AdtDef **part) {
    *desc = 0;
    *part = NULL;
    if (!d || d->n_ctors != 1 || !d->ctors[0] || fi >= d->ctors[0]->n_fields) return -1;
    const Type *ft = d->ctors[0]->fields[fi].full_type;
    if (ft && ov_struct_closure_field(d, fi) && ov_csum_type_closure(ft)) {
        *desc = -1;
        return 0;
    }
    const AdtDef *pd = ov_cstruct_part(d, fi, 1);
    if (pd) {
        *part = pd;
        return 0;
    }
    *desc = (ft && ov_is_container(ft)) ? ov_container_desc(ft, 1) : 0;
    return 0;
}

/* P7: field `fi` of the struct of containers the glue registry holds at `i`:
 * false past its last field (or when it is a glued sum), else true, with the
 * descriptor of the container the field holds in *desc (0: it owns nothing
 * there; -1: a closure, TUR_CLOSURE_DROP).  The emitter writes the glue's
 * case for the struct from it. */
bool elab_owned_glue_struct_field(int i, uint32_t fi, int64_t *desc) {
    const Type *t = elab_owned_glue_type(i);
    if (!t || !ov_cstruct_elem(t)) return false;
    const AdtDef *d = ov_byval_struct(t);
    if (fi >= d->ctors[0]->n_fields) return false;
    const Type *ft = d->ctors[0]->fields[fi].full_type;
    if (ft && ov_struct_closure_field(d, fi) && ov_csum_type_closure(ft)) {
        *desc = -1;
        return true;
    }
    *desc = (ft && ov_is_container(ft)) ? ov_container_desc(ft, 1) : 0;
    return true;
}

/* P7 N: the `owned` bits a discard or a free of a container whose elements
 * are containers passes: bit 4, and the descriptor from bit 24. */
static int64_t ov_elem_desc_bits(int64_t edesc) {
    return edesc ? (16 | (edesc << 24)) : 0;
}

/* P7 N: an element a container owns -- a closure, or (since P7 N) another
 * container.  Pushing one moves it in (R1), a read of one borrows (R2). */
static bool ov_owning_elem_type(const Type *t) {
    return ov_owning_type(t) || (t && ov_is_container(t)) || ov_glued_sum(t) ||
           ov_cstruct_elem(t) || ov_dsum_elem(t);
}

/* P5: the function whose fresh locals and arguments ov_drop_eligible is
 * deciding for, when an open element type may count as owning nothing
 * (ov_open_elem); NULL elsewhere -- a place, a struct field. */
static const Elab *g_ov_open_elab;

/* An element type nothing pinned -- a type variable that is not one the
 * enclosing signature declares: the K and V of a `(map-new)` no use fixed,
 * the T of a `(vec-new)` nothing was pushed to.  Nothing of a type went in,
 * so the container owns nothing; one that did get a value its type does not
 * say (an erased path) is left to leak, as it did, never freed twice: the
 * free takes no element's ownership from an open type. */
static bool ov_open_elem(const Type *t) {
    const Elab *e = g_ov_open_elab;
    if (!e || !t || t->kind != TY_TYVAR || t->as.tyvar_.assoc_of || !t->as.tyvar_.name)
        return false;
    for (uint8_t i = 0; i < e->n_sig_tyvars && i < 32; i++)
        if (e->sig_tyvars[i] && strcmp(e->sig_tyvars[i], t->as.tyvar_.name) == 0)
            return false;
    return true;
}

static bool ov_drop_eligible(const Type *t, OvKind *kind, bool *closures) {
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    OvKind k = ov_container_kind(t, &val, &key);
    *kind = k;
    *closures = false;
    /* P5: an open element type owns nothing (ov_open_elem) */
    bool vopen = ov_open_elem(&val), kopen = ov_open_elem(&key);
    switch (k) {
        case OC_VEC:
            if (vopen) return true;
            if (ov_owning_type(&val)) { *closures = true; return true; }
            /* P7 N: containers it owns, freed with it (ov_elem_desc); P7: a
             * glued sum's boxes, or a struct's containers, through glue. */
            if (ov_is_container(&val) || ov_glue_type(&val)) return ov_elem_desc(t) != 0;
            /* P7: an rc<T> slot holds a count the free releases (bit 1 of
             * vec-free-o's `owned`, tur-vec-elem-rc?), and a read mints the
             * caller's own (own_carry_for_result), so nothing borrows it. */
            return ov_owns_nothing(val, 0) || val.kind == TY_RC || ov_any_word(&val);
        case OC_MUTMAP:
            /* A MutableMap is a Vec's twin: one owner, values stored as
             * words, every way in and out of a closure value checked
             * (mutmap-set! is ^own, mutmap-get borrows, mutmap-take! takes). */
            if (!ov_scalar_kind(key.kind) && !kopen) return false;
            if (vopen) return true;
            if (ov_owning_type(&val)) { *closures = true; return true; }
            if (ov_is_container(&val) || ov_glue_type(&val)) return ov_elem_desc(t) != 0;
            /* P7: a plain by-value struct value rides a box only the map
             * holds -- a read copies out of it -- freed with it and by a
             * discard (bit 1 of the -o twins' `owned`, ov_mm_boxed_vals). */
            return ov_owns_nothing(val, 0) || ov_any_word(&val);
        case OC_MAP:
            if (!ov_hamt_key_ok(key) && !kopen) return false;
            if (vopen) return true;
            /* P7 N: containers as values, counted per entry (hamt.c); P7: a
             * glued sum's box, or a struct of containers', the same way. */
            if (ov_is_container(&val) || ov_glue_type(&val)) return ov_elem_desc(t) != 0;
            /* P7: a plain by-value struct value (a wide one rides a box the
             * HAMT counts by the map's value ops; map-merge retains what it
             * copies), read back as a copy; an rc<T> value, whose entry holds
             * a count the HAMT's rc ops release and whose read mints the
             * caller's own. */
            return ov_owning_type(&val) || ov_owns_nothing(val, 0) || val.kind == TY_RC ||
                   ov_any_word(&val);
        case OC_SET:
            return ov_hamt_key_ok(val) || vopen;
        default:
            return false;
    }
}

/* Point every use of `from` in `x` at `to` (the drop of a local a later
 * binding of the same name shadows is elaborated by name, then retargeted). */
typedef struct { const Binding *from; Binding *to; } OvRetarget;
static bool ov_retarget_visit(const Expr *c, void *ud) {
    OvRetarget *r = (OvRetarget *)ud;
    if (c->kind == EX_VAR && c->as.var.binding == r->from)
        ((Expr *)c)->as.var.binding = r->to;
    cps_visit_children(c, ov_retarget_visit, ud);
    return false;
}

/* `(vec-free-o v (+ (tur-vec-elem-wide? v) (* 2 (tur-vec-elem-rc? v))))` --
 * what `(vec-free v)` expands to, without its alias `let` -- or the free of
 * the other containers. */
/* The container a drop frees, as a form: the local `v` itself, or its field
 * `field` -- `(. v field)` -- for a struct local that owns it.  A fresh form
 * per use. */
static Form *ov_cform(Elab *e, const Binding *v, const char *field, Span span) {
    Arena *a = e->arena;
    if (!field) return form_sym(a, span, v->name);
    Form *items[3] = { form_sym(a, span, intern_cstr(e->st, ".")),
                       form_sym(a, span, v->name),
                       form_sym(a, span, intern_cstr(e->st, field)) };
    return form_list(a, span, items, 3);
}

/* The drop of the container `target` names (a Form, read once per use):
 * what ov_drop_call elaborates, and what a P7 place's `set!` runs on the
 * container it replaced. */
static Form *ov_drop_form(Elab *e, Form *(*target)(Elab *, const void *, Span),
                          const void *ud, OvKind kind, bool closures, int64_t edesc,
                          bool mmbox, Span span) {
    Arena *a = e->arena;
    if (kind == OC_MUTMAP) {
        /* `(mutmap-free-o m 1)`: bit 0 drops each value, a closure; bit 1
         * frees each, a by-value struct's box; bit 4 frees each, a
         * container (P7 N, the descriptor from bit 24). */
        Form *items[3] = { form_sym(a, span, intern_cstr(e->st, "mutmap-free-o")),
                           target(e, ud, span),
                           form_int(a, span, closures ? 1 : mmbox ? 2
                                                     : ov_elem_desc_bits(edesc)) };
        return form_list(a, span, items, 3);
    }
    if (kind == OC_VEC && (edesc & 7) == 5) {
        /* P7: glued elements -- the glue frees each element's box with its
         * payload, so the wide-box bit stays off. */
        Form *items[3] = { form_sym(a, span, intern_cstr(e->st, "vec-free-o")),
                           target(e, ud, span),
                           form_int(a, span, ov_elem_desc_bits(edesc)) };
        return form_list(a, span, items, 3);
    }
    if (kind != OC_VEC) {
        const char *op = kind == OC_MAP ? "map-free" : "set-free";
        Form *items[2] = { form_sym(a, span, intern_cstr(e->st, op)), target(e, ud, span) };
        return form_list(a, span, items, 2);
    }
    Form *wide_items[2] = { form_sym(a, span, intern_cstr(e->st, "tur-vec-elem-wide?")),
                            target(e, ud, span) };
    Form *rc_items[2] = { form_sym(a, span, intern_cstr(e->st, "tur-vec-elem-rc?")),
                          target(e, ud, span) };
    Form *mul_items[3] = { form_sym(a, span, intern_cstr(e->st, "*")),
                           form_int(a, span, 2),
                           form_list(a, span, rc_items, 2) };
    Form *add_items[4] = { form_sym(a, span, intern_cstr(e->st, "+")),
                           form_list(a, span, wide_items, 2),
                           form_list(a, span, mul_items, 3),
                           /* bit 2: each slot is a closure the Vec owns;
                            * bit 4: a container (P7 N) */
                           form_int(a, span, closures ? 4 : ov_elem_desc_bits(edesc)) };
    Form *call_items[3] = { form_sym(a, span, intern_cstr(e->st, "vec-free-o")),
                            target(e, ud, span),
                            form_list(a, span, add_items, 4) };
    return form_list(a, span, call_items, 3);
}

typedef struct { const Binding *v; const char *field; } OvCformUd;
static Form *ov_cform_target(Elab *e, const void *ud, Span span) {
    const OvCformUd *u = (const OvCformUd *)ud;
    return ov_cform(e, u->v, u->field, span);
}

static Expr *ov_drop_call(Elab *e, const Binding *v, const char *field, OvKind kind,
                          bool closures, int64_t edesc, bool mmbox, Span span) {
    OvCformUd ud = { v, field };
    Form *f = ov_drop_form(e, ov_cform_target, &ud, kind, closures, edesc, mmbox, span);
    /* Not the program's explicit free: it must not consume the binding the
     * name finds (a later one of the same let, when it shadows). */
    bool saved = g_ov_building_drop;
    g_ov_building_drop = true;
    Expr *r = elab_form(e, f);
    g_ov_building_drop = saved;
    return r;
}

/* P5: the drop of container field `fi` of the struct local `v`, its
 * elements with it -- what they own by the field's type (closures, a
 * descriptor, MutableMap value boxes), as a container local's drop frees
 * them: R1 moves every element in and R2 borrows every read, by the element
 * type, wherever the container is.  Its discards -- `vec-set!` on the
 * field -- free what they replace (ov_field_elem_patch). */
static Expr *ov_field_drop_call(Elab *e, const Binding *v, const AdtDef *def, uint32_t fi,
                                OvKind kind, Span span) {
    const Type *ft = def->ctors[0]->fields[fi].full_type;
    bool cl = false;
    OvKind k2;
    if (ft) (void)ov_drop_eligible(ft, &k2, &cl);
    return ov_drop_call(e, v, def->ctors[0]->fields[fi].name, kind, cl,
                        ft ? ov_elem_desc(ft) : 0, ft ? ov_mm_boxed_vals(ft) : false, span);
}

/* Wrap `call` as scope-exit drop glue. */
static Expr *ov_drop_defer(Elab *e, Expr *call, Span span) {
    Expr *d = expr_new(e->arena, EX_DEFER, TYPE_NIL, span);
    d->as.defer_.body = call;
    uint32_t n_free = 0;
    Binding **fv = collect_free_vars(call, NULL, 0, NULL, 0, &n_free);
    if (n_free > 0) {
        d->as.defer_.captures = (Binding **)arena_alloc(e->arena, n_free * sizeof(Binding *));
        memcpy(d->as.defer_.captures, fv, n_free * sizeof(Binding *));
        d->as.defer_.n_captures = (uint8_t)n_free;
    }
    free(fv);
    d->as.defer_.is_drop_glue = true;
    d->as.defer_.owned_container_drop = true;
    return d;
}

/* The name `v` is elaborated by: `v` itself, or -- when a later binding of
 * the same let shadows it -- that binding, if it has the same type and is not
 * moved (the drop is then retargeted); NULL when neither works. */
static Binding *ov_drop_name_target(Elab *e, const Binding *v) {
    Binding *named = scope_lookup(e->scope, v->name);
    if (!named || named->is_global) return NULL;
    if (named != v && (named->is_moved || named->own_moved || !type_eq(named->type, v->type)))
        return NULL;
    return named;
}

/* P5: drops for the container fields of a struct local `v` built by a
 * constructor call that hands each one a fresh container, where every
 * mention of `v` in its scope reads the field and lends it. */
/* A unit that declares an effect binds a constructor's call arguments out
 * ahead of it, in order (elab_call.c, saffron_operand_has_call):
 * `(let [__ctlhoist_N (vec-of 1 2)] (Act 1 __ctlhoist_N))`.  The constructor
 * under such a `let`, or `x` itself. */
static const Expr *ov_unhoist_ctor(const Expr *x, const Expr **hoist) {
    const Expr *p = ov_peel(x);
    *hoist = NULL;
    if (!elab_let_is_ctl_hoist(p)) return p;
    const Expr *b = ov_peel(p->as.let_.body);
    if (!b || b->kind != EX_CALL || !b->as.call_.ctor) return p;
    *hoist = p;
    return b;
}
/* A constructor argument, the hoisted value when it is one of `hoist`'s. */
static const Expr *ov_unhoist_arg(const Expr *hoist, const Expr *a) {
    const Expr *p = ov_peel(a);
    if (!hoist || !p || p->kind != EX_VAR) return a;
    for (uint32_t i = 0; i < hoist->as.let_.n; i++)
        if (hoist->as.let_.bindings[i].binding == p->as.var.binding)
            return hoist->as.let_.bindings[i].init;
    return a;
}

/* P5: a value that wraps a struct of containers in a carrier sum's
 * constructor -- `(Ok (add s 1))`, `(Some t)` -- hands that struct on as the
 * value would: the slot of its one by-value struct argument (the hoisted
 * value's, under an effect unit's operand hoist), or NULL. */
static bool ov_csum_arg_cstruct(const Expr *call, uint32_t i);
static Expr **ov_sum_struct_slot(Expr *x) {
    const Expr *hoist;
    Expr *c = (Expr *)ov_unhoist_ctor(x, &hoist);
    if (!c || c->kind != EX_CALL || !c->as.call_.ctor || !ov_csum_def(&c->type)) return NULL;
    Expr **found = NULL;
    for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
        if (!ov_csum_arg_cstruct(c, i)) continue;
        if (found) return NULL;
        found = &c->as.call_.args[i];
    }
    if (!found || !hoist) return found;
    const Expr *p = ov_peel(*found);
    if (!p || p->kind != EX_VAR) return found;
    for (uint32_t j = 0; j < hoist->as.let_.n; j++)
        if (hoist->as.let_.bindings[j].binding == p->as.var.binding)
            return &((Expr *)hoist)->as.let_.bindings[j].init;
    return found;
}

/* P5: does the by-value struct `x` of `def` own every container it holds,
 * nothing else holding them?  A constructor call over fresh containers, or a
 * call of a rebuild (owned_rebuilds) over fresh containers alone or over a
 * by-value source handed such a struct -- a builder chain, `(add (add (make)
 * 1) 2)`. */
static bool ov_struct_whole_fresh(const Expr *x, const AdtDef *def, int depth) {
    if (depth > 16) return false;
    const Expr *hoist;
    const Expr *c = ov_unhoist_ctor(x, &hoist);
    /* Each value a branch yields is one (a `let` body names none of its
     * locals: a variable is never fresh). */
    if (c && c->kind == EX_IF) {
        const Expr *arms[2] = { c->as.if_.then_, c->as.if_.else_or_null };
        if (!arms[1]) return false;
        for (int i = 0; i < 2; i++)
            if (arms[i]->kind != EX_PANIC && arms[i]->kind != EX_PANIC_WITH &&
                !ov_struct_whole_fresh(arms[i], def, depth + 1))
                return false;
        return true;
    }
    if (c && c->kind == EX_DO) {
        uint32_t n = ov_do_value_items(c);
        return n > 0 && ov_struct_whole_fresh(c->as.do_.items[n - 1], def, depth + 1);
    }
    if (c && c->kind == EX_LET && c != hoist) {
        /* (a part of its own struct local, the rest freed there) */
        if (ov_let_yields_part(c, def, depth + 1)) return true;
        /* `(let [... h X] h)`: the value is X. */
        const Expr *lx = ov_let_last_value(c);
        return ov_struct_whole_fresh(lx ? lx : c->as.let_.body, def, depth + 1);
    }
    /* A local that hands its whole struct on to this value. */
    if (c && c->kind == EX_VAR)
        return c->as.var.binding &&
               ((c->as.var.binding->owned_whole_xfer &&
                 ov_byval_struct(&c->as.var.binding->type) == def) ||
                (g_ov_fresh_part_pmask && ov_fresh_part_param(c->as.var.binding)));
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || c->type.kind != TY_ADT ||
        c->type.as.adt_.def != def)
        return false;
    if (c->as.call_.ctor) {
        if (c->as.call_.ctor != def->ctors[0] || c->as.call_.n_args != def->ctors[0]->n_fields)
            return false;
        for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++) {
            OvKind kind;
            if (ov_struct_field_container(def, fi, &kind) &&
                !ov_fresh(ov_unhoist_arg(hoist, c->as.call_.args[fi]), 0))
                return false;
        }
        return true;
    }
    const Binding *fb = c->as.call_.fn_binding;
    /* P7: an element taken out of a container, which owned it all
     * (as ov_struct_deep_fresh has it). */
    if (fb && fb->is_global && ov_take_op_name(ov_fn_name(fb)) && ov_cstruct_elem(&c->type))
        return true;
    /* P7: one built over part parameters alone: its top level is its own. */
    if (fb && fb->is_global && call_dispatch_is_static(c) && !fb->owned_rebuilds &&
        !fb->owned_sum_param_mask && fb->owned_part_param_mask)
        return true;
    /* P5: one built over the containers it was handed, each fresh here. */
    if (fb && fb->is_global && call_dispatch_is_static(c) && !fb->owned_rebuilds &&
        fb->owned_sum_param_mask) {
        for (uint32_t i = 0; i < 32; i++) {
            if (!(fb->owned_sum_param_mask & (1u << i))) continue;
            if (i >= c->as.call_.n_args || !ov_fresh(c->as.call_.args[i], 0)) return false;
        }
        return true;
    }
    if (!fb || !fb->is_global || !call_dispatch_is_static(c) || !fb->owned_rebuilds)
        return false;
    if (fb->owned_rebuild_param == 0) return true;
    uint32_t k = fb->owned_rebuild_param - 1;
    if (k >= c->as.call_.n_args) return false;
    const Expr *a = c->as.call_.args[k];
    /* A by-value source (a `&T` one, `(& s)`, is some other owner's). */
    if (!a || a->type.kind != TY_ADT) return false;
    return ov_struct_whole_fresh(a, def, depth + 1);
}

static const AdtDef *ov_field_boxed(const AdtDef *def, uint32_t fi);
static bool ov_struct_deep_fresh(const Expr *x, const AdtDef *def, int depth);
/* P7: the call `c` of `fb`, built over part parameters: each such argument
 * a part whose containers are fresh, its own parts' too, and each container
 * argument it builds over fresh. */
static bool ov_part_args_fresh(const Expr *c, const Binding *fb, int depth) {
    for (uint32_t i = 0; i < 32; i++) {
        if (!((fb->owned_part_param_mask | fb->owned_sum_param_mask) & (1u << i))) continue;
        if (i >= c->as.call_.n_args) return false;
        const Expr *a = c->as.call_.args[i];
        if (fb->owned_sum_param_mask & (1u << i)) {
            if (!ov_fresh(a, 0)) return false;
            continue;
        }
        const AdtDef *pd = a ? ov_byval_struct(&a->type) : NULL;
        if (!pd || !ov_struct_whole_fresh(a, pd, depth + 1) ||
            (ov_def_has_nested_container(pd) && !ov_struct_deep_fresh(a, pd, depth + 1)))
            return false;
    }
    return true;
}

/* P5: is every container in a nested inline part of the struct `x` yields
 * fresh -- built in it, `(Outer (Inner (vec-of 1)) ...)`, or by a function
 * that builds them so (owned_struct_deep) over fresh arguments?  The top
 * level is ov_struct_whole_fresh's. */
static bool ov_struct_deep_fresh(const Expr *x, const AdtDef *def, int depth) {
    if (depth > 16 || !def) return false;
    const Expr *hoist;
    const Expr *c = ov_unhoist_ctor(x, &hoist);
    if (c && c->kind == EX_IF) {
        const Expr *arms[2] = { c->as.if_.then_, c->as.if_.else_or_null };
        if (!arms[1]) return false;
        for (int i = 0; i < 2; i++)
            if (arms[i]->kind != EX_PANIC && arms[i]->kind != EX_PANIC_WITH &&
                !ov_struct_deep_fresh(arms[i], def, depth + 1))
                return false;
        return true;
    }
    if (c && c->kind == EX_DO) {
        uint32_t n = ov_do_value_items(c);
        return n > 0 && ov_struct_deep_fresh(c->as.do_.items[n - 1], def, depth + 1);
    }
    if (c && c->kind == EX_LET && c != hoist) {
        if (ov_let_yields_part(c, def, depth + 1)) return true;
        /* (the last binding's value, or the local itself handing it on) */
        const Expr *lx = ov_let_last_value(c);
        return (lx && ov_struct_deep_fresh(lx, def, depth + 1)) ||
               ov_struct_deep_fresh(c->as.let_.body, def, depth + 1);
    }
    /* A local that hands its parts on to this value as well. */
    if (c && c->kind == EX_VAR)
        return c->as.var.binding &&
               ((c->as.var.binding->owned_whole_xfer && c->as.var.binding->owned_xfer_deep &&
                 ov_byval_struct(&c->as.var.binding->type) == def) ||
                (g_ov_fresh_part_pmask && ov_fresh_part_param(c->as.var.binding)));
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || c->type.kind != TY_ADT ||
        c->type.as.adt_.def != def)
        return false;
    if (c->as.call_.ctor) {
        if (c->as.call_.ctor != def->ctors[0] || c->as.call_.n_args != def->ctors[0]->n_fields)
            return false;
        for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++) {
            const AdtDef *pd = ov_field_part(def, fi, 1);
            if (!pd || ov_field_boxed(def, fi)) continue;
            /* An inline part: its own containers fresh, and its parts'. */
            const Expr *a = ov_unhoist_arg(hoist, c->as.call_.args[fi]);
            if (!ov_struct_whole_fresh(a, pd, depth + 1)) return false;
            if (ov_def_has_nested_container(pd) && !ov_struct_deep_fresh(a, pd, depth + 1))
                return false;
        }
        return true;
    }
    const Binding *fb = c->as.call_.fn_binding;
    /* P7: an element taken out of a container, which owned it all. */
    if (fb && fb->is_global && ov_take_op_name(ov_fn_name(fb)) && ov_cstruct_elem(&c->type))
        return true;
    /* P7: one built over part parameters, deep where those arguments own
     * their parts (and its container parameters' are fresh). */
    if (fb && fb->is_global && call_dispatch_is_static(c) && !fb->owned_struct_deep &&
        fb->owned_part_param_mask)
        return ov_part_args_fresh(c, fb, depth);
    if (!fb || !fb->is_global || !call_dispatch_is_static(c) || !fb->owned_struct_deep)
        return false;
    if (fb->owned_rebuilds) {
        if (fb->owned_rebuild_param == 0) return true;
        /* (P5) One over a source: deep where the source is, `(add o 1)` of
         * a local `o` that hands its parts on to it. */
        uint32_t k = fb->owned_rebuild_param - 1u;
        const Expr *a = k < c->as.call_.n_args ? c->as.call_.args[k] : NULL;
        return a && a->type.kind == TY_ADT && ov_struct_whole_fresh(a, def, depth + 1) &&
               ov_struct_deep_fresh(a, def, depth + 1);
    }
    if (!fb->owned_sum_param_mask) return false;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(fb->owned_sum_param_mask & (1u << i))) continue;
        if (i >= c->as.call_.n_args || !ov_fresh(c->as.call_.args[i], 0)) return false;
    }
    return true;
}

/* P5: the places the value `x` hands the whole struct of the local `a` on
 * from -- `a` itself, the by-value source of a rebuild chain, `(add (add a
 * 1) 2)`, or each branch of an `if` -- appended to `nodes` as the walk meets
 * them; false when `x` is no such value. */
static bool ov_rebuild_src_nodes(const Expr *x, const Binding *a, const AdtDef *def,
                                 const Expr **nodes, uint32_t *n, int depth) {
    const Expr *p = ov_peel(x);
    if (!p || depth > 16) return false;
    if (p->kind == EX_VAR) {
        if (p->as.var.binding != a || *n >= 8) return false;
        nodes[(*n)++] = x;
        return true;
    }
    if (p->kind == EX_IF) {
        const Expr *arms[2] = { p->as.if_.then_, p->as.if_.else_or_null };
        if (!arms[1]) return false;
        bool any = false;
        for (int i = 0; i < 2; i++) {
            if (arms[i]->kind == EX_PANIC || arms[i]->kind == EX_PANIC_WITH) continue;
            if (!ov_rebuild_src_nodes(arms[i], a, def, nodes, n, depth + 1)) return false;
            any = true;
        }
        return any;
    }
    const Expr *hoist;
    const Expr *c = ov_unhoist_ctor(x, &hoist);
    if (!c || c->kind != EX_CALL || c->as.call_.ctor || c->as.call_.fn_expr ||
        c->type.kind != TY_ADT || c->type.as.adt_.def != def)
        return false;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global || !call_dispatch_is_static(c) || !fb->owned_rebuilds ||
        fb->owned_rebuild_param == 0 || fb->owned_rebuild_param > c->as.call_.n_args)
        return false;
    const Expr *arg = c->as.call_.args[fb->owned_rebuild_param - 1u];
    const Expr *pa = ov_peel(arg);
    if (!pa || pa->type.kind != TY_ADT) return false;
    return ov_rebuild_src_nodes(arg, a, def, nodes, n, depth + 1);
}

/* The value of a `let` body: its last value item, through `do`s. */
static const Expr *ov_let_value(const Expr *x) {
    x = ov_peel(x);
    for (int d = 0; x && x->kind == EX_DO && d < 16; d++) {
        uint32_t n = ov_do_value_items(x);
        x = n ? ov_peel(x->as.do_.items[n - 1]) : NULL;
    }
    return x;
}

/* P5: does every use of the struct local `v` in the scope but the nodes
 * `ex` lend each container of its nested inline parts (the path walk
 * ov_struct_nested_drops runs)? */
typedef struct OvLeaf OvLeaf;
static uint32_t ov_struct_leaves(const AdtDef *def, OvLeaf *out);
static bool ov_nested_leaves_lent(const Binding *v, const AdtDef *def, const Expr *const *ex,
                                  uint32_t nex, const Expr *const *later, uint32_t nl,
                                  const Expr *body);

/* P5: a struct local built fresh (ov_struct_whole_fresh) that hands its
 * whole struct on to exactly one rebuild chain -- a later binding's init or
 * the `let`'s value, `(let [s (make) s (add s 1)] ...)` -- and only lends its
 * containers anywhere else: that value owns them all (owned_whole_xfer), so
 * a struct local bound to it drops them, or a function returning it is a
 * fresh rebuild.  The local itself drops none: handing it on is a keep its
 * own field walks refuse. */
/* The later binding it hands them to, in *succ (NULL: the `let`'s value),
 * when it does. */
/* `over_locals`: built over fresh locals of its own `let` instead
 * (ov_struct_fresh_over_locals). */
static void ov_struct_whole_xfer(Binding *v, const Expr *init, const Expr *const *later,
                                 uint32_t nl, const Expr *body, Binding **succ,
                                 bool *to_value, bool over_locals) {
    if (succ) *succ = NULL;
    if (to_value) *to_value = false;
    const AdtDef *def = ov_byval_struct(&v->type);
    if (!def || v->is_mut || v->owned_whole_xfer) return;
    /* (One nesting parts of containers hands those on too, built fresh.) */
    bool nested = ov_def_has_nested_container(def);
    if (!nested && !ov_cstruct_elem(&v->type)) return;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++)
        if (ov_struct_closure_field(def, fi)) return;
    if (!over_locals && !ov_struct_whole_fresh(init, def, 0)) return;
    if (nested) {
        /* (over locals: its arguments are its own, so a builder that makes
         * each part fresh over fresh ones made these) */
        const Expr *hh;
        const Expr *ic = ov_unhoist_ctor(init, &hh);
        bool deep = over_locals
                        ? ic && ic->kind == EX_CALL && ic->as.call_.fn_binding &&
                              ic->as.call_.fn_binding->owned_struct_deep
                        : ov_struct_deep_fresh(init, def, 0);
        if (!deep) return;
    }
    const Expr *nodes[8];
    uint32_t nn = 0;
    bool found = false;
    Binding *to = NULL;
    for (uint32_t j = 0; j <= nl; j++) {
        const Expr *y = j < nl ? later[j] : ov_let_value(body);
        /* (handed to the value inside a sum: `(Ok (add s 1))`) */
        if (j == nl && y) {
            Expr **ss = ov_sum_struct_slot((Expr *)y);
            if (ss && ov_byval_struct(&(*ss)->type) == def) y = *ss;
        }
        uint32_t n0 = nn;
        if (!y || !ov_rebuild_src_nodes(y, v, def, nodes, &nn, 0)) {
            nn = n0;
            continue;
        }
        if (found) return;
        found = true;
        if (j < nl && g_ov_later_lb && j < g_ov_later_n && g_ov_later_lb[j].init == later[j])
            to = g_ov_later_lb[j].binding;
        if (j == nl && to_value) *to_value = true;
    }
    if (!found) return;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++) {
        OvKind kind;
        if (!ov_struct_field_container(def, fi, &kind)) continue;
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.sv = v;
        w.sfield = fi;
        for (uint32_t q = 0; q < nn; q++) w.exempt[w.n_exempt++] = nodes[q];
        bool freed = false;
        if (!ov_scope_walk(&w, later, nl, body, false, &freed) || freed) return;
    }
    if (nested && !ov_nested_leaves_lent(v, def, nodes, nn, later, nl, body)) return;
    v->owned_whole_xfer = true;
    v->owned_xfer_deep = nested;
    if (succ && to && to->name && !to->is_mut && ov_byval_struct(&to->type) == def) *succ = to;
}

/* P5: the containers of `v` its successor `b` (ov_struct_whole_xfer) does
 * not hold -- a rebuild that replaced a field, `(World (. w ents) (map-assoc
 * (. w names) k x))`, lent the old one and kept it nowhere -- freed at scope
 * exit, as a struct place's `set!` frees what the new value lets go of: a
 * word compare (`tur-owned-same?`) against every container of `b`. */
static uint32_t ov_leftover_leaf_drops(Elab *e, Binding *v, Binding *b, const AdtDef *def,
                                       Expr **out, uint32_t room, Span sp, bool deferred);
static uint32_t ov_leftover_drops(Elab *e, Binding *v, Binding *b, Expr **out,
                                  uint32_t room, Span sp, bool deferred) {
    const AdtDef *def = ov_byval_struct(&v->type);
    if (!def || room == 0) return 0;
    /* (One nesting a part of containers: by leaf -- a rebuild may move a
     * container between a part and the top, `(Outer (Inner (. o tag)) (. (.
     * o inn) ys))`.) */
    if (ov_def_has_nested_container(def))
        return ov_leftover_leaf_drops(e, v, b, def, out, room, sp, deferred);
    Arena *a = e->arena;
    const CtorDef *cd = def->ctors[0];
    Binding *to = binding_new(e, intern_cstr(e->st, "__ov_xfer_old"), v->type, false, false, sp);
    Binding *tn = binding_new(e, intern_cstr(e->st, "__ov_xfer_new"), b->type, false, false, sp);
    Scope tmp;
    scope_init(&tmp, e->scope);
    scope_add(&tmp, to);
    scope_add(&tmp, tn);
    Scope *saved = e->scope;
    e->scope = &tmp;
    uint32_t n = 0;
    for (uint32_t fi = 0; fi < cd->n_fields && n < room; fi++) {
        OvKind k;
        if (!ov_struct_field_container(def, fi, &k)) continue;
        Form **cmps = (Form **)arena_alloc(a, (cd->n_fields + 1) * sizeof(Form *));
        uint32_t nc = 0;
        cmps[nc++] = form_sym(a, sp, intern_cstr(e->st, "or"));
        for (uint32_t fj = 0; fj < cd->n_fields; fj++) {
            OvKind k2;
            if (!ov_struct_field_container(def, fj, &k2)) continue;
            Form *same_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-same?")),
                                ov_cform(e, to, cd->fields[fi].name, sp),
                                ov_cform(e, tn, cd->fields[fj].name, sp) };
            cmps[nc++] = form_list(a, sp, same_i, 3);
        }
        Form *shared = nc == 2 ? cmps[1] : form_list(a, sp, cmps, nc);
        Form *not_i[2] = { form_sym(a, sp, intern_cstr(e->st, "not")), shared };
        const Type *ft = cd->fields[fi].full_type;
        bool cl = false;
        OvKind k3;
        (void)ov_drop_eligible(ft, &k3, &cl);
        OvCformUd ud = { to, cd->fields[fi].name };
        Form *when_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                            form_list(a, sp, not_i, 2),
                            ov_drop_form(e, ov_cform_target, &ud, k, cl, ov_elem_desc(ft),
                                         ov_mm_boxed_vals(ft), sp) };
        bool sb = g_ov_building_drop;
        g_ov_building_drop = true;
        Expr *x = elab_form(e, form_list(a, sp, when_i, 3));
        g_ov_building_drop = sb;
        if (!x) continue;
        OvRetarget r1 = { to, v };
        ov_retarget_visit(x, &r1);
        OvRetarget r2 = { tn, b };
        ov_retarget_visit(x, &r2);
        out[n++] = deferred ? ov_drop_defer(e, x, sp) : x;
    }
    e->scope = saved;
    scope_free(&tmp);
    return n;
}
static uint32_t ov_xfer_leftover_drops(Elab *e, Binding *v, Binding *b, Expr **out,
                                       uint32_t room, Span sp) {
    return ov_leftover_drops(e, v, b, out, room, sp, true);
}

/* P5: the call under a `let` of elab_owned_hoist_fresh_args (its `__ov_arg_N`
 * bindings, then the call and its drops), or NULL. */
static const Expr *ov_arg_hoist_call(const Expr *x) {
    if (!x || x->kind != EX_LET || x->as.let_.n == 0) return NULL;
    for (uint32_t i = 0; i < x->as.let_.n; i++) {
        const Binding *b = x->as.let_.bindings[i].binding;
        if (!b || !b->name || strncmp(b->name->name, "__ov_arg_", 9) != 0) return NULL;
    }
    const Expr *d = ov_peel(x->as.let_.body);
    if (!d || d->kind != EX_DO || d->as.do_.n == 0) return NULL;
    const Expr *c = ov_peel(d->as.do_.items[0]);
    return c && c->kind == EX_CALL ? c : NULL;
}

/* P5: is `a` a full constructor call of a by-value struct (under an effect
 * unit's operand hoist too) none of whose parts keeps the handle, though one
 * may BE it -- or, in field mode, the walk's whole struct (*found) --
 * directly or inside such a call nested in it?  Handed straight to a
 * parameter the callee only lends, the struct is a temporary the call lends,
 * and the handle with it. */
static bool ov_ctor_lends(OvWalk *w, const Expr *a, bool *found, int depth) {
    const AdtDef *def = a ? ov_byval_struct(&a->type) : NULL;
    const Expr *hoist;
    const Expr *c = ov_unhoist_ctor(a, &hoist);
    if (!def || depth > 4 || !c || c->kind != EX_CALL || c->as.call_.ctor != def->ctors[0] ||
        c->as.call_.n_args != def->ctors[0]->n_fields)
        return false;
    uint32_t nh = 0;
    for (uint32_t fi = 0; fi < c->as.call_.n_args; fi++) {
        const Expr *arg = c->as.call_.args[fi];
        const Expr *ua = ov_unhoist_arg(hoist, arg);
        if (ua != arg) nh++;
        const Expr *pa = ov_peel(ua);
        if (!pa) continue;
        if (ov_is_container(&pa->type) && ov_is_v_var(w, pa)) { *found = true; continue; }
        if (pa->kind == EX_VAR && ov_is_sv_var(w, pa)) { *found = true; continue; }
        if (!w->spath_n && pa->kind == EX_GET_FIELD &&
            ov_is_sv_var(w, pa->as.get_field_.struct_expr) &&
            pa->as.get_field_.field_idx == w->sfield) {
            *found = true;
            continue;
        }
        if (ov_byval_struct(&pa->type) && ov_mentions(w, pa)) {
            if (!ov_ctor_lends(w, pa, found, depth + 1)) return false;
            continue;
        }
        if (!ov_ok(w, ua, false)) return false;
    }
    return !hoist || nh == hoist->as.let_.n;
}

static uint32_t ov_struct_nested_drops(Elab *e, Binding *v, const Expr *c, const Expr *hoist,
                                       const Expr *const *later, uint32_t nl,
                                       Expr **bodyp, Expr **out, uint32_t room,
                                       Span span, bool whole, bool *handed);
static bool ov_sv_cond_handoff(Elab *e, Binding *v, const AdtDef *def, uint32_t fi,
                               const OvLeaf *l, OvKind kind, const Expr *const *later,
                               uint32_t nl, Expr **bodyp, Span span);
static bool ov_struct_has_nested_container(const Type *t);

static void ov_field_elem_patch(Elab *e, const Binding *sv, const AdtDef *def, uint32_t fi,
                                const Expr *const *later, uint32_t nl, const Expr *body);

/* P5: a call of a function that builds its struct over the containers it
 * was handed (owned_sum_param_mask), each argument there fresh or one the
 * map names the field of (owned_struct_param_fields) -- a local the struct
 * holds, `(let [v (vec-of 1) h (wrap v)] ...)` (ov_holder_fields): every
 * other container field of the struct is fresh, its own.  *held gets the
 * named fields' bits. */
static bool ov_masked_call_partial(const Expr *c, const Expr *hoist, const AdtDef *def,
                                   uint64_t *held) {
    *held = 0;
    if (!c || c->kind != EX_CALL || c->as.call_.ctor || c->as.call_.fn_expr ||
        c->type.kind != TY_ADT || c->type.as.adt_.def != def)
        return false;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global || !call_dispatch_is_static(c) || fb->owned_rebuilds ||
        !fb->owned_sum_param_mask)
        return false;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(fb->owned_sum_param_mask & (1u << i))) continue;
        if (i >= c->as.call_.n_args) return false;
        if (ov_fresh(ov_unhoist_arg(hoist, c->as.call_.args[i]), 0)) continue;
        uint32_t b = i < 8 ? (uint32_t)((fb->owned_struct_param_fields >> (8 * i)) & 0xffu) : 0;
        /* (A nested part's container held: no field of its own.) */
        if (b > OV_SLOT_LEAF) continue;
        if (b == 0 || b - 1 >= def->ctors[0]->n_fields) return false;
        *held |= 1ull << (b - 1);
    }
    return true;
}

static uint32_t ov_struct_field_drops(Elab *e, Binding *v, const Expr *init,
                                      const Expr *const *later, uint32_t nl,
                                      Expr **bodyp, Expr **out, uint32_t room,
                                      Span span, bool *handed) {
    const AdtDef *def = ov_byval_struct(&v->type);
    const Expr *hoist;
    const Expr *c = ov_unhoist_ctor(init, &hoist);
    if (!def || !c) return 0;
    /* P7: a struct of containers taken out of a container (vec-pop!, ...), or
     * returned by a function that builds it over fresh ones (in each branch
     * of an `if`, P5), owns every container it holds. */
    bool whole = false;
    /* (One nesting a part of containers is no element struct, but a fresh
     * one owns its containers all the same -- its parts' too when the value
     * made them, ov_struct_deep_fresh.) */
    bool cse = ov_cstruct_elem(&v->type);
    if (cse || ov_def_has_nested_container(def)) {
        if (c->kind != EX_CALL) {
            whole = ov_struct_whole_fresh(c, def, 0);
        } else if (!c->as.call_.fn_expr && !c->as.call_.ctor) {
            const Binding *fb = c->as.call_.fn_binding;
            whole = fb && fb->is_global &&
                    ((cse && ov_take_op_name(ov_fn_name(fb))) ||
                     ov_struct_whole_fresh(c, def, 0));
        }
    }
    /* ...or one built over a local it holds: the rest is its own. */
    uint64_t held = 0;
    bool partial = !whole && ov_masked_call_partial(c, hoist, def, &held);
    if (!whole && !partial &&
        (c->kind != EX_CALL || c->as.call_.ctor != def->ctors[0] ||
         c->as.call_.n_args != def->ctors[0]->n_fields))
        return 0;
    uint32_t n = 0;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields && n < room; fi++) {
        OvKind kind;
        if (!ov_struct_field_container(def, fi, &kind)) continue;
        if (partial ? fi < 64 && (held & (1ull << fi))
                    : !whole && !ov_fresh(ov_unhoist_arg(hoist, c->as.call_.args[fi]), 0))
            continue;
        bool freed = false;
        OvTentSet tent;
        tent.n = 0;
        g_ov_tent = &tent;
        bool fok = ov_scope_ok_field(v, fi, later, nl, *bodyp, &freed);
        g_ov_tent = NULL;
        /* P5: the value hands it on some leaves only, `(if c (.tag o) ...)`:
         * dropped on the others (ov_sv_cond_handoff). */
        if (!fok && ov_sv_cond_handoff(e, v, def, fi, NULL, kind, later, nl, bodyp, span))
            *handed = true;
        if (!fok || (freed && tent.n)) continue;
        /* The field's discards free what they replace, as a container
         * local's do (ov_elem_patch). */
        ov_field_elem_patch(e, v, def, fi, later, nl, *bodyp);
        if (freed) continue;
        Binding *named = ov_drop_name_target(e, v);
        if (!named) continue;
        /* The field's elements are dropped with it (ov_field_drop_call).
         * The struct may be moved (handed whole to a parameter the callee
         * only lends, which the walk accepted): the drop's read of its field
         * is the scope's own, not a use after the move. */
        bool was_moved = named->is_moved;
        Span moved_at = named->moved_at;
        named->is_moved = false;
        Expr *call = ov_field_drop_call(e, v, def, fi, kind, span);
        named->is_moved = was_moved;
        named->moved_at = moved_at;
        if (!call) continue;
        if (named != v) {
            OvRetarget r = { named, v };
            ov_retarget_visit(call, &r);
        }
        out[n] = ov_drop_defer(e, call, span);
        ov_tent_register(e, out[n], &tent);
        n++;
    }
    /* ...and those of its nested inline parts: the constructor tree's fresh
     * ones, or all of them when the value made each part fresh too. */
    if (n < room && !partial && (!whole || ov_struct_deep_fresh(c, def, 0)))
        n += ov_struct_nested_drops(e, v, c, hoist, later, nl, bodyp, out + n, room - n, span,
                                    whole, handed);
    return n;
}

/* P2's element drop at the operations that discard an element of a local
 * Vec the scope walk proved owns its closures: `vec-set!` (the element it
 * overwrites), `vec-drop-last!` (the one it removes) and an explicit
 * `vec-free` (all of them).  Their macros pass vec-set-o!, vec-drop-last-o!
 * and vec-free-o an `owned` word computed from the element type, which is 0
 * for a closure; it becomes 4 (bit 2: each discarded slot is a closure the
 * Vec owns).  The calls are found on the local itself or on a `let` alias
 * of it (the macros bind the Vec to one), in the scope and in the lambdas
 * the walk let stay in it.  R2 already refuses a read used after any of
 * them, so nothing else holds what they drop. */
typedef struct {
    Elab *e; Arena *arena; const Binding *al[32]; uint32_t n;
    /* The `owned` word the Vec helpers and the MutableMap twins get: 4 and 1
     * for closures; bit 4 and the descriptor for containers (P7 N). */
    int64_t vec_owned, mm_owned;
    /* Field mode: field `sfield` of the struct local `sv` is the container
     * (`(vec-set! (. s xs) ...)`), when `sv` is set. */
    const Binding *sv; uint32_t sfield;
    /* Parameter mode: the container is a parameter's (its caller's, lent),
     * so an explicit free of it is not this function's to patch. */
    bool param;
} OvElemPatch;

/* Point the call `x` at the `-o` twin `to` of its callee, which takes one
 * more argument, the `owned` word.  The stdlib's helpers are inline C over
 * erased words, so the twin is the same C call with one more argument. */
static bool ov_retarget_owned(Elab *e, Expr *x, const char *to, int64_t owned) {
    /* The interpreter has natives for the plain operations, not the twins,
     * and frees nothing itself. */
    if (!e || !x || x->kind != EX_CALL || g_interpret_mode) return false;
    Binding *nb = scope_lookup(e->scope, intern_cstr(e->st, to));
    if (!nb || !nb->is_global || !nb->body_is_inline_c) return false;
    uint32_t n = x->as.call_.n_args;
    Expr **na = (Expr **)arena_alloc(e->arena, (n + 1) * sizeof(Expr *));
    for (uint32_t i = 0; i < n; i++) na[i] = x->as.call_.args[i];
    Expr *lit = expr_new(e->arena, EX_INT_LIT, TYPE_INT, x->span);
    lit->as.i = owned;
    na[n] = lit;
    x->as.call_.args = na;
    x->as.call_.n_args = n + 1;
    x->as.call_.fn_binding = nb;
    return true;
}
static bool ov_elem_patch_is(const OvElemPatch *p, const Expr *a) {
    a = ov_peel(a);
    if (a && p->sv && a->kind == EX_GET_FIELD && a->as.get_field_.field_idx == p->sfield) {
        const Expr *se = ov_peel(a->as.get_field_.struct_expr);
        return se && se->kind == EX_VAR && se->as.var.binding == p->sv;
    }
    if (!a || a->kind != EX_VAR) return false;
    for (uint32_t i = 0; i < p->n; i++)
        if (a->as.var.binding == p->al[i]) return true;
    return false;
}
static void ov_elem_patch(OvElemPatch *p, Expr *x);
static bool ov_elem_patch_visit(const Expr *c, void *ud) {
    ov_elem_patch((OvElemPatch *)ud, (Expr *)c);
    return false;
}
static void ov_elem_patch(OvElemPatch *p, Expr *x) {
    if (!x) return;
    if (x->kind == EX_LET) {
        for (uint32_t i = 0; i < x->as.let_.n; i++) {
            const Binding *lb = x->as.let_.bindings[i].binding;
            if (lb && p->n < 32 && ov_elem_patch_is(p, x->as.let_.bindings[i].init))
                p->al[p->n++] = lb;
        }
    }
    if (x->kind == EX_CALL && !x->as.call_.fn_expr && x->as.call_.fn_binding &&
        x->as.call_.fn_binding->is_global && x->as.call_.n_args >= 2 &&
        ov_elem_patch_is(p, x->as.call_.args[0])) {
        const char *nm = ov_fn_name(x->as.call_.fn_binding);
        bool set = nm && strcmp(nm, "vec-set-o!") == 0 && x->as.call_.n_args == 4;
        bool two = nm && x->as.call_.n_args == 2 &&
                   (strcmp(nm, "vec-drop-last-o!") == 0 ||
                    (!p->param && strcmp(nm, "vec-free-o") == 0));
        /* A MutableMap's: `mutmap-set!` over a key, `mutmap-delete!`, and an
         * explicit `mutmap-free`, retargeted to the twins that take an
         * `owned` word (bit 0 drops the value they discard). */
        if (nm && strcmp(nm, "mutmap-set!") == 0 && x->as.call_.n_args == 4)
            (void)ov_retarget_owned(p->e, x, "mutmap-set-o!", p->mm_owned);
        else if (nm && strcmp(nm, "mutmap-delete!") == 0 && x->as.call_.n_args == 3)
            (void)ov_retarget_owned(p->e, x, "mutmap-delete-o!", p->mm_owned);
        else if (!p->param && nm && strcmp(nm, "mutmap-free") == 0 && x->as.call_.n_args == 1)
            (void)ov_retarget_owned(p->e, x, "mutmap-free-o", p->mm_owned);
        if (set || two) {
            Expr *last = x->as.call_.args[x->as.call_.n_args - 1];
            Expr *lit = expr_new(p->arena, EX_INT_LIT, TYPE_INT,
                                 last ? last->span : x->span);
            lit->as.i = p->vec_owned;
            x->as.call_.args[x->as.call_.n_args - 1] = lit;
        }
    }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure && x->as.closure_.closure->fn)
        ov_elem_patch(p, x->as.closure_.closure->fn->body);
    if (x->kind == EX_FN && x->as.fn_.fn)
        ov_elem_patch(p, x->as.fn_.fn->body);
    cps_visit_children(x, ov_elem_patch_visit, p);
}

/* P2's discards on container field `fi` of the struct local `sv`, which the
 * field walk proved the struct owns in its scope. */
static void ov_field_elem_patch(Elab *e, const Binding *sv, const AdtDef *def, uint32_t fi,
                                const Expr *const *later, uint32_t nl, const Expr *body) {
    const Type *ft = def->ctors[0]->fields[fi].full_type;
    OvKind kind;
    bool closures = false;
    if (!ft || !ov_drop_eligible(ft, &kind, &closures)) return;
    int64_t edesc = ov_elem_desc(ft);
    bool mmbox = ov_mm_boxed_vals(ft);
    if (!(closures || edesc || mmbox) || (kind != OC_VEC && kind != OC_MUTMAP)) return;
    OvElemPatch ep;
    memset(&ep, 0, sizeof ep);
    ep.e = e;
    ep.arena = e->arena;
    ep.vec_owned = closures ? 4 : ov_elem_desc_bits(edesc);
    ep.mm_owned = closures ? 1 : mmbox ? 2 : ov_elem_desc_bits(edesc);
    ep.sv = sv;
    ep.sfield = fi;
    for (uint32_t j = 0; j < nl; j++) ov_elem_patch(&ep, (Expr *)later[j]);
    ov_elem_patch(&ep, (Expr *)body);
}

/* P5: the closure fields of a struct local the base language counts as moved
 * because it was handed whole to functions that only lend it (the field walk
 * accepts nothing else).  The base compiler's binder drop of a struct's
 * closures (Binding.drops_fn_fields) skips a moved struct, and the callee
 * frees nothing it was lent, so they leaked; the binder frees them after all,
 * when its init gave them to it (fnfield_owner, the base compiler's own
 * test) and no field is moved out. */
static void ov_struct_moved_fnfields(Binding *v, const Expr *const *later, uint32_t nl,
                                     const Expr *body) {
    const AdtDef *def = ov_byval_struct(&v->type);
    if (!def || !v->fnfield_owner || v->drops_fn_fields || v->owned_by_capture ||
        !elab_type_owns_boxed_fnfield(v->type))
        return;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++) {
        if (!ov_struct_closure_field(def, fi)) continue;
        if (is_field_consumed(body, v, fi)) return;
        for (uint32_t j = 0; j < nl; j++)
            if (later[j] && is_field_consumed(later[j], v, fi)) return;
        bool freed = false;
        if (!ov_scope_ok_field(v, fi, later, nl, body, &freed) || freed) return;
    }
    v->drops_fn_fields = true;
}

/* P7: a struct global handed whole, by value, to parameter `i` of `fb` that
 * the callee only lends (owned_struct_lend_mask, inferred for a by-value
 * struct parameter as for a `&T` one): the call lends the global, as
 * `(f (& g))` does, rather than moving it.  The global is a struct a place
 * may have -- reassigned (a place, whose count covers the call) or never. */
/* P7: does a parameter of the registered ADT `def` (an imported module's, by
 * name) carry facts its forward decl cannot -- whether the callee lends it?
 * A struct or sum that reaches a container, or a struct whose closures the
 * flag owns.  fwd_gen_order elaborates such a callee before its callers. */
bool elab_owned_def_needs_order(const AdtDef *def) {
    if (!g_opt_owned_containers || !def) return false;
    Type t = type_from_kind(TY_ADT);
    t.as.adt_.def = (AdtDef *)def;
    return ov_struct_has_container(&t) || ov_type_reaches_container(&t) ||
           elab_type_owns_boxed_fnfield(t);
}

bool elab_owned_global_struct_lent(const Binding *fb, uint32_t i, const Expr *arg) {
    if (!g_opt_owned_containers || !fb || !arg || i >= 32) return false;
    const Expr *a = ov_peel(arg);
    if (!a || a->kind != EX_VAR || !a->as.var.binding) return false;
    const Binding *g = a->as.var.binding;
    if (!g->is_global || g->type.kind != TY_ADT || !ov_struct_place_type(&g->type))
        return false;
    if (g->is_mut && g->owned_place_kind != OV_STRUCT_PLACE) return false;
    if (!fb->is_global || fb->body_is_inline_c || !fb->nonretain_inferred) return false;
    if ((fb->owned_struct_lend_mask & (1u << i)) != 0) return true;
    /* `(set! g (step g))`: the struct place handed by value to the parameter
     * a rebuild hands its containers back from, inside that place's own
     * `set!` (R1 and the place walk check that the call is the value) --
     * lent, as `(& g)` is there. */
    return g->is_mut && g == g_ov_place_set_target && fb->owned_rebuilds &&
           fb->owned_rebuild_param == i + 1;
}

/* P5: the call at *slot rebuilds a struct over its source argument
 * (owned_rebuild_param), and that source is not kept: `v`, a struct local
 * handed on whole to the `let`'s value (ov_struct_whole_xfer), or a fresh
 * struct built right there -- `(spawn (spawn (world-new) 1) 2)`.  What the
 * result does not hold of the source was replaced (a persistent Map's old
 * version) and nothing else frees it.  So the call becomes
 *   (let [__ov_xfer_t SRC  __ov_xfer_res CALL[__ov_xfer_t]]
 *     __ov_xfer_res <drops>)
 * with the leftover drops of the source against the result
 * (ov_xfer_leftover_drops), an inner rebuild source rewritten first. */
/* (Not a call that may be a backedge -- a `^tailcall`, or one to the
 * function being defined: the drops after it would take it out of tail
 * position, as ov_scope_has_tail_use keeps a scope drop from doing.) */
static const Binding *g_ov_self_fn;
static bool ov_rebuild_leftovers(Elab *e, Expr **slot, Binding *v, int depth, Span sp) {
    Expr *x = slot ? *slot : NULL;
    if (!x || depth > 8 || x->kind != EX_CALL || x->as.call_.ctor || x->as.call_.fn_expr ||
        x->as.call_.wants_tailcall)
        return false;
    const AdtDef *def = ov_byval_struct(&x->type);
    if (!def || !ov_cstruct_elem(&x->type)) return false;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++)
        if (ov_struct_closure_field(def, fi)) return false;
    const Binding *fb = x->as.call_.fn_binding;
    if (!fb || !fb->is_global || !call_dispatch_is_static(x) || !fb->owned_rebuilds ||
        fb->owned_rebuild_param == 0 || fb->owned_rebuild_param > x->as.call_.n_args)
        return false;
    if (fb == g_ov_self_fn || (e->current_fn_name && fb->name == e->current_fn_name))
        return false;
    Expr **as = &x->as.call_.args[fb->owned_rebuild_param - 1u];
    const Expr *pa = ov_peel(*as);
    if (!pa || pa->type.kind != TY_ADT || ov_byval_struct(&pa->type) != def) return false;
    Binding *t;
    bool fresh_src = false;
    if (pa->kind == EX_VAR) {
        if (!v || pa->as.var.binding != v) return false;
        t = v;
    } else {
        /* (a constructor's arguments a unit that declares an effect bound
         * ahead of it, `(let [__ctlhoist_N (vec-new)] (World __ctlhoist_N
         * ..))`, is the constructor: ov_unhoist_ctor) */
        if ((pa->kind != EX_CALL && !elab_let_is_ctl_hoist(pa)) ||
            !ov_struct_whole_fresh(*as, def, 0))
            return false;
        (void)ov_rebuild_leftovers(e, as, v, depth + 1, sp);
        t = binding_new(e, intern_cstr(e->st, "__ov_xfer_t"), (*as)->type, false, false, sp);
        t->owned_whole_xfer = true;
        /* (its parts' containers too, when the source made each fresh) */
        t->owned_xfer_deep = ov_def_has_nested_container(def) && ov_struct_deep_fresh(*as, def, 0);
        fresh_src = true;
    }
    Binding *res = binding_new(e, intern_cstr(e->st, "__ov_xfer_res"), x->type, false, false, sp);
    res->owned_whole_xfer = true;
    Expr *drops[16];
    uint32_t nd = ov_xfer_leftover_drops(e, t, res, drops, 16, sp);
    if (nd == 0) return false;
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, 2 * sizeof(LetBinding));
    uint32_t nb = 0;
    if (fresh_src) {
        lb[nb].binding = t;
        lb[nb].init = *as;
        nb++;
        Expr *tv = expr_new(e->arena, EX_VAR, (*as)->type, (*as)->span);
        tv->as.var.binding = t;
        *as = tv;
    }
    lb[nb].binding = res;
    lb[nb].init = x;
    nb++;
    Expr **items = (Expr **)arena_alloc(e->arena, (1 + nd) * sizeof(Expr *));
    Expr *rv = expr_new(e->arena, EX_VAR, x->type, x->span);
    rv->as.var.binding = res;
    items[0] = rv;
    for (uint32_t i = 0; i < nd; i++) items[1 + i] = drops[i];
    Expr *d = expr_new(e->arena, EX_DO, x->type, x->span);
    d->as.do_.items = items;
    d->as.do_.n = 1 + nd;
    Expr *let = expr_new(e->arena, EX_LET, x->type, x->span);
    let->as.let_.bindings = lb;
    let->as.let_.n = nb;
    let->as.let_.body = d;
    *slot = let;
    return true;
}

/* P5: the `set!` at `x` of the `^mut` container local `v` (a fresh owner the
 * walk accepted, ov_scope_ok_sets) frees the container it replaces, in
 * place: `(let [__ov_mut_old v] (set! v NEW) DROP(__ov_mut_old))`.  NEW is
 * computed while the old container is alive (it may read it, `(map-assoc m k
 * x)`), and being fresh it is never that container. */
static void ov_mut_set_patch(Elab *e, Expr *x, Binding *v, OvKind kind, bool closures,
                             int64_t edesc, bool mmbox) {
    if (!x || x->kind != EX_SET || x->as.set_.target != v) return;
    Span sp = x->span;
    Binding *old = binding_new(e, intern_cstr(e->st, "__ov_mut_old"), v->type, false, false, sp);
    Scope tmp;
    scope_init(&tmp, e->scope);
    scope_add(&tmp, old);
    Scope *saved = e->scope;
    e->scope = &tmp;
    Expr *drops[16];
    uint32_t nd = 0;
    if (ov_byval_struct(&v->type)) {
        /* A struct: each container of the old one the new one does not hold
         * (a rebuild hands some on), by a word compare. */
        e->scope = saved;
        scope_free(&tmp);
        nd = ov_leftover_drops(e, old, v, drops, 16, sp, false);
    } else {
        drops[0] = ov_drop_call(e, old, NULL, kind, closures, edesc, mmbox, sp);
        e->scope = saved;
        scope_free(&tmp);
        nd = drops[0] ? 1 : 0;
    }
    if (nd == 0) return;
    Expr *set = expr_new(e->arena, EX_SET, x->type, sp);
    *set = *x;
    if (ov_mvset_has(x)) ov_mvset_add(set);
    Expr *rv = expr_new(e->arena, EX_VAR, v->type, sp);
    rv->as.var.binding = v;
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    lb[0].binding = old;
    lb[0].init = rv;
    Expr **items = (Expr **)arena_alloc(e->arena, (1 + nd) * sizeof(Expr *));
    items[0] = set;
    for (uint32_t i = 0; i < nd; i++) items[1 + i] = drops[i];
    Expr *d = expr_new(e->arena, EX_DO, x->type, sp);
    d->as.do_.items = items;
    d->as.do_.n = 1 + nd;
    Expr *let = expr_new(e->arena, EX_LET, x->type, sp);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = d;
    *x = *let;
}

/* P5: the fresh container local `u` of a `let` whose last act hands it to an
 * outer `^mut` local, `(let [nx (step cur)] ... (set! cur nx))`, and that
 * keeps it nowhere before: the `set!` is noted (ov_mvset_add), so the outer
 * local's walk takes it as a fresh owner and frees what it replaces. */
static void ov_note_set_from_local(const Binding *u, const Expr *const *later, uint32_t nl,
                                   const Expr *body) {
    const Expr *last = body;
    uint32_t n = 0;
    if (body && body->kind == EX_DO) {
        n = ov_do_value_items(body);
        if (n == 0) return;
        last = body->as.do_.items[n - 1];
    }
    if (!last || last->kind != EX_SET || ov_set_value_local(last) != u) return;
    const Binding *t = last->as.set_.target;
    if (t == u || !ov_mut_set_type(t) || !type_eq(t->type, u->type)) return;
    /* The rest of the scope, without the `set!`. */
    Expr rest;
    memset(&rest, 0, sizeof rest);
    rest.kind = EX_DO;
    rest.type = TYPE_NIL;
    rest.span = body->span;
    Expr *items[64];
    uint32_t ni = 0;
    if (body->kind == EX_DO) {
        for (uint32_t i = 0; i < body->as.do_.n; i++) {
            if (i == n - 1) continue;
            if (ni == 64) return;
            items[ni++] = body->as.do_.items[i];
        }
    }
    rest.as.do_.items = items;
    rest.as.do_.n = ni;
    OvTentSet tent;
    tent.n = 0;
    g_ov_tent = &tent;
    bool freed = false;
    bool ok = ov_scope_ok(u, later, nl, &rest, /*body_value_free=*/true, &freed);
    g_ov_tent = NULL;
    if (ok && !freed && tent.n == 0) ov_mvset_add(last);
}

/* P5: may a `^mut` struct local take a `set!` of a fresh struct or a rebuild
 * of itself?  Its fields are containers whose elements own nothing (so no
 * read of one is a borrow a replaced container could leave dangling) and
 * values that own nothing. */
static bool ov_mut_struct_type(const Binding *v) {
    if (!v || !v->is_mut || v->is_global || v->is_param) return false;
    const AdtDef *def = ov_byval_struct(&v->type);
    if (!def || !ov_cstruct_elem(&v->type)) return false;
    const CtorDef *c = def->ctors[0];
    bool any = false;
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        const CtorField *f = &c->fields[fi];
        OvKind k;
        if (ov_struct_field_container(def, fi, &k)) {
            Type val, key;
            memset(&val, 0, sizeof val);
            memset(&key, 0, sizeof key);
            (void)ov_container_kind(f->full_type, &val, &key);
            if (ov_owning_elem_type(&val) ||
                ((k == OC_MAP || k == OC_MUTMAP) && ov_owning_elem_type(&key)))
                return false;
            any = true;
            continue;
        }
        if (f->full_type ? !ov_owns_nothing(*f->full_type, 0) : !ov_scalar_kind(f->kind))
            return false;
    }
    return any;
}

/* P5: a `^mut` struct local of containers built fresh and reassigned with
 * `set!` -- `(set! inv (inv-add inv 1 "a"))`, a rebuild over itself, or a
 * fresh struct -- where each container field is only lent elsewhere: each
 * `set!` frees the containers of the old struct the new one does not hold
 * (ov_mut_set_patch), and the scope drops the last struct's, or hands the
 * local on whole as the `let`'s value (owned_whole_xfer).  The drops go to
 * `out`; false leaves the local to the other rules. */
static bool ov_mut_struct_local(Elab *e, Binding *v, const Expr *init, const Expr *const *later,
                                uint32_t nl, const Expr *body, Expr **out, uint32_t *n_out,
                                uint32_t room, Span span) {
    if (!ov_mut_struct_type(v)) return false;
    const AdtDef *def = ov_byval_struct(&v->type);
    if (!ov_struct_whole_fresh(init, def, 0)) return false;
    const Expr *lv = ov_let_value(body);
    bool yields = lv && lv->kind == EX_VAR && lv->as.var.binding == v;
    Expr *sets[OV_MAX_ALIAS];
    uint32_t n_sets = 0, n_fields = 0;
    const CtorDef *c = def->ctors[0];
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        OvKind k;
        if (!ov_struct_field_container(def, fi, &k)) continue;
        n_fields++;
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.sv = v;
        w.sfield = fi;
        w.mut_set_ok = true;
        if (yields) w.exempt[w.n_exempt++] = lv;
        OvTentSet tent;
        tent.n = 0;
        g_ov_tent = &tent;
        bool freed = false;
        bool ok = ov_scope_walk(&w, later, nl, body, false, &freed);
        g_ov_tent = NULL;
        if (!ok || freed || tent.n) return false;
        for (uint32_t i = 0; i < w.n_sets; i++) {
            bool dup = false;
            for (uint32_t j = 0; j < n_sets && !dup; j++) dup = sets[j] == w.sets[i];
            if (!dup) sets[n_sets++] = w.sets[i];
        }
    }
    if (n_sets == 0 || n_fields == 0 || (!yields && *n_out + n_fields > room)) return false;
    for (uint32_t i = 0; i < n_sets; i++)
        ov_mut_set_patch(e, sets[i], v, OC_NONE, false, 0, false);
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        OvKind k;
        if (ov_struct_field_container(def, fi, &k))
            ov_field_elem_patch(e, v, def, fi, later, nl, body);
    }
    if (yields) {
        v->owned_whole_xfer = true;
        return true;
    }
    Binding *named = ov_drop_name_target(e, v);
    if (!named) return true;
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        OvKind k;
        if (!ov_struct_field_container(def, fi, &k)) continue;
        bool was_moved = named->is_moved;
        Span moved_at = named->moved_at;
        named->is_moved = false;
        Expr *call = ov_field_drop_call(e, v, def, fi, k, span);
        named->is_moved = was_moved;
        named->moved_at = moved_at;
        if (!call) continue;
        if (named != v) {
            OvRetarget r = { named, v };
            ov_retarget_visit(call, &r);
        }
        out[(*n_out)++] = ov_drop_defer(e, call, span);
    }
    return true;
}

/* The slot of a `let` body's value: its last value item, through `do`s. */
static Expr **ov_let_value_slot(Expr **slot) {
    for (int d = 0; slot && *slot && (*slot)->kind == EX_DO && d < 16; d++) {
        uint32_t n = ov_do_value_items(*slot);
        slot = n ? &(*slot)->as.do_.items[n - 1] : NULL;
    }
    return slot;
}
/* ...and the struct a carrier sum's constructor there wraps, when it is one
 * (ov_sum_struct_slot): the slot a rebuild's leftovers are freed at. */
static Expr **ov_value_struct_slot(Expr **slot) {
    slot = ov_let_value_slot(slot);
    Expr **ss = slot && *slot ? ov_sum_struct_slot(*slot) : NULL;
    return ss ? ss : slot;
}

/* P5: a fresh struct rebuilt right in a value -- `(spawn (world-new) 1)`, or
 * inside a sum, `(Some (add (make) k))` -- frees what each rebuild replaced
 * of it (ov_rebuild_leftovers), at each leaf of the value: through `do`s,
 * `let` bodies and the arms of an `if` or `match`. */
static bool ov_rebuild_leftovers(Elab *e, Expr **slot, Binding *v, int depth, Span sp);
static void ov_leaf_leftovers(Elab *e, Expr **slot, int d, Span sp) {
    if (!slot || !*slot || d > 8) return;
    Expr *x = *slot;
    switch (x->kind) {
        case EX_DO: {
            uint32_t n = ov_do_value_items(x);
            if (n) ov_leaf_leftovers(e, &x->as.do_.items[n - 1], d + 1, sp);
            return;
        }
        case EX_IF:
            ov_leaf_leftovers(e, &x->as.if_.then_, d + 1, sp);
            if (x->as.if_.else_or_null) ov_leaf_leftovers(e, &x->as.if_.else_or_null, d + 1, sp);
            return;
        case EX_MATCH:
            for (uint32_t a = 0; a < x->as.match_.n_arms; a++)
                ov_leaf_leftovers(e, &x->as.match_.arms[a].body, d + 1, sp);
            return;
        case EX_LET:
            if (elab_let_is_ctl_hoist(x)) break;
            ov_leaf_leftovers(e, &x->as.let_.body, d + 1, sp);
            return;
        default:
            break;
    }
    Expr **ss = ov_sum_struct_slot(x);
    (void)ov_rebuild_leftovers(e, ss ? ss : slot, NULL, 0, sp);
}

static Form *ov_optc_free_named(Elab *e, const Type *t, const char *old, Span sp);
static Form *ov_csum_free_named(Elab *e, const Type *t, const char *old, int64_t id, Span sp);
static Form *ov_dsum_free_named(Elab *e, const char *nm, Span sp);
static bool ov_csum_local_type(const Type *t);
static bool ov_struct_depth1_containers(const AdtDef *sd);
/* Set while a local's free is built: a struct of containers' Option/Result
 * pointer box is the base compiler's to free (ov_csum_local_cstruct). */
static bool g_ov_csum_free_local = false;

/* P5: the conditional hand-off.  The let's value -- through its `do`s and
 * both arms of each `if` -- has leaves that hand the container local `v` to
 * a constructor, `(Ok out)`, or are `v` itself, and leaves that do not: `(if
 * bad (Err "bad char") (Ok out))`, `(if c v (vec-of 9))`.  No scope-exit drop can serve both, so each leaf that
 * does not hand it on drops it after its own value (the same glue, trailing
 * that leaf), and the paths that hand it on give it to the value's owner
 * (ov_let_leaves_fresh then takes the value for fresh).  The walk is the
 * plain drop's with the handing arguments exempt: anything else that keeps
 * `v` refuses. */
typedef struct {
    const Expr *args[OV_MAX_ALIAS];  /* the handing constructor arguments */
    uint32_t    n_args;
    uint32_t    n_hand;
    Expr      **keep[16];            /* the slots of the leaves that do not */
    uint32_t    n_keep;
    const Binding *al[8];            /* later bindings of the `let` renaming it */
    uint32_t    n_al;
    bool        bad;
} OvHand;

static bool ov_hand_is_v(const OvHand *h, const Binding *v, const Binding *b) {
    if (b == v) return true;
    for (uint32_t i = 0; i < h->n_al; i++)
        if (h->al[i] == b) return true;
    return false;
}

static void ov_hand_leaves(OvHand *h, const Binding *v, Expr **slot, int d) {
    Expr *x = *slot;
    if (!x || d > 8) { h->bad = true; return; }
    /* A leaf that leaves keeps what it had (a leak, as before). */
    if (x->type.kind == TY_NEVER || x->kind == EX_RETURN || x->kind == EX_PANIC ||
        x->kind == EX_PANIC_WITH)
        return;
    if (x->kind == EX_DO) {
        uint32_t n = x->as.do_.n ? ov_do_value_items(x) : 0;
        if (n == 0) { h->bad = true; return; }
        ov_hand_leaves(h, v, &x->as.do_.items[n - 1], d + 1);
        return;
    }
    if (x->kind == EX_IF) {
        if (!x->as.if_.else_or_null) { h->bad = true; return; }
        ov_hand_leaves(h, v, &x->as.if_.then_, d + 1);
        ov_hand_leaves(h, v, &x->as.if_.else_or_null, d + 1);
        return;
    }
    if (x->kind == EX_MATCH && x->as.match_.n_arms > 0) {
        for (uint32_t a = 0; a < x->as.match_.n_arms; a++)
            ov_hand_leaves(h, v, &x->as.match_.arms[a].body, d + 1);
        return;
    }
    const Expr *c = ov_peel(x);
    const Expr *lt = NULL;
    if (c && c->kind == EX_LET && elab_let_is_ctl_hoist(c)) {
        lt = c;
        c = ov_peel(c->as.let_.body);
    }
    /* `(if c v (vec-of 9))`: the leaf is `v` itself (or a rename of it),
     * handed to the value. */
    if (!lt && c && c->kind == EX_VAR && ov_hand_is_v(h, v, c->as.var.binding)) {
        if (h->n_args == OV_MAX_ALIAS) { h->bad = true; return; }
        h->args[h->n_args++] = x;
        h->n_hand++;
        return;
    }
    bool hands = false;
    uint32_t first = h->n_args;
    if (c && c->kind == EX_CALL && c->as.call_.ctor) {
        /* Under the CTL hoist the argument is bound ahead: its init is `v`. */
        uint32_t n = lt ? lt->as.let_.n : c->as.call_.n_args;
        for (uint32_t i = 0; i < n; i++) {
            const Expr *a = lt ? lt->as.let_.bindings[i].init : c->as.call_.args[i];
            const Expr *pa = ov_peel(a);
            /* `(Ok (Parsed out n))`: a struct of containers built over it. */
            const Expr *ih = NULL;
            const Expr *sc = pa ? ov_unhoist_ctor(pa, &ih) : NULL;
            const AdtDef *sd = sc && sc->kind == EX_CALL && sc != c ? ov_byval_struct(&sc->type)
                                                                    : NULL;
            if (sd && sc->as.call_.ctor == sd->ctors[0] && ov_struct_depth1_containers(sd)) {
                for (uint32_t fi = 0; fi < sc->as.call_.n_args; fi++) {
                    const Expr *fa = ov_unhoist_arg(ih, sc->as.call_.args[fi]);
                    const Expr *pf = ov_peel(fa);
                    if (!pf || pf->kind != EX_VAR || !ov_hand_is_v(h, v, pf->as.var.binding))
                        continue;
                    if (h->n_args == OV_MAX_ALIAS || h->n_args > first) {
                        h->bad = true;
                        return;
                    }
                    h->args[h->n_args++] = fa;
                    hands = true;
                }
                continue;
            }
            if (!pa || pa->kind != EX_VAR || !ov_hand_is_v(h, v, pa->as.var.binding)) continue;
            /* Twice in one value: two owners of one container. */
            if (h->n_args == OV_MAX_ALIAS || h->n_args > first) { h->bad = true; return; }
            h->args[h->n_args++] = a;
            hands = true;
        }
    }
    if (hands) { h->n_hand++; return; }
    if (h->n_keep == 16) { h->bad = true; return; }
    h->keep[h->n_keep++] = slot;
}

/* P5: was the container local `v` moved by a `let` that renames it --
 * `(let [xs (vec-new) ys xs] ...)`, or a nested `(let [ys xs] ...)`?  The
 * base compiler marks that a move, but the scope walk follows the new name
 * as `v` (ov_ok's alias, ov_scope_walk's later bindings), so `v` is still
 * this scope's to drop.  The first move is the only one (another use is
 * TUR-E0005), so its span names it. */
typedef struct { const Binding *v; Span at; bool found; } OvAliasMove;
/* Does the constructor tree `x` of `def` write `v` into a container field
 * (of it, or of a nested inline part's constructor) at the move `at`? */
static bool ov_ctor_moves_at(const Expr *x, const Binding *v, const AdtDef *def, Span at,
                             int depth) {
    if (depth > 4 || !x || x->kind != EX_CALL || x->as.call_.fn_expr ||
        x->as.call_.ctor != def->ctors[0] || x->as.call_.n_args != def->ctors[0]->n_fields)
        return false;
    for (uint32_t fi = 0; fi < x->as.call_.n_args; fi++) {
        const Expr *fa = ov_peel(x->as.call_.args[fi]);
        OvKind k;
        if (fa && fa->kind == EX_VAR && fa->as.var.binding == v &&
            ov_struct_field_container(def, fi, &k) &&
            (ov_span_same(fa->span, at) || ov_span_same(x->as.call_.args[fi]->span, at)))
            return true;
        const AdtDef *pd = ov_field_part(def, fi, 1);
        if (pd && !ov_field_boxed(def, fi) && ov_ctor_moves_at(fa, v, pd, at, depth + 1))
            return true;
    }
    return false;
}
static bool ov_alias_move_init(const OvAliasMove *m, const Binding *lb, const Expr *init) {
    const Expr *x = ov_peel(init);
    if (!lb || lb->is_mut || lb->is_mut_cell || !x) return false;
    /* ...or by the constructor of a struct local that holds it, `(let [t
     * (Bag 1 kids)] ...)`: the walk follows field `kids` of `t` as `v`
     * (ov_holder_walk). */
    const AdtDef *def = ov_byval_struct(&lb->type);
    if (def && x->kind == EX_CALL && !x->as.call_.fn_expr && x->as.call_.ctor == def->ctors[0] &&
        x->as.call_.n_args == def->ctors[0]->n_fields) {
        if (m->v->is_mut || m->v->is_mut_cell) return false;
        return ov_ctor_moves_at(x, m->v, def, m->at, 0);
    }
    /* ...or by a call of a function that builds the struct over it, `(let
     * [h (wrap kids)] ...)`, holding it as one field or more (ov_holder_fields). */
    if (def && x->kind == EX_CALL && !m->v->is_mut && !m->v->is_mut_cell) {
        int fs[4];
        const Expr *ats[4];
        uint32_t n = ov_masked_call_fields(x, m->v, def, fs, ats, 4);
        for (uint32_t j = 0; j < n; j++)
            if (ov_span_same(ov_peel(ats[j])->span, m->at) || ov_span_same(ats[j]->span, m->at))
                return true;
    }
    return x->kind == EX_VAR && x->as.var.binding == m->v && type_eq(lb->type, m->v->type) &&
           (ov_span_same(x->span, m->at) || ov_span_same(init->span, m->at));
}
static bool ov_alias_move_visit(const Expr *c, void *ud) {
    OvAliasMove *m = (OvAliasMove *)ud;
    if (m->found) return false;
    if (c->kind == EX_LET)
        for (uint32_t i = 0; i < c->as.let_.n && !m->found; i++)
            m->found = ov_alias_move_init(m, c->as.let_.bindings[i].binding,
                                          c->as.let_.bindings[i].init);
    cps_visit_children(c, ov_alias_move_visit, ud);
    return false;
}
static bool ov_moved_by_alias(const Binding *v, const LetBinding *lb, uint32_t n_later,
                              const Expr *body) {
    if (!v->is_moved || span_is_unknown(v->moved_at)) return false;
    OvAliasMove m = { v, v->moved_at, false };
    for (uint32_t i = 0; i < n_later && !m.found; i++)
        m.found = ov_alias_move_init(&m, lb[i].binding, lb[i].init);
    if (!m.found && body) ov_alias_move_visit(body, &m);
    return m.found;
}

static bool ov_cond_handoff(Elab *e, Binding *v, const Expr *const *later, uint32_t nl,
                            Expr **bodyp, OvKind kind, bool closures, int64_t edesc,
                            bool mmbox, Span span) {
    /* (The caller has checked `v` is not moved but for a rename of it:
     * ov_moved_by_alias.) */
    if (v->is_mut || ov_has_backedge(*bodyp)) return false;
    OvHand h;
    memset(&h, 0, sizeof h);
    /* A later binding of the `let` that renames it, `(let [v (vec-of 1) u v]
     * (if c u (vec-of 9)))`, is it too (ov_scope_walk follows it). */
    for (uint32_t i = 0; i < nl && g_ov_later_lb && i < g_ov_later_n; i++) {
        const Binding *lb = g_ov_later_lb[i].init == later[i] ? g_ov_later_lb[i].binding : NULL;
        const Expr *iv = ov_peel(later[i]);
        if (!lb || lb->is_mut || lb->is_mut_cell || !iv || iv->kind != EX_VAR ||
            !ov_hand_is_v(&h, v, iv->as.var.binding) || !type_eq(lb->type, v->type))
            continue;
        if (h.n_al == 8) return false;
        h.al[h.n_al++] = lb;
    }
    ov_hand_leaves(&h, v, bodyp, 0);
    if (h.bad || h.n_hand == 0 || h.n_keep == 0) return false;
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    for (uint32_t i = 0; i < h.n_args; i++) w.exempt[w.n_exempt++] = h.args[i];
    /* An early `return` may hand it over too: no drop is pending there. */
    w.ret_hand = true;
    OvTentSet tent;
    tent.n = 0;
    g_ov_tent = &tent;
    bool freed = false;
    bool ok = ov_scope_walk(&w, later, nl, *bodyp, /*body_value_free=*/false, &freed);
    g_ov_tent = NULL;
    if (!ok || freed || w.n_sets) return false;
    if (w.n_rets && tent.n) return false;
    Binding *named = ov_drop_name_target(e, v);
    if (!named) return false;
    Expr *calls[16];
    for (uint32_t k = 0; k < h.n_keep; k++) {
        calls[k] = ov_drop_call(e, v, NULL, kind, closures, edesc, mmbox, span);
        if (!calls[k]) return false;
        if (named != v) {
            OvRetarget r = { named, v };
            ov_retarget_visit(calls[k], &r);
        }
    }
    experiment_warn_if_used("owned-containers");
    if ((closures || edesc || mmbox) && (kind == OC_VEC || kind == OC_MUTMAP)) {
        OvElemPatch ep;
        memset(&ep, 0, sizeof ep);
        ep.e = e;
        ep.arena = e->arena;
        ep.vec_owned = closures ? 4 : ov_elem_desc_bits(edesc);
        ep.mm_owned = closures ? 1 : mmbox ? 2 : ov_elem_desc_bits(edesc);
        ep.al[ep.n++] = v;
        for (uint32_t j = 0; j < nl; j++) ov_elem_patch(&ep, (Expr *)later[j]);
        ov_elem_patch(&ep, *bodyp);
    }
    for (uint32_t i = 0; i < w.n_rets; i++) ov_ret_note_hand(e, w.rets[i], v);
    for (uint32_t k = 0; k < h.n_keep; k++) {
        Expr *dd = ov_drop_defer(e, calls[k], span);
        ov_tent_register(e, dd, &tent);
        Expr *leaf = *h.keep[k];
        Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
        items[0] = leaf;
        items[1] = dd;
        Expr *dw = expr_new(e->arena, EX_DO, leaf->type, leaf->span);
        dw->as.do_.items = items;
        dw->as.do_.n = 2;
        *h.keep[k] = dw;
    }
    return true;
}

/* P5: the `return`s under a scope that leave without handing its container
 * local on (the walk's `rets` hand it); `bad` when control could leave some
 * other way that skips them -- a `?`, a continuation captured, a retry -- or
 * a `return` carries no value to wrap. */
typedef struct {
    const OvWalk *w;
    Expr         *rets[16];
    uint32_t      n;
    bool          bad;
} OvRetDrops;
static bool ov_ret_drops_visit(const Expr *c, void *ud) {
    OvRetDrops *r = (OvRetDrops *)ud;
    if (r->bad) return true;
    switch (c->kind) {
        case EX_FN: case EX_FN_DEF: case EX_CLOSURE:
            return false;   /* a lambda's `return` leaves the lambda */
        case EX_SHIFT: case EX_SHIFT0: case EX_CALLCC: case EX_CLONEABLE_SHIFT:
        case EX_RETRY: case EX_CHECK:
            r->bad = true;
            return true;
        case EX_RETURN: {
            bool hands = false;
            for (uint32_t i = 0; i < r->w->n_rets && !hands; i++) hands = r->w->rets[i] == c;
            if (hands) break;
            if (!c->as.return_.value || r->n == 16) { r->bad = true; return true; }
            r->rets[r->n++] = (Expr *)c;
            break;
        }
        default:
            break;
    }
    return cps_visit_children(c, ov_ret_drops_visit, ud);
}

/* P5: the `let`'s value hands its container local on -- `out`, `(Ok out)`,
 * on every leaf -- and an early `return` leaves without it: `(when bad
 * (return (Err i)))`.  No scope-exit drop serves (the value path would free
 * what it hands on), and ov_cond_handoff wants a leaf to drop at.  Each such
 * `return` drops the local as it leaves instead: its value becomes `(do DROP
 * X)`, so X is computed first and the drop fires before the function
 * returns.  The walk, with the hand-off exempt, takes the rest, as for
 * ov_cond_handoff; a leaf that leaves (a `return`, a panic) needs no drop of
 * its own.  A `^mut` local may be reassigned a fresh owner on the way
 * (ov_mut_set_type): each `set!` frees what it replaces, as for the `^mut`
 * local the `let` hands on with no early exit, so a `return` drops the one
 * container left.  Not one moved and re-made (a move-reinit pair). */
static bool ov_ret_drops(Elab *e, Binding *v, const Expr *const *later, uint32_t nl,
                         Expr **bodyp, OvKind kind, bool closures, int64_t edesc, bool mmbox,
                         Span span) {
    bool mut = v->is_mut;
    if (mut && (!ov_mut_set_type(v) || v->is_mut_cell || v->owned_n_moves)) return false;
    if (ov_has_backedge(*bodyp)) return false;
    OvHand h;
    memset(&h, 0, sizeof h);
    ov_hand_leaves(&h, v, bodyp, 0);
    if (h.bad || h.n_hand == 0) return false;
    for (uint32_t k = 0; k < h.n_keep; k++) {
        const Expr *lf = ov_peel(*h.keep[k]);
        if (!lf || !(lf->kind == EX_RETURN || lf->kind == EX_PANIC ||
                     lf->kind == EX_PANIC_WITH || lf->type.kind == TY_NEVER))
            return false;
    }
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    for (uint32_t i = 0; i < h.n_args; i++) w.exempt[w.n_exempt++] = h.args[i];
    w.ret_hand = true;
    w.mut_set_ok = mut;
    OvTentSet tent;
    tent.n = 0;
    g_ov_tent = &tent;
    bool freed = false;
    bool ok = ov_scope_walk(&w, later, nl, *bodyp, /*body_value_free=*/false, &freed);
    g_ov_tent = NULL;
    if (!ok || freed || w.n_alias || w.n_reinit || w.n_reinit_cond) return false;
    /* (a `set!` beside a lend still tentative is left alone: no drop) */
    if (w.n_sets && (!mut || tent.n)) return false;
    if (w.n_rets && tent.n) return false;
    OvRetDrops rd;
    memset(&rd, 0, sizeof rd);
    rd.w = &w;
    for (uint32_t i = 0; i < nl && !rd.bad; i++) ov_ret_drops_visit(later[i], &rd);
    if (!rd.bad) ov_ret_drops_visit(*bodyp, &rd);
    if (rd.bad || rd.n == 0) return false;
    Binding *named = ov_drop_name_target(e, v);
    if (!named) return false;
    Expr *calls[16];
    for (uint32_t k = 0; k < rd.n; k++) {
        calls[k] = ov_drop_call(e, v, NULL, kind, closures, edesc, mmbox, span);
        if (!calls[k]) return false;
        if (named != v) {
            OvRetarget r = { named, v };
            ov_retarget_visit(calls[k], &r);
        }
    }
    experiment_warn_if_used("owned-containers");
    if ((closures || edesc || mmbox) && (kind == OC_VEC || kind == OC_MUTMAP)) {
        OvElemPatch ep;
        memset(&ep, 0, sizeof ep);
        ep.e = e;
        ep.arena = e->arena;
        ep.vec_owned = closures ? 4 : ov_elem_desc_bits(edesc);
        ep.mm_owned = closures ? 1 : mmbox ? 2 : ov_elem_desc_bits(edesc);
        ep.al[ep.n++] = v;
        for (uint32_t j = 0; j < nl; j++) ov_elem_patch(&ep, (Expr *)later[j]);
        ov_elem_patch(&ep, *bodyp);
    }
    for (uint32_t i = 0; i < w.n_rets; i++) ov_ret_note_hand(e, w.rets[i], v);
    for (uint32_t k = 0; k < rd.n; k++) {
        Expr *dd = ov_drop_defer(e, calls[k], span);
        ov_tent_register(e, dd, &tent);
        Expr *ret = rd.rets[k];
        Expr *val = ret->as.return_.value;
        Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
        items[0] = dd;
        items[1] = val;
        Expr *dw = expr_new(e->arena, EX_DO, val->type, val->span);
        dw->as.do_.items = items;
        dw->as.do_.n = 2;
        ret->as.return_.value = dw;
    }
    for (uint32_t i = 0; i < w.n_sets; i++)
        ov_mut_set_patch(e, w.sets[i], v, kind, closures, edesc, mmbox);
    return true;
}

/* P5: the path move hand-off.  The container local `v` is moved into an
 * owner on some paths only -- `(when c (vec-push! kept v))`, one arm of an
 * `if` or `match` -- so no scope-exit drop serves every path, and the walk
 * refuses.  Each move R1 made (Binding.owned_moves) must be a statement on
 * the way down from one branching statement, at the body's top or its
 * value: every path below it then either runs the move or ends, and the
 * ones that end drop `v` there (after the leaf's value, or in an `else` the
 * statement lacked).  Nothing may name `v` after such a path is resolved,
 * and the plain walk, with the moves exempt, must take the rest. */
typedef struct {
    const Binding *v;
    const Expr    *moves[4];
    uint32_t       n_moves;
    uint32_t       found;          /* the moves met as a statement on a path */
    Expr         **keep[16];       /* the leaves after which `v` is dropped */
    uint32_t       n_keep;
    Expr          *els[16];        /* the `if`s whose missing `else` drops it */
    uint32_t       n_els;
    bool           bad;
} OvMovePaths;

typedef struct { const OvMovePaths *h; bool names_v; bool hit; } OvMvFind;
static bool ov_mv_names_v(const OvMovePaths *h, const Binding *b) {
    for (int g = 0; b && g < 32; b = b->owned_alias_of, g++) {
        if (b == h->v) return true;
        /* The binding a move hands it to -- a place rewrite's
         * `__ov_place_new` -- is its new owner's, not `v`. */
        const Expr *bi = b->owned_init ? ov_peel(b->owned_init) : NULL;
        for (uint32_t i = 0; bi && i < h->n_moves; i++)
            if (bi == h->moves[i]) return false;
    }
    return false;
}
static bool ov_mv_find_visit(const Expr *c, void *ud) {
    OvMvFind *f = (OvMvFind *)ud;
    if (f->hit || !c) return false;
    if (f->names_v) {
        if (c->kind == EX_VAR && ov_mv_names_v(f->h, c->as.var.binding)) { f->hit = true; return false; }
        /* (a `set!` of a `^mut` one names it too) */
        if (c->kind == EX_SET && ov_mv_names_v(f->h, c->as.set_.target)) { f->hit = true; return false; }
    } else {
        for (uint32_t i = 0; i < f->h->n_moves; i++)
            if (c == f->h->moves[i]) { f->hit = true; return false; }
    }
    cps_visit_children(c, ov_mv_find_visit, ud);
    return false;
}
/* Does `x` hold one of the moves (names_v false), or name `v` at all? */
static bool ov_mv_has(const OvMovePaths *h, const Expr *x, bool names_v) {
    if (!x) return false;
    OvMvFind f = { h, names_v, false };
    ov_mv_find_visit(x, &f);
    return f.hit;
}
static bool ov_take_stmt_has(const Expr *x, const Expr *node, int d);
static int ov_mv_stmt_move(const OvMovePaths *h, const Expr *x) {
    for (uint32_t i = 0; i < h->n_moves; i++)
        /* (the value a place rewrite binds to `__ov_place_new` is one) */
        if (ov_peel(x) == h->moves[i] || ov_take_stmt_has(x, h->moves[i], 0)) return (int)i;
    return -1;
}

static bool ov_mv_stmt(OvMovePaths *h, Expr **slot, bool moved, int d);
/* The rest of a path from `*slot`, whose value is the path's (or, under a
 * statement, discarded); `moved`: a move already ran on it. */
static void ov_mv_leaves(OvMovePaths *h, Expr **slot, bool moved, int d) {
    Expr *x = *slot;
    if (!x || d > 12) { h->bad = true; return; }
    if (moved) {
        if (ov_mv_has(h, x, true)) h->bad = true;
        return;
    }
    /* A leaf that leaves keeps it (a leak, as before). */
    if (x->type.kind == TY_NEVER || x->kind == EX_RETURN || x->kind == EX_PANIC ||
        x->kind == EX_PANIC_WITH) {
        if (ov_mv_has(h, x, false)) h->bad = true;
        return;
    }
    if (x->kind == EX_DO) {
        uint32_t n = x->as.do_.n ? ov_do_value_items(x) : 0;
        if (n == 0) { h->bad = true; return; }
        for (uint32_t i = 0; i + 1 < n && !h->bad; i++)
            moved = ov_mv_stmt(h, &x->as.do_.items[i], moved, d + 1);
        for (uint32_t i = n; i < x->as.do_.n; i++)
            if (ov_mv_has(h, x->as.do_.items[i], moved)) h->bad = true;
        if (!h->bad) ov_mv_leaves(h, &x->as.do_.items[n - 1], moved, d + 1);
        return;
    }
    if (x->kind == EX_LET && !elab_let_is_ctl_hoist(x)) {
        for (uint32_t i = 0; i < x->as.let_.n && !h->bad; i++)
            moved = ov_mv_stmt(h, &x->as.let_.bindings[i].init, moved, d + 1);
        if (!h->bad) ov_mv_leaves(h, &x->as.let_.body, moved, d + 1);
        return;
    }
    if (x->kind == EX_IF) {
        if (ov_mv_has(h, x->as.if_.cond, false)) { h->bad = true; return; }
        ov_mv_leaves(h, &x->as.if_.then_, false, d + 1);
        if (x->as.if_.else_or_null) {
            ov_mv_leaves(h, &x->as.if_.else_or_null, false, d + 1);
        } else {
            if (h->n_els == 16) { h->bad = true; return; }
            h->els[h->n_els++] = x;
        }
        return;
    }
    if (x->kind == EX_MATCH && x->as.match_.n_arms > 0) {
        if (ov_mv_has(h, x->as.match_.scrutinee, false)) { h->bad = true; return; }
        for (uint32_t a = 0; a < x->as.match_.n_arms && !h->bad; a++) {
            if (ov_mv_has(h, x->as.match_.arms[a].guard, false)) { h->bad = true; return; }
            ov_mv_leaves(h, &x->as.match_.arms[a].body, false, d + 1);
        }
        return;
    }
    int m = ov_mv_stmt_move(h, x);
    if (m >= 0) { h->found |= 1u << m; return; }
    if (ov_mv_has(h, x, false)) { h->bad = true; return; }
    if (h->n_keep == 16) { h->bad = true; return; }
    h->keep[h->n_keep++] = slot;
}

/* A statement on a path (its value discarded): true once `v` is gone on
 * every path through it -- moved, or dropped where it ends. */
static bool ov_mv_stmt(OvMovePaths *h, Expr **slot, bool moved, int d) {
    Expr *x = *slot;
    if (!x) return moved;
    if (moved) {
        if (ov_mv_has(h, x, true)) h->bad = true;
        return true;
    }
    if (!ov_mv_has(h, x, false)) return false;
    if (x->kind == EX_IF || x->kind == EX_MATCH || x->kind == EX_DO ||
        (x->kind == EX_LET && !elab_let_is_ctl_hoist(x))) {
        ov_mv_leaves(h, slot, false, d + 1);
        return true;
    }
    int m = ov_mv_stmt_move(h, x);
    if (m >= 0) { h->found |= 1u << m; return true; }
    h->bad = true;
    return true;
}

/* P5: the paths of each conditional move ov_reinit_run took (`stmts`) that
 * do not move the `^mut` local `v` drop it at their leaves -- after a leaf's
 * value, or in an `else` the `if` lacked -- so the reset after the
 * statement replaces a container nobody holds.  The drops join `tent` with
 * the scope's own.  False (nothing changed) when a drop cannot be built. */
static bool ov_reinit_cond_patch(Elab *e, Binding *v, Expr *const *stmts, uint32_t n,
                                 OvKind kind, bool closures, int64_t edesc, bool mmbox,
                                 OvTentSet *tent, Span span) {
    if (n == 0) return true;
    Binding *named = ov_drop_name_target(e, v);
    if (!named) return false;
    OvCondReinit cs[4];
    Expr *calls[4][16];
    for (uint32_t s = 0; s < n && s < 4; s++) {
        if (!ov_cond_reinit_of(&cs[s], v, stmts[s])) return false;
        for (uint32_t k = 0; k < cs[s].n_keep + cs[s].n_els; k++) {
            calls[s][k] = ov_drop_call(e, v, NULL, kind, closures, edesc, mmbox, span);
            if (!calls[s][k]) return false;
            if (named != v) {
                OvRetarget r = { named, v };
                ov_retarget_visit(calls[s][k], &r);
            }
        }
    }
    for (uint32_t s = 0; s < n && s < 4; s++) {
        OvCondReinit *c = &cs[s];
        for (uint32_t k = 0; k < c->n_keep + c->n_els; k++) {
            Expr *dd = ov_drop_defer(e, calls[s][k], span);
            if (tent) ov_tent_register(e, dd, tent);
            Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
            if (k < c->n_keep) {
                Expr *leaf = *c->keep[k];
                items[0] = leaf;
                items[1] = dd;
                Expr *dw = expr_new(e->arena, EX_DO, leaf->type, leaf->span);
                dw->as.do_.items = items;
                dw->as.do_.n = 2;
                *c->keep[k] = dw;
            } else {
                Expr *ifx = c->els[k - c->n_keep];
                items[0] = expr_new(e->arena, EX_NIL_LIT, TYPE_NIL, ifx->span);
                items[1] = dd;
                Expr *dw = expr_new(e->arena, EX_DO, TYPE_NIL, ifx->span);
                dw->as.do_.items = items;
                dw->as.do_.n = 2;
                ifx->as.if_.else_or_null = dw;
            }
        }
    }
    return true;
}

static bool ov_move_handoff(Elab *e, Binding *v, const Expr *const *later, uint32_t nl,
                            Expr **bodyp, OvKind kind, bool closures, int64_t edesc,
                            bool mmbox, Span span) {
    /* A `^mut` local (ov_mut_set_type) may be reset with `set!`: each reset
     * frees what it replaces, and a move the next statement re-makes
     * (ov_reinit_pair) is no move of a path -- `(vec-push! out cur) (set!
     * cur (vec-new))` in a loop, then a last conditional flush. */
    bool mut = v->is_mut;
    if ((mut && !ov_mut_set_type(v)) || v->is_mut_cell || v->owned_n_moves == 0 ||
        v->owned_n_moves > 4 || ov_has_backedge(*bodyp))
        return false;
    OvMovePaths h;
    memset(&h, 0, sizeof h);
    h.v = v;
    uint32_t n_paired = 0;
    for (uint32_t i = 0; i < v->owned_n_moves; i++) {
        if (mut && ov_move_reinit_paired(v, v->owned_moves[i], later, nl, *bodyp)) {
            n_paired++;
            continue;
        }
        h.moves[h.n_moves++] = v->owned_moves[i];
    }
    if (h.n_moves == 0) return false;
    /* (a move in a later binding's init has no path below it here) */
    for (uint32_t i = 0; i < nl; i++)
        if (ov_mv_has(&h, later[i], false)) return false;
    ov_mv_leaves(&h, bodyp, false, 0);
    if (h.bad || h.found != (1u << h.n_moves) - 1 || h.n_keep + h.n_els == 0) return false;
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    w.mut_set_ok = mut;
    for (uint32_t i = 0; i < h.n_moves; i++) w.exempt[w.n_exempt++] = h.moves[i];
    OvTentSet tent;
    tent.n = 0;
    g_ov_tent = &tent;
    bool freed = false;
    bool ok = ov_scope_walk(&w, later, nl, *bodyp, /*body_value_free=*/false, &freed);
    g_ov_tent = NULL;
    if (!ok || freed || w.n_rets || w.n_reinit != n_paired) return false;
    /* (a `set!` beside a lend still tentative is left alone: no drop) */
    if (w.n_sets && (!mut || tent.n)) return false;
    Binding *named = ov_drop_name_target(e, v);
    if (!named) return false;
    uint32_t nd = h.n_keep + h.n_els;
    Expr *calls[32];
    for (uint32_t k = 0; k < nd; k++) {
        calls[k] = ov_drop_call(e, v, NULL, kind, closures, edesc, mmbox, span);
        if (!calls[k]) return false;
        if (named != v) {
            OvRetarget r = { named, v };
            ov_retarget_visit(calls[k], &r);
        }
    }
    experiment_warn_if_used("owned-containers");
    if ((closures || edesc || mmbox) && (kind == OC_VEC || kind == OC_MUTMAP)) {
        OvElemPatch ep;
        memset(&ep, 0, sizeof ep);
        ep.e = e;
        ep.arena = e->arena;
        ep.vec_owned = closures ? 4 : ov_elem_desc_bits(edesc);
        ep.mm_owned = closures ? 1 : mmbox ? 2 : ov_elem_desc_bits(edesc);
        ep.al[ep.n++] = v;
        for (uint32_t j = 0; j < nl; j++) ov_elem_patch(&ep, (Expr *)later[j]);
        ov_elem_patch(&ep, *bodyp);
    }
    for (uint32_t k = 0; k < nd; k++) {
        Expr *dd = ov_drop_defer(e, calls[k], span);
        ov_tent_register(e, dd, &tent);
        Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
        if (k < h.n_keep) {
            Expr *leaf = *h.keep[k];
            items[0] = leaf;
            items[1] = dd;
            Expr *dw = expr_new(e->arena, EX_DO, leaf->type, leaf->span);
            dw->as.do_.items = items;
            dw->as.do_.n = 2;
            *h.keep[k] = dw;
        } else {
            Expr *ifx = h.els[k - h.n_keep];
            items[0] = expr_new(e->arena, EX_NIL_LIT, TYPE_NIL, ifx->span);
            items[1] = dd;
            Expr *dw = expr_new(e->arena, EX_DO, TYPE_NIL, ifx->span);
            dw->as.do_.items = items;
            dw->as.do_.n = 2;
            ifx->as.if_.else_or_null = dw;
        }
    }
    for (uint32_t i = 0; i < w.n_sets; i++)
        ov_mut_set_patch(e, w.sets[i], v, kind, closures, edesc, mmbox);
    (void)ov_reinit_cond_patch(e, v, w.reinit_cond, w.n_reinit_cond, kind, closures, edesc,
                               mmbox, &tent, span);
    return true;
}

/* P5: a `defn` parameter the body hands to an owner on some paths only --
 * `(if c (do (vec-push! kept xs) 1) 0)` -- is the function's (its callers
 * hand it over: own_param_mask), so the paths that do not move it drop it,
 * as ov_move_handoff does for a local.  Runs while the parameters are still
 * in scope, before the masks are inferred from the body. */
/* The parameter mode of P2's discards: container parameter `p`, or container
 * field `fi` (of type `ct`) of the by-value struct parameter `sv`. */
static void ov_param_elem_patch(Elab *e, const Binding *p, const Binding *sv, uint32_t fi,
                                const Type *ct, Expr *body) {
    OvKind kind;
    bool closures = false;
    g_ov_open_elab = e;
    bool elig = ov_drop_eligible(ct, &kind, &closures);
    g_ov_open_elab = NULL;
    if (!elig) return;
    int64_t edesc = ov_elem_desc(ct);
    bool mmbox = ov_mm_boxed_vals(ct);
    if (!(closures || edesc || mmbox) || (kind != OC_VEC && kind != OC_MUTMAP)) return;
    OvElemPatch ep;
    memset(&ep, 0, sizeof ep);
    ep.e = e;
    ep.arena = e->arena;
    ep.vec_owned = closures ? 4 : ov_elem_desc_bits(edesc);
    ep.mm_owned = closures ? 1 : mmbox ? 2 : ov_elem_desc_bits(edesc);
    ep.param = true;
    if (p) ep.al[ep.n++] = p;
    ep.sv = sv;
    ep.sfield = fi;
    ov_elem_patch(&ep, body);
}

void elab_owned_param_handoff(Elab *e, Binding *const *params, uint32_t n_params,
                              Expr **bodyp) {
    if (!g_opt_owned_containers || g_interpret_mode || !e || !bodyp || !*bodyp) return;
    if ((*bodyp)->kind == EX_INLINE_C) return;
    /* P7: an element a `vec-set!` through a container parameter replaces (or
     * a `vec-drop-last!` removes, a `mutmap-set!` or `mutmap-delete!`
     * discards) is freed, as a local's is.  The container owns its elements,
     * whoever owns the container, and nothing else may hold one then: the
     * caller's read held across this call, or lent beside it, is refused
     * (the call drops through that argument), and so is one container handed
     * to two parameters, or a global this body reads by name handed to this
     * one (owned_held_dropp).  A lambda's parameter is not: its callers do
     * not see its facts. */
    for (uint32_t i = 0; i < n_params; i++) {
        Binding *p = params[i];
        if (!p || !p->is_param || p->owned_lambda_param || p->is_global || p->is_mut_cell)
            continue;
        if (ov_is_container(&p->type)) {
            ov_param_elem_patch(e, p, NULL, 0, &p->type, *bodyp);
            continue;
        }
        /* A by-value struct parameter's container field, `(vec-set! (. s xs)
         * ...)`: the struct is a copy, its containers the caller's. */
        const AdtDef *def = ov_byval_struct(&p->type);
        if (!def || !def->ctors || !def->ctors[0]) continue;
        for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++) {
            const Type *ft = def->ctors[0]->fields[fi].full_type;
            if (ft && ov_is_container(ft)) ov_param_elem_patch(e, NULL, p, fi, ft, *bodyp);
        }
    }
    for (uint32_t i = 0; i < n_params; i++) {
        Binding *p = params[i];
        if (!p || !p->is_param || p->owned_lambda_param || p->is_borrow || p->is_global ||
            p->is_mut || p->is_mut_cell || !p->own_moved ||
            !(p->own_consumed_param || p->is_own) || p->owned_n_moves == 0 ||
            p->owned_n_moves > 4 || !ov_is_container(&p->type))
            continue;
        OvKind kind;
        bool closures;
        g_ov_open_elab = e;
        bool elig = ov_drop_eligible(&p->type, &kind, &closures);
        g_ov_open_elab = NULL;
        if (!elig) continue;
        (void)ov_move_handoff(e, p, NULL, 0, bodyp, kind, closures, ov_elem_desc(&p->type),
                              ov_mm_boxed_vals(&p->type), (*bodyp)->span);
    }
}

/* P5: the take hand-off.  A fresh optional container or carrier sum local
 * `v` -- or the scrutinee elab_owned_hoist_fresh_scrutinee binds -- whose
 * value is a `match` on it with an arm that hands out a container it binds:
 * `(match (parse k) (Ok p) (.toks p) (Err e) (vec-new))`, or moves one into
 * an owner first, `(Ok p) (do (vec-push! kept (.toks p)) 1)`
 * (ov_binder_field_take; at the arm's top or under an `if`, `let` or `match`
 * of it).  No scope drop serves both, so each leaf of an arm
 * that takes nothing drops all of `v` after its own value (as
 * ov_cond_handoff's leaves do), and each leaf of an arm that takes one drops
 * the rest of the arm's payload: the containers of its struct it did not
 * take.  A value take makes the match's value fresh (ov_take_value). */
typedef struct {
    const Expr     *exempt[16];     /* the taken containers */
    uint32_t        n_exempt;
    struct {
        Expr          **slot;
        const Binding  *binder;     /* whose other containers it drops, or NULL */
        uint32_t        skip;       /* ...all but these fields */
    } part[16];                     /* the leaves of an arm that takes */
    uint32_t        n_part;
    Expr          **keep[16];       /* the leaves that take nothing */
    uint32_t        n_keep;
    uint32_t        n_found;        /* takes found as a statement on a path */
    bool            bad;
    OvTentSet       tent;           /* the walk's tentative lends */
} OvTake;

/* The container `y` (an arm's value, through the drop glue trailing it)
 * takes of the arm's binders: a container binder, or a container field of a
 * binder of a struct of containers -- its binder (and *field, the field or
 * UINT32_MAX), or NULL. */
static bool ov_csum_type_owner(const Type *t);
static Type ov_csum_field_type(const Type *t, const CtorDef *c, uint32_t fi);
static const Binding *ov_take_value(const MatchArm *arm, const Expr *y, uint32_t *field) {
    for (int d = 0; y && y->kind == EX_DO && d < 8; d++) {
        uint32_t n = ov_do_value_items(y);
        if (n == 0) return NULL;
        y = y->as.do_.items[n - 1];
    }
    const Expr *c = ov_peel(y);
    if (!arm || !c || arm->pattern.is_var || !arm->pattern.bindings) return NULL;
    const Binding *tb = NULL;
    uint32_t fi = UINT32_MAX;
    if (c->kind == EX_VAR) {
        tb = c->as.var.binding;
    } else if (c->kind == EX_GET_FIELD) {
        const Expr *se = ov_peel(c->as.get_field_.struct_expr);
        if (!se || se->kind != EX_VAR) return NULL;
        tb = se->as.var.binding;
        fi = c->as.get_field_.field_idx;
    }
    if (!tb) return NULL;
    bool bound = false;
    for (uint32_t j = 0; j < arm->pattern.n_bindings; j++)
        if (arm->pattern.bindings[j] == tb) bound = true;
    if (!bound) return NULL;
    if (fi == UINT32_MAX) {
        if (!ov_is_container(&tb->type)) return NULL;
    } else {
        const AdtDef *sd = ov_csum_type_cstruct(&tb->type) ? ov_byval_struct(&tb->type) : NULL;
        OvKind k;
        if (!sd || !ov_struct_depth1_containers(sd) || !ov_struct_field_container(sd, fi, &k))
            return NULL;
    }
    if (field) *field = fi;
    return tb;
}

/* The rest of arm `arm`'s payload, beside binder `tb`: no other owning field
 * of its constructor (so taking from `tb` and freeing its struct's other
 * containers leaves nothing behind). */
static bool ov_take_rest_ok(const Binding *v, const MatchArm *arm, const Binding *tb) {
    const CtorDef *ct = arm->pattern.ctor;
    if (!ct || arm->pattern.n_bindings != ct->n_fields) return false;
    for (uint32_t j = 0; j < ct->n_fields; j++) {
        if (arm->pattern.bindings[j] == tb) continue;
        Type ft = ov_csum_field_type(&v->type, ct, j);
        bool owning = !ov_scalar_kind(ft.kind) &&
                      (ov_csum_type_owner(&ft) || ov_csum_type_cstruct(&ft));
        free_struct_app_type(ft);
        if (owning) return false;
    }
    return true;
}

/* Is `node` an argument of a call `x` runs unconditionally -- `x` itself,
 * or one in its `do` items or `let` inits and body (the R1 patch and the
 * argument hoists wrap a call in those)? */
static bool ov_take_stmt_has(const Expr *x, const Expr *node, int d) {
    x = ov_peel(x);
    if (!x || d > 8) return false;
    switch (x->kind) {
        case EX_CALL:
            for (uint32_t k = 0; k < x->as.call_.n_args; k++)
                if (ov_peel(x->as.call_.args[k]) == node) return true;
            return false;
        case EX_DO:
            for (uint32_t i = 0; i < x->as.do_.n; i++)
                if (ov_take_stmt_has(x->as.do_.items[i], node, d + 1)) return true;
            return false;
        case EX_LET:
            for (uint32_t i = 0; i < x->as.let_.n; i++)
                if (ov_take_stmt_has(x->as.let_.bindings[i].init, node, d + 1)) return true;
            return ov_take_stmt_has(x->as.let_.body, node, d + 1);
        default:
            return false;
    }
}

/* The binder of `arm` R1 moved a container field out of
 * (ov_binder_field_take), or NULL; *bad when it moved one out of two. */
static const Binding *ov_arm_taken_binder(const MatchArm *arm, bool *bad) {
    const Binding *tb = NULL;
    for (uint32_t j = 0; arm->pattern.bindings && j < arm->pattern.n_bindings; j++) {
        const Binding *b = arm->pattern.bindings[j];
        if (!b || !b->owned_binder_taken) continue;
        if (tb) { *bad = true; return NULL; }
        tb = b;
    }
    return tb;
}

static void ov_take_leaves(OvTake *h, const Binding *v, Expr **slot, const MatchArm *arm,
                           const Binding *sb, uint32_t sskip, int d) {
    Expr *x = *slot;
    if (!x || d > 8) { h->bad = true; return; }
    if (x->type.kind == TY_NEVER || x->kind == EX_RETURN || x->kind == EX_PANIC ||
        x->kind == EX_PANIC_WITH)
        return;
    if (x->kind == EX_DO) {
        uint32_t n = x->as.do_.n ? ov_do_value_items(x) : 0;
        if (n == 0) { h->bad = true; return; }
        /* R1's move of a field of the arm's binder, as a statement here --
         * `(do (vec-push! kept (.toks p)) 1)`, at the arm's top or under an
         * `if` of it: every leaf below runs after it, and no other does (the
         * move is one node of the tree). */
        bool tbad = false;
        const Binding *tb0 = (arm && !sb) ? ov_arm_taken_binder(arm, &tbad) : NULL;
        if (tbad) { h->bad = true; return; }
        for (uint32_t i = 0; tb0 && i + 1 < n; i++) {
            if (!ov_take_stmt_has(x->as.do_.items[i], tb0->owned_binder_taken, 0)) continue;
            uint32_t fi = tb0->owned_binder_taken->as.get_field_.field_idx;
            if (fi >= 32) { h->bad = true; return; }
            sb = tb0;
            sskip = 1u << fi;
            h->n_found++;
            break;
        }
        ov_take_leaves(h, v, &x->as.do_.items[n - 1], arm, sb, sskip, d + 1);
        return;
    }
    if (x->kind == EX_IF) {
        if (!x->as.if_.else_or_null) { h->bad = true; return; }
        ov_take_leaves(h, v, &x->as.if_.then_, arm, sb, sskip, d + 1);
        ov_take_leaves(h, v, &x->as.if_.else_or_null, arm, sb, sskip, d + 1);
        return;
    }
    /* An arm's `let`, `(let [m (.n p)] (vec-push! kept (.toks p)) m)`: its
     * leaves are its body's, and a move in an init runs before them all. */
    if (x->kind == EX_LET && arm && !elab_let_is_ctl_hoist(x)) {
        bool tbad = false;
        const Binding *tb0 = !sb ? ov_arm_taken_binder(arm, &tbad) : NULL;
        if (tbad) { h->bad = true; return; }
        for (uint32_t i = 0; tb0 && i < x->as.let_.n; i++) {
            if (!ov_take_stmt_has(x->as.let_.bindings[i].init, tb0->owned_binder_taken, 0))
                continue;
            uint32_t fi = tb0->owned_binder_taken->as.get_field_.field_idx;
            if (fi >= 32) { h->bad = true; return; }
            sb = tb0;
            sskip = 1u << fi;
            h->n_found++;
            break;
        }
        ov_take_leaves(h, v, &x->as.let_.body, arm, sb, sskip, d + 1);
        return;
    }
    if (x->kind == EX_MATCH && x->as.match_.n_arms > 0) {
        /* A match on `v` names the arm whose binders its leaves may take;
         * any other match's leaves stay the enclosing arm's. */
        const Expr *sc = ov_peel(x->as.match_.scrutinee);
        bool on_v = sc && sc->kind == EX_VAR && sc->as.var.binding == v;
        /* (a match on `v` inside an arm of one: whose take is whose) */
        if (on_v && arm) { h->bad = true; return; }
        for (uint32_t a = 0; a < x->as.match_.n_arms; a++) {
            MatchArm *ar = &x->as.match_.arms[a];
            if (!on_v) {
                ov_take_leaves(h, v, &ar->body, arm, sb, sskip, d + 1);
                continue;
            }
            bool bad = false;
            const Binding *tb = ov_arm_taken_binder(ar, &bad);
            if (bad || (tb && (!ov_take_rest_ok(v, ar, tb) || h->n_exempt == 16))) {
                h->bad = true;
                return;
            }
            if (tb) h->exempt[h->n_exempt++] = tb->owned_binder_taken;
            /* The move is found once, as a statement on the way to its
             * leaves (the `do` case); anywhere else refuses. */
            uint32_t found = h->n_found;
            ov_take_leaves(h, v, &ar->body, ar, NULL, 0, d + 1);
            if (tb && h->n_found != found + 1) {
                h->bad = true;
                return;
            }
        }
        return;
    }
    uint32_t fi;
    const Binding *tb = arm ? ov_take_value(arm, x, &fi) : NULL;
    if (tb && sb && tb != sb) { h->bad = true; return; }
    if (tb || sb) {
        if (h->n_part == 16 || (tb && (!ov_take_rest_ok(v, arm, tb) || h->n_exempt == 16))) {
            h->bad = true;
            return;
        }
        uint32_t skip = sskip;
        if (tb) {
            h->exempt[h->n_exempt++] = ov_peel(x);
            if (fi != UINT32_MAX) {
                if (fi >= 32 || (skip & (1u << fi))) { h->bad = true; return; }
                skip |= 1u << fi;
            }
        }
        h->part[h->n_part].slot = slot;
        /* (a container binder taken whole leaves nothing else) */
        h->part[h->n_part].binder = (tb && fi == UINT32_MAX) ? NULL : (tb ? tb : sb);
        h->part[h->n_part].skip = skip;
        h->n_part++;
        return;
    }
    if (h->n_keep == 16) { h->bad = true; return; }
    h->keep[h->n_keep++] = slot;
}

/* Does `v`'s scope take the hand-off (filling *h)?  The same answer on every
 * engine: the interpreter builds no drops, but R1 and the fresh inference
 * read the flag it sets. */
static bool ov_take_check(Binding *v, const Expr *const *later, uint32_t nl, Expr **bodyp,
                          OvTake *h) {
    if (v->is_mut || v->is_moved || ov_has_backedge(*bodyp)) return false;
    memset(h, 0, sizeof *h);
    ov_take_leaves(h, v, bodyp, NULL, NULL, 0, 0);
    if (h->bad || h->n_part == 0) return false;
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    for (uint32_t i = 0; i < h->n_exempt && w.n_exempt < OV_MAX_ALIAS; i++)
        w.exempt[w.n_exempt++] = h->exempt[i];
    h->tent.n = 0;
    g_ov_tent = &h->tent;
    bool freed = false;
    bool ok = ov_scope_walk(&w, later, nl, *bodyp, /*body_value_free=*/false, &freed);
    g_ov_tent = NULL;
    return ok && !freed && !w.n_sets;
}

static bool ov_csum_is_node(const Type *t);
static bool ov_take_handoff(Elab *e, Binding *v, const Expr *const *later, uint32_t nl,
                            Expr **bodyp, bool optc, Span span) {
    OvTake h;
    if (!ov_take_check(v, later, nl, bodyp, &h)) return false;
    Binding *named = ov_drop_name_target(e, v);
    if (!named) return false;
    /* Build every drop first: a refusal leaves the body as it was. */
    Expr *full[16];
    for (uint32_t k = 0; k < h.n_keep; k++) {
        bool saved = g_ov_building_drop;
        g_ov_building_drop = true;
        g_ov_csum_free_local = true;
        /* (each drop is on a path of its own: one built before it, or the
         * match that took from it, reads as its move -- no use of it) */
        bool was_moved = named->is_moved;
        Span moved_at = named->moved_at;
        named->is_moved = false;
        full[k] = elab_form(e, optc ? ov_optc_free_named(e, &v->type, v->name->name, span)
                                    : ov_csum_free_named(e, &v->type, v->name->name, 0, span));
        named->is_moved = was_moved;
        named->moved_at = moved_at;
        g_ov_csum_free_local = false;
        g_ov_building_drop = saved;
        if (!full[k]) return false;
        if (named != v) {
            OvRetarget r = { named, v };
            ov_retarget_visit(full[k], &r);
        }
    }
    /* A taking leaf of a node (a defdata on the carrier) frees the node's
     * box too: what it took was read out of it first. */
    Expr *rel[16];
    bool node = ov_csum_is_node(&v->type);
    for (uint32_t t = 0; t < h.n_part; t++) {
        rel[t] = NULL;
        if (!node) continue;
        Form *ri[2] = { form_sym(e->arena, span, intern_cstr(e->st, "tur-owned-node-release")),
                        form_sym(e->arena, span, v->name) };
        bool saved = g_ov_building_drop;
        g_ov_building_drop = true;
        bool was_moved = named->is_moved;
        Span moved_at = named->moved_at;
        named->is_moved = false;
        rel[t] = elab_form(e, form_list(e->arena, span, ri, 2));
        named->is_moved = was_moved;
        named->moved_at = moved_at;
        g_ov_building_drop = saved;
        if (!rel[t]) return false;
        if (named != v) {
            OvRetarget r = { named, v };
            ov_retarget_visit(rel[t], &r);
        }
    }
    /* A taking leaf frees its struct's other containers (its binder, a copy
     * that shares them, named in a scope of its own). */
    Expr *rest[16][8];
    uint32_t n_rest[16];
    for (uint32_t t = 0; t < h.n_part; t++) {
        n_rest[t] = 0;
        Binding *tb = (Binding *)h.part[t].binder;
        if (!tb) continue;
        const AdtDef *sd = ov_byval_struct(&tb->type);
        if (!sd) return false;
        Scope tmp;
        scope_init(&tmp, e->scope);
        scope_add(&tmp, tb);
        Scope *saved_sc = e->scope;
        e->scope = &tmp;
        /* The drop names the binder R1 may have moved a field out of
         * (ov_binder_field_take): the drop is no use of it. */
        bool sv_moved = tb->is_moved, sv_own = tb->own_moved;
        tb->is_moved = false;
        tb->own_moved = false;
        bool okr = true;
        for (uint32_t fi = 0; okr && fi < sd->ctors[0]->n_fields; fi++) {
            OvKind fk;
            if ((fi < 32 && (h.part[t].skip & (1u << fi))) ||
                !ov_struct_field_container(sd, fi, &fk))
                continue;
            if (n_rest[t] == 8) { okr = false; break; }
            Expr *dc = ov_field_drop_call(e, tb, sd, fi, fk, span);
            if (!dc) okr = false;
            else rest[t][n_rest[t]++] = dc;
        }
        tb->is_moved = sv_moved;
        tb->own_moved = sv_own;
        e->scope = saved_sc;
        scope_free(&tmp);
        if (!okr) return false;
    }
    experiment_warn_if_used("owned-containers");
    for (uint32_t k = 0; k < h.n_keep; k++) {
        Expr *dd = ov_drop_defer(e, full[k], span);
        ov_tent_register(e, dd, &h.tent);
        Expr *leaf = *h.keep[k];
        Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
        items[0] = leaf;
        items[1] = dd;
        Expr *dw = expr_new(e->arena, EX_DO, leaf->type, leaf->span);
        dw->as.do_.items = items;
        dw->as.do_.n = 2;
        *h.keep[k] = dw;
    }
    for (uint32_t t = 0; t < h.n_part; t++) {
        uint32_t nr = n_rest[t] + (rel[t] ? 1 : 0);
        if (!nr) continue;
        Expr *leaf = *h.part[t].slot;
        Expr **items = (Expr **)arena_alloc(e->arena, (1 + nr) * sizeof(Expr *));
        items[0] = leaf;
        for (uint32_t q = 0; q < n_rest[t]; q++) {
            items[1 + q] = ov_drop_defer(e, rest[t][q], span);
            ov_tent_register(e, items[1 + q], &h.tent);
        }
        /* (the node last: the rest drops read its struct's copy) */
        if (rel[t]) {
            items[nr] = ov_drop_defer(e, rel[t], span);
            ov_tent_register(e, items[nr], &h.tent);
        }
        Expr *dw = expr_new(e->arena, EX_DO, leaf->type, leaf->span);
        dw->as.do_.items = items;
        dw->as.do_.n = 1 + nr;
        *h.part[t].slot = dw;
    }
    v->owned_take_handoff = true;
    return true;
}

/* P5: a container local one lambda captures and takes out of its `let` --
 *
 *     (defn make-acc [] : (fn [int] int)
 *       (let [v (vec-new)]
 *         (fn [x : int] : int (do (vec-push! v x) (vec-len v)))))
 *
 * -- is owned by that lambda's env: its drop glue frees it by its descriptor
 * (tur-owned-drop-word), as it frees a closure it owns
 * (Closure.owned_capture_mask).  So the lambda must be its only holder:
 *   - nothing in the `let` names the local after that one lambda, which is
 *     made once -- not under a loop, a `defer` or another lambda (two envs
 *     would hold it).  A use before it, `(vec-push! xs n)`, runs before the
 *     env exists; it must lend the local (the scope's own walk, with the
 *     lambda taken as given), and the elements must own nothing, so no
 *     borrow of one is left for a later use;
 *   - its body only lends it, and not as its result (the scope's own walk);
 *   - the env's usual checks (closure_container_capture_can_be_owned: no
 *     Drop instance on it, no inline C touching the env, a result that
 *     cannot view it).
 * A program that can resume a continuation twice frees nothing here
 * (cps_owned_drops_kept), as its colored bodies keep no drops. */
bool closure_container_capture_can_be_owned(const Expr *lam, const Binding *b);
typedef struct {
    const Binding *v;
    const Expr    *lam;
    bool           bad;
    int            rep;    /* under a loop, a defer or another lambda */
    uint32_t       n_pre;  /* names of the local before the lambda */
} OvEnvUd;
static void ov_env_walk(OvEnvUd *u, const Expr *x);
static bool ov_env_visit(const Expr *c, void *ud) {
    OvEnvUd *u = (OvEnvUd *)ud;
    ov_env_walk(u, c);
    return u->bad;
}
static bool ov_env_closure_captures(const struct Closure *c, const Binding *v) {
    for (uint32_t i = 0; c && i < c->n_captures; i++)
        if (c->captures[i] == v) return true;
    return false;
}
static void ov_env_walk(OvEnvUd *u, const Expr *x) {
    if (!x || u->bad) return;
    switch (x->kind) {
        case EX_VAR:
            if (x->as.var.binding == u->v) {
                if (u->lam) u->bad = true;
                else u->n_pre++;
            }
            return;
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            if (!c) { u->bad = true; return; }
            /* A lambda reaches the local only by capturing it. */
            if (!ov_env_closure_captures(c, u->v)) return;
            if (u->rep || u->lam) { u->bad = true; return; }
            u->lam = x;
            return;
        }
        case EX_FN_DEF:
            if (!x->as.fn_def_.fn || ov_env_closure_captures(x->as.fn_def_.fn->closure, u->v))
                u->bad = true;
            return;
        case EX_INLINE_C: {
            const InlineC *ic = x->as.inline_c_.inline_c;
            if (!ic) { u->bad = true; return; }
            for (uint8_t i = 0; i < ic->n_captures; i++)
                if (ic->captures[i] == u->v) { u->bad = true; return; }
            return;
        }
        case EX_DEFER:
            for (uint8_t i = 0; i < x->as.defer_.n_captures; i++)
                if (x->as.defer_.captures[i] == u->v) { u->bad = true; return; }
            u->rep++;
            ov_env_walk(u, x->as.defer_.body);
            u->rep--;
            return;
        case EX_WHILE:
            u->rep++;
            cps_visit_children(x, ov_env_visit, u);
            u->rep--;
            return;
        default:
            break;
    }
    cps_visit_children(x, ov_env_visit, u);
}
static bool ov_env_takes(Elab *e, Binding *v, const Expr *const *later, uint32_t nl,
                         const Expr *body) {
    if (!ov_is_container(&v->type) || v->is_mut || v->is_mut_cell || v->is_moved ||
        v->own_moved || v->owned_by_capture || v->is_global)
        return false;
    int64_t desc = ov_container_desc(&v->type, 1);
    if (!desc) return false;
    OvEnvUd u;
    memset(&u, 0, sizeof u);
    u.v = v;
    for (uint32_t j = 0; j < nl && !u.bad; j++) ov_env_walk(&u, later[j]);
    ov_env_walk(&u, body);
    if (u.bad || !u.lam) return false;
    struct Closure *c = u.lam->as.closure_.closure;
    uint32_t at = UINT32_MAX;
    for (uint32_t i = 0; i < c->n_captures; i++)
        if (c->captures[i] == v) at = i;
    if (at >= 32 || !c->fn || !c->fn->body) return false;
    if (!closure_container_capture_can_be_owned(u.lam, v)) return false;
    /* The uses before the lambda lend it. */
    if (u.n_pre) {
        if ((desc & 0xF8) != 0) return false;
        OvWalk pw;
        memset(&pw, 0, sizeof pw);
        pw.v = v;
        pw.env_lam = u.lam;
        bool pfreed = false;
        OvTentSet *pst = g_ov_tent;
        g_ov_tent = NULL;
        bool pok = ov_scope_walk(&pw, later, nl, body, /*body_value_free=*/false, &pfreed) &&
                   !pfreed && pw.n_sets == 0;
        g_ov_tent = pst;
        if (!pok) return false;
    }
    /* Its body lends it, and its result is not it. */
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    OvTentSet *st = g_ov_tent;
    g_ov_tent = NULL;
    bool ok = ov_ok(&w, c->fn->body, /*value_free=*/false) && !w.saw_free && !w.overflow;
    g_ov_tent = st;
    if (!ok) return false;
    Binding *dw = scope_lookup(&e->global, intern_cstr(e->st, "tur-owned-drop-word"));
    if (!dw || !dw->is_global) return false;
    /* (the interpreter frees nothing and has no `-o` twins: it records the
     * take, so ov_reach_walk counts what the compiled body would free) */
    if (g_interpret_mode) {
        v->owned_env_container = true;
        v->owned_env_desc = desc;
        return true;
    }
    experiment_warn_if_used("owned-containers");
    c->owned_capture_mask |= 1u << at;
    v->owned_by_capture = true;
    v->owned_env_container = true;
    v->owned_env_desc = desc;
    v->owned_env_dropw = dw;
    /* The env owns the container and its elements now, so what the body's
     * vec-set!, vec-drop-last!, mutmap-set! and mutmap-delete! replace or
     * remove is freed there, as a local's is (the walk above refused an
     * explicit free, and every other name of the local). */
    ov_param_elem_patch(e, v, NULL, 0, &v->type, c->fn->body);
    return true;
}

static Expr *ov_scope_drops(Elab *e, LetBinding *binds, uint32_t n_binds,
                            const bool *moved_during_init, Expr *body, Span span);
Expr *elab_owned_container_scope_drops(Elab *e, LetBinding *binds, uint32_t n_binds,
                                       const bool *moved_during_init, Expr *body,
                                       Span span) {
    if (!g_opt_owned_containers || !body || n_binds == 0) return body;
    /* (A drop built below elaborates `let`s of its own.) */
    const LetBinding *slb = g_ov_scope_lb, *sll = g_ov_later_lb;
    uint32_t snl = g_ov_scope_nl, sln = g_ov_later_n;
    g_ov_later_lb = NULL;
    g_ov_later_n = 0;
    Expr *r = ov_scope_drops(e, binds, n_binds, moved_during_init, body, span);
    g_ov_scope_lb = slb;
    g_ov_scope_nl = snl;
    g_ov_later_lb = sll;
    g_ov_later_n = sln;
    return r;
}
/* return-in-let-init-skips-earlier-drops: the `return`s of `x` (not a
 * lambda's own), for ov_owe_init_returns. */
typedef struct { Expr *rets[32]; uint32_t n; bool over; } OvInitRets;
static bool ov_init_rets_visit(const Expr *c, void *ud) {
    OvInitRets *r = (OvInitRets *)ud;
    if (c->kind == EX_CLOSURE) return false;
    if (c->kind == EX_RETURN) {
        if (r->n == 32) { r->over = true; return true; }
        r->rets[r->n++] = (Expr *)c;
    }
    return cps_visit_children(c, ov_init_rets_visit, ud);
}

/* return-in-let-init-skips-earlier-drops: `call` is run by each `return` of
 * the inits binds[from..to) (not a lambda's own) that does not hand over one
 * of `cap` (return_.owned_hands). */
static void ov_owe_returns_in(Elab *e, LetBinding *binds, uint32_t from, uint32_t to,
                              Binding *const *cap, uint32_t n_cap, Expr *call) {
    for (uint32_t j = from; j < to; j++) {
        OvInitRets r;
        r.n = 0;
        r.over = false;
        if (binds[j].init) (void)ov_init_rets_visit(binds[j].init, &r);
        if (r.over) return;
        for (uint32_t i = 0; i < r.n; i++) {
            bool hands = false;
            for (uint32_t h = 0; h < r.rets[i]->as.return_.n_owned_hands && !hands; h++)
                for (uint32_t c = 0; c < n_cap && !hands; c++)
                    hands = r.rets[i]->as.return_.owned_hands[h] == cap[c];
            if (!hands) elab_return_owe(e, r.rets[i], call);
        }
    }
}

/* return-in-let-init-skips-earlier-drops: the scope drop `d` of binds[k] is
 * pending only once the body runs (the do-emitter notes it for the body's
 * early exits), so a `return` from a later binding's init -- `(let [xs (make)
 * n (? (parse s))] ...)` -- left without it.  Each such `return` runs the same
 * call itself (return_.owed_drops), after its value is computed.  Not one
 * that hands binds[k] over (return_.owned_hands).  A drop that names a later
 * binding too -- what a struct handed on left behind (ov_leftover_drops), a
 * drop retargeted to a shadowing binding -- is owed only after that one is
 * bound. */
static void ov_owe_init_returns(Elab *e, LetBinding *binds, uint32_t n_binds, uint32_t k,
                                Expr *d) {
    if (!d || d->kind != EX_DEFER || !d->as.defer_.body || k + 1 >= n_binds) return;
    uint32_t from = k + 1;
    for (uint32_t c = 0; c < d->as.defer_.n_captures; c++)
        for (uint32_t m = k + 1; m < n_binds; m++)
            if (d->as.defer_.captures[c] == binds[m].binding && m + 1 > from) from = m + 1;
    Binding *cap[1] = { binds[k].binding };
    if (d->as.defer_.n_captures)
        ov_owe_returns_in(e, binds, from, n_binds, d->as.defer_.captures,
                          d->as.defer_.n_captures, d->as.defer_.body);
    else
        ov_owe_returns_in(e, binds, from, n_binds, cap, 1, d->as.defer_.body);
}

/* return-in-let-init-skips-earlier-drops: a struct local handed whole to a
 * later binding's rebuild (ov_struct_whole_xfer) still owns every container
 * before that binding's init runs, and drops none of them itself -- so a
 * `return` from an init in between, `(let [s (make) _ (? (check)) t (add s
 * 1)] ...)`, runs a drop of each container field of `s`.  Handed to the
 * `let`'s value, it owns them through every later init.  (Not in the
 * successor's own init: what part of it ran before the `return` is not
 * known here.) */
static void ov_owe_xfer_returns(Elab *e, LetBinding *binds, uint32_t n_binds, uint32_t k,
                                Binding *succ, bool to_value, Span sp) {
    Binding *v = binds[k].binding;
    const AdtDef *def = ov_byval_struct(&v->type);
    if (!def || k + 1 >= n_binds) return;
    uint32_t upto = n_binds;
    if (!to_value) {
        if (!succ) return;
        upto = k + 1;
        while (upto < n_binds && binds[upto].binding != succ) upto++;
        if (upto == n_binds) return;
    }
    /* Any `return` in between at all?  (The drops are elaborated only then.) */
    bool any = false;
    for (uint32_t j = k + 1; j < upto && !any; j++) {
        OvInitRets r;
        r.n = 0;
        r.over = false;
        if (binds[j].init) (void)ov_init_rets_visit(binds[j].init, &r);
        any = r.n > 0;
    }
    if (!any) return;
    Arena *a = e->arena;
    const CtorDef *cd = def->ctors[0];
    Binding *to = binding_new(e, intern_cstr(e->st, "__ov_xfer_old"), v->type, false, false, sp);
    Scope tmp;
    scope_init(&tmp, e->scope);
    scope_add(&tmp, to);
    Scope *saved = e->scope;
    e->scope = &tmp;
    for (uint32_t fi = 0; fi < cd->n_fields; fi++) {
        OvKind k2;
        if (!ov_struct_field_container(def, fi, &k2)) continue;
        const Type *ft = cd->fields[fi].full_type;
        bool cl = false;
        OvKind k3;
        (void)ov_drop_eligible(ft, &k3, &cl);
        OvCformUd ud = { to, cd->fields[fi].name };
        Form *f = ov_drop_form(e, ov_cform_target, &ud, k2, cl, ov_elem_desc(ft),
                               ov_mm_boxed_vals(ft), sp);
        bool sb = g_ov_building_drop;
        g_ov_building_drop = true;
        Expr *x = f ? elab_form(e, f) : NULL;
        g_ov_building_drop = sb;
        if (!x) continue;
        OvRetarget r1 = { to, v };
        ov_retarget_visit(x, &r1);
        ov_owe_returns_in(e, binds, k + 1, upto, &v, 1, x);
    }
    e->scope = saved;
    scope_free(&tmp);
    (void)a;
}

static Expr *ov_scope_drops(Elab *e, LetBinding *binds, uint32_t n_binds,
                            const bool *moved_during_init, Expr *body, Span span) {
    /* The frees are the compiled program's and the JIT's.  The interpreter
     * tracks and sweeps its collections itself (plan, "Three engines"), and a
     * trailing drop takes a multi-shot handler off its work-stack path. */
    if (g_interpret_mode) {
        /* No drops, but the same hand-offs, so R1 and the rebuild
         * inference answer the same on every engine. */
        for (uint32_t k = 0; k < n_binds; k++) {
            g_ov_scope_lb = binds + k + 1;
            g_ov_scope_nl = n_binds - k - 1;
            Binding *v = binds[k].binding;
            if (!v || !v->name || v->is_global || !ov_cstruct_elem(&v->type) ||
                n_binds - k - 1 > 64)
                continue;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t j = k + 1; j < n_binds; j++) later[nl++] = binds[j].init;
            g_ov_cur_fn = e->current_fn_name;
            if (ov_scope_has_tail_use(v, body)) continue;
            g_ov_later_lb = binds + k + 1;
            g_ov_later_n = n_binds - k - 1;
            ov_struct_whole_xfer(v, binds[k].init, later, nl, body, NULL, NULL, false);
            g_ov_later_lb = NULL;
            g_ov_later_n = 0;
        }
        /* ...and the same take hand-offs (ov_take_check), so a match arm's
         * container is fresh on every engine. */
        for (uint32_t k = 0; k < n_binds; k++) {
            g_ov_scope_lb = binds + k + 1;
            g_ov_scope_nl = n_binds - k - 1;
            Binding *v = binds[k].binding;
            if (!v || !v->name || v->is_global || n_binds - k - 1 > 64) continue;
            bool optc_local = ov_optc_inner(&v->type, NULL);
            if (!optc_local && !ov_csum_local_type(&v->type)) continue;
            if ((moved_during_init && moved_during_init[k]) || v->is_moved || v->is_mut)
                continue;
            if (optc_local ? !ov_optc_fresh(binds[k].init, 0) : !ov_csum_fresh(binds[k].init, 0))
                continue;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t j = k + 1; j < n_binds; j++) later[nl++] = binds[j].init;
            g_ov_cur_fn = e->current_fn_name;
            if (ov_scope_has_tail_use(v, body)) continue;
            bool freed = false;
            OvTentSet tent;
            tent.n = 0;
            g_ov_tent = &tent;
            bool sok = ov_scope_ok(v, later, nl, body, /*body_value_free=*/false, &freed);
            g_ov_tent = NULL;
            if (sok || freed) continue;
            OvTake h;
            if (ov_take_check(v, later, nl, &body, &h)) v->owned_take_handoff = true;
        }
        /* ...and the same env takes (ov_env_takes, marking only), so a read
         * held across a call that may re-enter the lambda is refused on
         * every engine (ov_reach_walk). */
        for (uint32_t k = 0; k < n_binds; k++) {
            Binding *v = binds[k].binding;
            if (!v || !v->name || v->is_global || n_binds - k - 1 > 64) continue;
            if ((moved_during_init && moved_during_init[k]) || !ov_is_container(&v->type))
                continue;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t j = k + 1; j < n_binds; j++) later[nl++] = binds[j].init;
            g_ov_cur_fn = e->current_fn_name;
            if (ov_scope_has_tail_use_later(v, binds + k + 1, nl, body)) continue;
            (void)ov_env_takes(e, v, later, nl, body);
        }
        return body;
    }
    Expr *drops[16];
    uint32_t n_drops = 0;
    /* Which binding each drop is for (ov_owe_init_returns): the drops an
     * iteration adds are its binding's. */
    uint32_t drop_k[16];
    uint32_t own_from = 0, k_last = 0;
    for (uint32_t k = 0; k < n_binds && n_drops < 16; k++) {
        for (; own_from < n_drops; own_from++) drop_k[own_from] = k_last;
        k_last = k;
        g_ov_later_lb = NULL;
        g_ov_later_n = 0;
        g_ov_scope_lb = binds + k + 1;
        g_ov_scope_nl = n_binds - k - 1;
        Binding *v = binds[k].binding;
        if (!v || !v->name || v->is_global) continue;
        /* P5: an optional container local, `(Option (Vec int))`, from a
         * fresh source -- `(Some C)` of a fresh container, `None`, or a call
         * of a function that builds one -- is dropped at scope exit like the
         * container: each `match` arm's binder is the handle. */
        bool optc_local = ov_optc_inner(&v->type, NULL);
        bool csum_local = !optc_local && ov_csum_local_type(&v->type);
        /* (A recursive sum of containers, ov_dsum_def's: its nodes are walked
         * by tur-owned-sum-walk, the first one too.) */
        bool dsum_local = !optc_local && !csum_local && ov_dsum_def(&v->type);
        if (optc_local || csum_local || dsum_local) {
            /* (A sum is move-only: handed by value to a function that lends
             * it, it reads as moved.  The walk below admits only the lends --
             * and for a deep sum elab_owned_param_lent_dsum keeps the callee
             * from discharging it.) */
            if ((moved_during_init && moved_during_init[k]) || v->is_mut)
                continue;
            if (optc_local  ? !ov_optc_fresh(binds[k].init, 0)
                : dsum_local ? !ov_dsum_fresh(binds[k].init) &&
                                   !ov_dsum_fresh_over_locals(binds, n_binds, k, body)
                             : !ov_csum_fresh(binds[k].init, 0))
                continue;
            const Expr *later[64];
            uint32_t nl = 0;
            bool fits = true;
            for (uint32_t j = k + 1; j < n_binds; j++) {
                if (nl == 64) { fits = false; break; }
                later[nl++] = binds[j].init;
            }
            if (!fits) continue;
            g_ov_cur_fn = e->current_fn_name;
            /* (A later binding of a call that hands it back is it.) */
            g_ov_later_lb = binds + k + 1;
            g_ov_later_n = nl;
            /* (Over a backedge the drop fires before the jump, or the emitter
             * strips it: tco_owned_arg_safe, tco_strip_owned_drops.) */
            if (ov_scope_has_tail_use_later(v, binds + k + 1, nl, body))
                continue;
            bool freed = false;
            OvTentSet tent;
            tent.n = 0;
            g_ov_tent = &tent;
            bool sok = ov_scope_ok(v, later, nl, body, /*body_value_free=*/false, &freed);
            g_ov_tent = NULL;
            if (!sok || freed) {
                /* An arm that hands out a container it binds: each other
                 * leaf drops it (ov_take_handoff). */
                if (!freed) (void)ov_take_handoff(e, v, later, nl, &body, optc_local, span);
                continue;
            }
            Binding *named = ov_drop_name_target(e, v);
            if (!named) continue;
            experiment_warn_if_used("owned-containers");
            bool saved = g_ov_building_drop;
            g_ov_building_drop = true;
            g_ov_csum_free_local = true;
            /* (A deep sum lent by value reads as moved: the walk's reference
             * is the scope's own, not a use after the move.) */
            bool was_moved = named->is_moved;
            Span moved_at = named->moved_at;
            named->is_moved = false;
            Expr *call = elab_form(e, optc_local
                                          ? ov_optc_free_named(e, &v->type, v->name->name, span)
                                      : dsum_local
                                          ? ov_dsum_free_named(e, v->name->name, span)
                                          : ov_csum_free_named(e, &v->type, v->name->name, 0,
                                                               span));
            named->is_moved = was_moved;
            named->moved_at = moved_at;
            g_ov_csum_free_local = false;
            g_ov_building_drop = saved;
            if (!call) continue;
            if (named != v) {
                OvRetarget r = { named, v };
                ov_retarget_visit(call, &r);
            }
            if (dsum_local) v->owned_dsum_walked = true;
            drops[n_drops] = ov_drop_defer(e, call, span);
            ov_tent_register(e, drops[n_drops], &tent);
            n_drops++;
            continue;
        }
        bool container = ov_is_container(&v->type);
        if (!container && !ov_struct_has_container(&v->type) &&
            !ov_struct_has_nested_container(&v->type))
            continue;
        experiment_warn_if_used("owned-containers");
        /* A struct local handed whole to a function is moved in the base
         * language; the field walk below accepts that only for a parameter
         * the callee lends (owned_struct_lend_mask), so its containers are
         * still this scope's.  Every other move fails the walk. */
        if (moved_during_init && moved_during_init[k] && container) continue;
        /* Moved by an explicit free alone (the walk below then sees the
         * free and nothing that lets the handle leave): no scope drop, but
         * the free drops the elements.  (A rename is no move: the walk
         * follows it -- ov_moved_by_alias.) */
        bool moved = v->is_moved;
        if (moved && container && ov_moved_by_alias(v, binds + k + 1, n_binds - k - 1, body))
            moved = false;
        const Expr *later[64];
        uint32_t nl = 0;
        bool fits = true;
        for (uint32_t j = k + 1; j < n_binds; j++) {
            if (nl == 64) { fits = false; break; }
            later[nl++] = binds[j].init;
        }
        if (!fits) continue;
        /* P5: a `^mut` local each of whose moves the next statement re-makes
         * -- `(vec-push! out cur) (set! cur (vec-new))` -- still owns a
         * container at the scope's end (the walk checks each pair).  A reset
         * a few statements on is moved up first, where that changes nothing
         * the program computes (ov_reinit_hoist). */
        if (container && ov_mut_set_type(v)) ov_reinit_hoist(v, later, nl, body);
        bool reinit = moved && container && ov_mut_set_type(v) &&
                      ov_moves_all_reinit(v, later, nl, body);
        if (reinit) moved = false;
        g_ov_cur_fn = e->current_fn_name;
        if (container ? ov_scope_has_tail_use_later(v, binds + k + 1, nl, body)
                      : ov_scope_has_tail_use(v, body))
            continue;
        if (!container) {
            /* P5: a `^mut` struct local reassigned with `set!`. */
            if (ov_mut_struct_local(e, v, binds[k].init, later, nl, body, drops, &n_drops, 16,
                                    span))
                continue;
            /* P5: a struct local that owns the fresh containers its
             * constructor was handed drops them with it. */
            /* A fresh struct rebuilt right in the init, `(spawn (world-new)
             * 1)`: what the rebuild replaced of it is freed. */
            (void)ov_rebuild_leftovers(e, &binds[k].init, NULL, 0, span);
            g_ov_later_lb = binds + k + 1;
            g_ov_later_n = n_binds - k - 1;
            bool handed = false;
            uint32_t nsd = ov_struct_field_drops(e, v, binds[k].init, later, nl, &body,
                                                 drops + n_drops, 16 - n_drops, span, &handed);
            n_drops += nsd;
            if (nsd == 0 && !handed) {
                Binding *succ = NULL;
                bool to_value = false;
                /* (its locals' walks are their own, not v's successors') */
                const LetBinding *slb = g_ov_later_lb;
                uint32_t sln = g_ov_later_n;
                g_ov_later_lb = NULL;
                g_ov_later_n = 0;
                bool ovl = ov_struct_fresh_over_locals(binds, n_binds, k, body);
                g_ov_later_lb = slb;
                g_ov_later_n = sln;
                ov_struct_whole_xfer(v, binds[k].init, later, nl, body, &succ, &to_value, ovl);
                /* Handed on to the `let`'s value: what that value does not
                 * hold of it is freed there. */
                if (v->owned_whole_xfer && to_value)
                    (void)ov_rebuild_leftovers(e, ov_value_struct_slot(&body), v, 0, span);
                /* Its containers are owned until it hands them on, so a
                 * discard through a field frees what it replaces. */
                if (v->owned_whole_xfer) {
                    const AdtDef *xd = ov_byval_struct(&v->type);
                    for (uint32_t fi = 0; xd && fi < xd->ctors[0]->n_fields; fi++) {
                        OvKind fk;
                        if (ov_struct_field_container(xd, fi, &fk))
                            ov_field_elem_patch(e, v, xd, fi, later, nl, body);
                    }
                }
                if (succ && n_drops < 16)
                    n_drops += ov_xfer_leftover_drops(e, v, succ, drops + n_drops,
                                                      16 - n_drops, span);
                if (v->owned_whole_xfer)
                    ov_owe_xfer_returns(e, binds, n_binds, k, succ, to_value, span);
            }
            g_ov_later_lb = NULL;
            g_ov_later_n = 0;
            if (moved || (moved_during_init && moved_during_init[k]))
                ov_struct_moved_fnfields(v, later, nl, body);
            continue;
        }
        /* P2's drop of closure elements, for the containers it is sound for
         * so far: a local Vec or MutableMap the walk below proves stays in
         * its `let`, whose closure elements every way in and out of is
         * checked (R1 moves, R2 borrows, P4's generic copies).  An explicit
         * free, a field or a global keep today's behaviour. */
        OvKind kind;
        bool closures;
        g_ov_open_elab = e;
        bool elig = ov_drop_eligible(&v->type, &kind, &closures);
        g_ov_open_elab = NULL;
        if (!elig) continue;
        if (!owned_vec_init_is_fresh(binds[k].init)) continue;
        /* (A later binding of a call that hands it back is it.) */
        g_ov_later_lb = binds + k + 1;
        g_ov_later_n = nl;
        bool freed = false;
        OvTentSet tent;
        tent.n = 0;
        g_ov_tent = &tent;
        Expr *sets[OV_MAX_ALIAS];
        uint32_t n_sets = 0;
        /* P5: an early `return` may hand it to the function's value. */
        OvRetHands rh;
        rh.n = 0;
        g_ov_ret_hands = moved ? NULL : &rh;
        OvReinitOut ro;
        memset(&ro, 0, sizeof ro);
        g_ov_reinit_out = &ro;
        bool sok = ov_scope_ok_sets(v, later, nl, body, /*body_value_free=*/false, &freed,
                                    sets, &n_sets);
        g_ov_reinit_out = NULL;
        g_ov_ret_hands = NULL;
        g_ov_tent = NULL;
        /* (each move must have been walked as a pair) */
        if (sok && reinit && ro.n != v->owned_n_moves) continue;
        int64_t edesc = ov_elem_desc(&v->type);
        bool mmbox = ov_mm_boxed_vals(&v->type);
        if (!sok) {
            /* P5: a local one leaf of the value hands on, dropped on the
             * others. */
            if (!moved && ov_cond_handoff(e, v, later, nl, &body, kind, closures, edesc, mmbox,
                                          span))
                continue;
            /* P5: a local the value hands on on every leaf, dropped by each
             * `return` that leaves without it. */
            if (!moved && ov_ret_drops(e, v, later, nl, &body, kind, closures, edesc, mmbox,
                                       span))
                continue;
            /* P5: a local moved on some paths only, dropped on the others. */
            if (ov_move_handoff(e, v, later, nl, &body, kind, closures, edesc, mmbox, span))
                continue;
            /* P5: a lambda that captures it takes it out of the scope, and
             * its env owns it (ov_env_takes). */
            if (!moved && ov_env_takes(e, v, later, nl, body)) continue;
            /* P5: a `^mut` local the `let` hands on as its value -- no drop
             * here, but each `set!` of it frees what it replaces, so what the
             * `let` yields is the one container left. */
            memset(&ro, 0, sizeof ro);
            g_ov_reinit_out = &ro;
            bool vok = ov_mut_set_type(v) && !moved &&
                       ov_scope_ok_sets(v, later, nl, body, /*body_value_free=*/true, &freed,
                                        sets, &n_sets);
            g_ov_reinit_out = NULL;
            if (vok && !freed && (!reinit || ro.n == v->owned_n_moves)) {
                for (uint32_t i = 0; i < n_sets; i++)
                    ov_mut_set_patch(e, sets[i], v, kind, closures, edesc, mmbox);
                (void)ov_reinit_cond_patch(e, v, ro.cond, ro.n_cond, kind, closures, edesc,
                                           mmbox, NULL, span);
            }
            /* ...or a local this `let` ends by handing to an outer one. */
            ov_note_set_from_local(v, later, nl, body);
            continue;
        }
        /* A `set!` the walk took beside an explicit free, or beside a lend
         * still tentative, is left as it was: no drop. */
        if (n_sets && (freed || tent.n || moved)) continue;
        if (moved && !freed) continue;
        /* An explicit free in the scope is the program's own drop: a
         * tentative lend before it is not one this scope can take back. */
        if (freed && tent.n) continue;
        if ((closures || edesc || mmbox) && (kind == OC_VEC || kind == OC_MUTMAP)) {
            OvElemPatch ep;
            memset(&ep, 0, sizeof ep);
            ep.e = e;
            ep.arena = e->arena;
            ep.vec_owned = closures ? 4 : ov_elem_desc_bits(edesc);
            ep.mm_owned = closures ? 1 : mmbox ? 2 : ov_elem_desc_bits(edesc);
            ep.al[ep.n++] = v;
            for (uint32_t j = 0; j < nl; j++) ov_elem_patch(&ep, (Expr *)later[j]);
            ov_elem_patch(&ep, body);
        }
        if (freed) continue;
        /* The drop is elaborated by name.  When a later binding of the same
         * let shadows this one -- `(let [m (map-new) m (map-assoc m 1 2)] ..)`,
         * the persistent maps' usual spelling -- it is elaborated against
         * that binding (the same type, not moved) and retargeted. */
        Binding *named = ov_drop_name_target(e, v);
        if (!named) continue;
        /* A `return` that hands it over names `v`; the drop must too. */
        if (rh.n && (named != v || n_sets || tent.n || ro.n_cond)) continue;
        Expr *call = ov_drop_call(e, v, NULL, kind, closures, edesc, mmbox, span);
        if (!call) continue;
        if (named != v) {
            OvRetarget r = { named, v };
            ov_retarget_visit(call, &r);
        }
        drops[n_drops] = ov_drop_defer(e, call, span);
        ov_tent_register(e, drops[n_drops], &tent);
        n_drops++;
        for (uint32_t i = 0; i < rh.n; i++) ov_ret_note_hand(e, rh.rets[i], v);
        for (uint32_t i = 0; i < n_sets; i++)
            ov_mut_set_patch(e, sets[i], v, kind, closures, edesc, mmbox);
        (void)ov_reinit_cond_patch(e, v, ro.cond, ro.n_cond, kind, closures, edesc, mmbox,
                                   &tent, span);
    }
    g_ov_later_lb = NULL;
    g_ov_later_n = 0;
    for (; own_from < n_drops; own_from++) drop_k[own_from] = k_last;
    for (uint32_t i = 0; i < n_drops; i++)
        ov_owe_init_returns(e, binds, n_binds, drop_k[i], drops[i]);
    /* A fresh struct rebuilt right in the `let`'s value, `(spawn
     * (world-new) 1)`: what the rebuild replaced of it is freed. */
    ov_leaf_leftovers(e, &body, 0, span);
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

/* P5: a function whose value rebuilds a fresh struct right there,
 * `(spawn (spawn (world-new) 1) 2)`, frees what each rebuild replaced of
 * it (ov_rebuild_leftovers).  The body as it should be stored. */
static void ov_free_discarded(Elab *e, Expr *x, int d);
Expr *elab_owned_fn_value_leftovers(Elab *e, const Binding *fn, Expr *body) {
    if (!g_opt_owned_containers || g_interpret_mode || !e || !body) return body;
    g_ov_self_fn = fn;
    ov_leaf_leftovers(e, &body, 0, body->span);
    g_ov_self_fn = NULL;
    ov_free_discarded(e, body, 0);
    return body;
}

/* ------------------------------------------------------------------------- *
 * R2: a read borrows
 * ------------------------------------------------------------------------- *
 *
 * `vec-get` of an OWNING element -- a closure, for now -- hands out the
 * element's own handle, usable while the container holds it.  So under the
 * flag (elab_owned_check_reads, once per defn body, its lambdas included):
 *
 *   - the read may be called (`((vec-get v 0) x)`), bound by `let`, passed
 *     to a parameter that only calls it (nonretain_param_mask, or ^borrow),
 *     or discarded -- anything else keeps it: TUR-E0720;
 *   - a `let`-bound read obeys the same rules through its name, and may not
 *     be used after an operation that drops or replaces an element of the
 *     container it was read from (evaluation order, both arms of a branch,
 *     two turns of a loop);
 *   - in `((vec-get v 0) args...)` the arguments, evaluated after the read,
 *     may not drop or replace one of v's elements.
 *
 * "Drops or replaces" (ov_may_drop_elems): a call to vec-set!, vec-pop!,
 * vec-drop-last!, vec-free, vec-remove! or vec-replace! on the container (or
 * a local bound to it), the container handed to a callee that may do one
 * (an inline-C callee other than a `#reads` frame or vec-push!, a Turmeric
 * callee without the inferred owned_vec_keeps_elems_mask bit, an indirect
 * callee), or a lambda that captures it.  A container that is not a local or
 * a parameter -- a field, a global -- is P6's (a place the running code can
 * reach); for it, only an explicit drop operation counts.
 */

/* Noting mode: the same walks over a read of a TYPE-VARIABLE element in a
 * generic body, where keeping it is harmless for a scalar instance and a
 * second holder for a closure one -- so instead of an error the function is
 * recorded as a copier (ov_note_copier) and a call that makes the variable
 * a closure is refused. */
static bool g_ov_note_mode;

static void ov_r2_report(const Expr *at, const char *what, const char *why) {
    if (g_ov_note_mode) { ov_note_copier(g_ov_cur_fn); return; }
    diag_emit_with_code(DIAG_ERROR, at->span, TUR_E0720_ELEMENT_BORROW_KEPT,
                        "%s borrows a container's element, so it cannot be %s; "
                        "take the element out with vec-pop!, vec-remove!, "
                        "vec-replace! or mutmap-take!, or share it with rc<T>",
                        what, why);
}

/* The container of a borrowed read `x` -- `(vec-get c i)` of an owning
 * element, under the wrappers a function value read out of a type-variable
 * slot gets -- or NULL when `x` is not one. */
static const Expr *ov_macro_value(const Expr *x);

/* P7: a getter of a container field of its one `^borrow` parameter,
 * `(defn tag-of [^borrow o : H] : (Vec int) (.tag o))`: a call of it is that
 * field of its argument, `(tag-of (vec-get g i))` the same borrow as `(.
 * (vec-get g i) tag)` (ov_read_container), and `(tag-of o)` of a struct
 * local the same view of it as `(.tag o)` (ov_is_v_var, ov_ok).  The
 * getter's field read, or NULL.  (One parameter: a borrow's other arguments
 * would run while it is live, unwalked.) */
static const Expr *ov_projection_body_k(const Expr *c, bool part);
static const Expr *ov_projection_body(const Expr *c) {
    return ov_projection_body_k(c, false);
}

/* P5: a getter of an inline part of its one parameter, `(defn inn-of [o :
 * Outer] : Inner (.inn o))`, a part holding containers: a call of it is the
 * read `(.inn o)` of its argument, a step of a field chain (ov_sv_chain), on
 * the same terms as a container field's getter above.  Its field read, or
 * NULL. */
static const Expr *ov_part_projection_body(const Expr *c) {
    return ov_projection_body_k(c, true);
}

static const Expr *ov_projection_body_k(const Expr *c, bool part) {
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || c->as.call_.ctor ||
        c->as.call_.n_args != 1 || !call_dispatch_is_static(c))
        return NULL;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global || fb->body_is_inline_c) return NULL;
    const FnDef *fd = fb->source_fn_def;
    if (!fd || !fd->body || fd->n_params != 1 || !fd->params[0]) return NULL;
    const Binding *p = fd->params[0];
    /* One taking its struct by value, `(defn tag-of [o : H] (.tag o))`, is the
     * same read: the callee frees nothing of a struct it is handed (a caller
     * handing one over just gives the rest up), so the caller's walks may
     * keep owning it -- for a struct of plain values, containers and inline
     * parts of them, whose by-value hand-off the base language frees nothing
     * of either (ov_cstruct_part_fields: no closure, optional or sum). */
    if (!p->is_borrow) {
        const AdtDef *pd = ov_byval_struct(&p->type);
        if (p->is_mut || p->is_mut_cell || p->is_linear || p->type.kind != TY_ADT || !pd ||
            !ov_cstruct_part_fields(pd, 0))
            return NULL;
    }
    const Expr *b = ov_peel(fd->body);
    while (b && b->kind == EX_DO && b->as.do_.n == 1) b = ov_peel(b->as.do_.items[0]);
    if (!ov_cstruct_elem(&p->type)) return NULL;
    /* ...or a getter's call over it, `(defn keep [o : H] (tag-of o))`: the
     * same field, of the same struct type. */
    static int s_depth;
    if (b && b->kind == EX_CALL && s_depth < 4 && b->as.call_.n_args == 1 &&
        ov_byval_struct(&b->as.call_.args[0]->type) == ov_byval_struct(&p->type)) {
        const Expr *a = ov_peel(b->as.call_.args[0]);
        if (!a || a->kind != EX_VAR || a->as.var.binding != p) return NULL;
        s_depth++;
        const Expr *g = ov_projection_body_k(b, part);
        s_depth--;
        return g;
    }
    if (!b || b->kind != EX_GET_FIELD) return NULL;
    if (part) {
        const AdtDef *sd = ov_byval_struct(&p->type);
        const AdtDef *pd = ov_byval_struct(&b->type);
        uint32_t fi = b->as.get_field_.field_idx;
        if (!sd || !pd || ov_field_boxed(sd, fi) || ov_field_part(sd, fi, 1) != pd ||
            !(ov_struct_has_container(&b->type) || ov_def_has_nested_container(pd)))
            return NULL;
    } else if (!ov_is_container(&b->type)) {
        return NULL;
    }
    const Expr *se = ov_peel(b->as.get_field_.struct_expr);
    if (!se || se->kind != EX_VAR || se->as.var.binding != p) return NULL;
    return b;
}

/* The parameter's index + 1 (1) for such a getter, or 0. */
static uint32_t ov_projection_param(const Expr *c) {
    /* (a getter of a part too, `(binn (vec-get g i))`: the element's part,
     * a borrow of the same element, as `(.inn (vec-get g i))` is) */
    return (ov_projection_body(c) || ov_part_projection_body(c)) ? 1 : 0;
}

/* P7: `p` is a container (or closure) field of a struct of containers,
 * `(. r items)` -- or an inline part of one that holds containers, `(. r
 * inn)`: a copy of the part shares them with the element, so a read of it
 * borrows the same element (its `vec-set!` frees them under the copy). */
static bool ov_cstruct_field_of(const Expr *p) {
    if (!p || p->kind != EX_GET_FIELD || !p->as.get_field_.struct_expr ||
        !ov_cstruct_elem(&p->as.get_field_.struct_expr->type))
        return false;
    if (ov_is_container(&p->type) || ov_owning_type(&p->type)) return true;
    const AdtDef *sd = ov_byval_struct(&p->as.get_field_.struct_expr->type);
    const AdtDef *pd = ov_byval_struct(&p->type);
    uint32_t fi = p->as.get_field_.field_idx;
    return sd && pd && !ov_field_boxed(sd, fi) && ov_field_part(sd, fi, 1) == pd &&
           ov_cstruct_elem(&p->type);
}

/* P7: the read under the interpreter's hoist of a field read's operand --
 * `(let [__ctlhoist (vec-get rows i)] (. __ctlhoist items))`, a container
 * field of the read -- or NULL. */
static const Expr *ov_hoisted_field_read(const Expr *p) {
    if (!p || p->kind != EX_LET || p->as.let_.n != 1 || !p->as.let_.bindings[0].binding)
        return NULL;
    const Expr *b = ov_peel(p->as.let_.body);
    if (!ov_cstruct_field_of(b)) return NULL;
    const Expr *se = ov_peel(b->as.get_field_.struct_expr);
    return (se && se->kind == EX_VAR && se->as.var.binding == p->as.let_.bindings[0].binding)
               ? p->as.let_.bindings[0].init : NULL;
}

static const Expr *ov_read_container(const Expr *x) {
    const Expr *p = ov_peel_fn_arg(x);
    /* A read of a place whose later argument runs code is counted:
     * `(do (enter ID) (defer (leave ID)) (mutmap-get g (hash k) k))`. */
    if (p && ov_counted_wrapper(p)) return ov_read_container(p->as.do_.items[p->as.do_.n - 1]);
    /* P7: a container field of a read of a struct of containers is that
     * element's container, a borrow of the same element:
     * `(. (vec-get rows i) items)`. */
    if (p && p->kind == EX_GET_FIELD && ov_cstruct_field_of(p))
        return ov_read_container(ov_macro_value(p->as.get_field_.struct_expr));
    if (ov_hoisted_field_read(p))
        return ov_read_container(ov_macro_value(ov_hoisted_field_read(p)));
    if (ov_projection_param(p)) return ov_read_container(ov_macro_value(p->as.call_.args[0]));
    if (!p || p->kind != EX_CALL || p->as.call_.fn_expr || p->as.call_.n_args < 1)
        return NULL;
    int ra = ov_call_read_arg(p);
    if (ra < 0) return NULL;
    if (!ov_owning_elem_type(&x->type) && !ov_owning_elem_type(&p->type)) return NULL;
    const Expr *c = ov_peel(p->as.call_.args[ra]);
    /* map-get wraps the map in its typed identity, tur-map-kcheck. */
    if (c && c->kind == EX_CALL && !c->as.call_.fn_expr && !c->as.call_.ctor &&
        call_dispatch_is_static(c)) {
        uint32_t k = ov_identity_param(c->as.call_.fn_binding);
        if (k && k - 1 < c->as.call_.n_args) c = ov_peel(c->as.call_.args[k - 1]);
    }
    return c;
}

/* The value positions of a `let` initialiser (through `if`, `match`, `do`
 * and `let`): when at least one is a borrowed read and every other is an
 * owner (a fresh closure, a named function), the local is a borrow --
 * `(let [g (if c (vec-get v 0) zero)] ...)`.  Sets *cont to the container
 * of the first read found (NULL is fine: an unknown container).  Returns
 * 1 for a borrow, 0 for no read at all, -1 for a read mixed with a value
 * that is neither. */
static int ov_init_reads(const Expr *x, const Expr **cont, int depth) {
    if (!x || depth > 32) return -1;
    const Expr *c = ov_read_container(x);
    if (c) {
        if (!*cont) *cont = c;
        return 1;
    }
    x = ov_peel_fn_arg(x);
    if (!x) return -1;
    switch (x->kind) {
        case EX_IF: {
            int a = ov_init_reads(x->as.if_.then_, cont, depth + 1);
            int b = x->as.if_.else_or_null
                        ? ov_init_reads(x->as.if_.else_or_null, cont, depth + 1) : 0;
            if (a < 0 || b < 0) return -1;
            return (a || b) ? 1 : 0;
        }
        case EX_MATCH: {
            int any = 0;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                int r = ov_init_reads(x->as.match_.arms[i].body, cont, depth + 1);
                if (r < 0) return -1;
                any |= r;
            }
            return any;
        }
        case EX_DO: {
            uint32_t n = ov_do_value_items(x);
            return n ? ov_init_reads(x->as.do_.items[n - 1], cont, depth + 1) : 0;
        }
        case EX_LET:
            return ov_init_reads(x->as.let_.body, cont, depth + 1);
        default:
            /* Not a read: fine when it is an owner (or not a closure at
             * all); a mix with anything else is not something R2 can name. */
            return 0;
    }
}

/* The container a `let` local initialised from `init` borrows from, when it
 * is a borrow (see ov_init_reads); *is_read says whether it is one. */
static const Expr *ov_init_borrow(const Expr *init, bool *is_read) {
    const Expr *cont = NULL;
    int r = ov_init_reads(init, &cont, 0);
    *is_read = (r == 1);
    return cont;
}

static const Binding *ov_container_binding(const Expr *c) {
    c = ov_peel(c);
    if (!c || c->kind != EX_VAR || !c->as.var.binding) return NULL;
    const Binding *b = c->as.var.binding;
    return b->is_global ? NULL : b;
}

void elab_owned_note_let_init(Binding *b, const Expr *init) {
    if (!g_opt_owned_containers || !b || !init) return;
    b->owned_init = init;
    /* P6: the value a `set!` of a place is rewritten to bind first. */
    if (g_ov_place_set_target && ov_sym_is(b->name, "__ov_place_new"))
        (void)elab_owned_check_place_value(g_ov_place_set_target, init);
    /* P7: a deep sum place's push depth, which R1 of the value bound just
     * before found (ov_dsum_place_value_ok). */
    if (g_ov_place_set_target && g_ov_place_set_target->owned_place_kind == OV_DSUM_PLACE &&
        ov_sym_is(b->name, "__ov_place_d") && init->kind == EX_INT_LIT)
        ((Expr *)init)->as.i = g_ov_dsum_depth;
    /* P7: the value a field store's rewrite binds first, which the store's
     * check reads (elab_owned_check_field_value). */
    if (ov_sym_is(b->name, "__ov_fs_new") &&
        (ov_optc_inner(&b->type, NULL) || ov_csum_def(&b->type)))
        b->owned_optc_init = init;
    if (b->type.kind == TY_TYVAR && ov_is_tyvar_read(ov_peel_fn_arg(init)))
        b->owned_tyvar_read = true;
    {
        const Expr *pi = ov_peel_fn_arg(init);
        /* A `(fn ...)` parameter is typed as its { env, fn } carrier
         * (is_poly_fn, the fn type in poly_type); an alias of one is the
         * same closure too (P6, the parameter box). */
        if (pi && pi->kind == EX_VAR && pi->as.var.binding &&
            !pi->as.var.binding->is_global && pi->as.var.binding != b &&
            (ov_owning_type(&b->type) || ov_owning_type(&pi->type) ||
             pi->as.var.binding->is_poly_fn ||
             /* P7: a container, a glued sum or a struct of containers: moving
              * the alias (`(let [b a] (vec-push! outer b))`, or the alias a
              * vec-set! binds its value to) moves the local it is too, so a
              * later use of that one is a use after the move. */
             ov_is_container(&b->type) || ov_glue_type(&b->type)))
            b->owned_alias_of = pi->as.var.binding;
        /* P7: a `let` of a container field of a struct local shares what the
         * struct holds, so the struct may not move into a container. */
        if (pi && pi->kind == EX_GET_FIELD &&
            (ov_is_container(&pi->type) ||
             (ov_owning_type(&pi->type) && pi->as.get_field_.struct_expr &&
              ov_cstruct_elem(&pi->as.get_field_.struct_expr->type)) ||
             /* P7: a nested part of containers, `(.inn o)` -- and down a
              * chain of field reads, `(.ys (.inn o))`, to the local. */
             ov_nested_part(&pi->type, 1))) {
            const Expr *se = ov_peel(pi->as.get_field_.struct_expr);
            for (int g = 0; se && se->kind == EX_GET_FIELD && g < 8; g++)
                se = ov_peel(se->as.get_field_.struct_expr);
            if (se && se->kind == EX_VAR && se->as.var.binding &&
                !se->as.var.binding->is_global)
                se->as.var.binding->owned_field_lent = true;
        }
        /* ...and so does one through a `^borrow` getter, `(tag-of o)`. */
        if (pi && ov_projection_body(pi)) {
            const Expr *se = ov_peel(pi->as.call_.args[0]);
            if (se && se->kind == EX_VAR && se->as.var.binding &&
                !se->as.var.binding->is_global)
                se->as.var.binding->owned_field_lent = true;
        }
    }
    bool is_read = false;
    (void)ov_init_borrow(init, &is_read);
    if (is_read) b->owned_is_read = true;
    /* P7: a local bound to a glued sum built afresh. */
    if (ov_glued_sum_one_box(&b->type) && ov_sum_fresh(init, 0)) {
        b->owned_sum_fresh = true;
        b->owned_sum_init = init;
    }
}

/* ---- does `x` drop or replace one of the elements of container `c`? ---- */

/* Is `a` the container, or a typed identity over it -- the map accessors'
 * `(tur-map-kcheck m k)`, which hands the map on to the call it is an
 * argument of? */
static bool ov_is_v_arg(const OvWalk *w, const Expr *a) {
    if (ov_is_v_var(w, a)) return true;
    const Expr *p = ov_peel(a);
    if (!p || p->kind != EX_CALL || p->as.call_.fn_expr || p->as.call_.ctor ||
        !call_dispatch_is_static(p))
        return false;
    uint32_t k = ov_identity_param(p->as.call_.fn_binding);
    return k && k - 1 < p->as.call_.n_args && ov_is_v_var(w, p->as.call_.args[k - 1]);
}

static bool ov_call_drops_direct(OvWalk *w, const Expr *x) {
    /* The call node itself, its arguments' own effects aside. */
    if (x->as.call_.fn_expr) {
        for (uint32_t i = 0; i < x->as.call_.n_args; i++)
            if (ov_is_v_arg(w, x->as.call_.args[i])) return true;
        return false;
    }
    const Binding *fb = x->as.call_.fn_binding;
    const char *nm = ov_fn_name(fb);
    for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
        if (!ov_is_v_arg(w, x->as.call_.args[i])) continue;
        if (!fb) return true;
        if (ov_drop_op_name(nm)) return true;
        /* A typed identity hands it to its own consumer: an argument (seen
         * there, ov_is_v_arg) or a `let` (an alias, ov_drops_in). */
        if (call_dispatch_is_static(x) && !x->as.call_.ctor && ov_identity_param(fb) == i + 1)
            continue;
        if (fb->body_is_inline_c) {
            if (nm && strcmp(nm, "vec-push!") == 0) continue;
            if (i < 64 && (fb->reads_params_mask & ((uint64_t)1 << i))) continue;
            return true;
        }
        if (i < 32 && (fb->owned_vec_keeps_elems_mask & (1u << i))) continue;
        /* A local closure called with the container may do anything. */
        return true;
    }
    return false;
}

typedef struct { OvWalk *w; bool found; } OvDrop;
static bool ov_drops_in(OvWalk *w, const Expr *x);
static bool ov_drop_visit(const Expr *c, void *ud) {
    OvDrop *u = (OvDrop *)ud;
    if (ov_drops_in(u->w, c)) { u->found = true; return true; }
    return false;
}
static bool ov_drops_in(OvWalk *w, const Expr *x) {
    if (!x) return false;
    switch (x->kind) {
        case EX_CALL:
            if (ov_call_drops_direct(w, x)) return true;
            break;
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            if (!c) return true;
            for (uint32_t i = 0; i < c->n_captures; i++)
                if (ov_is_v(w, c->captures[i])) return true;
            return false;
        }
        case EX_FN: case EX_FN_DEF: return false;
        case EX_INLINE_C: return true;
        case EX_LET:
        case EX_LETREC: {
            uint32_t saved = w->n_alias;
            bool r = false;
            for (uint32_t i = 0; !r && i < x->as.let_.n; i++) {
                const Expr *init = x->as.let_.bindings[i].init;
                const Binding *lb = x->as.let_.bindings[i].binding;
                if (lb && ov_is_v_arg(w, init) && w->n_alias < OV_MAX_ALIAS) {
                    w->alias[w->n_alias++] = lb;
                    continue;
                }
                r = ov_drops_in(w, init);
            }
            if (!r) r = ov_drops_in(w, x->as.let_.body);
            w->n_alias = saved;
            return r;
        }
        default:
            break;
    }
    OvDrop u = { w, false };
    cps_visit_children(x, ov_drop_visit, &u);
    return u.found;
}

static bool ov_may_drop_elems(const Binding *c, const Expr *x) {
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = c;
    return ov_drops_in(&w, x);
}

/* ---- deep drops: what a body may drop that a parameter reaches ---- */

static bool ov_fn_infers(const Binding *fb);
static bool ov_facts_final(const Binding *fb);

/* The argument read call `c` reads an element out of (a read operation's
 * container, or the parameter a function's value is a read of), or -1.
 * ov_call_read_arg without its note on an unchecked callee. */
static int ov_read_arg_quiet(const Expr *c) {
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || c->as.call_.ctor) return -1;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global) return -1;
    if (ov_read_op_name(fb->name ? fb->name->name : NULL)) return 0;
    if (fb->owned_reads_checked && fb->owned_returns_read_param > 0 &&
        (uint32_t)(fb->owned_returns_read_param - 1) < c->as.call_.n_args)
        return fb->owned_returns_read_param - 1;
    return -1;
}

/* The binding a path into a value starts from -- `s` of `(.xs s)`, of
 * `(vec-get (.xs s) 0)`, of a typed identity's argument -- or NULL when
 * the path starts at anything else (a call's fresh value). */
static const Binding *ov_path_root(const Expr *a) {
    a = ov_peel(a);
    for (int g = 0; a && g < 32; g++) {
        if (a->kind == EX_VAR) return a->as.var.binding;
        if (a->kind == EX_GET_FIELD) {
            a = ov_peel(a->as.get_field_.struct_expr);
            continue;
        }
        if (a->kind != EX_CALL) return NULL;
        int r = ov_read_arg_quiet(a);
        if (r < 0 && !a->as.call_.fn_expr && !a->as.call_.ctor && call_dispatch_is_static(a)) {
            uint32_t k = ov_identity_param(a->as.call_.fn_binding);
            if (k && k - 1 < a->as.call_.n_args) r = (int)k - 1;
        }
        if (r < 0 || (uint32_t)r >= a->as.call_.n_args) return NULL;
        a = ov_peel(a->as.call_.args[r]);
    }
    return NULL;
}

typedef struct {
    OvWalk         w;     /* the parameter, and the locals bound into it */
    const Binding *self;  /* the function: its own calls read `cur` */
    uint32_t       cur;
    bool           found;
} OvDeep;

static bool ov_deep_rooted(const OvDeep *d, const Expr *a) {
    const Binding *r = ov_path_root(a);
    return r && ov_is_v(&d->w, r);
}

/* May static call `x` drop, take, replace or free something its argument
 * `i` reaches?  `self`'s own calls read `cur`; a callee whose facts are not
 * final may. */
/* (ov_reach_walk: only what frees counts -- a discard the owned rewrite did
 * not patch, its `owned` word still the element type's, or a MutableMap
 * operation not retargeted to its `-o` twin, leaves the element be) */
static bool g_ov_deep_frees_only;
/* (the interpreter's: a local a lambda's env would own -- ov_env_takes --
 * whose discards the compiled body frees; nothing patches them here, and the
 * `vec-set!` macro's `vec-set-o!` still carries the element word 0) */
static const Binding *g_ov_interp_env_root;
static bool ov_interp_env_discard(const OvDeep *d, const Expr *x, uint32_t i) {
    if (!g_interpret_mode || !g_ov_interp_env_root || d->w.v != g_ov_interp_env_root ||
        i != 0 || x->as.call_.fn_expr || x->as.call_.ctor || !x->as.call_.n_args)
        return false;
    const char *nm = ov_fn_name(x->as.call_.fn_binding);
    if (!nm || (strcmp(nm, "vec-set!") != 0 && strcmp(nm, "vec-set-o!") != 0 &&
                strcmp(nm, "vec-drop-last!") != 0 && strcmp(nm, "vec-drop-last-o!") != 0 &&
                strcmp(nm, "mutmap-set!") != 0 && strcmp(nm, "mutmap-delete!") != 0))
        return false;
    /* (the container itself, or a name of it -- not an element of it) */
    const Expr *a = ov_peel(x->as.call_.args[0]);
    if (!a || a->kind != EX_VAR || !ov_is_v(&d->w, a->as.var.binding)) return false;
    /* (what ov_param_elem_patch patches: elements that own something) */
    const Type *t = &g_ov_interp_env_root->type;
    OvKind kind;
    bool closures = false;
    if (!ov_drop_eligible(t, &kind, &closures)) return false;
    return (kind == OC_VEC || kind == OC_MUTMAP) &&
           (closures || ov_elem_desc(t) || ov_mm_boxed_vals(t));
}
static bool ov_deep_arg_drops(const Expr *x, uint32_t i, const Binding *self, uint32_t cur) {
    if (x->as.call_.ctor) return false;
    if (x->as.call_.fn_expr) return true;
    const Binding *fb = x->as.call_.fn_binding;
    if (!fb) return true;
    const char *nm = ov_fn_name(fb);
    if (g_ov_deep_frees_only && nm) {
        if (strcmp(nm, "mutmap-set!") == 0 || strcmp(nm, "mutmap-delete!") == 0) return false;
        if (strcmp(nm, "vec-set-o!") == 0 || strcmp(nm, "vec-drop-last-o!") == 0) {
            const Expr *ow = x->as.call_.n_args ? x->as.call_.args[x->as.call_.n_args - 1] : NULL;
            return ow && ow->kind == EX_INT_LIT && ow->as.i != 0;
        }
    }
    if (ov_drop_op_name(nm) || ov_free_op_name(nm)) return true;
    if (nm && (strcmp(nm, "mutmap-set-o!") == 0 || strcmp(nm, "mutmap-delete-o!") == 0 ||
               strcmp(nm, "vec-drop-last!") == 0))
        return true;
    if (ov_read_op_name(nm) || ov_fresh_ctor_name(nm)) return false;
    if (nm && strcmp(nm, "vec-push!") == 0) return false;
    if (call_dispatch_is_static(x) && ov_identity_param(fb) == i + 1) return false;
    if (fb->body_is_inline_c || fb->is_extern_c)
        return !(i < 64 && (fb->reads_params_mask & ((uint64_t)1 << i)));
    if (self && fb == self) return i >= 32 || (cur & (1u << i)) != 0;
    if (!ov_fn_infers(fb) || !ov_facts_final(fb)) return true;
    return i >= 32 || (fb->owned_deep_drops_mask & (1u << i)) != 0;
}

static void ov_deep_walk(OvDeep *d, const Expr *x);
static bool ov_deep_visit(const Expr *c, void *ud) {
    OvDeep *d = (OvDeep *)ud;
    ov_deep_walk(d, c);
    return d->found;
}
static void ov_deep_walk(OvDeep *d, const Expr *x) {
    if (!x || d->found) return;
    switch (x->kind) {
        case EX_CALL:
            /* (a function value read out of the parameter, called) */
            if (x->as.call_.fn_expr && ov_deep_rooted(d, x->as.call_.fn_expr)) {
                d->found = true;
                return;
            }
            if (!x->as.call_.fn_expr && x->as.call_.fn_binding &&
                ov_is_v(&d->w, x->as.call_.fn_binding)) {
                d->found = true;
                return;
            }
            for (uint32_t i = 0; i < x->as.call_.n_args; i++)
                if (ov_deep_rooted(d, x->as.call_.args[i]) &&
                    ((g_ov_deep_frees_only && ov_interp_env_discard(d, x, i)) ||
                     ov_deep_arg_drops(x, i, d->self, d->cur))) {
                    d->found = true;
                    return;
                }
            break;
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            if (!c) { d->found = true; return; }
            for (uint32_t i = 0; i < c->n_captures; i++)
                if (ov_is_v(&d->w, c->captures[i])) { d->found = true; return; }
            return;
        }
        case EX_FN: case EX_FN_DEF: return;
        case EX_INLINE_C: d->found = true; return;
        case EX_SET_FIELD:
            if (ov_deep_rooted(d, x->as.set_field_.receiver)) { d->found = true; return; }
            break;
        case EX_LET:
        case EX_LETREC: {
            uint32_t saved = d->w.n_alias;
            for (uint32_t i = 0; i < x->as.let_.n && !d->found; i++) {
                const Expr *init = x->as.let_.bindings[i].init;
                const Binding *lb = x->as.let_.bindings[i].binding;
                ov_deep_walk(d, init);
                if (lb && ov_deep_rooted(d, init) && d->w.n_alias < OV_MAX_ALIAS)
                    d->w.alias[d->w.n_alias++] = lb;
            }
            ov_deep_walk(d, x->as.let_.body);
            d->w.n_alias = saved;
            return;
        }
        case EX_MATCH: {
            ov_deep_walk(d, x->as.match_.scrutinee);
            bool rooted = ov_deep_rooted(d, x->as.match_.scrutinee);
            for (uint32_t a = 0; a < x->as.match_.n_arms && !d->found; a++) {
                const MatchPattern *pt = &x->as.match_.arms[a].pattern;
                uint32_t saved = d->w.n_alias;
                if (rooted) {
                    if (pt->is_var && pt->var_binding && d->w.n_alias < OV_MAX_ALIAS)
                        d->w.alias[d->w.n_alias++] = pt->var_binding;
                    for (uint32_t j = 0; pt->bindings && j < pt->n_bindings; j++)
                        if (pt->bindings[j] && d->w.n_alias < OV_MAX_ALIAS)
                            d->w.alias[d->w.n_alias++] = pt->bindings[j];
                }
                ov_deep_walk(d, x->as.match_.arms[a].guard);
                ov_deep_walk(d, x->as.match_.arms[a].body);
                d->w.n_alias = saved;
            }
            return;
        }
        default:
            break;
    }
    cps_visit_children(x, ov_deep_visit, d);
}

/* May `body` drop, take, replace or free something parameter `p` reaches
 * (owned_deep_drops_mask)?  `cur`: `self`'s mask so far. */
static bool ov_deep_drops_param(const Binding *self, const Binding *p, uint32_t cur,
                                const Expr *body) {
    switch (p->type.kind) {
        case TY_NIL: case TY_INT: case TY_BOOL: case TY_FLOAT: case TY_CSTR:
            return false;
        default: break;
    }
    OvDeep d;
    memset(&d, 0, sizeof d);
    d.w.v = p;
    d.self = self;
    d.cur = cur;
    ov_deep_walk(&d, body);
    return d.found;
}

/* May a value of type `t` reach a value of type `target` -- be one, or hold
 * one in a container, a field, a constructor's payload?  `stk`: the types
 * on the way, so a recursive type ends. */
static bool ov_type_reaches_r(const Type *t, const Type *target, const Type **stk, int n) {
    if (!t) return false;
    if (type_eq(*t, *target)) return true;
    switch (t->kind) {
        case TY_NIL: case TY_INT: case TY_BOOL: case TY_FLOAT: case TY_CSTR: case TY_FN:
        /* (a type parameter's field: the application's argument covers it) */
        case TY_TYVAR:
            return false;
        default: break;
    }
    if (t->kind != TY_ADT && t->kind != TY_APP) return true;
    for (int k = 0; k < n; k++)
        if (type_eq(*stk[k], *t)) return false;
    if (n >= 24) return true;
    stk[n] = t;
    AdtDef *def = NULL;
    Type args[16];
    uint8_t na = 0;
    if (!type_extract_adt_app(t, &def, args, &na) || !def) return true;
    for (uint8_t k = 0; k < na; k++)
        if (ov_type_reaches_r(&args[k], target, stk, n + 1)) return true;
    /* (the stdlib containers' fields are their storage handles) */
    if (ov_container_kind(t, NULL, NULL) != OC_NONE) return false;
    for (uint32_t c = 0; c < def->n_ctors; c++) {
        const CtorDef *ct = def->ctors[c];
        for (uint32_t f = 0; ct && f < ct->n_fields; f++)
            if (ct->fields[f].full_type &&
                ov_type_reaches_r(ct->fields[f].full_type, target, stk, n + 1))
                return true;
    }
    return false;
}
static bool ov_type_reaches(const Type *t, const Type *target) {
    const Type *stk[24];
    return ov_type_reaches_r(t, target, stk, 0);
}

/* Do `a` and `b` name the same container path -- the same root, the same
 * fields, element reads of the same container (any index)? */
static bool ov_same_path(const Expr *a, const Expr *b) {
    for (int g = 0; g < 32; g++) {
        a = ov_peel(a);
        b = ov_peel(b);
        if (!a || !b || a->kind != b->kind) return false;
        if (a->kind == EX_VAR) return a->as.var.binding && a->as.var.binding == b->as.var.binding;
        if (a->kind == EX_GET_FIELD) {
            if (a->as.get_field_.field_idx != b->as.get_field_.field_idx) return false;
            a = a->as.get_field_.struct_expr;
            b = b->as.get_field_.struct_expr;
            continue;
        }
        if (a->kind != EX_CALL) return false;
        int ra = ov_read_arg_quiet(a), rb = ov_read_arg_quiet(b);
        if (ra < 0 || rb < 0 || a->as.call_.fn_binding != b->as.call_.fn_binding) return false;
        a = a->as.call_.args[ra];
        b = b->as.call_.args[rb];
    }
    return false;
}

/* P7: a held read out of container `cexpr` that this cannot name -- a field
 * of a local, a nested element.  May call `x` drop one of its elements?
 * Handed that very container, unless the callee keeps its elements
 * (owned_vec_keeps_elems_mask); handed anything that may reach it, unless
 * the callee drops nothing that argument reaches (owned_deep_drops_mask).
 * (An explicit drop operation counts on its own: ov_order_drops_here.) */
static bool ov_unknown_call_drops(const Expr *cexpr, const Expr *x) {
    if (!cexpr || x->kind != EX_CALL || x->as.call_.ctor) return false;
    const Binding *fb = x->as.call_.fn_expr ? NULL : x->as.call_.fn_binding;
    for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
        const Expr *a = x->as.call_.args[i];
        if (!a || !ov_type_reaches(&a->type, &cexpr->type)) continue;
        if (!fb) return true;
        if (fb->is_global && !fb->body_is_inline_c && !fb->is_extern_c &&
            ov_same_path(a, cexpr) && i < 32 &&
            (fb->owned_vec_keeps_elems_mask & (1u << i)) && ov_facts_final(fb))
            continue;
        if (!fb->is_global) return true;
        if (ov_deep_arg_drops(x, i, NULL, 0)) return true;
    }
    return false;
}

/* ---- a let-bound read: its uses, and the order against drops ---- */

/* Is `x` a call through the borrow (`(g a)`)? */
static bool ov_calls_through(const OvWalk *g, const Expr *x) {
    return x && x->kind == EX_CALL && !x->as.call_.fn_expr &&
           ov_is_v(g, x->as.call_.fn_binding);
}

/* May argument `i` of the static call `x` be a borrowed closure: the callee
 * only calls that parameter, or borrows it. */
static bool ov_arg_lends_fn(const Expr *x, uint32_t i) {
    if (i >= 32) return false;
    const Binding *fb = x->as.call_.fn_binding;
    /* P7: a call through a function VALUE -- `(f x)` with `f : (fn [^borrow
     * A] B)` a parameter or local, or a closure read out of a container --
     * lends what its type's `^borrow` slot receives.  Every function the
     * value can be was checked against that type, slot for slot (a `^borrow`
     * parameter must match one exactly), so the slot says as much as a
     * global's declared `^borrow` below does.  A generic `vmap` handing
     * `(vec-get v i)` to such an `f` then copies nothing. */
    if (x->as.call_.fn_expr || !fb || !fb->is_global) {
        const Type *ft = x->as.call_.fn_expr ? &x->as.call_.fn_expr->type
                         : (fb && !fb->closure_fn_binding) ? &fb->type : NULL;
        if (!(ft && ft->kind == TY_FN && ft->as.fn.arg_flags && i < ft->as.fn.arity &&
              FN_ARG_FLAG(ft->as.fn, i, FA_BORROW)))
            return false;
        /* ...but the function may hand the element back: `(fn [^borrow it :
         * Item] : Item it)` returns it, and a caller that keeps the result
         * keeps the element.  A result that owns nothing cannot carry it. */
        if (ov_fn_result_owns_nothing(ft)) return true;
        /* A generic body's call through one of its own function parameters
         * with an element of type-variable type: lent, and the function is
         * a copier for a call whose function argument's result may own
         * something (ov_check_fnres_call). */
        const Expr *pa = i < x->as.call_.n_args ? x->as.call_.args[i] : NULL;
        if (pa && fb && !x->as.call_.fn_expr && fb->is_param &&
            (pa->type.kind == TY_TYVAR || ov_peel_fn_arg(pa)->type.kind == TY_TYVAR)) {
            for (uint32_t j = 0; j < g_ov_cur_n_params && j < 32; j++)
                if (g_ov_cur_params[j] == fb) {
                    ov_note_fnres_copier(g_ov_cur_fn, j);
                    return true;
                }
        }
        return false;
    }
    /* P7 N: a container element, lent as P1's walk lends a container -- an
     * inline-C frame (`#reads` / `#writes`) or an inferred mask. */
    if (i < x->as.call_.n_args) {
        const Type *at = &ov_peel_fn_arg(x->as.call_.args[i])->type;
        /* P7: a glued sum's read, or a struct of containers', lent the same
         * way. */
        if (ov_is_container(at) || ov_glue_type(at)) return ov_callee_lends(fb, i);
    }
    if (fb->nonretain_param_mask & (1u << i)) return true;
    const Type *ft = &fb->type;
    return ft->kind == TY_FN && ft->as.fn.arg_flags && i < ft->as.fn.arity &&
           FN_ARG_FLAG(ft->as.fn, i, FA_BORROW);
}

/* P7: does the `match` `m` only lend its scrutinee, a glued sum -- `(Option
 * Pos)` read out of a container?  Its binders are copies (a pointer-box
 * slot's binder copies the struct out of the box, and the rest are scalars),
 * so the arms keep nothing of it, unless an arm binds the whole scrutinee. */
static bool ov_match_lends_glued(const Expr *m) {
    if (!m || m->kind != EX_MATCH || !m->as.match_.scrutinee) return false;
    if (!ov_glued_sum(&m->as.match_.scrutinee->type)) return false;
    for (uint32_t i = 0; i < m->as.match_.n_arms; i++)
        if (m->as.match_.arms[i].pattern.is_var) return false;
    return true;
}

typedef struct { OvWalk *g; bool ok; } OvGVisit;
static bool ov_g_visit(const Expr *c, void *ud);

/* Every use of the borrow `g` in `x` keeps nothing: a call through it, an
 * argument a callee lends, a discarded value.  Reports and returns false at
 * the first that keeps it. */
static bool ov_g_ok(OvWalk *g, const Expr *x, bool value_free) {
    if (!x) return true;
    switch (x->kind) {
        case EX_VAR:
            if (!ov_is_v(g, x->as.var.binding) || value_free) return true;
            ov_r2_report(x, x->as.var.binding->name ? x->as.var.binding->name->name
                                                    : "this value",
                         "returned, stored or passed where it may be kept");
            return false;
        case EX_ASCRIBE: return ov_g_ok(g, x->as.ascribe_.inner, value_free);
        case EX_FN_TO_FAT: return ov_g_ok(g, x->as.fn_to_fat_.inner, value_free);
        case EX_POLY_TO_FAT: return ov_g_ok(g, x->as.poly_to_fat_.inner, value_free);
        case EX_POLY_WRAP: return ov_g_ok(g, x->as.poly_wrap_.inner, value_free);
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            for (uint32_t i = 0; c && i < c->n_captures; i++)
                if (ov_is_v(g, c->captures[i])) {
                    ov_r2_report(x, c->captures[i]->name ? c->captures[i]->name->name
                                                         : "this value",
                                 "captured by a lambda");
                    return false;
                }
            return true;
        }
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            for (uint32_t i = 0; i < x->as.do_.n; i++)
                if (!ov_g_ok(g, x->as.do_.items[i], i + 1 == nv ? value_free : true))
                    return false;
            return true;
        }
        case EX_LET:
        case EX_LETREC: {
            uint32_t saved = g->n_alias;
            bool ok = true;
            for (uint32_t i = 0; ok && i < x->as.let_.n; i++) {
                const Expr *init = x->as.let_.bindings[i].init;
                const Binding *lb = x->as.let_.bindings[i].binding;
                if (x->kind == EX_LET && lb && ov_is_v_var(g, init)) {
                    if (g->n_alias < OV_MAX_ALIAS) g->alias[g->n_alias++] = lb;
                    ((Binding *)lb)->owned_is_read = true;
                    continue;
                }
                ok = ov_g_ok(g, init, false);
            }
            if (ok) ok = ov_g_ok(g, x->as.let_.body, value_free);
            g->n_alias = saved;
            return ok;
        }
        case EX_IF:
            return ov_g_ok(g, x->as.if_.cond, true) &&
                   ov_g_ok(g, x->as.if_.then_, value_free) &&
                   ov_g_ok(g, x->as.if_.else_or_null, value_free);
        case EX_WHILE:
            return ov_g_ok(g, x->as.while_.cond, true) &&
                   ov_g_ok(g, x->as.while_.body, true);
        case EX_GET_FIELD:
            /* P7: a field of the borrowed struct of containers -- a container
             * field is the borrow itself (ov_is_v_var), any other is copied
             * out. */
            if (ov_is_v_var(g, x->as.get_field_.struct_expr))
                return ov_is_v_var(g, x) ? ov_g_ok(g, x->as.get_field_.struct_expr, value_free)
                                         : true;
            break;
        case EX_MATCH: {
            /* P7: matching a borrowed glued sum copies its payload out. */
            bool lend = ov_is_v_var(g, x->as.match_.scrutinee) && ov_match_lends_glued(x);
            if (!ov_g_ok(g, x->as.match_.scrutinee, lend)) return false;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (!ov_g_ok(g, x->as.match_.arms[i].guard, true) ||
                    !ov_g_ok(g, x->as.match_.arms[i].body, value_free))
                    return false;
            return true;
        }
        case EX_CALL: {
            if (x->as.call_.fn_expr && !ov_g_ok(g, x->as.call_.fn_expr, false))
                return false;
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                const Expr *pa = ov_peel_fn_arg(a);
                /* (P7: or a container field of the borrowed struct) */
                const Expr *rv = pa;
                for (int d = 0; rv && rv->kind == EX_GET_FIELD && d < 8; d++)
                    rv = ov_peel(rv->as.get_field_.struct_expr);
                bool isv = pa && rv && rv->kind == EX_VAR &&
                           (pa->kind == EX_VAR ? ov_is_v(g, pa->as.var.binding)
                                               : (pa->kind == EX_GET_FIELD && ov_is_v_var(g, pa)));
                /* P7 N: freeing a borrowed container frees what its
                 * container still holds. */
                if (isv && !x->as.call_.fn_expr &&
                    ov_free_op_name(ov_fn_name(x->as.call_.fn_binding))) {
                    ov_r2_report(pa, rv->as.var.binding->name ? rv->as.var.binding->name->name
                                                              : "this value",
                                 "freed (its container frees it)");
                    return false;
                }
                if (isv && ov_arg_lends_fn(x, i))
                    continue;
                if (!ov_g_ok(g, a, false)) return false;
            }
            return ov_g_ok(g, x->as.call_.dict_arg, false);
        }
        default: break;
    }
    OvGVisit u = { g, true };
    cps_visit_children(x, ov_g_visit, &u);
    return u.ok;
}
static bool ov_g_visit(const Expr *c, void *ud) {
    OvGVisit *u = (OvGVisit *)ud;
    if (!ov_g_ok(u->g, c, false)) { u->ok = false; return true; }
    return false;
}

/* Evaluation-order walk: is the borrow `g` used after an operation that drops
 * or replaces an element of its container?  `c` is the container (a local or
 * a parameter, with its own aliases), or NULL for one this cannot name, when
 * only an explicit drop operation counts. */
typedef struct {
    OvWalk  g;          /* the borrow and the locals bound to it */
    OvWalk  c;          /* the container and the locals bound to it */
    bool    c_known;
    bool    dropped;
    bool    failed;
    /* P7: a read out of a global place, which is counted for the read's
     * scope (its discards and `set!` parked): only a take hands an element
     * out from under it -- c.v is the place, `pbit` its bit. */
    const Binding *place;
    uint64_t       pbit;
    /* The container expression, when `c` cannot name it (ov_unknown_call_drops). */
    const Expr    *cexpr;
    /* P5/P7: the read's container starts from parameter rootp1 - 1 of the
     * function being checked (0: not a parameter's).  What the calls walked
     * so far may call and take (ov_held_call_note), kept as the function's
     * owned_held_* facts once the read is used after them (ov_held_commit). */
    uint32_t       rootp1;
    uint32_t       pcallp;
    uint64_t       ptakes;
    /* ...or from a global place (`gbit`, its bit; a place read's, or a
     * `let` alias of the global): the other parameters the calls walked so
     * far may drop through (ov_held_param_drops). */
    uint64_t       gbit;
    uint32_t       pdropp;
    /* The drop seen is a call that may re-enter a lambda that escaped with
     * the container (ov_reach_call). */
    bool           reent;
} OvOrder;

/* P7: the lambdas of the body being checked that a `let` binds, so that a
 * call through the local -- `(f)` after `(let [f (fn [] (vec-set! v 0 w))]
 * ..)` -- is seen to run a body that captured the container (set up by
 * elab_owned_check_reads). */
#define OV_LAMS_MAX 64
static struct { const Binding *b; const struct Closure *c; } g_ov_lams[OV_LAMS_MAX];
static uint32_t g_ov_lams_n;

static const struct Closure *ov_lam_of(const Binding *b) {
    for (uint32_t i = 0; b && i < g_ov_lams_n; i++)
        if (g_ov_lams[i].b == b) return g_ov_lams[i].c;
    return NULL;
}

/* P5/P7: the locals (and parameters) of the body being checked that a
 * lambda captures and may drop, replace or take an element through, when
 * that lambda may leave its `let` -- returned, stored, `set!` into a global,
 * handed to a callee that keeps it.  Code this body cannot see may then run
 * it: a read of such a local's element held across a call that may run
 * unknown code (ov_call_runs_unknown) -- a function value's, or a function's
 * that calls one -- could have the element freed under it, the lambda
 * re-entered through a global handler.  Set by ov_reach_walk. */
#define OV_REACH_MAX 32
static const Binding *g_ov_reach[OV_REACH_MAX];
static uint32_t g_ov_reach_n;
static bool g_ov_reach_over;

/* Is `b`, or the binding a `let` renames as `b`, in the set? */
static bool ov_reach_has(const Binding *b) {
    for (int g = 0; b && g < 16; g++) {
        if (b->is_global) return false;
        if (g_ov_reach_over && b->type.kind != TY_FN) return true;
        for (uint32_t i = 0; i < g_ov_reach_n; i++)
            if (g_ov_reach[i] == b) return true;
        const Expr *pi = b->owned_init ? ov_peel(b->owned_init) : NULL;
        b = pi && pi->kind == EX_VAR ? pi->as.var.binding : NULL;
    }
    return false;
}

/* May the call `x` run code this body cannot see -- a function value, a
 * method chosen at run time, or a function that may call one?  Not a call
 * through a `let`-bound lambda of the body (ov_lam_call_drops answers). */
static void ov_takes_callee(OvTakes *t, const Binding *fb);
static bool ov_call_runs_unknown(const Expr *x) {
    if (!x || x->kind != EX_CALL || x->as.call_.ctor) return false;
    if (x->as.call_.fn_expr || !call_dispatch_is_static(x)) return true;
    const Binding *fb = x->as.call_.fn_binding;
    if (!fb) return true;
    if (ov_lam_of(fb)) return false;
    OvTakes t;
    memset(&t, 0, sizeof t);
    ov_takes_callee(&t, fb);
    uint32_t cp = ov_callee_callp(&t, fb);
    for (uint32_t i = 0; i < x->as.call_.n_args && i < 32 && t.m != OV_SETS_ALL; i++)
        if (cp & (1u << i)) ov_takes_fn_arg(&t, x->as.call_.args[i]);
    return t.m == OV_SETS_ALL;
}

/* The read of order walk `o` is of an element of such a local's container,
 * and `x` may run unknown code. */
static bool ov_reach_call(const Binding *cb, const Expr *cexpr, const Expr *x) {
    if (!g_ov_reach_n && !g_ov_reach_over) return false;
    const Binding *r = cb ? cb : (cexpr ? ov_path_root(cexpr) : NULL);
    return r && ov_reach_has(r) && ov_call_runs_unknown(x);
}

/* Does the lambda `c` (or one it captures in turn) capture `v` or one of the
 * bindings `w` stands for? */
static bool ov_lam_captures(const struct Closure *c, const OvWalk *w, const Binding *v, int d) {
    if (!c || d > 8) return c != NULL;
    for (uint32_t i = 0; i < c->n_captures; i++) {
        const Binding *cb = c->captures[i];
        if (!cb) continue;
        if ((v && cb == v) || (w && ov_is_v(w, cb))) return true;
        const struct Closure *in = ov_lam_of(cb);
        if (in && in != c && ov_lam_captures(in, w, v, d + 1)) return true;
    }
    return false;
}

static bool ov_lams_visit(const Expr *c, void *ud);
static void ov_lams_walk(const Expr *x) {
    if (!x) return;
    if (x->kind == EX_LET || x->kind == EX_LETREC)
        for (uint32_t i = 0; i < x->as.let_.n; i++) {
            const Expr *in = ov_peel(x->as.let_.bindings[i].init);
            const Binding *lb = x->as.let_.bindings[i].binding;
            if (lb && in && in->kind == EX_CLOSURE && in->as.closure_.closure &&
                g_ov_lams_n < OV_LAMS_MAX) {
                g_ov_lams[g_ov_lams_n].b = lb;
                g_ov_lams[g_ov_lams_n++].c = in->as.closure_.closure;
            }
        }
    cps_visit_children(x, ov_lams_visit, NULL);
}
static bool ov_lams_visit(const Expr *c, void *ud) {
    (void)ud;
    ov_lams_walk(c);
    return false;
}

/* Is `x` a call through a `let`-bound lambda that captured the container of
 * order walk `o` (or, for one it cannot name, the binding its path starts
 * from)?  Taken as a drop, as writing the lambda there would be. */
static bool ov_lam_call_drops(const OvOrder *o, const Expr *x) {
    if (x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor) return false;
    const struct Closure *c = ov_lam_of(x->as.call_.fn_binding);
    if (!c) return false;
    if (o->c_known) return ov_lam_captures(c, &o->c, NULL, 0);
    const Binding *r = o->cexpr ? ov_path_root(o->cexpr) : NULL;
    return r && ov_lam_captures(c, NULL, r, 0);
}

/* ---- P5/P7: what a function does while it holds a parameter's read ----
 *
 * A read of an element of a container parameter, held across a call through
 * a function parameter, is safe only if the caller's function value leaves
 * the container's elements alone: `run` cannot see that, its caller can.
 * And a global handed to that parameter is not counted for the read (it is
 * a parameter's read), so a call that takes an element out of the global
 * frees it under the read.  R2 records both as the function's owned_held_*
 * facts; a caller is checked against them (elab_owned_resolve_deferred_reads). */

/* The binding the path `a` names starts from, as ov_path_root, but through
 * the `let` locals on the way too (a rename `(let [w v] ..)`, `(let [w (.xs
 * s)] ..)`: their initializer's path); with `steps`, the steps from that root
 * to `a`, outermost first -- a field index, or -1 for an element (any index).
 * At most 16 are kept. */
static const Binding *ov_held_path(const Expr *a, int *steps, int *n_steps) {
    int rev[16], k = 0;
    a = ov_peel(a);
    for (int g = 0; a && g < 48; g++) {
        if (a->kind == EX_VAR) {
            const Binding *b = a->as.var.binding;
            if (b && !b->is_global && b->owned_init && g < 40) {
                const Expr *pi = ov_peel(b->owned_init);
                if (pi && pi != a && ov_path_root(pi)) {
                    a = pi;
                    continue;
                }
            }
            if (steps && n_steps) {
                for (int i = 0; i < k; i++) steps[i] = rev[k - 1 - i];
                *n_steps = k;
            }
            return b;
        }
        if (a->kind == EX_GET_FIELD) {
            if (k < 16) rev[k++] = (int)a->as.get_field_.field_idx;
            a = ov_peel(a->as.get_field_.struct_expr);
            continue;
        }
        if (a->kind != EX_CALL) return NULL;
        int r = ov_read_arg_quiet(a);
        bool elem = r >= 0;
        if (r < 0 && !a->as.call_.fn_expr && !a->as.call_.ctor && call_dispatch_is_static(a)) {
            uint32_t ip = ov_identity_param(a->as.call_.fn_binding);
            if (ip && ip - 1 < a->as.call_.n_args) r = (int)ip - 1;
        }
        if (r < 0 || (uint32_t)r >= a->as.call_.n_args) return NULL;
        if (elem && k < 16) rev[k++] = -1;
        a = ov_peel(a->as.call_.args[r]);
    }
    return NULL;
}

/* May the paths `a` and `b` name the same container, or one a container
 * the other holds -- the same root, and steps that agree as far as both go
 * (an element read agreeing with any)? */
static bool ov_held_args_alias(const Expr *a, const Expr *b) {
    int sa[16], sb[16], na = 0, nb = 0;
    const Binding *ra = ov_held_path(a, sa, &na);
    const Binding *rb = ov_held_path(b, sb, &nb);
    if (!ra || ra != rb || ra->type.kind == TY_FN) return false;
    for (int i = 0; i < na && i < nb; i++)
        if (sa[i] >= 0 && sb[i] >= 0 && sa[i] != sb[i]) return false;
    return true;
}

/* The index of `b` among the parameters of the function being checked (not
 * a scalar or a function: neither reaches a container), or -1. */
static int ov_held_param_of(const Binding *b) {
    if (!b || b->type.kind == TY_FN) return -1;
    switch (b->type.kind) {
        case TY_NIL: case TY_INT: case TY_BOOL: case TY_FLOAT: case TY_CSTR: return -1;
        default: break;
    }
    for (uint32_t k = 0; g_ov_cur_params && k < g_ov_cur_n_params && k < 32; k++)
        if (g_ov_cur_params[k] == b) return (int)k;
    return -1;
}

/* Parameter index + 1 of the function being checked that a read's container
 * -- binding `cb`, or the path `cexpr` -- starts from (through the `let`
 * locals bound to it); 0 when none. */
static uint32_t ov_held_rootp1(const Binding *cb, const Expr *cexpr) {
    const Binding *r = cb;
    if (cexpr) {
        const Binding *pr = ov_held_path(cexpr, NULL, NULL);
        if (pr) r = pr;
    }
    for (uint32_t k = 0; r && g_ov_cur_params && k < g_ov_cur_n_params && k < 32; k++)
        if (g_ov_cur_params[k] == r) return k + 1;
    return 0;
}

/* The bit of the global place a read's container `cexpr` is (through the
 * `let` locals bound to it), or 0. */
static uint64_t ov_held_gbit(const Expr *cexpr) {
    const Binding *r = cexpr ? ov_held_path(cexpr, NULL, NULL) : NULL;
    return (r && r->is_global && r->owned_place_id) ? (uint64_t)1 << (r->owned_place_id & 63)
                                                    : 0;
}

static void ov_held_takes_init(OvTakes *t) {
    memset(t, 0, sizeof *t);
    t->self = g_ov_cur_fnb;
    t->params = g_ov_cur_params;
    t->n_params = g_ov_cur_n_params;
}

/* A function value `a` handed on: what calling it may call among the
 * function's parameters (t->callp) and take (t->m) -- a `let`-bound lambda
 * through its body. */
static void ov_held_fn_arg(OvTakes *t, const Expr *a) {
    const Expr *p = ov_peel_fn_arg(a);
    if (p && p->kind == EX_VAR && p->as.var.binding) {
        const struct Closure *lc = ov_lam_of(p->as.var.binding);
        if (lc) {
            if (!lc->fn || !lc->fn->body || t->depth > 8) { t->m = OV_SETS_ALL; return; }
            t->depth++;
            ov_takes_walk(t, lc->fn->body);
            t->depth--;
            return;
        }
    }
    ov_takes_fn_arg(t, a);
}

static bool ov_held_is_fn_value(const Expr *a) {
    const Expr *pa = ov_peel_fn_arg(a);
    return pa && (pa->kind == EX_CLOSURE ||
                  (pa->kind == EX_VAR && pa->as.var.binding &&
                   (pa->as.var.binding->type.kind == TY_FN || pa->as.var.binding->is_poly_fn)));
}

/* The parameters (other than the one the read is out of) that `x` itself,
 * its operands aside, may drop, replace or take an element through, or
 * free: a call handed one (ov_deep_arg_drops: a drop or take operation, a
 * callee that may, any function value), a `let`-bound lambda that captured
 * one and drops through it, a field written through one.  A caller that
 * hands such a parameter the read's own container frees the element under
 * the read. */
static bool ov_lam_drops_root(const struct Closure *c, const Binding *r, int d);
static uint32_t ov_held_param_drops(const OvOrder *o, const Expr *x) {
    if (!g_ov_cur_params || !g_ov_cur_n_params) return 0;
    uint32_t m = 0;
    if (x->kind == EX_SET_FIELD) {
        int k = ov_held_param_of(ov_held_path(x->as.set_field_.receiver, NULL, NULL));
        if (k >= 0) m |= 1u << k;
    } else if (x->kind == EX_CALL && !x->as.call_.ctor) {
        const Binding *self = g_ov_cur_fnb;
        uint32_t cur = self ? self->owned_deep_drops_mask : 0;
        for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
            int k = ov_held_param_of(ov_held_path(x->as.call_.args[i], NULL, NULL));
            if (k < 0 || (m & (1u << k))) continue;
            if (ov_deep_arg_drops(x, i, self, cur)) m |= 1u << k;
        }
        const struct Closure *lc = x->as.call_.fn_expr ? NULL : ov_lam_of(x->as.call_.fn_binding);
        for (uint32_t k = 0; lc && k < g_ov_cur_n_params && k < 32; k++) {
            if ((m & (1u << k)) || ov_held_param_of(g_ov_cur_params[k]) < 0) continue;
            if (ov_lam_drops_root(lc, g_ov_cur_params[k], 0)) m |= 1u << k;
        }
    }
    if (o->rootp1) m &= ~(1u << (o->rootp1 - 1));
    return m;
}

/* What call `x` itself (its operands aside) may call among the function's
 * parameters and take out of global places, while a read of a container
 * parameter's element is held (o->rootp1); and which other parameters it
 * may drop through, while that read or one of a global's element (o->gbit)
 * is held. */
static void ov_held_call_note(OvOrder *o, const Expr *x) {
    if (!x || (!o->rootp1 && !o->gbit)) return;
    o->pdropp |= ov_held_param_drops(o, x);
    if (!o->rootp1 || x->kind != EX_CALL || x->as.call_.ctor) return;
    OvTakes t;
    ov_held_takes_init(&t);
    const Expr *fx = x->as.call_.fn_expr;
    const Binding *fb = fx ? NULL : x->as.call_.fn_binding;
    if (fx) {
        const Expr *pf = ov_peel_fn_arg(fx);
        const Binding *pb = (pf && pf->kind == EX_VAR) ? pf->as.var.binding : NULL;
        int k = ov_takes_param_idx(&t, pb);
        if (k >= 0) t.callp |= 1u << k;
        else if (pb && ov_lam_of(pb)) fb = pb;
        else t.m = OV_SETS_ALL;
    }
    if (fb) {
        int fk = ov_takes_param_idx(&t, fb);
        const struct Closure *lc = ov_lam_of(fb);
        if (fk >= 0) {
            t.callp |= 1u << fk;
        } else if (lc) {
            if (lc->fn && lc->fn->body) { t.depth = 1; ov_takes_walk(&t, lc->fn->body); }
            else t.m = OV_SETS_ALL;
        } else if (!call_dispatch_is_static(x)) {
            t.m = OV_SETS_ALL;
        } else {
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Binding *pg = ov_takes_place_of(&t, x->as.call_.args[i]);
                if (pg && ov_call_arg_may_take(x, i))
                    t.m |= (uint64_t)1 << (pg->owned_place_id & 63);
            }
            uint32_t cp = ov_callee_callp(&t, fb);
            bool self = fb == g_ov_cur_fnb;
            if (self && fb->owned_sets_known) {
                cp = fb->owned_takes_callp;
                t.m |= fb->owned_takes_places;
            }
            /* (a callee whose facts are not in yet may call any it is handed) */
            bool unknown = !self && fb->is_global && !fb->body_is_inline_c &&
                           fb->source_fn_def && fb->source_fn_def->body && !fb->owned_sets_known;
            for (uint32_t i = 0; i < x->as.call_.n_args && i < 32; i++)
                if ((cp & (1u << i)) || (unknown && ov_held_is_fn_value(x->as.call_.args[i])))
                    ov_held_fn_arg(&t, x->as.call_.args[i]);
            ov_takes_callee(&t, fb);
        }
    }
    o->pcallp |= t.callp;
    o->ptakes |= t.m;
}

/* The read is used after the calls noted: they ran while it was held. */
static void ov_held_commit(const OvOrder *o) {
    if (!g_ov_cur_fnb) return;
    if (o->pdropp && (o->rootp1 || o->gbit)) {
        if (o->rootp1) g_ov_cur_fnb->owned_held_dreadp |= 1u << (o->rootp1 - 1);
        g_ov_cur_fnb->owned_held_gread |= o->gbit;
        g_ov_cur_fnb->owned_held_dropp |= o->pdropp;
    }
    if (!o->rootp1 || (!o->pcallp && !o->ptakes)) return;
    g_ov_cur_fnb->owned_held_readp |= 1u << (o->rootp1 - 1);
    g_ov_cur_fnb->owned_held_callp |= o->pcallp;
    g_ov_cur_fnb->owned_held_takes |= o->ptakes;
}

/* `a` names the place of order walk `o` (or a struct place's container
 * field, or a `let` alias of either), through a typed identity. */
static bool ov_order_is_place(const OvOrder *o, const Expr *a) {
    a = ov_peel(a);
    for (int g = 0; a && a->kind == EX_CALL && !a->as.call_.fn_expr && !a->as.call_.ctor &&
                    call_dispatch_is_static(a) && g < 4; g++) {
        uint32_t k = ov_identity_param(a->as.call_.fn_binding);
        if (!k || k - 1 >= a->as.call_.n_args) break;
        a = ov_peel(a->as.call_.args[k - 1]);
    }
    for (int d = 0; a && a->kind == EX_GET_FIELD && d < 8; d++)
        a = ov_peel(a->as.get_field_.struct_expr);
    return a && a->kind == EX_VAR && a->as.var.binding &&
           (a->as.var.binding == o->place || ov_is_v(&o->c, a->as.var.binding));
}

/* May `x` itself (its operands aside) take an element out of the place? */
static bool ov_place_order_takes(OvOrder *o, const Expr *x) {
    switch (x->kind) {
        case EX_CALL: {
            if (x->as.call_.ctor) return false;
            if (x->as.call_.fn_expr || !call_dispatch_is_static(x)) return true;
            for (uint32_t i = 0; i < x->as.call_.n_args; i++)
                if (ov_order_is_place(o, x->as.call_.args[i]) && ov_call_arg_may_take(x, i))
                    return true;
            const Binding *fb = x->as.call_.fn_binding;
            OvTakes t;
            memset(&t, 0, sizeof t);
            ov_takes_callee(&t, fb);
            uint32_t cp = ov_callee_callp(&t, fb);
            for (uint32_t i = 0; i < x->as.call_.n_args && i < 32 && t.m != OV_SETS_ALL; i++)
                if (cp & (1u << i)) ov_takes_fn_arg(&t, x->as.call_.args[i]);
            return (t.m & o->pbit) != 0;
        }
        case EX_PERFORM: case EX_RESUME: case EX_DISCONTINUE: case EX_CALLCC:
        case EX_SHIFT: case EX_SHIFT0: case EX_CLONEABLE_SHIFT: case EX_SERIAL_SHIFT:
        case EX_AWAIT: case EX_YIELD: case EX_DYN_CALL: case EX_DYN_METHOD:
        case EX_CPS_CONT_APP: case EX_INLINE_C:
            return true;
        default:
            return false;
    }
}

static bool ov_order_drops_here(OvOrder *o, const Expr *x) {
    if (o->place) return ov_place_order_takes(o, x);
    if (x->kind == EX_CALL && ov_reach_call(o->c_known ? o->c.v : NULL, o->cexpr, x) &&
        !(o->c_known && (ov_call_drops_direct(&o->c, x) || ov_lam_call_drops(o, x)))) {
        o->reent = true;
        return true;
    }
    if (x->kind == EX_CALL) {
        if (o->c_known) return ov_call_drops_direct(&o->c, x) || ov_lam_call_drops(o, x);
        /* (with the container's type known, a drop operation counts when an
         * argument may reach it: `(vec-pop! (vec-get (.xs s) 0))` pops out
         * of the element, not the container) */
        if (!o->cexpr && !x->as.call_.fn_expr &&
            ov_drop_op_name(ov_fn_name(x->as.call_.fn_binding)))
            return true;
        return ov_unknown_call_drops(o->cexpr, x) || ov_lam_call_drops(o, x);
    }
    if (x->kind == EX_CLOSURE && o->c_known) {
        const struct Closure *cl = x->as.closure_.closure;
        for (uint32_t i = 0; cl && i < cl->n_captures; i++)
            if (ov_is_v(&o->c, cl->captures[i])) return true;
    }
    return false;
}

static void ov_order(OvOrder *o, const Expr *x);
static bool ov_order_visit(const Expr *c, void *ud) {
    OvOrder *o = (OvOrder *)ud;
    ov_order(o, c);
    return o->failed;
}

static void ov_order(OvOrder *o, const Expr *x) {
    if (!x || o->failed) return;
    if ((o->rootp1 || o->gbit) && x->kind == EX_VAR && ov_is_v(&o->g, x->as.var.binding))
        ov_held_commit(o);
    if (o->dropped && x->kind == EX_VAR && ov_is_v(&o->g, x->as.var.binding)) {
        const Binding *gb = x->as.var.binding;
        ov_r2_report(x, gb->name ? gb->name->name : "this value",
                     o->place ? "used after an element is taken out of the global it was "
                                "read from (by a take there, or by a call that may take "
                                "one), which may free it"
                     : o->reent ? "used after a call that may run code this function cannot "
                                  "see -- a function value, or a function that calls one -- "
                                  "while a lambda that captured its container, and drops or "
                                  "replaces its elements, may be called from there (it leaves "
                                  "its `let`)"
                              : "used after its container dropped or replaced an element");
        o->failed = true;
        return;
    }
    switch (x->kind) {
        case EX_IF: {
            ov_order(o, x->as.if_.cond);
            bool start = o->dropped;
            ov_order(o, x->as.if_.then_);
            bool d1 = o->dropped;
            o->dropped = start;
            ov_order(o, x->as.if_.else_or_null);
            o->dropped = o->dropped || d1;
            return;
        }
        case EX_MATCH: {
            ov_order(o, x->as.match_.scrutinee);
            bool start = o->dropped, any = start;
            for (uint32_t i = 0; i < x->as.match_.n_arms && !o->failed; i++) {
                o->dropped = start;
                ov_order(o, x->as.match_.arms[i].guard);
                ov_order(o, x->as.match_.arms[i].body);
                any = any || o->dropped;
            }
            o->dropped = any;
            return;
        }
        case EX_WHILE:
            /* Two turns: a drop late in the body reaches a use early in it. */
            for (int turn = 0; turn < 2 && !o->failed; turn++) {
                ov_order(o, x->as.while_.cond);
                ov_order(o, x->as.while_.body);
            }
            return;
        case EX_LET:
        case EX_LETREC: {
            /* P5: the free of the container a `set!` replaced
             * (ov_mut_set_patch) drops elements of that local's only: the
             * walk patched none with a borrow of one in scope. */
            const Expr *ms = ov_mut_set_patched(x);
            if (ms) {
                ov_order(o, ms);
                if (o->c_known && !o->place && ov_is_v(&o->c, ms->as.set_.target))
                    o->dropped = true;
                return;
            }
            uint32_t sg = o->g.n_alias, sc = o->c.n_alias;
            for (uint32_t i = 0; i < x->as.let_.n && !o->failed; i++) {
                const Expr *init = x->as.let_.bindings[i].init;
                const Binding *lb = x->as.let_.bindings[i].binding;
                ov_order(o, init);
                if (!lb) continue;
                if (ov_is_v_var(&o->g, init) && o->g.n_alias < OV_MAX_ALIAS)
                    o->g.alias[o->g.n_alias++] = lb;
                else if (o->place) {
                    /* (not the old value a place's `set!` binds: the
                     * rewrite's, freed or parked there) */
                    const Expr *pi = ov_peel(init);
                    if (pi && pi->kind == EX_VAR && ov_order_is_place(o, pi) && lb->name &&
                        strncmp(lb->name->name, "__ov_", 5) != 0 &&
                        o->c.n_alias < OV_MAX_ALIAS)
                        o->c.alias[o->c.n_alias++] = lb;
                } else if (o->c_known && ov_is_v_arg(&o->c, init) &&
                           o->c.n_alias < OV_MAX_ALIAS)
                    o->c.alias[o->c.n_alias++] = lb;
            }
            ov_order(o, x->as.let_.body);
            o->g.n_alias = sg;
            o->c.n_alias = sc;
            return;
        }
        case EX_FN: case EX_FN_DEF:
            return;
        default:
            break;
    }
    /* Operands first, in order, then the node's own effect: a call through
     * the borrow happens after its arguments ran. */
    cps_visit_children(x, ov_order_visit, o);
    if (o->failed) return;
    if ((o->rootp1 || o->gbit) && ov_calls_through(&o->g, x)) ov_held_commit(o);
    if (o->dropped && ov_calls_through(&o->g, x)) {
        const Binding *gb = x->as.call_.fn_binding;
        const bool hidden = gb && gb->name &&
                            strncmp(gb->name->name, "__call_head", 11) == 0;
        if (g_ov_note_mode)
            ov_note_copier(g_ov_cur_fn);
        else if (hidden)
            diag_emit_with_code(DIAG_ERROR, x->span, TUR_E0720_ELEMENT_BORROW_KEPT,
                "an argument of this call drops or replaces an element of the "
                "container the call head was read from, and the arguments run "
                "after the read; evaluate it before the call, or take the element "
                "out with vec-pop!, vec-remove! or vec-replace!");
        else
            ov_r2_report(x, gb && gb->name ? gb->name->name : "this value",
                         "used after its container dropped or replaced an element");
        o->failed = true;
        return;
    }
    ov_held_call_note(o, x);
    if (ov_order_drops_here(o, x)) o->dropped = true;
}

/* P7: a read `lb` of a global place's element held across its scope
 * (`later`, `body`): is it used after a take out of the place?  Run now when
 * this elaboration may be rolled back (a capture frame); otherwise once every
 * callee's facts are final (elab_owned_resolve_deferred_reads). */
typedef struct OvPlaceRead {
    struct OvPlaceRead *next;
    const Binding      *lb;
    const Binding      *pb;
    const Expr        **later;
    uint32_t            n_later;
    const Expr         *body;
    const Expr         *call;   /* a read lent to `call` (`at`), `later` its */
    const Expr         *at;     /* arguments after the read; else NULL */
    /* The function it is in, for its owned_held_* facts (ov_held_commit):
     * its parameters and `let`-bound lambdas. */
    Binding            *fnb;
    Binding *const     *params;
    uint32_t            n_params;
    void               *lams;
    uint32_t            n_lams;
} OvPlaceRead;

static Elab *g_ov_r2_elab;

/* P7: the global place a container expression names -- the global, or a
 * struct place's container field -- when a read of its element is counted
 * for the read's scope; `*takes` when an element can be taken out of it (a
 * Vec's or a MutableMap's; a persistent Map or Set has no take). */
static const Binding *ov_counted_place(const Expr *cexpr, bool *takes) {
    const Expr *cp = ov_peel(cexpr);
    const Binding *pb = NULL;
    if (cp && cp->kind == EX_VAR) pb = cp->as.var.binding;
    else if (cp && cp->kind == EX_GET_FIELD) {
        const Expr *se = ov_peel(cp->as.get_field_.struct_expr);
        pb = (se && se->kind == EX_VAR) ? se->as.var.binding : NULL;
        if (pb && pb->owned_place_kind != OV_STRUCT_PLACE) pb = NULL;
    }
    if (!pb || !pb->is_global || !pb->owned_place_id || !pb->owned_place_kind ||
        pb->owned_place_kind == OV_SUM_PLACE || pb->owned_place_kind == OV_CSUM_PLACE ||
        pb->owned_place_kind == OV_DSUM_PLACE || !ov_elem_desc(&cp->type))
        return NULL;
    OvKind ck = ov_container_kind(&cp->type, NULL, NULL);
    if (takes) *takes = ck == OC_VEC || ck == OC_MUTMAP;
    return pb;
}

static bool ov_place_read_run(const Binding *lb, const Binding *pb,
                              const Expr *const *later, uint32_t n_later, const Expr *body,
                              const Expr *call, const Expr *at) {
    OvOrder o;
    memset(&o, 0, sizeof o);
    o.g.v = lb;
    o.c.v = pb;
    o.c_known = true;
    o.place = pb;
    o.pbit = (uint64_t)1 << (pb->owned_place_id & 63);
    o.gbit = o.pbit;
    if (at) {
        /* A read lent to `call`: its later arguments run after it, and the
         * call runs while it is lent. */
        for (uint32_t i = 0; i < n_later && !o.failed; i++) {
            ov_order(&o, later[i]);
            if (o.dropped && !o.failed) {
                diag_emit_with_code(DIAG_ERROR, later[i]->span, TUR_E0720_ELEMENT_BORROW_KEPT,
                    "this argument may take an element out of the global that a read "
                    "passed before it (to the same call) came from -- it runs after the "
                    "read, and the take may free what the read borrows; evaluate it "
                    "before the call, or take the element out with vec-pop!, "
                    "vec-remove!, vec-replace! or mutmap-take!");
                return false;
            }
        }
        /* (what the call drops through the function's other parameters runs
         * while the read is lent: a caller handing it the global there) */
        if (!o.failed && call) {
            ov_held_call_note(&o, call);
            ov_held_commit(&o);
        }
        if (!o.failed && call && ov_place_order_takes(&o, call)) {
            diag_emit_with_code(DIAG_ERROR, at->span, TUR_E0720_ELEMENT_BORROW_KEPT,
                "this read of a global's element is lent to a call that may take an "
                "element out of that global (or run code that does), which may free "
                "it while the call runs; take the element out with vec-pop!, "
                "vec-remove!, vec-replace! or mutmap-take!, or share it with rc<T>");
            return false;
        }
        return !o.failed;
    }
    for (uint32_t i = 0; i < n_later && !o.failed; i++) ov_order(&o, later[i]);
    if (!o.failed) ov_order(&o, body);
    return !o.failed;
}

static bool ov_place_read_check(const Binding *lb, const Binding *pb,
                                const Expr *const *later, uint32_t n_later, const Expr *body,
                                const Expr *call, const Expr *at) {
    if (!g_ov_r2_elab || diag_capture_active())
        return ov_place_read_run(lb, pb, later, n_later, body, call, at);
    OvPlaceRead *p = (OvPlaceRead *)arena_alloc(g_ov_r2_elab->arena, sizeof *p);
    p->call = call;
    p->at = at;
    p->lb = lb;
    p->pb = pb;
    p->n_later = n_later;
    p->later = n_later ? (const Expr **)arena_alloc(g_ov_r2_elab->arena,
                                                    n_later * sizeof *p->later)
                       : NULL;
    for (uint32_t i = 0; i < n_later; i++) p->later[i] = later[i];
    p->body = body;
    p->fnb = g_ov_cur_fnb;
    p->params = g_ov_cur_params;
    p->n_params = g_ov_cur_n_params;
    p->n_lams = g_ov_lams_n;
    p->lams = NULL;
    if (g_ov_lams_n) {
        p->lams = arena_alloc(g_ov_r2_elab->arena, g_ov_lams_n * sizeof g_ov_lams[0]);
        memcpy(p->lams, g_ov_lams, g_ov_lams_n * sizeof g_ov_lams[0]);
    }
    p->next = (OvPlaceRead *)g_ov_r2_elab->owned_place_reads;
    g_ov_r2_elab->owned_place_reads = p;
    return true;
}

/* A `let` binding `lb` bound to a read of container `cexpr`; `later` and
 * `body` are its scope. */
static bool ov_check_let_read(const Binding *lb, const Expr *cexpr,
                              const Expr *const *later, uint32_t n_later,
                              const Expr *body) {
    OvWalk g;
    memset(&g, 0, sizeof g);
    g.v = lb;
    for (uint32_t i = 0; i < n_later; i++)
        if (!ov_g_ok(&g, later[i], false)) return false;
    if (!ov_g_ok(&g, body, false)) return false;
    /* P7 N: an inner container read straight out of a global's container
     * (or a struct global's field) is counted for this `let`'s scope
     * (elab_owned_place_rewrite_let), so neither a `set!` of the global nor a
     * discard of its elements frees it under the local: both are parked. */
    {
        bool takes = false;
        const Binding *pb = ov_counted_place(cexpr, &takes);
        if (pb) {
            /* ...but a take is not: it hands the element to the taker, which
             * frees it (checked once every callee's facts are final). */
            if (g_ov_note_mode || !takes) return true;
            return ov_place_read_check(lb, pb, later, n_later, body, NULL, NULL);
        }
    }
    OvOrder o;
    memset(&o, 0, sizeof o);
    o.g.v = lb;
    const Binding *cb = ov_container_binding(cexpr);
    o.c_known = cb != NULL;
    o.c.v = cb;
    o.cexpr = cb ? NULL : cexpr;
    o.rootp1 = ov_held_rootp1(cb, cexpr);
    o.gbit = o.rootp1 ? 0 : ov_held_gbit(cexpr);
    for (uint32_t i = 0; i < n_later && !o.failed; i++) ov_order(&o, later[i]);
    if (!o.failed) ov_order(&o, body);
    return !o.failed;
}

/* ---- the walk over a body: where may a read stand? ---- */

/* OVP_TAIL: the function's own value, a keep -- except that a read of the
 * parameter its value is a read of (g_ov_ret_read) may stand there, since
 * its callers take the call for that read (owned_returns_read_param). */
typedef enum { OVP_KEEP, OVP_FREE, OVP_TAIL } OvPos;
static const Binding *g_ov_ret_read;

static bool ov_r2(const Expr *x, OvPos pos);
typedef struct { bool ok; } OvR2Visit;
static bool ov_r2_visit(const Expr *c, void *ud) {
    OvR2Visit *u = (OvR2Visit *)ud;
    if (!ov_r2(c, OVP_KEEP)) { u->ok = false; return true; }
    return false;
}

static bool ov_r2_fn_body(const FnDef *fd) {
    return !fd || ov_r2(fd->body, OVP_KEEP);
}

/* A read of a type-variable element (the read itself is the carrier word;
 * the type variable is on the expression around it). */
static bool ov_tyvar_read_node(const Expr *x) {
    if (!x || x->type.kind != TY_TYVAR) return false;
    const Expr *p = ov_peel_fn_arg(x);
    return p && p->kind == EX_CALL && ov_is_tyvar_read(p);
}

/* P7: the read call under a borrowed read `x` -- through what a counted
 * place wraps one in, and the container field of a struct of containers
 * read (ov_read_container) -- or NULL. */
static const Expr *ov_read_call(const Expr *x) {
    for (int guard = 0; x && guard < 16; guard++) {
        const Expr *p = ov_peel_fn_arg(x);
        if (!p) return NULL;
        if (ov_counted_wrapper(p)) { x = p->as.do_.items[p->as.do_.n - 1]; continue; }
        if (p->kind == EX_GET_FIELD && ov_cstruct_field_of(p)) {
            x = ov_macro_value(p->as.get_field_.struct_expr);
            continue;
        }
        if (ov_hoisted_field_read(p)) { x = ov_macro_value(ov_hoisted_field_read(p)); continue; }
        if (ov_projection_param(p)) { x = ov_macro_value(p->as.call_.args[0]); continue; }
        return p->kind == EX_CALL ? p : NULL;
    }
    return NULL;
}

/* P7 N: is the value of `x` a borrowed read -- the read itself, or under
 * what a macro wraps one in: its `let` (map-get), a `do`, the counting
 * wrapper, or an identity call (tur-map-kcheck)? */
static bool ov_borrow_value(const Expr *x) {
    for (int guard = 0; x && guard < 16; guard++) {
        if (ov_read_container(x)) return true;
        x = ov_peel_fn_arg(x);
        if (!x) return false;
        if (x->kind == EX_LET) x = x->as.let_.body;
        else if (x->kind == EX_DO && ov_do_value_items(x) > 0)
            x = x->as.do_.items[ov_do_value_items(x) - 1];
        else if (x->kind == EX_CALL && !x->as.call_.fn_expr && !x->as.call_.ctor &&
                 call_dispatch_is_static(x)) {
            uint32_t k = ov_identity_param(x->as.call_.fn_binding);
            if (!k || k - 1 >= x->as.call_.n_args) return false;
            x = x->as.call_.args[k - 1];
        } else return false;
    }
    return false;
}

/* ...and the container it borrows from, under the same wrappers (or NULL). */
static const Expr *ov_borrow_container(const Expr *x) {
    for (int guard = 0; x && guard < 16; guard++) {
        const Expr *rc = ov_read_container(x);
        if (rc) return rc;
        x = ov_peel_fn_arg(x);
        if (!x) return NULL;
        if (x->kind == EX_LET) x = x->as.let_.body;
        else if (x->kind == EX_DO && ov_do_value_items(x) > 0)
            x = x->as.do_.items[ov_do_value_items(x) - 1];
        else if (x->kind == EX_CALL && !x->as.call_.fn_expr && !x->as.call_.ctor &&
                 call_dispatch_is_static(x)) {
            uint32_t k = ov_identity_param(x->as.call_.fn_binding);
            if (!k || k - 1 >= x->as.call_.n_args) return NULL;
            x = x->as.call_.args[k - 1];
        } else return NULL;
    }
    return NULL;
}

/* P7: a read `at` out of container `rc`, lent to call `x`, with `later` its
 * arguments after the read: they run after it, and the call runs while it is
 * lent -- may either drop or replace one of rc's elements (or, for a global
 * place, take one)?  Reports and returns false when so.  A global place's
 * answer waits for every callee's facts (ov_place_read_check).  `head`: the
 * read is the call's head, `((vec-get c i) args...)`. */
static bool ov_lent_read_ok(const Expr *x, const Expr *at, const Expr *rc,
                            const Expr *const *later, uint32_t n_later, bool head) {
    const Binding *cb = ov_container_binding(rc);
    bool takes = false;
    const Binding *pb = cb ? NULL : ov_counted_place(rc, &takes);
    if (pb) {
        if (!takes || g_ov_note_mode) return true;
        return ov_place_read_check(NULL, pb, later, n_later, NULL, head ? NULL : x, at);
    }
    for (uint32_t j = 0; j < n_later; j++) {
        const Expr *a = later[j];
        bool drops;
        {
            /* (an order walk over the argument, as over a `let`'s scope) */
            OvOrder o;
            memset(&o, 0, sizeof o);
            o.c_known = cb != NULL;
            o.c.v = cb;
            o.cexpr = cb ? NULL : rc;
            /* (the read is lent until the call returns: what the argument
             * calls ran while it was held) */
            o.rootp1 = ov_held_rootp1(cb, rc);
            o.gbit = o.rootp1 ? 0 : ov_held_gbit(rc);
            ov_order(&o, a);
            ov_held_commit(&o);
            drops = o.dropped || (cb && ov_may_drop_elems(cb, a));
        }
        if (drops) {
            diag_emit_with_code(DIAG_ERROR, a->span, TUR_E0720_ELEMENT_BORROW_KEPT,
                head ? "this argument drops or replaces an element of the container the "
                       "call head borrowed from -- it runs after the read; evaluate it "
                       "before the call, or take the element out with vec-pop!, "
                       "vec-remove! or vec-replace!"
                     : "this argument drops or replaces an element of the container that "
                       "a read passed before it (to the same call) borrows from -- it "
                       "runs after the read; evaluate it before the call, or take the "
                       "element out with vec-pop!, vec-remove! or vec-replace!");
            return false;
        }
    }
    /* The call itself, handed the container beside the read (or a lambda
     * that captured it). */
    if (!head) {
        OvOrder o;
        memset(&o, 0, sizeof o);
        o.c_known = cb != NULL;
        o.c.v = cb;
        o.cexpr = cb ? NULL : rc;
        /* (for a container this cannot name, the arguments that may reach it
         * -- not any drop operation, which the read's own `(vec-pop! (vec-get
         * vs 0))` is) */
        bool d;
        if (cb) {
            o.c.v = cb;
            d = ov_call_drops_direct(&o.c, x) || ov_lam_call_drops(&o, x);
        } else {
            d = ov_unknown_call_drops(rc, x) || ov_lam_call_drops(&o, x);
        }
        /* (`(f (vec-get vs 0))` through a function parameter `f`: what the
         * caller hands there runs with the read) */
        o.rootp1 = ov_held_rootp1(cb, rc);
        o.gbit = o.rootp1 ? 0 : ov_held_gbit(rc);
        ov_held_call_note(&o, x);
        ov_held_commit(&o);
        if (d) {
            diag_emit_with_code(DIAG_ERROR, at->span, TUR_E0720_ELEMENT_BORROW_KEPT,
                "this read is lent to a call that is also handed its container and may "
                "drop or replace one of its elements while the call runs; take the "
                "element out with vec-pop!, vec-remove! or vec-replace!, or share it "
                "with rc<T>");
            return false;
        }
        /* (a call that may run a lambda that left its `let` with the
         * container, and drops or replaces its elements: ov_reach_call) */
        if (ov_reach_call(cb, cb ? NULL : rc, x)) {
            diag_emit_with_code(DIAG_ERROR, at->span, TUR_E0720_ELEMENT_BORROW_KEPT,
                "this read is lent to a call that may run code this function cannot see "
                "-- a function value, or a function that calls one -- and a lambda that "
                "captured its container, and drops or replaces its elements, leaves its "
                "`let` and may be called from there; take the element out with "
                "vec-pop!, vec-remove! or vec-replace!, or share it with rc<T>");
            return false;
        }
    }
    return true;
}

/* P7: the container argument of the read `x` (through what a macro wraps
 * one in, and map-get's typed identity), whatever the element type, or
 * NULL when `x` is not a read. */
/* The value `x` stands for under what a macro wraps it in: its `let`
 * (map-get's), a `do`'s last value. */
static const Expr *ov_macro_value(const Expr *x) {
    for (int guard = 0; x && guard < 16; guard++) {
        const Expr *p = ov_peel_fn_arg(x);
        if (!p) return NULL;
        /* (The interpreter's hoist of a field read is the read itself, not
         * its body: `(.ys (.inn (vec-get vs 0)))` hoists twice, and the
         * inner `let`'s body, `(.inn __ctlhoist_N)`, no longer names the
         * element it reads.) */
        if (p->kind == EX_LET && ov_hoisted_field_read(p)) return p;
        if (p->kind == EX_LET) x = p->as.let_.body;
        else if (p->kind == EX_DO && !ov_counted_wrapper(p) && ov_do_value_items(p) > 0)
            x = p->as.do_.items[ov_do_value_items(p) - 1];
        else return x;
    }
    return x;
}

static const Expr *ov_read_arg_expr(const Expr *x) {
    const Expr *p = ov_peel_fn_arg(x);
    if (p && ov_counted_wrapper(p)) return ov_read_arg_expr(p->as.do_.items[p->as.do_.n - 1]);
    /* P7: a container field of a read (ov_read_container), the read
     * perhaps under its macro's `let` (map-get). */
    if (p && p->kind == EX_GET_FIELD && ov_cstruct_field_of(p))
        return ov_read_arg_expr(ov_macro_value(p->as.get_field_.struct_expr));
    if (ov_hoisted_field_read(p))
        return ov_read_arg_expr(ov_macro_value(ov_hoisted_field_read(p)));
    if (ov_projection_param(p)) return ov_read_arg_expr(ov_macro_value(p->as.call_.args[0]));
    int ra = ov_call_read_arg(p);
    if (ra < 0) return NULL;
    const Expr *c = ov_peel(p->as.call_.args[ra]);
    if (c && c->kind == EX_CALL && !c->as.call_.fn_expr && !c->as.call_.ctor &&
        call_dispatch_is_static(c)) {
        uint32_t k = ov_identity_param(c->as.call_.fn_binding);
        if (k && k - 1 < c->as.call_.n_args) c = ov_peel(c->as.call_.args[k - 1]);
    }
    return c;
}

/* Is `x` a read of an element of the local `b`? */
static bool ov_read_of(const Expr *x, const Binding *b) {
    if (!b) return false;
    const Expr *c = ov_read_arg_expr(x);
    return c && c->kind == EX_VAR && c->as.var.binding == b;
}

/* P7, the returns-read inference: the parameter (of `fd`) every value of
 * `x` is a read of an element of, -2 when `x` has no value (a panic), or
 * -1 when some value is anything else. */
static int ov_value_reads_param(Binding *const *params, uint32_t n_params,
                                const Expr *x, int depth) {
    if (!x || depth > 32) return -1;
    if (x->type.kind == TY_NEVER || x->kind == EX_PANIC || x->kind == EX_PANIC_WITH)
        return -2;
    const Expr *c = ov_read_arg_expr(x);
    if (c) {
        if (c->kind != EX_VAR) return -1;
        for (uint32_t i = 0; i < n_params && i < 32; i++)
            if (params[i] && params[i] == c->as.var.binding) return (int)i;
        return -1;
    }
    const Expr *p = ov_peel_fn_arg(x);
    if (!p) return -1;
    int got = -2;
    const Expr *sub[64];
    uint32_t n = 0;
    switch (p->kind) {
        case EX_IF:
            if (!p->as.if_.else_or_null) return -1;
            sub[n++] = p->as.if_.then_;
            sub[n++] = p->as.if_.else_or_null;
            break;
        case EX_MATCH:
            for (uint32_t i = 0; i < p->as.match_.n_arms && n < 64; i++)
                sub[n++] = p->as.match_.arms[i].body;
            break;
        case EX_DO: {
            uint32_t nv = ov_do_value_items(p);
            if (!nv) return -1;
            sub[n++] = p->as.do_.items[nv - 1];
            break;
        }
        case EX_LET:
            sub[n++] = p->as.let_.body;
            break;
        default:
            return -1;
    }
    for (uint32_t i = 0; i < n; i++) {
        int r = ov_value_reads_param(params, n_params, sub[i], depth + 1);
        if (r == -1) return -1;
        if (r == -2) continue;
        if (got >= 0 && got != r) return -1;
        got = r;
    }
    return got;
}

static bool ov_r2_defer_lend(const Expr *x, uint32_t i, const Expr *a);

static bool ov_r2(const Expr *x, OvPos pos) {
    if (!x) return true;
    if (ov_tyvar_read_node(x)) {
        if (pos != OVP_FREE && !(pos == OVP_TAIL && ov_read_of(x, g_ov_ret_read)))
            ov_note_copier(g_ov_cur_fn);
        const Expr *p = ov_peel_fn_arg(x);
        for (uint32_t i = 0; i < p->as.call_.n_args; i++)
            if (!ov_r2(p->as.call_.args[i], OVP_FREE)) return false;
        return true;
    }
    const Expr *cexpr = ov_read_container(x);
    if (cexpr) {
        if (pos != OVP_FREE && !(pos == OVP_TAIL && ov_read_of(x, g_ov_ret_read))) {
            ov_r2_report(x, "this read", "returned, stored or passed where it may be kept");
            return false;
        }
        const Expr *p = ov_read_call(x);
        for (uint32_t i = 0; p && i < p->as.call_.n_args; i++)
            if (!ov_r2(p->as.call_.args[i], OVP_FREE)) return false;
        return true;
    }
    switch (x->kind) {
        case EX_VAR: {
            /* P6: a read of a place other than a call through it would
             * outlive the count that defers the place's drops. */
            const Binding *gb = x->as.var.binding;
            if (pos != OVP_FREE && gb && gb->owned_place_id && !gb->owned_place_kind) {
                if (g_ov_note_mode) return true;
                diag_emit_with_code(DIAG_ERROR, x->span, TUR_E0720_ELEMENT_BORROW_KEPT,
                                    "'%s' is a `^mut` global that owns the closure it "
                                    "holds, and a `set!` drops it, so it can only be "
                                    "called here, as `(%s ...)`; to hand it on, pass a "
                                    "lambda that calls it (owned-containers-plan P6)",
                                    gb->name ? gb->name->name : "?",
                                    gb->name ? gb->name->name : "?");
                return false;
            }
            return true;
        }
        case EX_ASCRIBE: return ov_r2(x->as.ascribe_.inner, pos);
        case EX_FN_TO_FAT: return ov_r2(x->as.fn_to_fat_.inner, pos);
        case EX_POLY_TO_FAT: return ov_r2(x->as.poly_to_fat_.inner, pos);
        case EX_POLY_WRAP: return ov_r2(x->as.poly_wrap_.inner, pos);
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            for (uint32_t i = 0; i < x->as.do_.n; i++)
                if (!ov_r2(x->as.do_.items[i], i + 1 == nv ? pos : OVP_FREE))
                    return false;
            return true;
        }
        case EX_IF:
            return ov_r2(x->as.if_.cond, OVP_KEEP) &&
                   ov_r2(x->as.if_.then_, pos) &&
                   ov_r2(x->as.if_.else_or_null, pos);
        case EX_MATCH:
            /* P7: a match on a read of a glued sum lends the read. */
            if (!ov_r2(x->as.match_.scrutinee,
                       ov_match_lends_glued(x) && ov_borrow_value(x->as.match_.scrutinee)
                           ? OVP_FREE : OVP_KEEP))
                return false;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (!ov_r2(x->as.match_.arms[i].guard, OVP_KEEP) ||
                    !ov_r2(x->as.match_.arms[i].body, pos))
                    return false;
            return true;
        case EX_WHILE:
            return ov_r2(x->as.while_.cond, OVP_KEEP) &&
                   ov_r2(x->as.while_.body, OVP_FREE);
        case EX_GET_FIELD:
            /* P7: any other field of a read of a struct of containers is
             * copied out of it (a container field is the read itself,
             * above). */
            if (ov_borrow_value(x->as.get_field_.struct_expr))
                return ov_r2(x->as.get_field_.struct_expr, OVP_FREE);
            break;
        case EX_LET:
        case EX_LETREC:
            for (uint32_t i = 0; i < x->as.let_.n; i++) {
                const Expr *init = x->as.let_.bindings[i].init;
                const Binding *lb = x->as.let_.bindings[i].binding;
                /* P6: the old value a place's `set!` hands to the place, and
                 * the new one, which R1 checked as the value of the `set!`. */
                if (lb && ov_sym_is(lb->name, "__ov_place_old")) continue;
                if (lb && ov_sym_is(lb->name, "__ov_place_new")) {
                    if (!ov_r2(init, OVP_FREE)) return false;
                    continue;
                }
                bool is_read = false;
                const Expr *cx = (x->kind == EX_LET && lb) ? ov_init_borrow(init, &is_read)
                                                           : NULL;
                if (is_read) {
                    if (!ov_r2(init, OVP_FREE)) return false;
                    const Expr *later[64];
                    uint32_t nl = 0;
                    for (uint32_t j = i + 1; j < x->as.let_.n && nl < 64; j++)
                        later[nl++] = x->as.let_.bindings[j].init;
                    if (!ov_check_let_read(lb, cx, later, nl, x->as.let_.body))
                        return false;
                    continue;
                }
                if (x->kind == EX_LET && lb && lb->owned_tyvar_read) {
                    /* A generic body's read of an `A`: the same rules, noted. */
                    if (!ov_r2(init, OVP_FREE)) return false;
                    const Expr *later[64];
                    uint32_t nl = 0;
                    for (uint32_t j = i + 1; j < x->as.let_.n && nl < 64; j++)
                        later[nl++] = x->as.let_.bindings[j].init;
                    const Expr *cx2 = ov_read_arg_expr(init);
                    bool saved = g_ov_note_mode;
                    g_ov_note_mode = true;
                    (void)ov_check_let_read(lb, cx2, later, nl, x->as.let_.body);
                    g_ov_note_mode = saved;
                    continue;
                }
                if (!ov_r2(init, OVP_KEEP)) return false;
            }
            return ov_r2(x->as.let_.body, pos);
        case EX_CALL: {
            const Expr *head = x->as.call_.fn_expr;
            const Expr *hc = head ? ov_read_container(head) : NULL;
            if (head && !ov_r2(head, OVP_FREE)) return false;
            if (hc) {
                /* `((vec-get c i) args...)`: the arguments run after the read
                 * and may not drop or replace c's elements. */
                if (!ov_lent_read_ok(x, head, hc, (const Expr *const *)x->as.call_.args,
                                     x->as.call_.n_args, true))
                    return false;
            }
            /* An identity callee's value is its argument (tur-map-kcheck, the
             * typed identity map-get wraps its map in): that argument stands
             * where the call does. */
            uint32_t idp = (!x->as.call_.fn_expr && !x->as.call_.ctor &&
                            call_dispatch_is_static(x))
                               ? ov_identity_param(x->as.call_.fn_binding) : 0;
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                /* `(f (& (vec-get c i)))`: a reference to the element, lent
                 * when f only reads its `&T` parameter (owned_struct_lend_mask,
                 * as `(& s)` of a struct local is). */
                if (a && a->kind == EX_BORROW_IMMUT && ov_borrow_value(a->as.borrow_immut_.expr)) {
                    const Binding *fb = x->as.call_.fn_binding;
                    bool lend = !x->as.call_.fn_expr && fb && fb->is_global && i < 32 &&
                                call_dispatch_is_static(x) &&
                                (fb->owned_struct_lend_mask & (1u << i)) != 0;
                    if (!ov_r2(a->as.borrow_immut_.expr, lend ? OVP_FREE : OVP_KEEP))
                        return false;
                    continue;
                }
                bool is_read = ov_borrow_value(a);
                if (is_read && !x->as.call_.fn_expr &&
                    ov_free_op_name(ov_fn_name(x->as.call_.fn_binding))) {
                    ov_r2_report(a, "this read", "freed (its container frees it)");
                    return false;
                }
                if (idp == i + 1) {
                    if (!ov_r2(a, pos)) return false;
                    continue;
                }
                bool lend = (is_read || ov_tyvar_read_node(a)) && ov_arg_lends_fn(x, i);
                if (!lend && is_read && ov_r2_defer_lend(x, i, a)) lend = true;
                /* P7: a type-variable element handed to a function value's
                 * slot that is not `^borrow` -- the copier refusal says how
                 * to lend it instead. */
                if (!lend && ov_tyvar_read_node(a) &&
                    (x->as.call_.fn_expr || !x->as.call_.fn_binding ||
                     !x->as.call_.fn_binding->is_global))
                    ov_note_fnslot_copier(g_ov_cur_fn);
                if (!ov_r2(a, lend ? OVP_FREE : OVP_KEEP)) return false;
                /* P7: the arguments after a lent read run after it, and the
                 * call runs while it is lent. */
                if (lend && is_read) {
                    const Expr *rc = ov_borrow_container(a);
                    if (rc && !ov_lent_read_ok(x, a, rc,
                                               (const Expr *const *)x->as.call_.args + i + 1,
                                               x->as.call_.n_args - i - 1, false))
                        return false;
                }
            }
            return ov_r2(x->as.call_.dict_arg, OVP_KEEP);
        }
        case EX_CLOSURE:
            return ov_r2_fn_body(x->as.closure_.closure ? x->as.closure_.closure->fn : NULL);
        case EX_FN:
            return ov_r2_fn_body(x->as.fn_.fn);
        case EX_FN_DEF:
            return true;
        default:
            break;
    }
    OvR2Visit u = { true };
    cps_visit_children(x, ov_r2_visit, &u);
    return u.ok;
}

/* P7: a local whose glued sum a struct place's `set!` took (owned_sum_stored,
 * ov_sv_sum) has handed over its payload box: the place frees it on a later
 * `set!`, and the local still points at it.  So it may be used that once --
 * a second read, or the one read run again by a loop, a closure or a
 * `defer`, could read the freed box.  Uses are counted over the rest of the
 * binding's `let`, after the whole body is elaborated. */
typedef struct { const Binding *b; uint32_t uses; bool rep; const Expr *bad; } OvSumUse;
static bool ov_sum_use_visit(const Expr *c, void *ud);
static void ov_sum_uses(OvSumUse *u, const Expr *x) {
    if (!x) return;
    switch (x->kind) {
        case EX_VAR:
            if (x->as.var.binding == u->b) {
                if (++u->uses > 1 || u->rep) { if (!u->bad) u->bad = x; }
            }
            return;
        case EX_CLOSURE: {
            const struct Closure *c = x->as.closure_.closure;
            for (uint32_t i = 0; c && i < c->n_captures; i++)
                if (c->captures[i] == u->b) { u->uses += 2; if (!u->bad) u->bad = x; }
            return;
        }
        case EX_FN: case EX_FN_DEF: return;
        case EX_WHILE: case EX_DEFER: {
            bool saved = u->rep;
            u->rep = true;
            cps_visit_children(x, ov_sum_use_visit, u);
            u->rep = saved;
            return;
        }
        default: break;
    }
    cps_visit_children(x, ov_sum_use_visit, u);
}
static bool ov_sum_use_visit(const Expr *c, void *ud) {
    ov_sum_uses((OvSumUse *)ud, c);
    return false;
}

static bool ov_sum_stored_visit(const Expr *c, void *ud);
static void ov_sum_stored_walk(bool *ok, const Expr *x) {
    if (!x) return;
    if (x->kind == EX_LET || x->kind == EX_LETREC) {
        for (uint32_t j = 0; j < x->as.let_.n; j++) {
            const Binding *lb = x->as.let_.bindings[j].binding;
            if (!lb || !lb->owned_sum_stored) continue;
            OvSumUse u = { lb, 0, false, NULL };
            for (uint32_t i = x->kind == EX_LETREC ? 0 : j + 1; i < x->as.let_.n; i++)
                ov_sum_uses(&u, x->as.let_.bindings[i].init);
            ov_sum_uses(&u, x->as.let_.body);
            if (!u.bad) continue;
            const char *nm = lb->name && lb->name->name ? lb->name->name : "?";
            experiment_warn_if_used("owned-containers");
            diag_emit_with_code(DIAG_ERROR, u.bad->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                                "'%s' handed the payload of its optional struct to a `^mut` "
                                "global's `set!`, which frees it when a later `set!` "
                                "replaces it, so '%s' may be used only there, once -- this "
                                "use %s; build a fresh one for the `set!`, or read the "
                                "global's field instead (owned-containers-plan P7)",
                                nm, nm, u.uses > 1 ? "is another" : "runs again (a loop or a `defer`)");
            *ok = false;
        }
    }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure && x->as.closure_.closure->fn)
        ov_sum_stored_walk(ok, x->as.closure_.closure->fn->body);
    else if (x->kind == EX_FN && x->as.fn_.fn)
        ov_sum_stored_walk(ok, x->as.fn_.fn->body);
    cps_visit_children(x, ov_sum_stored_visit, ok);
}
static bool ov_sum_stored_visit(const Expr *c, void *ud) {
    ov_sum_stored_walk((bool *)ud, c);
    return false;
}

/* P7: the sum place `x`'s value is, on every path, the value of -- a bare
 * `(Option Pos)` global, or a struct place's optional struct field,
 * `(. h sel)` (that struct place). */
static const Binding *ov_struct_place_sum_leaf(const Expr *x);
static const Binding *ov_value_sum_place(const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 8) return NULL;
    switch (x->kind) {
        case EX_VAR: {
            const Binding *b = x->as.var.binding;
            return (b && b->is_global && b->owned_place_id &&
                    b->owned_place_kind == OV_SUM_PLACE) ? b : NULL;
        }
        case EX_GET_FIELD:
            return ov_struct_place_sum_leaf(x);
        case EX_IF: {
            if (!x->as.if_.else_or_null) return NULL;
            const Binding *a = ov_value_sum_place(x->as.if_.then_, d + 1);
            return a && a == ov_value_sum_place(x->as.if_.else_or_null, d + 1) ? a : NULL;
        }
        case EX_LET: case EX_LETREC:
            return ov_value_sum_place(x->as.let_.body, d + 1);
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            return nv > 0 ? ov_value_sum_place(x->as.do_.items[nv - 1], d + 1) : NULL;
        }
        default:
            return NULL;
    }
}

/* ------------------------------------------------------------------------- *
 * P5/P7: owned facts across a cycle of functions
 * ------------------------------------------------------------------------- *
 *
 * A function's owned facts (owned_vec_infer_masks) read its callees' -- a
 * callee not inferred yet is read as keeping what it is handed, so they come
 * out short, never wrong.  fwd_gen_order cannot put every callee first in a
 * cycle: `(defn eval [^borrow e : Ex] (match e (Sum xs) (sum-at xs 0 0) ...))`
 * with `sum-at` (which calls `eval` on its elements) defined after it was
 * inferred keeping `e`, for good -- so `sum-at`'s `(eval (vec-get xs i))`
 * was a false TUR-E0720 and a caller's tree handed to `eval` leaked.
 *
 * So a function whose body calls one whose facts are not final -- not
 * inferred yet, or itself waiting -- waits here (owned_facts_waiting), and is
 * inferred again each time one of those arrives or grows, until none is
 * left.  Every pass reads only facts that hold, so each answer holds; a
 * caller checked against a shorter one stays as conservative as it was.  An
 * R2 lend to a function whose facts are not final is taken for a lend and
 * checked once every fact is (elab_owned_resolve_deferred_reads), where a
 * refusal is reported as it would have been at the call.  A speculative
 * elaboration (a capture frame), whose body and diagnostics may be rolled
 * back, only notes that it waits -- a kept one is never elaborated again,
 * and a rolled-back one's retry replaces the note; it neither infers others
 * again from its facts nor defers a refusal. */
typedef struct OvReinfer {
    struct OvReinfer *next;
    Binding          *b;
    Binding *const   *params;
    uint32_t          n_params;
    const Expr       *body;
    const Binding   **callees;   /* the functions its body calls, not itself */
    uint32_t          n_callees;
} OvReinfer;

typedef struct OvR2Pending {
    struct OvR2Pending *next;
    const Expr         *call;
    uint32_t            i;
    const Expr         *arg;
} OvR2Pending;

/* A function with a Turmeric body whose owned facts inference infers. */
static bool ov_fn_infers(const Binding *fb) {
    return fb && fb->is_global && fb->type.kind == TY_FN && !fb->body_is_inline_c &&
           !fb->is_extern_c && !fb->closure_fn_binding && !fb->is_param &&
           !fb->is_instance_method;
}

static bool ov_facts_final(const Binding *fb) {
    return fb->nonretain_inferred && !fb->owned_facts_waiting;
}

static bool ov_r2_defer_lend(const Expr *x, uint32_t i, const Expr *a) {
    if (!g_ov_r2_elab || g_ov_note_mode || diag_capture_active() || i >= 32) return false;
    if (x->as.call_.fn_expr || x->as.call_.ctor || !call_dispatch_is_static(x) ||
        i >= x->as.call_.n_args)
        return false;
    const Binding *fb = x->as.call_.fn_binding;
    if (!ov_fn_infers(fb) || ov_facts_final(fb)) return false;
    const Expr *pa = ov_peel_fn_arg(x->as.call_.args[i]);
    if (!pa || !(ov_is_container(&pa->type) || ov_glue_type(&pa->type))) return false;
    OvR2Pending *p = (OvR2Pending *)arena_alloc(g_ov_r2_elab->arena, sizeof *p);
    /* (a copy: a later pass may rewrite the call node in place) */
    Expr *cx = (Expr *)arena_alloc(g_ov_r2_elab->arena, sizeof *cx);
    *cx = *x;
    p->call = cx;
    p->i = i;
    p->arg = a;
    p->next = (OvR2Pending *)g_ov_r2_elab->owned_r2_pending;
    g_ov_r2_elab->owned_r2_pending = p;
    return true;
}

/* ---- P5/P7: a call checked against its callee's owned_held_* facts ----
 *
 * Recorded while the caller's body is checked (the lambdas it binds are
 * known then), answered once every function's R2 has run: the callee's
 * facts are R2's.  Per argument (at most 32): the parameter of the caller
 * its path starts from (a wrapper inherits the callee's facts through it),
 * the global place it names, and for a function value what calling it may
 * call among the caller's parameters, take, and drop through the paths of
 * the other arguments. */
typedef struct OvHeldCall {
    struct OvHeldCall *next;
    /* The callee and arguments as recorded: a later pass may rewrite the
     * call node in place (an HKT dict clone's result unboxed through an
     * ascription), so it is not read again. */
    const Binding     *callee;
    Expr *const       *args;
    Binding           *fnb;
    uint32_t           n;
    int8_t            *rootp;
    uint64_t          *rootg;
    uint32_t          *fnp;
    uint64_t          *tk;
    uint32_t          *drops;
    /* The arguments (bit i) whose container a lambda that leaves its `let`
     * captured and may drop through (ov_reach_has): code the callee cannot
     * see may run it. */
    uint32_t           reach;
} OvHeldCall;

/* May calling the lambda `c` (or one it captures in turn) drop, take,
 * replace or free something `r` reaches? */
static bool ov_lam_drops_root(const struct Closure *c, const Binding *r, int d) {
    if (!c || !c->fn || !c->fn->body || d > 8) return true;
    if (ov_deep_drops_param(NULL, r, 0, c->fn->body)) return true;
    for (uint32_t i = 0; i < c->n_captures; i++) {
        const struct Closure *in = ov_lam_of(c->captures[i]);
        if (in && in != c && ov_lam_drops_root(in, r, d + 1)) return true;
    }
    return false;
}

/* May calling the function value `a` drop through `r`? */
static bool ov_held_fn_drops(const Expr *a, const Binding *r) {
    const Expr *p = ov_peel_fn_arg(a);
    if (!p) return false;
    if (p->kind == EX_CLOSURE) return ov_lam_drops_root(p->as.closure_.closure, r, 0);
    if (p->kind == EX_VAR && p->as.var.binding) {
        const Binding *b = p->as.var.binding;
        const struct Closure *lc = ov_lam_of(b);
        if (lc) return ov_lam_drops_root(lc, r, 0);
        if (b->is_lifted_lambda) {
            const FnDef *fd = b->source_fn_def;
            return !fd || !fd->body || ov_deep_drops_param(NULL, r, 0, fd->body);
        }
        /* (a named function reaches a local only through its arguments, and
         * a global's discards are parked while it is lent; what it takes is
         * the call's `tk`) */
        if (b->is_global) return false;
        /* (a parameter: the caller's caller answers, through `fnp`) */
        for (uint32_t k = 0; g_ov_cur_params && k < g_ov_cur_n_params; k++)
            if (g_ov_cur_params[k] == b) return false;
        return !r->is_global;
    }
    return !r->is_global;
}

/* ov_reach_walk: the lambdas of a body that stay in their `let` -- a `let`
 * binds one the rest only calls or lends (closure_let_binding_escapes), or a
 * callee's parameter only calls it -- and then, for every other lambda, the
 * bindings it captures and may drop through (g_ov_reach). */
typedef struct { const Expr *kept[64]; uint32_t n; bool over; } OvReachKept;
static bool ov_reach_kept_visit(const Expr *c, void *ud);
static void ov_reach_kept_walk(OvReachKept *k, const Expr *x) {
    if (!x) return;
    if (x->kind == EX_LET || x->kind == EX_LETREC) {
        for (uint32_t i = 0; x->kind == EX_LET && i < x->as.let_.n; i++) {
            const Expr *in = ov_peel_fn_arg(x->as.let_.bindings[i].init);
            if (!in || in->kind != EX_CLOSURE || closure_let_binding_escapes(x, i)) continue;
            if (k->n == 64) { k->over = true; continue; }
            k->kept[k->n++] = in;
        }
    }
    if (x->kind == EX_CALL && !x->as.call_.fn_expr) {
        for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
            const Expr *in = ov_peel_fn_arg(x->as.call_.args[i]);
            if (!in || in->kind != EX_CLOSURE || !ov_param_only_called(x, i)) continue;
            if (k->n == 64) { k->over = true; continue; }
            k->kept[k->n++] = in;
        }
    }
    if (x->kind == EX_CLOSURE) {
        const struct Closure *c = x->as.closure_.closure;
        if (c && c->fn) ov_reach_kept_walk(k, c->fn->body);
        return;
    }
    if (x->kind == EX_FN || x->kind == EX_FN_DEF) return;
    cps_visit_children(x, ov_reach_kept_visit, k);
}
static bool ov_reach_kept_visit(const Expr *c, void *ud) {
    ov_reach_kept_walk((OvReachKept *)ud, c);
    return false;
}
static bool ov_reach_visit(const Expr *c, void *ud);
static void ov_reach_walk_in(const OvReachKept *k, const Expr *x) {
    if (!x) return;
    if (x->kind == EX_CLOSURE) {
        const struct Closure *c = x->as.closure_.closure;
        if (!c) return;
        bool kept = false;
        for (uint32_t i = 0; i < k->n && !kept; i++) kept = k->kept[i] == x;
        for (uint32_t i = 0; !kept && i < c->n_captures; i++) {
            const Binding *cb = c->captures[i];
            if (!cb || cb->is_global || cb->type.kind == TY_FN) continue;
            bool have = false;
            for (uint32_t j = 0; j < g_ov_reach_n && !have; j++) have = g_ov_reach[j] == cb;
            if (have) continue;
            bool sfo = g_ov_deep_frees_only;
            const Binding *sroot = g_ov_interp_env_root;
            g_ov_deep_frees_only = true;
            g_ov_interp_env_root = g_interpret_mode && cb->owned_env_container ? cb : NULL;
            bool drops = ov_lam_drops_root(c, cb, 0);
            g_ov_deep_frees_only = sfo;
            g_ov_interp_env_root = sroot;
            if (!drops) continue;
            if (g_ov_reach_n == OV_REACH_MAX) { g_ov_reach_over = true; continue; }
            g_ov_reach[g_ov_reach_n++] = cb;
        }
        if (c->fn) ov_reach_walk_in(k, c->fn->body);
        return;
    }
    if (x->kind == EX_FN || x->kind == EX_FN_DEF) return;
    cps_visit_children(x, ov_reach_visit, (void *)k);
}
static bool ov_reach_visit(const Expr *c, void *ud) {
    ov_reach_walk_in((const OvReachKept *)ud, c);
    return false;
}
static void ov_reach_walk(const Expr *body) {
    g_ov_reach_n = 0;
    g_ov_reach_over = false;
    OvReachKept k;
    memset(&k, 0, sizeof k);
    ov_reach_kept_walk(&k, body);
    /* (more lambdas than it keeps track of: any may leave) */
    if (k.over) k.n = 0;
    ov_reach_walk_in(&k, body);
}

static void ov_held_call_check(OvHeldCall *p, bool report);

static void ov_held_call_record(Elab *e, const Expr *x) {
    uint32_t n = x->as.call_.n_args < 32 ? x->as.call_.n_args : 32;
    int8_t   rootp[32];
    uint64_t rootg[32], tk[32];
    uint32_t fnp[32], drops[32];
    const Binding *root[32];
    bool fnv[32], any = false;
    for (uint32_t i = 0; i < n; i++) {
        const Expr *a = x->as.call_.args[i];
        rootp[i] = -1;
        rootg[i] = 0;
        fnp[i] = 0;
        tk[i] = 0;
        drops[i] = 0;
        fnv[i] = ov_held_is_fn_value(a);
        root[i] = fnv[i] ? NULL : ov_path_root(a);
        if (root[i] && root[i]->type.kind == TY_FN) root[i] = NULL;
        /* (through the `let` locals on the way: a rename of a parameter or
         * a global is that parameter or global) */
        const Binding *hr = fnv[i] ? NULL : ov_held_path(a, NULL, NULL);
        if (hr && hr->type.kind == TY_FN) hr = NULL;
        for (uint32_t k = 0; hr && g_ov_cur_params && k < g_ov_cur_n_params && k < 32; k++)
            if (g_ov_cur_params[k] == hr) rootp[i] = (int8_t)k;
        if (!fnv[i]) {
            const Binding *pg = ov_takes_place_of(NULL, a);
            if (!pg && hr && hr->is_global && hr->owned_place_id) pg = hr;
            if (pg) rootg[i] = (uint64_t)1 << (pg->owned_place_id & 63);
        }
        any = any || fnv[i] || rootp[i] >= 0 || rootg[i] || hr;
    }
    if (!any) return;
    for (uint32_t j = 0; j < n; j++) {
        if (!fnv[j]) continue;
        OvTakes t;
        ov_held_takes_init(&t);
        ov_held_fn_arg(&t, x->as.call_.args[j]);
        fnp[j] = t.callp;
        tk[j] = t.m;
        for (uint32_t i = 0; i < n; i++)
            if (i != j && root[i] && ov_held_fn_drops(x->as.call_.args[j], root[i]))
                drops[j] |= 1u << i;
    }
    OvHeldCall *p = (OvHeldCall *)arena_alloc(e->arena, sizeof *p);
    memset(p, 0, sizeof *p);
    p->callee = x->as.call_.fn_binding;
    p->args = x->as.call_.args;
    p->fnb = g_ov_cur_fnb;
    p->n = n;
    p->rootp = (int8_t *)arena_alloc(e->arena, n * sizeof *p->rootp);
    p->rootg = (uint64_t *)arena_alloc(e->arena, n * sizeof *p->rootg);
    p->fnp = (uint32_t *)arena_alloc(e->arena, n * sizeof *p->fnp);
    p->tk = (uint64_t *)arena_alloc(e->arena, n * sizeof *p->tk);
    p->drops = (uint32_t *)arena_alloc(e->arena, n * sizeof *p->drops);
    memcpy(p->rootp, rootp, n * sizeof *rootp);
    memcpy(p->rootg, rootg, n * sizeof *rootg);
    memcpy(p->fnp, fnp, n * sizeof *fnp);
    memcpy(p->tk, tk, n * sizeof *tk);
    memcpy(p->drops, drops, n * sizeof *drops);
    for (uint32_t i = 0; i < n; i++) {
        if (fnv[i] || !(g_ov_reach_n || g_ov_reach_over)) continue;
        const Binding *r = root[i] ? root[i] : ov_path_root(x->as.call_.args[i]);
        if (r && r->type.kind != TY_FN && ov_reach_has(r)) p->reach |= 1u << i;
    }
    /* (an elaboration that may be rolled back answers now, with what is
     * known: it may never reach the end) */
    if (diag_capture_active()) {
        ov_held_call_check(p, true);
        return;
    }
    p->next = (OvHeldCall *)e->owned_held_calls;
    e->owned_held_calls = p;
}

static void ov_held_calls_walk(Elab *e, const Expr *x);
static bool ov_held_calls_visit(const Expr *c, void *ud) {
    ov_held_calls_walk((Elab *)ud, c);
    return false;
}
static void ov_held_calls_walk(Elab *e, const Expr *x) {
    if (!x) return;
    if (x->kind == EX_CLOSURE) {
        const struct Closure *c = x->as.closure_.closure;
        if (c && c->fn) ov_held_calls_walk(e, c->fn->body);
        return;
    }
    if (x->kind == EX_FN || x->kind == EX_FN_DEF) return;
    if (x->kind == EX_CALL && !x->as.call_.fn_expr && !x->as.call_.ctor &&
        x->as.call_.n_args && call_dispatch_is_static(x) && ov_fn_infers(x->as.call_.fn_binding))
        ov_held_call_record(e, x);
    cps_visit_children(x, ov_held_calls_visit, e);
}

/* Hand the caller what it inherits through its own parameters (true when
 * that grew its facts); with `report`, refuse what the callee's facts say
 * this call may not hand it.  One report per call. */
/* The drop facts a wrapper inherits: the callee drops through argument j
 * (owned_held_dropp) while it holds a read of argument i's element
 * (owned_held_dreadp) or of a global's: when j is one of the caller's
 * parameters, so does the caller -- with i's parameter, or the global i or
 * the callee reads, as the read. */
static bool ov_held_drop_propagate(OvHeldCall *p) {
    const Binding *fb = p->callee;
    uint32_t dr = fb->owned_held_dreadp, dp = fb->owned_held_dropp;
    if (!dp || !p->fnb) return false;
    uint32_t addr = 0, addd = 0;
    uint64_t addg = 0;
    for (uint32_t j = 0; j < p->n && j < 32; j++) {
        if (!(dp & (1u << j)) || p->rootp[j] < 0) continue;
        uint32_t r2 = 0;
        uint64_t g2 = fb->owned_held_gread;
        for (uint32_t i = 0; i < p->n && i < 32; i++) {
            if (i == j || !(dr & (1u << i))) continue;
            if (p->rootp[i] >= 0 && p->rootp[i] != p->rootp[j]) r2 |= 1u << p->rootp[i];
            g2 |= p->rootg[i];
        }
        if (!r2 && !g2) continue;
        addr |= r2;
        addg |= g2;
        addd |= 1u << p->rootp[j];
    }
    Binding *c = p->fnb;
    if ((c->owned_held_dreadp | addr) == c->owned_held_dreadp &&
        (c->owned_held_dropp | addd) == c->owned_held_dropp &&
        (c->owned_held_gread | addg) == c->owned_held_gread)
        return false;
    c->owned_held_dreadp |= addr;
    c->owned_held_dropp |= addd;
    c->owned_held_gread |= addg;
    return true;
}

static bool ov_held_call_propagate(OvHeldCall *p) {
    const Binding *fb = p->callee;
    uint32_t rp = fb->owned_held_readp, cp = fb->owned_held_callp;
    uint64_t tk = fb->owned_held_takes;
    bool dgrew = ov_held_drop_propagate(p);
    if (!rp || !p->fnb) return dgrew;
    uint32_t addr = 0, addc = 0;
    uint64_t addt = 0;
    for (uint32_t i = 0; i < p->n; i++) {
        if (!(rp & (1u << i)) || p->rootp[i] < 0) continue;
        uint32_t c2 = 0;
        uint64_t t2 = tk;
        for (uint32_t j = 0; j < p->n; j++)
            if (j != i && (cp & (1u << j))) {
                c2 |= p->fnp[j];
                t2 |= p->tk[j];
            }
        if (!c2 && !t2) continue;
        addr |= 1u << p->rootp[i];
        addc |= c2;
        addt |= t2;
    }
    Binding *c = p->fnb;
    if ((c->owned_held_readp | addr) == c->owned_held_readp &&
        (c->owned_held_callp | addc) == c->owned_held_callp &&
        (c->owned_held_takes | addt) == c->owned_held_takes)
        return dgrew;
    c->owned_held_readp |= addr;
    c->owned_held_callp |= addc;
    c->owned_held_takes |= addt;
    return true;
}

static void ov_held_call_check(OvHeldCall *p, bool report) {
    (void)ov_held_call_propagate(p);
    if (!report) return;
    const Binding *fb = p->callee;
    uint32_t rp = fb->owned_held_readp, cp = fb->owned_held_callp;
    uint64_t tk = fb->owned_held_takes;
    const char *callee = fb->name ? fb->name->name : "the callee";
    /* The callee drops through argument j while it holds a read of an
     * element of argument i's container, or of a global it names: handed
     * that container (or a container holding it) for j too, or that global,
     * it frees the element under its read. */
    uint32_t dr = fb->owned_held_dreadp, dp = fb->owned_held_dropp;
    uint64_t gr = fb->owned_held_gread;
    for (uint32_t j = 0; dp && j < p->n && j < 32; j++) {
        if (!(dp & (1u << j))) continue;
        const Expr *aj = p->args[j];
        if (p->rootg[j] & gr) {
            diag_emit_with_code(DIAG_ERROR, aj->span, TUR_E0720_ELEMENT_BORROW_KEPT,
                "this global is handed to `%s`, which may drop, replace or take an "
                "element through this parameter while it holds a read of one of the "
                "global's elements by name -- it would free the element under the read; "
                "pass another container, or take the element out with vec-pop!, "
                "vec-remove! or vec-replace!",
                callee);
            return;
        }
        for (uint32_t i = 0; i < p->n && i < 32; i++) {
            if (i == j || !(dr & (1u << i))) continue;
            if (!ov_held_args_alias(p->args[i], aj)) continue;
            diag_emit_with_code(DIAG_ERROR, aj->span, TUR_E0720_ELEMENT_BORROW_KEPT,
                "this container is also handed to `%s` as an earlier or later argument, "
                "and `%s` may drop, replace or take an element through this one while it "
                "holds a read of an element of the other -- it would free the element "
                "under the read; pass two different containers, or take the element out "
                "with vec-pop!, vec-remove! or vec-replace!",
                callee, callee);
            return;
        }
    }
    for (uint32_t i = 0; i < p->n; i++) {
        if (!(rp & (1u << i))) continue;
        uint64_t g = p->rootg[i];
        if (g && (tk & g)) {
            diag_emit_with_code(DIAG_ERROR, p->args[i]->span,
                TUR_E0720_ELEMENT_BORROW_KEPT,
                "this global is lent to `%s`, which holds a read of one of its elements "
                "while it calls something that may take one out of the global -- the "
                "taker frees it under the read; take the element out with vec-pop!, "
                "vec-remove!, vec-replace! or mutmap-take!, or share it with rc<T>",
                callee);
            return;
        }
        /* A container a lambda that left its `let` captured and drops
         * through: code the callee calls while it holds the read may be that
         * lambda (a global handler, say). */
        if (i < 32 && (p->reach & (1u << i))) {
            bool unk = tk == OV_SETS_ALL;
            for (uint32_t j = 0; j < p->n && j < 32 && !unk; j++)
                unk = j != i && (cp & (1u << j)) && p->tk[j] == OV_SETS_ALL;
            if (unk) {
                diag_emit_with_code(DIAG_ERROR, p->args[i]->span,
                    TUR_E0720_ELEMENT_BORROW_KEPT,
                    "this container is lent to `%s`, which holds a read of one of its "
                    "elements while it calls code it cannot see -- a function value, or a "
                    "function that calls one -- and a lambda that captured the container, "
                    "and drops or replaces its elements, leaves its `let` and may be called "
                    "from there; take the element out with vec-pop!, vec-remove! or "
                    "vec-replace!, or share it with rc<T>",
                    callee);
                return;
            }
        }
        for (uint32_t j = 0; j < p->n; j++) {
            if (j == i || !(cp & (1u << j))) continue;
            bool bad = (p->drops[j] & (1u << i)) != 0 ||
                       (g && ((p->tk[j] & g) || p->fnp[j]));
            if (!bad) continue;
            diag_emit_with_code(DIAG_ERROR, p->args[j]->span,
                TUR_E0720_ELEMENT_BORROW_KEPT,
                "this function value may drop, replace or take an element of the "
                "container passed beside it, and `%s` calls it (itself or through a "
                "callee) while a read of one of that container's elements is held; take "
                "the element out with vec-pop!, vec-remove! or vec-replace!, or share it "
                "with rc<T>",
                callee);
            return;
        }
    }
}

static void ov_held_calls_resolve(Elab *e) {
    OvHeldCall *q = (OvHeldCall *)e->owned_held_calls, *rev = NULL;
    e->owned_held_calls = NULL;
    while (q) {
        OvHeldCall *n = q->next;
        q->next = rev;
        rev = q;
        q = n;
    }
    /* A wrapper's facts first, to a fixed point: its callers are checked
     * against them. */
    for (int round = 0; round < 64; round++) {
        bool grew = false;
        for (q = rev; q; q = q->next) grew = ov_held_call_propagate(q) || grew;
        if (!grew) break;
    }
    for (q = rev; q; q = q->next) ov_held_call_check(q, true);
}

void elab_owned_resolve_deferred_reads(Elab *e) {
    OvR2Pending *p = (OvR2Pending *)e->owned_r2_pending;
    e->owned_r2_pending = NULL;
    /* (the list is newest first: report in source order) */
    OvR2Pending *rev = NULL;
    while (p) {
        OvR2Pending *n = p->next;
        p->next = rev;
        rev = p;
        p = n;
    }
    for (p = rev; p; p = p->next)
        if (!ov_arg_lends_fn(p->call, p->i))
            ov_r2_report(p->arg, "this read", "returned, stored or passed where it may be kept");
    OvPlaceRead *q = (OvPlaceRead *)e->owned_place_reads, *qr = NULL;
    e->owned_place_reads = NULL;
    while (q) {
        OvPlaceRead *n = q->next;
        q->next = qr;
        qr = q;
        q = n;
    }
    for (q = qr; q; q = q->next) {
        /* (in the function it was read in: its facts, parameters, lambdas) */
        Binding *const *sp = g_ov_cur_params;
        uint32_t snp = g_ov_cur_n_params, sln = g_ov_lams_n;
        Binding *sfb = g_ov_cur_fnb;
        __typeof__(g_ov_lams) slams;
        memcpy(slams, g_ov_lams, sizeof g_ov_lams);
        g_ov_cur_params = q->params;
        g_ov_cur_n_params = q->n_params;
        g_ov_cur_fnb = q->fnb;
        g_ov_lams_n = q->n_lams;
        if (q->n_lams) memcpy(g_ov_lams, q->lams, q->n_lams * sizeof g_ov_lams[0]);
        (void)ov_place_read_run(q->lb, q->pb, (const Expr *const *)q->later, q->n_later, q->body,
                                q->call, q->at);
        memcpy(g_ov_lams, slams, sizeof g_ov_lams);
        g_ov_lams_n = sln;
        g_ov_cur_params = sp;
        g_ov_cur_n_params = snp;
        g_ov_cur_fnb = sfb;
    }
    ov_held_calls_resolve(e);
}

typedef struct { const Binding *self; const Binding **out; uint32_t n, cap; } OvCallees;
static bool ov_callees_visit(const Expr *c, void *ud);
static void ov_callees_walk(OvCallees *u, const Expr *x) {
    if (!x) return;
    if (x->kind == EX_CALL && !x->as.call_.fn_expr && !x->as.call_.ctor) {
        const Binding *fb = x->as.call_.fn_binding;
        if (fb != u->self && ov_fn_infers(fb)) {
            bool seen = false;
            for (uint32_t k = 0; k < u->n && !seen; k++) seen = u->out[k] == fb;
            if (!seen) {
                if (u->n == u->cap) {
                    u->cap = u->cap ? u->cap * 2 : 8;
                    u->out = (const Binding **)realloc(u->out, u->cap * sizeof *u->out);
                    if (!u->out) { fprintf(stderr, "tur: oom\n"); abort(); }
                }
                u->out[u->n++] = fb;
            }
        }
    }
    cps_visit_children(x, ov_callees_visit, u);
}
static bool ov_callees_visit(const Expr *c, void *ud) {
    ov_callees_walk((OvCallees *)ud, c);
    return false;
}

static bool ov_reinfer_calls(const OvReinfer *p, const Binding *fb) {
    for (uint32_t k = 0; k < p->n_callees; k++)
        if (p->callees[k] == fb) return true;
    return false;
}

static bool ov_reinfer_waits(const OvReinfer *p) {
    for (uint32_t k = 0; k < p->n_callees; k++)
        if (!ov_facts_final(p->callees[k])) return true;
    return false;
}

/* The owned facts of `b`, to see whether an inference changed them. */
typedef struct {
    uint32_t nr, rp, rv, pay, keeps, sl, spm, own, cfn;
    uint64_t sets, takes;
    uint32_t callp;
    uint8_t  rbp;
    bool     rf, rfop, rfs, rff, rb, sk, cop;
} OvFacts;
static OvFacts ov_facts_of(const Binding *b) {
    OvFacts f;
    memset(&f, 0, sizeof f);
    f.nr = b->owned_vec_nonretain_mask;
    f.rp = b->owned_vec_returns_param_mask;
    f.rv = b->owned_result_views_mask;
    f.pay = b->owned_payload_nonretain_mask;
    f.keeps = b->owned_vec_keeps_elems_mask;
    f.sl = b->owned_struct_lend_mask;
    f.spm = b->owned_sum_param_mask;
    f.own = b->own_param_mask;
    f.cfn = b->owned_copier_fnres_mask;
    f.sets = b->owned_sets_places;
    f.takes = b->owned_takes_places;
    f.callp = b->owned_takes_callp;
    f.rbp = b->owned_rebuild_param;
    f.rf = b->owned_vec_returns_fresh;
    f.rfop = b->owned_vec_returns_fresh_or_param;
    f.rfs = b->owned_returns_fresh_sum;
    f.rff = b->owned_returns_fresh_fn;
    f.rb = b->owned_rebuilds;
    f.sk = b->owned_sets_known;
    f.cop = b->owned_copies_tyvar_elem;
    return f;
}

void elab_owned_reinfer_forward(Elab *e, Binding *b, Binding *const *params,
                                uint32_t n_params, const Expr *body) {
    /* (Under --interpret too: the interpreter frees nothing, but it runs the
     * R2 refusals, which read these facts -- without the second pass a cycle
     * like `eval-ex`/`sum-at` was a false TUR-E0720 there alone.) */
    if (!g_opt_owned_containers || !e || !b) return;
    /* 1. Does b wait?  (A function elaborated again replaces its entry.) */
    OvReinfer **pp = (OvReinfer **)&e->owned_reinfer_pending;
    for (OvReinfer **q = pp; *q; q = &(*q)->next)
        if ((*q)->b == b) { *q = (*q)->next; break; }
    b->owned_facts_waiting = false;
    if (body && !b->body_is_inline_c && ov_fn_infers(b)) {
        OvCallees u = { b, NULL, 0, 0 };
        ov_callees_walk(&u, body);
        OvReinfer probe = { NULL, b, params, n_params, body, u.out, u.n };
        if (ov_reinfer_waits(&probe)) {
            OvReinfer *p = (OvReinfer *)arena_alloc(e->arena, sizeof *p);
            *p = probe;
            p->callees = (const Binding **)arena_alloc(e->arena, u.n * sizeof *u.out);
            memcpy(p->callees, u.out, u.n * sizeof *u.out);
            p->next = *pp;
            *pp = p;
            b->owned_facts_waiting = true;
        }
        free(u.out);
    }
    if (!*pp || diag_capture_active()) return;
    /* 2. Infer again each one that calls a function whose facts arrived or
     * grew -- b first. */
    const Binding *work[64];
    uint32_t nw = 0;
    work[nw++] = b;
    for (uint32_t guard = 0; nw && guard < 4096; guard++) {
        const Binding *x = work[--nw];
        for (OvReinfer *p = *pp; p; p = p->next) {
            if (p->b == x || !ov_reinfer_calls(p, x)) continue;
            OvFacts before = ov_facts_of(p->b);
            owned_vec_infer_masks(p->b, p->params, p->n_params, p->body);
            OvFacts after = ov_facts_of(p->b);
            if (memcmp(&before, &after, sizeof before) != 0 && nw < 64) work[nw++] = p->b;
        }
    }
    /* 3. Done waiting: every callee final (to a fixed point -- one that
     * stops waiting may free another). */
    for (bool cleared = true; cleared;) {
        cleared = false;
        for (OvReinfer *p = *pp; p; p = p->next)
            if (p->b->owned_facts_waiting && !ov_reinfer_waits(p)) {
                p->b->owned_facts_waiting = false;
                cleared = true;
            }
    }
    for (OvReinfer **q = pp; *q;)
        if (!(*q)->b->owned_facts_waiting) *q = (*q)->next;
        else q = &(*q)->next;
}

bool elab_owned_check_reads(Elab *e, Binding *fn, Binding *const *params,
                            uint32_t n_params, const Expr *body) {
    if (!g_opt_owned_containers || !body) return true;
    {
        bool sok = true;
        ov_sum_stored_walk(&sok, body);
        if (!sok) return false;
    }
    g_ov_r2_elab = e;
    g_ov_cur_fn = fn && fn->name ? fn->name : e->current_fn_name;
    /* P7: a function whose value is, on every path, a read of an element of
     * one parameter returns that read -- its callers take the call for it,
     * a borrow of their argument.  Not when a caller was checked first: it
     * took the value for an owner. */
    int rp = -1;
    if (fn && params && !fn->owned_seen_unchecked && !fn->body_is_inline_c)
        rp = ov_value_reads_param(params, n_params, body, 0);
    if (rp < 0) rp = -1;
    if (fn) fn->owned_returns_read_param = rp >= 0 ? (uint8_t)(rp + 1) : 0;
    /* P7: a getter of a sum place, `(defn cur [] : (Option Pos) g)`, or of
     * a struct place's optional struct, `(. h sel)`. */
    const Binding *rplace = NULL;
    if (fn && n_params == 0 && !fn->owned_seen_unchecked && !fn->body_is_inline_c)
        rplace = ov_value_sum_place(body, 0);
    if (fn) fn->owned_returns_place = rplace ? rplace->owned_place_id : 0;
    const Binding *saved_ret = g_ov_ret_read;
    g_ov_ret_read = rp >= 0 ? params[rp] : NULL;
    Binding *const *saved_params = g_ov_cur_params;
    uint32_t saved_np = g_ov_cur_n_params;
    Binding *saved_fnb = g_ov_cur_fnb;
    g_ov_cur_params = params;
    g_ov_cur_n_params = params ? n_params : 0;
    g_ov_cur_fnb = fn;
    if (fn) {
        fn->owned_held_readp = 0;
        fn->owned_held_callp = 0;
        fn->owned_held_takes = 0;
        fn->owned_held_dreadp = 0;
        fn->owned_held_dropp = 0;
        fn->owned_held_gread = 0;
    }
    /* (the body's `let`-bound lambdas: ov_lam_call_drops) */
    uint32_t saved_lams_n = g_ov_lams_n;
    __typeof__(g_ov_lams) saved_lams;
    memcpy(saved_lams, g_ov_lams, sizeof g_ov_lams);
    g_ov_lams_n = 0;
    ov_lams_walk(body);
    /* (the locals a lambda that leaves its `let` may drop through) */
    const Binding *saved_reach[OV_REACH_MAX];
    uint32_t saved_reach_n = g_ov_reach_n;
    bool saved_reach_over = g_ov_reach_over;
    memcpy(saved_reach, g_ov_reach, sizeof g_ov_reach);
    ov_reach_walk(body);
    bool ok = ov_r2(body, rp >= 0 ? OVP_TAIL : OVP_KEEP);
    /* P5/P7: the calls to check against their callees' owned_held_* facts. */
    if (fn) ov_held_calls_walk(e, body);
    memcpy(g_ov_reach, saved_reach, sizeof g_ov_reach);
    g_ov_reach_n = saved_reach_n;
    g_ov_reach_over = saved_reach_over;
    memcpy(g_ov_lams, saved_lams, sizeof g_ov_lams);
    g_ov_lams_n = saved_lams_n;
    g_ov_ret_read = saved_ret;
    if (fn) fn->owned_reads_checked = true;
    /* P7: a container place is only lent.  (A getter's value is its
     * callers' read.) */
    ov_container_places_r2(e, body, rplace != NULL);
    g_ov_cur_params = saved_params;
    g_ov_cur_n_params = saved_np;
    g_ov_cur_fnb = saved_fnb;
    if (fn && ov_is_copier(fn->name)) fn->owned_copies_tyvar_elem = true;
    if (fn) fn->owned_copier_fnres_mask = ov_fnres_mask(fn->name);
    g_ov_r2_elab = NULL;
    return ok;
}

/* ------------------------------------------------------------------------- *
 * P6: a `^mut` global that holds a closure is a place
 * ------------------------------------------------------------------------- *
 *
 * `(def ^mut handler : (fn [int] int) start)` owns the closure it holds, as a
 * container owns its elements: the initial value and every `set!` must hand
 * it an owner (R1), and a `set!` drops the value it overwrites.  A call
 * through the global may be running the very closure a `set!` replaces --
 * a handler that installs its successor -- so the drop is DEFERRED while a
 * call through the place runs (R2, "A place the running code can reach
 * defers its drops"):
 *
 *   (handler x)        =>  (do (tur-owned-place-enter ID)
 *                              (let [__ov_place_r (handler x)]
 *                                (tur-owned-place-leave ID)
 *                                __ov_place_r))
 *   (set! handler v)   =>  (let [__ov_place_new v
 *                                __ov_place_old handler]
 *                            (set! handler __ov_place_new)
 *                            (tur-owned-place-replace ID __ov_place_old 1))
 *
 * The place table (stdlib/vec.tur, tur-owned-place-op) counts the calls in
 * flight per place, parks a replaced value while the count is not zero and
 * drops the parked values when it returns to zero.  Any other read of the
 * global -- bound by `let`, passed, returned, stored -- would outlive that
 * count, so R2 refuses it (TUR-E0720): call the global, or pass a lambda
 * that calls it.
 *
 * Whether a place drops at all is decided for the whole program, after
 * elaboration (cps.c, cps_place_finalize): not in a program with a
 * multi-shot construct or one not compiled whole (as the containers'
 * drops), not for a place some call went uncounted through, and not for a
 * plain global in a program that can start a thread (plan, "A plain global
 * when the program can start a thread"), which is warned about.  A place
 * that does not drop does not count either: its enter, leave and replace
 * name id 0, which the table ignores, and the old value is kept, as before.
 *
 * A `^thread-local` global is a place in any program: each thread has its
 * own value and calls only its own, so each thread counts its own calls, in
 * a table of its own.  Its rows are numbered from 257 on the wire
 * (ov_place_wire_id), which is how the table tells the two kinds apart.
 *
 * Not yet: a global holding a container, an `rc`-shared container. */

#define OV_MAX_PLACES 255
static Binding *g_ov_places[OV_MAX_PLACES + 1];
/* P7: the uses of a container place that do not lend it, recorded before
 * its first `set!` (ov_place_note_keep). */
#define OV_MAX_KEEPS 8
static Span        g_ov_keep_at[OV_MAX_PLACES + 1][OV_MAX_KEEPS];
static const char *g_ov_keep_what[OV_MAX_PLACES + 1][OV_MAX_KEEPS];
static uint8_t     g_ov_n_keeps[OV_MAX_PLACES + 1];

static bool     g_ov_place_warned[OV_MAX_PLACES + 1];
static uint32_t g_ov_n_places;
const Form *g_ov_place_tail_form;     /* the call a `^tailcall` annotates */
static const Form *g_ov_place_skip;   /* the call a rewrite wraps: as written */
const Binding *g_ov_place_set_target; /* the place a `set!` rewrite stores into */

const Binding *g_ov_place_self_value; /* the place whose plain `set!` value is elaborated */

bool elab_owned_place_self_move(const Binding *b) {
    return b && g_opt_owned_containers &&
           (g_ov_place_set_target == b || g_ov_place_self_value == b) &&
           b->owned_place_kind == OV_DSUM_PLACE;
}

uint32_t owned_place_count(void) { return g_ov_n_places; }

/* The whole-program decision (cps_place_finalize): does place `id` drop what
 * it replaces?  Recorded so the emitter can drop a `^thread-local` place's
 * value when its thread exits. */
static bool g_ov_place_keeps[OV_MAX_PLACES + 1];
static bool g_ov_place_decided;

void owned_place_set_keeps(uint32_t id, bool keeps) {
    if (id < 1 || id > g_ov_n_places) return;
    g_ov_place_keeps[id] = keeps;
    g_ov_place_decided = true;
}

bool owned_place_drops(const Binding *b) {
    return g_opt_owned_containers && g_ov_place_decided && b && b->owned_place_id &&
           !b->owned_place_kind &&
           b->owned_place_id <= g_ov_n_places && g_ov_places[b->owned_place_id] == b &&
           !g_ov_place_keeps[b->owned_place_id];
}

/* P7: a `^thread-local` container place that drops frees its thread's last
 * value when the thread exits, as a closure place drops its closure.  The
 * descriptor its free goes by (stdlib/vec.tur's tur-owned-drop-word), or 0
 * when `b` is not such a place.  A struct place's container fields are
 * answered by owned_place_exit_leaf. */
static bool ov_place_exit_drops(const Binding *b) {
    return g_opt_owned_containers && g_ov_place_decided && b && b->is_thread_local &&
           b->owned_place_id && b->owned_place_kind &&
           b->owned_place_id <= g_ov_n_places && g_ov_places[b->owned_place_id] == b &&
           !g_ov_place_keeps[b->owned_place_id];
}

int64_t owned_place_exit_desc(const Binding *b) {
    if (!ov_place_exit_drops(b) || b->owned_place_kind == OV_STRUCT_PLACE ||
        b->owned_place_kind == OV_SUM_PLACE || b->owned_place_kind == OV_DSUM_PLACE)
        return 0;
    if (b->owned_place_kind == OV_OPTC_PLACE) {
        /* The niche word is the container or 0, which the drop skips. */
        Type in;
        return ov_optc_inner(&b->type, &in) ? ov_container_desc(&in, 0) : 0;
    }
    return ov_container_desc(&b->type, 0);
}

/* A `set!` of a global that holds a container (or a struct that holds one)
 * would leak the one it replaces: a global's container is not dropped on
 * reassignment yet, so the flag refuses it instead (TUR-E0722).  A stopgap:
 * plan P7 replaces the refusal with the drop.  A Scheme-lowered global's internal `set!` is its first
 * value, not a reassignment. */
bool elab_owned_check_container_global_set(const Binding *b, Span at) {
    if (!g_opt_owned_containers || !b || !b->is_global || b->deferred_init || b->is_dynvar)
        return true;
    /* A global without `^mut` cannot be `set!` at all, and the base check
     * after this one says so and how to fix it; a reason about leaking would
     * send the reader after the wrong fix. */
    if (!b->is_mut) return true;
    /* P7: a container place frees the one a `set!` replaces. */
    if (b->owned_place_id && b->owned_place_kind) return true;
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    OvKind k = ov_container_kind(&b->type, &val, &key);
    /* A sum or a node that reaches a container -- a defdata with a Vec in
     * an arm, a `(Result (Vec int) E)`, a struct field erased to its carrier
     * -- is no place either, and its `set!` would leak the container.  An
     * `(Option C)` is a place (OV_OPTC_PLACE) when its initial value is
     * owned, so here it is one whose initial value is not. */
    bool optc = k == OC_NONE && ov_optc_inner(&b->type, NULL);
    bool in_sum = k == OC_NONE && !optc && !ov_struct_holds_owner(&b->type, 0) &&
                  ov_type_reaches_container(&b->type);
    /* P7: a global whose type a place may have (a struct of optional
     * structs or rc handles, an `(Option Pos)`) that is no place: its
     * initial value is not one it owns, so its `set!` frees nothing. */
    bool unowned_init = k == OC_NONE && !in_sum && b->is_mut &&
                        (optc || ov_struct_place_def(b) || ov_sum_place_type(&b->type));
    /* P7: a closure in a sum's constructor -- `(Some f)`, a defdata's `(Run
     * f)` -- which only a sum place (OV_CSUM_PLACE) frees. */
    bool cl_sum = k == OC_NONE && !optc && !in_sum && !unowned_init &&
                  !ov_struct_holds_owner(&b->type, 0) && ov_type_reaches_sum_closure(&b->type);
    if (k == OC_NONE && !ov_struct_holds_owner(&b->type, 0) && !in_sum && !unowned_init &&
        !cl_sum)
        return true;
    experiment_warn_if_used("owned-containers");
    const char *nm = ov_fn_name(b);
    if (unowned_init && optc) {
        diag_emit_with_code(DIAG_ERROR, at, TUR_E0722_CONTAINER_GLOBAL_REASSIGNED,
                            "'%s' is a global that holds an optional container, and "
                            "a `set!` would leak the one it replaces: its initial "
                            "value is not one it owns (owned-containers-plan P7) -- "
                            "start it from `None` or `(Some C)` of a fresh container "
                            "(`(vec-new)`, `(vec-of ...)`, a call of a function that "
                            "builds one), not another global's",
                            nm);
        return false;
    }
    if (unowned_init && !ov_struct_holds_owner(&b->type, 0)) {
        diag_emit_with_code(DIAG_ERROR, at, TUR_E0722_CONTAINER_GLOBAL_REASSIGNED,
                            "'%s' is a global that holds %s, and a `set!` would leak "
                            "the one it replaces: its initial value is not one it "
                            "owns (owned-containers-plan P7) -- start it from a "
                            "constructor, `(Some (Pos 1 2))` or `None`, a call of a "
                            "function that builds one, or a fresh `(rc/of ...)`, not "
                            "another global's",
                            nm, ov_sum_place_type(&b->type)
                                    ? "an optional struct"
                                    : "a struct with an optional struct or an rc handle "
                                      "in it");
        return false;
    }
    if ((in_sum || cl_sum) && b->is_mut && ov_csum_def(&b->type) &&
        (!b->is_thread_local || ov_csum_exit_ok(&b->type))) {
        diag_emit_with_code(DIAG_ERROR, at, TUR_E0722_CONTAINER_GLOBAL_REASSIGNED,
                            "'%s' is a global of a sum whose constructors hold "
                            "containers or closures, and a `set!` would leak the ones "
                            "it replaces: its initial value is not one it owns "
                            "(owned-containers-plan P7) -- start it from a constructor "
                            "whose containers and closures are fresh (`(vec-new)`, a "
                            "lambda written there, a call of a function that builds "
                            "one), not another global's",
                            nm);
        return false;
    }
    if (in_sum && b->is_mut && ov_dsum_def(&b->type)) {
        diag_emit_with_code(DIAG_ERROR, at, TUR_E0722_CONTAINER_GLOBAL_REASSIGNED,
                            "'%s' is a global of a recursive sum whose nodes hold "
                            "containers, and a `set!` would leak the ones it replaces: "
                            "its initial value is not one it owns "
                            "(owned-containers-plan P7) -- start it from a constructor "
                            "whose containers are fresh (`(vec-new)`, a call of a "
                            "function that builds one), not another global's",
                            nm);
        return false;
    }
    if (in_sum) {
        diag_emit_with_code(DIAG_ERROR, at, TUR_E0722_CONTAINER_GLOBAL_REASSIGNED,
                            "'%s' is a global whose value holds a container inside a "
                            "sum that a `set!` does not free yet (a defdata that is "
                            "recursive and also holds a closure, or that holds a "
                            "struct that owns something besides containers and "
                            "closures; one sum inside another that also holds a "
                            "closure or holds the outer one back; a generic one on "
                            "the int64 carrier that holds itself at another type, or "
                            "the nodes of another generic one; a recursive one in a struct's "
                            "field; or one in a `^thread-local` global that holds a "
                            "container its thread's exit cannot free -- in a struct "
                            "field too), "
                            "and a `set!` would leak the one it "
                            "replaces (owned-containers-plan P7); for now change the "
                            "container in place, through a `match` on the global",
                            nm);
        return false;
    }
    if (cl_sum) {
        diag_emit_with_code(DIAG_ERROR, at, TUR_E0722_CONTAINER_GLOBAL_REASSIGNED,
                            "'%s' is a global whose value holds a closure inside a sum "
                            "that a `set!` does not free yet (a defdata that is "
                            "recursive or holds the closure in a `^copy` struct or in "
                            "one that owns something besides containers and closures, "
                            "a generic one that does not flow by value), and a `set!` "
                            "would leak the one it replaces (owned-containers-plan P7); "
                            "for now hold the closure in a global of its own function "
                            "type, or in a struct's field",
                            nm);
        return false;
    }
    /* Why this global is not a place (ov_container_place_kind, the def). */
    const char *why =
        k == OC_NONE
            ? (ov_struct_place_def(b)
                   ? (b->is_thread_local && !ov_struct_csum_exit_ok(ov_struct_place_def(b))
                          ? "it is `^thread-local` and holds a sum whose constructors "
                            "hold a container its thread's exit cannot free yet -- "
                            "make it a plain `^mut` global"
                          : "its initial value is not its constructor over fresh "
                            "containers, optional containers, closures, sums of "
                            "either, optional structs and rc handles, nor a call "
                            "of a function that builds it over fresh ones, so it "
                            "does not own them")
                   : "it is a struct with a field that holds something a `set!` "
                     "does not free yet (a sum that carries a container or a "
                     "closure and is recursive or also holds a struct that owns "
                     "something besides containers and closures; "
                     "two boxed structs in one constructor; or a nested struct "
                     "that holds an rc handle)")
        : ov_container_place_kind(b) == OC_NONE
            ? "its elements own something a `set!` of the global does not free "
              "(a sum that carries a container, a closure or itself, such as "
              "an Option of a Vec; a key or set element that owns "
              "something; or a container that holds one)"
            : "its initial value is not one it owns -- start it from a fresh "
              "container (vec-new, map-new, ...)";
    if (k == OC_MAP || k == OC_SET)
        diag_emit_with_code(DIAG_ERROR, at, TUR_E0722_CONTAINER_GLOBAL_REASSIGNED,
                            "'%s' is a global that holds a %s, and a `set!` would leak "
                            "the version it replaces: %s (owned-containers-plan P7); "
                            "for now keep the versions in a local, where each is "
                            "dropped at scope exit, or hold a MutableMap and change it "
                            "with mutmap-set!",
                            nm, k == OC_MAP ? "persistent Map" : "persistent Set", why);
    else
        diag_emit_with_code(DIAG_ERROR, at, TUR_E0722_CONTAINER_GLOBAL_REASSIGNED,
                            "'%s' is a global that holds %s, and a `set!` would leak "
                            "the one it replaces: %s (owned-containers-plan P7); for "
                            "now change it in place instead (vec-push!, vec-set!, "
                            "vec-drop-last!, mutmap-set!, mutmap-delete!)",
                            nm, k == OC_NONE ? "a struct with a container in it"
                                : k == OC_VEC ? "a Vec" : "a MutableMap", why);
    return false;
}

/* A fresh compile starts with no places (a REPL turn keeps its session's). */
void elab_owned_reset_places(void) {
    memset(g_ov_places, 0, sizeof g_ov_places);
    memset(g_ov_place_warned, 0, sizeof g_ov_place_warned);
    memset(g_ov_place_keeps, 0, sizeof g_ov_place_keeps);
    g_ov_n_places = 0;
    g_ov_place_decided = false;
    g_ov_any_container_place = false;
    memset(g_ov_n_keeps, 0, sizeof g_ov_n_keeps);
}

const Binding *owned_place_binding(uint32_t id) {
    return (id >= 1 && id <= g_ov_n_places) ? g_ov_places[id] : NULL;
}

/* The thread-rule warning, once per place (cps_place_finalize). */
void owned_place_warn_threads(uint32_t id) {
    const Binding *b = owned_place_binding(id);
    if (!b || g_ov_place_warned[id]) return;
    g_ov_place_warned[id] = true;
    if (b->owned_place_kind) {
        diag_emit_with_code(DIAG_WARNING, b->span, TUR_W0721_PLACE_NOT_DROPPED_THREADS,
                            "'%s' frees neither the %s a `set!` replaces nor the "
                            "closures a `vec-set!` removes from it: the program can "
                            "start threads, and another thread may be reading what "
                            "would be freed, so it leaks as before; "
                            "if each thread can have its own, declare it "
                            "`^thread-local` (owned-containers-plan P7; "
                            "`tur explain TUR-W0721`)",
                            ov_fn_name(b),
                            ov_kind_noun((OvKind)b->owned_place_kind));
        return;
    }
    diag_emit_with_code(DIAG_WARNING, b->span, TUR_W0721_PLACE_NOT_DROPPED_THREADS,
                        "'%s' is not freed when it is reassigned: the program can "
                        "start threads, and another thread may be calling the "
                        "closure a `set!` would drop, so the old closure leaks as "
                        "before; if each thread can have its own, declare it "
                        "`^thread-local` (owned-containers-plan P6; "
                        "`tur explain TUR-W0721`)",
                        ov_fn_name(b));
}

/* A `^deferred-init` global is the Scheme lowering's (a `#lang r7rs`
 * define after the program's first expression): its value arrives through an
 * internal `set!`, and it is not a place. */
static bool ov_place_candidate(const Binding *b) {
    return b && b->is_global && b->is_mut && !b->is_atomic &&
           !b->is_dynvar && !b->deferred_init && b->type.kind == TY_FN &&
           !b->type.as.fn.cfnptr && b->type.as.fn.boxed;
}

/* The id a place's enter, leave and replace calls carry: a `^thread-local`
 * place's row is in the calling thread's own table, ids 257-511. */
static int64_t ov_place_wire_id(const Binding *b) {
    return (int64_t)b->owned_place_id + (b->is_thread_local ? 256 : 0);
}

/* R1 for a value a place is given: an owner, looking through the blocks
 * that yield one -- `(let [x 4] (fn ...))` is the lambda written there. */
static const char *ov_place_owner_refusal(const Expr *x, int depth) {
    const Expr *p = ov_peel_fn_arg(x);
    if (!p || depth > 32) return ov_own_arg_refusal(x, x ? x->span : (Span){0});
    switch (p->kind) {
        case EX_LET:
        case EX_LETREC:
            return ov_place_owner_refusal(p->as.let_.body, depth + 1);
        case EX_DO: {
            uint32_t n = ov_do_value_items(p);
            return n ? ov_place_owner_refusal(p->as.do_.items[n - 1], depth + 1)
                     : "it is not a value this call can take";
        }
        case EX_IF: {
            const Expr *arms[2] = { p->as.if_.then_, p->as.if_.else_or_null };
            for (int a = 0; a < 2; a++) {
                const Expr *y = arms[a];
                if (!y) return "it is not a value this call can take";
                if (y->type.kind == TY_NEVER || y->kind == EX_RETURN ||
                    y->kind == EX_PANIC || y->kind == EX_PANIC_WITH)
                    continue;
                const char *why = ov_place_owner_refusal(y, depth + 1);
                if (why) return why;
            }
            return NULL;
        }
        default:
            return ov_own_arg_refusal(x, x->span);
    }
}


/* P7 S3: why `a` is not a closure a struct place's closure field can own,
 * or NULL (a local is moved, a `defn` parameter consumed, as for a closure
 * place's `set!`). */
static const char *ov_closure_owner_refusal(Expr *a) {
    const Expr *pv = ov_peel_fn_arg(a);
    if (pv && pv->kind == EX_VAR && pv->as.var.binding && !pv->as.var.binding->is_global) {
        Binding *vb = pv->as.var.binding;
        if (vb->is_borrow) return "it is a borrowed view, owned elsewhere";
        if (vb->is_param && vb->owned_lambda_param)
            return "it is a parameter of a lambda, which its caller still owns";
        if (vb->owned_is_read) return "it is a borrowed read of a container's element";
        if (vb->is_param) OV_CONSUMED(vb);
        OV_MOVED(vb);
        binding_mark_moved(vb, a->span);
        for (Binding *r = vb->owned_alias_of; r && !r->is_global; r = r->owned_alias_of) {
            if (r->is_param && !r->owned_lambda_param) OV_CONSUMED(r);
            OV_MOVED(r);
            binding_mark_moved(r, a->span);
        }
        elab_owned_box_takes_env(a);
        return NULL;
    }
    return ov_place_owner_refusal(a, 0);
}

static void ov_place_refuse(const Expr *at, const char *gname, const char *why) {
    experiment_warn_if_used("owned-containers");
    diag_emit_with_code(DIAG_ERROR, at->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                        "'%s' is a `^mut` global that owns the closure it holds -- "
                        "`set!` drops the value it overwrites -- so its value must be "
                        "an owner, but %s; move a value you own here (create it "
                        "here, or use the local once), or share it with rc<T>",
                        gname, why);
}

void elab_owned_note_global_def(Elab *e, Binding *b, const Expr *init,
                                bool had_forward_refs) {
    (void)e;
    if (!g_opt_owned_containers || !b) return;
    /* R2 for a global's initial value: it may not keep a borrow (a read out
     * of a container, another place's closure). */
    g_ov_cur_fn = NULL;
    if (init) (void)ov_r2(init, OVP_KEEP);
    if (init) ov_container_places_r2(e, init, false);
    if (!ov_place_candidate(b)) {
        /* P7: a global that holds a container. */
        if (ov_container_place_def(b, init, had_forward_refs))
            g_ov_any_container_place = true;
        return;
    }
    experiment_warn_if_used("owned-containers");
    if (init) {
        const char *why = ov_place_owner_refusal(init, 0);
        if (why) {
            ov_place_refuse(init, ov_fn_name(b), why);
            return;
        }
    }
    if (g_ov_n_places >= OV_MAX_PLACES) return;   /* no row: it leaks, as before */
    g_ov_places[++g_ov_n_places] = b;
    b->owned_place_id = (uint16_t)g_ov_n_places;
    /* A use elaborated before this def did not know the global is a place:
     * any call through it went uncounted. */
    if (had_forward_refs) b->owned_place_uncounted = true;
}

/* `(G args...)` through a place: the call, counted (see above).  NULL when
 * `call` is not one, or must stay as written. */
Form *elab_owned_place_rewrite_call(Elab *e, Form *call) {
    if (!g_opt_owned_containers || g_interpret_mode || !call || call->tag != F_LIST ||
        call->as.list.len == 0 || call == g_ov_place_skip)
        return NULL;
    const Form *head = call->as.list.items[0];
    if (!head || head->tag != F_SYM)
        return g_ov_any_container_place && head ? ov_container_place_rewrite_call(e, call)
                                                : NULL;
    Binding *b = scope_lookup(e->scope, head->as.sym);
    if (!b || !b->owned_place_id || b->owned_place_kind)
        return g_ov_any_container_place ? ov_container_place_rewrite_call(e, call) : NULL;
    if (call == g_ov_place_tail_form) {
        /* `^tailcall (G x)`: the leave would come after the call, so it
         * cannot be counted; the place keeps what it replaces. */
        b->owned_place_uncounted = true;
        return NULL;
    }
    Arena *a = e->arena;
    Span sp = call->span;
    Form *enter_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-enter")),
                         form_int(a, sp, ov_place_wire_id(b)) };
    Form *leave_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-leave")),
                         form_int(a, sp, ov_place_wire_id(b)) };
    Form *rsym = form_sym(a, sp, intern_cstr(e->st, "__ov_place_r"));
    Form *binds_i[2] = { rsym, call };
    Form *let_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                       form_vec(a, sp, binds_i, 2),
                       form_list(a, sp, leave_i, 2),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_r")) };
    Form *do_i[3] = { form_sym(a, sp, intern_cstr(e->st, "do")),
                      form_list(a, sp, enter_i, 2),
                      form_list(a, sp, let_i, 4) };
    return form_list(a, sp, do_i, 3);
}

/* The skip mark for the wrapped call: set while the rewrite is elaborated. */
const Form *elab_owned_place_skip_set(const Form *f) {
    const Form *prev = g_ov_place_skip;
    g_ov_place_skip = f;
    return prev;
}

/* `(set! G v)` on a place: store, then hand the old value to the place. */
Form *elab_owned_place_rewrite_set(Elab *e, const Form *call, const Binding *b) {
    if (!g_opt_owned_containers || g_interpret_mode || !b || !b->owned_place_id ||
        call->as.list.len != 3)
        return NULL;
    const Form *v = call->as.list.items[2];
    if (v && v->tag == F_SYM && ov_sym_is(v->as.sym, "__ov_place_new")) return NULL;
    if (b->owned_place_kind == OV_STRUCT_PLACE) return ov_struct_place_rewrite_set(e, call, b);
    if (b->owned_place_kind == OV_SUM_PLACE) return ov_sum_place_rewrite_set(e, call, b);
    if (b->owned_place_kind == OV_OPTC_PLACE || b->owned_place_kind == OV_CSUM_PLACE)
        return ov_optc_place_rewrite_set(e, call, b);
    if (b->owned_place_kind == OV_DSUM_PLACE) return ov_dsum_place_rewrite_set(e, call, b);
    if (b->owned_place_kind) return ov_container_place_rewrite_set(e, call, b);
    Arena *a = e->arena;
    Span sp = call->span;
    Form *gsym = form_sym(a, sp, b->name);
    Form *binds_i[4] = { form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")),
                         (Form *)v,
                         form_sym(a, sp, intern_cstr(e->st, "__ov_place_old")),
                         gsym };
    Form *set_i[3] = { call->as.list.items[0], form_sym(a, sp, b->name),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")) };
    Form *rep_i[4] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-replace")),
                       form_int(a, sp, ov_place_wire_id(b)),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_old")),
                       form_int(a, sp, 1) };
    Form *let_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                       form_vec(a, sp, binds_i, 4),
                       form_list(a, sp, set_i, 3),
                       form_list(a, sp, rep_i, 4) };
    return form_list(a, sp, let_i, 4);
}

/* R1 for a value stored into a place: a `set!` that is not rewritten (the
 * interpreter), or the value the rewrite binds to `__ov_place_new`.  A local
 * or a `defn` parameter is moved through the alias chain the inner `set!`
 * walks (a parameter is then consumed, P4); anything else is checked here. */
bool elab_owned_check_place_value(const Binding *g, const Expr *value) {
    if (!g_opt_owned_containers || !g || !value) return true;
    if (g->owned_place_kind) return ov_container_place_value_ok(g, value);
    const Expr *pv = ov_peel_fn_arg(value);
    if (pv && pv->kind == EX_VAR && pv->as.var.binding && !pv->as.var.binding->is_global) {
        const Binding *vb = pv->as.var.binding;
        /* The rewrite's own local was checked where it was bound. */
        bool internal = ov_sym_is(vb->name, "__ov_place_new");
        if (!internal && vb->is_param && (vb->owned_lambda_param || vb->is_borrow)) {
            ov_place_refuse(value, g->name ? g->name->name : "?",
                            vb->is_borrow ? "it is a borrowed view, owned elsewhere"
                                          : "it is a parameter of a lambda, which "
                                            "its caller still owns");
            return false;
        }
        if (!internal && vb->owned_is_read) {
            ov_place_refuse(value, g->name ? g->name->name : "?",
                            "it is a borrowed read of a container's element");
            return false;
        }
        if (vb->is_param) {
            /* P4: a defn parameter stored into a place is consumed. */
            OV_CONSUMED((Binding *)vb);
        }
        OV_MOVED((Binding *)vb);
        binding_mark_moved((Binding *)vb, value->span);
        ov_note_move((Binding *)vb, ov_peel(value));
        for (Binding *r = vb->owned_alias_of; r && !r->is_global; r = r->owned_alias_of) {
            if (r->is_param && !r->owned_lambda_param) OV_CONSUMED(r);
            OV_MOVED(r);
            binding_mark_moved(r, value->span);
            ov_note_move(r, ov_peel(value));
        }
        return true;
    }
    const char *why = ov_place_owner_refusal(value, 0);
    if (!why) return true;
    ov_place_refuse(value, g->name ? g->name->name : "?", why);
    return false;
}

/* ------------------------------------------------------------------------- *
 * P7: a `^mut` global that holds a container is a place
 * ------------------------------------------------------------------------- *
 *
 * `(def ^mut cache (map-new))` owns its container: a `set!` frees the one it
 * replaces.  The first step covers a `Vec`, `MutableMap`, `Map` or `Set`
 * whose elements own nothing (scalars, `cstr`, plain by-value structs; a
 * map's or set's keys scalars), initialised fresh.  Elements that own
 * something -- closures -- and a struct holding a container keep TUR-E0722
 * until their reads are counted too.
 *
 * The free is deferred while a use that holds the old container runs
 * Turmeric code (which may reassign the global): a call that lends it to a
 * Turmeric function, and a stdlib macro's `let` that binds it before its
 * later arguments run (`vec-set!` binds the Vec, then its value).  Both are
 * counted with the place's enter and leave.  A `set!` then frees the old
 * container now, or parks a thunk that frees it until the count is zero:
 *
 *   (set! g v)  =>  (let [__ov_place_new v
 *                         __ov_place_old g]
 *                     (set! g __ov_place_new)
 *                     (let [__ov_place_s (tur-owned-place-state ID)]
 *                       (when (= __ov_place_s 1) (FREE __ov_place_old))
 *                       (when (= __ov_place_s 2)
 *                         (tur-owned-place-park ID (fn [] (FREE __ov_place_old) 0)))))
 *
 * State 0 is "keep" -- the whole-program decision (cps_place_finalize)
 * turned the place's drops off -- and the old container leaks, as before.
 *
 * R1: what a `set!` stores is an owner -- a fresh container, or a local,
 * which is moved.  R2: the global is only lent.  Any other use -- returned,
 * stored, bound by a `let` of the program's own, handed to a callee that
 * keeps or frees it -- is refused once the global is also reassigned,
 * whichever of the two the compiler meets second (TUR-E0720).  A global
 * that is never reassigned is not restricted, and its uses are not counted
 * (cps_place_finalize names id 0 for them). */

static OvKind ov_container_place_kind(const Binding *b) {
    if (!b || !b->is_global || !b->is_mut || b->is_atomic || b->is_dynvar ||
        b->deferred_init)
        return OC_NONE;
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    OvKind k = ov_container_kind(&b->type, &val, &key);
    if (k == OC_NONE) return OC_NONE;
    /* Closure elements are freed with it (their reads are counted, below):
     * a Vec's and a MutableMap's directly, a persistent Map's when the last
     * version holding one goes (hamt.c counts them under the flag). */
    bool closures = false;
    OvKind k2 = OC_NONE;
    if (!ov_drop_eligible(&b->type, &k2, &closures)) return OC_NONE;
    return k;
}

/* Does container place `b` own closure elements (freed with it)? */
static bool ov_place_closures(const Binding *b) {
    if (!b || !b->owned_place_kind || b->owned_place_kind == OV_STRUCT_PLACE ||
        b->owned_place_kind == OV_SUM_PLACE || b->owned_place_kind == OV_CSUM_PLACE ||
        b->owned_place_kind == OV_DSUM_PLACE)
        return false;
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    if (b->owned_place_kind == OV_OPTC_PLACE) {
        Type in;
        if (!ov_optc_inner(&b->type, &in)) return false;
        (void)ov_container_kind(&in, &val, &key);
        return ov_owning_type(&val);
    }
    (void)ov_container_kind(&b->type, &val, &key);
    return ov_owning_type(&val);
}

/* Is `t` a Vec, MutableMap or Map of closures (freed with it)? */
static bool ov_type_elem_closures(const Type *t) {
    if (!t) return false;
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    OvKind k = ov_container_kind(t, &val, &key);
    return (k == OC_VEC || k == OC_MUTMAP || k == OC_MAP) && ov_owning_type(&val);
}

/* P7 S3: does field `fi` of struct `def` hold a Vec or MutableMap of
 * closures (freed with it)? */
static bool ov_field_closures(const AdtDef *def, uint32_t fi) {
    if (!def || fi >= def->ctors[0]->n_fields || !def->ctors[0]->fields[fi].full_type)
        return false;
    return ov_type_elem_closures(def->ctors[0]->fields[fi].full_type);
}

/* Called from elab_owned_note_global_def: make `b` a container place when
 * it is one.  True when it is (or was already) a place of either kind. */
/* P7 S1: a `^mut` global of a by-value struct whose fields are plain values
 * or containers whose elements own nothing, at least one of them a
 * container.  (A container of closures in a struct, a closure field, or a
 * nested struct that owns something stays TUR-E0722 for now.) */
static const AdtDef *ov_struct_place_def(const Binding *b) {
    if (!b || !b->is_global || !b->is_mut || b->is_atomic || b->is_dynvar ||
        b->deferred_init)
        return NULL;
    return ov_struct_place_type(&b->type);
}

/* P7 S4: a nested part of a struct place -- a by-value struct field whose
 * fields are plain values, containers it may free (closures in them too),
 * and nested parts again, at least one container among them.  A closure
 * field is not one: such a struct is stored boxed
 * (closure-struct-field-boxed-reads-as-int).
 * Its containers are the place's too, each read by its path,
 * `(. (. g inner) items)`. */
/* The fields of a nested part `def`: plain values, containers it may free
 * (closures in them too: their reads are counted and their discards go to
 * the place by its path, as a field's are), closures (a boxed part's, below),
 * and nested parts again.  *owns: one of them owns something. */
static bool ov_part_fields(const AdtDef *def, int depth, bool *owns) {
    const CtorDef *c = def->ctors[0];
    *owns = false;
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        if (ov_field_part(def, fi, depth + 1)) { *owns = true; continue; }
        /* P7: a sum whose constructors hold containers, the place's. */
        if (ov_struct_field_csum(def, fi, NULL)) { *owns = true; continue; }
        const Type *ft = c->fields[fi].full_type;
        if (!ft) {
            /* A field erased to its carrier whose arms reach a container
             * the place cannot free: not a plain value (it leaked). */
            if (c->fields[fi].erased_adt && ov_def_reaches_container(c->fields[fi].erased_adt))
                return false;
            if (ov_scalar_kind(c->fields[fi].kind) && !c->fields[fi].drop_inner_def) continue;
            return false;
        }
        OvKind k;
        bool cl = false;
        if (ov_drop_eligible(ft, &k, &cl) || ov_struct_closure_field(def, fi) ||
            ov_struct_field_optc(def, fi)) {
            *owns = true;
            continue;
        }
        /* P7: an optional struct, its payload box the place's
         * (ov_struct_sums, at the part's path). */
        if (!c->fields[fi].drop_inner_def && ov_glued_sum_one_box(ft)) {
            *owns = true;
            continue;
        }
        if (!ov_owns_nothing(*ft, 0)) return false;
    }
    return true;
}

static const AdtDef *ov_nested_part(const Type *t, int depth) {
    if (!t || depth > 3) return NULL;
    const AdtDef *def = ov_byval_struct(t);
    bool owns = false;
    return def && ov_part_fields(def, depth, &owns) && owns ? def : NULL;
}

/* P7: field `fi` of `def` holds a nested struct stored boxed: one that needs
 * drop glue -- a closure field, say -- is kept behind the field's word, its
 * def in drop_inner_def (closure-struct-field-boxed-reads-as-int).  A read
 * of the field copies the struct out of the box; a constructor boxes the
 * struct it is handed afresh. */
static const AdtDef *ov_field_boxed(const AdtDef *def, uint32_t fi) {
    if (!def || fi >= def->ctors[0]->n_fields) return NULL;
    const CtorField *f = &def->ctors[0]->fields[fi];
    const AdtDef *d = f->drop_inner_def;
    if (!d || f->full_type || d == def || d->is_heap || d->is_opaque ||
        d->n_type_params != 0 || d->n_ctors != 1 || !d->ctors[0])
        return NULL;
    return d;
}

/* P7: the nested part field `fi` of `def` holds -- a struct stored inline
 * (ov_nested_part), or one stored boxed whose fields a part may have (its
 * box is the place's to free, its closures and containers too). */
static const AdtDef *ov_field_part(const AdtDef *def, uint32_t fi, int depth) {
    if (!def || depth > 3 || fi >= def->ctors[0]->n_fields) return NULL;
    const AdtDef *bd = ov_field_boxed(def, fi);
    if (bd) {
        bool owns = false;
        return ov_part_fields(bd, depth, &owns) ? bd : NULL;
    }
    if (def->ctors[0]->fields[fi].drop_inner_def) return NULL;
    return ov_nested_part(def->ctors[0]->fields[fi].full_type, depth);
}

/* P7 S4: a container of a struct place, by its path of field indices
 * (outermost first): a container field of the struct (n == 1) or of a
 * nested part.  P7: a closure field too (`cl`), the struct's own or a boxed
 * part's -- each is claimed once by a new value, as a container is. */
#define OV_LEAF_DEPTH 4
#define OV_MAX_LEAVES 32
struct OvLeaf {
    uint8_t n; uint8_t idx[OV_LEAF_DEPTH]; const Type *type; bool cl;
    bool opt;   /* P7: an optional container, `(Option (Vec int))` */
    bool csum;  /* P7: a sum whose constructors hold containers (type NULL) */
    Type ct;    /*     its type, by value (a defdata field's is erased) */
};

/* `boxes`: collect the paths of the boxed parts instead. */
static void ov_leaves_rec(const AdtDef *def, OvLeaf *cur, OvLeaf *out, uint32_t *n, bool boxes) {
    const CtorDef *c = def->ctors[0];
    for (uint32_t fi = 0; fi < c->n_fields && *n < OV_MAX_LEAVES; fi++) {
        if (cur->n >= OV_LEAF_DEPTH || fi > 255) continue;
        const AdtDef *nd = ov_field_part(def, fi, 1);
        if (nd) {
            cur->idx[cur->n++] = (uint8_t)fi;
            if (boxes && ov_field_boxed(def, fi)) {
                OvLeaf l = *cur;
                l.type = NULL;
                l.cl = false;
                l.opt = false;
                l.csum = false;
                out[(*n)++] = l;
            }
            ov_leaves_rec(nd, cur, out, n, boxes);
            cur->n--;
            continue;
        }
        /* P7: a sum whose constructors hold containers. */
        Type cst;
        if (!boxes && ov_struct_field_csum(def, fi, &cst)) {
            OvLeaf l = *cur;
            l.idx[l.n++] = (uint8_t)fi;
            l.type = NULL;
            l.cl = false;
            l.opt = false;
            l.csum = true;
            l.ct = cst;
            out[(*n)++] = l;
            continue;
        }
        const Type *ft = c->fields[fi].full_type;
        if (!ft || boxes) continue;
        OvKind k;
        bool cl = ov_struct_closure_field(def, fi);
        bool opt = !cl && ov_struct_field_optc(def, fi);
        if (cl || opt || ov_struct_field_container(def, fi, &k)) {
            OvLeaf l = *cur;
            l.idx[l.n++] = (uint8_t)fi;
            l.type = ft;
            l.cl = cl;
            l.opt = opt;
            l.csum = false;
            out[(*n)++] = l;
        }
    }
}

static uint32_t ov_struct_leaves(const AdtDef *def, OvLeaf *out) {
    OvLeaf cur;
    memset(&cur, 0, sizeof cur);
    uint32_t n = 0;
    if (def) ov_leaves_rec(def, &cur, out, &n, false);
    return n;
}

/* P5: does the by-value struct `t` hold a container in a nested inline
 * part (a leaf of depth 2 or more), `(defstruct Outer [tag : int inner :
 * State])` of a State with a Vec? */
static bool ov_struct_has_nested_container(const Type *t) {
    return ov_def_has_nested_container(ov_byval_struct(t));
}
static bool ov_def_has_nested_container(const AdtDef *def) {
    if (!def) return false;
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t n = ov_struct_leaves(def, ls);
    for (uint32_t i = 0; i < n; i++)
        if (ls[i].n >= 2 && !ls[i].cl && !ls[i].opt && !ls[i].csum) return true;
    return false;
}

static int ov_leaf_code(const AdtDef *def, const uint8_t *path, uint32_t n) {
    if (!def || n < 2) return -1;
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t nl = ov_struct_leaves(def, ls);
    for (uint32_t li = 0; li < nl; li++)
        if (ls[li].n == n && !ls[li].cl && !ls[li].opt && !ls[li].csum &&
            memcmp(ls[li].idx, path, n) == 0)
            return OV_SLOT_LEAF + (int)li;
    return -1;
}
static bool ov_slot_path(const AdtDef *def, int code, uint8_t *path, uint32_t *n) {
    if (!def || code < OV_SLOT_LEAF) return false;
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t nl = ov_struct_leaves(def, ls), li = (uint32_t)(code - OV_SLOT_LEAF);
    if (li >= nl || ls[li].n < 2 || ls[li].cl || ls[li].opt || ls[li].csum) return false;
    /* (an inline part all the way down) */
    const AdtDef *d = def;
    for (uint32_t k = 0; k + 1 < ls[li].n; k++) {
        if (ov_field_boxed(d, ls[li].idx[k])) return false;
        d = ov_field_part(d, ls[li].idx[k], 1);
        if (!d) return false;
    }
    memcpy(path, ls[li].idx, ls[li].n);
    *n = ls[li].n;
    return true;
}

static bool ov_nested_leaves_lent(const Binding *v, const AdtDef *def, const Expr *const *ex,
                                  uint32_t nex, const Expr *const *later, uint32_t nl,
                                  const Expr *body) {
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t n = ov_struct_leaves(def, ls);
    for (uint32_t li = 0; li < n; li++) {
        const OvLeaf *l = &ls[li];
        if (l->n < 2 || l->cl || l->opt || l->csum) continue;
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.sv = v;
        w.sfield = UINT32_MAX;
        memcpy(w.spath, l->idx, l->n);
        w.spath_n = l->n;
        for (uint32_t q = 0; q < nex && w.n_exempt < OV_MAX_ALIAS; q++)
            w.exempt[w.n_exempt++] = ex[q];
        bool freed = false;
        if (!ov_scope_walk(&w, later, nl, body, false, &freed) || freed) return false;
    }
    return true;
}

/* P5: `(. (. o inner) items)` -- the container at path `p` of the struct
 * local `v`, as a form (a fresh one per use). */
typedef struct { const Binding *v; const AdtDef *def; const OvLeaf *p; } OvPathUd;
static Form *ov_path_cform(Elab *e, const void *ud, Span span) {
    const OvPathUd *u = (const OvPathUd *)ud;
    Arena *a = e->arena;
    Form *f = form_sym(a, span, u->v->name);
    const AdtDef *d = u->def;
    for (uint32_t k = 0; d && k < u->p->n; k++) {
        uint32_t fi = u->p->idx[k];
        Form *items[3] = { form_sym(a, span, intern_cstr(e->st, ".")), f,
                           form_sym(a, span, intern_cstr(e->st, d->ctors[0]->fields[fi].name)) };
        f = form_list(a, span, items, 3);
        if (k + 1 < u->p->n) d = ov_field_part(d, fi, 1);
    }
    return f;
}

/* P5: the drops of the containers of a struct local's NESTED parts --
 * `(let [o (Outer k (State k (vec-of 1 2)))] ...)` frees the Vec at `(. (.
 * o inner) items)` -- when the constructor tree hands each one a fresh
 * container and every use of `o` in the scope lends it (the path walk P7
 * S4 runs for a parameter).  An inline part only: a boxed part's glue is
 * its own.  `c`/`hoist` are the outer constructor and the effect unit's
 * operand hoist around it (ov_unhoist_ctor). */
static Expr *ov_path_drop_call(Elab *e, Binding *v, const AdtDef *def, const OvLeaf *l,
                               OvKind kind, Span span);
static uint32_t ov_struct_nested_drops(Elab *e, Binding *v, const Expr *c, const Expr *hoist,
                                       const Expr *const *later, uint32_t nl,
                                       Expr **bodyp, Expr **out, uint32_t room,
                                       Span span, bool whole, bool *handed) {
    const AdtDef *def = ov_byval_struct(&v->type);
    if (!def || !c) return 0;
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t nls = ov_struct_leaves(def, ls), n = 0;
    for (uint32_t li = 0; li < nls && n < room; li++) {
        const OvLeaf *l = &ls[li];
        if (l->n < 2 || l->cl || l->opt || l->csum) continue;
        /* Down the constructor tree to the container's argument -- or, for
         * a value that made every inline part fresh (ov_struct_deep_fresh),
         * down the parts alone. */
        const AdtDef *d = def;
        const Expr *cc = c, *hh = hoist, *arg = NULL;
        bool ok = true;
        for (uint32_t k = 0; whole && k + 1 < l->n && ok; k++) {
            if (ov_field_boxed(d, l->idx[k])) ok = false;
            else d = ov_field_part(d, l->idx[k], 1);
            if (!d) ok = false;
        }
        for (uint32_t k = 0; !whole && k < l->n && ok; k++) {
            uint32_t fi = l->idx[k];
            if (!cc || cc->kind != EX_CALL || !d || cc->as.call_.ctor != d->ctors[0] ||
                cc->as.call_.n_args != d->ctors[0]->n_fields || fi >= cc->as.call_.n_args) {
                ok = false;
                break;
            }
            arg = ov_unhoist_arg(hh, cc->as.call_.args[fi]);
            if (k + 1 == l->n) break;
            if (ov_field_boxed(d, fi)) { ok = false; break; }
            d = ov_field_part(d, fi, 1);
            cc = ov_unhoist_ctor(arg, &hh);
        }
        OvKind kind;
        if (!ok || !d || !ov_struct_field_container(d, l->idx[l->n - 1], &kind) ||
            (!whole && (!arg || !ov_fresh(arg, 0))))
            continue;
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.sv = v;
        w.sfield = UINT32_MAX;
        memcpy(w.spath, l->idx, l->n);
        w.spath_n = l->n;
        bool freed = false;
        OvTentSet tent;
        tent.n = 0;
        g_ov_tent = &tent;
        bool wok = ov_scope_walk(&w, later, nl, *bodyp, false, &freed);
        g_ov_tent = NULL;
        if (!wok && ov_sv_cond_handoff(e, v, def, UINT32_MAX, l, kind, later, nl, bodyp, span))
            *handed = true;
        if (!wok || freed) continue;
        Expr *call = ov_path_drop_call(e, v, def, l, kind, span);
        if (!call) continue;
        out[n] = ov_drop_defer(e, call, span);
        ov_tent_register(e, out[n], &tent);
        n++;
    }
    return n;
}

/* P5: the drop of the container at leaf `l` of the struct local `v`, `(.
 * (. o inner) items)`, its elements with it, as a field's
 * (ov_field_drop_call); NULL when it does not elaborate. */
static Expr *ov_path_drop_call(Elab *e, Binding *v, const AdtDef *def, const OvLeaf *l,
                               OvKind kind, Span span) {
    Binding *named = ov_drop_name_target(e, v);
    if (!named) return NULL;
    bool was_moved = named->is_moved;
    Span moved_at = named->moved_at;
    named->is_moved = false;
    OvPathUd ud = { v, def, l };
    bool lcl = false;
    OvKind lk;
    if (l->type) (void)ov_drop_eligible(l->type, &lk, &lcl);
    Form *f = ov_drop_form(e, ov_path_cform, &ud, kind, lcl,
                           l->type ? ov_elem_desc(l->type) : 0,
                           l->type ? ov_mm_boxed_vals(l->type) : false, span);
    bool saved = g_ov_building_drop;
    g_ov_building_drop = true;
    Expr *call = elab_form(e, f);
    g_ov_building_drop = saved;
    named->is_moved = was_moved;
    named->moved_at = moved_at;
    if (call && named != v) {
        OvRetarget r = { named, v };
        ov_retarget_visit(call, &r);
    }
    return call;
}

/* P5: the conditional hand-off of a struct local's container, as
 * ov_cond_handoff's of a container local.  The `let`'s value hands the
 * container at field `fi` of `v` (`l` NULL), or at the nested leaf `l`, on
 * some of its leaves and not on others -- `(if c (.ys (.inn o)) (.tag o))`.
 * No scope-exit drop serves both, so each leaf that does not hand it on
 * drops it after its own value, and the leaves that do give it to the
 * value's owner (ov_let_leaves_yield_fresh takes such a leaf for fresh).
 * The walk is the plain drop's with the handing leaves exempt: anything
 * else that keeps the container refuses. */
typedef struct {
    OvWalk     *w;
    const Expr *hand[OV_MAX_ALIAS];
    uint32_t    n_hand;
    Expr      **keep[16];
    uint32_t    n_keep;
    bool        bad;
    /* (the `let`'s later bindings that name the container: a leaf naming
     * one hands it on, `(let [o (mk) u (.xs o)] (if c u ...))`) */
    const Binding *const *al;
    uint32_t       n_al;
} OvSvHand;
static void ov_sv_hand_leaves(OvSvHand *h, Expr **slot, int d) {
    Expr *x = *slot;
    if (!x || d > 8) { h->bad = true; return; }
    /* A leaf that leaves keeps what it had (a leak, as before). */
    if (x->type.kind == TY_NEVER || x->kind == EX_RETURN || x->kind == EX_PANIC ||
        x->kind == EX_PANIC_WITH)
        return;
    if (x->kind == EX_DO) {
        uint32_t n = x->as.do_.n ? ov_do_value_items(x) : 0;
        if (n == 0) { h->bad = true; return; }
        ov_sv_hand_leaves(h, &x->as.do_.items[n - 1], d + 1);
        return;
    }
    if (x->kind == EX_IF) {
        if (!x->as.if_.else_or_null) { h->bad = true; return; }
        ov_sv_hand_leaves(h, &x->as.if_.then_, d + 1);
        ov_sv_hand_leaves(h, &x->as.if_.else_or_null, d + 1);
        return;
    }
    if (x->kind == EX_MATCH) {
        if (x->as.match_.non_exhaustive || x->as.match_.n_arms == 0) { h->bad = true; return; }
        for (uint32_t a = 0; a < x->as.match_.n_arms; a++)
            ov_sv_hand_leaves(h, &x->as.match_.arms[a].body, d + 1);
        return;
    }
    const Expr *pi = ov_peel_identity(x);
    bool al = false;
    for (uint32_t i = 0; pi && pi->kind == EX_VAR && i < h->n_al && !al; i++)
        al = pi->as.var.binding == h->al[i];
    if (al || ov_is_v_var(h->w, x) || (pi && pi != x && ov_is_v_var(h->w, pi))) {
        if (h->n_hand == OV_MAX_ALIAS) { h->bad = true; return; }
        h->hand[h->n_hand++] = x;
        return;
    }
    if (h->n_keep == 16) { h->bad = true; return; }
    h->keep[h->n_keep++] = slot;
}

/* ...and the early `return`s under the scope (outside the lambdas it
 * writes): one whose value is the container (under other locals' drops)
 * hands it on, `(when d (return (.tag o)))`; any other leaves without it and
 * drops it as it goes, `(do DROP X)` as for ov_ret_drops.  `bad` as there. */
typedef struct {
    OvWalk        *w;
    const Expr    *hand[8];
    uint32_t       n_hand;
    Expr          *drop[16];
    uint32_t       n_drop;
    bool           bad;
    /* (the `let`'s later bindings that name the container, `t (.tag o)`) */
    const Binding *al[8];
    uint32_t       n_al;
} OvSvRets;
/* The later bindings of the scope (g_ov_later_lb) that only name the
 * container `w` walks -- its read, through typed identities. */
static void ov_sv_rets_aliases(OvSvRets *r, const LetBinding *lb, uint32_t n) {
    for (uint32_t i = 0; lb && i < n && r->n_al < 8; i++) {
        const Binding *b = lb[i].binding;
        const Expr *in = ov_peel_identity(lb[i].init);
        if (b && !b->is_mut && !b->is_mut_cell && in && ov_is_v_var(r->w, in))
            r->al[r->n_al++] = b;
    }
}
static bool ov_sv_rets_visit(const Expr *c, void *ud) {
    OvSvRets *r = (OvSvRets *)ud;
    if (r->bad) return true;
    switch (c->kind) {
        case EX_FN: case EX_FN_DEF: case EX_CLOSURE:
            return false;
        case EX_SHIFT: case EX_SHIFT0: case EX_CALLCC: case EX_CLONEABLE_SHIFT:
        case EX_RETRY: case EX_CHECK:
            r->bad = true;
            return true;
        case EX_RETURN: {
            if (!c->as.return_.value) { r->bad = true; return true; }
            bool own = false;
            const Expr *in = ov_ret_drop_inner(ov_peel(c->as.return_.value), NULL, &own);
            in = ov_peel_identity(in);
            bool al = false;
            for (uint32_t i = 0; in && in->kind == EX_VAR && i < r->n_al && !al; i++)
                al = in->as.var.binding == r->al[i];
            if (in && (al || ov_is_v_var(r->w, in))) {
                if (r->n_hand == 8) { r->bad = true; return true; }
                r->hand[r->n_hand++] = in;
                return false;
            }
            if (r->n_drop == 16) { r->bad = true; return true; }
            r->drop[r->n_drop++] = (Expr *)c;
            break;
        }
        default:
            break;
    }
    return cps_visit_children(c, ov_sv_rets_visit, ud);
}

/* The `return`s of the `let` walked by `w` (its later inits, `later`, by
 * name `lb`, and `body`) that hand the container `w` walks on -- through
 * drop layers, identities and the later bindings that name it -- exempted
 * from the walk: each leaves with it, as the body's value does.  Nothing is
 * exempted when a `return` the walk cannot see through is there. */
static void ov_sv_exempt_hand_rets(OvWalk *w, const LetBinding *lb, const Expr *const *later,
                                   uint32_t nl, const Expr *body) {
    OvSvRets rr;
    memset(&rr, 0, sizeof rr);
    rr.w = w;
    ov_sv_rets_aliases(&rr, lb, nl);
    for (uint32_t i = 0; i < nl && !rr.bad; i++) ov_sv_rets_visit(later[i], &rr);
    if (!rr.bad) ov_sv_rets_visit(body, &rr);
    if (rr.bad || w->n_exempt + rr.n_hand > OV_MAX_ALIAS) return;
    for (uint32_t i = 0; i < rr.n_hand; i++) w->exempt[w->n_exempt++] = rr.hand[i];
}

static bool ov_sv_cond_handoff(Elab *e, Binding *v, const AdtDef *def, uint32_t fi,
                               const OvLeaf *l, OvKind kind, const Expr *const *later,
                               uint32_t nl, Expr **bodyp, Span span) {
    if (!bodyp || !*bodyp || v->is_mut || v->is_mut_cell || ov_has_backedge(*bodyp))
        return false;
    if (l && (l->n < 2 || l->n > 4)) return false;
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.sv = v;
    if (l) {
        w.sfield = UINT32_MAX;
        memcpy(w.spath, l->idx, l->n);
        w.spath_n = (uint8_t)l->n;
    } else {
        w.sfield = fi;
    }
    OvSvRets rr;
    memset(&rr, 0, sizeof rr);
    rr.w = &w;
    if (g_ov_later_lb && g_ov_later_n == nl && (nl == 0 || g_ov_later_lb[0].init == later[0]))
        ov_sv_rets_aliases(&rr, g_ov_later_lb, nl);
    OvSvHand h;
    memset(&h, 0, sizeof h);
    h.w = &w;
    h.al = rr.al;
    h.n_al = rr.n_al;
    ov_sv_hand_leaves(&h, bodyp, 0);
    for (uint32_t i = 0; i < nl && !rr.bad; i++) ov_sv_rets_visit(later[i], &rr);
    if (!rr.bad) ov_sv_rets_visit(*bodyp, &rr);
    if (h.bad || rr.bad || h.n_hand + rr.n_hand == 0 || h.n_keep + rr.n_drop == 0 ||
        h.n_keep + rr.n_drop > 16 || h.n_hand + rr.n_hand > OV_MAX_ALIAS)
        return false;
    for (uint32_t i = 0; i < h.n_hand; i++) w.exempt[w.n_exempt++] = h.hand[i];
    for (uint32_t i = 0; i < rr.n_hand; i++) w.exempt[w.n_exempt++] = rr.hand[i];
    OvTentSet tent;
    tent.n = 0;
    g_ov_tent = &tent;
    bool freed = false;
    bool ok = ov_scope_walk(&w, later, nl, *bodyp, /*body_value_free=*/false, &freed);
    g_ov_tent = NULL;
    if (!ok || freed || w.n_sets || w.n_rets) return false;
    const uint32_t n_calls = h.n_keep + rr.n_drop;
    Expr *calls[16];
    for (uint32_t k = 0; k < n_calls; k++) {
        if (l) {
            calls[k] = ov_path_drop_call(e, v, def, l, kind, span);
        } else {
            Binding *named = ov_drop_name_target(e, v);
            if (!named) return false;
            bool was_moved = named->is_moved;
            Span moved_at = named->moved_at;
            named->is_moved = false;
            calls[k] = ov_field_drop_call(e, v, def, fi, kind, span);
            named->is_moved = was_moved;
            named->moved_at = moved_at;
            if (calls[k] && named != v) {
                OvRetarget r = { named, v };
                ov_retarget_visit(calls[k], &r);
            }
        }
        if (!calls[k]) return false;
    }
    experiment_warn_if_used("owned-containers");
    /* The field's discards free what they replace, as when the scope drops
     * it (ov_field_elem_patch). */
    if (!l) ov_field_elem_patch(e, v, def, fi, later, nl, *bodyp);
    for (uint32_t k = 0; k < h.n_keep; k++) {
        Expr *dd = ov_drop_defer(e, calls[k], span);
        ov_tent_register(e, dd, &tent);
        Expr *leaf = *h.keep[k];
        Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
        items[0] = leaf;
        items[1] = dd;
        Expr *dw = expr_new(e->arena, EX_DO, leaf->type, leaf->span);
        dw->as.do_.items = items;
        dw->as.do_.n = 2;
        *h.keep[k] = dw;
    }
    /* (a `return` that leaves without it: X first, then the drop) */
    for (uint32_t k = 0; k < rr.n_drop; k++) {
        Expr *dd = ov_drop_defer(e, calls[h.n_keep + k], span);
        ov_tent_register(e, dd, &tent);
        Expr *ret = rr.drop[k];
        Expr *val = ret->as.return_.value;
        Expr **items = (Expr **)arena_alloc(e->arena, 2 * sizeof(Expr *));
        items[0] = dd;
        items[1] = val;
        Expr *dw = expr_new(e->arena, EX_DO, val->type, val->span);
        dw->as.do_.items = items;
        dw->as.do_.n = 2;
        ret->as.return_.value = dw;
    }
    return true;
}

/* P5: the deferred drops of every container of the nested inline parts of
 * the struct `v` names -- a value that made each one fresh
 * (ov_struct_deep_fresh) and nothing else names -- into `out`. */
static uint32_t ov_struct_all_nested_drops(Elab *e, Binding *v, const AdtDef *def, Expr **out,
                                           uint32_t room, Span span) {
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t nls = ov_struct_leaves(def, ls), n = 0;
    for (uint32_t li = 0; li < nls && n < room; li++) {
        const OvLeaf *l = &ls[li];
        uint8_t path[4];
        uint32_t pn = 0;
        if (l->n < 2 || l->cl || l->opt || l->csum ||
            !ov_slot_path(def, OV_SLOT_LEAF + (int)li, path, &pn))
            continue;
        const AdtDef *d = def;
        for (uint32_t k = 0; d && k + 1 < l->n; k++) d = ov_field_part(d, l->idx[k], 1);
        OvKind kind;
        if (!d || !ov_struct_field_container(d, l->idx[l->n - 1], &kind)) continue;
        Expr *call = ov_path_drop_call(e, v, def, l, kind, span);
        if (call) out[n++] = ov_drop_defer(e, call, span);
    }
    return n;
}

static const AdtDef *ov_path_holder(const AdtDef *def, const OvLeaf *p);
/* P5: ov_leftover_drops for a struct nesting a part of containers: each
 * container leaf of `v` -- its nested parts' only when `v` owns them
 * (owned_xfer_deep) -- freed at scope exit unless it is one of `b`'s, at any
 * leaf (a word compare against every container leaf of `b`). */
static uint32_t ov_leftover_leaf_drops(Elab *e, Binding *v, Binding *b, const AdtDef *def,
                                       Expr **out, uint32_t room, Span sp, bool deferred) {
    Arena *a = e->arena;
    OvLeaf ls[OV_MAX_LEAVES];
    OvKind kinds[OV_MAX_LEAVES];
    bool use[OV_MAX_LEAVES];
    uint32_t nls = ov_struct_leaves(def, ls), nuse = 0;
    for (uint32_t li = 0; li < nls; li++) {
        const OvLeaf *l = &ls[li];
        use[li] = false;
        if (l->n == 0 || l->cl || l->opt || l->csum) continue;
        uint8_t path[4];
        uint32_t pn = 0;
        if (l->n >= 2 && !ov_slot_path(def, OV_SLOT_LEAF + (int)li, path, &pn)) continue;
        const AdtDef *hd = ov_path_holder(def, l);
        if (!hd || !ov_struct_field_container(hd, l->idx[l->n - 1], &kinds[li])) continue;
        use[li] = true;
        nuse++;
    }
    if (nuse == 0) return 0;
    Binding *to = binding_new(e, intern_cstr(e->st, "__ov_xfer_old"), v->type, false, false, sp);
    Binding *tn = binding_new(e, intern_cstr(e->st, "__ov_xfer_new"), b->type, false, false, sp);
    Scope tmp;
    scope_init(&tmp, e->scope);
    scope_add(&tmp, to);
    scope_add(&tmp, tn);
    Scope *saved = e->scope;
    e->scope = &tmp;
    uint32_t n = 0;
    for (uint32_t li = 0; li < nls && n < room; li++) {
        if (!use[li] || (ls[li].n >= 2 && !v->owned_xfer_deep)) continue;
        Form **cmps = (Form **)arena_alloc(a, (nuse + 1) * sizeof(Form *));
        uint32_t nc = 0;
        cmps[nc++] = form_sym(a, sp, intern_cstr(e->st, "or"));
        OvPathUd uo = { to, def, &ls[li] };
        for (uint32_t lj = 0; lj < nls; lj++) {
            if (!use[lj]) continue;
            OvPathUd un = { tn, def, &ls[lj] };
            Form *same_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-same?")),
                                ov_path_cform(e, &uo, sp), ov_path_cform(e, &un, sp) };
            cmps[nc++] = form_list(a, sp, same_i, 3);
        }
        Form *shared = nc == 2 ? cmps[1] : form_list(a, sp, cmps, nc);
        Form *not_i[2] = { form_sym(a, sp, intern_cstr(e->st, "not")), shared };
        const Type *ft = ls[li].type;
        bool cl = false;
        OvKind k3;
        if (ft) (void)ov_drop_eligible(ft, &k3, &cl);
        Form *when_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                            form_list(a, sp, not_i, 2),
                            ov_drop_form(e, ov_path_cform, &uo, kinds[li], cl,
                                         ft ? ov_elem_desc(ft) : 0,
                                         ft ? ov_mm_boxed_vals(ft) : false, sp) };
        bool sb = g_ov_building_drop;
        g_ov_building_drop = true;
        Expr *x = elab_form(e, form_list(a, sp, when_i, 3));
        g_ov_building_drop = sb;
        if (!x) continue;
        OvRetarget r1 = { to, v };
        ov_retarget_visit(x, &r1);
        OvRetarget r2 = { tn, b };
        ov_retarget_visit(x, &r2);
        out[n++] = deferred ? ov_drop_defer(e, x, sp) : x;
    }
    e->scope = saved;
    scope_free(&tmp);
    return n;
}

/* P7: the boxed parts of struct `def`, by path, outermost first. */
static uint32_t ov_struct_boxes(const AdtDef *def, OvLeaf *out) {
    OvLeaf cur;
    memset(&cur, 0, sizeof cur);
    uint32_t n = 0;
    if (def) ov_leaves_rec(def, &cur, out, &n, true);
    return n;
}

/* P7: the rc handle fields of struct `def`, as one-step paths.  Each holds
 * a count the struct owns, which a `set!` releases
 * (ov_struct_place_rewrite_set).  Only its own: a nested struct holding one
 * keeps the global from being a place (ov_struct_place_type), since a copy
 * of a nested struct copies its handles without a count. */
static uint32_t ov_struct_rcs(const AdtDef *def, OvLeaf *out) {
    uint32_t n = 0;
    if (!def) return 0;
    const CtorDef *c = def->ctors[0];
    for (uint32_t fi = 0; fi < c->n_fields && fi < 256 && n < OV_MAX_LEAVES; fi++) {
        if (c->fields[fi].kind != TY_RC) continue;
        memset(&out[n], 0, sizeof out[n]);
        out[n].n = 1;
        out[n].idx[0] = (uint8_t)fi;
        out[n].type = c->fields[fi].full_type;
        n++;
    }
    return n;
}

/* P7: the glued sum fields of struct `def` -- `(Option Pos)`, one payload
 * box per constructor at most -- by path, its own and its nested parts'.
 * Each holds its payload box, which a `set!` frees when the new value holds
 * it in none of them (ov_struct_place_rewrite_set).  (A copy of a nested
 * part would copy the box word, so a part is read through, never out whole
 * -- as for its containers.) */
static void ov_sums_rec(const AdtDef *def, OvLeaf *cur, OvLeaf *out, uint32_t *n) {
    const CtorDef *c = def->ctors[0];
    for (uint32_t fi = 0; fi < c->n_fields && fi < 256 && *n < OV_MAX_LEAVES; fi++) {
        if (cur->n >= OV_LEAF_DEPTH) continue;
        const AdtDef *nd = ov_field_part(def, fi, 1);
        if (nd) {
            cur->idx[cur->n++] = (uint8_t)fi;
            ov_sums_rec(nd, cur, out, n);
            cur->n--;
            continue;
        }
        const Type *ft = c->fields[fi].full_type;
        if (!ft || c->fields[fi].drop_inner_def || !ov_glued_sum_one_box(ft)) continue;
        OvLeaf l = *cur;
        l.idx[l.n++] = (uint8_t)fi;
        l.type = ft;
        l.cl = false;
        out[(*n)++] = l;
    }
}

static uint32_t ov_struct_sums(const AdtDef *def, OvLeaf *out) {
    OvLeaf cur;
    memset(&cur, 0, sizeof cur);
    uint32_t n = 0;
    if (def) ov_sums_rec(def, &cur, out, &n);
    return n;
}

/* The def that holds the last field of path `p` into `def` (each step but
 * the last a nested part), or NULL. */
static const AdtDef *ov_path_holder(const AdtDef *def, const OvLeaf *p) {
    for (uint32_t i = 0; def && i + 1 < p->n; i++)
        def = ov_field_part(def, p->idx[i], 1);
    return (def && p->n && p->idx[p->n - 1] < def->ctors[0]->n_fields) ? def : NULL;
}

/* The leaves' paths, for code above OvLeaf's definition. */
static uint32_t ov_struct_leaf_paths(const AdtDef *def, uint8_t (*paths)[4], uint8_t *lens) {
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t n = ov_struct_leaves(def, ls);
    for (uint32_t i = 0; i < n; i++) {
        memcpy(paths[i], ls[i].idx, 4);
        lens[i] = ls[i].n;
    }
    return n;
}

/* P7: what a `^thread-local` struct place that drops frees when its thread
 * exits, item `i` of it (false past the last): *kind 0 a container or an
 * optional container (*desc, the container's descriptor), 1 a closure, 2 an
 * rc handle, 3 a glued sum, `(Option Pos)` (*type: its payload box), 4 a
 * boxed part (*boxdef: its glue frees its closures, the boxes in it and the
 * box), 5 a sum whose constructors hold containers (*type, valid until the
 * next call: owned_csum_exit_desc frees its containers, a node after).
 * Its path by field names, outermost first (names / *n), thru[k] the part
 * step k's field points to when that part is boxed.  *n 0: nothing to
 * free here (a closure or a box inside a box, which the outer box's glue
 * frees).  Containers and sums come first, boxes last, so what is in a box
 * is freed before the box. */
bool owned_place_exit_leaf(const Binding *b, uint32_t i, uint8_t *kind, const char **names,
                           const AdtDef **thru, uint32_t *n, int64_t *desc,
                           const Type **type, const AdtDef **boxdef) {
    *kind = 0;
    *n = 0;
    *desc = 0;
    *type = NULL;
    *boxdef = NULL;
    if (!ov_place_exit_drops(b) || b->owned_place_kind != OV_STRUCT_PLACE) return false;
    const AdtDef *def = ov_byval_struct(&b->type);
    if (!def) return false;
    OvLeaf ls[OV_MAX_LEAVES], ss[OV_MAX_LEAVES], rs[OV_MAX_LEAVES], bs[OV_MAX_LEAVES];
    uint32_t nl = ov_struct_leaves(def, ls), ns = ov_struct_sums(def, ss);
    uint32_t nr = ov_struct_rcs(def, rs), nb = ov_struct_boxes(def, bs);
    const OvLeaf *l;
    uint8_t k;
    static Type csum_t;
    if (i < nl) {
        l = &ls[i];
        k = l->cl ? 1 : l->csum ? 5 : 0;
    } else if (i - nl < ns) {
        l = &ss[i - nl];
        k = 3;
    } else if (i - nl - ns < nr) {
        l = &rs[i - nl - ns];
        k = 2;
    } else if (i - nl - ns - nr < nb) {
        l = &bs[i - nl - ns - nr];
        k = 4;
    } else {
        return false;
    }
    *kind = k;
    const AdtDef *d = def;
    bool in_box = false;
    const AdtDef *last_box = NULL;
    for (uint32_t s2 = 0; s2 < l->n; s2++) {
        if (!d || l->idx[s2] >= d->ctors[0]->n_fields || !d->ctors[0]->fields[l->idx[s2]].name)
            return true;
        names[s2] = d->ctors[0]->fields[l->idx[s2]].name;
        thru[s2] = NULL;
        const AdtDef *bd = ov_field_boxed(d, l->idx[s2]);
        if (s2 + 1 < l->n) {
            if (bd) {
                thru[s2] = bd;
                in_box = true;
            }
            d = ov_field_part(d, l->idx[s2], 1);
        } else {
            last_box = bd;
        }
    }
    if ((k == 1 || k == 4) && in_box) return true;
    if (k == 4) {
        if (!last_box) return true;
        *boxdef = last_box;
    } else if (k == 0) {
        Type in;
        if (l->opt) {
            if (!l->type || !ov_optc_inner(l->type, &in)) return true;
            *desc = ov_container_desc(&in, 0);
        } else {
            if (!l->type) return true;
            *desc = ov_container_desc(l->type, 0);
        }
        if (!*desc) return true;
    } else if (k == 3) {
        if (!l->type) return true;
        *type = l->type;
    } else if (k == 5) {
        csum_t = l->ct;
        *type = &csum_t;
    }
    *n = l->n;
    return true;
}

/* P7: an optional struct place, `(Option Pos)`, that drops frees the box
 * its last value holds when its thread exits: its type, or NULL. */
const Type *owned_place_exit_sum(const Binding *b) {
    if (!ov_place_exit_drops(b) || b->owned_place_kind != OV_SUM_PLACE) return NULL;
    return &b->type;
}

/* `(. (. ROOT f0) f1)`: the read of leaf `l` of `def` out of `root`. */
static Form *ov_leaf_form(Elab *e, const AdtDef *def, const OvLeaf *l, const Symbol *root,
                          Span sp) {
    Arena *a = e->arena;
    Form *f = form_sym(a, sp, (Symbol *)root);
    for (uint32_t i = 0; i < l->n && def; i++) {
        const char *fname = def->ctors[0]->fields[l->idx[i]].name;
        Form *it[3] = { form_sym(a, sp, intern_cstr(e->st, ".")), f,
                        form_sym(a, sp, intern_cstr(e->st, fname ? fname : "?")) };
        f = form_list(a, sp, it, 3);
        def = ov_field_part(def, l->idx[i], 1);   /* inline or boxed */
    }
    return f;
}

/* The struct type a struct place may have (above), or NULL. */
static const AdtDef *ov_struct_place_type(const Type *t) {
    const AdtDef *def = ov_byval_struct(t);
    if (!def) return NULL;
    const CtorDef *c = def->ctors[0];
    bool any = false;
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        /* P7 S4: a nested struct that holds containers or closures, stored
         * inline or boxed. */
        if (ov_field_part(def, fi, 1)) continue;
        /* P7: an rc handle, released by a `set!` (ov_struct_rcs).  It is
         * enough on its own to make the struct a place: without one, the
         * `set!` drops the count it holds. */
        if (c->fields[fi].kind == TY_RC) { any = true; continue; }
        const Type *ft = c->fields[fi].full_type;
        /* P7: an Option of a plain struct, its payload box freed by a `set!`
         * (ov_struct_sums) -- on its own too, as an rc handle is. */
        if (ft && !c->fields[fi].drop_inner_def && ov_glued_sum_one_box(ft)) {
            any = true;
            continue;
        }
        /* P7: an optional container, its container freed by a `set!`. */
        if (ov_struct_field_optc(def, fi)) {
            any = true;
            continue;
        }
        /* P7: a sum whose constructors hold containers, freed by a `set!`
         * (with its node, a defdata's). */
        if (ov_struct_field_csum(def, fi, NULL)) {
            any = true;
            continue;
        }
        if (!ft) {
            /* A field erased to its carrier (a sum, say) whose arms reach a
             * container: the `set!` would drop the word and leak it. */
            if (c->fields[fi].erased_adt && ov_def_reaches_container(c->fields[fi].erased_adt))
                return NULL;
            /* A scalar field carries its kind alone. */
            if (ov_scalar_kind(c->fields[fi].kind) && !c->fields[fi].drop_inner_def) continue;
            return NULL;
        }
        OvKind k;
        if (ov_struct_field_container(def, fi, &k)) {
            Type val, key;
            memset(&val, 0, sizeof val);
            memset(&key, 0, sizeof key);
            (void)ov_container_kind(ft, &val, &key);
            /* P7 S3: its closures are freed with it, as a container place's
             * are. */
            any = true;
            continue;
        }
        /* P7 S3: a closure field, freed when a `set!` lets go of it.  (A
         * struct of closures alone is not a place: its closures are the
         * fn-field glue's -- closure-stored-beyond-its-let-has-no-owner --
         * and a `^copy` one is copied freely; it keeps today's behaviour.) */
        if (ov_struct_closure_field(def, fi)) continue;
        if (!ov_owns_nothing(*ft, 0)) return NULL;
    }
    /* At least one container, rc handle or glued sum, here or (a
     * container) in a nested part: a struct of closures alone keeps today's
     * behaviour (above). */
    if (!any) {
        OvLeaf ls[OV_MAX_LEAVES];
        uint32_t n = ov_struct_leaves(def, ls);
        for (uint32_t li = 0; li < n && !any; li++) any = !ls[li].cl;
        if (!any) any = ov_struct_sums(def, ls) > 0;
    }
    return any ? def : NULL;
}

/* P7 S3: is field `fi` of struct place `g` a closure? */
static bool ov_struct_place_field_is_closure(const Binding *g, uint32_t fi) {
    return g && g->owned_place_kind == OV_STRUCT_PLACE &&
           ov_struct_closure_field(ov_byval_struct(&g->type), fi);
}

/* `(. g f)` of a closure field of struct place g -- or (P7) a boxed part's,
 * `(. (. g inner) f)`: g, else NULL. */
static const Binding *ov_struct_place_path(const Expr *x, OvLeaf *p);
static const Binding *ov_closure_field_read(const Expr *x) {
    x = ov_peel(x);
    if (!x || x->kind != EX_GET_FIELD) return NULL;
    OvLeaf p;
    const Binding *g = ov_struct_place_path(x, &p);
    if (!g) return NULL;
    const AdtDef *h = ov_path_holder(ov_byval_struct(&g->type), &p);
    return (h && ov_struct_closure_field(h, p.idx[p.n - 1])) ? g : NULL;
}

/* Is field `fi` of a struct place one of its containers? */
static bool ov_struct_place_field_is_container(const Binding *g, uint32_t fi) {
    const AdtDef *def = g ? ov_byval_struct(&g->type) : NULL;
    OvKind k;
    return def && ov_struct_field_container(def, fi, &k);
}

/* The constructor call `init` builds `def` over fresh containers.  The
 * interpreter's elaboration binds the arguments in a `let` first, so a
 * `let` whose body is the call is looked through: an argument that is one
 * of its locals counts when that local's init is fresh. */
static bool ov_rc_counted(const Expr *x, int d);
static bool ov_struct_ctor_fresh(const AdtDef *def, const Expr *init) {
    const Expr *c = ov_peel(init);
    const Expr *lt = NULL;
    if (c && c->kind == EX_LET) {
        lt = c;
        c = ov_peel(c->as.let_.body);
    }
    if (!c || c->kind != EX_CALL || !c->as.call_.ctor ||
        c->as.call_.n_args != def->ctors[0]->n_fields ||
        c->type.kind != TY_ADT || c->type.as.adt_.def != def)
        return false;
    for (uint32_t fi = 0; fi < c->as.call_.n_args; fi++) {
        OvKind k;
        bool cl = ov_struct_closure_field(def, fi);
        /* P7: an optional struct's payload box, and an rc handle's count,
         * must be its own too, or the first `set!` frees what another
         * holder still reads -- `(S (vec-new) q 0)`, q another global. */
        {
            const CtorField *f = &def->ctors[0]->fields[fi];
            bool sum = f->full_type && !f->drop_inner_def && ov_glued_sum_one_box(f->full_type);
            if (sum || f->kind == TY_RC) {
                const Expr *a = c->as.call_.args[fi];
                const Expr *pa = ov_peel(a);
                if (lt && pa && pa->kind == EX_VAR)
                    for (uint32_t j = 0; j < lt->as.let_.n; j++)
                        if (lt->as.let_.bindings[j].binding == pa->as.var.binding)
                            a = lt->as.let_.bindings[j].init;
                if (sum ? !ov_sum_fresh(a, 0) : !ov_rc_counted(a, 0)) return false;
                continue;
            }
        }
        /* P7: a sum whose constructors hold containers: one whose
         * containers are fresh. */
        if (ov_struct_field_csum(def, fi, NULL)) {
            const Expr *a = c->as.call_.args[fi];
            const Expr *pa = ov_peel(a);
            if (lt && pa && pa->kind == EX_VAR)
                for (uint32_t j = 0; j < lt->as.let_.n; j++)
                    if (lt->as.let_.bindings[j].binding == pa->as.var.binding)
                        a = lt->as.let_.bindings[j].init;
            if (!ov_csum_fresh(a, 0)) return false;
            continue;
        }
        /* P7: an optional container: `None`, or `(Some C)` of a fresh
         * container. */
        if (ov_struct_field_optc(def, fi)) {
            const Expr *a = c->as.call_.args[fi];
            const Expr *pa = ov_peel(a);
            if (lt && pa && pa->kind == EX_VAR)
                for (uint32_t j = 0; j < lt->as.let_.n; j++)
                    if (lt->as.let_.bindings[j].binding == pa->as.var.binding)
                        a = lt->as.let_.bindings[j].init;
            if (!ov_optc_fresh(a, 0)) return false;
            continue;
        }
        /* P7 S4: a nested part is its own constructor over fresh containers
         * (and closures, a boxed part's). */
        const AdtDef *nd = ov_field_part(def, fi, 1);
        if (nd) {
            const Expr *a = ov_peel(c->as.call_.args[fi]);
            if (lt && a && a->kind == EX_VAR)
                for (uint32_t j = 0; j < lt->as.let_.n; j++)
                    if (lt->as.let_.bindings[j].binding == a->as.var.binding)
                        a = lt->as.let_.bindings[j].init;
            if (!ov_struct_ctor_fresh(nd, a)) return false;
            continue;
        }
        if (!cl && !ov_struct_field_container(def, fi, &k)) continue;
        const Expr *a = cl ? ov_peel_fn_arg(c->as.call_.args[fi]) : ov_peel(c->as.call_.args[fi]);
        if (lt && a && a->kind == EX_VAR) {
            const Expr *li = NULL;
            for (uint32_t j = 0; j < lt->as.let_.n; j++)
                if (lt->as.let_.bindings[j].binding == a->as.var.binding)
                    li = lt->as.let_.bindings[j].init;
            if (li && (cl ? ov_fresh_fn(li, 0) : ov_fresh(li, 0))) continue;
        }
        if (!(cl ? ov_fresh_fn(a, 0) : ov_fresh(a, 0))) return false;
    }
    return true;
}

/* P7: does the rebuild inference (ov_rb_ctor_fields) answer for every
 * leaf a place of `def` frees -- containers, closures, optional containers,
 * sums of containers, nested parts of them?  An rc handle's count and an
 * optional struct's box it does not check. */
static bool ov_struct_rb_covered(const AdtDef *def, int depth) {
    if (!def || depth > 4) return false;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++) {
        const CtorField *f = &def->ctors[0]->fields[fi];
        OvKind k;
        if (ov_struct_closure_field(def, fi) || ov_struct_field_optc(def, fi) ||
            ov_struct_field_csum(def, fi, NULL) || ov_struct_field_container(def, fi, &k))
            continue;
        const AdtDef *nd = ov_field_part(def, fi, 1);
        if (nd) {
            if (!ov_struct_rb_covered(nd, depth + 1)) return false;
            continue;
        }
        if (f->kind == TY_RC || f->drop_inner_def ||
            (f->full_type && ov_glued_sum_one_box(f->full_type)))
            return false;
    }
    return true;
}

/* P7: a struct place's initial value made by a function that builds it over
 * fresh containers -- `(def ^mut world (world-new))` -- or a builder chain
 * from one (ov_struct_whole_fresh), as a `set!` may give it. */
static bool ov_struct_init_rebuilt(const AdtDef *sd, const Expr *init) {
    const Expr *c = ov_peel(init);
    if (!c || c->kind != EX_CALL || c->as.call_.ctor || c->as.call_.fn_expr ||
        !call_dispatch_is_static(c) || c->type.kind != TY_ADT || c->type.as.adt_.def != sd)
        return false;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global || !fb->owned_rebuilds || !ov_struct_rb_covered(sd, 0))
        return false;
    return fb->owned_rebuild_param == 0 || ov_struct_whole_fresh(c, sd, 0);
}

static bool ov_container_place_def(Binding *b, const Expr *init, bool had_forward_refs) {
    OvKind k = ov_container_place_kind(b);
    if (k == OC_NONE) {
        /* P7: a glued sum, `(Option Pos)`, given a payload box of its own. */
        if (!ov_struct_place_def(b) && b->is_global && b->is_mut && !b->is_atomic &&
            !b->is_dynvar && !b->deferred_init && ov_sum_place_type(&b->type)) {
            if (!init || !ov_sum_fresh(init, 0)) return false;
            if (g_ov_n_places >= OV_MAX_PLACES) return false;
            g_ov_places[++g_ov_n_places] = b;
            b->owned_place_id = (uint16_t)g_ov_n_places;
            b->owned_place_kind = OV_SUM_PLACE;
            if (had_forward_refs) b->owned_place_uncounted = true;
            return true;
        }
        /* P7: an optional container, `(Option (Vec int))`. */
        Type oin;
        if (!ov_struct_place_def(b) && b->is_global && b->is_mut && !b->is_atomic &&
            !b->is_dynvar && !b->deferred_init && ov_optc_inner(&b->type, &oin)) {
            if (!init || !ov_optc_fresh(init, 0)) return false;
            if (g_ov_n_places >= OV_MAX_PLACES) return false;
            g_ov_places[++g_ov_n_places] = b;
            b->owned_place_id = (uint16_t)g_ov_n_places;
            b->owned_place_kind = OV_OPTC_PLACE;
            if (had_forward_refs) b->owned_place_uncounted = true;
            return true;
        }
        /* P7: a carrier sum whose constructors hold containers.  A
         * `^thread-local` one's thread exit frees its last value by the
         * containers' descriptors (owned_csum_exit_desc). */
        if (!ov_struct_place_def(b) && b->is_global && b->is_mut && !b->is_atomic &&
            !b->is_dynvar && !b->deferred_init && ov_csum_def(&b->type) &&
            (!b->is_thread_local || ov_csum_exit_ok(&b->type))) {
            if (!init || !ov_csum_fresh(init, 0)) return false;
            if (g_ov_n_places >= OV_MAX_PLACES) return false;
            g_ov_places[++g_ov_n_places] = b;
            b->owned_place_id = (uint16_t)g_ov_n_places;
            b->owned_place_kind = OV_CSUM_PLACE;
            if (had_forward_refs) b->owned_place_uncounted = true;
            return true;
        }
        /* P7: a carrier sum that holds itself, or another sum of
         * containers: freed by a walk of its nodes (tur-owned-sum-walk). */
        if (!ov_struct_place_def(b) && b->is_global && b->is_mut && !b->is_atomic &&
            !b->is_dynvar && !b->deferred_init && ov_dsum_def(&b->type)) {
            if (!init || !ov_dsum_fresh(init)) return false;
            if (g_ov_n_places >= OV_MAX_PLACES) return false;
            g_ov_places[++g_ov_n_places] = b;
            b->owned_place_id = (uint16_t)g_ov_n_places;
            b->owned_place_kind = OV_DSUM_PLACE;
            if (had_forward_refs) b->owned_place_uncounted = true;
            return true;
        }
        const AdtDef *sd = ov_struct_place_def(b);
        if (!sd || !init ||
            (!ov_struct_ctor_fresh(sd, init) && !ov_struct_init_rebuilt(sd, init)))
            return false;
        /* P7: a `^thread-local` one's thread exit frees its sum leaves by
         * the containers' descriptors; one it could not is no place
         * (TUR-E0722 says so). */
        if (b->is_thread_local && !ov_struct_csum_exit_ok(sd)) return false;
        if (g_ov_n_places >= OV_MAX_PLACES) return false;
        g_ov_places[++g_ov_n_places] = b;
        b->owned_place_id = (uint16_t)g_ov_n_places;
        b->owned_place_kind = OV_STRUCT_PLACE;
        if (had_forward_refs) b->owned_place_uncounted = true;
        return true;
    }
    if (!init || !ov_fresh(init, 0)) return false;
    if (g_ov_n_places >= OV_MAX_PLACES) return false;   /* no row: E0722 stays */
    g_ov_places[++g_ov_n_places] = b;
    b->owned_place_id = (uint16_t)g_ov_n_places;
    b->owned_place_kind = (uint8_t)k;
    if (had_forward_refs) b->owned_place_uncounted = true;
    return true;
}

static const char *ov_kind_noun(OvKind k) {
    if ((int)k == OV_STRUCT_PLACE)
        return "struct (the containers, optional containers, closures, sums of either, rc "
               "handles and optional structs in it)";
    if ((int)k == OV_SUM_PLACE) return "optional struct (the payload box it holds)";
    if ((int)k == OV_OPTC_PLACE) return "optional container (the container it holds)";
    if ((int)k == OV_CSUM_PLACE)
        return "sum (the containers and closures its constructor holds)";
    if ((int)k == OV_DSUM_PLACE)
        return "recursive sum (its nodes and the containers they hold)";
    switch (k) {
        case OC_VEC:    return "Vec";
        case OC_MUTMAP: return "MutableMap";
        case OC_MAP:    return "Map";
        case OC_SET:    return "Set";
        default:        return "container";
    }
}

/* R2's two orders: a use that does not lend the global, and a `set!` of it.
 * Whichever is met second is refused -- each such use at its own place, so
 * one compile names them all. */

static void ov_place_keep_error(const Binding *g, Span at, const char *what) {
    experiment_warn_if_used("owned-containers");
    diag_emit_with_code(DIAG_ERROR, at, TUR_E0720_ELEMENT_BORROW_KEPT,
                        "'%s' is a `^mut` global that owns its %s, and the program "
                        "frees it while it runs (a `set!` frees the one it replaces, "
                        "a `vec-set!` the element it overwrites), so it can only be "
                        "lent here (to the container operations, or to a function "
                        "that does not keep it); this use %s (owned-containers-plan P7)",
                        g->name ? g->name->name : "?",
                        ov_kind_noun((OvKind)g->owned_place_kind), what);
    diag_emit(DIAG_NOTE, g->owned_place_set_at,
              g->owned_place_set_is_discard
                  ? "this frees one of its elements (the global's container owns them)"
                  : "the `set!` is here");
}

static void ov_place_note_keep(Binding *g, Span at, const char *what) {
    if (!g || !g->owned_place_kind) return;
    if (g->owned_place_has_set) { ov_place_keep_error(g, at, what); return; }
    uint32_t id = g->owned_place_id;
    if (id > OV_MAX_PLACES) return;
    g->owned_place_has_keep = true;
    if (g_ov_n_keeps[id] < OV_MAX_KEEPS) {
        g_ov_keep_at[id][g_ov_n_keeps[id]] = at;
        g_ov_keep_what[id][g_ov_n_keeps[id]] = what;
        g_ov_n_keeps[id]++;
    }
}

/* A `set!` of a container place, or a discard that frees one of its
 * closures (`discard`): from here on the place frees what it held while the
 * program runs, so its uses count and R2 holds. */
static void ov_place_note_free(Binding *g, Span at, bool discard) {
    if (!g_opt_owned_containers || !g || !g->owned_place_kind) return;
    experiment_warn_if_used("owned-containers");
    if (!g->owned_place_has_set) {
        g->owned_place_has_set = true;
        g->owned_place_set_at = at;
        g->owned_place_set_is_discard = discard;
    }
    uint32_t id = g->owned_place_id;
    if (g->owned_place_has_keep && id <= OV_MAX_PLACES) {
        for (uint32_t i = 0; i < g_ov_n_keeps[id]; i++)
            ov_place_keep_error(g, g_ov_keep_at[id][i], g_ov_keep_what[id][i]);
        g_ov_n_keeps[id] = 0;
        g->owned_place_has_keep = false;
    }
}

void elab_owned_note_container_set(Binding *g, Span at) {
    ov_place_note_free(g, at, false);
}

/* R1 for the value a container place's `set!` stores. */
/* R1 for a struct place: the constructor written at the `set!`, each
 * container field fresh, a local (moved) or one of the global's own
 * container fields -- the free keeps those (a pointer comparison). */
/* P7 S2: `(f ... (& g) ...)` where f rebuilds the struct from that
 * parameter (or from fresh containers alone) and never reassigns g. */
static bool ov_struct_place_rebuild_ok(const Binding *g, const Expr *c) {
    const char *gn = g->name ? g->name->name : "?";
    const Binding *fb = c->as.call_.fn_binding;
    const char *fnm = ov_fn_name(fb) ? ov_fn_name(fb) : "?";
    const char *why = NULL;
    char whybuf[160];
    if (!fb || !fb->owned_rebuilds) {
        why = "it is not a call of a function that rebuilds it: one whose every result "
              "is the struct's constructor over fresh containers or the container "
              "fields of one parameter (a `&T` one, or the struct by value), each "
              "once, and that keeps that parameter's containers nowhere else";
    } else if (!fb->owned_sets_known ||
               (fb->owned_sets_places & ((uint64_t)1 << (g->owned_place_id & 63)))) {
        why = "the function may reassign the global itself (or run code the compiler "
              "cannot see, such as a call through a function value or a `perform`), "
              "which would free the containers it hands back";
    } else if (fb->owned_rebuild_param) {
        uint32_t k = fb->owned_rebuild_param - 1;
        const Expr *a = k < c->as.call_.n_args ? ov_peel(c->as.call_.args[k]) : NULL;
        /* `(& g)` to a `&T` source, or `g` itself to a by-value one. */
        bool byval = a && a->type.kind == TY_ADT;
        const Expr *in = (a && a->kind == EX_BORROW_IMMUT) ? ov_peel(a->as.borrow_immut_.expr)
                         : byval ? a : NULL;
        if (!in || in->kind != EX_VAR || in->as.var.binding != g) {
            snprintf(whybuf, sizeof whybuf,
                     "the parameter whose containers it hands back is given something "
                     "other than `%s%s%s`", byval ? "" : "(& ", gn, byval ? "" : ")");
            why = whybuf;
        }
    }
    if (!why) return true;
    experiment_warn_if_used("owned-containers");
    diag_emit_with_code(DIAG_ERROR, c->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                        "'%s' is a `^mut` global that owns the containers and closures in its "
                        "fields -- `set!` frees the ones the new value does not hold -- "
                        "so its new value must be built with its constructor here, or "
                        "by a function that rebuilds it from `(& %s)` (or from `%s` by "
                        "value); '%s' cannot be: %s (owned-containers-plan P7)",
                        gn, gn, gn, fnm, why);
    return false;
}

/* P7 S4: R1 over the constructor tree of a struct place's new value.  Each
 * container in it is fresh, a local (moved), or one of the global's own --
 * `(. g f)`, `(. (. g inner) items)` -- each once; a nested part is a
 * constructor of it (checked the same way), the global's own (all of its
 * containers, once), or a local (moved). */
typedef struct {
    const Binding *g;
    const AdtDef  *gdef;
    OvLeaf         leaves[OV_MAX_LEAVES];
    uint32_t       nl;
    uint64_t       own;            /* the global's own leaves claimed */
    const Binding *moved[16];
    uint32_t       n_moved;
    uint64_t       sum_own;        /* P7: the glued sum fields claimed */
    Span           at;             /* where a refusal points, when deeper */
    bool           has_at;
    char           whybuf[256];
} OvSv;

/* `x` reads the global at a path: `(. (. g f0) f1)`, into *p. */
static bool ov_own_path(const Binding *g, const Expr *x, OvLeaf *p) {
    uint8_t rev[OV_LEAF_DEPTH];
    uint32_t n = 0;
    x = ov_peel(x);
    while (x && x->kind == EX_GET_FIELD && n < OV_LEAF_DEPTH) {
        if (x->as.get_field_.field_idx > 255) return false;
        rev[n++] = (uint8_t)x->as.get_field_.field_idx;
        x = ov_peel(x->as.get_field_.struct_expr);
    }
    if (!x || x->kind != EX_VAR || x->as.var.binding != g || n == 0) return false;
    p->n = (uint8_t)n;
    for (uint32_t i = 0; i < n; i++) p->idx[i] = rev[n - 1 - i];
    return true;
}

/* Claim each of the global's leaves under the path `p`; false when one was
 * claimed already, or `p` holds none. */
static uint32_t ov_struct_sums(const AdtDef *def, OvLeaf *out);
static bool ov_sv_claim(OvSv *s, const OvLeaf *p) {
    bool any = false;
    for (uint32_t li = 0; li < s->nl; li++) {
        const OvLeaf *l = &s->leaves[li];
        if (l->n < p->n || memcmp(l->idx, p->idx, p->n) != 0) continue;
        if (s->own & ((uint64_t)1 << li)) return false;
        s->own |= (uint64_t)1 << li;
        any = true;
    }
    /* P7: and the optional structs under it, whose boxes it keeps. */
    OvLeaf sm[OV_MAX_LEAVES];
    uint32_t ns = ov_struct_sums(s->gdef, sm);
    for (uint32_t si = 0; si < ns && si < 64; si++) {
        if (sm[si].n < p->n || memcmp(sm[si].idx, p->idx, p->n) != 0) continue;
        if (s->sum_own & ((uint64_t)1 << si)) return false;
        s->sum_own |= (uint64_t)1 << si;
        any = true;
    }
    return any;
}

/* A local moved into the new value, once. */
static const char *ov_sv_move(OvSv *s, const Expr *pa, Span at) {
    Binding *vb = pa->as.var.binding;
    for (uint32_t q = 0; q < s->n_moved; q++)
        if (s->moved[q] == vb)
            return "one it can own, but it is a local that another field already holds";
    if (s->n_moved >= 16) return "one it can own, but it names too many locals";
    s->moved[s->n_moved++] = vb;
    OV_MOVED(vb);
    binding_mark_moved(vb, at);
    return NULL;
}

/* The argument `a` of a constructor, at a position of type `at`: why it is
 * not one the place can own, or NULL.  `lt` is the interpreter's `let` around
 * the constructor (its arguments bound first). */
/* P7: a closure the new value holds at a closure field (the struct's own, or
 * a boxed part's): one of the global's own, by its path, once; or one it can
 * own.  Why it is neither, or NULL. */
static const char *ov_sv_closure(OvSv *s, Expr *ca, const Expr *lt) {
    if (lt) {
        const Expr *pv = ov_peel_fn_arg(ca);
        for (uint32_t j = 0; pv && pv->kind == EX_VAR && j < lt->as.let_.n; j++)
            if (lt->as.let_.bindings[j].binding == pv->as.var.binding) {
                ca = lt->as.let_.bindings[j].init;
                break;
            }
    }
    OvLeaf p;
    if (ov_own_path(s->g, ov_peel_fn_arg(ca), &p)) {
        if (ov_sv_claim(s, &p)) return NULL;
        s->at = ca->span; s->has_at = true;
        return "one of the global's own closures, which another field already holds";
    }
    const char *why = ov_closure_owner_refusal(ca);
    if (why) { s->at = ca->span; s->has_at = true; }
    return why;
}

/* P7: does `x` carry a count of its own, for an rc handle field of a struct
 * place's new value?  A fresh handle, a clone (a constructor clones one read
 * out of a global, elab_clone_shared_rc), a call's result, or a local or a
 * parameter (each owns one, and a constructor moves it in). */
static bool ov_rc_counted(const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 8) return false;
    switch (x->kind) {
        case EX_RC_OF: case EX_RC_CLONE: case EX_RC_FROM_REF:
            return true;
        case EX_CALL:
            return !x->as.call_.ctor;
        case EX_VAR: {
            const Binding *vb = x->as.var.binding;
            return vb && !vb->is_global && !vb->is_borrow && !vb->shared_view;
        }
        case EX_IF:
            return x->as.if_.else_or_null && ov_rc_counted(x->as.if_.then_, d + 1) &&
                   ov_rc_counted(x->as.if_.else_or_null, d + 1);
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (!ov_rc_counted(x->as.match_.arms[i].body, d + 1)) return false;
            return x->as.match_.n_arms > 0;
        case EX_LET: case EX_LETREC:
            return ov_rc_counted(x->as.let_.body, d + 1);
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            return nv > 0 && ov_rc_counted(x->as.do_.items[nv - 1], d + 1);
        }
        default:
            return false;
    }
}

/* P7: the argument at an rc handle field of the new value: why it holds no
 * count of its own (the `set!` releases the old one whatever it holds), or
 * NULL. */
static const char *ov_sv_rc(OvSv *s, const Expr *a, const Expr *lt) {
    if (lt) {
        const Expr *pv = ov_peel(a);
        for (uint32_t j = 0; pv && pv->kind == EX_VAR && j < lt->as.let_.n; j++)
            if (lt->as.let_.bindings[j].binding == pv->as.var.binding) {
                a = lt->as.let_.bindings[j].init;
                break;
            }
    }
    if (ov_rc_counted(a, 0)) return NULL;
    s->at = a->span; s->has_at = true;
    return "an rc handle with a count of its own -- `(rc/of ...)`, `(rc/clone ...)`, a "
           "call's result, or a local (moved)";
}

/* P7: does `x` hold a payload box nothing else does, for a glued sum field
 * of a struct place's new value?  Its constructor (which boxes the payload
 * afresh), a call of a function that returns one, or a local bound to one
 * (the store keeps it from freeing the box). */
static bool ov_sum_fresh(const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 8) return false;
    switch (x->kind) {
        case EX_CALL: {
            /* Its constructor, which boxes the payload afresh, or a call of
             * a function that returns one built so (owned_returns_fresh_sum)
             * -- not any call: a getter of another global's field would hand
             * over a box that global still holds. */
            if (x->as.call_.ctor) return true;
            const Binding *fb = (!x->as.call_.fn_expr && call_dispatch_is_static(x))
                                    ? x->as.call_.fn_binding : NULL;
            return fb && fb->owned_returns_fresh_sum;
        }
        case EX_VAR: {
            const Binding *vb = x->as.var.binding;
            return vb && !vb->is_global && !vb->is_param && vb->owned_sum_fresh;
        }
        case EX_IF:
            return x->as.if_.else_or_null && ov_sum_fresh(x->as.if_.then_, d + 1) &&
                   ov_sum_fresh(x->as.if_.else_or_null, d + 1);
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (!ov_sum_fresh(x->as.match_.arms[i].body, d + 1)) return false;
            return x->as.match_.n_arms > 0;
        case EX_LET: case EX_LETREC:
            return ov_sum_fresh(x->as.let_.body, d + 1);
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            return nv > 0 && ov_sum_fresh(x->as.do_.items[nv - 1], d + 1);
        }
        default:
            return false;
    }
}

/* P7: the locals a glued sum field of a struct place's new value takes its
 * payload from -- ov_sum_fresh's EX_VAR answers, and the locals their own
 * inits were -- marked owned_sum_stored, so ov_sum_stored_walk holds each
 * to that one use: the place frees the payload on a later `set!`. */
static void ov_sum_mark_stored(const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 8) return;
    switch (x->kind) {
        case EX_VAR: {
            Binding *vb = (Binding *)x->as.var.binding;
            if (!vb || vb->is_global || vb->is_param || vb->owned_sum_stored) return;
            vb->owned_sum_stored = true;
            if (vb->owned_sum_init) ov_sum_mark_stored(vb->owned_sum_init, d + 1);
            return;
        }
        case EX_IF:
            ov_sum_mark_stored(x->as.if_.then_, d + 1);
            ov_sum_mark_stored(x->as.if_.else_or_null, d + 1);
            return;
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                ov_sum_mark_stored(x->as.match_.arms[i].body, d + 1);
            return;
        case EX_LET: case EX_LETREC:
            ov_sum_mark_stored(x->as.let_.body, d + 1);
            return;
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            if (nv > 0) ov_sum_mark_stored(x->as.do_.items[nv - 1], d + 1);
            return;
        }
        default:
            return;
    }
}

/* P7: the argument at glued sum field `fi` of the new value: why it is not
 * one the place can own, or NULL.  The global's own field (any of them,
 * once) keeps its box. */
static const char *ov_sv_sum(OvSv *s, const Expr *a, const Expr *lt) {
    const Expr *a0 = a;
    if (lt) {
        const Expr *pv = ov_peel(a);
        for (uint32_t j = 0; pv && pv->kind == EX_VAR && j < lt->as.let_.n; j++)
            if (lt->as.let_.bindings[j].binding == pv->as.var.binding) {
                a = lt->as.let_.bindings[j].init;
                break;
            }
    }
    OvLeaf p;
    if (ov_own_path(s->g, a, &p)) {
        OvLeaf sm[OV_MAX_LEAVES];
        uint32_t ns = ov_struct_sums(s->gdef, sm);
        for (uint32_t si = 0; si < ns && si < 64; si++) {
            if (sm[si].n != p.n || memcmp(sm[si].idx, p.idx, p.n) != 0) continue;
            if (s->sum_own & ((uint64_t)1 << si)) break;
            s->sum_own |= (uint64_t)1 << si;
            return NULL;
        }
        s->at = a->span; s->has_at = true;
        return "one it can own, but it is the global's own, which another field already holds";
    }
    if (ov_sum_fresh(a, 0)) {
        /* The let local the value was named by (`lt`), and every local the
         * payload came through, may be used only here. */
        const Expr *pv = ov_peel(a0);
        if (a0 != a && pv && pv->kind == EX_VAR && pv->as.var.binding &&
            !pv->as.var.binding->is_global && !pv->as.var.binding->is_param)
            ((Binding *)pv->as.var.binding)->owned_sum_stored = true;
        ov_sum_mark_stored(a, 0);
        return NULL;
    }
    s->at = a->span; s->has_at = true;
    return "one it can own: its constructor, `(Some (Pos 1 2))`, a call of a function "
           "that builds one, a local bound to one of those, or the global's own";
}

/* P7: the argument at an optional container field of the new value: the
 * global's own field at that path (once), or one ov_optc_value_kind takes
 * (a local moved once).  Why it is not, or NULL. */
static int ov_optc_value_kind(const Expr *value, const Expr **loc, const char **why);
static const char *ov_sv_optc(OvSv *s, const Expr *a, const Expr *lt) {
    if (lt) {
        const Expr *pv = ov_peel(a);
        for (uint32_t j = 0; pv && pv->kind == EX_VAR && j < lt->as.let_.n; j++)
            if (lt->as.let_.bindings[j].binding == pv->as.var.binding) {
                a = lt->as.let_.bindings[j].init;
                break;
            }
    }
    OvLeaf p;
    if (ov_own_path(s->g, a, &p)) {
        for (uint32_t li = 0; li < s->nl && li < 64; li++) {
            const OvLeaf *l = &s->leaves[li];
            if (!l->opt || l->n != p.n || memcmp(l->idx, p.idx, p.n) != 0) continue;
            if (s->own & ((uint64_t)1 << li)) break;
            s->own |= (uint64_t)1 << li;
            return NULL;
        }
        s->at = a->span; s->has_at = true;
        return "one it can own, but it is the global's own, which another field already "
               "holds";
    }
    const Expr *loc = NULL;
    const char *why = NULL;
    int k = ov_optc_value_kind(a, &loc, &why);
    if (k == 0) return NULL;
    if (k == 1) why = ov_sv_move(s, loc, loc->span);
    else {
        static char buf[256];
        snprintf(buf, sizeof buf,
                 "`None`, `(Some C)` of a fresh container or of a local (moved), a "
                 "local (moved), or the global's own, but %s", why);
        why = buf;
    }
    if (why) { s->at = a->span; s->has_at = true; }
    return why;
}

/* P7: the argument at a field of the new value holding a sum of containers:
 * the global's own sum at that path (once), or one ov_csum_value_kind takes
 * (its locals moved, each once).  Why it is not, or NULL. */
static int ov_csum_value_kind(const Expr *value, const Expr **locs, uint32_t *nl,
                              const char **why);
static const char *ov_sv_csum(OvSv *s, const Expr *a, const Expr *lt) {
    if (lt) {
        const Expr *pv = ov_peel(a);
        for (uint32_t j = 0; pv && pv->kind == EX_VAR && j < lt->as.let_.n; j++)
            if (lt->as.let_.bindings[j].binding == pv->as.var.binding) {
                a = lt->as.let_.bindings[j].init;
                break;
            }
    }
    OvLeaf p;
    if (ov_own_path(s->g, a, &p)) {
        for (uint32_t li = 0; li < s->nl && li < 64; li++) {
            const OvLeaf *l = &s->leaves[li];
            if (!l->csum || l->n != p.n || memcmp(l->idx, p.idx, p.n) != 0) continue;
            if (s->own & ((uint64_t)1 << li)) break;
            s->own |= (uint64_t)1 << li;
            return NULL;
        }
        s->at = a->span; s->has_at = true;
        return "one it can own, but it is the global's own, which another field already "
               "holds";
    }
    const Expr *locs[16];
    uint32_t nl = 0;
    const char *why = NULL;
    int k = ov_csum_value_kind(a, locs, &nl, &why);
    if (k == 0) return NULL;
    if (k == 1) {
        why = NULL;   /* (ov_csum_value_kind presets it) */
        for (uint32_t j = 0; j < nl && !why; j++) why = ov_sv_move(s, locs[j], locs[j]->span);
    } else {
        static char buf[256];
        snprintf(buf, sizeof buf,
                 "a constructor whose containers are fresh or locals (moved), a local "
                 "(moved), or the global's own, but %s", why);
        why = buf;
    }
    if (why) { s->at = a->span; s->has_at = true; }
    return why;
}

static const char *ov_sv_arg(OvSv *s, const Expr *a, const Type *at, const AdtDef *part,
                             const Expr *lt, int depth) {
    if (lt) {
        const Expr *pv = ov_peel(a);
        for (uint32_t j = 0; pv && pv->kind == EX_VAR && j < lt->as.let_.n; j++)
            if (lt->as.let_.bindings[j].binding == pv->as.var.binding) {
                a = lt->as.let_.bindings[j].init;
                break;
            }
    }
    const Expr *pa = ov_peel(a);
    bool local = pa && pa->kind == EX_VAR && pa->as.var.binding &&
                 !pa->as.var.binding->is_global && !pa->as.var.binding->is_param &&
                 !pa->as.var.binding->is_borrow;
    OvLeaf p;
    if (!part && at && ov_is_container(at)) {
        if (ov_fresh(a, 0)) return NULL;
        if (ov_own_path(s->g, a, &p)) {
            if (ov_sv_claim(s, &p)) return NULL;
            s->at = a->span; s->has_at = true;
            return "one it can own, but it is one of the global's own containers that "
                   "another field already holds";
        }
        if (local) {
            const char *why = ov_sv_move(s, pa, a->span);
            if (why) { s->at = a->span; s->has_at = true; }
            return why;
        }
        s->at = a->span; s->has_at = true;
        return "one it can own: a fresh container, a local (moved), or one of the "
               "global's own fields";
    }
    const AdtDef *nd = part;
    if (!nd || depth > 4) {
        s->at = a->span; s->has_at = true;
        return "one it can own";
    }
    /* A nested part: its constructor, the global's own, or a local. */
    const Expr *nlt = NULL;
    const Expr *cc = pa;
    if (cc && cc->kind == EX_LET) {
        nlt = cc;
        cc = ov_peel(cc->as.let_.body);
    }
    if (cc && cc->kind == EX_CALL && cc->as.call_.ctor &&
        cc->as.call_.n_args == nd->ctors[0]->n_fields && cc->type.kind == TY_ADT &&
        cc->type.as.adt_.def == nd) {
        for (uint32_t fi = 0; fi < cc->as.call_.n_args; fi++) {
            OvKind k;
            const Type *ft = nd->ctors[0]->fields[fi].full_type;
            /* P7: a boxed part's closure. */
            if (ov_struct_closure_field(nd, fi)) {
                const char *why = ov_sv_closure(s, cc->as.call_.args[fi], nlt);
                if (!why) continue;
                const char *cfn = nd->ctors[0]->fields[fi].name;
                snprintf(s->whybuf, sizeof s->whybuf,
                         "a struct whose field '%s' is a closure it can own, but %s",
                         cfn ? cfn : "?", why);
                return s->whybuf;
            }
            /* P7: an optional struct of the part. */
            if (ft && !nd->ctors[0]->fields[fi].drop_inner_def && ov_glued_sum_one_box(ft)) {
                const char *why = ov_sv_sum(s, cc->as.call_.args[fi], nlt);
                if (!why) continue;
                const char *sfn = nd->ctors[0]->fields[fi].name;
                snprintf(s->whybuf, sizeof s->whybuf,
                         "a struct whose optional struct field '%s' holds %s",
                         sfn ? sfn : "?", why);
                return s->whybuf;
            }
            /* P7: an optional container of the part. */
            if (ov_struct_field_optc(nd, fi)) {
                const char *why = ov_sv_optc(s, cc->as.call_.args[fi], nlt);
                if (!why) continue;
                const char *ofn = nd->ctors[0]->fields[fi].name;
                snprintf(s->whybuf, sizeof s->whybuf,
                         "a struct whose optional container field '%s' holds %s",
                         ofn ? ofn : "?", why);
                return s->whybuf;
            }
            /* P7: a sum of containers in the part. */
            if (ov_struct_field_csum(nd, fi, NULL)) {
                const char *why = ov_sv_csum(s, cc->as.call_.args[fi], nlt);
                if (!why) continue;
                const char *cfn2 = nd->ctors[0]->fields[fi].name;
                snprintf(s->whybuf, sizeof s->whybuf,
                         "a struct whose sum field '%s' holds %s", cfn2 ? cfn2 : "?", why);
                return s->whybuf;
            }
            const AdtDef *fp = ov_field_part(nd, fi, 1);
            if (!ov_struct_field_container(nd, fi, &k) && !fp) continue;
            const char *why = ov_sv_arg(s, cc->as.call_.args[fi], ft, fp, nlt, depth + 1);
            if (why) return why;
        }
        return NULL;
    }
    if (ov_own_path(s->g, a, &p)) {
        if (ov_sv_claim(s, &p)) return NULL;
        s->at = a->span; s->has_at = true;
        return "one it can own, but it is one of the global's own nested structs, "
               "whose contents another field already holds";
    }
    if (local) {
        const char *why = ov_sv_move(s, pa, a->span);
        if (why) { s->at = a->span; s->has_at = true; }
        return why;
    }
    s->at = a->span; s->has_at = true;
    return "one it can own: its constructor written here, a local (moved), or the "
           "global's own";
}

static bool ov_struct_place_value_ok(const Binding *g, const Expr *value) {
    const char *gn = g->name ? g->name->name : "?";
    const AdtDef *def = ov_byval_struct(&g->type);
    const Expr *c = ov_peel(value);
    if (c && c->kind == EX_VAR && c->as.var.binding &&
        ov_sym_is(c->as.var.binding->name, "__ov_place_new"))
        return true;
    /* A call the place's uses count (ov_wrap_counted). */
    if (ov_counted_wrapper(c)) c = ov_peel(c->as.do_.items[c->as.do_.n - 1]);
    if (def && c && c->kind == EX_CALL && !c->as.call_.ctor && !c->as.call_.fn_expr &&
        call_dispatch_is_static(c) && c->type.kind == TY_ADT && c->type.as.adt_.def == def)
        return ov_struct_place_rebuild_ok(g, c);
    /* The interpreter's shape: the arguments bound in a `let` around it --
     * inside one the program wrote, `(set! g (let [o ...] (S ... o)))`.
     * The innermost names the arguments; a local of an outer one answers
     * for itself (a fresh sum's flag, a container moved). */
    const Expr *lt = NULL;
    for (int ld = 0; c && c->kind == EX_LET && ld < 4; ld++) {
        lt = c;
        c = ov_peel(c->as.let_.body);
    }
    if (!def || !c || c->kind != EX_CALL || !c->as.call_.ctor ||
        c->as.call_.n_args != def->ctors[0]->n_fields) {
        experiment_warn_if_used("owned-containers");
        diag_emit_with_code(DIAG_ERROR, value->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                            "'%s' is a `^mut` global that owns the containers and closures in its "
                            "fields -- `set!` frees the ones the new value does not "
                            "hold -- so its new value must be built with its "
                            "constructor here, over containers it can own, or by a "
                            "function that rebuilds it from `(& %s)` "
                            "(owned-containers-plan P7)", gn, gn);
        return false;
    }
    /* Each container the new value holds is in one field only: the free
     * frees each field of the old value that the new one does not hold. */
    OvSv sv;
    memset(&sv, 0, sizeof sv);
    sv.g = g;
    sv.gdef = def;
    sv.nl = ov_struct_leaves(def, sv.leaves);
    for (uint32_t fi = 0; fi < c->as.call_.n_args; fi++) {
        OvKind k;
        const char *fname = def->ctors[0]->fields[fi].name ? def->ctors[0]->fields[fi].name : "?";
        /* P7 S3: a closure field -- one of the global's own (each once, at
         * any depth), or a closure it can own. */
        if (ov_struct_closure_field(def, fi)) {
            const char *why = ov_sv_closure(&sv, c->as.call_.args[fi], lt);
            if (!why) continue;
            experiment_warn_if_used("owned-containers");
            diag_emit_with_code(DIAG_ERROR, sv.has_at ? sv.at : c->as.call_.args[fi]->span,
                                TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                                "'%s' is a `^mut` global that owns the closures in its "
                                "fields -- `set!` frees the ones the new value does not "
                                "hold -- so field '%s' of its new value must be a closure "
                                "it can own, but %s (owned-containers-plan P7)",
                                gn, fname, why);
            return false;
        }
        /* P7: a glued sum field -- a payload box it can own. */
        {
            const Type *sft = def->ctors[0]->fields[fi].full_type;
            if (sft && !def->ctors[0]->fields[fi].drop_inner_def && ov_glued_sum_one_box(sft)) {
                const char *why = ov_sv_sum(&sv, c->as.call_.args[fi], lt);
                if (!why) continue;
                experiment_warn_if_used("owned-containers");
                diag_emit_with_code(DIAG_ERROR, sv.has_at ? sv.at : c->as.call_.args[fi]->span,
                                    TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                                    "'%s' is a `^mut` global whose `set!` frees the payload "
                                    "of its field '%s' when the new value does not hold it, "
                                    "so that field of its new value must be %s "
                                    "(owned-containers-plan P7)",
                                    gn, fname, why);
                return false;
            }
        }
        /* P7: an optional container field -- the global's own, or one it
         * can own. */
        if (ov_struct_field_optc(def, fi)) {
            const char *why = ov_sv_optc(&sv, c->as.call_.args[fi], lt);
            if (!why) continue;
            experiment_warn_if_used("owned-containers");
            diag_emit_with_code(DIAG_ERROR, sv.has_at ? sv.at : c->as.call_.args[fi]->span,
                                TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                                "'%s' is a `^mut` global whose `set!` frees the container "
                                "its field '%s' holds when the new value does not hold it, "
                                "so that field of its new value must be %s "
                                "(owned-containers-plan P7)",
                                gn, fname, why);
            return false;
        }
        /* P7: a field holding a sum of containers -- the global's own, or
         * one it can own. */
        if (ov_struct_field_csum(def, fi, NULL)) {
            const char *why = ov_sv_csum(&sv, c->as.call_.args[fi], lt);
            if (!why) continue;
            experiment_warn_if_used("owned-containers");
            diag_emit_with_code(DIAG_ERROR, sv.has_at ? sv.at : c->as.call_.args[fi]->span,
                                TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                                "'%s' is a `^mut` global whose `set!` frees the containers "
                                "the sum in its field '%s' holds when the new value does "
                                "not hold them, so that field of its new value must be %s "
                                "(owned-containers-plan P7)",
                                gn, fname, why);
            return false;
        }
        /* P7: an rc handle field -- one with a count of its own. */
        if (def->ctors[0]->fields[fi].kind == TY_RC) {
            const char *why = ov_sv_rc(&sv, c->as.call_.args[fi], lt);
            if (!why) continue;
            experiment_warn_if_used("owned-containers");
            diag_emit_with_code(DIAG_ERROR, sv.has_at ? sv.at : c->as.call_.args[fi]->span,
                                TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                                "'%s' is a `^mut` global whose `set!` releases the count "
                                "its rc field '%s' held, so that field of its new value "
                                "must be %s (owned-containers-plan P7)",
                                gn, fname, why);
            return false;
        }
        /* P7 S4: a container field, or a nested part (inline or boxed),
         * checked by path. */
        const Type *ft = def->ctors[0]->fields[fi].full_type;
        const AdtDef *fp = ov_field_part(def, fi, 1);
        if (!ov_struct_field_container(def, fi, &k) && !fp) continue;
        const char *why = ov_sv_arg(&sv, c->as.call_.args[fi], ft, fp, lt, 0);
        if (!why) continue;
        experiment_warn_if_used("owned-containers");
        diag_emit_with_code(DIAG_ERROR, sv.has_at ? sv.at : c->as.call_.args[fi]->span,
                            TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                            "'%s' is a `^mut` global that owns the containers and closures in its "
                            "fields, so field '%s' of its new value must be %s "
                            "(owned-containers-plan P7)",
                            gn, def->ctors[0]->fields[fi].name ? def->ctors[0]->fields[fi].name : "?",
                            why);
        return false;
    }
    return true;
}

/* P7: a global a sum place may be (OV_SUM_PLACE): a glued sum with more than
 * one constructor, each holding one payload box at most, `(Option Pos)`.  Its
 * value is inline; the live constructor's box is the place's to free. */
static bool ov_sum_place_type(const Type *t) {
    if (!t || !ov_glued_sum_one_box(t) || ov_byval_struct(t)) return false;
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    if (!type_extract_adt_app(t, &def, args, &n) || !def) {
        if (t->kind != TY_ADT || !t->as.adt_.def) return false;
        def = (AdtDef *)t->as.adt_.def;
    }
    return def && !def->is_heap && def->n_ctors > 1;
}

/* P7: the new value of sum place `g`: one with a payload box nothing else
 * holds (ov_sum_fresh -- its constructor, a call of a function that builds
 * one, a local bound to one, held to that one use), or the global itself. */
static bool ov_sum_place_value_ok(const Binding *g, const Expr *value) {
    const Expr *c = ov_peel(value);
    if (c && c->kind == EX_VAR && c->as.var.binding &&
        (c->as.var.binding == g || ov_sym_is(c->as.var.binding->name, "__ov_place_new")))
        return true;
    if (ov_sum_fresh(value, 0)) {
        ov_sum_mark_stored(value, 0);
        return true;
    }
    const char *gn = g->name ? g->name->name : "?";
    experiment_warn_if_used("owned-containers");
    diag_emit_with_code(DIAG_ERROR, value->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                        "'%s' is a `^mut` global whose `set!` frees the payload of the "
                        "optional struct it holds when the new value does not hold it, so "
                        "its new value must be one it can own: its constructor, "
                        "`(Some (Pos 1 2))`, a call of a function that builds one, a local "
                        "bound to one of those, or the global itself "
                        "(owned-containers-plan P7)", gn);
    return false;
}

/* P7: `(set! G v)` on a sum place: the old payload box, freed (now, or
 * parked while a use of the global runs) when the new value does not hold
 * it -- ov_word_leaves_free over the global's own value, a path of no
 * fields:
 *   (let [__ov_place_new (:: v T)
 *         __ov_old_s0    (tur-owned-box-word (& G))
 *         __ov_dead_s0   (not (tur-owned-same? __ov_old_s0
 *                                              (tur-owned-box-word (& __ov_place_new))))]
 *     (set! G __ov_place_new)
 *     (let [__ov_place_s (tur-owned-place-state ID)] ...)) */
static void ov_word_leaves_free(Elab *e, const AdtDef *def, const Binding *b, Span sp,
                                const OvLeaf *ls, uint32_t n, const char *pfx,
                                const char *rel, Form **binds, uint32_t *nb,
                                Form **free_i, uint32_t *nf);
/* P7: `t` as a type Form, for the ascription a place's `set!` puts on its
 * new value -- type_to_form, which also spells a plain function type,
 * `(fn [int] int)`, at any depth (type_to_form has none: a closure
 * container's `(set! cbs (vec-new))` lost its element type).  NULL when a
 * part cannot be spelled. */
static Form *ov_type_form(Elab *e, const Type *t, Span sp, int d) {
    if (!t || d > 8) return NULL;
    /* (type_to_form spells no `any`: `(Vec any)`'s element) */
    if (t->kind == TY_ANY) return form_sym(e->arena, sp, intern_cstr(e->st, "any"));
    if (t->kind == TY_FN) {
        if (t->as.fn.effect_row || t->as.fn.arity > 16) return NULL;
        Form **args = (Form **)arena_alloc(e->arena, (t->as.fn.arity + 1) * sizeof(Form *));
        for (uint32_t i = 0; i < t->as.fn.arity; i++) {
            if (t->as.fn.arg_flags && t->as.fn.arg_flags[i]) return NULL;
            Type ak;
            const Type *at = (t->as.fn.arg_full_types && t->as.fn.arg_full_types[i])
                                 ? t->as.fn.arg_full_types[i] : NULL;
            if (!at) { ak = type_from_kind((TypeKind)t->as.fn.arg_kinds[i]); at = &ak; }
            args[i] = ov_type_form(e, at, sp, d + 1);
            if (!args[i]) return NULL;
            /* (a primitive is bare inside a fn type: `(fn [int] int)`) */
            if (args[i]->tag == F_KEYWORD) args[i] = form_sym(e->arena, sp, args[i]->as.sym);
        }
        Type rk;
        const Type *rt = t->as.fn.result_full_type;
        if (!rt) { rk = type_from_kind(t->as.fn.result_kind); rt = &rk; }
        Form *rf = ov_type_form(e, rt, sp, d + 1);
        if (!rf) return NULL;
        if (rf->tag == F_KEYWORD) rf = form_sym(e->arena, sp, rf->as.sym);
        Form *fi[3] = { form_sym(e->arena, sp, intern_cstr(e->st, "fn")),
                        form_vec(e->arena, sp, args, t->as.fn.arity), rf };
        return form_list(e->arena, sp, fi, 3);
    }
    if (t->kind == TY_APP) {
        const Type *args[8];
        uint8_t n = 0;
        const Type *head = t;
        while (head && head->kind == TY_APP && n < 8) {
            if (head->as.app.arg) args[n++] = head->as.app.arg;
            head = head->as.app.fn;
        }
        if (!head || head->kind != TY_ADT || !head->as.adt_.def || !head->as.adt_.def->name)
            return NULL;
        Form **items = (Form **)arena_alloc(e->arena, (1 + n) * sizeof(Form *));
        items[0] = form_sym(e->arena, sp, intern_cstr(e->st, head->as.adt_.def->name));
        for (uint32_t i = 0; i < n; i++) {
            items[1 + i] = ov_type_form(e, args[n - 1 - i], sp, d + 1);
            if (!items[1 + i]) return NULL;
        }
        return form_list(e->arena, sp, items, 1 + n);
    }
    return type_to_form(e, t, sp);
}

/* P7: `t` is an optional container a place may be -- an `(Option C)`
 * carried as its payload pointer (adt_app_is_niche_option: `None` is 0),
 * C a container a place frees (ov_drop_eligible).  The container type in
 * *inner. */
static bool ov_optc_inner(const Type *t, Type *inner) {
    if (!t || !adt_app_is_niche_option(*t)) return false;
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n_args = 0;
    if (!type_extract_adt_app(t, &def, args, &n_args) || !def || n_args != 1) return false;
    OvKind k;
    bool cl;
    if (!ov_drop_eligible(&args[0], &k, &cl) || k == OC_NONE) return false;
    if (inner) *inner = args[0];
    return true;
}

/* P7: an optional container nothing else holds: `None`, `(Some C)` of a
 * fresh container, on every path. */
/* P5: does the let `x` hand back, by its leaves (ov_let_leaves_fresh), an
 * optional container (`optc`) or a carrier sum nothing else holds -- `(let
 * [v (vec-new)] (vec-push! v n) (Some v))`, or `(if bad None (Some v))`?
 * The local's container is then the value's (its own scope drop is not
 * added, or is added only on the leaves that do not hand it on:
 * ov_cond_handoff). */
static bool ov_let_leaves_fresh(const Expr *x, int d, bool optc);

static bool ov_optc_fresh(const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 8) return false;
    switch (x->kind) {
        case EX_CALL:
            if (!x->as.call_.ctor) {
                /* P5: a call of a function that builds the optional
                 * container it returns on every path. */
                const Binding *fb = (!x->as.call_.fn_expr && call_dispatch_is_static(x))
                                        ? x->as.call_.fn_binding : NULL;
                return fb && fb->owned_returns_fresh_sum && ov_optc_inner(&x->type, NULL);
            }
            if (x->as.call_.n_args == 0) return true;
            return x->as.call_.n_args == 1 && ov_fresh(x->as.call_.args[0], 0);
        case EX_IF: {
            /* A diverging arm hands nothing back. */
            const Expr *arms[2] = { x->as.if_.then_, x->as.if_.else_or_null };
            if (!arms[1]) return false;
            bool any = false;
            for (int a = 0; a < 2; a++) {
                const Expr *y = arms[a];
                if (y->type.kind == TY_NEVER || y->kind == EX_RETURN ||
                    y->kind == EX_PANIC || y->kind == EX_PANIC_WITH)
                    continue;
                if (!ov_optc_fresh(y, d + 1)) return false;
                any = true;
            }
            return any;
        }
        case EX_LET: case EX_LETREC: {
            /* The interpreter's shape: `(Some C)`'s argument bound by the
             * `let` around it. */
            const Expr *b = ov_peel(x->as.let_.body);
            if (b && b->kind == EX_CALL && b->as.call_.ctor && b->as.call_.n_args == 1) {
                const Expr *av = ov_peel(b->as.call_.args[0]);
                for (uint32_t j = 0; av && av->kind == EX_VAR && j < x->as.let_.n; j++)
                    if (x->as.let_.bindings[j].binding == av->as.var.binding)
                        return ov_fresh(x->as.let_.bindings[j].init, 0);
            }
            if (x->kind == EX_LET && ov_let_leaves_fresh(x, d, true)) return true;
            return ov_optc_fresh(x->as.let_.body, d + 1);
        }
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            return nv > 0 && ov_optc_fresh(x->as.do_.items[nv - 1], d + 1);
        }
        default:
            return false;
    }
}

/* P7 R1: the new value of an optional container place -- `None`, `(Some C)`
 * of a fresh container or of a local (moved), or a local optional container
 * (moved). */
/* P7 R1: what an optional container value is to a place that would own
 * it: 0 one nothing else holds (ov_optc_fresh), 1 a local's -- `(Some v)` of
 * a local container, or a local option -- to be moved (*loc, the local's
 * read), or -1 not one it can own (*why). */
static int ov_optc_value_kind(const Expr *value, const Expr **loc, const char **why) {
    *why = "it is not one it can own";
    if (ov_optc_fresh(value, 0)) return 0;
    const Expr *c = ov_peel(value);
    const Expr *x = c;
    const Expr *lt = NULL;
    if (c && c->kind == EX_LET) {   /* the interpreter's argument `let` */
        lt = c;
        c = ov_peel(c->as.let_.body);
        x = c;
    }
    if (c && c->kind == EX_CALL && c->as.call_.ctor && c->as.call_.n_args == 1)
        x = ov_peel(c->as.call_.args[0]);
    for (uint32_t j = 0; lt && x && x->kind == EX_VAR && j < lt->as.let_.n; j++)
        if (lt->as.let_.bindings[j].binding == x->as.var.binding) {
            x = ov_peel(lt->as.let_.bindings[j].init);
            break;
        }
    if (x && x->kind == EX_VAR && x->as.var.binding) {
        const Binding *vb = x->as.var.binding;
        if (vb->is_global)
            *why = "it is a global's, which keeps it";
        else if (vb->is_param)
            *why = "it is a parameter, which the caller still owns";
        else if (vb->is_borrow)
            *why = "it is a borrowed view, owned elsewhere";
        else {
            *loc = x;
            return 1;
        }
    }
    return -1;
}

/* ov_optc_value_kind, a local moved: why `value` is not one, or NULL. */
static const char *ov_optc_value_why(const Expr *value) {
    const Expr *loc = NULL;
    const char *why = NULL;
    int k = ov_optc_value_kind(value, &loc, &why);
    if (k == 1) {
        Binding *vb = (Binding *)loc->as.var.binding;
        OV_MOVED(vb);
        binding_mark_moved(vb, loc->span);
    }
    return k < 0 ? why : NULL;
}

static bool ov_optc_place_value_ok(const Binding *g, const Expr *value) {
    const char *gn = g->name ? g->name->name : "?";
    const Expr *c = ov_peel(value);
    if (c && c->kind == EX_VAR && c->as.var.binding &&
        ov_sym_is(c->as.var.binding->name, "__ov_place_new"))
        return true;
    const char *why = ov_optc_value_why(value);
    if (!why) return true;
    experiment_warn_if_used("owned-containers");
    diag_emit_with_code(DIAG_ERROR, value->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                        "'%s' is a `^mut` global that owns the container its option holds "
                        "-- `set!` frees the one it replaces -- so its new value must be "
                        "`None`, `(Some C)` of a fresh container or of a local (moved), "
                        "or a local (moved), but %s (owned-containers-plan P7)",
                        gn, why);
    return false;
}

/* ---- P7: a carrier sum place (OV_CSUM_PLACE) ----
 *
 * `(def ^mut mode : Mode (Idle))` of `(defdata Mode (Idle) (Drag (Vec int)
 * int) (Pick int))`: the global's word is a malloc'd node, and the containers
 * its constructor holds are the place's.  A `set!` frees the old node's
 * containers and the node (parked while a `match` on the global, or a call
 * that is lent it, runs); its new value is a constructor over fresh
 * containers or locals (moved).  The program reads it with a `match`, whose
 * container binders are the place for the arm. */

/* `ft` is a container the place owns. */
static bool ov_csum_type_container(const Type *ft) {
    if (!ft) return false;
    OvKind k;
    bool cl;
    return ov_drop_eligible(ft, &k, &cl) && k != OC_NONE;
}

/* `ft` is a closure the place owns: a boxed function value, dropped by its
 * own header (TUR_CLOSURE_DROP).  A defdata field of more than four
 * parameters stays a thin function pointer (resolve_ctor_field_type), which
 * owns nothing, and so does a C function pointer. */
static bool ov_csum_type_closure(const Type *ft) {
    return ft && ft->kind == TY_FN && !ft->as.fn.cfnptr && ft->as.fn.arity <= 4;
}

/* `ft` is something the place owns: a container or a closure. */
static bool ov_csum_type_owner(const Type *ft) {
    return ov_csum_type_container(ft) || ov_csum_type_closure(ft);
}

/* `ft` is a plain struct -- one constructor, not `:heap` or opaque, not
 * generic, owning nothing itself (`Pos`).  A sum's constructor holds it
 * inline or in a box of its own (ov_csum_field_boxed), copied in by the
 * constructor and copied out by a `match` binder, so nothing else holds the
 * box: the sum place frees it with the rest. */
static bool ov_csum_type_plain_struct(const Type *ft) {
    if (!ft || ft->kind != TY_ADT || !ft->as.adt_.def) return false;
    const AdtDef *d = ft->as.adt_.def;
    return d->n_ctors == 1 && d->ctors && d->ctors[0] && !d->is_heap && !d->is_opaque &&
           d->n_type_params == 0 && ov_owns_nothing(*ft, 0);
}

/* P7: `ft` is a struct of containers -- a by-value struct (one constructor,
 * not `:heap` or opaque, not generic) whose fields are plain values, plain
 * structs and containers, at least one (`(Game items score)`).  A sum's
 * constructor holds it inline or in a box of its own (ov_csum_field_boxed)
 * as it holds a plain struct; the sum place frees its containers through a
 * `match` binder of it, each read by its field (its leaves,
 * ov_struct_leaves), and then the box.  A `match` binder of it is a copy
 * that shares those containers: R2 takes it for the place in the arm, and a
 * field of it for the place's container (ov_cstruct_alias_read). */
static bool ov_csum_type_cstruct(const Type *ft) {
    const AdtDef *d = ov_byval_struct(ft);
    if (!d) return false;
    const CtorDef *c = d->ctors[0];
    bool any = false;
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        const CtorField *f = &c->fields[fi];
        if (!f->name || f->drop_inner_def || f->erased_adt) return false;
        if (!f->full_type) {
            if (ov_scalar_kind(f->kind)) continue;
            return false;
        }
        const Type *t = f->full_type;
        if (ov_scalar_kind(t->kind) || ov_csum_type_plain_struct(t)) continue;
        OvKind k;
        if ((ov_struct_field_container(d, fi, &k) && k != OC_NONE) ||
            /* (a closure: freed through the place's replace, as a closure
             * the sum holds itself -- not a `^copy` struct's, which its
             * copies share) */
            (ov_struct_closure_field(d, fi) && ov_csum_type_closure(t) && !d->is_copy)) {
            any = true;
            continue;
        }
        return false;
    }
    return any;
}

/* Field `fi` of the struct of containers `d` is one of its owners: a
 * container or a closure. */
static bool ov_cstruct_owner_field(const AdtDef *d, uint32_t fi) {
    OvKind k;
    if (!d || fi >= d->ctors[0]->n_fields) return false;
    const Type *t = d->ctors[0]->fields[fi].full_type;
    return t && ((ov_struct_field_container(d, fi, &k) && k != OC_NONE) ||
                 (ov_struct_closure_field(d, fi) && ov_csum_type_closure(t) && !d->is_copy));
}

/* Argument `i` of the constructor call `call` fills a container field: its
 * own type says (the field's may be a type parameter, `(Ok x)`'s). */
static bool ov_csum_arg_container(const Expr *call, uint32_t i) {
    return i < call->as.call_.n_args && call->as.call_.args[i] &&
           ov_csum_type_container(&call->as.call_.args[i]->type);
}

/* ...or a closure field. */
static bool ov_csum_arg_closure(const Expr *call, uint32_t i) {
    return i < call->as.call_.n_args && call->as.call_.args[i] &&
           ov_csum_type_closure(&call->as.call_.args[i]->type);
}

/* A constructor argument, through the interpreter's argument `let` `lt`. */
static const Expr *ov_csum_arg_value(const Expr *a, const Expr *lt) {
    const Expr *pa = ov_peel_fn_arg(a);
    if (lt && pa && pa->kind == EX_VAR)
        for (uint32_t j = 0; j < lt->as.let_.n; j++)
            if (lt->as.let_.bindings[j].binding == pa->as.var.binding)
                return lt->as.let_.bindings[j].init;
    return a;
}

/* The sum `t` names: a defdata, a `(Result C E)` monomorph, an `(Option F)`
 * of a closure (an Option of a container is OV_OPTC_PLACE's), or another
 * generic defdata's application that is a by-value monomorph (SR2's
 * `tur_adt_Bag__int`, as a Result's is; one on the int64 carrier is no place
 * here) -- its type arguments in args[0..*n). */
static const AdtDef *ov_csum_head(const Type *t, Type *args, uint8_t *n) {
    *n = 0;
    if (!t) return NULL;
    if (t->kind == TY_ADT) {
        const AdtDef *def = t->as.adt_.def;
        return (def && def->n_type_params == 0) ? def : NULL;
    }
    AdtDef *def = NULL;
    if (!type_extract_adt_app(t, &def, args, n) || !def || !def->name || *n == 0 ||
        *n != def->n_type_params)
        return NULL;
    if (strcmp(def->name, "Result") == 0) return def;
    if (strcmp(def->name, "Option") == 0)
        return (*n == 1 && (ov_csum_type_closure(&args[0]) || ov_csum_type_cstruct(&args[0])))
                   ? def : NULL;
    return adt_app_is_byvalue_product(*t) ? def : NULL;
}

/* Field `fi` of `c`, with the type arguments of the sum `t` put in -- an
 * owned spine (free_struct_app_type). */
static Type ov_csum_field_type(const Type *t, const CtorDef *c, uint32_t fi) {
    Type args[16];
    uint8_t n = 0;
    const AdtDef *def = ov_csum_head(t, args, &n);
    const Type *ft = c->fields[fi].full_type;
    /* A struct that needs drop glue (a closure field) is kept behind the
     * field's word, its def in drop_inner_def (ov_field_boxed's). */
    const AdtDef *bd = c->fields[fi].drop_inner_def;
    if (!ft && bd && !bd->is_heap && !bd->is_opaque && bd->n_type_params == 0 &&
        bd->n_ctors == 1 && bd->ctors[0])
        return type_adt((AdtDef *)bd);
    if (!ft) {
        Type z;
        memset(&z, 0, sizeof z);
        z.kind = c->fields[fi].kind;
        return z;
    }
    return n ? substitute_adt_app_type_owned(ft, def, args) : clone_struct_app_type(*ft);
}

/* The sum's value is a malloc'd node (a defdata on the int64 carrier); a
 * defdata of closures and plain values flows by value as a tagged struct
 * (adt_sr1_sum_candidate), and so does a Result or an Option monomorph. */
static bool ov_csum_is_node(const Type *t) {
    return t && t->kind == TY_ADT && t->as.adt_.def &&
           !adt_is_byvalue_product(t->as.adt_.def);
}

/* A carrier sum a place may be: a non-generic defdata of two or more
 * constructors -- on the int64 carrier (a node), or by value -- a `(Result C
 * E)` or an `(Option F)` of a closure (by-value tagged structs), not
 * recursive, whose fields are plain values, plain structs (inline, or in a
 * box the drop frees: ov_csum_field_boxed) and containers or closures the
 * drop can free -- at least one of those.  (Drop glue a closure field gives
 * the type is the only kind admitted: an rc or a drop-glued struct field is
 * neither.) */
static const AdtDef *ov_csum_def(const Type *t) {
    Type args[16];
    uint8_t n = 0;
    const AdtDef *def = ov_csum_head(t, args, &n);
    if (!def || def->n_ctors < 2 || !def->ctors || def->is_heap || def->is_opaque ||
        def->is_self_recursive || def->has_result_types || def->is_refined)
        return NULL;
    bool any = false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        if (!c) return NULL;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            /* A field erased to its carrier -- another sum, `(Ah (Vec int) B)`
             * of a `B` that holds a Vec -- reads as a plain word here, and the
             * free would leave what it reaches behind: not a place.  (A
             * drop-glued struct is erased too; drop_inner_def below says
             * whether the place frees it.) */
            if (f->erased_adt && !adt_is_byvalue_product(f->erased_adt)) {
                const AdtDef *path[8];
                if (ov_def_reaches_container(f->erased_adt) ||
                    ov_reaches_sum_closure_d(f->erased_adt, NULL, 0, true, path, 0))
                    return NULL;
            }
            Type ft = ov_csum_field_type(t, c, fi);
            /* (a boxed struct: one of containers and closures only) */
            if (f->drop_inner_def && !ov_csum_type_cstruct(&ft)) {
                free_struct_app_type(ft);
                return NULL;
            }
            bool scalar = ov_scalar_kind(ft.kind);
            /* (a struct of containers owns them: ov_csum_type_cstruct) */
            bool owner = !scalar && (ov_csum_type_owner(&ft) || ov_csum_type_cstruct(&ft));
            /* A plain struct -- inline, or a box the place frees -- except
             * an Option's or a Result's pointer box, which a local's drop
             * frees too (boxed_struct_payload_walk). */
            bool plain = !scalar && !owner && ov_csum_type_plain_struct(&ft);
            free_struct_app_type(ft);
            if (scalar || plain) continue;
            if (!owner) return NULL;
            any = true;
        }
    }
    return any ? def : NULL;
}

/* Field type `ft` of the sum `t` (whose def is `def`) is a plain struct in a
 * box of its own, which the sum place frees: a node's struct fields are
 * boxed by the caller (`tur_region_alloc_or_malloc`) and stored on the int64
 * carrier; a generic monomorph boxes a struct wider than a word
 * (adt_field_is_wide_box); a non-generic by-value defdata holds it inline. */
static bool ov_csum_field_boxed(const Type *t, const AdtDef *def, const Type *ft) {
    if (!ov_csum_type_plain_struct(ft) && !ov_csum_type_cstruct(ft)) return false;
    if (ov_csum_is_node(t) || adt_field_is_ros_pointer_box(def, ft)) return true;
    if (t->kind == TY_ADT) {
        /* a struct that needs drop glue (a closure field) is kept behind the
         * field's word (drop_inner_def) */
        const AdtDef *sd = ov_byval_struct(ft);
        return sd && sd->needs_drop_glue;
    }
    return adt_field_is_wide_box(def, ft);
}

/* P5: a struct of containers a carrier sum local's free reaches, `(Result
 * Parsed cstr)` of a Parsed holding a Vec: each leaf a container (no
 * closure, optional container or sum, which a place's replace frees), the
 * struct inline or in an Option's or a Result's pointer box -- which the
 * base compiler's drop of a fresh local frees (boxed_struct_payload_walk), so
 * the local's free leaves the box alone (g_ov_csum_free_local). */
static bool ov_csum_local_cstruct(const Type *t, const AdtDef *def, const Type *ft) {
    if (!ov_csum_type_cstruct(ft) || ov_csum_is_node(t)) return false;
    if (ov_csum_field_boxed(t, def, ft) && !adt_field_is_ros_pointer_box(def, ft)) return false;
    const AdtDef *sd = ov_byval_struct(ft);
    if (!sd || sd->needs_drop_glue) return false;
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t n = ov_struct_leaves(sd, ls);
    if (n == 0 || n == OV_MAX_LEAVES) return false;
    for (uint32_t i = 0; i < n; i++)
        if (!ls[i].type || ls[i].cl || ls[i].opt || ls[i].csum) return false;
    return true;
}

/* P5: a carrier sum a local's scope drop may free (ov_csum_free_named, no
 * place): ov_csum_def's, each field a plain value, an inline plain struct
 * or a container -- no closure (its free goes through a place's replace),
 * no struct of containers and no box. */
static bool ov_csum_local_type(const Type *t) {
    const AdtDef *def = ov_csum_def(t);
    if (!def) return false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            Type ft = ov_csum_field_type(t, c, fi);
            bool ok = ov_scalar_kind(ft.kind) || ov_csum_type_container(&ft) ||
                      (ov_csum_type_plain_struct(&ft) && !ov_csum_field_boxed(t, def, &ft)) ||
                      ov_csum_local_cstruct(t, def, &ft);
            free_struct_app_type(ft);
            if (!ok) return false;
        }
    }
    return true;
}

/* P7: a `^thread-local` sum place's thread exit frees its last value in C
 * (emit_module.c, __tur_tl_block_free): a switch on the tag drops each
 * container field by its descriptor, then releases a node.  Each
 * container field must have one. */
static bool ov_csum_exit_ok(const Type *t) {
    const AdtDef *def = ov_csum_def(t);
    if (!def) return false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            Type ft = ov_csum_field_type(t, c, fi);
            bool ok = !ov_csum_type_container(&ft) || ov_container_desc(&ft, 0) != 0;
            /* (a struct of containers: each of its containers, read by its
             * field, owned_csum_exit_cstruct_leaf) */
            const AdtDef *sd = ov_csum_type_cstruct(&ft) ? ov_byval_struct(&ft) : NULL;
            for (uint32_t li = 0; ok && sd && li < sd->ctors[0]->n_fields; li++) {
                const Type *lt = sd->ctors[0]->fields[li].full_type;
                OvKind k;
                if (lt && ov_struct_field_container(sd, li, &k) && k != OC_NONE &&
                    ov_container_desc(lt, 0) == 0)
                    ok = false;
            }
            free_struct_app_type(ft);
            if (!ok) return false;
        }
    }
    return true;
}

static bool ov_struct_csum_exit_ok(const AdtDef *def) {
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t n = ov_struct_leaves(def, ls);
    for (uint32_t i = 0; i < n; i++)
        if (ls[i].csum && !ov_csum_exit_ok(&ls[i].ct)) return false;
    return true;
}

/* P7: a `^thread-local` sum place that drops: its type, or NULL. */
const Type *owned_place_exit_csum(const Binding *b) {
    if (!ov_place_exit_drops(b) || b->owned_place_kind != OV_CSUM_PLACE) return NULL;
    return &b->type;
}

/* P7: the sum of containers `t` a thread exit frees (ov_csum_def): its def,
 * and whether its value is a node (*node) -- NULL when it is not one. */
const AdtDef *owned_csum_exit_def(const Type *t, bool *node) {
    *node = ov_csum_is_node(t);
    return ov_csum_def(t);
}

/* The descriptor of the container constructor `ci` of the sum `t` holds at
 * field `fi` (tur-owned-drop-word's), -1 for a closure (dropped by its own
 * header), -2 for a plain struct's box (freed), -3 for a struct of
 * containers held inline and -4 for one in a box (each container freed,
 * owned_csum_exit_cstruct_leaf, then the box), or 0: none of them. */
int64_t owned_csum_exit_desc(const Type *t, uint32_t ci, uint32_t fi) {
    const AdtDef *def = ov_csum_def(t);
    if (!def || ci >= def->n_ctors || fi >= def->ctors[ci]->n_fields) return 0;
    Type ft = ov_csum_field_type(t, def->ctors[ci], fi);
    bool cs = ov_csum_type_cstruct(&ft);
    int64_t d = ov_csum_type_container(&ft)        ? ov_container_desc(&ft, 0)
              : ov_csum_type_closure(&ft)          ? -1
              : ov_csum_field_boxed(t, def, &ft)   ? (cs ? -4 : -2)
              : cs                                 ? -3 : 0;
    free_struct_app_type(ft);
    return d;
}

/* ...for a struct of containers there (-3, -4): its field `li` -- the struct
 * (*sdef), the field's name, and its container's descriptor (-1: a closure;
 * 0: the field owns nothing) -- or false past its last field. */
bool owned_csum_exit_cstruct_leaf(const Type *t, uint32_t ci, uint32_t fi, uint32_t li,
                                  const AdtDef **sdef, const char **name, int64_t *desc) {
    const AdtDef *def = ov_csum_def(t);
    if (!def || ci >= def->n_ctors || fi >= def->ctors[ci]->n_fields) return false;
    Type ft = ov_csum_field_type(t, def->ctors[ci], fi);
    const AdtDef *sd = ov_csum_type_cstruct(&ft) ? ov_byval_struct(&ft) : NULL;
    free_struct_app_type(ft);
    if (!sd || li >= sd->ctors[0]->n_fields) return false;
    const CtorField *f = &sd->ctors[0]->fields[li];
    OvKind k;
    *sdef = sd;
    *name = f->name;
    *desc = (f->full_type && ov_struct_field_container(sd, li, &k) && k != OC_NONE)
                ? ov_container_desc(f->full_type, 0)
            : ov_cstruct_owner_field(sd, li) ? -1   /* a closure */
            : 0;
    return true;
}

/* A `match` binder of a carrier sum's container or closure field. */
static bool ov_csum_binder(const Binding *b) {
    if (!b) return false;
    /* (a struct of containers: a copy that shares them) */
    if (ov_csum_type_closure(&b->type) || ov_csum_type_cstruct(&b->type)) return true;
    OvKind k;
    bool cl;
    return ov_drop_eligible(&b->type, &k, &cl) && k != OC_NONE;
}

/* Argument `a` of a constructor -- through the interpreter's argument `let`
 * `lt` -- is a fresh container. */
static bool ov_csum_arg_fresh(const Expr *a, const Expr *lt) {
    const Expr *pa = ov_peel(a);
    if (lt && pa && pa->kind == EX_VAR)
        for (uint32_t j = 0; j < lt->as.let_.n; j++)
            if (lt->as.let_.bindings[j].binding == pa->as.var.binding)
                return ov_fresh(lt->as.let_.bindings[j].init, 0);
    return ov_fresh(a, 0);
}

/* ...a fresh closure: a lambda written here, a named function (each use
 * mints its own handle), or a call that returns a new one. */
static bool ov_csum_arg_fresh_fn(const Expr *a, const Expr *lt) {
    return ov_fresh_fn(ov_csum_arg_value(a, lt), 0);
}

/* ...a struct of containers (ov_csum_type_cstruct). */
static bool ov_csum_arg_cstruct(const Expr *call, uint32_t i) {
    return i < call->as.call_.n_args && call->as.call_.args[i] &&
           ov_csum_type_cstruct(&call->as.call_.args[i]->type);
}

/* ...a struct of containers built here over fresh ones, or by a call of a
 * function that builds it so (ov_infer_rebuild, from no parameter). */
static bool ov_csum_arg_cstruct_fresh(const Expr *call, uint32_t i, const Expr *lt) {
    const Expr *a = call->as.call_.args[i];
    const AdtDef *sd = ov_byval_struct(&a->type);
    const Expr *v = ov_csum_arg_value(a, lt);
    if (ov_struct_ctor_fresh(sd, v)) return true;
    /* (a rebuild whose leftovers are freed in place, a struct local handed
     * on to it whole: ov_struct_whole_fresh -- which reads containers alone,
     * so not for a struct that holds a closure) */
    if (sd && ov_struct_depth1_containers(sd) && ov_struct_whole_fresh(v, sd, 0)) return true;
    const Expr *c = ov_peel(v);
    const Binding *fb = (c && c->kind == EX_CALL && !c->as.call_.ctor &&
                         !c->as.call_.fn_expr && call_dispatch_is_static(c))
                            ? c->as.call_.fn_binding : NULL;
    return fb && fb->owned_rebuilds && c->type.kind == TY_ADT && c->type.as.adt_.def == sd &&
           (fb->owned_rebuild_param == 0 || ov_struct_whole_fresh(c, sd, 0));
}

static bool ov_csum_ctor_fresh(const Expr *c, const Expr *lt) {
    const CtorDef *cd = c->as.call_.ctor;
    if (!cd) return false;
    for (uint32_t i = 0; i < c->as.call_.n_args && i < cd->n_fields; i++) {
        if (ov_csum_arg_container(c, i) && !ov_csum_arg_fresh(c->as.call_.args[i], lt))
            return false;
        if (ov_csum_arg_cstruct(c, i) && !ov_csum_arg_cstruct_fresh(c, i, lt))
            return false;
        if (ov_csum_arg_closure(c, i) && !ov_csum_arg_fresh_fn(c->as.call_.args[i], lt))
            return false;
    }
    return true;
}

/* The let `x` ends (through its `do`s, and the interpreter's argument
 * `let`) in a constructor of a carrier sum whose containers are fresh, or
 * this let's own locals, initialised fresh, that it keeps nowhere else --
 * `(let [v (vec-new)] (vec-push! v n) (Drag v n))`: the sum is fresh. */
static bool ov_csum_let_fresh(const Expr *x, int d) {
    return ov_let_leaves_fresh(x, d, /*optc=*/false);
}

/* The leaves of a `let`'s value: through its `do`s, both arms of each `if`,
 * and the interpreter's argument `let` around a constructor.  A leaf that
 * diverges hands nothing back.  The drop glue trailing a `do` under an `if`
 * arm -- ov_cond_handoff's drop of a local that leaf does not hand on -- is
 * collected beside it. */
typedef struct {
    const Expr *ctor[16];   /* constructor leaves */
    const Expr *lt[16];     /* ...and the argument `let` around each, or NULL */
    uint32_t    n_ctor;
    const Expr *other[16];  /* every other leaf */
    uint32_t    n_other;
    const Expr *drops[16];  /* drop glue trailing a leaf under an `if` arm */
    uint32_t    n_drops;
    bool        bad;
} OvLeaves;

static void ov_leaves(OvLeaves *L, const Expr *x, bool in_arm, int d) {
    x = ov_peel(x);
    if (!x || d > 8) { L->bad = true; return; }
    if (x->type.kind == TY_NEVER || x->kind == EX_RETURN || x->kind == EX_PANIC ||
        x->kind == EX_PANIC_WITH)
        return;
    switch (x->kind) {
        case EX_DO: {
            uint32_t n = x->as.do_.n ? ov_do_value_items(x) : 0;
            if (n == 0) { L->bad = true; return; }
            for (uint32_t i = n; in_arm && i < x->as.do_.n; i++) {
                if (L->n_drops == 16) { L->bad = true; return; }
                L->drops[L->n_drops++] = x->as.do_.items[i];
            }
            ov_leaves(L, x->as.do_.items[n - 1], in_arm, d + 1);
            return;
        }
        case EX_IF:
            if (!x->as.if_.else_or_null) { L->bad = true; return; }
            ov_leaves(L, x->as.if_.then_, true, d + 1);
            ov_leaves(L, x->as.if_.else_or_null, true, d + 1);
            return;
        case EX_MATCH:
            /* A value no arm names would fall out of the match. */
            if (x->as.match_.non_exhaustive || x->as.match_.n_arms == 0) {
                L->bad = true;
                return;
            }
            for (uint32_t a = 0; a < x->as.match_.n_arms; a++)
                ov_leaves(L, x->as.match_.arms[a].body, true, d + 1);
            return;
        case EX_LET: {
            const Expr *b = ov_peel(x->as.let_.body);
            if (!b || b->kind != EX_CALL || !b->as.call_.ctor) break;
            if (L->n_ctor == 16) { L->bad = true; return; }
            L->lt[L->n_ctor] = x;
            L->ctor[L->n_ctor++] = b;
            return;
        }
        case EX_CALL:
            if (!x->as.call_.ctor) break;
            if (L->n_ctor == 16) { L->bad = true; return; }
            L->lt[L->n_ctor] = NULL;
            L->ctor[L->n_ctor++] = x;
            return;
        default:
            break;
    }
    if (L->n_other == 16) { L->bad = true; return; }
    L->other[L->n_other++] = x;
}

static bool ov_drop_captures(const Expr *d, const Binding *b) {
    if (!d || d->kind != EX_DEFER || !d->as.defer_.is_drop_glue) return false;
    for (uint32_t i = 0; i < d->as.defer_.n_captures; i++)
        if (d->as.defer_.captures[i] == b) return true;
    return false;
}

/* A struct of containers whose containers are its own fields (no nested
 * part, closure, optional container or sum): a constructor of it names each
 * one as an argument. */
static bool ov_struct_depth1_containers(const AdtDef *sd) {
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t n = ov_struct_leaves(sd, ls);
    if (n == 0 || n == OV_MAX_LEAVES || sd->needs_drop_glue) return false;
    for (uint32_t i = 0; i < n; i++)
        if (ls[i].n != 1 || !ls[i].type || ls[i].cl || ls[i].opt || ls[i].csum) return false;
    return true;
}

/* The let `x`'s value is an optional container (`optc`) or a carrier sum
 * nothing else holds: each leaf (ov_leaves) diverges, is fresh, or is a
 * constructor whose containers are fresh or this let's own locals,
 * initialised fresh, that it keeps nowhere else -- `(let [v (vec-new)]
 * (vec-push! v n) (Drag v n))`, `(if bad (Err "bad") (Ok v))`.  A local's
 * walk exempts its places as a leaf constructor's argument, and its drop
 * trailing a leaf that does not hand it on (ov_cond_handoff): on that path
 * the value does not hold it. */
static bool ov_let_leaves_fresh(const Expr *x, int d, bool optc) {
    if (!x || x->kind != EX_LET || d > 8) return false;
    OvLeaves L;
    memset(&L, 0, sizeof L);
    ov_leaves(&L, x->as.let_.body, false, d);
    if (L.bad || L.n_ctor + L.n_other == 0) return false;
    for (uint32_t i = 0; i < L.n_other; i++)
        if (optc ? !ov_optc_fresh(L.other[i], d + 1) : !ov_csum_fresh(L.other[i], d + 1))
            return false;
    /* The constructor arguments that are this let's locals, and which. */
    const Expr *args[OV_MAX_ALIAS];
    uint32_t bix[OV_MAX_ALIAS];
    uint32_t na = 0;
    for (uint32_t c = 0; c < L.n_ctor; c++) {
        const Expr *call = L.ctor[c], *lt = L.lt[c];
        const CtorDef *cd = call->as.call_.ctor;
        if (optc && call->as.call_.n_args > 1) return false;
        uint32_t first = na;   /* this leaf's, which may take a local once */
        for (uint32_t i = 0; i < call->as.call_.n_args; i++) {
            const Expr *a = call->as.call_.args[i];
            if (!optc) {
                if (i >= cd->n_fields) break;
                if (ov_csum_arg_closure(call, i)) {
                    if (!ov_csum_arg_fresh_fn(a, lt)) return false;
                    continue;
                }
                if (ov_csum_arg_cstruct(call, i)) {
                    if (ov_csum_arg_cstruct_fresh(call, i, lt)) continue;
                    /* `(Ok (Parsed out n))`: a struct of containers built
                     * here, each container fresh or this let's local. */
                    const Expr *ih = NULL;
                    const Expr *sc = ov_unhoist_ctor(ov_csum_arg_value(a, lt), &ih);
                    const AdtDef *sd = ov_byval_struct(&a->type);
                    if (!sd || !ov_struct_depth1_containers(sd) || !sc ||
                        sc->kind != EX_CALL || sc->as.call_.ctor != sd->ctors[0] ||
                        sc->as.call_.n_args != sd->ctors[0]->n_fields)
                        return false;
                    for (uint32_t fi = 0; fi < sc->as.call_.n_args; fi++) {
                        OvKind fk;
                        if (!ov_struct_field_container(sd, fi, &fk) || fk == OC_NONE) continue;
                        const Expr *fa = sc->as.call_.args[fi];
                        if (ov_fresh(ov_unhoist_arg(ih, fa), 0)) continue;
                        const Expr *fv = ov_peel(ov_unhoist_arg(ih, fa));
                        if (!fv || fv->kind != EX_VAR) return false;
                        uint32_t bi = x->as.let_.n;
                        for (uint32_t j = 0; j < x->as.let_.n; j++)
                            if (x->as.let_.bindings[j].binding == fv->as.var.binding) {
                                bi = j;
                                break;
                            }
                        if (bi == x->as.let_.n || na == OV_MAX_ALIAS) return false;
                        bi = ov_let_rename_root(x, bi);
                        for (uint32_t q = first; q < na; q++)
                            if (bix[q] == bi) return false;
                        args[na] = ov_unhoist_arg(ih, fa);
                        bix[na++] = bi;
                    }
                    continue;
                }
                if (!ov_csum_arg_container(call, i)) continue;
            }
            if (ov_csum_arg_fresh(a, lt)) continue;
            const Expr *v = ov_peel(a);
            for (uint32_t j = 0; lt && v && v->kind == EX_VAR && j < lt->as.let_.n; j++)
                if (lt->as.let_.bindings[j].binding == v->as.var.binding) {
                    v = ov_peel(lt->as.let_.bindings[j].init);
                    break;
                }
            if (!v || v->kind != EX_VAR) return false;
            uint32_t bi = x->as.let_.n;
            for (uint32_t j = 0; j < x->as.let_.n; j++)
                if (x->as.let_.bindings[j].binding == v->as.var.binding) { bi = j; break; }
            if (bi == x->as.let_.n || na == OV_MAX_ALIAS) return false;
            bi = ov_let_rename_root(x, bi);
            for (uint32_t q = first; q < na; q++)
                if (bix[q] == bi) return false;
            args[na] = a;
            bix[na++] = bi;
        }
    }
    for (uint32_t k = 0; k < na; k++) {
        uint32_t bi = bix[k];
        bool seen = false;
        for (uint32_t q = 0; q < k && !seen; q++) seen = bix[q] == bi;
        if (seen) continue;
        const Binding *lb = x->as.let_.bindings[bi].binding;
        if (!lb || (optc && !ov_is_container(&lb->type)) ||
            !ov_fresh(x->as.let_.bindings[bi].init, d + 1))
            return false;
        const Expr *later[64];
        uint32_t nl = 0;
        for (uint32_t j = bi + 1; j < x->as.let_.n; j++) {
            if (nl == 64) return false;
            later[nl++] = x->as.let_.bindings[j].init;
        }
        /* Kept nowhere but the constructors' own arguments (or an early
         * `return`'s, which hands it over on its own path). */
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.v = lb;
        w.ret_hand = true;
        /* A `^mut` local reassigned only fresh owners is still one, as for
         * ov_let_yields_fresh's local value. */
        w.mut_set_ok = ov_mut_set_type(lb);
        for (uint32_t q = k; q < na; q++)
            if (bix[q] == bi) w.exempt[w.n_exempt++] = args[q];
        for (uint32_t q = 0; q < L.n_drops; q++)
            if (ov_drop_captures(L.drops[q], lb)) {
                if (w.n_exempt == OV_MAX_ALIAS) return false;
                w.exempt[w.n_exempt++] = L.drops[q];
            }
        OvTentSet *st = g_ov_tent;
        const LetBinding *sll = g_ov_later_lb;
        uint32_t sln = g_ov_later_n;
        g_ov_tent = NULL;
        g_ov_later_lb = x->as.let_.bindings + bi + 1;
        g_ov_later_n = nl;
        bool freed = false;
        bool ok = ov_scope_walk(&w, later, nl, x->as.let_.body, false, &freed);
        g_ov_tent = st;
        g_ov_later_lb = sll;
        g_ov_later_n = sln;
        if (!ok || freed) return false;
    }
    return true;
}

/* P5: does the struct local at binding `bi` of the `let` `x` own the
 * container at `path` (`pn` fields deep) fresh, as ov_let_yields_fresh asks
 * of a field or part-leaf value: a fresh constructor argument there, or a
 * value that owns the whole struct (and, for a part's container, every
 * part)? */
static bool ov_let_sv_path_fresh(const Expr *x, uint32_t bi, const uint8_t *path, uint32_t pn,
                                 int depth) {
    const Binding *lb = x->as.let_.bindings[bi].binding;
    const AdtDef *def = lb ? ov_byval_struct(&lb->type) : NULL;
    if (!def || lb->is_mut || lb->is_mut_cell || pn == 0 || pn > 4) return false;
    const Expr *init = x->as.let_.bindings[bi].init;
    if (pn >= 2) {
        if (!ov_def_has_nested_container(def)) return false;
        uint8_t paths[32][4], lens[32];
        uint32_t np = ov_struct_leaf_paths(def, paths, lens);
        bool leaf = false;
        for (uint32_t li = 0; li < np && !leaf; li++)
            leaf = lens[li] == pn && memcmp(paths[li], path, pn) == 0;
        return leaf && ov_struct_whole_fresh(init, def, 0) && ov_struct_deep_fresh(init, def, 0);
    }
    uint32_t fi = path[0];
    OvKind k;
    if (!ov_struct_field_container(def, fi, &k) || ov_struct_field_optc(def, fi) ||
        ov_struct_closure_field(def, fi))
        return false;
    const Expr *hoist;
    const Expr *c = ov_unhoist_ctor(init, &hoist);
    if (c && c->kind == EX_CALL && !c->as.call_.fn_expr && c->as.call_.ctor == def->ctors[0] &&
        fi < c->as.call_.n_args && c->as.call_.n_args == def->ctors[0]->n_fields)
        return ov_fresh(ov_unhoist_arg(hoist, c->as.call_.args[fi]), depth + 1);
    if (c && c->kind == EX_CALL && c->as.call_.ctor) return false;
    return ov_struct_whole_fresh(init, def, 0);
}

/* P5: an early `return` of a container of a struct local, `(when d (return
 * (.tag o)))`, or of a nested part's (ov_sv_chain): the struct holds it fresh
 * (ov_let_sv_path_fresh), and the rest of the `let` lends it -- every
 * `return` of it, and its value, hand it on; the paths that do not drop it
 * (ov_sv_cond_handoff), which the walk takes as given (sv_own_drops). */
static bool ov_field_returned_fresh(const Expr *root, const Expr *ret) {
    bool own = false;
    const Expr *rv = ov_peel_identity(ov_ret_drop_inner(ov_peel(ret->as.return_.value), NULL,
                                                        &own));
    /* (a `let` binding that names it, `(return t)` for `t (.tag o)`) */
    if (rv && rv->kind == EX_VAR && rv->as.var.binding && !rv->as.var.binding->is_mut &&
        !rv->as.var.binding->is_mut_cell && !rv->as.var.binding->is_param) {
        OvFindLet fa = { rv->as.var.binding, NULL, 0 };
        (void)ov_find_let_visit(root, &fa);
        rv = fa.let ? ov_peel_identity(fa.let->as.let_.bindings[fa.i].init) : NULL;
    }
    if (!rv || !ov_is_container(&rv->type) || rv->kind != EX_GET_FIELD) return false;
    const Expr *se = rv;
    uint32_t depth_n = 0;
    while (se && se->kind == EX_GET_FIELD && depth_n < 5) {
        se = ov_peel(se->as.get_field_.struct_expr);
        depth_n++;
    }
    const Binding *u = se && se->kind == EX_VAR ? se->as.var.binding : NULL;
    if (!u || u->is_param || u->is_global || u->is_mut || u->is_mut_cell ||
        !ov_byval_struct(&u->type) || depth_n > 4)
        return false;
    OvFindLet f = { u, NULL, 0 };
    (void)ov_find_let_visit(root, &f);
    if (!f.let || f.let->kind != EX_LET || elab_let_is_ctl_hoist(f.let)) return false;
    const Expr *x = f.let;
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.sv = u;
    uint8_t path[4];
    uint32_t pn = ov_sv_chain(&w, rv, path);
    if (pn != depth_n || !ov_let_sv_path_fresh(x, f.i, path, pn, 0)) return false;
    if (pn == 1) {
        w.sfield = path[0];
    } else {
        w.sfield = UINT32_MAX;
        memcpy(w.spath, path, pn);
        w.spath_n = (uint8_t)pn;
    }
    const Expr *later[64];
    uint32_t nl = 0;
    for (uint32_t j = f.i + 1; j < x->as.let_.n; j++) {
        if (nl == 64) return false;
        later[nl++] = x->as.let_.bindings[j].init;
    }
    /* (every `return` of it hands it on) */
    OvSvRets rr;
    memset(&rr, 0, sizeof rr);
    rr.w = &w;
    ov_sv_rets_aliases(&rr, x->as.let_.bindings + f.i + 1, nl);
    for (uint32_t i = 0; i < nl && !rr.bad; i++) ov_sv_rets_visit(later[i], &rr);
    if (!rr.bad) ov_sv_rets_visit(x->as.let_.body, &rr);
    if (rr.bad || rr.n_hand > OV_MAX_ALIAS) return false;
    for (uint32_t i = 0; i < rr.n_hand; i++) w.exempt[w.n_exempt++] = rr.hand[i];
    w.sv_own_drops = true;
    bool freed = false;
    const LetBinding *sll = g_ov_later_lb;
    uint32_t sln = g_ov_later_n;
    g_ov_later_lb = x->as.let_.bindings + f.i + 1;
    g_ov_later_n = nl;
    bool ok = ov_scope_walk(&w, later, nl, x->as.let_.body, /*body_value_free=*/true, &freed);
    g_ov_later_lb = sll;
    g_ov_later_n = sln;
    return ok && !freed && !w.n_sets;
}

/* ov_let_yields_fresh for a body whose value is not one local: each leaf of
 * it (ov_leaves) diverges, is fresh itself, or is a local of the `let` (`x`)
 * initialised fresh that it keeps nowhere else -- `(let [v (vec-of 1)] (if
 * c v (vec-of 9)))`.  The walk exempts the leaves that are the local and its
 * drop trailing a leaf that does not hand it on (ov_cond_handoff). */
static bool ov_let_leaves_yield_fresh(const Expr *x, const Expr *body, int depth) {
    const Expr *t = ov_peel(body);
    while (t && t->kind == EX_DO) {
        uint32_t n = ov_do_value_items(t);
        if (n == 0) return false;
        t = ov_peel(t->as.do_.items[n - 1]);
    }
    /* (A `match` of a take hand-off is fresh as it is: ov_fresh.) */
    if (!t || (t->kind != EX_IF && t->kind != EX_MATCH) || depth > 8 || ov_fresh(body, depth))
        return ov_fresh(body, depth);
    OvLeaves L;
    memset(&L, 0, sizeof L);
    ov_leaves(&L, body, false, depth);
    if (L.bad || L.n_ctor || L.n_other == 0) return false;
    const Expr *args[OV_MAX_ALIAS];
    uint32_t bix[OV_MAX_ALIAS];
    uint32_t na = 0;
    /* P5: the leaves that are a container of a struct local of the `let`,
     * `(if c (.ys (.inn o)) (.tag o))` (ov_sv_cond_handoff), and where. */
    const Expr *sargs[OV_MAX_ALIAS];
    uint32_t sbix[OV_MAX_ALIAS];
    uint8_t spath[OV_MAX_ALIAS][4];
    uint32_t spn[OV_MAX_ALIAS];
    uint32_t ns = 0;
    for (uint32_t i = 0; i < L.n_other; i++) {
        const Expr *y = L.other[i];
        /* (a leaf that names a struct local's container -- a binding of
         * this `let` bound to its read, `u (.xs o)`, or a typed identity
         * of one -- hands that container on, as the read itself would) */
        const Expr *ych = NULL;
        {
            const Expr *yp = ov_peel_identity(y);
            if (yp && yp->kind == EX_VAR) {
                for (uint32_t j = 0; j < x->as.let_.n; j++) {
                    const Binding *jb = x->as.let_.bindings[j].binding;
                    if (jb != yp->as.var.binding) continue;
                    const Expr *in = ov_peel_identity(x->as.let_.bindings[j].init);
                    if (!jb->is_mut && !jb->is_mut_cell && in && ov_is_container(&in->type) &&
                        (in->kind == EX_GET_FIELD ||
                         (in->kind == EX_CALL && ov_projection_body(in))))
                        ych = in;
                    break;
                }
            } else if (yp && yp != y) {
                ych = yp;
            }
        }
        uint32_t bi = x->as.let_.n;
        for (uint32_t j = 0; !ych && y->kind == EX_VAR && j < x->as.let_.n; j++)
            if (x->as.let_.bindings[j].binding == y->as.var.binding) { bi = j; break; }
        if (bi == x->as.let_.n) {
            if (!ych && ov_fresh(y, depth + 1)) continue;
            if ((!ych && y->kind == EX_VAR) || !ov_is_container(&y->type) ||
                elab_let_is_ctl_hoist(x) || ns == OV_MAX_ALIAS)
                return false;
            uint32_t sb = x->as.let_.n, pn = 0;
            for (uint32_t j = 0; j < x->as.let_.n && sb == x->as.let_.n; j++) {
                const Binding *lb = x->as.let_.bindings[j].binding;
                if (!lb || !ov_byval_struct(&lb->type)) continue;
                OvWalk tw;
                memset(&tw, 0, sizeof tw);
                tw.sv = lb;
                pn = ov_sv_chain(&tw, ych ? ych : y, spath[ns]);
                if (pn) sb = j;
            }
            if (sb == x->as.let_.n) return false;
            sargs[ns] = y;
            sbix[ns] = sb;
            spn[ns++] = pn;
            continue;
        }
        /* A rename of an earlier local, `(let [v (vec-of 1) u v] (if c u
         * ...))`, is that local (ov_cond_handoff hands it the same way). */
        bi = ov_let_rename_root(x, bi);
        if (na == OV_MAX_ALIAS) return false;
        args[na] = y;
        bix[na++] = bi;
    }
    for (uint32_t k = 0; k < na; k++) {
        uint32_t bi = bix[k];
        bool seen = false;
        for (uint32_t q = 0; q < k && !seen; q++) seen = bix[q] == bi;
        if (seen) continue;
        const Binding *lb = x->as.let_.bindings[bi].binding;
        if (!lb || !ov_is_container(&lb->type) ||
            !ov_fresh(x->as.let_.bindings[bi].init, depth + 1))
            return false;
        const Expr *later[64];
        uint32_t nl = 0;
        for (uint32_t j = bi + 1; j < x->as.let_.n; j++) {
            if (nl == 64) return false;
            later[nl++] = x->as.let_.bindings[j].init;
        }
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.v = lb;
        w.ret_hand = true;
        /* A `^mut` local reassigned only fresh owners is still one, as for
         * ov_let_yields_fresh's local value. */
        w.mut_set_ok = ov_mut_set_type(lb);
        for (uint32_t q = k; q < na; q++)
            if (bix[q] == bi) w.exempt[w.n_exempt++] = args[q];
        for (uint32_t q = 0; q < L.n_drops; q++)
            if (ov_drop_captures(L.drops[q], lb)) {
                if (w.n_exempt == OV_MAX_ALIAS) return false;
                w.exempt[w.n_exempt++] = L.drops[q];
            }
        OvTentSet *st = g_ov_tent;
        const LetBinding *sll = g_ov_later_lb;
        uint32_t sln = g_ov_later_n;
        g_ov_tent = NULL;
        g_ov_later_lb = x->as.let_.bindings + bi + 1;
        g_ov_later_n = nl;
        bool freed = false;
        bool ok = ov_scope_walk(&w, later, nl, x->as.let_.body, false, &freed);
        g_ov_tent = st;
        g_ov_later_lb = sll;
        g_ov_later_n = sln;
        if (!ok || freed) return false;
    }
    /* Each struct local's container a leaf hands on: the struct owns it
     * fresh, and the rest of the `let` -- the leaves handing it and the
     * drops of it trailing the others exempt -- only lends it. */
    for (uint32_t k = 0; k < ns; k++) {
        bool seen = false;
        for (uint32_t q = 0; q < k && !seen; q++)
            seen = sbix[q] == sbix[k] && spn[q] == spn[k] &&
                   memcmp(spath[q], spath[k], spn[k]) == 0;
        if (seen) continue;
        uint32_t bi = sbix[k];
        if (!ov_let_sv_path_fresh(x, bi, spath[k], spn[k], depth)) return false;
        const Binding *lb = x->as.let_.bindings[bi].binding;
        const Expr *later[64];
        uint32_t nl = 0;
        for (uint32_t j = bi + 1; j < x->as.let_.n; j++) {
            if (nl == 64) return false;
            later[nl++] = x->as.let_.bindings[j].init;
        }
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.sv = lb;
        w.sv_own_drops = true;
        if (spn[k] == 1) {
            w.sfield = spath[k][0];
        } else {
            w.sfield = UINT32_MAX;
            memcpy(w.spath, spath[k], spn[k]);
            w.spath_n = (uint8_t)spn[k];
        }
        for (uint32_t q = k; q < ns; q++)
            if (sbix[q] == bi && spn[q] == spn[k] && memcmp(spath[q], spath[k], spn[k]) == 0)
                w.exempt[w.n_exempt++] = sargs[q];
        for (uint32_t q = 0; q < L.n_drops; q++)
            if (ov_drop_captures(L.drops[q], lb)) {
                if (w.n_exempt == OV_MAX_ALIAS) return false;
                w.exempt[w.n_exempt++] = L.drops[q];
            }
        /* (a `return` of it hands it on too) */
        ov_sv_exempt_hand_rets(&w, x->as.let_.bindings + bi + 1, later, nl, x->as.let_.body);
        OvTentSet *st = g_ov_tent;
        const LetBinding *sll = g_ov_later_lb;
        uint32_t sln = g_ov_later_n;
        g_ov_tent = NULL;
        g_ov_later_lb = x->as.let_.bindings + bi + 1;
        g_ov_later_n = nl;
        bool freed = false;
        bool ok = ov_scope_walk(&w, later, nl, x->as.let_.body, false, &freed);
        g_ov_tent = st;
        g_ov_later_lb = sll;
        g_ov_later_n = sln;
        if (!ok || freed || w.n_sets) return false;
    }
    return true;
}

/* A carrier sum value nothing else holds: a constructor of it whose
 * containers are fresh, or a function's that builds one so, on every
 * path. */
static bool ov_csum_fresh(const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 8) return false;
    switch (x->kind) {
        case EX_CALL: {
            if (x->as.call_.ctor) return ov_csum_ctor_fresh(x, NULL);
            /* Not any call: a getter would hand over a node a global holds. */
            const Binding *fb = (!x->as.call_.fn_expr && call_dispatch_is_static(x))
                                    ? x->as.call_.fn_binding : NULL;
            return fb && fb->owned_returns_fresh_sum && ov_csum_def(&x->type);
        }
        case EX_IF:
            return x->as.if_.else_or_null && ov_csum_fresh(x->as.if_.then_, d + 1) &&
                   ov_csum_fresh(x->as.if_.else_or_null, d + 1);
        case EX_LET: case EX_LETREC: {
            const Expr *b = ov_peel(x->as.let_.body);
            if (b && b->kind == EX_CALL && b->as.call_.ctor && ov_csum_ctor_fresh(b, x))
                return true;
            if (x->kind == EX_LET) return ov_csum_let_fresh(x, d);
            return ov_csum_fresh(x->as.let_.body, d + 1);
        }
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            return nv > 0 && ov_csum_fresh(x->as.do_.items[nv - 1], d + 1);
        }
        default:
            return false;
    }
}

/* Why the local read `x` cannot be moved into a place, or NULL. */
static const char *ov_csum_local_why(const Expr *x) {
    const Binding *vb = (x && x->kind == EX_VAR) ? x->as.var.binding : NULL;
    if (!vb) return "it is not one it can own";
    if (vb->is_global) return "it is a global's, which keeps it";
    if (vb->is_param) return "it is a parameter, which the caller still owns";
    if (vb->is_borrow) return "it is a borrowed view, owned elsewhere";
    return NULL;
}

static void ov_csum_move(const Expr *x) {
    Binding *vb = (Binding *)x->as.var.binding;
    OV_MOVED(vb);
    binding_mark_moved(vb, x->span);
}

/* P7 R1: what a carrier sum value is to a place that would own it: 0 one
 * nothing else holds (ov_csum_fresh); 1 a constructor whose containers are
 * fresh or the locals locs[0..*nl), or a local of the sum (locs[0]) -- each
 * to be moved; -1 not one it can own (*why). */
static int ov_csum_value_kind(const Expr *value, const Expr **locs, uint32_t *nl,
                              const char **why) {
    *nl = 0;
    *why = "it is not one it can own";
    if (ov_csum_fresh(value, 0)) return 0;
    const Expr *c = ov_peel(value);
    const Expr *lt = NULL;
    if (c && c->kind == EX_LET) {   /* the interpreter's argument `let` */
        lt = c;
        c = ov_peel(c->as.let_.body);
    }
    if (c && c->kind == EX_VAR) {
        const char *w = ov_csum_local_why(c);
        if (w) { *why = w; return -1; }
        locs[(*nl)++] = c;
        return 1;
    }
    if (!c || c->kind != EX_CALL || !c->as.call_.ctor) return -1;
    const CtorDef *cd = c->as.call_.ctor;
    /* A closure: fresh, or a local moved (a `defn` parameter consumed), as
     * a closure place's `set!` takes one (ov_closure_owner_refusal). */
    for (uint32_t i = 0; i < c->as.call_.n_args && i < cd->n_fields; i++) {
        if (!ov_csum_arg_closure(c, i) || ov_csum_arg_fresh_fn(c->as.call_.args[i], lt))
            continue;
        const char *w = ov_closure_owner_refusal(
            (Expr *)ov_csum_arg_value(c->as.call_.args[i], lt));
        if (w) { *why = w; return -1; }
    }
    for (uint32_t i = 0; i < c->as.call_.n_args && i < cd->n_fields; i++) {
        if (!ov_csum_arg_container(c, i)) continue;
        if (ov_csum_arg_fresh(c->as.call_.args[i], lt)) continue;
        const Expr *x = ov_peel(c->as.call_.args[i]);
        for (uint32_t j = 0; lt && x && x->kind == EX_VAR && j < lt->as.let_.n; j++)
            if (lt->as.let_.bindings[j].binding == x->as.var.binding) {
                x = ov_peel(lt->as.let_.bindings[j].init);
                break;
            }
        const char *w = ov_csum_local_why(x);
        if (w) { *why = w; return -1; }
        for (uint32_t j = 0; j < *nl; j++)
            if (locs[j]->as.var.binding == x->as.var.binding) {
                *why = "it holds one local's container twice";
                return -1;
            }
        if (*nl == 16) return -1;
        locs[(*nl)++] = x;
    }
    /* A struct of containers: its constructor, written here, whose
     * containers are fresh or locals (moved) -- the interpreter binds each
     * constructor's arguments in a `let` of its own. */
    for (uint32_t i = 0; i < c->as.call_.n_args && i < cd->n_fields; i++) {
        if (!ov_csum_arg_cstruct(c, i) || ov_csum_arg_cstruct_fresh(c, i, lt)) continue;
        const AdtDef *sd = ov_byval_struct(&c->as.call_.args[i]->type);
        const Expr *sc = ov_peel(ov_csum_arg_value(c->as.call_.args[i], lt));
        const Expr *slt = NULL;
        if (sc && sc->kind == EX_LET) {
            slt = sc;
            sc = ov_peel(sc->as.let_.body);
        }
        if (!sc || sc->kind != EX_CALL || !sc->as.call_.ctor || sc->type.kind != TY_ADT ||
            sc->type.as.adt_.def != sd || sc->as.call_.n_args != sd->ctors[0]->n_fields) {
            *why = "its struct of containers is not built there, by its constructor, over "
                   "fresh containers and closures or locals";
            return -1;
        }
        for (uint32_t k = 0; k < sc->as.call_.n_args; k++) {
            /* (a closure: fresh, or a local moved, as the sum's own) */
            if (ov_struct_closure_field(sd, k) &&
                ov_csum_type_closure(sd->ctors[0]->fields[k].full_type)) {
                if (ov_csum_arg_fresh_fn(sc->as.call_.args[k], slt)) continue;
                const char *w = ov_closure_owner_refusal(
                    (Expr *)ov_csum_arg_value(sc->as.call_.args[k], slt));
                if (w) { *why = w; return -1; }
                continue;
            }
            OvKind kk;
            if (!ov_struct_field_container(sd, k, &kk)) continue;
            if (ov_csum_arg_fresh(sc->as.call_.args[k], slt)) continue;
            const Expr *x = ov_peel(sc->as.call_.args[k]);
            for (uint32_t j = 0; slt && x && x->kind == EX_VAR && j < slt->as.let_.n; j++)
                if (slt->as.let_.bindings[j].binding == x->as.var.binding) {
                    x = ov_peel(slt->as.let_.bindings[j].init);
                    break;
                }
            for (uint32_t j = 0; lt && x && x->kind == EX_VAR && j < lt->as.let_.n; j++)
                if (lt->as.let_.bindings[j].binding == x->as.var.binding) {
                    x = ov_peel(lt->as.let_.bindings[j].init);
                    break;
                }
            if (x && x->kind != EX_VAR && ov_fresh(x, 0)) continue;
            const char *w = ov_csum_local_why(x);
            if (w) { *why = w; return -1; }
            for (uint32_t j = 0; j < *nl; j++)
                if (locs[j]->as.var.binding == x->as.var.binding) {
                    *why = "it holds one local's container twice";
                    return -1;
                }
            if (*nl == 16) return -1;
            locs[(*nl)++] = x;
        }
    }
    return 1;
}

/* P7 R1: a carrier sum place's new value -- a constructor whose containers
 * are fresh or locals (moved), or a local of the sum (moved): why not, or
 * NULL (and the locals are moved). */
static const char *ov_csum_value_why(const Expr *value) {
    const Expr *locs[16];
    uint32_t nl = 0;
    const char *why = NULL;
    if (ov_csum_value_kind(value, locs, &nl, &why) < 0) return why;
    for (uint32_t j = 0; j < nl; j++) ov_csum_move(locs[j]);
    return NULL;
}

static bool ov_csum_place_value_ok(const Binding *g, const Expr *value) {
    const char *gn = g->name ? g->name->name : "?";
    const Expr *c = ov_peel(value);
    if (c && c->kind == EX_VAR && c->as.var.binding &&
        ov_sym_is(c->as.var.binding->name, "__ov_place_new"))
        return true;
    const char *why = ov_csum_value_why(value);
    if (!why) return true;
    experiment_warn_if_used("owned-containers");
    diag_emit_with_code(DIAG_ERROR, value->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                        "'%s' is a `^mut` global that owns the containers and closures its "
                        "constructor holds -- `set!` frees the ones it replaces -- so its "
                        "new value must be a constructor whose containers and closures are "
                        "fresh or locals (moved), or a local (moved), but %s "
                        "(owned-containers-plan P7)",
                        gn, why);
    return false;
}

/* `(do (match OLD (C1 __ov_cs_0 _) (do FREE(__ov_cs_0) 0) (C2) 0 ...)
 *      (tur-owned-node-release OLD) 0)`: free the containers the old node's
 * constructor holds, then the node.  A closure goes through the place `id`'s
 * replace, `(tur-owned-place-replace ID __ov_cs_1 1)`, which drops it at
 * once when no call through the place is running -- this free runs only
 * then, or parked until then -- and parks it otherwise (a struct place's
 * sum field). */
static Form *ov_csum_free_named(Elab *e, const Type *t, const char *old, int64_t id, Span sp) {
    Arena *a = e->arena;
    const AdtDef *def = ov_csum_def(t);
    if (!def) return form_int(a, sp, 0);
    uint32_t nm_items = 2 + 2 * def->n_ctors;
    Form **m_i = (Form **)arena_alloc(a, nm_items * sizeof(Form *));
    m_i[0] = form_sym(a, sp, intern_cstr(e->st, "match"));
    m_i[1] = form_sym(a, sp, intern_cstr(e->st, old));
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        Form **pat = (Form **)arena_alloc(a, (c->n_fields + 1) * sizeof(Form *));
        Form **body = (Form **)arena_alloc(a, (c->n_fields + 2) * sizeof(Form *));
        uint32_t nbody = 0;
        body[nbody++] = form_sym(a, sp, intern_cstr(e->st, "do"));
        pat[0] = form_sym(a, sp, intern_cstr(e->st, c->name));
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            Type fty = ov_csum_field_type(t, c, fi);
            if (ov_csum_type_closure(&fty)) {
                free_struct_app_type(fty);
                char *nm = (char *)arena_alloc(a, 24);
                snprintf(nm, 24, "__ov_cs_%u", fi);
                pat[fi + 1] = form_sym(a, sp, intern_cstr(e->st, nm));
                Form *rep_i[4] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-replace")),
                                   form_int(a, sp, id),
                                   form_sym(a, sp, intern_cstr(e->st, nm)),
                                   form_int(a, sp, 1) };
                body[nbody++] = form_list(a, sp, rep_i, 4);
                continue;
            }
            if (ov_csum_type_cstruct(&fty)) {
                /* a struct of containers: each container, read through the
                 * binder (a copy of the struct, sharing them), freed by its
                 * type's free --
                 *   (let [__ov_csl_FI_LI (. __ov_cs_FI f)] FREE(__ov_csl_FI_LI))
                 * -- then its box, when it has one, as a plain struct's */
                const AdtDef *sd = ov_byval_struct(&fty);
                char *nm = (char *)arena_alloc(a, 24);
                snprintf(nm, 24, "__ov_cs_%u", fi);
                const Symbol *bsym = intern_cstr(e->st, nm);
                pat[fi + 1] = form_sym(a, sp, (Symbol *)bsym);
                OvLeaf ls[OV_MAX_LEAVES];
                uint32_t nls = ov_struct_leaves(sd, ls);
                Form **sub = (Form **)arena_alloc(a, (nls + 3) * sizeof(Form *));
                uint32_t nsub = 0;
                sub[nsub++] = form_sym(a, sp, intern_cstr(e->st, "do"));
                for (uint32_t li = 0; li < nls; li++) {
                    if (ls[li].cl && ls[li].n == 1) {
                        /* a closure: through the place's replace, as one
                         * the sum holds itself --
                         *   (tur-owned-place-replace ID (. __ov_cs_FI f) 1) */
                        Form *rp_i[4] = {
                            form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-replace")),
                            form_int(a, sp, id), ov_leaf_form(e, sd, &ls[li], bsym, sp),
                            form_int(a, sp, 1) };
                        sub[nsub++] = form_list(a, sp, rp_i, 4);
                        continue;
                    }
                    if (!ls[li].type || ls[li].cl || ls[li].opt || ls[li].csum) continue;
                    char *ln = (char *)arena_alloc(a, 32);
                    snprintf(ln, 32, "__ov_csl_%u_%u", fi, li);
                    OvKind k = OC_NONE;
                    bool lcl = false;
                    (void)ov_drop_eligible(ls[li].type, &k, &lcl);
                    Form *lb_i[2] = { form_sym(a, sp, intern_cstr(e->st, ln)),
                                      ov_leaf_form(e, sd, &ls[li], bsym, sp) };
                    Form *let_i[3] = {
                        form_sym(a, sp, intern_cstr(e->st, "let")), form_vec(a, sp, lb_i, 2),
                        ov_drop_form(e, ov_sym_target, intern_cstr(e->st, ln)->name, k,
                                     ov_type_elem_closures(ls[li].type),
                                     ov_elem_desc(ls[li].type),
                                     ov_mm_boxed_vals(ls[li].type), sp) };
                    sub[nsub++] = form_list(a, sp, let_i, 3);
                }
                if (ov_csum_field_boxed(t, def, &fty) &&
                    !(g_ov_csum_free_local && adt_field_is_ros_pointer_box(def, &fty))) {
                    Form *ref_i[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                                       form_sym(a, sp, intern_cstr(e->st, old)) };
                    Form *w_i[4] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-field-word")),
                                     form_list(a, sp, ref_i, 2),
                                     form_int(a, sp, (int64_t)ci),
                                     form_int(a, sp, (int64_t)fi) };
                    Form *rel_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-box-release")),
                                       form_list(a, sp, w_i, 4) };
                    sub[nsub++] = form_list(a, sp, rel_i, 2);
                }
                sub[nsub++] = form_int(a, sp, 0);
                body[nbody++] = form_list(a, sp, sub, nsub);
                free_struct_app_type(fty);
                continue;
            }
            if (ov_csum_field_boxed(t, def, &fty)) {
                /* a plain struct's box: its word, read out of OLD (a binder
                 * would take a copy of the struct, not the box) */
                free_struct_app_type(fty);
                pat[fi + 1] = form_sym(a, sp, intern_cstr(e->st, "_"));
                /* lent, not read: a node is a move type, released below */
                Form *ref_i[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                                   form_sym(a, sp, intern_cstr(e->st, old)) };
                Form *w_i[4] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-field-word")),
                                 form_list(a, sp, ref_i, 2),
                                 form_int(a, sp, (int64_t)ci),
                                 form_int(a, sp, (int64_t)fi) };
                Form *rel_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-box-release")),
                                   form_list(a, sp, w_i, 4) };
                body[nbody++] = form_list(a, sp, rel_i, 2);
                continue;
            }
            if (!ov_csum_type_container(&fty)) {
                free_struct_app_type(fty);
                pat[fi + 1] = form_sym(a, sp, intern_cstr(e->st, "_"));
                continue;
            }
            char *nm = (char *)arena_alloc(a, 24);
            snprintf(nm, 24, "__ov_cs_%u", fi);
            pat[fi + 1] = form_sym(a, sp, intern_cstr(e->st, nm));
            const Type *ft = &fty;
            OvKind k = OC_NONE;
            bool cl = false;
            (void)ov_drop_eligible(ft, &k, &cl);
            Type val, key;
            memset(&val, 0, sizeof val);
            memset(&key, 0, sizeof key);
            (void)ov_container_kind(ft, &val, &key);
            cl = ov_owning_type(&val);
            body[nbody++] = ov_drop_form(e, ov_sym_target, nm, k, cl, ov_elem_desc(ft),
                                         ov_mm_boxed_vals(ft), sp);
            free_struct_app_type(fty);
        }
        body[nbody++] = form_int(a, sp, 0);
        m_i[2 + 2 * ci] = form_list(a, sp, pat, c->n_fields + 1);
        m_i[3 + 2 * ci] = form_list(a, sp, body, nbody);
    }
    if (!ov_csum_is_node(t)) return form_list(a, sp, m_i, nm_items);
    Form *rel_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-node-release")),
                       form_sym(a, sp, intern_cstr(e->st, old)) };
    Form *do_i[4] = { form_sym(a, sp, intern_cstr(e->st, "do")),
                      form_list(a, sp, m_i, nm_items),
                      form_list(a, sp, rel_i, 2),
                      form_int(a, sp, 0) };
    return form_list(a, sp, do_i, 4);
}

/* P7: whether the sum of containers OLD (of type `t`) is NEW -- what a
 * struct place's new value hands back of its own, at any of its sum
 * fields.  A node (a defdata) is the same when its word is.  A by-value
 * `(Result C E)` holds its containers itself: it is the same when the first
 * container of OLD's constructor is NEW's, and an arm without one has
 * nothing to free (true).  The containers are matched out rather than the
 * sum handed to `tur-owned-same?` whole, whose type-variable parameter would
 * box a by-value one.  A node's OLD and NEW are reads (field paths), not
 * locals: a node is a move type, and the call would move a local out from
 * under the free that follows.
 *   (match OLD (C1 __ov_ca _) (match NEW (C1 __ov_cb _) (tur-owned-same? __ov_ca __ov_cb)
 *                                        (C2) false)
 *              (C2) true) */
static Form *ov_csum_same_form(Elab *e, const Type *t, Form *old, Form *nw, Span sp) {
    Arena *a = e->arena;
    const AdtDef *def = ov_csum_def(t);
    if (!def) return form_bool(a, sp, false);
    if (ov_csum_is_node(t)) {
        Form *same_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-same?")), old, nw };
        return form_list(a, sp, same_i, 3);
    }
    /* Each constructor's pattern binding its first container as `nm`; an
     * arm with none compares its first struct box instead (box[ci]). */
    uint32_t nci = def->n_ctors;
    int32_t *first = (int32_t *)arena_alloc(a, nci * sizeof(int32_t));
    int32_t *box = (int32_t *)arena_alloc(a, nci * sizeof(int32_t));
    /* (a struct of containers compares its first container: leaf[ci]) */
    const char **leaf = (const char **)arena_alloc(a, nci * sizeof(const char *));
    for (uint32_t ci = 0; ci < nci; ci++) {
        first[ci] = -1;
        box[ci] = -1;
        leaf[ci] = NULL;
        const CtorDef *c = def->ctors[ci];
        for (uint32_t fi = 0; fi < c->n_fields && first[ci] < 0; fi++) {
            Type fty = ov_csum_field_type(t, c, fi);
            if (ov_csum_type_owner(&fty)) {
                first[ci] = (int32_t)fi;
            } else if (ov_csum_type_cstruct(&fty)) {
                const AdtDef *sd = ov_byval_struct(&fty);
                for (uint32_t sf = 0; sf < sd->ctors[0]->n_fields && !leaf[ci]; sf++)
                    if (ov_cstruct_owner_field(sd, sf))
                        leaf[ci] = sd->ctors[0]->fields[sf].name;
                if (leaf[ci]) first[ci] = (int32_t)fi;
            } else if (box[ci] < 0 && ov_csum_field_boxed(t, def, &fty)) {
                box[ci] = (int32_t)fi;
            }
            free_struct_app_type(fty);
        }
    }
    Form **outer = (Form **)arena_alloc(a, (2 + 2 * nci) * sizeof(Form *));
    outer[0] = form_sym(a, sp, intern_cstr(e->st, "match"));
    outer[1] = old;
    for (uint32_t ci = 0; ci < nci; ci++) {
        const CtorDef *c = def->ctors[ci];
        Form **pa =(Form **)arena_alloc(a, (c->n_fields + 1) * sizeof(Form *));
        pa[0] = form_sym(a, sp, intern_cstr(e->st, c->name));
        for (uint32_t fi = 0; fi < c->n_fields; fi++)
            pa[fi + 1] = form_sym(a, sp, intern_cstr(e->st, (int32_t)fi == first[ci]
                                                             ? "__ov_ca" : "_"));
        outer[2 + 2 * ci] = form_list(a, sp, pa, c->n_fields + 1);
        if (first[ci] < 0 && box[ci] >= 0) {
            /* No container: the same value holds the same struct box, and a
             * new constructor boxes a copy.  The word is 0 unless the sum is
             * constructor ci (tur-owned-sum-field-word's tag check). */
            Form *wd[2];
            Form *sides[2] = { old, nw };
            for (int k = 0; k < 2; k++) {
                Form *ref_i[2] = { form_sym(a, sp, intern_cstr(e->st, "&")), sides[k] };
                Form *w_i[4] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-field-word")),
                                 form_list(a, sp, ref_i, 2), form_int(a, sp, (int64_t)ci),
                                 form_int(a, sp, (int64_t)box[ci]) };
                wd[k] = form_list(a, sp, w_i, 4);
            }
            Form *eq_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")), wd[0], wd[1] };
            outer[3 + 2 * ci] = form_list(a, sp, eq_i, 3);
            continue;
        }
        if (first[ci] < 0) {
            outer[3 + 2 * ci] = form_bool(a, sp, true);
            continue;
        }
        Form **inner = (Form **)arena_alloc(a, (2 + 2 * nci) * sizeof(Form *));
        inner[0] = form_sym(a, sp, intern_cstr(e->st, "match"));
        inner[1] = nw;
        for (uint32_t cj = 0; cj < nci; cj++) {
            const CtorDef *d = def->ctors[cj];
            Form **pb = (Form **)arena_alloc(a, (d->n_fields + 1) * sizeof(Form *));
            pb[0] = form_sym(a, sp, intern_cstr(e->st, d->name));
            for (uint32_t fi = 0; fi < d->n_fields; fi++)
                pb[fi + 1] = form_sym(a, sp, intern_cstr(e->st, cj == ci && (int32_t)fi == first[ci]
                                                                 ? "__ov_cb" : "_"));
            inner[2 + 2 * cj] = form_list(a, sp, pb, d->n_fields + 1);
            if (cj == ci) {
                Form *ca = form_sym(a, sp, intern_cstr(e->st, "__ov_ca"));
                Form *cb = form_sym(a, sp, intern_cstr(e->st, "__ov_cb"));
                if (leaf[ci]) {
                    Form *ga[3] = { form_sym(a, sp, intern_cstr(e->st, ".")), ca,
                                    form_sym(a, sp, intern_cstr(e->st, leaf[ci])) };
                    Form *gb[3] = { form_sym(a, sp, intern_cstr(e->st, ".")), cb,
                                    form_sym(a, sp, intern_cstr(e->st, leaf[ci])) };
                    ca = form_list(a, sp, ga, 3);
                    cb = form_list(a, sp, gb, 3);
                }
                Form *same_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-same?")), ca, cb };
                inner[3 + 2 * cj] = form_list(a, sp, same_i, 3);
            } else {
                inner[3 + 2 * cj] = form_bool(a, sp, false);
            }
        }
        outer[3 + 2 * ci] = form_list(a, sp, inner, 2 + 2 * nci);
    }
    return form_list(a, sp, outer, 2 + 2 * nci);
}

/* ---- P7: a deep sum place (OV_DSUM_PLACE) ----
 *
 * `(def ^mut stack : L (Nil))` of `(defdata L (Cons (Vec int) L) (Nil))`: a
 * carrier sum that holds itself -- a list, a tree -- or another carrier sum
 * of containers, which ov_csum_def leaves out (its free has to follow the
 * nodes).  The free is stdlib/vec.tur's tur-owned-sum-walk, driven by a
 * table of the type that the backend folds `tur-owned-sum-table` to (the
 * codes of ov_dsum_code): each node's containers, plain structs' boxes and
 * nodes, then the node itself -- except what the new value still holds.  So
 * a `set!` may push onto the old value, `(Cons v stack)` (the walk frees
 * nothing when the old value sits within the push's depth of the new one),
 * and pop it, `(match stack (Cons v r) r (Nil) (Nil))` (the walk stops at
 * the new value), as well as replace it.  R1 (ov_ds_tail) lets the new
 * value take nothing else of the old one; R2 takes each `match` binder of a
 * node or a container of it for the place, so nothing keeps one. */

#define OV_DS_SELF  (-5)
#define OV_DS_OTHER (-6)
#define OV_DS_BAD   INT64_MIN

static bool ov_dsum_walkable(const AdtDef *d, const AdtDef **path, int depth);

/* The walk's code for field `fi` of constructor `ci` of the node def `d`: a
 * container's descriptor (> 0, tur-owned-drop-word's), -2 a plain struct's
 * box, -5 a node of `d` itself, -6 a node of another def the walk frees by
 * its own table (*sub), 0 a value the walk leaves alone -- or OV_DS_BAD, one
 * it cannot free (a closure, a struct that owns, a by-value sum, a def that
 * holds `d` back). */
static int64_t ov_dsum_code(const AdtDef *d, uint32_t ci, uint32_t fi, const AdtDef **sub,
                            const AdtDef **path, int depth) {
    const CtorField *f = &d->ctors[ci]->fields[fi];
    if (sub) *sub = NULL;
    /* (a drop-glued struct is erased to its word too: not a node) */
    if (f->erased_adt && adt_is_byvalue_product(f->erased_adt)) return OV_DS_BAD;
    if (f->erased_adt) {
        if (f->erased_adt == d) return OV_DS_SELF;
        /* A def that reaches no container is not unique: its nodes may be
         * shared, so the walk leaves them (as a `set!` always has) -- unless
         * a closure is in them, which would leak. */
        if (!ov_def_reaches_container(f->erased_adt)) {
            const AdtDef *p2[8];
            return ov_reaches_sum_closure_d(f->erased_adt, NULL, 0, true, p2, 0) ? OV_DS_BAD
                                                                                 : 0;
        }
        if (!ov_dsum_walkable(f->erased_adt, path, depth + 1)) return OV_DS_BAD;
        if (sub) *sub = f->erased_adt;
        return OV_DS_OTHER;
    }
    if (f->drop_inner_def) return OV_DS_BAD;
    Type tt = type_adt((AdtDef *)d);
    Type ft = ov_csum_field_type(&tt, d->ctors[ci], fi);
    int64_t code = OV_DS_BAD;
    if (ov_scalar_kind(ft.kind)) {
        code = 0;
    } else if (ov_csum_type_container(&ft)) {
        int64_t ds = ov_container_desc(&ft, 0);
        if (ds > 0) code = ds;
    } else if (ov_csum_type_plain_struct(&ft)) {
        code = -2;   /* (a node holds its struct fields in boxes of their own) */
    }
    free_struct_app_type(ft);
    return code;
}

/* Every field of the node def `d` has a code the walk frees by; `path`
 * holds the defs that hold `d` (one that holds `d` back has none). */
static bool ov_dsum_walkable(const AdtDef *d, const AdtDef **path, int depth) {
    if (!d || depth >= 8 || d->n_type_params != 0 || d->is_heap || d->is_opaque ||
        d->has_result_types || d->is_refined || !d->ctors || d->n_ctors == 0 ||
        adt_is_byvalue_product(d))
        return false;
    for (int i = 0; i < depth; i++)
        if (path[i] == d) return false;
    path[depth] = d;
    for (uint32_t ci = 0; ci < d->n_ctors; ci++) {
        if (!d->ctors[ci]) return false;
        for (uint32_t fi = 0; fi < d->ctors[ci]->n_fields; fi++)
            if (ov_dsum_code(d, ci, fi, NULL, path, depth) == OV_DS_BAD) return false;
    }
    return true;
}

/* P7: a carrier sum a deep sum place may be (OV_DSUM_PLACE): a defdata of
 * two or more constructors on the int64 carrier, not generic, that reaches
 * a container and that ov_csum_def leaves out -- it holds itself, or another
 * such sum -- with every field one the walk frees (ov_dsum_code). */
static bool ov_dsum_gen_walkable(const Type *t);
static const AdtDef *ov_dsum_gen_head(const Type *t, Type *args, uint8_t *n);

static const AdtDef *ov_dsum_def(const Type *t) {
    if (t && t->kind == TY_APP) {
        Type args[16];
        uint8_t n = 0;
        const AdtDef *gd = ov_dsum_gen_head(t, args, &n);
        return (gd && ov_dsum_gen_walkable(t)) ? gd : NULL;
    }
    if (!t || t->kind != TY_ADT || !t->as.adt_.def) return NULL;
    const AdtDef *d = t->as.adt_.def;
    if (d->n_ctors < 2 || !ov_def_reaches_container(d) || ov_csum_def(t)) return NULL;
    const AdtDef *path[8];
    return ov_dsum_walkable(d, path, 0) ? d : NULL;
}

/* P5/P7: a deep sum's node a Vec or MutableMap owns as its element,
 * `(Vec Expr)` of `(defdata Expr (Num int) (Add (Vec Expr)))`: a
 * non-generic deep sum (ov_dsum_def).  The container frees each node it
 * holds by the walk (kind 6 of a descriptor), a push moves one in (R1: a
 * constructor over fresh parts, a call that builds one, or a local), and a
 * read of one borrows (R2).  A def that holds a container of its own nodes
 * asks this of itself on the way (its field's descriptor needs its glue);
 * the answer it is computing is assumed, so the question terminates. */
#define OV_DSUM_ELEM_DEPTH 8
static const AdtDef *g_ov_dsum_visiting[OV_DSUM_ELEM_DEPTH];
static int g_ov_dsum_nv;
static bool ov_dsum_elem(const Type *t) {
    if (!t || t->kind != TY_ADT || !t->as.adt_.def) return false;
    const AdtDef *d = t->as.adt_.def;
    if (d->n_ctors < 2 || d->n_type_params != 0 || d->is_heap || d->is_opaque ||
        d->has_result_types || d->is_refined || adt_is_byvalue_product(d))
        return false;
    for (int i = 0; i < g_ov_dsum_nv; i++)
        if (g_ov_dsum_visiting[i] == d) return true;
    if (g_ov_dsum_nv >= OV_DSUM_ELEM_DEPTH) return false;
    g_ov_dsum_visiting[g_ov_dsum_nv++] = d;
    bool r = ov_dsum_def(t) != NULL;
    g_ov_dsum_nv--;
    return r;
}

/* P7: a generic deep sum -- an application of a generic defdata on the int64
 * carrier (its node a monomorph, `tur_adt_Stk__Vec__int`, laid out word for
 * word as the def's own), not a by-value one, a Result or an Option -- its
 * type arguments in args[0..*n). */
static const AdtDef *ov_dsum_gen_head(const Type *t, Type *args, uint8_t *n) {
    *n = 0;
    AdtDef *def = NULL;
    if (!t || t->kind != TY_APP || !type_extract_adt_app(t, &def, args, n) || !def ||
        !def->name || *n == 0 || *n != def->n_type_params)
        return NULL;
    if (strcmp(def->name, "Result") == 0 || strcmp(def->name, "Option") == 0) return NULL;
    if (def->n_ctors < 2 || !def->ctors || def->is_heap || def->is_opaque ||
        def->has_result_types || def->is_refined || adt_app_is_byvalue_product(*t))
        return NULL;
    for (uint8_t i = 0; i < *n; i++)
        if (args[i].kind == TY_TYVAR || args[i].kind == TY_UNKNOWN) return NULL;
    return def;
}

/* The code of a non-generic def's node `sd` the walk meets (in a generic
 * node, or as a generic node's argument): -6 with *sub, 0 for one that
 * reaches no container and holds no closure, else OV_DS_BAD. */
static int64_t ov_dsum_other_code(const AdtDef *sd, const AdtDef **sub) {
    if (!sd || sd->n_type_params != 0 || adt_is_byvalue_product(sd)) return OV_DS_BAD;
    if (!ov_def_reaches_container(sd)) {
        const AdtDef *p2[8];
        return ov_reaches_sum_closure_d(sd, NULL, 0, true, p2, 0) ? OV_DS_BAD : 0;
    }
    const AdtDef *path[8];
    if (!ov_dsum_walkable(sd, path, 0)) return OV_DS_BAD;
    if (sub) *sub = sd;
    return OV_DS_OTHER;
}

/* The walk's code for field `fi` of constructor `ci` of the generic node
 * `t` (def `d`, type arguments `args`), by the field's type with the
 * arguments put in: -5 for `t` itself (a field of another application of
 * the def -- polymorphic recursion -- is no node of this table), a
 * container's descriptor, 0 a scalar, -6 a non-generic deep sum's node. */
static int64_t ov_dsum_gen_code(const Type *t, const AdtDef *d, const Type *args, uint32_t ci,
                                uint32_t fi, const AdtDef **sub) {
    const CtorField *f = &d->ctors[ci]->fields[fi];
    if (sub) *sub = NULL;
    if (!f->full_type) {
        if (f->drop_inner_def) return OV_DS_BAD;
        if (f->erased_adt) return ov_dsum_other_code(f->erased_adt, sub);
        return ov_scalar_kind(f->kind) ? 0 : OV_DS_BAD;
    }
    Type ft = substitute_adt_app_type_owned(f->full_type, d, args);
    int64_t code = OV_DS_BAD;
    if (type_eq(ft, *t)) {
        code = OV_DS_SELF;
    } else if (ov_scalar_kind(ft.kind)) {
        code = 0;
    } else if (ov_csum_type_container(&ft)) {
        int64_t ds = ov_container_desc(&ft, 0);
        if (ds > 0) code = ds;
    } else if (ft.kind == TY_ADT && ft.as.adt_.def) {
        code = ov_dsum_other_code(ft.as.adt_.def, sub);
    }
    free_struct_app_type(ft);
    return code;
}

/* Every field of the generic node `t` has a code, and one of them frees
 * something (a container, or another def's nodes). */
static bool ov_dsum_gen_walkable(const Type *t) {
    Type args[16];
    uint8_t n = 0;
    const AdtDef *d = ov_dsum_gen_head(t, args, &n);
    if (!d) return false;
    bool any = false;
    for (uint32_t ci = 0; ci < d->n_ctors; ci++) {
        if (!d->ctors[ci]) return false;
        for (uint32_t fi = 0; fi < d->ctors[ci]->n_fields; fi++) {
            int64_t c = ov_dsum_gen_code(t, d, args, ci, fi, NULL);
            if (c == OV_DS_BAD) return false;
            if (c > 0 || c == OV_DS_OTHER) any = true;
        }
    }
    return any;
}

bool owned_dsum_walkable(const AdtDef *d);
int64_t owned_dsum_field_code(const AdtDef *d, uint32_t ci, uint32_t fi, const AdtDef **sub);

/* For the backend: a deep sum type `t` (a def's, or a generic one's
 * application) has a table, and the code of its field `fi` of constructor
 * `ci`, with a non-generic other def's in *sub. */
bool owned_dsum_type_walkable(const Type *t) {
    if (t && t->kind == TY_APP) return ov_dsum_gen_walkable(t);
    return t && t->kind == TY_ADT && t->as.adt_.def && owned_dsum_walkable(t->as.adt_.def);
}

int64_t owned_dsum_type_field_code(const Type *t, uint32_t ci, uint32_t fi, const AdtDef **sub) {
    *sub = NULL;
    if (t && t->kind == TY_ADT) return owned_dsum_field_code(t->as.adt_.def, ci, fi, sub);
    Type args[16];
    uint8_t n = 0;
    const AdtDef *d = ov_dsum_gen_head(t, args, &n);
    if (!d || ci >= d->n_ctors || !d->ctors[ci] || fi >= d->ctors[ci]->n_fields) return 0;
    int64_t c = ov_dsum_gen_code(t, d, args, ci, fi, sub);
    return c == OV_DS_BAD ? 0 : c;
}

/* P7: for the table the backend folds `tur-owned-sum-table` to -- whether
 * the node def `d` has one, and the code of field `fi` of constructor `ci`
 * (ov_dsum_code), with the other def's in *sub. */
bool owned_dsum_walkable(const AdtDef *d) {
    const AdtDef *path[8];
    return ov_dsum_walkable(d, path, 0);
}

int64_t owned_dsum_field_code(const AdtDef *d, uint32_t ci, uint32_t fi, const AdtDef **sub) {
    *sub = NULL;
    if (!d || ci >= d->n_ctors || !d->ctors[ci] || fi >= d->ctors[ci]->n_fields) return 0;
    const AdtDef *path[8];
    path[0] = d;
    int64_t c = ov_dsum_code(d, ci, fi, sub, path, 0);
    return c == OV_DS_BAD ? 0 : c;
}

/* P7: a `^thread-local` deep sum place that drops: its type, or NULL. */
const Type *owned_place_exit_dsum(const Binding *b) {
    if (!ov_place_exit_drops(b) || b->owned_place_kind != OV_DSUM_PLACE) return NULL;
    return ov_dsum_def(&b->type) ? &b->type : NULL;
}

/* A `match` binder R2 takes for a deep sum place in its arm: a node that
 * reaches a container (the list's rest, a subtree, a sum of containers in a
 * node), or a container. */
static bool ov_dsum_binder_type(const Type *t) {
    if (!t) return false;
    if (t->kind == TY_APP && ov_dsum_def(t)) return true;
    if (t->kind == TY_ADT && t->as.adt_.def && !adt_is_byvalue_product(t->as.adt_.def) &&
        t->as.adt_.def->n_ctors >= 1 && ov_def_reaches_container(t->as.adt_.def))
        return true;
    OvKind k;
    bool cl;
    return ov_drop_eligible(t, &k, &cl) && k != OC_NONE;
}

/* R1 of a deep sum value: what the new value takes of the place's old one. */
typedef struct {
    const Binding *g;                    /* the place (NULL: a value nothing holds) */
    bool           strict;               /* a local must be bound fresh in the value */
    const Binding *parts[OV_MAX_ALIAS];  /* `match` binders of the old value's nodes */
    uint32_t       np;
    const Binding *let_b[OV_MAX_ALIAS];  /* the value's own `let` locals... */
    const Expr    *let_i[OV_MAX_ALIAS];  /* ...and what they are bound to */
    uint32_t       nlet;
    const Expr    *locs[16];             /* locals moved into it */
    uint32_t       nl;
    int            depth;                /* how deep the old value is pushed */
    const char    *why;
} OvDs;

static bool ov_ds_is_g(const OvDs *s, const Expr *x) {
    x = ov_peel(x);
    return s->g && x && x->kind == EX_VAR && x->as.var.binding == s->g;
}

static bool ov_ds_part(const OvDs *s, const Expr *x) {
    x = ov_peel(x);
    if (!x || x->kind != EX_VAR) return false;
    for (uint32_t i = 0; i < s->np; i++)
        if (s->parts[i] == x->as.var.binding) return true;
    return false;
}

static const Expr *ov_ds_let_init(const OvDs *s, const Binding *b) {
    for (uint32_t i = s->nlet; i-- > 0;)
        if (s->let_b[i] == b) return s->let_i[i];
    return NULL;
}

static const char *const OV_DS_PART_WHY =
    "it puts a part of the global's own value in a new node -- a new value may "
    "hold the old one whole, pushed (`(Cons v g)`), or be a part of it on its "
    "own, popped (`(match g (Cons v r) r ...)`)";

static bool ov_ds_node(OvDs *s, const Expr *v, int d, int *gs);

/* The local `x` moved into the value: once, not a part of the old value --
 * and, strict, bound fresh by the value's own `let`.  `node`: it is a node
 * (else a container). */
static bool ov_ds_local(OvDs *s, const Expr *x, bool node, int d, int *gs) {
    if (ov_ds_part(s, x)) { s->why = OV_DS_PART_WHY; return false; }
    const char *w = ov_csum_local_why(x);
    if (w) { s->why = w; return false; }
    if (s->strict) {
        const Expr *init = ov_ds_let_init(s, x->as.var.binding);
        if (!init || !(node ? ov_ds_node(s, init, d, gs) : ov_fresh(init, 0))) {
            if (!s->why) s->why = "it holds a local not built fresh there";
            return false;
        }
        return true;
    }
    for (uint32_t j = 0; j < s->nl; j++)
        if (s->locs[j]->as.var.binding == x->as.var.binding) {
            s->why = "it holds one local twice";
            return false;
        }
    if (s->nl == 16) { s->why = "it moves too many locals into it"; return false; }
    s->locs[s->nl++] = x;
    return true;
}

/* A call that builds a new sum of type `t` on every path. */
static bool ov_ds_fresh_call(const Expr *c) {
    const Binding *fb = (c && c->kind == EX_CALL && !c->as.call_.ctor && !c->as.call_.fn_expr &&
                         call_dispatch_is_static(c))
                            ? c->as.call_.fn_binding : NULL;
    if (!fb || !(ov_dsum_def(&c->type) || ov_csum_def(&c->type))) return false;
    if (fb->owned_returns_fresh_sum) return true;
    /* P5: a deep sum built over the containers it was handed
     * (owned_sum_param_mask), each fresh here. */
    uint32_t m = fb->owned_sum_param_mask;
    if (!m || !ov_dsum_def(&c->type)) return false;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(m & (1u << i))) continue;
        if (i >= c->as.call_.n_args || !ov_fresh(c->as.call_.args[i], 0)) return false;
    }
    return true;
}

/* P5/P7: a node taken out of a container that owns its nodes (kind 6 of a
 * descriptor, ov_dsum_elem) -- `(vec-pop! trees)`: the caller's now. */
static bool ov_ds_take_call(const Expr *c) {
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || c->as.call_.ctor) return false;
    const Binding *fb = c->as.call_.fn_binding;
    return fb && fb->is_global && ov_take_op_name(ov_fn_name(fb)) && ov_dsum_elem(&c->type);
}

/* The constructor `c` builds a new node `d` levels below the value's top
 * (its arguments bound, maybe, by the interpreter's `let` `lt`): its
 * containers fresh or locals moved, its nodes built the same way, or the
 * old value itself -- a push, counted in *gs. */
static bool ov_ds_ctor(OvDs *s, const Expr *c, const Expr *lt, int d, int *gs) {
    const CtorDef *cd = c->as.call_.ctor;
    for (uint32_t i = 0; i < c->as.call_.n_args && i < cd->n_fields; i++) {
        const Expr *a = c->as.call_.args[i];
        const Expr *v = ov_peel(ov_csum_arg_value(a, lt));
        /* (a generic node's argument is erased to its word: its type is the
         * value's under the ascription) */
        const Type *at = &a->type;
        if (v && (at->kind == TY_INT || at->kind == TY_UNKNOWN || at->kind == TY_TYVAR))
            at = &v->type;
        if (ov_csum_type_container(at)) {
            if (ov_csum_arg_fresh(a, lt)) continue;
            if (!v || v->kind != EX_VAR) {
                s->why = "its containers are not fresh or locals";
                return false;
            }
            if (!ov_ds_local(s, v, false, d + 1, gs)) return false;
            continue;
        }
        if (cd->fields[i].erased_adt || ov_dsum_binder_type(at)) {
            if (!ov_ds_node(s, v, d + 1, gs)) return false;
        }
    }
    return true;
}

/* A node argument `d` levels below the value's top. */
static bool ov_ds_node(OvDs *s, const Expr *v, int d, int *gs) {
    v = ov_peel(v);
    if (!v || d > 64) { s->why = "it is not one it can own"; return false; }
    if (ov_ds_is_g(s, v)) {
        if (++*gs > 1) { s->why = "it holds the global's old value twice"; return false; }
        if (d > s->depth) s->depth = d;
        return true;
    }
    if (ov_ds_part(s, v)) { s->why = OV_DS_PART_WHY; return false; }
    switch (v->kind) {
        case EX_CALL:
            if (v->as.call_.ctor) return ov_ds_ctor(s, v, NULL, d, gs);
            if (ov_ds_fresh_call(v) || ov_ds_take_call(v)) return true;
            break;
        case EX_LET: {
            /* the interpreter's argument `let` around a constructor */
            const Expr *b = ov_peel(v->as.let_.body);
            if (b && b->kind == EX_CALL && b->as.call_.ctor) return ov_ds_ctor(s, b, v, d, gs);
            break;
        }
        case EX_VAR:
            return ov_ds_local(s, v, true, d, gs);
        default:
            break;
    }
    if (!s->why)
        s->why = "a node in it is not a constructor, a fresh local or a call that builds one";
    return false;
}

/* The value at a tail of the new value: the old value itself (kept), a part
 * of it (a pop), or a new node over fresh parts and maybe the old value (a
 * push). */
static bool ov_ds_tail(OvDs *s, const Expr *x, int k) {
    x = ov_peel(x);
    if (!x || k > 32) { s->why = "it is not one it can own"; return false; }
    if (ov_counted_wrapper(x)) return ov_ds_tail(s, x->as.do_.items[x->as.do_.n - 1], k + 1);
    if (ov_ds_is_g(s, x) || ov_ds_part(s, x)) return true;
    int gs = 0;
    switch (x->kind) {
        case EX_VAR:
            return ov_ds_local(s, x, true, 0, &gs);
        case EX_CALL:
            if (x->as.call_.ctor) return ov_ds_ctor(s, x, NULL, 0, &gs);
            if (ov_ds_fresh_call(x) || ov_ds_take_call(x)) return true;
            /* A call that builds one over the containers it is handed
             * (owned_sum_param_mask), each fresh or a local moved in --
             * `(sum-of v)`, as the constructor `(Sum v)` is. */
            if (!s->strict && !s->g && !x->as.call_.fn_expr && call_dispatch_is_static(x) &&
                x->as.call_.fn_binding && x->as.call_.fn_binding->owned_sum_param_mask &&
                ov_dsum_def(&x->type)) {
                uint32_t m = x->as.call_.fn_binding->owned_sum_param_mask;
                bool ok = true;
                for (uint32_t i = 0; i < 32 && ok; i++) {
                    if (!(m & (1u << i))) continue;
                    const Expr *a = i < x->as.call_.n_args ? x->as.call_.args[i] : NULL;
                    const Expr *pa = ov_peel(a);
                    if (!pa) { ok = false; break; }
                    if (ov_fresh(a, 0)) continue;
                    ok = pa->kind == EX_VAR && ov_is_container(&pa->type) &&
                         ov_ds_local(s, pa, false, 1, &gs);
                }
                if (ok) return true;
            }
            s->why = "it is a call of a function that does not build a new one on every path";
            return false;
        case EX_IF:
            if (!x->as.if_.else_or_null) break;
            return ov_ds_tail(s, x->as.if_.then_, k + 1) &&
                   ov_ds_tail(s, x->as.if_.else_or_null, k + 1);
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            if (nv == 0) break;
            return ov_ds_tail(s, x->as.do_.items[nv - 1], k + 1);
        }
        case EX_LET:
        case EX_LETREC: {
            const Expr *b = ov_peel(x->as.let_.body);
            if (b && b->kind == EX_CALL && b->as.call_.ctor) return ov_ds_ctor(s, b, x, 0, &gs);
            uint32_t saved = s->nlet;
            for (uint32_t i = 0; i < x->as.let_.n && s->nlet < OV_MAX_ALIAS; i++) {
                s->let_b[s->nlet] = x->as.let_.bindings[i].binding;
                s->let_i[s->nlet++] = x->as.let_.bindings[i].init;
            }
            bool ok = ov_ds_tail(s, x->as.let_.body, k + 1);
            s->nlet = saved;
            return ok;
        }
        case EX_MATCH: {
            const Expr *sc = x->as.match_.scrutinee;
            bool own = ov_ds_is_g(s, sc) || ov_ds_part(s, sc);
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const MatchPattern *pt = &x->as.match_.arms[i].pattern;
                uint32_t saved = s->np;
                if (own && pt->is_var && pt->var_binding && s->np < OV_MAX_ALIAS)
                    s->parts[s->np++] = pt->var_binding;
                for (uint32_t j = 0; own && pt->bindings && j < pt->n_bindings; j++)
                    if (pt->bindings[j] && ov_dsum_binder_type(&pt->bindings[j]->type) &&
                        s->np < OV_MAX_ALIAS)
                        s->parts[s->np++] = pt->bindings[j];
                bool ok = ov_ds_tail(s, x->as.match_.arms[i].body, k + 1);
                s->np = saved;
                if (!ok) return false;
            }
            return true;
        }
        default:
            break;
    }
    s->why = "it is not a constructor, a part of the global's value or a call that builds one";
    return false;
}

/* A deep sum value nothing else holds: a constructor over fresh parts, its
 * locals bound fresh in it, or a call that builds one (on every path). */
static bool ov_dsum_fresh(const Expr *x) {
    OvDs s;
    memset(&s, 0, sizeof s);
    s.strict = true;
    return ov_ds_tail(&s, x, 0);
}

/* P5: the deep sum local binds[k] is built over locals of its own `let`
 * -- `(let [v (vec-of (Num 5)) t (Sum v)] ...)`: a constructor (or a call
 * that builds one over what it is handed) whose containers and nodes are
 * fresh or earlier bindings of the `let`, each of those bound fresh, not
 * `^mut`, moved in once and only lent everywhere else in the `let`.  Then
 * the sum owns them all: its scope drop frees them, and theirs refuse
 * (the constructor keeps them).  The value is a constructor tree only
 * (ov_ds_tail, not strict). */
static bool ov_dsum_fresh_over_locals(const LetBinding *binds, uint32_t n_binds, uint32_t k,
                                      const Expr *body) {
    const Expr *x = ov_peel(binds[k].init);
    if (!x || x->kind != EX_CALL) return false;
    OvDs s;
    memset(&s, 0, sizeof s);
    if (!ov_ds_tail(&s, binds[k].init, 0) || s.nl == 0) return false;
    for (uint32_t q = 0; q < s.nl; q++) {
        const Expr *loc = s.locs[q];
        const Binding *lb = loc->as.var.binding;
        uint32_t j = 0;
        while (j < k && binds[j].binding != lb) j++;
        if (j == k || !lb || lb->is_mut || lb->is_mut_cell || lb->is_global || lb->is_param)
            return false;
        const Expr *in = binds[j].init;
        if (ov_is_container(&lb->type) ? !ov_fresh(in, 0)
            : ov_dsum_def(&lb->type)    ? !ov_dsum_fresh(in)
                                        : true)
            return false;
        const Expr *later[64];
        uint32_t nl = 0;
        for (uint32_t m = j + 1; m < n_binds; m++) {
            if (nl == 64) return false;
            later[nl++] = binds[m].init;
        }
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.v = lb;
        w.exempt[w.n_exempt++] = loc;
        bool freed = false;
        if (!ov_scope_walk(&w, later, nl, body, false, &freed) || freed) return false;
    }
    return true;
}

/* P5: the same for a struct local: binds[k] is a call of a function that
 * builds its struct over what it is handed (owned_sum_param_mask), each
 * argument there fresh or an earlier binding of the `let` bound fresh, not
 * `^mut`, named there once and only lent everywhere else -- `(let [v
 * (vec-of 1) c (wrap v)] ... c)`.  Handed on whole (ov_struct_whole_xfer),
 * the struct then takes them with it; `v`'s own drop refuses then, since
 * the struct holding it leaves (ov_holder_walk). */
static bool ov_struct_fresh_over_locals(const LetBinding *binds, uint32_t n_binds, uint32_t k,
                                        const Expr *body) {
    const Binding *sb = binds[k].binding;
    const AdtDef *def = sb ? ov_byval_struct(&sb->type) : NULL;
    const Expr *hoist;
    const Expr *c = ov_unhoist_ctor(binds[k].init, &hoist);
    if (!def || !c || c->kind != EX_CALL || c->as.call_.ctor || c->as.call_.fn_expr ||
        !call_dispatch_is_static(c) || c->type.kind != TY_ADT || c->type.as.adt_.def != def)
        return false;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global || fb->owned_rebuilds || !fb->owned_sum_param_mask) return false;
    const Binding *seen[32];
    uint32_t ns = 0;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(fb->owned_sum_param_mask & (1u << i))) continue;
        if (i >= c->as.call_.n_args) return false;
        const Expr *arg = ov_unhoist_arg(hoist, c->as.call_.args[i]);
        if (ov_fresh(arg, 0)) continue;
        const Expr *pa = ov_peel(arg);
        if (!pa || pa->kind != EX_VAR || !pa->as.var.binding) return false;
        const Binding *lb = pa->as.var.binding;
        for (uint32_t q = 0; q < ns; q++)
            if (seen[q] == lb) return false;
        seen[ns++] = lb;
        uint32_t j = 0;
        while (j < k && binds[j].binding != lb) j++;
        if (j == k || lb->is_mut || lb->is_mut_cell || lb->is_global || lb->is_param ||
            !ov_is_container(&lb->type) || !ov_fresh(binds[j].init, 0))
            return false;
        const Expr *later[64];
        uint32_t nl = 0;
        for (uint32_t m = j + 1; m < n_binds; m++) {
            if (nl == 64) return false;
            later[nl++] = binds[m].init;
        }
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.v = lb;
        w.exempt[w.n_exempt++] = c->as.call_.args[i];
        w.exempt[w.n_exempt++] = pa;
        bool freed = false;
        if (!ov_scope_walk(&w, later, nl, body, false, &freed) || freed) return false;
    }
    return ns > 0;
}

/* P5/P7 R1 of a deep sum node moved into a container: a value nothing else
 * holds, or a constructor over fresh parts and locals -- each local moved
 * in.  Why not, or NULL. */
static const char *ov_dsum_value_refusal(const Expr *a) {
    if (ov_dsum_fresh(a)) return NULL;
    OvDs ds;
    memset(&ds, 0, sizeof ds);
    if (ov_ds_tail(&ds, a, 0)) {
        for (uint32_t j = 0; j < ds.nl; j++) ov_csum_move(ds.locs[j]);
        return NULL;
    }
    return ds.why ? ds.why
                  : "it is not a value known to be fresh (a constructor over fresh "
                    "containers and nodes, or a function that builds one)";
}

/* R1 of a deep sum place's `set!`, which also finds the push depth the free
 * walks with (g_ov_dsum_depth). */
static bool ov_dsum_place_value_ok(const Binding *g, const Expr *value) {
    const char *gn = g->name ? g->name->name : "?";
    const Expr *c = ov_peel(value);
    if (c && c->kind == EX_VAR && c->as.var.binding &&
        ov_sym_is(c->as.var.binding->name, "__ov_place_new"))
        return true;
    OvDs s;
    memset(&s, 0, sizeof s);
    s.g = g;
    if (ov_ds_tail(&s, value, 0)) {
        for (uint32_t j = 0; j < s.nl; j++) ov_csum_move(s.locs[j]);
        g_ov_dsum_depth = s.depth;
        return true;
    }
    experiment_warn_if_used("owned-containers");
    diag_emit_with_code(DIAG_ERROR, value->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                        "'%s' is a `^mut` global that owns the nodes of its recursive sum "
                        "and the containers they hold -- `set!` frees the ones its new "
                        "value lets go of -- so its new value must be a constructor over "
                        "fresh containers and nodes or locals (moved), which may hold the "
                        "old value whole (a push), or a part of the old value on its own "
                        "(a pop, `(match %s (Cons v r) r ...)`), but %s "
                        "(owned-containers-plan P7)",
                        gn, gn, s.why ? s.why : "it is not one it can own");
    return false;
}

/* `(tur-owned-sum-walk (tur-owned-sum-table (& OLD)) (tur-owned-sum-word OLD)
 *                      __ov_place_kw __ov_place_d)` */
static Form *ov_dsum_free_form(Elab *e, Span sp) {
    Arena *a = e->arena;
    Form *ref_i[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_old")) };
    Form *tab_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-table")),
                       form_list(a, sp, ref_i, 2) };
    Form *w_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-word")),
                     form_sym(a, sp, intern_cstr(e->st, "__ov_place_old")) };
    Form *walk_i[5] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-walk")),
                        form_list(a, sp, tab_i, 2), form_list(a, sp, w_i, 2),
                        form_sym(a, sp, intern_cstr(e->st, "__ov_place_kw")),
                        form_sym(a, sp, intern_cstr(e->st, "__ov_place_d")) };
    return form_list(a, sp, walk_i, 5);
}

/* P5: a deep sum local's scope drop, `(tur-owned-sum-walk (tur-owned-sum-table
 * (& NM)) (tur-owned-sum-word (& NM)) 0 0)`: every node and what it holds,
 * the first node too, so the base drop of a fresh sum local's box steps
 * back (owned_dsum_walked, let_binding_sum_box_freeable). */
static Form *ov_dsum_free_named(Elab *e, const char *nm, Span sp) {
    Arena *a = e->arena;
    Form *ref_i[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                       form_sym(a, sp, intern_cstr(e->st, nm)) };
    Form *ref2_i[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                        form_sym(a, sp, intern_cstr(e->st, nm)) };
    Form *tab_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-table")),
                       form_list(a, sp, ref_i, 2) };
    Form *w_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-word")),
                     form_list(a, sp, ref2_i, 2) };
    Form *walk_i[5] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-walk")),
                        form_list(a, sp, tab_i, 2), form_list(a, sp, w_i, 2),
                        form_int(a, sp, 0), form_int(a, sp, 0) };
    return form_list(a, sp, walk_i, 5);
}

/* P7: `(set! G v)` on a deep sum place:
 *   (let [__ov_place_new (:: v T)
 *         __ov_place_d   0     ; R1's push depth, put in by elab_owned_note_let_init
 *         __ov_place_kw  (tur-owned-sum-word (& __ov_place_new))
 *         __ov_place_old G]
 *     (set! G __ov_place_new)
 *     (let [__ov_place_s (tur-owned-place-state ID)]
 *       (when (= __ov_place_s 1) FREE)
 *       (when (= __ov_place_s 2) (tur-owned-place-park ID (fn [] FREE)))))
 * FREE (ov_dsum_free_form) walks the old value's nodes, keeping what the new
 * value, whose word is __ov_place_kw, holds. */
static Form *ov_dsum_place_rewrite_set(Elab *e, const Form *call, const Binding *b) {
    Arena *a = e->arena;
    Span sp = call->span;
    Form *nv = (Form *)call->as.list.items[2];
    Form *tf = ov_type_form(e, &b->type, sp, 0);
    if (tf) {
        Form *asc_i[3] = { form_sym(a, nv->span, e->sym_ascribe), nv, tf };
        nv = form_list(a, nv->span, asc_i, 3);
    }
    Form *nref_i[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                        form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")) };
    Form *kw_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-word")),
                      form_list(a, sp, nref_i, 2) };
    Form *binds_i[8] = { form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")), nv,
                         form_sym(a, sp, intern_cstr(e->st, "__ov_place_d")), form_int(a, sp, 0),
                         form_sym(a, sp, intern_cstr(e->st, "__ov_place_kw")),
                         form_list(a, sp, kw_i, 2),
                         form_sym(a, sp, intern_cstr(e->st, "__ov_place_old")),
                         form_sym(a, sp, b->name) };
    Form *set_i[3] = { call->as.list.items[0], form_sym(a, sp, b->name),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")) };
    Form *id = form_int(a, sp, ov_place_wire_id(b));
    Form *state_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-state")), id };
    Form *sbind_i[2] = { form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")),
                         form_list(a, sp, state_i, 2) };
    Form *eq1_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")), form_int(a, sp, 1) };
    Form *now_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")), form_list(a, sp, eq1_i, 3),
                       ov_dsum_free_form(e, sp) };
    Form *eq2_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")), form_int(a, sp, 2) };
    Form *fn_i[3] = { form_sym(a, sp, intern_cstr(e->st, "fn")), form_vec(a, sp, NULL, 0),
                      ov_dsum_free_form(e, sp) };
    Form *park_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-park")),
                        form_int(a, sp, ov_place_wire_id(b)), form_list(a, sp, fn_i, 3) };
    Form *later_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")), form_list(a, sp, eq2_i, 3),
                         form_list(a, sp, park_i, 3) };
    Form *slet_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")), form_vec(a, sp, sbind_i, 2),
                        form_list(a, sp, now_i, 3), form_list(a, sp, later_i, 3) };
    Form *let_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")), form_vec(a, sp, binds_i, 8),
                       form_list(a, sp, set_i, 3), form_list(a, sp, slet_i, 4) };
    return form_list(a, sp, let_i, 4);
}

/* P7: `(set! G v)` on an optional container place: the container place's
 * rewrite, with the free looking inside the old option,
 *   (match __ov_place_old (Some __ov_place_c) (do FREE(__ov_place_c) 0) (None) 0). */
static Form *ov_optc_free_named(Elab *e, const Type *t, const char *old, Span sp);
static Form *ov_csum_free_named(Elab *e, const Type *t, const char *old, int64_t id,
                                 Span sp);
static Form *ov_optc_free_form(Elab *e, const Binding *b, Span sp) {
    if (b->owned_place_kind == OV_CSUM_PLACE)
        return ov_csum_free_named(e, &b->type, "__ov_place_old", ov_place_wire_id(b), sp);
    return ov_optc_free_named(e, &b->type, "__ov_place_old", sp);
}

/* `(match OLD (Some __ov_place_c) (do FREE(__ov_place_c) 0) (None) 0)` for
 * an optional container of type `t` bound to OLD. */
static Form *ov_optc_free_named(Elab *e, const Type *t, const char *old, Span sp) {
    Arena *a = e->arena;
    Type in;
    if (!ov_optc_inner(t, &in)) return form_int(a, sp, 0);
    OvKind k = OC_NONE;
    bool cl = false;
    (void)ov_drop_eligible(&in, &k, &cl);
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    (void)ov_container_kind(&in, &val, &key);
    cl = ov_owning_type(&val);
    Form *drop = ov_drop_form(e, ov_sym_target, "__ov_place_c", k, cl, ov_elem_desc(&in),
                              ov_mm_boxed_vals(&in), sp);
    Form *do_i[3] = { form_sym(a, sp, intern_cstr(e->st, "do")), drop, form_int(a, sp, 0) };
    Form *some_i[2] = { form_sym(a, sp, intern_cstr(e->st, "Some")),
                        form_sym(a, sp, intern_cstr(e->st, "__ov_place_c")) };
    Form *none_i[1] = { form_sym(a, sp, intern_cstr(e->st, "None")) };
    Form *m_i[6] = { form_sym(a, sp, intern_cstr(e->st, "match")),
                     form_sym(a, sp, intern_cstr(e->st, old)),
                     form_list(a, sp, some_i, 2),
                     form_list(a, sp, do_i, 3),
                     form_list(a, sp, none_i, 1),
                     form_int(a, sp, 0) };
    return form_list(a, sp, m_i, 6);
}

/* P7: whether optional container OLD's container is NEW's -- true when OLD
 * is `None` (nothing to free):
 *   (match OLD (Some __ov_oc_a) (match NEW (Some __ov_oc_b)
 *                                 (tur-owned-same? __ov_oc_a __ov_oc_b) (None) false)
 *              (None) true)
 * Matched out rather than handed to `tur-owned-same?` whole: a niche
 * option passed to a type-variable parameter is boxed (`tur_box_some`). */
static Form *ov_optc_same_form(Elab *e, Form *old, Form *nw, Span sp) {
    Arena *a = e->arena;
    Form *same_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-same?")),
                        form_sym(a, sp, intern_cstr(e->st, "__ov_oc_a")),
                        form_sym(a, sp, intern_cstr(e->st, "__ov_oc_b")) };
    Form *sb_i[2] = { form_sym(a, sp, intern_cstr(e->st, "Some")),
                      form_sym(a, sp, intern_cstr(e->st, "__ov_oc_b")) };
    Form *nb_i[1] = { form_sym(a, sp, intern_cstr(e->st, "None")) };
    Form *inner_i[6] = { form_sym(a, sp, intern_cstr(e->st, "match")), nw,
                         form_list(a, sp, sb_i, 2), form_list(a, sp, same_i, 3),
                         form_list(a, sp, nb_i, 1), form_bool(a, sp, false) };
    Form *sa_i[2] = { form_sym(a, sp, intern_cstr(e->st, "Some")),
                      form_sym(a, sp, intern_cstr(e->st, "__ov_oc_a")) };
    Form *na_i[1] = { form_sym(a, sp, intern_cstr(e->st, "None")) };
    Form *outer_i[6] = { form_sym(a, sp, intern_cstr(e->st, "match")), old,
                         form_list(a, sp, sa_i, 2), form_list(a, sp, inner_i, 6),
                         form_list(a, sp, na_i, 1), form_bool(a, sp, true) };
    return form_list(a, sp, outer_i, 6);
}

static Form *ov_optc_place_rewrite_set(Elab *e, const Form *call, const Binding *b) {
    Arena *a = e->arena;
    Span sp = call->span;
    Form *id = form_int(a, sp, ov_place_wire_id(b));
    Form *nv = (Form *)call->as.list.items[2];
    Form *tf = ov_type_form(e, &b->type, sp, 0);
    if (tf) {
        Form *asc_i[3] = { form_sym(a, nv->span, e->sym_ascribe), nv, tf };
        nv = form_list(a, nv->span, asc_i, 3);
    }
    Form *binds_i[4] = { form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")),
                         nv,
                         form_sym(a, sp, intern_cstr(e->st, "__ov_place_old")),
                         form_sym(a, sp, b->name) };
    Form *set_i[3] = { call->as.list.items[0], form_sym(a, sp, b->name),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")) };
    Form *state_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-state")), id };
    Form *sbind_i[2] = { form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")),
                         form_list(a, sp, state_i, 2) };
    Form *eq1_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")),
                       form_int(a, sp, 1) };
    Form *now_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                       form_list(a, sp, eq1_i, 3), ov_optc_free_form(e, b, sp) };
    Form *eq2_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")),
                       form_int(a, sp, 2) };
    Form *fn_i[3] = { form_sym(a, sp, intern_cstr(e->st, "fn")),
                      form_vec(a, sp, NULL, 0),
                      ov_optc_free_form(e, b, sp) };
    Form *park_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-park")),
                        form_int(a, sp, ov_place_wire_id(b)),
                        form_list(a, sp, fn_i, 3) };
    Form *later_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                         form_list(a, sp, eq2_i, 3),
                         form_list(a, sp, park_i, 3) };
    Form *slet_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                        form_vec(a, sp, sbind_i, 2),
                        form_list(a, sp, now_i, 3),
                        form_list(a, sp, later_i, 3) };
    Form *let_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                       form_vec(a, sp, binds_i, 4),
                       form_list(a, sp, set_i, 3),
                       form_list(a, sp, slet_i, 4) };
    return form_list(a, sp, let_i, 4);
}

static Form *ov_sum_place_rewrite_set(Elab *e, const Form *call, const Binding *b) {
    Arena *a = e->arena;
    Span sp = call->span;
    Form *binds[8];
    uint32_t nb = 0;
    Form *nv = (Form *)call->as.list.items[2];
    Form *tf = ov_type_form(e, &b->type, sp, 0);
    if (tf) {
        Form *asc_i[3] = { form_sym(a, nv->span, e->sym_ascribe), nv, tf };
        nv = form_list(a, nv->span, asc_i, 3);
    }
    binds[nb++] = form_sym(a, sp, intern_cstr(e->st, "__ov_place_new"));
    binds[nb++] = nv;
    Form *free_i[4];
    uint32_t nf = 0;
    free_i[nf++] = form_sym(a, sp, intern_cstr(e->st, "do"));
    OvLeaf root;
    memset(&root, 0, sizeof root);
    root.type = &b->type;
    ov_word_leaves_free(e, NULL, b, sp, &root, 1, "s", "tur-owned-box-release",
                        binds, &nb, free_i, &nf);
    free_i[nf++] = form_int(a, sp, 0);
    Form *free_now = form_list(a, sp, free_i, nf);
    Form *free_later = form_list(a, sp, free_i, nf);
    Form *set_i[3] = { call->as.list.items[0], form_sym(a, sp, b->name),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")) };
    Form *state_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-state")),
                         form_int(a, sp, ov_place_wire_id(b)) };
    Form *sbind_i[2] = { form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")),
                         form_list(a, sp, state_i, 2) };
    Form *eq1_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")), form_int(a, sp, 1) };
    Form *now_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                       form_list(a, sp, eq1_i, 3), free_now };
    Form *eq2_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")), form_int(a, sp, 2) };
    Form *fn_i[3] = { form_sym(a, sp, intern_cstr(e->st, "fn")), form_vec(a, sp, NULL, 0),
                      free_later };
    Form *park_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-park")),
                        form_int(a, sp, ov_place_wire_id(b)), form_list(a, sp, fn_i, 3) };
    Form *later_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                         form_list(a, sp, eq2_i, 3), form_list(a, sp, park_i, 3) };
    Form *slet_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                        form_vec(a, sp, sbind_i, 2),
                        form_list(a, sp, now_i, 3), form_list(a, sp, later_i, 3) };
    Form *let_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                       form_vec(a, sp, binds, nb),
                       form_list(a, sp, set_i, 3), form_list(a, sp, slet_i, 4) };
    return form_list(a, sp, let_i, 4);
}

/* P7: field `fi` of struct place `g` is one of its own glued sum fields. */
static bool ov_struct_place_sum_field(const Binding *g, uint32_t fi) {
    if (!g || g->owned_place_kind != OV_STRUCT_PLACE) return false;
    OvLeaf sm[OV_MAX_LEAVES];
    uint32_t ns = ov_struct_sums(ov_byval_struct(&g->type), sm);
    for (uint32_t i = 0; i < ns; i++)
        if (sm[i].n == 1 && sm[i].idx[0] == fi) return true;
    return false;
}

/* P7: `(set! (.f G) v)` into a glued sum field of struct place G, `(Option
 * Pos)`: the box the field held is freed (now, or parked while a use of G
 * runs) when the new value does not hold it -- a field store is a `set!`
 * of one leaf:
 *   (let [__ov_fs_new  (:: v T)
 *         __ov_old_f   (tur-owned-box-word (& (.f G)))
 *         __ov_dead_f  (not (tur-owned-same? __ov_old_f
 *                                            (tur-owned-box-word (& __ov_fs_new))))]
 *     (set! (.f G) __ov_fs_new)
 *     (let [__ov_place_s (tur-owned-place-state ID)] ...))
 * The value is bound first, so a `set!` of G it runs frees the box before
 * the old word is read.  What it may be is elab_owned_check_field_value's. */
Form *elab_owned_field_set_rewrite(Elab *e, const Form *call, const Form *target) {
    if (!g_opt_owned_containers || g_interpret_mode || !call || call->tag != F_LIST ||
        call->as.list.len != 3 || !target || target->tag != F_LIST || target->as.list.len != 2)
        return NULL;
    const Form *h = target->as.list.items[0], *r = target->as.list.items[1];
    const Form *v = call->as.list.items[2];
    if (!h || h->tag != F_SYM || !h->as.sym || !r || r->tag != F_SYM || !v) return NULL;
    if (v->tag == F_SYM && ov_sym_is(v->as.sym, "__ov_fs_new")) return NULL;
    Binding *b = scope_lookup(e->scope, r->as.sym);
    if (!b || !b->owned_place_id || b->owned_place_kind != OV_STRUCT_PLACE) return NULL;
    const AdtDef *def = ov_byval_struct(&b->type);
    if (!def) return NULL;
    const char *fname = h->as.sym->name + 1;
    uint32_t fi = UINT32_MAX;
    for (uint32_t i = 0; i < def->ctors[0]->n_fields; i++)
        if (def->ctors[0]->fields[i].name && strcmp(def->ctors[0]->fields[i].name, fname) == 0)
            fi = i;
    /* P7: an optional container field too: the old word is the container
     * (or 0), freed by its type's free. */
    bool optc = fi != UINT32_MAX && ov_struct_field_optc(def, fi);
    /* P7: a sum of containers too: the old one is freed, its node with it,
     * unless the stored value is it (ov_csum_same_form). */
    Type cst;
    memset(&cst, 0, sizeof cst);
    bool csum = fi != UINT32_MAX && !optc && ov_struct_field_csum(def, fi, &cst);
    if (fi == UINT32_MAX || (!optc && !csum && !ov_struct_place_sum_field(b, fi))) return NULL;
    Arena *a = e->arena;
    Span sp = call->span;
    Form *nv = (Form *)v;
    Form *tf = ov_type_form(e, csum ? &cst : def->ctors[0]->fields[fi].full_type, sp, 0);
    if (tf) {
        Form *asc_i[3] = { form_sym(a, nv->span, e->sym_ascribe), nv, tf };
        nv = form_list(a, nv->span, asc_i, 3);
    }
    Form *ow_b[2] = { form_sym(a, sp, intern_cstr(e->st, "&")), (Form *)target };
    Form *ow_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-box-word")),
                      form_list(a, sp, ow_b, 2) };
    Form *nw_b[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                      form_sym(a, sp, intern_cstr(e->st, "__ov_fs_new")) };
    Form *nw_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-box-word")),
                      form_list(a, sp, nw_b, 2) };
    Form *same_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-same?")),
                        form_sym(a, sp, intern_cstr(e->st, "__ov_old_f")),
                        optc ? form_sym(a, sp, intern_cstr(e->st, "__ov_fs_new"))
                             : form_list(a, sp, nw_i, 2) };
    Form *not_i[2] = { form_sym(a, sp, intern_cstr(e->st, "not")),
                       optc ? ov_optc_same_form(e, form_sym(a, sp, intern_cstr(e->st, "__ov_old_f")),
                                                form_sym(a, sp, intern_cstr(e->st, "__ov_fs_new")),
                                                sp)
                       /* A sum of containers stored here is never the one
                        * the field holds: R1 takes only a value nothing else
                        * holds, and R2 keeps a read of the field from being
                        * bound or passed on (a node is a move type, so the
                        * compare could not take `__ov_fs_new` either). */
                       : csum ? form_bool(a, sp, false)
                            : form_list(a, sp, same_i, 3) };
    Form *binds[6] = { form_sym(a, sp, intern_cstr(e->st, "__ov_fs_new")), nv,
                       form_sym(a, sp, intern_cstr(e->st, "__ov_old_f")),
                       (optc || csum) ? (Form *)target : form_list(a, sp, ow_i, 2),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_dead_f")), form_list(a, sp, not_i, 2) };
    Form *rel_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-box-release")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_old_f")) };
    Form *when_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                        form_sym(a, sp, intern_cstr(e->st, "__ov_dead_f")),
                        optc ? ov_optc_free_named(e, def->ctors[0]->fields[fi].full_type,
                                                  "__ov_old_f", sp)
                        : csum ? ov_csum_free_named(e, &cst, "__ov_old_f",
                                                    ov_place_wire_id(b), sp)
                             : form_list(a, sp, rel_i, 2) };
    Form *free_i[3] = { form_sym(a, sp, intern_cstr(e->st, "do")), form_list(a, sp, when_i, 3),
                        form_int(a, sp, 0) };
    Form *free_now = form_list(a, sp, free_i, 3);
    Form *free_later = form_list(a, sp, free_i, 3);
    /* (the value's span, for elab_owned_check_field_value's refusal) */
    Form *set_i[3] = { call->as.list.items[0], (Form *)target,
                       form_sym(a, v->span, intern_cstr(e->st, "__ov_fs_new")) };
    Form *state_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-state")),
                         form_int(a, sp, ov_place_wire_id(b)) };
    Form *sbind_i[2] = { form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")),
                         form_list(a, sp, state_i, 2) };
    Form *eq1_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")), form_int(a, sp, 1) };
    Form *now_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                       form_list(a, sp, eq1_i, 3), free_now };
    Form *eq2_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")), form_int(a, sp, 2) };
    Form *fn_i[3] = { form_sym(a, sp, intern_cstr(e->st, "fn")), form_vec(a, sp, NULL, 0),
                      free_later };
    Form *park_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-park")),
                        form_int(a, sp, ov_place_wire_id(b)), form_list(a, sp, fn_i, 3) };
    Form *later_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                         form_list(a, sp, eq2_i, 3), form_list(a, sp, park_i, 3) };
    Form *slet_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                        form_vec(a, sp, sbind_i, 2),
                        form_list(a, sp, now_i, 3), form_list(a, sp, later_i, 3) };
    Form *let_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                       form_vec(a, sp, binds, 6),
                       form_list(a, sp, set_i, 3), form_list(a, sp, slet_i, 4) };
    return form_list(a, sp, let_i, 4);
}

/* P7: the value stored by `(set! (.f G) v)` into a glued sum field of
 * struct place G (both engines; the compiled one stores the rewrite's own
 * `__ov_fs_new`, which answers for the value bound to it): one whose
 * payload box nothing else holds, as a `set!` of G must give that field --
 * and a local it came through is held to that one use. */
bool elab_owned_check_field_value(const Expr *receiver, uint32_t fi, const Expr *value) {
    if (!g_opt_owned_containers || !receiver || !value) return true;
    const Expr *rv = ov_peel(receiver);
    const Binding *g = (rv && rv->kind == EX_VAR) ? rv->as.var.binding : NULL;
    /* P7: an optional container field: one ov_optc_value_kind takes (the
     * compiled rewrite stores its own `__ov_fs_new`, which answers with the
     * value bound to it). */
    if (g && g->owned_place_id && g->owned_place_kind == OV_STRUCT_PLACE &&
        ov_struct_field_optc(ov_byval_struct(&g->type), fi)) {
        const Expr *pv = ov_peel(value);
        const Binding *vb = (pv && pv->kind == EX_VAR) ? pv->as.var.binding : NULL;
        const Expr *v = (vb && ov_sym_is(vb->name, "__ov_fs_new")) ? vb->owned_optc_init : value;
        const char *why = v ? ov_optc_value_why(v) : "it is not one it can own";
        if (!why) return true;
        const AdtDef *def = ov_byval_struct(&g->type);
        experiment_warn_if_used("owned-containers");
        diag_emit_with_code(DIAG_ERROR, value->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                            "'%s' is a `^mut` global that owns the container its field '%s' "
                            "holds, which a store frees when it replaces it, so the value "
                            "stored there must be `None`, `(Some C)` of a fresh container "
                            "or of a local (moved), or a local (moved), but %s "
                            "(owned-containers-plan P7)",
                            g->name ? g->name->name : "?",
                            def->ctors[0]->fields[fi].name ? def->ctors[0]->fields[fi].name : "?",
                            why);
        return false;
    }
    /* P7: a sum of containers: one ov_csum_value_kind takes, its locals
     * moved (the compiled rewrite's `__ov_fs_new` answers with its init). */
    if (g && g->owned_place_id && g->owned_place_kind == OV_STRUCT_PLACE &&
        ov_struct_field_csum(ov_byval_struct(&g->type), fi, NULL)) {
        const Expr *pv = ov_peel(value);
        const Binding *vb = (pv && pv->kind == EX_VAR) ? pv->as.var.binding : NULL;
        const Expr *v = (vb && ov_sym_is(vb->name, "__ov_fs_new")) ? vb->owned_optc_init : value;
        const char *why = v ? ov_csum_value_why(v) : "it is not one it can own";
        if (!why) return true;
        const AdtDef *def = ov_byval_struct(&g->type);
        experiment_warn_if_used("owned-containers");
        diag_emit_with_code(DIAG_ERROR, value->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                            "'%s' is a `^mut` global that owns the containers and closures the "
                            "sum in its field '%s' holds, which a store frees when it replaces "
                            "them, so the value stored there must be a constructor whose "
                            "containers and closures are fresh or locals (moved), or a local "
                            "(moved), but %s (owned-containers-plan P7)",
                            g->name ? g->name->name : "?",
                            def->ctors[0]->fields[fi].name ? def->ctors[0]->fields[fi].name : "?",
                            why);
        return false;
    }
    if (!g || !g->owned_place_id || !ov_struct_place_sum_field(g, fi)) return true;
    const Expr *pv = ov_peel(value);
    const Binding *vb = (pv && pv->kind == EX_VAR) ? pv->as.var.binding : NULL;
    if (vb && ov_sym_is(vb->name, "__ov_fs_new")) {
        if (vb->owned_sum_fresh) {
            if (vb->owned_sum_init) ov_sum_mark_stored(vb->owned_sum_init, 0);
            return true;
        }
    } else if (ov_sum_fresh(value, 0)) {
        ov_sum_mark_stored(value, 0);
        return true;
    }
    const AdtDef *def = ov_byval_struct(&g->type);
    const char *fname = def && fi < def->ctors[0]->n_fields && def->ctors[0]->fields[fi].name
                            ? def->ctors[0]->fields[fi].name : "?";
    experiment_warn_if_used("owned-containers");
    diag_emit_with_code(DIAG_ERROR, value->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                        "'%s' is a `^mut` global that owns the payload of its field '%s', "
                        "which a store frees when it replaces it, so the value stored there "
                        "must be one it can own: its constructor, `(Some (Pos 1 2))`, a call "
                        "of a function that builds one, or a local bound to one of those "
                        "(owned-containers-plan P7)",
                        g->name ? g->name->name : "?", fname);
    return false;
}

static bool ov_container_place_value_ok(const Binding *g, const Expr *value) {
    const char *gn = g->name ? g->name->name : "?";
    if (g->owned_place_kind == OV_STRUCT_PLACE) return ov_struct_place_value_ok(g, value);
    if (g->owned_place_kind == OV_SUM_PLACE) return ov_sum_place_value_ok(g, value);
    if (g->owned_place_kind == OV_OPTC_PLACE) return ov_optc_place_value_ok(g, value);
    if (g->owned_place_kind == OV_CSUM_PLACE) return ov_csum_place_value_ok(g, value);
    if (g->owned_place_kind == OV_DSUM_PLACE) return ov_dsum_place_value_ok(g, value);
    if (ov_fresh(value, 0)) return true;
    const Expr *pv = ov_peel(value);
    const char *why = "it is not a container this `set!` can own -- a fresh one "
                      "(vec-new, map-assoc, ...) or a local, which is moved";
    if (pv && pv->kind == EX_VAR && pv->as.var.binding) {
        Binding *vb = pv->as.var.binding;
        if (ov_sym_is(vb->name, "__ov_place_new")) return true;
        if (vb->is_global)
            why = "it is a global, which keeps it";
        else if (vb->is_param)
            why = "it is a parameter, which the caller still owns";
        else if (vb->is_borrow)
            why = "it is a borrowed view, owned elsewhere";
        else {
            /* The local and every local it is a `let` alias of move: `(set!
             * g ys)` then `(vec-push! kept xs)` made two owners of one
             * container. */
            OV_MOVED(vb);
            binding_mark_moved(vb, value->span);
            ov_note_move(vb, pv);
            for (Binding *r = vb->owned_alias_of; r && !r->is_global; r = r->owned_alias_of) {
                OV_MOVED(r);
                binding_mark_moved(r, value->span);
                ov_note_move(r, pv);
            }
            return true;
        }
    }
    experiment_warn_if_used("owned-containers");
    diag_emit_with_code(DIAG_ERROR, value->span, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                        "'%s' is a `^mut` global that owns its %s -- `set!` frees the "
                        "one it replaces -- so its new value must be one it can own, "
                        "but %s (owned-containers-plan P7)",
                        gn, ov_kind_noun((OvKind)g->owned_place_kind), why);
    return false;
}

static Form *ov_sym_target(Elab *e, const void *ud, Span span) {
    return form_sym(e->arena, span, intern_cstr(e->st, (const char *)ud));
}

/* P7 S1: `(set! G v)` on a struct place.  The struct is a unique value,
 * so the old one is not bound whole: each of its container fields is, with
 * whether the new value holds it -- decided at the `set!`, so a parked
 * free frees exactly what this `set!` let go of:
 *
 *   (let [__ov_place_new (:: v T)
 *         __ov_old_0     (. G f0)
 *         __ov_dead_0    (not (or (tur-owned-same? __ov_old_0 (. __ov_place_new f0)) ...))
 *         ...]
 *     (set! G __ov_place_new)
 *     (let [__ov_place_s (tur-owned-place-state ID)]
 *       (when (= __ov_place_s 1) FREE)
 *       (when (= __ov_place_s 2) (tur-owned-place-park ID (fn [] (do FREE 0))))))
 *
 * FREE is `(do (when __ov_dead_0 (free __ov_old_0)) ...)`. */
/* P7: the old words of `ls` (the boxed parts, or the glued sum fields),
 * each released by `rel` when the new value holds it at none of them:
 *   __ov_old_<p>i  (tur-owned-box-word (& PATH-in-g))
 *   __ov_dead_<p>i (not (or (tur-owned-same? __ov_old_<p>i
 *                                            (tur-owned-box-word (& PATH-in-new))) ...))
 * and `(when __ov_dead_<p>i (rel __ov_old_<p>i))` among the frees. */
static void ov_word_leaves_free(Elab *e, const AdtDef *def, const Binding *b, Span sp,
                                const OvLeaf *ls, uint32_t n, const char *pfx,
                                const char *rel, Form **binds, uint32_t *nb,
                                Form **free_i, uint32_t *nf) {
    Arena *a = e->arena;
    const Symbol *newsym = intern_cstr(e->st, "__ov_place_new");
    for (uint32_t bi = 0; bi < n; bi++) {
        char oldn[32], deadn[32];
        snprintf(oldn, sizeof oldn, "__ov_old_%s%u", pfx, (unsigned)bi);
        snprintf(deadn, sizeof deadn, "__ov_dead_%s%u", pfx, (unsigned)bi);
        Form *ow_b[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                          ov_leaf_form(e, def, &ls[bi], b->name, sp) };
        Form *ow_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-box-word")),
                          form_list(a, sp, ow_b, 2) };
        binds[(*nb)++] = form_sym(a, sp, intern_cstr(e->st, oldn));
        binds[(*nb)++] = form_list(a, sp, ow_i, 2);
        Form **cmps = (Form **)arena_alloc(a, (n + 1) * sizeof(Form *));
        uint32_t ncmp = 0;
        cmps[ncmp++] = form_sym(a, sp, intern_cstr(e->st, "or"));
        for (uint32_t bj = 0; bj < n; bj++) {
            Form *nw_b[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                              ov_leaf_form(e, def, &ls[bj], newsym, sp) };
            Form *nw_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-box-word")),
                              form_list(a, sp, nw_b, 2) };
            Form *same_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-same?")),
                                form_sym(a, sp, intern_cstr(e->st, oldn)),
                                form_list(a, sp, nw_i, 2) };
            cmps[ncmp++] = form_list(a, sp, same_i, 3);
        }
        Form *shared = ncmp == 2 ? cmps[1] : form_list(a, sp, cmps, ncmp);
        Form *not_i[2] = { form_sym(a, sp, intern_cstr(e->st, "not")), shared };
        binds[(*nb)++] = form_sym(a, sp, intern_cstr(e->st, deadn));
        binds[(*nb)++] = form_list(a, sp, not_i, 2);
        Form *rel_i[2] = { form_sym(a, sp, intern_cstr(e->st, rel)),
                           form_sym(a, sp, intern_cstr(e->st, oldn)) };
        Form *when_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                            form_sym(a, sp, intern_cstr(e->st, deadn)),
                            form_list(a, sp, rel_i, 2) };
        free_i[(*nf)++] = form_list(a, sp, when_i, 3);
    }
}

static Form *ov_struct_place_rewrite_set(Elab *e, const Form *call, const Binding *b) {
    Arena *a = e->arena;
    Span sp = call->span;
    const AdtDef *def = ov_byval_struct(&b->type);
    const CtorDef *c = def->ctors[0];
    /* P7 S4: the containers are the struct's leaves -- its container fields
     * and those of its nested parts, each read by its path.  P7: so are its
     * closures, its own and its boxed parts', and the boxes. */
    (void)c;
    OvLeaf all[OV_MAX_LEAVES], leaves[OV_MAX_LEAVES], cls[OV_MAX_LEAVES], boxes[OV_MAX_LEAVES];
    OvLeaf opts[OV_MAX_LEAVES], css[OV_MAX_LEAVES];
    uint32_t na = ov_struct_leaves(def, all), nc = 0, ncl = 0, nop = 0, ncs = 0;
    for (uint32_t li = 0; li < na; li++) {
        if (all[li].cl) cls[ncl++] = all[li];
        else if (all[li].opt) opts[nop++] = all[li];
        else if (all[li].csum) css[ncs++] = all[li];
        else leaves[nc++] = all[li];
    }
    uint32_t nbx = ov_struct_boxes(def, boxes);
    OvLeaf rcs[OV_MAX_LEAVES], sums[OV_MAX_LEAVES];
    uint32_t nrc = ov_struct_rcs(def, rcs);
    uint32_t nsm = ov_struct_sums(def, sums);
    Form **binds = (Form **)arena_alloc(a, (2 + 4 * (nc + ncl + nbx + nrc + nsm + nop + ncs)) *
                                               sizeof(Form *));
    /* P7 S3: each closure field the new value lets go of goes to the place,
     * which drops it now or once no use of the global is running:
     * `(when __ov_dead_i (tur-owned-place-replace ID __ov_old_i 1))`. */
    Form **cl_i = (Form **)arena_alloc(a, (ncl + 2) * sizeof(Form *));
    uint32_t ncli = 0;
    cl_i[ncli++] = form_sym(a, sp, intern_cstr(e->st, "do"));
    uint32_t nb = 0;
    Form *nv = (Form *)call->as.list.items[2];
    Form *tf = ov_type_form(e, &b->type, sp, 0);
    if (tf) {
        Form *asc_i[3] = { form_sym(a, nv->span, e->sym_ascribe), nv, tf };
        nv = form_list(a, nv->span, asc_i, 3);
    }
    binds[nb++] = form_sym(a, sp, intern_cstr(e->st, "__ov_place_new"));
    binds[nb++] = nv;
    Form **free_i = (Form **)arena_alloc(a, (nc + nbx + nrc + nsm + nop + ncs + 2) *
                                                sizeof(Form *));
    uint32_t nf = 0;
    free_i[nf++] = form_sym(a, sp, intern_cstr(e->st, "do"));
    const Symbol *newsym = intern_cstr(e->st, "__ov_place_new");
    for (uint32_t li = 0; li < ncl; li++) {
        char oldn[32], deadn[32];
        snprintf(oldn, sizeof oldn, "__ov_old_%u", (unsigned)li);
        snprintf(deadn, sizeof deadn, "__ov_dead_%u", (unsigned)li);
        binds[nb++] = form_sym(a, sp, intern_cstr(e->st, oldn));
        binds[nb++] = ov_leaf_form(e, def, &cls[li], b->name, sp);
        Form **cmps = (Form **)arena_alloc(a, (ncl + 1) * sizeof(Form *));
        uint32_t ncmp = 0;
        cmps[ncmp++] = form_sym(a, sp, intern_cstr(e->st, "or"));
        for (uint32_t lj = 0; lj < ncl; lj++) {
            Form *same_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-same?")),
                                form_sym(a, sp, intern_cstr(e->st, oldn)),
                                ov_leaf_form(e, def, &cls[lj], newsym, sp) };
            cmps[ncmp++] = form_list(a, sp, same_i, 3);
        }
        Form *shared = ncmp == 2 ? cmps[1] : form_list(a, sp, cmps, ncmp);
        Form *not_i[2] = { form_sym(a, sp, intern_cstr(e->st, "not")), shared };
        binds[nb++] = form_sym(a, sp, intern_cstr(e->st, deadn));
        binds[nb++] = form_list(a, sp, not_i, 2);
        Form *rep_i[4] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-replace")),
                           form_int(a, sp, ov_place_wire_id(b)),
                           form_sym(a, sp, intern_cstr(e->st, oldn)),
                           form_int(a, sp, 1) };
        Form *cw_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                          form_sym(a, sp, intern_cstr(e->st, deadn)),
                          form_list(a, sp, rep_i, 4) };
        cl_i[ncli++] = form_list(a, sp, cw_i, 3);
    }
    /* Each container the new value does not hold (`tur-owned-same?`, a word
     * compare against every leaf of it: a container moved between fields is
     * kept) is freed with the free of its own type. */
    for (uint32_t li = 0; li < nc; li++) {
        char oldn[32], deadn[32];
        snprintf(oldn, sizeof oldn, "__ov_old_c%u", (unsigned)li);
        snprintf(deadn, sizeof deadn, "__ov_dead_c%u", (unsigned)li);
        const char *oldi = intern_cstr(e->st, oldn)->name;
        binds[nb++] = form_sym(a, sp, intern_cstr(e->st, oldn));
        binds[nb++] = ov_leaf_form(e, def, &leaves[li], b->name, sp);
        Form **cmps = (Form **)arena_alloc(a, (nc + 1) * sizeof(Form *));
        uint32_t ncmp = 0;
        cmps[ncmp++] = form_sym(a, sp, intern_cstr(e->st, "or"));
        for (uint32_t lj = 0; lj < nc; lj++) {
            Form *same_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-same?")),
                                form_sym(a, sp, intern_cstr(e->st, oldn)),
                                ov_leaf_form(e, def, &leaves[lj], newsym, sp) };
            cmps[ncmp++] = form_list(a, sp, same_i, 3);
        }
        Form *shared = ncmp == 2 ? cmps[1] : form_list(a, sp, cmps, ncmp);
        Form *not_i[2] = { form_sym(a, sp, intern_cstr(e->st, "not")), shared };
        binds[nb++] = form_sym(a, sp, intern_cstr(e->st, deadn));
        binds[nb++] = form_list(a, sp, not_i, 2);
        OvKind k = OC_NONE;
        bool lcl = false;
        (void)ov_drop_eligible(leaves[li].type, &k, &lcl);
        Form *when_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                            form_sym(a, sp, intern_cstr(e->st, deadn)),
                            /* P7 S3: a Vec or MutableMap of closures
                             * frees them with it. */
                            ov_drop_form(e, ov_sym_target, oldi, k,
                                         ov_type_elem_closures(leaves[li].type),
                                         ov_elem_desc(leaves[li].type),
                                         ov_mm_boxed_vals(leaves[li].type), sp) };
        free_i[nf++] = form_list(a, sp, when_i, 3);
    }
    /* P7: each optional container the new value holds in none of its
     * optional container fields (word compare: `None` is 0, `(Some v)` the
     * container's pointer), freed with the free of the container's type:
     *   (when __ov_dead_oi
     *     (match __ov_old_oi (Some __ov_place_c) (do FREE 0) (None) 0)) */
    for (uint32_t oi = 0; oi < nop; oi++) {
        char oldn[32], deadn[32];
        snprintf(oldn, sizeof oldn, "__ov_old_o%u", (unsigned)oi);
        snprintf(deadn, sizeof deadn, "__ov_dead_o%u", (unsigned)oi);
        binds[nb++] = form_sym(a, sp, intern_cstr(e->st, oldn));
        binds[nb++] = ov_leaf_form(e, def, &opts[oi], b->name, sp);
        Form **cmps = (Form **)arena_alloc(a, (nop + 1) * sizeof(Form *));
        uint32_t ncmp = 0;
        cmps[ncmp++] = form_sym(a, sp, intern_cstr(e->st, "or"));
        for (uint32_t oj = 0; oj < nop; oj++)
            cmps[ncmp++] = ov_optc_same_form(e, form_sym(a, sp, intern_cstr(e->st, oldn)),
                                             ov_leaf_form(e, def, &opts[oj], newsym, sp), sp);
        Form *shared = ncmp == 2 ? cmps[1] : form_list(a, sp, cmps, ncmp);
        Form *not_i[2] = { form_sym(a, sp, intern_cstr(e->st, "not")), shared };
        binds[nb++] = form_sym(a, sp, intern_cstr(e->st, deadn));
        binds[nb++] = form_list(a, sp, not_i, 2);
        Form *when_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                            form_sym(a, sp, intern_cstr(e->st, deadn)),
                            ov_optc_free_named(e, opts[oi].type, oldn, sp) };
        free_i[nf++] = form_list(a, sp, when_i, 3);
    }
    /* P7: each sum of containers the new value holds in none of its sum
     * fields of that type (ov_csum_same_form), its containers freed and then
     * its node, a defdata's:
     *   (when __ov_dead_si (match __ov_old_si (C1 __ov_cs_0 _) (do FREE 0) ...)) */
    for (uint32_t si = 0; si < ncs; si++) {
        char oldn[32], deadn[32];
        snprintf(oldn, sizeof oldn, "__ov_old_u%u", (unsigned)si);
        snprintf(deadn, sizeof deadn, "__ov_dead_u%u", (unsigned)si);
        binds[nb++] = form_sym(a, sp, intern_cstr(e->st, oldn));
        binds[nb++] = ov_leaf_form(e, def, &css[si], b->name, sp);
        Form **cmps = (Form **)arena_alloc(a, (ncs + 1) * sizeof(Form *));
        uint32_t ncmp = 0;
        cmps[ncmp++] = form_sym(a, sp, intern_cstr(e->st, "or"));
        /* (A node's compare reads the old value afresh, not __ov_old_ui: a
         * node is a move type, and handing that local to `tur-owned-same?`
         * would move it from under the free.  A by-value sum's is a `match`
         * on the local, which moves nothing.) */
        bool node = ov_csum_is_node(&css[si].ct);
        for (uint32_t sj = 0; sj < ncs; sj++)
            if (type_eq(css[si].ct, css[sj].ct))
                cmps[ncmp++] = ov_csum_same_form(
                    e, &css[si].ct,
                    node ? ov_leaf_form(e, def, &css[si], b->name, sp)
                         : form_sym(a, sp, intern_cstr(e->st, oldn)),
                    ov_leaf_form(e, def, &css[sj], newsym, sp), sp);
        Form *shared = ncmp == 2 ? cmps[1] : form_list(a, sp, cmps, ncmp);
        Form *not_i[2] = { form_sym(a, sp, intern_cstr(e->st, "not")), shared };
        binds[nb++] = form_sym(a, sp, intern_cstr(e->st, deadn));
        binds[nb++] = form_list(a, sp, not_i, 2);
        Form *when_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                            form_sym(a, sp, intern_cstr(e->st, deadn)),
                            ov_csum_free_named(e, &css[si].ct, oldn,
                                               ov_place_wire_id(b), sp) };
        free_i[nf++] = form_list(a, sp, when_i, 3);
    }
    /* P7: each box of a boxed part the new value does not hold.  A
     * constructor boxes the part it is handed afresh, but a rebuild may hand
     * the old struct back whole.  The box's word is the field's own
     * (`tur-owned-box-word` folds to it), read before the store; what was in
     * the box is the leaves' business above. */
    ov_word_leaves_free(e, def, b, sp, boxes, nbx, "b", "tur-owned-box-release",
                        binds, &nb, free_i, &nf);
    /* P7: each payload box of a glued sum field the new value holds in none
     * of them -- the word `tur-owned-box-word` folds the field to is the
     * live constructor's box (0 for one without, `None`), and the box holds
     * a plain struct, so freeing it frees all. */
    ov_word_leaves_free(e, def, b, sp, sums, nsm, "s", "tur-owned-box-release",
                        binds, &nb, free_i, &nf);
    /* P7: each rc handle field's count.  Every handle the new value holds
     * carries a count of its own (R1: a fresh one, a clone -- a constructor
     * takes one for a handle read out of the global or through `@w`,
     * elab_clone_shared_rc; `@w` handed back whole takes one for each,
     * elab_clone_rc_fields -- a call's result, or a local moved in), so the
     * old one is released whatever the new value holds:
     *   __ov_old_ri  (tur-owned-box-word (& (. g h)))
     *   (tur-owned-rc-release __ov_old_ri) */
    for (uint32_t ri = 0; ri < nrc; ri++) {
        char oldn[32];
        snprintf(oldn, sizeof oldn, "__ov_old_r%u", (unsigned)ri);
        Form *ow_b[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                          ov_leaf_form(e, def, &rcs[ri], b->name, sp) };
        Form *ow_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-box-word")),
                          form_list(a, sp, ow_b, 2) };
        binds[nb++] = form_sym(a, sp, intern_cstr(e->st, oldn));
        binds[nb++] = form_list(a, sp, ow_i, 2);
        Form *rel_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-rc-release")),
                           form_sym(a, sp, intern_cstr(e->st, oldn)) };
        free_i[nf++] = form_list(a, sp, rel_i, 2);
    }
    free_i[nf++] = form_int(a, sp, 0);
    Form *free_now = form_list(a, sp, free_i, nf);
    Form *free_later = form_list(a, sp, free_i, nf);
    Form *set_i[3] = { call->as.list.items[0], form_sym(a, sp, b->name),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")) };
    Form *state_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-state")),
                         form_int(a, sp, ov_place_wire_id(b)) };
    Form *sbind_i[2] = { form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")),
                         form_list(a, sp, state_i, 2) };
    Form *eq1_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")), form_int(a, sp, 1) };
    Form *now_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                       form_list(a, sp, eq1_i, 3), free_now };
    Form *eq2_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")), form_int(a, sp, 2) };
    Form *fn_i[3] = { form_sym(a, sp, intern_cstr(e->st, "fn")), form_vec(a, sp, NULL, 0),
                      free_later };
    Form *park_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-park")),
                        form_int(a, sp, ov_place_wire_id(b)), form_list(a, sp, fn_i, 3) };
    Form *later_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                         form_list(a, sp, eq2_i, 3), form_list(a, sp, park_i, 3) };
    Form *slet_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                        form_vec(a, sp, sbind_i, 2),
                        form_list(a, sp, now_i, 3), form_list(a, sp, later_i, 3) };
    cl_i[ncli++] = form_int(a, sp, 0);
    Form *let_i[5] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                       form_vec(a, sp, binds, nb),
                       form_list(a, sp, set_i, 3), form_list(a, sp, cl_i, ncli),
                       form_list(a, sp, slet_i, 4) };
    return form_list(a, sp, let_i, 5);
}

/* `(set! G v)` on a container place (see above). */
static Form *ov_container_place_rewrite_set(Elab *e, const Form *call, const Binding *b) {
    Arena *a = e->arena;
    Span sp = call->span;
    OvKind k = (OvKind)b->owned_place_kind;
    bool cl = ov_place_closures(b);   /* free each closure with it */
    Form *id = form_int(a, sp, ov_place_wire_id(b));
    /* The new value is bound before the store, where nothing gives it the
     * global's type: `(mutmap-new)` alone leaves K and V open.  Ascribe it. */
    Form *nv = (Form *)call->as.list.items[2];
    Form *tf = ov_type_form(e, &b->type, sp, 0);
    if (tf) {
        Form *asc_i[3] = { form_sym(a, nv->span, e->sym_ascribe), nv, tf };
        nv = form_list(a, nv->span, asc_i, 3);
    }
    Form *binds_i[4] = { form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")),
                         nv,
                         form_sym(a, sp, intern_cstr(e->st, "__ov_place_old")),
                         form_sym(a, sp, b->name) };
    Form *set_i[3] = { call->as.list.items[0], form_sym(a, sp, b->name),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_new")) };
    Form *state_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-state")), id };
    Form *sbind_i[2] = { form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")),
                         form_list(a, sp, state_i, 2) };
    /* (when (= s 1) FREE) */
    Form *eq1_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")),
                       form_int(a, sp, 1) };
    Form *now_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                       form_list(a, sp, eq1_i, 3),
                       ov_drop_form(e, ov_sym_target, "__ov_place_old", k, cl,
                                    ov_elem_desc(&b->type), ov_mm_boxed_vals(&b->type), sp) };
    /* (when (= s 2) (tur-owned-place-park ID (fn [] : int (do FREE 0)))) */
    Form *eq2_i[3] = { form_sym(a, sp, intern_cstr(e->st, "=")),
                       form_sym(a, sp, intern_cstr(e->st, "__ov_place_s")),
                       form_int(a, sp, 2) };
    Form *tdo_i[3] = { form_sym(a, sp, intern_cstr(e->st, "do")),
                       ov_drop_form(e, ov_sym_target, "__ov_place_old", k, cl,
                                    ov_elem_desc(&b->type), ov_mm_boxed_vals(&b->type), sp),
                       form_int(a, sp, 0) };
    Form *fn_i[3] = { form_sym(a, sp, intern_cstr(e->st, "fn")),
                      form_vec(a, sp, NULL, 0),
                      form_list(a, sp, tdo_i, 3) };
    Form *park_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-park")),
                        form_int(a, sp, ov_place_wire_id(b)),
                        form_list(a, sp, fn_i, 3) };
    Form *later_i[3] = { form_sym(a, sp, intern_cstr(e->st, "when")),
                         form_list(a, sp, eq2_i, 3),
                         form_list(a, sp, park_i, 3) };
    Form *slet_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                        form_vec(a, sp, sbind_i, 2),
                        form_list(a, sp, now_i, 3),
                        form_list(a, sp, later_i, 3) };
    Form *let_i[4] = { form_sym(a, sp, intern_cstr(e->st, "let")),
                       form_vec(a, sp, binds_i, 4),
                       form_list(a, sp, set_i, 3),
                       form_list(a, sp, slet_i, 4) };
    return form_list(a, sp, let_i, 4);
}

/* Field `name` of struct place `g`, when it is one of its containers. */
static bool ov_struct_place_field_named(const Binding *g, const char *name) {
    const AdtDef *def = g ? ov_byval_struct(&g->type) : NULL;
    if (!def || !name) return false;
    const CtorDef *c = def->ctors[0];
    for (uint32_t fi = 0; fi < c->n_fields; fi++)
        if (c->fields[fi].name && strcmp(c->fields[fi].name, name) == 0)
            return ov_struct_place_field_is_container(g, fi) || ov_struct_field_optc(def, fi) ||
                   ov_struct_field_csum(def, fi, NULL);
    return false;
}

/* P7 S4: a Form that reads a container of a struct place through a nested
 * part -- `(. (. g inner) items)`, `(.items (.inner g))`: the place, with
 * the container's type in *t.  Two steps or more (one is the field case of
 * ov_form_container_place). */
/* A Form that reads field `*fi` of `*holder` through a struct place's
 * nested parts (inline or boxed) -- `(. (. g a) b)`, `(.b (.a g))`, `*n`
 * steps: the place, or NULL. */
static Binding *ov_form_place_field(Elab *e, const Form *f, const AdtDef **holder,
                                    uint32_t *fi_out, uint32_t *n_out) {
    const char *names[OV_LEAF_DEPTH + 1];
    uint32_t n = 0;
    for (int guard = 0; guard < 16; guard++) {
        while (f && f->tag == F_LIST && f->as.list.len == 3 && f->as.list.items[0] &&
               f->as.list.items[0]->tag == F_SYM &&
               f->as.list.items[0]->as.sym == e->sym_ascribe)
            f = f->as.list.items[1];
        if (!f) return NULL;
        if (f->tag == F_SYM) break;
        if (f->tag != F_LIST || f->as.list.len < 2 || !f->as.list.items[0] ||
            f->as.list.items[0]->tag != F_SYM || !f->as.list.items[0]->as.sym ||
            n >= OV_LEAF_DEPTH)
            return NULL;
        const char *h = f->as.list.items[0]->as.sym->name;
        if (strcmp(h, ".") == 0 && f->as.list.len == 3 && f->as.list.items[2] &&
            f->as.list.items[2]->tag == F_SYM && f->as.list.items[2]->as.sym)
            names[n++] = f->as.list.items[2]->as.sym->name;
        else if (h[0] == '.' && h[1] && f->as.list.len == 2)
            names[n++] = h + 1;
        else
            return NULL;
        f = f->as.list.items[1];
    }
    if (n < 1 || !f || f->tag != F_SYM) return NULL;
    Binding *b = scope_lookup(e->scope, f->as.sym);
    if (!b || b->owned_place_kind != OV_STRUCT_PLACE) return NULL;
    const AdtDef *d = ov_byval_struct(&b->type);
    for (int i = (int)n - 1; i >= 0; i--) {
        if (!d) return NULL;
        int64_t hit = -1;
        for (uint32_t fi = 0; fi < d->ctors[0]->n_fields; fi++)
            if (d->ctors[0]->fields[fi].name && strcmp(d->ctors[0]->fields[fi].name, names[i]) == 0)
                hit = fi;
        if (hit < 0) return NULL;
        if (i == 0) {
            *holder = d;
            *fi_out = (uint32_t)hit;
            *n_out = n;
            return b;
        }
        d = ov_field_part(d, (uint32_t)hit, 1);
    }
    return NULL;
}

/* P7: a Form that reads an rc handle field or a glued sum field of a
 * struct place, `(. g h)` / `(.h g)`: the place. */
static bool ov_glued_sum_one_box(const Type *t);
static Binding *ov_form_word_leaf(Elab *e, const Form *f) {
    /* `(cur)`, a getter of a struct place's optional struct. */
    if (f && f->tag == F_LIST && f->as.list.len == 1 && f->as.list.items[0] &&
        f->as.list.items[0]->tag == F_SYM) {
        Binding *fb = scope_lookup(e->scope, f->as.list.items[0]->as.sym);
        if (fb && fb->is_global && fb->owned_reads_checked && fb->owned_returns_place &&
            fb->owned_returns_place <= g_ov_n_places &&
            g_ov_places[fb->owned_returns_place]->owned_place_kind == OV_STRUCT_PLACE)
            return g_ov_places[fb->owned_returns_place];
        return NULL;
    }
    const AdtDef *hd = NULL;
    uint32_t hfi = 0, hn = 0;
    Binding *pb = ov_form_place_field(e, f, &hd, &hfi, &hn);
    if (!pb || !hd || hfi >= hd->ctors[0]->n_fields || hn < 1) return NULL;
    const CtorField *fl = &hd->ctors[0]->fields[hfi];
    if (fl->kind == TY_RC) return hn == 1 ? pb : NULL;
    if (fl->full_type && !fl->drop_inner_def && ov_glued_sum_one_box(fl->full_type)) return pb;
    return NULL;
}

static Binding *ov_form_struct_leaf(Elab *e, const Form *f, const Type **t) {
    const AdtDef *hd = NULL;
    uint32_t hfi = 0, hn = 0;
    Binding *pb = ov_form_place_field(e, f, &hd, &hfi, &hn);
    if (!pb || hn < 2) return NULL;
    const Type *ft = hd->ctors[0]->fields[hfi].full_type;
    OvKind k;
    bool cl;
    /* P7: a sum of containers too (no closures in it; a defdata's type is
     * erased, so *t is left NULL). */
    if (ov_struct_field_csum(hd, hfi, NULL)) {
        if (t) *t = NULL;
        return pb;
    }
    if (!ft || (!ov_drop_eligible(ft, &k, &cl) && !ov_struct_field_optc(hd, hfi))) return NULL;
    if (t) *t = ft;
    return pb;
}

/* The container place a Form names: the bare symbol, `(:: g T)`, or a
 * container field of a struct place, `(. g f)` / `(.f g)`. */
static Binding *ov_form_container_place(Elab *e, const Form *f) {
    {
        Binding *lb = ov_form_struct_leaf(e, f, NULL);   /* P7 S4 */
        if (lb) return lb;
    }
    /* P7: `(cur)`, a getter of a sum place (owned_returns_place). */
    if (f && f->tag == F_LIST && f->as.list.len == 1 && f->as.list.items[0] &&
        f->as.list.items[0]->tag == F_SYM) {
        Binding *fb = scope_lookup(e->scope, f->as.list.items[0]->as.sym);
        if (fb && fb->is_global && fb->owned_reads_checked && fb->owned_returns_place &&
            fb->owned_returns_place <= g_ov_n_places &&
            g_ov_places[fb->owned_returns_place]->owned_place_kind != OV_STRUCT_PLACE)
            return g_ov_places[fb->owned_returns_place];
        return NULL;
    }
    for (int guard = 0; f && guard < 4; guard++) {
        if (f->tag == F_SYM) {
            Binding *b = scope_lookup(e->scope, f->as.sym);
            return (b && b->owned_place_id && b->owned_place_kind) ? b : NULL;
        }
        if (f->tag == F_LIST && f->as.list.len >= 2 && f->as.list.items[0] &&
            f->as.list.items[0]->tag == F_SYM && f->as.list.items[0]->as.sym) {
            const char *h = f->as.list.items[0]->as.sym->name;
            const Form *sv = NULL, *fld = NULL;
            /* P7 S2: `(& g)`, a struct place lent whole by reference; P7, any
             * place, or a struct place's container, `(& (. g f))`. */
            if (strcmp(h, "&") == 0 && f->as.list.len == 2 && f->as.list.items[1]) {
                const Form *in = f->as.list.items[1];
                if (in->tag == F_SYM) {
                    Binding *b = scope_lookup(e->scope, in->as.sym);
                    return (b && b->owned_place_id && b->owned_place_kind) ? b : NULL;
                }
                if (in->tag == F_LIST && in->as.list.len >= 2 && in->as.list.items[0] &&
                    in->as.list.items[0]->tag == F_SYM && in->as.list.items[0]->as.sym &&
                    strcmp(in->as.list.items[0]->as.sym->name, "&") != 0)
                    return ov_form_container_place(e, in);
                return NULL;
            }
            if (strcmp(h, ".") == 0 && f->as.list.len == 3) {
                sv = f->as.list.items[1];
                fld = f->as.list.items[2];
            } else if (h[0] == '.' && h[1] && f->as.list.len == 2) {
                sv = f->as.list.items[1];
            }
            if (sv && sv->tag == F_SYM) {
                Binding *b = scope_lookup(e->scope, sv->as.sym);
                const char *fname = fld && fld->tag == F_SYM && fld->as.sym ? fld->as.sym->name
                                  : (!fld ? h + 1 : NULL);
                if (b && b->owned_place_kind == OV_STRUCT_PLACE &&
                    ov_struct_place_field_named(b, fname))
                    return b;
                if (b && b->owned_place_kind == OV_STRUCT_PLACE) return NULL;
            }
        }
        if (f->tag == F_LIST && f->as.list.len == 3 && f->as.list.items[0] &&
            f->as.list.items[0]->tag == F_SYM && f->as.list.items[0]->as.sym == e->sym_ascribe) {
            f = f->as.list.items[1];
            continue;
        }
        return NULL;
    }
    return NULL;
}

/* `(vec-get G i)` / `(mutmap-get G h k)` of a place whose elements are
 * closures: a read that hands out a closure the place's free would free. */
/* Does the place container Form `f` names own closures?  A container
 * place's elements, or (P7 S3) a struct place field's, `(. g f)` / `(.f g)`. */
static bool ov_form_closures(Elab *e, const Form *f) {
    {
        const Type *lt = NULL;   /* P7 S4: through a nested part */
        if (ov_form_struct_leaf(e, f, &lt)) return ov_type_elem_closures(lt);
    }
    Binding *b = ov_form_container_place(e, f);
    if (!b) return false;
    if (b->owned_place_kind != OV_STRUCT_PLACE) return ov_place_closures(b);
    while (f && f->tag == F_LIST && f->as.list.len == 3 && f->as.list.items[0] &&
           f->as.list.items[0]->tag == F_SYM && f->as.list.items[0]->as.sym == e->sym_ascribe)
        f = f->as.list.items[1];
    if (!f || f->tag != F_LIST || f->as.list.len < 2 || !f->as.list.items[0] ||
        f->as.list.items[0]->tag != F_SYM || !f->as.list.items[0]->as.sym)
        return false;
    const char *h = f->as.list.items[0]->as.sym->name;
    const char *fname = NULL;
    if (strcmp(h, ".") == 0 && f->as.list.len == 3 && f->as.list.items[2] &&
        f->as.list.items[2]->tag == F_SYM && f->as.list.items[2]->as.sym)
        fname = f->as.list.items[2]->as.sym->name;
    else if (h[0] == '.' && h[1] && f->as.list.len == 2)
        fname = h + 1;
    const AdtDef *def = ov_byval_struct(&b->type);
    if (!def || !fname) return false;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++)
        if (def->ctors[0]->fields[fi].name && strcmp(def->ctors[0]->fields[fi].name, fname) == 0)
            return ov_field_closures(def, fi);
    return false;
}

/* P7 S3: `(. g f)` / `(.f g)` naming a closure field of struct place g --
 * or (P7) a boxed part's, `(. (. g inner) f)`. */
static Binding *ov_form_closure_field_place(Elab *e, const Form *f) {
    const AdtDef *hd = NULL;
    uint32_t hfi = 0, hn = 0;
    Binding *b = ov_form_place_field(e, f, &hd, &hfi, &hn);
    return (b && ov_struct_closure_field(hd, hfi)) ? b : NULL;
}

/* P7 N: does the place container Form `f` names own containers (freed with
 * it)?  Its type's elements, a container place's or a struct field's. */
static bool ov_form_elem_containers(Elab *e, const Form *f) {
    {
        const Type *lt = NULL;
        if (ov_form_struct_leaf(e, f, &lt)) return lt && ov_elem_desc(lt) != 0;   /* P7 S4 */
    }
    Binding *b = ov_form_container_place(e, f);
    if (!b) return false;
    if (b->owned_place_kind == OV_SUM_PLACE || b->owned_place_kind == OV_CSUM_PLACE ||
        b->owned_place_kind == OV_DSUM_PLACE)
        return false;
    if (b->owned_place_kind == OV_OPTC_PLACE) {
        Type in;
        return ov_optc_inner(&b->type, &in) && ov_elem_desc(&in) != 0;
    }
    if (b->owned_place_kind != OV_STRUCT_PLACE) return ov_elem_desc(&b->type) != 0;
    while (f && f->tag == F_LIST && f->as.list.len == 3 && f->as.list.items[0] &&
           f->as.list.items[0]->tag == F_SYM && f->as.list.items[0]->as.sym == e->sym_ascribe)
        f = f->as.list.items[1];
    if (!f || f->tag != F_LIST || f->as.list.len < 2 || !f->as.list.items[0] ||
        f->as.list.items[0]->tag != F_SYM || !f->as.list.items[0]->as.sym)
        return false;
    const char *h = f->as.list.items[0]->as.sym->name;
    const char *fname = NULL;
    if (strcmp(h, ".") == 0 && f->as.list.len == 3 && f->as.list.items[2] &&
        f->as.list.items[2]->tag == F_SYM && f->as.list.items[2]->as.sym)
        fname = f->as.list.items[2]->as.sym->name;
    else if (h[0] == '.' && h[1] && f->as.list.len == 2)
        fname = h + 1;
    const AdtDef *def = ov_byval_struct(&b->type);
    if (!def || !fname) return false;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++)
        if (def->ctors[0]->fields[fi].name && strcmp(def->ctors[0]->fields[fi].name, fname) == 0)
            return def->ctors[0]->fields[fi].full_type &&
                   ov_elem_desc(def->ctors[0]->fields[fi].full_type) != 0;
    return false;
}

/* P7 N: `(vec-get G i)` of a place whose elements are containers, or a read
 * out of such a read, `(vec-get (vec-get G i) j)` (counted whatever the
 * inner element is: an extra count only defers a free). */
static Binding *ov_form_elem_container_read_place(Elab *e, const Form *f) {
    for (int depth = 0; depth < 6; depth++) {
        if (!f || f->tag != F_LIST || f->as.list.len < 2) return NULL;
        const Form *h = f->as.list.items[0];
        if (!h || h->tag != F_SYM || !h->as.sym || !ov_read_op_name(h->as.sym->name))
            return NULL;
        const Form *c = f->as.list.items[1];
        Binding *pb = ov_form_container_place(e, c);
        if (pb) return ov_form_elem_containers(e, c) ? pb : NULL;
        f = c;
    }
    return NULL;
}

static Binding *ov_form_elem_read_place(Elab *e, const Form *f) {
    if (!f || f->tag != F_LIST || f->as.list.len < 2) return NULL;
    const Form *h = f->as.list.items[0];
    if (!h || h->tag != F_SYM || !h->as.sym || !ov_read_op_name(h->as.sym->name))
        return NULL;
    Binding *pb = ov_form_container_place(e, f->as.list.items[1]);
    if (pb && ov_form_closures(e, f->as.list.items[1])) return pb;
    /* P7 N: an inner container handed to code that may reassign the
     * global holds what its free would free. */
    return ov_form_elem_container_read_place(e, f);
}

/* Wrap `inner` so the places in `ids` count while it runs:
 *   (do (enter a) (enter b) (defer (leave a) (leave b)) inner)
 * The `do` is a scope, so the leaves run when `inner` is done -- after its
 * value is computed, whatever its type, and on a `return` out of it. */
static Form *ov_wrap_counted(Elab *e, Form *inner, const int64_t *ids, uint32_t n) {
    Arena *a = e->arena;
    Span sp = inner->span;
    Form **do_i = (Form **)arena_alloc(a, (n + 3) * sizeof(Form *));
    Form **def_i = (Form **)arena_alloc(a, (n + 1) * sizeof(Form *));
    do_i[0] = form_sym(a, sp, intern_cstr(e->st, "do"));
    def_i[0] = form_sym(a, sp, intern_cstr(e->st, "defer"));
    for (uint32_t i = 0; i < n; i++) {
        Form **en = (Form **)arena_alloc(a, 2 * sizeof(Form *));
        en[0] = form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-enter"));
        en[1] = form_int(a, sp, ids[i]);
        do_i[1 + i] = form_list(a, sp, en, 2);
        Form **lv = (Form **)arena_alloc(a, 2 * sizeof(Form *));
        lv[0] = form_sym(a, sp, intern_cstr(e->st, "tur-owned-place-leave"));
        lv[1] = form_int(a, sp, ids[i]);
        def_i[1 + i] = form_list(a, sp, lv, 2);
    }
    do_i[1 + n] = form_list(a, sp, def_i, n + 1);
    do_i[2 + n] = inner;
    return form_list(a, sp, do_i, n + 3);
}

/* Add `b`'s wire id to `ids` once. */
static void ov_add_place_id(int64_t *ids, uint32_t *n, uint32_t cap, const Binding *b) {
    int64_t w = ov_place_wire_id(b);
    for (uint32_t i = 0; i < *n; i++) if (ids[i] == w) return;
    if (*n < cap) ids[(*n)++] = w;
}

/* P7: a `match` on an optional container place binds its container in an
 * arm, so it is counted while it runs: a `set!` under it parks the free. */
Form *elab_owned_place_rewrite_match(Elab *e, Form *m) {
    if (!g_opt_owned_containers || g_interpret_mode || !m || m->tag != F_LIST ||
        m->as.list.len < 3 || m == g_ov_place_skip)
        return NULL;
    const Form *s = m->as.list.items[1];
    if (s && s->tag == F_SYM && s->as.sym == e->sym_caret_non_exhaustive && m->as.list.len >= 4)
        s = m->as.list.items[2];
    Binding *pb = ov_form_container_place(e, s);
    if (pb && pb->owned_place_kind == OV_STRUCT_PLACE) {
        /* P7: a struct place's optional container field. */
        const AdtDef *hd = NULL;
        uint32_t hfi = 0, hn = 0;
        if (ov_form_place_field(e, s, &hd, &hfi, &hn) != pb ||
            (!ov_struct_field_optc(hd, hfi) && !ov_struct_field_csum(hd, hfi, NULL)))
            return NULL;
    } else if (!pb || (pb->owned_place_kind != OV_OPTC_PLACE &&
                       pb->owned_place_kind != OV_CSUM_PLACE &&
                       pb->owned_place_kind != OV_DSUM_PLACE)) {
        return NULL;
    }
    int64_t ids[1];
    uint32_t n = 0;
    ov_add_place_id(ids, &n, 1, pb);
    return ov_wrap_counted(e, m, ids, n);
}

/* A call that holds a container place while Turmeric code runs: the place
 * is an argument and the callee is a Turmeric function (or an inline-C one
 * that takes a function), or a later argument is itself a call. */
static Form *ov_container_place_rewrite_call(Elab *e, Form *call) {
    if (call->as.list.len < 1) return NULL;
    const Form *head = call->as.list.items[0];
    /* `((vec-get G i) x)`: a call through a closure element runs it while
     * the place holds it.  P7 S3: so does `((. G f) x)`, through a closure
     * field. */
    {
        Binding *hb = ov_form_elem_read_place(e, head);
        if (!hb) hb = ov_form_closure_field_place(e, head);
        if (hb) {
            int64_t ids[1] = { ov_place_wire_id(hb) };
            return ov_wrap_counted(e, call, ids, 1);
        }
    }
    if (call->as.list.len < 2) return NULL;
    Binding *fb = (head && head->tag == F_SYM) ? scope_lookup(e->scope, head->as.sym) : NULL;
    /* A macro (no binding) expands to calls and `let`s, which count. */
    if (!fb) return NULL;
    /* A constructor runs no code: it only stores what it is handed. */
    if (head->as.sym && elab_lookup_ctor(e, head->as.sym)) return NULL;
    bool runs_code = true;
    if (fb->body_is_inline_c) {
        runs_code = false;
        if (fb->type.kind == TY_FN)
            for (uint32_t i = 0; i < fb->type.as.fn.arity && !runs_code; i++) {
                const Type *at = (fb->type.as.fn.arg_full_types &&
                                  fb->type.as.fn.arg_full_types[i])
                                     ? fb->type.as.fn.arg_full_types[i] : NULL;
                if ((at && at->kind == TY_FN) ||
                    (!at && fb->type.as.fn.arg_kinds[i] == TY_FN))
                    runs_code = true;
            }
    } else if (ov_identity_param(fb)) {
        runs_code = false;   /* tur-map-kcheck: its value is its argument */
    }
    int64_t ids[8];
    uint32_t n = 0;
    bool seen = false;
    for (uint32_t i = 1; i < call->as.list.len; i++) {
        const Form *a = call->as.list.items[i];
        Binding *pb = ov_form_container_place(e, a);
        /* P7: an rc handle field or a glued sum field, lent: a `set!` under
         * the call parks the release of its count or the free of its
         * payload. */
        if (!pb) pb = ov_form_word_leaf(e, a);
        /* A closure element handed to code that may call it. */
        if (!pb && runs_code) {
            Binding *rb = ov_form_elem_read_place(e, a);
            if (rb) { seen = true; ov_add_place_id(ids, &n, 8, rb); continue; }
        }
        /* P7 N: an inner container read out of the place, handed to an
         * operation whose later argument runs code (below), as the place
         * itself is. */
        if (!pb) pb = ov_form_elem_container_read_place(e, a);
        if (pb) {
            seen = true;
            if (runs_code) ov_add_place_id(ids, &n, 8, pb);
            else if (!ov_identity_param(fb) && i + 1 < call->as.list.len) {
                /* A later argument that is a call runs after the read (an
                 * address-of or an ascription runs nothing). */
                for (uint32_t j = i + 1; j < call->as.list.len; j++) {
                    const Form *f = call->as.list.items[j];
                    if (!f || f->tag != F_LIST || f->as.list.len == 0) continue;
                    const Form *h = f->as.list.items[0];
                    if (h && h->tag == F_SYM && h->as.sym &&
                        (strcmp(h->as.sym->name, "&") == 0 || h->as.sym == e->sym_ascribe))
                        continue;
                    ov_add_place_id(ids, &n, 8, pb);
                    break;
                }
            }
        }
    }
    if (!seen || n == 0) return NULL;
    return ov_wrap_counted(e, call, ids, n);
}

/* A `let` a stdlib macro wrote (its locals are `__tur_` names) that binds a
 * container place: counted for its scope, since its later bindings and its
 * body run while the local holds the container.  A `let` of the program's
 * own that binds one is R2's (it is refused once the global is reassigned).
 * P7 N: any `let` that binds an inner container read out of a place is
 * counted too (R2 keeps the local in the `let`). */
Form *elab_owned_place_rewrite_let(Elab *e, Form *let_form) {
    if (!g_opt_owned_containers || g_interpret_mode || !let_form ||
        let_form->tag != F_LIST || let_form->as.list.len < 3 || let_form == g_ov_place_skip)
        return NULL;
    const Form *bv = let_form->as.list.items[1];
    if (!bv || bv->tag != F_VEC) return NULL;
    int64_t ids[8];
    uint32_t n = 0;
    for (uint32_t i = 0; i + 1 < bv->as.list.len; i += 2) {
        const Form *nm = bv->as.list.items[i];
        if (!nm || nm->tag != F_SYM || !nm->as.sym) continue;
        /* P7 N: a `let` -- the program's or a macro's -- that binds an inner
         * container read out of a place holds it for its scope. */
        Binding *rb = ov_form_elem_container_read_place(e, bv->as.list.items[i + 1]);
        if (rb) { ov_add_place_id(ids, &n, 8, rb); continue; }
        if (strncmp(nm->as.sym->name, "__tur_", 6) != 0) continue;
        Binding *pb = ov_form_container_place(e, bv->as.list.items[i + 1]);
        if (pb) ov_add_place_id(ids, &n, 8, pb);
    }
    if (n == 0) return NULL;
    return ov_wrap_counted(e, let_form, ids, n);
}

/* ---- R2 for a container place: every use lends it ---- */

typedef struct {
    const Binding *alias[16];   /* `__tur_` macro locals bound to a place */
    const Binding *of[16];      /* ...and the place each names */
    bool closures[16];          /* ...and whether its container owns closures */
    uint32_t n;
} OvGp;

/* `(do (tur-owned-place-enter ID) ... (defer ...) X)`: ov_wrap_counted's. */
static bool ov_counted_wrapper(const Expr *x) {
    if (!x || x->kind != EX_DO || x->as.do_.n < 3) return false;
    const Expr *c = ov_peel(x->as.do_.items[0]);
    return c && c->kind == EX_CALL && !c->as.call_.fn_expr && c->as.call_.fn_binding &&
           ov_sym_is(c->as.call_.fn_binding->name, "tur-owned-place-enter");
}

/* P7 S4: the struct place `x` reads into, with the path of the read,
 * `(. (. g f0) f1)`. */
static const Binding *ov_struct_place_path(const Expr *x, OvLeaf *p) {
    uint8_t rev[OV_LEAF_DEPTH];
    uint32_t n = 0;
    x = ov_peel(x);
    while (x && x->kind == EX_GET_FIELD && n < OV_LEAF_DEPTH) {
        if (x->as.get_field_.field_idx > 255) return NULL;
        rev[n++] = (uint8_t)x->as.get_field_.field_idx;
        x = ov_peel(x->as.get_field_.struct_expr);
    }
    if (!x || x->kind != EX_VAR || !x->as.var.binding || n == 0 ||
        x->as.var.binding->owned_place_kind != OV_STRUCT_PLACE)
        return NULL;
    p->n = (uint8_t)n;
    for (uint32_t i = 0; i < n; i++) p->idx[i] = rev[n - 1 - i];
    return x->as.var.binding;
}

/* `x` reads one of a struct place's containers (a leaf): that place. */
static const Binding *ov_struct_place_leaf(const Expr *x) {
    OvLeaf p;
    const Binding *g = ov_struct_place_path(x, &p);
    if (!g) return NULL;
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t n = ov_struct_leaves(ov_byval_struct(&g->type), ls);
    for (uint32_t li = 0; li < n; li++)
        if (!ls[li].cl && ls[li].n == p.n && memcmp(ls[li].idx, p.idx, p.n) == 0) return g;
    return NULL;
}

/* P7: `x` reads one of a struct place's rc handle fields: that place. */
static const Binding *ov_struct_place_rc_leaf(const Expr *x) {
    OvLeaf p;
    const Binding *g = ov_struct_place_path(x, &p);
    if (!g) return NULL;
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t n = ov_struct_rcs(ov_byval_struct(&g->type), ls);
    for (uint32_t li = 0; li < n; li++)
        if (ls[li].n == p.n && memcmp(ls[li].idx, p.idx, p.n) == 0) return g;
    return NULL;
}

/* P7: `x` reads one of a struct place's glued sum fields, `(. g sel)` of an
 * `(Option Pos)`: that place.  The value is inline, but its payload box is
 * the place's. */
static const Binding *ov_struct_place_sum_leaf(const Expr *x) {
    OvLeaf p;
    const Binding *g = ov_struct_place_path(x, &p);
    if (!g) return NULL;
    OvLeaf ls[OV_MAX_LEAVES];
    uint32_t n = ov_struct_sums(ov_byval_struct(&g->type), ls);
    for (uint32_t li = 0; li < n; li++)
        if (ls[li].n == p.n && memcmp(ls[li].idx, p.idx, p.n) == 0) return g;
    return NULL;
}

/* P7: a value read out of an rc payload that holds nothing of the block --
 * a scalar, or a by-value struct of them -- so a `set!` that releases the
 * handle cannot free it under its reader. */
static bool ov_rc_plain_read(const Type *t, int d) {
    if (!t || d > 4) return false;
    if (ov_scalar_kind(t->kind)) return true;
    const AdtDef *def = ov_byval_struct(t);
    if (!def) return false;
    const CtorDef *c = def->ctors[0];
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        if (c->fields[fi].full_type) {
            if (!ov_rc_plain_read(c->fields[fi].full_type, d + 1)) return false;
        } else if (!ov_scalar_kind(c->fields[fi].kind) || c->fields[fi].drop_inner_def) {
            return false;
        }
    }
    return true;
}

/* P7: `x` reads through a struct place's rc handle, `@(. g h)`, perhaps a
 * field of what it reads, `(. @(. g h) f)`: that place. */
static const Binding *ov_rc_payload_read(const Expr *x) {
    x = ov_peel(x);
    for (int d = 0; x && x->kind == EX_GET_FIELD && d < OV_LEAF_DEPTH; d++)
        x = ov_peel(x->as.get_field_.struct_expr);
    if (!x || x->kind != EX_DEREF) return NULL;
    return ov_struct_place_rc_leaf(x->as.deref_.expr);
}

/* `x` reads a nested part of a struct place -- a struct that holds some of
 * its containers: that place. */
static const Binding *ov_struct_place_part(const Expr *x) {
    OvLeaf p;
    const Binding *g = ov_struct_place_path(x, &p);
    const AdtDef *d = g ? ov_byval_struct(&g->type) : NULL;
    for (uint32_t i = 0; d && i < p.n; i++) {
        if (p.idx[i] >= d->ctors[0]->n_fields) return NULL;
        const AdtDef *nd = ov_field_part(d, p.idx[i], 1);   /* inline or boxed */
        if (i + 1 == p.n) return nd ? g : NULL;
        d = nd;
    }
    return NULL;
}

/* P7: `x` is `(cur)`, a checked getter of a sum place or of a struct
 * place's optional struct: that place. */
static const Binding *ov_sum_getter_call(const Expr *x) {
    x = ov_peel(x);
    if (!x || x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor ||
        x->as.call_.n_args != 0 || !call_dispatch_is_static(x) || !ov_sum_place_type(&x->type))
        return NULL;
    const Binding *fb = x->as.call_.fn_binding;
    if (!fb || !fb->is_global || !fb->owned_reads_checked || !fb->owned_returns_place ||
        fb->owned_returns_place > g_ov_n_places)
        return NULL;
    return g_ov_places[fb->owned_returns_place];
}

/* P7: `se` is a carrier sum place's `match` binder of a struct of containers
 * -- `g` in `(match mode (Running g) ...)`, a copy sharing them: that place. */
static const Binding *ov_gp_cstruct_alias(const OvGp *w, const Expr *se) {
    se = ov_peel(se);
    if (!se || se->kind != EX_VAR || !se->as.var.binding ||
        !ov_csum_type_cstruct(&se->as.var.binding->type))
        return NULL;
    for (uint32_t i = 0; i < w->n; i++)
        if (w->alias[i] == se->as.var.binding) return w->of[i];
    return NULL;
}

/* ...and `x` reads a container of it, `(. g items)`: the place's own. */
static const Binding *ov_gp_cstruct_leaf(const OvGp *w, const Expr *x) {
    x = ov_peel(x);
    if (!x || x->kind != EX_GET_FIELD ||
        (!ov_is_container(&x->type) && !ov_csum_type_closure(&x->type)))
        return NULL;
    return ov_gp_cstruct_alias(w, x->as.get_field_.struct_expr);
}

static const Binding *ov_gp_place(const OvGp *w, const Expr *x) {
    x = ov_peel(x);
    if (!x) return NULL;
    if (x->kind == EX_BORROW_IMMUT) {
        /* `(& g)` of a place, or (P7) `(& (. g f))` of a struct place's
         * container: lent by reference. */
        const Expr *in = ov_peel(x->as.borrow_immut_.expr);
        const Binding *sb = (in && in->kind == EX_VAR) ? in->as.var.binding : NULL;
        if (sb) return (sb->owned_place_id && sb->owned_place_kind) ? sb : NULL;
        if (in && in->kind == EX_GET_FIELD) {
            const Binding *lg = ov_struct_place_leaf(in);
            return lg ? lg : ov_gp_cstruct_leaf(w, in);
        }
        return NULL;
    }
    if (x->kind == EX_GET_FIELD) {
        const Binding *lg = ov_struct_place_leaf(x);
        return lg ? lg : ov_gp_cstruct_leaf(w, x);
    }
    if (x->kind == EX_VAR && x->as.var.binding) {
        const Binding *b = x->as.var.binding;
        if (b->owned_place_id && b->owned_place_kind) return b;
        for (uint32_t i = 0; i < w->n; i++) if (w->alias[i] == b) return w->of[i];
        return NULL;
    }
    if (x->kind == EX_CALL && !x->as.call_.fn_expr && !x->as.call_.ctor &&
        call_dispatch_is_static(x)) {
        uint32_t k = ov_identity_param(x->as.call_.fn_binding);
        if (k && k - 1 < x->as.call_.n_args) return ov_gp_place(w, x->as.call_.args[k - 1]);
        /* P7: a getter of a sum place reads it.  One not checked yet is
         * noted: this caller takes its value for an owner. */
        Binding *fb = (Binding *)x->as.call_.fn_binding;
        if (fb && fb->is_global && x->as.call_.n_args == 0 && ov_sum_place_type(&x->type)) {
            if (!fb->owned_reads_checked) fb->owned_seen_unchecked = true;
            else if (fb->owned_returns_place && fb->owned_returns_place <= g_ov_n_places)
                return g_ov_places[fb->owned_returns_place];
        }
    }
    if (ov_counted_wrapper(x)) return ov_gp_place(w, x->as.do_.items[x->as.do_.n - 1]);
    return NULL;
}

/* Does the place container `x` names own closures (freed with it)?  A
 * container place's elements, or (P7 S3) a struct place's field's. */
static bool ov_gp_closures(const OvGp *w, const Expr *x) {
    const Expr *p = ov_peel(x);
    if (!p) return false;
    if (p->kind == EX_VAR) {
        for (uint32_t i = 0; i < w->n; i++)
            if (w->alias[i] == p->as.var.binding) return w->closures[i];
    }
    if (ov_counted_wrapper(p)) return ov_gp_closures(w, p->as.do_.items[p->as.do_.n - 1]);
    if (p->kind == EX_CALL && !p->as.call_.fn_expr && !p->as.call_.ctor &&
        call_dispatch_is_static(p)) {
        uint32_t k = ov_identity_param(p->as.call_.fn_binding);
        if (k && k - 1 < p->as.call_.n_args) return ov_gp_closures(w, p->as.call_.args[k - 1]);
    }
    /* P7: a container of a sum place's struct binder, by its own type. */
    if (ov_gp_cstruct_leaf(w, p)) return ov_type_elem_closures(&p->type);
    const Binding *g = ov_gp_place(w, p);
    if (!g) return false;
    if (g->owned_place_kind != OV_STRUCT_PLACE) return ov_place_closures(g);
    /* The leaf's own type, at any depth (P7 S4). */
    return p->kind == EX_GET_FIELD && ov_type_elem_closures(&p->type);
}

static void ov_gp_walk(OvGp *w, const Expr *x, bool value_free);

/* The value a struct place's `set!` stores: R1 let its constructor take the
 * global's own container fields, which are not kept by that (the free keeps
 * what the new value holds).  The interpreter's elaboration binds the
 * arguments in a `let` around the call; both shapes are seen. */
static bool ov_gp_struct_field_read(const OvGp *w, const Expr *a);
/* P7 S2: the call a struct place's `set!` stores the value of, which may
 * take `(& g)` at its rebuild parameter (R1 checked the rest). */
static const Expr *g_ov_rebuild_call;
static void ov_gp_walk_struct_arg(OvGp *w, const Expr *ak);
static void ov_gp_walk_struct_value(OvGp *w, const Expr *v) {
    const Expr *c = ov_peel(v);
    /* P7: a sum place given its own value back keeps its box. */
    if (c && c->kind == EX_VAR && c->as.var.binding &&
        c->as.var.binding->owned_place_kind == OV_SUM_PLACE)
        return;
    {
        const Expr *in = ov_counted_wrapper(c) ? ov_peel(c->as.do_.items[c->as.do_.n - 1]) : c;
        if (in && in->kind == EX_CALL && !in->as.call_.ctor) {
            const Expr *saved = g_ov_rebuild_call;
            g_ov_rebuild_call = in;
            ov_gp_walk(w, v, false);
            g_ov_rebuild_call = saved;
            return;
        }
    }
    if (c && c->kind == EX_LET) {
        for (uint32_t j = 0; j < c->as.let_.n; j++)
            ov_gp_walk_struct_arg(w, c->as.let_.bindings[j].init);
        c = ov_peel(c->as.let_.body);
    }
    if (c && c->kind == EX_CALL && c->as.call_.ctor) {
        for (uint32_t k = 0; k < c->as.call_.n_args; k++)
            ov_gp_walk_struct_arg(w, c->as.call_.args[k]);
        return;
    }
    ov_gp_walk(w, v, false);
}

/* An argument of the stored value's constructor (or a local the
 * interpreter's `let` binds one to): the global's own field, read for R1; a
 * nested part's constructor, walked the same way (P7 S4); anything else is
 * an ordinary use. */
static void ov_gp_walk_struct_arg(OvGp *w, const Expr *ak) {
    if (ov_gp_struct_field_read(w, ak)) return;
    const Expr *pk = ov_peel(ak);
    if (pk && pk->kind == EX_LET) pk = ov_peel(pk->as.let_.body);
    /* (a boxed part's constructor too: ov_nested_part takes a struct of
     * closures by its type) */
    if (pk && pk->kind == EX_CALL && pk->as.call_.ctor && ov_nested_part(&pk->type, 1)) {
        ov_gp_walk_struct_value(w, ak);
        return;
    }
    ov_gp_walk(w, ak, false);
}

typedef struct { OvGp *w; } OvGpVisit;
static bool ov_gp_visit(const Expr *c, void *ud) {
    ov_gp_walk(((OvGpVisit *)ud)->w, c, false);
    return false;
}

static bool ov_gp_struct_field_read(const OvGp *w, const Expr *a) {
    if (ov_closure_field_read(ov_peel_fn_arg(a))) return true;   /* P7 S3 */
    if (ov_struct_place_sum_leaf(a)) return true;                 /* P7 (R1 claims it) */
    if (ov_struct_place_part(a)) return true;                     /* P7 S4 */
    const Binding *fg = ov_gp_place(w, a);
    const Expr *pk = ov_peel(a);
    return fg && fg->owned_place_kind == OV_STRUCT_PLACE && pk && pk->kind == EX_GET_FIELD;
}

/* P7: the value a deep sum place g's `set!` stores, as R1 took it
 * (ov_ds_tail): g itself where a new node holds it (a push), and a part of
 * g on its own as the whole value (a pop), are not kept by that -- the walk
 * keeps what the new value holds.  The rest is an ordinary use. */
static void ov_gp_walk_dsum_node(OvGp *w, const Expr *a, const Binding *g, const Expr *lt,
                                 int k);

/* A constructor's arguments (bound, maybe, by the interpreter's `let` `lt`,
 * which also walks: one bound to g is g, for its other uses). */
static void ov_gp_walk_dsum_ctor(OvGp *w, const Expr *c, const Binding *g, const Expr *lt,
                                 int k) {
    uint32_t saved = w->n;
    for (uint32_t j = 0; lt && j < lt->as.let_.n; j++) {
        const Expr *init = lt->as.let_.bindings[j].init;
        const Expr *pi = ov_peel(init);
        const Binding *lb = lt->as.let_.bindings[j].binding;
        if (pi && pi->kind == EX_VAR && pi->as.var.binding == g) {
            if (lb && w->n < 16) {
                w->closures[w->n] = false;
                w->alias[w->n] = lb;
                w->of[w->n] = g;
                w->n++;
            }
            continue;
        }
        ov_gp_walk_dsum_node(w, init, g, NULL, k + 1);
    }
    for (uint32_t i = 0; i < c->as.call_.n_args; i++)
        ov_gp_walk_dsum_node(w, c->as.call_.args[i], g, lt, k + 1);
    w->n = saved;
}

static void ov_gp_walk_dsum_node(OvGp *w, const Expr *a, const Binding *g, const Expr *lt,
                                 int k) {
    const Expr *c = ov_peel(a);
    if (!c) return;
    if (c->kind == EX_VAR && c->as.var.binding == g) return;
    if (c->kind == EX_VAR && lt)
        for (uint32_t j = 0; j < lt->as.let_.n; j++)
            if (lt->as.let_.bindings[j].binding == c->as.var.binding) {
                const Expr *pi = ov_peel(lt->as.let_.bindings[j].init);
                if (pi && pi->kind == EX_VAR && pi->as.var.binding == g) return;
            }
    if (k < 64 && c->kind == EX_CALL && c->as.call_.ctor) {
        ov_gp_walk_dsum_ctor(w, c, g, NULL, k);
        return;
    }
    if (k < 64 && c->kind == EX_LET) {
        const Expr *b = ov_peel(c->as.let_.body);
        if (b && b->kind == EX_CALL && b->as.call_.ctor) {
            ov_gp_walk_dsum_ctor(w, b, g, c, k);
            return;
        }
    }
    ov_gp_walk(w, a, false);
}

static void ov_gp_walk_dsum_value(OvGp *w, const Expr *v, const Binding *g, int k) {
    const Expr *c = ov_peel(v);
    if (!c) return;
    if (k > 32) { ov_gp_walk(w, v, false); return; }
    if (ov_counted_wrapper(c)) {
        for (uint32_t i = 0; i + 1 < c->as.do_.n; i++) ov_gp_walk(w, c->as.do_.items[i], true);
        ov_gp_walk_dsum_value(w, c->as.do_.items[c->as.do_.n - 1], g, k + 1);
        return;
    }
    /* kept whole, or popped */
    if (c->kind == EX_VAR && (c->as.var.binding == g || ov_gp_place(w, c) == g)) return;
    switch (c->kind) {
        case EX_CALL:
            if (c->as.call_.ctor) { ov_gp_walk_dsum_ctor(w, c, g, NULL, k); return; }
            break;
        case EX_LET:
        case EX_LETREC: {
            const Expr *b = ov_peel(c->as.let_.body);
            if (c->kind == EX_LET && b && b->kind == EX_CALL && b->as.call_.ctor) {
                ov_gp_walk_dsum_ctor(w, b, g, c, k);
                return;
            }
            for (uint32_t i = 0; i < c->as.let_.n; i++)
                ov_gp_walk(w, c->as.let_.bindings[i].init, false);
            ov_gp_walk_dsum_value(w, c->as.let_.body, g, k + 1);
            return;
        }
        case EX_IF:
            ov_gp_walk(w, c->as.if_.cond, true);
            ov_gp_walk_dsum_value(w, c->as.if_.then_, g, k + 1);
            ov_gp_walk_dsum_value(w, c->as.if_.else_or_null, g, k + 1);
            return;
        case EX_DO: {
            uint32_t nv = ov_do_value_items(c);
            for (uint32_t i = 0; i < c->as.do_.n; i++) {
                if (i + 1 == nv) ov_gp_walk_dsum_value(w, c->as.do_.items[i], g, k + 1);
                else ov_gp_walk(w, c->as.do_.items[i], true);
            }
            return;
        }
        case EX_MATCH: {
            bool own = ov_gp_place(w, c->as.match_.scrutinee) == g;
            if (!own) ov_gp_walk(w, c->as.match_.scrutinee, false);
            for (uint32_t i = 0; i < c->as.match_.n_arms; i++) {
                const MatchPattern *pt = &c->as.match_.arms[i].pattern;
                uint32_t saved = w->n;
                if (own && pt->is_var && pt->var_binding && w->n < 16) {
                    w->closures[w->n] = false;
                    w->alias[w->n] = pt->var_binding;
                    w->of[w->n] = g;
                    w->n++;
                }
                for (uint32_t j = 0; own && pt->bindings && j < pt->n_bindings && w->n < 16; j++) {
                    if (!pt->bindings[j] || !ov_dsum_binder_type(&pt->bindings[j]->type))
                        continue;
                    w->closures[w->n] = false;
                    w->alias[w->n] = pt->bindings[j];
                    w->of[w->n] = g;
                    w->n++;
                }
                ov_gp_walk(w, c->as.match_.arms[i].guard, true);
                ov_gp_walk_dsum_value(w, c->as.match_.arms[i].body, g, k + 1);
                w->n = saved;
            }
            return;
        }
        default:
            break;
    }
    ov_gp_walk(w, v, false);
}

static void ov_gp_walk(OvGp *w, const Expr *x, bool value_free) {
    if (!x) return;
    const Binding *g = ov_gp_place(w, x);
    if (g) {
        if (!value_free)
            ov_place_note_keep((Binding *)g, x->span,
                               g->owned_place_kind == OV_SUM_PLACE || ov_sum_getter_call(x)
                                   ? "hands on its optional struct, whose payload a `set!` "
                                     "frees -- match on it in place, `(match g (Some p) "
                                     "...)`, or pass it to a function that only reads it"
                                   : "is returned, stored, or passed where it may be kept");
        /* An identity call's other arguments still need checking. */
        const Expr *p = ov_peel(x);
        if (ov_counted_wrapper(p)) {
            ov_gp_walk(w, p->as.do_.items[p->as.do_.n - 1], true);
        } else if (p && p->kind == EX_CALL) {
            for (uint32_t i = 0; i < p->as.call_.n_args; i++)
                ov_gp_walk(w, p->as.call_.args[i], true);
        }
        return;
    }
    switch (x->kind) {
        case EX_GET_FIELD: {
            /* P7 S3: a closure field of a struct place is only called in
             * place, `((. g f) x)` (the call is counted). */
            {
                const Binding *cg = ov_closure_field_read(x);
                if (cg) {
                    if (!value_free)
                        ov_place_note_keep((Binding *)cg, x->span,
                                           "hands on one of its closures -- call it in "
                                           "place, `((. g f) x)`, or pass a lambda that "
                                           "calls it");
                    return;
                }
            }
            /* P7 S4: a nested part read out whole is a copy that holds the
             * place's containers -- a second holder of them. */
            {
                const Binding *pg = ov_struct_place_part(x);
                if (pg) {
                    if (!value_free)
                        ov_place_note_keep((Binding *)pg, x->span,
                                           "hands on a nested struct of it, which holds "
                                           "its containers, closures or optional structs -- read what you "
                                           "need through it, `(. (. g inner) items)`");
                    return;
                }
            }
            /* P7: an rc handle field hands on the place's count: kept by
             * whatever holds it, and released under it by a `set!`. */
            {
                const Binding *rg = ov_struct_place_rc_leaf(x);
                if (rg) {
                    if (!value_free)
                        ov_place_note_keep((Binding *)rg, x->span,
                                           "hands on one of its rc handles, whose count a "
                                           "`set!` releases -- read it in place, "
                                           "`(rc/strong-count (. g h))` or `@(. g h)`, or "
                                           "take a count of your own, `(rc/clone (. g h))`");
                    return;
                }
            }
            /* P7: a glued sum field shares its payload box with whatever
             * holds the value read. */
            {
                const Binding *sg = ov_struct_place_sum_leaf(x);
                if (sg) {
                    if (!value_free)
                        ov_place_note_keep((Binding *)sg, x->span,
                                           "hands on one of its optional structs, whose "
                                           "payload a `set!` frees -- match on it in place, "
                                           "`(match (. g sel) (Some p) ...)`, or pass it to a "
                                           "function that only reads it");
                    return;
                }
            }
            /* P7: a field read through one, `(. @(. g h) f)`, copies it. */
            {
                const Binding *rg = ov_rc_payload_read(x);
                if (rg) {
                    if (!value_free && !ov_rc_plain_read(&x->type, 0))
                        ov_place_note_keep((Binding *)rg, x->span,
                                           "reads out of the payload of one of its rc "
                                           "handles something a `set!` that releases the "
                                           "handle may free -- read a plain field of it");
                    return;
                }
            }
            /* A plain field of a struct place is a copy: no use of it. */
            {
                OvLeaf pp;
                if (ov_struct_place_path(x, &pp)) return;
            }
            /* P7: so is one of a sum place's struct binder (its containers
             * are ov_gp_place's). */
            if (ov_gp_cstruct_alias(w, x->as.get_field_.struct_expr)) return;
            break;
        }
        /* P7: a match on a glued sum field copies the payload struct out of
         * its box (unless an arm binds the whole value). */
        case EX_MATCH: {
            /* (a sum place's own value too, `(match g (Some p) ...)`) */
            const Binding *msb = ov_gp_place(w, x->as.match_.scrutinee);
            /* P7: an optional container place's arms bind its container --
             * each binder is the place for the arm (the match is counted,
             * elab_owned_place_rewrite_match).  So do a struct place's
             * optional container field's, `(match (. g sel) (Some v) ...)`. */
            Type optc_in;
            bool optc_leaf = msb && msb->owned_place_kind == OV_STRUCT_PLACE &&
                             ov_peel(x->as.match_.scrutinee) &&
                             ov_peel(x->as.match_.scrutinee)->kind == EX_GET_FIELD &&
                             ov_optc_inner(&ov_peel(x->as.match_.scrutinee)->type, &optc_in);
            if (msb && (msb->owned_place_kind == OV_OPTC_PLACE || optc_leaf)) {
                bool mcl = optc_leaf ? ov_type_elem_closures(&optc_in) : ov_place_closures(msb);
                for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                    const MatchPattern *pt = &x->as.match_.arms[i].pattern;
                    uint32_t saved = w->n;
                    if (pt->is_var && pt->var_binding && w->n < 16) {
                        w->closures[w->n] = mcl;
                        w->alias[w->n] = pt->var_binding;
                        w->of[w->n] = msb;
                        w->n++;
                    }
                    for (uint32_t j = 0; j < pt->n_bindings && w->n < 16; j++) {
                        if (!pt->bindings || !pt->bindings[j]) continue;
                        w->closures[w->n] = mcl;
                        w->alias[w->n] = pt->bindings[j];
                        w->of[w->n] = msb;
                        w->n++;
                    }
                    ov_gp_walk(w, x->as.match_.arms[i].guard, true);
                    ov_gp_walk(w, x->as.match_.arms[i].body, value_free);
                    w->n = saved;
                }
                return;
            }
            /* P7: a carrier sum place's arms bind its containers: each is
             * the place for the arm (the match is counted).  So do a struct
             * place's sum field's, `(match (. g mode) (Drag v k) ...)`. */
            bool csum_leaf = msb && msb->owned_place_kind == OV_STRUCT_PLACE &&
                             ov_peel(x->as.match_.scrutinee) &&
                             ov_peel(x->as.match_.scrutinee)->kind == EX_GET_FIELD &&
                             ov_csum_def(&ov_peel(x->as.match_.scrutinee)->type);
            /* (a deep sum place's too, and of each node of it a binder
             * names: a node binder is the place as well) */
            bool dsum = msb && msb->owned_place_kind == OV_DSUM_PLACE;
            if (msb && (msb->owned_place_kind == OV_CSUM_PLACE || csum_leaf || dsum)) {
                for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                    const MatchPattern *pt = &x->as.match_.arms[i].pattern;
                    uint32_t saved = w->n;
                    if (pt->is_var && pt->var_binding && w->n < 16) {
                        w->closures[w->n] = false;
                        w->alias[w->n] = pt->var_binding;
                        w->of[w->n] = msb;
                        w->n++;
                    }
                    for (uint32_t j = 0; j < pt->n_bindings && w->n < 16; j++) {
                        if (!pt->bindings ||
                            !(ov_csum_binder(pt->bindings[j]) ||
                              (dsum && pt->bindings[j] &&
                               ov_dsum_binder_type(&pt->bindings[j]->type))))
                            continue;
                        w->closures[w->n] = ov_type_elem_closures(&pt->bindings[j]->type);
                        w->alias[w->n] = pt->bindings[j];
                        w->of[w->n] = msb;
                        w->n++;
                    }
                    ov_gp_walk(w, x->as.match_.arms[i].guard, true);
                    ov_gp_walk(w, x->as.match_.arms[i].body, value_free);
                    w->n = saved;
                }
                return;
            }
            bool sum_var = msb && (msb->owned_place_kind == OV_SUM_PLACE ||
                                   ov_sum_getter_call(x->as.match_.scrutinee));
            if (!sum_var && !ov_struct_place_sum_leaf(x->as.match_.scrutinee)) break;
            bool whole = false;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (x->as.match_.arms[i].pattern.is_var) whole = true;
            if (whole) break;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                ov_gp_walk(w, x->as.match_.arms[i].guard, true);
                ov_gp_walk(w, x->as.match_.arms[i].body, value_free);
            }
            return;
        }
        /* P7: a count of its own, or a read of the count. */
        case EX_RC_CLONE:
            if (ov_struct_place_rc_leaf(x->as.rc_clone_.expr)) return;
            break;
        case EX_RC_COUNT:
            if (ov_struct_place_rc_leaf(x->as.rc_count_.expr)) return;
            break;
        case EX_DEREF: {
            const Binding *rg = ov_rc_payload_read(x);
            if (rg) {
                if (!value_free && !ov_rc_plain_read(&x->type, 0))
                    ov_place_note_keep((Binding *)rg, x->span,
                                       "reads the payload of one of its rc handles out "
                                       "where it may be kept, and a `set!` that releases "
                                       "the handle may free it -- read a plain field of it");
                return;
            }
            break;
        }
        case EX_SET: {
            /* A `set!` the interpreter does not rewrite. */
            const Binding *tb = x->as.set_.target;
            if (tb && tb->owned_place_kind == OV_DSUM_PLACE) {
                ov_gp_walk_dsum_value(w, x->as.set_.value, tb, 0);
                return;
            }
            if (tb && (tb->owned_place_kind == OV_STRUCT_PLACE ||
                       tb->owned_place_kind == OV_SUM_PLACE ||
                       tb->owned_place_kind == OV_OPTC_PLACE ||
                       tb->owned_place_kind == OV_CSUM_PLACE)) {
                ov_gp_walk_struct_value(w, x->as.set_.value);
                return;
            }
            break;
        }
        case EX_SET_FIELD: {
            const Expr *se = ov_peel(x->as.set_field_.receiver);
            /* P7 S4: a store into a nested part of a struct place. */
            {
                const Binding *pg = ov_struct_place_part(se);
                if (pg) {
                    ov_place_note_keep((Binding *)pg, x->span,
                                       "stores into one of its nested structs (what is "
                                       "there would leak) -- reassign the global instead");
                    ov_gp_walk(w, x->as.set_field_.value, false);
                    return;
                }
            }
            const Binding *sb = (se && se->kind == EX_VAR) ? se->as.var.binding : NULL;
            if (sb && sb->owned_place_kind == OV_STRUCT_PLACE) {
                if (ov_struct_place_field_is_container(sb, x->as.set_field_.field_idx))
                    ov_place_note_keep((Binding *)sb, x->span,
                                       "stores into one of its container fields (the "
                                       "container there would leak) -- change the "
                                       "container in place, or reassign the global");
                if (ov_struct_place_field_is_closure(sb, x->as.set_field_.field_idx))
                    ov_place_note_keep((Binding *)sb, x->span,
                                       "stores into one of its closure fields (the "
                                       "closure there would leak) -- reassign the "
                                       "global instead");
                ov_gp_walk(w, x->as.set_field_.value, false);
                return;
            }
            break;
        }
        case EX_CALL: {
            const Binding *fb = (!x->as.call_.fn_expr && call_dispatch_is_static(x))
                                    ? x->as.call_.fn_binding : NULL;
            /* P7: a struct place's `set!` reads a boxed part's word -- an
             * address, not a holder of what is in the box. */
            if (ov_fn_name(fb) && strcmp(ov_fn_name(fb), "tur-owned-box-word") == 0) return;
            /* A closure `vec-set!` overwrites, or `vec-drop-last!` removes,
             * from a global's Vec: the place frees it -- now, or once no
             * call through the Vec is running (bit 3 of the helpers'
             * `owned`, the place's id from bit 8). */
            {
                const char *nm = ov_fn_name(fb);
                bool set = nm && strcmp(nm, "vec-set-o!") == 0 && x->as.call_.n_args == 4;
                bool drop = nm && strcmp(nm, "vec-drop-last-o!") == 0 && x->as.call_.n_args == 2;
                bool mset = nm && strcmp(nm, "mutmap-set!") == 0 && x->as.call_.n_args == 4;
                bool mdel = nm && strcmp(nm, "mutmap-delete!") == 0 && x->as.call_.n_args == 3;
                /* P7 N: a container element goes to the place too, with
                 * its descriptor (bit 4, from bit 24). */
                int64_t edesc = x->as.call_.n_args ? ov_elem_desc(&x->as.call_.args[0]->type) : 0;
                if (mset || mdel) {
                    const Binding *mg = ov_gp_place(w, x->as.call_.args[0]);
                    /* P7: a by-value struct's box: nothing but the map holds
                     * it, so the discard frees it at once (bit 1). */
                    if (mg && ov_mm_boxed_vals(&x->as.call_.args[0]->type) &&
                        ov_retarget_owned(g_ov_elab, (Expr *)x,
                                          mset ? "mutmap-set-o!" : "mutmap-delete-o!", 2))
                        fb = x->as.call_.fn_binding;
                    else if (mg && (ov_gp_closures(w, x->as.call_.args[0]) || edesc) &&
                        ov_retarget_owned(g_ov_elab, (Expr *)x,
                                          mset ? "mutmap-set-o!" : "mutmap-delete-o!",
                                          8 + 256 * ov_place_wire_id(mg) +
                                              ov_elem_desc_bits(edesc))) {
                        ov_place_note_free((Binding *)mg, x->span, true);
                        fb = x->as.call_.fn_binding;
                    }
                }
                const Binding *dg = (set || drop) ? ov_gp_place(w, x->as.call_.args[0]) : NULL;
                if (dg && (ov_gp_closures(w, x->as.call_.args[0]) || edesc)) {
                    Expr *last = x->as.call_.args[x->as.call_.n_args - 1];
                    Expr *lit = expr_new(g_ov_arena, EX_INT_LIT, TYPE_INT,
                                         last ? last->span : x->span);
                    lit->as.i = 8 + 256 * ov_place_wire_id(dg) + ov_elem_desc_bits(edesc);
                    ((Expr *)x)->as.call_.args[x->as.call_.n_args - 1] = lit;
                    ov_place_note_free((Binding *)dg, x->span, true);
                }
            }
            if (x->as.call_.fn_expr) ov_gp_walk(w, x->as.call_.fn_expr, true);
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                /* P7: an rc handle field lent to a callee that keeps nothing
                 * of it (the call is counted: a `set!` under it parks the
                 * release, ov_container_place_rewrite_call). */
                if ((ov_struct_place_rc_leaf(a) || ov_struct_place_sum_leaf(a)) && fb &&
                    !x->as.call_.ctor && ov_callee_lends(fb, i))
                    continue;
                const Binding *ag = ov_gp_place(w, a);
                if (ag) {
                    const Expr *pa = ov_peel(a);
                    /* The global itself -- not a macro's `__tur_` alias of
                     * one of its fields. */
                    bool whole = ag->owned_place_kind == OV_STRUCT_PLACE &&
                                 pa && pa->kind == EX_VAR && pa->as.var.binding == ag;
                    /* P7 S2: `(& g)` to a `&T` parameter that only lends it,
                     * or to the one a rebuild at the `set!` takes it at. */
                    bool by_ref = pa && pa->kind == EX_BORROW_IMMUT;
                    bool ref_lent =
                        by_ref && fb && !x->as.call_.ctor && i < 32 &&
                        ((fb->owned_struct_lend_mask & (1u << i)) ||
                         (x == g_ov_rebuild_call && fb->owned_rebuilds &&
                          fb->owned_rebuild_param == i + 1));
                    /* P7: the whole struct, by value, to a parameter the
                     * callee only lends: lent, as `(& g)` is. */
                    bool whole_lent = whole && fb && !x->as.call_.ctor && i < 32 &&
                                      ((fb->owned_struct_lend_mask & (1u << i)) ||
                                       (x == g_ov_rebuild_call && fb->owned_rebuilds &&
                                        fb->owned_rebuild_param == i + 1));
                    if (by_ref ? !ref_lent
                               : !whole_lent &&
                                 (!fb || x->as.call_.ctor || whole ||
                                  !ov_callee_lends_arg(fb, i, &ov_peel_fn_arg(a)->type)))
                        ov_place_note_keep((Binding *)ag, a->span,
                                           whole ? "hands the whole struct to a function "
                                                   "that may keep it -- pass it to one that "
                                                   "only reads it, lend it by reference, "
                                                   "`(f (& global))` to a `&T` parameter, "
                                                   "or pass the fields it needs"
                                           : by_ref ? "lends it to a function that may keep "
                                                      "it or one of its containers"
                                           : fb && ov_free_op_name(ov_fn_name(fb))
                                               ? "frees it -- reassign it instead"
                                               : "hands it to a callee that may keep it");
                    ov_gp_walk(w, a, true);
                    continue;
                }
                ov_gp_walk(w, a, false);
            }
            ov_gp_walk(w, x->as.call_.dict_arg, false);
            return;
        }
        case EX_LET:
        case EX_LETREC: {
            uint32_t saved = w->n;
            for (uint32_t i = 0; i < x->as.let_.n; i++) {
                const Expr *init = x->as.let_.bindings[i].init;
                const Binding *lb = x->as.let_.bindings[i].binding;
                const Binding *ig = ov_gp_place(w, init);
                /* P7 S3: a closure field bound by the compiler's own local
                 * (a `set!` rewrite's old value, a call head) is its own
                 * business; by the program's, it is kept. */
                {
                    const Binding *cg = ov_closure_field_read(ov_peel_fn_arg(init));
                    if (cg) {
                        if (!lb || !lb->name || strncmp(lb->name->name, "__", 2) != 0)
                            ov_place_note_keep((Binding *)cg, init->span,
                                               "binds one of its closures with `let` -- "
                                               "call it in place, `((. g f) x)`");
                        continue;
                    }
                }
                /* P7: so is a closure of a sum place's struct, read through
                 * a `match` binder of it, `((. h f) x)` (the match is
                 * counted). */
                {
                    const Expr *pi = ov_peel(ov_peel_fn_arg(init));
                    const Binding *cg = (pi && ov_csum_type_closure(&pi->type))
                                            ? ov_gp_cstruct_leaf(w, pi) : NULL;
                    if (cg) {
                        if (!lb || !lb->name || strncmp(lb->name->name, "__", 2) != 0)
                            ov_place_note_keep((Binding *)cg, init->span,
                                               "binds one of its closures with `let` -- "
                                               "call it in place, `((. h f) x)`");
                        continue;
                    }
                }
                /* The new value a struct place's `set!` stores -- or a deep
                 * sum place's, whose place the rewrite's `__ov_place_old`
                 * names. */
                if (lb && lb->name && strcmp(lb->name->name, "__ov_place_new") == 0) {
                    const Binding *dg = NULL;
                    for (uint32_t j = i + 1; j < x->as.let_.n && !dg; j++) {
                        const Binding *ob = x->as.let_.bindings[j].binding;
                        const Expr *oi = ov_peel(x->as.let_.bindings[j].init);
                        if (ob && ob->name && strcmp(ob->name->name, "__ov_place_old") == 0 &&
                            oi && oi->kind == EX_VAR && oi->as.var.binding &&
                            oi->as.var.binding->owned_place_kind == OV_DSUM_PLACE)
                            dg = oi->as.var.binding;
                    }
                    if (dg) ov_gp_walk_dsum_value(w, init, dg, 0);
                    else ov_gp_walk_struct_value(w, init);
                    continue;
                }
                /* A place `set!` rewrite's compare of the old value with the
                 * new: reads of the global it keeps nothing of. */
                if (lb && lb->name && strncmp(lb->name->name, "__ov_dead_", 10) == 0) continue;
                if (ig && lb && lb->name) {
                    const char *nm = lb->name->name;
                    /* The place `set!` rewrites' own copies of the old value. */
                    if (strncmp(nm, "__ov_", 5) == 0) continue;
                    if (strncmp(nm, "__tur_", 6) == 0) {
                        if (w->n < 16) {
                            w->closures[w->n] = ov_gp_closures(w, init);
                            w->alias[w->n] = lb;
                            w->of[w->n] = ig;
                            w->n++;
                        }
                        ov_gp_walk(w, init, true);
                        continue;
                    }
                    ov_place_note_keep((Binding *)ig, init->span,
                                       "binds it with `let` -- use the global itself");
                    ov_gp_walk(w, init, true);
                    continue;
                }
                /* A closure element of a place, kept by a local of the
                 * program's own: the place's free would free it under the
                 * local.  (The compiler's own locals -- `__` names, such as
                 * the hidden call head -- are counted where they are.) */
                {
                    /* A macro's read (map-get) is the value of the `let` it
                     * expands to. */
                    const Expr *rv = ov_peel(init);
                    for (int guard = 0; rv && guard < 8; guard++) {
                        if (rv->kind == EX_LET) rv = ov_peel(rv->as.let_.body);
                        else if (rv->kind == EX_DO && ov_do_value_items(rv) > 0)
                            rv = ov_peel(rv->as.do_.items[ov_do_value_items(rv) - 1]);
                        else break;
                    }
                    const Expr *rc = ov_read_container(rv);
                    const Binding *rg = rc ? ov_gp_place(w, rc) : NULL;
                    if (rg && ov_gp_closures(w, rc) && lb && lb->name &&
                        strncmp(lb->name->name, "__", 2) != 0)
                        ov_place_note_keep((Binding *)rg, init->span,
                                           "binds one of its closures with `let` -- "
                                           "call it in place, `((vec-get g i) x)`");
                    /* P7 N: an inner container bound by a `let` is counted
                     * for the `let`'s scope when the read is the binding's
                     * value itself (elab_owned_place_rewrite_let); one picked
                     * by an `if` or `match` is not. */
                    if (!rc && lb && x->kind == EX_LET) {
                        bool is_read = false;
                        const Expr *bc = ov_init_borrow(init, &is_read);
                        for (int d = 0; is_read && bc && d < 6 && !ov_gp_place(w, bc); d++)
                            bc = ov_read_container(bc);
                        const Binding *bg = (is_read && bc) ? ov_gp_place(w, bc) : NULL;
                        if (bg && !ov_gp_closures(w, bc) && ov_elem_desc(&bc->type))
                            ov_place_note_keep((Binding *)bg, init->span,
                                               "binds one of its containers with a `let` "
                                               "whose value picks between reads -- bind "
                                               "the read itself, `(let [r (vec-get g i)] "
                                               "...)`");
                    }
                }
                ov_gp_walk(w, init, false);
            }
            ov_gp_walk(w, x->as.let_.body, value_free);
            w->n = saved;
            return;
        }
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            for (uint32_t i = 0; i < x->as.do_.n; i++)
                ov_gp_walk(w, x->as.do_.items[i], i + 1 == nv ? value_free : true);
            return;
        }
        case EX_IF:
            ov_gp_walk(w, x->as.if_.cond, true);
            ov_gp_walk(w, x->as.if_.then_, value_free);
            ov_gp_walk(w, x->as.if_.else_or_null, value_free);
            return;
        case EX_WHILE:
            ov_gp_walk(w, x->as.while_.cond, true);
            ov_gp_walk(w, x->as.while_.body, true);
            return;
        case EX_CLOSURE:
            if (x->as.closure_.closure && x->as.closure_.closure->fn)
                ov_gp_walk(w, x->as.closure_.closure->fn->body, false);
            return;
        case EX_FN:
            if (x->as.fn_.fn) ov_gp_walk(w, x->as.fn_.fn->body, false);
            return;
        case EX_FN_DEF:
            return;
        default:
            break;
    }
    OvGpVisit u = { w };
    cps_visit_children(x, ov_gp_visit, &u);
}

static void ov_container_places_r2(Elab *e, const Expr *body, bool value_free) {
    if (!g_ov_any_container_place || !body) return;
    g_ov_arena = e->arena;
    g_ov_elab = e;
    OvGp w;
    memset(&w, 0, sizeof w);
    ov_gp_walk(&w, body, value_free);
}

/* ------------------------------------------------------------------------- *
 * P5's argument temporaries
 * ------------------------------------------------------------------------- *
 *
 * `(f (vec-of 1 2) x)` where f only reads its argument: nothing holds the
 * fresh container after the call, and nothing freed it.  After the call is
 * elaborated (its arguments typed -- a bare `(map-new)` gets its K and V from
 * the parameter it meets), the leading run of such arguments is bound to the
 * compiler's own locals and freed when the call is done:
 *
 *   (let [__ov_arg_N (vec-of 1 2)] (do (f __ov_arg_N x) (defer FREE)))
 *
 * Only a leading run (literals may sit among them), so nothing is evaluated
 * in a new order; not when the call's value may be one of the arguments (a
 * container result other than a persistent operation's), and not for a call
 * that may become a loop's backedge, which must stay a tail call. */
/* The container fields of the struct constructor `x` (under an effect
 * unit's operand hoist too) that it is handed fresh containers for, into
 * `out` (up to `room`); their count.  0 when `x` is no full constructor
 * call of its struct. */
static uint32_t ov_fresh_struct_fields(const Expr *x, uint32_t *out, uint32_t room) {
    const AdtDef *def = x ? ov_byval_struct(&x->type) : NULL;
    const Expr *hoist;
    const Expr *c = ov_unhoist_ctor(x, &hoist);
    if (!def || !c || c->kind != EX_CALL || c->as.call_.ctor != def->ctors[0] ||
        c->as.call_.n_args != def->ctors[0]->n_fields)
        return 0;
    uint32_t n = 0;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++) {
        OvKind kind;
        if (!ov_struct_field_container(def, fi, &kind)) continue;
        if (!ov_fresh(ov_unhoist_arg(hoist, c->as.call_.args[fi]), 0)) continue;
        if (out && n < room) out[n] = fi;
        n++;
    }
    return out && n > room ? room : n;
}

/* P5: a `match` on a fresh optional container -- `(match (maybe-vec 3)
 * (Some v) (vec-len v) None 0)` -- binds the scrutinee to a `let` of its
 * own, so the let's scope drop frees the container once the arms are done
 * (each arm's binder is the handle, as for a local's match).  The match as
 * it should be stored. */
Expr *elab_owned_hoist_fresh_scrutinee(Elab *e, Expr *m) {
    if (!g_opt_owned_containers || g_interpret_mode || !m || m->kind != EX_MATCH) return m;
    Expr *sc = m->as.match_.scrutinee;
    const Expr *ps = ov_peel(sc);
    if (!ps || ps->kind == EX_VAR) return m;
    /* (a deep sum too -- `(match (parse src) ...)`: its nodes and their
     * containers, freed as a deep sum local's are) */
    if (ov_optc_inner(&sc->type, NULL) ? !ov_optc_fresh(sc, 0)
        : ov_dsum_def(&sc->type)       ? !ov_dsum_fresh(sc)
                                       : !(ov_csum_local_type(&sc->type) && ov_csum_fresh(sc, 0)))
        return m;
    Span sp = m->span;
    char nm[40];
    snprintf(nm, sizeof nm, "__ov_scrut_%u", elab_fresh_id(e));
    Binding *tb = binding_new(e, intern_cstr(e->st, nm), sc->type, false, false, sp);
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    memset(lb, 0, sizeof *lb);
    lb->binding = tb;
    lb->init = sc;
    Expr *v = expr_new(e->arena, EX_VAR, sc->type, sp);
    v->as.var.binding = tb;
    m->as.match_.scrutinee = v;
    Scope tmp;
    scope_init(&tmp, e->scope);
    scope_add(&tmp, tb);
    Scope *saved = e->scope;
    e->scope = &tmp;
    Expr *body = elab_owned_container_scope_drops(e, lb, 1, NULL, m, sp);
    e->scope = saved;
    scope_free(&tmp);
    if (body == m && !tb->owned_take_handoff) {
        m->as.match_.scrutinee = sc;
        return m;
    }
    Expr *let = expr_new(e->arena, EX_LET, m->type, sp);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = body;
    return let;
}

/* The part reads elab_owned_hoist_fresh_field_src bound out, most recent
 * last: the `let` it made, the read (its struct now the `let`'s local) and
 * the struct it bound -- so a field read of the part, `(.ys (.inn (mk0)))`,
 * reads through to the container leaf (a ring; reads nest within one form). */
#define OV_FSRC_PARTS 64
static struct { const Expr *let; Expr *read; Expr **rslot; Expr *src; } s_fsrc_parts[OV_FSRC_PARTS];
static uint32_t s_fsrc_part_next;

/* P5: a field read of a struct built fresh right there -- `(let [t (.tag
 * (mk))] ...)`, `(.n (mk))`, or a getter of one, `(tag-of (mk))`
 * (ov_projection_body) -- left every container of the struct unowned: the
 * read is no local whose scope drops them.  It binds the struct to a `let` of
 * its own, `(let [__ov_fsrc_N (mk)] (.tag __ov_fsrc_N))`, as a program naming
 * it does: the local's scope frees the containers the value does not take and
 * hands the one it reads out as the `let`'s value (ov_let_yields_fresh), so a
 * binding of it owns that one.  A struct of plain values, containers and
 * inline parts of them only (ov_cstruct_part_fields): no closure, optional or
 * sum, whose field reads are other rules'.  The read as it should be stored. */
Expr *elab_owned_hoist_fresh_field_src(Elab *e, Expr *x) {
    /* (the interpreter too: its scope adds no drops, but the value it hands
     * out is as fresh there, so R1 answers the same on every engine) */
    if (!g_opt_owned_containers || !x) return x;
    Expr **slot = NULL;
    const Type *ft = NULL;
    /* (through the parts read on the way: `(. (. (make) inn) ys)` binds
     * `(make)`, a container leaf of a part its value) */
    uint32_t chain = 0;
    /* A part read bound out on the way is read through as the read it was --
     * the control hoist's (a unit with an effect of its own: `(let
     * [__ctlhoist_N (make)] (.inn __ctlhoist_N))`), or this hoist's own for
     * the part (`(.inn (make))`, s_fsrc_parts) -- and put back when nothing
     * comes of it, so the struct is bound once, here. */
    Expr **undo_at[4], **undo_rs[4];
    Expr *undo_was[4], *undo_se[4];
    uint32_t n_undo = 0;
    if (x->kind == EX_GET_FIELD)
        slot = &x->as.get_field_.struct_expr;
    else if (x->kind == EX_CALL && (ov_projection_body(x) || ov_part_projection_body(x)))
        slot = &x->as.call_.args[0];
    if (slot) {
        ft = &x->type;
        while (*slot && chain < 3 && ov_is_container(ft)) {
            Expr *in = *slot;
            Expr *gf = NULL, *src = NULL, **rs = NULL;
            if (n_undo < 4 && elab_let_is_ctl_hoist(in) && in->as.let_.n == 1 &&
                in->as.let_.body) {
                Expr *bd = in->as.let_.body;
                Expr **bs = bd->kind == EX_GET_FIELD ? &bd->as.get_field_.struct_expr
                            : ov_part_projection_body(bd) ? &bd->as.call_.args[0]
                                                          : NULL;
                const Expr *gv = bs ? *bs : NULL;
                if (gv && gv->kind == EX_VAR &&
                    gv->as.var.binding == in->as.let_.bindings[0].binding) {
                    gf = bd;
                    rs = bs;
                    src = in->as.let_.bindings[0].init;
                }
            }
            for (uint32_t k = 0; !gf && n_undo < 4 && k < OV_FSRC_PARTS; k++)
                if (s_fsrc_parts[k].let == in) {
                    gf = s_fsrc_parts[k].read;
                    rs = s_fsrc_parts[k].rslot;
                    src = s_fsrc_parts[k].src;
                }
            if (gf) {
                undo_at[n_undo] = slot;
                undo_was[n_undo] = in;
                undo_rs[n_undo] = rs;
                undo_se[n_undo++] = *rs;
                *rs = src;
                *slot = gf;
                in = gf;
            }
            /* (a part read, or a getter of one) */
            if (in->kind == EX_GET_FIELD)
                slot = &in->as.get_field_.struct_expr;
            else if (ov_part_projection_body(in))
                slot = &in->as.call_.args[0];
            else
                break;
            chain++;
        }
    }
#define OV_FSRC_DECLINE()                                                         \
    do {                                                                          \
        while (n_undo) {                                                          \
            n_undo--;                                                             \
            *undo_rs[n_undo] = undo_se[n_undo];                                   \
            *undo_at[n_undo] = undo_was[n_undo];                                  \
        }                                                                         \
        return x;                                                                 \
    } while (0)
    if (!slot || !*slot || !ft) OV_FSRC_DECLINE();
    /* (...or an inline part of it, `(.inn (mk0))`: a struct that owns what
     * the part holds, the rest freed -- ov_let_yields_part) */
    const Expr *pg = x->kind == EX_CALL ? ov_part_projection_body(x) : NULL;
    const AdtDef *part = ((x->kind == EX_GET_FIELD && !chain) || pg) ? ov_byval_struct(ft) : NULL;
    if (part && (!ov_struct_has_container(ft) && !ov_def_has_nested_container(part)))
        part = NULL;
    if (!ov_is_container(ft) && !ov_scalar_kind(ft->kind) && !part) OV_FSRC_DECLINE();
    Expr *sx = *slot;
    const Expr *ps = ov_peel(sx);
    const AdtDef *sd = ov_byval_struct(&sx->type);
    /* (a constructor whose arguments the control hoist bound, in a unit
     * with an effect, `(let [__ctlhoist_N (vec-of 1)] (H __ctlhoist_N ..))`,
     * is the constructor: ov_unhoist_ctor) */
    const Expr *uh = NULL;
    bool ctl_ctor = ps && ps->kind == EX_LET && ov_unhoist_ctor(ps, &uh) != ps;
    if (!ps || ps->kind == EX_VAR || (ps->kind == EX_LET && !ctl_ctor) || !sd ||
        !ov_struct_has_container(&sx->type) || !ov_cstruct_part_fields(sd, 0) ||
        !ov_struct_whole_fresh(sx, sd, 0))
        OV_FSRC_DECLINE();
    if ((chain || part) && (!ov_def_has_nested_container(sd) || !ov_struct_deep_fresh(sx, sd, 0)))
        OV_FSRC_DECLINE();
    if (part) {
        uint32_t fi = pg ? pg->as.get_field_.field_idx : x->as.get_field_.field_idx;
        if (ov_field_boxed(sd, fi) || ov_field_part(sd, fi, 1) != part) OV_FSRC_DECLINE();
    }
    /* (a container field it reads: one the struct holds, not an optional) */
    if (x->kind == EX_GET_FIELD && ov_is_container(ft) && !chain) {
        OvKind k;
        uint32_t fi = x->as.get_field_.field_idx;
        if (!ov_struct_field_container(sd, fi, &k) || ov_struct_field_optc(sd, fi))
            OV_FSRC_DECLINE();
    }
    Span sp = x->span;
    char nm[40];
    snprintf(nm, sizeof nm, "__ov_fsrc_%u", elab_fresh_id(e));
    Binding *tb = binding_new(e, intern_cstr(e->st, nm), sx->type, false, false, sp);
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    memset(lb, 0, sizeof *lb);
    lb->binding = tb;
    lb->init = sx;
    Expr *v = expr_new(e->arena, EX_VAR, sx->type, sp);
    v->as.var.binding = tb;
    *slot = v;
    Scope tmp;
    scope_init(&tmp, e->scope);
    scope_add(&tmp, tb);
    Scope *saved = e->scope;
    e->scope = &tmp;
    Expr *body = elab_owned_container_scope_drops(e, lb, 1, NULL, x, sp);
    e->scope = saved;
    scope_free(&tmp);
    Expr *let = expr_new(e->arena, EX_LET, x->type, sp);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = body;
    /* Nothing freed and nothing handed out: as it was.  A container read
     * whose `let` does not yield it fresh is as it was too: freeing the rest
     * there would leave the value no owner, where the read left in place is
     * still the call's argument hoist's (elab_owned_hoist_fresh_args, which
     * binds and frees the whole struct). */
    if (part ? !ov_let_yields_part(let, part, 0)
             : ov_is_container(ft) ? !ov_let_yields_fresh(let, 0) : body == x) {
        *slot = sx;
        OV_FSRC_DECLINE();
    }
#undef OV_FSRC_DECLINE
    if (part) {
        uint32_t k = s_fsrc_part_next++ % OV_FSRC_PARTS;
        s_fsrc_parts[k].let = let;
        s_fsrc_parts[k].read = x;
        s_fsrc_parts[k].rslot = slot;
        s_fsrc_parts[k].src = sx;
    }
    experiment_warn_if_used("owned-containers");
    return let;
}


/* P5: a fresh owning value whose value is discarded -- a statement of a
 * `do`, `(do (vec-of k 1) k)`, `(vec-remove! vv 0)` or a builder's call
 * there, or a `while` body -- has no owner, so nothing freed it.  It is bound
 * and freed right there, as elab_owned_hoist_fresh_args frees an argument
 * the callee lends: `(let [__ov_disc_N x] (do __ov_disc_N <drops>))`, the
 * type unchanged.  *whole: a struct some call builds fresh whole. */
static bool ov_discard_fresh(Elab *e, const Expr *x, bool *whole) {
    *whole = false;
    const Expr *a = ov_peel(x);
    if (!a || a->kind == EX_VAR || x->type.kind == TY_NEVER || a->type.kind == TY_NEVER)
        return false;
    switch (x->type.kind) {
        case TY_NIL: case TY_INT: case TY_BOOL: case TY_FLOAT: case TY_CSTR:
            return false;
        default: break;
    }
    if (a->kind == EX_INT_LIT || a->kind == EX_FLOAT_LIT || a->kind == EX_CSTR_LIT)
        return false;
    const Type *t = &x->type;
    if (ov_byval_struct(t)) {
        if (!ov_struct_has_container(t)) return false;
        if (ov_fresh_struct_fields(x, NULL, 0)) return true;
        const AdtDef *sd = ov_byval_struct(t);
        if (ov_struct_whole_fresh(x, sd, 0) ||
            (a->kind == EX_CALL && !a->as.call_.fn_expr && !a->as.call_.ctor &&
             a->as.call_.fn_binding && a->as.call_.fn_binding->is_global &&
             ov_take_op_name(ov_fn_name(a->as.call_.fn_binding)) && ov_cstruct_elem(&a->type))) {
            *whole = true;
            return true;
        }
        return false;
    }
    bool optc = ov_optc_inner(t, NULL);
    bool dsum = !optc && !ov_csum_local_type(t) && ov_dsum_def(t);
    if (optc || dsum || ov_csum_local_type(t))
        return optc ? ov_optc_fresh(a, 0) : dsum ? ov_dsum_fresh(a) : ov_csum_fresh(a, 0);
    OvKind k;
    bool cl;
    g_ov_open_elab = e;
    bool elig = ov_drop_eligible(t, &k, &cl);
    g_ov_open_elab = NULL;
    return elig && ov_fresh(a, 0);
}

static uint32_t ov_bound_value_drops(Elab *e, Binding *tb, const Expr *init, bool whole,
                                     Expr **drops, uint32_t cap, Span sp);
static Expr *ov_free_discarded_value(Elab *e, Expr *x, bool whole) {
    Span sp = x->span;
    char nm[40];
    snprintf(nm, sizeof nm, "__ov_disc_%u", elab_fresh_id(e));
    Binding *tb = binding_new(e, intern_cstr(e->st, nm), x->type, false, false, sp);
    Scope tmp;
    scope_init(&tmp, e->scope);
    scope_add(&tmp, tb);
    Scope *saved = e->scope;
    e->scope = &tmp;
    Expr *drops[64];
    uint32_t nd = ov_bound_value_drops(e, tb, x, whole, drops, 64, sp);
    e->scope = saved;
    scope_free(&tmp);
    if (nd == 0) return x;
    experiment_warn_if_used("owned-containers");
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    memset(lb, 0, sizeof *lb);
    lb->binding = tb;
    lb->init = x;
    Expr *v = expr_new(e->arena, EX_VAR, x->type, sp);
    v->as.var.binding = tb;
    Expr *body = expr_new(e->arena, EX_DO, x->type, sp);
    body->as.do_.n = 1 + nd;
    body->as.do_.items = (Expr **)arena_alloc(e->arena, (1 + nd) * sizeof(Expr *));
    body->as.do_.items[0] = v;
    for (uint32_t j = 0; j < nd; j++) body->as.do_.items[1 + j] = drops[j];
    Expr *let = expr_new(e->arena, EX_LET, x->type, sp);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = body;
    return let;
}

/* `*slot`'s value is discarded: free it when it is fresh, else look at the
 * values it is made of -- an `if`'s arms, a `match`'s, a `let`'s body. */
static void ov_free_discarded_at(Elab *e, Expr **slot, int d) {
    Expr *x = *slot;
    if (!x || d > 16) return;
    bool whole = false;
    if (ov_discard_fresh(e, x, &whole)) {
        *slot = ov_free_discarded_value(e, x, whole);
        return;
    }
    switch (x->kind) {
        case EX_IF:
            ov_free_discarded_at(e, &x->as.if_.then_, d + 1);
            if (x->as.if_.else_or_null) ov_free_discarded_at(e, &x->as.if_.else_or_null, d + 1);
            return;
        case EX_MATCH:
            for (uint32_t a = 0; a < x->as.match_.n_arms; a++)
                ov_free_discarded_at(e, &x->as.match_.arms[a].body, d + 1);
            return;
        case EX_LET:
            if (elab_let_is_ctl_hoist(x)) return;
            ov_free_discarded_at(e, &x->as.let_.body, d + 1);
            return;
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            if (nv) ov_free_discarded_at(e, &x->as.do_.items[nv - 1], d + 1);
            return;
        }
        default:
            return;
    }
}

static void ov_free_discarded(Elab *e, Expr *x, int d);
typedef struct { Elab *e; int d; } OvDiscUd;
static bool ov_free_discarded_visit(const Expr *c, void *ud) {
    OvDiscUd *u = (OvDiscUd *)ud;
    ov_free_discarded(u->e, (Expr *)c, u->d + 1);
    return false;
}
static void ov_free_discarded(Elab *e, Expr *x, int d) {
    if (!x || d > 400) return;
    if (x->kind == EX_DO) {
        uint32_t nv = ov_do_value_items(x);
        for (uint32_t i = 0; i + 1 < nv; i++) ov_free_discarded_at(e, &x->as.do_.items[i], 0);
    } else if (x->kind == EX_WHILE) {
        ov_free_discarded_at(e, &x->as.while_.body, 0);
    }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure && x->as.closure_.closure->fn)
        ov_free_discarded(e, x->as.closure_.closure->fn->body, d + 1);
    if (x->kind == EX_FN && x->as.fn_.fn) ov_free_discarded(e, x->as.fn_.fn->body, d + 1);
    OvDiscUd u = { e, d };
    cps_visit_children(x, ov_free_discarded_visit, &u);
}

/* P5: `(let [s (make-sum (vec-of 1 2 3))] (s 5))` -- a fresh container
 * handed to a parameter the callee's returned lambda views
 * (owned_result_views_mask).  The call cannot free it after it returns, as
 * elab_owned_hoist_fresh_args does for a lending callee: the closure still
 * reads it.  So the `let` binds it first to a local of its own, `*out`, which
 * the scope walk then drops when the closure is only called in the `let`
 * (ov_view_call_lends), and leaves alone otherwise.  The first such argument
 * only, and only after arguments that are names or literals, so nothing is
 * evaluated out of order. */
bool elab_owned_view_arg_hoist(Elab *e, Expr *init, LetBinding *out) {
    if (!g_opt_owned_containers || g_interpret_mode || !init || !out) return false;
    Expr *call = (Expr *)ov_peel_fn_arg(init);
    if (!call || call->kind != EX_CALL || call->as.call_.fn_expr || call->as.call_.ctor ||
        !call_dispatch_is_static(call))
        return false;
    const Binding *fb = call->as.call_.fn_binding;
    if (!fb || !fb->is_global || !fb->owned_result_views_mask) return false;
    for (uint32_t i = 0; i < call->as.call_.n_args && i < 32; i++) {
        Expr *ra = call->as.call_.args[i];
        const Expr *a = ov_peel(ra);
        if (!a) return false;
        if (fb->owned_result_views_mask & (1u << i)) {
            OvKind k;
            bool cl;
            g_ov_open_elab = e;
            bool elig = ov_drop_eligible(&ra->type, &k, &cl);
            g_ov_open_elab = NULL;
            if (elig && ov_fresh(a, 0)) {
                char nm[40];
                snprintf(nm, sizeof nm, "__ov_arg_%u", elab_fresh_id(e));
                Binding *tb = binding_new(e, intern_cstr(e->st, nm), ra->type, false, false,
                                          ra->span);
                memset(out, 0, sizeof *out);
                out->binding = tb;
                out->init = ra;
                Expr *v = expr_new(e->arena, EX_VAR, ra->type, ra->span);
                v->as.var.binding = tb;
                call->as.call_.args[i] = v;
                experiment_warn_if_used("owned-containers");
                return true;
            }
        }
        if (a->kind != EX_VAR && a->kind != EX_INT_LIT && a->kind != EX_FLOAT_LIT &&
            a->kind != EX_CSTR_LIT)
            return false;
    }
    return false;
}

/* P5: `(let [v (take-it (maybe 7))] ...)`, `(let [v (add (vec-of 1) 2)]
 * ...)` -- a fresh container, or optional container, handed to a parameter
 * the callee may hand back (owned_vec_returns_param_mask).  Nothing names it
 * to drop it, and the call's value may be it (or its payload), so it cannot
 * be freed once the call returns, as elab_owned_hoist_fresh_args does for a
 * lending callee.  The `let` binds it first to a local of its own, `*out`,
 * which the scope walk drops once nothing keeps it: `v` is that local there
 * (ov_returns_call_alias).  The first such argument only, and only after
 * arguments that are names or literals, so nothing is evaluated out of
 * order. */
bool elab_owned_returns_arg_hoist(Elab *e, Expr *init, LetBinding *out) {
    if (!g_opt_owned_containers || g_interpret_mode || !init || !out) return false;
    if (!ov_is_container(&init->type) && !ov_optc_inner(&init->type, NULL)) return false;
    /* A call that is fresh itself -- the callee hands back a parameter or a
     * fresh one (owned_vec_returns_fresh_or_param) -- is its binding's to
     * drop: the argument is not bound apart from it. */
    g_ov_cur_fn = e->current_fn_name;
    if (ov_is_container(&init->type) ? ov_fresh(init, 0) : ov_optc_fresh(init, 0)) return false;
    Expr *call = (Expr *)ov_peel(init);
    if (!call || call->kind != EX_CALL || call->as.call_.fn_expr || call->as.call_.ctor ||
        !call_dispatch_is_static(call) || call->as.call_.wants_tailcall)
        return false;
    const Binding *fb = call->as.call_.fn_binding;
    if (!fb || !fb->is_global || fb->body_is_inline_c || !fb->owned_vec_returns_param_mask ||
        (e->current_fn_name && fb->name == e->current_fn_name))
        return false;
    for (uint32_t i = 0; i < call->as.call_.n_args && i < 32; i++) {
        Expr *ra = call->as.call_.args[i];
        const Expr *a = ov_peel(ra);
        if (!a) return false;
        if (fb->owned_vec_returns_param_mask & (1u << i)) {
            bool optc = ov_optc_inner(&ra->type, NULL);
            OvKind k;
            bool cl;
            g_ov_open_elab = e;
            bool elig = !optc && ov_drop_eligible(&ra->type, &k, &cl);
            g_ov_open_elab = NULL;
            if ((optc || elig) && (optc ? ov_optc_fresh(a, 0) : ov_fresh(a, 0)) &&
                ov_callee_lends_or_returns_arg(fb, i, &ra->type)) {
                char nm[40];
                snprintf(nm, sizeof nm, "__ov_arg_%u", elab_fresh_id(e));
                Binding *tb = binding_new(e, intern_cstr(e->st, nm), ra->type, false, false,
                                          ra->span);
                memset(out, 0, sizeof *out);
                out->binding = tb;
                out->init = ra;
                Expr *v = expr_new(e->arena, EX_VAR, ra->type, ra->span);
                v->as.var.binding = tb;
                call->as.call_.args[i] = v;
                experiment_warn_if_used("owned-containers");
                return true;
            }
        }
        if (a->kind != EX_VAR && a->kind != EX_INT_LIT && a->kind != EX_FLOAT_LIT &&
            a->kind != EX_CSTR_LIT)
            return false;
    }
    return false;
}

/* P5: argument `i` of `call` -- which lends it -- is itself a call of a
 * function that lends or hands back (owned_vec_returns_param_mask) a fresh
 * container or optional container written straight into it: `(vec-len (add
 * (vec-of 1) 2))`, `(vec-len (unwrap (maybe 5)))`.  The slot of that fresh
 * argument, or NULL.  Its value is this call's argument, which this call
 * lends and keeps nowhere, so the fresh one is freed after this call -- as a
 * local of it passed there is.  Only when every argument of the inner call
 * before it is a name or a literal (it is evaluated first). */
static Expr **ov_nested_fresh_arg(Elab *e, Expr *call, uint32_t i) {
    Expr *ic = (Expr *)ov_peel(call->as.call_.args[i]);
    if (!ic || ic->kind != EX_CALL || ic->as.call_.fn_expr || ic->as.call_.ctor ||
        !call_dispatch_is_static(ic) || ic->as.call_.wants_tailcall)
        return NULL;
    const Binding *g = ic->as.call_.fn_binding;
    if (!g || !g->is_global || g->body_is_inline_c ||
        (e->current_fn_name && g->name == e->current_fn_name))
        return NULL;
    for (uint32_t j = 0; j < ic->as.call_.n_args && j < 32; j++) {
        Expr *ra = ic->as.call_.args[j];
        const Expr *a = ov_peel(ra);
        if (!a) return NULL;
        bool optc = ov_optc_inner(&ra->type, NULL);
        OvKind k;
        bool cl;
        g_ov_open_elab = e;
        bool elig = !optc && ov_drop_eligible(&ra->type, &k, &cl);
        g_ov_open_elab = NULL;
        if ((optc || elig) && (optc ? ov_optc_fresh(a, 0) : ov_fresh(a, 0)) &&
            ov_callee_lends_or_returns_arg(g, j, &ra->type))
            return &ic->as.call_.args[j];
        if (a->kind != EX_VAR && a->kind != EX_INT_LIT && a->kind != EX_FLOAT_LIT &&
            a->kind != EX_CSTR_LIT)
            return NULL;
    }
    return NULL;
}

/* P5: the drops of a value bound to `tb` from `init`, appended to drops[]
 * (at most `cap`), the scope already holding `tb`: a struct's fresh fields
 * (every container field when `whole`, a struct some call builds fresh) and
 * its nested parts', an optional container or carrier sum, a deep sum's
 * nodes, or a container. */
static uint32_t ov_bound_value_drops(Elab *e, Binding *tb, const Expr *init, bool whole,
                                     Expr **drops, uint32_t cap, Span sp) {
    uint32_t nd = 0;
    if (ov_byval_struct(&tb->type)) {
        uint32_t fis[16];
        const AdtDef *def = ov_byval_struct(&tb->type);
        uint32_t nf = 0;
        if (whole) {
            for (uint32_t fi = 0; fi < def->ctors[0]->n_fields && nf < 16; fi++) {
                OvKind fk;
                if (ov_struct_field_container(def, fi, &fk)) fis[nf++] = fi;
            }
        } else {
            nf = ov_fresh_struct_fields(init, fis, 16);
        }
        for (uint32_t q = 0; q < nf; q++) {
            OvKind fk;
            (void)ov_struct_field_container(def, fis[q], &fk);
            Expr *dc = ov_field_drop_call(e, tb, def, fis[q], fk, sp);
            if (dc && nd < cap) drops[nd++] = ov_drop_defer(e, dc, sp);
        }
        /* ...and its nested parts' when the value made each fresh. */
        if (ov_def_has_nested_container(def) && ov_struct_deep_fresh(init, def, 0))
            nd += ov_struct_all_nested_drops(e, tb, def, drops + nd, cap - nd, sp);
        return nd;
    }
    bool tdsum = !ov_optc_inner(&tb->type, NULL) && !ov_csum_local_type(&tb->type) &&
                 ov_dsum_def(&tb->type);
    if (ov_optc_inner(&tb->type, NULL) || ov_csum_local_type(&tb->type) || tdsum) {
        bool saved_bd = g_ov_building_drop;
        g_ov_building_drop = true;
        g_ov_csum_free_local = true;
        Expr *dc = elab_form(e, ov_optc_inner(&tb->type, NULL)
                                    ? ov_optc_free_named(e, &tb->type, tb->name->name, sp)
                                : tdsum
                                    ? ov_dsum_free_named(e, tb->name->name, sp)
                                    : ov_csum_free_named(e, &tb->type, tb->name->name, 0,
                                                         sp));
        g_ov_csum_free_local = false;
        g_ov_building_drop = saved_bd;
        if (dc && tdsum) tb->owned_dsum_walked = true;
        if (dc && nd < cap) drops[nd++] = ov_drop_defer(e, dc, sp);
        return nd;
    }
    OvKind k;
    bool cl;
    (void)ov_drop_eligible(&tb->type, &k, &cl);
    Expr *dc = ov_drop_call(e, tb, NULL, k, cl, ov_elem_desc(&tb->type),
                            ov_mm_boxed_vals(&tb->type), sp);
    if (dc && nd < cap) drops[nd++] = ov_drop_defer(e, dc, sp);
    return nd;
}

Expr *elab_owned_hoist_fresh_args(Elab *e, Expr *call) {
    if (!g_opt_owned_containers || g_interpret_mode || !call || call->kind != EX_CALL ||
        call->as.call_.fn_expr || call->as.call_.ctor || !call_dispatch_is_static(call))
        return call;
    const Binding *fb = call->as.call_.fn_binding;
    if (!fb || !fb->is_global || call->as.call_.wants_tailcall ||
        (e->current_fn_name && fb->name == e->current_fn_name))
        return call;
    if (ov_is_container(&call->type) && !ov_call_is_fresh_ctor(call) &&
        !fb->owned_vec_returns_fresh)
        return call;
    uint32_t n = call->as.call_.n_args;
    bool hoist[32] = { false };
    uint32_t nh = 0;
    /* P5: the one argument of an argument's call hoisted instead
     * (ov_nested_fresh_arg), and where. */
    Expr **inner_slot = NULL;
    /* The inner slot is a struct ov_struct_whole_fresh owns whole. */
    bool inner_whole = false;
    /* A hoisted struct argument some call builds fresh whole -- `(eat
     * (wrap (vec-of 7)))` -- rather than a constructor written there. */
    bool whole[32] = { false };
    for (uint32_t i = 0; i < n && i < 32; i++) {
        const Expr *a = ov_peel(call->as.call_.args[i]);
        if (!a) break;
        if (a->kind == EX_INT_LIT || a->kind == EX_FLOAT_LIT || a->kind == EX_CSTR_LIT)
            continue;
        OvKind k;
        bool cl;
        /* The argument as the call took it (an ascription the call put
         * around it carries the type it resolved). */
        const Expr *ra = call->as.call_.args[i];
        /* A struct built over fresh containers, handed by value to a
         * parameter the callee lends: its fresh fields are freed after the
         * call (P5's struct-local drop, for an unnamed struct). */
        if (ov_byval_struct(&ra->type) && ov_struct_has_container(&ra->type)) {
            if (i < 32 && fb->nonretain_inferred &&
                (fb->owned_struct_lend_mask & (1u << i)) &&
                !ov_struct_has_container(&call->type)) {
                if (ov_fresh_struct_fields(ra, NULL, 0)) {
                    hoist[i] = true;
                    nh++;
                    continue;
                }
                const AdtDef *sd = ov_byval_struct(&ra->type);
                /* (or one taken out of a container, `(sumr (vec-pop! g))`:
                 * the container gave all of it up) */
                if (a->kind != EX_VAR &&
                    (ov_struct_whole_fresh(ra, sd, 0) ||
                     (a->kind == EX_CALL && !a->as.call_.fn_expr && !a->as.call_.ctor &&
                      a->as.call_.fn_binding && a->as.call_.fn_binding->is_global &&
                      ov_take_op_name(ov_fn_name(a->as.call_.fn_binding)) &&
                      ov_cstruct_elem(&a->type)))) {
                    hoist[i] = true;
                    whole[i] = true;
                    nh++;
                    continue;
                }
            }
            break;
        }
        /* P5: a fresh optional container or carrier sum, handed to a
         * parameter the callee lends payload and all: freed after the call,
         * as the scope drop of a local of it is. */
        bool optc = ov_optc_inner(&ra->type, NULL);
        /* (a deep sum's nodes too, walked: ov_dsum_free_named) */
        bool dsum = !optc && !ov_csum_local_type(&ra->type) && ov_dsum_def(&ra->type);
        if (optc || dsum || ov_csum_local_type(&ra->type)) {
            if (!(optc ? ov_optc_fresh(a, 0) : dsum ? ov_dsum_fresh(a) : ov_csum_fresh(a, 0)) ||
                !ov_callee_lends_arg(fb, i, &ra->type))
                break;
            hoist[i] = true;
            nh++;
            continue;
        }
        g_ov_open_elab = e;
        bool elig = ov_drop_eligible(&ra->type, &k, &cl);
        g_ov_open_elab = NULL;
        if (!elig || !ov_fresh(a, 0) || !ov_callee_lends(fb, i)) {
            /* `(vec-len (add (vec-of 1) 2))`, `(vec-len (unwrap (maybe
             * 5)))`: a fresh argument of a callee that lends it or hands it
             * back, whose value this call lends -- freed after this call. */
            if (elig && ov_callee_lends(fb, i)) inner_slot = ov_nested_fresh_arg(e, call, i);
            /* `(vec-len (.xs (make-box 1)))`: a container field read of a
             * struct a call builds fresh, every container its own -- the
             * struct is bound first and its containers freed after this
             * call, as a local of it read there is. */
            if (!inner_slot && elig && ov_callee_lends(fb, i) && ra->type.kind != TY_ADT &&
                a->kind == EX_GET_FIELD) {
                Expr *sx = a->as.get_field_.struct_expr;
                const Expr *ps = ov_peel(sx);
                const AdtDef *sd = sx ? ov_byval_struct(&sx->type) : NULL;
                if (sd && ps && ps->kind != EX_VAR && ov_struct_whole_fresh(sx, sd, 0)) {
                    inner_slot = &((Expr *)a)->as.get_field_.struct_expr;
                    inner_whole = true;
                }
            }
            /* The same read under a program's control-effect operand
             * hoist, `(let [__ctlhoist_N (make-box 1)] (. __ctlhoist_N xs))`:
             * the struct the hoist binds is the one bound first. */
            if (!inner_slot && elig && ov_callee_lends(fb, i) && ra->type.kind != TY_ADT &&
                a->kind == EX_LET && a->as.let_.n == 1) {
                LetBinding *hb = &((Expr *)a)->as.let_.bindings[0];
                const Expr *fr = ov_peel(a->as.let_.body);
                const Expr *fs = fr && fr->kind == EX_GET_FIELD
                                     ? ov_peel(fr->as.get_field_.struct_expr) : NULL;
                Expr *sx = hb->init;
                const Expr *ps = ov_peel(sx);
                const AdtDef *sd = sx ? ov_byval_struct(&sx->type) : NULL;
                if (hb->binding && hb->binding->name &&
                    strncmp(hb->binding->name->name, "__ctlhoist_", 11) == 0 && fs &&
                    fs->kind == EX_VAR && fs->as.var.binding == hb->binding && sd && ps &&
                    ps->kind != EX_VAR && ov_struct_whole_fresh(sx, sd, 0)) {
                    inner_slot = &hb->init;
                    inner_whole = true;
                }
            }
            break;
        }
        hoist[i] = true;
        nh++;
    }
    if (nh == 0 && !inner_slot) return call;
    if (inner_slot) nh++;
    Span sp = call->span;
    LetBinding *lbs = (LetBinding *)arena_alloc(e->arena, nh * sizeof(LetBinding));
    Expr **drops = (Expr **)arena_alloc(e->arena, nh * 16 * sizeof(Expr *));
    bool *lwhole = (bool *)arena_alloc(e->arena, nh * sizeof(bool));
    uint32_t nl = 0, nd = 0;
    Scope tmp;
    scope_init(&tmp, e->scope);
    for (uint32_t i = 0; i <= n && i < 33; i++) {
        Expr **slot = i < n ? (hoist[i] ? &call->as.call_.args[i] : NULL) : inner_slot;
        if (!slot) continue;
        Expr *a = *slot;
        char nm[40];
        snprintf(nm, sizeof nm, "__ov_arg_%u", elab_fresh_id(e));
        const Symbol *sym = intern_cstr(e->st, nm);
        Binding *tb = binding_new(e, sym, a->type, false, false, sp);
        lbs[nl].binding = tb;
        lbs[nl].init = a;
        lwhole[nl] = i < n ? whole[i] : inner_whole;
        nl++;
        Expr *v = expr_new(e->arena, EX_VAR, a->type, sp);
        v->as.var.binding = tb;
        *slot = v;
        scope_add(&tmp, tb);
    }
    Scope *saved = e->scope;
    e->scope = &tmp;
    for (uint32_t j = 0; j < nl; j++)
        nd += ov_bound_value_drops(e, lbs[j].binding, lbs[j].init, lwhole[j], drops + nd,
                                   nh * 16 - nd, sp);
    e->scope = saved;
    scope_free(&tmp);
    experiment_warn_if_used("owned-containers");
    Expr *body = expr_new(e->arena, EX_DO, call->type, sp);
    body->as.do_.n = 1 + nd;
    body->as.do_.items = (Expr **)arena_alloc(e->arena, (1 + nd) * sizeof(Expr *));
    body->as.do_.items[0] = call;
    for (uint32_t j = 0; j < nd; j++) body->as.do_.items[1 + j] = drops[j];
    Expr *let = expr_new(e->arena, EX_LET, call->type, sp);
    let->as.let_.bindings = lbs;
    let->as.let_.n = nl;
    let->as.let_.body = body;
    return let;
}
