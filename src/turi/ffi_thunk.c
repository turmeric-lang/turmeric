/* ffi_thunk.c -- see ffi_thunk.h.
 *
 * The per-call hot path is:
 *
 *     TuriValue args[]  --(marshal_i/f)-->  int64_t i_vals[] / double f_vals[]
 *                                                   |
 *                                                   v
 *                      1. JIT thunk (JIT builds): an exact-signature
 *                         trampoline c2mir synthesizes for the call's shape
 *                      2. the export's own `<mangled>__ffi` shim, which the
 *                         spice build emits with the real C types
 *                                                   |
 *                                                   v
 *                                          dlsym'd spice export
 *                                                   |
 *                                                   v
 *                                          int64_t / double / void
 *                                                   |
 *                                                   v
 *                                          TuriValue (turi_int / turi_float / turi_nil)
 *
 * Errors at any step short-circuit to a TuriValue error (turi_errorf),
 * which the eval loop surfaces to the user with the prompt-local span.
 */

#include "ffi_thunk.h"
#include "eval.h"                  /* turi_env_register_native */
#include "jit_ffi.h"               /* jit-ffi-c2mir-plan: runtime call thunks */
#include "collections_native.h"    /* turi_vec_elem / turi_native_vec_*: (Vec T) slots */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* TuriValue -> scalar marshaling                                      */
/* ------------------------------------------------------------------ */

/* int-class: int / bool / cstr / nil / struct-as-int all flatten to
 * an int64_t register. Float values are NOT auto-converted because
 * the call site expects a register class match -- silently widening
 * would corrupt the callee's ABI. */
static int marshal_arg_i(const TuriValue *v, int64_t *out) {
    switch (v->tag) {
        case TURI_INT:   *out = v->as_int; return 0;
        case TURI_BOOL:  *out = v->as_bool ? 1 : 0; return 0;
        case TURI_CSTR:  *out = (int64_t)(intptr_t)v->as_cstr; return 0;
        case TURI_NIL:   *out = 0; return 0;
        default:         return -1;
    }
}

/* float-class: accept floats verbatim and ints widened to double. The
 * reverse (float -> int) would lose precision and isn't allowed; users
 * cast explicitly. */
static int marshal_arg_f(const TuriValue *v, double *out) {
    switch (v->tag) {
        case TURI_FLOAT: *out = v->as_float; return 0;
        case TURI_INT:   *out = (double)v->as_int; return 0;
        default:         return -1;
    }
}

static const char *tag_name(TuriTag t) {
    switch (t) {
        case TURI_NIL:    return "nil";
        case TURI_BOOL:   return "bool";
        case TURI_INT:    return "int";
        case TURI_FLOAT:  return "float";
        case TURI_CSTR:   return "cstr";
        case TURI_SYNTAX: return "syntax";
        default:          return "value";
    }
}

static const char *class_name(char c) {
    switch (c) {
        case 'i': return ":int-class";
        case 'f': return ":float-class";
        case 'F': return ":float32-class";
        case 'v': return ":void";
        case 's': return "a record";
        case 'c': return "a function";
        case 'V': return "a vec";
        default:  return "<unknown>";
    }
}

/* ------------------------------------------------------------------ */
/* TuriNativeFn shim                                                   */
/* ------------------------------------------------------------------ */

/* The user-data pointer carried by each installed binding. The shim
 * calls the export through the JIT thunk or its __ffi shim using these
 * fields, then marshals args/results. We allocate one of these per
 * (binding-name, export) pair and leak them at REPL teardown -- the
 * image owns the underlying TurSpiceExport storage, and the shims
 * are themselves tiny (~64 bytes) so per-session leakage is bounded
 * by the export count. */
typedef struct FfiBindingUd {
    const TurSpiceExport *export_;
    /* An export with a by-value record slot (class 's'): the layout sig of
     * its whole signature, each parameter's offset into it, and the record
     * def of each slot ([0] the result, [1 + k] parameter k; NULL for a
     * scalar slot).  Noted by the interpreter when the module's own defn is
     * evaluated (tur_ffi_native_note_records) -- the manifest says only
     * :record, the module's source says which record. */
    char                  *rec_sig;
    size_t                *rec_arg_at;
    const struct AdtDef  **rec_defs;
    /* An export with a callback slot (class 'c'): per slot, the callback's
     * signature and the boxes made for it so far (NULL for any other slot;
     * the array itself NULL until the first is noted).  Noted, like the
     * records above, from the module's own defn when it is imported
     * (tur_ffi_native_note_callback) -- the manifest says only :fn. */
    struct FfiCbSlot     **cb_slots;
    uint32_t               cb_n;      /* length of cb_slots: the env may
                                       * outlive the image at teardown */
    /* An export with a (Vec T) or record slot: per slot ([0] the result,
     * [1 + k] parameter k) how its value crosses -- a vec's element, a
     * record's vec fields -- noted like the records above
     * (tur_ffi_native_note_vals): the manifest says only :vec / :record.
     * And the compiled-layout copies made of session vecs, which the compiled
     * side may keep (a renderer stores its points): freed with the env. */
    TurFfiValSpec         *val_specs;
    uint32_t               val_n;     /* length of val_specs, as cb_n */
    struct FfiVecCopy     *vec_copies;
} FfiBindingUd;

/* ------------------------------------------------------------------ */
/* notebook-cells-cannot-call-inline-c-spices: callback slots          */
/* ------------------------------------------------------------------ */

/* One fat closure the session made for a callback slot: the heap words
 *
 *     mem[0]  header -- the closure drop function, a no-op (the box is the
 *             session's, not the callee's: tur_closure_drop reads it)
 *     mem[1]  slot 0 -- the image's `<mangled>__ffi_cb<k>` trampoline, which
 *             the fat protocol calls as `R (*)(void *box, A...)`
 *     mem[2]  tur_ffi_cb_dispatch, which the trampoline calls back through
 *     mem[3]  the dispatch context: the Turmeric function and its classes
 *
 * with the handle pointing at mem[1].  Made once per (slot, function) and
 * kept until the env is freed: compiled code may hold the handle for as
 * long as the session (a renderer stored in a plot), and nothing tells us
 * when it lets go. */
typedef struct FfiCbBox {
    const void      *key;     /* the TuriClosure it calls */
    TurFfiCbCtx     *ctx;
    int64_t         *mem;
    struct FfiCbBox *next;
} FfiCbBox;

typedef struct FfiCbSlot {
    TurFfiCbSpec spec;
    FfiCbBox    *boxes;
} FfiCbSlot;

static void ffi_cb_box_keep(void *h) { (void)h; }

static void ffi_cb_spec_clear(TurFfiCbSpec *sp) {
    free(sp->arg_classes);
    free(sp->sig);
    free(sp->arg_at);
    free((void *)sp->arg_defs);
    memset(sp, 0, sizeof *sp);
}

static void ffi_cb_slot_free(FfiCbSlot *cs) {
    if (!cs) return;
    for (FfiCbBox *b = cs->boxes, *nx; b; b = nx) {
        nx = b->next;
        tur_ffi_cb_ctx_free(b->ctx);
        free(b->mem);
        free(b);
    }
    ffi_cb_spec_clear(&cs->spec);
    free(cs);
}

/* A callback slot: a function parameter (class 'c'), or a vec of functions
 * (class 'V' whose image carries a trampoline for its element). */
static bool ffi_slot_takes_callbacks(const TurSpiceExport *e, uint32_t k) {
    return e->arg_classes[k] == 'c' ||
           (e->arg_classes[k] == 'V' && e->cb_tramps && e->cb_tramps[k]);
}

static bool ffi_export_has_callbacks(const TurSpiceExport *e) {
    for (uint32_t k = 0; k < e->n_args; k++)
        if (ffi_slot_takes_callbacks(e, k)) return true;
    return false;
}

/* The handle for `fn` in callback slot k, made on first use.  NULL with
 * *err set when it cannot be made. */
