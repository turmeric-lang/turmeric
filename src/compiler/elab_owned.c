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

static const Expr *ov_peel(const Expr *x);

static const Expr *ov_peel(const Expr *x) {
    while (x && x->kind == EX_ASCRIBE) x = x->as.ascribe_.inner;
    return x;
}

static const AdtDef *ov_dsum_def(const Type *t);
static const AdtDef *ov_csum_def(const Type *t);
static bool ov_csum_local_type(const Type *t);
static bool ov_cstruct_field_csum(const CtorDef *c, uint32_t fi);
static bool ov_optc_inner(const Type *t, Type *inner);
static Form *ov_sym_target(Elab *e, const void *ud, Span span);

static const char *ov_fn_name(const Binding *fb) {
    return (fb && fb->name) ? fb->name->name : NULL;
}

/* P7: is `x` a take (vec-pop!, vec-remove!, vec-replace!, mutmap-take!) of
 * a struct of containers (ov_cstruct_elem) a container owned?  It hands the
 * caller everything the struct holds: its containers (ov_struct_field_drops'
 * `whole`), and its closures, which the base compiler's fn-field drop then
 * frees with the local (elab_forms.c fnfield_fresh_walk). */
static bool ov_cstruct_elem(const Type *t);
static const char *ov_fn_name(const Binding *b);

/* P5: a slot of a struct for a container -- a top-level field `fi` (code
 * fi), or a container of a nested inline part (code OV_SLOT_LEAF + its
 * index among ov_struct_leaves). */
#define OV_SLOT_LEAF 64
static const Symbol *g_ov_cur_fn;
/* An entry point the elaborator calls while it elaborates a function body
 * runs walks that tell a self call (a back edge, a fact still being
 * inferred) from another call by this name: set it to the function being
 * elaborated first, never leave it to whichever function the last check
 * ran in (owned-pass-stale-current-function). */
#define OV_ENTER(e) (g_ov_cur_fn = (e)->current_fn_name)

static Type ov_csum_field_type(const Type *t, const CtorDef *c, uint32_t fi);


/* The move of `v` (an R1 move, Binding.owned_moves) the statement `a` is --
 * an argument of a store primitive's call, `(vec-push! out v)` -- or NULL.
 * (A store primitive stores last: nothing that could panic runs after the
 * container is the owner's.) */
static const char *ov_fn_name(const Binding *fb);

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

static const AdtDef *ov_field_part(const AdtDef *def, uint32_t fi, int depth);
static const AdtDef *ov_field_boxed(const AdtDef *def, uint32_t fi);

/* Does a call in TAIL position of `x` -- or the value of any `return` under
 * it -- that may become a backedge mention the handle?  A `^tailcall`, or a
 * call to the function being defined, which the emitter loops.  A scope-exit
 * drop of a value the call's arguments read cannot move ahead of the call:
 * it would turn a `^tailcall` into TUR-E0716 and quietly cost an unannotated
 * loop its constant stack.  So the drop is not added; the container leaks,
 * as before.  (Any other tail call reading the value is emitted as a call
 * followed by the drop, as for every other owned local.) */
static const Symbol *g_ov_cur_fn;

/* ------------------------------------------------------------------------- *
 * Freshness
 * ------------------------------------------------------------------------- */

static bool ov_csum_local_type(const Type *t);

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


static bool ov_def_has_nested_container(const AdtDef *def);
static bool ov_cstruct_part_fields(const AdtDef *pd, int depth);

/* ------------------------------------------------------------------------- *
 * Per-function inference (run with the other non-retain masks)
 * ------------------------------------------------------------------------- */

static bool ov_nested_cstruct(const Type *t);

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


static bool ov_def_has_nested_container(const AdtDef *def);

static int64_t ov_elem_desc(const Type *t);


/* ---- P5: a deep sum built over a parameter's container ------------------ *
 * `(defn parse-sum [toks i terms] (if done (Sum terms) (do (vec-push! terms
 * x) (parse-sum toks (+ i 1) terms))))` returns a tree that holds the Vec it
 * was handed: fresh where that argument is (owned_sum_param_mask).  Sound
 * when, path by path, the value takes the container at most once -- into a
 * constructor, or handed on to the function's own call at the same place --
 * and every other occurrence only lends it. */


static bool ov_def_has_nested_container(const AdtDef *def);

/* P7: a by-value struct a part of containers may be (the fields
 * ov_cstruct_part takes), as a parameter's type. */
static bool ov_cstruct_part_fields(const AdtDef *pd, int depth);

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

/* (the `defn` whose body is being elaborated: elab_owned_body_params) */
static const Symbol *g_ov_body_fn;
static Binding *const *g_ov_body_params;
static uint32_t g_ov_body_np;

static bool ov_cstruct_optc_field(const AdtDef *d, uint32_t fi);

static const AdtDef *ov_cstruct_part(const AdtDef *d, uint32_t fi, int depth);

static bool ov_csum_local_type(const Type *t);

/* P5: `a` is `(unwrap o)` / `(ok-val r)` -- a call of a function that hands
 * back the payload of its parameter (owned_returns_payload_mask) -- over a
 * local optional container or carrier sum that owns it: the payload's take,
 * so a move of the local (R1, ov_own_arg_refusal), whose other paths drop it
 * (ov_move_handoff).  The local's node, or NULL.  (Not a node on the carrier:
 * its box would be the taking path's to free.) */
static bool ov_csum_is_node(const Type *t);

/* ------------------------------------------------------------------------- *
 * Which calls return a fresh closure
 * ------------------------------------------------------------------------- */

