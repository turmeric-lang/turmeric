/* elab_owned.c -- what owned-sig keeps of the old owned-containers analysis.
 *
 * The `--enable=owned-containers` flag is gone, and so are its hooks into
 * the elaborator (the refusals, the scope-exit walk, the place rewrites).
 * What is left here is what `--enable=owned-sig` (elab_ownsig.c) and the
 * emitter still call:
 *
 *   - the type questions: which types own something, and how (a container,
 *     a sum or struct that holds one, a closure) -- ov_is_container and the
 *     ov_*_elem / ov_*sum* family, and the descriptors the emitter reads;
 *   - the drop builders: the free call for a local or a field of one of
 *     those types (ov_drop_call and its kin), and the glue tables;
 *   - the facts inferred per function from its body (owned_vec_infer_masks
 *     and the masks it fills on the Binding);
 *   - the osig_* entry points at the end of the file, which is how
 *     elab_ownsig.c reaches all of the above.
 *
 * g_opt_owned_containers is an internal switch now: false while a program
 * is elaborated, set by elab_toplevel.c once the owned-sig pass has run and
 * by the osig_* entry points around the code they build.  The emitter and
 * the type classifiers read it.
 *
 * Comments below that say "P1".."P7" or "R1".."R3" name phases and rules of
 * docs/upcoming/owned-containers-plan.md.
 */
#include "elab_internal.h"
#include "diag.h"
#include "globals.h"
#include "cps.h"          /* cps_visit_children */
#include "runtime/experiments.h"

bool effect_row_is_empty(struct EffectRow *row);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Set while a scope-exit drop call is elaborated (ov_drop_call), so the
 * free it calls is not taken for the program's own explicit free. */
static bool g_ov_building_drop;

static bool ov_sym_is(const Symbol *s, const char *nm) {
    return s && strcmp(s->name, nm) == 0;
}

/* ------------------------------------------------------------------------- *
 * Types
 * ------------------------------------------------------------------------- */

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

/* A stdlib Vec, Set, Map or MutableMap -- one handle word. */
bool owned_container_type(const Type *t) {
    return ov_is_container(t);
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
/* P7: an optional container a Vec, MutableMap or Map may own as its element
 * -- `(Option (Vec int))`, a niche word: the container itself, or 0 for
 * `None`, which every free by a descriptor skips.  The container frees it by
 * the inner container's descriptor; its inner type in *inner. */
static int64_t ov_container_desc(const Type *t, int depth);
static bool ov_is_container(const Type *t);
static bool ov_optc_elem(const Type *t, Type *inner) {
    Type in;
    if (!t || !ov_optc_inner(t, &in) || !ov_is_container(&in) || !ov_container_desc(&in, 1))
        return false;
    if (inner) *inner = in;
    return true;
}

/* ...and a MutableMap's value of one, which the map stores as the carrier's
 * Option box (`tur_box_some` of the container; 0 for `None`): kind 5, freed
 * by the program's glue for the type -- its container by the inner
 * descriptor -- and then the box (elab_owned_glue_optc_desc). */
static int64_t ov_glue_id(const Type *t);
static int64_t ov_optc_box_desc(const Type *t) {
    if (!ov_optc_elem(t, NULL)) return 0;
    int64_t id = ov_glue_id(t);
    return id < 0 ? 0 : (5 | (id << 8));
}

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
static bool ov_optc_cstruct(const Type *t);
static bool ov_cstruct_optc_field(const AdtDef *d, uint32_t fi);
static bool ov_cstruct_vsum_field(const AdtDef *d, uint32_t fi, Type *out);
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

/* P7: a by-value sum that holds closures -- `(Option (fn [int] int))`, a
 * defdata `(On (fn [int] int)) (Off)` -- and otherwise only scalars and
 * plain structs (inline, or in a payload box of their own).  An element of
 * one is a box (the container's) holding the sum, as a glued sum's is: the
 * container frees the live constructor's closures and payload boxes through
 * the program's glue for the type (kind 5), then the box.  A match on a read
 * of one binds views of its closures (ov_match_on_node). */
static bool ov_csum_type_closure(const Type *ft);
static bool ov_vcsum_elem(const Type *t);
static bool ov_fsum_elem(const Type *t) {
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n = 0;
    if (!t) return false;
    if (!type_extract_adt_app(t, &def, args, &n) || !def) {
        if (t->kind != TY_ADT || !t->as.adt_.def) return false;
        def = (AdtDef *)t->as.adt_.def;
        n = 0;
    }
    if (def->is_heap || def->is_opaque || def->is_self_recursive || def->n_ctors < 2 ||
        !ov_csum_def(t))
        return false;
    bool clo = false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        if (!c) return false;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            if (f->drop_inner_def) return false;
            if (f->full_type) {
                Type sub = n ? substitute_adt_app_type_owned(f->full_type, def, args)
                             : clone_struct_app_type(*f->full_type);
                bool fn = ov_csum_type_closure(&sub);
                free_struct_app_type(sub);
                if (fn) { clo = true; continue; }
            }
            if (ov_sum_field_class(def, f, args, n, 0) == 2) return false;
        }
    }
    return clo;
}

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
    return i >= 0 && i < g_ov_glue_n && ov_dsum_elem(&g_ov_glue_types[i]) &&
           !ov_fsum_elem(&g_ov_glue_types[i]);
}
/* (...or a by-value sum of closures, whose live constructor's closures the
 * glue drops -- `ft`, a field's type, is one the sum owns.) */
bool elab_owned_glue_is_fsum(int i) {
    return i >= 0 && i < g_ov_glue_n && ov_fsum_elem(&g_ov_glue_types[i]);
}
/* A by-value sum of closures an owning container holds (ov_fsum_elem): a
 * take of one hands the caller the closures (the emitter's sum drop). */
bool elab_owned_type_is_fsum(const Type *t) { return ov_fsum_elem(t); }
bool elab_owned_type_is_owned_closure(const Type *ft) { return ov_csum_type_closure(ft); }
const Type *elab_owned_glue_type(int i) {
    return (i >= 0 && i < g_ov_glue_n) ? &g_ov_glue_types[i] : NULL;
}
/* (For the emitter: the glue at `i` is a MutableMap's optional container,
 * the carrier box around it -- the inner container's descriptor, else 0.) */
int64_t elab_owned_glue_optc_desc(int i) {
    Type in;
    if (i < 0 || i >= g_ov_glue_n || !ov_optc_elem(&g_ov_glue_types[i], &in)) return 0;
    return ov_container_desc(&in, 1);
}
/* P7: a struct of containers a Vec or MutableMap element may be (defined
 * after ov_container_desc, whose descriptors its glue frees by). */
static bool ov_cstruct_elem(const Type *t);
static bool ov_csum_type_plain_struct(const Type *ft);

/* P5/P7: a deep sum's node a Vec or MutableMap element may be
 * (ov_dsum_elem, defined with ov_dsum_def). */
static bool ov_dsum_elem(const Type *t);
static bool ov_dsum_clo_elem(const Type *t);

/* A type a container frees through glue: a glued sum, a struct of
 * containers (ov_cstruct_elem), or a deep sum's node (ov_dsum_elem). */
static bool ov_glue_type(const Type *t) {
    return t && (ov_glued_sum(t) || ov_cstruct_elem(t) || ov_dsum_elem(t) || ov_fsum_elem(t) ||
                 ov_vcsum_elem(t));
}

/* The descriptor of a type freed through glue: kind 5, the glue id from bit
 * 8; 0 when it is not one (or the registry is full).  Bit 3 (flag 1) says
 * the element's box is a Map's -- `tur_hamt_box_key`, released by its count
 * -- rather than a malloc'd Vec or MutableMap element box.  A deep sum's
 * node is kind 6: the element is the node itself (no box), which the glue
 * walks and frees (`__tur_owned_sum_glue`) -- a Map's value of one too: the
 * HAMT counts the node word itself, as it counts a container. */
static int64_t ov_glue_desc_as(const Type *t, bool hamt_box) {
    if (!ov_glue_type(t)) return 0;
    bool dsum = !ov_glued_sum(t) && !ov_cstruct_elem(t) && !ov_fsum_elem(t) && !ov_vcsum_elem(t);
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
    /* ...and a `return` after a move of the handle on its path (`(when bad
     * (vec-push! rows xs) (return 0))`): the move hands it to its new owner,
     * the `return` leaves without it (ov_move_then_return; to `rets` too). */
    bool           move_ret;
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
    /* sum-with-container-arm-node-never-freed: the scope's node-only drop of
     * `v` itself, `(defer (tur-owned-node-release v))`, is taken as given --
     * a carrier-sum node's walk asked whether it only lends the node
     * (ov_csum_holder), once its scope drop is in place. */
    bool           node_drop_ok;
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

static bool ov_mut_set_type(const Binding *v) {
    if (!v || !v->is_mut || v->is_global || v->is_param) return false;
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    OvKind k = ov_container_kind(&v->type, &val, &key);
    return k != OC_NONE;
}

/* borrow-mut-lent-container-leaks: a `&mut T` lends what a `&T` does -- the
 * callee may write through it in place, never move out of it -- so both
 * borrow kinds are a lend the callee walk (ov_ref_container_lent,
 * ov_ref_param_lent) then checks. */
static bool ov_ref_kind(TypeKind k) { return k == TY_REF_IMMUT || k == TY_REF_MUT; }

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

/* ...or, for a parameter, a field read's receiver handed through a typed
 * identity, `(.tag (keep-o o))`: the identity hands `o` back unchanged, so
 * the read is `o`'s (a callee that only reads through it lends `o`). */
static const Expr *ov_peel_identity(const Expr *x);
static bool ov_is_sv_recv(const OvWalk *w, const Expr *x) {
    if (ov_is_sv_var(w, x)) return true;
    return w->sv && w->sv->is_param && ov_is_sv_var(w, ov_peel_identity(x));
}

/* P7 S2: is `x` the field-mode struct handed on by reference -- `(& sv)`, or
 * the `&T` parameter itself? */
static bool ov_is_sv_ref(const OvWalk *w, const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    if (!w->sv || !x) return false;
    if (x->kind == EX_BORROW_IMMUT || x->kind == EX_BORROW_MUT) {
        const Expr *in = x->kind == EX_BORROW_IMMUT ? x->as.borrow_immut_.expr
                                                    : x->as.borrow_mut_.expr;
        while (in && in->kind == EX_ASCRIBE) in = in->as.ascribe_.inner;
        return in && in->kind == EX_VAR && in->as.var.binding == w->sv;
    }
    return x->kind == EX_VAR && x->as.var.binding == w->sv &&
           ov_ref_kind(x->as.var.binding->type.kind);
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

/* The constructor a `^construct` wrapper builds from its parameters in order,
 * or NULL -- stdlib's `(defn ^construct some [A] [x : A] : (Option A)
 * (Some x))`, and ok/err/none: a call of one is that constructor's call, so
 * what makes `(Some v)` fresh (or a move of `v`) makes `(some v)` so. */
static const CtorDef *ov_construct_wrapper_ctor(const Binding *fb) {
    if (!fb || !fb->is_global || !fb->is_construct_template || fb->body_is_inline_c)
        return NULL;
    const FnDef *fd = fb->source_fn_def;
    if (!fd || !fd->body) return NULL;
    const Expr *b = ov_peel(fd->body);
    while (b && b->kind == EX_DO && b->as.do_.n == 1) b = ov_peel(b->as.do_.items[0]);
    if (!b || b->kind != EX_CALL || !b->as.call_.ctor || b->as.call_.n_args != fd->n_params)
        return NULL;
    for (uint32_t i = 0; i < fd->n_params; i++) {
        const Expr *a = ov_peel(b->as.call_.args[i]);
        if (!a || a->kind != EX_VAR || !fd->params[i] || a->as.var.binding != fd->params[i])
            return NULL;
    }
    return b->as.call_.ctor;
}

/* The constructor a call builds: its own, or a `^construct` wrapper's. */
static const CtorDef *ov_call_ctor(const Expr *c) {
    if (!c || c->kind != EX_CALL) return NULL;
    if (c->as.call_.ctor) return c->as.call_.ctor;
    if (c->as.call_.fn_expr || !call_dispatch_is_static(c)) return NULL;
    return ov_construct_wrapper_ctor(c->as.call_.fn_binding);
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
static const AdtDef *ov_dsum_def(const Type *t);
static bool ov_dsum_fresh(const Expr *x);
static bool ov_spine_def_ok(const AdtDef *d);
static uint32_t ov_cpass_infer(const Binding *b, Binding *const *params, uint32_t n_params,
                               const Expr *body, uint32_t *clean);
static bool ov_csum_node_arg(const Expr *a);
static bool ov_csum_pass_node(const Expr *c);
static const Expr *ov_arg_hoist_call(const Expr *x);
static bool ov_cp_def_ok(const Type *t);
static bool ov_spine_tail(const Binding *self, const AdtDef *d, const Expr *x, int k);
static bool ov_dsum_rets_fresh(const Expr *body);
static bool ov_dsum_body_fresh(const Expr *body);
static bool ov_dsum_fresh_over_locals(const LetBinding *binds, uint32_t n_binds, uint32_t k,
                                      const Expr *body);
static bool ov_part_call_over_locals(const LetBinding *binds, uint32_t n_binds, uint32_t k,
                                     const Expr *body);
static bool ov_dsum_binder_type(const Type *t);
/* P5: the frees ov_param_rebuild_frees built for a deep sum parameter's
 * match arms, put in front of them once the inference makes it a rebuild
 * parameter (ov_rb_attach). */
typedef struct {
    const Binding *param;
    MatchArm      *arm;
    Expr          *prologue;
    Arena         *arena;
    /* (or, set, the leaf of an arm's value the prologue goes in front of:
     * a path that drops a field the arm names on others, ov_rb_drop_leaves) */
    Expr         **slot;
} OvRbPending;
static OvRbPending *g_ov_rb_pending;
static uint32_t g_ov_rb_n;
static uint32_t g_ov_rb_nsites;
static const AdtDef *ov_csum_def(const Type *t);
static bool ov_csum_fresh(const Expr *x, int d);
static bool ov_csum_local_type(const Type *t);
static bool ov_cstruct_field_fresh(const Expr *x, uint32_t fi, int d);
static bool ov_cstruct_field_csum(const CtorDef *c, uint32_t fi);
static bool g_ov_csum_param_box_fresh;   /* (below, ov_csum_param_box) */
static bool ov_ds_take_call(const Expr *c);
static bool ov_csum_binder(const Binding *b);
static bool ov_optc_inner(const Type *t, Type *inner);
static bool ov_optc_fresh(const Expr *x, int d);
static Form *ov_sym_target(Elab *e, const void *ud, Span span);
static const AdtDef *ov_struct_place_type(const Type *t);
static bool ov_counted_wrapper(const Expr *x);
/* `x` without the counted use windows around it (ov_wrap_counted). */
static const Expr *ov_peel_counted(const Expr *x) {
    x = ov_peel(x);
    for (int d = 0; d < 32 && ov_counted_wrapper(x); d++)
        x = ov_peel(x->as.do_.items[x->as.do_.n - 1]);
    return x;
}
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
        if (ov_is_sv_recv(w, se)) {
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
               ov_ref_kind(in->as.var.binding->type.kind);
    }
    if (x->kind == EX_VAR)
        return ov_is_v(w, x->as.var.binding) &&
               !(w->v_ref && ov_ref_kind(x->as.var.binding->type.kind));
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
            (ov_csum_type_cstruct(&se->as.var.binding->type) ||
             ov_optc_cstruct(&se->as.var.binding->type)) &&
            (ov_is_container(&x->type) || ov_csum_type_closure(&x->type) ||
             ov_optc_inner(&x->type, NULL)))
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
    if (x->kind == EX_BORROW_MUT) return ov_is_v_var(w, x->as.borrow_mut_.expr);
    return w->v_ref && x->kind == EX_VAR && ov_is_v(w, x->as.var.binding) &&
           ov_ref_kind(x->as.var.binding->type.kind);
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

/* The reads that hand out an element's own handle: a borrow (R2). */
static bool ov_read_op_name(const char *nm) {
    /* P7: a persistent Map owns its closures too (hamt.c counts them), so
     * `map-get` (the macro, and the bridge it expands to) is a borrow. */
    return nm && (strcmp(nm, "vec-get") == 0 || strcmp(nm, "mutmap-get") == 0 ||
                  strcmp(nm, "map-get") == 0 || strcmp(nm, "map-get-eq-o") == 0 ||
                  strcmp(nm, "mutmap-slot-value") == 0);
}

/* P7: the argument a call reads an element out of -- argument 0 of a read
 * operation (vec-get, map-get, ...) -- or -1 when the call is not a read. */
static int ov_call_read_arg(const Expr *c) {
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr) return -1;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global) return -1;
    if (ov_read_op_name(fb->name ? fb->name->name : NULL)) return 0;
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
    /* ...or a carrier sum a local frees whole, whose payload the callee may
     * hand back: `(ok-val r)`, `(err-val r)` (owned-ok-val-of-result-leaks).
     * The sum stays the caller's -- its local's drop, or the fresh argument's
     * hoisted local's -- and the call's value is its payload. */
    return fb && i < 32 && !fb->body_is_inline_c && at &&
           ((ov_is_container(at) && !ov_payload_owner_arg(at)) || ov_optc_inner(at, NULL) ||
            ov_csum_local_type(at)) &&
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
    /* (or lent but for a sub-node it may hand back: its caller walks the
     * rest, owned_dsum_part_param_mask) */
    return ov_callee_lends_arg(fb, i, t) || (fb->owned_dsum_part_param_mask & (1u << i));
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
/* An entry point the elaborator calls while it elaborates a function body
 * runs walks that tell a self call (a back edge, a fact still being
 * inferred) from another call by this name: set it to the function being
 * elaborated first, never leave it to whichever function the last check
 * ran in (owned-pass-stale-current-function). */
#define OV_ENTER(e) (g_ov_cur_fn = (e)->current_fn_name)

/* P5: is `init` a call that may hand the handle (or its payload) back as
 * its value -- `(take-it v)`, `(unwrap v)`, `(add v 1)`, a function whose
 * owned_vec_returns_param_mask has the handle's position?  A local bound to
 * it is then the handle, as one bound to the handle itself is: what it does
 * is what the handle does.  With `walk`, the call's other arguments must
 * keep nothing of the handle. */
/* Set while a walk asks whether a deep sum *parameter* is lent
 * (owned_vec_nonretain_mask, ov_dsum_part_param): a local bound to a call
 * that hands back a sub-node of it (owned_dsum_part_param_mask), `(let [r
 * (tl l)] (len r))`, is then the handle -- the caller owns the whole tree and
 * frees it after the call.  Not for a local's own walk: a local is walked but
 * for such a value instead (ov_part_later_init), which is then its own. */
static bool g_ov_part_alias;
static uint32_t ov_part_mask(const Binding *fb);
static uint32_t ov_own_mask(const Binding *fb);
/* ...and, while ov_dsum_part_param asks it of one parameter, the function
 * and that parameter's bit: its own call takes the bit (the greatest fixed
 * point, as ov_pl_value does), `(let [t (dn r (- k 1))] t)`. */
static const Binding *g_ov_pl_self;
static uint32_t g_ov_pl_bit;

/* named-let-loop-owned-container-leaks: a named let's loop, `(letrec [loop
 * (fn ..)] (loop a ..))` (elab_owned_named_loop), stands for its entry call:
 * that call, and the loop's lambda in *lam.  Any other expression is itself
 * (*lam NULL); a letrec of such a loop whose body is not that call, NULL. */
static const Expr *ov_named_loop_entry(const Expr *x, const Expr **lam) {
    *lam = NULL;
    if (!x || x->kind != EX_LETREC || x->as.let_.n != 1) return x;
    return x;
}

/* ...and does the loop's lambda capture `b`? */
static bool ov_named_loop_captures(const Expr *lam, const Binding *b) {
    const Expr *l = ov_peel(lam);
    if (!l || l->kind != EX_CLOSURE || !l->as.closure_.closure) return false;
    const struct Closure *c = l->as.closure_.closure;
    for (uint32_t i = 0; i < c->n_captures; i++)
        if (c->captures[i] == b) return true;
    return false;
}

static bool ov_csum_holder(OvWalk *w, const Expr *init, const Binding *lb,
                           const LetBinding *rest, uint32_t n_rest, const Expr *body);
/* Is `x` `(tur-owned-node-release v)` -- a carrier-sum node's node-only drop
 * (ov_csum_node_only_drop)? */
static bool ov_is_node_release_of(const Expr *x, const Binding *v) {
    x = ov_peel(x);
    if (!x || x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.n_args != 1) return false;
    const Binding *fb = x->as.call_.fn_binding;
    if (!fb || !fb->name || strcmp(fb->name->name, "tur-owned-node-release") != 0) return false;
    const Expr *a = ov_peel(x->as.call_.args[0]);
    return a && a->kind == EX_VAR && a->as.var.binding == v;
}
static Type ov_csum_field_type(const Type *t, const CtorDef *c, uint32_t fi);
static bool ov_returns_call_alias(OvWalk *w, const Expr *init, bool walk) {
    const Expr *nl_lam = NULL;
    const Expr *x = ov_named_loop_entry(ov_peel(init), &nl_lam);
    if (!x || x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor ||
        !call_dispatch_is_static(x) || x->as.call_.wants_tailcall)
        return false;
    const Binding *fb = x->as.call_.fn_binding;
    bool pl_self = g_ov_part_alias && fb && g_ov_pl_self && fb == g_ov_pl_self;
    if (!fb || !fb->is_global || fb->body_is_inline_c ||
        (!pl_self && g_ov_cur_fn && fb->name == g_ov_cur_fn))
        return false;
    int hj = -1;
    if (g_ov_part_alias && ov_dsum_def(&x->type)) {
        uint32_t m = pl_self ? g_ov_pl_bit : ov_part_mask(fb);
        for (uint32_t i = 0; m && i < x->as.call_.n_args && i < 32 && hj < 0; i++) {
            const Expr *ra = x->as.call_.args[i];
            if ((m & (1u << i)) && ov_is_v_var(w, ra) && ov_dsum_def(&ra->type)) hj = (int)i;
        }
    }
    if (hj < 0) {
        if (!fb->owned_vec_returns_param_mask) return false;
        if (!ov_is_container(&x->type) && !ov_optc_inner(&x->type, NULL)) return false;
        for (uint32_t i = 0; i < x->as.call_.n_args && i < 32 && hj < 0; i++) {
            const Expr *ra = x->as.call_.args[i];
            if ((fb->owned_vec_returns_param_mask & (1u << i)) && ov_is_v_var(w, ra) &&
                ov_callee_lends_or_returns_arg(fb, i, &ra->type))
                hj = (int)i;
        }
    }
    if (hj < 0) return false;
    if (!walk) return true;
    /* (a loop's lambda that captures the handle uses it too) */
    if (nl_lam && !ov_ok(w, nl_lam, false)) return false;
    for (uint32_t i = 0; i < x->as.call_.n_args; i++)
        if ((int)i != hj && !ov_ok(w, x->as.call_.args[i], false)) return false;
    return ov_ok(w, x->as.call_.dict_arg, false);
}

/* owned-ok-val-of-result-leaks: `(if (err? r) (return -1) (ok-val r))` -- an
 * `if` whose condition only reads the handle and each of whose branches
 * either leaves (a `return`, a panic) or is the handle, or a call that may
 * hand it back (ov_returns_call_alias); at least one is.  A local bound to it
 * is the handle, as one bound to the call is.  With `walk`, the condition,
 * the leaving branches and the calls' other arguments are walked. */
static bool ov_path_leaves(const Expr *x) {
    return x && (x->type.kind == TY_NEVER || x->kind == EX_RETURN || x->kind == EX_PANIC ||
                 x->kind == EX_PANIC_WITH);
}
/* (`other`: a branch may also be a value that does not name the handle at
 * all -- a fresh default, `(if (some? o) (unwrap o) (vec-new))`, or another
 * local's container.  The local bound to it is then the handle on some paths
 * only.  Following it as the handle is the conservative reading (its uses are
 * the handle's), and its own drop runs only where a fresh branch ran
 * (ov_mixed_leaves' flag), so the handle's scope drop and that one never free
 * the same container.  Not for a branch that names the handle and that
 * ov_fresh calls fresh: the flag would be set where the value may be the
 * handle.  owned-get-or-default-arm-local-leaks.) */
static bool ov_fresh(const Expr *x, int depth);
/* (a branch a take hand-off has given its drops, `(do LEAF DROP..)`
 * (ov_take_handoff's keep leaves): the leaf, when no drop names the handle) */
static const Expr *ov_cond_branch(OvWalk *w, const Expr *b) {
    b = ov_peel(b);
    if (!b || b->kind != EX_DO || b->as.do_.n < 2) return b;
    for (uint32_t i = 1; i < b->as.do_.n; i++) {
        const Expr *it = b->as.do_.items[i];
        if (!it || it->kind != EX_DEFER || !it->as.defer_.owned_container_drop ||
            ov_mentions(w, it))
            return b;
    }
    return ov_peel(b->as.do_.items[0]);
}
/* (while owned_vec_returns_param_mask is computed for an optional container
 * parameter: a `match` on the handle itself whose arm hands on its container
 * binder -- `v (match o (Some w) w (None) d)` -- is the payload on that arm
 * (ov_cond_alias_other).  Never in a scope drop's walk: there the payload's
 * own owner is decided by the take hand-off.) */
static bool g_ov_rpay_walk;
static const Binding *ov_take_value(const MatchArm *arm, const Expr *y, uint32_t *field);
static bool ov_cond_alias_other(OvWalk *w, const Expr *init, bool walk, int d, bool other) {
    const Expr *x = ov_peel(init);
    if (!x || d > 4) return false;
    if (g_ov_rpay_walk && x->kind == EX_MATCH && x->as.match_.n_arms &&
        !x->as.match_.non_exhaustive && ov_is_v_var(w, ov_peel(x->as.match_.scrutinee))) {
        bool any = false;
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
            const MatchArm *arm = &x->as.match_.arms[i];
            const Expr *b = ov_cond_branch(w, arm->body);
            if (!b || arm->guard) return false;
            if (ov_path_leaves(b)) continue;
            uint32_t fi = 0;
            const Binding *tb = ov_take_value(arm, b, &fi);
            if (tb && fi == UINT32_MAX && b->kind == EX_VAR && b->as.var.binding == tb) {
                any = true;
                continue;
            }
            if (!other || ov_mentions(w, b)) return false;
            if (walk && !ov_ok(w, arm->body, true)) return false;
        }
        return any;
    }
    /* (owned-match-handoff-let-bound-leaks: a `match` reads as the `if` does
     * -- `v (match o (Some w) w (None) d)` with `d` the handle -- when its
     * scrutinee and guards do not name the handle, so no arm's binder is a
     * part of it; every arm body is a branch.) */
    const Expr *br[16];
    uint32_t nbr = 0;
    if (x->kind == EX_IF && x->as.if_.else_or_null) {
        br[nbr++] = x->as.if_.then_;
        br[nbr++] = x->as.if_.else_or_null;
    } else if (x->kind == EX_MATCH && x->as.match_.n_arms && x->as.match_.n_arms <= 16 &&
               !x->as.match_.non_exhaustive && !ov_mentions(w, x->as.match_.scrutinee)) {
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
            if (x->as.match_.arms[i].guard && ov_mentions(w, x->as.match_.arms[i].guard))
                return false;
            br[nbr++] = x->as.match_.arms[i].body;
        }
    } else {
        return false;
    }
    if (other && (!w->v || w->sv || w->spath_n)) other = false;
    bool any = false;
    for (uint32_t k = 0; k < nbr; k++) {
        const Expr *b = ov_cond_branch(w, br[k]);
        if (!b) return false;
        if (ov_path_leaves(b)) continue;
        if (ov_is_v_var(w, b) || ov_returns_call_alias(w, b, false) ||
            ov_cond_alias_other(w, b, false, d + 1, other)) {
            if (other && ov_fresh(b, 0)) return false;
            any = true;
            continue;
        }
        if (other && !ov_mentions(w, b)) continue;
        return false;
    }
    if (!any) return false;
    if (!walk) return true;
    if (x->kind == EX_IF) {
        if (!ov_ok(w, x->as.if_.cond, true)) return false;
    } else {
        if (!ov_ok(w, x->as.match_.scrutinee, true)) return false;
        for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
            if (x->as.match_.arms[i].guard && !ov_ok(w, x->as.match_.arms[i].guard, true))
                return false;
    }
    for (uint32_t k = 0; k < nbr; k++) {
        const Expr *b = ov_cond_branch(w, br[k]);
        if (ov_path_leaves(b)) {
            if (!ov_ok(w, b, false)) return false;
        } else if (ov_is_v_var(w, b)) {
            continue;
        } else if (ov_returns_call_alias(w, b, false)) {
            if (!ov_returns_call_alias(w, b, true)) return false;
        } else if (ov_cond_alias_other(w, b, false, d + 1, other)) {
            if (!ov_cond_alias_other(w, b, true, d + 1, other)) return false;
        } else if (!other || ov_mentions(w, b) || !ov_ok(w, b, true)) {
            return false;
        }
    }
    return true;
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
/* Is each binding of the CTL hoist `lt` one argument of its constructor `c`
 * (so walking `c`'s arguments, unhoisted, reads every hoisted value once)? */
static bool ov_hoist_args_cover(const Expr *lt, const Expr *c) {
    for (uint32_t j = 0; j < lt->as.let_.n; j++) {
        uint32_t uses = 0;
        for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
            const Expr *p = ov_peel(c->as.call_.args[i]);
            if (p && p->kind == EX_VAR && p->as.var.binding == lt->as.let_.bindings[j].binding)
                uses++;
        }
        if (uses != 1) return false;
    }
    return true;
}
static const Expr *ov_payload_take_var(const Expr *a);
static bool ov_names_b(const Binding *b, const Expr *x, bool sets_only);
/* `a` is `(ok-val r)` / `(unwrap o)` of the sum local the walk is about,
 * naming it nowhere else: a `return` of it hands the payload on.  (A
 * carrier sum's other payload, `(ok-val r)` of an `Err`, is left behind:
 * a leak, never a free of what the value holds.) */
static bool ov_ret_payload_of_v(const OvWalk *w, const Expr *a) {
    const Expr *c = ov_peel(a);
    const Expr *pv = c ? ov_payload_take_var(c) : NULL;
    if (!pv || !ov_is_v(w, pv->as.var.binding)) return false;
    for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
        const Expr *x = c->as.call_.args[i];
        if (ov_peel(x) != pv && ov_names_b(pv->as.var.binding, x, false)) return false;
    }
    return true;
}
static bool ov_ret_hands(OvWalk *w, const Expr *ret) {
    if (!w->v || w->sv || w->v_ref || w->n_rets == 8) return false;
    /* (under the drops ov_ret_drops gave it for other locals) */
    bool own = false;
    const Expr *rv = ov_ret_drop_inner(ov_peel(ret->as.return_.value), w->v, &own);
    if (!rv || own) return false;
    if (rv->kind == EX_CALL && ov_ret_payload_of_v(w, rv)) {
        /* `(return (ok-val r))`: the payload of `v` itself */
    } else if (rv->kind != EX_VAR) {
        const Expr *c = rv, *lt = NULL;
        if (c->kind == EX_LET && elab_let_is_ctl_hoist(c)) {
            lt = c;
            c = ov_peel(c->as.let_.body);
        }
        if (!c || c->kind != EX_CALL || !c->as.call_.ctor) return false;
        /* Each argument, the hoisted value for one the CTL hoist bound
         * ahead (a plain local, `(Cons __ctlhoist_N t)`, is not hoisted). */
        if (lt && !ov_hoist_args_cover(lt, c)) return false;
        bool hit = false;
        for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
            const Expr *a = ov_unhoist_arg(lt, c->as.call_.args[i]);
            int sh = (ov_is_v_var(w, a) || ov_ret_payload_of_v(w, a)) ? 1
                                                                       : ov_ret_struct_hands(w, a);
            if (sh < 0) return false;
            if (sh) {
                if (hit) return false;   /* two owners of one container */
                hit = true;
                continue;
            }
            if (!ov_ok(w, a, false)) return false;
        }
        if (!hit) return false;
    } else if (!ov_is_v_var(w, rv)) {
        return false;
    }
    w->rets[w->n_rets++] = (Expr *)ret;
    return true;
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
    /* (lent, never handed back: a self call's node release,
     * elab_owned_self_node_args) */
    bool           strict;
    Type           at;
} OvTent;
typedef struct {
    OvTent   t[OV_MAX_TENT];
    uint32_t n;
} OvTentSet;
static OvTentSet *g_ov_tent;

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
    t->strict = false;
    if (at) t->at = *at;
    else memset(&t->at, 0, sizeof t->at);
    return true;
}

static bool ov_callee_lends_or_returns_arg(const Binding *fb, uint32_t i, const Type *at);
static bool ov_callee_lends_arg(const Binding *fb, uint32_t i, const Type *at);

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
static bool ov_has_move_of(const Binding *v, const Expr *x) {
    OvHasMove f = { v, false };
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
    if (!ov_cond_reinit_of(&c, w->v, items[i]) || w->n_reinit_cond == 4) return 0;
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
    bool dup = false;
    for (uint32_t r = 0; r < w->n_reinit_cond && !dup; r++) dup = w->reinit_cond[r] == items[i];
    if (!dup) w->reinit_cond[w->n_reinit_cond++] = items[i];
    return (int)(i + 1);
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
        /* A captured closure is not lent: the lambda's env owns it (its drop
         * glue drops the capture), so a capture of the handle's closure --
         * a match binder of a sum of closures -- moves it, and the scope's
         * own drop would free it a second time. */
        if (cb->type.kind == TY_FN) return false;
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
    if (!lam || !lb ||
        !(lam->kind == EX_CLOSURE || (lam->kind == EX_CALL && lb->type.kind == TY_FN)))
        return false;
    /* A named let's loop is a `letrec` lambda: `(let loop [i 0] .. (loop
     * (+ i 1)) ..)` over the handle.  Its own body calls it too, so that is
     * a use the sibling walk skips (closure_let_binding_escapes skips the
     * binding's own init): calls only, there as everywhere. */
    if (let->kind == EX_LETREC) {
        if (lam->kind != EX_CLOSURE || !lam->as.closure_.closure ||
            !lam->as.closure_.closure->fn ||
            closure_binding_escapes(lam->as.closure_.closure->fn->body, lb))
            return false;
    } else if (let->kind != EX_LET) {
        return false;
    }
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

/* owned-param-wrapped-in-sum-other-path-leaks: a call `(wrap v)` of a
 * function that builds its value over its container parameter on one path
 * (owned_wrap_param_mask) and keeps it nowhere else, over the handle itself:
 * the value is a view of the handle -- it holds it, as a constructor field,
 * or nothing of it -- so the handle stays this scope's to free while the
 * view goes no further than the handle does.  The handle's argument index,
 * or -1.  Only where every field that may be the handle is the handle's type
 * (ov_wrap_res_def), so a binder of one is the handle, and the handle is a
 * plain local (no `set!` frees it under the view).  With `walk`, the call's
 * other arguments must keep nothing of the handle. */
static const AdtDef *ov_wrap_res_def(const Type *rt, const Type *at, Type *args, uint8_t *n);
static bool ov_facts_final(const Binding *fb);
static uint32_t ov_do_value_items(const Expr *d);
static int ov_wrap_view_call(OvWalk *w, const Expr *x, bool walk) {
    x = ov_peel(x);
    /* (the value of a `do` after statements, `r (do (fill v 4) (wrap v))`:
     * the statements' values go nowhere) */
    if (x && x->kind == EX_DO) {
        uint32_t n = ov_do_value_items(x);
        if (n == 0) return -1;
        int hj = ov_wrap_view_call(w, x->as.do_.items[n - 1], walk);
        for (uint32_t i = 0; hj >= 0 && walk && i < x->as.do_.n; i++)
            if (i != n - 1 && !ov_ok(w, x->as.do_.items[i], true)) hj = -1;
        return hj;
    }
    if (!x || x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor ||
        !call_dispatch_is_static(x) || x->as.call_.wants_tailcall)
        return -1;
    if (!w->v || w->sv || w->v_ref || w->spath_n || w->mut_set_ok || w->v->is_mut ||
        w->v->is_mut_cell)
        return -1;
    const Binding *fb = x->as.call_.fn_binding;
    if (!fb || !fb->is_global || fb->body_is_inline_c || !fb->owned_wrap_param_mask ||
        !ov_facts_final(fb))
        return -1;
    int hj = -1;
    for (uint32_t i = 0; i < x->as.call_.n_args && i < 32; i++) {
        const Expr *a = x->as.call_.args[i];
        if (!ov_is_v_var(w, a)) continue;
        if (hj >= 0 || !(fb->owned_wrap_param_mask & (1u << i)) || ov_callee_lends(fb, i))
            return -1;
        Type wargs[16];
        uint8_t wn = 0;
        if (!ov_wrap_res_def(&x->type, &a->type, wargs, &wn)) return -1;
        hj = (int)i;
    }
    if (hj < 0 || !walk) return hj;
    for (uint32_t i = 0; i < x->as.call_.n_args; i++)
        if ((int)i != hj && !ov_ok(w, x->as.call_.args[i], false)) return -1;
    return ov_ok(w, x->as.call_.dict_arg, false) ? hj : -1;
}

/* sum-with-container-arm-node-never-freed: is `a` a call rebuilding a node
 * from the handle (owned_csum_pass_mask, through a parameter its callee does
 * not lend), or from another such call -- `(bump d)`, `(bump (bump d))`, the
 * inner one under the argument hoist's `let` -- every other argument one the
 * walk passes?  Each value is a node of the call's own (ov_csum_pass_node),
 * over the handle's containers, that the next call only reads. */
static const Expr *ov_unhoist_arg(const Expr *hoist, const Expr *a);
static bool ov_pass_chain_v(OvWalk *w, const Expr *a, int depth) {
    const Expr *p = ov_peel(a);
    if (!p || depth > 8 || !ov_mentions(w, a)) return false;
    const Expr *hl = p->kind == EX_LET ? p : NULL;
    const Expr *c = hl ? ov_arg_hoist_call(hl) : p;
    if (!c || c->kind != EX_CALL || !ov_csum_pass_node(c)) return false;
    const Binding *nfb = c->as.call_.fn_binding;
    bool found = false;
    for (uint32_t j = 0; j < c->as.call_.n_args; j++) {
        const Expr *na = c->as.call_.args[j];
        if (hl) na = ov_unhoist_arg(hl, na);
        if (!found && j < 32 && ov_csum_def(&na->type) &&
            (nfb->owned_csum_pass_mask & (1u << j)) && !ov_callee_lends_arg(nfb, j, &na->type) &&
            (ov_is_v_var(w, ov_peel(na)) ||
             (ov_peel(na) && ov_peel(na)->kind != EX_VAR && ov_pass_chain_v(w, na, depth + 1)))) {
            found = true;
            continue;
        }
        if (!ov_ok(w, na, false)) return false;
    }
    return found;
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
        /* (and so is the handle itself, read before a later argument runs:
         * mut-container-arg-read-after-later-argument-sets-it) */
        for (uint32_t i = 0; !eb && w->v && i + 1 < x->as.call_.n_args; i++)
            eb = ov_is_v_var(w, x->as.call_.args[i]);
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
                if (sb && ov_is_v(w, sb) &&
                    (ov_csum_type_cstruct(&sb->type) || ov_optc_cstruct(&sb->type)))
                    return !(ov_is_container(&x->type) || ov_csum_type_closure(&x->type) ||
                             ov_optc_inner(&x->type, NULL)) ||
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
            if (ov_is_sv_recv(w, x->as.get_field_.struct_expr))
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
                    (ov_is_v_var(w, init) || ov_returns_call_alias(w, init, true) ||
                     ov_cond_alias_other(w, init, true, 0, !lb->is_mut && !lb->is_mut_cell))) {
                    /* A local bound to the handle is the handle: follow it.
                     * (So is one bound to a call that may hand it back.) */
                    if (w->n_alias == OV_MAX_ALIAS) { w->overflow = true; ok = false; break; }
                    w->alias[w->n_alias++] = lb;
                    continue;
                }
                /* sum-with-container-arm-node-never-freed: a carrier-sum
                 * node built over the handle parameter, `(let [d (Drag v
                 * n)] (weight d))`, that the rest only lends (its scope
                 * frees the node alone, ov_csum_node_only_drop). */
                if (x->kind == EX_LET &&
                    ov_csum_holder(w, init, lb, x->as.let_.bindings + i + 1,
                                   x->as.let_.n - i - 1, x->as.let_.body))
                    continue;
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
            /* (a view of the handle, `(match (wrap v) (Ok es) .. (Err e) ..)`:
             * each binder of the handle's type is the handle for its arm;
             * the others hold nothing of it -- ov_wrap_view_call) */
            if (!glued_scrut && ov_wrap_view_call(w, x->as.match_.scrutinee, false) >= 0) {
                if (ov_wrap_view_call(w, x->as.match_.scrutinee, true) < 0) return false;
                for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                    const MatchPattern *pt = &x->as.match_.arms[i].pattern;
                    if (pt->is_var && pt->var_binding) return false;
                    uint32_t saved = w->n_alias;
                    for (uint32_t j = 0; pt->bindings && j < pt->n_bindings; j++) {
                        const Binding *pb = pt->bindings[j];
                        if (!pb || !type_eq(pb->type, w->v->type)) continue;
                        if (w->n_alias == OV_MAX_ALIAS) { w->overflow = true; return false; }
                        w->alias[w->n_alias++] = pb;
                    }
                    bool ok = ov_ok(w, x->as.match_.arms[i].guard, true) &&
                              ov_ok(w, x->as.match_.arms[i].body, value_free);
                    w->n_alias = saved;
                    if (!ok) return false;
                }
                return true;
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
            /* (...or an alias of it -- a match binder of an optional
             * container's or carrier sum's payload -- on the same terms: a
             * scope that drops the local on this path wraps the value in that
             * drop, `(return (do DROP v))`, and is refused above) */
            if (w->ret_free && w->v && !w->sv && rv && rv->kind == EX_VAR &&
                ov_is_v(w, rv->as.var.binding))
                return true;
            /* (...or its payload, `(return (ok-val r))`, whose freshness the
             * function's own check reads off the return's owned_hands) */
            if (w->ret_free && w->v && !w->sv && rv && rv->kind == EX_CALL &&
                ov_ret_payload_of_v(w, rv))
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
            if (w->node_drop_ok && w->v && x->as.defer_.owned_container_drop &&
                ov_is_node_release_of(x->as.defer_.body, w->v))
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
            /* (a view of the handle whose value goes nowhere) */
            if (value_free && ov_wrap_view_call(w, x, false) >= 0)
                return ov_wrap_view_call(w, x, true) >= 0;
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
                /* P5: an optional container built over the handle --
                 * `(rl (Some v))`, `(rl (some v))` -- handed straight to a
                 * parameter the callee only lends: the option is a
                 * temporary the call lends, and the handle with it. */
                if (fb_static && i < 32 && ov_optc_inner(&a->type, NULL)) {
                    const Expr *oc = ov_peel(a);
                    if (oc && oc->kind == EX_CALL && ov_call_ctor(oc) &&
                        oc->as.call_.n_args == 1 &&
                        ov_is_v_var(w, ov_peel(oc->as.call_.args[0])) &&
                        ov_callee_lends_arg(fb, i, &a->type))
                        continue;
                }
                /* sum-with-container-arm-node-never-freed: a carrier-sum
                 * node built over the handle -- `(weight (Drag v n))` --
                 * handed straight to a parameter the callee only lends: the
                 * node is a temporary the call lends (the argument hoist
                 * releases it alone, ov_csum_node_arg), and the handle with
                 * it. */
                if (fb_static && i < 32 && ov_csum_node_arg(a) && ov_mentions(w, a) &&
                    ov_callee_lends_arg(fb, i, &a->type)) {
                    const Expr *nc = ov_peel(a);
                    bool nok = true, nfound = false;
                    for (uint32_t j = 0; nok && j < nc->as.call_.n_args; j++) {
                        const Expr *na = nc->as.call_.args[j];
                        if (ov_is_v_var(w, ov_peel(na))) {
                            nfound = true;
                            continue;
                        }
                        if (!ov_ok(w, na, false)) nok = false;
                    }
                    if (nok && nfound) continue;
                }
                /* ...and a call rebuilding a node from the handle, a
                 * carrier-sum parameter -- `(weight (bump d))`, `(lop (bump
                 * d) ..)` -- handed straight to a parameter the callee only
                 * lends: the inner callee reads the node and puts its
                 * containers in its value alone (owned_csum_pass_mask), whose
                 * node is a temporary the call lends (released alone after
                 * it, ov_csum_pass_node), and the handle with it. */
                /* (A chain of them too, `(weight (bump (bump d)))`: each
                 * inner value is a node the outer call reads and the hoist
                 * releases alone after it -- ov_pass_chain_v.) */
                if (fb_static && i < 32 && ov_peel(a) &&
                    (ov_peel(a)->kind == EX_CALL || ov_peel(a)->kind == EX_LET) &&
                    ov_callee_lends_arg(fb, i, &a->type) && ov_pass_chain_v(w, a, 0))
                    continue;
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
                    /* P5: a deep sum handed to a part parameter
                     * (owned_dsum_part_param_mask) is lent but for the
                     * sub-node the call may hand back: the call's value may
                     * be a node of the handle, so it is discarded or lent on
                     * here -- `(len (dropn l 1))` -- or the handle is kept. */
                    if (fb_static && i < 32 && ov_dsum_def(&a->type) &&
                        (ov_part_mask(fb) & (1u << i))) {
                        if (!value_free) return false;
                        continue;
                    }
                    /* P5: a deep sum parameter handed to a rebuild slot
                     * (owned_dsum_own_param_mask) of a call whose value is
                     * discarded or lent on -- `(sum (app l (Nil)))`.  The
                     * callee frees the nodes only where every caller hands it
                     * an owner (the own pass), which a lent parameter is not
                     * (elab_owned_param_lent_dsum), and its value, built over
                     * the handle's containers, is fresh only over fresh
                     * arguments, so nothing frees it either: the new nodes
                     * leak, the handle stays the caller's. */
                    if (fb_static && i < 32 && value_free && w->v && w->v->is_param &&
                        !w->v->is_mut && !w->v->is_mut_cell && ov_dsum_def(&a->type) &&
                        (ov_own_mask(fb) & (1u << i)))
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
                bool arg_free = fb_static && a &&
                                (ov_is_container(&a->type) || ov_dsum_def(&a->type)) &&
                                ov_callee_lends_or_returns_arg(fb, i, &a->type) &&
                                (value_free || localowned_scalar_kind(x->type.kind));
                /* (and a deep sum's sub-node handed on to a part parameter
                 * of a call whose own value goes nowhere: a node of the
                 * handle at most, it goes nowhere either) */
                if (!arg_free && fb_static && a && i < 32 && value_free &&
                    ov_dsum_def(&a->type) && (ov_part_mask(fb) & (1u << i)))
                    arg_free = true;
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
        /* (...and one of an `if` whose value is that call or leaves:
         * `ds (if (err? r) (return -1) (ok-val r))`, ov_cond_alias) */
        if (rb && (ov_returns_call_alias(w, later[i], true) ||
                   (!rb->is_mut && !rb->is_mut_cell &&
                    ov_cond_alias_other(w, later[i], true, 0, true)))) {
            if (w->n_alias == OV_MAX_ALIAS) { w->overflow = true; return false; }
            w->alias[w->n_alias++] = rb;
            continue;
        }
        /* (...or of a view of the handle, `r (wrap v)`: ov_wrap_view_call) */
        if (rb && !rb->is_mut && !rb->is_mut_cell && ov_wrap_view_call(w, later[i], false) >= 0) {
            if (ov_wrap_view_call(w, later[i], true) < 0) return false;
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

/* owned-param-wrapped-in-sum-other-path-leaks: the container local `v` of a
 * `let` whose value is a call that builds its value over `v` on one path and
 * keeps it nowhere else (ov_wrap_view_call) -- `(let [v (read)] (validate
 * v))`.  The value holds `v` or nothing of it, so the scope hands `v` on
 * where it holds it and frees it where it does not (ov_wrap_tail_handoff:
 * a guard on the value's words), and the value is fresh where `v` is
 * (ov_let_wrap_tail_fresh).  The rest of the scope must only lend `v`.  The
 * slot of the call -- or of a later local of the `let` bound to it, or of the
 * drop side's rewrite of either, a `let` of an OV_WT_PREFIX local -- or NULL;
 * the call in *callp. */
#define OV_WT_PREFIX "__ov_wt_"
static const Expr *ov_wrap_tail_call(const Expr *t) {
    t = ov_peel(t);
    if (t && t->kind == EX_LET && t->as.let_.n == 1 && t->as.let_.bindings[0].binding &&
        t->as.let_.bindings[0].binding->name &&
        strncmp(t->as.let_.bindings[0].binding->name->name, OV_WT_PREFIX,
                sizeof OV_WT_PREFIX - 1) == 0)
        return ov_peel(t->as.let_.bindings[0].init);
    return t;
}
static Expr **ov_wrap_tail_slot(const Binding *v, const LetBinding *lbs, uint32_t nl,
                                Expr **bodyp, const Expr **callp) {
    if (!v || v->is_mut || v->is_mut_cell || v->is_param || v->is_global || v->is_borrow ||
        !ov_is_container(&v->type) || nl > 64)
        return NULL;
    Expr **slot = bodyp;
    for (int g = 0; g < 16 && *slot && (*slot)->kind == EX_DO; g++) {
        uint32_t n = ov_do_value_items(*slot);
        if (n == 0) return NULL;
        slot = &(*slot)->as.do_.items[n - 1];
    }
    if (!*slot) return NULL;
    const Expr *c = ov_wrap_tail_call(*slot);
    /* (a later local of the `let` bound to the call, `r (wrap v)`: the walk
     * takes it for the handle, ov_scope_walk) */
    if (c && c->kind == EX_VAR) {
        const Binding *rb = c->as.var.binding;
        c = NULL;
        for (uint32_t j = 0; rb && j < nl; j++)
            if (lbs[j].binding == rb) {
                if (!rb->is_mut && !rb->is_mut_cell) c = ov_peel(lbs[j].init);
                break;
            }
        if (!c) return NULL;
    }
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = v;
    if (ov_wrap_view_call(&w, c, false) < 0) return NULL;
    if (ov_peel(c) == ov_peel(ov_wrap_tail_call(*slot)) && ov_wrap_view_call(&w, c, true) < 0)
        return NULL;
    if (w.overflow) return NULL;
    const Expr *later[64];
    for (uint32_t j = 0; j < nl; j++) later[j] = lbs[j].init;
    memset(&w, 0, sizeof w);
    w.v = v;
    w.exempt[w.n_exempt++] = *slot;
    OvTentSet tent;
    tent.n = 0;
    OvTentSet *st = g_ov_tent;
    const LetBinding *sll = g_ov_later_lb;
    uint32_t sln = g_ov_later_n;
    g_ov_tent = &tent;
    g_ov_later_lb = lbs;
    g_ov_later_n = nl;
    bool freed = false;
    bool ok = ov_scope_walk(&w, later, nl, *bodyp, /*body_value_free=*/false, &freed);
    g_ov_tent = st;
    g_ov_later_lb = sll;
    g_ov_later_n = sln;
    if (!ok || freed || tent.n || w.n_sets || w.n_rets || w.n_reinit || w.n_reinit_cond ||
        w.overflow)
        return NULL;
    if (callp) *callp = c;
    return slot;
}

/* ...and the `let` `x` whose value that is, of a local initialised fresh and
 * other wrapped arguments fresh: its value is fresh. */
static bool ov_fresh(const Expr *x, int depth);
static bool ov_let_wrap_tail_fresh(const Expr *x, int depth) {
    if (!x || (x->kind != EX_LET) || x->as.let_.n > 64 || depth > 8) return false;
    for (uint32_t i = 0; i < x->as.let_.n; i++) {
        const Binding *lb = x->as.let_.bindings[i].binding;
        if (!lb || !ov_is_container(&lb->type)) continue;
        Expr *body = x->as.let_.body;
        const Expr *c = NULL;
        Expr **slot = ov_wrap_tail_slot(lb, x->as.let_.bindings + i + 1, x->as.let_.n - i - 1,
                                        &body, &c);
        if (!slot) continue;
        if (!ov_fresh(x->as.let_.bindings[i].init, depth + 1)) return false;
        const Binding *fb = c->as.call_.fn_binding;
        for (uint32_t j = 0; j < c->as.call_.n_args && j < 32; j++) {
            if (!(fb->owned_wrap_param_mask & (1u << j))) continue;
            const Expr *a = ov_peel(c->as.call_.args[j]);
            if (a && a->kind == EX_VAR && a->as.var.binding == lb) continue;
            if (!ov_fresh(c->as.call_.args[j], depth + 1)) return false;
        }
        return true;
    }
    return false;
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
            /* (an optional container local, as a top-level optional
             * container field: `(let [o (Some ..) r (Row 1 o)] ..)`) */
            bool optc = depth == 0 && ov_cstruct_optc_field(def, fi) &&
                        ov_optc_inner(&w->v->type, NULL);
            if (*n >= room || (!optc && !ov_struct_field_container(def, fi, &k))) return false;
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

/* sum-with-container-arm-node-never-freed: is `init` a constructor of the
 * carrier-sum local `lb` that takes the handle -- a container PARAMETER --
 * as a field and keeps nothing of it in the others, and does the rest of the
 * `let` (`rest`, then `body`) only lend `lb`?  Then `lb`'s scope frees the
 * node alone (ov_csum_node_only_drop) or leaks it, never the container, and
 * the parameter is lent: `(defn g [v : (Vec int) n : int] : int (let [d
 * (Drag v n)] (weight d)))`.  (Or a carrier-sum parameter whose container
 * binder the node takes, `(match d (Drag v k) (let [e (Drag v (+ k 1))]
 * (weight e)) ...)`: the walk's alias of it.)  Parameters only: a fresh local moved into
 * such a node is the node's own (ov_csum_fresh_over_locals), which frees
 * it. */
static bool ov_csum_holder(OvWalk *w, const Expr *init, const Binding *lb,
                           const LetBinding *rest, uint32_t n_rest, const Expr *body) {
    const Binding *v = w->v;
    /* (...or a carrier-sum LOCAL's container binder, the same shape: the
     * local's scope frees it, after the node's) */
    bool local_sum = v && !v->is_param && !v->is_global && !v->is_borrow &&
                     (ov_csum_def(&v->type) || ov_dsum_def(&v->type)) &&
                     !ov_is_container(&v->type);
    if (!v || !(v->is_param || local_sum) || v->is_mut || v->is_mut_cell || v->is_global ||
        w->sv ||
        w->v_ref || w->spath_n || w->mut_set_ok ||
        !(ov_is_container(&v->type) || ov_csum_def(&v->type) || local_sum) || !lb ||
        !lb->name || lb->is_mut || lb->is_mut_cell || lb->is_global || lb->is_param ||
        n_rest > 64)
        return false;
    const AdtDef *def = ov_csum_def(&lb->type);
    const Expr *c = ov_peel(init);
    if (!def || !c || c->kind != EX_CALL || c->as.call_.fn_expr) return false;
    /* (or a call rebuilding its value from the handle, a carrier-sum
     * PARAMETER, `(let [e (bump d)] (weight e))`: the callee reads the node
     * and puts its containers in the value alone, and the value's node is
     * its own -- ov_csum_pass_node) */
    bool pass = !c->as.call_.ctor && !local_sum && ov_csum_def(&v->type) && ov_csum_pass_node(c);
    if (!c->as.call_.ctor && !pass) return false;
    bool ctor_of = false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++)
        if (def->ctors[ci] == c->as.call_.ctor) ctor_of = true;
    if (!ctor_of && !pass) return false;
    /* (the node's drop is the node-only one: no closure, no node of its
     * own kind) */
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *cd = def->ctors[ci];
        for (uint32_t fi = 0; fi < cd->n_fields; fi++) {
            Type fty = ov_csum_field_type(&lb->type, cd, fi);
            bool bad = ov_csum_type_closure(&fty) ||
                       (fty.kind == TY_ADT && fty.as.adt_.def == def);
            free_struct_app_type(fty);
            if (bad) return false;
        }
    }
    bool held = false;
    for (uint32_t ai = 0; ai < c->as.call_.n_args; ai++) {
        const Expr *a = ov_peel(c->as.call_.args[ai]);
        const Binding *cfb = c->as.call_.fn_binding;
        if (a && a->kind == EX_VAR && ov_is_v_var(w, a) && !local_sum &&
            (pass ? ai < 32 && (cfb->owned_csum_pass_mask & (1u << ai)) &&
                        !ov_callee_lends_arg(cfb, ai, &c->as.call_.args[ai]->type)
                  : ov_is_container(&a->type))) {
            if (held && pass) return false;
            held = true;
            continue;
        }
        if (ov_mentions(w, c->as.call_.args[ai])) return false;
    }
    if (!held) return false;
    if (ov_scope_has_tail_use_later(lb, rest, n_rest, body)) return false;
    const Expr *later[64];
    for (uint32_t j = 0; j < n_rest; j++) later[j] = rest[j].init;
    OvWalk w2;
    memset(&w2, 0, sizeof w2);
    w2.v = lb;
    w2.node_drop_ok = true;
    const LetBinding *slb = g_ov_later_lb;
    uint32_t sln = g_ov_later_n;
    OvTentSet *st = g_ov_tent;
    g_ov_later_lb = rest;
    g_ov_later_n = n_rest;
    OvTentSet tent;
    tent.n = 0;
    g_ov_tent = &tent;
    bool freed = false;
    /* (the node's own scope walk, as ov_csum_node_only_drop runs it: not
     * the parameter inference's readings of its handle) */
    bool spa = g_ov_part_alias, sya = g_ov_payload_alias, srp = g_ov_rpay_walk;
    g_ov_part_alias = g_ov_payload_alias = g_ov_rpay_walk = false;
    bool ok = ov_scope_walk(&w2, later, n_rest, body, /*body_value_free=*/false, &freed);
    g_ov_part_alias = spa;
    g_ov_payload_alias = sya;
    g_ov_rpay_walk = srp;
    g_ov_tent = st;
    g_ov_later_lb = slb;
    g_ov_later_n = sln;
    if (!ok || freed || tent.n || w2.n_sets || w2.n_rets || w2.n_reinit ||
        w2.n_reinit_cond || w2.overflow)
        return false;
    return true;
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
    w.move_ret = w.ret_hand;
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
static bool ov_r1_defer(const Expr *c, uint8_t kind);
static bool ov_fn_infers(const Binding *fb);
static bool ov_facts_final(const Binding *fb);

typedef struct OvR1Pending {
    struct OvR1Pending *next;
    const Expr         *call;    /* a copy */
    const Expr         *orig;
    const Expr         *arg;     /* the argument reported at, once filled */
    const Symbol       *in_fn;
    const char         *an, *cn, *why;
    Span                at;
    uint32_t            argi;
    uint8_t             kind;    /* 0 a deep sum, 1 a struct, 2 a container,
                                  * 3 a local bound to it (owned_returns_global) */
    bool                filled;
} OvR1Pending;

static bool  g_ov_r1_tent;
static Elab *g_ov_r1_elab;
static bool  g_ov_r1_resolving;   /* the deferred questions: facts as they stand */
static bool  g_ov_any_rb_owner;   /* some call is owned_rb_owner */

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

static const Binding *ov_ralias_local(const Expr *init);
static bool g_ov_ralias_payload;
static bool ov_payload_hand_leaf(const Expr *c, const Binding *v);
/* owned-unwrap-or-fresh-default-leaks: binding `i` of the `let` `x` is an
 * `if`/`match` whose leaves are fresh or earlier locals of `x` it hands on --
 * `(let [d (dflt) v (match o (Some w) w (None) d)] (vec-push! v 7) v)` --
 * and none of those locals is named past it: as the value of a `let` of
 * the bindings ahead of it (ov_let_leaves_yield_fresh), which the scope
 * drops settle alike (ov_cond_later_init). */
static bool ov_let_cond_init_fresh(const Expr *x, uint32_t i, int depth) {
    const Expr *init = ov_peel(x->as.let_.bindings[i].init);
    if (!init || (init->kind != EX_IF && init->kind != EX_MATCH) || i == 0 || depth > 8)
        return false;
    for (uint32_t j = 0; j < i; j++) {
        const Binding *bj = x->as.let_.bindings[j].binding;
        if (!bj) return false;
        for (uint32_t q = i + 1; q < x->as.let_.n; q++)
            if (ov_names_b(bj, x->as.let_.bindings[q].init, false)) return false;
        if (ov_names_b(bj, x->as.let_.body, false)) return false;
    }
    Expr syn = *x;
    syn.as.let_.n = i;
    syn.as.let_.body = (Expr *)x->as.let_.bindings[i].init;
    return ov_let_leaves_yield_fresh(&syn, syn.as.let_.body, depth + 1);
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
    /* owned-unwrap-of-local-value-leaks: the payload of an optional
     * container local of this `let`, `(let [o (find k)] (unwrap o))`.  On
     * the niche the payload is `o`'s own word, so the value is `o` handed on
     * whole, as a value naming it would be: the walk below takes the read
     * for that value, and `o`'s own scope does not drop what it hands on. */
    bool payload = false;
    if (tail && tail->kind == EX_CALL && !skip_last) {
        const Expr *pv = ov_payload_take_var(tail);
        const Binding *pb = pv ? pv->as.var.binding : NULL;
        for (uint32_t i = 0; pb && i < x->as.let_.n; i++) {
            if (x->as.let_.bindings[i].binding != pb) continue;
            if (ov_payload_hand_leaf(tail, pb)) {
                tail = pv;
                payload = true;
            }
            break;
        }
    }
    /* ...and the call itself as the value, `(let [m0 (make)] (build n m0))`,
     * `(let [o (maybe n)] (unwrap-or-dflt o))`: the value is that local's
     * container (its payload) or a fresh one, as for a local bound to it. */
    /* (On the compiled path the drop side may have bound the call to a
     * local its guard compares, `(let [__ov_wt_N C] ..)`, once the same walk
     * passed: ov_value_ralias_drop.) */
    const Expr *rtc = tail ? ov_wrap_tail_call(tail) : NULL;
    if (rtc && rtc->kind == EX_CALL && !payload && !skip_last) {
        const bool rewritten = rtc != tail;
        g_ov_ralias_payload = true;
        const Binding *ra = ov_ralias_local(rtc);
        g_ov_ralias_payload = false;
        for (uint32_t i = 0; ra && i < x->as.let_.n; i++) {
            if (x->as.let_.bindings[i].binding != ra) continue;
            i = ov_let_rename_root(x, i);
            const Binding *lb = x->as.let_.bindings[i].binding;
            const Expr *init = x->as.let_.bindings[i].init;
            bool pay = ov_optc_inner(&lb->type, NULL) && !type_eq(lb->type, rtc->type);
            if (pay ? !ov_optc_fresh(init, depth + 1) : !ov_fresh(init, depth + 1))
                return false;
            if (rewritten) return true;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t j = i + 1; j < x->as.let_.n; j++) {
                if (nl == 64) return false;
                later[nl++] = x->as.let_.bindings[j].init;
            }
            bool freed = false;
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
    }
    if (tail && tail->kind == EX_VAR) {
        for (uint32_t i = 0; i < x->as.let_.n; i++) {
            const Binding *lb = x->as.let_.bindings[i].binding;
            if (lb != tail->as.var.binding) continue;
            /* A rename of an earlier container local of the same `let`,
             * `(let [xs (vec-of 1) ys xs] ys)`, is that local: the walk over
             * it follows the new name (ov_scope_walk's later bindings). */
            i = ov_let_rename_root(x, i);
            lb = x->as.let_.bindings[i].binding;
            /* owned-result-of-local-argument-leaks: so is a local bound to a
             * call that hands back an earlier local of this `let` or a fresh
             * container, `(let [m0 (make) r (build n m0)] r)` -- the value
             * is that local's container or one nobody else holds, and the
             * walk over that local follows it (ov_returns_call_alias). */
            /* (...or an optional container local whose payload it may be,
             * `(let [o (maybe n) r (unwrap-or-dflt o)] r)`: fresh as one) */
            bool ra_pay = false;
            {
                g_ov_ralias_payload = true;
                const Binding *ra = ov_ralias_local(x->as.let_.bindings[i].init);
                g_ov_ralias_payload = false;
                for (uint32_t i0 = 0; ra && i0 < i; i0++)
                    if (x->as.let_.bindings[i0].binding == ra) {
                        i = ov_let_rename_root(x, i0);
                        lb = x->as.let_.bindings[i].binding;
                        ra_pay = !payload && ov_optc_inner(&lb->type, NULL);
                        break;
                    }
            }
            /* (the optional container or carrier sum local of a payload
             * value: fresh as one, `(maybe n)`, `(parse n)`) */
            if (ra_pay ? !ov_optc_fresh(x->as.let_.bindings[i].init, depth + 1)
                : payload ? (ov_optc_inner(&lb->type, NULL)
                               ? !ov_optc_fresh(x->as.let_.bindings[i].init, depth + 1)
                               : !ov_csum_fresh(x->as.let_.bindings[i].init, depth + 1))
                        : (!ov_fresh(x->as.let_.bindings[i].init, depth + 1) &&
                           !ov_let_cond_init_fresh(x, i, depth)))
                return false;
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
        (tail->kind == EX_GET_FIELD || gtail)) {
        /* ...unless there is nothing for it to free: the struct it binds is
         * fresh and the read takes the one field that owns anything --
         * `(let [__ctlhoist_N (.inn (keep-o o))] (.ys __ctlhoist_N))`, the
         * two-deep read `(.ys (.inn (keep-o o)))` as a function's value in
         * a unit with an effect, over an `Inn [ys : (Vec int) k : int]`. */
        const Binding *hb = x->as.let_.n == 1 ? x->as.let_.bindings[0].binding : NULL;
        const Expr *hse = tail->kind == EX_GET_FIELD
            ? ov_peel(tail->as.get_field_.struct_expr) : NULL;
        const AdtDef *hdef = hb ? ov_byval_struct(&hb->type) : NULL;
        if (!hdef || !hse || hse->kind != EX_VAR || hse->as.var.binding != hb ||
            hb->is_mut || hb->is_mut_cell || !ov_is_container(&tail->type) ||
            hdef->n_ctors != 1 || !hdef->ctors || !hdef->ctors[0])
            return false;
        const CtorDef *hc = hdef->ctors[0];
        for (uint32_t fi = 0; fi < hc->n_fields; fi++)
            if (fi != tail->as.get_field_.field_idx &&
                !(hc->fields[fi].full_type
                      ? ov_owns_nothing(*hc->fields[fi].full_type, 0)
                      : ov_scalar_kind(hc->fields[fi].kind)))
                return false;
        return ov_struct_whole_fresh(x->as.let_.bindings[0].init, hdef, depth + 1);
    }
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
/* (P5: ...and an optional container parameter among them is fresh to
 * ov_optc_fresh, while ov_struct_param_mask decides) */
static bool g_ov_fresh_optc;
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
    /* (...or its payload, `(return (Some (ok-val r)))`: ov_ret_payload_of_v) */
    if (g_ov_fresh_ret && x->kind == EX_CALL && g_ov_fresh_ret->as.return_.n_owned_hands) {
        const Expr *pv = ov_payload_take_var(x);
        for (uint32_t i = 0; pv && i < g_ov_fresh_ret->as.return_.n_owned_hands; i++)
            if (g_ov_fresh_ret->as.return_.owned_hands[i] == pv->as.var.binding) return true;
    }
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
                /* owned-ok-val-of-result-leaks: `(unwrap (maybe 7))`, `(ok-val
                 * (parse n))` -- the payload of a fresh optional container or
                 * carrier sum, which the callee keeps nowhere (a zero value
                 * where there is none, which a drop skips). */
                if (fb->owned_returns_payload_mask && ov_is_container(&x->type) &&
                    !x->as.call_.wants_tailcall && !(g_ov_cur_fn && fb->name == g_ov_cur_fn)) {
                    bool all = true;
                    for (uint32_t i = 0; all && i < 32; i++) {
                        if (!(fb->owned_returns_payload_mask & (1u << i))) continue;
                        if (i >= x->as.call_.n_args) {
                            all = false;
                            break;
                        }
                        const Expr *a = x->as.call_.args[i];
                        all = ov_optc_inner(&a->type, NULL)
                                  ? ov_optc_fresh(a, depth + 1)
                                  : ov_csum_local_type(&a->type) && ov_csum_fresh(a, depth + 1);
                    }
                    if (all) return true;
                }
            }
            return fb->owned_vec_returns_fresh || ov_r1_defer(x, 2);
        }
        case EX_DO: {
            uint32_t n = ov_do_value_items(x);
            return n > 0 && ov_fresh(x->as.do_.items[n - 1], depth + 1);
        }
        case EX_LET:
            return ov_let_yields_fresh(x, depth);
        case EX_LETREC:
            /* named-let-loop-owned-container-leaks: a named let's value is
             * its entry call's (its binding is the loop's lambda). */
            return ov_fresh(x->as.let_.body, depth + 1);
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
                if (!sc->as.var.binding || !ov_fresh_param(sc->as.var.binding))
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

/* owned-ok-val-of-result-leaks: is every value `x` hands back the payload a
 * `match` on parameter `p` binds -- `(match o (Some v) v (None) (default-of
 * A))` -- 1; each a zero value `(default-of A)` or one that leaves, -1; 0
 * otherwise. */
static int ov_payload_leaf(const Expr *x, const Binding *p, int d) {
    x = ov_peel(x);
    if (!x || !p || d > 16) return 0;
    if (x->type.kind == TY_NEVER || x->kind == EX_PANIC || x->kind == EX_PANIC_WITH ||
        x->kind == EX_DEFAULT_OF)
        return -1;
    switch (x->kind) {
        case EX_DO: {
            uint32_t n = ov_do_value_items(x);
            return n ? ov_payload_leaf(x->as.do_.items[n - 1], p, d + 1) : 0;
        }
        case EX_LET:
            return ov_payload_leaf(x->as.let_.body, p, d + 1);
        case EX_IF: {
            if (!x->as.if_.else_or_null) return 0;
            int a = ov_payload_leaf(x->as.if_.then_, p, d + 1);
            int b = ov_payload_leaf(x->as.if_.else_or_null, p, d + 1);
            if (!a || !b) return 0;
            return (a > 0 || b > 0) ? 1 : -1;
        }
        case EX_MATCH: {
            const Expr *sc = ov_peel(x->as.match_.scrutinee);
            if (!sc || sc->kind != EX_VAR || sc->as.var.binding != p) return 0;
            int res = -1;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const MatchArm *arm = &x->as.match_.arms[i];
                const Expr *y = ov_peel(arm->body);
                if (!y) return 0;
                if (y->kind == EX_VAR) {
                    bool bound = false;
                    for (uint32_t j = 0; !arm->pattern.is_var && j < arm->pattern.n_bindings; j++)
                        if (arm->pattern.bindings[j] == y->as.var.binding) bound = true;
                    if (!bound) return 0;
                    res = 1;
                    continue;
                }
                int a = ov_payload_leaf(y, p, d + 1);
                if (!a) return 0;
                if (a > 0) res = 1;
            }
            return res;
        }
        default:
            return 0;
    }
}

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
            * is lent to it the same way; and one holding optional
            * containers) */
           ov_nested_cstruct(&p->type) || ov_optc_cstruct(&p->type);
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
    if (!p || !ov_ref_kind(p->type.kind) || !p->type.as.ref_borrow.target_full)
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
    /* (P5) the container fields of struct locals of tail `let`s the value
     * takes (ov_rb_local_field), each once */
    const Binding *fld_b[16];
    uint32_t       fld_i[16];
    uint32_t       n_fld;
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

/* P5: a container field of a struct local of a tail `let`, read where the
 * value takes it -- the functional update `(let [a (mk)] (Acc (.xs a) (+ (.n
 * a) 1)))`.  The local's struct is fresh (its constructor's argument there,
 * or a value that owns it all), the field is taken once, and the rest of its
 * `let` lends it (the field walk, `at` exempt): the value owns the container,
 * and `a`'s scope frees the others.  `at` is the node the walk meets -- the
 * argument, or the interpreter's argument binding's init. */
/* The constructor arguments in tail position of `x` that read field `fi`
 * of `lb` -- each arm's own take of it (ov_rb_tail checks each on its
 * path), which a walk for one of them must not count as a use. */
static void ov_rb_tail_takes(const Expr *x, const Binding *lb, uint32_t fi, const Expr **out,
                             uint32_t *n, uint32_t cap, int depth) {
    x = ov_peel(x);
    if (!x || depth > 32) return;
    switch (x->kind) {
        case EX_LET:
            ov_rb_tail_takes(x->as.let_.body, lb, fi, out, n, cap, depth + 1);
            return;
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            if (nv) ov_rb_tail_takes(x->as.do_.items[nv - 1], lb, fi, out, n, cap, depth + 1);
            return;
        }
        case EX_IF:
            ov_rb_tail_takes(x->as.if_.then_, lb, fi, out, n, cap, depth + 1);
            ov_rb_tail_takes(x->as.if_.else_or_null, lb, fi, out, n, cap, depth + 1);
            return;
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                ov_rb_tail_takes(x->as.match_.arms[i].body, lb, fi, out, n, cap, depth + 1);
            return;
        case EX_CALL:
            if (!x->as.call_.ctor || x->as.call_.fn_expr) return;
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = ov_peel_fn_arg(x->as.call_.args[i]);
                const Expr *se = (a && a->kind == EX_GET_FIELD) ? ov_peel(a->as.get_field_.struct_expr)
                                                                : NULL;
                if (se && se->kind == EX_VAR && se->as.var.binding == lb &&
                    a->as.get_field_.field_idx == fi && *n < cap) {
                    out[(*n)++] = x->as.call_.args[i];
                    if (a != x->as.call_.args[i] && *n < cap) out[(*n)++] = a;
                }
            }
            return;
        default:
            return;
    }
}

static bool ov_rb_local_field(OvRb *r, const Expr *fx, const Expr *at) {
    const Expr *pa = ov_peel_fn_arg(fx);
    if (!pa || pa->kind != EX_GET_FIELD) return false;
    const Expr *se = ov_peel(pa->as.get_field_.struct_expr);
    if (!se || se->kind != EX_VAR || !se->as.var.binding) return false;
    const Binding *lb = se->as.var.binding;
    uint32_t fi = pa->as.get_field_.field_idx;
    if (lb->is_param || lb->is_global || lb->is_mut || lb->is_mut_cell || lb->is_borrow)
        return false;
    const AdtDef *def = ov_byval_struct(&lb->type);
    OvKind k;
    if (!def || def->n_ctors != 1 || !ov_struct_field_container(def, fi, &k) ||
        ov_struct_field_optc(def, fi) || ov_struct_closure_field(def, fi))
        return false;
    for (uint32_t q = 0; q < r->n_fld; q++)
        if (r->fld_b[q] == lb && r->fld_i[q] == fi) return false;
    if (r->n_fld == 16) return false;
    for (uint32_t li = r->n_lets; li-- > 0;) {
        const Expr *lt = r->lets[li];
        for (uint32_t j = 0; j < lt->as.let_.n; j++) {
            if (lt->as.let_.bindings[j].binding != lb) continue;
            const Expr *init = lt->as.let_.bindings[j].init;
            const Expr *hoist;
            const Expr *c = ov_unhoist_ctor(init, &hoist);
            bool fresh;
            if (c && c->kind == EX_CALL && !c->as.call_.fn_expr && c->as.call_.ctor) {
                fresh = c->as.call_.ctor == def->ctors[0] && fi < c->as.call_.n_args &&
                        c->as.call_.n_args == def->ctors[0]->n_fields &&
                        ov_fresh(ov_unhoist_arg(hoist, c->as.call_.args[fi]), 0);
            } else {
                fresh = ov_struct_whole_fresh(init, def, 0);
            }
            if (!fresh) return false;
            const Expr *later[64];
            uint32_t nl = 0;
            for (uint32_t q = j + 1; q < lt->as.let_.n; q++) {
                if (nl == 64) return false;
                later[nl++] = lt->as.let_.bindings[q].init;
            }
            OvWalk w;
            memset(&w, 0, sizeof w);
            w.sv = lb;
            w.sv_own_drops = true;
            w.sfield = fi;
            w.exempt[w.n_exempt++] = at;
            if (at != fx && w.n_exempt < OV_MAX_ALIAS) w.exempt[w.n_exempt++] = fx;
            {
                /* (the other arms' takes of the same field) */
                const Expr *tk[16];
                uint32_t ntk = 0;
                ov_rb_tail_takes(lt->as.let_.body, lb, fi, tk, &ntk, 16, 0);
                for (uint32_t q = 0; q < ntk && w.n_exempt < OV_MAX_ALIAS; q++)
                    if (tk[q] != at && tk[q] != fx) w.exempt[w.n_exempt++] = tk[q];
            }
            bool freed = false;
            if (!ov_scope_walk(&w, later, nl, lt->as.let_.body, false, &freed) || freed ||
                w.n_sets)
                return false;
            r->fld_b[r->n_fld] = lb;
            r->fld_i[r->n_fld] = fi;
            r->n_fld++;
            return true;
        }
    }
    return false;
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
    if (kind == 0 && pa && pa->kind == EX_GET_FIELD) return ov_rb_local_field(r, a, a);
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
            /* (the interpreter's argument binding of a struct local's field;
             * the binding itself is the constructor's alone, below) */
            const Expr *pinit = ov_peel_fn_arg(init);
            if (kind == 0 && pinit && pinit->kind == EX_GET_FIELD &&
                !ov_rb_local_field(r, init, init))
                return false;
            if ((kind != 0 || !pinit || pinit->kind != EX_GET_FIELD) && !ov_rb_fresh(init, kind))
                return false;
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

/* `(let [__shv_N v] (do (rc/clone (. __shv_N h)) ... __shv_N))`
 * (elab_clone_rc_fields): a shared view `v` that takes a count of each of its
 * rc handles.  Returns `v`, or NULL when `x` is not that. */
static const Expr *ov_shv_source(const Expr *x) {
    x = ov_peel(x);
    if (!x || x->kind != EX_LET || x->as.let_.n != 1) return NULL;
    const Binding *tb = x->as.let_.bindings[0].binding;
    if (!tb || !tb->name || strncmp(tb->name->name, "__shv_", 6) != 0) return NULL;
    const Expr *v = ov_peel(x->as.let_.body);
    if (v && v->kind == EX_DO && ov_do_value_items(v) > 0)
        v = ov_peel(v->as.do_.items[ov_do_value_items(v) - 1]);
    if (!v || v->kind != EX_VAR || v->as.var.binding != tb) return NULL;
    return x->as.let_.bindings[0].init;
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
            {
                const Expr *src = ov_shv_source(x);
                if (src) return ov_rb_tail(r, src, depth + 1);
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
            /* (each arm takes the fields of a local once: its own path) */
            uint32_t nf = r->n_fld;
            for (int a = 0; a < 2; a++) {
                const Expr *y = arms[a];
                r->n_fld = nf;
                if (y->kind == EX_PANIC || y->kind == EX_PANIC_WITH) continue;
                if (!ov_rb_tail(r, y, depth + 1)) return false;
            }
            r->n_fld = nf;
            return true;
        }
        case EX_MATCH: {
            uint32_t nf = r->n_fld;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const Expr *y = x->as.match_.arms[i].body;
                r->n_fld = nf;
                if (y && (y->kind == EX_PANIC || y->kind == EX_PANIC_WITH)) continue;
                if (!ov_rb_tail(r, y, depth + 1)) return false;
            }
            r->n_fld = nf;
            return x->as.match_.n_arms > 0;
        }
        case EX_DEREF:
        case EX_VAR: {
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
/* ...or the container binder of a `match` on such a local of an optional
 * container or carrier sum of containers -- the arm's only part that owns
 * anything -- `(match o (Some v) (do (when d (return v)) ..) ..)`: the local's
 * scope hands it on at the `return` (g_ov_ret_free) and drops it on the other
 * paths, so the value is the caller's. */
static const Expr *ov_sum_binder_scrutinee(const Expr *root, const Expr *y);
static bool ov_drop_captures(const Expr *d, const Binding *b);
typedef struct { const Binding *u; OvWalk *w; bool bad; } OvGlueOf;
static bool ov_glue_of_visit(const Expr *c, void *ud) {
    OvGlueOf *g = (OvGlueOf *)ud;
    if (c->kind == EX_FN || c->kind == EX_FN_DEF || c->kind == EX_CLOSURE) return false;
    if (c->kind == EX_DEFER && c->as.defer_.is_drop_glue && ov_drop_captures(c, g->u)) {
        if (g->w->n_exempt == OV_MAX_ALIAS) { g->bad = true; return true; }
        g->w->exempt[g->w->n_exempt++] = c;
        return false;
    }
    return cps_visit_children(c, ov_glue_of_visit, ud);
}
static bool ov_binder_returned_fresh(const Expr *root, const Expr *ret) {
    const Expr *sc = ov_sum_binder_scrutinee(root, ret->as.return_.value);
    if (!sc || sc->kind != EX_VAR || !sc->as.var.binding) return false;
    const Binding *u = sc->as.var.binding;
    if (u->is_param || u->is_global || u->is_mut || u->is_mut_cell || u->is_borrow)
        return false;
    bool optc = ov_optc_inner(&u->type, NULL);
    if (!optc && !ov_csum_local_type(&u->type)) return false;
    OvFindLet f = { u, NULL, 0 };
    (void)ov_find_let_visit(root, &f);
    if (!f.let || elab_let_is_ctl_hoist(f.let)) return false;
    const Expr *x = f.let;
    const Expr *init = x->as.let_.bindings[f.i].init;
    if (optc ? !ov_optc_fresh(init, 0) : !ov_csum_fresh(init, 0)) return false;
    const Expr *later[64];
    uint32_t nl = 0;
    for (uint32_t j = f.i + 1; j < x->as.let_.n; j++) {
        if (nl == 64) return false;
        later[nl++] = x->as.let_.bindings[j].init;
    }
    /* (the local's own drops -- at scope exit, and on the paths that do not
     * hand it on -- are no frees of the value: exempt) */
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = u;
    w.ret_free = true;
    OvGlueOf g = { u, &w, false };
    for (uint32_t j = 0; j < nl && !g.bad; j++) (void)ov_glue_of_visit(later[j], &g);
    if (!g.bad) (void)ov_glue_of_visit(x->as.let_.body, &g);
    if (g.bad) return false;
    bool freed = false;
    bool ok = ov_scope_walk(&w, later, nl, x->as.let_.body, false, &freed);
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
            !ov_field_returned_fresh(u->root, c) &&
            !ov_binder_returned_fresh(u->root, c)) {
            u->ok = false;
            return true;
        }
    }
    return cps_visit_children(c, ov_vret_visit, ud);
}

/* P5: is every `return` in `body` (outside the lambdas it writes) an
 * optional container (`optc`) or carrier sum nothing else holds -- fresh,
 * or a constructor over the locals it takes over (ov_ret_hands)? */
typedef struct { bool optc; bool ok; const Expr *root; } OvRetSum;
static bool ov_optc_fresh(const Expr *x, int d);
static bool ov_csum_fresh(const Expr *x, int d);
static bool ov_sum_field_returned_fresh(const Expr *root, const Expr *ret, bool optc);
static bool ov_ret_sum_visit(const Expr *c, void *ud) {
    OvRetSum *u = (OvRetSum *)ud;
    if (c->kind == EX_FN || c->kind == EX_FN_DEF || c->kind == EX_CLOSURE) return false;
    if (c->kind == EX_RETURN) {
        g_ov_fresh_ret = c;
        bool f = u->optc ? ov_optc_fresh(c->as.return_.value, 0)
                         : ov_csum_fresh(c->as.return_.value, 0);
        g_ov_fresh_ret = NULL;
        /* (the sum field of a struct local built fresh, `(return (.r h))`) */
        if (!f) f = ov_sum_field_returned_fresh(u->root, c, u->optc);
        /* (`(return o)` of a handed `^mut` optional-container local: its
         * scope noted the hand-off on this return -- ov_mut_optc_local) */
        if (!f && u->optc) {
        }
        /* (...and `(return r)` of an optional container or carrier sum local
         * its scope built fresh and drops on every other path: the
         * scope-exit drop skips it there -- ov_ret_hands) */
        if (!f) {
            const Expr *rv = ov_peel(c->as.return_.value);
            const Binding *rb = rv && rv->kind == EX_VAR ? rv->as.var.binding : NULL;
            if (rb && !rb->is_param && !rb->is_global && !rb->is_borrow && !rb->is_mut &&
                (u->optc ? ov_optc_inner(&rb->type, NULL) : ov_csum_local_type(&rb->type)))
                for (uint32_t i = 0; i < c->as.return_.n_owned_hands; i++)
                    if (c->as.return_.owned_hands[i] == rb) f = true;
        }
        if (!f) {
            u->ok = false;
            return true;
        }
    }
    return cps_visit_children(c, ov_ret_sum_visit, ud);
}
static bool ov_rets_sum_fresh(const Expr *body, bool optc) {
    OvRetSum u = { optc, true, body };
    (void)ov_ret_sum_visit(body, &u);
    return u.ok;
}

static bool ov_struct_deep_fresh(const Expr *x, const AdtDef *def, int depth);
static bool ov_def_has_nested_container(const AdtDef *def);

/* P5: `(when d (return b))` of a struct local `b` -- of the value's struct
 * `def`, with no nested part or closure, bound to one built fresh whole --
 * whose owned fields nothing but those `return`s (and the `let`'s value, if
 * that is `b`) keeps: every other path drops them where it ends
 * (ov_sv_cond_handoff) or leaks them, never on the way to a `return` of `b`,
 * so the value such a `return` hands out is the caller's, whole. */
typedef struct {
    const Binding *u;
    const Expr    *hand[OV_MAX_ALIAS];
    uint32_t       n;
    bool           bad;
} OvURets;
static bool ov_urets_visit(const Expr *c, void *ud) {
    OvURets *r = (OvURets *)ud;
    if (r->bad) return true;
    if (c->kind == EX_FN || c->kind == EX_FN_DEF || c->kind == EX_CLOSURE) return false;
    if (c->kind == EX_RETURN && c->as.return_.value) {
        bool own = false;
        const Expr *in = ov_ret_drop_inner(ov_peel(c->as.return_.value), NULL, &own);
        if (in && in->kind == EX_VAR && in->as.var.binding == r->u) {
            if (r->n == OV_MAX_ALIAS) { r->bad = true; return true; }
            r->hand[r->n++] = in;
            return false;
        }
    }
    return cps_visit_children(c, ov_urets_visit, ud);
}
static bool ov_struct_local_returned_fresh(const Expr *root, const Expr *in, const AdtDef *def) {
    if (!in || in->kind != EX_VAR || !in->as.var.binding || !def) return false;
    const Binding *u = in->as.var.binding;
    if (u->is_param || u->is_global || u->is_mut || u->is_mut_cell ||
        ov_byval_struct(&u->type) != def || ov_def_has_nested_container(def))
        return false;
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++)
        if (ov_struct_closure_field(def, fi)) return false;
    OvFindLet f = { u, NULL, 0 };
    (void)ov_find_let_visit(root, &f);
    if (!f.let) return false;
    const Expr *x = f.let;
    if (!ov_struct_whole_fresh(x->as.let_.bindings[f.i].init, def, 0)) return false;
    const Expr *later[64];
    uint32_t nl = 0;
    for (uint32_t j = f.i + 1; j < x->as.let_.n; j++) {
        if (nl == 64) return false;
        later[nl++] = x->as.let_.bindings[j].init;
    }
    OvURets r;
    memset(&r, 0, sizeof r);
    r.u = u;
    for (uint32_t j = 0; j < nl && !r.bad; j++) (void)ov_urets_visit(later[j], &r);
    if (!r.bad) (void)ov_urets_visit(x->as.let_.body, &r);
    const Expr *tail = ov_let_value(x->as.let_.body);
    if (!r.bad && tail && tail->kind == EX_VAR && tail->as.var.binding == u) {
        if (r.n == OV_MAX_ALIAS) return false;
        r.hand[r.n++] = tail;
    }
    if (r.bad || r.n == 0) return false;
    /* (each owned field only lent elsewhere; its own per-path drops aside) */
    for (uint32_t fi = 0; fi < def->ctors[0]->n_fields; fi++) {
        OvKind k;
        if (!ov_struct_field_container(def, fi, &k) && !ov_cstruct_optc_field(def, fi) &&
            !ov_cstruct_vsum_field(def, fi, NULL))
            continue;
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.sv = u;
        w.sfield = fi;
        w.sv_own_drops = true;
        for (uint32_t q = 0; q < r.n; q++) w.exempt[w.n_exempt++] = r.hand[q];
        bool freed = false;
        if (!ov_scope_walk(&w, later, nl, x->as.let_.body, false, &freed) || freed) return false;
    }
    return true;
}
/* Is the value of every `return` in `body` (outside its lambdas) a struct of
 * `def` the caller owns whole -- built fresh, or such a local? */
typedef struct { const Expr *root; const AdtDef *def; bool ok; } OvSRets;
static bool ov_srets_visit(const Expr *c, void *ud) {
    OvSRets *u = (OvSRets *)ud;
    if (!u->ok) return true;
    if (c->kind == EX_FN || c->kind == EX_FN_DEF || c->kind == EX_CLOSURE) return false;
    if (c->kind == EX_RETURN) {
        bool own = false;
        const Expr *in = c->as.return_.value
                             ? ov_ret_drop_inner(ov_peel(c->as.return_.value), NULL, &own)
                             : NULL;
        if (!in || (!ov_struct_whole_fresh(in, u->def, 0) &&
                    !ov_struct_local_returned_fresh(u->root, in, u->def))) {
            u->ok = false;
            return true;
        }
    }
    return cps_visit_children(c, ov_srets_visit, ud);
}

/* Does `body` call `self` statically (outside the lambdas it writes)? */
static bool ov_calls_self_visit(const Expr *c, void *ud) {
    if (c->kind == EX_FN || c->kind == EX_FN_DEF || c->kind == EX_CLOSURE) return false;
    if (c->kind == EX_CALL && !c->as.call_.fn_expr && !c->as.call_.ctor &&
        c->as.call_.fn_binding == (const Binding *)ud)
        return true;
    return cps_visit_children(c, ov_calls_self_visit, ud);
}
static bool ov_calls_self(const Binding *self, const Expr *body) {
    return self && body && ov_calls_self_visit(body, (void *)self);
}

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
    if (!r.def) return;
    /* (an early `return` hands out a fresh one too: ov_struct_local_returned_fresh) */
    bool rets = ov_has_return_visit(body, NULL);
    if (rets) {
        if (ov_def_has_nested_container(r.def)) return;
        OvSRets sr = { body, r.def, true };
        (void)ov_srets_visit(body, &sr);
        if (!sr.ok) return;
    }
    if (!ov_rb_tail(&r, body, 0)) {
        /* P5: a recursive one -- `(let [a (go (- k 1))] (Acc (.xs a) ...))`
         * -- reads its own call, whose facts are being inferred.  Taken for
         * a fresh one (the greatest fixed point, as the containers' and the
         * deep sums'): if the body then builds a fresh one on every path,
         * every value it returns is, by induction on the calls' depth. */
        if (!ov_calls_self(b, body)) return;
        const AdtDef *def = r.def;
        memset(&r, 0, sizeof r);
        r.def = def;
        b->owned_rebuilds = true;
        b->owned_rebuild_param = 0;
        bool ok = ov_rb_tail(&r, body, 0) && !r.src;
        b->owned_rebuilds = false;
        if (!ok) return;
    }
    uint32_t k = 0;
    if (r.src) {
        for (uint32_t i = 0; i < n_params && i < 32; i++)
            if (params[i] == r.src) k = i + 1;
        if (!k || !ov_ref_param_lent(r.src, body, r.exempt, r.n_exempt)) return;
    }
    if (rets && k) return;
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
typedef struct { const Binding *self; uint64_t m; uint64_t r; } OvSets;

static void ov_sets_callee(OvSets *s, const Binding *fb) {
    if (!fb || fb == s->self) return;
    /* A local function value, or a global that holds a closure. */
    if (!fb->is_global || fb->is_mut ||
        (fb->type.kind == TY_FN && fb->type.as.fn.boxed)) {
        s->m = OV_SETS_ALL;
        s->r = OV_SETS_ALL;
        return;
    }
    const FnDef *fd = fb->source_fn_def;
    if (fb->body_is_inline_c || !fd || !fd->body) return;   /* C, or a builtin */
    if (!fb->owned_sets_known) { s->m = OV_SETS_ALL; s->r = OV_SETS_ALL; return; }
    s->m |= fb->owned_sets_places;
    s->r |= fb->owned_reads_places;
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
            break;
        case EX_CALL:
            if (x->as.call_.fn_expr) { s->m = OV_SETS_ALL; s->r = OV_SETS_ALL; return; }
            if (!x->as.call_.ctor) {
                if (!call_dispatch_is_static(x)) { s->m = OV_SETS_ALL; s->r = OV_SETS_ALL; return; }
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
            s->r = OV_SETS_ALL;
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
    int             depth;
} OvTakes;

static int64_t ov_elem_desc(const Type *t);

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
                    ov_takes_walk(t, x->as.call_.args[i]);
                }
                return;
            }
            if (!call_dispatch_is_static(x)) { t->m = OV_SETS_ALL; return; }
            uint32_t cp = ov_callee_callp(t, fb);
            for (uint32_t i = 0; i < x->as.call_.n_args && t->m != OV_SETS_ALL; i++) {
                const Expr *a = x->as.call_.args[i];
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
    if (!p || !ov_ref_kind(p->type.kind) || !p->type.as.ref_borrow.target_full) return false;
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
    OvSets s = { b, 0, 0 };
    ov_sets_walk(&s, body);
    b->owned_sets_places = s.m;
    b->owned_reads_places = s.m == OV_SETS_ALL ? OV_SETS_ALL : s.r;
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

static void ov_rb_attach(const Binding *p);
static void owned_vec_infer_masks_body(Binding *b, Binding *const *params, uint32_t n_params,
                                       const Expr *body);
static bool ov_dsum_part_param(const Binding *self, uint32_t pi, Binding *p, const Expr *body,
                               const Type *rt);
static bool ov_body_callees_final(const Binding *self, const Expr *body);
/* fb's part parameters (owned_dsum_part_param_mask), as a caller may build
 * on them: only once fb's facts are final.  A caller walks what it lent but
 * for the result, and the callee's own pass then lends the parameter; a bit
 * a later inference cleared would have the callee consume it as well --
 * a double free.  Read 0, the caller reads the argument as moved and the
 * callee lends it: a leak at worst. */
static uint32_t ov_part_mask(const Binding *fb) {
    return fb && ov_facts_final(fb) ? fb->owned_dsum_part_param_mask : 0;
}
/* fb's rebuild parameters (owned_dsum_own_param_mask), as a caller may take
 * its value for fresh: only once fb's facts are final. */
static uint32_t ov_own_mask(const Binding *fb) {
    return fb && ov_facts_final(fb) ? fb->owned_dsum_own_param_mask : 0;
}
static uint32_t ov_rb_infer(const Binding *b, Binding *const *params, uint32_t n_params,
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
                 (fb->owned_part_param_mask & (1u << i)) ||
                 (fb->owned_wrap_param_mask & (1u << i)))) {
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

/* owned_wrap_param_mask for `b`, which returns an optional container
 * (`optc`) or a carrier sum not fresh on its own: the container parameters
 * (not lent) it builds the value over, if the body is fresh with those taken
 * for fresh -- `(Ok v)`, `(if bad (None) (Some v))`. */
static uint32_t ov_wrap_param_mask(Binding *b, Binding *const *params, uint32_t n_params,
                                   const Expr *body, uint32_t lent, bool optc) {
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
    b->owned_wrap_param_mask = cand;
    Binding *const *sp = g_ov_fresh_params;
    uint32_t snp = g_ov_fresh_np, spm = g_ov_fresh_pmask;
    const Binding *sself = g_ov_fresh_self;
    g_ov_fresh_params = params;
    g_ov_fresh_np = n_params;
    g_ov_fresh_pmask = cand;
    g_ov_fresh_self = NULL;
    bool ok;
    if (optc) {
        ok = ov_optc_fresh(body, 0);
    } else {
        bool spb = g_ov_csum_param_box_fresh;
        g_ov_csum_param_box_fresh = true;
        ok = ov_csum_fresh(body, 0);
        g_ov_csum_param_box_fresh = spb;
    }
    g_ov_fresh_params = sp;
    g_ov_fresh_np = snp;
    g_ov_fresh_pmask = spm;
    g_ov_fresh_self = sself;
    b->owned_wrap_param_mask = 0;
    return ok ? cand : 0;
}

/* A call of `fb` (owned_wrap_param_mask) whose arguments there are fresh. */
static bool ov_wrap_args_fresh(const Expr *c, const Binding *fb) {
    if (!fb || !fb->is_global || !fb->owned_wrap_param_mask) return false;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(fb->owned_wrap_param_mask & (1u << i))) continue;
        if (i >= c->as.call_.n_args || !ov_fresh(c->as.call_.args[i], 0)) return false;
    }
    return true;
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
            /* (an optional container parameter, as a top-level optional
             * container field: `(defn mkrow [o] (Row 2 o))`) */
            bool optc = depth == 0 && ov_cstruct_optc_field(def, f) &&
                        ov_optc_inner(&p->type, NULL);
            if (!optc && !ov_struct_field_container(def, f, &k)) return -2;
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
        /* (an optional container local, held as an optional container
         * field: `(mkrow o)`) */
        bool optc = f && f - 1 < OV_SLOT_LEAF && ov_cstruct_optc_field(def, f - 1) &&
                    ov_optc_inner(&v->type, NULL);
        if (!f || (!optc && (f - 1 < OV_SLOT_LEAF ? !ov_struct_field_container(def, f - 1, &k)
                                                  : !ov_slot_path(def, (int)f - 1, path, &pn))))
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
        /* (P5: or an optional container, for an optional container field) */
        if ((!ov_is_container(&p->type) || ov_payload_owner_arg(&p->type)) &&
            !ov_optc_elem(&p->type, NULL))
            continue;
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
    bool soptc = g_ov_fresh_optc;
    g_ov_fresh_optc = true;
    bool ok = ov_struct_whole_fresh(body, def, 0);
    /* (deep: its own calls are deep, the greatest fixed point again) */
    b->owned_struct_deep = true;
    bool deep = ok && ov_def_has_nested_container(def) && ov_struct_deep_fresh(body, def, 0);
    g_ov_fresh_optc = soptc;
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

/* P5/P7: what the value `x` -- a tail of `self`'s body or a `return`'s -- may
 * be, or hold, that its caller does not get to own: a value a global still
 * owns (OV_RG_GLOBAL: the global itself, not a named function, whose every
 * use mints a handle) or one of `self`'s parameters (bit i) -- itself, a
 * field of it, a local or a `match` binder taken from it, a constructor over
 * it, or the value of a call that may hand one of those back
 * (owned_returns_global, owned_returns_param_may; `self`'s own calls add
 * nothing, a least fixed point).  An element read is R2's: it is refused
 * where it may be kept. */
#define OV_RG_GLOBAL (1ull << 63)

typedef struct {
    const Binding  *self;
    Binding *const *params;
    uint32_t        np;
    const Binding  *sb[16];   /* binders of a match on such a value... */
    uint64_t        sm[16];   /* ...and what each may be */
    uint32_t        nsb;
    uint64_t        rets;     /* the `return`s' */
    /* (a lambda's body: what it captures its enclosing scope still holds) */
    const struct Closure *lam;
} OvRg;

static uint64_t ov_rg_value(OvRg *g, const Expr *x, int depth);
static bool ov_rg_ret_visit(const Expr *c, void *ud);

/* The code a call through a function value runs, when this file can see it:
 * a local bound (through renames) to a lambda -- lifted (`*fd`) or capturing
 * (`*fd` and `*c`) -- or to a named function (`*gb`).  False when the value
 * comes from elsewhere: a parameter, a `^mut` local, a field, a container. */
static bool ov_fnvalue_def(const Expr *x, const FnDef **fd, const struct Closure **c,
                           const Binding **gb) {
    *fd = NULL;
    *c = NULL;
    *gb = NULL;
    const Expr *fe = x->as.call_.fn_expr ? ov_peel_fn_arg(ov_peel(x->as.call_.fn_expr)) : NULL;
    const Binding *b = x->as.call_.fn_expr ? NULL : x->as.call_.fn_binding;
    if (fe && fe->kind == EX_CLOSURE && fe->as.closure_.closure) {
        *c = fe->as.closure_.closure;
        *fd = (*c)->fn;
        return *fd && (*fd)->body;
    }
    if (fe && fe->kind == EX_VAR) b = fe->as.var.binding;
    for (int k = 0; b && k < 16; k++) {
        if (b->is_global) {
            if (b->is_lifted_lambda) {
                *fd = b->source_fn_def;
                return *fd && (*fd)->body;
            }
            if (b->type.kind != TY_FN || b->is_mut) return false;
            *gb = b;
            return true;
        }
        return false;
    }
    return false;
}

/* What a call through a function value may hand back (as ov_rg_value): the
 * lambda's body read the same way, its captures held elsewhere and its
 * parameters the call's arguments; a named function's facts; anything else
 * may be a global's -- a function parameter's caller can hand in a getter. */
/* The mask of the function a call through a function value runs, its
 * parameters as bits (the call's arguments, in any order); false when that
 * function is not known.  `self` answers nothing (a least fixed point). */
static bool ov_fnvalue_mask(const Binding *self, const Expr *x, int depth, uint64_t *m) {
    const FnDef *fd;
    const struct Closure *c;
    const Binding *gb;
    if (depth > 32 || !ov_fnvalue_def(x, &fd, &c, &gb)) return false;
    if (gb) {
        if (gb == self) { *m = 0; return true; }
        if (ov_fn_infers(gb) && !ov_facts_final(gb) && !g_ov_r1_resolving) return false;
        *m = (gb->owned_returns_global ? OV_RG_GLOBAL : 0) | gb->owned_returns_param_may;
        return true;
    }
    OvRg lg;
    memset(&lg, 0, sizeof lg);
    lg.self = self;
    lg.params = fd->params;
    lg.np = fd->n_params;
    lg.lam = c;
    *m = ov_rg_value(&lg, fd->body, depth + 1);
    ov_rg_ret_visit(fd->body, &lg);
    *m |= lg.rets;
    return true;
}

static uint64_t ov_rg_fnvalue(OvRg *g, const Expr *x, int depth) {
    if (!ov_owning_elem_type(&x->type)) return 0;
    uint64_t m;
    if (!ov_fnvalue_mask(g->self, x, depth, &m)) return OV_RG_GLOBAL;
    uint64_t out = m & OV_RG_GLOBAL;
    /* (a parameter handed back: any of the arguments, conservatively) */
    if (m & 0xffffffffull)
        for (uint32_t i = 0; i < x->as.call_.n_args; i++)
            out |= ov_rg_value(g, x->as.call_.args[i], depth + 1);
    return out;
}

static uint64_t ov_rg_root(OvRg *g, const Expr *x, int depth) {
    x = ov_peel_fn_arg(ov_peel(x));
    for (int k = 0; x && k < 16 && (x->kind == EX_GET_FIELD || x->kind == EX_DEREF); k++)
        x = ov_peel_fn_arg(ov_peel(x->kind == EX_GET_FIELD ? x->as.get_field_.struct_expr
                                                            : x->as.deref_.expr));
    return ov_rg_value(g, x, depth + 1);
}

static uint64_t ov_rg_value(OvRg *g, const Expr *x, int depth) {
    x = ov_peel_fn_arg(ov_peel(x));
    if (!x || depth > 48) return 0;
    switch (x->kind) {
        case EX_VAR: {
            const Binding *b = x->as.var.binding;
            if (!b) return 0;
            if (b->is_global) return (b->source_fn_def && !b->is_mut) ? 0 : OV_RG_GLOBAL;
            for (uint32_t i = 0; i < g->nsb; i++)
                if (g->sb[i] == b) return g->sm[i];
            for (uint32_t i = 0; g->lam && i < g->lam->n_captures; i++)
                if (g->lam->captures[i] == b) return OV_RG_GLOBAL;
            if (b->is_param) {
                for (uint32_t i = 0; i < g->np && i < 32; i++)
                    if (g->params[i] == b) return 1ull << i;
                return 0;
            }
            return 0;
        }
        case EX_GET_FIELD:
        case EX_DEREF:
            return ov_rg_root(g, x, depth);
        case EX_CALL: {
            if (x->as.call_.fn_expr) return ov_rg_fnvalue(g, x, depth);
            uint64_t m = 0;
            if (x->as.call_.ctor) {
                /* (a part the node owns: a global's string is not freed) */
                for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                    const Expr *a = x->as.call_.args[i];
                    const Expr *pa = ov_peel_fn_arg(ov_peel(a));
                    if (!pa || !(ov_owning_elem_type(&a->type) || ov_owning_elem_type(&pa->type)))
                        continue;
                    m |= ov_rg_value(g, a, depth + 1);
                }
                return m;
            }
            const Binding *fb = x->as.call_.fn_binding;
            if (!fb) return 0;
            /* (a function value's call: a local's, a parameter's, a lifted
             * lambda's) */
            if (!fb->is_global || fb->is_lifted_lambda) return ov_rg_fnvalue(g, x, depth);
            if (!call_dispatch_is_static(x)) return 0;
            uint32_t k = ov_identity_param(fb);
            if (k && k - 1 < x->as.call_.n_args)
                return ov_rg_value(g, x->as.call_.args[k - 1], depth + 1);
            if (fb == g->self) return 0;
            if (fb->owned_returns_global) m |= OV_RG_GLOBAL;
            for (uint32_t i = 0; i < x->as.call_.n_args && i < 32; i++)
                if (fb->owned_returns_param_may & (1u << i))
                    m |= ov_rg_value(g, x->as.call_.args[i], depth + 1);
            return m;
        }
        case EX_IF:
            return ov_rg_value(g, x->as.if_.then_, depth + 1) |
                   (x->as.if_.else_or_null ? ov_rg_value(g, x->as.if_.else_or_null, depth + 1)
                                           : 0);
        case EX_DO: {
            uint32_t n = ov_do_value_items(x);
            return n > 0 ? ov_rg_value(g, x->as.do_.items[n - 1], depth + 1) : 0;
        }
        case EX_LET:
        case EX_LETREC:
            return ov_rg_value(g, x->as.let_.body, depth + 1);
        case EX_MATCH: {
            uint64_t sc = ov_rg_value(g, x->as.match_.scrutinee, depth + 1), m = 0;
            uint32_t saved = g->nsb;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const MatchPattern *pt = &x->as.match_.arms[i].pattern;
                g->nsb = saved;
                if (sc && pt->is_var && pt->var_binding && g->nsb < 16) {
                    g->sb[g->nsb] = pt->var_binding;
                    g->sm[g->nsb++] = sc;
                }
                for (uint32_t j = 0; sc && pt->bindings && j < pt->n_bindings; j++)
                    if (pt->bindings[j] && g->nsb < 16) {
                        g->sb[g->nsb] = pt->bindings[j];
                        g->sm[g->nsb++] = sc;
                    }
                m |= ov_rg_value(g, x->as.match_.arms[i].body, depth + 1);
            }
            g->nsb = saved;
            return m;
        }
        default:
            return 0;
    }
}

static bool ov_rg_ret_visit(const Expr *c, void *ud) {
    OvRg *g = (OvRg *)ud;
    if (c->kind == EX_FN || c->kind == EX_FN_DEF || c->kind == EX_CLOSURE) return false;
    if (c->kind == EX_RETURN && c->as.return_.value)
        g->rets |= ov_rg_value(g, c->as.return_.value, 0);
    return cps_visit_children(c, ov_rg_ret_visit, ud);
}

/* owned_returns_global and owned_returns_param_may of `self`. */
static void ov_infer_returns_shared(Binding *self, Binding *const *params, uint32_t n_params,
                                    const Expr *body) {
    self->owned_returns_global = false;
    self->owned_returns_param_may = 0;
    const Type *rt = (self->type.kind == TY_FN && self->type.as.fn.result_full_type)
                         ? self->type.as.fn.result_full_type : &body->type;
    if (!ov_owning_elem_type(rt) && !ov_owning_elem_type(&body->type)) return;
    OvRg g;
    memset(&g, 0, sizeof g);
    g.self = self;
    g.params = params;
    g.np = n_params;
    uint64_t m = ov_rg_value(&g, body, 0);
    ov_rg_ret_visit(body, &g);
    m |= g.rets;
    self->owned_returns_global = (m & OV_RG_GLOBAL) != 0;
    self->owned_returns_param_may = (uint32_t)(m & 0xffffffffu);
}

void owned_vec_infer_masks(Binding *b, Binding *const *params, uint32_t n_params,
                           const Expr *body) {
    if (!b) return;
    b->owned_returns_global = false;
    b->owned_returns_param_may = 0;
    b->owned_vec_nonretain_mask = 0;
    b->owned_vec_returns_param_mask = 0;
    b->owned_result_views_mask = 0;
    b->owned_payload_nonretain_mask = 0;
    b->owned_vec_returns_fresh = false;
    b->owned_vec_returns_fresh_or_param = false;
    b->owned_returns_payload_mask = 0;
    b->owned_returns_fresh_sum = false;
    b->owned_csum_fields_fresh = 0;
    b->owned_sum_param_mask = 0;
    b->owned_wrap_param_mask = 0;
    b->owned_dsum_part_param_mask = 0;
    b->owned_dsum_own_param_mask = 0;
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
    b->owned_reads_places = 0;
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
    ov_infer_returns_shared(b, params, n_params, body);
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
    /* (a local bound to a part call over a parameter is the parameter) */
    bool saved_pal = g_ov_part_alias;
    g_ov_part_alias = true;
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
    g_ov_part_alias = saved_pal;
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
                bool srw = g_ov_rpay_walk;
                g_ov_rpay_walk = (rpay & (1u << i)) != 0;
                bool ok = ov_scope_ok(params[i], NULL, 0, body, /*body_value_free=*/true, &freed);
                g_ov_rpay_walk = srw;
                g_ov_payload_alias = saved_pa;
                if (!ok || freed) r &= ~(1u << i);
            }
        } while (r != rprev);
        b->owned_vec_returns_param_mask = r;
        /* owned-ok-val-of-result-leaks: `unwrap`, `ok-val`, `err-val` -- a
         * type-variable result that is only ever a kept-nowhere parameter's
         * payload (or a zero value). */
        uint32_t pmask = 0;
        if (frt->kind == TY_TYVAR && (r & rpay) && !ov_has_return_visit(body, NULL))
            for (uint32_t i = 0; i < n_params && i < 32; i++)
                if ((r & rpay & (1u << i)) && ov_payload_leaf(body, params[i], 0) > 0)
                    pmask |= 1u << i;
        b->owned_returns_payload_mask = pmask;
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
        /* Every value it hands back: the body's, and each `return`'s -- a
         * greatest fixed point, as the deep sum's: a builder that recurses,
         * `(let [r (row (- n 1))] (vec-push! r n) r)`, takes its own calls
         * for fresh (one pass from `true` settles it). */
        b->owned_vec_returns_fresh = true;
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
    else if (ov_csum_def(rt) && ov_rets_sum_fresh(body, false)) {
        bool spb = g_ov_csum_param_box_fresh;
        g_ov_csum_param_box_fresh = true;
        b->owned_returns_fresh_sum = ov_csum_fresh(body, 0);
        g_ov_csum_param_box_fresh = spb;
    }
    /* P7: ...or the deep sum: a greatest fixed point, so a builder that
     * recurses -- `(Cons (vec-new) (build (- n 1)))` -- takes its own calls
     * for fresh. */
    else if (ov_dsum_def(rt)) {
        /* (each `return` too: a fresh value, or a local of the function the
         * scope hands to it -- return_.owned_hands, ov_ds_tail) */
        bool rets = ov_has_return_visit(body, NULL);
        b->owned_returns_fresh_sum = true;   /* (the greatest fixed point: its own calls) */
        b->owned_returns_fresh_sum = ov_dsum_body_fresh(body) && (!rets || ov_dsum_rets_fresh(body));
        /* ...or one it builds over containers it was handed.  (None of the
         * inferences below reads a `return`.) */
        if (!b->owned_returns_fresh_sum && !rets)
            b->owned_sum_param_mask =
                ov_sum_param_mask(b, params, n_params, body, b->owned_vec_nonretain_mask);
        /* ...or a sub-node of a deep sum parameter it otherwise lends --
         * only over callees whose facts are final, so no later inference
         * (a forward callee arriving, a cycle's fixed point) clears a bit a
         * caller already built its walk on (ov_part_mask). */
        if (!b->owned_returns_fresh_sum && !b->owned_sum_param_mask && !rets &&
            ov_body_callees_final(b, body))
            for (uint32_t i = 0; i < n_params && i < 32; i++)
                if (!(b->owned_vec_nonretain_mask & (1u << i)) &&
                    ov_dsum_part_param(b, i, params[i], body, rt))
                    b->owned_dsum_part_param_mask |= 1u << i;
        /* ...or one it rebuilds from the deep sums it was handed. */
        if (!b->owned_returns_fresh_sum && !b->owned_sum_param_mask && !rets &&
            !b->owned_dsum_part_param_mask && ov_body_callees_final(b, body))
            b->owned_dsum_own_param_mask = ov_rb_infer(b, params, n_params, body);
        for (uint32_t i = 0; i < n_params && i < 32; i++)
            if (b->owned_dsum_own_param_mask & (1u << i)) ov_rb_attach(params[i]);
        /* ...or, failing all of those, one whose nodes it builds over
         * containers it may not own. */
        b->owned_dsum_spine_fresh = false;
        if (!b->owned_returns_fresh_sum && !rets && rt->kind == TY_ADT &&
            ov_spine_def_ok(rt->as.adt_.def))
            b->owned_dsum_spine_fresh = ov_spine_tail(b, rt->as.adt_.def, body, 0);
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
    /* owned-param-wrapped-in-sum-leaks: ...or the optional container or
     * carrier sum it builds over containers it was handed.  (Only over
     * callees whose facts are final, so no later inference clears a bit a
     * caller already freed through.) */
    if (!b->owned_returns_fresh_sum && !b->owned_sum_param_mask &&
        (ov_optc_inner(rt, NULL) || ov_csum_def(rt)) && !ov_has_return_visit(body, NULL) &&
        ov_body_callees_final(b, body))
        b->owned_wrap_param_mask =
            ov_wrap_param_mask(b, params, n_params, body, b->owned_vec_nonretain_mask,
                               ov_optc_inner(rt, NULL));
    /* sum-with-container-arm-node-never-freed: ...or one it rebuilds from
     * the containers of a carrier-sum node it was handed. */
    b->owned_csum_pass_mask = 0;
    b->owned_csum_pass_clean_mask = 0;
    if (ov_csum_def(rt) && !ov_has_return_visit(body, NULL))
        b->owned_csum_pass_mask = ov_cpass_infer(b, params, n_params, body,
                                                 &b->owned_csum_pass_clean_mask);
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
    /* closure-sum-field-handed-out-leaks: the fields of the struct it returns
     * that hold a closure sum built fresh, on every path. */
    {
        const AdtDef *sd = ov_byval_struct(rt);
        if (sd && !sd->is_copy && !ov_has_return_visit(body, NULL)) {
            const CtorDef *c = sd->ctors[0];
            uint32_t m = 0;
            for (uint32_t fi = 0; fi < c->n_fields && fi < 32; fi++)
                if (ov_cstruct_field_csum(c, fi) && ov_cstruct_field_fresh(body, fi, 0))
                    m |= 1u << fi;
            b->owned_csum_fields_fresh = m;
        }
    }
}

/* ------------------------------------------------------------------------- *
 * R3: an explicit `vec-free` consumes the local
 * ------------------------------------------------------------------------- */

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

/* P5: the function parameters whose results a function moves into an owner
 * -- `(vec-push! out (mk n))` with `mk : (fn [int] (Vec int))` a parameter
 * of the `defn` -- by name, with the parameters as a mask.  The value is
 * taken for fresh there, which holds only when every function a caller hands
 * in builds a new one on each call; elab_owned_check_fnfresh checks each
 * call against the mask once every fact is final (a caller that hands on a
 * parameter of its own inherits the bit), and refuses a use of such a
 * function as a value, whose calls nobody can check. */
#define OV_MAX_FNFRESH 256
static struct { const Symbol *fn; uint32_t mask; } g_ov_fnfresh[OV_MAX_FNFRESH];
static uint32_t g_ov_n_fnfresh;
/* 1 when the bit is new, 0 when it was there, -1 when it cannot be kept
 * (the value must not be taken for fresh then). */
static int ov_note_fnfresh(const Symbol *fn, uint32_t j) {
    if (!fn || j >= 32) return -1;
    for (uint32_t i = 0; i < g_ov_n_fnfresh; i++)
        if (g_ov_fnfresh[i].fn == fn) {
            if (g_ov_fnfresh[i].mask & (1u << j)) return 0;
            g_ov_fnfresh[i].mask |= 1u << j;
            return 1;
        }
    if (g_ov_n_fnfresh >= OV_MAX_FNFRESH) return -1;
    g_ov_fnfresh[g_ov_n_fnfresh].fn = fn;
    g_ov_fnfresh[g_ov_n_fnfresh++].mask = 1u << j;
    return 1;
}
/* (the `defn` whose body is being elaborated: elab_owned_body_params) */
static const Symbol *g_ov_body_fn;
static Binding *const *g_ov_body_params;
static uint32_t g_ov_body_np;
static bool g_ov_body_inst;
/* Is `x` a call through a function parameter of the `defn` being checked,
 * whose result is a container?  Then it is fresh where every caller hands in
 * a function that builds one; the demand is recorded (ov_note_fnfresh).  A
 * lambda's parameter is not one: a call through a value is never checked. */
static bool ov_fnparam_call_fresh(const Expr *x) {
    x = ov_peel_fn_arg(ov_peel(x));
    if (!x || x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor) return false;
    const Binding *fb = x->as.call_.fn_binding;
    if (!fb || fb->is_global || !fb->is_param || fb->is_mut || fb->is_mut_cell ||
        fb->owned_lambda_param || fb->type.kind != TY_FN || !ov_is_container(&x->type))
        return false;
    if (!g_ov_body_fn || !g_ov_body_params || g_ov_body_inst) return false;
    for (uint32_t k = 0; k < g_ov_body_np && k < 32; k++)
        if (g_ov_body_params[k] == fb) return ov_note_fnfresh(g_ov_body_fn, k) >= 0;
    return false;
}

/* An argument the call's value may hand back is the value's to own when
 * nothing else holds it: fresh, or a constructor over such parts. */
static bool ov_rg_arg_fresh(const Expr *a, int depth) {
    const Expr *p = ov_peel_fn_arg(ov_peel(a));
    if (!p || depth > 8) return false;
    if (ov_fresh(a, 0) || (ov_dsum_def(&p->type) && ov_dsum_fresh(a))) return true;
    /* (a struct built here or by a builder over fresh containers, a builder
     * chain `(inv-add (inv-new) 6 6)`; an optional container or a carrier
     * sum nothing else holds) */
    const AdtDef *sd = ov_byval_struct(&p->type);
    if (sd && ov_struct_whole_fresh(a, sd, 0) &&
        (!ov_def_has_nested_container(sd) || ov_struct_deep_fresh(a, sd, 0)))
        return true;
    if (ov_optc_inner(&p->type, NULL) && ov_optc_fresh(a, 0)) return true;
    if (ov_csum_local_type(&p->type) && ov_csum_fresh(a, 0)) return true;
    if (p->kind != EX_CALL || !p->as.call_.ctor || p->as.call_.fn_expr) return false;
    for (uint32_t i = 0; i < p->as.call_.n_args; i++) {
        const Expr *ca = p->as.call_.args[i];
        const Expr *pca = ov_peel_fn_arg(ov_peel(ca));
        if (!pca || !(ov_owning_elem_type(&ca->type) || ov_owning_elem_type(&pca->type)))
            continue;
        if (!ov_rg_arg_fresh(ca, depth + 1)) return false;
    }
    return true;
}

/* A local bound to the call `x` (an owning value) that may hand back a value
 * a global still owns (owned_returns_global) -- `(let [r (getrow 0)] ...)`
 * with `(defn getrow [d] g-row)` -- is that global's, not an owner: moved
 * into a container, the container frees what the global holds.  So is one
 * that may hand back an argument the caller still holds
 * (owned_returns_param_may) -- `(pick xs 1)` with `(defn pick [^borrow v c]
 * (if (> c 0) v (vec-new)))` -- unless the function consumes it or it was
 * fresh here.  Through typed identities.  A callee whose facts are not final
 * is asked once they are (ov_r1_defer). */
/* P5: argument `a` of a call is a deep sum local bound fresh -- not a
 * parameter, a global or `^mut` -- so the scope that holds it owns it
 * whole. */
static bool ov_dsum_fresh(const Expr *x);

static const char *ov_call_shares_global(const Expr *x, int depth) {
    x = ov_peel_fn_arg(ov_peel(x));
    if (!x || depth > 16 || x->kind != EX_CALL || x->as.call_.ctor) return NULL;
    const Binding *fb = x->as.call_.fn_expr ? NULL : x->as.call_.fn_binding;
    /* A call through a function value: what the lambda it runs hands back
     * (its captures are its enclosing scope's), or -- a parameter's, a
     * field's -- anything, a global's included. */
    if (x->as.call_.fn_expr || (fb && (!fb->is_global || fb->is_lifted_lambda))) {
        if (!ov_owning_elem_type(&x->type)) return NULL;
        /* (a parameter of the `defn`: its callers hand in builders) */
        if (ov_fnparam_call_fresh(x)) return NULL;
        uint64_t m;
        if (!ov_fnvalue_mask(NULL, x, 0, &m))
            return "it is bound to the result of a call through a function value, which may "
                   "hand back a value something else owns (a global's, or one its caller "
                   "still holds)";
        if (m & OV_RG_GLOBAL)
            return "it is bound to the result of a call of a function value that may hand "
                   "back a value something else owns -- a global's, or one it captures";
        if (m & 0xffffffffull)
            for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                const Expr *a = x->as.call_.args[i];
                const Expr *pa = ov_peel_fn_arg(ov_peel(a));
                if (!pa || !(ov_owning_elem_type(&a->type) || ov_owning_elem_type(&pa->type)) ||
                    ov_rg_arg_fresh(a, 0))
                    continue;
                return "it is bound to the result of a call of a function value that may hand "
                       "back an argument, which is still held here";
            }
        return NULL;
    }
    if (!call_dispatch_is_static(x)) return NULL;
    if (!fb || !fb->is_global) return NULL;
    uint32_t k = ov_identity_param(fb);
    if (k && k - 1 < x->as.call_.n_args) {
        const Expr *a = ov_peel_fn_arg(ov_peel(x->as.call_.args[k - 1]));
        const Binding *ab = (a && a->kind == EX_VAR) ? a->as.var.binding : NULL;
        if (ab && ab->is_global && !(ab->source_fn_def && !ab->is_mut))
            return "it is bound to a global's value, which the global still owns";
        if (ab && ab->is_param && (ab->owned_lambda_param || ab->is_borrow))
            return "it is bound to a parameter, which the caller still owns";
        if (ab && !ab->is_global && !ab->is_param) return NULL;
        return ov_call_shares_global(a, depth + 1);
    }
    if (!g_ov_r1_resolving && ov_fn_infers(fb) && !ov_facts_final(fb)) {
        (void)ov_r1_defer(x, 3);
        return NULL;
    }
    if (fb->owned_returns_global)
        return "it is bound to the result of a call that may hand back a global's value, "
               "which the global still owns";
    uint32_t pm = fb->owned_returns_param_may & ~fb->own_param_mask;
    /* (a carrier sum it builds fresh on every path holds no argument as it
     * was handed: a closure parameter goes in through a box of its own --
     * ov_csum_param_box) */
    if (fb->owned_returns_fresh_sum && ov_csum_def(&x->type)) pm = 0;
    bool rb_owner = false;
    for (uint32_t i = 0; i < x->as.call_.n_args && i < 32; i++) {
        if (!(pm & (1u << i)) || ov_rg_arg_fresh(x->as.call_.args[i], 0)) continue;
        char buf[256];
        snprintf(buf, sizeof buf,
                 "it is bound to the result of a call that may hand back its argument %u, "
                 "which is still held here", i + 1);
        return type_intern_cstr(buf);
    }
    if (rb_owner) {
        ((Expr *)x)->owned_rb_owner = true;
        g_ov_any_rb_owner = true;
    }
    return NULL;
}

static const Expr *ov_csum_arg_value(const Expr *a, const Expr *lt);
static bool ov_cstruct_optc_field(const AdtDef *d, uint32_t fi);

/* P7: why the struct of containers `c` -- a value about to be moved into a
 * container, not a local -- does not own its containers, or NULL when it
 * does: built here (each container argument an owner the caller gives up,
 * moved by R1 in its turn), taken out of a container, or returned by a
 * function that builds it over fresh ones (ov_infer_rebuild, from no
 * parameter). */
static bool ov_struct_whole_fresh(const Expr *x, const AdtDef *def, int depth);
static const AdtDef *ov_cstruct_part(const AdtDef *d, uint32_t fi, int depth);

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

/* P5: `a` is `(unwrap o)` / `(ok-val r)` -- a call of a function that hands
 * back the payload of its parameter (owned_returns_payload_mask) -- over a
 * local optional container or carrier sum that owns it: the payload's take,
 * so a move of the local (R1, ov_own_arg_refusal), whose other paths drop it
 * (ov_move_handoff).  The local's node, or NULL.  (Not a node on the carrier:
 * its box would be the taking path's to free.) */
static bool ov_csum_is_node(const Type *t);
static const Expr *ov_payload_take_var(const Expr *a) {
    const Expr *c = ov_peel(a);
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || c->as.call_.ctor ||
        !call_dispatch_is_static(c))
        return NULL;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global || !fb->owned_returns_payload_mask) return NULL;
    const Expr *v = NULL;
    for (uint32_t i = 0; i < 32 && i < c->as.call_.n_args; i++) {
        if (!(fb->owned_returns_payload_mask & (1u << i))) continue;
        if (v) return NULL;
        v = ov_peel(c->as.call_.args[i]);
    }
    const Binding *b = (v && v->kind == EX_VAR) ? v->as.var.binding : NULL;
    if (!b || b->is_global || b->is_param || b->is_borrow || b->is_mut || b->is_mut_cell ||
        b->owned_lambda_param)
        return NULL;
    if (!ov_optc_inner(&b->type, NULL) &&
        !(ov_csum_local_type(&b->type) && !ov_csum_is_node(&b->type)))
        return NULL;
    return v;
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
static uint32_t ov_fnres_mask(const Symbol *fn) {
    for (uint32_t i = 0; fn && i < g_ov_n_fnres; i++)
        if (g_ov_fnres[i].fn == fn) return g_ov_fnres[i].mask;
    return 0;
}

static const Symbol *g_ov_body_fn;
static Binding *const *g_ov_body_params;
static uint32_t g_ov_body_np;
void elab_owned_body_params(Elab *e, const Symbol *fn_name, Binding *const *params,
                            uint32_t n_params) {
    OV_ENTER(e);
    g_ov_body_fn = fn_name;
    g_ov_body_params = params;
    g_ov_body_np = params ? n_params : 0;
    /* (an instance's method is called through its class: not by name) */
    g_ov_body_inst = e && e->definstance_depth > 0;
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
    Type oin;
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
            } else if (ov_optc_elem(&val, &oin)) {
                /* P7: an optional container's word, the container or 0 (a
                 * Vec's), or the carrier box around it (a MutableMap's). */
                sub = k == OC_VEC ? ov_container_desc(&oin, depth + 1) : ov_optc_box_desc(&val);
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
            /* P7: an optional container rides the carrier's Option box
             * (map-assoc's argument bridge), counted the same way and freed
             * with its container by its glue (ov_optc_box_desc). */
            if (ov_optc_elem(&val, NULL)) return ov_optc_box_desc(&val) ? 3 : 0;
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
    /* ...but an optional container's is the carrier's malloc'd Option box,
     * which its glue frees with the container. */
    if (t && ov_optc_elem(t, NULL)) return ov_optc_box_desc(t);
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
    /* P7: an optional container -- a Vec's word is the container or 0, a
     * MutableMap's or a Map's the carrier box around it (ov_optc_box_desc). */
    Type in;
    if (ov_optc_elem(&val, &in))
        return k == OC_VEC ? ov_container_desc(&in, 1) : ov_optc_box_desc(&val);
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

/* P7: field `fi` of `d` is an optional container an element struct owns --
 * `(defstruct Row [n : int xs : (Option (Vec int))])`: the niche word, the
 * container or 0, freed by the inner container's descriptor (0 skipped). */
static bool ov_cstruct_optc_field(const AdtDef *d, uint32_t fi) {
    return d && ov_struct_field_optc(d, fi) &&
           ov_optc_elem(d->ctors[0]->fields[fi].full_type, NULL);
}

/* P7: a struct whose fields are plain values, plain structs, containers,
 * closures and optional containers, at least one of the last -- an element
 * struct (ov_cstruct_elem) by its optional containers. */
static bool ov_optc_cstruct(const Type *t) {
    const AdtDef *d = ov_byval_struct(t);
    if (!d || d->is_copy) return false;
    const CtorDef *c = d->ctors[0];
    bool any = false;
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        const CtorField *f = &c->fields[fi];
        if (!f->name || f->drop_inner_def || f->erased_adt) return false;
        const Type *ft = f->full_type;
        if (!ft) {
            if (ov_scalar_kind(f->kind)) continue;
            return false;
        }
        if (ov_scalar_kind(ft->kind) || ov_csum_type_plain_struct(ft)) continue;
        if (ov_cstruct_optc_field(d, fi)) { any = true; continue; }
        OvKind k;
        if (ov_struct_field_container(d, fi, &k) && k != OC_NONE) continue;
        if (ov_struct_closure_field(d, fi) && ov_csum_type_closure(ft)) continue;
        return false;
    }
    return any;
}

bool elab_owned_struct_owns_containers(const Type *t) {
    return g_opt_owned_containers && t && (ov_struct_has_container(t) || ov_optc_cstruct(t));
}

/* P7: field `fi` of `d` is a by-value sum of containers and plain values an
 * element struct owns, held inline -- `(defstruct H [r : (Result (Vec int)
 * cstr) n : int])`: the glue frees the live constructor's containers in
 * place, as a container frees an element of the sum (ov_vcsum_elem).  (No
 * node, closure or boxed struct in it: those would need the sum's own
 * glue.)  Its type in *out. */
static bool ov_slocal_csum_field(const AdtDef *def, uint32_t fi, Type *out);
static bool ov_vcsum_elem(const Type *t);
static bool ov_csum_is_node(const Type *t);
static bool ov_cstruct_vsum_field(const AdtDef *d, uint32_t fi, Type *out) {
    if (!d || d->n_ctors != 1 || !d->ctors[0] || fi >= d->ctors[0]->n_fields) return false;
    const CtorField *f = &d->ctors[0]->fields[fi];
    if (!f->full_type || f->drop_inner_def || f->erased_adt) return false;
    Type t;
    if (!ov_slocal_csum_field(d, fi, &t) || ov_csum_is_node(&t) || !ov_vcsum_elem(&t))
        return false;
    if (out) *out = t;
    return true;
}
/* (For the emitter: a struct's glue walks such a field in place.) */
bool elab_owned_cstruct_vsum_field(const AdtDef *d, uint32_t fi, Type *out) {
    return g_opt_owned_containers && ov_cstruct_vsum_field(d, fi, out);
}
static bool ov_vsum_cstruct(const Type *t) {
    const AdtDef *d = ov_byval_struct(t);
    if (!d || d->is_copy) return false;
    for (uint32_t fi = 0; fi < d->ctors[0]->n_fields; fi++)
        if (ov_cstruct_vsum_field(d, fi, NULL)) return true;
    return false;
}

static bool ov_cstruct_elem_d(const Type *t) {
    if (!t || (!ov_csum_type_cstruct(t) && !ov_nested_cstruct(t) && !ov_optc_cstruct(t) &&
               !ov_vsum_cstruct(t)))
        return false;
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
        /* P7: an optional container, its niche word freed by the inner
         * container's descriptor. */
        if (ov_cstruct_optc_field(d, fi)) continue;
        /* P7: a by-value sum of containers, freed in place. */
        if (ov_cstruct_vsum_field(d, fi, NULL)) continue;
        if (!ov_is_container(ft) || ov_container_desc(ft, 1) == 0) return false;
    }
    return true;
}

/* The descriptor the glue frees field type `ft` by: a container's own, or
 * an optional container's inner one (its niche word is the container). */
static int64_t ov_cstruct_field_desc(const Type *ft) {
    Type in;
    if (!ft) return 0;
    if (ov_is_container(ft)) return ov_container_desc(ft, 1);
    if (ov_optc_elem(ft, &in)) return ov_container_desc(&in, 1);
    return 0;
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
    *desc = ov_cstruct_field_desc(ft);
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
    *desc = ov_cstruct_field_desc(ft);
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
           ov_cstruct_elem(t) || ov_dsum_elem(t) || ov_optc_elem(t, NULL) ||
           ov_fsum_elem(t) || ov_vcsum_elem(t);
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
            if (ov_is_container(&val) || ov_glue_type(&val) || ov_optc_elem(&val, NULL))
                return ov_elem_desc(t) != 0;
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
            if (ov_is_container(&val) || ov_glue_type(&val) || ov_optc_elem(&val, NULL))
                return ov_elem_desc(t) != 0;
            /* P7: a plain by-value struct value rides a box only the map
             * holds -- a read copies out of it -- freed with it and by a
             * discard (bit 1 of the -o twins' `owned`, ov_mm_boxed_vals). */
            return ov_owns_nothing(val, 0) || ov_any_word(&val);
        case OC_MAP:
            if (!ov_hamt_key_ok(key) && !kopen) return false;
            if (vopen) return true;
            /* P7 N: containers as values, counted per entry (hamt.c); P7: a
             * glued sum's box, or a struct of containers', the same way. */
            if (ov_is_container(&val) || ov_glue_type(&val) || ov_optc_elem(&val, NULL))
                return ov_elem_desc(t) != 0;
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

static Expr *ov_dsum_drop_call(Elab *e, const Binding *v, Span span);
static Form *ov_optc_free_named(Elab *e, const Type *t, const char *old, Span sp);
static Form *ov_csum_free_named(Elab *e, const Type *t, const char *old, int64_t id, Span sp);
static bool g_ov_csum_free_local;
/* P5: the drop of an optional container or carrier sum local `v` -- its
 * scope drop's free -- on a path that still owns it (ov_move_handoff: a take
 * of its payload, `(vec-push! out (unwrap o))`, ran on the others). */
static Expr *ov_sum_local_drop_call(Elab *e, const Binding *v, Span span) {
    bool optc = ov_optc_inner(&v->type, NULL);
    bool saved = g_ov_building_drop;
    g_ov_building_drop = true;
    g_ov_csum_free_local = true;
    Expr *r = elab_form(e, optc ? ov_optc_free_named(e, &v->type, v->name->name, span)
                                : ov_csum_free_named(e, &v->type, v->name->name, 0, span));
    g_ov_csum_free_local = false;
    g_ov_building_drop = saved;
    return r;
}

static Expr *ov_drop_call(Elab *e, const Binding *v, const char *field, OvKind kind,
                          bool closures, int64_t edesc, bool mmbox, Span span) {
    /* (a deep sum local: the walk of every node -- its scope drop's) */
    if (!field && v && v->name && ov_dsum_def(&v->type)) return ov_dsum_drop_call(e, v, span);
    /* (an optional container or carrier sum local: its own free) */
    if (!field && v && v->name && kind == OC_NONE &&
        (ov_optc_inner(&v->type, NULL) || ov_csum_local_type(&v->type)))
        return ov_sum_local_drop_call(e, v, span);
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

/* P5: the drop of the optional container field `fi` of the struct local
 * `v`, `(match (. v xs) (Some __ov_place_c) (do FREE 0) (None) 0)`. */
static Form *ov_optc_free_of(Elab *e, const Type *t, Form *scrut, Span sp);
static Expr *ov_optc_field_drop_call(Elab *e, const Binding *v, const AdtDef *def,
                                     uint32_t fi, Span span) {
    const CtorField *f = &def->ctors[0]->fields[fi];
    Form *fm = ov_optc_free_of(e, f->full_type, ov_cform(e, v, f->name, span), span);
    bool saved = g_ov_building_drop;
    g_ov_building_drop = true;
    Expr *r = elab_form(e, fm);
    g_ov_building_drop = saved;
    return r;
}

/* P5: field `fi` of `def` holds a sum of containers and plain values alone,
 * `(defstruct H [r : (Result (Vec int) cstr) n : int])`: a struct local
 * whose constructor gave it a fresh one drops it -- the live constructor's
 * containers, and the node when it is one -- as the field's drop.  (A
 * closure in the sum is the base drop's, ov_csum_local_type; a struct in it
 * is a part this does not walk.)  Its type in *out. */
static Type ov_csum_field_type(const Type *t, const CtorDef *c, uint32_t fi);
static bool ov_csum_type_container(const Type *ft);
static bool ov_scalar_kind(TypeKind k);
static bool ov_slocal_csum_field(const AdtDef *def, uint32_t fi, Type *out) {
    Type t;
    if (ov_struct_field_optc(def, fi) || !ov_struct_field_csum(def, fi, &t)) return false;
    const AdtDef *sd = ov_csum_def(&t);
    if (!sd) return false;
    bool any = false;
    for (uint32_t ci = 0; ci < sd->n_ctors; ci++) {
        const CtorDef *c = sd->ctors[ci];
        for (uint32_t k = 0; c && k < c->n_fields; k++) {
            Type ft = ov_csum_field_type(&t, c, k);
            bool cont = ov_csum_type_container(&ft);
            bool ok = cont || ov_scalar_kind(ft.kind) || ft.kind == TY_CSTR || ft.kind == TY_SYM;
            free_struct_app_type(ft);
            if (!ok) return false;
            any |= cont;
        }
    }
    if (!any) return false;
    if (out) *out = t;
    return true;
}

/* ...its drop: `(let [__ov_sfc (. v r)] FREE(__ov_sfc))`. */
static Form *ov_csum_free_named(Elab *e, const Type *t, const char *old, int64_t id, Span sp);
static Expr *ov_csum_field_drop_call(Elab *e, const Binding *v, const AdtDef *def,
                                     uint32_t fi, const Type *cst, Span span) {
    Arena *a = e->arena;
    const CtorField *f = &def->ctors[0]->fields[fi];
    Form *b_i[2] = { form_sym(a, span, intern_cstr(e->st, "__ov_sfc")),
                     ov_cform(e, v, f->name, span) };
    Form *let_i[3] = { form_sym(a, span, intern_cstr(e->st, "let")), form_vec(a, span, b_i, 2),
                       ov_csum_free_named(e, cst, "__ov_sfc", 0, span) };
    bool saved = g_ov_building_drop;
    g_ov_building_drop = true;
    Expr *r = elab_form(e, form_list(a, span, let_i, 3));
    g_ov_building_drop = saved;
    return r;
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

/* P5: does the by-value struct `x` of `def` own every container it holds,
 * nothing else holding them?  A constructor call over fresh containers, or a
 * call of a rebuild (owned_rebuilds) over fresh containers alone or over a
 * by-value source handed such a struct -- a builder chain, `(add (add (make)
 * 1) 2)`. */
/* An argument a builder's value holds is fresh: a container, or an optional
 * container (its own freshness). */
static bool ov_arg_fresh(const Expr *a) {
    return a && ov_optc_elem(&a->type, NULL) ? ov_optc_fresh(a, 0) : ov_fresh(a, 0);
}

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
        return c->as.var.binding && g_ov_fresh_part_pmask &&
               ov_fresh_part_param(c->as.var.binding);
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
            /* (an optional container field: a struct local drops it) */
            if (ov_cstruct_optc_field(def, fi) &&
                !ov_optc_fresh(ov_unhoist_arg(hoist, c->as.call_.args[fi]), 0))
                return false;
            /* (a by-value sum of containers, its live constructor's) */
            if (ov_cstruct_vsum_field(def, fi, NULL) &&
                !ov_csum_fresh(ov_unhoist_arg(hoist, c->as.call_.args[fi]), 0))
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
            if (i >= c->as.call_.n_args || !ov_arg_fresh(c->as.call_.args[i])) return false;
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
            if (!ov_arg_fresh(a)) return false;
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
        return c->as.var.binding && g_ov_fresh_part_pmask &&
               ov_fresh_part_param(c->as.var.binding);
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
/* `dslots` (NULL: none): the arms of an `if` that do not hand `a` on but
 * yield another fresh struct (ov_struct_whole_fresh, and deep for one
 * nesting parts) and never name it, `(if c a (make 1))`, appended -- each to
 * drop `a` whole before it runs (ov_whole_struct_drop_before). */
static uint32_t ov_rb_count(const Expr *x, const Binding *b);
static bool ov_rebuild_src_nodes_x(const Expr *x, const Binding *a, const AdtDef *def,
                                   const Expr **nodes, uint32_t *n, int depth,
                                   Expr ***dslots, uint32_t *nds) {
    const Expr *p = ov_peel(x);
    if (!p || depth > 16) return false;
    if (p->kind == EX_VAR) {
        if (p->as.var.binding != a || *n >= 8) return false;
        nodes[(*n)++] = x;
        return true;
    }
    if (p->kind == EX_IF) {
        Expr **arms[2] = { &((Expr *)p)->as.if_.then_, &((Expr *)p)->as.if_.else_or_null };
        if (!*arms[1]) return false;
        bool any = false;
        for (int i = 0; i < 2; i++) {
            const Expr *ar = *arms[i];
            if (ar->kind == EX_PANIC || ar->kind == EX_PANIC_WITH) continue;
            uint32_t n0 = *n, d0 = nds ? *nds : 0;
            if (ov_rebuild_src_nodes_x(ar, a, def, nodes, n, depth + 1, dslots, nds)) {
                any = true;
                continue;
            }
            *n = n0;
            if (nds) *nds = d0;
            if (!dslots || *nds >= 8 || ov_rb_count(ar, a) != 0 ||
                !ov_struct_whole_fresh(ar, def, 0) ||
                (ov_def_has_nested_container(def) && !ov_struct_deep_fresh(ar, def, 0)))
                return false;
            dslots[(*nds)++] = arms[i];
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
    return ov_rebuild_src_nodes_x(arg, a, def, nodes, n, depth + 1, dslots, nds);
}
static bool ov_rebuild_src_nodes(const Expr *x, const Binding *a, const AdtDef *def,
                                 const Expr **nodes, uint32_t *n, int depth) {
    return ov_rebuild_src_nodes_x(x, a, def, nodes, n, depth, NULL, NULL);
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

/* P5: a struct local built fresh (ov_struct_whole_fresh) that hands its
 * whole struct on to exactly one rebuild chain -- a later binding's init or
 * the `let`'s value, `(let [s (make) s (add s 1)] ...)` -- and only lends its
 * containers anywhere else: that value owns them all (owned_whole_xfer), so
 * a struct local bound to it drops them, or a function returning it is a
 * fresh rebuild.  The local itself drops none: handing it on is a keep its
 * own field walks refuse. */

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

static Form *ov_optc_free_named(Elab *e, const Type *t, const char *old, Span sp);
static Form *ov_optc_free_of(Elab *e, const Type *t, Form *scrut, Span sp);
static Form *ov_csum_free_named(Elab *e, const Type *t, const char *old, int64_t id, Span sp);
static Form *ov_dsum_free_named(Elab *e, const char *nm, Span sp);
static bool ov_csum_local_type(const Type *t);
static bool ov_struct_depth1_containers(const AdtDef *sd);
/* Set while a local's free is built: a struct of containers' Option/Result
 * pointer box is the base compiler's to free (ov_csum_local_cstruct). */
static bool g_ov_csum_free_local = false;
/* owned-signatures-spike-plan: set while that pass builds the free of a
 * value a `set!` REPLACES.  The base compiler frees an Option's or a
 * Result's pointer box for the value a local holds when its scope ends; the
 * one a `set!` lets go of before that is nobody's, so its free takes the
 * box too. */
static bool g_osig_box_release = false;

/* `c` is `(unwrap o)` of the optional container local `v` -- a call of a
 * function that hands back its parameter's payload (ov_payload_take_var),
 * naming `v` nowhere else.  On the niche the payload is `o`'s own word, so
 * the call hands `o` on whole.  A carrier sum's, `(ok-val r)`, hands `r` on
 * whole too: its value is the payload, or the zero value when `r` is the
 * other constructor -- whose payload, if it owns something, is then left
 * behind (a leak, never a second owner).  owned-ok-val-of-result-local. */
static bool ov_payload_hand_leaf(const Expr *c, const Binding *v) {
    const Expr *pv = c ? ov_payload_take_var(c) : NULL;
    if (!pv || pv->as.var.binding != v) return false;
    for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
        const Expr *a = c->as.call_.args[i];
        if (ov_peel(a) != pv && ov_names_b(v, a, false)) return false;
    }
    return true;
}


/* P5: how many times `x` names `b` (a capture counts as many). */
typedef struct { const Binding *b; uint32_t n; } OvRbCount;
static bool ov_rb_count_visit(const Expr *c, void *ud);
static uint32_t ov_rb_count(const Expr *x, const Binding *b) {
    OvRbCount u = { b, 0 };
    if (x) ov_rb_count_visit(x, &u);
    return u.n;
}
/* The same count for the other elaborator passes (elab_internal.h): a
 * capture or an inline-C block counts as two, so "1" means one plain read. */
uint32_t elab_binding_mention_count(const Expr *x, const Binding *b) {
    return ov_rb_count(x, b);
}
static bool ov_rb_count_visit(const Expr *c, void *ud) {
    OvRbCount *u = (OvRbCount *)ud;
    switch (c->kind) {
        case EX_VAR:
            if (c->as.var.binding == u->b) u->n++;
            return false;
        case EX_CLOSURE: {
            const struct Closure *cl = c->as.closure_.closure;
            if (!cl) { u->n += 2; return false; }
            for (uint32_t i = 0; i < cl->n_captures; i++)
                if (cl->captures[i] == u->b) u->n += 2;
            if (cl->fn && cl->fn->body) ov_rb_count_visit(cl->fn->body, u);
            return false;
        }
        case EX_INLINE_C:
            u->n += 2;
            return false;
        default:
            cps_visit_children(c, ov_rb_count_visit, ud);
            return false;
    }
}

/* P5: a deep sum parameter `p` the body's one `match` takes apart -- `(defn
 * app [a : L b : L] : L (match a (Nil) b (Cons v r) (Cons v (app r b))))`.
 * Where every caller hands it an owner (tur-owned-param-own: the base
 * compiler's whole-program own analysis, folded by the backend; false on
 * every other engine), what an arm binds was copied out of the node, so the
 * node is garbage, and so is a field the arm binds but never names.  Each
 * arm starts by freeing them --
 *   (do (if (tur-owned-param-own P)
 *          (do REST (tur-owned-node-release P) 0) 0)
 *       BODY)
 * -- before its body, which keeps a tail call its jump.  The match is on the
 * body's spine (run once per call), `p` named nowhere else, and nothing in
 * the body may capture a continuation that would run the match again.  The
 * frees are built here, while the parameters are in scope, and put in place
 * by ov_rb_attach once the inference makes `p` a rebuild parameter. */
static bool ov_csum_is_node(const Type *t);
static int64_t ov_dsum_field_code(const AdtDef *d, uint32_t ci, uint32_t fi);
static Type ov_csum_field_type(const Type *t, const CtorDef *c, uint32_t fi);
static bool ov_csum_type_container(const Type *ft);
#ifndef OV_DS_SELF
#define OV_DS_SELF  (-5)
#define OV_DS_OTHER (-6)
#endif

/* Put the frees ov_param_rebuild_frees built for `p` in front of their arms,
 * once the inference has made `p` a rebuild parameter.  Not before: the
 * frees name `p`, which the part and lend inferences would read as a
 * consuming use. */
static void ov_rb_attach(const Binding *p) {
    for (uint32_t i = 0; i < g_ov_rb_n; i++) {
        OvRbPending *q = &g_ov_rb_pending[i];
        if (q->param != p || !q->prologue || (!q->slot && (!q->arm || !q->arm->body))) continue;
        /* (in front of the arm, or of a leaf of its value that leaves a
         * field -- or, off every match, the parameter -- behind) */
        Expr **at = q->slot ? q->slot : &q->arm->body;
        if (!*at) continue;
        Expr **items = (Expr **)arena_alloc(q->arena, 2 * sizeof(Expr *));
        items[0] = q->prologue;
        items[1] = *at;
        Expr *dw = expr_new(q->arena, EX_DO, (*at)->type, (*at)->span);
        dw->as.do_.items = items;
        dw->as.do_.n = 2;
        *at = dw;
        q->prologue = NULL;
        experiment_warn_if_used("owned-containers");
    }
}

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

/* P5: a deep sum local's arm that hands out what it binds whole -- a
 * container, or a node of the local's own def (the walk keeps that one:
 * tur-owned-sum-walk's `keep`, which a node of another def's walk does not
 * honour) -- with the rest of the constructor freeable beside it: plain
 * values, containers and nodes.  `*var` is the value's variable node. */
static int64_t ov_dsum_field_code(const AdtDef *d, uint32_t ci, uint32_t fi);

/* sum-with-container-arm-node-never-freed: a deep sum local's take leaf
 * that is a constructor of the local's def over one node the arm binds of
 * that def (or a sub-node a nested `match` binds, h->sub) and fresh
 * containers and nodes, `(Cons (vec-of 1) r)`.  That binder, its occurrence
 * in *var and its field in *tj; or NULL. */
static bool ov_dsum_fresh(const Expr *x);

/* sum-with-container-arm-node-never-freed: a carrier sum node -- a
 * non-generic defdata on the carrier (ov_csum_is_node) -- with a walk table
 * whose fields are containers and plain values alone: a take leaf whose
 * statements move a container binder out, `(Drag v k) (do (vec-push! keep v)
 * 1)`, frees the node's other containers (ov_dsum_rest_free_keep) and
 * releases the node. */
bool owned_dsum_walkable(const AdtDef *d);

static bool ov_csum_is_node(const Type *t);

/* P5: is the deep sum parameter `p` lent by `body` but for sub-nodes of
 * its own def that arms of a match on it hand out as the value -- `(defn tl
 * [l : L] : L (match l (Cons v r) r (Nil) (Nil)))` (owned_dsum_part_param_
 * mask)?  The take hand-off's own check, every taking leaf a node of p's
 * def, which the caller's walk stops at (tur-owned-sum-walk's `keep`); a
 * container handed out would be freed by that walk. */
/* The values a part parameter's function hands back (ov_dsum_part_param):
 * each a sub-node of `p` -- `p` itself, a node binder of a match on one,
 * or a call that hands back a sub-node of its part arguments, each of them
 * one -- or fresh.  The sub-nodes' variable nodes are the walk's exempt. */
typedef struct {
    const Binding *self;     /* the function inferred: its own calls take */
    uint32_t       pi;       /* ...slot `pi` for a part one (greatest fixed point) */
    const AdtDef  *def;
    const Binding *sub[OV_MAX_ALIAS];
    uint32_t       n_sub;
    const Expr    *exempt[OV_MAX_ALIAS];
    uint32_t       n_exempt;
    uint32_t       n_hit;
    bool           bad;
} OvPl;

static bool ov_pl_is_sub(const OvPl *s, const Binding *b) {
    for (uint32_t i = 0; b && i < s->n_sub; i++)
        if (s->sub[i] == b) return true;
    return false;
}

static bool ov_pl_value(OvPl *s, const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 16) return false;
    if (x->kind == EX_VAR) {
        if (!ov_pl_is_sub(s, x->as.var.binding)) return false;
        if (s->n_exempt == OV_MAX_ALIAS) { s->bad = true; return false; }
        s->exempt[s->n_exempt++] = x;
        return true;
    }
    if (x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor ||
        !call_dispatch_is_static(x) || x->type.kind != TY_ADT || x->type.as.adt_.def != s->def)
        return false;
    const Binding *fb = x->as.call_.fn_binding;
    if (!fb || !fb->is_global) return false;
    /* (its own call: this parameter's slot a part one, the fixed point
     * assumed; another's: its final facts) */
    uint32_t m = fb == s->self ? (1u << s->pi) : ov_part_mask(fb);
    if (!m) return false;
    /* Every part argument a sub-node of `p`: what the call hands back may
     * be a sub-node of any of them. */
    uint32_t n_ex = s->n_exempt;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(m & (1u << i))) continue;
        if (i >= x->as.call_.n_args || !ov_pl_value(s, x->as.call_.args[i], d + 1)) {
            s->n_exempt = n_ex;
            return false;
        }
    }
    return true;
}

static int64_t ov_dsum_field_code(const AdtDef *d, uint32_t ci, uint32_t fi);
static void ov_pl_leaves(OvPl *s, const Expr *x, int d) {
    if (s->bad) return;
    if (!x || d > 16) { s->bad = true; return; }
    if (x->type.kind == TY_NEVER || x->kind == EX_PANIC || x->kind == EX_PANIC_WITH) return;
    switch (x->kind) {
        case EX_RETURN:
            s->bad = true;
            return;
        case EX_DO: {
            uint32_t n = x->as.do_.n ? ov_do_value_items(x) : 0;
            if (n == 0) { s->bad = true; return; }
            ov_pl_leaves(s, x->as.do_.items[n - 1], d + 1);
            return;
        }
        case EX_IF:
            if (!x->as.if_.else_or_null) { s->bad = true; return; }
            ov_pl_leaves(s, x->as.if_.then_, d + 1);
            ov_pl_leaves(s, x->as.if_.else_or_null, d + 1);
            return;
        case EX_LET: {
            /* (a local bound to a sub-node -- `(let [b (tl a)] b)` -- is one:
             * the walk follows it as the handle, g_ov_part_alias) */
            uint32_t saved = s->n_sub;
            for (uint32_t i = 0; x->kind == EX_LET && i < x->as.let_.n; i++) {
                const Binding *lb = x->as.let_.bindings[i].binding;
                if (!lb || lb->is_mut || lb->is_mut_cell) continue;
                uint32_t ne = s->n_exempt;
                bool sub = ov_pl_value(s, x->as.let_.bindings[i].init, d + 1);
                s->n_exempt = ne;
                if (!sub) continue;
                if (s->n_sub == OV_MAX_ALIAS) { s->bad = true; return; }
                s->sub[s->n_sub++] = lb;
            }
            ov_pl_leaves(s, x->as.let_.body, d + 1);
            s->n_sub = saved;
            return;
        }
        case EX_MATCH: {
            const Expr *sc = ov_peel(x->as.match_.scrutinee);
            bool on_sub = sc && sc->kind == EX_VAR && ov_pl_is_sub(s, sc->as.var.binding);
            for (uint32_t a = 0; a < x->as.match_.n_arms && !s->bad; a++) {
                const MatchArm *ar = &x->as.match_.arms[a];
                uint32_t saved = s->n_sub;
                if (on_sub) {
                    /* (the arm's binders of the nodes the walk steps through:
                     * the sum's own def, a -5 field) */
                    const MatchPattern *pt = &ar->pattern;
                    if (pt->is_var && pt->var_binding) {
                        if (s->n_sub == OV_MAX_ALIAS) { s->bad = true; return; }
                        s->sub[s->n_sub++] = pt->var_binding;
                    }
                    const CtorDef *ct = pt->ctor;
                    uint32_t ci = 0;
                    while (ct && ci < s->def->n_ctors && s->def->ctors[ci] != ct) ci++;
                    for (uint32_t j = 0; ct && ci < s->def->n_ctors && pt->bindings &&
                                         j < pt->n_bindings && j < ct->n_fields;
                         j++) {
                        const Binding *bj = pt->bindings[j];
                        if (!bj || bj->type.kind != TY_ADT || bj->type.as.adt_.def != s->def ||
                            ov_dsum_field_code(s->def, ci, j) != -5)
                            continue;
                        if (s->n_sub == OV_MAX_ALIAS) { s->bad = true; return; }
                        s->sub[s->n_sub++] = bj;
                    }
                }
                ov_pl_leaves(s, ar->body, d + 1);
                s->n_sub = saved;
            }
            return;
        }
        default:
            break;
    }
    if (ov_pl_value(s, x, 0)) { s->n_hit++; return; }
    /* (anything else fresh: never a value the caller does not own -- a
     * sibling parameter handed back whole is not, as the call's freshness
     * reads only the part arguments, and that one may be a global moved in) */
    if (!s->bad && !ov_dsum_fresh(x)) s->bad = true;
}

/* P5: is the deep sum parameter `p` (the `pi`th of `self`) lent by `body`
 * but for a sub-node of it handed back as the value -- `(defn tl [l : L] :
 * L (match l (Cons v r) r (Nil) (Nil)))`, `(defn dropn [l : L k : int] : L
 * (if (= k 0) l (match l (Cons v r) (dropn r (- k 1)) (Nil) (Nil))))`
 * (owned_dsum_part_param_mask)?  Every value is a sub-node of p of p's own
 * def, which the caller's walk stops at (tur-owned-sum-walk's `keep`; a
 * container handed out would be freed by that walk), or fresh -- never
 * anything the caller does not own -- and nothing else takes from p. */
static bool ov_dsum_part_param(const Binding *self, uint32_t pi, Binding *p, const Expr *body,
                               const Type *rt) {
    if (!p || p->is_mut || p->is_mut_cell || p->is_global || !body || !rt ||
        p->type.kind != TY_ADT || !p->type.as.adt_.def || !ov_dsum_def(&p->type) ||
        rt->kind != TY_ADT || rt->as.adt_.def != p->type.as.adt_.def)
        return false;
    OvPl s;
    memset(&s, 0, sizeof s);
    s.self = self;
    s.pi = pi;
    s.def = p->type.as.adt_.def;
    s.sub[s.n_sub++] = p;
    ov_pl_leaves(&s, body, 0);
    if (s.bad || !s.n_hit) return false;
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.v = p;
    for (uint32_t i = 0; i < s.n_exempt && w.n_exempt < OV_MAX_ALIAS; i++)
        w.exempt[w.n_exempt++] = s.exempt[i];
    /* (no lend taken on trust from a callee not inferred yet: nothing asks
     * again, and the callers walk what that callee might keep) */
    OvTentSet tent;
    tent.n = 0;
    g_ov_tent = &tent;
    bool saved_pal = g_ov_part_alias;
    const Binding *saved_self = g_ov_pl_self;
    uint32_t saved_bit = g_ov_pl_bit;
    g_ov_part_alias = true;
    g_ov_pl_self = self;
    g_ov_pl_bit = 1u << pi;
    bool freed = false;
    bool ok = ov_scope_walk(&w, NULL, 0, body, /*body_value_free=*/false, &freed);
    g_ov_part_alias = saved_pal;
    g_ov_pl_self = saved_self;
    g_ov_pl_bit = saved_bit;
    g_ov_tent = NULL;
    return ok && !freed && !w.n_sets && !w.overflow && tent.n == 0;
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
/* byval-struct-captured-by-escaping-lambda: a by-value struct local whose
 * rc / ref fields its scope exit would release, captured by a lambda that
 * outlives the `let` (elab_byval_capture_escapes) -- `(let [h (Hold 1 (ref
 * 9))] (fn [] : int (deref (.r h))))`.  The `let` keeps its hands off the
 * fields (the lambda's copy still reads them), and nothing released them.
 * Hand them to the env as ov_env_takes hands a container: when that lambda
 * is the struct's only holder after it is made (ov_env_walk), made once, its
 * body and everything before it only read the fields, and the env's common
 * checks hold, the env owns the struct and its drop glue releases the fields
 * (emit_owned_capture_release).  Not a struct with closure fields: those
 * have an owner of their own (fnfield). */
bool elab_byval_env_take(Binding *v, const AdtDef *ad, const Expr *const *later,
                         uint32_t nl, const Expr *body) {
    if (g_interpret_mode || !v || v->is_mut || v->is_mut_cell || v->is_moved ||
        v->owned_by_capture || v->is_global || v->is_param || v->shared_view)
        return false;
    if (!ad || ad->n_ctors != 1 || !ad->ctors || !ad->ctors[0]) return false;
    const CtorDef *ctor = ad->ctors[0];
    bool any = false;
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
        TypeKind fk = ctor->fields[fi].kind;
        if (fk == TY_FN || (ctor->fields[fi].full_type &&
                            ctor->fields[fi].full_type->kind == TY_FN))
            return false;
        if (fk != TY_RC && fk != TY_REF && fk != TY_LREF) continue;
        if (is_field_consumed(body, v, fi)) return false;
        for (uint32_t j = 0; j < nl; j++)
            if (is_field_consumed(later[j], v, fi)) return false;
        any = true;
    }
    if (!any) return false;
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
    if (is_binding_consumed(c->fn->body, v)) return false;
    for (uint32_t fi = 0; fi < ctor->n_fields; fi++) {
        TypeKind fk = ctor->fields[fi].kind;
        if ((fk == TY_RC || fk == TY_REF || fk == TY_LREF) &&
            is_field_consumed(c->fn->body, v, fi))
            return false;
    }
    c->owned_capture_mask |= 1u << at;
    v->owned_by_capture = true;
    v->owned_env_byval_fields = true;
    return true;
}

/* owned-result-of-local-argument-leaks: `init` is a call of a function that
 * hands back its parameter or a fresh container
 * (owned_vec_returns_fresh_or_param), given a local for that parameter --
 * `(build 3 m0)`.  The local (`m0`), or NULL.  The value is then that
 * local's container or a fresh one nobody else holds, so a local bound to it
 * may be dropped where its word differs from the argument's
 * (ov_guard_unless_same), and the argument is dropped as before.  One such
 * parameter only; a value that owns nothing, of the argument's own type, so
 * it holds the argument only by being it; and not a `^mut` local, whose word
 * may change before the drop compares it. */
static const Binding *ov_ralias_local(const Expr *init) {
    /* (read once: ov_fresh below may come back here) */
    const bool pay = g_ov_ralias_payload;
    /* (a named let's loop, `(let loop [.. m m0] ..)`, is its entry call) */
    const Expr *nl_lam = NULL;
    const Expr *x = ov_named_loop_entry(ov_peel(init), &nl_lam);
    if (!x || x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor ||
        !call_dispatch_is_static(x) || x->as.call_.wants_tailcall)
        return NULL;
    const Binding *fb = x->as.call_.fn_binding;
    if (!fb || !fb->is_global || fb->body_is_inline_c ||
        !fb->owned_vec_returns_fresh_or_param || !fb->owned_vec_returns_param_mask ||
        (g_ov_cur_fn && fb->name == g_ov_cur_fn))
        return NULL;
    Type cv, ck;
    memset(&cv, 0, sizeof cv);
    memset(&ck, 0, sizeof ck);
    OvKind ckd = ov_container_kind(&x->type, &cv, &ck);
    if (ckd == OC_NONE || !ov_owns_nothing(cv, 0) ||
        ((ckd == OC_MAP || ckd == OC_MUTMAP) && !ov_owns_nothing(ck, 0)))
        return NULL;
    if (ov_fresh(x, 0)) return NULL;
    const Binding *m = NULL;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(fb->owned_vec_returns_param_mask & (1u << i))) continue;
        if (i >= x->as.call_.n_args || m) return NULL;
        const Expr *ra = x->as.call_.args[i];
        const Expr *a = ov_peel(ra);
        /* (with g_ov_ralias_payload, an optional container local whose
         * payload is of the value's type: its niche word is that payload or
         * 0, so the same compare says whether the value is it) */
        Type pin;
        if (!a || a->kind != EX_VAR || !a->as.var.binding ||
            !(type_eq(ra->type, x->type) ||
              (pay && ov_optc_inner(&ra->type, &pin) && type_eq(pin, x->type))))
            return NULL;
        const Binding *b = a->as.var.binding;
        if (b->is_global || b->is_mut || ov_named_loop_captures(nl_lam, b)) return NULL;
        m = b;
    }
    return m;
}

/* owned-container-in-mut-cell-never-dropped: may the `^mut` cell bound at
 * `k` own the container it holds?  The cell was built over the local bound
 * just before it, `(TurMutCell v)`, from a fresh container.  Then, over the
 * rest of the `let` and the bodies of the lambdas that capture it:
 *   - each read of its value, `(.v cell)`, is an argument of a static call
 *     that lends it and whose value cannot hold a container -- nothing keeps
 *     the value past that call;
 *   - each `set!` of it stores a fresh container, and is the `let`'s own,
 *     never a lambda's -- so no read is running when one frees what it
 *     replaces;
 *   - each lambda that captures it is bound by this `let` and only called,
 *     never passed, stored or returned: nothing runs it anywhere else.
 * The cell's free -- wherever it happens -- then drops the last value, and
 * each `set!` the value it replaces. */
static bool ov_tco_cannot_hold(const Type *t, const AdtDef *self, int depth);

/* sum-with-container-arm-node-never-freed: the carrier-sum local binds[j]
 * handed whole, as a plain variable, to a parameter a later binding's call
 * rebuilds its value from (owned_csum_pass_mask) -- `(let [d (Drag (vec-of 1
 * 2) n) e (bump d)] (weight e))` -- lent before that binding and named
 * nowhere after it.  The callee only reads the node and puts its containers
 * in the value, so the node is the local's to release (alone, at scope exit:
 * ov_csum_pass_release), and the containers the value's -- a fresh value
 * when the local's were (ov_csum_fresh_over_locals), a node over borrowed
 * ones otherwise (ov_csum_node_only_drop).  The index of that binding, and
 * the argument's in *argi, or UINT32_MAX. */
/* Is `a` a call rebuilding a node (ov_csum_pass_node) from the local `v`
 * through a parameter its callee does not lend, or from another such call --
 * `(bump d)`, `(bump (bump d))`, under the argument hoist's `let` -- with no
 * other argument naming `v`?  *vocc is `v`'s occurrence. */
static const Expr *ov_unhoist_arg(const Expr *hoist, const Expr *a);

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
    /* (the interpreter binds a field read's call operand ahead of it,
     * `(let [__ctlhoist_N (keep-h o)] (.tag __ctlhoist_N))`: the read
     * `(.tag (keep-h o))`, its struct the hoisted call) */
    const Expr *hinit = NULL;
    if (b && elab_let_is_ctl_hoist(b) && b->as.let_.n == 1 && b->as.let_.body) {
        const Expr *hb = ov_peel(b->as.let_.body);
        const Expr *hv = hb && hb->kind == EX_GET_FIELD
                             ? ov_peel(hb->as.get_field_.struct_expr) : NULL;
        if (!hv || hv->kind != EX_VAR || hv->as.var.binding != b->as.let_.bindings[0].binding)
            return NULL;
        hinit = b->as.let_.bindings[0].init;
        b = hb;
    }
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
    /* (through a typed identity that hands its parameter back unchanged,
     * `(defn tagk [o : H] (.tag (keep-h o)))`: the same field of `o`) */
    const Expr *se = ov_peel_identity(hinit ? hinit : b->as.get_field_.struct_expr);
    if (!se || se->kind != EX_VAR || se->as.var.binding != p) return NULL;
    return b;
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
 * container), or -1.  Not a constructor's call. */
static int ov_read_arg_quiet(const Expr *c) {
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || c->as.call_.ctor) return -1;
    const Binding *fb = c->as.call_.fn_binding;
    if (!fb || !fb->is_global) return -1;
    if (ov_read_op_name(fb->name ? fb->name->name : NULL)) return 0;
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

/* ---- a let-bound read: its uses, and the order against drops ---- */

/* May the call `x` run code this body cannot see -- a function value, a
 * method chosen at run time, or a function that may call one?  Not a call
 * through a `let`-bound lambda of the body (ov_lam_call_drops answers). */
static void ov_takes_callee(OvTakes *t, const Binding *fb);

/* ---- P5/P7: what a function does while it holds a parameter's read ----
 *
 * A read of an element of a container parameter, held across a call through
 * a function parameter, is safe only if the caller's function value leaves
 * the container's elements alone: `run` cannot see that, its caller can.
 * And a global handed to that parameter is not counted for the read (it is
 * a parameter's read), so a call that takes an element out of the global
 * frees it under the read.  R2 records both as the function's owned_held_*
 * facts; a caller is checked against them (elab_owned_resolve_deferred_reads). */

/* ---- the walk over a body: where may a read stand? ---- */

/* OVP_TAIL: the function's own value, a keep -- except that a read of the
 * parameter its value is a read of (g_ov_ret_read) may stand there, since
 * its callers take the call for that read (owned_returns_read_param). */
typedef enum { OVP_KEEP, OVP_FREE, OVP_TAIL } OvPos;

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

/* A function with a Turmeric body whose owned facts inference infers. */
static bool ov_fn_infers(const Binding *fb) {
    return fb && fb->is_global && fb->type.kind == TY_FN && !fb->body_is_inline_c &&
           !fb->is_extern_c && !fb->closure_fn_binding && !fb->is_param &&
           !fb->is_instance_method;
}

static bool ov_facts_final(const Binding *fb) {
    return fb->nonretain_inferred;
}

/* P5/P7: R1 of a value built by a function whose owned facts are not final
 * yet -- the one being elaborated, recursing (`(Node (vec-of (build (- d
 * 1)) ...))`), or one defined after it -- would read facts nobody has
 * inferred: a false TUR-E0719 on every recursive tree builder.  While the
 * `^own` arguments of a call are checked (g_ov_r1_tent), such a call is
 * taken for a fresh value and recorded; once every fact is, the same
 * question is asked of the final facts (elab_owned_resolve_deferred_reads),
 * and a refusal is reported at the argument as it would have been.  The
 * questions are pure: a call accepted only through the locals it is handed
 * (a mask path that moves them) is not deferred. */

static bool ov_r1_defer(const Expr *c, uint8_t kind) {
    if (!g_ov_r1_tent || !g_ov_r1_elab || g_ov_note_mode || diag_capture_active()) return false;
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || c->as.call_.ctor ||
        !call_dispatch_is_static(c))
        return false;
    const Binding *fb = c->as.call_.fn_binding;
    if (!ov_fn_infers(fb) || ov_facts_final(fb)) return false;
    for (OvR1Pending *q = (OvR1Pending *)g_ov_r1_elab->owned_r1_pending; q && !q->filled;
         q = q->next)
        if (q->orig == c && q->kind == kind) return true;
    OvR1Pending *p = (OvR1Pending *)arena_alloc(g_ov_r1_elab->arena, sizeof *p);
    memset(p, 0, sizeof *p);
    Expr *cx = (Expr *)arena_alloc(g_ov_r1_elab->arena, sizeof *cx);
    *cx = *c;
    p->call = cx;
    p->orig = c;
    p->kind = kind;
    p->in_fn = g_ov_r1_elab->current_fn_name;
    p->next = (OvR1Pending *)g_ov_r1_elab->owned_r1_pending;
    g_ov_r1_elab->owned_r1_pending = p;
    return true;
}

static bool ov_ds_fresh_call(const Expr *c);

/* The deferred R1 question for a struct (kind 1): a builder that makes it
 * fresh from no parameter, or over containers it is handed, each fresh
 * here -- ov_cstruct_value_refusal's paths that move nothing. */
static bool ov_r1_struct_call_fresh(const Expr *c) {
    const AdtDef *sd = ov_byval_struct(&c->type);
    const Binding *fb = c->as.call_.fn_binding;
    if (!sd || !fb || !fb->is_global || c->as.call_.ctor || c->as.call_.fn_expr ||
        !call_dispatch_is_static(c) || c->type.kind != TY_ADT || c->type.as.adt_.def != sd)
        return false;
    if (ov_def_has_nested_container(sd) && !fb->owned_struct_deep) return false;
    if (fb->owned_rebuilds) return fb->owned_rebuild_param == 0;
    if (!fb->owned_sum_param_mask) return false;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(fb->owned_sum_param_mask & (1u << i))) continue;
        if (i >= c->as.call_.n_args) return false;
        const Expr *a = c->as.call_.args[i];
        const Expr *pa = ov_peel_fn_arg(a);
        if (!pa || !(ov_is_container(&a->type) || ov_is_container(&pa->type)) || !ov_fresh(a, 0))
            return false;
    }
    return true;
}

static void ov_r1_resolve(Elab *e) {
    OvR1Pending *p = (OvR1Pending *)e->owned_r1_pending, *rev = NULL;
    e->owned_r1_pending = NULL;
    while (p) {
        OvR1Pending *n = p->next;
        p->next = rev;
        rev = p;
        p = n;
    }
    const Expr *reported = NULL;
    const Symbol *scur = g_ov_cur_fn;
    g_ov_r1_resolving = true;
    for (p = rev; p; p = p->next) {
        if (!p->filled || (reported && p->arg == reported)) continue;
        g_ov_cur_fn = p->in_fn;
        bool ok = p->kind == 0   ? ov_ds_fresh_call(p->call)
                  : p->kind == 1 ? ov_r1_struct_call_fresh(p->call)
                  : p->kind == 2 ? ov_fresh(p->call, 0)
                                 : !ov_call_shares_global(p->call, 0);
        g_ov_cur_fn = scur;
        if (ok) continue;
        g_ov_cur_fn = p->in_fn;
        const char *why =
            p->kind == 0 ? "it is a call of a function that does not build a new one on every path"
            : p->kind == 1 ? "it is not a struct known to own its containers (one built here, or "
                             "returned by a function that builds it over fresh ones)"
            : p->kind == 2 ? "it is not a container known to be fresh (a constructor such as "
                             "vec-new, or a function that returns a new one)"
                           : ov_call_shares_global(p->call, 0);
        diag_emit_with_code(DIAG_ERROR, p->at, TUR_E0719_OWN_ARG_NOT_AN_OWNER,
                            "%s%s%sargument %u of '%s' is `^own` -- the call takes "
                            "ownership of it -- but %s; move a value you own here "
                            "(create it here, or use the local once), or share it "
                            "with rc<T>",
                            p->an ? "'" : "", p->an ? p->an : "", p->an ? "': " : "",
                            p->argi + 1, p->cn ? p->cn : "?", why);
        g_ov_cur_fn = scur;
        reported = p->arg;
    }
    g_ov_r1_resolving = false;
}

void elab_owned_resolve_deferred_reads(Elab *e) {
    ov_r1_resolve(e);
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

/* Every function `body` calls (but `self`) has final owned facts. */
static bool ov_body_callees_final(const Binding *self, const Expr *body) {
    OvCallees u = { self, NULL, 0, 0 };
    ov_callees_walk(&u, body);
    bool ok = true;
    for (uint32_t k = 0; k < u.n && ok; k++) ok = ov_facts_final(u.out[k]);
    free(u.out);
    return ok;
}

/* ------------------------------------------------------------------------- *
 * owned-binder-moved-out-then-sum-read: a value read after a `match` moved a
 * part of it out
 * ------------------------------------------------------------------------- *
 *
 * `(match d (Drag v k) (vec-push! kk v) (Stop) nil)` hands `v` to `kk` (R1),
 * but `d` still points at it: a later read of `d` reads `kk`'s element.  So
 * what runs after the move treats `d` as R2 treats a `let`-bound read of
 * that element (ov_check_let_read): it may only be lent, and not after the
 * container may have dropped the element -- an operation on it, or the end
 * of its `let`, which here is structural so that the interpreter, which has
 * no drop glue, refuses the same programs.  A part moved into a value this
 * cannot follow to a container leaves `d` unreadable after the move. */

/* ---- P5: a rebuild call's argument is the callee's alone ----------------- *
 *
 * A rebuild function (owned_dsum_own_param_mask) frees the nodes it takes
 * apart when every caller hands it an owner -- the base own pass's verdict
 * (emit_own_param_owned).  That pass reads a `let` local bound to a fresh
 * value, and a binder of a `match` on one, as an owner; but neither is the
 * only way to its nodes: in `(let [t (mk 3) r (match t (Cons v r) r (Nil)
 * (Nil))] (app t (Nil)) (sum r))` the binder `r` still points into the list
 * `app` frees, and `(sum r)` read it freed.  So each argument at a rebuild
 * slot must be the callee's alone: no binding its value may share nodes with
 * -- a binding it was taken out of (an ancestor), one taken out of it or of
 * an ancestor (a view: a `match` binder, a `let` or `set!` over it), but for
 * the other binders of the very match that took it apart (disjoint) -- is
 * read after the call, in another argument of it, in a `defer`, or by a
 * lambda.  Where one may be, the argument is marked `owned_not_exclusive`,
 * which the own pass reads as not an owner: the callee then frees nothing
 * it is handed, on any call, and the nodes leak. */
typedef enum { OVX_LET, OVX_BINDER, OVX_SET } OvxKind;
typedef struct { const Binding *b; const Expr *src; const void *pat; OvxKind k; } OvxDef;
typedef struct {
    OvxDef        *defs;
    uint32_t       nd, cap;
    const Binding *s[128];      /* the bindings that may share the argument's nodes */
    uint32_t       ns;
    const Binding *x[32];       /* its siblings: disjoint */
    uint32_t       nx;
    bool           over;
    /* the walk for reads */
    const Expr    *call;
    uint32_t       slot;
    bool           passed, bad;
    /* the argument's own local, and (once its `set!` takes the call's value,
     * `(set! acc (app acc (mk 1)))`) the same: what it reads from then on is
     * the callee's value, no view of what the callee was handed */
    const Binding *argb, *renew;
    /* the `let` and `match` binders the walk met after `renew`, bound over
     * nothing but the callee's value: no views of what it was handed */
    const Binding *ex[32];
    uint32_t       nex;
} OvxCtx;

static bool ovx_scalar(const Type *t) {
    if (!t) return true;
    switch (t->kind) {
        case TY_NIL: case TY_BOOL: case TY_INT: case TY_FLOAT: case TY_CSTR: case TY_NEVER:
        case TY_INT8: case TY_INT16: case TY_INT32: case TY_INT64:
        case TY_UINT8: case TY_UINT16: case TY_UINT32: case TY_UINT64:
        case TY_FLOAT32: case TY_FLOAT64:
            return true;
        default:
            return false;
    }
}

static bool ovx_in(const Binding *const *v, uint32_t n, const Binding *b) {
    for (uint32_t i = 0; i < n; i++)
        if (v[i] == b) return true;
    return false;
}

static void ovx_def_add(OvxCtx *c, const Binding *b, const Expr *src, const void *pat,
                        OvxKind k) {
    if (!b || !src) return;
    if (c->nd == c->cap) {
        uint32_t cap = c->cap ? 2 * c->cap : 32;
        OvxDef *nd = (OvxDef *)realloc(c->defs, cap * sizeof *nd);
        if (!nd) { c->over = true; return; }
        c->defs = nd;
        c->cap = cap;
    }
    c->defs[c->nd].b = b;
    c->defs[c->nd].src = src;
    c->defs[c->nd].pat = pat;
    c->defs[c->nd++].k = k;
}

/* The local definitions of one function body (not of the lambdas in it). */
static void ovx_collect(OvxCtx *c, const Expr *x);
static bool ovx_collect_visit(const Expr *ch, void *ud) {
    ovx_collect((OvxCtx *)ud, ch);
    return false;
}
static void ovx_collect(OvxCtx *c, const Expr *x) {
    if (!x || c->over) return;
    switch (x->kind) {
        case EX_CLOSURE: case EX_FN: case EX_FN_DEF:
            return;
        case EX_LET: case EX_LETREC:
            /* (not the old value a `^mut` local's patched `set!` frees around
             * the new one, ov_mut_set_patch / ov_mds_patch: read only there,
             * before any later call can take its nodes) */
            if (ov_mut_set_patched(x)) break;
            for (uint32_t i = 0; i < x->as.let_.n; i++)
                ovx_def_add(c, x->as.let_.bindings[i].binding, x->as.let_.bindings[i].init, NULL,
                            OVX_LET);
            break;
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const MatchPattern *pt = &x->as.match_.arms[i].pattern;
                for (uint32_t j = 0; j < pt->n_bindings; j++)
                    ovx_def_add(c, pt->bindings[j], x->as.match_.scrutinee, pt, OVX_BINDER);
                if (pt->is_var)
                    ovx_def_add(c, pt->var_binding, x->as.match_.scrutinee, pt, OVX_BINDER);
            }
            break;
        case EX_SET:
            if (x->as.set_.target && !x->as.set_.target->is_global)
                ovx_def_add(c, x->as.set_.target, x->as.set_.value, NULL, OVX_SET);
            break;
        default:
            break;
    }
    cps_visit_children(x, ovx_collect_visit, c);
}

/* Does `x` read a local in `v` (or, with `add`, put the locals it reads
 * into the set)? */
typedef struct {
    OvxCtx         *c;
    bool            add, hit;
    /* (with `add`: locals bound inside the expression itself, skipped -- read
     * only while it runs, they are no ancestor of what it binds) */
    const Binding **inner;
    uint32_t        ninner;
} OvxMention;
static bool ovx_is_own_guard(const Expr *x) {
    return x && x->kind == EX_CALL && !x->as.call_.fn_expr && x->as.call_.fn_binding &&
           x->as.call_.fn_binding->name && x->as.call_.fn_binding->name->name &&
           strcmp(x->as.call_.fn_binding->name->name, "tur-owned-param-own") == 0;
}
static bool ovx_mention_visit(const Expr *ch, void *ud);
static void ovx_mention(OvxMention *m, const Expr *x) {
    if (!x || m->hit) return;
    /* (the call's value is the callee's: it owns what it holds of the
     * argument, and is no view of it) */
    if (x == m->c->call) return;
    /* (nor does the guard of a callee's own frees read its parameter: the
     * emitter folds `(tur-owned-param-own p)` to a constant) */
    if (ovx_is_own_guard(x)) return;
    if (x->kind == EX_VAR) {
        const Binding *b = x->as.var.binding;
        if (!b || b->is_global || ovx_scalar(&b->type)) return;
        if (m->add) {
            if (m->ninner && ovx_in(m->inner, m->ninner, b)) return;
            if (!ovx_in(m->c->s, m->c->ns, b)) {
                if (m->c->ns == 128) { m->c->over = true; return; }
                m->c->s[m->c->ns++] = b;
            }
        } else if (b != m->c->renew && !ovx_in(m->c->ex, m->c->nex, b) &&
                   ovx_in(m->c->s, m->c->ns, b)) {
            m->hit = true;
        }
        return;
    }
    if (x->kind == EX_CLOSURE && x->as.closure_.closure) {
        const struct Closure *cl = x->as.closure_.closure;
        for (uint32_t i = 0; i < cl->n_captures; i++) {
            const Binding *b = cl->captures[i];
            if (!b || ovx_scalar(&b->type)) continue;
            if (m->add) {
                if (!ovx_in(m->c->s, m->c->ns, b)) {
                    if (m->c->ns == 128) { m->c->over = true; return; }
                    m->c->s[m->c->ns++] = b;
                }
            } else if (b != m->c->renew && !ovx_in(m->c->ex, m->c->nex, b) &&
                       ovx_in(m->c->s, m->c->ns, b)) {
                m->hit = true;
                return;
            }
        }
        return;
    }
    cps_visit_children(x, ovx_mention_visit, m);
}
static bool ovx_mention_visit(const Expr *ch, void *ud) {
    OvxMention *m = (OvxMention *)ud;
    ovx_mention(m, ch);
    return m->hit;
}
static bool ovx_reads(OvxCtx *c, const Expr *x) {
    OvxMention m = { c, false, false, NULL, 0 };
    ovx_mention(&m, x);
    return m.hit;
}

/* The locals `x` binds itself (its `let`s and `match` binders, not a
 * lambda's), into b[] (room `cap`); false when there are more. */
typedef struct { const Binding **b; uint32_t n, cap; bool over; } OvxInner;
static bool ovx_inner_visit(const Expr *ch, void *ud);
static void ovx_inner(OvxInner *u, const Expr *x) {
    if (!x || u->over) return;
    switch (x->kind) {
        case EX_CLOSURE: case EX_FN: case EX_FN_DEF:
            return;
        case EX_LET: case EX_LETREC:
            for (uint32_t i = 0; i < x->as.let_.n; i++) {
                if (u->n == u->cap) { u->over = true; return; }
                u->b[u->n++] = x->as.let_.bindings[i].binding;
            }
            break;
        case EX_MATCH:
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const MatchPattern *pt = &x->as.match_.arms[i].pattern;
                for (uint32_t j = 0; j < pt->n_bindings; j++) {
                    if (u->n == u->cap) { u->over = true; return; }
                    u->b[u->n++] = pt->bindings[j];
                }
                if (pt->is_var) {
                    if (u->n == u->cap) { u->over = true; return; }
                    u->b[u->n++] = pt->var_binding;
                }
            }
            break;
        default:
            break;
    }
    cps_visit_children(x, ovx_inner_visit, u);
}
static bool ovx_inner_visit(const Expr *ch, void *ud) {
    ovx_inner((OvxInner *)ud, ch);
    return ((OvxInner *)ud)->over;
}

/* `b` is bound to `src` after the call -- the argument's local took the
 * call's value (c->renew), or a loop's next turn binds it again, `(while ..
 * (let [t (mk 3) u (tl t)] (vec-push! vs (app u (mk i)))))`: when `src` reads
 * no view of what the callee was handed, neither does `b`.  (A `let` or
 * `match` binder is bound once per evaluation, and one bound before the call
 * in a loop's turn is met before it in the first turn.) */
static void ovx_renewed(OvxCtx *c, const Binding *b, const Expr *src) {
    if (!b || !c->passed || c->bad || ovx_in(c->ex, c->nex, b) || c->nex == 32)
        return;
    if (ovx_reads(c, src)) return;
    c->ex[c->nex++] = b;
}

/* The reads after the call: in evaluation order, a `while` around it twice
 * (its next turn reads what this one bound before the call). */
static void ovx_walk(OvxCtx *c, const Expr *x);
static bool ovx_walk_visit(const Expr *ch, void *ud) {
    OvxCtx *c = (OvxCtx *)ud;
    ovx_walk(c, ch);
    return c->bad;
}
static void ovx_walk(OvxCtx *c, const Expr *x) {
    if (!x || c->bad || ovx_is_own_guard(x)) return;
    if (x == c->call) {
        /* (its other arguments share the value with the callee -- and met
         * again, on a loop's next turn, so does the argument itself: `(let
         * [t (mk 3)] (while .. (sum (app t (mk 2)))))` hands the callee the
         * nodes the first turn's call took, unless the turn bound or renewed
         * it before the call) */
        for (uint32_t i = 0; i < x->as.call_.n_args && !c->bad; i++)
            if ((i != c->slot || c->passed) && ovx_reads(c, x->as.call_.args[i])) c->bad = true;
        if (x->as.call_.fn_expr && ovx_reads(c, x->as.call_.fn_expr)) c->bad = true;
        c->passed = true;
        return;
    }
    switch (x->kind) {
        case EX_VAR:
            if (c->passed && ovx_reads(c, x)) c->bad = true;
            return;
        case EX_CLOSURE:
            /* (a lambda may run after the call, whenever it was made) */
            if (ovx_reads(c, x)) c->bad = true;
            return;
        case EX_FN: case EX_FN_DEF:
            return;
        case EX_DEFER:
            if (ovx_reads(c, x->as.defer_.body)) c->bad = true;
            return;
        case EX_SET: {
            bool before = c->passed;
            ovx_walk(c, x->as.set_.value);
            if (!before && c->passed && !c->bad && c->argb && x->as.set_.target == c->argb &&
                ov_peel(x->as.set_.value) == c->call)
                c->renew = c->argb;
            return;
        }
        case EX_LET: case EX_LETREC:
            if (x->kind == EX_LET) {
                for (uint32_t i = 0; i < x->as.let_.n && !c->bad; i++) {
                    ovx_walk(c, x->as.let_.bindings[i].init);
                    ovx_renewed(c, x->as.let_.bindings[i].binding, x->as.let_.bindings[i].init);
                }
                ovx_walk(c, x->as.let_.body);
                return;
            }
            cps_visit_children(x, ovx_walk_visit, c);
            return;
        case EX_WHILE: {
            bool before = c->passed;
            cps_visit_children(x, ovx_walk_visit, c);
            if (!before && c->passed && !c->bad) cps_visit_children(x, ovx_walk_visit, c);
            return;
        }
        /* (the branches of an `if` or a `match` the call is in are not
         * after it) */
        case EX_IF: {
            ovx_walk(c, x->as.if_.cond);
            bool before = c->passed;
            ovx_walk(c, x->as.if_.then_);
            if (!before && c->passed) return;
            ovx_walk(c, x->as.if_.else_or_null);
            return;
        }
        case EX_MATCH: {
            ovx_walk(c, x->as.match_.scrutinee);
            for (uint32_t i = 0; c->passed && i < x->as.match_.n_arms; i++) {
                const MatchPattern *pt = &x->as.match_.arms[i].pattern;
                for (uint32_t j = 0; j < pt->n_bindings; j++)
                    ovx_renewed(c, pt->bindings[j], x->as.match_.scrutinee);
                if (pt->is_var) ovx_renewed(c, pt->var_binding, x->as.match_.scrutinee);
            }
            bool before = c->passed;
            for (uint32_t i = 0; i < x->as.match_.n_arms && !c->bad; i++) {
                ovx_walk(c, x->as.match_.arms[i].guard);
                ovx_walk(c, x->as.match_.arms[i].body);
                if (!before && c->passed) return;
            }
            return;
        }
        default:
            cps_visit_children(x, ovx_walk_visit, c);
            return;
    }
}

/* Is argument `slot` of the rebuild call `call` in the body `root` the
 * callee's alone? */
static bool ovx_exclusive(const Expr *root, const Expr *call, uint32_t slot) {
    const Expr *a = call->as.call_.args[slot];
    OvxCtx *c = (OvxCtx *)calloc(1, sizeof *c);
    if (!c) return false;
    bool ok = false;
    /* the locals the argument's value may be built of */
    {
        OvxMention m = { c, true, false, NULL, 0 };
        ovx_mention(&m, a);
    }
    if (c->over) goto done;
    if (c->ns == 0) { ok = true; goto done; }
    c->call = call;
    c->slot = slot;
    {
        const Expr *pa = ov_peel(a);
        c->argb = (pa && pa->kind == EX_VAR) ? pa->as.var.binding : NULL;
    }
    ovx_collect(c, root);
    if (c->over) goto done;
    /* the siblings of a binder it is: the other binders of that match arm */
    for (uint32_t i = 0; i < c->ns; i++)
        for (uint32_t d = 0; d < c->nd; d++) {
            if (c->defs[d].b != c->s[i] || c->defs[d].k != OVX_BINDER) continue;
            for (uint32_t e = 0; e < c->nd; e++)
                if (c->defs[e].pat == c->defs[d].pat && c->defs[e].b != c->s[i] &&
                    !ovx_in(c->x, c->nx, c->defs[e].b)) {
                    if (c->nx == 32) goto done;
                    c->x[c->nx++] = c->defs[e].b;
                }
        }
    /* ...but not one the value may be built of as well */
    for (uint32_t i = 0; i < c->nx;)
        if (ovx_in(c->s, c->ns, c->x[i])) c->x[i] = c->x[--c->nx];
        else i++;
    /* ancestors: what each was taken out of, or bound to */
    for (uint32_t i = 0; i < c->ns && !c->over; i++)
        for (uint32_t d = 0; d < c->nd && !c->over; d++)
            if (c->defs[d].b == c->s[i]) {
                const Binding *inb[64];
                OvxInner u = { inb, 0, 64, false };
                ovx_inner(&u, c->defs[d].src);
                OvxMention m = { c, true, false, u.over ? NULL : inb, u.over ? 0 : u.n };
                ovx_mention(&m, c->defs[d].src);
            }
    /* views: what is taken out of, or bound over, any of those */
    for (bool grew = true; grew && !c->over;) {
        grew = false;
        for (uint32_t d = 0; d < c->nd && !c->over; d++) {
            const Binding *b = c->defs[d].b;
            if (ovx_scalar(&b->type) || ovx_in(c->s, c->ns, b) || ovx_in(c->x, c->nx, b))
                continue;
            if (!ovx_reads(c, c->defs[d].src)) continue;
            if (c->ns == 128) { c->over = true; break; }
            c->s[c->ns++] = b;
            grew = true;
        }
    }
    if (c->over) goto done;
    ovx_walk(c, root);
    ok = c->passed && !c->bad;
done:
    free(c->defs);
    free(c);
    return ok;
}

/* Every rebuild call in `x`, whose enclosing function body is `root`. */
static void ovx_scan(const Expr *root, const Expr *x);
typedef struct { const Expr *root; } OvxScan;
static bool ovx_scan_visit(const Expr *ch, void *ud) {
    ovx_scan(((OvxScan *)ud)->root, ch);
    return false;
}
static void ovx_scan(const Expr *root, const Expr *x) {
    if (!x) return;
    switch (x->kind) {
        case EX_CLOSURE:
            if (x->as.closure_.closure && x->as.closure_.closure->fn)
                ovx_scan(x->as.closure_.closure->fn->body, x->as.closure_.closure->fn->body);
            return;
        case EX_FN:
            if (x->as.fn_.fn) ovx_scan(x->as.fn_.fn->body, x->as.fn_.fn->body);
            return;
        case EX_FN_DEF:
            if (x->as.fn_def_.fn) ovx_scan(x->as.fn_def_.fn->body, x->as.fn_def_.fn->body);
            return;
        case EX_DEFMODULE:
            if (x->as.defmodule_.mod)
                for (uint32_t j = 0; j < x->as.defmodule_.mod->n_body; j++)
                    ovx_scan(x->as.defmodule_.mod->body[j], x->as.defmodule_.mod->body[j]);
            return;
        case EX_CALL: {
            const Binding *fb = (!x->as.call_.fn_expr && !x->as.call_.ctor &&
                                 call_dispatch_is_static(x))
                                    ? x->as.call_.fn_binding : NULL;
            uint32_t m = ov_own_mask(fb);
            /* (and any deep sum the callee may take over: its parameter is
             * owned where every caller's argument is, and it may hand that on
             * to a rebuild slot -- `(f t r)` with `(defn f [a r] .. (app a
             * (Nil)) .. (sum r))` and `r` a view of `t`) */
            for (uint32_t i = 0; fb && !fb->body_is_inline_c && i < x->as.call_.n_args && i < 32;
                 i++) {
                const Expr *a = x->as.call_.args[i];
                if (a && ov_dsum_def(&a->type) && !elab_owned_param_lent_dsum(fb, i, &a->type))
                    m |= 1u << i;
            }
            for (uint32_t i = 0; m && i < x->as.call_.n_args && i < 32; i++) {
                if (!(m & (1u << i))) continue;
                Expr *a = x->as.call_.args[i];
                const Expr *pa = ov_peel(a);
                /* (a global's read is owned_place_rebuild_finalize's) */
                if (pa && pa->kind == EX_VAR && pa->as.var.binding &&
                    pa->as.var.binding->is_global)
                    continue;
                if (!ovx_exclusive(root, x, i)) {
                    a->owned_not_exclusive = true;
                    ((Expr *)pa)->owned_not_exclusive = true;
                }
            }
            break;
        }
        default:
            break;
    }
    OvxScan u = { root };
    cps_visit_children(x, ovx_scan_visit, &u);
}

void owned_rebuild_exclusive_finalize(Expr *program) {
    if (!g_opt_owned_containers || !program) return;
    if (program->kind == EX_PROGRAM) {
        for (uint32_t k = 0; k < program->as.program.n; k++)
            ovx_scan(program->as.program.items[k], program->as.program.items[k]);
    } else {
        ovx_scan(program, program);
    }
}

/* owned-signatures-spike-plan: under --enable=owned-sig a `^thread-local`
 * global of a type that pass tracks owns its value as any global does (a
 * `set!` frees the one it replaces), so a thread's last value is freed when
 * the thread exits, through the hooks the place machinery above feeds the
 * emitter.  Which: 1 a container or an optional container (by descriptor);
 * 3 a by-value struct (its container fields, leaf by leaf).  0 none --
 * closures, rc handles and boxes a plain copy shares are never freed here. */
static int osig_field_kind(const AdtDef *sd, uint32_t fi, int depth);
static const AdtDef *osig_struct_def(const Type *t);
bool osig_global_kept(const Binding *g);   /* elab_ownsig.c */
static int osig_tl_exit_class(const Binding *b) {
    if (!g_opt_owned_sig || !b || !b->is_global || !b->is_thread_local || !b->is_mut)
        return 0;
    /* (a value the spike's pass saw handed on -- a view of the global a
     * lambda in a shared global captured -- outlives the thread: not freed
     * at its exit, and the pass says so with TUR-W0728) */
    if (osig_global_kept(b)) return 0;
    bool sflag = g_opt_owned_containers;
    g_opt_owned_containers = true;
    int cls = 0;
    OvKind k = OC_NONE;
    bool cl = false;
    if (ov_optc_inner(&b->type, NULL)) cls = 1;
    else if (ov_drop_eligible(&b->type, &k, &cl) && k != OC_NONE && !cl) cls = 1;
    else if (osig_struct_def(&b->type)) cls = 3;
    g_opt_owned_containers = sflag;
    return cls;
}

/* owned-signatures-spike-plan (TUR-W0728): does the thread-exit free above
 * free everything a value of `b`'s type owns?  A container or an optional
 * container; a by-value struct whose every owned field is one of those, or
 * an inline struct of the same kind, none behind a box (the leaves
 * owned_place_exit_leaf frees).  Anything else -- a function value, a sum,
 * a box -- is lost with the thread. */
static bool osig_tl_struct_frees_all(const AdtDef *sd, int depth) {
    if (!sd || !sd->ctors[0] || depth > 6) return false;
    for (uint32_t fi = 0; fi < sd->ctors[0]->n_fields; fi++) {
        int fk = osig_field_kind(sd, fi, depth);
        if (!fk) continue;
        if (ov_field_boxed(sd, fi)) return false;
        if (fk == 1 || fk == 3) continue;
        const Type *ft = sd->ctors[0]->fields[fi].full_type;
        const AdtDef *nd = (fk == 4 && ft) ? ov_byval_struct(ft) : NULL;
        if (nd && nd != sd && osig_tl_struct_frees_all(nd, depth + 1)) continue;
        return false;
    }
    return true;
}
bool osig_tl_exit_frees_all(const Binding *b) {
    int cls = osig_tl_exit_class(b);
    if (cls == 1) return true;
    if (cls != 3) return false;
    bool sflag = g_opt_owned_containers;
    g_opt_owned_containers = true;
    bool ok = osig_tl_struct_frees_all(ov_byval_struct(&b->type), 0);
    g_opt_owned_containers = sflag;
    return ok;
}

int64_t owned_place_exit_desc(const Binding *b) {
    if (osig_tl_exit_class(b) == 1) {
        bool sflag = g_opt_owned_containers;
        g_opt_owned_containers = true;
        Type in;
        int64_t d = ov_optc_inner(&b->type, &in) ? ov_container_desc(&in, 0)
                                                 : ov_container_desc(&b->type, 0);
        g_opt_owned_containers = sflag;
        return d;
    }
    return 0;
}

/* A fresh compile starts with no places (a REPL turn keeps its session's)
 * -- and none of the last compile's glue types or noted nodes, whose memory
 * that compile's arena took with it: the cc path a failed `tur jit`
 * compile falls back to is a second compile in the same process. */
static void ov_reset_fsrc_parts(void);
void elab_owned_reset_places(void) {
    g_ov_glue_n = 0;
    g_ov_rb_n = 0;
    g_ov_rb_nsites = 0;
    g_ov_mvset_n = 0;
    ov_reset_fsrc_parts();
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

/* Is `t` a Vec, MutableMap or Map of closures (freed with it)? */
static bool ov_type_elem_closures(const Type *t) {
    if (!t) return false;
    Type val, key;
    memset(&val, 0, sizeof val);
    memset(&key, 0, sizeof key);
    OvKind k = ov_container_kind(t, &val, &key);
    return (k == OC_VEC || k == OC_MUTMAP || k == OC_MAP) && ov_owning_type(&val);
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

/* struct-sum-field-handed-out-leaks: is `b` the container binder of `arm`
 * -- a constructor pattern whose every other part owns nothing -- so that
 * handing `b` on hands on all the arm's payload holds? */
static bool ov_arm_sole_container_binder(const MatchArm *arm, const Binding *b) {
    const MatchPattern *pt = arm ? &arm->pattern : NULL;
    if (!pt || !b || !pt->ctor || pt->is_var || !ov_is_container(&b->type) ||
        pt->n_bindings != pt->ctor->n_fields)
        return false;
    bool found = false;
    for (uint32_t j = 0; j < pt->n_bindings; j++) {
        const Binding *pj = pt->bindings[j];
        if (pj == b) {
            if (found) return false;
            found = true;
            continue;
        }
        if (!pj || !ov_owns_nothing(pj->type, 0)) return false;
    }
    return found;
}

/* ...and the `match` under `root` (outside the lambdas it writes) with the
 * arm that binds `b`, when `b` is such a binder of a match on an optional
 * container or carrier sum of containers. */
typedef struct {
    const Binding  *b;
    const Expr     *m;
    const MatchArm *arm;
} OvBinderMatch;
static bool ov_binder_match_visit(const Expr *c, void *ud) {
    OvBinderMatch *u = (OvBinderMatch *)ud;
    if (c->kind == EX_FN || c->kind == EX_FN_DEF || c->kind == EX_CLOSURE) return false;
    if (c->kind == EX_MATCH) {
        for (uint32_t a = 0; a < c->as.match_.n_arms; a++) {
            const MatchPattern *pt = &c->as.match_.arms[a].pattern;
            for (uint32_t j = 0; pt->bindings && j < pt->n_bindings; j++)
                if (pt->bindings[j] == u->b) {
                    u->m = c;
                    u->arm = &c->as.match_.arms[a];
                    return true;
                }
        }
    }
    return cps_visit_children(c, ov_binder_match_visit, ud);
}
static const Expr *ov_sum_binder_scrutinee(const Expr *root, const Expr *y) {
    y = ov_peel(y);
    if (!root || !y || y->kind != EX_VAR || !y->as.var.binding) return NULL;
    OvBinderMatch u = { y->as.var.binding, NULL, NULL };
    (void)ov_binder_match_visit(root, &u);
    if (!u.m || u.m->as.match_.non_exhaustive ||
        !ov_arm_sole_container_binder(u.arm, y->as.var.binding))
        return NULL;
    const Expr *sc = ov_peel(u.m->as.match_.scrutinee);
    if (!sc || !(ov_optc_inner(&sc->type, NULL) || ov_csum_def(&sc->type))) return NULL;
    return sc;
}

/* The container local of the `let` `x` that the leaf `y` is: a binder of
 * `y`'s type in an arm of a `match` on a view of that local, `(match (wrap
 * v) (Ok es) es ..)` (ov_wrap_view_call).  Its index, or x's n. */
static uint32_t ov_view_binder_local(const Expr *x, const Expr *root, const Expr *y) {
    y = ov_peel(y);
    if (!root || !y || y->kind != EX_VAR || !y->as.var.binding) return x->as.let_.n;
    OvBinderMatch u = { y->as.var.binding, NULL, NULL };
    (void)ov_binder_match_visit(root, &u);
    if (!u.m || u.m->as.match_.non_exhaustive) return x->as.let_.n;
    for (uint32_t j = 0; j < x->as.let_.n; j++) {
        const Binding *lb = x->as.let_.bindings[j].binding;
        if (!lb || !ov_is_container(&lb->type) || !type_eq(lb->type, y->as.var.binding->type))
            continue;
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.v = lb;
        if (ov_wrap_view_call(&w, u.m->as.match_.scrutinee, false) >= 0) return j;
    }
    return x->as.let_.n;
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
    /* (a `return` of the whole struct local hands the field on with it,
     * `(when d (return o))` -- only where the field is dropped per path,
     * never by a scope-exit drop the `return` would run: ov_sv_cond_handoff) */
    bool           whole;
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
            bool whole = r->whole && in && in->kind == EX_VAR && r->w->sv &&
                         in->as.var.binding == r->w->sv;
            if (in && (al || whole || ov_is_v_var(r->w, in))) {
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
    if (osig_tl_exit_class(b) == 3) {
        /* (the spike: the containers, and the optional containers, its free
         * of the struct frees -- a field the struct owns, at any depth of
         * inline structs; nothing else) */
        bool sflag = g_opt_owned_containers;
        g_opt_owned_containers = true;
        bool more = false;
        const AdtDef *sd = ov_byval_struct(&b->type);
        OvLeaf ls2[OV_MAX_LEAVES];
        uint32_t nl2 = sd ? ov_struct_leaves(sd, ls2) : 0;
        if (nl2 < OV_MAX_LEAVES && i < nl2) {
            const OvLeaf *l2 = &ls2[i];
            more = true;
            bool ok = !l2->cl && !l2->csum && l2->type && l2->n >= 1 && l2->n <= 4 &&
                      osig_field_kind(sd, l2->idx[0], 0) != 0 &&
                      osig_field_kind(sd, l2->idx[0], 0) != 5;
            const AdtDef *d2 = sd;
            for (uint32_t s2 = 0; ok && s2 < l2->n; s2++) {
                if (!d2 || l2->idx[s2] >= d2->ctors[0]->n_fields ||
                    !d2->ctors[0]->fields[l2->idx[s2]].name || ov_field_boxed(d2, l2->idx[s2])) {
                    ok = false;
                    break;
                }
                names[s2] = d2->ctors[0]->fields[l2->idx[s2]].name;
                thru[s2] = NULL;
                if (s2 + 1 < l2->n) d2 = ov_field_part(d2, l2->idx[s2], 1);
            }
            if (ok) {
                Type in;
                if (l2->opt) *desc = ov_optc_inner(l2->type, &in) ? ov_container_desc(&in, 0) : 0;
                else *desc = ov_container_desc(l2->type, 0);
                if (*desc) *n = l2->n;
            }
        }
        g_opt_owned_containers = sflag;
        return more;
    }
    return false;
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

/* R2's two orders: a use that does not lend the global, and a `set!` of it.
 * Whichever is met second is refused -- each such use at its own place, so
 * one compile names them all. */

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
        case EX_VAR:
            return false;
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

/* The handed `^mut` optional-container local whose `let` body
 * ov_optc_fresh is walking (a value leaf reading it is fresh), or NULL. */
static const Binding *g_ov_optc_hand_b;
static bool ov_optc_fresh(const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 8) return false;
    if (g_ov_optc_hand_b && x->kind == EX_VAR && x->as.var.binding == g_ov_optc_hand_b)
        return true;
    /* (P5: an optional container parameter a builder's value holds, taken
     * for fresh while ov_struct_param_mask decides it) */
    if (g_ov_fresh_optc && x->kind == EX_VAR && ov_fresh_param(x->as.var.binding)) return true;
    switch (x->kind) {
        case EX_CALL:
            if (!x->as.call_.ctor) {
                /* P5: a call of a function that builds the optional
                 * container it returns on every path. */
                const Binding *fb = (!x->as.call_.fn_expr && call_dispatch_is_static(x))
                                        ? x->as.call_.fn_binding : NULL;
                /* P7: a take of one a container owned (vec-pop!). */
                if (fb && fb->is_global && ov_take_op_name(ov_fn_name(fb)) &&
                    ov_optc_elem(&x->type, NULL))
                    return true;
                if (fb && fb->owned_returns_fresh_sum && ov_optc_inner(&x->type, NULL))
                    return true;
                /* (...or one it builds over the containers it is handed, each
                 * fresh here: owned_wrap_param_mask) */
                if (fb && ov_optc_inner(&x->type, NULL) && ov_wrap_args_fresh(x, fb))
                    return true;
                /* `(some (vec-of 1 2))`: the constructor's own call. */
                if (!ov_construct_wrapper_ctor(fb)) return false;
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
            if (ov_let_wrap_tail_fresh(x, d)) return true;
            /* The interpreter's shape: `(Some C)`'s argument bound by the
             * `let` around it. */
            const Expr *b = ov_peel(x->as.let_.body);
            if (b && b->kind == EX_CALL && ov_call_ctor(b) && b->as.call_.n_args == 1) {
                const Expr *av = ov_peel(b->as.call_.args[0]);
                for (uint32_t j = 0; av && av->kind == EX_VAR && j < x->as.let_.n; j++)
                    if (x->as.let_.bindings[j].binding == av->as.var.binding)
                        return ov_fresh(x->as.let_.bindings[j].init, 0);
            }
            if (x->kind == EX_LET && ov_let_leaves_fresh(x, d, true)) return true;
            /* P5: the `let`'s value is one of its own locals -- `(let [w
             * (Some (vec-of 1 2))] w)` -- bound to a fresh optional
             * container that no later binding names: what it hands out is
             * that value, which nothing else holds.  (A function whose body
             * is this shape returned an owner its callers never dropped.) */
            /* (a `^mut` one whose scope ov_mut_optc_local handed it on --
             * `(let [^mut o ..] (set! o (some ..)) (if d o (none)))`: the rest
             * of the scope only lends it and each `set!` freed what it
             * replaced, so a value leaf that reads it hands on a fresh one) */
            if (x->kind == EX_LET) {
                for (uint32_t j = 0; j < x->as.let_.n; j++) {
                    const Binding *lb = x->as.let_.bindings[j].binding;
                    continue;
                    const Binding *sv = g_ov_optc_hand_b;
                    g_ov_optc_hand_b = lb;
                    bool ok = ov_optc_fresh(x->as.let_.body, d + 1);
                    g_ov_optc_hand_b = sv;
                    if (ok) return true;
                }
            }
            if (b && b->kind == EX_VAR && b->as.var.binding && x->kind == EX_LET) {
                for (uint32_t j = 0; j < x->as.let_.n; j++) {
                    const Binding *lb = x->as.let_.bindings[j].binding;
                    if (lb != b->as.var.binding) continue;
                    if (lb->is_mut || lb->is_mut_cell ||
                        !ov_optc_fresh(x->as.let_.bindings[j].init, d + 1))
                        return false;
                    for (uint32_t k = j + 1; k < x->as.let_.n; k++)
                        if (ov_names_b(lb, x->as.let_.bindings[k].init, false))
                            return false;
                    return true;
                }
            }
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
/* owned-sig: an opaque newtype is its int64 handle, and the pass tracks
 * none -- so a sum that holds one beside a container, `(Result (Vec cstr)
 * IoError)`, frees the container and leaves the handle to whoever freed it
 * before.  (Not under owned-containers, which reads such a sum as nobody's.) */
static bool ov_osig_opaque_word(const Type *t) {
    return g_opt_owned_sig && t && t->kind == TY_ADT && t->as.adt_.def && t->as.adt_.def->is_opaque;
}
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
            if (!scalar && ov_osig_opaque_word(&ft)) scalar = true;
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

/* P7: a by-value sum that holds containers -- `(Result (Vec int) cstr)`, a
 * generic by-value defdata of one -- beside scalars, plain structs and
 * closures (ov_csum_def), not a node.  An element of one is a box (the
 * container's) holding the sum, as a glued sum's is: the container frees the
 * live constructor's containers by their descriptors, its closures and its
 * payload boxes through the program's glue for the type (kind 5), then the
 * box.  A match on a read of one binds views of its containers
 * (ov_match_on_node).  (A struct of containers in one is left out: its
 * leaves would need the glue's struct walk.) */
static bool ov_vcsum_elem(const Type *t) {
    if (!t || ov_csum_is_node(t) || !ov_csum_def(t) || ov_glued_sum(t)) return false;
    Type args[16];
    uint8_t n = 0;
    const AdtDef *def = ov_csum_head(t, args, &n);
    if (!def || def->is_self_recursive) return false;
    bool cont = false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        if (!c) return false;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            if (f->drop_inner_def || !f->full_type) {
                if (!f->full_type && !f->drop_inner_def && !f->erased_adt &&
                    ov_scalar_kind(f->kind))
                    continue;
                return false;
            }
            Type ft = ov_csum_field_type(t, c, fi);
            bool ok = true;
            if (ov_csum_type_cstruct(&ft))
                ok = false;
            else if (ov_csum_type_container(&ft)) {
                if (ov_is_container(&ft) && ov_container_desc(&ft, 1)) cont = true;
                else ok = false;
            }
            free_struct_app_type(ft);
            if (!ok) return false;
        }
    }
    return cont;
}
/* (For the emitter: the glue at `i` is one -- and the descriptor a container
 * field `ft` of it is freed by.) */
bool elab_owned_glue_is_vcsum(int i) {
    return i >= 0 && i < g_ov_glue_n && ov_vcsum_elem(&g_ov_glue_types[i]);
}
bool elab_owned_type_is_vcsum(const Type *t) { return ov_vcsum_elem(t); }
int64_t elab_owned_vcsum_field_desc(const Type *ft) {
    return (ft && ov_csum_type_container(ft) && ov_is_container(ft)) ? ov_container_desc(ft, 1)
                                                                       : 0;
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
    /* (A node of containers and closures, an element's -- ov_dsum_clo_elem:
     * its local is freed whole by its glue, the closures with the rest,
     * ov_csum_free_named.  The base compiler frees none of it; a by-value
     * sum's closures are the base drop's.) */
    if (ov_dsum_clo_elem(t)) return true;
    /* (A closure beside a container, `(Result (Vec int) (fn [int] int))`:
     * the base compiler's drop of a fresh by-value sum local releases its
     * closures (let_binding_sum_closure_freeable), so the local's free binds
     * them `_` and frees the containers alone -- each half one owner.) */
    bool clo = false, cont = false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            Type ft = ov_csum_field_type(t, c, fi);
            bool fcl = !ov_csum_is_node(t) && ov_csum_type_closure(&ft);
            bool fct = ov_csum_type_container(&ft) || ov_csum_local_cstruct(t, def, &ft);
            bool ok = fcl || fct || ov_scalar_kind(ft.kind) || ov_osig_opaque_word(&ft) ||
                      (ov_csum_type_plain_struct(&ft) && !ov_csum_field_boxed(t, def, &ft));
            free_struct_app_type(ft);
            if (!ok) return false;
            clo |= fcl;
            cont |= fct;
        }
    }
    return !clo || cont;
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

/* fn-param-boxed-into-returned-holder-kept: while a carrier-sum function's
 * freshness is stamped (owned_returns_fresh_sum), a constructor argument that
 * re-packs one of its own closure parameters, `(defn mk [f] (B f))`, is a
 * fresh value too.  EX_POLY_TO_FAT mints a heap { shim, fn, env } box there
 * whose drop frees the box alone -- the env stays the caller's, unless the
 * caller hands a lambda written at the call over to it (__tur_polybox_adopt)
 * or the parameter is consumed (owns_env) -- so a place that frees it frees
 * nothing another owner frees.  Not a stack box. */
static bool ov_csum_param_box(const Expr *a) {
    while (a && a->kind == EX_ASCRIBE) a = a->as.ascribe_.inner;
    if (!a || a->kind != EX_POLY_TO_FAT || a->as.poly_to_fat_.stack_ok) return false;
    const Expr *in = a->as.poly_to_fat_.inner;
    while (in && in->kind == EX_ASCRIBE) in = in->as.ascribe_.inner;
    const Binding *p = (in && in->kind == EX_VAR) ? in->as.var.binding : NULL;
    return p && p->is_param && !p->is_mut && !p->is_global &&
           (p->is_poly_fn || p->type.kind == TY_FN);
}

/* ...a fresh closure: a lambda written here, a named function (each use
 * mints its own handle), or a call that returns a new one. */
static bool ov_csum_arg_fresh_fn(const Expr *a, const Expr *lt) {
    if (g_ov_csum_param_box_fresh && !lt && ov_csum_param_box(a)) return true;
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
    const CtorDef *cd = ov_call_ctor(c);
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
            if (!b || b->kind != EX_CALL || !ov_call_ctor(b)) break;
            if (L->n_ctor == 16) { L->bad = true; return; }
            L->lt[L->n_ctor] = x;
            L->ctor[L->n_ctor++] = b;
            return;
        }
        case EX_CALL:
            /* (a constructor, or a `^construct` wrapper's call) */
            if (!ov_call_ctor(x)) break;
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
/* P5: is `y` -- a leaf of the `let` `x`'s value, or a `return`'s -- a read of
 * the optional-container (`optc`) or sum-of-containers field of a struct
 * local of `x`, `(.r h)`?  Its binding's index and the field, then. */
static bool ov_let_sum_field_read(const Expr *x, const Expr *y, bool optc, uint32_t *bi,
                                  uint32_t *fi) {
    y = ov_peel(y);
    if (!x || x->kind != EX_LET || elab_let_is_ctl_hoist(x) || !y || y->kind != EX_GET_FIELD)
        return false;
    const Expr *sv = ov_peel(y->as.get_field_.struct_expr);
    const Binding *u = sv && sv->kind == EX_VAR ? sv->as.var.binding : NULL;
    const AdtDef *def = u ? ov_byval_struct(&u->type) : NULL;
    if (!def || u->is_param || u->is_global || u->is_mut || u->is_mut_cell || u->is_borrow)
        return false;
    uint32_t f = y->as.get_field_.field_idx;
    if (optc ? !ov_cstruct_optc_field(def, f) : !ov_cstruct_vsum_field(def, f, NULL)) return false;
    for (uint32_t j = 0; j < x->as.let_.n; j++)
        if (x->as.let_.bindings[j].binding == u) {
            *bi = j;
            *fi = f;
            return true;
        }
    return false;
}

/* ...and does that local own the field fresh -- its constructor's argument
 * there fresh, or the whole struct built fresh -- and the rest of the `let`
 * only lend it: the leaves and `return`s `hand` hand it on, the paths that do
 * not drop it (ov_sv_cond_handoff, which the walk takes as given)? */
static bool ov_let_sum_field_owned(const Expr *x, uint32_t bi, uint32_t fi, bool optc,
                                   const Expr *const *hand, uint32_t nh,
                                   const Expr *const *drops, uint32_t nd, bool value_free,
                                   int d) {
    const Binding *lb = x->as.let_.bindings[bi].binding;
    const AdtDef *def = lb ? ov_byval_struct(&lb->type) : NULL;
    if (!def || ov_def_has_nested_container(def)) return false;
    const Expr *init = x->as.let_.bindings[bi].init;
    const Expr *hoist;
    const Expr *c = ov_unhoist_ctor(init, &hoist);
    if (c && c->kind == EX_CALL && !c->as.call_.fn_expr && c->as.call_.ctor == def->ctors[0] &&
        c->as.call_.n_args == def->ctors[0]->n_fields && fi < c->as.call_.n_args) {
        const Expr *a = ov_unhoist_arg(hoist, c->as.call_.args[fi]);
        if (optc ? !ov_optc_fresh(a, d + 1) : !ov_csum_fresh(a, d + 1)) return false;
    } else if ((c && c->kind == EX_CALL && c->as.call_.ctor) || !ov_struct_whole_fresh(init, def, 0)) {
        return false;
    }
    const Expr *later[64];
    uint32_t nl = 0;
    for (uint32_t j = bi + 1; j < x->as.let_.n; j++) {
        if (nl == 64) return false;
        later[nl++] = x->as.let_.bindings[j].init;
    }
    OvWalk w;
    memset(&w, 0, sizeof w);
    w.sv = lb;
    w.sfield = fi;
    w.sv_own_drops = true;
    for (uint32_t q = 0; q < nh; q++) {
        if (w.n_exempt == OV_MAX_ALIAS) return false;
        w.exempt[w.n_exempt++] = hand[q];
    }
    for (uint32_t q = 0; q < nd; q++)
        if (ov_drop_captures(drops[q], lb)) {
            if (w.n_exempt == OV_MAX_ALIAS) return false;
            w.exempt[w.n_exempt++] = drops[q];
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
    bool ok = ov_scope_walk(&w, later, nl, x->as.let_.body, value_free, &freed);
    g_ov_tent = st;
    g_ov_later_lb = sll;
    g_ov_later_n = sln;
    return ok && !freed && !w.n_sets;
}

/* P5: an early `return` of such a field, `(when d (return (.r h)))`: the
 * sum-field analogue of ov_field_returned_fresh. */
static bool ov_sum_field_returned_fresh(const Expr *root, const Expr *ret, bool optc) {
    if (!root || !ret || ret->kind != EX_RETURN || !ret->as.return_.value) return false;
    bool own = false;
    const Expr *rv = ov_peel_identity(ov_ret_drop_inner(ov_peel(ret->as.return_.value), NULL,
                                                        &own));
    const Expr *sv = rv && rv->kind == EX_GET_FIELD ? ov_peel(rv->as.get_field_.struct_expr)
                                                    : NULL;
    if (!sv || sv->kind != EX_VAR || !sv->as.var.binding) return false;
    OvFindLet f = { sv->as.var.binding, NULL, 0 };
    (void)ov_find_let_visit(root, &f);
    uint32_t bi, fi;
    if (!f.let || !ov_let_sum_field_read(f.let, rv, optc, &bi, &fi) || bi != f.i) return false;
    return ov_let_sum_field_owned(f.let, bi, fi, optc, NULL, 0, NULL, 0, true, 0);
}

/* The container local of the `let` `x` that the leaf `y` is a view of --
 * a call that wraps it on one path (ov_wrap_view_call), or a later local of
 * `x` bound to one, or the drop side's guard around either -- with the call's
 * other wrapped arguments fresh.  Its index, or x's n. */
static uint32_t ov_view_leaf_local(const Expr *x, const Expr *y, int d) {
    const Expr *c = ov_wrap_tail_call(y);
    uint32_t lim = x->as.let_.n;
    if (c && c->kind == EX_VAR) {
        const Binding *rb = c->as.var.binding;
        c = NULL;
        for (uint32_t j = 0; rb && j < x->as.let_.n; j++)
            if (x->as.let_.bindings[j].binding == rb) {
                if (!rb->is_mut && !rb->is_mut_cell) {
                    c = ov_peel(x->as.let_.bindings[j].init);
                    lim = j;
                }
                break;
            }
    }
    if (!c || c->kind != EX_CALL) return x->as.let_.n;
    for (uint32_t j = 0; j < lim; j++) {
        const Binding *lb = x->as.let_.bindings[j].binding;
        if (!lb || !ov_is_container(&lb->type)) continue;
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.v = lb;
        int hj = ov_wrap_view_call(&w, c, false);
        if (hj < 0) continue;
        const Binding *fb = c->as.call_.fn_binding;
        for (uint32_t i = 0; i < c->as.call_.n_args && i < 32; i++)
            if ((int)i != hj && (fb->owned_wrap_param_mask & (1u << i)) &&
                !ov_fresh(c->as.call_.args[i], d + 1))
                return x->as.let_.n;
        return j;
    }
    return x->as.let_.n;
}

static bool ov_let_leaves_fresh(const Expr *x, int d, bool optc) {
    if (!x || x->kind != EX_LET || d > 8) return false;
    OvLeaves L;
    memset(&L, 0, sizeof L);
    ov_leaves(&L, x->as.let_.body, false, d);
    if (L.bad || L.n_ctor + L.n_other == 0) return false;
    /* (a leaf that reads the sum field of a struct local of this `let`,
     * `(if c (.r h) (mk 1))`, hands that field on: below) */
    const Expr *sargs[OV_MAX_ALIAS];
    uint32_t sbix[OV_MAX_ALIAS], sfi[OV_MAX_ALIAS];
    uint32_t ns = 0;
    /* (a view of a container local of this `let`, `(validate v)` or `r`
     * bound to it, which its scope frees under a guard on the leaf's value
     * and drops on the other leaves: ov_cond_handoff) */
    const Expr *vargs[OV_MAX_ALIAS];
    uint32_t vbix[OV_MAX_ALIAS];
    uint32_t nv = 0;
    for (uint32_t i = 0; i < L.n_other; i++) {
        if (optc ? ov_optc_fresh(L.other[i], d + 1) : ov_csum_fresh(L.other[i], d + 1)) continue;
        {
            uint32_t vb = ov_view_leaf_local(x, L.other[i], d);
            if (vb < x->as.let_.n) {
                if (nv == OV_MAX_ALIAS) return false;
                vargs[nv] = L.other[i];
                vbix[nv++] = vb;
                continue;
            }
        }
        /* (a local of this `let` its scope hands to this leaf and drops on
         * the others, `(if (ok? r) r (Err "none"))`: ov_cond_handoff) */
        {
            bool own = false;
            if (own) continue;
        }
        if (ns == OV_MAX_ALIAS ||
            !ov_let_sum_field_read(x, L.other[i], optc, &sbix[ns], &sfi[ns]))
            return false;
        sargs[ns++] = L.other[i];
    }
    for (uint32_t k = 0; k < ns; k++) {
        bool seen = false;
        for (uint32_t q = 0; q < k && !seen; q++) seen = sbix[q] == sbix[k] && sfi[q] == sfi[k];
        if (seen) continue;
        const Expr *hand[OV_MAX_ALIAS];
        uint32_t nh = 0;
        for (uint32_t q = k; q < ns; q++)
            if (sbix[q] == sbix[k] && sfi[q] == sfi[k]) hand[nh++] = sargs[q];
        if (!ov_let_sum_field_owned(x, sbix[k], sfi[k], optc, hand, nh, L.drops, L.n_drops,
                                    false, d))
            return false;
    }
    for (uint32_t k = 0; k < nv; k++) {
        bool seen = false;
        for (uint32_t q = 0; q < k && !seen; q++) seen = vbix[q] == vbix[k];
        if (seen) continue;
        uint32_t bi = vbix[k];
        const Binding *lb = x->as.let_.bindings[bi].binding;
        if (!ov_fresh(x->as.let_.bindings[bi].init, d + 1)) return false;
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
        for (uint32_t q = k; q < nv; q++)
            if (vbix[q] == bi) w.exempt[w.n_exempt++] = vargs[q];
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
        if (!ok || freed || w.n_sets) return false;
    }
    /* The constructor arguments that are this let's locals, and which. */
    const Expr *args[OV_MAX_ALIAS];
    uint32_t bix[OV_MAX_ALIAS];
    uint32_t na = 0;
    for (uint32_t c = 0; c < L.n_ctor; c++) {
        const Expr *call = L.ctor[c], *lt = L.lt[c];
        const CtorDef *cd = ov_call_ctor(call);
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
static uint32_t ov_view_binder_local(const Expr *x, const Expr *root, const Expr *y);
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
    /* (the leaves that are a binder of a struct local's sum field) */
    const Expr *bargs[OV_MAX_ALIAS];
    uint32_t bbix[OV_MAX_ALIAS], bfi[OV_MAX_ALIAS];
    bool bopt[OV_MAX_ALIAS];
    uint32_t nb = 0;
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
            /* (the payload of an optional container local of this `let`,
             * `(unwrap o)`, which its scope hands to this leaf and drops on
             * the others: ov_payload_hand_leaf, ov_cond_handoff) */
            if (!ych && y->kind == EX_CALL) {
                const Expr *pv = ov_payload_take_var(y);
                const Binding *pb = pv ? pv->as.var.binding : NULL;
                bool own = false;
                if (own && ov_payload_hand_leaf(y, pb)) continue;
            }
            /* (a binder of a view of a container local of this `let`,
             * `(match (wrap v) (Ok es) es ..)`, is that local: its scope
             * hands it to this leaf and drops it on the others --
             * ov_hand_leaves, ov_cond_handoff) */
            if (!ych && y->kind == EX_VAR && !elab_let_is_ctl_hoist(x)) {
                uint32_t vb = ov_view_binder_local(x, body, y);
                if (vb < x->as.let_.n) {
                    if (na == OV_MAX_ALIAS) return false;
                    args[na] = y;
                    bix[na++] = vb;
                    continue;
                }
            }
            /* (the container binder of an arm of a `match` on a struct
             * local's sum field, `(match (.r h) (Ok v) v ...)`, hands that
             * field on: its scope drops it on the other leaves --
             * ov_sv_hand_leaves -- below) */
            if (!ych && y->kind == EX_VAR && !elab_let_is_ctl_hoist(x)) {
                const Expr *bsc = ov_sum_binder_scrutinee(body, y);
                bool boptc = bsc && ov_optc_inner(&bsc->type, NULL);
                if (bsc && bsc->kind == EX_VAR && bsc->as.var.binding &&
                    g_ov_fresh_params && ov_fresh_param(bsc->as.var.binding))
                    continue;
                if (bsc && nb == OV_MAX_ALIAS) return false;
                if (bsc && ov_let_sum_field_read(x, bsc, boptc, &bbix[nb], &bfi[nb])) {
                    bopt[nb] = boptc;
                    bargs[nb++] = y;
                    continue;
                }
            }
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
    /* Each struct local's sum field a binder leaf hands on: the struct owns
     * it fresh, and the rest of the `let` only lends it (the binder leaves
     * and the field's drops trailing the others exempt). */
    for (uint32_t k = 0; k < nb; k++) {
        bool seen = false;
        for (uint32_t q = 0; q < k && !seen; q++) seen = bbix[q] == bbix[k] && bfi[q] == bfi[k];
        if (seen) continue;
        const Expr *hand[OV_MAX_ALIAS];
        uint32_t nh = 0;
        for (uint32_t q = k; q < nb; q++)
            if (bbix[q] == bbix[k] && bfi[q] == bfi[k]) {
                if (bopt[q] != bopt[k]) return false;
                hand[nh++] = bargs[q];
            }
        if (!ov_let_sum_field_owned(x, bbix[k], bfi[k], bopt[k], hand, nh, L.drops, L.n_drops,
                                    false, depth))
            return false;
    }
    return true;
}

/* Binding j of the let `x`, the sum local `lb` the let hands out as its
 * value: is it named nowhere else, or only lent there -- matched with its
 * binders only called or lent, handed to a callee that keeps none of its
 * payload (owned_payload_nonretain_mask)?  The same walk that lets a closure
 * local be called before it is handed out (ov_let_yields_fresh_fn); a csum
 * scrutinee's binders are the handle in it (ov_ok's match case).  A local
 * captured, stored or dropped is refused there. */
static bool ov_csum_local_only_lent(const Expr *x, uint32_t j, const Binding *lb) {
    uint32_t n = ov_rb_count(x->as.let_.body, lb);
    for (uint32_t k = j + 1; k < x->as.let_.n; k++)
        n += ov_rb_count(x->as.let_.bindings[k].init, lb);
    if (n == 1) return true;
    const Expr *later[64];
    uint32_t nl = 0;
    for (uint32_t k = j + 1; k < x->as.let_.n; k++) {
        if (nl == 64) return false;
        later[nl++] = x->as.let_.bindings[k].init;
    }
    bool freed = false;
    return ov_scope_ok(lb, later, nl, x->as.let_.body, /*body_value_free=*/true, &freed) &&
           !freed;
}

/* `(let [o (B (fn ..))] o)`: a local of the let, bound to a fresh sum and
 * named nowhere but as the let's value, is that fresh sum renamed
 * (sum-closure-let-returned-freed).  Matched or lent before that, it still is
 * (ov_csum_local_only_lent). */
static bool ov_csum_let_local_returned(const Expr *x, int d) {
    const Expr *t = ov_peel(x->as.let_.body);
    for (int k = 0; t && t->kind == EX_DO && k < 16; k++) {
        uint32_t nv = ov_do_value_items(t);
        if (nv == 0) return false;
        t = ov_peel(t->as.do_.items[nv - 1]);
    }
    if (!t || t->kind != EX_VAR || !t->as.var.binding) return false;
    const Binding *lb = t->as.var.binding;
    if (lb->is_mut || lb->is_global || lb->is_param || lb->is_borrow) return false;
    for (uint32_t j = 0; j < x->as.let_.n; j++) {
        if (x->as.let_.bindings[j].binding != lb) continue;
        if (!ov_csum_fresh(x->as.let_.bindings[j].init, d + 1)) return false;
        return ov_csum_local_only_lent(x, j, lb);
    }
    return false;
}

/* ov_rb_count, where a read of a scalar field of the struct local `b`,
 * `(.n w)`, counts nothing: it copies a word out and lets nothing in `b` go. */
static bool ov_rb_count_ns_visit(const Expr *c, void *ud) {
    OvRbCount *u = (OvRbCount *)ud;
    if (c->kind == EX_GET_FIELD) {
        const Expr *sv = ov_peel(c->as.get_field_.struct_expr);
        if (sv && sv->kind == EX_VAR && sv->as.var.binding == u->b) {
            switch (c->type.kind) {
                case TY_BOOL: case TY_INT: case TY_FLOAT: case TY_CSTR:
                case TY_INT8: case TY_INT16: case TY_INT32: case TY_INT64:
                    return false;
                default:
                    break;
            }
        }
    }
    if (c->kind == EX_VAR || c->kind == EX_CLOSURE || c->kind == EX_INLINE_C)
        return ov_rb_count_visit(c, ud);
    cps_visit_children(c, ov_rb_count_ns_visit, ud);
    return false;
}
static uint32_t ov_rb_count_ns(const Expr *x, const Binding *b) {
    OvRbCount u = { b, 0 };
    if (x) ov_rb_count_ns_visit(x, &u);
    return u.n;
}

/* Field fi of the struct constructor `c` is a sum of closures
 * (ov_fsum_elem).  A field typed by a non-generic ADT is stored on the carrier
 * with no full_type; its type is the erased_adt, as the emitter's
 * struct_scp_field_type reads it. */
static bool ov_cstruct_field_csum(const CtorDef *c, uint32_t fi) {
    if (!c || fi >= c->n_fields) return false;
    const CtorField *cf = &c->fields[fi];
    Type ft = cf->full_type ? *cf->full_type : type_from_kind(cf->kind);
    if (!cf->full_type && cf->erased_adt) {
        const AdtDef *ea = cf->erased_adt;
        if (ea->n_type_params > 0 || ea->is_heap || ea->is_opaque) return false;
        ft = type_adt((AdtDef *)ea);
    }
    return ov_fsum_elem(&ft);
}

/* closure-sum-field-handed-out-leaks: every value `x` can yield is a struct
 * whose field fi holds a closure sum nothing else does -- a constructor
 * whose argument fi is fresh (ov_csum_fresh), or is a local of the enclosing
 * `let` bound fresh that the constructor alone names; a `let` local built so
 * and handed out whole, read elsewhere only for scalar fields; or a call of
 * a function this answers for (owned_csum_fields_fresh).  Through `do`,
 * `let`, `if` and `match`. */
static bool ov_cstruct_field_fresh(const Expr *x, uint32_t fi, int d) {
    x = ov_peel(x);
    if (!x || d > 8 || fi >= 32) return false;
    switch (x->kind) {
        case EX_CALL: {
            const CtorDef *c = x->as.call_.ctor;
            if (c)
                return x->as.call_.n_args == c->n_fields && fi < x->as.call_.n_args &&
                       ov_csum_fresh(x->as.call_.args[fi], d + 1);
            const Binding *fb = (!x->as.call_.fn_expr && call_dispatch_is_static(x))
                                    ? x->as.call_.fn_binding : NULL;
            return fb && (fb->owned_csum_fields_fresh & (1u << fi)) != 0;
        }
        case EX_IF:
            return x->as.if_.else_or_null &&
                   ov_cstruct_field_fresh(x->as.if_.then_, fi, d + 1) &&
                   ov_cstruct_field_fresh(x->as.if_.else_or_null, fi, d + 1);
        case EX_MATCH:
            if (x->as.match_.n_arms == 0) return false;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (!ov_cstruct_field_fresh(x->as.match_.arms[i].body, fi, d + 1))
                    return false;
            return true;
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            return nv > 0 && ov_cstruct_field_fresh(x->as.do_.items[nv - 1], fi, d + 1);
        }
        case EX_LET: {
            const Expr *t = ov_peel(x->as.let_.body);
            for (int k = 0; t && t->kind == EX_DO && k < 16; k++) {
                uint32_t nv = ov_do_value_items(t);
                if (nv == 0) return false;
                t = ov_peel(t->as.do_.items[nv - 1]);
            }
            if (!t) return false;
            const Expr *a = NULL;
            if (t->kind == EX_CALL && t->as.call_.ctor && fi < t->as.call_.n_args)
                a = ov_peel(t->as.call_.args[fi]);
            else if (t->kind == EX_VAR)
                a = t;
            const Binding *lb = (a && a->kind == EX_VAR) ? a->as.var.binding : NULL;
            if (!lb || lb->is_mut || lb->is_global || lb->is_param || lb->is_borrow)
                return ov_cstruct_field_fresh(t, fi, d + 1);
            for (uint32_t j = 0; j < x->as.let_.n; j++) {
                if (x->as.let_.bindings[j].binding != lb) continue;
                bool whole = (a == t);
                /* (the struct local handed out whole: read elsewhere only for
                 * a scalar field; the sum local in the constructor: named
                 * there alone) */
                uint32_t n = whole ? ov_rb_count_ns(x->as.let_.body, lb)
                                   : ov_rb_count(x->as.let_.body, lb);
                for (uint32_t k = j + 1; k < x->as.let_.n; k++)
                    n += whole ? ov_rb_count_ns(x->as.let_.bindings[k].init, lb)
                               : ov_rb_count(x->as.let_.bindings[k].init, lb);
                if (n != 1) return false;
                return whole ? ov_cstruct_field_fresh(x->as.let_.bindings[j].init, fi, d + 1)
                             : (t->as.call_.n_args == t->as.call_.ctor->n_fields &&
                                ov_csum_fresh(x->as.let_.bindings[j].init, d + 1));
            }
            return ov_cstruct_field_fresh(t, fi, d + 1);
        }
        default:
            return false;
    }
}

/* `(let [w (V (B (fn ..)) 3)] (.b w))`: a struct local of the let, built
 * right there with a fresh sum in the field the let's value reads, and named
 * nowhere else, hands that sum out fresh (closure-sum-field-handed-out-leaks;
 * the emitter frees the struct's other parts and the field's box,
 * struct_scp_handout_field). */
static bool ov_csum_let_field_returned(const Expr *x, int d) {
    const Expr *t = ov_peel(x->as.let_.body);
    for (int k = 0; t && t->kind == EX_DO && k < 16; k++) {
        uint32_t nv = ov_do_value_items(t);
        if (nv == 0) return false;
        t = ov_peel(t->as.do_.items[nv - 1]);
    }
    /* (or a local of this let bound to that read and named nowhere else,
     * `(let [w (V (B (fn ..)) 3) x (.b w)] x)`: the emitter hands the field
     * out through it the same way, struct_scp_alias_read) */
    if (t && t->kind == EX_VAR && t->as.var.binding) {
        const Binding *ab = t->as.var.binding;
        if (ab->is_mut || ab->is_global || ab->is_param || ab->is_borrow) return false;
        const Expr *rd = NULL;
        for (uint32_t m = 0; m < x->as.let_.n; m++) {
            if (x->as.let_.bindings[m].binding != ab) continue;
            /* (matched or lent before it, as the emitter vouches for the
             * reads: struct_scp_alias_read) */
            if (!ov_csum_local_only_lent(x, m, ab)) return false;
            rd = ov_peel(x->as.let_.bindings[m].init);
            break;
        }
        t = rd;
    }
    if (!t || t->kind != EX_GET_FIELD || !ov_csum_def(&t->type)) return false;
    const Expr *sv = ov_peel(t->as.get_field_.struct_expr);
    if (!sv || sv->kind != EX_VAR || !sv->as.var.binding) return false;
    const Binding *lb = sv->as.var.binding;
    if (lb->is_mut || lb->is_global || lb->is_param || lb->is_borrow) return false;
    uint32_t fi = t->as.get_field_.field_idx;
    for (uint32_t j = 0; j < x->as.let_.n; j++) {
        if (x->as.let_.bindings[j].binding != lb) continue;
        const Expr *c = ov_peel(x->as.let_.bindings[j].init);
        /* (or bound to a call of a function that returns a struct whose
         * field it built fresh: `(.b (get-v 10))`, which
         * elab_bind_closure_sum_struct_temp binds to a local of its own) */
        if (c && c->kind == EX_CALL && !c->as.call_.ctor) {
            if (!ov_cstruct_field_fresh(c, fi, d + 1)) return false;
            uint32_t n = ov_rb_count_ns(x->as.let_.body, lb);
            for (uint32_t k = j + 1; k < x->as.let_.n; k++)
                n += ov_rb_count_ns(x->as.let_.bindings[k].init, lb);
            return n == 1;
        }
        const Expr *lt = NULL;
        if (c && c->kind == EX_LET) {   /* the interpreter's argument `let` */
            lt = c;
            c = ov_peel(c->as.let_.body);
        }
        if (!c || c->kind != EX_CALL || !c->as.call_.ctor ||
            fi >= c->as.call_.n_args || c->as.call_.n_args != c->as.call_.ctor->n_fields)
            return false;
        const Expr *a = ov_peel(c->as.call_.args[fi]);
        for (uint32_t m = 0; lt && a && a->kind == EX_VAR && m < lt->as.let_.n; m++)
            if (lt->as.let_.bindings[m].binding == a->as.var.binding) {
                a = ov_peel(lt->as.let_.bindings[m].init);
                break;
            }
        /* (or a local of this let bound fresh before it, `(let [o (B (fn
         * ..)) w (V o 3)] (.b w))`, which the constructor alone names) */
        const Binding *ob = (a && a->kind == EX_VAR) ? a->as.var.binding : NULL;
        if (ob && !ob->is_mut && !ob->is_global && !ob->is_param && !ob->is_borrow) {
            for (uint32_t m = 0; m < j; m++) {
                if (x->as.let_.bindings[m].binding != ob) continue;
                uint32_t on = ov_rb_count(x->as.let_.body, ob);
                for (uint32_t k = m + 1; k < x->as.let_.n; k++)
                    on += ov_rb_count(x->as.let_.bindings[k].init, ob);
                if (on == 1) a = ov_peel(x->as.let_.bindings[m].init);
                break;
            }
        }
        if (!ov_csum_fresh(a, d + 1)) return false;
        uint32_t n = ov_rb_count_ns(x->as.let_.body, lb);
        for (uint32_t k = j + 1; k < x->as.let_.n; k++)
            n += ov_rb_count_ns(x->as.let_.bindings[k].init, lb);
        return n == 1;
    }
    return false;
}

/* A carrier sum value nothing else holds: a constructor of it whose
 * containers are fresh, or a function's that builds one so, on every
 * path. */
static bool ov_csum_fresh(const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 8) return false;
    switch (x->kind) {
        case EX_CALL: {
            /* (a constructor, or a `^construct` wrapper's call: `(ok v)`) */
            if (ov_call_ctor(x)) return ov_csum_ctor_fresh(x, NULL);
            /* (a node taken out of a container that owns its nodes --
             * `(vec-pop! v)`, ov_ds_take_call: the caller's now) */
            if (ov_ds_take_call(x)) return true;
            /* (...or a by-value sum of containers taken out of one that owns
             * them, ov_vcsum_elem: the element's containers are the
             * caller's) */
            if (!x->as.call_.fn_expr && !x->as.call_.ctor && x->as.call_.fn_binding &&
                x->as.call_.fn_binding->is_global &&
                ov_take_op_name(ov_fn_name(x->as.call_.fn_binding)) && ov_vcsum_elem(&x->type))
                return true;
            /* Not any call: a getter would hand over a node a global holds. */
            const Binding *fb = (!x->as.call_.fn_expr && call_dispatch_is_static(x))
                                    ? x->as.call_.fn_binding : NULL;
            if (fb && fb->owned_returns_fresh_sum && ov_csum_def(&x->type)) return true;
            /* (...or an identity's, `(pass (Drag (vec-of 1) n))`: its value
             * is the argument, fresh where that is) */
            if (fb && ov_csum_def(&x->type)) {
                uint32_t k = ov_identity_param(fb);
                if (k && k - 1 < x->as.call_.n_args)
                    return ov_csum_fresh(x->as.call_.args[k - 1], d + 1);
            }
            /* (...or one it builds over the containers it is handed, each
             * fresh here: owned_wrap_param_mask) */
            return fb && ov_csum_def(&x->type) && ov_wrap_args_fresh(x, fb);
        }
        case EX_IF:
            return x->as.if_.else_or_null && ov_csum_fresh(x->as.if_.then_, d + 1) &&
                   ov_csum_fresh(x->as.if_.else_or_null, d + 1);
        /* sum-with-container-arm-node-never-freed: a `match` every arm of
         * which builds its node fresh, `(match d (Drag v k) (Drag (vec-of
         * 7) k) (Stop) (Stop))` -- as ov_sum_fresh reads a glued sum's.  (A
         * binder is not fresh, so an arm over one is not.) */
        case EX_MATCH:
            if (!x->as.match_.n_arms || x->as.match_.non_exhaustive) return false;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++)
                if (!ov_csum_fresh(x->as.match_.arms[i].body, d + 1)) return false;
            return true;
        case EX_LET: case EX_LETREC: {
            if (ov_let_wrap_tail_fresh(x, d)) return true;
            const Expr *b = ov_peel(x->as.let_.body);
            if (b && b->kind == EX_CALL && b->as.call_.ctor && ov_csum_ctor_fresh(b, x))
                return true;
            if (x->kind == EX_LET && ov_csum_let_local_returned(x, d)) return true;
            if (x->kind == EX_LET && ov_csum_let_field_returned(x, d)) return true;
            if (x->kind == EX_LET) return ov_csum_let_fresh(x, d);
            return ov_csum_fresh(x->as.let_.body, d + 1);
        }
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            return nv > 0 && ov_csum_fresh(x->as.do_.items[nv - 1], d + 1);
        }
        case EX_GET_FIELD: {
            /* `(.b (get-v 10))` where nothing bound the struct (the
             * interpreter's, or a struct elab_bind_closure_sum_struct_temp
             * leaves alone): the field read off a struct built fresh for it */
            if (!ov_csum_def(&x->type)) return false;
            return ov_cstruct_field_fresh(x->as.get_field_.struct_expr,
                                          x->as.get_field_.field_idx, d + 1);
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
    if (id == 0 && g_ov_csum_free_local && ov_dsum_clo_elem(t)) {
        /* A local node of containers and closures (ov_csum_local_type): its
         * glue, as a container frees it as an element -- the live
         * constructor's closures, then the walk (its containers, the node).
         * (A place's id 0 keeps a closure: the binder free below would leak
         * it.)
         *   (tur-owned-drop-word (tur-owned-sum-word (& OLD)) DESC) */
        int64_t desc = ov_glue_desc(t);
        if (!desc) return form_int(a, sp, 0);
        Form *ref_i[2] = { form_sym(a, sp, intern_cstr(e->st, "&")),
                           form_sym(a, sp, intern_cstr(e->st, old)) };
        Form *w_i[2] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-sum-word")),
                         form_list(a, sp, ref_i, 2) };
        Form *d_i[3] = { form_sym(a, sp, intern_cstr(e->st, "tur-owned-drop-word")),
                         form_list(a, sp, w_i, 2), form_int(a, sp, desc) };
        return form_list(a, sp, d_i, 3);
    }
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
            if (ov_csum_type_closure(&fty) && id == 0 && g_ov_csum_free_local) {
                /* a local's closure: the base drop's (ov_csum_local_type) */
                free_struct_app_type(fty);
                pat[fi + 1] = form_sym(a, sp, intern_cstr(e->st, "_"));
                continue;
            }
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
                    !(g_ov_csum_free_local && !g_osig_box_release &&
                      adt_field_is_ros_pointer_box(def, &fty))) {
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

/* ov_dsum_code of field `fi` of constructor `ci` of the node def `d`. */
static int64_t ov_dsum_field_code(const AdtDef *d, uint32_t ci, uint32_t fi) {
    const AdtDef *path[8];
    if (!d || ci >= d->n_ctors || !d->ctors[ci] || fi >= d->ctors[ci]->n_fields)
        return OV_DS_BAD;
    path[0] = d;
    return ov_dsum_code(d, ci, fi, NULL, path, 1);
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

/* P7: a non-recursive carrier sum of containers AND closures an owning
 * container holds as its element -- `(Vec M)` of `(defdata M (Both (Vec int)
 * (fn [int] int)) (No))`: a node (ov_csum_def, on the int64 carrier) each of
 * whose fields the walk frees (ov_dsum_code) or is a closure, one at least.
 * The walk's table leaves the closures alone (owned_dsum_field_code: 0); the
 * program's `__tur_owned_sum_glue` drops the live constructor's by their own
 * header before it walks (elab_owned_glue_dsum_closures).  R1 at a push is a
 * carrier sum place's (ov_csum_value_why: its closures fresh or locals
 * moved), and R2 takes a read's binders, the closures with the rest, as
 * views (ov_node_arm_alias).  Only an element: a deep sum place or local,
 * whose R2 takes no closure binder, never walks one (ov_dsum_walkable leaves
 * closures out). */
static bool ov_dsum_clo_elem_def(const AdtDef *d) {
    if (!d || d->n_type_params != 0 || d->is_heap || d->is_opaque || d->has_result_types ||
        d->is_refined || d->is_self_recursive || adt_is_byvalue_product(d) || !d->ctors ||
        d->n_ctors < 2)
        return false;
    Type tt = type_adt((AdtDef *)d);
    if (!ov_csum_def(&tt)) return false;
    bool clo = false;
    for (uint32_t ci = 0; ci < d->n_ctors; ci++) {
        const CtorDef *c = d->ctors[ci];
        if (!c) return false;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            if (ov_dsum_field_code(d, ci, fi) != OV_DS_BAD) continue;
            const CtorField *f = &c->fields[fi];
            if (f->erased_adt || f->drop_inner_def) return false;
            Type ft = ov_csum_field_type(&tt, c, fi);
            bool fn = ov_csum_type_closure(&ft);
            free_struct_app_type(ft);
            if (!fn) return false;
            clo = true;
        }
    }
    return clo;
}
static bool ov_dsum_clo_elem(const Type *t) {
    return t && t->kind == TY_ADT && ov_dsum_clo_elem_def(t->as.adt_.def);
}
/* (For the emitter: the deep sum glue at `i` drops its node's closures
 * before the walk -- ov_dsum_clo_elem_def.) */
bool elab_owned_glue_dsum_closures(int i) {
    return elab_owned_glue_is_dsum(i) && ov_dsum_clo_elem(&g_ov_glue_types[i]);
}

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
    if (!r && ov_csum_def(t)) {
        const AdtDef *path[8];
        r = ov_dsum_walkable(d, path, 0) || ov_dsum_clo_elem_def(d);
    }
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
    bool           leave;                /* a leaf that leaves yields nothing (a function's body) */
    /* (ov_dsum_fresh_over_locals: the `let` whose binding k this is) */
    const LetBinding *fol_binds;
    uint32_t       fol_n, fol_k;
    const Expr    *fol_body;
    const Binding *parts[OV_MAX_ALIAS];  /* `match` binders of the old value's nodes */
    uint32_t       np;
    const Binding *let_b[OV_MAX_ALIAS];  /* the value's own `let` locals... */
    const Expr    *let_i[OV_MAX_ALIAS];  /* ...and what they are bound to */
    const Expr    *let_e[OV_MAX_ALIAS];  /* ...the `let` of each... */
    uint32_t       let_k[OV_MAX_ALIAS];  /* ...and its index there */
    uint32_t       nlet;
    const Expr    *locs[16];             /* locals moved into it */
    uint32_t       nl;
    int            depth;                /* how deep the old value is pushed */
    const char    *why;
    /* P5: `match` binders of a deep sum local whose scope hands one out and
     * frees the rest (ov_take_handoff): a bare one is the value's own. */
    const Binding *taken[OV_MAX_ALIAS];
    uint32_t       nt;
    /* P7: some tail hands the place's old value to a function that rebuilds
     * it (ov_ds_rebuild_call_over_g), which owns its nodes from then on: the
     * `set!` frees none of it. */
    bool           consumed;
    Expr          *rb_arg[8];            /* ...the global read handed over there */
    const Binding *rb_fn[8];             /* ...and the rebuild function */
    uint32_t       nrb;
    bool           rb_over;              /* ...more than the table holds */
    /* P5: the rebuild calls the value is built of that were handed a local
     * (not strict): an owner that takes the value needs each one's handed
     * locals unviewed after it (owned_rb_owner) */
    Expr          *rbo[8];
    uint32_t       nrbo;
    bool           rbo_over;
    /* P7: the place is the deep sum field of the struct global `g` at this
     * path (`(.l g)`), whose `set!` frees nothing of the old value -- it
     * leaks (ov_struct_dsum_leak): R1 asks only that the new value hold
     * nothing anything else frees. */
    uint8_t        gpath[4];
    uint8_t        gpn;
} OvDs;

static bool ov_own_path(const Binding *g, const Expr *x, OvLeaf *p);
static bool ov_ds_is_g(const OvDs *s, const Expr *x) {
    x = ov_peel(x);
    if (!s->g || !x) return false;
    if (s->gpn) {
        OvLeaf p;
        return ov_own_path(s->g, x, &p) && p.n == s->gpn &&
               memcmp(p.idx, s->gpath, s->gpn) == 0;
    }
    return x->kind == EX_VAR && x->as.var.binding == s->g;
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
    /* (a `return` the freshness question is about takes the local over from
     * its scope, whose drop skips it there: return_.owned_hands) */
    if (s->strict && g_ov_fresh_ret && x->kind == EX_VAR)
        for (uint32_t i = 0; i < g_ov_fresh_ret->as.return_.n_owned_hands; i++)
            if (g_ov_fresh_ret->as.return_.owned_hands[i] == x->as.var.binding) return true;
    if (ov_ds_part(s, x)) { s->why = OV_DS_PART_WHY; return false; }
    /* (strict: a deep sum local of a `let` the value is in, built over that
     * `let`'s own earlier locals -- `(let [t (mk 3) u (app t (mk 1))] u)`,
     * the end of a rebuild chain -- owns all of them, nothing else in the
     * `let` keeping or viewing them: ov_dsum_fresh_over_locals) */
    if (s->strict && node && x->kind == EX_VAR && ov_dsum_def(&x->type))
        for (uint32_t i = s->nlet; i-- > 0;)
            if (s->let_b[i] == x->as.var.binding) {
                const Expr *le = s->let_e[i];
                if (le && ov_dsum_fresh_over_locals(le->as.let_.bindings, le->as.let_.n,
                                                    s->let_k[i], le->as.let_.body))
                    return true;
                break;
            }
    const char *w = ov_csum_local_why(x);
    /* (an earlier deep sum local of the same `let` built over its own
     * earlier locals -- `u (app t (mk 1))` before `w (app u (mk 2))` -- holds
     * nothing anything else in it still does: ov_dsum_fresh_over_locals) */
    if (w && node && s->fol_binds && x->kind == EX_VAR && ov_dsum_def(&x->type)) {
        uint32_t j = 0;
        while (j < s->fol_k && s->fol_binds[j].binding != x->as.var.binding) j++;
        if (j < s->fol_k &&
            ov_dsum_fresh_over_locals(s->fol_binds, s->fol_n, j, s->fol_body))
            w = NULL;
    }
    /* P5/P7: a `defn`'s own parameter moved into the value -- `(vec-push! v
     * (Nd xs (Lf)))` of a parameter `xs` -- is consumed by the function
     * (ov_csum_move), whose callers then owe it an owner, as they do one
     * pushed straight. */
    if (w && !s->strict && x->kind == EX_VAR && x->as.var.binding) {
        const Binding *pb = x->as.var.binding;
        if (pb->is_param && !pb->owned_lambda_param && !pb->is_borrow && !pb->is_global &&
            !pb->is_mut)
            w = NULL;
    }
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

/* P5: a call of a function that lends the deep sums it is handed but for
 * the sub-node it may hand back (owned_dsum_part_param_mask), each such
 * argument fresh -- written there, or (with `s`) a local of the value's own
 * `let` bound fresh, as elab_owned_hoist_fresh_args binds one: its value is
 * the caller's, the rest walked after the call. */
static bool ov_dsum_fresh(const Expr *x);
static bool ov_ds_part_call(const OvDs *s, const Expr *x) {
    if (!x || x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor ||
        !call_dispatch_is_static(x) || !ov_dsum_def(&x->type))
        return false;
    const Binding *fb = x->as.call_.fn_binding;
    uint32_t m = ov_part_mask(fb);
    if (!m) return false;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(m & (1u << i))) continue;
        if (i >= x->as.call_.n_args) return false;
        const Expr *a = x->as.call_.args[i];
        if (ov_dsum_fresh(a)) continue;
        const Expr *pa = ov_peel(a);
        const Expr *li =
            (s && pa && pa->kind == EX_VAR) ? ov_ds_let_init(s, pa->as.var.binding) : NULL;
        if (!li || !ov_dsum_fresh(li)) return false;
    }
    return true;
}

/* A call that builds a new sum of type `t` on every path. */
static bool ov_ds_fresh_call(const Expr *c) {
    const Binding *fb = (c && c->kind == EX_CALL && !c->as.call_.ctor && !c->as.call_.fn_expr &&
                         call_dispatch_is_static(c))
                            ? c->as.call_.fn_binding : NULL;
    if (!fb || !(ov_dsum_def(&c->type) || ov_csum_def(&c->type))) return false;
    if (fb->owned_returns_fresh_sum) return true;
    if (ov_part_mask(fb) && ov_ds_part_call(NULL, c)) return true;
    /* P5: a deep sum rebuilt from the ones it was handed
     * (owned_dsum_own_param_mask), each fresh here. */
    {
        uint32_t om = ov_own_mask(fb);
        bool ok = om && ov_dsum_def(&c->type);
        for (uint32_t i = 0; ok && i < 32; i++)
            if ((om & (1u << i)) &&
                (i >= c->as.call_.n_args || !ov_dsum_fresh(c->as.call_.args[i])))
                ok = false;
        if (ok) return true;
    }
    /* P5: a deep sum built over the containers it was handed
     * (owned_sum_param_mask), each fresh here. */
    uint32_t m = fb->owned_sum_param_mask;
    if (!m || !ov_dsum_def(&c->type)) return ov_r1_defer(c, 0);
    for (uint32_t i = 0; i < 32; i++) {
        if (!(m & (1u << i))) continue;
        if (i >= c->as.call_.n_args || !ov_fresh(c->as.call_.args[i], 0))
            return ov_r1_defer(c, 0);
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
            /* (or the hoist of a call's fresh arguments around it,
             * elab_owned_hoist_fresh_args: `(Cons x (tl (mk 3)))`) */
            if (ov_dsum_fresh(v)) return true;
            break;
        }
        case EX_VAR:
            /* (a sub-node the take hand-off handed out of a deep sum local,
             * under a new node of the arm's, `(Cons (vec-of 1) r)`:
             * ov_take_ctor_over_sub) */
            for (uint32_t i = 0; i < s->nt; i++)
                if (s->taken[i] == v->as.var.binding) return true;
            return ov_ds_local(s, v, true, d, gs);
        default:
            break;
    }
    if (!s->why)
        s->why = "a node in it is not a constructor, a fresh local or a call that builds one";
    return false;
}

/* P7: a part call over the place's old value, `(set! g (dropn g 2))`: a
 * function that lends its deep sums but for the sub-node it hands back
 * (ov_part_mask), each such argument the global itself or a part of it, and
 * one that never reassigns the global -- whose own free would take the node
 * it hands back.  Its value is fresh or a node of the old value, which the
 * free walks around (tur-owned-sum-walk's `keep`), as it does a pop's.  At a
 * tail only: under a new node the walk would free it.  1 yes, -1 refused
 * (s->why), 0 not one. */
static int ov_ds_part_call_over_g(OvDs *s, const Expr *x) {
    if (!s->g || !x || x->kind != EX_CALL || x->as.call_.fn_expr || x->as.call_.ctor ||
        !call_dispatch_is_static(x) || !ov_dsum_def(&x->type))
        return 0;
    const Binding *fb = x->as.call_.fn_binding;
    uint32_t m = ov_part_mask(fb);
    if (!m) return 0;
    bool over = false;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(m & (1u << i))) continue;
        if (i >= x->as.call_.n_args) return 0;
        const Expr *a = x->as.call_.args[i];
        /* (a fresh one would want its own walk around the value: the hoist's,
         * which a place's value does not get) */
        if (!ov_ds_is_g(s, a) && !ov_ds_part(s, a)) return 0;
        over = true;
    }
    if (!over) return 0;
    /* (a struct global's field, whose `set!` frees nothing: nothing to take
     * the node it hands back) */
    if (s->gpn) return 1;
    /* (a local no callee can reassign: P5's `^mut` deep sum local) */
    if (s->g->is_global &&
        (!fb->owned_sets_known ||
         (fb->owned_sets_places & 1))) {
        s->why = "it is a call that hands back a part of the global's value but may "
                 "reassign the global itself (or run code the compiler cannot see, such "
                 "as a call through a function value or a `perform`), which would free "
                 "the node it hands back";
        return -1;
    }
    return 1;
}

/* P7: a rebuild call over the place's old value, `(set! root (ins root
 * k))`: a function whose parameter there rebuilds the deep sum it is handed
 * (ov_own_mask), the global named once in the call, at that slot, its other
 * rebuild arguments fresh, and one that never reassigns the global.  The
 * callee owns the old value's nodes from then on: it keeps some in its value
 * and the rest are its to free -- which it does only where every caller
 * hands it an owner (tur-owned-param-own), never so for a global, so they
 * leak; the `set!` frees none of them (OvDs.consumed).  The global may also
 * reach that slot through a chain of such calls, `(ins (ins root 1) 2)`.
 * 1 yes, -1 refused (s->why), 0 not one. */
static int ov_ds_rb_call(OvDs *s, const Expr *x, int k, Expr **leaf) {
    if (!s->g || !x || k > 16 || x->kind != EX_CALL || x->as.call_.fn_expr ||
        x->as.call_.ctor || !call_dispatch_is_static(x) || !ov_dsum_def(&x->type))
        return 0;
    const Binding *fb = x->as.call_.fn_binding;
    uint32_t m = ov_own_mask(fb);
    if (!m) return 0;
    int at = -1;
    Expr *lf = NULL;
    bool shared = false;
    for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
        const Expr *a = x->as.call_.args[i];
        bool own = i < 32 && (m & (1u << i));
        if (ov_ds_is_g(s, a)) {
            if (!own) return 0;
            if (at >= 0) { shared = true; continue; }
            at = (int)i;
            lf = (Expr *)ov_peel(a);
            continue;
        }
        if (own && ov_rb_count(a, s->g) != 0) {
            Expr *inner = NULL;
            int r = ov_ds_rb_call(s, ov_peel_counted(a), k + 1, &inner);
            if (r < 0) return -1;
            if (r > 0) {
                if (at >= 0) { shared = true; continue; }
                at = (int)i;
                lf = inner;
                continue;
            }
        }
        if (ov_rb_count(a, s->g) != 0) { shared = true; continue; }
        bool part = false;
        for (uint32_t j = 0; j < s->np; j++)
            if (ov_rb_count(a, s->parts[j]) != 0) part = true;
        if (part) { shared = true; continue; }
        if (own && !ov_dsum_fresh(a)) {
            /* (a local's `set!`, `(let [n (mk 1)] (set! acc (app n acc)))`:
             * another deep sum local moved in, the callee's from then on) */
            const Expr *pa = ov_peel(a);
            int gs = 0;
            if (s->g->is_global || !pa || pa->kind != EX_VAR || !ov_dsum_def(&pa->type) ||
                !ov_ds_local(s, pa, true, 1, &gs))
                return 0;
        }
    }
    if (at < 0 || !lf) return 0;
    /* (a struct global's field, whose `set!` frees nothing: the callee frees
     * none of what a global's read hands it either -- no caller's owner) */
    if (s->gpn) {
        *leaf = lf;
        return 1;
    }
    if (shared) {
        s->why = "it is a call that rebuilds the global's value but is also handed the "
                 "global, or a part of it, a second time, so the value it builds would "
                 "hold nodes it frees -- pass it the global once";
        return -1;
    }
    if (s->g->is_global &&
        (!fb->owned_sets_known ||
         (fb->owned_sets_places & 1))) {
        s->why = "it is a call that rebuilds the global's value but may reassign the "
                 "global itself (or run code the compiler cannot see, such as a call "
                 "through a function value or a `perform`), which would free the nodes "
                 "it is rebuilding";
        return -1;
    }
    if (s->nrb < 8) {
        s->rb_arg[s->nrb] = lf;
        s->rb_fn[s->nrb++] = fb;
    } else {
        s->rb_over = true;
    }
    *leaf = lf;
    return 1;
}
static int ov_ds_rebuild_call_over_g(OvDs *s, const Expr *x) {
    uint32_t n0 = s->nrb;
    Expr *lf = NULL;
    int r = ov_ds_rb_call(s, x, 0, &lf);
    if (r <= 0) {
        s->nrb = n0;
        return r;
    }
    s->consumed = true;
    return 1;
}

/* P5: the argument `a`, a local of a `let` the value is in, is named once
 * in it -- there -- and only lent everywhere else in it (ov_scope_walk). */
static bool ov_ds_let_lent_else(const OvDs *s, const Expr *a) {
    const Expr *pa = ov_peel(a);
    const Binding *lb = (pa && pa->kind == EX_VAR) ? pa->as.var.binding : NULL;
    if (!lb || lb->is_mut || lb->is_mut_cell || lb->is_global || lb->is_param) return false;
    for (uint32_t i = s->nlet; i-- > 0;) {
        if (s->let_b[i] != lb) continue;
        const Expr *le = s->let_e[i];
        if (!le) return false;
        const Expr *later[64];
        uint32_t nl = 0;
        for (uint32_t m = s->let_k[i] + 1; m < le->as.let_.n; m++) {
            if (nl == 64) return false;
            later[nl++] = le->as.let_.bindings[m].init;
        }
        OvWalk w;
        memset(&w, 0, sizeof w);
        w.v = lb;
        w.exempt[w.n_exempt++] = pa;
        if (a != pa) w.exempt[w.n_exempt++] = a;
        bool freed = false;
        return ov_scope_walk(&w, later, nl, le->as.let_.body, false, &freed) && !freed;
    }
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
    /* (a leaf that leaves -- a `return`, whose value ov_dsum_rets_fresh
     * asks about, or a panic -- yields nothing here) */
    if (s->leave && (x->type.kind == TY_NEVER || x->kind == EX_RETURN ||
                     x->kind == EX_PANIC || x->kind == EX_PANIC_WITH))
        return true;
    int gs = 0;
    switch (x->kind) {
        case EX_VAR: {
            for (uint32_t i = 0; i < s->nt; i++)
                if (s->taken[i] == x->as.var.binding) return true;
            /* (a local of its `let` bound to the match that hands a
             * sub-node out of a deep sum local -- `(let [l (mk n) t (match
             * l (Cons v r) r (Nil) (Nil))] t)`: that match's value) */
            const Expr *li = ov_ds_let_init(s, x->as.var.binding);
            const Expr *pl = ov_peel(li);
            /* (...or to a call handed a deep sum bound fresh beside it, of
             * which it may be a sub-node: ov_ds_part_call) */
            if (pl && pl->kind == EX_CALL && ov_ds_part_call(s, pl)) return true;
            return ov_ds_local(s, x, true, 0, &gs);
        }
        case EX_CALL:
            if (x->as.call_.ctor) return ov_ds_ctor(s, x, NULL, 0, &gs);
            if (ov_ds_fresh_call(x) || ov_ds_take_call(x) || ov_ds_part_call(s, x)) return true;
            {
                int pg = ov_ds_part_call_over_g(s, x);
                if (pg) return pg > 0;
                pg = ov_ds_rebuild_call_over_g(s, x);
                if (pg) return pg > 0;
            }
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
            /* P5 (strict): a rebuild call over deep sums each fresh or a
             * local of a `let` the value is in, bound fresh there, named
             * there once and only lent everywhere else in it -- `(let [t (mk
             * 3)] (app t (mk 2)))`, a function's value: the value holds
             * nothing anything outside it does, as a constructor over such a
             * local does. */
            if (s->strict && !s->g && !x->as.call_.fn_expr && call_dispatch_is_static(x) &&
                ov_dsum_def(&x->type)) {
                uint32_t m = ov_own_mask(x->as.call_.fn_binding);
                bool ok = m != 0, over_local = false;
                for (uint32_t i = 0; i < x->as.call_.n_args && ok; i++) {
                    const Expr *a = x->as.call_.args[i];
                    if (!a || !ov_dsum_def(&a->type) || ov_dsum_fresh(a)) continue;
                    const Expr *pa = ov_peel(a);
                    const char *sw = s->why;
                    ok = i < 32 && (m & (1u << i)) && pa && pa->kind == EX_VAR &&
                         ov_ds_let_lent_else(s, a) && ov_ds_local(s, pa, true, 1, &gs);
                    if (!ok) s->why = sw;
                    over_local = true;
                }
                if (ok && over_local) return true;
            }
            /* P5: a rebuild call (owned_dsum_own_param_mask) over deep sums
             * each fresh or a local moved in -- `(let [t (mk 3) u (app t (mk
             * 1))] ...)`: the callee releases the nodes it takes apart where
             * it is handed an owner, and its value holds the rest (the
             * caller's walk of the local, ov_dsum_fresh_over_locals, finds
             * nothing else keeping or viewing it). */
            if (!s->strict && !s->g && !x->as.call_.fn_expr && call_dispatch_is_static(x) &&
                ov_dsum_def(&x->type)) {
                uint32_t m = ov_own_mask(x->as.call_.fn_binding);
                bool ok = m != 0, over_local = false;
                for (uint32_t i = 0; i < 32 && ok; i++) {
                    if (!(m & (1u << i))) continue;
                    const Expr *a = i < x->as.call_.n_args ? x->as.call_.args[i] : NULL;
                    const Expr *pa = ov_peel(a);
                    if (!pa) { ok = false; break; }
                    if (ov_dsum_fresh(a)) continue;
                    ok = pa->kind == EX_VAR && ov_dsum_def(&pa->type) &&
                         ov_ds_local(s, pa, true, 1, &gs);
                    over_local = true;
                }
                if (ok && over_local) {
                    if (s->nrbo < 8) s->rbo[s->nrbo++] = (Expr *)x;
                    else s->rbo_over = true;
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
                s->let_e[s->nlet] = x;
                s->let_k[s->nlet] = i;
                s->let_i[s->nlet++] = x->as.let_.bindings[i].init;
            }
            bool ok = ov_ds_tail(s, x->as.let_.body, k + 1);
            s->nlet = saved;
            return ok;
        }
        case EX_MATCH: {
            const Expr *sc = x->as.match_.scrutinee;
            bool own = ov_ds_is_g(s, sc) || ov_ds_part(s, sc);
            /* (a deep sum local the take hand-off frees around what an arm
             * hands out of it: ov_take_dsum_whole's sub-node) */
            const Expr *psc = ov_peel(sc);
            const Binding *hb = (psc && psc->kind == EX_VAR) ? psc->as.var.binding : NULL;
            bool handed = false;
            /* (...and a match on such a sub-node: what its arms bind of the
             * def is below it, handed out the same way at any depth) */
            for (uint32_t i = 0; !own && !handed && hb && i < s->nt; i++)
                if (s->taken[i] == hb && hb->type.kind == TY_ADT && hb->type.as.adt_.def)
                    handed = true;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const MatchPattern *pt = &x->as.match_.arms[i].pattern;
                uint32_t saved = s->np, saved_t = s->nt;
                if (own && pt->is_var && pt->var_binding && s->np < OV_MAX_ALIAS)
                    s->parts[s->np++] = pt->var_binding;
                for (uint32_t j = 0; own && pt->bindings && j < pt->n_bindings; j++)
                    if (pt->bindings[j] && ov_dsum_binder_type(&pt->bindings[j]->type) &&
                        s->np < OV_MAX_ALIAS)
                        s->parts[s->np++] = pt->bindings[j];
                for (uint32_t j = 0; handed && pt->bindings && j < pt->n_bindings; j++)
                    if (pt->bindings[j] && pt->bindings[j]->type.kind == TY_ADT &&
                        pt->bindings[j]->type.as.adt_.def == hb->type.as.adt_.def &&
                        s->nt < OV_MAX_ALIAS)
                        s->taken[s->nt++] = pt->bindings[j];
                bool ok = ov_ds_tail(s, x->as.match_.arms[i].body, k + 1);
                s->np = saved;
                s->nt = saved_t;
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

/* ...a function's body: what a `return` hands out is asked about apart
 * (ov_dsum_rets_fresh), so a leaf that leaves yields nothing here.  (Not a
 * value to bind -- a discarded `(return acc)` is no fresh value.) */
static bool ov_dsum_body_fresh(const Expr *body) {
    OvDs s;
    memset(&s, 0, sizeof s);
    s.strict = true;
    s.leave = true;
    return ov_ds_tail(&s, body, 0);
}

/* P5: is the value of every `return` in `body` (outside its lambdas) a
 * fresh deep sum -- built there, or a local its scope hands to the
 * `return` (return_.owned_hands)? */
static bool ov_dsret_visit(const Expr *c, void *ud) {
    bool *ok = (bool *)ud;
    if (c->kind == EX_FN || c->kind == EX_FN_DEF || c->kind == EX_CLOSURE) return false;
    if (c->kind == EX_RETURN) {
        g_ov_fresh_ret = c;
        bool f = c->as.return_.value && ov_dsum_fresh(c->as.return_.value);
        g_ov_fresh_ret = NULL;
        if (!f) {
            *ok = false;
            return true;
        }
    }
    return cps_visit_children(c, ov_dsret_visit, ud);
}
static bool ov_dsum_rets_fresh(const Expr *body) {
    bool ok = true;
    (void)ov_dsret_visit(body, &ok);
    return ok;
}

/* ---- sum-with-container-arm-node-never-freed: a spine built fresh ------- *
 *
 * owned_dsum_spine_fresh: every node of the value is built by this call, its
 * containers anyone's.  Strict on purpose: a node reaches the value only as a
 * constructor or as a call of a function with the fact (this one included),
 * never through a local, so no node of it is held anywhere else.  The def's
 * fields are containers, values the walk leaves alone, struct boxes of the
 * node's own, and nodes of the def itself (no other deep sum). */
static bool ov_spine_def_ok(const AdtDef *d) {
    if (!d) return false;
    Type t = type_adt((AdtDef *)d);
    if (ov_dsum_def(&t) != d) return false;
    for (uint32_t ci = 0; ci < d->n_ctors; ci++) {
        if (!d->ctors[ci]) return false;
        for (uint32_t fi = 0; fi < d->ctors[ci]->n_fields; fi++) {
            int64_t c = ov_dsum_field_code(d, ci, fi);
            if (c == OV_DS_BAD || c == OV_DS_OTHER) return false;
        }
    }
    return true;
}

static bool ov_spine_tail(const Binding *self, const AdtDef *d, const Expr *x, int k) {
    x = ov_peel(x);
    if (!x || k > 32) return false;
    switch (x->kind) {
        case EX_CALL: {
            if (x->as.call_.fn_expr) return false;
            const CtorDef *c = x->as.call_.ctor;
            if (c) {
                uint32_t ci = UINT32_MAX;
                for (uint32_t i = 0; i < d->n_ctors; i++)
                    if (d->ctors[i] == c) ci = i;
                if (ci == UINT32_MAX || x->as.call_.n_args != c->n_fields) return false;
                for (uint32_t fi = 0; fi < c->n_fields; fi++)
                    if (ov_dsum_field_code(d, ci, fi) == OV_DS_SELF &&
                        !ov_spine_tail(self, d, x->as.call_.args[fi], k + 1))
                        return false;
                return true;
            }
            if (!call_dispatch_is_static(x)) return false;
            const Binding *fb = x->as.call_.fn_binding;
            if (!fb) return false;
            if (fb == self) return true;
            return fb->is_global && ov_facts_final(fb) &&
                   (fb->owned_dsum_spine_fresh || fb->owned_returns_fresh_sum) &&
                   x->type.kind == TY_ADT && x->type.as.adt_.def == d;
        }
        case EX_IF:
            return x->as.if_.else_or_null && ov_spine_tail(self, d, x->as.if_.then_, k + 1) &&
                   ov_spine_tail(self, d, x->as.if_.else_or_null, k + 1);
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            return nv && ov_spine_tail(self, d, x->as.do_.items[nv - 1], k + 1);
        }
        case EX_LET:
        case EX_LETREC:
            return ov_spine_tail(self, d, x->as.let_.body, k + 1);
        case EX_MATCH: {
            if (!x->as.match_.n_arms || x->as.match_.non_exhaustive) return false;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const MatchArm *arm = &x->as.match_.arms[i];
                if (!ov_spine_tail(self, d, arm->body, k + 1)) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

/* ---- sum-with-container-arm-node-never-freed: a node passed through ----- *
 *
 * owned_csum_pass_mask.  A carrier-sum parameter `p` the function reads
 * only as a `match` scrutinee, every leaf of its value a constructor of a
 * carrier sum over fresh containers and the container binders of that
 * match, each binder named once in its arm, and nothing else -- never `p`,
 * never a binder of `p` whole.  `p`'s containers then reach the caller only
 * inside the value, and `p`'s node nowhere: the caller frees the node it
 * handed in after the call (tur-owned-node-release) and takes the value
 * for fresh where the node was.  A container an arm binds and does not put
 * in the value leaks with the node released (the safe direction). */
typedef struct {
    const Binding *p;
    const Binding *bnd[32];
    uint32_t       nb;
    bool           matched;
    /* (the binders' mentions in the arms, and those a leaf constructor
     * takes as a direct argument: equal, the pass-through is clean --
     * owned_csum_pass_clean_mask) */
    uint32_t       total, direct;
} OvCp;

static bool ov_cp_def_ok(const Type *t) {
    const AdtDef *def = ov_csum_def(t);
    if (!def) return false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *cd = def->ctors[ci];
        if (!cd) return false;
        for (uint32_t fi = 0; fi < cd->n_fields; fi++) {
            Type fty = ov_csum_field_type(t, cd, fi);
            bool ok = !ov_csum_type_closure(&fty) &&
                      !(fty.kind == TY_ADT && fty.as.adt_.def == def) &&
                      (ov_csum_type_container(&fty) || ov_scalar_kind(fty.kind) ||
                       fty.kind == TY_CSTR);
            free_struct_app_type(fty);
            if (!ok) return false;
        }
    }
    return true;
}

/* sum-with-container-arm-node-never-freed: a carrier-sum constructor written
 * as a call argument whose every container field is a variable -- `(weight
 * (Drag v n))` -- over a def with no closure field and no node of its own.
 * Its containers are their owners'; handed to a parameter the callee lends,
 * the node is a temporary the call lends with them: the argument hoist binds
 * it and releases the node alone after the call, and the walk of a handle
 * among its fields reads the call as a lend (ov_ok). */
static bool ov_csum_node_arg(const Expr *a) {
    const Expr *c = ov_peel(a);
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || !c->as.call_.ctor ||
        !ov_cp_def_ok(&c->type))
        return false;
    const AdtDef *def = ov_csum_def(&c->type);
    bool ctor_of = false;
    for (uint32_t ci = 0; def && ci < def->n_ctors; ci++)
        if (def->ctors[ci] == c->as.call_.ctor) ctor_of = true;
    if (!ctor_of || c->as.call_.n_args != c->as.call_.ctor->n_fields) return false;
    bool any = false;
    for (uint32_t i = 0; i < c->as.call_.n_args; i++) {
        const Expr *pa = ov_peel(c->as.call_.args[i]);
        if (!pa) return false;
        if (!ov_csum_type_container(&pa->type) &&
            !ov_csum_type_container(&c->as.call_.args[i]->type))
            continue;
        if (pa->kind != EX_VAR || !pa->as.var.binding) return false;
        any = true;
    }
    return any;
}

/* sum-with-container-arm-node-never-freed: a static call of a function
 * that rebuilds its value from some carrier-sum parameter
 * (owned_csum_pass_mask, final): every leaf of its value is a constructor or
 * a fresh call (ov_cp_value), so the value's node is the call's own, whatever
 * its arguments -- freed alone, it frees nothing anyone else holds. */
static bool ov_csum_pass_node(const Expr *c) {
    /* (under the argument hoist's `let` too: `(bump (Drag v n))` binds its
     * node argument) */
    const Expr *hc = c && c->kind == EX_LET ? ov_arg_hoist_call(c) : NULL;
    if (hc) c = hc;
    if (!c || c->kind != EX_CALL || c->as.call_.fn_expr || c->as.call_.ctor ||
        !call_dispatch_is_static(c) || !ov_cp_def_ok(&c->type))
        return false;
    const Binding *fb = c->as.call_.fn_binding;
    return fb && fb->is_global && !fb->body_is_inline_c && ov_facts_final(fb) &&
           fb->owned_csum_pass_mask;
}

static bool ov_cp_is_binder(const OvCp *c, const Binding *b) {
    for (uint32_t i = 0; b && i < c->nb; i++)
        if (c->bnd[i] == b) return true;
    return false;
}

static bool ov_cp_value(OvCp *c, const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 16) return false;
    if (x->type.kind == TY_NEVER || x->kind == EX_PANIC || x->kind == EX_PANIC_WITH) return true;
    switch (x->kind) {
        case EX_CALL: {
            if (x->as.call_.ctor) {
                if (!ov_cp_def_ok(&x->type)) return false;
                for (uint32_t i = 0; i < x->as.call_.n_args; i++) {
                    const Expr *a = x->as.call_.args[i];
                    const Expr *pa = ov_peel(a);
                    if (pa && pa->kind == EX_VAR && ov_cp_is_binder(c, pa->as.var.binding)) {
                        c->direct++;
                        continue;
                    }
                    if (ov_rb_count(a, c->p)) return false;
                    if (ov_csum_type_container(&a->type) ||
                        (pa && ov_csum_type_container(&pa->type))) {
                        if (!ov_csum_arg_fresh(a, NULL)) return false;
                    }
                }
                return true;
            }
            return !ov_rb_count(x, c->p) && ov_csum_def(&x->type) && ov_csum_fresh(x, 0);
        }
        case EX_IF:
            return x->as.if_.else_or_null && !ov_rb_count(x->as.if_.cond, c->p) &&
                   ov_cp_value(c, x->as.if_.then_, d + 1) &&
                   ov_cp_value(c, x->as.if_.else_or_null, d + 1);
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            if (!nv) return false;
            for (uint32_t i = 0; i + 1 < nv; i++)
                if (ov_rb_count(x->as.do_.items[i], c->p)) return false;
            return ov_cp_value(c, x->as.do_.items[nv - 1], d + 1);
        }
        case EX_LET:
            for (uint32_t i = 0; i < x->as.let_.n; i++)
                if (ov_rb_count(x->as.let_.bindings[i].init, c->p)) return false;
            return ov_cp_value(c, x->as.let_.body, d + 1);
        case EX_MATCH: {
            if (!x->as.match_.n_arms || x->as.match_.non_exhaustive) return false;
            const Expr *sc = ov_peel(x->as.match_.scrutinee);
            bool on_p = sc && sc->kind == EX_VAR && sc->as.var.binding == c->p;
            if (on_p) {
                if (c->matched) return false;
                c->matched = true;
            } else if (ov_rb_count(x->as.match_.scrutinee, c->p)) {
                return false;
            }
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const MatchArm *arm = &x->as.match_.arms[i];
                const MatchPattern *pt = &arm->pattern;
                uint32_t saved = c->nb;
                if (on_p) {
                    if (arm->guard) return false;
                    if (pt->is_var && pt->var_binding && ov_rb_count(arm->body, pt->var_binding))
                        return false;
                    for (uint32_t j = 0; pt->bindings && j < pt->n_bindings; j++) {
                        const Binding *bb = pt->bindings[j];
                        if (!bb || !ov_csum_type_container(&bb->type)) continue;
                        uint32_t nr = ov_rb_count(arm->body, bb);
                        if (nr > 1 || c->nb == 32) return false;
                        c->total += nr;
                        c->bnd[c->nb++] = bb;
                    }
                }
                bool ok = ov_cp_value(c, arm->body, d + 1);
                c->nb = saved;
                if (!ok) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

static uint32_t ov_cpass_infer(const Binding *b, Binding *const *params, uint32_t n_params,
                               const Expr *body, uint32_t *clean) {
    *clean = 0;
    if (!b || !body || b->body_is_inline_c) return 0;
    uint32_t m = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++) {
        const Binding *p = params[i];
        if (!p || p->is_borrow || p->is_mut || p->is_mut_cell || p->owned_lambda_param ||
            !ov_csum_is_node(&p->type) || !ov_cp_def_ok(&p->type) || ov_rb_count(body, p) != 1)
            continue;
        OvCp c;
        memset(&c, 0, sizeof c);
        c.p = p;
        if (ov_cp_value(&c, body, 0) && c.matched) {
            m |= 1u << i;
            if (c.total == c.direct) *clean |= 1u << i;
        }
    }
    return m;
}

/* ---- P5: rebuild parameters (owned_dsum_own_param_mask) ----------------- *
 *
 * `(defn ins [t : T k : int] : T (match t (Leaf) (Node (Leaf) (vec-of k)
 * (Leaf)) (Node l v r) (if (< k (vec-get v 0)) (Node (ins l k) v r) (Node
 * l v (ins r k)))))` hands back a tree built of what it was handed: taking
 * `t` for fresh, and the binders of a match on it (or on one of those) for
 * its own, the value is a fresh deep sum -- each owned binding in it once on
 * a path, its own calls fresh where their arguments there are.  A caller
 * that hands in a fresh tree gets a fresh one back (ov_ds_fresh_call). */
typedef struct {
    const Binding  *self;
    uint32_t        cand;
    Binding *const *params;
    uint32_t        np;
    const Binding  *own[OV_MAX_ALIAS];    /* binders of a match on an owned value */
    uint32_t        nown;
    const Binding  *used[OV_MAX_ALIAS];   /* owned bindings the value took */
    uint32_t        nused;
    const Binding  *let_b[OV_MAX_ALIAS];  /* the value's own `let` locals... */
    const Expr     *let_i[OV_MAX_ALIAS];  /* ...and what they are bound to */
    uint32_t        nlet;
} OvRbd;

static bool ov_rbd_owned(const OvRbd *r, const Binding *b) {
    if (!b) return false;
    for (uint32_t i = 0; i < r->np && i < 32; i++)
        if (r->params[i] == b) return (r->cand >> i) & 1u;
    for (uint32_t i = 0; i < r->nown; i++)
        if (r->own[i] == b) return true;
    return false;
}

static const Expr *ov_rbd_let_init(const OvRbd *r, const Binding *b) {
    for (uint32_t i = r->nlet; i-- > 0;)
        if (r->let_b[i] == b) return r->let_i[i];
    return NULL;
}

/* Take the binding `b` into the value: once on a path. */
static bool ov_rbd_take(OvRbd *r, const Binding *b) {
    for (uint32_t i = 0; i < r->nused; i++)
        if (r->used[i] == b) return false;
    if (r->nused == OV_MAX_ALIAS) return false;
    r->used[r->nused++] = b;
    return true;
}

/* Paths that join: what either took, once. */
static bool ov_rbd_join(OvRbd *r, const Binding *const *other, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        bool have = false;
        for (uint32_t j = 0; j < r->nused && !have; j++) have = r->used[j] == other[i];
        if (have) continue;
        if (r->nused == OV_MAX_ALIAS) return false;
        r->used[r->nused++] = other[i];
    }
    return true;
}

static bool ov_rbd_value(OvRbd *r, const Expr *x, int d);

/* A container argument of a constructor: fresh, or an owned binding or a
 * local of the value's `let` bound fresh, taken once. */
static bool ov_rbd_container(OvRbd *r, const Expr *a, const Expr *lt) {
    if (ov_csum_arg_fresh(a, lt)) return true;
    const Expr *v = ov_peel(ov_csum_arg_value(a, lt));
    if (!v || v->kind != EX_VAR || !v->as.var.binding) return false;
    const Binding *b = v->as.var.binding;
    if (ov_rbd_owned(r, b)) return ov_rbd_take(r, b);
    const Expr *li = ov_rbd_let_init(r, b);
    if (!li || b->is_mut || b->is_mut_cell || !ov_fresh(li, 0)) return false;
    return ov_rbd_take(r, b);
}

static bool ov_rbd_ctor(OvRbd *r, const Expr *c, const Expr *lt, int d) {
    const CtorDef *cd = c->as.call_.ctor;
    for (uint32_t i = 0; i < c->as.call_.n_args && i < cd->n_fields; i++) {
        const Expr *a = c->as.call_.args[i];
        const Expr *v = ov_peel(ov_csum_arg_value(a, lt));
        const Type *at = &a->type;
        if (v && (at->kind == TY_INT || at->kind == TY_UNKNOWN || at->kind == TY_TYVAR))
            at = &v->type;
        if (ov_csum_type_container(at)) {
            if (!ov_rbd_container(r, a, lt)) return false;
            continue;
        }
        if (cd->fields[i].erased_adt || ov_dsum_binder_type(at)) {
            if (!ov_rbd_value(r, v, d + 1)) return false;
        }
    }
    return true;
}

static bool ov_rbd_value(OvRbd *r, const Expr *x, int d) {
    x = ov_peel(x);
    if (!x || d > 48) return false;
    if (x->type.kind == TY_NEVER) return true;
    if (ov_counted_wrapper(x)) return ov_rbd_value(r, x->as.do_.items[x->as.do_.n - 1], d + 1);
    switch (x->kind) {
        case EX_VAR: {
            const Binding *b = x->as.var.binding;
            if (!b) return false;
            if (ov_rbd_owned(r, b)) return ov_rbd_take(r, b);
            const Expr *li = ov_rbd_let_init(r, b);
            if (!li || b->is_mut || b->is_mut_cell) return false;
            return ov_rbd_take(r, b) && ov_rbd_value(r, li, d + 1);
        }
        case EX_CALL: {
            if (x->as.call_.ctor) return ov_rbd_ctor(r, x, NULL, d);
            if (x->as.call_.fn_expr || !call_dispatch_is_static(x) || !ov_dsum_def(&x->type))
                return false;
            if (ov_ds_fresh_call(x) || ov_ds_take_call(x)) return true;
            const Binding *fb = x->as.call_.fn_binding;
            uint32_t m = (fb && fb == r->self) ? r->cand : ov_own_mask(fb);
            if (!m) return false;
            for (uint32_t i = 0; i < 32; i++) {
                if (!(m & (1u << i))) continue;
                if (i >= x->as.call_.n_args || !ov_rbd_value(r, x->as.call_.args[i], d + 1))
                    return false;
            }
            return true;
        }
        case EX_IF: {
            if (!x->as.if_.else_or_null) return false;
            uint32_t n0 = r->nused;
            if (!ov_rbd_value(r, x->as.if_.then_, d + 1)) return false;
            const Binding *a[OV_MAX_ALIAS];
            uint32_t na = r->nused - n0;
            memcpy(a, r->used + n0, na * sizeof a[0]);
            r->nused = n0;
            if (!ov_rbd_value(r, x->as.if_.else_or_null, d + 1)) return false;
            return ov_rbd_join(r, a, na);
        }
        case EX_DO: {
            uint32_t nv = ov_do_value_items(x);
            if (nv == 0) return false;
            return ov_rbd_value(r, x->as.do_.items[nv - 1], d + 1);
        }
        case EX_LET:
        case EX_LETREC: {
            const Expr *b = ov_peel(x->as.let_.body);
            if (b && b->kind == EX_CALL && b->as.call_.ctor) return ov_rbd_ctor(r, b, x, d);
            uint32_t saved = r->nlet;
            for (uint32_t i = 0; i < x->as.let_.n; i++) {
                if (r->nlet == OV_MAX_ALIAS) { r->nlet = saved; return false; }
                r->let_b[r->nlet] = x->as.let_.bindings[i].binding;
                r->let_i[r->nlet++] = x->as.let_.bindings[i].init;
            }
            bool ok = ov_rbd_value(r, x->as.let_.body, d + 1);
            r->nlet = saved;
            return ok;
        }
        case EX_MATCH: {
            const Expr *sc = ov_peel(x->as.match_.scrutinee);
            const Binding *sb = (sc && sc->kind == EX_VAR) ? sc->as.var.binding : NULL;
            bool own = sb && ov_rbd_owned(r, sb);
            if (own && !ov_rbd_take(r, sb)) return false;
            uint32_t n0 = r->nused;
            const Binding *acc[OV_MAX_ALIAS];
            uint32_t nacc = 0;
            for (uint32_t i = 0; i < x->as.match_.n_arms; i++) {
                const MatchArm *arm = &x->as.match_.arms[i];
                const MatchPattern *pt = &arm->pattern;
                uint32_t saved = r->nown;
                if (own && pt->is_var && pt->var_binding) {
                    if (r->nown == OV_MAX_ALIAS) return false;
                    r->own[r->nown++] = pt->var_binding;
                }
                for (uint32_t j = 0; own && pt->bindings && j < pt->n_bindings; j++) {
                    if (!pt->bindings[j] || !ov_dsum_binder_type(&pt->bindings[j]->type))
                        continue;
                    if (r->nown == OV_MAX_ALIAS) return false;
                    r->own[r->nown++] = pt->bindings[j];
                }
                r->nused = n0;
                bool ok = ov_rbd_value(r, arm->body, d + 1);
                r->nown = saved;
                if (!ok) return false;
                for (uint32_t k = n0; k < r->nused; k++) {
                    bool have = false;
                    for (uint32_t q = 0; q < nacc && !have; q++) have = acc[q] == r->used[k];
                    if (have) continue;
                    if (nacc == OV_MAX_ALIAS) return false;
                    acc[nacc++] = r->used[k];
                }
            }
            r->nused = n0;
            return ov_rbd_join(r, acc, nacc);
        }
        default:
            return false;
    }
}

static uint32_t ov_rbd_try(const Binding *b, Binding *const *params, uint32_t n_params,
                          const Expr *body, uint32_t cand) {
    OvRbd r;
    memset(&r, 0, sizeof r);
    r.self = b;
    r.cand = cand;
    r.params = params;
    r.np = n_params;
    return ov_rbd_value(&r, body, 0) ? cand : 0;
}

static uint32_t ov_rb_infer(const Binding *b, Binding *const *params, uint32_t n_params,
                            const Expr *body) {
    if (!b || !body || ov_has_return_visit(body, NULL)) return 0;
    uint32_t cand = 0;
    for (uint32_t i = 0; i < n_params && i < 32; i++) {
        const Binding *p = params[i];
        if (!p || p->is_borrow || p->is_mut || p->is_mut_cell || p->owned_lambda_param ||
            (b->owned_vec_nonretain_mask & (1u << i)) || !ov_dsum_def(&p->type))
            continue;
        cand |= 1u << i;
    }
    if (!cand) return 0;
    uint32_t m = ov_rbd_try(b, params, n_params, body, cand);
    if (m) return m;
    /* (one parameter alone: another may be a view it reads) */
    for (uint32_t i = 0; i < 32; i++) {
        if (!(cand & (1u << i)) || cand == (1u << i)) continue;
        m = ov_rbd_try(b, params, n_params, body, 1u << i);
        if (m) return m;
    }
    return 0;
}

/* P5: binds[k]'s init is a call of a function that lends the deep sums it
 * is handed but for the sub-node it may hand back
 * (owned_dsum_part_param_mask), each such argument fresh there or an
 * earlier local of the `let` bound fresh, not `^mut`, named there once and
 * only lent everywhere else -- `(let [a (mk 3) b (tl a)] ...)`.  The value
 * is then the scope's own: the scope walks `a` but for it
 * (ov_part_later_init), and its own drop frees the rest. */
static bool ov_part_call_over_locals(const LetBinding *binds, uint32_t n_binds, uint32_t k,
                                     const Expr *body) {
    const Expr *c = ov_peel(binds[k].init);
    if (!c || c->kind != EX_CALL || c->as.call_.ctor || c->as.call_.fn_expr ||
        !call_dispatch_is_static(c) || !ov_dsum_def(&c->type))
        return false;
    const Binding *fb = c->as.call_.fn_binding;
    uint32_t msk = ov_part_mask(fb);
    if (!msk || !fb->is_global) return false;
    for (uint32_t i = 0; i < 32; i++) {
        if (!(msk & (1u << i))) continue;
        if (i >= c->as.call_.n_args) return false;
        const Expr *arg = c->as.call_.args[i];
        if (ov_dsum_fresh(arg)) continue;
        const Expr *pa = ov_peel(arg);
        if (!pa || pa->kind != EX_VAR || !pa->as.var.binding) return false;
        const Binding *lb = pa->as.var.binding;
        uint32_t j = 0;
        while (j < k && binds[j].binding != lb) j++;
        /* (bound fresh, or itself to such a call -- `(let [a (mk 3) b (tl
         * a) c (tl b)] ...)`, each walked but for the next) */
        if (j == k || lb->is_mut || lb->is_mut_cell || lb->is_global || lb->is_param ||
            !(ov_dsum_fresh(binds[j].init) || ov_part_call_over_locals(binds, n_binds, j, body)))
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
        w.exempt[w.n_exempt++] = pa;
        if (arg != pa) w.exempt[w.n_exempt++] = arg;
        bool freed = false;
        if (!ov_scope_walk(&w, later, nl, body, false, &freed) || freed) return false;
    }
    return true;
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
    if (ov_part_call_over_locals(binds, n_binds, k, body)) return true;
    OvDs s;
    memset(&s, 0, sizeof s);
    s.fol_binds = binds;
    s.fol_n = n_binds;
    s.fol_k = k;
    s.fol_body = body;
    if (!ov_ds_tail(&s, binds[k].init, 0) || s.nl == 0) return false;
    for (uint32_t q = 0; q < s.nl; q++) {
        const Expr *loc = s.locs[q];
        const Binding *lb = loc->as.var.binding;
        uint32_t j = 0;
        while (j < k && binds[j].binding != lb) j++;
        if (j == k || !lb || lb->is_mut || lb->is_mut_cell || lb->is_global || lb->is_param)
            return false;
        const Expr *in = binds[j].init;
        /* (a deep sum local itself built over earlier locals of the `let` --
         * a chain of rebuild calls, `u (app t (mk 1)) w (app u (mk 2))` --
         * owns all of them in its turn) */
        if (ov_is_container(&lb->type) ? !ov_fresh(in, 0)
            : ov_dsum_def(&lb->type)    ? !ov_dsum_fresh(in) &&
                                              !ov_dsum_fresh_over_locals(binds, n_binds, j, body)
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

/* ---- P5: a `^mut` deep sum local ------------------------------------------ *
 *
 * `(let [^mut acc (mk 2)] ... (set! acc (Cons (vec-of i) acc)) ... (sum acc))`:
 * each `set!` frees what of the old value the new one lets go of -- a deep
 * sum place's R1 (ov_ds_tail, the local as its `g`: a push, a pop, a part or
 * rebuild call over it, a fresh value) and its free (tur-owned-sum-walk
 * around the new value's word, `depth` levels of push; -1 when a rebuild call
 * took the old value over) -- and the scope frees the last value.  All or
 * nothing: every `set!` of it must sit where no view of its old value can be
 * live (ov_mds_walk), every new value pass R1, and the rest of the scope only
 * lend it (ov_scope_walk, each `set!` taken as given).  Else nothing changes,
 * and its nodes leak as they always have -- never a new refusal. */

/* The deep sum local `v`'s walk drop (ov_dsum_free_named), elaborated by the
 * name `v` resolves to here -- moved or not: the drop is the scope's own
 * reference, not a use after a move.  The caller retargets it to `v`. */
static Expr *ov_dsum_drop_call(Elab *e, const Binding *v, Span span) {
    Binding *named = scope_lookup(e->scope, v->name);
    if (!named || named->is_global) return NULL;
    bool sb = g_ov_building_drop;
    g_ov_building_drop = true;
    g_ov_csum_free_local = true;
    bool was_moved = named->is_moved;
    Span moved_at = named->moved_at;
    named->is_moved = false;
    Expr *call = elab_form(e, ov_dsum_free_named(e, v->name->name, span));
    named->is_moved = was_moved;
    named->moved_at = moved_at;
    g_ov_csum_free_local = false;
    g_ov_building_drop = sb;
    return call;
}

/* P7: `(set! G v)` on an optional container place: the container place's
 * rewrite, with the free looking inside the old option,
 *   (match __ov_place_old (Some __ov_place_c) (do FREE(__ov_place_c) 0) (None) 0). */
static Form *ov_optc_free_named(Elab *e, const Type *t, const char *old, Span sp);
static Form *ov_csum_free_named(Elab *e, const Type *t, const char *old, int64_t id,
                                 Span sp);

/* `(match OLD (Some __ov_place_c) (do FREE(__ov_place_c) 0) (None) 0)` for
 * an optional container of type `t` bound to OLD. */
static Form *ov_optc_free_named(Elab *e, const Type *t, const char *old, Span sp) {
    return ov_optc_free_of(e, t, form_sym(e->arena, sp, intern_cstr(e->st, old)), sp);
}

/* ...the same over the form `scrut`, read once (`(. r xs)`, a struct
 * local's optional container field). */
static Form *ov_optc_free_of(Elab *e, const Type *t, Form *scrut, Span sp) {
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
                     scrut,
                     form_list(a, sp, some_i, 2),
                     form_list(a, sp, do_i, 3),
                     form_list(a, sp, none_i, 1),
                     form_int(a, sp, 0) };
    return form_list(a, sp, m_i, 6);
}

static Form *ov_sym_target(Elab *e, const void *ud, Span span) {
    return form_sym(e->arena, span, intern_cstr(e->st, (const char *)ud));
}

/* P7: a Form that reads an rc handle field or a glued sum field of a
 * struct place, `(. g h)` / `(.h g)`: the place. */
static bool ov_glued_sum_one_box(const Type *t);

/* ---- R2 for a container place: every use lends it ---- */

/* `(do (tur-owned-place-enter ID) ... (defer ...) X)`: ov_wrap_counted's. */
static bool ov_counted_wrapper(const Expr *x) {
    if (!x || x->kind != EX_DO || x->as.do_.n < 3) return false;
    const Expr *c = ov_peel(x->as.do_.items[0]);
    return c && c->kind == EX_CALL && !c->as.call_.fn_expr && c->as.call_.fn_binding &&
           ov_sym_is(c->as.call_.fn_binding->name, "tur-owned-place-enter");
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

/* returned-sum-closure-payload-never-dropped: `(match (mk-some k) (Some h)
 * (h 10) None 0)` -- a sum of closures a function returns, matched in place
 * -- had no `let` to hang the closures' drop on.  The scrutinee is bound to
 * one, `(let [__sc_N (mk-some k)] (match __sc_N ...))`; the emitter frees
 * the live arm's closures at its exit when the callee builds them fresh and
 * the arms only invoke them, as for a local the program names.  A direct
 * call of a user function, or the constructor written in place, `(match (On
 * (fn ...)) ...)`; the interpreter frees nothing, so it is left alone there.
 * The match as it should be stored. */
/* closure-sum-field-handed-out-leaks: `(.b (get-v 10))`, `(.n (V (E) 7))` --
 * a field read of a struct temporary (a constructor written there, or a call
 * of a user function) whose type keeps a closure sum in a field.  Nothing
 * named the temporary, so nothing freed what the read does not take: the
 * read field's box, and the struct's other closure-sum fields.  It is bound,
 * `(let [__st_N (get-v 10)] (.b __st_N))`, and the emitter's struct-local
 * drop frees those when the source built them fresh (struct_scp_init_fresh,
 * struct_scp_handout_field).  Only a struct whose other fields are plain
 * values: a temporary that also holds a container or a function is left to
 * the passes that own those.  The interpreter frees nothing, so it is left
 * alone there.  The read as it should be stored. */
static bool ov_cstemp_plain_kind(TypeKind k) {
    switch (k) {
        case TY_INT: case TY_BOOL: case TY_FLOAT: case TY_NIL: case TY_CSTR:
        case TY_INT8: case TY_INT16: case TY_INT32: case TY_INT64:
        case TY_UINT8: case TY_UINT16: case TY_UINT32: case TY_UINT64:
        case TY_FLOAT32: case TY_FLOAT64:
            return true;
        default:
            return false;
    }
}
Expr *elab_bind_closure_sum_struct_temp(Elab *e, Expr *gf) {
    OV_ENTER(e);
    if (!gf || gf->kind != EX_GET_FIELD || g_interpret_mode) return gf;
    Expr *s = gf->as.get_field_.struct_expr;
    const Expr *ps = s;
    while (ps && ps->kind == EX_ASCRIBE) ps = ps->as.ascribe_.inner;
    if (!ps || ps->kind != EX_CALL || ps->as.call_.fn_expr || ps->as.call_.ptr_sig) return gf;
    if (ps->as.call_.ctor) {
        if (ps->as.call_.n_args == 0) return gf;
    } else {
        const Binding *fb = ps->as.call_.fn_binding;
        if (fb && fb->source_binding) fb = fb->source_binding;
        if (!fb || !fb->source_fn_def) return gf;
    }
    const AdtDef *def = gf->as.get_field_.adt_def;
    const CtorDef *c = gf->as.get_field_.adt_ctor;
    if (!def || !c || def->n_ctors != 1 || def->is_heap || def->is_opaque ||
        def->n_type_params > 0 || s->type.kind != TY_ADT)
        return gf;
    bool any_sum = false;
    for (uint32_t j = 0; j < c->n_fields; j++) {
        const CtorField *cf = &c->fields[j];
        if (ov_cstruct_field_csum(c, j)) { any_sum = true; continue; }
        if (cf->erased_adt || !ov_cstemp_plain_kind(cf->full_type ? cf->full_type->kind : cf->kind))
            return gf;
    }
    if (!any_sum) return gf;
    Span sp = gf->span;
    char nm[40];
    snprintf(nm, sizeof nm, "__st_%u", elab_fresh_id(e));
    Binding *tb = binding_new(e, intern_cstr(e->st, nm), s->type, false, false, sp);
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    memset(lb, 0, sizeof *lb);
    lb->binding = tb;
    lb->init = s;
    Expr *v = expr_new(e->arena, EX_VAR, s->type, sp);
    v->as.var.binding = tb;
    gf->as.get_field_.struct_expr = v;
    Expr *let = expr_new(e->arena, EX_LET, gf->type, sp);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = gf;
    return let;
}

/* An `rc` whose pointee cannot hold a closure: a plain value, or a
 * non-generic one-constructor struct of plain values. */
static bool ov_rc_of_plain(Type t) {
    if (t.kind != TY_RC) return false;
    if (t.as.rc.inner != TY_ADT) return ov_cstemp_plain_kind(t.as.rc.inner);
    const AdtDef *d = t.as.rc.adt_def;
    if (!d || d->n_ctors != 1 || !d->ctors || !d->ctors[0] || d->n_type_params > 0)
        return false;
    const CtorDef *c = d->ctors[0];
    for (uint32_t j = 0; j < c->n_fields; j++) {
        const CtorField *cf = &c->fields[j];
        if (cf->erased_adt || cf->drop_inner_def) return false;
        if (!ov_cstemp_plain_kind(cf->full_type ? cf->full_type->kind : cf->kind)) return false;
    }
    return true;
}

/* The rc field read of a `let` elab_bind_rc_struct_temp built, or NULL: one
 * binding, a body `(do (.f __st_N) (defer (rc/drop (.g __st_N)))...)`. */
static const Expr *elab_rc_temp_bound_read(const Expr *let) {
    if (!let || let->kind != EX_LET || let->as.let_.n != 1) return NULL;
    const Binding *tb = let->as.let_.bindings[0].binding;
    const Expr *body = let->as.let_.body;
    if (!tb || !tb->name || strncmp(tb->name->name, "__st_", 5) != 0) return NULL;
    if (!body || body->kind != EX_DO || body->as.do_.n < 1) return NULL;
    const Expr *rd = body->as.do_.items[0];
    if (!rd || rd->kind != EX_GET_FIELD || rd->type.kind != TY_RC) return NULL;
    const Expr *sv = rd->as.get_field_.struct_expr;
    if (!sv || sv->kind != EX_VAR || sv->as.var.binding != tb) return NULL;
    for (uint32_t i = 1; i < body->as.do_.n; i++) {
        const Expr *d = body->as.do_.items[i];
        if (!d || d->kind != EX_DEFER || !d->as.defer_.is_drop_glue) return NULL;
        const Expr *dr = d->as.defer_.body;
        if (!dr || dr->kind != EX_RC_DROP) return NULL;
        const Expr *f = dr->as.rc_drop_.expr;
        if (!f || f->kind != EX_GET_FIELD) return NULL;
        const Expr *fv = f->as.get_field_.struct_expr;
        if (!fv || fv->kind != EX_VAR || fv->as.var.binding != tb) return NULL;
    }
    return rd;
}

/* rc-field-of-temp-struct-never-released: is `gf` a read of an `rc` field off
 * a struct a call (or a constructor written there) returns, whose other
 * fields are plain values or rc handles?  Its count is the temporary's own
 * (see below), and nothing else names the temporary, so the read is a
 * FRESH rc (elab_rc_operand_is_fresh): a reader that releases a fresh
 * operand releases it.  The temporary's other rc fields keep theirs. */
bool elab_rc_field_of_owned_temp(const Expr *gf) {
    const Expr *ps = NULL;
    /* The control hoist's `(let [__ctlhoist_N (wrap r)] (.h __ctlhoist_N))`
     * (a unit with an effect -- the interpreter's always has one) is the
     * same read: the hoisted local is not dropped. */
    if (gf && elab_let_is_ctl_hoist(gf) && gf->as.let_.n == 1) {
        const Expr *body = gf->as.let_.body;
        while (body && body->kind == EX_ASCRIBE) body = body->as.ascribe_.inner;
        if (!body || body->kind != EX_GET_FIELD) return false;
        const Expr *sv = body->as.get_field_.struct_expr;
        while (sv && sv->kind == EX_ASCRIBE) sv = sv->as.ascribe_.inner;
        if (!sv || sv->kind != EX_VAR ||
            sv->as.var.binding != gf->as.let_.bindings[0].binding)
            return false;
        ps = gf->as.let_.bindings[0].init;
        gf = body;
    } else if (gf && gf->kind == EX_LET) {
        /* elab_bind_rc_struct_temp's binding of an rc field read whose
         * struct has another rc field: `(let [__st_N (two r)] (do (.p __st_N)
         * (defer (rc/drop (.q __st_N)))))` -- the read is the temporary's
         * count, the other fields are dropped at the let's exit. */
        const Expr *rd = elab_rc_temp_bound_read(gf);
        if (!rd) return false;
        ps = gf->as.let_.bindings[0].init;
        gf = rd;
    }
    if (!gf || gf->kind != EX_GET_FIELD || gf->type.kind != TY_RC) return false;
    if (!ps) ps = gf->as.get_field_.struct_expr;
    while (ps && ps->kind == EX_ASCRIBE) ps = ps->as.ascribe_.inner;
    if (!ps || ps->kind != EX_CALL || ps->as.call_.fn_expr || ps->as.call_.ptr_sig) return false;
    if (ps->as.call_.ctor) {
        if (ps->as.call_.n_args == 0) return false;
    } else {
        const Binding *fb = ps->as.call_.fn_binding;
        if (fb && fb->source_binding) fb = fb->source_binding;
        if (!fb || !fb->source_fn_def || fb->is_extern_c) return false;
    }
    const AdtDef *def = gf->as.get_field_.adt_def;
    const CtorDef *c = gf->as.get_field_.adt_ctor;
    if (!def || !c || def->n_ctors != 1 || def->is_heap || def->is_opaque ||
        def->n_type_params > 0 || ps->type.kind != TY_ADT)
        return false;
    for (uint32_t j = 0; j < c->n_fields; j++) {
        const CtorField *cf = &c->fields[j];
        TypeKind k = cf->full_type ? cf->full_type->kind : cf->kind;
        if (cf->erased_adt || cf->drop_inner_def) return false;
        if (k != TY_RC && k != TY_FN && !ov_cstemp_plain_kind(k)) return false;
    }
    return true;
}

/* rc-field-of-temp-struct-never-released: `(.n (wrap r))` -- a plain field
 * read off a struct a call (or a constructor written there) returns, whose
 * type holds an `rc` field.  Nothing named the temporary, so its rc fields
 * kept their counts.  Every such count is the struct's own -- a constructor
 * clones a shared view it is given, a result that is a shared view takes a
 * count, and a parameter the callee keeps arrives with one -- so the
 * temporary is bound, `(let [__st_N (wrap r)] (.n __st_N))`, and the local's
 * scope exit releases them, on both engines.  Only a struct whose other
 * fields are plain values, and a read of one of those: a read of the rc
 * field itself is left alone. */
Expr *elab_bind_rc_struct_temp(Elab *e, Expr *gf) {
    OV_ENTER(e);
    if (!gf || gf->kind != EX_GET_FIELD) return gf;
    Expr *s = gf->as.get_field_.struct_expr;
    const Expr *ps = s;
    while (ps && ps->kind == EX_ASCRIBE) ps = ps->as.ascribe_.inner;
    if (!ps || ps->kind != EX_CALL || ps->as.call_.fn_expr || ps->as.call_.ptr_sig) return gf;
    if (ps->as.call_.ctor) {
        if (ps->as.call_.n_args == 0) return gf;
    } else {
        const Binding *fb = ps->as.call_.fn_binding;
        if (fb && fb->source_binding) fb = fb->source_binding;
        if (!fb || !fb->source_fn_def) return gf;
    }
    const AdtDef *def = gf->as.get_field_.adt_def;
    const CtorDef *c = gf->as.get_field_.adt_ctor;
    if (!def || !c || def->n_ctors != 1 || def->is_heap || def->is_opaque ||
        def->n_type_params > 0 || s->type.kind != TY_ADT)
        return gf;
    /* A read of an rc field hands that field's count out (see
     * elab_rc_field_of_owned_temp), so it is bound only when ANOTHER rc field
     * is there to release; `skip` is the read field, which is not dropped. */
    uint32_t skip = UINT32_MAX;
    if (gf->type.kind == TY_RC) {
        skip = gf->as.get_field_.field_idx;
        if (skip >= c->n_fields) return gf;
        const CtorField *rf = &c->fields[skip];
        if ((rf->full_type ? rf->full_type->kind : rf->kind) != TY_RC) return gf;
    } else if (!ov_cstemp_plain_kind(gf->type.kind)) {
        return gf;
    }
    bool any_rc = false, any_fn = false;
    for (uint32_t j = 0; j < c->n_fields; j++) {
        const CtorField *cf = &c->fields[j];
        TypeKind k = cf->full_type ? cf->full_type->kind : cf->kind;
        if (cf->erased_adt || cf->drop_inner_def) return gf;
        if (k == TY_RC) { if (j != skip) any_rc = true; continue; }
        if (k == TY_FN) { any_fn = true; continue; }
        if (!ov_cstemp_plain_kind(k)) return gf;
    }
    /* fnfield-of-temp-struct-never-released: closures beside the rc fields
     * are owned by the bound temp as elab_bind_fnfield_struct_temp's is.
     * The interpreter never frees a closure, so there only the rc fields
     * count. */
    bool own_fn = any_fn && !g_interpret_mode && elab_type_owns_boxed_fnfield(s->type) &&
                  (!fnfield_result_can_carry(gf->type) || ov_rc_of_plain(gf->type)) &&
                  !elab_owned_struct_owns_containers(&s->type);
    if (!any_rc && !own_fn) return gf;
    Span sp = gf->span;
    char nm[40];
    snprintf(nm, sizeof nm, "__st_%u", elab_fresh_id(e));
    Binding *tb = binding_new(e, intern_cstr(e->st, nm), s->type, false, false, sp);
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    memset(lb, 0, sizeof *lb);
    lb->binding = tb;
    lb->init = s;
    Expr *v = expr_new(e->arena, EX_VAR, s->type, sp);
    v->as.var.binding = tb;
    gf->as.get_field_.struct_expr = v;
    /* The body is the read, then one `(defer (rc/drop (.f __st_N)))` per rc
     * field -- what an elaborated `let` of the struct appends
     * (byvalue-struct-field-leak, elab_forms.c). */
    uint32_t n_rc = 0;
    for (uint32_t j = 0; j < c->n_fields; j++)
        if (j != skip &&
            (c->fields[j].full_type ? c->fields[j].full_type->kind : c->fields[j].kind) == TY_RC)
            n_rc++;
    Expr **items = (Expr **)arena_alloc(e->arena, (1 + n_rc) * sizeof(Expr *));
    uint32_t ni = 0;
    items[ni++] = gf;
    for (uint32_t j = 0; j < c->n_fields; j++) {
        const CtorField *cf = &c->fields[j];
        if (j == skip || (cf->full_type ? cf->full_type->kind : cf->kind) != TY_RC) continue;
        Expr *sv = expr_new(e->arena, EX_VAR, s->type, sp);
        sv->as.var.binding = tb;
        Expr *fr = expr_new(e->arena, EX_GET_FIELD,
                            cf->full_type ? *cf->full_type : type_from_kind(TY_RC), sp);
        fr->as.get_field_.struct_expr = sv;
        fr->as.get_field_.field_idx = j;
        fr->as.get_field_.adt_def = def;
        fr->as.get_field_.adt_ctor = c;
        Expr *drop = expr_new(e->arena, EX_RC_DROP, TYPE_NIL, sp);
        drop->as.rc_drop_.expr = fr;
        Expr *d = expr_new(e->arena, EX_DEFER, TYPE_NIL, sp);
        d->as.defer_.body = drop;
        Binding **caps = (Binding **)arena_alloc(e->arena, sizeof(Binding *));
        caps[0] = tb;
        d->as.defer_.captures = caps;
        d->as.defer_.n_captures = 1;
        d->as.defer_.is_drop_glue = true;
        items[ni++] = d;
    }
    Expr *body = expr_new(e->arena, EX_DO, gf->type, sp);
    body->as.do_.items = items;
    body->as.do_.n = ni;
    Expr *let = expr_new(e->arena, EX_LET, gf->type, sp);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = body;
    /* The ownership walk is handed the let as it would be with no drops:
     * each drop defer captures the temp to read an rc field at scope exit,
     * which the walk takes for a copy of the closures leaving -- it reads
     * no closure, and runs beside the free.  A read of an rc field the walk
     * takes for the closures leaving as the result too; its pointee was
     * checked above to hold none (ov_rc_of_plain), so the walk sees a body
     * that reads nothing. */
    if (own_fn) {
        Expr *shadow = expr_new(e->arena, EX_LET, gf->type, sp);
        shadow->as.let_.bindings = lb;
        shadow->as.let_.n = 1;
        shadow->as.let_.body = gf->type.kind == TY_RC
            ? expr_new(e->arena, EX_NIL_LIT, TYPE_NIL, sp) : gf;
        elab_fnfield_own_arg_temp(e, tb, s, shadow);
    }
    return let;
}

/* fnfield-of-temp-struct-never-released: `(.n (mk 4))` -- a plain field read
 * off a struct a call returns, whose `fn` fields own the closures the callee
 * built.  Nothing named the temporary, so nothing freed them; the same read
 * through `(let [m (mk 4)] (.n m))` is clean.  Bind it, `(let [__fst_N (mk
 * 4)] (.n __fst_N))`, and let the temp own the closures as a call argument's
 * temp does (elab_fnfield_own_arg_temp): the end-of-program walk frees them
 * when the init built them fresh.  Compiled only, as there. */
Expr *elab_bind_fnfield_struct_temp(Elab *e, Expr *gf) {
    OV_ENTER(e);
    if (g_interpret_mode || !gf || gf->kind != EX_GET_FIELD) return gf;
    if (!ov_cstemp_plain_kind(gf->type.kind)) return gf;
    Expr *s = gf->as.get_field_.struct_expr;
    const Expr *ps = s;
    while (ps && ps->kind == EX_ASCRIBE) ps = ps->as.ascribe_.inner;
    if (!ps || ps->kind != EX_CALL || ps->as.call_.fn_expr || ps->as.call_.ptr_sig) return gf;
    if (!s || s->type.kind != TY_ADT || !elab_type_owns_boxed_fnfield(s->type) ||
        elab_owned_struct_owns_containers(&s->type))
        return gf;
    const AdtDef *def = gf->as.get_field_.adt_def;
    const CtorDef *c = gf->as.get_field_.adt_ctor;
    if (!def || !c || def->n_ctors != 1 || def->is_heap || def->is_opaque ||
        def->n_type_params > 0)
        return gf;
    /* Only closures beside plain values: an rc or container field is the
     * business of the passes above. */
    for (uint32_t j = 0; j < c->n_fields; j++) {
        const CtorField *cf = &c->fields[j];
        TypeKind k = cf->full_type ? cf->full_type->kind : cf->kind;
        if (cf->erased_adt || cf->drop_inner_def) return gf;
        if (k == TY_FN) continue;
        if (!ov_cstemp_plain_kind(k)) return gf;
    }
    Span sp = gf->span;
    char nm[40];
    snprintf(nm, sizeof nm, "__fst_%u", elab_fresh_id(e));
    Binding *tb = binding_new(e, intern_cstr(e->st, nm), s->type, false, false, sp);
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    memset(lb, 0, sizeof *lb);
    lb->binding = tb;
    lb->init = s;
    Expr *v = expr_new(e->arena, EX_VAR, s->type, sp);
    v->as.var.binding = tb;
    gf->as.get_field_.struct_expr = v;
    Expr *let = expr_new(e->arena, EX_LET, gf->type, sp);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = gf;
    elab_fnfield_own_arg_temp(e, tb, s, let);
    return let;
}

/* sum-local-of-closure-struct-leaks: a by-value sum whose closures all sit in
 * a struct one of its constructors boxes -- `(defdata Slot (Full Handler)
 * (Empty))` over `(defstruct Handler [f : (fn [int] int) n : int])` -- the
 * emitter's sum_bcs_walk shape: non-generic, not recursive, two or more
 * constructors, every field a plain value or such a boxed struct (closures
 * and plain values only), at least one. */
static bool ov_bcs_struct(const AdtDef *sd) {
    if (!sd || sd->is_heap || sd->is_opaque || sd->is_copy || sd->n_type_params > 0 ||
        sd->n_ctors != 1 || !sd->ctors || !sd->ctors[0])
        return false;
    const CtorDef *c = sd->ctors[0];
    bool any = false;
    for (uint32_t fi = 0; fi < c->n_fields; fi++) {
        const CtorField *f = &c->fields[fi];
        if (f->drop_inner_def || f->erased_adt) return false;
        if (f->full_type && f->full_type->kind == TY_FN) { any = true; continue; }
        if (!ov_cstemp_plain_kind(f->full_type ? f->full_type->kind : f->kind)) return false;
    }
    return any;
}
static bool ov_bcs_sum(const Type *t) {
    if (!t || t->kind != TY_ADT || !t->as.adt_.def) return false;
    const AdtDef *def = t->as.adt_.def;
    if (def->is_heap || def->is_opaque || def->is_copy || def->n_ctors < 2 ||
        def->n_type_params > 0 || def->is_self_recursive || !def->ctors)
        return false;
    bool any = false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        if (!c) return false;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            if (f->drop_inner_def) {
                if (!ov_bcs_struct(f->drop_inner_def)) return false;
                any = true;
                continue;
            }
            if (f->erased_adt ||
                !ov_cstemp_plain_kind(f->full_type ? f->full_type->kind : f->kind))
                return false;
        }
    }
    return any;
}
/* ...or such a struct as the payload of a stdlib Option/Result monomorph,
 * `(Option Handler)`, boxed as a ros pointer -- the emitter's vsp_bcs_ok. */
static bool ov_vsp_bcs_sum(const Type *t) {
    AdtDef *def = NULL;
    Type args[16];
    uint8_t n_args = 0;
    if (!t || !type_extract_adt_app(t, &def, args, &n_args) || !def) return false;
    if (def->is_heap || def->is_opaque || def->n_ctors < 2 ||
        def->is_self_recursive || !def->ctors)
        return false;
    bool any = false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        if (!c) return false;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *fld = &c->fields[fi];
            /* generic-sum-ctor-erased-struct-field-passed-unboxed: a generic
             * sum's monomorph keeps a concrete closure-owning struct as an
             * erased box word (full_type NULL, erased_adt the struct) -- the
             * same box, released the same way (emit_expr's
             * vsp_erased_bcs_field). */
            if (!fld->full_type && t->kind == TY_APP && def->n_type_params > 0 &&
                fld->drop_inner_def && fld->erased_adt == fld->drop_inner_def &&
                ov_bcs_struct(fld->drop_inner_def) && fld->drop_inner_def->needs_drop_glue) {
                any = true;
                continue;
            }
            if (!fld->full_type) return false;
            Type resolved = substitute_adt_app_type_owned(fld->full_type, def, args);
            bool boxed = adt_field_is_ros_pointer_box(def, &resolved);
            bool bcs = boxed && resolved.kind == TY_ADT &&
                       ov_bcs_struct(resolved.as.adt_.def) &&
                       resolved.as.adt_.def->needs_drop_glue;
            TypeKind rk = resolved.kind;
            free_struct_app_type(resolved);
            if (bcs) { any = true; continue; }
            if (!boxed && !ov_cstemp_plain_kind(rk)) return false;
        }
    }
    return any;
}

/* ...the sums elab_hoist_closure_sum_scrutinee binds, asked by the call
 * argument binder (elab_call_bind_csum_args): a by-value sum of closures, or
 * one whose closures sit in a boxed struct. */
bool elab_type_is_closure_sum(const Type *t) {
    return t && (ov_fsum_elem(t) || ov_bcs_sum(t) || ov_vsp_bcs_sum(t));
}

Expr *elab_hoist_closure_sum_scrutinee(Elab *e, Expr *m) {
    OV_ENTER(e);
    if (!m || m->kind != EX_MATCH || g_interpret_mode) return m;
    Expr *sc = m->as.match_.scrutinee;
    Expr *ps = sc;
    while (ps && ps->kind == EX_ASCRIBE) ps = ps->as.ascribe_.inner;
    /* `(match (.b (get-v 10)) ..)`, its struct now bound by
     * elab_bind_closure_sum_struct_temp: `(match (let [__st_N (get-v 10)] (.b
     * __st_N)) ..)`.  The match moves inside the `let`, so the struct local's
     * drop runs after the arms that call what the field binds rather than
     * before them -- a `let` scrutinee hands its value out, which frees the
     * box but leaves the closures to no one. */
    if (ps && ps->kind == EX_LET && ps->as.let_.n == 1 && ps->as.let_.bindings[0].binding &&
        ps->as.let_.bindings[0].binding->name &&
        strncmp(ps->as.let_.bindings[0].binding->name->name, "__st_", 5) == 0 &&
        ps->as.let_.body && ps->as.let_.body->kind == EX_GET_FIELD) {
        m->as.match_.scrutinee = ps->as.let_.body;
        ps->as.let_.body = m;
        ps->type = m->type;
        return ps;
    }
    if (!ps || ps->kind != EX_CALL || ps->as.call_.fn_expr) return m;
    if (ps->as.call_.ctor) {
        /* The constructor written right there, `(match (On (fn ...)) ...)`. */
        if (ps->as.call_.n_args == 0) return m;
    } else {
        const Binding *fb = ps->as.call_.fn_binding;
        if (fb && fb->source_binding) fb = fb->source_binding;
        if (!fb || !fb->source_fn_def) return m;
    }
    if (!ov_fsum_elem(&sc->type) && !ov_bcs_sum(&sc->type) && !ov_vsp_bcs_sum(&sc->type))
        return m;
    Span sp = m->span;
    char nm[40];
    snprintf(nm, sizeof nm, "__sc_%u", elab_fresh_id(e));
    Binding *tb = binding_new(e, intern_cstr(e->st, nm), sc->type, false, false, sp);
    LetBinding *lb = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
    memset(lb, 0, sizeof *lb);
    lb->binding = tb;
    lb->init = sc;
    Expr *v = expr_new(e->arena, EX_VAR, sc->type, sp);
    v->as.var.binding = tb;
    m->as.match_.scrutinee = v;
    Expr *let = expr_new(e->arena, EX_LET, m->type, sp);
    let->as.let_.bindings = lb;
    let->as.let_.n = 1;
    let->as.let_.body = m;
    return let;
}

/* The part reads elab_owned_hoist_fresh_field_src bound out, most recent
 * last: the `let` it made, the read (its struct now the `let`'s local) and
 * the struct it bound -- so a field read of the part, `(.ys (.inn (mk0)))`,
 * reads through to the container leaf (a ring; reads nest within one form). */
#define OV_FSRC_PARTS 64
static struct { const Expr *let; Expr *read; Expr **rslot; Expr *src; } s_fsrc_parts[OV_FSRC_PARTS];
static uint32_t s_fsrc_part_next;
static void ov_reset_fsrc_parts(void) {
    memset(s_fsrc_parts, 0, sizeof s_fsrc_parts);
    s_fsrc_part_next = 0;
}


/* ---- owned-param-wrapped-in-sum-other-path-leaks ------------------------ *
 * A fresh argument handed to a parameter the callee wraps in its value
 * (owned_wrap_param_mask) on one path and only lends on the others: bound
 * ahead of the call, and freed after it unless the value holds it -- a word
 * compare against each field of the live constructor that may. */
static bool ov_tco_cannot_hold(const Type *t, const AdtDef *self, int depth);

/* Field `fi` of `c` of the sum `def` (type arguments `args`), an owned spine;
 * false for a field kept behind a box of its own (drop_inner_def). */
static bool ov_wrap_res_field(const AdtDef *def, Type *args, uint8_t n, const CtorDef *c,
                              uint32_t fi, Type *out) {
    const Type *ft = c->fields[fi].full_type;
    if (!ft) {
        if (c->fields[fi].drop_inner_def) return false;
        memset(out, 0, sizeof *out);
        out->kind = c->fields[fi].kind;
        return true;
    }
    *out = n ? substitute_adt_app_type_owned(ft, def, args) : clone_struct_app_type(*ft);
    return true;
}

/* The def of the sum `rt` a call returns, when a guard can tell whether it
 * holds an argument of the container type `at`: each field of each
 * constructor is `at` itself (compared by word) or a type that cannot hold
 * a container, at least one is `at`, and `at`'s own elements cannot hold
 * one.  Anything else might hold the argument where no compare sees it:
 * NULL, and the argument is left to leak. */
/* (owned-param-wrapped-in-sum-other-path-leaks: set by the guard and the
 * fresh-argument hoist, whose compare can look one struct deep -- not by
 * ov_wrap_view_call, which follows a binder of the argument's own type) */
static bool g_ov_wrap_nested;
/* A by-value struct field type `ft` whose own fields are each `at` (compared
 * by word, through a read of the field) or a type that cannot hold a
 * container: how many are `at`, or 0. */
static uint32_t ov_wrap_nested_fields(const Type *ft, const Type *at) {
    const AdtDef *sd = ov_byval_struct(ft);
    if (!sd) return 0;
    const CtorDef *sc = sd->ctors[0];
    uint32_t n = 0;
    for (uint32_t k = 0; k < sc->n_fields; k++) {
        const CtorField *f = &sc->fields[k];
        if (!f->name || f->drop_inner_def || f->erased_adt) return 0;
        if (!f->full_type) {
            if (!ov_scalar_kind(f->kind)) return 0;
            continue;
        }
        if (type_eq(*f->full_type, *at)) {
            n++;
            continue;
        }
        if (!ov_tco_cannot_hold(f->full_type, NULL, 0)) return 0;
    }
    return n;
}
static const AdtDef *ov_wrap_res_def(const Type *rt, const Type *at, Type *args, uint8_t *n) {
    *n = 0;
    const AdtDef *def = NULL;
    if (!rt || !at) return NULL;
    if (rt->kind == TY_ADT) {
        def = rt->as.adt_.def;
        if (!def || def->n_type_params) return NULL;
    } else {
        AdtDef *d = NULL;
        if (!type_extract_adt_app(rt, &d, args, n) || !d || *n != d->n_type_params) return NULL;
        def = d;
    }
    if (def->is_opaque || def->n_ctors == 0) return NULL;
    Type ev, ek;
    memset(&ev, 0, sizeof ev);
    memset(&ek, 0, sizeof ek);
    OvKind k = ov_container_kind(at, &ev, &ek);
    if (k == OC_NONE || !ov_tco_cannot_hold(&ev, NULL, 0) ||
        ((k == OC_MAP || k == OC_MUTMAP) && !ov_tco_cannot_hold(&ek, NULL, 0)))
        return NULL;
    bool any = false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        if (!c) return NULL;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            Type ft;
            if (!ov_wrap_res_field(def, args, *n, c, fi, &ft)) return NULL;
            bool same = type_eq(ft, *at);
            bool ok = same || ov_tco_cannot_hold(&ft, NULL, 0);
            if (!ok && g_ov_wrap_nested && ov_wrap_nested_fields(&ft, at)) ok = same = true;
            free_struct_app_type(ft);
            if (!ok) return NULL;
            any |= same;
        }
    }
    return any ? def : NULL;
}

/* self-tail-call-fresh-container-leaks: can a value of `t` hold a container
 * (or anything that points at one)?  True only for what provably cannot: a
 * scalar or string, a borrow of such a thing, and a non-opaque by-value ADT
 * whose every field is one (its own recursion included).  A function, a type
 * variable, a container, `any` -- may. */
bool effect_row_is_empty(struct EffectRow *row);
static bool ov_tco_cannot_hold(const Type *t, const AdtDef *self, int depth) {
    if (!t || depth > 8) return false;
    if (ov_scalar_kind(t->kind) || t->kind == TY_SYM) return true;
    if (t->kind == TY_REF_IMMUT || t->kind == TY_REF_MUT) {
        const Type *tf = t->as.ref_borrow.target_full;
        return tf ? ov_tco_cannot_hold(tf, self, depth + 1)
                  : ov_scalar_kind(t->as.ref_borrow.target);
    }
    if (t->kind == TY_APP) return ov_owns_nothing(*t, 0);
    if (t->kind != TY_ADT || !t->as.adt_.def) return false;
    const AdtDef *def = t->as.adt_.def;
    if (def == self) return true;
    if (def->is_heap || def->is_opaque) return false;
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        if (!c) return false;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            if (f->full_type) {
                if (!ov_tco_cannot_hold(f->full_type, def, depth + 1)) return false;
            } else if (!ov_scalar_kind(f->kind)) {
                return false;
            }
        }
    }
    return true;
}

/* named-let-loop-owned-container-leaks: is the loop binding `lb` only called
 * under `x` -- never a value, never captured, never shadowed by a binding of
 * its name that is called there (the owned facts read a self call by name,
 * g_ov_cur_fn) -- and does nothing there `set!` an owning value (a place the
 * facts about parameters do not see)?  A lifted lambda's body is walked too:
 * its reference to the loop would not be a capture. */
bool expr_subtree_has_inline_c(const Expr *e);

/* ------------------------------------------------------------------------
 * owned-signatures-spike-plan: the type-directed frees, exported for
 * elab_ownsig.c.  Nothing here decides who owns a value; each answers "what
 * does freeing a value of this type take".
 * ------------------------------------------------------------------------ */
/* (Each runs with owned-containers' representation tests on: the frees are
 * that feature's, and read the layouts it stores.) */
/* How the free of field `fi` of the by-value struct `sd` is built: 0 it owns
 * nothing; 1 an optional container; 2 a sum of containers; 3 a container; 4
 * anything else a local of the field's type would free (a struct in the
 * struct, a sum with a free of its own) -- by a local of that type. */
static int osig_sclass(const Type *t, int depth);
static bool osig_field_node_type(const CtorField *f, Type *out);
static int osig_plain_class(const Type *t);
static int osig_field_kind(const AdtDef *sd, uint32_t fi, int depth) {
    OvKind k;
    Type cst;
    if (fi >= sd->ctors[0]->n_fields) return 0;
    if (ov_cstruct_optc_field(sd, fi)) return 1;
    if (ov_slocal_csum_field(sd, fi, &cst)) return 2;
    if (ov_struct_field_container(sd, fi, &k) && k != OC_NONE) return 3;
    const Type *ft = sd->ctors[0]->fields[fi].full_type;
    Type nt;
    /* (a sum stored as its node's word: a part whose free is built from its
     * type, osig_sclass) */
    if (!ft && sd->ctors[0]->fields[fi].name && osig_field_node_type(&sd->ctors[0]->fields[fi], &nt))
        return osig_sclass(&nt, 0) == 1 ? 4 : 0;
    if (!ft || !sd->ctors[0]->fields[fi].name || depth > 6) return 0;
    /* (a function value: a lambda's captured data, freed through its header) */
    if (ft->kind == TY_FN && !ft->as.fn.cfnptr) return 5;
    const AdtDef *nd = ov_byval_struct(ft);
    if (nd && nd != sd) {
        for (uint32_t fj = 0; fj < nd->ctors[0]->n_fields; fj++)
            if (osig_field_kind(nd, fj, depth + 1)) return 4;
        return 0;
    }
    if (osig_plain_class(ft) == 2) return 4;
    /* (a part whose free is built from its type: osig_sclass) */
    return osig_sclass(ft, 0) == 1 ? 4 : 0;
}
static const AdtDef *osig_struct_def(const Type *t) {
    const AdtDef *sd = ov_byval_struct(t);
    if (!sd) return NULL;
    for (uint32_t fi = 0; fi < sd->ctors[0]->n_fields; fi++)
        if (osig_field_kind(sd, fi, 0)) return sd;
    return NULL;
}

/* ------------------------------------------------------------------------
 * owned-signatures-spike-plan, "a drop built from a type's structure".
 *
 * The frees above are one per SHAPE (ov_csum_local_type, ov_optc_inner,
 * ov_dsum_def, a struct's field kinds): a type gets one only where a list
 * names it.  The two functions below answer by recursion over the type
 * instead -- a sum is its constructors, a struct is its fields, and the
 * leaves are the containers -- so a composition of freeable parts is
 * freeable, whatever its shape.  They are asked only for a type none of
 * the lists names (osig_drop_class), so no free built before changes.
 *
 * What stops the recursion (osig_sclass -1, "no free is built"): a lambda
 * (a global's is kept by rule; a local's is the base compiler's), a type
 * variable, a counted handle, a `^heap` or recursive type, a sum held in
 * another sum's constructor, and any layout the emitter's probes do not
 * read (a struct kept behind a word, an unnamed field).
 * ------------------------------------------------------------------------ */
static bool g_osig_sfree_field = false;   /* the value freed is a struct's field, not a local */

/* A field written as a non-generic sum is stored as the sum's node -- one
 * word, the field's own type dropped and the sum's def kept in erased_adt.
 * The type the program wrote, in *out. */
static bool osig_field_node_type(const CtorField *f, Type *out) {
    if (f->full_type || f->drop_inner_def || !f->erased_adt || f->kind != TY_INT) return false;
    const AdtDef *d = f->erased_adt;
    if (d->n_type_params != 0 || d->is_heap || d->is_opaque || d->n_ctors < 2 ||
        adt_is_byvalue_product(d))
        return false;
    *out = type_adt((AdtDef *)d);
    return true;
}

/* The sum `t` is, by its layout: a non-generic defdata (a node, or by value),
 * a Result, an Option of a by-value struct (a pointer box), or a generic
 * defdata's by-value monomorph. */
static bool g_osig_fn_leaf = false;   /* osig_set_fn_leaf, below */
static const AdtDef *osig_shead(const Type *t, Type *args, uint8_t *n) {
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
    /* (an Option of a lambda is a tagged by-value sum, no niche) */
    if (strcmp(def->name, "Option") == 0)
        return (*n == 1 && (ov_byval_struct(&args[0]) ||
                            (g_osig_fn_leaf && args[0].kind == TY_FN && !args[0].as.fn.cfnptr)))
                   ? def : NULL;
    return adt_app_is_byvalue_product(*t) ? def : NULL;
}
static bool osig_shead_ok(const AdtDef *def) {
    /* (the library's Result and Option are `^copy` for their plain uses; one
     * that holds a container is tracked like any owner, as the lists above
     * have it.  A program's own `^copy` type says its copies share.) */
    bool lib = def && def->name && def->from_stdlib &&
               (strcmp(def->name, "Result") == 0 || strcmp(def->name, "Option") == 0);
    return def && def->ctors && !def->is_heap && !def->is_opaque && !def->is_self_recursive &&
           !def->has_result_types && !def->is_refined && (lib || !def->is_copy);
}
/* Field `fi` of `c`, the sum's type arguments put in (free_struct_app_type). */
static bool osig_sfield_type(const AdtDef *def, const Type *args, uint8_t n, const CtorDef *c,
                             uint32_t fi, Type *out) {
    const CtorField *f = &c->fields[fi];
    if (osig_field_node_type(f, out)) return true;
    if (f->drop_inner_def || !f->full_type) return false;
    *out = n ? substitute_adt_app_type_owned(f->full_type, def, args)
             : clone_struct_app_type(*f->full_type);
    return true;
}
/* A by-value struct a constructor of the sum `t` holds is behind a word: a
 * node boxes every struct, an Option or a Result its payload, and a generic
 * monomorph one wider than a word. */
static bool osig_sfield_boxed(const Type *t, const AdtDef *def, const Type *ft) {
    if (!ov_byval_struct(ft)) return false;
    if (ov_csum_is_node(t) || adt_field_is_ros_pointer_box(def, ft)) return true;
    if (t->kind == TY_ADT) return false;
    return adt_field_is_wide_box(def, ft);
}

/* 0: a value of `t` owns nothing this pass frees.  1: it owns memory, and
 * osig_sfree builds the free.  -1: it owns, or may own, memory no free is
 * built for. */
/* Set while the value a `set!` of a global replaces is freed (the pass's
 * KEPT rules have already said nothing else holds it): a function value is
 * then a part like a container, freed through the header every lambda's
 * free goes through.  Off everywhere else -- a local holding a lambda is
 * the base compiler's to free. */
void osig_set_fn_leaf(bool on) { g_osig_fn_leaf = on; }
bool osig_fn_leaf_on(void) { return g_osig_fn_leaf; }
/* TUR_OSIG_NO_POSITIONAL=1: a by-value product whose owning fields have no
 * names has no free (the behaviour before step 8's eleventh part). */
static bool g_osig_positional = true;
void osig_set_positional(bool on) { g_osig_positional = on; }
static int osig_sclass(const Type *t, int depth) {
    if (!t || depth > 6) return -1;
    if (ov_scalar_kind(t->kind)) return 0;
    if (t->kind == TY_FN) return t->as.fn.cfnptr ? 0 : g_osig_fn_leaf ? 1 : -1;
    if (t->kind == TY_TYVAR) return -1;
    if (ov_owns_nothing(*t, 0)) return 0;
    OvKind k = OC_NONE;
    bool cl = false;
    Type in;
    if (ov_is_container(t)) return (ov_drop_eligible(t, &k, &cl) && k != OC_NONE && !cl) ? 1 : -1;
    if (ov_optc_inner(t, &in))
        return (ov_drop_eligible(&in, &k, &cl) && k != OC_NONE && !cl) ? 1 : -1;
    const AdtDef *sd = ov_byval_struct(t);
    if (sd) {
        if (sd->is_copy || sd->is_self_recursive) return -1;
        /* (drop glue a struct has only for its function fields -- each a
         * boxed handle -- is the free this builds, when a function value is
         * a part; anything else that gives it glue is not read here) */
        if (sd->needs_drop_glue) {
            if (!g_osig_fn_leaf || sd->is_heap) return -1;
            const CtorDef *c0 = sd->ctors[0];
            bool fnf = false;
            for (uint32_t fi = 0; fi < c0->n_fields; fi++) {
                const CtorField *f = &c0->fields[fi];
                if (f->drop_inner_def || f->kind == TY_RC || f->kind == TY_REF || f->kind == TY_WEAK ||
                    f->kind == TY_ANY)
                    return -1;
                if (f->full_type && f->full_type->kind == TY_FN && !f->full_type->as.fn.cfnptr) fnf = true;
            }
            if (!fnf) return -1;
        }
        bool any = false;
        const CtorDef *c = sd->ctors[0];
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            Type nt;
            const Type *ft = osig_field_node_type(f, &nt) ? &nt : f->full_type;
            if (f->drop_inner_def || (f->erased_adt && !ft)) return -1;
            if (!ft) {
                if (ov_scalar_kind(f->kind)) continue;
                return -1;
            }
            int fc = osig_sclass(ft, depth + 1);
            /* (an owning field with no name -- a `defdata` of one
             * constructor -- is reached by a `match`: osig_sfree) */
            if (fc < 0 || (fc > 0 && !f->name && !(g_osig_positional && c->name))) return -1;
            any |= fc > 0;
        }
        return any ? 1 : 0;
    }
    Type args[16];
    uint8_t n = 0;
    const AdtDef *def = osig_shead(t, args, &n);
    if (def && osig_shead_ok(def)) {
        bool any = false;
        for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
            const CtorDef *c = def->ctors[ci];
            if (!c) return -1;
            for (uint32_t fi = 0; fi < c->n_fields; fi++) {
                const CtorField *f = &c->fields[fi];
                Type ft;
                if (f->drop_inner_def) return -1;
                bool node = osig_field_node_type(f, &ft);
                if (!f->full_type && !node) {
                    if (!f->erased_adt && ov_scalar_kind(f->kind)) continue;
                    return -1;
                }
                if (!osig_sfield_type(def, args, n, c, fi, &ft)) return -1;
                int fc;
                if (ov_scalar_kind(ft.kind)) fc = 0;
                /* (a sum stored as its node's word is a part like any other) */
                else if (node || ov_is_container(&ft) || ov_optc_inner(&ft, &in) ||
                         ov_byval_struct(&ft) || (g_osig_fn_leaf && ft.kind == TY_FN))
                    fc = osig_sclass(&ft, depth + 1);
                /* (a by-value sum in a sum, a handle, a lambda: how the
                 * constructor holds it is not read here) */
                else fc = ov_owns_nothing(ft, 0) ? 0 : -1;
                free_struct_app_type(ft);
                if (fc < 0) return -1;
                any |= fc > 0;
            }
        }
        return any ? 1 : 0;
    }
    /* (an opaque handle owns nothing this pass frees: it is a plain word) */
    if (t->kind == TY_ADT && t->as.adt_.def && t->as.adt_.def->is_opaque) return 0;
    return -1;
}

static Form *osig_sym(Elab *e, const char *nm, Span sp) {
    return form_sym(e->arena, sp, intern_cstr(e->st, nm));
}
static const char *osig_fresh(Elab *e, const char *pre) {
    char *nm = (char *)arena_alloc(e->arena, 32);
    snprintf(nm, 32, "__osig_%s%u", pre, (unsigned)elab_fresh_id(e));
    return nm;
}
/* The free of the value the variable `nm` (of type `t`, osig_sclass 1)
 * holds, as a form.  `top`: the variable is the program's own local, whose
 * Option or Result payload box the base compiler frees at the end of its
 * scope -- anywhere else (a field, a constructor's payload, a value a
 * `set!` replaces) this frees the box. */
static Form *osig_sfree(Elab *e, const Type *t, const char *nm, bool top, Span sp) {
    Arena *a = e->arena;
    OvKind k = OC_NONE;
    bool cl = false;
    Type in;
    if (t->kind == TY_FN) {
        /* (tur_closure_drop (:: (:: nm :int) ptr)): through the carrier
         * word, as osig_build_closure_call; a named function's constant
         * box is left alone by it */
        /* (through a local: a `match` binder is a pointer in C, not the
         * carrier word the cast starts from) */
        const char *fw = osig_fresh(e, "fw");
        Form *asw[3] = { osig_sym(e, "::", sp), osig_sym(e, fw, sp),
                         form_keyword(a, sp, intern_cstr(e->st, "int")) };
        Form *asc[3] = { osig_sym(e, "::", sp), form_list(a, sp, asw, 3), osig_sym(e, "ptr", sp) };
        Form *cl_i[2] = { osig_sym(e, "tur_closure_drop", sp), form_list(a, sp, asc, 3) };
        Form *fb_i[2] = { osig_sym(e, fw, sp), osig_sym(e, nm, sp) };
        Form *fl_i[3] = { osig_sym(e, "let", sp), form_vec(a, sp, fb_i, 2), form_list(a, sp, cl_i, 2) };
        return form_list(a, sp, fl_i, 3);
    }
    if (ov_is_container(t)) {
        (void)ov_drop_eligible(t, &k, &cl);
        return ov_drop_form(e, ov_sym_target, nm, k, false, ov_elem_desc(t), ov_mm_boxed_vals(t), sp);
    }
    if (ov_optc_inner(t, &in)) return ov_optc_free_named(e, t, nm, sp);
    const AdtDef *sd = ov_byval_struct(t);
    if (sd) {
        /* (do (let [F (. nm f)] FREE(F)) ... 0) */
        const CtorDef *c = sd->ctors[0];
        bool positional = false;
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            Type nt;
            const Type *fty = osig_field_node_type(f, &nt) ? &nt : f->full_type;
            if (fty && !f->name && osig_sclass(fty, 1) == 1) positional = true;
        }
        if (positional) {
            /* fields with no names, a `defdata` of one constructor:
             * (match nm (C _ b1 ..) (do FREE(b1) .. 0)) */
            Form **pat = (Form **)arena_alloc(a, (c->n_fields + 1) * sizeof(Form *));
            Form **pb = (Form **)arena_alloc(a, (c->n_fields + 2) * sizeof(Form *));
            uint32_t np = 0;
            pb[np++] = osig_sym(e, "do", sp);
            pat[0] = osig_sym(e, c->name, sp);
            for (uint32_t fi = 0; fi < c->n_fields; fi++) {
                const CtorField *f = &c->fields[fi];
                Type nt;
                const Type *fty = osig_field_node_type(f, &nt) ? &nt : f->full_type;
                pat[fi + 1] = osig_sym(e, "_", sp);
                if (!fty || osig_sclass(fty, 1) != 1) continue;
                const char *bn = osig_fresh(e, "sb");
                pat[fi + 1] = osig_sym(e, bn, sp);
                pb[np++] = osig_sfree(e, fty, bn, false, sp);
            }
            pb[np++] = form_int(a, sp, 0);
            Form *m_i[4] = { osig_sym(e, "match", sp), osig_sym(e, nm, sp),
                             form_list(a, sp, pat, c->n_fields + 1), form_list(a, sp, pb, np) };
            return form_list(a, sp, m_i, 4);
        }
        Form **body = (Form **)arena_alloc(a, (c->n_fields + 2) * sizeof(Form *));
        uint32_t nb = 0;
        body[nb++] = osig_sym(e, "do", sp);
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            const CtorField *f = &c->fields[fi];
            Type nt;
            const Type *fty = osig_field_node_type(f, &nt) ? &nt : f->full_type;
            if (!fty || !f->name || osig_sclass(fty, 1) != 1) continue;
            const char *fn = osig_fresh(e, "sf");
            Form *rd_i[3] = { osig_sym(e, ".", sp), osig_sym(e, nm, sp), osig_sym(e, f->name, sp) };
            Form *b_i[2] = { osig_sym(e, fn, sp), form_list(a, sp, rd_i, 3) };
            Form *let_i[3] = { osig_sym(e, "let", sp), form_vec(a, sp, b_i, 2),
                               osig_sfree(e, fty, fn, false, sp) };
            body[nb++] = form_list(a, sp, let_i, 3);
        }
        body[nb++] = form_int(a, sp, 0);
        return form_list(a, sp, body, nb);
    }
    Type args[16];
    uint8_t n = 0;
    const AdtDef *def = osig_shead(t, args, &n);
    if (!def) return form_int(a, sp, 0);
    /* (do (match nm (C b0 _ b2) (do FREE(b0) FREE(b2) BOX... 0) ...)
     *     (tur-owned-node-release nm) 0) */
    uint32_t nm_items = 2 + 2 * def->n_ctors;
    Form **m_i = (Form **)arena_alloc(a, nm_items * sizeof(Form *));
    m_i[0] = osig_sym(e, "match", sp);
    m_i[1] = osig_sym(e, nm, sp);
    for (uint32_t ci = 0; ci < def->n_ctors; ci++) {
        const CtorDef *c = def->ctors[ci];
        Form **pat = (Form **)arena_alloc(a, (c->n_fields + 1) * sizeof(Form *));
        Form **body = (Form **)arena_alloc(a, (2 * c->n_fields + 2) * sizeof(Form *));
        uint32_t nb = 0;
        body[nb++] = osig_sym(e, "do", sp);
        pat[0] = osig_sym(e, c->name, sp);
        for (uint32_t fi = 0; fi < c->n_fields; fi++) {
            Type ft;
            pat[fi + 1] = osig_sym(e, "_", sp);
            if (!osig_sfield_type(def, args, n, c, fi, &ft)) continue;
            if (!ov_scalar_kind(ft.kind) && osig_sclass(&ft, 1) == 1) {
                const char *bn = osig_fresh(e, "sb");
                pat[fi + 1] = osig_sym(e, bn, sp);
                body[nb++] = osig_sfree(e, &ft, bn, false, sp);
            }
            if (osig_sfield_boxed(t, def, &ft) &&
                !(top && !g_osig_box_release && adt_field_is_ros_pointer_box(def, &ft))) {
                /* the struct's box: its word, read out of `nm` (a binder is
                 * a copy of the struct, not the box) */
                Form *ref_i[2] = { osig_sym(e, "&", sp), osig_sym(e, nm, sp) };
                Form *w_i[4] = { osig_sym(e, "tur-owned-sum-field-word", sp),
                                 form_list(a, sp, ref_i, 2), form_int(a, sp, (int64_t)ci),
                                 form_int(a, sp, (int64_t)fi) };
                Form *rel_i[2] = { osig_sym(e, "tur-owned-box-release", sp),
                                   form_list(a, sp, w_i, 4) };
                body[nb++] = form_list(a, sp, rel_i, 2);
            }
            free_struct_app_type(ft);
        }
        body[nb++] = form_int(a, sp, 0);
        m_i[2 + 2 * ci] = form_list(a, sp, pat, c->n_fields + 1);
        m_i[3 + 2 * ci] = form_list(a, sp, body, nb);
    }
    if (!ov_csum_is_node(t)) return form_list(a, sp, m_i, nm_items);
    Form *rel_i[2] = { osig_sym(e, "tur-owned-node-release", sp), osig_sym(e, nm, sp) };
    Form *do_i[4] = { osig_sym(e, "do", sp), form_list(a, sp, m_i, nm_items),
                      form_list(a, sp, rel_i, 2), form_int(a, sp, 0) };
    return form_list(a, sp, do_i, 4);
}

/* (the representation tests' flag is the caller's to have set) */
static int osig_plain_class(const Type *t) {
    if (!t || t->kind == TY_FN || t->kind == TY_TYVAR) return 0;
    return (ov_dsum_def(t) || ov_optc_inner(t, NULL) || ov_csum_local_type(t)) ? 2 : 0;
}
/* 0 nothing to free; 1 a container; 2 a sum local with its own free; 3 a
 * by-value struct, field by field; 4 a container of closures (not freed). */
/* (the fn-leaf flag on) `t` is freed by its structure, and only because a
 * function value is a part */
static bool osig_sclass_by_fn(const Type *t) {
    if (osig_sclass(t, 0) != 1) return false;
    g_osig_fn_leaf = false;
    int c = osig_sclass(t, 0);
    g_osig_fn_leaf = true;
    return c != 1;
}
static int osig_drop_class(Elab *e, const Type *t, OvKind *kind) {
    if (!t) return 0;
    bool closures = false;
    bool sflag = g_opt_owned_containers;
    const Elab *so = g_ov_open_elab;
    g_opt_owned_containers = true;
    g_ov_open_elab = e;
    int cls = 0;
    *kind = OC_NONE;
    if (t->kind == TY_FN || t->kind == TY_TYVAR) cls = 0;
    /* (a sum the lists free, when a function value is a part and the
     * structural free covers it only because of that: freed by structure,
     * lambdas and all -- the lists' free takes the containers beside a
     * lambda and leaves the lambda) */
    else if (osig_plain_class(t) == 2) cls = (g_osig_fn_leaf && osig_sclass_by_fn(t)) ? 5 : 2;
    else if (ov_drop_eligible(t, kind, &closures) && *kind != OC_NONE) cls = closures ? 4 : 1;
    else if (osig_struct_def(t)) cls = 3;
    /* (none of the lists names it: by its structure) */
    else if (osig_sclass(t, 0) == 1) cls = 5;
    g_ov_open_elab = so;
    g_opt_owned_containers = sflag;
    return cls;
}

/* Does a value of `t` own heap memory this walk places an owner for? */
bool osig_type_owns(Elab *e, const Type *t) {
    OvKind k;
    if (!t) return false;
    if (osig_drop_class(e, t, &k) != 0) return true;
    bool sflag = g_opt_owned_containers;
    g_opt_owned_containers = true;
    bool c = owned_container_type(t);
    g_opt_owned_containers = sflag;
    return c;
}

/* A type whose values a container frees through glue while a value of it
 * on its own owns nothing this walk frees: `(Option Pos)`, whose `Some`
 * holds the struct in a box.  An element of a container of them is freed
 * when the container replaces or drops it, so a read of one is a view like
 * any other (elab_ownsig's tracked). */
bool osig_type_glue(Elab *e, const Type *t) {
    if (!t) return false;
    bool sflag = g_opt_owned_containers;
    const Elab *so = g_ov_open_elab;
    g_opt_owned_containers = true;
    g_ov_open_elab = e;
    bool g = ov_glued_sum(t);
    g_ov_open_elab = so;
    g_opt_owned_containers = sflag;
    return g;
}

/* A sum whose values are nodes of their own: a deep sum, or a defdata of
 * containers on the int64 carrier (ov_csum_is_node).  (The flag is the
 * caller's to have set.) */
static bool osig_sum_is_node(const Type *t) {
    return ov_dsum_def(t) != NULL || (ov_csum_local_type(t) && ov_csum_is_node(t));
}

/* A sum whose payload a `match` can take out with nothing left to free: no
 * box of its own (an optional container, a by-value sum of containers). */
bool osig_type_unboxed_sum(Elab *e, const Type *t) {
    OvKind k;
    if (osig_drop_class(e, t, &k) != 2) return false;
    bool sflag = g_opt_owned_containers;
    g_opt_owned_containers = true;
    bool boxed = osig_sum_is_node(t);
    g_opt_owned_containers = sflag;
    return !boxed;
}

/* A sum whose values are nodes of their own: the node is freed once a
 * `match` has taken out what it held. */
bool osig_type_boxed_sum(Elab *e, const Type *t) {
    OvKind k;
    if (osig_drop_class(e, t, &k) != 2) return false;
    bool sflag = g_opt_owned_containers;
    g_opt_owned_containers = true;
    bool boxed = osig_sum_is_node(t);
    g_opt_owned_containers = sflag;
    return boxed;
}

bool osig_type_droppable(Elab *e, const Type *t) {
    OvKind k;
    int c = osig_drop_class(e, t, &k);
    return c == 1 || c == 2 || c == 3 || c == 4 || c == 5;
}
/* ... when a function value it holds is a part (osig_set_fn_leaf). */
bool osig_type_droppable_fn(Elab *e, const Type *t) {
    bool s = g_osig_fn_leaf;
    g_osig_fn_leaf = true;
    bool r = osig_type_droppable(e, t);
    g_osig_fn_leaf = s;
    return r;
}

/* The fields of the by-value struct `t` that own memory, as a mask of field
 * indices; 0 for any other type. */
uint32_t osig_struct_owned_fields(Elab *e, const Type *t) {
    OvKind k;
    if (osig_drop_class(e, t, &k) != 3) return 0;
    bool sflag = g_opt_owned_containers;
    g_opt_owned_containers = true;
    const AdtDef *sd = ov_byval_struct(t);
    uint32_t m = 0;
    for (uint32_t fi = 0; sd && fi < sd->ctors[0]->n_fields && fi < 31; fi++)
        if (osig_field_kind(sd, fi, 0)) m |= 1u << fi;
    g_opt_owned_containers = sflag;
    return m;
}

/* Field `fi` of the by-value struct `t` is itself a by-value struct that
 * owns memory, held inline (not behind a box): a part whose own fields can
 * be handed out one at a time, as the struct's can. */
bool osig_field_inline_part(Elab *e, const Type *t, uint32_t fi) {
    bool sflag = g_opt_owned_containers;
    const Elab *so = g_ov_open_elab;
    g_opt_owned_containers = true;
    g_ov_open_elab = e;
    const AdtDef *sd = ov_byval_struct(t);
    bool r = false;
    if (sd && fi < sd->ctors[0]->n_fields) {
        const Type *ft = sd->ctors[0]->fields[fi].full_type;
        const AdtDef *nd = ft ? ov_byval_struct(ft) : NULL;
        r = nd && nd != sd && osig_field_kind(sd, fi, 0) == 4 && !ov_field_boxed(sd, fi);
    }
    g_ov_open_elab = so;
    g_opt_owned_containers = sflag;
    return r;
}

/* A value of `t` holds a box a plain copy of it shares: a sum that boxes a
 * plain struct, `(Option Pos)`, or a by-value struct with a field of one.
 * Nothing owns such a box, so nothing frees it when a global is reassigned. */
static bool osig_boxes_payload_rec(const Type *t, int depth) {
    if (!t || depth > 4) return false;
    if (ov_glued_sum(t)) return true;
    const AdtDef *sd = ov_byval_struct(t);
    if (!sd) return false;
    for (uint32_t fi = 0; fi < sd->ctors[0]->n_fields; fi++)
        if (osig_boxes_payload_rec(sd->ctors[0]->fields[fi].full_type, depth + 1)) return true;
    return false;
}
bool osig_type_boxes_payload(Elab *e, const Type *t) {
    bool sflag = g_opt_owned_containers;
    const Elab *so = g_ov_open_elab;
    g_opt_owned_containers = true;
    g_ov_open_elab = e;
    bool r = osig_boxes_payload_rec(t, 0);
    g_ov_open_elab = so;
    g_opt_owned_containers = sflag;
    return r;
}

/* A value of `t` holds a container somewhere: in a field, in a sum's
 * constructor, in a struct beside a counted handle.  (Whether anything
 * frees it is another question: this is "there is heap memory to lose".) */
bool osig_type_reaches_container(Elab *e, const Type *t) {
    bool sflag = g_opt_owned_containers;
    const Elab *so = g_ov_open_elab;
    g_opt_owned_containers = true;
    g_ov_open_elab = e;
    bool r = t && ov_type_reaches_container(t);
    g_ov_open_elab = so;
    g_opt_owned_containers = sflag;
    return r;
}

/* The lambda `lam`'s captured data takes the container local `v`: its drop
 * glue frees `v` by its descriptor, as the base own pass arranges for a
 * local it proves the lambda the only holder of (ov_env_takes).  Who else
 * can reach `v` is the caller's to have settled; this is the part that
 * depends on the type and on the lambda's representation.  False: no
 * descriptor frees that type, or the env cannot own a capture. */
bool closure_container_capture_can_be_owned(const Expr *lam, const Binding *b);
bool osig_env_take(Elab *e, const Expr *lam, Binding *v) {
    if (!lam || lam->kind != EX_CLOSURE || !v || g_interpret_mode) return false;
    struct Closure *c = lam->as.closure_.closure;
    if (!c || !c->fn || !c->fn->body) return false;
    bool sflag = g_opt_owned_containers;
    const Elab *so = g_ov_open_elab;
    g_opt_owned_containers = true;
    g_ov_open_elab = e;
    bool ok = false;
    if (ov_is_container(&v->type) && !v->is_mut && !v->is_mut_cell && !v->is_moved &&
        !v->own_moved && !v->owned_by_capture && !v->is_global) {
        int64_t desc = ov_container_desc(&v->type, 1);
        uint32_t at = UINT32_MAX;
        for (uint32_t i = 0; i < c->n_captures; i++)
            if (c->captures[i] == v) at = i;
        Binding *dw = scope_lookup(&e->global, intern_cstr(e->st, "tur-owned-drop-word"));
        if (desc && at < 32 && dw && dw->is_global && closure_container_capture_can_be_owned(lam, v)) {
            c->owned_capture_mask |= 1u << at;
            v->owned_by_capture = true;
            v->owned_env_container = true;
            v->owned_env_desc = desc;
            v->owned_env_dropw = dw;
            ok = true;
        }
    }
    g_ov_open_elab = so;
    g_opt_owned_containers = sflag;
    return ok;
}

/* The lambda `lam`'s captured data takes the plain function-typed parameter
 * `v`, which this function took over: its drop glue drops the pair's env.
 * Who else can reach `v` is the caller's to have settled.  False: the env
 * cannot own a capture (inline C touches it, the lambda's value may view
 * what it captured). */
bool osig_env_take_fn(Elab *e, const Expr *lam, Binding *v) {
    (void)e;
    if (!lam || lam->kind != EX_CLOSURE || !v || g_interpret_mode) return false;
    struct Closure *c = lam->as.closure_.closure;
    if (!c || !c->fn || !c->fn->body) return false;
    if (!v->is_param || v->is_fat || v->is_mut || v->is_mut_cell || v->is_global ||
        v->is_borrow || v->owned_by_capture)
        return false;
    /* (the {env, fn} pair, or a function type's one handle) */
    if (!v->is_poly_fn && !(v->type.kind == TY_FN && !v->type.as.fn.cfnptr)) return false;
    uint32_t at = UINT32_MAX;
    for (uint32_t i = 0; i < c->n_captures; i++)
        if (c->captures[i] == v) at = i;
    if (at >= 32 || !closure_container_capture_can_be_owned(lam, v)) return false;
    c->owned_capture_mask |= 1u << at;
    v->owned_by_capture = true;
    v->owned_env_poly_fn = v->is_poly_fn;   /* (a handle: the emitter's TY_FN release) */
    return true;
}

/* The lambda `lam`'s captured data takes the by-value struct `v`, all of
 * whose owned parts are function fields held as boxed handles: its drop
 * glue releases each of them (emit_owned_capture_release's struct arm,
 * which the base compiler uses for a struct local a lambda is the only
 * holder of).  Who else can reach `v` is the caller's to have settled.
 * False: a field owns something that arm does not release, or the env
 * cannot own a capture. */
bool osig_env_take_fnstruct(Elab *e, const Expr *lam, Binding *v) {
    (void)e;
    if (!lam || lam->kind != EX_CLOSURE || !v || g_interpret_mode) return false;
    struct Closure *c = lam->as.closure_.closure;
    if (!c || !c->fn || !c->fn->body) return false;
    if (v->is_mut || v->is_mut_cell || v->is_global || v->is_borrow || v->owned_by_capture ||
        v->is_moved || v->own_moved || v->type.kind != TY_ADT)
        return false;
    const AdtDef *def = v->type.as.adt_.def;
    if (!def || def->is_heap || def->is_opaque || def->is_copy || def->is_self_recursive ||
        def->n_type_params != 0 || def->n_ctors != 1 || !def->ctors[0])
        return false;
    const CtorDef *ct = def->ctors[0];
    bool any = false;
    for (uint32_t fi = 0; fi < ct->n_fields; fi++) {
        const CtorField *f = &ct->fields[fi];
        if (f->drop_inner_def || f->erased_adt) return false;
        if (f->kind == TY_FN && f->full_type && f->full_type->kind == TY_FN) {
            /* (an unboxed one is a plain code pointer: nothing to free) */
            if (f->full_type->as.fn.boxed && !f->full_type->as.fn.cfnptr) any = true;
            continue;
        }
        if (!f->full_type) {
            if (ov_scalar_kind(f->kind)) continue;
            return false;
        }
        if (!ov_scalar_kind(f->full_type->kind) && !ov_owns_nothing(*f->full_type, 0)) return false;
    }
    if (!any) return false;
    uint32_t at = UINT32_MAX;
    for (uint32_t i = 0; i < c->n_captures; i++)
        if (c->captures[i] == v) at = i;
    if (at >= 32 || !closure_container_capture_can_be_owned(lam, v)) return false;
    c->owned_capture_mask |= 1u << at;
    v->owned_by_capture = true;
    return true;
}

/* Make the emitted program's own closure free (`tur_closure_drop`, in every
 * program's preamble) callable by name.  The declaration is elaborated for
 * its binding only: no prototype is emitted, the definition comes first. */
/* An argument handed to a parameter the callee takes over: the callee drops
 * the function value's data, so a plain function pointer has to travel in a
 * box (ov_mark_own_slot: the emitter boxes it, and copies a carrier that
 * would otherwise be the address of a local). */
void osig_mark_own_slot(Expr *a) { ov_mark_own_slot(a); }
static bool g_osig_pin_used;
static void osig_extern_void_ptr(Elab *e, const char *cname) {
    Arena *a = e->arena;
    Span sp = {0};
    const Symbol *nm = intern_cstr(e->st, cname);
    if (scope_lookup(e->scope, nm)) return;
    Form *ps[2] = { form_sym(a, sp, intern_cstr(e->st, "h")),
                    form_keyword(a, sp, intern_cstr(e->st, "ptr")) };
    Form *ex[4] = { form_sym(a, sp, intern_cstr(e->st, "extern-c")), form_sym(a, sp, nm),
                    form_vec(a, sp, ps, 2), form_keyword(a, sp, intern_cstr(e->st, "void")) };
    (void)elab_form(e, form_list(a, sp, ex, 4));
}
void osig_closure_drop_setup(Elab *e) {
    osig_extern_void_ptr(e, "tur_closure_drop");
    /* (defined by the emitter when a program uses it: ensure_osig_pin) */
    osig_extern_void_ptr(e, "tur_osig_closure_pin");
    osig_extern_void_ptr(e, "tur_osig_closure_retain");
    g_osig_pin_used = false;
}

/* The free of the node of the boxed sum `v` alone: what it held was taken
 * out.  Elaborated by name. */
Expr *osig_build_node_release(Elab *e, Binding *v, Span span) {
    Arena *a = e->arena;
    Form *r[2] = { form_sym(a, span, intern_cstr(e->st, "tur-owned-node-release")),
                   form_sym(a, span, intern_cstr(e->st, v->name->name)) };
    bool sflag = g_opt_owned_containers;
    bool sb = g_ov_building_drop;
    g_opt_owned_containers = true;
    g_ov_building_drop = true;
    Expr *x = elab_form(e, form_list(a, span, r, 2));
    g_ov_building_drop = sb;
    g_opt_owned_containers = sflag;
    return x;
}

/* The free of the function value the local `v` holds, elaborated by name:
 * `(tur_closure_drop (:: v ptr))`, the C function every lambda's free goes
 * through (it does nothing for a named function's constant box). */
static Expr *osig_build_closure_call(Elab *e, Binding *v, Span span, const char *cname);
Expr *osig_build_closure_drop(Elab *e, Binding *v, Span span) {
    return osig_build_closure_call(e, v, span, "tur_closure_drop");
}
/* Mark the function value `v` never-freed (emit_module.c's ensure_osig_pin
 * has the header rule).  For a lambda the pass found more than one holder
 * of; every later drop of it, by any of them, then does nothing. */
bool elab_ownsig_pin_used(void) { return g_osig_pin_used; }
Expr *osig_build_closure_pin(Elab *e, Binding *v, Span span) {
    Expr *x = osig_build_closure_call(e, v, span, "tur_osig_closure_pin");
    if (x) g_osig_pin_used = true;
    return x;
}
/* One more holder of the function value `v` (ensure_osig_pin has the
 * count's rule): `(tur_osig_closure_retain (:: v ptr))`. */
Expr *osig_build_closure_retain(Elab *e, Binding *v, Span span) {
    Expr *x = osig_build_closure_call(e, v, span, "tur_osig_closure_retain");
    if (x) g_osig_pin_used = true;
    return x;
}
/* The free of the plain function-typed parameter `v`, which its function
 * took over: `TUR_OSIG_POLYFN_DROP(v)`, a macro of the block ensure_osig_pin
 * writes (the parameter is a by-value {env, fn} pair in C, which no cast in
 * the language reads the env out of). */
static const BuiltinSpec g_osig_polyfn_drop_spec = {
    "TUR_OSIG_POLYFN_DROP", NULL, 1, 1, {.kind = TY_UNKNOWN}, {.kind = TY_NIL},
    BS_FUNC_CALL, "TUR_OSIG_POLYFN_DROP", NULL
};
Expr *osig_build_polyfn_drop(Elab *e, Binding *v, Span span) {
    if (!v || !v->is_param || !v->is_poly_fn || v->is_fat) return NULL;
    Expr *var = expr_new(e->arena, EX_VAR, v->type, span);
    var->as.var.binding = v;
    Expr **args = (Expr **)arena_alloc(e->arena, sizeof(Expr *));
    args[0] = var;
    Expr *call = expr_new(e->arena, EX_BUILTIN, TYPE_NIL, span);
    call->as.builtin.spec = &g_osig_polyfn_drop_spec;
    call->as.builtin.args = args;
    call->as.builtin.n = 1;
    g_osig_pin_used = true;
    return call;
}
/* (the literal a let binds beside the pin, so the pin can sit between two
 * of its bindings: `p (do (pin g) 0)`) */
Expr *osig_build_zero(Elab *e, Span span) {
    return elab_form(e, form_int(e->arena, span, 0));
}
static Expr *osig_build_closure_call(Elab *e, Binding *v, Span span, const char *cname) {
    Arena *a = e->arena;
    /* (through the carrier word: a cast of a function-typed NAME straight
     * to `ptr` is a change of representation, which builds a new handle
     * around the old one and would free that instead) */
    Form *asw[3] = { form_sym(a, span, intern_cstr(e->st, "::")),
                     form_sym(a, span, intern_cstr(e->st, v->name->name)),
                     form_keyword(a, span, intern_cstr(e->st, "int")) };
    Form *asc[3] = { form_sym(a, span, intern_cstr(e->st, "::")),
                     form_list(a, span, asw, 3),
                     form_sym(a, span, intern_cstr(e->st, "ptr")) };
    Form *cl[2] = { form_sym(a, span, intern_cstr(e->st, cname)),
                    form_list(a, span, asc, 3) };
    bool sflag = g_opt_owned_containers;
    bool sb = g_ov_building_drop;
    g_opt_owned_containers = true;
    g_ov_building_drop = true;
    Expr *x = elab_form(e, form_list(a, span, cl, 2));
    g_ov_building_drop = sb;
    g_opt_owned_containers = sflag;
    return x;
}

/* The free of the local `v`, elaborated by name: `v` must be in scope.  For
 * a by-value struct, only the fields in `mask`. */
Expr *osig_build_drop(Elab *e, Binding *v, Span span) {
    return osig_build_drop_fields(e, v, ~0u, span);
}
Expr *osig_build_drop_fields(Elab *e, Binding *v, uint32_t mask, Span span) {
    OvKind kind;
    int cls = osig_drop_class(e, &v->type, &kind);
    bool sflag = g_opt_owned_containers;
    const Elab *so = g_ov_open_elab;
    g_opt_owned_containers = true;
    g_ov_open_elab = e;
    Expr *r = NULL;
    if (cls == 1 || cls == 4) {
        r = ov_drop_call(e, v, NULL, kind, cls == 4, ov_elem_desc(&v->type),
                         ov_mm_boxed_vals(&v->type), span);
    } else if (cls == 2) {
        r = ov_drop_call(e, v, NULL, OC_NONE, false, 0, false, span);
    } else if (cls == 5) {
        bool sb = g_ov_building_drop;
        g_ov_building_drop = true;
        r = elab_form(e, osig_sfree(e, &v->type, v->name->name, !g_osig_sfree_field, span));
        g_ov_building_drop = sb;
    } else if (cls == 3) {
        const AdtDef *sd = ov_byval_struct(&v->type);
        Expr *calls[64];
        uint32_t n = 0;
        for (uint32_t fi = 0; fi < sd->ctors[0]->n_fields && n < 64; fi++) {
            OvKind fk;
            Type cst;
            Expr *c = NULL;
            if (fi < 31 && !(mask & (1u << fi))) continue;
            if (ov_cstruct_optc_field(sd, fi)) c = ov_optc_field_drop_call(e, v, sd, fi, span);
            else if (ov_slocal_csum_field(sd, fi, &cst))
                c = ov_csum_field_drop_call(e, v, sd, fi, &cst, span);
            else if (ov_struct_field_container(sd, fi, &fk) && fk != OC_NONE)
                c = ov_field_drop_call(e, v, sd, fi, fk, span);
            else if (osig_field_kind(sd, fi, 0) == 5) {
                /* a function value: `(tur_closure_drop (:: (. v f) ptr))` --
                 * the C function every lambda's free goes through, which
                 * does nothing for a named function's constant box */
                Arena *a = e->arena;
                const CtorField *f = &sd->ctors[0]->fields[fi];
                Form *asc[3] = { form_sym(a, span, intern_cstr(e->st, "::")),
                                 ov_cform(e, v, f->name, span),
                                 form_sym(a, span, intern_cstr(e->st, "ptr")) };
                Form *cl[2] = { form_sym(a, span, intern_cstr(e->st, "tur_closure_drop")),
                                form_list(a, span, asc, 3) };
                bool sb = g_ov_building_drop;
                g_ov_building_drop = true;
                c = elab_form(e, form_list(a, span, cl, 2));
                g_ov_building_drop = sb;
            } else if (osig_field_kind(sd, fi, 0) == 4) {
                /* a struct in the struct, a sum with a free of its own: read
                 * into a local of the field's type, which is freed as one */
                const CtorField *f = &sd->ctors[0]->fields[fi];
                char nm[48];
                Type nt;
                snprintf(nm, sizeof nm, "__osig_f%u", (unsigned)elab_fresh_id(e));
                Binding *t2 = binding_new(e, intern_cstr(e->st, nm),
                                          osig_field_node_type(f, &nt) ? nt : *f->full_type, false,
                                          false, span);
                scope_add(e->scope, t2);
                bool sff = g_osig_sfree_field;
                g_osig_sfree_field = true;
                Expr *inner = osig_build_drop_fields(e, t2, ~0u, span);
                g_osig_sfree_field = sff;
                g_opt_owned_containers = true;
                g_ov_open_elab = e;
                bool sb = g_ov_building_drop;
                g_ov_building_drop = true;
                Expr *rd = inner ? elab_form(e, ov_cform(e, v, f->name, span)) : NULL;
                g_ov_building_drop = sb;
                if (rd) {
                    c = expr_new(e->arena, EX_LET, inner->type, span);
                    c->as.let_.bindings = (LetBinding *)arena_alloc(e->arena, sizeof(LetBinding));
                    c->as.let_.bindings[0].binding = t2;
                    c->as.let_.bindings[0].init = rd;
                    c->as.let_.n = 1;
                    c->as.let_.body = inner;
                    t2->let_init = rd;
                }
            }
            if (c) calls[n++] = c;
        }
        if (n == 1) r = calls[0];
        else if (n > 1) {
            r = expr_new(e->arena, EX_DO, calls[n - 1]->type, span);
            r->as.do_.items = (Expr **)arena_alloc(e->arena, n * sizeof(Expr *));
            memcpy(r->as.do_.items, calls, n * sizeof(Expr *));
            r->as.do_.n = n;
        }
    }
    g_ov_open_elab = so;
    g_opt_owned_containers = sflag;
    return r;
}

/* The free of the value `v` holds as a `set!` replaces it: what a local's
 * free at the end of its scope frees, and the pointer box an Option or a
 * Result keeps a struct of containers in -- which the base compiler frees
 * for the value a local ends its scope with, and for no other. */
Expr *osig_build_drop_replaced(Elab *e, Binding *v, uint32_t mask, Span span) {
    bool sb = g_osig_box_release;
    g_osig_box_release = true;
    Expr *r = osig_build_drop_fields(e, v, mask, span);
    g_osig_box_release = sb;
    return r;
}

/* An operation that discards elements of the container its first argument
 * is (overwrite, remove, clear, the program's own free): every container owns
 * its elements, so the operation frees what it discards -- its `owned` word
 * is set from the container's TYPE.  False: nothing to patch. */
bool osig_patch_elem_op(Elab *e, Expr *x) {
    if (!x || x->kind != EX_CALL || x->as.call_.fn_expr || !x->as.call_.fn_binding ||
        !x->as.call_.fn_binding->is_global || x->as.call_.n_args < 1 || !x->as.call_.args[0])
        return false;
    const char *nm = ov_fn_name(x->as.call_.fn_binding);
    if (!nm) return false;
    const Type *ct = &x->as.call_.args[0]->type;
    if ((ct->kind == TY_REF_IMMUT || ct->kind == TY_REF_MUT) && ct->as.ref_borrow.target_full)
        ct = ct->as.ref_borrow.target_full;
    OvKind kind;
    int ecls = osig_drop_class(e, ct, &kind);
    if (ecls != 1 && ecls != 4) return false;
    bool sflag = g_opt_owned_containers;
    const Elab *so = g_ov_open_elab;
    g_opt_owned_containers = true;
    g_ov_open_elab = e;
    int64_t edesc = ov_elem_desc(ct);
    bool mmbox = ov_mm_boxed_vals(ct);
    int64_t vec_owned = ecls == 4 ? 4 : ov_elem_desc_bits(edesc);
    int64_t mm_owned = ecls == 4 ? 1 : mmbox ? 2 : ov_elem_desc_bits(edesc);
    bool did = false;
    uint32_t n = x->as.call_.n_args;
    if (kind == OC_VEC && vec_owned &&
        ((strcmp(nm, "vec-set-o!") == 0 && n == 4) ||
         ((strcmp(nm, "vec-drop-last-o!") == 0 || strcmp(nm, "vec-free-o") == 0) && n == 2))) {
        Expr *lit = expr_new(e->arena, EX_INT_LIT, TYPE_INT, x->span);
        lit->as.i = vec_owned;
        x->as.call_.args[n - 1] = lit;
        did = true;
    } else if (kind == OC_MUTMAP && mm_owned) {
        if (strcmp(nm, "mutmap-set!") == 0 && n == 4)
            did = ov_retarget_owned(e, x, "mutmap-set-o!", mm_owned);
        else if (strcmp(nm, "mutmap-delete!") == 0 && n == 3)
            did = ov_retarget_owned(e, x, "mutmap-delete-o!", mm_owned);
        else if (strcmp(nm, "mutmap-free") == 0 && n == 1)
            did = ov_retarget_owned(e, x, "mutmap-free-o", mm_owned);
    }
    g_ov_open_elab = so;
    g_opt_owned_containers = sflag;
    return did;
}

Expr *osig_drop_defer(Elab *e, Expr *call, Span span) { return ov_drop_defer(e, call, span); }

void osig_retarget(Expr *x, const Binding *from, Binding *to) {
    OvRetarget r = { from, to };
    ov_retarget_visit(x, &r);
}

/* owned-sig (leak A, owned-sig-mut-cell-leak-investigation): the descriptor a
 * `^mut` cell that owns its container drops it by -- 0 unless the type is a
 * container whose elements (and keys) can hold nothing, ov_cell_own's own
 * test.  The spike decides the rest itself. */
int64_t osig_cell_desc(const Type *t) {
    Type ev, ek;
    memset(&ev, 0, sizeof ev);
    memset(&ek, 0, sizeof ek);
    OvKind kd = ov_container_kind(t, &ev, &ek);
    if (kd == OC_NONE || !ov_tco_cannot_hold(&ev, NULL, 0) ||
        ((kd == OC_MAP || kd == OC_MUTMAP) && !ov_tco_cannot_hold(&ek, NULL, 0)))
        return 0;
    return ov_container_desc(t, 1);
}