static int64_t *ffi_cb_handle_for(TuriEnv *env, const FfiBindingUd *bud,
                                  uint32_t k, TuriValue fn, TuriValue *err) {
    const TurSpiceExport *e = bud->export_;
    FfiCbSlot *cs = bud->cb_slots ? bud->cb_slots[k] : NULL;
    if (!cs) {
        *err = turi_errorf(
            "ffi: '%s/%s' arg %u is a callback; import its module first so "
            "the session knows the callback's signature",
            e->module, e->name, k);
        return NULL;
    }
    void *tramp = e->cb_tramps ? e->cb_tramps[k] : NULL;
    if (!tramp) {
        *err = turi_errorf(
            "ffi: '%s/%s' arg %u is a callback and its image has no "
            "__ffi_cb%u trampoline -- rebuild the spice",
            e->module, e->name, k, k);
        return NULL;
    }
    const void *key = fn.as_closure;
    for (FfiCbBox *b = cs->boxes; b; b = b->next)
        if (b->key == key) return b->mem + 1;

    const TurFfiCbSpec *sp = &cs->spec;
    TurFfiCbCtx *ctx = tur_ffi_cb_ctx_new(env, fn, sp->ret_class,
                                          sp->arg_classes, sp->n_args);
    FfiCbBox *b = (FfiCbBox *)calloc(1, sizeof *b);
    int64_t *mem = (int64_t *)calloc(4, sizeof(int64_t));
    if (ctx && sp->sig) {
        /* The context owns what it is given: hand it copies. */
        size_t slen = strlen(sp->sig) + 1;
        char *sig = (char *)malloc(slen);
        size_t *at = (size_t *)calloc(sp->n_args ? sp->n_args : 1, sizeof(size_t));
        if (sig && at) {
            memcpy(sig, sp->sig, slen);
            if (sp->n_args) memcpy(at, sp->arg_at, sp->n_args * sizeof(size_t));
        }
        if (!sig || !at || tur_ffi_cb_ctx_set_agg(ctx, sig, at, sp->arg_defs,
                                                  sp->ret_def) != 0) {
            free(sig); free(at);
            tur_ffi_cb_ctx_free(ctx);
            ctx = NULL;
        }
    }
    if (!ctx || !b || !mem) {
        tur_ffi_cb_ctx_free(ctx);
        free(b); free(mem);
        *err = turi_error("ffi: out of memory making a callback");
        return NULL;
    }
    void (*keep)(void *) = ffi_cb_box_keep;
    void (*dispatch)(void *, const long long *, const double *,
                     const void *const *, long long *, double *, void *)
        = tur_ffi_cb_dispatch;
    /* Function pointers into the words, by memcpy (ISO C has no direct
     * function-pointer <-> integer conversion). */
    memcpy(&mem[0], &keep, sizeof keep);
    memcpy(&mem[1], &tramp, sizeof tramp);
    memcpy(&mem[2], &dispatch, sizeof dispatch);
    mem[3] = (int64_t)(intptr_t)ctx;
    b->key = key;
    b->ctx = ctx;
    b->mem = mem;
    b->next = cs->boxes;
    cs->boxes = b;
    return mem + 1;
}

static TuriClosure *ffi_cb_closure_for_handle(const FfiBindingUd *bud,
                                              uint32_t k, int64_t h) {
    FfiCbSlot *cs = bud->cb_slots && k < bud->cb_n ? bud->cb_slots[k] : NULL;
    for (FfiCbBox *b = cs ? cs->boxes : NULL; b; b = b->next)
        if ((int64_t)(intptr_t)(b->mem + 1) == h) return (TuriClosure *)b->key;
    return NULL;
}

static bool ffi_export_has_records(const TurSpiceExport *e) {
    if (e->ret_class == 's') return true;
    for (uint32_t k = 0; k < e->n_args; k++)
        if (e->arg_classes[k] == 's') return true;
    return false;
}

/* ------------------------------------------------------------------ */
/* plot-typed-api-has-no-ffi-shim: (Vec T) slots and records' vec fields */
/* ------------------------------------------------------------------ */

/* A vec's C header -- `{ int64_t *data; int64_t len; int64_t cap; }`, the
 * layout stdlib/vec.tur's bodies read.  The session's own vec box begins with
 * the same three words (collections_native.c), so a vec whose cells are
 * already what compiled code reads crosses as itself. */
typedef struct { int64_t *data; int64_t len; int64_t cap; } FfiVecHdr;

/* A compiled-layout copy of a session vec whose cells compiled code keeps
 * differently (a record's box, a float32's bits, a function's handle, a
 * nested copy).  `cells0` is what it held when the call began, so a copy
 * compiled code changed is written back; `owns_cells` when the cells are
 * record boxes the copy allocated.  Kept with the binding until the env is
 * freed: compiled code may keep the vec (`points` stores it). */
typedef struct FfiVecCopy {
    FfiVecHdr         *hdr;
    int64_t           *cells0;
    int64_t            n0;
    bool               owns_cells;
    struct FfiVecCopy *next;
} FfiVecCopy;

static void ffi_vec_copy_free(FfiVecCopy *c) {
    if (!c) return;
    if (c->hdr) {
        /* The cells as they are now: compiled code may have replaced some
         * (and freed the old boxes, as vec-set! does) or pushed its own. */
        for (int64_t i = 0; c->owns_cells && c->hdr->data && i < c->hdr->len; i++)
            free((void *)(intptr_t)c->hdr->data[i]);
        free(c->hdr->data);
        free(c->hdr);
    }
    free(c->cells0);
    free(c);
}

void tur_ffi_val_spec_clear(TurFfiValSpec *sp) {
    if (!sp) return;
    for (uint32_t i = 0; sp->fields && i < sp->n_fields; i++) {
        tur_ffi_val_spec_clear(sp->fields[i].vec);
        free(sp->fields[i].vec);
    }
    free(sp->fields);
    tur_ffi_val_spec_clear(sp->elem);
    free(sp->elem);
    free(sp->sig);
    memset(sp, 0, sizeof *sp);
}

static bool ffi_export_has_vecs(const TurSpiceExport *e) {
    if (e->ret_class == 'V') return true;
    for (uint32_t k = 0; k < e->n_args; k++)
        if (e->arg_classes[k] == 'V') return true;
    return false;
}

static const char *val_kind_name(char kind) {
    switch (kind) {
        case 'i': return "a word";
        case 'f': return "a float";
        case 'F': return "a float32";
        case 'c': return "a cstr";
        case 'b': return "a bool";
        case 's': return "a record";
        case 'V': return "a vec";
        case 'k': return "a function";
        default:  return "<unknown>";
    }
}

/* The tag the session's vec records for an element of kind `kind`. */
static uint8_t val_kind_tag(char kind) {
    switch (kind) {
        case 'f': case 'F': return (uint8_t)TURI_FLOAT;
        case 'c':           return (uint8_t)TURI_CSTR;
        case 'b':           return (uint8_t)TURI_BOOL;
        case 's':           return (uint8_t)TURI_STRUCT;
        case 'k':           return (uint8_t)TURI_CLOSURE;
        default:            return (uint8_t)TURI_INT;
    }
}

/* Whether a vec (spec kind 'V') crosses as a copy: its cells, or a nested
 * vec's, are not the session's bytes. */
static bool vec_needs_copy(const TurFfiValSpec *v) {
    const TurFfiValSpec *el = v ? v->elem : NULL;
    if (!el) return true;
    switch (el->kind) {
        case 's': case 'F': case 'k': return true;
        case 'V':                     return vec_needs_copy(el);
        default:                      return false;
    }
}

/* One call's marshalling: the binding, the parameter slot (UINT32_MAX for
 * the result) and where an error goes. */
typedef struct {
    TuriEnv      *env;
    FfiBindingUd *bud;
    uint32_t      k;
    TuriValue    *err;
} FfiMarshal;

static int ffi_m_fail(FfiMarshal *m, const char *what, size_t i, TuriValue got,
                      char want) {
    const TurSpiceExport *e = m->bud->export_;
    char slot[32];
    if (m->k == UINT32_MAX) snprintf(slot, sizeof slot, "result");
    else snprintf(slot, sizeof slot, "arg %u", m->k);
    *m->err = turi_errorf("ffi: '%s/%s' %s: %s %zu is %s, where %s was wanted",
                          e->module, e->name, slot, what, i, tag_name(got.tag),
                          val_kind_name(want));
    return -1;
}

static int marshal_vec_in(FfiMarshal *m, const TurFfiValSpec *v, TuriValue val,
                          int64_t *out);

/* A record's vec fields, in the C bytes tur_eval_agg_to_bytes packed: each
 * holds the session vec's word, replaced by what compiled code reads. */
static int marshal_rec_fields_in(FfiMarshal *m, const TurFfiValSpec *r,
                                 void *bytes) {
    for (uint32_t i = 0; i < r->n_fields; i++) {
        int64_t w = 0, nw = 0;
        memcpy(&w, (char *)bytes + r->fields[i].off, sizeof w);
        if (marshal_vec_in(m, r->fields[i].vec, turi_int(w), &nw) != 0)
            return -1;
        memcpy((char *)bytes + r->fields[i].off, &nw, sizeof nw);
    }
    return 0;
}

/* A session vec, as the word compiled code gets for it.
 *
 * A vec whose cells are already compiled code's (vec_needs_copy false) is
 * handed over itself -- one vec, as in a compiled program, so what either
 * side pushes the other sees.  Each cell is checked first (a record or a
 * function in a cell of an int vec would be the session's pointer, not
 * anything compiled code can read), a nested vec likewise, and the vec is
 * pinned: compiled code may keep it past every value the session holds
 * (density stores its samples).
 *
 * Any other vec is copied into the compiled layout, cell by cell -- a record
 * packed into a box (and its own vec fields marshalled), a float32 narrowed,
 * a function boxed around the slot's trampoline, a nested vec marshalled --
 * and the copy is kept with the binding and written back after the call if
 * compiled code changed it.  A snapshot, then: what the session pushes after
 * the call is not seen by a compiled holder of the copy. */