static const Symbol *g_ov_body_fn;
static Binding *const *g_ov_body_params;
static uint32_t g_ov_body_np;
void elab_owned_body_params(Elab *e, const Symbol *fn_name, Binding *const *params,
                            uint32_t n_params) {
    OV_ENTER(e);
    g_ov_body_fn = fn_name;
    g_ov_body_params = params;
    g_ov_body_np = params ? n_params : 0;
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

static const AdtDef *ov_field_boxed(const AdtDef *def, uint32_t fi);

/* P5: the places the value `x` hands the whole struct of the local `a` on
 * from -- `a` itself, the by-value source of a rebuild chain, `(add (add a
 * 1) 2)`, or each branch of an `if` -- appended to `nodes` as the walk meets
 * them; false when `x` is no such value. */
/* `dslots` (NULL: none): the arms of an `if` that do not hand `a` on but
 * yield another fresh struct (ov_struct_whole_fresh, and deep for one
 * nesting parts) and never name it, `(if c a (make 1))`, appended -- each to
 * drop `a` whole before it runs (ov_whole_struct_drop_before). */
static uint32_t ov_rb_count(const Expr *x, const Binding *b);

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
/* Set while a local's free is built: a struct of containers' Option/Result
 * pointer box is the base compiler's to free (ov_csum_local_cstruct). */
static bool g_ov_csum_free_local = false;
/* owned-signatures-spike-plan: set while that pass builds the free of a
 * value a `set!` REPLACES.  The base compiler frees an Option's or a
 * Result's pointer box for the value a local holds when its scope ends; the
 * one a `set!` lets go of before that is nobody's, so its free takes the
 * box too. */
static bool g_osig_box_release = false;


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

/* The container `y` (an arm's value, through the drop glue trailing it)
 * takes of the arm's binders: a container binder, or a container field of a
 * binder of a struct of containers -- its binder (and *field, the field or
 * UINT32_MAX), or NULL. */
static bool ov_csum_type_owner(const Type *t);
static Type ov_csum_field_type(const Type *t, const CtorDef *c, uint32_t fi);

/* P5: a deep sum local's arm that hands out what it binds whole -- a
 * container, or a node of the local's own def (the walk keeps that one:
 * tur-owned-sum-walk's `keep`, which a node of another def's walk does not
 * honour) -- with the rest of the constructor freeable beside it: plain
 * values, containers and nodes.  `*var` is the value's variable node. */
static int64_t ov_dsum_field_code(const AdtDef *d, uint32_t ci, uint32_t fi);

/* sum-with-container-arm-node-never-freed: a carrier sum node -- a
 * non-generic defdata on the carrier (ov_csum_is_node) -- with a walk table
 * whose fields are containers and plain values alone: a take leaf whose
 * statements move a container binder out, `(Drag v k) (do (vec-push! keep v)
 * 1)`, frees the node's other containers (ov_dsum_rest_free_keep) and
 * releases the node. */
bool owned_dsum_walkable(const AdtDef *d);

static bool ov_csum_is_node(const Type *t);

static int64_t ov_dsum_field_code(const AdtDef *d, uint32_t ci, uint32_t fi);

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

/* ---- does `x` drop or replace one of the elements of container `c`? ---- */


/* ---- deep drops: what a body may drop that a parameter reaches ---- */


/* ---- a let-bound read: its uses, and the order against drops ---- */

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
            uint32_t m = 0;
            /* (and any deep sum the callee may take over: its parameter is
             * owned where every caller's argument is, and it may hand that on
             * to a rebuild slot -- `(f t r)` with `(defn f [a r] .. (app a
             * (Nil)) .. (sum r))` and `r` a view of `t`) */
            for (uint32_t i = 0; fb && !fb->body_is_inline_c && i < x->as.call_.n_args && i < 32;
                 i++) {
                const Expr *a = x->as.call_.args[i];
                if (a && ov_dsum_def(&a->type))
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

/* A fresh compile starts with none of the last compile's glue types, whose
 * memory that compile's arena took with it: the cc path a failed `tur jit`
 * compile falls back to is a second compile in the same process. */
void elab_owned_reset_places(void) {
    g_ov_glue_n = 0;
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

/* R2's two orders: a use that does not lend the global, and a `set!` of it.
 * Whichever is met second is refused -- each such use at its own place, so
 * one compile names them all. */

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

/* ---- P5: rebuild parameters (owned_dsum_own_param_mask) ----------------- *
 *
 * `(defn ins [t : T k : int] : T (match t (Leaf) (Node (Leaf) (vec-of k)
 * (Leaf)) (Node l v r) (if (< k (vec-get v 0)) (Node (ins l k) v r) (Node
 * l v (ins r k)))))` hands back a tree built of what it was handed: taking
 * `t` for fresh, and the binders of a match on it (or on one of those) for
 * its own, the value is a fresh deep sum -- each owned binding in it once on
 * a path, its own calls fresh where their arguments there are.  A caller
 * that hands in a fresh tree gets a fresh one back (ov_ds_fresh_call). */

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



/* ---- owned-param-wrapped-in-sum-other-path-leaks ------------------------ *
 * A fresh argument handed to a parameter the callee wraps in its value
 * (owned_wrap_param_mask) on one path and only lends on the others: bound
 * ahead of the call, and freed after it unless the value holds it -- a word
 * compare against each field of the live constructor that may. */
static bool ov_tco_cannot_hold(const Type *t, const AdtDef *self, int depth);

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