static int marshal_vec_in(FfiMarshal *m, const TurFfiValSpec *v, TuriValue val,
                          int64_t *out) {
    FfiVecHdr *src = val.tag == TURI_INT ? (FfiVecHdr *)(intptr_t)val.as_int : NULL;
    const TurFfiValSpec *el = v ? v->elem : NULL;
    if (!src || !el) return ffi_m_fail(m, "value", 0, val, 'V');
    size_t n = turi_vec_len(val);

    if (!vec_needs_copy(v)) {
        for (size_t i = 0; i < n; i++) {
            TuriValue c = turi_vec_elem(val, i);
            bool ok;
            switch (el->kind) {
                case 'f': ok = c.tag == TURI_FLOAT || c.tag == TURI_INT; break;
                case 'c': ok = c.tag == TURI_CSTR || c.tag == TURI_NIL ||
                               c.tag == TURI_INT; break;
                case 'b': ok = c.tag == TURI_BOOL || c.tag == TURI_INT; break;
                case 'V': ok = c.tag == TURI_INT && c.as_int; break;
                default:  ok = c.tag == TURI_INT || c.tag == TURI_NIL; break;
            }
            if (!ok) return ffi_m_fail(m, "element", i, c, el->kind);
            /* A bool rides its cell as 0/1 in compiled code; the session's
             * cell is the value's whole word, of which only the low byte is
             * the bool. */
            if (el->kind == 'b' && c.tag == TURI_BOOL)
                src->data[i] = c.as_bool ? 1 : 0;
            if (el->kind == 'V') {
                int64_t w = 0;
                if (marshal_vec_in(m, el, c, &w) != 0) return -1;
            }
        }
        (void)turi_env_pin_collection(m->env, src);
        *out = val.as_int;
        return 0;
    }

    size_t size = 0, align = 0;
    if (el->kind == 's' &&
        (!el->def || !el->sig ||
         !tur_jit_ffi_struct_layout(el->sig, &size, &align, NULL, NULL, 0, NULL))) {
        *m->err = turi_errorf("ffi: '%s/%s': no C layout for a vec's record type",
                              m->bud->export_->module, m->bud->export_->name);
        return -1;
    }
    FfiVecCopy *c = (FfiVecCopy *)calloc(1, sizeof *c);
    if (!c) goto oom;
    c->owns_cells = el->kind == 's';
    c->hdr = (FfiVecHdr *)calloc(1, sizeof *c->hdr);
    c->cells0 = (int64_t *)calloc(n ? n : 1, sizeof(int64_t));
    if (!c->hdr || !c->cells0) goto oom_c;
    c->hdr->data = n ? (int64_t *)calloc(n, sizeof(int64_t)) : NULL;
    if (n && !c->hdr->data) goto oom_c;
    c->hdr->cap = (int64_t)n;
    for (size_t i = 0; i < n; i++) {
        TuriValue x = turi_vec_elem(val, i);
        int64_t cell = 0;
        switch (el->kind) {
            case 's': {
                void *box = calloc(1, size ? size : 1);
                if (!box) goto oom_c;
                c->hdr->data[i] = (int64_t)(intptr_t)box;
                c->hdr->len = (int64_t)i + 1;
                if (!tur_eval_agg_to_bytes(el->def, el->sig, x, box)) {
                    ffi_vec_copy_free(c);
                    return ffi_m_fail(m, "element", i, x, 's');
                }
                if (marshal_rec_fields_in(m, el, box) != 0) {
                    ffi_vec_copy_free(c);
                    return -1;
                }
                cell = (int64_t)(intptr_t)box;
                break;
            }
            case 'F': {
                if (x.tag != TURI_FLOAT && x.tag != TURI_INT) {
                    ffi_vec_copy_free(c);
                    return ffi_m_fail(m, "element", i, x, 'F');
                }
                float f = (float)(x.tag == TURI_FLOAT ? x.as_float
                                                      : (double)x.as_int);
                memcpy(&cell, &f, sizeof f);   /* the upper half stays 0 */
                break;
            }
            case 'k': {
                if (x.tag != TURI_CLOSURE || !x.as_closure) {
                    ffi_vec_copy_free(c);
                    return ffi_m_fail(m, "element", i, x, 'k');
                }
                int64_t *h = ffi_cb_handle_for(m->env, m->bud, m->k, x, m->err);
                if (!h) { ffi_vec_copy_free(c); return -1; }
                cell = (int64_t)(intptr_t)h;
                break;
            }
            case 'V':
                if (marshal_vec_in(m, el, x, &cell) != 0) {
                    ffi_vec_copy_free(c);
                    return -1;
                }
                break;
            default:
                ffi_vec_copy_free(c);
                return ffi_m_fail(m, "element", i, x, el->kind);
        }
        c->hdr->data[i] = cell;
        c->hdr->len = (int64_t)i + 1;
        c->cells0[i] = cell;
    }
    c->n0 = (int64_t)n;
    c->next = m->bud->vec_copies;
    m->bud->vec_copies = c;
    *out = (int64_t)(intptr_t)c->hdr;
    return 0;
oom_c:
    ffi_vec_copy_free(c);
oom:
    *m->err = turi_error("ffi: out of memory marshalling a vec");
    return -1;
}

static TuriValue unmarshal_vec_out(FfiMarshal *m, const TurFfiValSpec *v,
                                   int64_t word);

/* A record compiled code made or changed: its vec fields hold compiled vec
 * words, replaced in the session's record value by session vecs. */
static TuriValue unmarshal_rec_fields_out(FfiMarshal *m, const TurFfiValSpec *r,
                                          const void *bytes, TuriValue rec) {
    if (turi_is_error(rec) || !r || !r->n_fields) return rec;
    for (uint32_t i = 0; i < r->n_fields; i++) {
        int64_t w = 0;
        memcpy(&w, (const char *)bytes + r->fields[i].off, sizeof w);
        TuriValue fv = unmarshal_vec_out(m, r->fields[i].vec, w);
        if (turi_is_error(fv)) return fv;
        if (!tur_eval_struct_set_path(rec, r->fields[i].path,
                                      r->fields[i].path_len, fv))
            return turi_error("ffi: internal: a vec field past its record's end");
    }
    return rec;
}

/* The session function a vec cell's handle was made for, or 0. */
static TuriClosure *ffi_cb_closure_for_handle(const FfiBindingUd *bud,
                                              uint32_t k, int64_t h);

/* One compiled cell of kind `el`, as a session value. */
static TuriValue unmarshal_cell(FfiMarshal *m, const TurFfiValSpec *el,
                                int64_t cell) {
    switch (el->kind) {
        case 'f': {
            union { int64_t i; double d; } u;
            u.i = cell;
            return turi_float(u.d);
        }
        case 'F': {
            float f;
            memcpy(&f, &cell, sizeof f);
            return turi_float((double)f);
        }
        case 'c': return cell ? turi_cstr((const char *)(intptr_t)cell) : turi_nil();
        case 'b': return turi_bool(cell != 0);
        case 's': {
            const void *box = (const void *)(intptr_t)cell;
            if (!box) return turi_error("ffi: a vec of records holds no record");
            TuriValue r = tur_eval_agg_from_bytes(m->env, el->def, el->sig, box);
            return unmarshal_rec_fields_out(m, el, box, r);
        }
        case 'V': return unmarshal_vec_out(m, el, cell);
        case 'k': {
            TuriClosure *cl = m->k == UINT32_MAX ? NULL
                            : ffi_cb_closure_for_handle(m->bud, m->k, cell);
            if (!cl)
                return turi_errorf(
                    "ffi: '%s/%s' put a function the session did not make into "
                    "a vec it was handed; the session cannot call it",
                    m->bud->export_->module, m->bud->export_->name);
            return turi_closure(cl);
        }
        default:  return turi_int(cell);
    }
}

/* Make a vec of words fit for the session after compiled code had it: every
 * cell gets the element's tag (cells compiled code pushed had none), and a
 * nested vec is made fit likewise (unmarshal_vec_out). */
static int retag_vec(FfiMarshal *m, const TurFfiValSpec *v, TuriValue val) {
    const TurFfiValSpec *el = v->elem;
    if (el->kind != 'V') {
        if (el->kind != 'i') turi_vec_retag_all(val, val_kind_tag(el->kind));
        return 0;
    }
    const FfiVecHdr *h = (const FfiVecHdr *)(intptr_t)val.as_int;
    for (int64_t i = 0; i < h->len; i++) {
        TuriValue nv = unmarshal_vec_out(m, el, h->data[i]);
        if (turi_is_error(nv)) { *m->err = nv; return -1; }
    }
    return 0;
}

/* A compiled vec word, as a session value.
 *
 * A vec of words is read in place: one the session made (handed back to it)
 * is the session's again, and one compiled code made is marked foreign --
 * it stays compiled code's, which may free it (linalg's mat-free frees a
 * `mat`'s data), and the session's vec-free frees it as the bare header it
 * is.  Either way its cells get their element tags.
 *
 * Any other vec becomes a fresh session vec of its elements; the compiled
 * one is left as it is -- whether the export made it or hands out one it
 * keeps, the signature does not say, so it is not ours to free. */
static TuriValue unmarshal_vec_out(FfiMarshal *m, const TurFfiValSpec *v,
                                   int64_t word) {
    const FfiVecHdr *h = (const FfiVecHdr *)(intptr_t)word;
    if (!h || !v || !v->elem) return turi_error("ffi: no vec where one was declared");
    if (!vec_needs_copy(v)) {
        if (!turi_env_pin_collection(m->env, (void *)h))
            turi_vec_mark_foreign((void *)h);
        TuriValue self = turi_int(word);
        if (retag_vec(m, v, self) != 0) return *m->err;
        return self;
    }
    TuriValue out = turi_native_vec_new(m->env);
    if (out.tag != TURI_INT || !out.as_int)
        return turi_error("ffi: out of memory unmarshalling a vec");
    for (int64_t i = 0; i < h->len; i++) {
        TuriValue el = unmarshal_cell(m, v->elem, h->data[i]);
        if (turi_is_error(el)) return el;
        turi_native_vec_push(m->env, out, el);
    }
    return out;
}

/* After the call, for a vec argument: a vec of words is re-tagged (above);
 * a copy compiled code changed -- a push, a vec-set! -- is read back into
 * the session's vec. */
static int writeback_vec_arg(FfiMarshal *m, const TurFfiValSpec *v,
                             TuriValue val, int64_t word) {
    if (!vec_needs_copy(v)) return retag_vec(m, v, val);
    FfiVecCopy *c = NULL;
    for (FfiVecCopy *x = m->bud->vec_copies; x; x = x->next)
        if ((int64_t)(intptr_t)x->hdr == word) { c = x; break; }
    if (!c) return 0;
    bool changed = c->hdr->len != c->n0;
    for (int64_t i = 0; !changed && i < c->n0; i++)
        changed = c->hdr->data[i] != c->cells0[i];
    if (!changed) return 0;
    TuriValue *cells = (TuriValue *)calloc(c->hdr->len ? (size_t)c->hdr->len : 1,
                                           sizeof *cells);
    if (!cells) { *m->err = turi_error("ffi: out of memory"); return -1; }
    for (int64_t i = 0; i < c->hdr->len; i++) {
        cells[i] = unmarshal_cell(m, v->elem, c->hdr->data[i]);
        if (turi_is_error(cells[i])) { *m->err = cells[i]; free(cells); return -1; }
    }
    turi_vec_truncate(val);
    for (int64_t i = 0; i < c->hdr->len; i++)
        turi_native_vec_push(m->env, val, cells[i]);
    free(cells);
    return 0;
}

/* ffi-spices-integration-plan S2: build the rest-list for a variadic
 * export.  Mirrors the compiled call sites' EX_CONS_LIST emission exactly:
 * right-folded malloc'd {int64 head, int64 tail} cells, empty list = 0, an
 * int-class element stored directly and a float element stored as its
 * IEEE-754 bit pattern (a plain integer cast would truncate 1.5 to 1).
 * Cells are deliberately never freed -- the compiled path's __tur_cons_of
 * has no free either (callees may retain the list), so per-call leakage is
 * the established semantics of variadic rest lists, not a REPL regression.
 * Returns 0 on success with *out_list set; -1 with *err filled. */
static int ffi_build_rest_list(const char *export_name, TuriValue *args,
                               uint32_t from, uint32_t to, char rest_class,
                               int64_t *out_list, TuriValue *err) {
    typedef struct { int64_t head; int64_t tail; } ConsCell;
    int64_t list = 0;
    for (uint32_t k = to; k > from; k--) {
        const TuriValue *v = &args[k - 1];
        int64_t head;
        if (rest_class == 'f') {
            double d;
            if (marshal_arg_f(v, &d) != 0) {
                *err = turi_errorf(
                    "ffi: '%s' rest arg %u: expected %s, got %s",
                    export_name, k - 1, class_name('f'), tag_name(v->tag));
                return -1;
            }
            union { double d; int64_t i; } u;
            u.d = d;
            head = u.i;
        } else {
            if (marshal_arg_i(v, &head) != 0) {
                *err = turi_errorf(
                    "ffi: '%s' rest arg %u: expected %s, got %s",
                    export_name, k - 1, class_name('i'), tag_name(v->tag));
                return -1;
            }
        }
        ConsCell *c = (ConsCell *)malloc(sizeof(ConsCell));
        if (!c) {
            *err = turi_error("ffi: out of memory building rest list");
            return -1;
        }
        c->head = head;
        c->tail = list;
        list = (int64_t)(intptr_t)c;
    }
    *out_list = list;
    return 0;
}

/* TUR_FFI_NO_JIT_THUNK=1 skips the ladder's JIT rung, so a JIT build calls a
 * spice export through its `__ffi` shim -- the rung a JIT-less build relies
 * on, which the JIT would otherwise answer first for every scalar export.
 * For tests (repl-spice-call.sh's shim pass) and for bisecting a suspected
 * thunk bug; read once. */
static bool ffi_skip_jit_thunk(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *v = getenv("TUR_FFI_NO_JIT_THUNK");
        cached = (v && *v && strcmp(v, "0") != 0) ? 1 : 0;
    }
    return cached == 1;
}

static TuriValue ffi_native_shim(TuriEnv *env, TuriValue *args, uint32_t n,
                                  void *ud) {
    FfiBindingUd *bud = (FfiBindingUd *)ud;
    const TurSpiceExport *e = bud->export_;

    if (e->ret_class == '?') {
        return turi_errorf(
            "ffi: spice export '%s/%s' returns a type the FFI layer "
            "can't represent yet -- only :int / :float / :void / "
            "primitives are supported in v1",
            e->module, e->name);
    }
    /* S2: a variadic export's n_args INCLUDES the trailing rest-list slot;
     * the REPL call supplies at least the positional prefix, and everything
     * beyond it is folded into the cons list below. */
    uint32_t fixed = e->is_variadic ? e->n_args - 1 : e->n_args;
    if (e->is_variadic ? (n < fixed) : (n != e->n_args)) {
        return turi_errorf(
            "ffi: '%s/%s' expects %s%u arg%s, got %u",
            e->module, e->name,
            e->is_variadic ? "at least " : "",
            (unsigned)fixed, fixed == 1 ? "" : "s",
            (unsigned)n);
    }
    uint32_t nslots = e->n_args;   /* what the callee's C signature takes */

    /* A record slot crosses as a pointer to the record's C bytes, which only
     * the export's own shim knows how to hand on, packed against the layout
     * the module's declared types give. */
    bool has_rec = ffi_export_has_records(e);
    if (has_rec && !bud->rec_sig)
        return turi_errorf(
            "ffi: '%s/%s' takes or returns a record; import its module first "
            "so the session knows the record's layout",
            e->module, e->name);
    if (has_rec && !e->ffi_shim)
        return turi_errorf(
            "ffi: '%s/%s' takes or returns a record and its image has no "
            "__ffi shim -- rebuild the spice", e->module, e->name);
    /* A vec slot's cells are marshalled by its element type, which only the
     * module's declared types give. */
    bool has_vec = ffi_export_has_vecs(e);
    if ((has_vec || has_rec) && !bud->val_specs)
        return turi_errorf(
            "ffi: '%s/%s' takes or returns a %s; import its module first so "
            "the session knows its element types", e->module, e->name,
            has_vec ? "vec" : "record");

    /* Marshal args -- abort on the first mismatch with a per-arg diagnostic so
     * the user knows exactly which value was wrong.  Small arities use inline
     * scratch; wider ones spill to the heap (no fixed arity cap here).  A single
     * cleanup path frees any spill on every exit. */
    int64_t  i_inl[TUR_SPICE_ARITY_FASTPATH];
    double   f_inl[TUR_SPICE_ARITY_FASTPATH];
    int64_t *i_vals = i_inl, *i_heap = NULL;
    double  *f_vals = f_inl, *f_heap = NULL;
    if (nslots > TUR_SPICE_ARITY_FASTPATH) {
        i_heap = (int64_t *)malloc((size_t)nslots * sizeof(int64_t));
        f_heap = (double  *)malloc((size_t)nslots * sizeof(double));
        if (!i_heap || !f_heap) {
            free(i_heap); free(f_heap);
            return turi_error("ffi: out of memory marshalling call");
        }
        i_vals = i_heap; f_vals = f_heap;
    }

    TuriValue result;
    void **rec_bufs = has_rec ? (void **)calloc((size_t)nslots + 1, sizeof(void *))
                              : NULL;
    if (has_rec && !rec_bufs) {
        free(i_heap); free(f_heap);
        return turi_error("ffi: out of memory marshalling call");
    }
    for (uint32_t k = 0; k < fixed; k++) {
        char cls = e->arg_classes[k];
        if (cls == 's') {
            const char *at = bud->rec_sig + bud->rec_arg_at[k];
            size_t size = 0, align = 0;
            const struct AdtDef *def = bud->rec_defs[1 + k];
            if (!def || !tur_jit_ffi_struct_layout(at, &size, &align, NULL, NULL,
                                                    0, NULL)) {
                result = turi_errorf("ffi: '%s/%s' arg %u: no C layout for its "
                                     "record type", e->module, e->name, k);
                goto cleanup;
            }
            rec_bufs[1 + k] = calloc(1, size ? size : 1);
            if (!rec_bufs[1 + k] ||
                !tur_eval_agg_to_bytes(def, at, args[k], rec_bufs[1 + k])) {
                result = turi_errorf(
                    "ffi: '%s/%s' arg %u: expected a record, got %s",
                    e->module, e->name, k, tag_name(args[k].tag));
                goto cleanup;
            }
            /* Its vec fields: the session vecs' words, as compiled code reads
             * them (a by-value record: nothing is written back). */
            {
                FfiMarshal m = { env, bud, k, &result };
                if (bud->val_specs[1 + k].kind == 's' &&
                    marshal_rec_fields_in(&m, &bud->val_specs[1 + k],
                                          rec_bufs[1 + k]) != 0)
                    goto cleanup;
            }
            i_vals[k] = (int64_t)(intptr_t)rec_bufs[1 + k];
            f_vals[k] = 0.0;
        } else if (cls == 'c') {
            /* A callback: the session's fat box around the image's
             * trampoline, which calls this function back. */
            if (args[k].tag != TURI_CLOSURE || !args[k].as_closure) {
                result = turi_errorf(
                    "ffi: '%s/%s' arg %u: expected %s, got %s",
                    e->module, e->name, k,
                    class_name(cls), tag_name(args[k].tag));
                goto cleanup;
            }
            int64_t *h = ffi_cb_handle_for(env, bud, k, args[k], &result);
            if (!h) goto cleanup;
            i_vals[k] = (int64_t)(intptr_t)h;
            f_vals[k] = 0.0;
        } else if (cls == 'V') {
            FfiMarshal m = { env, bud, k, &result };
            if (marshal_vec_in(&m, &bud->val_specs[1 + k], args[k], &i_vals[k]) != 0)
                goto cleanup;
            f_vals[k] = 0.0;
        } else if (cls == 'i') {
            if (marshal_arg_i(&args[k], &i_vals[k]) != 0) {
                result = turi_errorf(
                    "ffi: '%s/%s' arg %u: expected %s, got %s",
                    e->module, e->name, k,
                    class_name(cls), tag_name(args[k].tag));
                goto cleanup;
            }
        } else if (cls == 'f') {
            if (marshal_arg_f(&args[k], &f_vals[k]) != 0) {
                result = turi_errorf(
                    "ffi: '%s/%s' arg %u: expected %s, got %s",
                    e->module, e->name, k,
                    class_name(cls), tag_name(args[k].tag));
                goto cleanup;
            }
        } else {
            result = turi_errorf(
                "ffi: '%s/%s' arg %u has unsupported class '%c'",
                e->module, e->name, k, cls);
            goto cleanup;
        }
    }

    /* S2: fold everything past the positional prefix into the rest list
     * and hand it to the callee's final (int64 cons-list-pointer) slot. */
    if (e->is_variadic) {
        int64_t list = 0;
        TuriValue err;
        char ename[512];
        snprintf(ename, sizeof ename, "%s/%s", e->module, e->name);
        if (ffi_build_rest_list(ename, args, fixed, n, e->rest_class,
                                &list, &err) != 0) {
            result = err;
            goto cleanup;
        }
        i_vals[fixed] = list;
        f_vals[fixed] = 0.0;
    }

    {
        int64_t out_i = 0;
        double  out_f = 0.0;
        /* A record result: the shim copies it into the buffer *out_i names. */
        if (e->ret_class == 's') {
            size_t size = 0, align = 0;
            if (!bud->rec_defs[0] ||
                !tur_jit_ffi_struct_layout(bud->rec_sig, &size, &align, NULL,
                                           NULL, 0, NULL)) {
                result = turi_errorf("ffi: '%s/%s': no C layout for its "
                                     "record result", e->module, e->name);
                goto cleanup;
            }
            rec_bufs[0] = calloc(1, size ? size : 1);
            if (!rec_bufs[0]) {
                result = turi_error("ffi: out of memory marshalling call");
                goto cleanup;
            }
            out_i = (int64_t)(intptr_t)rec_bufs[0];
        }
        /* Fallback ladder (jit-ffi-c2mir-plan section 2.4).  Step 1: a JIT
         * build synthesizes the exact-signature thunk at runtime -- any
         * arity, any int/float mix.  A provider failure (c2mir error) falls
         * through to the shim rung rather than erroring, so a JIT build is
         * never WORSE than a non-JIT one.  Step 2: the export's own __ffi
         * shim.  There is no step 3 since the generated shape table was
         * retired (ffi-spices-integration-plan S5). */
        const TurJitFfiProvider *jp = has_rec || ffi_skip_jit_thunk()
                                    ? NULL : tur_jit_ffi_provider();
        TurJitFfiThunkFn jt = NULL;
        if (jp) {
            char sig[TUR_SPICE_ARITY_FASTPATH + 3];
            char *sigp = sig;
            char *sig_heap = NULL;
            if ((size_t)nslots + 3 > sizeof sig) {
                sig_heap = (char *)malloc((size_t)nslots + 3);
                sigp = sig_heap;
            }
            if (sigp) {
                sigp[0] = e->ret_class;
                sigp[1] = ':';
                if (nslots) memcpy(sigp + 2, e->arg_classes, nslots);
                /* A callback slot is the int64 closure handle in C, a vec
                 * slot the vec pointer. */
                for (uint32_t k = 0; k < nslots; k++)
                    if (sigp[2 + k] == 'c' || sigp[2 + k] == 'V')
                        sigp[2 + k] = 'i';
                if (sigp[0] == 'V') sigp[0] = 'i';
                sigp[nslots + 2] = '\0';
                jt = jp->thunk_for(sigp, NULL, 0);
            }
            free(sig_heap);
        }
        if (jt) {
            jt(e->fn_ptr, i_vals, f_vals, NULL, &out_i, &out_f, NULL);
        } else if (e->ffi_shim) {
            /* interpreter-arbitrary-arity-ffi (Phase 3): the spice emitted a
             * per-export shim with its concrete signature baked in.  Call it
             * directly with the marshalled buffers -- no arity ceiling, and
             * the int/float mix is irrelevant. */
            e->ffi_shim(i_vals, f_vals, &out_i, &out_f);
        } else {
            /* No JIT thunk and no shim: a library built before shim emission
             * (2026-07-22), on a build without the JIT -- or one whose JIT
             * declined this signature.  The generated shape table that used
             * to answer here is gone (ffi-spices-integration-plan S5); the
             * export loaded fine and its siblings remain callable, and
             * rebuilding the spice gives it a shim. */
            result = turi_errorf(
                "ffi: '%s/%s' cannot be called from the interpreter: its "
                "library has no __ffi shim%s. Rebuild the spice (the REPL "
                "rebuilds it when its sources change).",
                e->module, e->name,
                tur_jit_ffi_provider() ? "" : " and this build has no JIT");
            goto cleanup;
        }
        switch (e->ret_class) {
            /* A :cstr export returned a pointer the compiled code owns, a
             * :bool one a 0/1 word: hand them back as what they are, so
             * `(println (test->str r))` prints the string, not its address. */
            case 'i':
                if (e->ret_tag == 'c')
                    result = out_i ? turi_cstr((const char *)(intptr_t)out_i)
                                   : turi_nil();
                else if (e->ret_tag == 'b')
                    result = turi_bool(out_i != 0);
                else
                    result = turi_int(out_i);
                break;
            case 'f': result = turi_float(out_f); break;
            case 's': {
                FfiMarshal m = { env, bud, UINT32_MAX, &result };
                result = tur_eval_agg_from_bytes(env, bud->rec_defs[0],
                                                 bud->rec_sig, rec_bufs[0]);
                if (bud->val_specs[0].kind == 's')
                    result = unmarshal_rec_fields_out(&m, &bud->val_specs[0],
                                                      rec_bufs[0], result);
                break;
            }
            case 'V': {
                TuriValue err = turi_nil();
                FfiMarshal m = { env, bud, UINT32_MAX, &err };
                result = unmarshal_vec_out(&m, &bud->val_specs[0], out_i);
                break;
            }
            case 'v': result = turi_nil();        break;
            default:  result = turi_error("ffi: internal: bad ret class"); break;
        }
        /* What compiled code did to the vecs it was handed. */
        for (uint32_t k = 0; has_vec && k < fixed && !turi_is_error(result); k++) {
            if (e->arg_classes[k] != 'V') continue;
            TuriValue err = turi_nil();
            FfiMarshal m = { env, bud, k, &err };
            if (writeback_vec_arg(&m, &bud->val_specs[1 + k], args[k], i_vals[k]) != 0)
                result = err;
        }
    }

cleanup:
    if (rec_bufs) {
        for (uint32_t k = 0; k <= nslots; k++) free(rec_bufs[k]);
        free(rec_bufs);
    }
    free(i_heap);
    free(f_heap);
    return result;
}

/* ------------------------------------------------------------------ */
/* jit-ffi-c2mir-plan F2: thunk-backed extern-c natives                 */
/* ------------------------------------------------------------------ */

/* Per-registration payload.  Process-lifetime (matching every other turi
 * native ud); the classes tail is copied at registration so it cannot
 * dangle into elaboration arenas. */
typedef struct ExternThunkUd {
    void       *fn;
    const char *name;      /* for diagnostics; borrowed (interned symbol) */
    char        ret_class;
    uint32_t    n_args;
    char        classes[]; /* n_args entries, 'i'/'f'/'F' */
} ExternThunkUd;

static TuriValue extern_thunk_native(TuriEnv *env, TuriValue *args,
                                     uint32_t n, void *ud) {
    const ExternThunkUd *x = (const ExternThunkUd *)ud;

    /* Same capability bit as dlopen/dlsym: a sandboxed env must not reach
     * arbitrary process symbols through a declaration it evaluated. */
    if (!(env->caps & TURI_CAP_FFI))
        return turi_errorf(
            "ffi: extern-c '%s' is not allowed in a sandboxed environment",
            x->name);

    const TurJitFfiProvider *jp = tur_jit_ffi_provider();
    if (!jp)
        return turi_errorf(
            "ffi: calling extern-c '%s' under --interpret requires a "
            "JIT-enabled build (-DTUR_JIT=ON)", x->name);

    if (n != x->n_args)
        return turi_errorf("ffi: '%s' expects %u arg%s, got %u", x->name,
                           (unsigned)x->n_args, x->n_args == 1 ? "" : "s",
                           (unsigned)n);

    int64_t  i_inl[TUR_SPICE_ARITY_FASTPATH];
    double   f_inl[TUR_SPICE_ARITY_FASTPATH];
    int64_t *i_vals = i_inl, *i_heap = NULL;
    double  *f_vals = f_inl, *f_heap = NULL;
    if (n > TUR_SPICE_ARITY_FASTPATH) {
        i_heap = (int64_t *)malloc((size_t)n * sizeof(int64_t));
        f_heap = (double  *)malloc((size_t)n * sizeof(double));
        if (!i_heap || !f_heap) {
            free(i_heap); free(f_heap);
            return turi_error("ffi: out of memory marshalling call");
        }
        i_vals = i_heap; f_vals = f_heap;
    }

    TuriValue result;
    for (uint32_t k = 0; k < n; k++) {
        char cls = x->classes[k];
        int rc = tur_jit_ffi_class_is_int(cls)
                     ? marshal_arg_i(&args[k], &i_vals[k])
                     : marshal_arg_f(&args[k], &f_vals[k]);
        if (rc != 0) {
            result = turi_errorf("ffi: '%s' arg %u: expected %s, got %s",
                                 x->name, k, class_name(cls),
                                 tag_name(args[k].tag));
            goto cleanup;
        }
    }

    {
        char sig_inl[TUR_SPICE_ARITY_FASTPATH + 3];
        char *sig = sig_inl, *sig_heap = NULL;
        if ((size_t)n + 3 > sizeof sig_inl) {
            sig_heap = (char *)malloc((size_t)n + 3);
            if (!sig_heap) {
                result = turi_error("ffi: out of memory building signature");
                goto cleanup;
            }
            sig = sig_heap;
        }
        sig[0] = x->ret_class;
        sig[1] = ':';
        if (n) memcpy(sig + 2, x->classes, n);
        sig[n + 2] = '\0';

        char errbuf[256];
        TurJitFfiThunkFn jt = jp->thunk_for(sig, errbuf, sizeof errbuf);
        free(sig_heap);
        if (!jt) {
            result = turi_errorf("ffi: '%s': %s", x->name, errbuf);
            goto cleanup;
        }

        int64_t out_i = 0;
        double  out_f = 0.0;
        jt(x->fn, i_vals, f_vals, NULL, &out_i, &out_f, NULL);
        switch (x->ret_class) {
            case 'f':
            case 'F': result = turi_float(out_f); break;
            case 'v': result = turi_nil();        break;
            default:
                /* Every integer class: the thunk already extended the
                 * callee's exact-width result into out_i. */
                result = tur_jit_ffi_class_is_int(x->ret_class)
                             ? turi_int(out_i)
                             : turi_error("ffi: internal: bad ret class");
                break;
        }
    }

cleanup:
    free(i_heap);
    free(f_heap);
    return result;
}

int tur_ffi_register_extern_thunk(TuriEnv *env, const char *name, void *fn,
                                  char ret_class, const char *arg_classes,
                                  uint32_t n) {
    if (!env || !name || !fn) return -1;
    ExternThunkUd *ud =
        (ExternThunkUd *)calloc(1, sizeof(*ud) + (size_t)n);
    if (!ud) return -1;
    ud->fn        = fn;
    ud->name      = name;
    ud->ret_class = ret_class;
    ud->n_args    = n;
    if (n && arg_classes) memcpy(ud->classes, arg_classes, n);
    /* The ud belongs to THIS env, not the process: a procedural macro runs
     * turi inside `tur build`, and that env is torn down per compile.  With
     * a plain register_native the payload outlived it and LeakSanitizer
     * failed the compile -- the compiler/codegen path is leak-clean by
     * policy (CLAUDE.md), and only a JIT build reaches this path at all,
     * which is why the default suite never saw it. */
    turi_env_register_native_ex(env, name, extern_thunk_native, ud, free);
    return 0;
}

/* ------------------------------------------------------------------ */
/* (reload) native                                                     */
/* ------------------------------------------------------------------ */

/* installed-spice-libraries IL5: rebuild every ATTACHED image (a `:spice`
 * load, or one attached for an import) whose sources changed since it was
 * built.  Only a --path install or a local checkout can change; a git
 * install's tree is the registry's.  The old image is retired, not freed, so
 * bindings already handed out keep their borrowed strings.  Returns how many
 * were rebuilt. */
static int reload_attached_images(TuriEnv *env) {
    int rebuilt = 0;
    for (struct TurSpiceImageNode *n = env->attached_spice_images; n; n = n->next) {
        if (!n->image || tur_spice_image_is_fresh(n->image)) continue;
        const char *root = tur_spice_image_root(n->image);
        TurSpiceImage *fresh = NULL;
        if (tur_spice_image_load(root, getenv("TUR_BIN"), &fresh) != 0 || !fresh) {
            printf("(reload) %s: rebuild failed; previous image left in place\n",
                   root ? root : "(spice)");
            continue;
        }
        struct TurSpiceImageNode *old =
            (struct TurSpiceImageNode *)calloc(1, sizeof(*old));
        if (!old) { tur_spice_image_free(fresh); continue; }
        old->image = n->image;
        old->next  = env->retired_spice_images;
        env->retired_spice_images = old;
        n->image = fresh;
        uint32_t n_exports = tur_spice_image_count(fresh);
        (void)tur_ffi_install_spice_bindings(env, fresh);
        printf("(reload) rebuilt %u export%s from %s\n",
               n_exports, n_exports == 1 ? "" : "s", tur_spice_image_root(fresh));
        rebuilt++;
    }
    fflush(stdout);
    return rebuilt;
}

TuriValue tur_ffi_reload_spice(TuriEnv *env) {
    if (!env) return turi_error("(reload) no env");

    int n_attached_rebuilt = reload_attached_images(env);

    /* RP7: self-heal path -- when the initial REPL load failed
     * (compile error in user code, missing build.tur, etc.), the
     * user can fix the source and retry without restarting. We try
     * a fresh discover from cwd. If there's no project at all, the
     * loader returns 1 and we surface a clean "nothing to reload". */
    if (!env->spice_image) {
        TurSpiceImage *fresh0 = NULL;
        int rc0 = tur_spice_image_load(".", getenv("TUR_BIN"), &fresh0);
        if (rc0 == 1) {
            if (env->attached_spice_images) {
                if (n_attached_rebuilt == 0) printf("(reload) no changes\n");
                fflush(stdout);
                return turi_nil();
            }
            printf("(reload) no spice project here; nothing to reload\n");
            fflush(stdout);
            return turi_error("(reload) no spice loaded");
        }
        if (rc0 != 0 || !fresh0) {
            /* Loader already printed a diagnostic. */
            return turi_error("(reload) failed");
        }
        env->spice_image = fresh0;
        uint32_t n0 = tur_spice_image_count(fresh0);
        (void)tur_ffi_install_spice_bindings(env, fresh0);
        printf("(reload) loaded %u export%s from %s\n",
               n0, n0 == 1 ? "" : "s", tur_spice_image_root(fresh0));
        fflush(stdout);
        return turi_nil();
    }
    if (tur_spice_image_is_fresh(env->spice_image)) {
        if (n_attached_rebuilt > 0) return turi_nil();
        printf("(reload) no changes\n");
        fflush(stdout);
        return turi_nil();
    }

    /* Take a snapshot of where we are so we can reload the *same*
     * project even if the cwd has since drifted (the user may have
     * changed directories via shell escapes, or a spice may have
     * chdir'd). */
    const char *root = tur_spice_image_root(env->spice_image);
    TurSpiceImage *fresh = NULL;
    int rc = tur_spice_image_load(root, getenv("TUR_BIN"), &fresh);
    if (rc != 0 || !fresh) {
        printf("(reload) failed; previous spice image left in place\n");
        fflush(stdout);
        return turi_error("(reload) failed");
    }

    /* Push the old image onto the retired list so existing FFI
     * bindings keep their borrowed name strings valid. */
    struct TurSpiceImageNode *node =
        (struct TurSpiceImageNode *)calloc(1, sizeof(*node));
    if (!node) {
        /* Out of memory mid-swap: leak the new image and abort the
         * reload to preserve the old one (any other choice trades a
         * small leak for use-after-free risk in installed bindings). */
        tur_spice_image_free(fresh);
        return turi_error("(reload) oom");
    }
    node->image = env->spice_image;
    node->next  = env->retired_spice_images;
    env->retired_spice_images = node;

    env->spice_image = fresh;
    uint32_t n_exports = tur_spice_image_count(fresh);
    (void)tur_ffi_install_spice_bindings(env, fresh);
    printf("(reload) rebuilt %u export%s\n",
           n_exports, n_exports == 1 ? "" : "s");
    fflush(stdout);
    return turi_nil();
}

static TuriValue native_reload(TuriEnv *env, TuriValue *args, uint32_t n,
                                void *ud) {
    (void)args; (void)ud;
    if (n != 0) {
        return turi_errorf("(reload) takes no arguments, got %u", n);
    }
    return tur_ffi_reload_spice(env);
}

void tur_ffi_register_reload_native(TuriEnv *env) {
    if (!env) return;
    turi_env_register_native(env, "reload", native_reload, NULL);
}

/* ------------------------------------------------------------------ */
/* Binding installer                                                   */
/* ------------------------------------------------------------------ */

uint32_t tur_ffi_install_spice_bindings(TuriEnv *env, TurSpiceImage *img) {
    if (!env || !img) return 0;
    uint32_t count = tur_spice_image_count(img);
    for (uint32_t i = 0; i < count; i++) {
        const TurSpiceExport *e = tur_spice_image_at(img, i);
        if (!e) continue;

        /* One FfiBindingUd per binding; both bindings (bare + qualified)
         * share it. Leaked at process exit -- see comment on the struct. */
        FfiBindingUd *ud = (FfiBindingUd *)calloc(1, sizeof(*ud));
        if (!ud) {
            fprintf(stderr,
                    "tur repl: ffi binding install for '%s/%s' failed (oom)\n",
                    e->module, e->name);
            continue;
        }
        ud->export_ = e;

        /* Bare name: collisions go last-write-wins, matching how the
         * env already handles `(def foo ...)` redefinition. */
        turi_env_register_native(env, e->name, ffi_native_shim, ud);

        /* Qualified `<module>/<defn>` form. We have to build the
         * string ourselves because turi_env_register_native expects a
         * NUL-terminated key it can borrow long-term; passing a local
         * stack buffer would dangle. */
        size_t qlen = strlen(e->module) + 1 + strlen(e->name) + 1;
        char  *qkey = (char *)malloc(qlen);
        if (qkey) {
            snprintf(qkey, qlen, "%s/%s", e->module, e->name);
            turi_env_register_native(env, qkey, ffi_native_shim, ud);
            /* qkey is referenced by the env binding's name field; do
             * not free here. */
        }
    }
    return count;
}

/* notebook-cells-cannot-call-inline-c-spices: the same bindings for a spice
 * an embedder attaches (turi_env_attach_spice), with nothing leaked -- each
 * export's user data and its qualified name are one allocation the env frees
 * at turi_env_free, through one finalizer (a second binding of the same
 * export shares the user data and registers none). */
typedef struct FfiOwnedUd {
    FfiBindingUd ud;      /* first: ffi_native_shim reads it as FfiBindingUd */
    char        *qkey;
} FfiOwnedUd;

static void ffi_owned_ud_free(void *p) {
    FfiOwnedUd *o = (FfiOwnedUd *)p;
    if (!o) return;
    free(o->ud.rec_sig);
    free(o->ud.rec_arg_at);
    free(o->ud.rec_defs);
    if (o->ud.cb_slots) {
        for (uint32_t k = 0; k < o->ud.cb_n; k++)
            ffi_cb_slot_free(o->ud.cb_slots[k]);
        free(o->ud.cb_slots);
    }
    if (o->ud.val_specs) {
        for (uint32_t k = 0; k < o->ud.val_n; k++)
            tur_ffi_val_spec_clear(&o->ud.val_specs[k]);
        free(o->ud.val_specs);
    }
    for (FfiVecCopy *c = o->ud.vec_copies, *nx; c; c = nx) {
        nx = c->next;
        ffi_vec_copy_free(c);
    }
    free(o->qkey);
    free(o);
}

uint32_t tur_ffi_install_spice_bindings_owned(TuriEnv *env, TurSpiceImage *img) {
    if (!env || !img) return 0;
    uint32_t count = tur_spice_image_count(img), bound = 0;
    for (uint32_t i = 0; i < count; i++) {
        const TurSpiceExport *e = tur_spice_image_at(img, i);
        if (!e) continue;
        /* Only what the shim can marshal: a struct-shaped export left
         * unbound keeps its interpreted defn, which may well run (pure
         * Turmeric), where a bound one could only report the FFI limit.
         * The manifest classes alone cannot tell: it spells a struct
         * parameter :any, which reads as class 'i'.  The emitter writes a
         * `__ffi` shim only for an export whose every slot is a scalar or an
         * opaque handle, so its presence is the test. */
        if (!e->ffi_shim) continue;
        bool marshalable = e->ret_class == 'i' || e->ret_class == 'f'
                        || e->ret_class == 'v' || e->ret_class == 's'
                        || e->ret_class == 'V';
        for (uint32_t k = 0; marshalable && k < e->n_args; k++)
            marshalable = e->arg_classes[k] == 'i' || e->arg_classes[k] == 'f'
                       || e->arg_classes[k] == 's' || e->arg_classes[k] == 'c'
                       || e->arg_classes[k] == 'V';
        if (!marshalable) continue;
        FfiOwnedUd *o = (FfiOwnedUd *)calloc(1, sizeof(*o));
        if (!o) continue;
        o->ud.export_ = e;
        size_t qlen = strlen(e->module) + 1 + strlen(e->name) + 1;
        o->qkey = (char *)malloc(qlen);
        if (o->qkey) snprintf(o->qkey, qlen, "%s/%s", e->module, e->name);
        if (!o->qkey) { free(o); continue; }
        /* The embedder asked for a spice, not for any one name: a bare name
         * something already holds -- a stdlib function, a cell's own defn, an
         * earlier image's export -- keeps it, and this export answers to its
         * qualified name (and to the bare one once its module is imported:
         * see EX_FN_DEF in eval.c).  The finalizer rides whichever
         * registration comes first. */
        if (turi_env_get(env, e->name).tag == TURI_ERROR) {
            turi_env_register_native_ex(env, e->name, ffi_native_shim, o,
                                        ffi_owned_ud_free);
            turi_env_register_native(env, o->qkey, ffi_native_shim, o);
        } else {
            turi_env_register_native_ex(env, o->qkey, ffi_native_shim, o,
                                        ffi_owned_ud_free);
        }
        bound++;
    }
    return bound;
}

bool tur_ffi_native_wants_records(TuriNativeFn fn, const void *ud) {
    if (fn != ffi_native_shim || !ud) return false;
    const FfiBindingUd *bud = (const FfiBindingUd *)ud;
    return bud->export_ && !bud->rec_sig && ffi_export_has_records(bud->export_);
}

bool tur_ffi_native_note_records(TuriNativeFn fn, void *ud, char *sig,
                                 size_t *arg_at, const struct AdtDef **defs,
                                 uint32_t n_params) {
    if (fn != ffi_native_shim || !ud) return false;
    FfiBindingUd *bud = (FfiBindingUd *)ud;
    if (!bud->export_ || bud->rec_sig || n_params != bud->export_->n_args)
        return false;
    bud->rec_sig    = sig;
    bud->rec_arg_at = arg_at;
    bud->rec_defs   = defs;
    return true;
}

bool tur_ffi_native_wants_vals(TuriNativeFn fn, const void *ud) {
    if (fn != ffi_native_shim || !ud) return false;
    const FfiBindingUd *bud = (const FfiBindingUd *)ud;
    return bud->export_ && !bud->val_specs &&
           (ffi_export_has_vecs(bud->export_) || ffi_export_has_records(bud->export_));
}

bool tur_ffi_native_note_vals(TuriNativeFn fn, void *ud, TurFfiValSpec *specs,
                              uint32_t n_params) {
    if (fn != ffi_native_shim || !ud || !specs) return false;
    FfiBindingUd *bud = (FfiBindingUd *)ud;
    const TurSpiceExport *e = bud->export_;
    if (!e || bud->val_specs || n_params != e->n_args) return false;
    /* A vec slot has a vec spec, a record slot a record one (or none, for a
     * record with no vec field), and nothing else has any. */
    for (uint32_t j = 0; j <= n_params; j++) {
        char cls = j == 0 ? e->ret_class : e->arg_classes[j - 1];
        char kind = specs[j].kind;
        bool ok = cls == 'V' ? kind == 'V' && specs[j].elem
                : cls == 's' ? kind == 's' || kind == 0
                             : kind == 0;
        if (!ok) return false;
    }
    bud->val_specs = specs;
    bud->val_n = n_params + 1;
    return true;
}

bool tur_ffi_native_wants_callbacks(TuriNativeFn fn, const void *ud) {
    if (fn != ffi_native_shim || !ud) return false;
    const FfiBindingUd *bud = (const FfiBindingUd *)ud;
    return bud->export_ && !bud->cb_slots &&
           ffi_export_has_callbacks(bud->export_);
}

bool tur_ffi_native_note_callback(TuriNativeFn fn, void *ud, uint32_t k,
                                  TurFfiCbSpec *spec) {
    if (fn != ffi_native_shim || !ud || !spec) return false;
    FfiBindingUd *bud = (FfiBindingUd *)ud;
    const TurSpiceExport *e = bud->export_;
    if (!e || k >= e->n_args || !ffi_slot_takes_callbacks(e, k)) return false;
    if (!bud->cb_slots) {
        bud->cb_slots = (FfiCbSlot **)calloc(e->n_args, sizeof(FfiCbSlot *));
        if (!bud->cb_slots) return false;
        bud->cb_n = e->n_args;
    }
    if (bud->cb_slots[k]) return false;
    FfiCbSlot *cs = (FfiCbSlot *)calloc(1, sizeof *cs);
    if (!cs) return false;
    cs->spec = *spec;          /* ownership taken */
    memset(spec, 0, sizeof *spec);
    bud->cb_slots[k] = cs;
    return true;
}

const char *tur_ffi_native_spice_module(TuriNativeFn fn, const void *ud) {
    if (fn != ffi_native_shim || !ud) return NULL;
    const FfiBindingUd *bud = (const FfiBindingUd *)ud;
    return bud->export_ ? bud->export_->module : NULL;
}

/* ------------------------------------------------------------------ */
/* jit-ffi-c2mir-plan F5: callbacks (C calling back into Turmeric)     */
/* ------------------------------------------------------------------ */

TurFfiCbCtx *tur_ffi_cb_ctx_new(TuriEnv *env, TuriValue fn, char ret_class,
                                const char *arg_classes, uint32_t n) {
    TurFfiCbCtx *c = (TurFfiCbCtx *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->env        = env;
    c->fn         = fn;
    c->ret_class  = ret_class;
    c->n_args     = n;
    if (n) {
        c->arg_classes = (char *)malloc(n);
        if (!c->arg_classes) { free(c); return NULL; }
        memcpy(c->arg_classes, arg_classes, n);
    }
    return c;
}

void tur_ffi_cb_ctx_free(TurFfiCbCtx *ctx) {
    if (!ctx) return;
    free(ctx->arg_classes);
    free(ctx->sig);
    free(ctx->arg_at);
    free((void *)ctx->arg_defs);
    free(ctx);
}

int tur_ffi_cb_ctx_set_agg(TurFfiCbCtx *ctx, char *sig, size_t *arg_at,
                           const struct AdtDef **arg_defs,
                           const struct AdtDef *ret_def) {
    if (!ctx || !sig) return -1;
    const struct AdtDef **defs = NULL;
    if (ctx->n_args) {
        defs = (const struct AdtDef **)malloc(ctx->n_args * sizeof(*defs));
        if (!defs) return -1;
        memcpy(defs, arg_defs, ctx->n_args * sizeof(*defs));
    }
    ctx->sig      = sig;      /* ownership taken */
    ctx->arg_at   = arg_at;   /* ownership taken */
    ctx->arg_defs = defs;
    ctx->ret_def  = ret_def;
    return 0;
}

void tur_ffi_cb_dispatch(void *ctxp, const long long *iv, const double *fv,
                         const void *const *sv, long long *out_i,
                         double *out_f, void *out_s) {
    TurFfiCbCtx *c = (TurFfiCbCtx *)ctxp;
    if (out_i) *out_i = 0;
    if (out_f) *out_f = 0.0;
    if (!c) return;

    uint32_t n = c->n_args;
    TuriValue  inl[8];
    TuriValue *args = inl;
    TuriValue *heap = NULL;
    if (n > 8) {
        heap = (TuriValue *)calloc(n, sizeof(TuriValue));
        if (!heap) {
            fprintf(stderr,
                    "tur: callback dispatch: out of memory marshalling %u "
                    "argument(s)\n", (unsigned)n);
            return;
        }
        args = heap;
    }
    for (uint32_t i = 0; i < n; i++) {
        switch (c->arg_classes[i]) {
            case 'f': case 'F': args[i] = turi_float(fv[i]); break;
            case '{':
                /* F4 follow-on: an aggregate argument's bytes arrive through
                 * the sv channel; rebuild the record from the sig's layout. */
                args[i] = tur_eval_agg_from_bytes(c->env, c->arg_defs[i],
                                                  c->sig + c->arg_at[i],
                                                  sv[i]);
                if (turi_is_error(args[i])) {
                    fprintf(stderr,
                            "tur: error unpacking FFI callback arg %u: %s\n",
                            (unsigned)i, turi_error_message(args[i]));
                    free(heap);
                    return;
                }
                break;
            default:            args[i] = turi_int((int64_t)iv[i]); break;
        }
    }

    TuriValue r = turi_call(c->env, c->fn, args, n);
    free(heap);

    /* A C callback slot has no error channel, and unwinding a Turmeric error
     * through the foreign frames between here and the Turmeric caller is not
     * something we can do safely -- so report and return a zero result. */
    if (turi_is_error(r)) {
        fprintf(stderr, "tur: error inside an FFI callback: %s\n",
                turi_error_message(r));
        return;
    }
    switch (c->ret_class) {
        case 'v': break;
        case 'f': case 'F':
            if (out_f)
                *out_f = (r.tag == TURI_FLOAT) ? r.as_float
                       : (r.tag == TURI_INT)   ? (double)r.as_int : 0.0;
            break;
        case '{':
            /* F4 follow-on: pack the record result into the callback's own
             * return slot (out_s, zero-initialized by the generated body so
             * a mismatch yields zeros, matching the scalar error path). */
            if (out_s && c->ret_def &&
                !tur_eval_agg_to_bytes(c->ret_def, c->sig, r, out_s))
                fprintf(stderr, "tur: FFI callback result does not match "
                                "the declared record shape\n");
            break;
        default:
            if (out_i) {
                switch (r.tag) {
                    case TURI_INT:   *out_i = r.as_int; break;
                    case TURI_BOOL:  *out_i = r.as_bool ? 1 : 0; break;
                    case TURI_CSTR:  *out_i = (long long)(intptr_t)r.as_cstr; break;
                    default:         *out_i = 0; break;
                }
            }
            break;
    }
}
