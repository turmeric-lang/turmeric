/* interpreter_natives.c -- interpreter native overrides for stdlib inline-C ops.
 *
 * Relocated verbatim from src/main.c (the ~3900-line wk_register_* / native_*
 * block) so it lands in tur_core / libturi and is available to every
 * interpreter entry point -- not just the `tur` CLI.  The two entry points that
 * do not link main.c (the WASM REPL and the interactive `tur repl`) previously
 * could not evaluate any op whose body resolved to one of these natives.  See
 * interpreter_natives.h and docs/archive/history/web-repl-repl-inline-c-native-gap.md.
 *
 * The fixture-runner helpers (wk_apply_flags / wk_write_result / wk_drain_pipes
 * / wk_eval_fixture) that fork/pipe stay in the driver (src/driver/worker.c);
 * only the native
 * overrides moved here.
 */
#include "turi/interpreter_natives.h"
#include "platform_proc.h"  /* TUR_NO_SUBPROCESS */

#include "turi/eval.h"
#include "turi/fiber.h"   /* SRFI 18 twins: turi_sched_yield, turi_spawn_fiber */
#include "turi/r7rs_embed.h"   /* r7rs-lang-plan T4: eval twins */
#include "turi/collections_native.h"  /* native_mk_cmp_int / native_mk_box_cstr */
#include "turi/docstrings.h"  /* PS3: doc-lookup / doc-print, builtin docs */
#include "diag.h"    /* SYNTAX natives: diag file-registry save/restore for read-string */
#include "forms.h"   /* SYNTAX natives: Form constructors/accessors */
#include "reader.h"  /* SYNTAX natives: read_all_with_registry for read-string */
#include "scheme_lower.h"   /* r7rs-callcc-memory-never-freed: g_scheme_lower_opened_seam */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#if !defined(_WIN32)
#include <poll.h>     /* r7rs-io-ready?__ */
#endif
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>   /* fs/read-dir, fs/glob natives */
#ifdef _WIN32
#include <direct.h>   /* _mkdir, for the fs/mkdir natives */
#include <shlwapi.h>  /* PathMatchSpecA, fs/glob's wildcard on Windows */
#else
#include <fnmatch.h>  /* fs/glob */
#endif
#include "../runtime/tur_string.h"
#include "../runtime/trail.h"   /* SX1: the real trail, shimmed for --interpret */
#if defined(_WIN32)
/* Windows has no fork/exec.  The CRT's _spawnvp/_cwait are the direct
 * equivalents (spawn-and-return-a-handle, then reap it), so process/spawn and
 * process/wait are really implemented here rather than stubbed. */
#include <process.h>
#elif !defined(__EMSCRIPTEN__)
/* <sys/wait.h> transitively pulls <signal.h>, whose emscripten build defines
 * its own ucontext_t -- colliding with the WASM fiber-stub ucontext_t in
 * turi/env.h. Process spawn/wait is a no-op under emscripten (no fork/exec in
 * the browser), so the header is only needed off the WASM build. */
#include <sys/wait.h>
#endif


/* -------------------------------------------------------------------------
 * Native implementations of common inline-C stdlib patterns.
 * Registered under their Turmeric function names; EX_FN_DEF preservation
 * keeps them when fixtures define the same function with inline-C body.
 *
 * Option struct layout: { bool is_some (offset 0); int64_t value (offset 8) }
 * Matching C struct { bool; int64_t } with 7-byte padding.
 * We represent this as int64_t[2]: [0]=is_some flag, [1]=value.
 * ---------------------------------------------------------------------- */

/* Option functions */
/* SR2b: stdlib Option/Result are real sums, and the tree-walker represents an
 * ADT constructor value as a TuriStruct NAMED BY THE CONSTRUCTOR ("Some" with
 * one payload field, "None" with none; "Ok"/"Err" with one payload field) --
 * that is what the EX_MATCH ctor patterns compare against, so the natives
 * must build exactly this shape or every stdlib `(match o (Some v) ...)`
 * body dies with "no arm matched".  The field readers below keep the legacy
 * representations readable (the int64[2]/[3] carrier boxes hand-rolled
 * inline-C still produces, and the pre-sum record TuriStructs) so mixed
 * flows keep working. */
static bool ctor_struct_is(TuriValue v, const char *name) {
    if (v.tag != TURI_STRUCT) return false;
    const char *sn = turi_struct_name(v);
    return sn && strcmp(sn, name) == 0;
}
static TuriValue ctor_struct_payload(TuriValue v) {
    bool found = false;
    TuriValue f = turi_struct_field(v, 0, &found);
    return found ? f : turi_int(0);
}
static TuriValue native_some(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    TuriValue payload = (n > 0) ? a[0] : turi_int(0);
    TuriValue fields[1] = { payload };
    return turi_make_struct(env, "Some", fields, 1);
}
static TuriValue native_none(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)a; (void)n; (void)ud;
    return turi_make_struct(env, "None", NULL, 0);
}
/* W1b + SR2b: an Option reaches these shims as a ctor-named TuriStruct
 * ("Some"/"None", from native_some/none or an interpreted `(Some x)`), as a
 * native int64[2] box {is_some, value} (hand-rolled inline-C / tur_box_some),
 * or as a legacy make-struct TuriStruct with {is_some, value} field order.
 * option_field maps the ctor rep onto the legacy field indices (0 = is_some,
 * 1 = value) so every reader keeps a single call site.  none is the "None"
 * struct or the 0/NULL box (every field 0). */
static TuriValue option_field(TuriValue o, int idx) {
    if (ctor_struct_is(o, "Some"))
        return idx == 0 ? turi_bool(true) : ctor_struct_payload(o);
    if (ctor_struct_is(o, "None"))
        return idx == 0 ? turi_bool(false) : turi_int(0);
    bool found = false;
    TuriValue f = turi_struct_field(o, (uint32_t)idx, &found);
    if (found) return f;
    int64_t *p = (int64_t *)(intptr_t)o.as_int;
    return turi_int(p ? p[idx] : 0);
}
static int64_t option_field_int(TuriValue o, int idx) {
    TuriValue f = option_field(o, idx);
    return (f.tag == TURI_BOOL) ? (f.as_bool ? 1 : 0) : f.as_int;
}
static bool option_is_some(TuriValue o) {
    if (o.tag != TURI_STRUCT && o.as_int == 0) return false;  /* none */
    return option_field_int(o, 0) != 0;
}
/* option-eq? -- structural Option equality.  option.tur's body fat-dispatches
 * the value comparator through a C function pointer; this native re-implements
 * it over either Option representation (option_field) and invokes the comparator
 * (a turi closure) via turi_call. */
static TuriValue native_option_eq(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 3) return turi_bool(false);
    bool a_some = option_is_some(a[0]);
    bool b_some = option_is_some(a[1]);
    if (!a_some && !b_some) return turi_bool(true);
    if (a_some != b_some)   return turi_bool(false);
    TuriValue cargs[2];
    cargs[0] = option_field(a[0], 1);
    cargs[1] = option_field(a[1], 1);
    TuriValue rv = turi_call(env, a[2], cargs, 2);
    if (turi_is_error(rv) || env->throwing) return rv;  /* propagate callback error */
    return turi_bool(rv.tag == TURI_BOOL ? rv.as_bool : rv.as_int != 0);
}
static TuriValue native_some_pred(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_bool(false);
    return turi_bool(option_is_some(a[0]));
}
static TuriValue native_option_unwrap(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    if (!option_is_some(a[0])) { fprintf(stderr, "unwrap called on none\n"); return turi_int(0); }
    /* SR2b: hand back the FULL payload value (tag preserved) -- flattening to
     * int lost float/cstr/struct payloads. */
    return option_field(a[0], 1);
}
static TuriValue native_option_value(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    return native_option_unwrap(env, a, n, ud);
}
static TuriValue native_option_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    /* A ctor-named TuriStruct is env-pool-owned -- only the legacy raw box is
     * individually freed, and never one in the env pool. */
    if (n > 0 && a[0].tag != TURI_STRUCT) {
        void *p = (void *)(intptr_t)a[0].as_int;
        if (p && !arena_owns(&env->value_scratch, p) &&
            !arena_owns(&env->value_perm, p))
            free(p);
    }
    return turi_nil();
}
static TuriValue native_option_must(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1 || !option_is_some(a[0])) {
        /* Catchable panic (recoverable by catch-unwind) instead of _exit(1). */
        turi_runtime_panic(env, "option-must: called on none");
        return turi_nil(); /* unreachable */
    }
    return option_field(a[0], 1);
}
static TuriValue native_option_expect(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *msg = (n > 1 && a[1].tag == TURI_CSTR && a[1].as_cstr) ? a[1].as_cstr : "option-expect: called on none";
    if (n < 1 || !option_is_some(a[0])) {
        turi_runtime_panic(env, msg);
        return turi_nil(); /* unreachable */
    }
    return option_field(a[0], 1);
}
static TuriValue native_option_unwrap_or(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    if (!option_is_some(a[0])) return a[1];
    return option_field(a[0], 1);
}
/* turi-option-map-native-reintroduces-c-recursion: there is no native
 * `option-map` (nor `result-map`, below).  option.tur's body is a plain
 * `match` now, which the stackless driver runs without nesting; a native
 * called the callback through turi_call, one C frame per level, and since
 * the natives are registered AFTER the preload it replaced that body -- so
 * recursion 100,000 deep through the callback overflowed the C stack under
 * `--interpret`.  A native that calls back belongs here only while the
 * stdlib body cannot run interpreted. */

/* Result functions: { bool is_ok (offset 0); int64_t ok_val (offset 8); int64_t err_val (offset 16) }
 * Stored as int64_t[3]: [0]=is_ok, [1]=ok_val, [2]=err_val
 *
 * R5 (turi-interpret-flip-residual-plan): the int64 box flattens the payload to
 * a bare int64, which loses the tag of a *heap* payload (a make-struct User, a
 * cstr, a closure) -- ok-val then hands back a TURI_INT and a downstream field
 * access / println reads garbage (the value-struct-payload silent miscompile).
 * So when the payload is a heap value, build a make-struct Result instead, whose
 * fields hold the full TuriValue (tag preserved); int/bool payloads keep the box
 * (no change to the carrier-ABI fixtures that depend on it). result_field reads
 * both reps, so ok?/err?/ok-val/err-val/result-eq stay uniform. */
static TuriValue native_ok(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    TuriValue payload = (n > 0) ? a[0] : turi_int(0);
    TuriValue fields[1] = { payload };
    return turi_make_struct(env, "Ok", fields, 1);
}
static TuriValue native_err(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    TuriValue payload = (n > 0) ? a[0] : turi_int(0);
    TuriValue fields[1] = { payload };
    return turi_make_struct(env, "Err", fields, 1);
}
/* W1b: a Result reaches these shims either as a native int64[3] box
 * {is_ok, ok_val, err_val} (from native_ok/err) or as a make-struct TuriStruct
 * with the same field order (from `(make-struct Result ...)`).  These helpers
 * read field `idx` from whichever representation so the two coexist -- one of
 * the three pieces (with native_result_eq and the EX_GET_FIELD carrier path)
 * that let result.tur join the prelude. */
static TuriValue result_field(TuriValue r, int idx) {
    /* SR2b: ctor-named rep first (see the Option twin above): "Ok"/"Err"
     * structs carry one payload field; map onto the legacy indices
     * (0 = is_ok, 1 = ok_val, 2 = err_val). */
    if (ctor_struct_is(r, "Ok"))
        return idx == 0 ? turi_bool(true)
             : idx == 1 ? ctor_struct_payload(r) : turi_int(0);
    if (ctor_struct_is(r, "Err"))
        return idx == 0 ? turi_bool(false)
             : idx == 2 ? ctor_struct_payload(r) : turi_int(0);
    bool found = false;
    TuriValue f = turi_struct_field(r, (uint32_t)idx, &found);
    if (found) return f;
    int64_t *p = (int64_t *)(intptr_t)r.as_int;
    return turi_int(p ? p[idx] : 0);
}
static int64_t result_field_int(TuriValue r, int idx) {
    TuriValue f = result_field(r, idx);
    return (f.tag == TURI_BOOL) ? (f.as_bool ? 1 : 0) : f.as_int;
}
/* True if the Result carries the ok tag (dual-rep: TuriStruct or native box). */
static bool result_is_ok(TuriValue r) { return result_field_int(r, 0) != 0; }
/* Construct a Result from an is_ok flag + payload, dual-rep-correct: a heap
 * payload becomes a make-struct Result, a scalar a native int64[3] box -- exactly
 * native_ok/native_err's logic, so the reading shims (result_field) round-trip it
 * and a struct ok/err value keeps its tag instead of being flattened to int. */
static TuriValue result_box_make(TuriEnv *env, bool is_ok, TuriValue payload) {
    TuriValue arg[1] = { payload };
    return is_ok ? native_ok(env, arg, 1, NULL) : native_err(env, arg, 1, NULL);
}
static TuriValue native_ok_pred(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_bool(false);
    if (a[0].tag != TURI_STRUCT && a[0].as_int == 0) return turi_bool(false);
    return turi_bool(result_field_int(a[0], 0) != 0);
}
static TuriValue native_err_pred(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_bool(true);
    if (a[0].tag != TURI_STRUCT && a[0].as_int == 0) return turi_bool(true);
    return turi_bool(result_field_int(a[0], 0) == 0);
}
static TuriValue native_ok_val(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    return result_field(a[0], 1);
}
static TuriValue native_err_val(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    return result_field(a[0], 2);
}
/* result-panic (stdlib/panic.tur, inline-C there): the Panic handle in a caught
 * (err ...) result's err slot, or 0 for an ok one.  The slot already holds the
 * payload pointer the interpreter boxed (eval.c, turi_err_result_box). */
static TuriValue native_result_panic(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || result_field_int(a[0], 0) != 0) return turi_int(0);
    return result_field(a[0], 2);
}
static TuriValue native_result_unwrap_or(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    if (result_is_ok(a[0])) return result_field(a[0], 1);
    return a[1];
}
/* ok-val-ptr: get ok_val as a pointer (void*) */
static TuriValue native_ok_val_ptr(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_nil();
    return result_field(a[0], 1);
}
/* err-val-ptr: get err_val as a pointer (void*) */
static TuriValue native_err_val_ptr(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_nil();
    return result_field(a[0], 2);
}
/* result-map: no native -- result.tur's body is a plain `match`; see the
 * option-map note above. */
/* W1b: result-eq? -- (result-eq? r1 r2 ok-cmp err-cmp).  result.tur's version is
 * inline-C that fat-dispatches the two comparison closures, which the simple
 * inline-C evaluator cannot run; this native invokes them via turi_call so
 * typed/result-basic and friends work under --interpret.  Reads both Results
 * dual-rep (make-struct TuriStruct or native box) via result_field. */
static TuriValue native_result_eq(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 4) return turi_bool(false);
    int64_t a_ok = result_field_int(a[0], 0);
    int64_t b_ok = result_field_int(a[1], 0);
    if ((a_ok != 0) != (b_ok != 0)) return turi_bool(false);
    int idx = a_ok ? 1 : 2;                /* compare ok-vals or err-vals */
    TuriValue cmp = a_ok ? a[2] : a[3];    /* ok-cmp or err-cmp */
    TuriValue cargs[2] = { result_field(a[0], idx), result_field(a[1], idx) };
    TuriValue res = turi_call(env, cmp, cargs, 2);
    if (turi_is_error(res) || env->throwing) return res;  /* propagate callback error */
    return turi_bool(res.tag == TURI_BOOL ? res.as_bool : res.as_int != 0);
}
/* result-map-err: apply fn to err value, return new result */
static TuriValue native_result_map_err(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_nil();
    if (result_is_ok(a[0])) return a[0]; /* return ok unchanged */
    TuriValue arg = result_field(a[0], 2);
    TuriValue res = turi_call(env, a[1], &arg, 1);
    if (turi_is_error(res) || env->throwing) return res;  /* propagate callback error */
    return result_box_make(env, false, res);
}
/* result-flat-map: apply fn to ok value (fn returns a result), flatMap */
static TuriValue native_result_flat_map(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_nil();
    if (!result_is_ok(a[0])) return a[0]; /* return err unchanged */
    TuriValue arg = result_field(a[0], 1);
    return turi_call(env, a[1], &arg, 1);
}
/* result-or: return self if ok, else return alt */
static TuriValue native_result_or(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_nil();
    if (result_is_ok(a[0])) return a[0];
    return a[1];
}
/* result-or-else: return self if ok, else call f(err_val) */
static TuriValue native_result_or_else(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_nil();
    if (result_is_ok(a[0])) return a[0];
    TuriValue arg = result_field(a[0], 2);
    return turi_call(env, a[1], &arg, 1);
}
/* Display helpers */
static TuriValue native_result_display(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_cstr("err");
    return turi_cstr(result_is_ok(a[0]) ? "ok" : "err");
}
static TuriValue native_result_debug(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_cstr("Result::Err");
    return turi_cstr(result_is_ok(a[0]) ? "Result::Ok" : "Result::Err");
}
static TuriValue native_result_error_message(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_cstr("result is err");
    return turi_cstr(result_is_ok(a[0]) ? "result is ok" : "result is err");
}
/* result-collect: vec<result<T,E>> → result<vec<T>,E>
 * If all elements are ok, returns ok(new_vec_of_ok_vals).
 * If any element is err, returns the first err. */
static TuriValue native_result_collect(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_nil();
    int64_t *v = (int64_t *)(intptr_t)a[0].as_int;
    if (!v) return turi_nil();
    int64_t len = v[1];
    int64_t *data = (int64_t *)(intptr_t)v[0];
    /* Check for first err.  S-5: the elements are stored words the guard
     * never saw; each is followed as a Result box, so in a provenance-tracked
     * env each must be one (the second loop runs only after this one). */
    for (int64_t i = 0; i < len; i++) {
        int64_t *rp = (int64_t *)(intptr_t)data[i];
        if (rp && !turi_prov_check(env, TURI_HK_RESULTBOX, rp))
            return turi_error("eval: 'result-collect' element is not a live "
                              "handle of the expected kind -- a sandboxed handle "
                              "cannot be forged from an integer (S-5)");
        if (!rp || rp[0] == 0) {
            int64_t ev = rp ? rp[2] : 0;
            int64_t *out = (int64_t *)malloc(3 * sizeof(int64_t));
            if (!out) return turi_nil();
            out[0] = 0; out[1] = 0; out[2] = ev;
            TuriValue rv = {0}; rv.tag = TURI_INT; rv.as_int = (int64_t)(intptr_t)out; return rv;
        }
    }
    /* All ok: create new vec of ok_vals -- four words, the Vec box layout
     * (vec-free reads v[3], the tracking slot; 0 = untracked). */
    int64_t *ov = (int64_t *)calloc(4, sizeof(int64_t));
    if (!ov) return turi_nil();
    int64_t *od = len > 0 ? (int64_t *)malloc((size_t)len * sizeof(int64_t)) : NULL;
    ov[0] = (int64_t)(intptr_t)od; ov[1] = len; ov[2] = len;
    for (int64_t i = 0; i < len; i++) {
        int64_t *rp = (int64_t *)(intptr_t)data[i];
        od[i] = rp[1]; /* ok_val */
    }
    turi_prov_register(env, TURI_HK_VEC, ov);
    int64_t *out = (int64_t *)malloc(3 * sizeof(int64_t));
    if (!out) { free(od); free(ov); return turi_nil(); }
    out[0] = 1; out[1] = (int64_t)(intptr_t)ov; out[2] = 0;
    TuriValue rv = {0}; rv.tag = TURI_INT; rv.as_int = (int64_t)(intptr_t)out; return rv;
}
/* Pair layout: { void *ok_vec; void *err_vec; } = int64_t[2] */
static TuriValue native_result_partition(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_nil();
    int64_t *v = (int64_t *)(intptr_t)a[0].as_int;
    if (!v) return turi_nil();
    int64_t len = v[1];
    int64_t *data = (int64_t *)(intptr_t)v[0];
    /* S-5: as in result-collect, each element is followed as a Result box. */
    for (int64_t i = 0; i < len; i++) {
        int64_t *rp = (int64_t *)(intptr_t)data[i];
        if (rp && !turi_prov_check(env, TURI_HK_RESULTBOX, rp))
            return turi_error("eval: 'result-partition' element is not a live "
                              "handle of the expected kind -- a sandboxed handle "
                              "cannot be forged from an integer (S-5)");
    }
    /* Allocate ok and err vecs -- four words, the Vec box layout (vec-free
     * reads v[3], the tracking slot; 0 = untracked). */
    int64_t *ov = (int64_t *)calloc(4, sizeof(int64_t));
    int64_t *ev = (int64_t *)calloc(4, sizeof(int64_t));
    if (!ov || !ev) { free(ov); free(ev); return turi_nil(); }
    turi_prov_register(env, TURI_HK_VEC, ov);
    turi_prov_register(env, TURI_HK_VEC, ev);
    for (int64_t i = 0; i < len; i++) {
        int64_t *rp = (int64_t *)(intptr_t)data[i];
        int64_t *dst = (rp && rp[0] != 0) ? ov : ev;
        int64_t val = (rp && rp[0] != 0) ? rp[1] : (rp ? rp[2] : 0);
        /* Push to dst vec */
        int64_t dlen = dst[1], dcap = dst[2];
        int64_t *ddata = (int64_t *)(intptr_t)dst[0];
        if (dlen >= dcap) {
            int64_t nc = dcap > 0 ? dcap * 2 : 4;
            int64_t *nd = (int64_t *)malloc((size_t)nc * sizeof(int64_t));
            if (!nd) continue;
            for (int64_t j = 0; j < dlen; j++) nd[j] = ddata[j];
            free(ddata); dst[0] = (int64_t)(intptr_t)nd; dst[2] = nc; ddata = nd;
        }
        ddata[dlen] = val; dst[1] = dlen + 1;
    }
    int64_t *pair = (int64_t *)malloc(2 * sizeof(int64_t));
    if (!pair) { return turi_nil(); }
    pair[0] = (int64_t)(intptr_t)ov; pair[1] = (int64_t)(intptr_t)ev;
    TuriValue rv = {0}; rv.tag = TURI_INT; rv.as_int = (int64_t)(intptr_t)pair; return rv;
}
static TuriValue native_result_partition_ok(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_nil();
    int64_t *pair = (int64_t *)(intptr_t)a[0].as_int;
    TuriValue v = {0}; v.tag = TURI_INT; v.as_int = pair ? pair[0] : 0; return v;
}
static TuriValue native_result_partition_err(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_nil();
    int64_t *pair = (int64_t *)(intptr_t)a[0].as_int;
    TuriValue v = {0}; v.tag = TURI_INT; v.as_int = pair ? pair[1] : 0; return v;
}
static TuriValue native_result_unwrap(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    if (!result_is_ok(a[0])) { fprintf(stderr, "unwrap called on err\n"); return turi_int(0); }
    return result_field(a[0], 1);
}
static TuriValue native_result_unwrap_err(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    return result_field(a[0], 2);
}
static TuriValue native_result_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n > 0 && a[0].tag != TURI_STRUCT) {
        /* catch-unwind's Result boxes are env-pool memory, not malloc'd: a
         * free() of one was an invalid free whatever the env. */
        void *p = (void *)(intptr_t)a[0].as_int;
        if (p && !arena_owns(&env->value_scratch, p) &&
            !arena_owns(&env->value_perm, p))
            free(p);
    }
    return turi_nil();
}
static TuriValue native_result_must(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1 || !result_is_ok(a[0])) {
        /* Catchable panic (recoverable by catch-unwind) instead of _exit(1). */
        turi_runtime_panic(env, "result-must: called on err");
        return turi_nil(); /* unreachable */
    }
    return result_field(a[0], 1);
}
static TuriValue native_result_must_msg(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *msg = (n > 1 && a[1].tag == TURI_CSTR && a[1].as_cstr) ? a[1].as_cstr : "result-must-msg: called on err";
    if (n < 1 || !result_is_ok(a[0])) {
        turi_runtime_panic(env, msg);
        return turi_nil(); /* unreachable */
    }
    return result_field(a[0], 1);
}

/* int->str / show-int-as-cstr: format int64 as decimal string */
static TuriValue native_int_to_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t v = (n > 0) ? a[0].as_int : 0;
    char *buf = (char *)malloc(32);
    if (!buf) return turi_nil();
    snprintf(buf, 32, "%lld", (long long)v);
    return turi_cstr(buf);
}

/* str-concat: mirror stdlib/str.tur:99 -- allocate la+lb+1, copy both halves,
 * NUL-terminate.  Layout-exact with the compiled cstr ABI (a NUL-terminated
 * char* boxed as a cstr value), so a value crossing between interpreted and
 * native code reads identically.  Allocated from the env value pool, not
 * malloc: nothing ever frees the result individually (by design), and a
 * malloc here is a REAL leak when the native runs at macro-expansion time
 * inside the leak-checked `tur build`/`emit-c` path (defmacro* bodies). */
static TuriValue native_str_concat(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *sa = (n > 0 && a[0].tag == TURI_CSTR && a[0].as_cstr) ? a[0].as_cstr : "";
    const char *sb = (n > 1 && a[1].tag == TURI_CSTR && a[1].as_cstr) ? a[1].as_cstr : "";
    size_t la = strlen(sa), lb = strlen(sb);
    char *out = (char *)turi_val_alloc(env, la + lb + 1);
    if (!out) return turi_nil();
    memcpy(out, sa, la);
    memcpy(out + la, sb, lb);
    out[la + lb] = '\0';
    return turi_cstr(out);
}

/* cstr-len: mirror stdlib/cstr.tur:26 -- byte length of a NUL-terminated cstr. */
static TuriValue native_cstr_len(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s = (n > 0 && a[0].tag == TURI_CSTR && a[0].as_cstr) ? a[0].as_cstr : "";
    return turi_int((int64_t)strlen(s));
}

/* cstr-nth: mirror stdlib/cstr.tur:41 -- unsigned byte at index i.  Caller
 * ensures 0 <= i < (cstr-len s), matching the compiled contract. */
static TuriValue native_cstr_nth(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s = (n > 0 && a[0].tag == TURI_CSTR && a[0].as_cstr) ? a[0].as_cstr : "";
    int64_t i = (n > 1) ? a[1].as_int : 0;
    /* S-5: the index was unchecked, and a non-string first argument falls
     * back to "" -- so `(cstr-nth 0 N)` read any address.  The terminator
     * (i == len) stays readable, as the compiled contract allows. */
    if (i < 0 || strnlen(s, (size_t)i) < (size_t)i)
        return turi_errorf("cstr-nth: index %lld out of range", (long long)i);
    return turi_int((int64_t)(unsigned char)s[i]);
}

/* cstr-eq?: mirror stdlib/cstr.tur -- byte equality up to the terminator;
 * two NULLs are equal, a NULL never equals a string (not even "").  The
 * inline-C original otherwise reaches the interpreter only through the REPL
 * JIT, which a build without the JIT (the WASM REPL) does not have.  Only a
 * TURI_CSTR is read as a string: a bare integer is never dereferenced. */
static TuriValue native_cstr_eq(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *x = (n > 0 && a[0].tag == TURI_CSTR) ? a[0].as_cstr : NULL;
    const char *y = (n > 1 && a[1].tag == TURI_CSTR) ? a[1].as_cstr : NULL;
    if (x == NULL || y == NULL) return turi_bool(x == y);
    return turi_bool(strcmp(x, y) == 0);
}

/* quote-list-data-plan: shims over the inline-C helpers of stdlib/datum.tur,
 * which is autoloaded under --enable=quote-data.  Each mirrors its body there
 * byte for byte (same cstr ABI); results come from the env value pool, as
 * str-concat's do. */
static const char *datum_arg_cstr(TuriValue *a, uint32_t n, uint32_t i) {
    return (n > i && a[i].tag == TURI_CSTR && a[i].as_cstr) ? a[i].as_cstr : "";
}

static TuriValue native_datum_cat(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    return native_str_concat(env, a, n, ud);
}

static TuriValue native_datum_int_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    char *buf = (char *)turi_val_alloc(env, 32);
    if (!buf) return turi_nil();
    snprintf(buf, 32, "%lld", (long long)((n > 0) ? a[0].as_int : 0));
    return turi_cstr(buf);
}

static TuriValue native_datum_float_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    double v = (n > 0) ? a[0].as_float : 0.0;
    char *buf = (char *)turi_val_alloc(env, 48);
    if (!buf) return turi_nil();
    snprintf(buf, 40, "%.17g", v);
    for (int p = 1; p <= 17; p++) {
        char tmp[40];
        snprintf(tmp, sizeof tmp, "%.*g", p, v);
        if (strtod(tmp, NULL) == v) { memcpy(buf, tmp, strlen(tmp) + 1); break; }
    }
    if (!strpbrk(buf, ".eEn")) strcat(buf, ".0");
    return turi_cstr(buf);
}

static TuriValue native_datum_quote_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *s = datum_arg_cstr(a, n, 0);
    size_t len = strlen(s);
    char *out = (char *)turi_val_alloc(env, 2 * len + 3);
    if (!out) return turi_nil();
    size_t j = 0;
    out[j++] = '"';
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '"' || c == '\\') { out[j++] = '\\'; out[j++] = c; }
        else if (c == '\n') { out[j++] = '\\'; out[j++] = 'n'; }
        else if (c == '\t') { out[j++] = '\\'; out[j++] = 't'; }
        else out[j++] = c;
    }
    out[j++] = '"';
    out[j] = '\0';
    return turi_cstr(out);
}

static TuriValue native_datum_str_eq(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_bool(strcmp(datum_arg_cstr(a, n, 0), datum_arg_cstr(a, n, 1)) == 0);
}

/* str->int: parse decimal string to int64 */
static TuriValue native_str_to_int(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || a[0].tag != TURI_CSTR || !a[0].as_cstr) return turi_int(0);
    return turi_int((int64_t)atoll(a[0].as_cstr));
}

/* strcmp: compare two cstr values */
static TuriValue native_strcmp_fn(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s1 = (n > 0 && a[0].tag == TURI_CSTR) ? a[0].as_cstr : "";
    const char *s2 = (n > 1 && a[1].tag == TURI_CSTR) ? a[1].as_cstr : "";
    return turi_int((int64_t)strcmp(s1, s2));
}

/* int-val: dereference an int64_t* pointer and return the stored int.
 * Some fixture tests call this after free (same pattern as compiled C).
 * Suppress ASAN to match compiled-mode behavior. */
#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
__attribute__((no_sanitize("address")))
#  endif
#elif defined(__SANITIZE_ADDRESS__)
__attribute__((no_sanitize("address")))
#endif
static TuriValue native_int_val(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    int64_t *p = (int64_t *)(intptr_t)a[0].as_int;
    if (!p) return turi_int(0);
    return turi_int(*p);
}
/* cstr-sub: substring [start,end) of a cstr as a fresh NUL-terminated buffer.
 * Mirrors stdlib/cstr.tur's cstr-sub. Clamps start/end into [0,len] and
 * start<=end so a caller cannot walk off the buffer. Returns TURI_CSTR. */
static TuriValue native_cstr_sub(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s = (n > 0 && a[0].tag == TURI_CSTR && a[0].as_cstr)
                      ? a[0].as_cstr : (const char *)(intptr_t)(n > 0 ? a[0].as_int : 0);
    if (!s) s = "";
    int64_t slen = (int64_t)strlen(s);
    int64_t start = (n > 1) ? a[1].as_int : 0;
    int64_t end = (n > 2) ? a[2].as_int : 0;
    if (start < 0) start = 0;
    if (end > slen) end = slen;
    if (end < start) end = start;
    size_t outlen = (size_t)(end - start);
    /* S-5: a provenance-tracked env never frees a string (cstr-free below),
     * so its substrings come from the env pool rather than leaking. */
    char *out = env->provenance_on ? (char *)turi_val_alloc(env, outlen + 1)
                                   : (char *)malloc(outlen + 1);
    if (!out) return turi_nil();
    memcpy(out, s + start, outlen);
    out[outlen] = '\0';
    TuriValue v = {0}; v.tag = TURI_CSTR; v.as_cstr = out; return v;
}
/* alloc-str: strdup a cstr, return heap-allocated copy as int64_t ptr */
static TuriValue native_alloc_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s = (n > 0 && a[0].tag == TURI_CSTR) ? a[0].as_cstr : "";
    char *p = strdup(s ? s : "");
    if (!p) return turi_nil();
    /* S-5: the row mints it OWNED_CSTR (cstr-free may free it); it is also a
     * string, so `(:: w cstr)` of the bare word re-tags. */
    turi_prov_register(env, TURI_HK_CSTR, p);
    TuriValue v = {0}; v.tag = TURI_INT; v.as_int = (int64_t)(intptr_t)p; return v;
}
/* cstr-free: free a cstr or int pointer.
 *
 * S-5: in a provenance-tracked env only a string some native minted as
 * malloc'd and owned (OWNED_CSTR: alloc-str) is freed, and forgotten so a
 * second free is a no-op.  Anything else -- an interned literal, a forged
 * integer, a string the env still holds tagged elsewhere -- is left alone: a
 * tagged alias cannot be tracked, so freeing it would hand the sandbox a
 * use-after-free.  The cost is a leak bounded by fuel. */
static TuriValue native_cstr_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1) return turi_nil();
    void *p = (a[0].tag == TURI_CSTR) ? (void *)a[0].as_cstr
            : (a[0].tag == TURI_INT)  ? (void *)(intptr_t)a[0].as_int : NULL;
    if (!p) return turi_nil();
    if (env->provenance_on) {
        if (!turi_prov_check(env, TURI_HK_OWNED_CSTR, p)) return turi_nil();
        turi_prov_forget(env, p);
    }
    free(p);
    return turi_nil();
}
/* alloc-int: malloc an int64_t cell, store x, return pointer as int */
static TuriValue native_alloc_int(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t *p = (int64_t *)malloc(sizeof(int64_t));
    if (!p) return turi_nil();
    *p = (n > 0) ? a[0].as_int : 0;
    TuriValue v = {0}; v.tag = TURI_INT; v.as_int = (int64_t)(intptr_t)p; return v;
}
/* ptr=: pointer equality (both stored as int64_t) */
static TuriValue native_ptr_eq(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_bool(false);
    return turi_bool(a[0].as_int == a[1].as_int);
}

/* c-abs: absolute value (fixture helper) */
static TuriValue native_c_abs(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t x = (n > 0) ? a[0].as_int : 0;
    return turi_int(x < 0 ? -x : x);
}
/* popcount: bit population count via __builtin_popcount */
static TuriValue native_popcount(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t x = (n > 0) ? a[0].as_int : 0;
    return turi_int((int64_t)__builtin_popcountll((unsigned long long)x));
}
/* flat array: calloc n int64_t cells */
static TuriValue native_flat_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t sz = (n > 0) ? a[0].as_int : 0;
    if (sz <= 0) return turi_int(0);
    int64_t *arr = (int64_t *)calloc((size_t)sz, sizeof(int64_t));
    TuriValue v = {0}; v.tag = TURI_INT; v.as_int = (int64_t)(intptr_t)arr; return v;
}
/* flat-get: arr[y*width + x] */
static TuriValue native_flat_get(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 4) return turi_int(0);
    int64_t *arr = (int64_t *)(intptr_t)a[0].as_int;
    int64_t x = a[1].as_int, y = a[2].as_int, w = a[3].as_int;
    if (!arr) return turi_int(0);
    return turi_int(arr[y * w + x]);
}
/* flat-set: arr[y*width + x] = val, returns 0 */
static TuriValue native_flat_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 5) return turi_int(0);
    int64_t *arr = (int64_t *)(intptr_t)a[0].as_int;
    int64_t x = a[1].as_int, y = a[2].as_int, w = a[3].as_int, val = a[4].as_int;
    if (arr) arr[y * w + x] = val;
    return turi_int(0);
}

/* SEQ (stdlib/seq): the lazy-Seq inline-C bridges assume the COMPILED ABI --
 * fat-closure calls via a C function pointer and a {__state,__next_fn} generator
 * struct -- so the tree-walker cannot run them.  Under --interpret a Seq factory
 * is a TURI_CLOSURE and a generator is a TURI_GEN; re-implement the bridges over
 * turi_call + turi_gen_advance_val.  A yielded value is boxed as a malloc'd
 * int64 (NULL = exhausted), matching seq-val-some?/seq-val-unwrap. */
static TuriValue seq_as_closure(TuriEnv *env, TuriValue v) {
    /* A factory/callback passed through an `int` param keeps its TURI_CLOSURE
     * tag; if it arrived as a raw carrier, rebuild the closure value -- a
     * checked rebuild, since in a sandbox the carrier may be a forged integer. */
    if (v.tag == TURI_CLOSURE) return v;
    return turi_closure_from_carrier(env, v.as_int);
}
/* k-apply-raw (stdlib/kleisli.tur): invoke the fat-closure carrier `k` on `x`,
 * returning the int-level Option it produces.  kleisli.tur's body is
 * `TUR_APPLY1(k, x)` (a compiled fat-dispatch through a C function pointer)
 * which the tree-walker cannot run; this native recovers the closure from the
 * int carrier and invokes it via turi_call.  Mirrors sch_apply1 / native_seq_*. */
static TuriValue native_k_apply_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_int(0);
    TuriValue av = turi_int(a[1].as_int);
    TuriValue r = turi_call(env, seq_as_closure(env, a[0]), &av, 1);
    if (turi_is_error(r) || env->throwing) return r;  /* propagate callback error */
    /* The arrow body returns an int-level Option.  Under --interpret the
     * Option carrier is dual-rep: `some` may yield either a native int64[2]
     * box (TURI_INT) or a make-struct TuriStruct (TURI_STRUCT).  Preserve r's
     * tag rather than flattening to turi_int(r.as_int) -- collapsing a
     * TURI_STRUCT to a bare int pointer drops the struct tag, and downstream
     * some?/unwrap-or would then misread the TuriStruct as a raw int64[2]
     * box.  Returning r keeps both representations intact for the dual-rep
     * option shims (option_field / option_is_some). */
    return r;
}
static TuriValue native_seq_iter(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1) return turi_nil();
    int64_t *s = (int64_t *)(intptr_t)a[0].as_int;
    if (!s) return turi_nil();
    return turi_call(e, seq_as_closure(e, turi_int(s[0])), NULL, 0); /* mk() -> gen */
}
static TuriValue native_seq_gen_done(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1) return turi_bool(true);
    return turi_bool(turi_gen_done_val(a[0]));
}
static TuriValue native_seq_gen_next(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1) return turi_int(0);
    int done = 0;
    /* turi_gen_advance_val already returns a pointer to the generator's value
     * box (the compiled ptr<void> yield protocol), valid until the next advance
     * -- exactly what seq-val-some?/seq-val-unwrap expect.  Pass it through; do
     * not re-box (that would hand back a pointer-to-pointer). */
    TuriValue v = turi_gen_advance_val(e, a[0], &done);
    if (done) return turi_int(0);                       /* NULL = exhausted */
    return v;
}
static TuriValue native_seq_val_some(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    return turi_bool(n >= 1 && a[0].as_int != 0);
}
static TuriValue native_seq_val_unwrap(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(*(int64_t *)(intptr_t)a[0].as_int);
}
/* gen<->int identity casts used by the transform layer (the gen is already an
 * int64 carrier under --interpret). */
static TuriValue native_seq_gen_to_int(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    return turi_int(n >= 1 ? a[0].as_int : 0);
}
/* Fat-closure call bridges: the callback is a TURI_CLOSURE under --interpret. */
static TuriValue native_seq_call_fn0(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1) return turi_int(0);
    return turi_call(e, seq_as_closure(e, a[0]), NULL, 0);
}
static TuriValue native_seq_call_fn1(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_int(0);
    return turi_call(e, seq_as_closure(e, a[0]), &a[1], 1);
}
static TuriValue native_seq_call_fn2(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 3) return turi_int(0);
    TuriValue args[2] = { a[1], a[2] };
    return turi_call(e, seq_as_closure(e, a[0]), args, 2);
}
static TuriValue native_seq_call_bool_fn1(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_bool(false);
    TuriValue r = turi_call(e, seq_as_closure(e, a[0]), &a[1], 1);
    if (turi_is_error(r) || e->throwing) return r;  /* propagate callback error */
    return turi_bool(r.tag == TURI_BOOL ? r.as_bool : r.as_int != 0);
}
static TuriValue native_seq_call_void_fn1(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_nil();
    TuriValue r = turi_call(e, seq_as_closure(e, a[0]), &a[1], 1);
    if (turi_is_error(r) || e->throwing) return r;  /* propagate callback error */
    return turi_nil();
}
/* gen-arr (stdlib/gen.tur): growable int64 array {len, cap, data} used by
 * gen-collect / seq-collect.  Re-implemented natively (the inline-C grows via
 * malloc/free, which the simple executor cannot run faithfully). */
static TuriValue native_gen_arr_new(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud;
    int64_t *h = (int64_t *)malloc(3 * sizeof(int64_t));
    h[0] = 0; h[1] = 0; h[2] = 0;
    return turi_int((int64_t)(intptr_t)h);
}
static TuriValue native_gen_arr_push(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_nil();
    int64_t *h = (int64_t *)(intptr_t)a[0].as_int;
    if (h[0] >= h[1]) {
        int64_t nc = h[1] ? h[1] * 2 : 4;
        int64_t *nd = (int64_t *)malloc((size_t)nc * sizeof(int64_t));
        if (h[1]) {
            int64_t *od = (int64_t *)(intptr_t)h[2];
            for (int64_t k = 0; k < h[0]; k++) nd[k] = od[k];
            free(od);
        }
        h[1] = nc; h[2] = (int64_t)(intptr_t)nd;
    }
    ((int64_t *)(intptr_t)h[2])[h[0]++] = a[1].as_int;
    return turi_nil();
}
static TuriValue native_gen_arr_len(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(((int64_t *)(intptr_t)a[0].as_int)[0]);
}
static TuriValue native_gen_arr_get(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_int(0);
    int64_t *h = (int64_t *)(intptr_t)a[0].as_int;
    int64_t i = a[1].as_int;
    if (!h || i < 0 || i >= h[0])   /* the index was unchecked */
        return turi_errorf("gen-arr-get: index %lld out of range", (long long)i);
    return turi_int(((int64_t *)(intptr_t)h[2])[i]);
}
/* seq option box {bool is_some; int64 value} (offset 0 / offset 8 = slot[1]). */
static TuriValue native_seq_make_some(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    int64_t *p = (int64_t *)malloc(2 * sizeof(int64_t));
    p[0] = 1; p[1] = (n >= 1) ? a[0].as_int : 0;
    return turi_int((int64_t)(intptr_t)p);
}
static TuriValue native_seq_make_none(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud;
    int64_t *p = (int64_t *)malloc(2 * sizeof(int64_t));
    p[0] = 0; p[1] = 0;
    return turi_int((int64_t)(intptr_t)p);
}
static TuriValue native_seq_opt_some(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_bool(false);
    return turi_bool(((int64_t *)(intptr_t)a[0].as_int)[0] != 0);
}
static TuriValue native_seq_opt_unwrap(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(((int64_t *)(intptr_t)a[0].as_int)[1]);
}
/* seq out-vec {int64* data; len; cap}. */
static TuriValue native_seq_out_vec_new(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud;
    int64_t *v = (int64_t *)malloc(3 * sizeof(int64_t));
    v[0] = 0; v[1] = 0; v[2] = 0;
    return turi_int((int64_t)(intptr_t)v);
}
static TuriValue native_seq_out_vec_push(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_nil();
    int64_t *v = (int64_t *)(intptr_t)a[0].as_int;   /* {data, len, cap} */
    if (v[1] == v[2]) {
        v[2] = v[2] ? v[2] * 2 : 8;
        v[0] = (int64_t)(intptr_t)realloc((void *)(intptr_t)v[0],
                                          (size_t)v[2] * sizeof(int64_t));
    }
    ((int64_t *)(intptr_t)v[0])[v[1]++] = a[1].as_int;
    return turi_nil();
}
static TuriValue native_seq_vec_len(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(((int64_t *)(intptr_t)a[0].as_int)[1]);
}
static TuriValue native_seq_vec_get(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_int(0);
    int64_t *v = (int64_t *)(intptr_t)a[0].as_int;
    int64_t i = a[1].as_int;
    if (!v || i < 0 || i >= v[1])   /* the index was unchecked */
        return turi_errorf("seq-vec-get: index %lld out of range", (long long)i);
    return turi_int(((int64_t *)(intptr_t)v[0])[i]);
}
/* seq cons cell / Tuple2: both are {slot0, slot1}. */
static TuriValue native_seq_make_cell(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    int64_t *c = (int64_t *)malloc(2 * sizeof(int64_t));
    c[0] = (n >= 1) ? a[0].as_int : 0;
    c[1] = (n >= 2) ? a[1].as_int : 0;
    return turi_int((int64_t)(intptr_t)c);
}
static TuriValue native_seq_cell_fst(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(((int64_t *)(intptr_t)a[0].as_int)[0]);
}
static TuriValue native_seq_cell_snd(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(((int64_t *)(intptr_t)a[0].as_int)[1]);
}
static TuriValue native_seq_list_nil(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    return turi_bool(n < 1 || a[0].as_int == 0);
}
static void wk_register_seq_natives(TuriEnv *env) {
    turi_env_register_native(env, "seq-iter",            native_seq_iter,         NULL);
    turi_env_register_native(env, "seq-gen-done",        native_seq_gen_done,     NULL);
    turi_env_register_native(env, "seq-gen-next",        native_seq_gen_next,     NULL);
    turi_env_register_native(env, "seq-val-some?",       native_seq_val_some,     NULL);
    turi_env_register_native(env, "seq-val-unwrap",      native_seq_val_unwrap,   NULL);
    /* transform-layer gen<->int + driver aliases (same gen carrier). */
    turi_env_register_native(env, "seq-gen-to-int",      native_seq_gen_to_int,   NULL);
    turi_env_register_native(env, "seq-gen-from-int",    native_seq_gen_to_int,   NULL);
    turi_env_register_native(env, "seq-gen-done-int",    native_seq_gen_done,     NULL);
    turi_env_register_native(env, "seq-gen-next-int",    native_seq_gen_next,     NULL);
    /* fat-closure call bridges (one per arity/result shape). */
    turi_env_register_native(env, "seq-call-fn0",        native_seq_call_fn0,     NULL);
    turi_env_register_native(env, "seq-call-fn1",        native_seq_call_fn1,     NULL);
    turi_env_register_native(env, "seq-call-fn2",        native_seq_call_fn2,     NULL);
    turi_env_register_native(env, "seq-call-bool-fn1",   native_seq_call_bool_fn1, NULL);
    turi_env_register_native(env, "seq-call-void-fn1",   native_seq_call_void_fn1, NULL);
    /* gen-arr (gen.tur) {len, cap, data} -- also unblocks gen-collect. */
    turi_env_register_native(env, "gen-arr-new",         native_gen_arr_new,      NULL);
    turi_env_register_native(env, "gen-arr-push!",       native_gen_arr_push,     NULL);
    turi_env_register_native(env, "gen-arr-len",         native_gen_arr_len,      NULL);
    turi_env_register_native(env, "gen-arr-get",         native_gen_arr_get,      NULL);
    /* seq option box / out-vec / cons cell / Tuple2 helpers (consistent layouts:
     * all producers and accessors are nativized together). */
    turi_env_register_native(env, "seq-make-some",       native_seq_make_some,    NULL);
    turi_env_register_native(env, "seq-make-none",       native_seq_make_none,    NULL);
    turi_env_register_native(env, "seq-opt-some?",       native_seq_opt_some,     NULL);
    turi_env_register_native(env, "seq-opt-unwrap",      native_seq_opt_unwrap,   NULL);
    turi_env_register_native(env, "seq-out-vec-new",     native_seq_out_vec_new,  NULL);
    turi_env_register_native(env, "seq-out-vec-push!",   native_seq_out_vec_push, NULL);
    turi_env_register_native(env, "seq-vec-len",         native_seq_vec_len,      NULL);
    turi_env_register_native(env, "seq-vec-get",         native_seq_vec_get,      NULL);
    turi_env_register_native(env, "seq-make-cons",       native_seq_make_cell,    NULL);
    turi_env_register_native(env, "seq-make-pair",       native_seq_make_cell,    NULL);
    turi_env_register_native(env, "seq-list-head",       native_seq_cell_fst,     NULL);
    turi_env_register_native(env, "seq-list-tail",       native_seq_cell_snd,     NULL);
    turi_env_register_native(env, "seq-pair-first",      native_seq_cell_fst,     NULL);
    turi_env_register_native(env, "seq-pair-second",     native_seq_cell_snd,     NULL);
    turi_env_register_native(env, "seq-list-nil?",       native_seq_list_nil,     NULL);
}

/* JSON (stdlib/json.tur): a self-contained tagged-AST JSON engine.  The public
 * ops are inline-C wrappers over malloc'd structs + a recursive-descent parser
 * and encoder (strtoll/strtod/strncmp/memcpy), which try_exec_simple_inline_c
 * cannot run -- so the whole engine is re-implemented as natives with
 * layout-exact node structures (json-schema-interpreter-plan, Layer 1).
 *
 * Node layout: int64[2] = {type, payload}
 *   0 null   payload 0
 *   1 bool   payload 0/1
 *   2 int    payload int64 value
 *   3 float  payload = double bits (memcpy into the int64 slot)
 *   4 string payload = (char*) strdup'd
 *   5 array  payload = (tur_json_vec*) {int64* data; size_t len; size_t cap}
 *   6 object payload = head of a LIFO list of int64[3] {key, val, next}
 * Every producer/accessor below agrees bit-for-bit with the json.tur inline-C
 * so a non-nativized reader (or the encoder/decoder recursion) sees the same
 * bytes. */
typedef struct { int64_t *data; size_t len; size_t cap; } tur_json_vec;

/* Extract a NUL-terminated C string from a cstr-typed argument (it may arrive
 * tagged TURI_CSTR or as a raw pointer in the int64 carrier). */
static const char *json_arg_cstr(TuriValue v) {
    if (v.tag == TURI_CSTR) return v.as_cstr;
    return (const char *)(intptr_t)v.as_int;
}
static inline int64_t *json_node_ptr(TuriValue v) {
    return (int64_t *)(intptr_t)v.as_int;
}

/* --- builders --- */
static TuriValue native_json_null(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud;
    int64_t *node = malloc(2 * sizeof(int64_t));
    node[0] = 0; node[1] = 0;
    return turi_int((int64_t)(intptr_t)node);
}
static TuriValue native_json_bool(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    int64_t v = 0;
    if (n >= 1) v = (a[0].tag == TURI_BOOL) ? (a[0].as_bool ? 1 : 0)
                                            : (a[0].as_int ? 1 : 0);
    int64_t *node = malloc(2 * sizeof(int64_t));
    node[0] = 1; node[1] = v ? 1 : 0;
    return turi_int((int64_t)(intptr_t)node);
}
static TuriValue native_json_int(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    int64_t *node = malloc(2 * sizeof(int64_t));
    node[0] = 2; node[1] = (n >= 1) ? a[0].as_int : 0;
    return turi_int((int64_t)(intptr_t)node);
}
static TuriValue native_json_float(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    double v = (n >= 1) ? ((a[0].tag == TURI_FLOAT) ? a[0].as_float
                                                    : (double)a[0].as_int)
                        : 0.0;
    int64_t *node = malloc(2 * sizeof(int64_t));
    node[0] = 3;
    memcpy(&node[1], &v, sizeof(double));
    return turi_int((int64_t)(intptr_t)node);
}
static TuriValue native_json_string(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    const char *s = (n >= 1) ? json_arg_cstr(a[0]) : "";
    int64_t *node = malloc(2 * sizeof(int64_t));
    node[0] = 4; node[1] = (int64_t)(intptr_t)strdup(s ? s : "");
    return turi_int((int64_t)(intptr_t)node);
}
static TuriValue native_json_array_new(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud;
    tur_json_vec *v = malloc(sizeof(*v));
    v->data = NULL; v->len = 0; v->cap = 0;
    int64_t *node = malloc(2 * sizeof(int64_t));
    node[0] = 5; node[1] = (int64_t)(intptr_t)v;
    return turi_int((int64_t)(intptr_t)node);
}
static TuriValue native_json_array_push(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_int(0);
    int64_t *node = json_node_ptr(a[0]);
    /* S-5: one JSON kind covers every node type, so the type is checked
     * here: an int node's payload is the caller's integer, not a vec. */
    if (!node || node[0] != 5) return turi_error("json/array-push: not an array node");
    tur_json_vec *v = (tur_json_vec *)(intptr_t)node[1];
    if (v->len >= v->cap) {
        v->cap = v->cap > 0 ? v->cap * 2 : 4;
        v->data = realloc(v->data, v->cap * sizeof(int64_t));
    }
    v->data[v->len++] = a[1].as_int;
    return a[0];
}
static TuriValue native_json_object_new(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud;
    int64_t *node = malloc(2 * sizeof(int64_t));
    node[0] = 6; node[1] = 0;
    return turi_int((int64_t)(intptr_t)node);
}
static TuriValue native_json_object_put(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 3) return turi_int(0);
    int64_t *node = json_node_ptr(a[0]);
    if (!node || node[0] != 6) return turi_error("json/object-put: not an object node");
    const char *key = json_arg_cstr(a[1]);
    int64_t *entry = malloc(3 * sizeof(int64_t));
    entry[0] = (int64_t)(intptr_t)strdup(key ? key : "");
    entry[1] = a[2].as_int;
    entry[2] = node[1];
    node[1] = (int64_t)(intptr_t)entry;
    return a[0];
}

/* --- accessors --- */
static TuriValue native_json_type(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(json_node_ptr(a[0])[0]);
}
static TuriValue native_json_get_bool(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_bool(false);
    return turi_bool(json_node_ptr(a[0])[1] != 0);
}
static TuriValue native_json_get_int(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(json_node_ptr(a[0])[1]);
}
static TuriValue native_json_get_float(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_float(0.0);
    double v;
    memcpy(&v, &json_node_ptr(a[0])[1], sizeof(double));
    return turi_float(v);
}
static TuriValue native_json_get_string(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_cstr("");
    int64_t *np = json_node_ptr(a[0]);
    if (np[0] != 4) return turi_cstr("");   /* S-5: only a string node's payload is a char* */
    return turi_cstr((const char *)(intptr_t)np[1]);
}
static TuriValue native_json_array_len(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    int64_t *node = json_node_ptr(a[0]);
    if (node[0] != 5) return turi_int(0);   /* S-5: not an array node */
    tur_json_vec *v = (tur_json_vec *)(intptr_t)node[1];
    return turi_int((int64_t)v->len);
}
static TuriValue native_json_array_get(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2 || a[0].as_int == 0) return turi_int(0);
    int64_t *node = json_node_ptr(a[0]);
    if (node[0] != 5) return turi_int(0);   /* S-5: not an array node */
    tur_json_vec *v = (tur_json_vec *)(intptr_t)node[1];
    int64_t i = a[1].as_int;
    if (i < 0 || (size_t)i >= v->len) return turi_int(0);
    return turi_int(v->data[i]);
}
/* json/get: returns a some-option box {int64 is_some; int64 value} (matching the
 * inline-C struct {bool is_some; int64 value}, padded to int64[2]) or 0 (none). */
static TuriValue native_json_get(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2 || a[0].as_int == 0) return turi_int(0);
    int64_t *node = json_node_ptr(a[0]);
    const char *key = json_arg_cstr(a[1]);
    if (node[0] != 6 || !key) return turi_int(0);   /* S-5: not an object node */
    int64_t cur = node[1];
    while (cur) {
        int64_t *ent = (int64_t *)(intptr_t)cur;
        if (strcmp((const char *)(intptr_t)ent[0], key) == 0) {
            /* S-5: the child rides out inside the option box; it is a
             * genuine node (put's value was JSON-checked), so record it. */
            turi_prov_register(e, TURI_HK_JSON, (const void *)(intptr_t)ent[1]);
            int64_t *opt = malloc(2 * sizeof(int64_t));
            opt[0] = 1; opt[1] = ent[1];
            return turi_int((int64_t)(intptr_t)opt);
        }
        cur = ent[2];
    }
    return turi_int(0);
}
static TuriValue native_json_get_bang(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2 || a[0].as_int == 0) {
        turi_host_exit_guard(e, "json/get!: null node");
        fprintf(stderr, "json/get!: null node\n");
        abort();
    }
    int64_t *node = json_node_ptr(a[0]);
    const char *key = json_arg_cstr(a[1]);
    if (node[0] != 6 || !key) {   /* S-5: not an object node */
        turi_host_exit_guard(e, "json/get!: not an object node");
        fprintf(stderr, "json/get!: not an object node\n");
        abort();
    }
    int64_t cur = node[1];
    while (cur) {
        int64_t *ent = (int64_t *)(intptr_t)cur;
        if (strcmp((const char *)(intptr_t)ent[0], key) == 0)
            return turi_int(ent[1]);
        cur = ent[2];
    }
    turi_host_exit_guard(e, "json/get!: key not found");
    fprintf(stderr, "json/get!: key not found: %s\n", key);
    abort();
}

/* --- encoder: a growable char buffer + recursive node walk --- */
typedef struct { char *data; size_t len; size_t cap; } tur_json_encbuf;
static void json_enc_ensure(tur_json_encbuf *b, size_t extra) {
    if (b->len + extra + 1 > b->cap) {
        b->cap = (b->len + extra + 1) * 2 + 64;
        b->data = realloc(b->data, b->cap);
    }
}
static void json_enc_append_s(tur_json_encbuf *b, const char *s) {
    size_t slen = strlen(s);
    json_enc_ensure(b, slen);
    memcpy(b->data + b->len, s, slen);
    b->len += slen;
    b->data[b->len] = '\0';
}
static void json_enc_append_c(tur_json_encbuf *b, char c) {
    json_enc_ensure(b, 1);
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}
static void json_enc_str(tur_json_encbuf *b, const char *s) {
    json_enc_append_c(b, '"');
    for (const char *sp = s; *sp; sp++) {
        if (*sp == '"')       json_enc_append_s(b, "\\\"");
        else if (*sp == '\\') json_enc_append_s(b, "\\\\");
        else if (*sp == '\n') json_enc_append_s(b, "\\n");
        else if (*sp == '\r') json_enc_append_s(b, "\\r");
        else if (*sp == '\t') json_enc_append_s(b, "\\t");
        else if (*sp == '\b') json_enc_append_s(b, "\\b");
        else if (*sp == '\f') json_enc_append_s(b, "\\f");
        else if ((unsigned char)*sp < 0x20) {
            /* Any other control character is not legal raw in a JSON string. */
            char esc[8];
            snprintf(esc, sizeof esc, "\\u%04x", (unsigned)(unsigned char)*sp);
            json_enc_append_s(b, esc);
        }
        else                  json_enc_append_c(b, *sp);
    }
    json_enc_append_c(b, '"');
}
/* `depth` bounds the recursion: a built tree can be cyclic --
 * (json/array-push a a) -- and recursing on it overflowed the C stack. */
static void json_enc_node(int64_t node, tur_json_encbuf *b, int depth) {
    if (!node || depth > 256) { json_enc_append_s(b, "null"); return; }
    int64_t *np = (int64_t *)(intptr_t)node;
    int type = (int)np[0];
    char tmp[64];
    switch (type) {
        case 0: json_enc_append_s(b, "null"); break;
        case 1: json_enc_append_s(b, np[1] ? "true" : "false"); break;
        case 2: snprintf(tmp, sizeof(tmp), "%lld", (long long)np[1]);
                json_enc_append_s(b, tmp); break;
        case 3: {
            double v; memcpy(&v, &np[1], sizeof(double));
            snprintf(tmp, sizeof(tmp), "%.17g", v);
            json_enc_append_s(b, tmp); break;
        }
        case 4: json_enc_str(b, (const char *)(intptr_t)np[1]); break;
        case 5: {
            tur_json_vec *v = (tur_json_vec *)(intptr_t)np[1];
            json_enc_append_c(b, '[');
            for (size_t i = 0; i < v->len; i++) {
                if (i > 0) json_enc_append_c(b, ',');
                json_enc_node(v->data[i], b, depth + 1);
            }
            json_enc_append_c(b, ']');
            break;
        }
        case 6: {
            json_enc_append_c(b, '{');
            int64_t cur = np[1];
            int first = 1;
            while (cur) {
                int64_t *ent = (int64_t *)(intptr_t)cur;
                if (!first) json_enc_append_c(b, ',');
                first = 0;
                json_enc_str(b, (const char *)(intptr_t)ent[0]);
                json_enc_append_c(b, ':');
                json_enc_node(ent[1], b, depth + 1);
                cur = ent[2];
            }
            json_enc_append_c(b, '}');
            break;
        }
        default: json_enc_append_s(b, "null"); break;
    }
}
static TuriValue native_json_encode(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    tur_json_encbuf b;
    b.data = malloc(256);
    b.data[0] = '\0';
    b.len = 0;
    b.cap = 256;
    json_enc_node((n >= 1) ? a[0].as_int : 0, &b, 0);
    return turi_cstr(b.data);
}

/* --- decoder: recursive-descent over a {s, pos, err} context --- */
typedef struct { const char *s; size_t pos; int err; int depth; } tur_json_ctx;
static void json_dec_skip_ws(tur_json_ctx *c) {
    while (c->s[c->pos] == ' ' || c->s[c->pos] == '\n' ||
           c->s[c->pos] == '\r' || c->s[c->pos] == '\t') c->pos++;
}
/* Four hex digits at s[0..3] -> *out; false on a non-hex digit (NUL
 * included, so this never reads past the terminator). */
static bool json_dec_hex4(const char *s, uint32_t *out) {
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) {
        char h = s[k];
        uint32_t d = (h >= '0' && h <= '9') ? (uint32_t)(h - '0')
                   : (h >= 'a' && h <= 'f') ? (uint32_t)(h - 'a' + 10)
                   : (h >= 'A' && h <= 'F') ? (uint32_t)(h - 'A' + 10) : 99u;
        if (d == 99u) return false;
        v = v * 16 + d;
    }
    *out = v;
    return true;
}
/* Kept step-for-step identical to stdlib/json.tur's json-dec-parse-string-
 * (the compiled twin); a fix to one is a fix to both. */
static char *json_dec_parse_string(tur_json_ctx *c) {
    if (c->s[c->pos] != '"') { c->err = 1; return NULL; }
    c->pos++;
    size_t cap = 64, len = 0;
    char *buf = malloc(cap);
    if (!buf) { c->err = 1; return NULL; }
    while (c->s[c->pos] && c->s[c->pos] != '"') {
        /* Room for a 4-byte UTF-8 sequence plus the terminator. */
        if (len + 4 >= cap) {
            char *nb = realloc(buf, cap * 2);
            if (!nb) { free(buf); c->err = 1; return NULL; }
            buf = nb; cap *= 2;
        }
        if (c->s[c->pos] == '\\') {
            c->pos++;
            /* A backslash at the very end of the input: the old code copied
             * the NUL, stepped past it and kept reading (M-2). */
            if (!c->s[c->pos]) break;
            switch (c->s[c->pos]) {
                case '"':  buf[len++] = '"';  break;
                case '\\': buf[len++] = '\\'; break;
                case '/':  buf[len++] = '/';  break;
                case 'n':  buf[len++] = '\n'; break;
                case 'r':  buf[len++] = '\r'; break;
                case 't':  buf[len++] = '\t'; break;
                case 'b':  buf[len++] = '\b'; break;
                case 'f':  buf[len++] = '\f'; break;
                case 'u': {
                    /* \uXXXX (+ a surrogate pair above U+FFFF) to UTF-8.  A
                     * lone surrogate is an error, and so is \u0000: the value
                     * is a C string and cannot carry a NUL. */
                    uint32_t cpt;
                    if (!json_dec_hex4(c->s + c->pos + 1, &cpt)) { free(buf); c->err = 1; return NULL; }
                    c->pos += 4;
                    if (cpt >= 0xDC00 && cpt <= 0xDFFF) { free(buf); c->err = 1; return NULL; }
                    if (cpt >= 0xD800 && cpt <= 0xDBFF) {
                        uint32_t lo;
                        if (c->s[c->pos + 1] != '\\' || c->s[c->pos + 2] != 'u' ||
                            !json_dec_hex4(c->s + c->pos + 3, &lo) ||
                            lo < 0xDC00 || lo > 0xDFFF) {
                            free(buf); c->err = 1; return NULL;
                        }
                        c->pos += 6;
                        cpt = 0x10000 + ((cpt - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    if (cpt == 0) { free(buf); c->err = 1; return NULL; }
                    if (cpt < 0x80) {
                        buf[len++] = (char)cpt;
                    } else if (cpt < 0x800) {
                        buf[len++] = (char)(0xC0 | (cpt >> 6));
                        buf[len++] = (char)(0x80 | (cpt & 0x3F));
                    } else if (cpt < 0x10000) {
                        buf[len++] = (char)(0xE0 | (cpt >> 12));
                        buf[len++] = (char)(0x80 | ((cpt >> 6) & 0x3F));
                        buf[len++] = (char)(0x80 | (cpt & 0x3F));
                    } else {
                        buf[len++] = (char)(0xF0 | (cpt >> 18));
                        buf[len++] = (char)(0x80 | ((cpt >> 12) & 0x3F));
                        buf[len++] = (char)(0x80 | ((cpt >> 6) & 0x3F));
                        buf[len++] = (char)(0x80 | (cpt & 0x3F));
                    }
                    break;
                }
                default:   buf[len++] = c->s[c->pos]; break;
            }
        } else {
            buf[len++] = c->s[c->pos];
        }
        c->pos++;
    }
    if (c->s[c->pos] != '"') { c->err = 1; free(buf); return NULL; }
    c->pos++;
    buf[len] = '\0';
    return buf;
}
/* Recursively free a decoded node tree (the decoder's own error paths; the
 * interpreter's json/free stays a no-op under its process-lifetime policy). */
static void json_dec_free_node(int64_t node) {
    if (!node) return;
    int64_t *np = (int64_t *)(intptr_t)node;
    if (np[0] == 4) {
        free((void *)(intptr_t)np[1]);
    } else if (np[0] == 5) {
        tur_json_vec *v = (tur_json_vec *)(intptr_t)np[1];
        for (size_t i = 0; i < v->len; i++) json_dec_free_node(v->data[i]);
        free(v->data);
        free(v);
    } else if (np[0] == 6) {
        int64_t cur = np[1];
        while (cur) {
            int64_t *ent = (int64_t *)(intptr_t)cur;
            free((void *)(intptr_t)ent[0]);
            json_dec_free_node(ent[1]);
            cur = ent[2];
            free(ent);
        }
    }
    free(np);
}
static int64_t json_dec_parse_value(tur_json_ctx *c) {
    json_dec_skip_ws(c);
    char ch = c->s[c->pos];
    if (ch == 'n' && strncmp(c->s + c->pos, "null", 4) == 0) {
        c->pos += 4;
        int64_t *node = malloc(2 * sizeof(int64_t)); node[0] = 0; node[1] = 0;
        return (int64_t)(intptr_t)node;
    }
    if (ch == 't' && strncmp(c->s + c->pos, "true", 4) == 0) {
        c->pos += 4;
        int64_t *node = malloc(2 * sizeof(int64_t)); node[0] = 1; node[1] = 1;
        return (int64_t)(intptr_t)node;
    }
    if (ch == 'f' && strncmp(c->s + c->pos, "false", 5) == 0) {
        c->pos += 5;
        int64_t *node = malloc(2 * sizeof(int64_t)); node[0] = 1; node[1] = 0;
        return (int64_t)(intptr_t)node;
    }
    if (ch == '"') {
        char *sv = json_dec_parse_string(c);
        if (!sv) return 0;
        int64_t *node = malloc(2 * sizeof(int64_t));
        node[0] = 4; node[1] = (int64_t)(intptr_t)sv;
        return (int64_t)(intptr_t)node;
    }
    if (ch == '-' || (ch >= '0' && ch <= '9')) {
        char *end;
        int64_t ival = strtoll(c->s + c->pos, &end, 10);
        if (*end == '.' || *end == 'e' || *end == 'E') {
            double fval = strtod(c->s + c->pos, &end);
            c->pos = (size_t)(end - c->s);
            int64_t *node = malloc(2 * sizeof(int64_t)); node[0] = 3;
            memcpy(&node[1], &fval, sizeof(double));
            return (int64_t)(intptr_t)node;
        }
        c->pos = (size_t)(end - c->s);
        int64_t *node = malloc(2 * sizeof(int64_t)); node[0] = 2; node[1] = ival;
        return (int64_t)(intptr_t)node;
    }
    /* Nesting is capped so a hostile document cannot recurse this parser off
     * the end of the C stack (M-2). */
    if ((ch == '[' || ch == '{') && ++c->depth > 256) { c->err = 1; return 0; }
    if (ch == '[') {
        c->pos++;
        int64_t *node = malloc(2 * sizeof(int64_t));
        tur_json_vec *v = malloc(sizeof(*v));
        if (!node || !v) { free(node); free(v); c->err = 1; return 0; }
        v->data = NULL; v->len = 0; v->cap = 0;
        /* Built as a node up front so an error part-way through frees the
         * elements already parsed, not just the vector. */
        node[0] = 5; node[1] = (int64_t)(intptr_t)v;
        json_dec_skip_ws(c);
        if (c->s[c->pos] != ']') {
            for (;;) {
                int64_t elem = json_dec_parse_value(c);
                if (c->err) { json_dec_free_node((int64_t)(intptr_t)node); return 0; }
                if (v->len >= v->cap) {
                    size_t ncap = v->cap > 0 ? v->cap * 2 : 4;
                    int64_t *nd = realloc(v->data, ncap * sizeof(int64_t));
                    if (!nd) {
                        json_dec_free_node(elem); json_dec_free_node((int64_t)(intptr_t)node);
                        c->err = 1; return 0;
                    }
                    v->data = nd; v->cap = ncap;
                }
                v->data[v->len++] = elem;
                json_dec_skip_ws(c);
                if (c->s[c->pos] == ']') break;
                if (c->s[c->pos] != ',') { c->err = 1; json_dec_free_node((int64_t)(intptr_t)node); return 0; }
                c->pos++;
            }
        }
        c->pos++;
        c->depth--;
        return (int64_t)(intptr_t)node;
    }
    if (ch == '{') {
        c->pos++;
        int64_t *node = malloc(2 * sizeof(int64_t));
        if (!node) { c->err = 1; return 0; }
        node[0] = 6; node[1] = 0;
        json_dec_skip_ws(c);
        if (c->s[c->pos] != '}') {
            for (;;) {
                json_dec_skip_ws(c);
                char *key = json_dec_parse_string(c);
                if (!key || c->err) { free(key); c->err = 1; json_dec_free_node((int64_t)(intptr_t)node); return 0; }
                json_dec_skip_ws(c);
                if (c->s[c->pos] != ':') { c->err = 1; free(key); json_dec_free_node((int64_t)(intptr_t)node); return 0; }
                c->pos++;
                int64_t val = json_dec_parse_value(c);
                if (c->err) { free(key); json_dec_free_node((int64_t)(intptr_t)node); return 0; }
                int64_t *entry = malloc(3 * sizeof(int64_t));
                if (!entry) {
                    free(key); json_dec_free_node(val); json_dec_free_node((int64_t)(intptr_t)node);
                    c->err = 1; return 0;
                }
                entry[0] = (int64_t)(intptr_t)key;
                entry[1] = val;
                entry[2] = node[1];
                node[1] = (int64_t)(intptr_t)entry;
                json_dec_skip_ws(c);
                if (c->s[c->pos] == '}') break;
                if (c->s[c->pos] != ',') { c->err = 1; json_dec_free_node((int64_t)(intptr_t)node); return 0; }
                c->pos++;
            }
        }
        c->pos++;
        c->depth--;
        return (int64_t)(intptr_t)node;
    }
    c->err = 1;
    return 0;
}
int64_t turi_json_decode_cstr(const char *s) {
    if (!s) return 0;
    tur_json_ctx ctx; ctx.s = s; ctx.pos = 0; ctx.err = 0; ctx.depth = 0;
    int64_t result = json_dec_parse_value(&ctx);
    return ctx.err ? 0 : result;
}
void turi_json_free_tree(int64_t node) { json_dec_free_node(node); }
static TuriValue native_json_decode(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1) return turi_int(0);
    const char *s = json_arg_cstr(a[0]);
    if (!s) return turi_int(0);
    tur_json_ctx ctx; ctx.s = s; ctx.pos = 0; ctx.err = 0; ctx.depth = 0;
    int64_t result = json_dec_parse_value(&ctx);
    if (ctx.err) return turi_int(0);
    return turi_int(result);
}

/* json/decode-file!: the file-reading half of #json-file<T>.  Mirrors the
 * stdlib inline-C: read the whole file, parse it as json/decode does, panic
 * (catchably) with the path when the file cannot be read. */
static TuriValue native_json_decode_file(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1) return turi_int(0);
    const char *path = json_arg_cstr(a[0]);
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) {
        char msg[512];
        snprintf(msg, sizeof msg, "json/decode-file!: cannot read %s", path ? path : "(null)");
        turi_runtime_panic(e, msg);
        return turi_int(0);
    }
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) { fclose(f); return turi_int(0); }
    size_t got;
    while ((got = fread(buf + len, 1, cap - len - 1, f)) > 0) {
        len += got;
        if (cap - len - 1 == 0) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); fclose(f); return turi_int(0); }
            buf = nb;
        }
    }
    fclose(f);
    buf[len] = 0;
    tur_json_ctx ctx; ctx.s = buf; ctx.pos = 0; ctx.err = 0; ctx.depth = 0;
    int64_t result = json_dec_parse_value(&ctx);
    /* The node tree copies what it needs out of the source, as json/decode's
     * does; the buffer is ours to release. */
    free(buf);
    if (ctx.err) return turi_int(0);
    return turi_int(result);
}

/* --- free: no-op under the interpreter's process-lifetime policy (match the
 * signature so a call type-checks and is a harmless no-op). --- */
static TuriValue native_json_free(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud;
    return turi_nil();
}

static void wk_register_json_natives(TuriEnv *env) {
    /* builders */
    turi_env_register_native(env, "json/null",       native_json_null,       NULL);
    turi_env_register_native(env, "json/bool",       native_json_bool,       NULL);
    turi_env_register_native(env, "json/int",        native_json_int,        NULL);
    turi_env_register_native(env, "json/float",      native_json_float,      NULL);
    turi_env_register_native(env, "json/string",     native_json_string,     NULL);
    turi_env_register_native(env, "json/array-new",  native_json_array_new,  NULL);
    turi_env_register_native(env, "json/array-push", native_json_array_push, NULL);
    turi_env_register_native(env, "json/object-new", native_json_object_new, NULL);
    turi_env_register_native(env, "json/object-put", native_json_object_put, NULL);
    /* accessors */
    turi_env_register_native(env, "json/type",       native_json_type,       NULL);
    turi_env_register_native(env, "json/get-bool",   native_json_get_bool,   NULL);
    turi_env_register_native(env, "json/get-int",    native_json_get_int,    NULL);
    turi_env_register_native(env, "json/get-float",  native_json_get_float,  NULL);
    turi_env_register_native(env, "json/get-string", native_json_get_string, NULL);
    turi_env_register_native(env, "json/array-len",  native_json_array_len,  NULL);
    turi_env_register_native(env, "json/array-get",  native_json_array_get,  NULL);
    turi_env_register_native(env, "json/get",        native_json_get,        NULL);
    turi_env_register_native(env, "json/get!",       native_json_get_bang,   NULL);
    /* encoder / decoder / free */
    turi_env_register_native(env, "json/encode",     native_json_encode,     NULL);
    turi_env_register_native(env, "json/decode",     native_json_decode,     NULL);
    turi_env_register_native(env, "json/free",       native_json_free,       NULL);
    turi_env_register_native(env, "json/decode-file!", native_json_decode_file, NULL);
}

/* SCHEMA (stdlib/schema.tur): the runtime schema validator built on top of the
 * tagged JSON nodes (Layer 2 of turi-json-schema-interpreter-plan).  A schema
 * node is int64[4]{kind,a,b,c} with the SCHEMA_* discriminants; the decoder
 * (sch-decode-rec-) recursively walks (schema, json-node, path) accumulating
 * SchemaError records into a {data,len,cap} vector.  The constructors malloc
 * tagged structs and the decoder recurses + invokes transform/fmap/ap fat
 * closures via a C function pointer -- neither runnable by the simple inline-C
 * executor -- so the whole engine is re-implemented natively with layout-exact
 * structs, and the fat-closure call points route through turi_call (the closure
 * is a TURI_CLOSURE under --interpret, same shape as the seq bridges).
 *
 * Schema node:   int64[4]{kind, a, b, c}
 * Object fields: s[1]=count s[2]=cap s[3]=(int64* data) of {key,inner} pairs
 * SchemaError:   int64[3]{char* path, char* msg, int64 val}
 * Error vec:     {int64* data; size_t len; size_t cap}  (== int64[3])
 * Result:        {bool is_ok; int64 ok_val; int64 err_val} (== int64[3]:
 *                [0]=is_ok [1]=ok_val [2]=err_val). */
typedef struct { int64_t kind, a, b, c; } tur_sch_t;

static const char *sch_tyname(int64_t jtype) {
    switch (jtype) {
        case 0: return ":nil";    case 1: return ":bool";
        case 2: return ":int";    case 3: return ":float";
        case 4: return ":cstr";   case 5: return ":array";
        case 6: return ":object"; default: return ":unknown";
    }
}
static const char *sch_want_name(int64_t kind) {
    switch (kind) {
        case 0: return ":cstr";  case 1: return ":int";
        case 2: return ":float"; case 3: return ":bool";
        case 4: return ":nil";   case 6: return ":object";
        case 7: return ":array"; default: return "value";
    }
}
static int64_t sch_jtype(int64_t node) {
    if (!node) return -1;
    return (int64_t)(int)((int64_t *)(intptr_t)node)[0];
}
static int64_t sch_jpayload(int64_t node) {
    return ((int64_t *)(intptr_t)node)[1];
}
static void sch_vpush(tur_json_vec *v, int64_t x) {
    if (v->len == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 4;
        v->data = realloc(v->data, v->cap * sizeof(int64_t));
    }
    v->data[v->len++] = x;
}
static void sch_push_err(tur_json_vec *errs, const char *path,
                         const char *msg, int64_t val) {
    int64_t *e = malloc(3 * sizeof(int64_t));
    e[0] = (int64_t)(intptr_t)strdup(path ? path : "");
    e[1] = (int64_t)(intptr_t)strdup(msg);
    e[2] = val;
    sch_vpush(errs, (int64_t)(intptr_t)e);
}
static char *sch_mkpath(const char *base, const char *key) {
    if (!base || !base[0]) return strdup(key);
    size_t n = strlen(base) + strlen(key) + 2;
    char *out = malloc(n);
    snprintf(out, n, "%s.%s", base, key);
    return out;
}
static char *sch_mkidx(const char *base, int64_t idx) {
    const char *b = base ? base : "";
    size_t n = strlen(b) + 24;
    char *out = malloc(n);
    snprintf(out, n, "%s[%lld]", b, (long long)idx);
    return out;
}
/* Invoke a stored fat closure (carried as the int64 pointer in the schema node)
 * with one int64-carrier argument, returning the result as an int64 carrier. */
static int64_t sch_apply1(TuriEnv *env, int64_t fn_carrier, int64_t arg) {
    TuriValue av = turi_int(arg);
    TuriValue r = turi_call(env, seq_as_closure(env, turi_int(fn_carrier)), &av, 1);
    if (turi_is_error(r) || env->throwing) {
        /* returns a raw int64 carrier; promote a value-level error to a throw so
         * the enclosing schema native and the driver propagate it. */
        if (turi_is_error(r)) { env->throwing = true; env->throw_value = r; }
        return 0;
    }
    /* S-5: a transform's cstr / struct / closure result drops its tag here. */
    turi_prov_note_value(env, r);
    if (r.tag == TURI_FLOAT) { int64_t b; memcpy(&b, &r.as_float, 8); return b; }
    if (r.tag == TURI_BOOL)  return r.as_bool ? 1 : 0;
    return r.as_int;
}

/* The recursive decoder -- mirrors sch-decode-rec- (schema.tur) bit-for-bit,
 * with TUR_APPLY1 / the kind-14 C call routed through turi_call. */
static int64_t sch_decode_rec_d(TuriEnv *env, int64_t schema, int64_t node,
                                const char *path, tur_json_vec *ep, int depth) {
    tur_sch_t *s = (tur_sch_t *)(intptr_t)schema;
    if (!s) return 0;
    /* S-5: every schema word this walk follows that a row never saw -- a
     * union arm read out of a Vec, a rec body a closure returned (s->c) --
     * meets this one check.  The depth cap stops a rec whose body is itself
     * ((schema/rec (fn [self] self))) and a union that contains itself. */
    if (!turi_prov_check(env, TURI_HK_SCHEMA, s)) {
        sch_push_err(ep, path, "not a live schema handle (S-5)", 0);
        return 0;
    }
    if (depth > 512) {
        sch_push_err(ep, path, "schema nesting too deep", 0);
        return 0;
    }
    char buf[128];
    int64_t jt = sch_jtype(node);
    int64_t jp = node ? sch_jpayload(node) : 0;
    switch (s->kind) {
        case 0: case 1: case 2: case 3: case 4: { /* scalars */
            int64_t want = (s->kind == 0) ? 4 : (s->kind == 1) ? 2 :
                           (s->kind == 2) ? 3 : (s->kind == 3) ? 1 : 0;
            if (jt != want) {
                snprintf(buf, sizeof(buf), "expected %s, got %s",
                         sch_want_name(s->kind), sch_tyname(jt));
                sch_push_err(ep, path, buf, node);
                return 0;
            }
            /* S-5: a decoded string rides out as a bare word. */
            if (s->kind == 0) turi_prov_register(env, TURI_HK_CSTR, (const void *)(intptr_t)jp);
            return jp;
        }
        case 5: { /* literal */
            if (s->a == 2) {
                if (jt != 2 || jp != s->b) {
                    snprintf(buf, sizeof(buf), "expected literal %lld", (long long)s->b);
                    sch_push_err(ep, path, buf, node);
                    return 0;
                }
                return s->b;
            } else {
                const char *want = (const char *)(intptr_t)s->b;
                if (jt != 4 || strcmp((const char *)(intptr_t)jp, want) != 0) {
                    snprintf(buf, sizeof(buf), "expected literal \"%s\"", want);
                    sch_push_err(ep, path, buf, node);
                    return 0;
                }
                turi_prov_register(env, TURI_HK_CSTR, (const void *)(intptr_t)jp);
                return jp;
            }
        }
        case 6: { /* object */
            if (jt != 6) {
                snprintf(buf, sizeof(buf), "expected :object, got %s", sch_tyname(jt));
                sch_push_err(ep, path, buf, node);
                return 0;
            }
            int64_t fcount = s->a;
            /* A transform run during the decode can call schema/field on this
             * schema, which reallocs the field array: re-read it every pass. */
            if (s->c) {
                for (int64_t i = 0; i < fcount && i < s->a; i++) {
                    int64_t *fdata = (int64_t *)(intptr_t)s->c;
                    const char *key = (const char *)(intptr_t)fdata[i * 2];
                    tur_sch_t *fsch = (tur_sch_t *)(intptr_t)fdata[i * 2 + 1];
                    int64_t *on = (int64_t *)(intptr_t)node;
                    int64_t cur = on[1]; int64_t found = 0; int present = 0;
                    while (cur) {
                        int64_t *ent = (int64_t *)(intptr_t)cur;
                        if (strcmp((const char *)(intptr_t)ent[0], key) == 0) {
                            found = ent[1]; present = 1; break;
                        }
                        cur = ent[2];
                    }
                    char *fpath = sch_mkpath(path, key);
                    if (!present) {
                        if (fsch && fsch->kind == 8) { free(fpath); continue; }
                        sch_push_err(ep, fpath, "missing required field", 0);
                    } else {
                        sch_decode_rec_d(env, (int64_t)(intptr_t)fsch, found, fpath, ep, depth + 1);
                    }
                    free(fpath);
                }
            }
            turi_prov_register(env, TURI_HK_JSON, (const void *)(intptr_t)node);
            return node;
        }
        case 7: { /* array */
            if (jt != 5) {
                snprintf(buf, sizeof(buf), "expected :array, got %s", sch_tyname(jt));
                sch_push_err(ep, path, buf, node);
                return 0;
            }
            int64_t elem = s->a;
            tur_json_vec *jarr = (tur_json_vec *)(intptr_t)jp;
            /* Four words, the Vec box layout: the result is read back with
             * vec-get and freed with vec-free, which reads v[3] (the tracking
             * slot; 0 = untracked).  tur_json_vec is its {data, len, cap}. */
            tur_json_vec *out = (tur_json_vec *)calloc(4, sizeof(int64_t));
            if (!out) return 0;
            turi_prov_register(env, TURI_HK_VEC, out);
            if (jarr) {
                for (size_t i = 0; i < jarr->len; i++) {
                    char *ipath = sch_mkidx(path, (int64_t)i);
                    int64_t dv = sch_decode_rec_d(env, elem, jarr->data[i], ipath, ep, depth + 1);
                    free(ipath);
                    sch_vpush(out, dv);
                }
            }
            return (int64_t)(intptr_t)out;
        }
        case 8: { /* optional */
            if (jt == 0 || node == 0) return 0;
            return sch_decode_rec_d(env, s->a, node, path, ep, depth + 1);
        }
        case 9: { /* union: first arm that matches wins */
            tur_json_vec *arms = (tur_json_vec *)(intptr_t)s->a;
            /* S-5: the arms Vec is the caller's -- vec-free'd or grown (by a
             * transform, mid-loop) -- so it is re-checked every pass. */
            if (!arms || !turi_prov_check(env, TURI_HK_VEC, arms) || arms->len == 0)
                return 0;
            for (size_t i = 0; turi_prov_check(env, TURI_HK_VEC, arms) && i < arms->len; i++) {
                size_t before = ep->len;
                int64_t dv = sch_decode_rec_d(env, arms->data[i], node, path, ep, depth + 1);
                if (ep->len == before) return dv;
                ep->len = before;
            }
            snprintf(buf, sizeof(buf), "no union arm matched (got %s)", sch_tyname(jt));
            sch_push_err(ep, path, buf, node);
            return 0;
        }
        case 10: { /* transform / fmap */
            size_t before = ep->len;
            int64_t dv = sch_decode_rec_d(env, s->a, node, path, ep, depth + 1);
            if (ep->len != before) return 0;
            return sch_apply1(env, s->b, dv);
        }
        case 11: { /* recursive */
            if (s->c == 0) {
                s->c = sch_apply1(env, s->a, (int64_t)(intptr_t)s);
            }
            return sch_decode_rec_d(env, s->c, node, path, ep, depth + 1);
        }
        case 12: return s->a; /* always */
        case 13: /* never */
            sch_push_err(ep, path, (const char *)(intptr_t)s->a, node);
            return 0;
        case 14: case 16: { /* ap / ap-fat: apply decoded fn arm to arg arm */
            size_t before = ep->len;
            int64_t fv = sch_decode_rec_d(env, s->a, node, path, ep, depth + 1);
            int64_t av = sch_decode_rec_d(env, s->b, node, path, ep, depth + 1);
            if (ep->len != before) return 0;
            return sch_apply1(env, fv, av);
        }
        case 15: { /* field-of */
            if (jt != 6) {
                snprintf(buf, sizeof(buf), "expected :object, got %s", sch_tyname(jt));
                sch_push_err(ep, path, buf, node);
                return 0;
            }
            const char *key = (const char *)(intptr_t)s->a;
            tur_sch_t *inner = (tur_sch_t *)(intptr_t)s->b;
            int64_t *on = (int64_t *)(intptr_t)node;
            int64_t cur = on[1]; int64_t found = 0; int present = 0;
            while (cur) {
                int64_t *ent = (int64_t *)(intptr_t)cur;
                if (strcmp((const char *)(intptr_t)ent[0], key) == 0) {
                    found = ent[1]; present = 1; break;
                }
                cur = ent[2];
            }
            char *fpath = sch_mkpath(path, key);
            int64_t result;
            if (!present) {
                if (inner && inner->kind == 8) { result = 0; }
                else { sch_push_err(ep, fpath, "missing required field", 0); result = 0; }
            } else {
                result = sch_decode_rec_d(env, (int64_t)(intptr_t)inner, found, fpath, ep, depth + 1);
            }
            free(fpath);
            return result;
        }
        default: return 0;
    }
}
static int64_t sch_decode_rec(TuriEnv *env, int64_t schema, int64_t node,
                              const char *path, tur_json_vec *ep) {
    return sch_decode_rec_d(env, schema, node, path, ep, 0);
}

/* --- schema node constructors (each mallocs int64[4]{kind,a,b,c}) --- */
static int64_t *sch_alloc(int64_t kind, int64_t a, int64_t b, int64_t c) {
    int64_t *s = malloc(4 * sizeof(int64_t));
    s[0] = kind; s[1] = a; s[2] = b; s[3] = c;
    return s;
}
#define SCH_RET(p) turi_int((int64_t)(intptr_t)(p))
static TuriValue native_schema_str(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud; return SCH_RET(sch_alloc(0, 0, 0, 0));
}
static TuriValue native_schema_int(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud; return SCH_RET(sch_alloc(1, 0, 0, 0));
}
static TuriValue native_schema_float(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud; return SCH_RET(sch_alloc(2, 0, 0, 0));
}
static TuriValue native_schema_bool(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud; return SCH_RET(sch_alloc(3, 0, 0, 0));
}
static TuriValue native_schema_nil(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud; return SCH_RET(sch_alloc(4, 0, 0, 0));
}
static TuriValue native_schema_literal_int(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    return SCH_RET(sch_alloc(5, 2, (n >= 1) ? a[0].as_int : 0, 0));
}
static TuriValue native_schema_literal_str(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    const char *v = (n >= 1) ? json_arg_cstr(a[0]) : "";
    return SCH_RET(sch_alloc(5, 4, (int64_t)(intptr_t)strdup(v ? v : ""), 0));
}
static TuriValue native_schema_object_new(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud; return SCH_RET(sch_alloc(6, 0, 0, 0));
}
static TuriValue native_schema_field(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 3) return turi_int(0);
    int64_t *s = json_node_ptr(a[0]);
    /* S-5: only an object schema (kind 6) holds a field array; on any other
     * kind s[3] is a payload, and data[count*2] an arbitrary write. */
    if (!s || s[0] != 6) return turi_error("schema/field: not an object schema");
    const char *key = json_arg_cstr(a[1]);
    int64_t count = s[1], cap = s[2];
    int64_t *data = (int64_t *)(intptr_t)s[3];
    if (count == cap) {
        cap = cap ? cap * 2 : 4;
        data = realloc(data, cap * 2 * sizeof(int64_t));
        s[2] = cap;
        s[3] = (int64_t)(intptr_t)data;
    }
    data[count * 2]     = (int64_t)(intptr_t)strdup(key ? key : "");
    data[count * 2 + 1] = a[2].as_int;
    s[1] = count + 1;
    return a[0];
}
static TuriValue native_schema_array(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    return SCH_RET(sch_alloc(7, (n >= 1) ? a[0].as_int : 0, 0, 0));
}
static TuriValue native_schema_optional(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    return SCH_RET(sch_alloc(8, (n >= 1) ? a[0].as_int : 0, 0, 0));
}
static TuriValue native_schema_union(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    return SCH_RET(sch_alloc(9, (n >= 1) ? a[0].as_int : 0, 0, 0));
}
static TuriValue native_schema_transform(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_int(0);
    return SCH_RET(sch_alloc(10, a[0].as_int, a[1].as_int, 0));
}
static TuriValue native_schema_rec(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    return SCH_RET(sch_alloc(11, (n >= 1) ? a[0].as_int : 0, 0, 0));
}
static TuriValue native_schema_kind(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(-1);
    return turi_int(json_node_ptr(a[0])[0]);
}
static TuriValue native_schema_always(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    return SCH_RET(sch_alloc(12, (n >= 1) ? a[0].as_int : 0, 0, 0));
}
static TuriValue native_schema_never(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    const char *m = (n >= 1) ? json_arg_cstr(a[0]) : "";
    return SCH_RET(sch_alloc(13, (int64_t)(intptr_t)strdup(m ? m : ""), 0, 0));
}
static TuriValue native_schema_ap(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_int(0);
    return SCH_RET(sch_alloc(14, a[0].as_int, a[1].as_int, 0));
}
static TuriValue native_schema_ap_fat(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_int(0);
    return SCH_RET(sch_alloc(16, a[0].as_int, a[1].as_int, 0));
}
static TuriValue native_schema_field_of(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_int(0);
    const char *key = json_arg_cstr(a[0]);
    return SCH_RET(sch_alloc(15, (int64_t)(intptr_t)strdup(key ? key : ""),
                             a[1].as_int, 0));
}
#undef SCH_RET

/* --- SchemaError accessors --- */
static TuriValue native_schema_error_path(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_cstr("");
    return turi_cstr((const char *)(intptr_t)json_node_ptr(a[0])[0]);
}
static TuriValue native_schema_error_text(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_cstr("");
    return turi_cstr((const char *)(intptr_t)json_node_ptr(a[0])[1]);
}
static TuriValue native_schema_error_count(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    tur_json_vec *v = (tur_json_vec *)(intptr_t)a[0].as_int;
    return turi_int((int64_t)v->len);
}
static TuriValue native_schema_error_at(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2 || a[0].as_int == 0) return turi_int(0);
    tur_json_vec *v = (tur_json_vec *)(intptr_t)a[0].as_int;
    int64_t i = a[1].as_int;
    if (i < 0 || (size_t)i >= v->len) return turi_int(0);
    return turi_int(v->data[i]);
}
static TuriValue native_schema_error_message(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    tur_json_vec *v = (n >= 1) ? (tur_json_vec *)(intptr_t)a[0].as_int : NULL;
    if (!v || v->len == 0) { char *empty = malloc(1); empty[0] = 0; return turi_cstr(empty); }
    size_t total = 1;
    for (size_t i = 0; i < v->len; i++) {
        int64_t *er = (int64_t *)(intptr_t)v->data[i];
        const char *path = (const char *)(intptr_t)er[0];
        const char *msg  = (const char *)(intptr_t)er[1];
        total += strlen(msg) + 2;
        if (path && path[0]) total += strlen(path) + 2;
    }
    char *out = malloc(total);
    out[0] = 0;
    for (size_t i = 0; i < v->len; i++) {
        int64_t *er = (int64_t *)(intptr_t)v->data[i];
        const char *path = (const char *)(intptr_t)er[0];
        const char *msg  = (const char *)(intptr_t)er[1];
        if (i > 0) strcat(out, "\n");
        if (path && path[0]) { strcat(out, path); strcat(out, ": "); }
        strcat(out, msg);
    }
    return turi_cstr(out);
}

/* --- decoder entry points + Result accessors --- */
static TuriValue native_schema_decode(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_int(0);
    tur_json_vec *errs = malloc(sizeof(*errs));
    errs->data = NULL; errs->len = 0; errs->cap = 0;
    int64_t value = sch_decode_rec(e, a[0].as_int, a[1].as_int, "", errs);
    int64_t *r = malloc(3 * sizeof(int64_t));
    if (errs->len == 0) {
        r[0] = 1; r[1] = value; r[2] = 0;
        free(errs->data); free(errs);
    } else {
        r[0] = 0; r[1] = 0; r[2] = (int64_t)(intptr_t)errs;
        turi_prov_register(e, TURI_HK_SCHERRS, errs);   /* S-5: read by schema-decode-errors */
    }
    return turi_int((int64_t)(intptr_t)r);
}
static TuriValue native_schema_decode_ok(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_bool(false);
    return turi_bool(json_node_ptr(a[0])[0] != 0);
}
static TuriValue native_schema_decode_value(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(json_node_ptr(a[0])[1]);
}
static TuriValue native_schema_decode_errors(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(json_node_ptr(a[0])[2]);
}
static TuriValue native_schema_decode_abort(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    tur_json_vec *v = (n >= 1) ? (tur_json_vec *)(intptr_t)a[0].as_int : NULL;
    fprintf(stderr, "schema-decode!: validation failed\n");
    if (v) for (size_t i = 0; i < v->len; i++) {
        int64_t *er = (int64_t *)(intptr_t)v->data[i];
        const char *path = (const char *)(intptr_t)er[0];
        const char *msg  = (const char *)(intptr_t)er[1];
        if (path && path[0]) fprintf(stderr, "  %s: %s\n", path, msg);
        else                 fprintf(stderr, "  %s\n", msg);
    }
    /* A catchable panic, not abort(): this is the interpreter half of the
     * change in stdlib/schema.tur that lets `#json-str?<T>` (a catch-unwind
     * around the panicking decode) recover from a schema violation.  With no
     * catch boundary in scope turi_runtime_panic still prints and exits, so a
     * plain `schema-decode!` failure dies as loudly as it always did. */
    turi_runtime_panic(e, "schema-decode!: validation failed");
    return turi_int(0);
}

static void wk_register_schema_natives(TuriEnv *env) {
    /* constructors */
    turi_env_register_native(env, "schema/str",         native_schema_str,         NULL);
    turi_env_register_native(env, "schema/int",         native_schema_int,         NULL);
    turi_env_register_native(env, "schema/float",       native_schema_float,       NULL);
    turi_env_register_native(env, "schema/bool",        native_schema_bool,        NULL);
    turi_env_register_native(env, "schema/nil",         native_schema_nil,         NULL);
    turi_env_register_native(env, "schema/literal-int", native_schema_literal_int, NULL);
    turi_env_register_native(env, "schema/literal-str", native_schema_literal_str, NULL);
    turi_env_register_native(env, "schema/object-new",  native_schema_object_new,  NULL);
    turi_env_register_native(env, "schema/field",       native_schema_field,       NULL);
    turi_env_register_native(env, "schema/array",       native_schema_array,       NULL);
    turi_env_register_native(env, "schema/optional",    native_schema_optional,    NULL);
    turi_env_register_native(env, "schema/union",       native_schema_union,       NULL);
    turi_env_register_native(env, "schema/transform",   native_schema_transform,   NULL);
    turi_env_register_native(env, "schema/rec",         native_schema_rec,         NULL);
    turi_env_register_native(env, "schema/kind",        native_schema_kind,        NULL);
    turi_env_register_native(env, "schema/always",      native_schema_always,      NULL);
    turi_env_register_native(env, "schema/never",       native_schema_never,       NULL);
    turi_env_register_native(env, "schema/ap",          native_schema_ap,          NULL);
    turi_env_register_native(env, "schema/ap-fat",      native_schema_ap_fat,      NULL);
    turi_env_register_native(env, "schema/field-of",    native_schema_field_of,    NULL);
    turi_env_register_native(env, "schema/fmap",        native_schema_transform,   NULL);
    /* error accessors */
    turi_env_register_native(env, "schema-error-path",    native_schema_error_path,    NULL);
    turi_env_register_native(env, "schema-error-text",    native_schema_error_text,    NULL);
    turi_env_register_native(env, "schema-error-count",   native_schema_error_count,   NULL);
    turi_env_register_native(env, "schema-error-at",      native_schema_error_at,      NULL);
    turi_env_register_native(env, "schema-error-message", native_schema_error_message, NULL);
    /* decoder + result accessors */
    turi_env_register_native(env, "schema-decode",        native_schema_decode,        NULL);
    turi_env_register_native(env, "schema-decode-ok?",    native_schema_decode_ok,     NULL);
    turi_env_register_native(env, "schema-decode-value",  native_schema_decode_value,  NULL);
    turi_env_register_native(env, "schema-decode-errors", native_schema_decode_errors, NULL);
    turi_env_register_native(env, "schema-decode-abort",  native_schema_decode_abort,  NULL);
}

/* SYM (turi): first-class :Sym natives (-Xsymbols).  The interpreter carries a
 * :Sym as a stable `const Symbol *` (interned in env->st by the EX_SYM_LIT case
 * in eval.c) in the int64 carrier.  These override the inline-C sym.tur bodies
 * (sym->str / sym=? / Eq[Sym] / Hash[Sym]), which deref a `struct __tur_sym`
 * the tree-walker cannot evaluate, and provide str->sym for sym-dynamic.tur. */
static TuriValue native_sym_to_str(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1) return turi_nil();
    const Symbol *s = (const Symbol *)(intptr_t)a[0].as_int;
    if (!s) return turi_nil();
    return turi_cstr(s->name);
}
static TuriValue native_sym_eq(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_bool(false);
    /* Symbols are interned: pointer identity is content equality. */
    return turi_bool(a[0].as_int == a[1].as_int);
}
static TuriValue native_sym_hash(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 1) return turi_int(0);
    const Symbol *s = (const Symbol *)(intptr_t)a[0].as_int;
    return turi_int(s ? (int64_t)s->hash : 0);
}
static TuriValue native_str_to_sym(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1) return turi_nil();
    const char *str = (a[0].tag == TURI_CSTR)
                        ? a[0].as_cstr
                        : (const char *)(intptr_t)a[0].as_int;
    if (!str) return turi_nil();
    StrSlice sl = { str, (uint32_t)strlen(str) };
    const Symbol *s = symtab_intern(&e->st, sl);
    TuriValue v = {0};
    v.tag = TURI_INT;
    v.as_int = (int64_t)(intptr_t)s;
    return v;
}
static void wk_register_sym_natives(TuriEnv *env) {
    turi_env_register_native(env, "sym->str",  native_sym_to_str, NULL);
    turi_env_register_native(env, "sym=?",      native_sym_eq,     NULL);
    turi_env_register_native(env, "str->sym",   native_str_to_sym, NULL);
    /* Typeclass instance methods: Eq[Sym].eq?, Hash[Sym].hash (pointer identity
     * / precomputed hash).  MapKey[Sym] reuses the int-carrier comparator already
     * registered for scalar keys, so no Sym-specific mk-* native is needed. */
    turi_env_register_native(env, "__inst_Eq_eq_qu_Sym", native_sym_eq,   NULL);
    turi_env_register_native(env, "__inst_Hash_hash_Sym", native_sym_hash, NULL);
    /* MapKey[Sym].mk-cmp returns the carrier comparator address; symbols compare
     * by pointer identity, so reuse the int-carrier eq comparator (its inline-C
     * body returns a captured C function-pointer address the tree-walker cannot
     * evaluate).  mk-box (identity) and mk-owned? (0) are plain bodies the simple
     * inline-C executor already handles. */
    turi_env_register_native(env, "__inst_MapKey_mk_hycmp_Sym", native_mk_cmp_int, NULL);
    /* MapKey[Sym].mk-box is inline-C (`(int64_t)(intptr_t)x`) like the cstr/float
     * boxes (the int box is pure-turi `x` and needs none); reuse the cstr native,
     * which returns the carrier word unchanged -- the Sym pointer. */
    turi_env_register_native(env, "__inst_MapKey_mk_hybox_Sym", native_mk_box_cstr, NULL);
}


/* -------------------------------------------------------------------------
 * Slice operations
 * Slice represented as int64_t[2]: [0]=data ptr, [1]=len
 * ---------------------------------------------------------------------- */
static TuriValue native_slice_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t *s = (int64_t *)malloc(2 * sizeof(int64_t));
    if (!s) return turi_nil();
    s[0] = (n >= 1) ? a[0].as_int : 0;
    s[1] = (n >= 2) ? a[1].as_int : 0;
    TuriValue v = {0}; v.tag = TURI_INT; v.as_int = (int64_t)(intptr_t)s; return v;
}
static TuriValue native_slice_len(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    int64_t *s = (int64_t *)(intptr_t)a[0].as_int;
    return turi_int(s ? s[1] : 0);
}
static TuriValue native_slice_get(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    int64_t *s = (int64_t *)(intptr_t)a[0].as_int;
    int64_t  i = a[1].as_int;
    if (!s || i < 0 || i >= s[1]) {
        turi_runtime_panic(env, "slice index out of bounds");
        return turi_int(0);
    }
    int64_t *data = (int64_t *)(intptr_t)s[0];
    return turi_int(data[i]);
}
static TuriValue native_slice_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n >= 1) { void *p = (void *)(intptr_t)a[0].as_int; if (p) free(p); }
    return turi_nil();
}

/* Typed-list (stdlib/list.tur) carrier-level length.  A Cons cell is a malloc'd
 * { int64_t head; int64_t tail; }; its pointer is the int64 carrier and tnil is
 * 0 -- exactly the layout list.tur's inline-C uses, so this reproduces
 * list-length (which the tree-walker cannot run as inline-C) by walking the
 * chain.  The carrier ctor + head/tail accessors already exist as native_cons /
 * native_list_head / native_list_tail (registered for the untyped head/tail/cons
 * benchmark surface); they read the same box, so list.tur's typed tcons /
 * list-head / list-tail bind to them too.  The first cell may also be a
 * make-struct Cons TuriStruct (thead/ttail's representation) -- handled here
 * defensively, then the carrier tail is followed. */
static TuriValue native_list_length(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    int64_t count = 0;
    TuriValue node = a[0];
    for (;;) {
        if (node.tag == TURI_STRUCT) {
            /* interpreter representation: tcons builds a make-struct Cons whose
             * tail field (index 1) is the next cell -- itself a Cons struct or
             * the int 0 nil sentinel.  Walk the struct chain. */
            count++;
            bool f = false; node = turi_struct_field(node, 1, &f);
            if (!f) break;
            continue;
        }
        /* carrier representation: a malloc'd { head, tail } box chain (the
         * untyped cons/head/tail benchmark surface); 0 is nil.  S-5: a struct
         * cell's tail is any value make-struct was given, so in a provenance-
         * tracked env every link is checked before it is followed. */
        int64_t ptr = node.as_int;
        while (ptr) {
            if (!turi_prov_check(env, TURI_HK_CONS, (const void *)(intptr_t)ptr))
                return turi_error("eval: 'list-length' link is not a live handle "
                                  "of the expected kind -- a sandboxed handle "
                                  "cannot be forged from an integer (S-5)");
            count++;
            int64_t *cell = (int64_t *)(intptr_t)ptr;
            ptr = cell[1];
        }
        break;
    }
    return turi_int(count);
}

/* Free monad (stdlib/free.tur) natives.  free.tur's free-bind / free-fmap /
 * free-run have #{Unsafe} inline-C bodies that cast the Free ADT carrier to a C
 * tagged-union struct and invoke the ^fat continuation through a tur_poly_fn_t.
 * Under --interpret the Free value is a TuriStruct (the ADT constructor
 * PureFree/Suspend built by adt_ctor_native), and the continuation is a turi
 * closure -- so these natives read the tag by struct name, read the payload
 * (field 0 for both arms), and call the continuation via turi_call. */
static bool free_is_ctor(TuriValue v, const char *name) {
    const char *nm = turi_struct_name(v);
    return nm && strcmp(nm, name) == 0;
}
/* Invoke a ^fat continuation that may arrive as a closure or as an int64
 * carrier holding the TuriClosure* (the carrier-readback case). */
static TuriValue free_call_fat(TuriEnv *env, TuriValue k, TuriValue arg) {
    if (k.tag == TURI_INT && k.as_int != 0) {
        k = turi_closure_from_carrier(env, k.as_int);
        if (turi_is_error(k)) return k;
    }
    return turi_call(env, k, &arg, 1);
}
/* free-bind : (ma  ^fat kont) -- PureFree x => kont(x); Suspend => pass through. */
static TuriValue native_free_bind(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_int(0);
    if (free_is_ctor(a[0], "PureFree")) {
        bool f = false; TuriValue x = turi_struct_field(a[0], 0, &f);
        return free_call_fat(env, a[1], x);
    }
    return a[0]; /* Suspend -- pass through */
}
/* free-run : (^fat interp  free) -- PureFree x => x; Suspend fx => interp(fx). */
static TuriValue native_free_run(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_int(0);
    if (free_is_ctor(a[1], "PureFree")) {
        bool f = false; TuriValue x = turi_struct_field(a[1], 0, &f);
        return x;
    }
    bool f = false; TuriValue inner = turi_struct_field(a[1], 0, &f); /* Suspend fx */
    return free_call_fat(env, a[0], inner);
}

/* str->int-checked (str.tur): inline-C strtoll that returns an Either -- a
 * (Left code) on failure, (Right n) on a clean parse.  Re-implemented as a
 * native that builds the Either ADT via turi_make_struct (a cstr arrives as an
 * int64 carrier holding the char*, same as native_cstr_parse_int reads). */
static TuriValue native_str_to_int_checked(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *cs = (n >= 1) ? (const char *)(intptr_t)a[0].as_int : NULL;
    if (!cs || *cs == '\0') {
        TuriValue f[1] = { turi_int(0) };           /* empty -> Left 0 */
        return turi_make_struct(env, "Left", f, 1);
    }
    char *end = NULL;
    long long v = strtoll(cs, &end, 10);
    if (end == cs || *end != '\0') {
        TuriValue f[1] = { turi_int(1) };           /* garbage -> Left 1 */
        return turi_make_struct(env, "Left", f, 1);
    }
    TuriValue f[1] = { turi_int((int64_t)v) };
    return turi_make_struct(env, "Right", f, 1);
}

/* Grid (stdlib/grid.tur) natives.  grid.tur's ops are inline-C over a
 * { int64_t *data; int width; int height; int cx; int cy; } header (the grid
 * handle is the int64 carrier of that pointer; cells are row-major int64).
 * Re-implemented over the identical layout so the tree-walker can run them. */
typedef struct { int64_t *data; int width; int height; int cx; int cy; } TuriGridRep;
static TuriValue native_grid_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t w = (n >= 1) ? a[0].as_int : 0;
    int64_t h = (n >= 2) ? a[1].as_int : 0;
    /* The compiled twin's bound (stdlib/grid.tur, security audit WP5). */
    if (w < 0 || h < 0 || w > INT_MAX || h > INT_MAX ||
        (h > 0 && (uint64_t)w > (SIZE_MAX / sizeof(int64_t)) / (uint64_t)h))
        return turi_errorf("grid-new: dimensions %lldx%lld out of range",
                           (long long)w, (long long)h);
    TuriGridRep *g = (TuriGridRep *)malloc(sizeof(*g));
    if (!g) return turi_int(0);
    g->width = (int)w; g->height = (int)h; g->cx = 0; g->cy = 0;
    g->data = (int64_t *)calloc((size_t)w * (size_t)h, sizeof(int64_t));
    if (!g->data && w > 0 && h > 0) { free(g); return turi_error("grid-new: out of memory"); }
    return turi_int((int64_t)(intptr_t)g);
}
static TuriValue native_grid_get(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 3) return turi_int(0);
    TuriGridRep *g = (TuriGridRep *)(intptr_t)a[0].as_int;
    if (!g || !g->data) return turi_int(0);
    int64_t x = a[1].as_int, y = a[2].as_int;
    if (x < 0 || y < 0 || x >= g->width || y >= g->height)
        return turi_errorf("grid-get: (%lld, %lld) out of bounds in %dx%d",
                           (long long)x, (long long)y, g->width, g->height);
    return turi_int(g->data[(size_t)(y * g->width + x)]);
}
static TuriValue native_grid_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 4) return turi_nil();
    TuriGridRep *g = (TuriGridRep *)(intptr_t)a[0].as_int;
    if (!g || !g->data) return turi_nil();
    int64_t x = a[1].as_int, y = a[2].as_int, v = a[3].as_int;
    if (x < 0 || y < 0 || x >= g->width || y >= g->height)
        return turi_errorf("grid-set!: (%lld, %lld) out of bounds in %dx%d",
                           (long long)x, (long long)y, g->width, g->height);
    g->data[(size_t)(y * g->width + x)] = v;
    return turi_nil();
}
static TuriValue native_grid_width(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    TuriGridRep *g = (TuriGridRep *)(intptr_t)a[0].as_int;
    return turi_int(g ? g->width : 0);
}
static TuriValue native_grid_height(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    TuriGridRep *g = (TuriGridRep *)(intptr_t)a[0].as_int;
    return turi_int(g ? g->height : 0);
}
static TuriValue native_grid_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_nil();
    TuriGridRep *g = (TuriGridRep *)(intptr_t)a[0].as_int;
    if (g) { if (g->data) free(g->data); free(g); }
    return turi_nil();
}

/* SizedBuf (stdlib/sized-buf.tur) natives.  The user-facing sized-buf-* ops are
 * thin pure-turi wrappers over these __sized-buf-*-raw #{Unsafe} inline-C
 * primitives, which operate on a { int64_t len; int64_t *data; } header (the
 * SizedBuf carrier is the int64 of that pointer).  Re-implemented over the
 * identical layout. */
typedef struct { int64_t len; int64_t *data; } TuriSizedBufRep;
static TuriSizedBufRep *sbuf_of(TuriValue v) { return (TuriSizedBufRep *)(intptr_t)v.as_int; }
static TuriValue native_sbuf_new_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t k = (n >= 1) ? a[0].as_int : 0;
    /* The compiled twin's bound (stdlib/sized-buf.tur): `k * 8` wrapped for a
     * huge k, leaving a tiny block under a huge len (security audit WP5). */
    if (k < 0 || (uint64_t)k > SIZE_MAX / sizeof(int64_t) ||
        !turi_prov_alloc_ok(env, k, sizeof(int64_t)))
        return turi_errorf("sized-buf-new: length %lld out of range", (long long)k);
    TuriSizedBufRep *b = (TuriSizedBufRep *)malloc(sizeof(*b));
    if (!b) return turi_int(0);
    b->len = k;
    b->data = k > 0 ? (int64_t *)malloc((size_t)k * sizeof(int64_t)) : NULL;
    if (k > 0 && !b->data) { free(b); return turi_error("sized-buf-new: out of memory"); }
    return turi_int((int64_t)(intptr_t)b);
}
static TuriValue native_sbuf_new_zeroed_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t k = (n >= 1) ? a[0].as_int : 0;
    if (k < 0 || (uint64_t)k > SIZE_MAX / sizeof(int64_t) ||
        !turi_prov_alloc_ok(env, k, sizeof(int64_t)))
        return turi_errorf("sized-buf-new-zeroed: length %lld out of range", (long long)k);
    TuriSizedBufRep *b = (TuriSizedBufRep *)malloc(sizeof(*b));
    if (!b) return turi_int(0);
    b->len = k;
    b->data = k > 0 ? (int64_t *)calloc((size_t)k, sizeof(int64_t)) : NULL;
    if (k > 0 && !b->data) { free(b); return turi_error("sized-buf-new-zeroed: out of memory"); }
    return turi_int((int64_t)(intptr_t)b);
}
static TuriValue native_sbuf_free_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_nil();
    TuriSizedBufRep *b = sbuf_of(a[0]);
    if (b) { if (b->data) free(b->data); free(b); }
    return turi_nil();
}
static TuriValue native_sbuf_len_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    TuriSizedBufRep *b = sbuf_of(a[0]);
    return turi_int(b ? b->len : 0);
}
static TuriValue native_sbuf_get_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    TuriSizedBufRep *b = sbuf_of(a[0]); int64_t i = a[1].as_int;
    if (b && i >= 0 && i < b->len) return turi_int(b->data[i]);
    turi_host_exit_guard(env, "sized-buf-get: index out of bounds");
    fprintf(stderr, "sized-buf-get: index out of bounds\n"); fflush(NULL); _exit(1);
    return turi_int(0);
}
static TuriValue native_sbuf_set_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 3) return turi_int(0);
    TuriSizedBufRep *b = sbuf_of(a[0]); int64_t i = a[1].as_int, v = a[2].as_int;
    if (b && i >= 0 && i < b->len) { b->data[i] = v; return a[0]; }
    turi_host_exit_guard(env, "sized-buf-set!: index out of bounds");
    fprintf(stderr, "sized-buf-set!: index out of bounds\n"); fflush(NULL); _exit(1);
    return a[0];
}
static TuriValue native_sbuf_fill_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    TuriSizedBufRep *b = sbuf_of(a[0]); int64_t v = a[1].as_int;
    if (b) for (int64_t i = 0; i < b->len; i++) b->data[i] = v;
    return a[0];
}
static TuriValue native_sbuf_copy_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    TuriSizedBufRep *d = sbuf_of(a[0]), *s = sbuf_of(a[1]);
    if (!d || !s) return a[0];
    if (d->len != s->len) {
        turi_host_exit_guard(env, "sized-buf-copy!: length mismatch");
        fprintf(stderr, "sized-buf-copy!: length mismatch (%lld vs %lld)\n",
                (long long)d->len, (long long)s->len); fflush(NULL); _exit(1);
    }
    if (d->len > 0) memcpy(d->data, s->data, (size_t)d->len * sizeof(int64_t));
    return a[0];
}
static TuriValue native_sbuf_sum_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    TuriSizedBufRep *b = sbuf_of(a[0]); int64_t s = 0;
    if (b) for (int64_t i = 0; i < b->len; i++) s += b->data[i];
    return turi_int(s);
}
static TuriValue native_sbuf_min_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    TuriSizedBufRep *b = sbuf_of(a[0]);
    if (!b || b->len == 0) { turi_host_exit_guard(env, "sized-buf-min: empty buffer"); fprintf(stderr, "sized-buf-min: empty buffer\n"); fflush(NULL); _exit(1); return turi_int(0); }
    int64_t m = b->data[0];
    for (int64_t i = 1; i < b->len; i++) if (b->data[i] < m) m = b->data[i];
    return turi_int(m);
}
static TuriValue native_sbuf_max_raw(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    TuriSizedBufRep *b = sbuf_of(a[0]);
    if (!b || b->len == 0) { turi_host_exit_guard(env, "sized-buf-max: empty buffer"); fprintf(stderr, "sized-buf-max: empty buffer\n"); fflush(NULL); _exit(1); return turi_int(0); }
    int64_t m = b->data[0];
    for (int64_t i = 1; i < b->len; i++) if (b->data[i] > m) m = b->data[i];
    return turi_int(m);
}

/* Typed numeric arrays (stdlib/numvec.tur, generated by tools/gen-numvec.py):
 * F64Vec / F32Vec / I64Vec / I32Vec / U8Vec.  Six ops per type are inline-C
 * bodies under their public names -- `<p>-new`, `-free`, `-copy`, `-len`,
 * `-ref`, `-set!` -- all over one header { int64_t len; T *data; void *raw; },
 * `data` 32-byte aligned inside the malloc block `raw`; the rest of the module
 * is Turmeric over those six.  Each native below is the twin of the C body of
 * the same name; the two must agree on layout (a compiled program and an
 * interpreted one share it) and on the panic text.  One X-macro instantiates
 * the six natives for each element type; NV_IN converts an incoming TuriValue
 * to T, NV_OUT converts T back.  native_caps.c gives each element type its own
 * handle kind (TURI_HK_F64VEC, ...), so a handle re-typed to another width is
 * refused before it is indexed at the wrong stride. */
typedef struct { int64_t len; void *data; void *raw; } TuriNumVecRep;
static TuriNumVecRep *nv_of(TuriValue v) { return (TuriNumVecRep *)(intptr_t)v.as_int; }
static double nv_dbl(TuriValue v) { return v.tag == TURI_FLOAT ? v.as_float : (double)v.as_int; }
static TuriNumVecRep *nv_alloc(int64_t n, size_t esz) {
    TuriNumVecRep *b = (TuriNumVecRep *)malloc(sizeof(*b));
    if (!b) return NULL;
    b->len = n;
    b->raw = malloc((size_t)n * esz + 32);
    if (!b->raw) { free(b); return NULL; }
    b->data = (void *)(((uintptr_t)b->raw + 31) & ~(uintptr_t)31);
    return b;
}

#define NUMVEC_NATIVES(P, CT, NV_IN, NV_OUT)                                          \
static TuriValue native_##P##_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)ud;                                                                         \
    int64_t k = (n >= 1) ? a[0].as_int : 0;                                           \
    if (k < 0 || (uint64_t)k > (SIZE_MAX - 64) / sizeof(CT) ||                        \
        !turi_prov_alloc_ok(env, k, sizeof(CT))) {                                    \
        turi_runtime_panic(env, #P "-new: length out of range");                      \
        return turi_int(0);                                                           \
    }                                                                                 \
    TuriNumVecRep *b = nv_alloc(k, sizeof(CT));                                       \
    if (!b) return turi_error(#P "-new: out of memory");                              \
    CT init = (n >= 2) ? (CT)NV_IN(a[1]) : (CT)0;                                     \
    for (int64_t i = 0; i < k; i++) ((CT *)b->data)[i] = init;                        \
    return turi_int((int64_t)(intptr_t)b);                                            \
}                                                                                     \
static TuriValue native_##P##_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)env; (void)ud;                                                              \
    if (n < 1) return turi_nil();                                                     \
    TuriNumVecRep *b = nv_of(a[0]);                                                   \
    if (b) { free(b->raw); free(b); }                                                 \
    return turi_nil();                                                                \
}                                                                                     \
static TuriValue native_##P##_len(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)env; (void)ud;                                                              \
    if (n < 1) return turi_int(0);                                                    \
    TuriNumVecRep *b = nv_of(a[0]);                                                   \
    return turi_int(b ? b->len : 0);                                                  \
}                                                                                     \
static TuriValue native_##P##_ref(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)ud;                                                                         \
    if (n < 2) return turi_int(0);                                                    \
    TuriNumVecRep *b = nv_of(a[0]); int64_t i = a[1].as_int;                          \
    if (b && i >= 0 && i < b->len) { CT x = ((CT *)b->data)[i]; return NV_OUT(x); }   \
    turi_runtime_panic(env, #P "-ref: index out of bounds");                          \
    return turi_int(0);                                                               \
}                                                                                     \
static TuriValue native_##P##_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)ud;                                                                         \
    if (n < 3) return turi_nil();                                                     \
    TuriNumVecRep *b = nv_of(a[0]); int64_t i = a[1].as_int;                          \
    if (b && i >= 0 && i < b->len) { ((CT *)b->data)[i] = (CT)NV_IN(a[2]); return turi_nil(); } \
    turi_runtime_panic(env, #P "-set!: index out of bounds");                         \
    return turi_nil();                                                                \
}                                                                                     \
static TuriValue native_##P##_copy(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)env; (void)ud;                                                              \
    if (n < 1) return turi_int(0);                                                    \
    TuriNumVecRep *v = nv_of(a[0]);                                                   \
    if (!v) return turi_int(0);                                                       \
    TuriNumVecRep *c = nv_alloc(v->len, sizeof(CT));                                  \
    if (!c) return turi_error(#P "-copy: out of memory");                             \
    if (v->len > 0) memcpy(c->data, v->data, (size_t)v->len * sizeof(CT));            \
    return turi_int((int64_t)(intptr_t)c);                                            \
}                                                                                     \
/* N2's unchecked accessors.  The compiled bodies trust the index (the loop    */ \
/* macros checked it); here they check anyway, so a wrong index in an          */ \
/* interpreted -- possibly sandboxed -- program panics instead of reading      */ \
/* past the block.  A correct program cannot tell the difference.              */ \
static TuriValue native_##P##_ref_unchecked(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)ud;                                                                         \
    if (n < 2) return turi_int(0);                                                    \
    TuriNumVecRep *b = nv_of(a[0]); int64_t i = a[1].as_int;                          \
    if (b && i >= 0 && i < b->len) { CT x = ((CT *)b->data)[i]; return NV_OUT(x); }   \
    turi_runtime_panic(env, #P "-ref-unchecked: index out of bounds");                \
    return turi_int(0);                                                               \
}                                                                                     \
static TuriValue native_##P##_set_unchecked(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)ud;                                                                         \
    if (n < 3) return turi_nil();                                                     \
    TuriNumVecRep *b = nv_of(a[0]); int64_t i = a[1].as_int;                          \
    if (b && i >= 0 && i < b->len) { ((CT *)b->data)[i] = (CT)NV_IN(a[2]); return turi_nil(); } \
    turi_runtime_panic(env, #P "-set-unchecked!: index out of bounds");               \
    return turi_nil();                                                                \
}                                                                                     \
/* N2's views (simd plan Q7).  Compiled, a view is the array's data pointer;  */ \
/* here it is the array handle itself, so the handle-kind check still applies  */ \
/* and view-ref / view-set! keep the bounds check the unchecked twins keep.    */ \
static TuriValue native_##P##_view(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)env; (void)ud;                                                              \
    return turi_int(n >= 1 ? a[0].as_int : 0);                                        \
}                                                                                     \
static TuriValue native_##P##_view_ref(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)ud;                                                                         \
    if (n < 2) return turi_int(0);                                                    \
    TuriNumVecRep *b = nv_of(a[0]); int64_t i = a[1].as_int;                          \
    if (b && i >= 0 && i < b->len) { CT x = ((CT *)b->data)[i]; return NV_OUT(x); }   \
    turi_runtime_panic(env, #P "-view-ref: index out of bounds");                     \
    return turi_int(0);                                                               \
}                                                                                     \
static TuriValue native_##P##_view_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)ud;                                                                         \
    if (n < 3) return turi_nil();                                                     \
    TuriNumVecRep *b = nv_of(a[0]); int64_t i = a[1].as_int;                          \
    if (b && i >= 0 && i < b->len) { ((CT *)b->data)[i] = (CT)NV_IN(a[2]); return turi_nil(); } \
    turi_runtime_panic(env, #P "-view-set!: index out of bounds");                    \
    return turi_nil();                                                                \
}                                                                                     \
static TuriValue native_##P##_same_len(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)ud;                                                                         \
    if (n < 2) return turi_int(0);                                                    \
    TuriNumVecRep *x = nv_of(a[0]), *y = nv_of(a[1]);                                 \
    if (x && y && x->len == y->len) return turi_int(x->len);                          \
    turi_runtime_panic(env, #P "-for: length mismatch");                              \
    return turi_int(0);                                                               \
}

#define NV_IN_DBL(v)  nv_dbl(v)
#define NV_IN_INT(v)  ((v).as_int)
#define NV_OUT_DBL(x) turi_float((double)(x))
#define NV_OUT_INT(x) turi_int((int64_t)(x))
NUMVEC_NATIVES(f64vec, double,   NV_IN_DBL, NV_OUT_DBL)
NUMVEC_NATIVES(f32vec, float,    NV_IN_DBL, NV_OUT_DBL)
NUMVEC_NATIVES(i64vec, int64_t,  NV_IN_INT, NV_OUT_INT)
NUMVEC_NATIVES(i32vec, int32_t,  NV_IN_INT, NV_OUT_INT)
NUMVEC_NATIVES(u8vec,  uint8_t,  NV_IN_INT, NV_OUT_INT)

/* The N1 kernels, generated from the stdlib bodies themselves. */
#include "numvec_kernels.inc"
/* stdlib/simd.tur's vector operations (simd plan S1), generated by
 * tools/gen-simd.py; registered for every env, like the numvec natives. */
#include "simd_natives.inc"

/* -------------------------------------------------------------------------
 * MutableMap (stdlib/mutmap.tur) -- open-addressing hash table.  The module's
 * inline-C ops loop and fat-dispatch the value comparator, which the simple
 * inline-C executor cannot run, so these natives re-implement them over the
 * exact same self-contained layout (no runtime HAMT dependency): the wrapper is
 * { void *storage } and storage is { cap, len, tomb, slots[] } with each slot
 * { tag, hash, key, value }.  Only mutmap-eq? needs the interpreter (it invokes
 * the value comparator -- a turi closure -- via turi_call).
 * ---------------------------------------------------------------------- */
enum { TUR_MM_EMPTY = 0, TUR_MM_OCCUPIED = 1, TUR_MM_DELETED = 2 };
/* mutmap-any-value-tag-lost-in-interpreter: `vtag` is the stored value's
 * TuriTag.  A value went in as its bare `as_int` word and came back as
 * turi_int, which a typed read re-tags from its static type (an ascription,
 * leaf_call_result_retag) -- but an `any` value has no static type to recover
 * from, so `(cast (mutmap-get m h k) float)` on a stored 3.75 panicked "any
 * holds int".  A TuriValue is its tag plus one 8-byte word, so the tag rides
 * in the padding after the occupancy byte: the slot keeps its size and every
 * offset, and no box is allocated or owned.  Only these natives touch the
 * slots under --interpret (the `-o` variants are rewritten to them,
 * elab_ownsig_drops.c). */
typedef struct { uint8_t tag; uint8_t vtag; int64_t hash; int64_t key; int64_t value; } TurMmSlot;
typedef struct { uint64_t cap; uint64_t len; uint64_t tomb; TurMmSlot slots[]; } TurMmStorage;
typedef struct { void *storage; } TurMmWrap;

/* The value a slot holds, with the tag it was stored under. */
static TuriValue mm_slot_val(const TurMmSlot *slot) {
    TuriValue v;
    v.tag = (TuriTag)slot->vtag;
    v.as_int = slot->value;
    return v;
}
static TurMmStorage *mm_storage(TuriValue v) {
    TurMmWrap *m = (TurMmWrap *)(intptr_t)v.as_int;
    return m ? (TurMmStorage *)m->storage : NULL;
}
static TurMmStorage *mm_alloc(uint64_t cap) {
    TurMmStorage *s = (TurMmStorage *)malloc(sizeof(*s) + cap * sizeof(TurMmSlot));
    if (!s) return NULL;
    s->cap = cap; s->len = 0; s->tomb = 0;
    for (uint64_t i = 0; i < cap; i++) {
        s->slots[i].tag = TUR_MM_EMPTY; s->slots[i].vtag = TURI_INT;
        s->slots[i].hash = 0; s->slots[i].key = 0; s->slots[i].value = 0;
    }
    return s;
}
/* turi-dropped-closures-kept-until-teardown: a mutable map keeps its values
 * in its own memory, where no sweep reads, so once one exists the sweeps stay
 * off (r7k_sweep_gate).  The R7RS libraries make none; a Scheme program
 * reaches one only through the Turmeric seam, which turns them off anyway. */
static bool g_r7k_untracked_store;
static TuriValue native_mutmap_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    TurMmStorage *s = mm_alloc(16);
    if (!s) return turi_nil();
    TurMmWrap *m = (TurMmWrap *)malloc(sizeof(*m));
    if (!m) { free(s); return turi_nil(); }
    m->storage = s;
    g_r7k_untracked_store = true;   /* r7k_sweep_gate */
    return turi_int((int64_t)(intptr_t)m);
}
static TuriValue native_mutmap_len(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    TurMmStorage *s = mm_storage(a[0]);
    return turi_int(s ? (int64_t)s->len : 0);
}
static TuriValue native_mutmap_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 4) return turi_nil();
    TurMmWrap *m = (TurMmWrap *)(intptr_t)a[0].as_int;
    if (!m) return turi_nil();
    TurMmStorage *s = (TurMmStorage *)m->storage;
    int64_t h = a[1].as_int, key = a[2].as_int, val = a[3].as_int;
    /* Resize when load factor (len + tomb) / cap >= 0.75. */
    if ((s->len + s->tomb) * 4 >= s->cap * 3) {
        TurMmStorage *ns = mm_alloc(s->cap * 2);
        if (!ns) return turi_nil();
        uint64_t mask = ns->cap - 1;
        for (uint64_t i = 0; i < s->cap; i++) {
            if (s->slots[i].tag != TUR_MM_OCCUPIED) continue;
            uint64_t idx = ((uint64_t)s->slots[i].hash) & mask;
            while (ns->slots[idx].tag == TUR_MM_OCCUPIED) idx = (idx + 1) & mask;
            ns->slots[idx] = s->slots[i];
            ns->len++;
        }
        turi_prov_forget(env, s);   /* S-5: a read-out (.storage m) is stale now */
        free(s);
        m->storage = ns;
        s = ns;
    }
    uint64_t mask = s->cap - 1;
    uint64_t idx = ((uint64_t)h) & mask;
    int64_t first_tomb = -1;
    for (;;) {
        TurMmSlot *slot = &s->slots[idx];
        if (slot->tag == TUR_MM_EMPTY) {
            TurMmSlot *dst = (first_tomb >= 0) ? &s->slots[first_tomb] : slot;
            dst->tag = TUR_MM_OCCUPIED; dst->hash = h; dst->key = key; dst->value = val;
            dst->vtag = (uint8_t)a[3].tag;
            if (first_tomb >= 0) s->tomb--;
            s->len++;
            return turi_nil();
        }
        if (slot->tag == TUR_MM_OCCUPIED && slot->hash == h && slot->key == key) {
            slot->value = val;
            slot->vtag = (uint8_t)a[3].tag;
            return turi_nil();
        }
        if (slot->tag == TUR_MM_DELETED && first_tomb < 0) first_tomb = (int64_t)idx;
        idx = (idx + 1) & mask;
    }
}
static TuriValue native_mutmap_get(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 3) return turi_int(0);
    TurMmStorage *s = mm_storage(a[0]);
    if (!s) return turi_int(0);
    int64_t h = a[1].as_int, key = a[2].as_int;
    uint64_t mask = s->cap - 1, idx = ((uint64_t)h) & mask;
    for (;;) {
        TurMmSlot *slot = &s->slots[idx];
        if (slot->tag == TUR_MM_EMPTY) return turi_int(0);
        if (slot->tag == TUR_MM_OCCUPIED && slot->hash == h && slot->key == key)
            return mm_slot_val(slot);
        idx = (idx + 1) & mask;
    }
}
static TuriValue native_mutmap_has(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 3) return turi_bool(false);
    TurMmStorage *s = mm_storage(a[0]);
    if (!s) return turi_bool(false);
    int64_t h = a[1].as_int, key = a[2].as_int;
    uint64_t mask = s->cap - 1, idx = ((uint64_t)h) & mask;
    for (;;) {
        TurMmSlot *slot = &s->slots[idx];
        if (slot->tag == TUR_MM_EMPTY) return turi_bool(false);
        if (slot->tag == TUR_MM_OCCUPIED && slot->hash == h && slot->key == key)
            return turi_bool(true);
        idx = (idx + 1) & mask;
    }
}
static TuriValue native_mutmap_delete(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 3) return turi_bool(false);
    TurMmStorage *s = mm_storage(a[0]);
    if (!s) return turi_bool(false);
    int64_t h = a[1].as_int, key = a[2].as_int;
    uint64_t mask = s->cap - 1, idx = ((uint64_t)h) & mask;
    for (;;) {
        TurMmSlot *slot = &s->slots[idx];
        if (slot->tag == TUR_MM_EMPTY) return turi_bool(false);
        if (slot->tag == TUR_MM_OCCUPIED && slot->hash == h && slot->key == key) {
            slot->tag = TUR_MM_DELETED; slot->hash = 0; slot->key = 0; slot->value = 0;
            slot->vtag = TURI_INT;
            s->len--; s->tomb++;
            return turi_bool(true);
        }
        idx = (idx + 1) & mask;
    }
}
/* mutmap-cap / mutmap-slot-* -- the slot-iteration accessors the pure-Turmeric
 * `mutmap-eq-loop` (stdlib/mutmap.tur) walks.  They replace the old inline-C
 * `mutmap-eq-storage?` carrier core: equality is now expressed in Turmeric over
 * these reads plus mutmap-has?/mutmap-get, and the value comparator (a turi
 * closure) is invoked directly by the interpreted loop -- no native needs to
 * call back into a comparator.  Each is a single bounds-checked field read. */
static TuriValue native_mutmap_cap(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    TurMmStorage *s = mm_storage(a[0]);
    return turi_int(s ? (int64_t)s->cap : 0);
}
static TuriValue native_mutmap_slot_occupied(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_bool(false);
    TurMmStorage *s = mm_storage(a[0]);
    if (!s) return turi_bool(false);
    int64_t i = a[1].as_int;
    if (i < 0 || (uint64_t)i >= s->cap) return turi_bool(false);
    return turi_bool(s->slots[i].tag == TUR_MM_OCCUPIED);
}
static TuriValue native_mutmap_slot_hash(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    TurMmStorage *s = mm_storage(a[0]);
    if (!s) return turi_int(0);
    int64_t i = a[1].as_int;
    if (i < 0 || (uint64_t)i >= s->cap) return turi_int(0);
    return turi_int(s->slots[i].hash);
}
static TuriValue native_mutmap_slot_key(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    TurMmStorage *s = mm_storage(a[0]);
    if (!s) return turi_int(0);
    int64_t i = a[1].as_int;
    if (i < 0 || (uint64_t)i >= s->cap) return turi_int(0);
    return turi_int(s->slots[i].key);
}
static TuriValue native_mutmap_slot_value(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    TurMmStorage *s = mm_storage(a[0]);
    if (!s) return turi_int(0);
    int64_t i = a[1].as_int;
    if (i < 0 || (uint64_t)i >= s->cap) return turi_int(0);
    return mm_slot_val(&s->slots[i]);
}
/* mutmap-storage-field__ -- read the raw `storage` pointer out of a carrier
 * MutableMap wrapper (the inline-C bridge the public mutmap-eq? uses to feed
 * the by-value storage core).  The interpreter holds the wrapper as a TURI_INT
 * pointer to { void *storage }; return word 0 as a TURI_INT ptr<void>. */
static TuriValue native_mutmap_storage_field(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || a[0].tag != TURI_INT || a[0].as_int == 0) return turi_int(0);
    TurMmWrap *m = (TurMmWrap *)(intptr_t)a[0].as_int;
    return turi_int((int64_t)(intptr_t)m->storage);
}
/* mutmap-eq-storage? -- structural equality over two raw storage pointers,
 * invoking the value comparator (a turi closure) via turi_call.  Native
 * override for the inline-C core that the public mutmap-eq? wrapper delegates
 * to (the Eq[MutableMap] instance walks the pure-Turmeric mutmap-eq-loop
 * instead, so it never reaches this native). */
static TuriValue native_mutmap_eq_storage(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 3) return turi_bool(false);
    TurMmStorage *sa = (TurMmStorage *)(intptr_t)a[0].as_int;
    TurMmStorage *sb = (TurMmStorage *)(intptr_t)a[1].as_int;
    TuriValue cmp = a[2];
    if (!sa || !sb || sa->len != sb->len) return turi_bool(false);
    for (uint64_t i = 0; i < sa->cap; i++) {
        if (sa->slots[i].tag != TUR_MM_OCCUPIED) continue;
        int64_t h = sa->slots[i].hash, k = sa->slots[i].key;
        uint64_t mask = sb->cap - 1, idx = ((uint64_t)h) & mask;
        const TurMmSlot *found = NULL;
        for (;;) {
            TurMmSlot *slot = &sb->slots[idx];
            if (slot->tag == TUR_MM_EMPTY) break;
            if (slot->tag == TUR_MM_OCCUPIED && slot->hash == h && slot->key == k) {
                found = slot; break;
            }
            idx = (idx + 1) & mask;
        }
        if (!found) return turi_bool(false);
        TuriValue cargs[2];
        cargs[0] = mm_slot_val(&sa->slots[i]);
        cargs[1] = mm_slot_val(found);
        TuriValue rv = turi_call(env, cmp, cargs, 2);
        if (turi_is_error(rv) || env->throwing) return rv;  /* propagate callback error */
        if (!(rv.tag == TURI_BOOL ? rv.as_bool : rv.as_int != 0)) return turi_bool(false);
    }
    return turi_bool(true);
}
static TuriValue native_mutmap_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || a[0].tag != TURI_INT || a[0].as_int == 0) return turi_nil();
    TurMmWrap *m = (TurMmWrap *)(intptr_t)a[0].as_int;
    turi_prov_forget(env, m->storage);   /* S-5: the FREE row forgets only m */
    if (m->storage) free(m->storage);
    free(m);
    return turi_nil();
}

/* nil-value: return 0 (empty list sentinel) */
static TuriValue native_nil_value(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_int(0);
}
/* cons: allocate a new cons cell {value, next} and return pointer as int64 */
static TuriValue native_cons(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t value = (n > 0) ? a[0].as_int : 0;
    int64_t next  = (n > 1) ? a[1].as_int : 0;
    int64_t *cell = (int64_t *)malloc(2 * sizeof(int64_t));
    if (!cell) return turi_nil();
    cell[0] = value; cell[1] = next;
    return turi_int((int64_t)(intptr_t)cell);
}
/* tail: return the next pointer field of the first cons cell.  Handles both the
 * interpreter struct representation (tcons -> make-struct Cons; tail is field 1)
 * and the carrier { head, tail } box (untyped cons surface). */
static TuriValue native_list_tail(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    if (a[0].tag == TURI_STRUCT) {
        bool f = false; TuriValue t = turi_struct_field(a[0], 1, &f);
        return f ? t : turi_int(0);
    }
    if (a[0].as_int == 0) return turi_int(0);
    int64_t *cell = (int64_t *)(intptr_t)a[0].as_int;
    return turi_int(cell[1]);
}
/* list-nil?: true if the cons-cell pointer is 0 (empty list) */
static TuriValue native_list_nil_pred(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    TuriValue rv = {0}; rv.tag = TURI_BOOL;
    rv.as_bool = (n == 0 || a[0].as_int == 0);
    return rv;
}
/* head: return the value field of the first cons cell.  Handles both the
 * interpreter struct representation (tcons -> make-struct Cons; head is field 0,
 * which may carry any TuriValue) and the carrier { head, tail } box. */
static TuriValue native_list_head(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_nil();
    if (a[0].tag == TURI_STRUCT) {
        bool f = false; TuriValue h = turi_struct_field(a[0], 0, &f);
        return f ? h : turi_nil();
    }
    if (a[0].as_int == 0) return turi_nil();
    int64_t *cell = (int64_t *)(intptr_t)a[0].as_int;
    return turi_int(cell[0]);
}
/* cstr->parse-int: parse a raw int (cstr pointer as int64) to int64 */
static TuriValue native_cstr_parse_int(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    const char *s = (const char *)(intptr_t)a[0].as_int;
    return turi_int(s ? (int64_t)atoll(s) : 0);
}
/* bit-shr: logical (unsigned) right shift */
static TuriValue native_bit_shr(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    return turi_int((int64_t)((uint64_t)a[0].as_int >> (unsigned)a[1].as_int));
}
/* bit-xor: bitwise XOR of two integers */
static TuriValue native_bit_xor(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_int(0);
    return turi_int(a[0].as_int ^ a[1].as_int);
}
/* println-float: print float with given decimal places */
static TuriValue native_println_float(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0) ? (a[0].tag == TURI_FLOAT ? a[0].as_float : (double)a[0].as_int) : 0.0;
    int d = (n > 1) ? (int)a[1].as_int : 6;
    if (d < 0) d = 0;
    if (d > 17) d = 17;
    printf("%.*f\n", d, x);
    return turi_nil();
}
/* r7rs-lang-plan R2: the three newline-free write primitives the R7RS prelude
 * builds `display`/`write`/`newline` on (stdlib/r7rs/prelude.tur declares
 * them as inline C; these are their interpreter twins). */
static const char *r7rs_arg_cstr(TuriValue *a, uint32_t n, uint32_t i) {
    return (i < n && a[i].tag == TURI_CSTR && a[i].as_cstr) ? a[i].as_cstr : "";
}
static int64_t r7rs_arg_int(TuriValue *a, uint32_t n, uint32_t i) {
    if (i >= n) return 0;
    return a[i].tag == TURI_FLOAT ? (int64_t)a[i].as_float : a[i].as_int;
}
/* r7rs-lang-plan R8: twins of the port and printer primitives in
 * stdlib/r7rs/prelude.tur's R8 section.  Keep them equal.  An R7rsIo /
 * R7rsIdTab handle rides as a TURI_INT carrying the pointer. */
typedef struct { unsigned char *p; size_t n, cap, pos; FILE *f; int std; TuriCollBuf *trk; } r7rs_io;
typedef struct { uintptr_t *k; int64_t *v; size_t cap, cnt; } r7rs_idtab;
static r7rs_io *r7rs_arg_io(TuriValue *a, uint32_t n, uint32_t i) {
    return (r7rs_io *)(intptr_t)r7rs_arg_int(a, n, i);
}
static TuriValue r7rs_ptr_val(void *p) { return turi_int((int64_t)(intptr_t)p); }
static void r7rs_io_reserve(r7rs_io *b, size_t extra) {
    if (b->n + extra + 1 <= b->cap) return;
    size_t c = b->cap ? b->cap : 64;
    while (b->n + extra + 1 > c) c *= 2;
    b->p = (unsigned char *)realloc(b->p, c); b->cap = c;
}
/* turi-r7rs-strings-and-ports-kept-until-teardown: a port the program made is
 * a collection box, so the pool sweep frees a dropped one (and closes its
 * file), and turi_env_free frees what is left.  Its scan is empty and
 * complete: a port holds bytes, never a value.  The three standard ports are
 * process-global and stay untracked. */
static void r7rs_io_destroy(void *box) {
    r7rs_io *b = (r7rs_io *)box;
    if (b->f) fclose(b->f);
    free(b->p);
    free(b);
}
static bool r7rs_io_scan(void *box, TuriCollBufMarkFn mark, void *ctx) {
    (void)box; (void)mark; (void)ctx;
    return true;
}
static r7rs_io *r7rs_io_alloc(TuriEnv *env) {
    r7rs_io *b = (r7rs_io *)calloc(1, sizeof(r7rs_io));
    if (b) b->trk = turi_env_track_collection(env, b, r7rs_io_destroy, r7rs_io_scan);
    return b;
}
static TuriValue native_r7rs_io_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)a; (void)n; (void)ud;
    return r7rs_ptr_val(r7rs_io_alloc(env));
}
/* The three standard-port buffers, process-global.  r7rs-io-std__ hands them
 * out, and the R7RS prelude takes them while it loads -- before a macro env
 * drops its capabilities, so they are not in its provenance registry. */
static r7rs_io g_r7rs_std[3];
static r7rs_io *r7rs_std_buf(int64_t k) {
    static int init = 0;
    if (!init) {
        init = 1;
        g_r7rs_std[0].f = stdin; g_r7rs_std[1].f = stdout; g_r7rs_std[2].f = stderr;
        g_r7rs_std[0].std = g_r7rs_std[1].std = g_r7rs_std[2].std = 1;
    }
    return &g_r7rs_std[k < 0 || k > 2 ? 1 : k];
}
static TuriValue native_r7rs_io_std(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return r7rs_ptr_val(r7rs_std_buf(r7rs_arg_int(a, n, 0)));
}
void turi_r7rs_std_ports_prov(TuriEnv *env, bool live) {
    for (int k = 0; k < 3; k++) {
        r7rs_io *b = r7rs_std_buf(k);
        if (live) turi_prov_register(env, TURI_HK_R7IO, b);
        else      turi_prov_forget(env, b);
    }
}
static TuriValue native_r7rs_io_open(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    r7rs_io *b = r7rs_io_alloc(env);
    if (!b) return r7rs_ptr_val(NULL);
    b->f = fopen(r7rs_arg_cstr(a, n, 0), r7rs_arg_cstr(a, n, 1));
    return r7rs_ptr_val(b);
}
static TuriValue native_r7rs_io_ok(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_bool(r7rs_arg_io(a, n, 0)->f != NULL);
}
/* r7rs-io-ready?__: the prelude's twin (stdlib/r7rs/prelude.tur) -- would a
 * read not block now?  A buffered byte, a string/bytevector buffer, a FILE
 * at eof, or a descriptor with input (zero-timeout poll). */
static TuriValue native_r7rs_io_ready(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_io *b = r7rs_arg_io(a, n, 0);
    if (b->pos < b->n) return turi_bool(true);
    if (!b->f) return turi_bool(true);
    if (feof(b->f)) return turi_bool(true);
#if defined(_WIN32)
    return turi_bool(true);
#else
    struct pollfd pd; pd.fd = fileno(b->f); pd.events = POLLIN; pd.revents = 0;
    int r = poll(&pd, 1, 0);
    if (r < 0) return turi_bool(true);
    return turi_bool(r > 0);
#endif
}
static TuriValue native_r7rs_io_add(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_io *b = r7rs_arg_io(a, n, 0);
    const char *s = r7rs_arg_cstr(a, n, 1);
    size_t l = strlen(s);
    if (b->f) { if (b->f == stderr) fflush(stdout); fwrite(s, 1, l, b->f); return turi_nil(); }
    r7rs_io_reserve(b, l);
    memcpy(b->p + b->n, s, l); b->n += l;
    return turi_nil();
}
static TuriValue native_r7rs_io_add_byte(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_io *b = r7rs_arg_io(a, n, 0);
    int64_t x = r7rs_arg_int(a, n, 1);
    if (b->f) { if (b->f == stderr) fflush(stdout); fputc((int)(x & 0xFF), b->f); return turi_nil(); }
    r7rs_io_reserve(b, 1);
    b->p[b->n++] = (unsigned char)(x & 0xFF);
    return turi_nil();
}
static TuriValue native_r7rs_io_peek(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_io *b = r7rs_arg_io(a, n, 0);
    int64_t k = r7rs_arg_int(a, n, 1);
    if (b->f && b->pos == b->n) b->pos = b->n = 0;
    while (b->pos + (size_t)k >= b->n) {
        if (!b->f) return turi_int(-1);
        if (b->f == stdin) fflush(stdout);
        int c = fgetc(b->f);
        if (c == EOF) return turi_int(-1);
        r7rs_io_reserve(b, 1);
        b->p[b->n++] = (unsigned char)c;
    }
    return turi_int((int64_t)b->p[b->pos + (size_t)k]);
}
static TuriValue native_r7rs_io_skip(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_io *b = r7rs_arg_io(a, n, 0);
    b->pos += (size_t)r7rs_arg_int(a, n, 1);
    if (b->pos > b->n) b->pos = b->n;
    return turi_nil();
}
static TuriValue native_r7rs_io_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_io *b = r7rs_arg_io(a, n, 0);
    char *r = (char *)malloc(b->n + 1);
    if (b->n) memcpy(r, b->p, b->n);
    r[b->n] = 0;
    return turi_cstr(r);
}
static TuriValue native_r7rs_io_len(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int((int64_t)r7rs_arg_io(a, n, 0)->n);
}
static TuriValue native_r7rs_io_byte_ref(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_io *b = r7rs_arg_io(a, n, 0);
    int64_t i = r7rs_arg_int(a, n, 1);
    /* The index was unchecked, and a fresh buffer's p is NULL. */
    if (!b || !b->p || i < 0 || (uint64_t)i >= b->n)
        return turi_error("r7rs-io-byte-ref__: index out of range");
    return turi_int((int64_t)b->p[i]);
}
static TuriValue native_r7rs_io_flush(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_io *b = r7rs_arg_io(a, n, 0);
    if (b->f) fflush(b->f);
    return turi_nil();
}
static TuriValue native_r7rs_io_close(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_io *b = r7rs_arg_io(a, n, 0);
    if (b->std) { if (b->f) fflush(b->f); return turi_nil(); }
    if (b->f) { fclose(b->f); b->f = NULL; }
    b->pos = b->n;
    return turi_nil();
}
static TuriValue native_r7rs_io_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_io *b = r7rs_arg_io(a, n, 0);
    if (b->std || b->f) return turi_nil();
    turi_env_untrack_collection(b->trk);
    free(b->p); free(b);
    return turi_nil();
}
static size_t r7rs_idtab_slot(uintptr_t key, size_t cap) {
    return (size_t)(((key >> 4) ^ (key >> 13)) & (cap - 1));
}
/* r7rs-cstr-free__ (T8) -- release a scratch string the prelude made and no
 * value holds; the twin of the prelude's inline C.  turi_cstr wraps the
 * pointer without copying, so this is the native's own malloc. */
static TuriValue native_r7rs_cstr_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].tag != TURI_CSTR || !a[0].as_cstr) return turi_nil();
    /* S-5: the same rule as cstr-free -- a provenance-tracked env frees only
     * an OWNED_CSTR; a literal (interned in the symbol arena) or a static
     * diagnostic string was never malloc'd, and a freed string the caller
     * still holds tagged is a use-after-free. */
    void *p = (void *)a[0].as_cstr;
    if (env->provenance_on) {
        if (!turi_prov_check(env, TURI_HK_OWNED_CSTR, p)) return turi_nil();
        turi_prov_forget(env, p);
    }
    free(p);
    return turi_nil();
}
static TuriValue native_r7rs_idtab_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    r7rs_idtab *t = (r7rs_idtab *)calloc(1, sizeof(r7rs_idtab));
    t->cap = 16;
    t->k = (uintptr_t *)calloc(t->cap, sizeof(uintptr_t));
    t->v = (int64_t *)calloc(t->cap, sizeof(int64_t));
    return r7rs_ptr_val(t);
}
static TuriValue native_r7rs_idtab_get(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_idtab *t = (r7rs_idtab *)(intptr_t)r7rs_arg_int(a, n, 0);
    uintptr_t key = n > 1 ? (uintptr_t)turi_any_identity_payload(a[1]).as_int : 0;
    size_t i = r7rs_idtab_slot(key, t->cap);
    while (t->k[i]) { if (t->k[i] == key) return turi_int(t->v[i]); i = (i + 1) & (t->cap - 1); }
    return turi_int(-2);
}
static TuriValue native_r7rs_idtab_put(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_idtab *t = (r7rs_idtab *)(intptr_t)r7rs_arg_int(a, n, 0);
    uintptr_t key = n > 1 ? (uintptr_t)turi_any_identity_payload(a[1]).as_int : 0;
    int64_t v = r7rs_arg_int(a, n, 2);
    if ((t->cnt + 1) * 2 > t->cap) {
        size_t oc = t->cap, nc = oc * 2;
        uintptr_t *ok = t->k; int64_t *ov = t->v;
        t->k = (uintptr_t *)calloc(nc, sizeof(uintptr_t));
        t->v = (int64_t *)calloc(nc, sizeof(int64_t));
        t->cap = nc;
        for (size_t j = 0; j < oc; j++) if (ok[j]) {
            size_t q = r7rs_idtab_slot(ok[j], nc);
            while (t->k[q]) q = (q + 1) & (nc - 1);
            t->k[q] = ok[j]; t->v[q] = ov[j];
        }
        free(ok); free(ov);
    }
    size_t i = r7rs_idtab_slot(key, t->cap);
    while (t->k[i] && t->k[i] != key) i = (i + 1) & (t->cap - 1);
    if (!t->k[i]) { t->k[i] = key; t->cnt++; }
    t->v[i] = v;
    return turi_nil();
}
static TuriValue native_r7rs_idtab_count(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int((int64_t)((r7rs_idtab *)(intptr_t)r7rs_arg_int(a, n, 0))->cnt);
}
static TuriValue native_r7rs_idtab_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    r7rs_idtab *t = (r7rs_idtab *)(intptr_t)r7rs_arg_int(a, n, 0);
    free(t->k); free(t->v); free(t);
    return turi_nil();
}
static TuriValue native_r7rs_escape_string(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s = r7rs_arg_cstr(a, n, 0);
    char *r = (char *)malloc(strlen(s) * 6 + 3), *o = r;
    *o++ = '"';
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"': *o++ = '\\'; *o++ = '"'; break;
        case '\\': *o++ = '\\'; *o++ = '\\'; break;
        case 7: *o++ = '\\'; *o++ = 'a'; break;
        case 8: *o++ = '\\'; *o++ = 'b'; break;
        case 9: *o++ = '\\'; *o++ = 't'; break;
        case 10: *o++ = '\\'; *o++ = 'n'; break;
        case 13: *o++ = '\\'; *o++ = 'r'; break;
        default:
            if (*p < 32 || *p == 127) o += sprintf(o, "\\x%x;", (unsigned)*p);
            else *o++ = (char)*p;
        }
    }
    *o++ = '"'; *o = 0;
    return turi_cstr(r);
}
static TuriValue native_r7rs_symbol_plain(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s = r7rs_arg_cstr(a, n, 0);
    if (!*s || (s[0] == '.' && !s[1]) || s[0] == '#') return turi_bool(false);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p <= 32 || *p == 127 || strchr("()[]{}\"';`,|", *p)) return turi_bool(false);
    /* R10: a backslash reads as an escape, and a name spelled like a
     * number's sign-led forms -- `+i`, `-i`, `+inf.0...`, `-nan.0...` in any
     * case -- reads as (or begins) a number in other readers, so both are
     * written with bars (chibi's suite: '|+i|, '|\\123|, '|+NaN.0abc|). */
    if (strchr(s, '\\')) return turi_bool(false);
    if ((s[0] == '+' || s[0] == '-') && s[1]) {
        char lo[6] = {0};
        for (int i = 0; i < 5 && s[1 + i]; i++) lo[i] = (char)((s[1 + i] >= 'A' && s[1 + i] <= 'Z') ? s[1 + i] + 32 : s[1 + i]);
        if (!strcmp(lo, "i") || !strncmp(lo, "inf.", 4) || !strncmp(lo, "nan.", 4)) return turi_bool(false);
    }
    return turi_bool(true);
}
static TuriValue native_r7rs_bar_symbol(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s = r7rs_arg_cstr(a, n, 0);
    char *r = (char *)malloc(strlen(s) * 6 + 3), *o = r;
    *o++ = '|';
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '|' || *p == '\\') { *o++ = '\\'; *o++ = (char)*p; }
        else if (*p < 32 || *p == 127) o += sprintf(o, "\\x%x;", (unsigned)*p);
        else *o++ = (char)*p;
    }
    *o++ = '|'; *o = 0;
    return turi_cstr(r);
}
/* r7rs-lang-plan R7: twins of the on-demand libraries' inline C --
 * stdlib/r7rs/time.tur, process-context.tur, file.tur.  Keep them equal. */
static TuriValue native_r7rs_current_second(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return turi_float((double)ts.tv_sec + (double)ts.tv_nsec / 1e9);
}
static TuriValue native_r7rs_current_jiffy(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return turi_int((int64_t)ts.tv_sec * 1000000 + (int64_t)(ts.tv_nsec / 1000));
}
static TuriValue native_r7rs_args_head(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_cstr("");
    return turi_cstr((const char *)(intptr_t)((int64_t *)(intptr_t)a[0].as_int)[0]);
}
static TuriValue native_r7rs_args_tail(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || a[0].as_int == 0) return turi_int(0);
    return turi_int(((int64_t *)(intptr_t)a[0].as_int)[1]);
}
static TuriValue native_r7rs_getenv_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_bool(getenv(r7rs_arg_cstr(a, n, 0)) != NULL);
}
static TuriValue native_r7rs_getenv(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *v = getenv(r7rs_arg_cstr(a, n, 0));
    return turi_cstr(v ? v : "");
}
extern char **environ;
static TuriValue native_r7rs_environ_count(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    int64_t k = 0;
    while (environ[k]) k++;
    return turi_int(k);
}
static TuriValue native_r7rs_environ_name(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *e = environ[r7rs_arg_int(a, n, 0)], *eq = strchr(e, '=');
    size_t len = eq ? (size_t)(eq - e) : strlen(e);
    char *r = (char *)malloc(len + 1);
    memcpy(r, e, len); r[len] = 0;
    return turi_cstr(r);
}
static TuriValue native_r7rs_environ_value(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *eq = strchr(environ[r7rs_arg_int(a, n, 0)], '=');
    return turi_cstr(eq ? eq + 1 : "");
}
static TuriValue native_r7rs_file_exists(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    struct stat st;
    return turi_bool(stat(r7rs_arg_cstr(a, n, 0), &st) == 0);
}
static TuriValue native_r7rs_unlink(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_bool(unlink(r7rs_arg_cstr(a, n, 0)) == 0);
}
static TuriValue native_r7rs_exit(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    fflush(stdout);
    fflush(stderr);
    exit((int)r7rs_arg_int(a, n, 0));
}

/* r7rs-lang-plan T5: twins of the prelude's re-entrant call/cc
 * (stdlib/r7rs/prelude.tur, r7rs-cont-capture__ and friends).  The same
 * copying technique: a capture copies the C stack from here to the thread's
 * stack base -- every interpreter frame between the call/cc and the base --
 * and saves the evaluator's off-stack control state (eval.c,
 * turi_cont_state_capture); a re-entry copies the stack back, jumps into the
 * capture, and puts the state back.  Keep the stack helpers equal to the
 * prelude's (r7k_*). */
#if defined(__SANITIZE_ADDRESS__)
#  define R7K_ASAN 1
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define R7K_ASAN 1
#  endif
#endif
#ifdef R7K_ASAN
void __asan_unpoison_memory_region(void const volatile *addr, size_t size);
#  define R7K_NOASAN __attribute__((no_sanitize_address))
#else
#  define R7K_NOASAN
#endif
#if defined(__GLIBC__)
extern int pthread_getattr_np(pthread_t, pthread_attr_t *);
#endif
/* r7rs-reentrant-callcc-not-on-windows: the jump into a continuation must not
 * unwind.  win64 `longjmp` is an SEH unwind that walks every frame between it
 * and its setjmp, and a re-entry jumps from below a stack image it has just
 * copied back, so those frames are not the ones that called it.  GCC's
 * __builtin_setjmp/_longjmp unwind nothing -- the prelude's R7K_SETJMP makes
 * the same choice.  __builtin_longjmp may not share a function with its
 * __builtin_setjmp, hence r7k_longjmp. */
#if defined(_WIN32) && (defined(__GNUC__) || defined(__clang__))
typedef void *r7k_jmp_buf[5];
#  define R7K_SETJMP(b)  __builtin_setjmp(b)
#  define R7K_LONGJMP(b) __builtin_longjmp((b), 1)
#else
typedef jmp_buf r7k_jmp_buf;
#  define R7K_SETJMP(b)  setjmp(b)
#  define R7K_LONGJMP(b) longjmp((b), 1)
#endif
__attribute__((noinline, noreturn))
static void r7k_longjmp(r7k_jmp_buf jb) {
    R7K_LONGJMP(jb);
}
typedef struct R7kCont {
    r7k_jmp_buf    jb;
    unsigned char *lo, *img;     /* img: the whole image, or NULL for a delta */
    size_t         n;
    TuriContState *state;
    /* r7rs-callcc-memory-never-freed: a DELTA image -- the words at d_idx that
     * differ from `key`'s whole image of the same stack range. */
    struct R7kCont *key;
    uint32_t       *d_idx;
    uintptr_t      *d_val;
    size_t          n_d;
    /* The thread that captured it (r7rs-cont-here?__): the image is a copy of
     * that thread's stack.  turi starts no threads of its own today; this
     * keeps the interpreter's answer the compiled prelude's. */
    pthread_t       owner;
    /* The stack address the image runs up to (r7k_snapshot's `base`): the
     * top-level form's mark, or outside any form the outermost interpreter
     * frame (the thread's stack base only when no entry frame is set). */
    unsigned char  *base;
    /* The base is the outermost interpreter frame (a capture outside every
     * form's prompt), so a restore needs that same frame live. */
    bool            entry_bound;
    /* r7rs-callcc-memory-never-freed: the handle the program holds (see the
     * handle table below), how many live deltas are taken against this
     * image, and whether its own continuation was reclaimed -- a whole image
     * outlives its continuation while it is a delta's key or a range's
     * current keyframe. */
    int64_t         handle;
    uint32_t        epoch;      /* turi_cont_epoch just after its pin */
    uint32_t        key_refs;
    bool            dead;
    /* r7rs-eval-continuation-reentry-across-bridge: the `(scheme eval)`
     * evaluator's side of this capture (r7rs_embed.c) -- what its frames in
     * the image need back on a re-entry.  NULL before the first eval. */
    void           *embed;
} R7kCont;
/* r7rs-callcc-memory-never-freed: images are kept small.  Consecutive
 * captures of one stack range differ in about one word in eighty (a
 * generator's two captures per step, measured: 98.8% of words equal to the
 * previous capture at the same address), so an image is kept as the words
 * that differ from a KEYFRAME -- the latest whole image of the same range --
 * and a restore copies the keyframe back and patches them.  A delta is always
 * against a whole image, never another delta, and a whole image stays while
 * a delta needs it (key_refs) or it is a range's keyframe here.  A capture
 * that differs in more than an eighth of its words becomes the range's new
 * keyframe.  Images are freed by the sweep below once nothing can reach
 * their continuation. */
#define R7K_KEYS 8
static _Thread_local R7kCont *r7k_keys[R7K_KEYS];
static _Thread_local unsigned r7k_keys_next;
static R7kCont *r7k_key_find(const unsigned char *lo, size_t n) {
    for (unsigned i = 0; i < R7K_KEYS; i++)
        if (r7k_keys[i] && r7k_keys[i]->lo == lo && r7k_keys[i]->n == n) return r7k_keys[i];
    return NULL;
}
/* Free a reclaimed whole image once nothing needs it as a key. */
static void r7k_key_release(R7kCont *k) {
    if (!k->dead || k->key_refs) return;
    for (unsigned i = 0; i < R7K_KEYS; i++)
        if (r7k_keys[i] == k) return;
    free(k->img);
    free(k);
}
static void r7k_key_put(R7kCont *c) {
    unsigned at = R7K_KEYS;
    for (unsigned i = 0; i < R7K_KEYS; i++)
        if (r7k_keys[i] && r7k_keys[i]->lo == c->lo && r7k_keys[i]->n == c->n) { at = i; break; }
    if (at == R7K_KEYS) at = r7k_keys_next++ % R7K_KEYS;
    R7kCont *old = r7k_keys[at];
    r7k_keys[at] = c;
    if (old && old != c) r7k_key_release(old);
}
static _Thread_local unsigned char *r7k_base_tls;
/* turi_cont_entry_enter (eval.h): the outermost interpreter frame on this
 * thread, the bound of an image taken outside every form's prompt. */
static _Thread_local unsigned char *g_r7k_entry_base;
void *turi_cont_entry_enter(void *frame) {
    void *prev = g_r7k_entry_base;
    if (!prev) g_r7k_entry_base = (unsigned char *)frame;
    return prev;
}
void turi_cont_entry_leave(void *prev) {
    if (!prev) g_r7k_entry_base = NULL;
}
/* r7rs-toplevel-reentry-reruns-forms: the top of the current top-level
 * form's frames (r7rs-toplevel__ below sets it), which bounds a capture in
 * place of the thread's stack base.  See the prelude's twin. */
static _Thread_local unsigned char *g_r7k_form_base;
static unsigned char *r7k_stack_base(void) {
    if (r7k_base_tls) return r7k_base_tls;
#if defined(__GLIBC__)
    pthread_attr_t a; void *addr = 0; size_t sz = 0;
    if (pthread_getattr_np(pthread_self(), &a) == 0) {
        if (pthread_attr_getstack(&a, &addr, &sz) == 0 && addr)
            r7k_base_tls = (unsigned char *)addr + sz;
        pthread_attr_destroy(&a);
    }
#elif defined(__APPLE__)
    r7k_base_tls = (unsigned char *)pthread_get_stackaddr_np(pthread_self());
#elif defined(_WIN32) && defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    /* The TEB's NT_TIB.StackBase, at gs:[0x08] on win64 -- the prelude reads
     * it the same way. */
    unsigned char *b;
    __asm__ ("movq %%gs:0x08, %0" : "=r"(b));
    r7k_base_tls = b;
#endif
    return r7k_base_tls;
}
__attribute__((noinline)) R7K_NOASAN
static void r7k_copy(unsigned char *dst, const unsigned char *src, size_t n) {
    volatile uintptr_t *d = (volatile uintptr_t *)dst;
    const volatile uintptr_t *s = (const volatile uintptr_t *)src;
    for (size_t i = 0; i < n / sizeof(uintptr_t); i++) d[i] = s[i];
}
/* The words of the live range [lo, lo + nw words) that differ from `key`,
 * at most `cap` of them; returns how many, or cap + 1 if there are more.
 * Reads the live stack, so no sanitizer and no inlining, as r7k_copy. */
__attribute__((noinline)) R7K_NOASAN
static size_t r7k_diff(const unsigned char *key, const unsigned char *lo, size_t nw,
                       uint32_t *idx, uintptr_t *val, size_t cap) {
    const volatile uintptr_t *k = (const volatile uintptr_t *)key;
    const volatile uintptr_t *s = (const volatile uintptr_t *)lo;
    size_t nd = 0;
    for (size_t i = 0; i < nw; i++) {
        uintptr_t w = s[i];
        if (w == k[i]) continue;
        if (nd == cap) return cap + 1;
        idx[nd] = (uint32_t)i; val[nd] = w; nd++;
    }
    return nd;
}
/* Write a delta's words over the stack range a keyframe was just copied to. */
__attribute__((noinline)) R7K_NOASAN
static void r7k_patch(unsigned char *lo, const uint32_t *idx, const uintptr_t *val, size_t nd) {
    volatile uintptr_t *d = (volatile uintptr_t *)lo;
    for (size_t i = 0; i < nd; i++) d[idx[i]] = val[i];
}
static int r7k_snapshot(R7kCont *c, unsigned char *mark) {
    /* No image without a stack base, whatever the form base says -- call/cc
     * is the escape wherever r7k_stack_base finds none. */
    unsigned char *sb = r7k_stack_base();
    if (!sb) return 0;
    /* Inside a top-level form: up to its mark.  Outside every form (a
     * top-level `define`'s value, which runs under no prompt): up to the
     * outermost interpreter frame, never the thread's stack base -- on a
     * pthread that lies above the thread's static TLS and control block,
     * which a restore would then overwrite with the capture's stale copy
     * (turi-callcc-frame-reclaim-check-fails-in-ci: ASan's allocator state
     * among them, which crashed it in its stack depot on CI's runners).
     * The stack base stays the last resort, for an embedder that entered by
     * a path that sets no entry frame. */
    unsigned char *base = (g_r7k_form_base && g_r7k_form_base > mark)  ? g_r7k_form_base
                        : (g_r7k_entry_base && g_r7k_entry_base > mark) ? g_r7k_entry_base
                        : sb;
    unsigned char *lo = (unsigned char *)(((uintptr_t)mark - 64) & ~(uintptr_t)15);
    if (!base || base <= lo) return 0;
    c->lo  = lo;
    c->n   = (size_t)(base - lo) & ~(sizeof(uintptr_t) - 1);
    c->base = base;
    c->entry_bound = base == g_r7k_entry_base && base != g_r7k_form_base;
    R7kCont *key = r7k_key_find(lo, c->n);
    if (key && c->n / sizeof(uintptr_t) <= UINT32_MAX) {
        size_t nw = c->n / sizeof(uintptr_t), cap = nw / 8;
        uint32_t  *idx = (uint32_t *)malloc((cap ? cap : 1) * sizeof(uint32_t));
        uintptr_t *val = (uintptr_t *)malloc((cap ? cap : 1) * sizeof(uintptr_t));
        size_t nd = (idx && val) ? r7k_diff(key->img, lo, nw, idx, val, cap) : cap + 1;
        if (nd <= cap) {
            c->key   = key;
            key->key_refs++;
            c->n_d   = nd;
            c->d_idx = nd ? (uint32_t *)realloc(idx, nd * sizeof(uint32_t)) : (free(idx), (uint32_t *)NULL);
            c->d_val = nd ? (uintptr_t *)realloc(val, nd * sizeof(uintptr_t)) : (free(val), (uintptr_t *)NULL);
            if (nd && (!c->d_idx || !c->d_val)) return 0;
            return 1;
        }
        free(idx); free(val);
    }
    c->img = (unsigned char *)malloc(c->n);
    if (!c->img) return 0;
    r7k_copy(c->img, lo, c->n);
    r7k_key_put(c);
    return 1;
}
__attribute__((noinline, noreturn)) R7K_NOASAN
static void r7k_jump(R7kCont *c) {
    if (c->img) {
        r7k_copy(c->lo, c->img, c->n);
    } else {
        r7k_copy(c->lo, c->key->img, c->n);
        r7k_patch(c->lo, c->d_idx, c->d_val, c->n_d);
    }
#ifdef R7K_ASAN
    __asan_unpoison_memory_region(c->lo, c->n);
#endif
    R7K_LONGJMP(c->jb);
}
__attribute__((noinline, noreturn))
static void r7k_restore(R7kCont *c) {
    unsigned char here;
    uintptr_t sp = (uintptr_t)&here, want = (uintptr_t)c->lo - 4096;
    if (sp > want) {
        volatile unsigned char *pad = (volatile unsigned char *)__builtin_alloca(sp - want);
        pad[0] = 0;
    }
    r7k_jump(c);
}
/* r7rs-callcc-memory-never-freed: the handle a program holds for a
 * continuation is not the R7kCont's address but a slot in this table, with
 * the slot's generation: ((gen << 32) | ((slot + 1) << 2)), bit 0 the
 * re-entry tag the prelude tests.  The sweep frees an image whose handle
 * nothing reachable holds, and bumps the slot's generation, so a handle that
 * outlived its image (the sweep missed a reference -- it must not, but the
 * failure should be an error, not a jump into freed memory) names no
 * continuation.  A handle is also a word the sweep can recognise wherever it
 * finds one: an R7kCont address in a frame is no different from any other
 * heap pointer, while a handle carries its slot and generation with it. */
typedef struct {
    R7kCont  *c;        /* NULL: free */
    TuriEnv  *env;      /* the env that captured it */
    uint32_t  gen;
    bool      marked;   /* a sweep reached its handle */
} R7kSlot;
static R7kSlot  *g_r7k_slots;
static uint32_t  g_r7k_n_slots, g_r7k_cap_slots;
static uint32_t *g_r7k_free_slots;     /* stack of free slot indices */
static uint32_t  g_r7k_n_free;
static uint32_t *g_r7k_marked_wl;      /* the sweep's reached, unscanned slots */
static uint32_t  g_r7k_n_marked_wl;
static size_t    g_r7k_live;           /* slots holding a continuation */
/* Sweep when this many continuations are live: the first sweep after 512
 * (about 1 MB of images and state), then once there have been at least 512
 * captures since, the count has doubled from what the last sweep left, AND
 * the captures since have made about as much memory as the last sweep read.
 * A sweep costs a walk of everything reachable -- some 300 KB for a small
 * program, the prelude's globals mostly, about 0.4 ms on a Release tur -- so
 * the first rule keeps that small per capture, the second keeps it constant
 * while continuations live long, and the third while the program's heap is
 * large next to them: a generator stepping over a big list would otherwise
 * walk the whole list every few hundred steps.  It is a collector's usual
 * trade: dropped continuations may come to take about twice as much memory
 * as the last sweep read before they go (a capture keeps about 2 KB, and the
 * third rule counts 1 KB). */
#define R7K_SWEEP_EVERY 512
#define R7K_SCAN_PER_CAPTURE 1024
static size_t    g_r7k_next_sweep = R7K_SWEEP_EVERY;
/* bit 0: on, 1: trace, 2: stress, 3: the pool sweep on; -1 unread */
static int       r7k_gc_mode = -1;
/* turi-dropped-closures-kept-until-teardown: the pool sweep runs once the
 * value pool has grown by its budget (value.c, turi_val_sweep_budget): 4 MB,
 * or twice what the last sweep read if more, or half of what is on the free
 * lists (which a sweep walks) if more still -- a collector's usual trade, the
 * marking costing about one byte read per two allocated.  A sweep that could
 * free nothing (a doubt: a guard's handler live, say) tries again sooner,
 * after 256 KB, doubling each time it fails again up to the full budget, so
 * one that happens to land inside every handler still finds a gap.
 * TUR_TURI_POOL_GC=0 turns it off (only kept frames and continuations are
 * then handed back); TUR_TURI_POOL_GC_STRESS=<bytes> sweeps every that many
 * bytes. */
#define R7K_POOL_BUDGET (4u << 20)
#define R7K_POOL_RETRY  (256u << 10)
static size_t    g_r7k_pool_retry = R7K_POOL_RETRY;
static size_t    g_r7k_pool_stress;
/* g_r7k_untracked_store (declared with the mutable map): the sweep's gate. */

static int64_t r7k_handle_of(uint32_t slot) {
    return (int64_t)(((uint64_t)g_r7k_slots[slot].gen << 32) | ((uint64_t)(slot + 1) << 2));
}
static R7kSlot *r7k_slot_of(uint64_t h) {
    h &= ~(uint64_t)1;
    uint32_t lo = (uint32_t)h;
    if ((h & 3) || lo < 4) return NULL;
    uint32_t i = (lo >> 2) - 1;
    if (i >= g_r7k_n_slots || !g_r7k_slots[i].c || g_r7k_slots[i].gen != (uint32_t)(h >> 32))
        return NULL;
    return &g_r7k_slots[i];
}
static R7kCont *r7k_cont_of(int64_t h) {
    R7kSlot *s = r7k_slot_of((uint64_t)h);
    return s ? s->c : NULL;
}
/* A slot for `c`; false when the table cannot grow. */
static bool r7k_slot_new(TuriEnv *env, R7kCont *c) {
    uint32_t i;
    if (g_r7k_n_free) {
        i = g_r7k_free_slots[--g_r7k_n_free];
    } else {
        if (g_r7k_n_slots == g_r7k_cap_slots) {
            uint32_t ncap = g_r7k_cap_slots ? g_r7k_cap_slots * 2 : 256;
            if (ncap >= (1u << 29)) return false;
            R7kSlot  *ns = (R7kSlot *)realloc(g_r7k_slots, ncap * sizeof *ns);
            if (!ns) return false;
            g_r7k_slots = ns;
            uint32_t *nf = (uint32_t *)realloc(g_r7k_free_slots, ncap * sizeof *nf);
            if (!nf) return false;
            g_r7k_free_slots = nf;
            uint32_t *nw = (uint32_t *)realloc(g_r7k_marked_wl, ncap * sizeof *nw);
            if (!nw) return false;
            g_r7k_marked_wl = nw;
            g_r7k_cap_slots = ncap;
        }
        i = g_r7k_n_slots++;
        g_r7k_slots[i].gen = 1;
    }
    g_r7k_slots[i].c = c;
    g_r7k_slots[i].env = env;
    g_r7k_slots[i].marked = false;
    c->handle = r7k_handle_of(i);
    g_r7k_live++;
    return true;
}
/* Free a continuation's image and state, keeping a whole image that is still
 * a key; the slot goes back to the table with a new generation. */
static void r7k_cont_free(R7kCont *c) {
    turi_cont_state_free(c->state);
    c->state = NULL;
    turi_r7rs_embed_cont_free(c->embed);
    c->embed = NULL;
    free(c->d_idx);
    free(c->d_val);
    c->d_idx = NULL;
    c->d_val = NULL;
    if (c->key) {
        R7kCont *k = c->key;
        c->key = NULL;
        k->key_refs--;
        r7k_key_release(k);
    }
    c->dead = true;
    if (c->img) r7k_key_release(c);
    else free(c);
}
static void r7k_slot_free(uint32_t i) {
    R7kCont *c = g_r7k_slots[i].c;
    g_r7k_slots[i].c = NULL;
    g_r7k_slots[i].gen = g_r7k_slots[i].gen >= 0x7fffffffu ? 1 : g_r7k_slots[i].gen + 1;
    g_r7k_free_slots[g_r7k_n_free++] = i;
    g_r7k_live--;
    r7k_cont_free(c);
}
static void r7k_maybe_sweep(TuriEnv *env, bool pool);   /* below, beside the roots it reads */
static void r7k_gc_mode_read(void) {
    const char *on = getenv("TUR_TURI_CONT_GC"), *tr = getenv("TUR_TURI_CONT_GC_TRACE");
    const char *st = getenv("TUR_TURI_CONT_GC_STRESS");
    const char *po = getenv("TUR_TURI_POOL_GC"), *ps = getenv("TUR_TURI_POOL_GC_STRESS");
    r7k_gc_mode = (!(on && on[0] == '0') ? 1 : 0) | ((tr && tr[0] == '1') ? 2 : 0) |
                  ((st && st[0] == '1') ? 4 : 0) | (!(po && po[0] == '0') ? 8 : 0);
    if (r7k_gc_mode & 4) g_r7k_next_sweep = 1;
    g_r7k_pool_stress = ps ? (size_t)strtoull(ps, NULL, 10) : 0;
}

void turi_cont_release_env(TuriEnv *env) {
    for (uint32_t i = 0; i < g_r7k_n_slots; i++)
        if (g_r7k_slots[i].c && g_r7k_slots[i].env == env) r7k_slot_free(i);
    /* A keyframe this thread still holds is dead now if its continuation
     * was one of these; let it go. */
    for (unsigned i = 0; i < R7K_KEYS; i++) {
        R7kCont *k = r7k_keys[i];
        if (k && k->dead) {
            r7k_keys[i] = NULL;
            r7k_key_release(k);
        }
    }
}

static int g_r7k_form_depth;   /* r7rs-toplevel__ prompts live (defined below) */
/* turi-callcc-frame-reclaim-check-fails-in-ci: TUR_R7K_TRACE=1 prints each
 * capture's and restore's stack range, each form's mark, and the thread's
 * stack base and a TLS address beside them; tests/check-turi-frame-reclaim.py
 * reads it to check that no image runs over the thread's TLS. */
static int r7k_trace_on(void) {
    static int on = -1;
    if (on < 0) { const char *t = getenv("TUR_R7K_TRACE"); on = t && t[0] == '1'; }
    return on;
}
static TuriValue native_r7rs_cont_capture(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)a; (void)n; (void)ud;
    /* S-5: outside a top-level form's prompt the image would run up to the
     * thread's stack base -- the embedder's own frames -- and a later restore
     * would overwrite them.  A provenance-tracked env captures no image
     * there; 0 sends the prelude to its escape-only call/ec. */
    if (env->provenance_on && g_r7k_form_depth == 0) return turi_int(0);
    if (r7k_gc_mode < 0) r7k_gc_mode_read();
    if (g_r7k_live >= g_r7k_next_sweep) r7k_maybe_sweep(env, false);
    R7kCont *volatile c = (R7kCont *)calloc(1, sizeof(R7kCont));
    if (!c) return turi_int(0);
    if (!r7k_slot_new(env, c)) { free(c); return turi_int(0); }
    TuriEnv *volatile venv = env;
    c->owner = pthread_self();
    turi_cont_pin();
    c->epoch = turi_cont_epoch();
    c->state = turi_cont_state_capture(env);
    c->embed = turi_r7rs_embed_cont_capture(0);
    volatile unsigned char *mark = (volatile unsigned char *)__builtin_alloca(32);
    mark[0] = 0;
    if (R7K_SETJMP(c->jb) != 0) {
        R7kCont *rc = c;
        turi_cont_state_restore(venv, rc->state);
        turi_r7rs_embed_cont_resumed(rc->embed);
        return turi_int(rc->handle | 1);
    }
    if (!c->state || !r7k_snapshot(c, (unsigned char *)mark)) {
        R7kSlot *sl = r7k_slot_of((uint64_t)c->handle);
        if (sl) r7k_slot_free((uint32_t)(sl - g_r7k_slots));
        return turi_int(0);
    }
    if (r7k_trace_on())
        fprintf(stderr, "r7k-trace: capture lo=%p n=%zu top=%p base=%p form_base=%p "
                        "depth=%d mark=%p stack_base=%p tls=%p %s\n",
                (void *)c->lo, c->n, (void *)(c->lo + c->n), (void *)c->base,
                (void *)g_r7k_form_base, g_r7k_form_depth, (void *)mark,
                (void *)r7k_stack_base(), (void *)&g_r7k_form_base,
                c->img ? "whole" : "delta");
    return turi_int(c->handle);
}
static TuriValue native_r7rs_cont_resumed(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_bool((r7rs_arg_int(a, n, 0) & 1) != 0);
}
static TuriValue native_r7rs_cont_here(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    /* A handle naming no continuation answers yes, so the restore reports it. */
    R7kCont *c = r7k_cont_of(r7rs_arg_int(a, n, 0));
    return turi_bool(!c || pthread_equal(c->owner, pthread_self()) != 0);
}
static TuriValue native_r7rs_cont_null(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_bool(r7rs_arg_int(a, n, 0) == 0);
}
/* r7rs-toplevel__ -- run one top-level form's thunk under its own prompt.
 * A continuation captured inside it copies the stack only up to this
 * frame's mark, and the drive snapshot stops at this drive, so a re-entry
 * from a later form finishes this form and then continues after the form
 * that invoked it (chibi, Racket).  Every top-level form of a Scheme
 * program is evaluated from the same C depth -- the interpreter's loop over
 * the forms, or a module main's `do` -- so the mark is at the same address
 * for every form, and a restored image lands where it was taken.  Never
 * inlined, so the mark is this frame's and not a caller's (the compiled
 * twin, r7k_run_form in the prelude, says why). */
static unsigned char *g_r7k_form_saved[64];
static void          *g_r7k_boundary_saved[64];
static int            g_r7k_form_depth;
/* Each prompt's result, past the longjmp that ends it (a sweep root). */
static TuriValue      g_r7k_form_results[64];
__attribute__((noinline))
static TuriValue native_r7rs_toplevel(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1) return turi_error("r7rs-toplevel__: expected a thunk");
    if (g_r7k_form_depth >= 64) return turi_error("r7rs-toplevel__: prompts nested too deep");
    /* The mark is this frame's jmp_buf, and the body runs between a setjmp
     * and a longjmp back into this same, still-live frame: the frames a
     * re-entry restores below the mark hand back the callee-saved registers
     * they saved during the CAPTURED form, so the return into this frame --
     * the INVOKING form's -- would carry that older form's registers up to
     * the caller.  The longjmp reinstates this frame's own.  What is needed
     * after the body lives in static stacks, since frame slots below the
     * mark are overwritten by the image.  The compiled twin, r7k_run_form
     * in the prelude, is the same shape. */
    r7k_jmp_buf jb;
    int d = g_r7k_form_depth++;
    g_r7k_form_saved[d] = g_r7k_form_base;
    g_r7k_boundary_saved[d] = turi_cont_set_drive_boundary(turi_cont_drive_mark());
    g_r7k_form_base = (unsigned char *)&jb;
    if (r7k_trace_on())
        fprintf(stderr, "r7k-trace: form depth=%d mark=%p\n", d, (void *)&jb);
    if (R7K_SETJMP(jb) == 0) {
        g_r7k_form_results[d] = turi_call(env, a[0], NULL, 0);
        r7k_longjmp(jb);
    }
    d = --g_r7k_form_depth;
    g_r7k_form_base = g_r7k_form_saved[d];
    turi_cont_set_drive_boundary(g_r7k_boundary_saved[d]);
    TuriValue r = g_r7k_form_results[d];
    if (turi_is_error(r)) return r;
    return turi_nil();
}
static TuriValue r7k_not_resumable(void) {
    return turi_error("call/cc: the continuation was captured inside an `eval` that has since "
                      "returned; it cannot be resumed "
                      "(docs/archive/r7rs-eval-continuation-reentry-across-bridge.md)");
}
static TuriValue native_r7rs_cont_restore(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    R7kCont *c = r7k_cont_of(r7rs_arg_int(a, n, 0));
    if (!c)
        return turi_error("r7rs-cont-restore__: the continuation's image was reclaimed "
                          "while it was still reachable (an interpreter bug: "
                          "r7rs-callcc-memory-never-freed)");
    if (!turi_r7rs_embed_cont_resumable(c->embed)) return r7k_not_resumable();
    /* S-5: the image is copied over the live stack below its base, so in a
     * provenance-tracked env it must have been taken under a top-level form
     * whose mark sits where the current one does, on this thread -- the
     * frames it overwrites are then this form's, never the embedder's. */
    if (env->provenance_on &&
        (g_r7k_form_depth == 0 || c->base != g_r7k_form_base ||
         !pthread_equal(c->owner, pthread_self())))
        return turi_error("r7rs-cont-restore__: the continuation was captured "
                          "under another prompt (S-5)");
    /* An image bounded by the outermost interpreter frame is copied up to
     * that frame, so the frame must be the one live now: a continuation
     * taken in one call into the interpreter and invoked from another would
     * otherwise overwrite whatever frames now sit there. */
    if (c->entry_bound && c->base != g_r7k_entry_base)
        return turi_error("r7rs-cont-restore__: the continuation was captured in "
                          "another call into the interpreter, which has returned");
    if (r7k_trace_on()) {
        unsigned char here;
        fprintf(stderr, "r7k-trace: restore lo=%p n=%zu top=%p base=%p form_base=%p "
                        "depth=%d sp~%p stack_base=%p %s\n",
                (void *)c->lo, c->n, (void *)(c->lo + c->n), (void *)c->base,
                (void *)g_r7k_form_base, g_r7k_form_depth, (void *)&here,
                (void *)r7k_stack_base(), c->img ? "whole" : "delta");
    }
    turi_cont_release_drives(c->lo + c->n);
    turi_r7rs_embed_cont_restore(c->embed, c->lo + c->n);
    r7k_restore(c);
}
/* r7rs-cont-resumable?__ -- the prelude asks before the wind travel, so the
 * refusal is an error object `guard` can catch and no thunk has run. */
static TuriValue native_r7rs_cont_resumable(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    R7kCont *c = r7k_cont_of(r7rs_arg_int(a, n, 0));
    /* A handle naming no continuation answers yes, so the restore reports it. */
    return turi_bool(!c || turi_r7rs_embed_cont_resumable(c->embed));
}
/* r7rs-cont-hooks-install__ / r7rs-eval-c-cont-hook__ -- the compiled
 * prelude's way to the evaluator's continuation hooks (r7rs_embed.h); here
 * the capture above reaches them directly. */
static TuriValue native_r7rs_cont_hooks_install(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_bool(true);
}
static TuriValue native_r7rs_eval_c_cont_hook(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_int(0);
}

/* r7rs-lang-plan T4: twins of stdlib/r7rs/eval.tur's inline C.  Both back
 * ends drive the same embedded evaluator (src/turi/r7rs_embed.c) -- its own
 * env, not the program's, so `eval` copies datums here exactly as it does in
 * a compiled program.  The host function calls back into the PROGRAM's env,
 * the one the first eval ran from. */
static TuriEnv *g_r7rs_eval_host_env;
static int64_t r7rs_eval_interp_host(int64_t host_id) {
    TuriEnv *env = g_r7rs_eval_host_env;
    if (!env) return 0;
    TuriValue fn = turi_env_get(env, "r7rs-eval-host-call__");
    TuriValue arg = turi_int(host_id);
    TuriValue r = turi_call(env, fn, &arg, 1);
    if (turi_is_error(r)) turi_r7rs_embed_answer_error(turi_error_message(r) ? turi_error_message(r) : "eval: a program procedure failed");
    return 0;
}
static void r7rs_eval_bind_host(TuriEnv *env) {
    g_r7rs_eval_host_env = env;
    /* No value of this env crosses: datums cross as text, and a procedure as
     * an id into r7rs-eval-hosts__, a global of this env's that its sweeps
     * read (stdlib/r7rs/eval.tur).  So it keeps sweeping, as the embedded
     * env does (r7rs_embed.c hands that one its own roots). */
    turi_r7rs_embed_set_host(r7rs_eval_interp_host, env);
}
static TuriValue native_r7rs_eval_c_eval(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    r7rs_eval_bind_host(env);
    return turi_int(turi_r7rs_embed_eval(r7rs_arg_cstr(a, n, 0), r7rs_arg_cstr(a, n, 1)));
}
static TuriValue native_r7rs_eval_c_load(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    r7rs_eval_bind_host(env);
    return turi_int(turi_r7rs_embed_load(r7rs_arg_cstr(a, n, 0), r7rs_arg_cstr(a, n, 1)));
}
static TuriValue native_r7rs_eval_c_apply(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(turi_r7rs_embed_apply(r7rs_arg_int(a, n, 0)));
}
static TuriValue native_r7rs_eval_c_push_datum(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    turi_r7rs_embed_push_datum(r7rs_arg_cstr(a, n, 0));
    return turi_nil();
}
static TuriValue native_r7rs_eval_c_push_host(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    turi_r7rs_embed_push_host(r7rs_arg_int(a, n, 0));
    return turi_nil();
}
static TuriValue native_r7rs_eval_c_push_proc(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    turi_r7rs_embed_push_proc(r7rs_arg_int(a, n, 0));
    return turi_nil();
}
static TuriValue native_r7rs_eval_c_result_text(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_cstr(strdup(turi_r7rs_embed_result_text()));
}
static TuriValue native_r7rs_eval_c_result_id(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_int(turi_r7rs_embed_result_id());
}
static TuriValue native_r7rs_eval_c_frame_count(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_int(turi_r7rs_embed_frame_count());
}
static TuriValue native_r7rs_eval_c_frame_kind(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(turi_r7rs_embed_frame_kind((int)r7rs_arg_int(a, n, 0)));
}
static TuriValue native_r7rs_eval_c_frame_text(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_cstr(strdup(turi_r7rs_embed_frame_text((int)r7rs_arg_int(a, n, 0))));
}
static TuriValue native_r7rs_eval_c_frame_id(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(turi_r7rs_embed_frame_id((int)r7rs_arg_int(a, n, 0)));
}
static TuriValue native_r7rs_eval_c_answer_datum(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    turi_r7rs_embed_answer_datum(r7rs_arg_cstr(a, n, 0));
    return turi_nil();
}
static TuriValue native_r7rs_eval_c_answer_host(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    turi_r7rs_embed_answer_host(r7rs_arg_int(a, n, 0));
    return turi_nil();
}
static TuriValue native_r7rs_eval_c_answer_proc(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    turi_r7rs_embed_answer_proc(r7rs_arg_int(a, n, 0));
    return turi_nil();
}
static TuriValue native_r7rs_eval_c_answer_unspecified(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    turi_r7rs_embed_answer_unspecified();
    return turi_nil();
}
static TuriValue native_r7rs_eval_c_answer_raise(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    turi_r7rs_embed_answer_raise(r7rs_arg_cstr(a, n, 0));
    return turi_nil();
}
/* r7rs-lang-plan R5: the one spelling of a float both back ends print.
 * Shortest of %.15g / %.17g that round-trips, `.0` appended to an integral
 * value (R7RS writes 7.0 as `7.0`, never `7`), and the standard's own
 * spellings for the non-finite values.  The compiled twin is the inline-C
 * body of r7rs-float->string__ in stdlib/r7rs/prelude.tur; keep them equal. */
static void r7rs_fmt_double(char *r, size_t cap, double x) {
    if (x != x) { snprintf(r, cap, "+nan.0"); return; }
    if (isinf(x)) { snprintf(r, cap, "%s", x > 0 ? "+inf.0" : "-inf.0"); return; }
    snprintf(r, cap, "%.15g", x);
    if (strtod(r, NULL) != x) snprintf(r, cap, "%.16g", x);
    if (strtod(r, NULL) != x) snprintf(r, cap, "%.17g", x);
    {   /* 1e+21 -> 1e21, 1e-07 -> 1e-7: R7RS spells the exponent bare. */
        char *e = strchr(r, 'e');
        if (e) {
            char *d = e + 1; char sign = 0;
            if (*d == '+' || *d == '-') { sign = *d; d++; }
            while (*d == '0' && d[1]) d++;
            char tail[32]; snprintf(tail, sizeof tail, "%s", d);
            if (sign == '-') snprintf(e + 1, cap - (size_t)(e + 1 - r), "-%s", tail);
            else snprintf(e + 1, cap - (size_t)(e + 1 - r), "%s", tail);
        }
    }
    if (!strpbrk(r, ".eE")) { size_t l = strlen(r); if (l + 3 <= cap) { r[l] = '.'; r[l + 1] = '0'; r[l + 2] = 0; } }
}
static double r7rs_arg_double(TuriValue *a, uint32_t n, uint32_t i) {
    if (i >= n) return 0.0;
    return a[i].tag == TURI_FLOAT ? a[i].as_float : (double)a[i].as_int;
}
/* Checked exact arithmetic (D8): an overflow is an error, never a wrapped
 * number.  The interpreter reports it as a turi error; the compiled twin
 * panics with the same sentence. */
static TuriValue native_r7rs_float_nan(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; double x = r7rs_arg_double(a, n, 0); return turi_bool(x != x);
}
static TuriValue native_r7rs_float_infinite(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; return turi_bool(isinf(r7rs_arg_double(a, n, 0)) != 0);
}
static TuriValue native_r7rs_float_integral(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; double x = r7rs_arg_double(a, n, 0);
    return turi_bool(isfinite(x) && floor(x) == x);
}
static TuriValue native_r7rs_int_to_string_radix(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t x = r7rs_arg_int(a, n, 0), radix = r7rs_arg_int(a, n, 1);
    char *r = (char *)malloc(80);
    if (radix < 2 || radix > 36) { snprintf(r, 80, "%lld", (long long)x); return turi_cstr(r); }
    char buf[72]; int i = 71; buf[i] = 0;
    uint64_t u = x < 0 ? (uint64_t)0 - (uint64_t)x : (uint64_t)x;
    if (u == 0) buf[--i] = '0';
    while (u) { int d = (int)(u % (uint64_t)radix); buf[--i] = (char)(d < 10 ? '0' + d : 'a' + d - 10); u /= (uint64_t)radix; }
    if (x < 0) buf[--i] = '-';
    snprintf(r, 80, "%s", buf + i);
    return turi_cstr(r);
}
/* r7rs-lang-plan T0/T1: Scheme numbers go through ONE implementation per job
 * -- the bignum core and the number parser, the same files the source reader
 * includes and the same text as the C blocks of stdlib/r7rs/bignum.tur and
 * numsyntax.tur (tests/check-r7rs-inc-sync.sh) -- registered below over
 * those files' inline-C wrappers.  A bignum crosses as its decimal spelling;
 * the strings returned are the value's (process-lifetime, the interpreter's
 * allocation model). */
#include "r7rs_bignum.inc"
#include "r7rs_numsyntax.inc"
static void r7rs_numsyn_of(TuriValue *a, uint32_t n, r7rs_ns_result *res) {
    const char *s = r7rs_arg_cstr(a, n, 0);
    /* A radix past 1e9 made the digit loop spin forever (no fuel reaches a
     * native's inner loop); past 36 it took punctuation for digits. */
    int64_t radix = r7rs_arg_int(a, n, 1);
    if (radix < 2 || radix > 36) radix = 10;
    r7rs_ns_parse(s ? s : "", s ? strlen(s) : 0, (int)radix, res);
}
static TuriValue native_r7rs_numsyn_kind(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; r7rs_ns_result res; r7rs_numsyn_of(a, n, &res); free(res.big); return turi_int(res.kind);
}
static TuriValue native_r7rs_numsyn_int(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; r7rs_ns_result res; r7rs_numsyn_of(a, n, &res); free(res.big); return turi_int(res.i);
}
static TuriValue native_r7rs_numsyn_float(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; r7rs_ns_result res; r7rs_numsyn_of(a, n, &res); free(res.big);
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = res.f; return rv;
}
static TuriValue native_r7rs_numsyn_why(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; r7rs_ns_result res; r7rs_numsyn_of(a, n, &res); free(res.big);
    return turi_cstr(res.why ? res.why : "");
}
static TuriValue native_r7rs_numsyn_big(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; r7rs_ns_result res; r7rs_numsyn_of(a, n, &res);
    return turi_cstr(res.kind == R7NS_BIG || res.kind == R7NS_RATIO || res.kind == R7NS_COMPLEX ? res.big : "");
}
static TuriValue native_r7rs_numsyn_part(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_cstr(r7rs_ns_complex_part(r7rs_arg_cstr(a, n, 0), (int)r7rs_arg_int(a, n, 1)));
}
static TuriValue native_r7rs_exact_of_float(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double f = (n > 0 && a[0].tag == TURI_FLOAT) ? a[0].as_float : (double)r7rs_arg_int(a, n, 0);
    return turi_cstr(r7rs_big_exact_of_float(f));
}
static TuriValue native_r7rs_ratio_to_float(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT;
    rv.as_float = r7rs_ratio_to_float(r7rs_arg_cstr(a, n, 0), r7rs_arg_cstr(a, n, 1));
    return rv;
}
static TuriValue native_r7rs_ratio_part(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; return turi_cstr(r7rs_ratio_part(r7rs_arg_cstr(a, n, 0), (int)r7rs_arg_int(a, n, 1)));
}
static TuriValue native_r7rs_int_ovf(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t op = r7rs_arg_int(a, n, 0), x = r7rs_arg_int(a, n, 1), y = r7rs_arg_int(a, n, 2), r;
    return turi_bool(op == 0 ? __builtin_add_overflow(x, y, &r) : op == 1 ? __builtin_sub_overflow(x, y, &r)
                                                                       : __builtin_mul_overflow(x, y, &r));
}
static TuriValue native_r7rs_big_op(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int op = (int)r7rs_arg_int(a, n, 0);
    const char *x = r7rs_arg_cstr(a, n, 1), *y = r7rs_arg_cstr(a, n, 2);
    /* QUO / REM / MOD by zero read the divisor's top digit of an empty one. */
    if ((op == R7BN_QUO || op == R7BN_REM || op == R7BN_MOD) && r7rs_big_cmp(y, "0") == 0)
        return turi_error("big-op: zero divisor");
    return turi_cstr(r7rs_big_op(op, x, y));
}
static TuriValue native_r7rs_big_cmp(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; return turi_int(r7rs_big_cmp(r7rs_arg_cstr(a, n, 0), r7rs_arg_cstr(a, n, 1)));
}
static TuriValue native_r7rs_big_cmp_float(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double f = (n > 1 && a[1].tag == TURI_FLOAT) ? a[1].as_float : (double)r7rs_arg_int(a, n, 1);
    return turi_int(r7rs_big_cmp_float(r7rs_arg_cstr(a, n, 0), f));
}
static TuriValue native_r7rs_big_to_float(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = r7rs_big_to_float(r7rs_arg_cstr(a, n, 0)); return rv;
}
static TuriValue native_r7rs_float_to_big(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double f = (n > 0 && a[0].tag == TURI_FLOAT) ? a[0].as_float : (double)r7rs_arg_int(a, n, 0);
    return turi_cstr(r7rs_big_of_float(f));
}
static TuriValue native_r7rs_big_radix(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    /* Radix 1 never shrinks the number (the digit buffer overflowed); 0
     * divides by zero. */
    int64_t radix = r7rs_arg_int(a, n, 1);
    if (radix < 2 || radix > 36) radix = 10;
    return turi_cstr(r7rs_big_radix(r7rs_arg_cstr(a, n, 0), (int)radix));
}
static TuriValue native_r7rs_big_fits(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; int64_t v; return turi_bool(r7rs_big_fits(r7rs_arg_cstr(a, n, 0), &v) != 0);
}
static TuriValue native_r7rs_big_int(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; int64_t v = 0; (void)r7rs_big_fits(r7rs_arg_cstr(a, n, 0), &v); return turi_int(v);
}
/* R10: (scheme char)'s Unicode tables -- the SAME generated C the prelude's
 * stdlib/r7rs/unicode.tur compiles in (tools/gen-r7rs-unicode.py writes
 * both), registered below over its four inline-C wrappers. */
#include "r7rs_unicode.inc"
static TuriValue native_r7rs_uc_map(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(r7rs_uc_mapc(r7rs_arg_int(a, n, 0), r7rs_arg_int(a, n, 1)));
}
static TuriValue native_r7rs_uc_prop(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(r7rs_uc_prop(r7rs_arg_int(a, n, 0), r7rs_arg_int(a, n, 1)));
}
static TuriValue native_r7rs_uc_string(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    /* The buffer is the value's, as native_r7rs_bar_symbol's is (process-
     * lifetime, the interpreter's allocation model). */
    return turi_cstr(r7rs_uc_string(r7rs_arg_cstr(a, n, 0), r7rs_arg_int(a, n, 1)));
}
/* r7rs-srfi-plan S5: the runs of SRFI 14's standard sets. */
static TuriValue native_r7rs_uc_run(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(r7rs_uc_run(r7rs_arg_int(a, n, 0), r7rs_arg_int(a, n, 1), r7rs_arg_int(a, n, 2)));
}
/* markdown-library-plan U2: the HTML named character references -- the SAME
 * generated C stdlib/markdown/entities.tur compiles in
 * (tools/gen-html-entities.py writes both), registered below over its two
 * inline-C wrappers.  The name is read only from a cstr value, never from a
 * word that could be a forged pointer. */
#include "html_entities.inc"
static TuriValue native_markdown_entity_find(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(tur_html_entity_find(r7rs_arg_cstr(a, n, 0)));
}
static TuriValue native_markdown_entity_cp(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(tur_html_entity_cp(r7rs_arg_int(a, n, 0), r7rs_arg_int(a, n, 1)));
}
/* markdown-library-plan 6.3: the Unicode data behind the heading ids -- what
 * NFKD leaves of a code point in ASCII, and the combining marks -- the SAME
 * generated C stdlib/markdown/slug-data.tur compiles in
 * (tools/gen-md-slug-data.py writes both), registered below over its two
 * inline-C wrappers. */
#include "md_slug_data.inc"
static TuriValue native_markdown_nfkd_ascii(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(tur_md_nfkd_ascii_byte(r7rs_arg_int(a, n, 0), r7rs_arg_int(a, n, 1)));
}
static TuriValue native_markdown_mark(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(tur_md_is_mark(r7rs_arg_int(a, n, 0)));
}
/* R3: the R7RS prelude's string and character primitives. */
static void r7rs_put_utf8(char *out, int *n, uint32_t cp) {
    if (cp < 0x80) out[(*n)++] = (char)cp;
    else if (cp < 0x800) { out[(*n)++] = (char)(0xC0 | (cp >> 6)); out[(*n)++] = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { out[(*n)++] = (char)(0xE0 | (cp >> 12)); out[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[(*n)++] = (char)(0x80 | (cp & 0x3F)); }
    else { out[(*n)++] = (char)(0xF0 | (cp >> 18)); out[(*n)++] = (char)(0x80 | ((cp >> 12) & 0x3F)); out[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[(*n)++] = (char)(0x80 | (cp & 0x3F)); }
}
/* The twins of the prelude's dynamic-environment slots (r7rs-dyn-ref__,
 * tur_r7rs_dyn in the compiled runtime): the wind, handler and parameter
 * stacks and a re-entry's delivered value.  One set per env (env.h,
 * r7rs_dyn): turi has no user-reachable thread spawn, as with a
 * ^thread-local global here, but `(scheme eval)` runs a second env in the
 * process (r7rs_embed.c), and that env's handlers are its own, as they are
 * beside a compiled program.  A slot never written reads as nil, which
 * r7rs-dyn-unset?__ answers #t for. */
static TuriValue native_r7rs_dyn_ref(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    int64_t i = r7rs_arg_int(a, n, 0);
    if (i < 0 || i >= 4 || !env->r7rs_dyn_written[i]) return turi_nil();
    return env->r7rs_dyn[i];
}
static TuriValue native_r7rs_dyn_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    int64_t i = r7rs_arg_int(a, n, 0);
    if (i >= 0 && i < 4 && n >= 2) { env->r7rs_dyn[i] = a[1]; env->r7rs_dyn_written[i] = true; }
    return turi_nil();
}
static TuriValue native_r7rs_dyn_unset(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_bool(n < 1 || turi_any_identity_payload(a[0]).tag == TURI_NIL);
}

/* r7rs-callcc-memory-never-freed: the sweep.  A continuation's image, saved
 * state and R7kCont are freed once no reachable word holds its handle.  It
 * runs at a capture, when the live count reaches g_r7k_next_sweep: the
 * marker (eval.c, turi_cont_gc_*) walks the globals, the env's in-flight
 * values, the live drives, the C stack and registers, and the two value
 * stores of these natives -- the dynamic-environment slots and the prompts'
 * results -- and every handle it finds queues that continuation's image,
 * saved state and jmp_buf (the callee-saved registers at its capture) to be
 * walked in turn.  A delta image is walked as the bytes it restores.  What
 * nothing reached is freed.  A doubt anywhere (eval.c lists them) frees
 * nothing this time.
 *
 * The sweep stays off where some value could be out of its sight: a program
 * that imported a Turmeric module or a library of its own (natives that keep
 * values in their own memory), one with fibers, generators or futures (their
 * own C stacks), a debugger session, a continuation of another env or
 * thread, an env whose object map started late.  TUR_TURI_CONT_GC=0 turns it
 * off; TUR_TURI_CONT_GC_TRACE=1 reports each sweep on stderr, and
 * TUR_TURI_CONT_GC_STRESS=1 sweeps at every capture (for the tests: a
 * reference the marker misses then fails at once, as the restore's error). */
static void r7k_gc_word(TuriContGc *gc, uintptr_t w, void *ud) {
    (void)ud;
    R7kSlot *s = r7k_slot_of((uint64_t)w);
    if (!s || s->marked) return;
    /* An image holds no continuation captured after it: such a word is stale
     * (gc_word, eval.c, says how stale words get there). */
    uint32_t in = turi_cont_gc_image_epoch(gc);
    if (in && s->c->epoch > in) return;
    s->marked = true;
    g_r7k_marked_wl[g_r7k_n_marked_wl++] = (uint32_t)(s - g_r7k_slots);
}
static void r7k_gc_cont(TuriContGc *gc, const R7kCont *c) {
    turi_cont_gc_image_words(gc, &c->jb, sizeof c->jb, c->epoch);
    if (c->img) {
        turi_cont_gc_state(gc, c->state, c->epoch, c->img, (uintptr_t)c->lo, c->n);
        return;
    }
    unsigned char *buf = (unsigned char *)malloc(c->n);
    if (!buf) { turi_cont_gc_doubt(gc, "out of memory"); return; }
    memcpy(buf, c->key->img, c->n);
    for (size_t i = 0; i < c->n_d; i++)
        memcpy(buf + (size_t)c->d_idx[i] * sizeof(uintptr_t), &c->d_val[i], sizeof(uintptr_t));
    turi_cont_gc_state(gc, c->state, c->epoch, buf, (uintptr_t)c->lo, c->n);
    free(buf);
}
/* The `(scheme eval)` evaluator's own arrays, when `env` is its env. */
static void r7k_gc_root_words(const void *p, uint64_t nbytes, void *ud) {
    turi_cont_gc_words((TuriContGc *)ud, p, (size_t)nbytes);
}
static const char *r7k_sweep_gate(TuriEnv *env) {
    if (g_scheme_lower_opened_seam)
        return "the program imports a Turmeric module or a library of its own";
    if (env->debugger) return "a debugger is attached";
    if (env->coro_stacks || env->sched_ready_head || env->current_fiber || env->all_futures ||
        env->timers_head || env->io_pending_head)
        return "the program has fibers, generators, futures, timers or pending I/O";
    if (g_r7k_untracked_store) return "a mutable map holds values";
    if (turi_r7rs_embed_program_conts_live()) return "a program continuation holds the evaluator's frames";
    if (!r7k_stack_base()) return "the thread's stack base is unknown";
    pthread_t self = pthread_self();
    for (uint32_t i = 0; i < g_r7k_n_slots; i++) {
        const R7kSlot *s = &g_r7k_slots[i];
        if (s->c && (s->env != env || !pthread_equal(s->c->owner, self)))
            return "a continuation of another env or thread is live";
    }
    return NULL;
}
/* The pool sweep's next budget, after a sweep that read `scanned` bytes and
 * freed nothing because of `why` (NULL: it ran). */
static void r7k_pool_rebudget(TuriEnv *env, const char *why, size_t scanned, size_t free_bytes) {
    size_t full = R7K_POOL_BUDGET;
    if (full < scanned * 2) full = scanned * 2;
    if (full < free_bytes / 2) full = free_bytes / 2;   /* the free lists are walked too */
    size_t b;
    if (!(r7k_gc_mode & 8)) b = 0;
    else if (g_r7k_pool_stress) b = g_r7k_pool_stress;
    else if (!why) { b = full; g_r7k_pool_retry = R7K_POOL_RETRY; }
    else {
        b = g_r7k_pool_retry < full ? g_r7k_pool_retry : full;
        if (g_r7k_pool_retry < full) g_r7k_pool_retry *= 2;
    }
    turi_val_sweep_budget(env, b);
}

__attribute__((noinline))
static void r7k_maybe_sweep(TuriEnv *env, bool pool) {
    size_t before = g_r7k_live, freed = 0, scanned = 0, kept_back = 0, reclaimed = 0;
    size_t free_bytes = 0;
    uint64_t boxes_before = env->collsweep_freed;
    const char *why = (r7k_gc_mode & 1) ? r7k_sweep_gate(env) : "TUR_TURI_CONT_GC=0";
    TuriContGc *gc = why ? NULL : turi_cont_gc_begin(env, r7k_gc_word, NULL);
    if (!why && !gc) why = "the value pool keeps no complete object map";
    if (gc) {
        for (uint32_t i = 0; i < g_r7k_n_slots; i++) g_r7k_slots[i].marked = false;
        g_r7k_n_marked_wl = 0;
        turi_cont_gc_words(gc, env->r7rs_dyn, sizeof env->r7rs_dyn);
        turi_cont_gc_words(gc, g_r7k_form_results, sizeof g_r7k_form_results);
        turi_r7rs_embed_roots(env, r7k_gc_root_words, gc);
        turi_cont_gc_roots(gc, r7k_stack_base());
        for (;;) {
            bool any = turi_cont_gc_drain(gc);
            while (g_r7k_n_marked_wl) {
                any = true;
                r7k_gc_cont(gc, g_r7k_slots[g_r7k_marked_wl[--g_r7k_n_marked_wl]].c);
            }
            if (!any) break;
        }
        size_t released = turi_cont_gc_release(gc);
        if (r7k_gc_mode & 8) reclaimed = turi_cont_gc_reclaim(gc);
        free_bytes = turi_cont_gc_free_bytes(gc);
        why = turi_cont_gc_end(gc, &scanned);
        if (!why)
            for (uint32_t i = 0; i < g_r7k_n_slots; i++)
                if (g_r7k_slots[i].c && !g_r7k_slots[i].marked) {
                    r7k_slot_free(i);
                    freed++;
                }
        kept_back = released;
    }
    if (r7k_gc_mode & 2) {
        /* A sweep at a capture reports as it always has ("r7k-gc:"); one the
         * pool's growth started is told apart, since it may well land inside
         * a handler and decline. */
        const char *at = pool ? "r7k-gc (pool):" : "r7k-gc:";
        if (why) fprintf(stderr, "%s %zu live, none freed: %s\n", at, before, why);
        else     fprintf(stderr, "%s %zu live, %zu freed, %zu KB read, "
                                 "%zu kept frames and temporaries handed back, "
                                 "%zu KB of frames, bindings, closures and structs, "
                                 "%llu collection boxes\n",
                         at, before, freed, scanned / 1024, kept_back, reclaimed / 1024,
                         (unsigned long long)(env->collsweep_freed - boxes_before));
    }
    r7k_pool_rebudget(env, why, scanned, free_bytes);
    size_t next = g_r7k_live + R7K_SWEEP_EVERY;
    if (next < g_r7k_live * 2) next = g_r7k_live * 2;
    if (next < g_r7k_live + scanned / R7K_SCAN_PER_CAPTURE)
        next = g_r7k_live + scanned / R7K_SCAN_PER_CAPTURE;
    g_r7k_next_sweep = (r7k_gc_mode & 4) ? g_r7k_live + 1 : next;
}

/* turi-dropped-closures-kept-until-teardown: the interpreter's pool sweep
 * (eval.h, TuriPoolSweepFn): the same marking, run because the pool grew. */
static void r7k_pool_sweep(TuriEnv *env, bool start) {
    if (r7k_gc_mode < 0) r7k_gc_mode_read();
    if (start) r7k_pool_rebudget(env, NULL, 0, 0);
    else       r7k_maybe_sweep(env, true);
}
/* r7rs-srfi-18-216-sicp-plan T2: twins of stdlib/r7rs/thread.tur, SRFI 18's
 * C half.  Under the interpreter a thread is a scheduler fiber (green
 * threads, which SRFI 18 allows): it runs when the running code waits,
 * sleeps or yields, so the monitor needs no lock -- nothing switches inside
 * one of 18.scm's critical sections, whose only switch point is the wait.
 * The dynamic-environment slots above are one set for the env, so each
 * switch saves the leaving code's, clears them for whoever runs next (a new
 * thread starts with none, as on an OS thread), and restores them on the
 * way back. */
static void r7rs_thread_switch(TuriEnv *env, bool *progress) {
    TuriValue saved[4];
    bool      written[4];
    memcpy(saved, env->r7rs_dyn, sizeof saved);
    memcpy(written, env->r7rs_dyn_written, sizeof written);
    memset(env->r7rs_dyn_written, 0, sizeof env->r7rs_dyn_written);
    bool p = turi_sched_yield(env);
    memcpy(env->r7rs_dyn, saved, sizeof saved);
    memcpy(env->r7rs_dyn_written, written, sizeof written);
    if (progress) *progress = p;
}
static double r7rs_thread_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
static double r7rs_arg_float(TuriValue *a, uint32_t n, uint32_t i) {
    if (i >= n) return 0.0;
    return a[i].tag == TURI_FLOAT ? a[i].as_float : (double)a[i].as_int;
}
/* A short real sleep, for a wait with nothing else to run. */
static void r7rs_thread_nap(double secs) {
    if (secs <= 0) return;
    if (secs > 0.001) secs = 0.001;
    struct timespec ts = { 0, (long)(secs * 1e9) };
    nanosleep(&ts, NULL);
}
/* r7rs-thread-spawn-c__ [entry thunk]: the entry is the compiled path's. */
static TuriValue native_r7rs_thread_spawn(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2 || a[1].tag != TURI_CLOSURE)
        return turi_error("thread-start!: the thread's thunk is not a procedure");
    TuriValue f = turi_spawn_fiber(env, a[1]);
    return turi_bool(!turi_is_error(f));
}
static TuriValue native_r7rs_thread_nop(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_nil();
}
/* r7rs-thread-wait-c__ [mon deadline]: let the others run once; #t when the
 * deadline passed.
 * With no deadline and nothing anywhere able to run, every thread is
 * waiting: a deadlock, reported rather than spun on (the compiled program
 * would hang here). */
static TuriValue native_r7rs_thread_wait(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    double deadline = r7rs_arg_float(a, n, 1);
    bool progress = true;
    r7rs_thread_switch(env, &progress);
    if (deadline >= 0) {
        double now = r7rs_thread_now();
        if (now >= deadline) return turi_bool(true);
        if (!progress) r7rs_thread_nap(deadline - now);
        return turi_bool(false);
    }
    if (!progress)
        return turi_error("SRFI 18: deadlock: every thread is waiting on a mutex, a condition "
                          "variable or a join, and none can run (the compiled program would hang here)");
    return turi_bool(false);
}
static TuriValue native_r7rs_thread_sleep(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    double end = r7rs_thread_now() + r7rs_arg_float(a, n, 0);
    for (;;) {
        bool progress = true;
        r7rs_thread_switch(env, &progress);
        double now = r7rs_thread_now();
        if (now >= end) break;
        if (!progress || env->current_fiber) r7rs_thread_nap(end - now);
    }
    return turi_nil();
}
static TuriValue native_r7rs_thread_yield(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)a; (void)n; (void)ud;
    r7rs_thread_switch(env, NULL);
    return turi_nil();
}
static TuriValue native_r7rs_thread_now(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_float(r7rs_thread_now());
}
/* r7rs-apply-variadic-over-eight-arguments: twins of the prelude's
 * r7rs-variadic-fixed__ / r7rs-call-variadic__.  The interpreter's call has
 * no eight-argument ceiling, so the "fixed count" is 0 for any procedure and
 * the call spreads the whole list; a fixed-arity callee then reports its own
 * arity error, as a direct call would. */
static TuriValue native_r7rs_variadic_fixed(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(n >= 1 && a[0].tag == TURI_CLOSURE ? 0 : -1);
}
static TuriValue native_r7rs_call_variadic(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 4) return turi_error("apply: internal: bad call");
    int64_t len = r7rs_arg_int(a, n, 2);
    /* A huge count overflowed len * sizeof and the loop wrote past av. */
    if (a[2].tag != TURI_INT || len < 0 || len > (int64_t)UINT32_MAX)
        return turi_error("apply: internal: bad count");
    TuriValue car = turi_env_get(env, "r7rs-car"), cdr = turi_env_get(env, "r7rs-cdr");
    TuriValue *av = (TuriValue *)malloc((size_t)(len ? len : 1) * sizeof *av);
    if (!av) return turi_error("apply: out of memory");
    TuriValue cur = a[3];
    for (int64_t i = 0; i < len; i++) {
        av[i] = turi_call(env, car, &cur, 1);
        cur = turi_call(env, cdr, &cur, 1);
    }
    TuriValue r = turi_call_dynamic(env, a[0], av, (uint32_t)len);
    free(av);
    return r;
}
static TuriValue native_r7rs_same_ref(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_bool(false);
    /* Both structs (or both vectors / same representation): the payload word,
     * looked up through an `any` box (R8: a vector was never eq? to itself). */
    TuriValue x = turi_any_identity_payload(a[0]), y = turi_any_identity_payload(a[1]);
    return turi_bool(x.tag == y.tag && x.as_int == y.as_int);
}
/* r7rs-srfi-plan S4: the twins of the prelude's two hashing primitives.
 * r7rs-identity-word__ answers the payload word r7rs-same-ref__ compares (a
 * heap value's address, an int's value, a float's bits); r7rs-cstr-hash__ is
 * the same FNV-1a, byte for byte, as its inline C. */
static TuriValue native_r7rs_identity_word(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    return turi_int(turi_any_identity_payload(a[0]).as_int);
}
static TuriValue native_r7rs_cstr_hash(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    bool ci = n > 1 && (a[1].tag == TURI_BOOL ? a[1].as_bool : a[1].as_int != 0);
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)r7rs_arg_cstr(a, n, 0); *p; p++) {
        unsigned char c = *p;
        if (ci) {
            if (c >= 0x80) return turi_int(-1);
            if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
        }
        h ^= c;
        h *= 1099511628211ULL;
    }
    return turi_int((int64_t)((h ^ (h >> 30) ^ (h >> 60)) & 0x3FFFFFFFULL));
}
static TuriValue native_r7rs_string_length(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int((int64_t)strlen(r7rs_arg_cstr(a, n, 0)));
}
/* T3: a Scheme string's characters are code points; a cstr-backed one (a
 * literal) is UTF-8 text, counted and indexed by character.  The prelude's
 * compiled twins are r7rs-utf8-count__ / r7rs-utf8-ref__. */
static TuriValue native_r7rs_utf8_count(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t c = 0;
    for (const unsigned char *p = (const unsigned char *)r7rs_arg_cstr(a, n, 0); *p; p++)
        if ((*p & 0xC0) != 0x80) c++;
    return turi_int(c);
}
static TuriValue native_r7rs_utf8_at(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s = r7rs_arg_cstr(a, n, 0);
    int64_t off = r7rs_arg_int(a, n, 1);
    /* The offset was unchecked; at or past the end it reads the NUL, as
     * off == len always did. */
    if (off < 0 || (uint64_t)off >= strlen(s)) return turi_int(1);
    const unsigned char *p = (const unsigned char *)s + off;
    int w = *p < 0xC0 ? 1 : *p < 0xE0 ? 2 : *p < 0xF0 ? 3 : 4;
    uint32_t cp = w == 1 ? *p : w == 2 ? (*p & 0x1Fu) : w == 3 ? (*p & 0x0Fu) : (*p & 0x07u);
    int k = 1;
    for (; k < w && p[k]; k++) cp = (cp << 6) | (p[k] & 0x3Fu);
    return turi_int((int64_t)cp * 8 + k);
}
/* r7rs-type-errors-are-uncatchable-panics: an "it is an error" condition a
 * native detects is raised as an R7RS error object with `msg`, through the
 * prelude's `r7rs-type-error__` (an empty `what`: `msg` is the whole
 * message), as the compiled inline C does through its hook.  Returns only
 * when there is no such procedure, or its raise came back as an error value
 * the caller hands on; the caller then panics as before. */
static bool r7rs_interp_escaping(const TuriEnv *env, TuriValue r) {
    return turi_is_error(r) || env->returning || env->throwing || env->aborting || env->panicking;
}
static TuriValue r7rs_interp_raise(TuriEnv *env, const char *msg) {
    TuriValue fn = turi_env_get(env, "r7rs-type-error__");
    if (fn.tag != TURI_CLOSURE) return turi_nil();
    TuriValue args[3] = { turi_cstr(msg), turi_cstr(""), turi_nil() };
    return turi_call(env, fn, args, 3);
}
static TuriValue native_r7rs_utf8_ref(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const unsigned char *p = (const unsigned char *)r7rs_arg_cstr(a, n, 0);
    int64_t i = r7rs_arg_int(a, n, 1), k = 0;
    while (i >= 0 && *p) {
        int w = *p < 0xC0 ? 1 : *p < 0xE0 ? 2 : *p < 0xF0 ? 3 : 4;
        if (k == i) {
            uint32_t cp = w == 1 ? *p : w == 2 ? (*p & 0x1Fu) : w == 3 ? (*p & 0x0Fu) : (*p & 0x07u);
            for (int j = 1; j < w && p[j]; j++) cp = (cp << 6) | (p[j] & 0x3Fu);
            return turi_int((int64_t)cp);
        }
        for (int j = 0; j < w && *p; j++) p++;
        k++;
    }
    TuriValue r = r7rs_interp_raise(env, "string-ref: index out of range");
    if (r7rs_interp_escaping(env, r)) return r;
    turi_runtime_panic(env, "string-ref: index out of range");
    return turi_int(0);
}
static TuriValue native_r7rs_string_ref_code(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *s = r7rs_arg_cstr(a, n, 0);
    int64_t i = r7rs_arg_int(a, n, 1);
    if (i < 0 || (size_t)i >= strlen(s)) {
        TuriValue r = r7rs_interp_raise(env, "string-ref: index out of range");
        if (r7rs_interp_escaping(env, r)) return r;
        turi_runtime_panic(env, "string-ref: index out of range");
        return turi_int(0);
    }
    return turi_int((int64_t)(unsigned char)s[i]);
}
/* r7rs-type-errors-are-uncatchable-panics: the compiled prelude installs a C
 * hook the raising cast check calls; the interpreter's EX_ANY_CAST finds
 * `r7rs-type-error__` by name instead, so there is nothing to install. */
/* r7rs-raise-type__'s twin: the compiled body calls the hook; this calls
 * the procedure the hook points at. */
static TuriValue native_r7rs_raise_type(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    TuriValue fn = turi_env_get(env, "r7rs-type-error__");
    if (fn.tag != TURI_CLOSURE || n < 3) return turi_bool(false);
    TuriValue r = turi_call(env, fn, a, 3);
    return r7rs_interp_escaping(env, r) ? r : turi_bool(false);
}
static TuriValue native_r7rs_type_error_hook_install(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_bool(true);
}
static TuriValue native_r7rs_string_append2(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *x = r7rs_arg_cstr(a, n, 0), *y = r7rs_arg_cstr(a, n, 1);
    size_t lx = strlen(x), ly = strlen(y);
    char *r = (char *)malloc(lx + ly + 1);
    memcpy(r, x, lx); memcpy(r + lx, y, ly + 1);
    return turi_cstr(r);
}
static TuriValue native_r7rs_substring(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *s = r7rs_arg_cstr(a, n, 0);
    int64_t st = r7rs_arg_int(a, n, 1), en = r7rs_arg_int(a, n, 2);
    size_t len = strlen(s);
    if (st < 0 || en < st || (size_t)en > len) {
        /* turi_runtime_panic RETURNS under a catch boundary; falling through
         * copied `en - st` bytes -- SIZE_MAX for en = -1 -- from outside the
         * string (security audit WP5, M-5). */
        turi_runtime_panic(env, "substring: range out of bounds");
        return turi_nil();
    }
    char *r = (char *)malloc((size_t)(en - st) + 1);
    if (!r) return turi_error("substring: out of memory");
    memcpy(r, s + st, (size_t)(en - st)); r[en - st] = 0;
    return turi_cstr(r);
}
static TuriValue native_r7rs_string_lt(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_bool(strcmp(r7rs_arg_cstr(a, n, 0), r7rs_arg_cstr(a, n, 1)) < 0);
}
static TuriValue native_r7rs_string_of_code(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    char *r = (char *)malloc(5); int k = 0;
    r7rs_put_utf8(r, &k, (uint32_t)r7rs_arg_int(a, n, 0));
    r[k] = 0;
    return turi_cstr(r);
}
static TuriValue native_r7rs_int_to_string(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    char *r = (char *)malloc(32);
    snprintf(r, 32, "%lld", (long long)r7rs_arg_int(a, n, 0));
    return turi_cstr(r);
}
static TuriValue native_r7rs_float_to_string(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    char *r = (char *)malloc(48);
    r7rs_fmt_double(r, 48, r7rs_arg_double(a, n, 0));
    return turi_cstr(r);
}
/* int->unit-float: map a 64-bit int to [0,1) by dividing by 2^53 */
static TuriValue native_int_to_unit_float(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double v = (n > 0) ? (double)(uint64_t)a[0].as_int / 9007199254740992.0 : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = v; return rv;
}
/* tur-sqrt: square root via libm */
static TuriValue native_tur_sqrt(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0 && a[0].tag == TURI_FLOAT) ? a[0].as_float : (n > 0 ? (double)a[0].as_int : 0.0);
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = sqrt(x); return rv;
}
/* int->float: cast int64 to double */
static TuriValue native_int_to_float(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double v = (n > 0) ? (double)a[0].as_int : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = v; return rv;
}
/* float->int: truncate toward zero (math.tur's inline-C `(int64_t)x`). */
static TuriValue native_float_to_int(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double v = (n > 0) ? a[0].as_float : 0.0;
    return turi_int((int64_t)v);
}
/* float->bits / bits->float: stdlib/bits.tur's IEEE-754 reinterprets.
 *
 * These are the interpreter's exact counterparts, not approximations.  The
 * divergence documented for `::` came from the ascription having to GUESS
 * whether a TURI_INT was a genuine integer or a carrier holding float bits;
 * here the author has said which, so the tagged model can answer precisely:
 * hand back the other tag over the same 64 bits.  A carrier round-trip
 * (`float->bits` -> :int slot -> `bits->float`) therefore agrees with the
 * compiled path, and so does observing the bit pattern itself. */
static TuriValue native_float_to_bits(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    union { double d; int64_t i; } u;
    u.d = (n > 0) ? a[0].as_float : 0.0;
    return turi_int(u.i);
}
static TuriValue native_bits_to_float(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    union { double d; int64_t i; } u;
    u.i = (n > 0) ? a[0].as_int : 0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = u.d; return rv;
}
/* sqrt / floor: math.tur's libm wrappers (inline-C the tree-walker cannot run). */
#define R7RS_MATH1(cname, fn) \
static TuriValue cname(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { \
    (void)env; (void)ud; double x = (n > 0) ? (a[0].tag == TURI_FLOAT ? a[0].as_float : (double)a[0].as_int) : 0.0; \
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = fn(x); return rv; }
R7RS_MATH1(native_math_tan, tan)
R7RS_MATH1(native_math_asin, asin)
R7RS_MATH1(native_math_acos, acos)
R7RS_MATH1(native_math_atan, atan)
R7RS_MATH1(native_math_trunc, trunc)
R7RS_MATH1(native_math_rint, rint)
#undef R7RS_MATH1
static TuriValue native_math_sqrt(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0) ? a[0].as_float : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = sqrt(x); return rv;
}
static TuriValue native_math_floor(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0) ? a[0].as_float : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = floor(x); return rv;
}
/* N2 (numeric-tower-rational-complex-plan): the transcendental libm wrappers
 * stdlib/complex.tur builds `complex/exp` and `complex/arg` on.  They are
 * inline-C in math.tur, which the tree-walker cannot run, so each needs the
 * same native override sqrt/floor already carry -- otherwise a Complex program
 * would diverge between the compiled and interpreted engines. */
static TuriValue native_math_exp(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0) ? a[0].as_float : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = exp(x); return rv;
}
static TuriValue native_math_log(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0) ? a[0].as_float : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = log(x); return rv;
}
static TuriValue native_math_sin(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0) ? a[0].as_float : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = sin(x); return rv;
}
static TuriValue native_math_cos(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0) ? a[0].as_float : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = cos(x); return rv;
}
static TuriValue native_math_atan2(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double y = (n > 0) ? a[0].as_float : 0.0;
    double x = (n > 1) ? a[1].as_float : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = atan2(y, x); return rv;
}
/* fabs / ceil / pow: math.tur's remaining libm wrappers, which had no native
 * override.  stdlib/complex.tur reaches `fabs` from complex/div and complex/abs,
 * so without these an interpreted Complex program dies on "inline-C not
 * supported in interpreter mode" the moment it divides. */
static TuriValue native_math_fabs(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0) ? a[0].as_float : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = fabs(x); return rv;
}
static TuriValue native_math_ceil(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0) ? a[0].as_float : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = ceil(x); return rv;
}
static TuriValue native_math_pow(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double x = (n > 0) ? a[0].as_float : 0.0;
    double y = (n > 1) ? a[1].as_float : 0.0;
    TuriValue rv = {0}; rv.tag = TURI_FLOAT; rv.as_float = pow(x, y); return rv;
}

/* -------------------------------------------------------------------------
 * I/O benchmark native helpers (file_read.tur, file_write.tur).
 *
 * These replace the inline-C helper definitions in the turmeric/ benchmark
 * files so the shared turi/ symlinks work under tur --interpret.
 * ---------------------------------------------------------------------- */

/* Helper: extract a C-string from a TuriValue (TURI_CSTR or TURI_INT ptr). */
static const char *tv_to_cstr(TuriValue v) {
    if (v.tag == TURI_CSTR) return v.as_cstr;
    return (const char *)(intptr_t)v.as_int;
}

/* write-temp-file [path :cstr n :int] :nil -- write n bytes to path. */
static TuriValue native_write_temp_file(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_nil();
    const char *path = tv_to_cstr(a[0]);
    int64_t bytes = a[1].as_int;
    if (!path || bytes <= 0) return turi_nil();
    char buf[4096];
    memset(buf, 0xCD, sizeof(buf));
    FILE *f = fopen(path, "wb");
    if (!f) return turi_nil();
    int64_t rem = bytes;
    while (rem > 0) {
        int64_t chunk = rem < 4096 ? rem : 4096;
        fwrite(buf, 1, (size_t)chunk, f);
        rem -= chunk;
    }
    fclose(f);
    return turi_nil();
}

/* io-fopen-read [path :cstr] :int -- fopen "rb", return FILE* as int64. */
static TuriValue native_io_fopen_read(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    const char *path = (n >= 1) ? tv_to_cstr(a[0]) : NULL;
    FILE *f = path ? fopen(path, "rb") : NULL;
    return turi_int((int64_t)(intptr_t)f);
}

/* io-fread-chunk [fp :int buf :int] :int -- fread up to 4096 bytes; return bytes read. */
static TuriValue native_io_fread_chunk(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_int(0);
    FILE *fp  = (FILE *)(intptr_t)a[0].as_int;
    void *buf = (void *)(intptr_t)a[1].as_int;
    if (!fp || !buf) return turi_int(0);
    return turi_int((int64_t)fread(buf, 1, 4096, fp));
}

/* io-fclose [fp :int] :nil -- fclose a FILE*. */
static TuriValue native_io_fclose(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n >= 1 && a[0].as_int) fclose((FILE *)(intptr_t)a[0].as_int);
    return turi_nil();
}

/* io-remove [path :cstr] :nil -- remove a file. */
static TuriValue native_io_remove(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    const char *path = (n >= 1) ? tv_to_cstr(a[0]) : NULL;
    if (path) remove(path);
    return turi_nil();
}

/* io-buf-new [] :int -- malloc 4096 bytes; return pointer as int64. */
static TuriValue native_io_buf_new(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud;
    return turi_int((int64_t)(intptr_t)malloc(4096));
}

/* io-buf-free [buf :int] :nil -- free a buffer. */
static TuriValue native_io_buf_free(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n >= 1 && a[0].as_int) free((void *)(intptr_t)a[0].as_int);
    return turi_nil();
}

/* io-alloc [n :int v :int] :int -- malloc n bytes filled with byte v. */
static TuriValue native_io_alloc(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    size_t sz  = (n > 0 && a[0].as_int > 0) ? (size_t)a[0].as_int : 0;
    int    val = (n > 1) ? (int)a[1].as_int : 0;
    void *buf = sz ? malloc(sz) : NULL;
    if (buf) memset(buf, val, sz);
    return turi_int((int64_t)(intptr_t)buf);
}

/* io-free [buf :int] :nil -- free an io-alloc'd buffer. */
static TuriValue native_io_free(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n >= 1 && a[0].as_int) free((void *)(intptr_t)a[0].as_int);
    return turi_nil();
}

/* io-fopen-write [path :cstr] :int -- fopen "wb", return FILE* as int64. */
static TuriValue native_io_fopen_write(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    const char *path = (n >= 1) ? tv_to_cstr(a[0]) : NULL;
    FILE *f = path ? fopen(path, "wb") : NULL;
    return turi_int((int64_t)(intptr_t)f);
}

/* io-fwrite-chunk [fp :int buf :int offset :int chunk :int] :int -- fwrite; return bytes. */
static TuriValue native_io_fwrite_chunk(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 4) return turi_int(0);
    FILE *fp    = (FILE *)(intptr_t)a[0].as_int;
    char *buf   = (char *)(intptr_t)a[1].as_int;
    int64_t off = a[2].as_int;
    int64_t len = a[3].as_int;
    if (!fp || !buf || len <= 0) return turi_int(0);
    return turi_int((int64_t)fwrite(buf + off, 1, (size_t)len, fp));
}

/* -------------------------------------------------------------------------
 * Whole-benchmark native implementations for benchmarks whose logic is
 * written entirely in inline-C (legitimate platform I/O or concurrency tests).
 * ---------------------------------------------------------------------- */

/* random-access-bench [file_size :int n_reads :int] :int */
static TuriValue native_random_access_bench(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_int(0);
    int64_t file_size = a[0].as_int;
    int64_t n_reads   = a[1].as_int;
    const char *path  = "/tmp/bench_io_random_tur.bin";
    char wbuf[4096];
    FILE *fw = fopen(path, "wb");
    if (!fw) return turi_int(-1);
    int64_t rem = file_size;
    int seq = 0;
    while (rem > 0) {
        int64_t chunk = rem < 4096 ? rem : 4096;
        for (int64_t i = 0; i < chunk; i++) wbuf[i] = (char)(seq++ & 0xFF);
        fwrite(wbuf, 1, (size_t)chunk, fw);
        rem -= chunk;
    }
    fclose(fw);
    FILE *fr = fopen(path, "rb");
    if (!fr) return turi_int(-1);
    uint64_t state = 12345678ULL;
    int64_t  checksum = 0;
    unsigned char byte;
    for (int64_t i = 0; i < n_reads; i++) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        int64_t offset = (int64_t)(state >> 1) % file_size;
        fseek(fr, (long)offset, SEEK_SET);
        if (fread(&byte, 1, 1, fr)) checksum += byte;
    }
    fclose(fr);
    remove(path);
    return turi_int(checksum);
}

/* ring_worker_nat: pthread worker for the thread-ring benchmark. */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             ready;
    int64_t         token;
} TRSlot_nat;
typedef struct { TRSlot_nat *ring; int id; int n; } TRArg_nat;
static void *ring_worker_nat(void *vp) {
    TRArg_nat *a = (TRArg_nat *)vp;
    TRSlot_nat *me   = &a->ring[a->id];
    TRSlot_nat *next = &a->ring[(a->id + 1) % a->n];
    while (1) {
        pthread_mutex_lock(&me->mu);
        while (!me->ready) pthread_cond_wait(&me->cv, &me->mu);
        int64_t tok = me->token; me->ready = 0;
        pthread_mutex_unlock(&me->mu);
        int64_t out = tok > 0 ? tok - 1 : tok;
        pthread_mutex_lock(&next->mu);
        next->token = out; next->ready = 1;
        pthread_cond_signal(&next->cv);
        pthread_mutex_unlock(&next->mu);
        if (tok <= 0) return NULL;
    }
}

/* run-ring [n_threads :int messages :int] :nil */
static TuriValue native_run_ring(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_nil();
    int n_threads = (int)a[0].as_int;
    int messages  = (int)a[1].as_int;
    if (n_threads <= 0) return turi_nil();
    TRSlot_nat *ring = (TRSlot_nat *)calloc((size_t)n_threads, sizeof(TRSlot_nat));
    for (int i = 0; i < n_threads; i++) {
        pthread_mutex_init(&ring[i].mu, NULL);
        pthread_cond_init(&ring[i].cv, NULL);
    }
    TRArg_nat *targs = (TRArg_nat *)malloc((size_t)n_threads * sizeof(TRArg_nat));
    for (int i = 0; i < n_threads; i++) {
        targs[i].ring = ring; targs[i].id = i; targs[i].n = n_threads;
    }
    pthread_t *threads = (pthread_t *)malloc((size_t)n_threads * sizeof(pthread_t));
    for (int i = 0; i < n_threads; i++)
        pthread_create(&threads[i], NULL, ring_worker_nat, &targs[i]);
    pthread_mutex_lock(&ring[0].mu);
    ring[0].token = messages; ring[0].ready = 1;
    pthread_cond_signal(&ring[0].cv);
    pthread_mutex_unlock(&ring[0].mu);
    for (int i = 0; i < n_threads; i++) pthread_join(threads[i], NULL);
    printf("done\n");
    free(threads); free(targs); free(ring);
    return turi_nil();
}

/* run-nbody [n_bodies :int steps :int] :nil */
static TuriValue native_run_nbody(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_nil();
    int n_bodies = (int)a[0].as_int;
    int steps    = (int)a[1].as_int;
    if (n_bodies <= 0) return turi_nil();
    typedef struct { double x,y,z,vx,vy,vz,mass; } NBody_nat;
    NBody_nat *b = (NBody_nat *)calloc((size_t)n_bodies, sizeof(NBody_nat));
    uint64_t state = 42;
    for (int i = 0; i < n_bodies; i++) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        b[i].x = (double)(int64_t)(state >> 32) / 1e8;
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        b[i].y = (double)(int64_t)(state >> 32) / 1e8;
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        b[i].z = (double)(int64_t)(state >> 32) / 1e8;
        b[i].vx = b[i].vy = b[i].vz = 0.0;
        b[i].mass = 1.0 + (i % 5) * 0.5;
    }
    for (int s = 0; s < steps; s++) {
        for (int i = 0; i < n_bodies; i++)
            for (int j = i + 1; j < n_bodies; j++) {
                double dx = b[j].x-b[i].x, dy = b[j].y-b[i].y, dz = b[j].z-b[i].z;
                double dist = sqrt(dx*dx+dy*dy+dz*dz) + 1e-10;
                double f = b[i].mass * b[j].mass / (dist*dist*dist);
                b[i].vx+=f*dx; b[i].vy+=f*dy; b[i].vz+=f*dz;
                b[j].vx-=f*dx; b[j].vy-=f*dy; b[j].vz-=f*dz;
            }
        for (int i = 0; i < n_bodies; i++) {
            b[i].x += b[i].vx; b[i].y += b[i].vy; b[i].z += b[i].vz;
        }
    }
    double ke = 0;
    for (int i = 0; i < n_bodies; i++)
        ke += 0.5 * b[i].mass * (b[i].vx*b[i].vx + b[i].vy*b[i].vy + b[i].vz*b[i].vz);
    printf("%.4f\n", ke);
    free(b);
    return turi_nil();
}

/* run-raytracer [width :int height :int] :int */
static TuriValue native_run_raytracer(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2) return turi_int(0);
    int64_t width  = a[0].as_int;
    int64_t height = a[1].as_int;
    typedef struct { double x, y, z; } RT_Vec3;
    typedef struct { RT_Vec3 center; double radius; } RT_Sphere;
#define RT_ADD(a,b) ((RT_Vec3){(a).x+(b).x,(a).y+(b).y,(a).z+(b).z})
#define RT_SUB(a,b) ((RT_Vec3){(a).x-(b).x,(a).y-(b).y,(a).z-(b).z})
#define RT_SCALE(v,s) ((RT_Vec3){(v).x*(s),(v).y*(s),(v).z*(s)})
#define RT_DOT(a,b) ((a).x*(b).x+(a).y*(b).y+(a).z*(b).z)
    RT_Sphere spheres[] = {{{0,0,-5},1.0}, {{2,0,-7},1.5}, {{-3,0,-6},0.8}};
    RT_Vec3 lraw = {1, 1, -1};
    double llen = sqrt(RT_DOT(lraw, lraw)) + 1e-15;
    RT_Vec3 light = RT_SCALE(lraw, 1.0 / llen);
    RT_Vec3 origin = {0, 0, 0};
    int64_t checksum = 0;
    for (int64_t y = 0; y < height; y++) {
        for (int64_t x = 0; x < width; x++) {
            double u = ((double)x / width) * 2 - 1;
            double v = ((double)y / height) * 2 - 1;
            RT_Vec3 dv = {u, v, -1};
            double dlen = sqrt(RT_DOT(dv, dv)) + 1e-15;
            RT_Vec3 dir = RT_SCALE(dv, 1.0 / dlen);
            double best = 1e18; int bi = -1;
            for (int i = 0; i < 3; i++) {
                RT_Vec3 oc = RT_SUB(origin, spheres[i].center);
                double aa = RT_DOT(dir, dir), b2 = RT_DOT(oc, dir);
                double c = RT_DOT(oc, oc) - spheres[i].radius * spheres[i].radius;
                double d = b2*b2 - aa*c;
                if (d >= 0) {
                    double t = (-b2 - sqrt(d)) / aa;
                    if (t > 0.001 && t < best) { best = t; bi = i; }
                }
            }
            if (bi >= 0) {
                RT_Vec3 hp = RT_ADD(origin, RT_SCALE(dir, best));
                RT_Vec3 nv = RT_SUB(hp, spheres[bi].center);
                double nlen2 = sqrt(RT_DOT(nv, nv)) + 1e-15;
                RT_Vec3 norm = RT_SCALE(nv, 1.0 / nlen2);
                double diff = RT_DOT(norm, light);
                if (diff < 0) diff = 0;
                checksum += (int64_t)(diff * 255);
            }
        }
    }
#undef RT_ADD
#undef RT_SUB
#undef RT_SCALE
#undef RT_DOT
    return turi_int(checksum);
}

/* stdlib/time.tur natives.  time.tur's bodies are inline-C (nanosleep, the
 * __tur_mock_cap struct), which the interpreter cannot run.  The
 * Mock-Time capability is the only deterministic, printable clock; model it as
 * a one-word heap cell holding the current mock time (ms).  sleep-ms is a no-op
 * under --interpret (deterministic; the interpreter has no wall clock to
 * advance), matching the fixtures that only assert on mock time. */
static TuriValue native_time_mock_create(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    int64_t *cell = (int64_t *)malloc(sizeof(int64_t));
    if (!cell) return turi_int(0);
    cell[0] = 0;
    return turi_int((int64_t)(intptr_t)cell);
}
static TuriValue native_time_mock_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n > 0 && a[0].as_int) free((void *)(intptr_t)a[0].as_int);
    return turi_nil();
}
static TuriValue native_time_mock_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n >= 2 && a[0].as_int) ((int64_t *)(intptr_t)a[0].as_int)[0] = a[1].as_int;
    return turi_nil();
}
static TuriValue native_time_mock_get(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n >= 1 && a[0].as_int) return turi_int(((int64_t *)(intptr_t)a[0].as_int)[0]);
    return turi_int(0);
}
static TuriValue native_time_sleep_ms(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_nil();  /* deterministic no-op under --interpret */
}

/* stdlib/reactor.tur: the Reactor handle ops are thin shims over the tur_reactor_*
 * runtime (src/async/reactor.c) -- reactor-new's inline-C body and reactor-free/
 * reactor-poll's extern-c calls.  The tree-walker has no extern-c symbol table
 * and cannot run the inline-C, so bind the runtime entry points by their C names
 * (and reactor-new by name, overriding its inline-C body).  The handle is a
 * pointer carried as int64, matching the compiled :ptr<void> carrier. */
extern void *tur_reactor_new(void);
extern void  tur_reactor_free(void *r);
extern int64_t tur_reactor_poll(void *r, int64_t timeout_ms);
static TuriValue native_reactor_new(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)a; (void)n; (void)ud;
    return turi_int((int64_t)(intptr_t)tur_reactor_new());
}
static TuriValue native_reactor_free(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n >= 1 && a[0].as_int) tur_reactor_free((void *)(intptr_t)a[0].as_int);
    return turi_nil();
}
static TuriValue native_reactor_poll(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    if (n < 2 || a[0].as_int == 0) return turi_int(0);
    return turi_int(tur_reactor_poll((void *)(intptr_t)a[0].as_int, a[1].as_int));
}

void wk_register_stdlib_natives(TuriEnv *env) {
    /* stdlib/time.tur (inline-C; Mock-Time capability + sleep-ms) */
    turi_env_register_native(env, "Mock-Time",       native_time_mock_create, NULL);
    turi_env_register_native(env, "Mock-Time-free",  native_time_mock_free,   NULL);
    turi_env_register_native(env, "mock-time-set",   native_time_mock_set,    NULL);
    turi_env_register_native(env, "mock-time-get",   native_time_mock_get,    NULL);
    turi_env_register_native(env, "sleep-ms",        native_time_sleep_ms,    NULL);
    /* Option/some/none */
    turi_env_register_native(env, "some",            native_some,            NULL);
    turi_env_register_native(env, "option-eq?",      native_option_eq,       NULL);
    turi_env_register_native(env, "none",            native_none,            NULL);
    turi_env_register_native(env, "some?",           native_some_pred,       NULL);
    turi_env_register_native(env, "option-unwrap",   native_option_unwrap,   NULL);
    turi_env_register_native(env, "option-value",    native_option_value,    NULL);
    turi_env_register_native(env, "option-free",     native_option_free,     NULL);
    turi_env_register_native(env, "option-unwrap-or",native_option_unwrap_or,NULL);
    /* option.tur names this inline-C op `unwrap-or` (not `option-unwrap-or`); the
     * override only fires when registered under the real function name. */
    turi_env_register_native(env, "unwrap-or",       native_option_unwrap_or,NULL);
    /* unwrap-or-carrier (option.tur Track A shim) is inline-C with identical
     * semantics to unwrap-or: extract the carrier Option's value or return the
     * default.  Register the same native so --interpret does not trip over the
     * inline-C body. */
    turi_env_register_native(env, "unwrap-or-carrier",native_option_unwrap_or,NULL);
    turi_env_register_native(env, "option-must",     native_option_must,     NULL);
    turi_env_register_native(env, "option-expect",   native_option_expect,   NULL);
    /* kleisli.tur: fat-closure carrier apply (TUR_APPLY1) -> turi_call. */
    turi_env_register_native(env, "k-apply-raw",     native_k_apply_raw,     NULL);
    /* Result/ok/err */
    turi_env_register_native(env, "ok",              native_ok,              NULL);
    turi_env_register_native(env, "err",             native_err,             NULL);
    turi_env_register_native(env, "ok?",             native_ok_pred,         NULL);
    turi_env_register_native(env, "err?",            native_err_pred,        NULL);
    turi_env_register_native(env, "ok-val",          native_ok_val,          NULL);
    turi_env_register_native(env, "err-val",         native_err_val,         NULL);
    turi_env_register_native(env, "result-panic",    native_result_panic,    NULL);
    turi_env_register_native(env, "result-unwrap",   native_result_unwrap,   NULL);
    turi_env_register_native(env, "result-unwrap-or",native_result_unwrap_or,NULL);
    turi_env_register_native(env, "result-unwrap-err",native_result_unwrap_err,NULL);
    turi_env_register_native(env, "ok-val-ptr",      native_ok_val_ptr,      NULL);
    turi_env_register_native(env, "err-val-ptr",     native_err_val_ptr,     NULL);
    turi_env_register_native(env, "result-eq?",      native_result_eq,       NULL);
    turi_env_register_native(env, "result-map-err",  native_result_map_err,  NULL);
    turi_env_register_native(env, "result-flat-map", native_result_flat_map, NULL);
    turi_env_register_native(env, "result-or",       native_result_or,       NULL);
    turi_env_register_native(env, "result-or-else",  native_result_or_else,  NULL);
    turi_env_register_native_typed(env, "result-display",  native_result_display,  NULL, TUR_NRT_CSTR);
    turi_env_register_native_typed(env, "result-debug",    native_result_debug,    NULL, TUR_NRT_CSTR);
    turi_env_register_native_typed(env, "result-error-message", native_result_error_message, NULL, TUR_NRT_CSTR);
    turi_env_register_native(env, "result-free",     native_result_free,     NULL);
    turi_env_register_native(env, "result-must",     native_result_must,     NULL);
    turi_env_register_native(env, "result-must-msg", native_result_must_msg, NULL);
    turi_env_register_native(env, "result-expect",   native_result_must_msg, NULL);
    /* String conversion */
    turi_env_register_native(env, "int->str",        native_int_to_str,      NULL);
    turi_env_register_native(env, "str->int",        native_str_to_int,      NULL);
    turi_env_register_native(env, "strcmp",          native_strcmp_fn,       NULL);
    /* Layout-exact string builders (interp-string-natives-and-range-show-plan
     * Phase 0): shims over the inline-C str-concat / cstr-len / cstr-nth the
     * tree-walker cannot run. Same binding names, same NUL-terminated cstr ABI.
     * cstr-sub (the substring builder the pure-Turmeric re.tur engine reads
     * output through) and cstr-eq? (content equality) ride the same shim
     * cluster. */
    turi_env_register_native(env, "str-concat",      native_str_concat,      NULL);
    turi_env_register_native(env, "cstr-len",        native_cstr_len,        NULL);
    turi_env_register_native(env, "cstr-nth",        native_cstr_nth,        NULL);
    turi_env_register_native(env, "cstr-sub",        native_cstr_sub,        NULL);
    turi_env_register_native(env, "cstr-eq?",        native_cstr_eq,         NULL);
    /* quote-list-data-plan: stdlib/datum.tur's inline-C helpers. */
    turi_env_register_native(env, "datum-cat-",       native_datum_cat,       NULL);
    turi_env_register_native(env, "datum-int-str-",   native_datum_int_str,   NULL);
    turi_env_register_native(env, "datum-float-str-", native_datum_float_str, NULL);
    turi_env_register_native(env, "datum-quote-str-", native_datum_quote_str, NULL);
    turi_env_register_native(env, "datum-str=?-",     native_datum_str_eq,    NULL);
    /* Common math/array fixture helpers */
    turi_env_register_native(env, "c-abs",           native_c_abs,           NULL);
    turi_env_register_native(env, "popcount",        native_popcount,        NULL);
    turi_env_register_native(env, "flat-new",        native_flat_new,        NULL);
    turi_env_register_native(env, "flat-get",        native_flat_get,        NULL);
    turi_env_register_native(env, "flat-set",        native_flat_set,        NULL);
    /* Slice operations */
    turi_env_register_native(env, "slice-new",       native_slice_new,       NULL);
    turi_env_register_native(env, "slice-len",       native_slice_len,       NULL);
    turi_env_register_native(env, "slice-get",       native_slice_get,       NULL);
    turi_env_register_native(env, "slice-free",      native_slice_free,      NULL);
    /* Common fixture helpers: int-val, alloc-int, alloc-key, alloc-str, ptr= */
    turi_env_register_native(env, "int-val",         native_int_val,         NULL);
    turi_env_register_native(env, "alloc-int",       native_alloc_int,       NULL);
    turi_env_register_native(env, "alloc-key",       native_alloc_int,       NULL);
    turi_env_register_native(env, "alloc-str",       native_alloc_str,       NULL);
    turi_env_register_native(env, "cstr-free",       native_cstr_free,       NULL);
    turi_env_register_native(env, "ptr=",            native_ptr_eq,          NULL);
    /* Typed-list (list.tur) carrier-level ops.  list-head / list-tail reuse the
     * existing native_list_head / native_list_tail (which handle BOTH a real
     * TuriStruct Cons and the { head, tail } carrier box); list-length is new.
     *
     * tcons is deliberately NOT overridden: its stdlib body is a plain
     * `(make-struct Cons ...)` the interpreter runs directly, producing a
     * TURI_STRUCT -- identical to tcons-of and to what the `list` macro builds.
     * Shadowing it with native_cons (a malloc'd carrier box) made list-concat,
     * which returns a struct-chain l2 unchanged at its base case and then wraps
     * it with tcons, splice a struct value's bits into a carrier tail slot; a
     * later list-length walked that garbage pointer and crashed.  Letting tcons
     * resolve to its defn keeps every constructor on one representation. */
    turi_env_register_native(env, "list-head",       native_list_head,       NULL);
    turi_env_register_native(env, "list-tail",       native_list_tail,       NULL);
    turi_env_register_native(env, "list-length",     native_list_length,     NULL);
    /* stdlib/reactor.tur handle ops (inline-C / extern-c over tur_reactor_*). */
    turi_env_register_native(env, "reactor-new",      native_reactor_new,    NULL);
    turi_env_register_native(env, "tur_reactor_new",  native_reactor_new,    NULL);
    turi_env_register_native(env, "tur_reactor_free", native_reactor_free,   NULL);
    turi_env_register_native(env, "tur_reactor_poll", native_reactor_poll,   NULL);
    /* Free monad (free.tur): #{Unsafe} inline-C bodies re-implemented over the
     * PureFree/Suspend TuriStruct + turi_call continuation. */
    turi_env_register_native(env, "free-bind",       native_free_bind,       NULL);
    turi_env_register_native(env, "free-run",        native_free_run,        NULL);
    turi_env_register_native(env, "str->int-checked", native_str_to_int_checked, NULL);
    /* Grid (grid.tur): raw-buffer inline-C re-implemented over the matching
     * { data, width, height, cx, cy } header. */
    turi_env_register_native(env, "grid-new",        native_grid_new,        NULL);
    turi_env_register_native(env, "grid-get",        native_grid_get,        NULL);
    turi_env_register_native(env, "grid-set!",       native_grid_set,        NULL);
    turi_env_register_native(env, "grid-width",      native_grid_width,      NULL);
    turi_env_register_native(env, "grid-height",     native_grid_height,     NULL);
    turi_env_register_native(env, "grid-free",       native_grid_free,       NULL);
    /* SizedBuf (sized-buf.tur): __sized-buf-*-raw inline-C over { len, data }. */
    turi_env_register_native(env, "__sized-buf-new-raw",        native_sbuf_new_raw,        NULL);
    turi_env_register_native(env, "__sized-buf-new-zeroed-raw", native_sbuf_new_zeroed_raw, NULL);
    turi_env_register_native(env, "__sized-buf-free-raw",       native_sbuf_free_raw,       NULL);
    turi_env_register_native(env, "__sized-buf-len-raw",        native_sbuf_len_raw,        NULL);
    turi_env_register_native(env, "__sized-buf-get-raw",        native_sbuf_get_raw,        NULL);
    turi_env_register_native(env, "__sized-buf-set!-raw",       native_sbuf_set_raw,        NULL);
    turi_env_register_native(env, "__sized-buf-fill!-raw",      native_sbuf_fill_raw,       NULL);
    turi_env_register_native(env, "__sized-buf-copy!-raw",      native_sbuf_copy_raw,       NULL);
    turi_env_register_native(env, "__sized-buf-sum-raw",        native_sbuf_sum_raw,        NULL);
    turi_env_register_native(env, "__sized-buf-min-raw",        native_sbuf_min_raw,        NULL);
    turi_env_register_native(env, "__sized-buf-max-raw",        native_sbuf_max_raw,        NULL);
    /* Typed numeric arrays (numvec.tur): every inline-C body, by its public name. */
    turi_env_register_native(env, "f64vec-new", native_f64vec_new, NULL);
    turi_env_register_native(env, "f64vec-free", native_f64vec_free, NULL);
    turi_env_register_native(env, "f64vec-copy", native_f64vec_copy, NULL);
    turi_env_register_native(env, "f64vec-len", native_f64vec_len, NULL);
    turi_env_register_native(env, "f64vec-ref", native_f64vec_ref, NULL);
    turi_env_register_native(env, "f64vec-set!", native_f64vec_set, NULL);
    turi_env_register_native(env, "f32vec-new", native_f32vec_new, NULL);
    turi_env_register_native(env, "f32vec-free", native_f32vec_free, NULL);
    turi_env_register_native(env, "f32vec-copy", native_f32vec_copy, NULL);
    turi_env_register_native(env, "f32vec-len", native_f32vec_len, NULL);
    turi_env_register_native(env, "f32vec-ref", native_f32vec_ref, NULL);
    turi_env_register_native(env, "f32vec-set!", native_f32vec_set, NULL);
    turi_env_register_native(env, "i64vec-new", native_i64vec_new, NULL);
    turi_env_register_native(env, "i64vec-free", native_i64vec_free, NULL);
    turi_env_register_native(env, "i64vec-copy", native_i64vec_copy, NULL);
    turi_env_register_native(env, "i64vec-len", native_i64vec_len, NULL);
    turi_env_register_native(env, "i64vec-ref", native_i64vec_ref, NULL);
    turi_env_register_native(env, "i64vec-set!", native_i64vec_set, NULL);
    turi_env_register_native(env, "i32vec-new", native_i32vec_new, NULL);
    turi_env_register_native(env, "i32vec-free", native_i32vec_free, NULL);
    turi_env_register_native(env, "i32vec-copy", native_i32vec_copy, NULL);
    turi_env_register_native(env, "i32vec-len", native_i32vec_len, NULL);
    turi_env_register_native(env, "i32vec-ref", native_i32vec_ref, NULL);
    turi_env_register_native(env, "i32vec-set!", native_i32vec_set, NULL);
    turi_env_register_native(env, "u8vec-new", native_u8vec_new, NULL);
    turi_env_register_native(env, "u8vec-free", native_u8vec_free, NULL);
    turi_env_register_native(env, "u8vec-copy", native_u8vec_copy, NULL);
    turi_env_register_native(env, "u8vec-len", native_u8vec_len, NULL);
    turi_env_register_native(env, "u8vec-ref", native_u8vec_ref, NULL);
    turi_env_register_native(env, "u8vec-set!", native_u8vec_set, NULL);
    turi_env_register_native(env, "f64vec-ref-unchecked", native_f64vec_ref_unchecked, NULL);
    turi_env_register_native(env, "f64vec-set-unchecked!", native_f64vec_set_unchecked, NULL);
    turi_env_register_native(env, "f64vec-same-len__", native_f64vec_same_len, NULL);
    turi_env_register_native(env, "f64vec-view", native_f64vec_view, NULL);
    turi_env_register_native(env, "f64vec-view-ref", native_f64vec_view_ref, NULL);
    turi_env_register_native(env, "f64vec-view-set!", native_f64vec_view_set, NULL);
    turi_env_register_native(env, "f32vec-ref-unchecked", native_f32vec_ref_unchecked, NULL);
    turi_env_register_native(env, "f32vec-set-unchecked!", native_f32vec_set_unchecked, NULL);
    turi_env_register_native(env, "f32vec-same-len__", native_f32vec_same_len, NULL);
    turi_env_register_native(env, "f32vec-view", native_f32vec_view, NULL);
    turi_env_register_native(env, "f32vec-view-ref", native_f32vec_view_ref, NULL);
    turi_env_register_native(env, "f32vec-view-set!", native_f32vec_view_set, NULL);
    turi_env_register_native(env, "i64vec-ref-unchecked", native_i64vec_ref_unchecked, NULL);
    turi_env_register_native(env, "i64vec-set-unchecked!", native_i64vec_set_unchecked, NULL);
    turi_env_register_native(env, "i64vec-same-len__", native_i64vec_same_len, NULL);
    turi_env_register_native(env, "i64vec-view", native_i64vec_view, NULL);
    turi_env_register_native(env, "i64vec-view-ref", native_i64vec_view_ref, NULL);
    turi_env_register_native(env, "i64vec-view-set!", native_i64vec_view_set, NULL);
    turi_env_register_native(env, "i32vec-ref-unchecked", native_i32vec_ref_unchecked, NULL);
    turi_env_register_native(env, "i32vec-set-unchecked!", native_i32vec_set_unchecked, NULL);
    turi_env_register_native(env, "i32vec-same-len__", native_i32vec_same_len, NULL);
    turi_env_register_native(env, "i32vec-view", native_i32vec_view, NULL);
    turi_env_register_native(env, "i32vec-view-ref", native_i32vec_view_ref, NULL);
    turi_env_register_native(env, "i32vec-view-set!", native_i32vec_view_set, NULL);
    turi_env_register_native(env, "u8vec-ref-unchecked", native_u8vec_ref_unchecked, NULL);
    turi_env_register_native(env, "u8vec-set-unchecked!", native_u8vec_set_unchecked, NULL);
    turi_env_register_native(env, "u8vec-same-len__", native_u8vec_same_len, NULL);
    turi_env_register_native(env, "u8vec-view", native_u8vec_view, NULL);
    turi_env_register_native(env, "u8vec-view-ref", native_u8vec_view_ref, NULL);
    turi_env_register_native(env, "u8vec-view-set!", native_u8vec_view_set, NULL);
    numvec_kernels_register(env);
    simd_natives_register(env);
    turi_env_register_native(env, "mutmap-new",      native_mutmap_new,      NULL);
    turi_env_register_native(env, "mutmap-len",      native_mutmap_len,      NULL);
    turi_env_register_native(env, "mutmap-set!",     native_mutmap_set,      NULL);
    turi_env_register_native(env, "mutmap-get",      native_mutmap_get,      NULL);
    turi_env_register_native(env, "mutmap-has?",     native_mutmap_has,      NULL);
    turi_env_register_native(env, "mutmap-delete!",  native_mutmap_delete,   NULL);
    /* mutmap-eq? / mutmap-eq-loop are pure-Turmeric; the slot accessors they
     * walk are native (the simple inline-C executor reads them, but registering
     * keeps the interpreter on the same self-contained open-addressing layout). */
    turi_env_register_native(env, "mutmap-cap",            native_mutmap_cap,           NULL);
    turi_env_register_native(env, "mutmap-slot-occupied?", native_mutmap_slot_occupied, NULL);
    turi_env_register_native(env, "mutmap-slot-hash",      native_mutmap_slot_hash,     NULL);
    turi_env_register_native(env, "mutmap-slot-key",       native_mutmap_slot_key,      NULL);
    turi_env_register_native(env, "mutmap-slot-value",     native_mutmap_slot_value,    NULL);
    /* Public mutmap-eq? still delegates to the inline-C storage core. */
    turi_env_register_native(env, "mutmap-storage-field__", native_mutmap_storage_field, NULL);
    turi_env_register_native(env, "mutmap-eq-storage?",     native_mutmap_eq_storage,    NULL);
    turi_env_register_native(env, "mutmap-free",     native_mutmap_free,     NULL);
    turi_env_register_native(env, "result-collect",  native_result_collect,  NULL);
    turi_env_register_native(env, "result-partition",native_result_partition, NULL);
    turi_env_register_native(env, "result-partition-ok", native_result_partition_ok, NULL);
    turi_env_register_native(env, "result-partition-err", native_result_partition_err, NULL);
    /* List operations for benchmark arg parsing and list_ops benchmark */
    turi_env_register_native(env, "nil-value",         native_nil_value,       NULL);
    turi_env_register_native(env, "cons",              native_cons,            NULL);
    turi_env_register_native(env, "list-nil?",         native_list_nil_pred,   NULL);
    turi_env_register_native(env, "head",              native_list_head,       NULL);
    turi_env_register_native(env, "tail",              native_list_tail,       NULL);
    /* Benchmark micro-helpers */
    turi_env_register_native(env, "cstr->parse-int",  native_cstr_parse_int,  NULL);
    turi_env_register_native(env, "bit-shr",           native_bit_shr,         NULL);
    turi_env_register_native(env, "bit-xor",           native_bit_xor,         NULL);
    turi_env_register_native(env, "println-float",     native_println_float,   NULL);
    /* r7rs-lang-plan R8: the port and printer primitives (R6's single
     * write primitive, r7rs-write-cstr-to__, is gone -- a stale native under
     * a name the prelude no longer defines would still be callable). */
    turi_env_register_native(env, "r7rs-io-new__", native_r7rs_io_new, NULL);
    turi_env_register_native(env, "r7rs-io-std__", native_r7rs_io_std, NULL);
    turi_env_register_native(env, "r7rs-io-open__", native_r7rs_io_open, NULL);
    turi_env_register_native(env, "r7rs-io-ok?__", native_r7rs_io_ok, NULL);
    turi_env_register_native(env, "r7rs-io-ready?__", native_r7rs_io_ready, NULL);
    turi_env_register_native(env, "r7rs-io-add__", native_r7rs_io_add, NULL);
    turi_env_register_native(env, "r7rs-io-add-byte__", native_r7rs_io_add_byte, NULL);
    turi_env_register_native(env, "r7rs-io-peek__", native_r7rs_io_peek, NULL);
    turi_env_register_native(env, "r7rs-io-skip__", native_r7rs_io_skip, NULL);
    turi_env_register_native(env, "r7rs-io-str__", native_r7rs_io_str, NULL);
    turi_env_register_native(env, "r7rs-io-len__", native_r7rs_io_len, NULL);
    turi_env_register_native(env, "r7rs-io-byte-ref__", native_r7rs_io_byte_ref, NULL);
    turi_env_register_native(env, "r7rs-io-flush__", native_r7rs_io_flush, NULL);
    turi_env_register_native(env, "r7rs-io-close__", native_r7rs_io_close, NULL);
    turi_env_register_native(env, "r7rs-io-free__", native_r7rs_io_free, NULL);
    turi_env_register_native(env, "r7rs-cstr-free__", native_r7rs_cstr_free, NULL);
    turi_env_register_native(env, "r7rs-idtab-new__", native_r7rs_idtab_new, NULL);
    turi_env_register_native(env, "r7rs-idtab-get__", native_r7rs_idtab_get, NULL);
    turi_env_register_native(env, "r7rs-idtab-put__", native_r7rs_idtab_put, NULL);
    turi_env_register_native(env, "r7rs-idtab-count__", native_r7rs_idtab_count, NULL);
    turi_env_register_native(env, "r7rs-idtab-free__", native_r7rs_idtab_free, NULL);
    turi_env_register_native(env, "r7rs-escape-string__", native_r7rs_escape_string, NULL);
    turi_env_register_native(env, "r7rs-symbol-plain?__", native_r7rs_symbol_plain, NULL);
    turi_env_register_native(env, "r7rs-bar-symbol__", native_r7rs_bar_symbol, NULL);
    turi_env_register_native(env, "r7rs-exit__",       native_r7rs_exit,        NULL);
    turi_env_register_native(env, "r7rs-current-second",   native_r7rs_current_second, NULL);
    turi_env_register_native(env, "r7rs-current-jiffy",    native_r7rs_current_jiffy,  NULL);
    turi_env_register_native(env, "r7rs-args-head__",      native_r7rs_args_head,      NULL);
    turi_env_register_native(env, "r7rs-args-tail__",      native_r7rs_args_tail,      NULL);
    turi_env_register_native(env, "r7rs-getenv-set?__",    native_r7rs_getenv_set,     NULL);
    turi_env_register_native(env, "r7rs-getenv__",         native_r7rs_getenv,         NULL);
    turi_env_register_native(env, "r7rs-environ-count__",  native_r7rs_environ_count,  NULL);
    turi_env_register_native(env, "r7rs-environ-name__",   native_r7rs_environ_name,   NULL);
    turi_env_register_native(env, "r7rs-environ-value__",  native_r7rs_environ_value,  NULL);
    turi_env_register_native(env, "r7rs-file-exists-c__",  native_r7rs_file_exists,    NULL);
    turi_env_register_native(env, "r7rs-unlink__",         native_r7rs_unlink,         NULL);
    /* r7rs-lang-plan T5: the prelude's re-entrant call/cc. */
    turi_env_register_native(env, "r7rs-cont-capture__",  native_r7rs_cont_capture,  NULL);
    turi_set_pool_sweep_hook(r7k_pool_sweep);   /* turi-dropped-closures-kept-until-teardown */
    turi_env_register_native(env, "r7rs-cont-resumed?__", native_r7rs_cont_resumed,  NULL);
    turi_env_register_native(env, "r7rs-cont-null?__",    native_r7rs_cont_null,     NULL);
    turi_env_register_native(env, "r7rs-cont-here?__",    native_r7rs_cont_here,     NULL);
    turi_env_register_native(env, "r7rs-cont-restore__",  native_r7rs_cont_restore,  NULL);
    turi_env_register_native(env, "r7rs-cont-resumable?__", native_r7rs_cont_resumable, NULL);
    turi_env_register_native(env, "r7rs-cont-hooks-install__", native_r7rs_cont_hooks_install, NULL);
    turi_env_register_native(env, "r7rs-eval-c-cont-hook__", native_r7rs_eval_c_cont_hook, NULL);
    turi_env_register_native(env, "r7rs-toplevel__",       native_r7rs_toplevel,      NULL);
    /* r7rs-lang-plan T4: stdlib/r7rs/eval.tur. */
    turi_env_register_native(env, "r7rs-eval-c-eval__",             native_r7rs_eval_c_eval,             NULL);
    turi_env_register_native(env, "r7rs-eval-c-load__",             native_r7rs_eval_c_load,             NULL);
    turi_env_register_native(env, "r7rs-eval-c-apply__",            native_r7rs_eval_c_apply,            NULL);
    turi_env_register_native(env, "r7rs-eval-c-push-datum__",       native_r7rs_eval_c_push_datum,       NULL);
    turi_env_register_native(env, "r7rs-eval-c-push-host__",        native_r7rs_eval_c_push_host,        NULL);
    turi_env_register_native(env, "r7rs-eval-c-push-proc__",        native_r7rs_eval_c_push_proc,        NULL);
    turi_env_register_native(env, "r7rs-eval-c-result-text__",      native_r7rs_eval_c_result_text,      NULL);
    turi_env_register_native(env, "r7rs-eval-c-result-id__",        native_r7rs_eval_c_result_id,        NULL);
    turi_env_register_native(env, "r7rs-eval-c-frame-count__",      native_r7rs_eval_c_frame_count,      NULL);
    turi_env_register_native(env, "r7rs-eval-c-frame-kind__",       native_r7rs_eval_c_frame_kind,       NULL);
    turi_env_register_native(env, "r7rs-eval-c-frame-text__",       native_r7rs_eval_c_frame_text,       NULL);
    turi_env_register_native(env, "r7rs-eval-c-frame-id__",         native_r7rs_eval_c_frame_id,         NULL);
    turi_env_register_native(env, "r7rs-eval-c-answer-datum__",     native_r7rs_eval_c_answer_datum,     NULL);
    turi_env_register_native(env, "r7rs-eval-c-answer-host__",      native_r7rs_eval_c_answer_host,      NULL);
    turi_env_register_native(env, "r7rs-eval-c-answer-proc__",      native_r7rs_eval_c_answer_proc,      NULL);
    turi_env_register_native(env, "r7rs-eval-c-answer-unspecified__", native_r7rs_eval_c_answer_unspecified, NULL);
    turi_env_register_native(env, "r7rs-eval-c-answer-raise__",     native_r7rs_eval_c_answer_raise,     NULL);
    turi_env_register_native(env, "r7rs-same-ref__",       native_r7rs_same_ref,        NULL);
    turi_env_register_native(env, "r7rs-dyn-ref__",        native_r7rs_dyn_ref,         NULL);
    turi_env_register_native(env, "r7rs-dyn-set__",        native_r7rs_dyn_set,         NULL);
    turi_env_register_native(env, "r7rs-dyn-unset?__",     native_r7rs_dyn_unset,       NULL);
    turi_env_register_native(env, "r7rs-variadic-fixed__", native_r7rs_variadic_fixed,  NULL);
    turi_env_register_native(env, "r7rs-call-variadic__",  native_r7rs_call_variadic,   NULL);
    /* The inline-C layer of stdlib/r7rs/thread.tur (only an inline-C defn
     * yields to a native of its name); the monitor is a dummy here. */
    turi_env_register_native(env, "r7rs-thread-spawn-c__", native_r7rs_thread_spawn,    NULL);
    turi_env_register_native(env, "r7rs-thread-monitor__", native_r7rs_thread_nop,      NULL);
    turi_env_register_native(env, "r7rs-thread-lock-c__",  native_r7rs_thread_nop,      NULL);
    turi_env_register_native(env, "r7rs-thread-unlock-c__", native_r7rs_thread_nop,     NULL);
    turi_env_register_native(env, "r7rs-thread-notify-c__", native_r7rs_thread_nop,     NULL);
    turi_env_register_native(env, "r7rs-thread-wait-c__",  native_r7rs_thread_wait,     NULL);
    turi_env_register_native(env, "r7rs-thread-sleep__",   native_r7rs_thread_sleep,    NULL);
    turi_env_register_native(env, "r7rs-thread-yield__",   native_r7rs_thread_yield,    NULL);
    turi_env_register_native(env, "r7rs-thread-now__",     native_r7rs_thread_now,      NULL);
    turi_env_register_native(env, "r7rs-identity-word__",  native_r7rs_identity_word,   NULL);
    turi_env_register_native(env, "r7rs-cstr-hash__",      native_r7rs_cstr_hash,       NULL);
    turi_env_register_native(env, "r7rs-blen__",           native_r7rs_string_length,   NULL);
    turi_env_register_native(env, "r7rs-utf8-count__",     native_r7rs_utf8_count,      NULL);
    turi_env_register_native(env, "r7rs-utf8-ref__",       native_r7rs_utf8_ref,        NULL);
    turi_env_register_native(env, "r7rs-utf8-at__",        native_r7rs_utf8_at,         NULL);
    turi_env_register_native(env, "r7rs-string-ref-code__", native_r7rs_string_ref_code, NULL);
    turi_env_register_native(env, "r7rs-string-append2__", native_r7rs_string_append2,  NULL);
    turi_env_register_native(env, "r7rs-type-error-hook-install__", native_r7rs_type_error_hook_install, NULL);
    turi_env_register_native(env, "r7rs-raise-type__", native_r7rs_raise_type, NULL);
    turi_env_register_native(env, "r7rs-bsubstring__",     native_r7rs_substring,       NULL);
    turi_env_register_native(env, "r7rs-cstr<__",          native_r7rs_string_lt,       NULL);
    turi_env_register_native(env, "r7rs-string-of-code__", native_r7rs_string_of_code,  NULL);
    turi_env_register_native(env, "r7rs-int->string__",    native_r7rs_int_to_string,   NULL);
    turi_env_register_native(env, "r7rs-float->string__",  native_r7rs_float_to_string, NULL);
    /* r7rs-lang-plan R5: the numeric tower's inline-C helpers. */
    turi_env_register_native(env, "r7rs-float-nan?__",        native_r7rs_float_nan,          NULL);
    turi_env_register_native(env, "r7rs-float-infinite?__",   native_r7rs_float_infinite,     NULL);
    turi_env_register_native(env, "r7rs-float-integral?__",   native_r7rs_float_integral,     NULL);
    turi_env_register_native(env, "r7rs-int->string-radix__", native_r7rs_int_to_string_radix, NULL);
    turi_env_register_native(env, "r7rs-numsyn-kind__",       native_r7rs_numsyn_kind,        NULL);
    turi_env_register_native(env, "r7rs-numsyn-int__",        native_r7rs_numsyn_int,         NULL);
    turi_env_register_native(env, "r7rs-numsyn-float__",      native_r7rs_numsyn_float,       NULL);
    turi_env_register_native(env, "r7rs-numsyn-why__",        native_r7rs_numsyn_why,         NULL);
    turi_env_register_native(env, "r7rs-numsyn-big__",        native_r7rs_numsyn_big,         NULL);
    turi_env_register_native(env, "r7rs-numsyn-part__",       native_r7rs_numsyn_part,        NULL);
    turi_env_register_native(env, "r7rs-int-ovf?__",          native_r7rs_int_ovf,            NULL);
    turi_env_register_native(env, "r7rs-big-op__",            native_r7rs_big_op,             NULL);
    turi_env_register_native(env, "r7rs-big-cmp__",           native_r7rs_big_cmp,            NULL);
    turi_env_register_native(env, "r7rs-big-cmp-float__",     native_r7rs_big_cmp_float,      NULL);
    turi_env_register_native(env, "r7rs-big->float__",        native_r7rs_big_to_float,       NULL);
    turi_env_register_native(env, "r7rs-float->big__",        native_r7rs_float_to_big,       NULL);
    turi_env_register_native(env, "r7rs-big-radix__",         native_r7rs_big_radix,          NULL);
    turi_env_register_native(env, "r7rs-big-fits?__",         native_r7rs_big_fits,           NULL);
    turi_env_register_native(env, "r7rs-big-int__",           native_r7rs_big_int,            NULL);
    turi_env_register_native(env, "r7rs-exact-of-float__",    native_r7rs_exact_of_float,     NULL);
    turi_env_register_native(env, "r7rs-ratio->float__",      native_r7rs_ratio_to_float,     NULL);
    turi_env_register_native(env, "r7rs-ratio-part__",        native_r7rs_ratio_part,         NULL);
    turi_env_register_native(env, "r7rs-uc-map__",            native_r7rs_uc_map,             NULL);
    turi_env_register_native(env, "r7rs-uc-prop__",           native_r7rs_uc_prop,            NULL);
    turi_env_register_native(env, "r7rs-uc-string__",         native_r7rs_uc_string,          NULL);
    turi_env_register_native(env, "r7rs-uc-run__",            native_r7rs_uc_run,             NULL);
    turi_env_register_native(env, "markdown/-entity-find__", native_markdown_entity_find, NULL);
    turi_env_register_native(env, "markdown/-entity-cp__",   native_markdown_entity_cp,   NULL);
    turi_env_register_native(env, "markdown/-nfkd-ascii__",  native_markdown_nfkd_ascii,  NULL);
    turi_env_register_native(env, "markdown/-mark__",        native_markdown_mark,        NULL);
    turi_env_register_native(env, "int->unit-float",   native_int_to_unit_float, NULL);
    turi_env_register_native(env, "tur-sqrt",          native_tur_sqrt,        NULL);
    turi_env_register_native(env, "int->float",        native_int_to_float,    NULL);
    turi_env_register_native(env, "float->int",        native_float_to_int,    NULL);
    turi_env_register_native(env, "float->bits",       native_float_to_bits,   NULL);
    turi_env_register_native(env, "bits->float",       native_bits_to_float,   NULL);
    turi_env_register_native(env, "sqrt",              native_math_sqrt,       NULL);
    turi_env_register_native(env, "floor",             native_math_floor,      NULL);
    turi_env_register_native(env, "exp",               native_math_exp,        NULL);
    turi_env_register_native(env, "log",               native_math_log,        NULL);
    turi_env_register_native(env, "sin",               native_math_sin,        NULL);
    turi_env_register_native(env, "cos",               native_math_cos,        NULL);
    turi_env_register_native(env, "atan2",             native_math_atan2,      NULL);
    turi_env_register_native(env, "fabs",              native_math_fabs,       NULL);
    turi_env_register_native(env, "ceil",              native_math_ceil,       NULL);
    turi_env_register_native(env, "pow",               native_math_pow,        NULL);
    turi_env_register_native(env, "tan",               native_math_tan,        NULL);
    turi_env_register_native(env, "asin",              native_math_asin,       NULL);
    turi_env_register_native(env, "acos",              native_math_acos,       NULL);
    turi_env_register_native(env, "atan",              native_math_atan,       NULL);
    turi_env_register_native(env, "trunc",             native_math_trunc,      NULL);
    turi_env_register_native(env, "rint",              native_math_rint,       NULL);
    /* I/O benchmark helpers */
    turi_env_register_native(env, "write-temp-file",   native_write_temp_file, NULL);
    turi_env_register_native(env, "io-fopen-read",     native_io_fopen_read,   NULL);
    turi_env_register_native(env, "io-fread-chunk",    native_io_fread_chunk,  NULL);
    turi_env_register_native(env, "io-fclose",         native_io_fclose,       NULL);
    turi_env_register_native(env, "io-remove",         native_io_remove,       NULL);
    turi_env_register_native(env, "io-buf-new",        native_io_buf_new,      NULL);
    turi_env_register_native(env, "io-buf-free",       native_io_buf_free,     NULL);
    turi_env_register_native(env, "io-alloc",          native_io_alloc,        NULL);
    turi_env_register_native(env, "io-free",           native_io_free,         NULL);
    turi_env_register_native(env, "io-fopen-write",    native_io_fopen_write,  NULL);
    turi_env_register_native(env, "io-fwrite-chunk",   native_io_fwrite_chunk, NULL);
    /* Whole-benchmark natives */
    turi_env_register_native(env, "random-access-bench", native_random_access_bench, NULL);
    turi_env_register_native(env, "run-ring",          native_run_ring,        NULL);
    turi_env_register_native(env, "run-nbody",         native_run_nbody,       NULL);
    turi_env_register_native(env, "run-raytracer",     native_run_raytracer,   NULL);
}

/* -------------------------------------------------------------------------
 * Native implementations of safe.tur stdlib functions (inline-C bodies).
 * These allow safe.tur functions to run correctly in interpreter mode.
 * ---------------------------------------------------------------------- */

/* array-get [arr :ptr<void> idx :int] :ptr
 * Returns a heap-allocated { bool is_some; int64_t value; } option. */
static TuriValue native_safe_array_get(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_nil();
    int64_t *arr = (int64_t *)(intptr_t)a[0].as_int;
    int64_t  idx = a[1].as_int;
    /* Layout: { bool is_some (8 bytes as int64), int64_t value } */
    int64_t *opt = (int64_t *)malloc(2 * sizeof(int64_t));
    if (!opt) return turi_nil();
    if (arr && idx >= 0 && idx < 1024) {
        opt[0] = 1; /* is_some = true */
        opt[1] = arr[idx];
    } else {
        opt[0] = 0; /* is_some = false */
        opt[1] = 0;
    }
    TuriValue v = {0}; v.tag = TURI_INT; v.as_int = (int64_t)(intptr_t)opt;
    return v;
}

/* array-set [arr :ptr<void> idx :int value :int] :int
 * Returns 1 on success, 0 on out-of-range. */
static TuriValue native_safe_array_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 3) return turi_int(0);
    int64_t *arr = (int64_t *)(intptr_t)a[0].as_int;
    int64_t  idx = a[1].as_int;
    int64_t  val = a[2].as_int;
    if (arr && idx >= 0 && idx < 1024) {
        arr[idx] = val;
        return turi_int(1);
    }
    return turi_int(0);
}

/* box [v :int] :ptr -- allocate an int64_t on the heap */
static TuriValue native_safe_box(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t *p = (int64_t *)malloc(sizeof(int64_t));
    if (!p) return turi_nil();
    *p = (n > 0) ? a[0].as_int : 0;
    TuriValue v = {0}; v.tag = TURI_INT; v.as_int = (int64_t)(intptr_t)p;
    return v;
}

/* unbox [p :ptr] :int -- read int64_t from heap pointer */
static TuriValue native_safe_unbox(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    int64_t *p = (int64_t *)(intptr_t)a[0].as_int;
    if (!p) return turi_int(0);
    TuriValue v = {0}; v.tag = TURI_INT; v.as_int = *p;
    return v;
}

void wk_register_safe_natives(TuriEnv *env) {
    turi_env_register_native(env, "array-get",   native_safe_array_get, NULL);
    turi_env_register_native(env, "array-set",   native_safe_array_set, NULL);
    turi_env_register_native(env, "box",         native_safe_box,       NULL);
    turi_env_register_native(env, "unbox",       native_safe_unbox,     NULL);
}

/* -------------------------------------------------------------------------
 * R1 (turi-interpret-flip-residual-plan): comonad.tur native shims.
 *
 * comonad.tur's Identity / Pair cells are malloc'd heap structs whose pointer
 * rides the int64 carrier (the compiled ABI).  The inline-C accessors
 * (__identity_new/_get/_extract/_duplicate, __pair_new/_env/_val/_extract/
 * _duplicate) are re-implemented over the identical layout; the *_extend ops
 * are pure-turi (they call (f wa) then a native constructor) and need no shim.
 *   Identity = { int64_t value; }
 *   Pair     = Tuple2 { int64_t e1 (env); int64_t e2 (val); }
 * ---------------------------------------------------------------------- */
typedef struct { int64_t e1; int64_t e2; } WkTuple2;

static TuriValue wk_int_ptr(void *p) {
    TuriValue v = {0}; v.tag = TURI_INT; v.as_int = (int64_t)(intptr_t)p; return v;
}

static TuriValue native_identity_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t *p = (int64_t *)malloc(sizeof(int64_t));
    if (!p) return turi_nil();
    *p = (n > 0) ? a[0].as_int : 0;
    return wk_int_ptr(p);
}
static TuriValue native_identity_get(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    int64_t *p = (int64_t *)(intptr_t)a[0].as_int;
    return p ? turi_int(*p) : turi_int(0);
}
static TuriValue native_identity_duplicate(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    /* duplicate w = Identity w (wrap the original carrier) */
    int64_t *p = (int64_t *)malloc(sizeof(int64_t));
    if (!p) return turi_nil();
    *p = (n > 0) ? a[0].as_int : 0;
    return wk_int_ptr(p);
}
static TuriValue native_pair_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    WkTuple2 *p = (WkTuple2 *)malloc(sizeof(WkTuple2));
    if (!p) return turi_nil();
    p->e1 = (n > 0) ? a[0].as_int : 0;
    p->e2 = (n > 1) ? a[1].as_int : 0;
    return wk_int_ptr(p);
}
static TuriValue native_pair_env(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    WkTuple2 *p = (WkTuple2 *)(intptr_t)a[0].as_int;
    return p ? turi_int(p->e1) : turi_int(0);
}
static TuriValue native_pair_val(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    WkTuple2 *p = (WkTuple2 *)(intptr_t)a[0].as_int;
    return p ? turi_int(p->e2) : turi_int(0);
}
static TuriValue native_pair_duplicate(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_nil();
    WkTuple2 *src = (WkTuple2 *)(intptr_t)a[0].as_int;
    if (!src) return turi_nil();
    WkTuple2 *p = (WkTuple2 *)malloc(sizeof(WkTuple2));
    if (!p) return turi_nil();
    p->e1 = src->e1;
    p->e2 = a[0].as_int;  /* inner = the original cell */
    return wk_int_ptr(p);
}

static void wk_register_comonad_natives(TuriEnv *env) {
    turi_env_register_native(env, "__identity_new",       native_identity_new,       NULL);
    turi_env_register_native(env, "__identity_get",       native_identity_get,       NULL);
    turi_env_register_native(env, "__identity_extract",   native_identity_get,       NULL);
    turi_env_register_native(env, "__identity_duplicate", native_identity_duplicate, NULL);
    turi_env_register_native(env, "__pair_new",           native_pair_new,           NULL);
    turi_env_register_native(env, "__pair_env",           native_pair_env,           NULL);
    turi_env_register_native(env, "__pair_val",           native_pair_val,           NULL);
    turi_env_register_native(env, "__pair_extract",       native_pair_val,           NULL);
    turi_env_register_native(env, "__pair_duplicate",     native_pair_duplicate,     NULL);
}

/* -------------------------------------------------------------------------
 * R1 (turi-interpret-flip-residual-plan): mutex.tur native shims.
 *
 * Faithful pthread_mutex_t over the int64 carrier (the compiled ABI lowers
 * Mutex to :ptr<void>).  The interpreter is single-threaded for these fixtures,
 * but a real mutex keeps lock/unlock/try-lock/free semantics honest.
 * ---------------------------------------------------------------------- */
static TuriValue native_mutex_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    pthread_mutex_t *m = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    if (!m) return turi_nil();
    pthread_mutex_init(m, NULL);
    return wk_int_ptr(m);
}
static TuriValue native_mutex_lock(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n > 0 && a[0].as_int) pthread_mutex_lock((pthread_mutex_t *)(intptr_t)a[0].as_int);
    return turi_nil();
}
static TuriValue native_mutex_unlock(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n > 0 && a[0].as_int) pthread_mutex_unlock((pthread_mutex_t *)(intptr_t)a[0].as_int);
    return turi_nil();
}
static TuriValue native_mutex_try_lock(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_bool(false);
    return turi_bool(pthread_mutex_trylock((pthread_mutex_t *)(intptr_t)a[0].as_int) == 0);
}
static TuriValue native_mutex_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n > 0 && a[0].as_int) {
        pthread_mutex_t *m = (pthread_mutex_t *)(intptr_t)a[0].as_int;
        pthread_mutex_destroy(m);
        free(m);
    }
    return turi_nil();
}

static void wk_register_mutex_natives(TuriEnv *env) {
    turi_env_register_native(env, "mutex-new",      native_mutex_new,      NULL);
    turi_env_register_native(env, "mutex-lock",     native_mutex_lock,     NULL);
    turi_env_register_native(env, "mutex-unlock",   native_mutex_unlock,   NULL);
    turi_env_register_native(env, "mutex-try-lock", native_mutex_try_lock, NULL);
    turi_env_register_native(env, "mutex-free",     native_mutex_free,     NULL);
}

/* -------------------------------------------------------------------------
 * R1 (turi-interpret-flip-residual-plan): future.tur FutureCell native shims.
 *
 * Layout-exact replica of future.tur's FutureCell so the refcounted
 * Promise/Future split-free semantics are honest under --interpret:
 * future-handle bumps refcount; future-cell-free / future-free drop a ref and
 * tear down at zero (the historical double-free hazard the fixture guards
 * against).  promise-new / promise-free are pure-turi wrappers over
 * future-cell-new / future-cell-free, so only these four need natives.
 * ---------------------------------------------------------------------- */
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t  ready;
    int64_t value;
    int64_t exn;
    bool is_set;
    bool is_ok;
    int64_t refcount;
} WkFutureCell;

static TuriValue native_future_cell_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    WkFutureCell *cell = (WkFutureCell *)malloc(sizeof(WkFutureCell));
    if (!cell) return turi_nil();
    pthread_mutex_init(&cell->lock, NULL);
    pthread_cond_init(&cell->ready, NULL);
    cell->value = 0; cell->exn = 0; cell->is_set = false; cell->is_ok = false;
    cell->refcount = 1;
    return wk_int_ptr(cell);
}
static TuriValue native_future_handle(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_nil();
    WkFutureCell *fc = (WkFutureCell *)(intptr_t)a[0].as_int;
    __atomic_add_fetch(&fc->refcount, 1, __ATOMIC_ACQ_REL);
    return wk_int_ptr(fc);
}
static TuriValue native_future_cell_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_nil();
    WkFutureCell *fc = (WkFutureCell *)(intptr_t)a[0].as_int;
    if (__atomic_sub_fetch(&fc->refcount, 1, __ATOMIC_ACQ_REL) == 0) {
        /* S-5: forget the cell when it dies, not on the first drop (the row
         * has no FREE flag): the Future future-handle shares it lives on. */
        turi_prov_forget(env, fc);
        pthread_mutex_destroy(&fc->lock);
        pthread_cond_destroy(&fc->ready);
        free(fc);
    }
    return turi_nil();
}

static TuriValue native_promise_fulfill(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_nil();
    WkFutureCell *fc = (WkFutureCell *)(intptr_t)a[0].as_int;
    pthread_mutex_lock(&fc->lock);
    if (!fc->is_set) {
        fc->value = (n > 1) ? a[1].as_int : 0;
        fc->is_set = true;
        fc->is_ok = true;
        pthread_cond_broadcast(&fc->ready);
    }
    pthread_mutex_unlock(&fc->lock);
    return turi_nil();
}
static TuriValue native_future_done(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_bool(false);
    WkFutureCell *fc = (WkFutureCell *)(intptr_t)a[0].as_int;
    pthread_mutex_lock(&fc->lock);
    bool done = fc->is_set;
    pthread_mutex_unlock(&fc->lock);
    return turi_bool(done);
}

static void wk_register_future_natives(TuriEnv *env) {
    turi_env_register_native(env, "future-cell-new",  native_future_cell_new,  NULL);
    turi_env_register_native(env, "future-handle",    native_future_handle,    NULL);
    turi_env_register_native(env, "future-cell-free", native_future_cell_free, NULL);
    turi_env_register_native(env, "future-free",      native_future_cell_free, NULL);
    turi_env_register_native(env, "promise-fulfill",  native_promise_fulfill,  NULL);
    turi_env_register_native(env, "future-done?",     native_future_done,      NULL);
}

/* -------------------------------------------------------------------------
 * R1 (turi-interpret-flip-residual-plan): chan.tur bounded-channel shims.
 *
 * The interpreter is single-threaded, so a real cond-var-blocking channel
 * would only ever deadlock; the faithful interpreter semantics for the
 * (single-thread) fixtures is a plain bounded ring buffer guarded by a mutex.
 * One WkChan backs both the sync (chan-*) and async (async-chan-*) surfaces;
 * the natives own both the allocation and every access, so they need not match
 * the compiled ChanBlock layout (which also carries select waiters).
 * ---------------------------------------------------------------------- */
typedef struct {
    pthread_mutex_t lock;
    int64_t *buf;
    int64_t head, tail, count, cap;
} WkChan;

static TuriValue native_chan_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t cap = (n > 0) ? a[0].as_int : 0;
    if (cap < 1) cap = 1;
    /* `8 * cap` wrapped for a huge cap (security audit WP5, M-5). */
    if ((uint64_t)cap > SIZE_MAX / sizeof(int64_t) ||
        !turi_prov_alloc_ok(env, cap, sizeof(int64_t)))
        return turi_errorf("chan-new: capacity %lld out of range", (long long)cap);
    WkChan *ch = (WkChan *)malloc(sizeof(WkChan));
    if (!ch) return turi_nil();
    ch->buf = (int64_t *)malloc(sizeof(int64_t) * (size_t)cap);
    if (!ch->buf) { free(ch); return turi_nil(); }
    pthread_mutex_init(&ch->lock, NULL);
    ch->head = ch->tail = ch->count = 0; ch->cap = cap;
    return wk_int_ptr(ch);
}
/* push; returns true if there was room */
static bool wk_chan_push(WkChan *ch, int64_t v) {
    bool ok = false;
    pthread_mutex_lock(&ch->lock);
    if (ch->count < ch->cap) {
        ch->buf[ch->tail] = v;
        ch->tail = (ch->tail + 1) % ch->cap;
        ch->count++;
        ok = true;
    }
    pthread_mutex_unlock(&ch->lock);
    return ok;
}
/* pop into *out; returns true if a value was available */
static bool wk_chan_pop(WkChan *ch, int64_t *out) {
    bool ok = false;
    pthread_mutex_lock(&ch->lock);
    if (ch->count > 0) {
        *out = ch->buf[ch->head];
        ch->head = (ch->head + 1) % ch->cap;
        ch->count--;
        ok = true;
    }
    pthread_mutex_unlock(&ch->lock);
    return ok;
}
static TuriValue native_chan_send(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n >= 2 && a[0].as_int) wk_chan_push((WkChan *)(intptr_t)a[0].as_int, a[1].as_int);
    return turi_nil();
}
static TuriValue native_chan_recv(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t v = 0;
    if (n >= 1 && a[0].as_int) wk_chan_pop((WkChan *)(intptr_t)a[0].as_int, &v);
    return turi_int(v);
}
static TuriValue native_chan_try_send(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2 || !a[0].as_int) return turi_bool(false);
    return turi_bool(wk_chan_push((WkChan *)(intptr_t)a[0].as_int, a[1].as_int));
}
static TuriValue native_chan_try_recv(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t v = 0;
    if (n >= 1 && a[0].as_int) wk_chan_pop((WkChan *)(intptr_t)a[0].as_int, &v);
    return turi_int(v);
}
static TuriValue native_chan_count(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_int(0);
    WkChan *ch = (WkChan *)(intptr_t)a[0].as_int;
    pthread_mutex_lock(&ch->lock);
    int64_t c = ch->count;
    pthread_mutex_unlock(&ch->lock);
    return turi_int(c);
}
static TuriValue native_chan_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n >= 1 && a[0].as_int) {
        WkChan *ch = (WkChan *)(intptr_t)a[0].as_int;
        pthread_mutex_destroy(&ch->lock);
        free(ch->buf);
        free(ch);
    }
    return turi_nil();
}

/* schan.tur synchronous session channels: same ring buffer (SChanBlock matches
 * WkChan's leading fields).  The protocol continuation rides the same pointer,
 * so send and the advance step both return the channel carrier unchanged.
 *
 * Only the two INLINE-C leaves are overridden here. `schan-recv` itself is
 * ordinary Turmeric -- `(pair (schan-recv-value c) (schan-advance-recv c))` --
 * so the tree-walker evaluates it and builds the Pair with the same struct
 * machinery the compiled path uses. Overriding `schan-recv` instead would mean
 * hand-building a Pair value here, i.e. a second copy of that layout, which is
 * exactly what the cell out-parameter existed to avoid. */
static TuriValue native_schan_send(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2 || !a[0].as_int) return turi_int(0);
    wk_chan_push((WkChan *)(intptr_t)a[0].as_int, a[1].as_int);
    return a[0];  /* SChan R continuation */
}
static TuriValue native_schan_recv_value(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_int(0);
    int64_t v = 0;
    wk_chan_pop((WkChan *)(intptr_t)a[0].as_int, &v);
    return turi_int(v);
}
static TuriValue native_schan_advance_recv(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(0);
    return a[0];  /* same pointer; only the phantom moves */
}

static void wk_register_chan_natives(TuriEnv *env) {
    turi_env_register_native(env, "chan-new",            native_chan_new,      NULL);
    turi_env_register_native(env, "chan-send",           native_chan_send,     NULL);
    turi_env_register_native(env, "chan-recv",           native_chan_recv,     NULL);
    turi_env_register_native(env, "chan-free",           native_chan_free,     NULL);
    turi_env_register_native(env, "async-chan-new",      native_chan_new,      NULL);
    turi_env_register_native(env, "async-chan-try-send", native_chan_try_send, NULL);
    turi_env_register_native(env, "async-chan-try-recv", native_chan_try_recv, NULL);
    turi_env_register_native(env, "async-chan-count",    native_chan_count,    NULL);
    turi_env_register_native(env, "async-chan-free",     native_chan_free,     NULL);
    /* schan.tur synchronous session channels (SChanBlock == WkChan prefix). */
    turi_env_register_native(env, "schan-new",           native_chan_new,        NULL);
    turi_env_register_native(env, "schan-send",          native_schan_send,      NULL);
    turi_env_register_native(env, "schan-recv-value",    native_schan_recv_value,   NULL);
    turi_env_register_native(env, "schan-advance-recv",  native_schan_advance_recv, NULL);
    turi_env_register_native(env, "schan-close",         native_chan_free,       NULL);
}

/* -------------------------------------------------------------------------
 * R1 (turi-interpret-flip-residual-plan): process.tur + fs.tur OS-handle shims.
 *
 * Faithful syscalls: process/spawn forks+execvp's (ChildHandle = pid), wait
 * reaps it; fs/tmpfile mkstemp's into a { path, fd } pair (TmpFile), with
 * borrow-accessors and a close+free.  argv is a cons list of cstr pointers
 * ({head,tail} cells), matching the compiled inline-C walk.
 * ---------------------------------------------------------------------- */
/* stdlib-os-surface-plan P1: process.tur's exported spawn/wait/run are
 * Turmeric-bodied wrappers over three inline-C helpers, and these natives
 * override the helpers with the same contracts:
 *   process/spawn-raw path args -> pid, or -errno (argv = { path, args... })
 *   process/child-of-raw pid    -> the ChildHandle (identity)
 *   process/wait-raw child      -> exit code 0..255, 256 + signo when a
 *                                  signal ended it, or -errno */
static TuriValue native_process_spawn(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
#if defined(__EMSCRIPTEN__) || TUR_NO_SUBPROCESS
    /* No fork/exec in the browser (and no <sys/wait.h>; see the include
     * guard at the top of this file), nor on iOS, whose SDK marks fork()
     * unavailable and whose sandbox forbids a child process. */
    (void)a; (void)n;
    return turi_int(-ENOSYS);
#else
    const char *path = (n > 0 && a[0].tag == TURI_CSTR) ? a[0].as_cstr : NULL;
    if (!path) return turi_int(-EINVAL);
    int64_t argv = (n > 1) ? a[1].as_int : 0;
    int argc = 1;
    for (int64_t t = argv; t; t = ((int64_t *)(intptr_t)t)[1]) argc++;
    char **args = (char **)malloc((size_t)(argc + 1) * sizeof(char *));
    if (!args) return turi_int(-ENOMEM);
    { int i = 0; args[i++] = (char *)path;
      for (int64_t t = argv; t; t = ((int64_t *)(intptr_t)t)[1])
        args[i++] = (char *)(intptr_t)((int64_t *)(intptr_t)t)[0]; }
    args[argc] = NULL;
#ifdef _WIN32
    /* _spawnvp(_P_NOWAIT) is fork+execvp in one call: it returns a process
     * HANDLE (not a pid) that _cwait() below reaps.  The handle is opaque to
     * callers either way, so ChildHandle keeps its meaning. */
    intptr_t child = _spawnvp(_P_NOWAIT, path, (const char *const *)args);
    int e = errno;
    free(args);
    if (child == -1) return turi_int(-(int64_t)(e ? e : ENOENT));
    return turi_int((int64_t)child);
#else
    /* A close-on-exec pipe carries a failed exec's errno back, matching the
     * compiled helper: a missing program is ENOENT from spawn. */
    int fds[2];
    if (pipe(fds) != 0) { int e = errno; free(args); return turi_int(-(int64_t)e); }
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid < 0) { int e = errno; close(fds[0]); close(fds[1]); free(args); return turi_int(-(int64_t)e); }
    if (pid == 0) {
        close(fds[0]);
        execvp(path, args);
        int e = errno;
        ssize_t wr = write(fds[1], &e, sizeof e);
        (void)wr;
        _exit(127);
    }
    close(fds[1]);
    free(args);
    int child_err = 0;
    ssize_t got;
    do { got = read(fds[0], &child_err, sizeof child_err); } while (got < 0 && errno == EINTR);
    close(fds[0]);
    if (got == (ssize_t)sizeof child_err) {
        int st;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return turi_int(-(int64_t)child_err);
    }
    return turi_int((int64_t)pid);
#endif
#endif /* __EMSCRIPTEN__ */
}
static TuriValue native_process_child_of(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(n > 0 ? a[0].as_int : -1);
}
static TuriValue native_process_wait(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1) return turi_int(-EINVAL);
#if defined(__EMSCRIPTEN__) || TUR_NO_SUBPROCESS
    /* No process reaping in the browser or on iOS; process/spawn-raw
     * already fails there. */
    return turi_int(-ECHILD);
#elif defined(_WIN32)
    /* _cwait yields the child's exit code directly -- there is no POSIX
     * wait-status encoding to unpack, so no WIFEXITED/WEXITSTATUS here. */
    int status = 0;
    if (_cwait(&status, (intptr_t)a[0].as_int, 0) == -1) return turi_int(-(int64_t)errno);
    return turi_int((int64_t)(status & 0xff));
#else
    int status = 0;
    pid_t r;
    do { r = waitpid((pid_t)a[0].as_int, &status, 0); } while (r < 0 && errno == EINTR);
    if (r < 0) return turi_int(-(int64_t)errno);
    if (WIFEXITED(status)) return turi_int((int64_t)WEXITSTATUS(status));
    if (WIFSIGNALED(status)) return turi_int(256 + (int64_t)WTERMSIG(status));
    return turi_int(-ECHILD);
#endif
}
static TuriValue native_fs_tmpfile(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    char *tmpl = strdup("/tmp/tur_XXXXXX");
    if (!tmpl) return turi_int(0);
    int fd = mkstemp(tmpl);
    if (fd < 0) { free(tmpl); return turi_int(0); }
    int64_t *pair = (int64_t *)malloc(2 * sizeof(int64_t));
    if (!pair) { close(fd); free(tmpl); return turi_int(0); }
    pair[0] = (int64_t)(intptr_t)tmpl;
    pair[1] = (int64_t)fd;
    return wk_int_ptr(pair);
}
static TuriValue native_fs_tmpfile_path(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_nil();
    return turi_cstr((const char *)(intptr_t)((int64_t *)(intptr_t)a[0].as_int)[0]);
}
static TuriValue native_fs_tmpfile_fd(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_int(0);
    return turi_int(((int64_t *)(intptr_t)a[0].as_int)[1]);
}
static TuriValue native_fs_tmpfile_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_nil();
    int64_t *pair = (int64_t *)(intptr_t)a[0].as_int;
    close((int)pair[1]);
    free((void *)(intptr_t)pair[0]);
    free(pair);
    return turi_nil();
}

/* -------------------------------------------------------------------------
 * fs-functions-compiled-only: natives for the inline-C bodies of
 * stdlib/fs.tur (and fs/read-string in fs-string.tur), so a script or a REPL
 * session can read, write and stat files under --interpret.  Each native
 * mirrors its compiled body: the same errno in the Err arm, the same
 * malloc'd cstr the caller hands to fs/free-cstr, the same four-word
 * StatInfo block, and a (Vec cstr) built through the collection natives so
 * vec-get / fs/paths-free see an ordinary interpreter Vec.  A Result is the
 * `Ok` / `Err` struct `(ok x)` / `(err e)` evaluate to (native_ok /
 * native_err), an IoError the errno it wraps.
 * ---------------------------------------------------------------------- */
static TuriValue fs_ok(TuriEnv *env, TuriValue v)  { return native_ok(env, &v, 1, NULL); }
static TuriValue fs_err(TuriEnv *env, int e)        { TuriValue v = turi_int(e); return native_err(env, &v, 1, NULL); }
static TuriValue fs_ok_nil(TuriEnv *env)            { return fs_ok(env, turi_nil()); }
static const char *fs_arg_cstr(TuriValue *a, uint32_t n, uint32_t i) {
    return (i < n && a[i].tag == TURI_CSTR) ? a[i].as_cstr : NULL;
}

/* Read a whole stream into a fresh NUL-terminated buffer; *len_out gets the
 * byte count.  NULL and *err_out set on failure.  Shared by read-text and
 * read-string, as the compiled bodies share their loop. */
static char *fs_slurp(FILE *f, size_t *len_out, int *err_out) {
    size_t cap, len = 0;
    long size = -1;
    if (fseek(f, 0, SEEK_END) == 0) size = ftell(f);
    if (size >= 0) { fseek(f, 0, SEEK_SET); cap = (size_t)size + 1; }
    else cap = 4096;
    char *buf = (char *)malloc(cap);
    if (!buf) { *err_out = ENOMEM; return NULL; }
    for (;;) {
        if (cap - len < 2) {
            char *grown = (char *)realloc(buf, cap * 2);
            if (!grown) { free(buf); *err_out = ENOMEM; return NULL; }
            buf = grown; cap *= 2;
        }
        size_t got = fread(buf + len, 1, cap - len - 1, f);
        len += got;
        if (got == 0) break;
    }
    if (ferror(f)) { *err_out = errno ? errno : EIO; free(buf); return NULL; }
    buf[len] = '\0';
    *len_out = len;
    return buf;
}

static TuriValue native_fs_read_text(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path) return fs_err(env, EINVAL);
    FILE *f = fopen(path, "rb");
    if (!f) return fs_err(env, errno);
    size_t len = 0; int e = 0;
    char *buf = fs_slurp(f, &len, &e);
    fclose(f);
    if (!buf) return fs_err(env, e);
    return fs_ok(env, turi_cstr(buf));
}
static TuriValue native_fs_read_string(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path) return fs_err(env, EINVAL);
    FILE *f = fopen(path, "rb");
    if (!f) return fs_err(env, errno);
    size_t len = 0; int e = 0;
    char *buf = fs_slurp(f, &len, &e);
    fclose(f);
    if (!buf) return fs_err(env, e);
    void *str = tur_string_from_bytes(buf, (int64_t)len);
    free(buf);
    return fs_ok(env, turi_int((int64_t)(intptr_t)str));
}
static TuriValue fs_write_mode(TuriEnv *env, TuriValue *a, uint32_t n, const char *mode) {
    const char *path = fs_arg_cstr(a, n, 0);
    const char *content = fs_arg_cstr(a, n, 1);
    if (!path || !content) return fs_err(env, EINVAL);
    FILE *f = fopen(path, mode);
    if (!f) return fs_err(env, errno);
    size_t len = strlen(content);
    size_t got = fwrite(content, 1, len, f);
    int e = (got == len) ? 0 : (errno ? errno : EIO);
    if (fclose(f) != 0 && !e) e = errno ? errno : EIO;
    return e ? fs_err(env, e) : fs_ok_nil(env);
}
static TuriValue native_fs_write_text(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud; return fs_write_mode(env, a, n, "wb");
}
static TuriValue native_fs_append_text(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud; return fs_write_mode(env, a, n, "ab");
}
/* A fresh interpreter Vec holding malloc'd cstrs, the shape fs/paths-free
 * releases.  `names` are taken over (freed on the error path). */
static TuriValue fs_vec_of_cstrs(TuriEnv *env, char **names, int64_t count) {
    TuriValue v = turi_native_vec_new(env);
    if (v.tag != TURI_INT || !v.as_int) {
        for (int64_t i = 0; i < count; i++) free(names[i]);
        free(names);
        return fs_err(env, ENOMEM);
    }
    for (int64_t i = 0; i < count; i++)
        turi_native_vec_push(env, v, turi_cstr(names[i]));
    free(names);
    return fs_ok(env, v);
}
static bool fs_names_push(char ***names, int64_t *count, int64_t *cap, char *s) {
    if (*count == *cap) {
        int64_t ncap = *cap ? *cap * 2 : 16;
        char **grown = (char **)realloc(*names, (size_t)ncap * sizeof(char *));
        if (!grown) return false;
        *names = grown; *cap = ncap;
    }
    (*names)[(*count)++] = s;
    return true;
}
static void fs_names_free(char **names, int64_t count) {
    for (int64_t i = 0; i < count; i++) free(names[i]);
    free(names);
}
static TuriValue native_fs_read_lines(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path) return fs_err(env, EINVAL);
    FILE *f = fopen(path, "rb");
    if (!f) return fs_err(env, errno);
    char **names = NULL; int64_t count = 0, cap = 0;
    size_t lcap = 256, llen = 0;
    char *line = (char *)malloc(lcap);
    int err = line ? 0 : ENOMEM;
    int c = 0, any = 0;
    while (!err) {
        c = fgetc(f);
        if (c == EOF || c == '\n') {
            if (c == EOF && !any) break;
            if (llen > 0 && line[llen - 1] == '\r') llen--;
            char *s = (char *)malloc(llen + 1);
            if (!s) { err = ENOMEM; break; }
            memcpy(s, line, llen);
            s[llen] = '\0';
            if (!fs_names_push(&names, &count, &cap, s)) { free(s); err = ENOMEM; break; }
            llen = 0; any = 0;
            if (c == EOF) break;
            continue;
        }
        any = 1;
        if (llen + 1 >= lcap) {
            char *grown = (char *)realloc(line, lcap * 2);
            if (!grown) { err = ENOMEM; break; }
            line = grown; lcap *= 2;
        }
        line[llen++] = (char)c;
    }
    if (!err && ferror(f)) err = errno ? errno : EIO;
    free(line);
    fclose(f);
    if (err) { fs_names_free(names, count); return fs_err(env, err); }
    return fs_vec_of_cstrs(env, names, count);
}
static int fs_name_cmp(const void *x, const void *y) {
    return strcmp(*(char *const *)x, *(char *const *)y);
}
static TuriValue native_fs_read_dir(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *dir = fs_arg_cstr(a, n, 0);
    if (!dir) return fs_err(env, EINVAL);
    DIR *d = opendir(dir);
    if (!d) return fs_err(env, errno);
    char **names = NULL; int64_t count = 0, cap = 0;
    int err = 0;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char *name = strdup(ent->d_name);
        if (!name || !fs_names_push(&names, &count, &cap, name)) { free(name); err = ENOMEM; break; }
    }
    closedir(d);
    if (err) { fs_names_free(names, count); return fs_err(env, err); }
    if (count > 1) qsort(names, (size_t)count, sizeof(char *), fs_name_cmp);
    return fs_vec_of_cstrs(env, names, count);
}
static TuriValue native_fs_glob(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *dir = fs_arg_cstr(a, n, 0);
    const char *pattern = fs_arg_cstr(a, n, 1);
    if (!dir || !pattern) return fs_err(env, EINVAL);
    DIR *d = opendir(dir);
    if (!d) return fs_err(env, errno);
    char **names = NULL; int64_t count = 0, cap = 0;
    size_t dlen = strlen(dir);
    int err = 0;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
#ifdef _WIN32
        if (!PathMatchSpecA(ent->d_name, pattern)) continue;
#else
        if (fnmatch(pattern, ent->d_name, 0) != 0) continue;
#endif
        int sep = (dlen > 0 && dir[dlen - 1] != '/') ? 1 : 0;
        size_t nlen = strlen(ent->d_name);
        char *full = (char *)malloc(dlen + (size_t)sep + nlen + 1);
        if (!full) { err = ENOMEM; break; }
        memcpy(full, dir, dlen);
        if (sep) full[dlen] = '/';
        memcpy(full + dlen + sep, ent->d_name, nlen + 1);
        if (!fs_names_push(&names, &count, &cap, full)) { free(full); err = ENOMEM; break; }
    }
    closedir(d);
    if (err) { fs_names_free(names, count); return fs_err(env, err); }
    return fs_vec_of_cstrs(env, names, count);
}
/* fs/paths-free: release the cstrs a glob / read-dir / read-lines / walk
 * minted, then the Vec itself (vec-free, which also untracks it). */
static TuriValue native_fs_paths_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].tag != TURI_INT || !a[0].as_int) return turi_nil();
    int64_t *v = (int64_t *)(intptr_t)a[0].as_int;
    int64_t *data = (int64_t *)(intptr_t)v[0];
    for (int64_t i = 0; i < v[1]; i++) free((void *)(intptr_t)data[i]);
    v[1] = 0;
    return turi_native_vec_free(env, a[0]);
}
static TuriValue native_fs_path_join(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *dir = fs_arg_cstr(a, n, 0);
    const char *name = fs_arg_cstr(a, n, 1);
    if (!dir || !name) return turi_cstr(NULL);
    size_t dl = strlen(dir), nl = strlen(name);
    int sep = (dl > 0 && dir[dl - 1] != '/') ? 1 : 0;
    char *out = (char *)malloc(dl + (size_t)sep + nl + 1);
    if (!out) return turi_cstr(NULL);
    memcpy(out, dir, dl);
    if (sep) out[dl] = '/';
    memcpy(out + dl + sep, name, nl + 1);
    return turi_cstr(out);
}
static TuriValue native_fs_dup_cstr(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s = fs_arg_cstr(a, n, 0);
    return turi_cstr(s ? strdup(s) : NULL);
}
/* As cstr-free: in a provenance-tracked env only a string an fs native minted
 * (OWNED_CSTR) is freed, and forgotten; a literal or a forged word is left
 * alone rather than handed to free(). */
static TuriValue native_fs_free_cstr(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1) return turi_nil();
    void *p = (a[0].tag == TURI_CSTR) ? (void *)a[0].as_cstr
            : (a[0].tag == TURI_INT)  ? (void *)(intptr_t)a[0].as_int : NULL;
    if (!p) return turi_nil();
    if (env->provenance_on) {
        if (!turi_prov_check(env, TURI_HK_OWNED_CSTR, p)) return turi_nil();
        turi_prov_forget(env, p);
    }
    free(p);
    return turi_nil();
}
/* stat / lstat: the compiled { size mtime mode atime } block. */
static TuriValue fs_stat_block(TuriEnv *env, const char *path, bool follow) {
    if (!path) return fs_err(env, EINVAL);
    struct stat st;
#ifdef _WIN32
    (void)follow;
    if (stat(path, &st) != 0) return fs_err(env, errno);
#else
    if ((follow ? stat(path, &st) : lstat(path, &st)) != 0) return fs_err(env, errno);
#endif
    int64_t *info = (int64_t *)malloc(4 * sizeof(int64_t));
    if (!info) return fs_err(env, ENOMEM);
    info[0] = (int64_t)st.st_size;
    info[1] = (int64_t)st.st_mtime;
    info[2] = (int64_t)st.st_mode;
    info[3] = (int64_t)st.st_atime;
    return fs_ok(env, turi_int((int64_t)(intptr_t)info));
}
static TuriValue native_fs_stat(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud; return fs_stat_block(env, fs_arg_cstr(a, n, 0), true);
}
static TuriValue native_fs_lstat(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud; return fs_stat_block(env, fs_arg_cstr(a, n, 0), false);
}
static TuriValue native_fs_stat_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n > 0 && a[0].as_int) free((void *)(intptr_t)a[0].as_int);
    return turi_nil();
}
static int64_t fs_stat_word(TuriValue *a, uint32_t n, int i) {
    if (n < 1 || !a[0].as_int) return 0;
    return ((int64_t *)(intptr_t)a[0].as_int)[i];
}
static TuriValue native_fs_stat_size(TuriEnv *env, TuriValue *a, uint32_t n, void *ud)  { (void)env; (void)ud; return turi_int(fs_stat_word(a, n, 0)); }
static TuriValue native_fs_stat_mtime(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { (void)env; (void)ud; return turi_int(fs_stat_word(a, n, 1)); }
static TuriValue native_fs_stat_mode(TuriEnv *env, TuriValue *a, uint32_t n, void *ud)  { (void)env; (void)ud; return turi_int(fs_stat_word(a, n, 2)); }
static TuriValue native_fs_stat_atime(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) { (void)env; (void)ud; return turi_int(fs_stat_word(a, n, 3)); }
/* exists? / file? / dir? / walk-dir? / symlink? */
static bool fs_stat_path(const char *path, struct stat *st, bool follow) {
    if (!path) return false;
#ifdef _WIN32
    (void)follow;
    return stat(path, st) == 0;
#else
    return (follow ? stat(path, st) : lstat(path, st)) == 0;
#endif
}
static TuriValue native_fs_exists(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; struct stat st;
    return turi_bool(fs_stat_path(fs_arg_cstr(a, n, 0), &st, true));
}
static TuriValue native_fs_file_p(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; struct stat st;
    return turi_bool(fs_stat_path(fs_arg_cstr(a, n, 0), &st, true) && S_ISREG(st.st_mode));
}
static TuriValue native_fs_dir_p(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; struct stat st;
    return turi_bool(fs_stat_path(fs_arg_cstr(a, n, 0), &st, true) && S_ISDIR(st.st_mode));
}
static TuriValue native_fs_walk_dir_p(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; struct stat st;
    return turi_bool(fs_stat_path(fs_arg_cstr(a, n, 0), &st, false) && S_ISDIR(st.st_mode));
}
static TuriValue native_fs_symlink_p(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
#ifdef _WIN32
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path) return turi_bool(false);
    DWORD at = GetFileAttributesA(path);
    return turi_bool(at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
#else
    struct stat st;
    return turi_bool(fs_stat_path(fs_arg_cstr(a, n, 0), &st, false) && S_ISLNK(st.st_mode));
#endif
}
/* The (Result nil IoError) one-liners over a path or a pair of paths. */
static TuriValue fs_rc(TuriEnv *env, int rc) { return rc == 0 ? fs_ok_nil(env) : fs_err(env, errno); }
static int fs_mkdir_one(const char *p) {
#ifdef _WIN32
    return _mkdir(p);
#else
    return mkdir(p, 0755);
#endif
}
static TuriValue native_fs_mkdir(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path) return fs_err(env, EINVAL);
    return fs_rc(env, fs_mkdir_one(path));
}
static TuriValue native_fs_mkdirp(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path) return fs_err(env, EINVAL);
    char *p = strdup(path);
    if (!p) return fs_err(env, ENOMEM);
    int err = 0;
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            if (fs_mkdir_one(p) != 0 && errno != EEXIST) { err = errno; break; }
            *s = '/';
        }
    }
    if (err == 0 && fs_mkdir_one(p) != 0 && errno != EEXIST) err = errno;
    free(p);
    return err == 0 ? fs_ok_nil(env) : fs_err(env, err);
}
static TuriValue native_fs_rmdir(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path) return fs_err(env, EINVAL);
    return fs_rc(env, rmdir(path));
}
static TuriValue native_fs_rm(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path) return fs_err(env, EINVAL);
    return fs_rc(env, unlink(path));
}
static TuriValue native_fs_rename(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *src = fs_arg_cstr(a, n, 0), *dst = fs_arg_cstr(a, n, 1);
    if (!src || !dst) return fs_err(env, EINVAL);
    return fs_rc(env, rename(src, dst));
}
static TuriValue native_fs_copy(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *src = fs_arg_cstr(a, n, 0), *dst = fs_arg_cstr(a, n, 1);
    if (!src || !dst) return fs_err(env, EINVAL);
    FILE *in = fopen(src, "rb");
    if (!in) return fs_err(env, errno);
    FILE *out = fopen(dst, "wb");
    if (!out) { int e = errno; fclose(in); return fs_err(env, e); }
    char buf[8192];
    size_t got;
    int err = 0;
    while ((got = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, got, out) != got) { err = errno ? errno : EIO; break; }
    }
    if (!err && ferror(in)) err = errno ? errno : EIO;
    fclose(in);
    if (fclose(out) != 0 && !err) err = errno ? errno : EIO;
    return err ? fs_err(env, err) : fs_ok_nil(env);
}
static TuriValue native_fs_chmod(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path || n < 2) return fs_err(env, EINVAL);
    int64_t mode = a[1].as_int;
#ifdef _WIN32
    int wmode = _S_IREAD | ((mode & 0200) ? _S_IWRITE : 0);
    return fs_rc(env, _chmod(path, wmode));
#else
    return fs_rc(env, chmod(path, (mode_t)mode));
#endif
}
static TuriValue native_fs_symlink(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *target = fs_arg_cstr(a, n, 0), *link_path = fs_arg_cstr(a, n, 1);
    if (!target || !link_path) return fs_err(env, EINVAL);
#ifdef _WIN32
    DWORD at = GetFileAttributesA(target);
    DWORD flags = (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) ? 0x1 : 0x0;
    if (CreateSymbolicLinkA(link_path, target, flags | 0x2)) return fs_ok_nil(env);
    DWORD w = GetLastError();
    if (w == ERROR_INVALID_PARAMETER && CreateSymbolicLinkA(link_path, target, flags))
        return fs_ok_nil(env);
    if (w == ERROR_INVALID_PARAMETER) w = GetLastError();
    if (w == ERROR_ALREADY_EXISTS || w == ERROR_FILE_EXISTS) return fs_err(env, EEXIST);
    if (w == ERROR_PATH_NOT_FOUND) return fs_err(env, ENOENT);
    return fs_err(env, EPERM);
#else
    return fs_rc(env, symlink(target, link_path));
#endif
}
static TuriValue native_fs_readlink(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path) return fs_err(env, EINVAL);
#ifdef _WIN32
    return fs_err(env, ENOSYS);
#else
    size_t cap = 256;
    for (;;) {
        char *buf = (char *)malloc(cap);
        if (!buf) return fs_err(env, ENOMEM);
        ssize_t got = readlink(path, buf, cap);
        if (got < 0) { int e = errno; free(buf); return fs_err(env, e); }
        if ((size_t)got < cap) { buf[got] = '\0'; return fs_ok(env, turi_cstr(buf)); }
        free(buf);
        cap *= 2;
    }
#endif
}
static TuriValue native_fs_realpath(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *path = fs_arg_cstr(a, n, 0);
    if (!path) return fs_err(env, EINVAL);
#ifdef _WIN32
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return fs_err(env, ENOENT);
    char *out = _fullpath(NULL, path, 0);
    if (!out) return fs_err(env, errno ? errno : ENOMEM);
    return fs_ok(env, turi_cstr(out));
#else
    char *out = realpath(path, NULL);
    if (!out) return fs_err(env, errno);
    return fs_ok(env, turi_cstr(out));
#endif
}
static TuriValue native_fs_file_dev(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; struct stat st;
    if (!fs_stat_path(fs_arg_cstr(a, n, 0), &st, true)) return turi_int(-1);
    return turi_int((int64_t)st.st_dev);
}
static TuriValue native_fs_file_ino(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud; struct stat st;
    if (!fs_stat_path(fs_arg_cstr(a, n, 0), &st, true)) return turi_int(-1);
    return turi_int((int64_t)st.st_ino);
}

/* -------------------------------------------------------------------------
 * R3 (turi-interpret-flip-residual-plan): backtrack.tur cons-stream monad.
 *
 * A Backtrack value is a linked list of results -- malloc'd { int64 value;
 * int64 next; } cells (next=0 is nil), the exact compiled layout.  All the
 * typeclass instances (Functor/Applicative/Monad/Alternative) and the *-raw
 * workers are pure-turi wrappers over these inline-C primitives, so shimming
 * the primitives makes the whole surface interpretable.  mbind/bt-apply-fat
 * invoke the continuation via turi_call (the interpreter hands it a closure
 * where the compiled path used a fat-closure thunk).
 * ---------------------------------------------------------------------- */
typedef struct { int64_t value; int64_t next; } WkBtCell;

static int64_t wk_bt_cell(int64_t value, int64_t next) {
    WkBtCell *c = (WkBtCell *)malloc(sizeof(WkBtCell));
    if (!c) return 0;
    c->value = value; c->next = next;
    return (int64_t)(intptr_t)c;
}
static TuriValue native_bt_nil(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud; return turi_int(0);
}
static TuriValue native_bt_cons(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t v = (n > 0) ? a[0].as_int : 0;
    int64_t nx = (n > 1) ? a[1].as_int : 0;
    return turi_int(wk_bt_cell(v, nx));
}
static TuriValue native_bt_mreturn(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int(wk_bt_cell((n > 0) ? a[0].as_int : 0, 0));
}
/* mplus: copy xs's spine, then point its tail at ys (ys shared). */
static TuriValue native_bt_mplus(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t xs = (n > 0) ? a[0].as_int : 0;
    int64_t ys = (n > 1) ? a[1].as_int : 0;
    WkBtCell *xc = (WkBtCell *)(intptr_t)xs;
    if (!xc) return turi_int(ys);
    int64_t head = 0; WkBtCell *tail = NULL;
    while (xc) {
        int64_t nc = wk_bt_cell(xc->value, 0);
        if (tail) tail->next = nc; else head = nc;
        tail = (WkBtCell *)(intptr_t)nc;
        xc = (WkBtCell *)(intptr_t)xc->next;
    }
    if (tail) tail->next = ys;
    return turi_int(head);
}
/* mbind: concatMap -- for each value, turi_call fn to get a sub-stream, flatten
 * in order (build reversed, then reverse, matching the compiled body). */
static TuriValue native_bt_mbind(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_int(0);
    WkBtCell *cell = (WkBtCell *)(intptr_t)a[0].as_int;
    int64_t rev = 0;
    while (cell) {
        TuriValue arg = turi_int(cell->value);
        TuriValue sub = turi_call(env, a[1], &arg, 1);
        if (turi_is_error(sub) || env->throwing) return sub;  /* propagate callback error */
        /* S-5: the continuation's result is walked as a stream, and nothing
         * but the guard on mbind's own arguments ever saw it. */
        if (env->provenance_on && sub.tag != TURI_NIL && sub.as_int &&
            (sub.tag != TURI_INT ||
             !turi_prov_check(env, TURI_HK_BTSTREAM, (const void *)(intptr_t)sub.as_int)))
            return turi_error("eval: 'mbind' continuation result is not a live handle "
                              "of the expected kind -- a sandboxed handle cannot be "
                              "forged from an integer (S-5)");
        WkBtCell *sc = (WkBtCell *)(intptr_t)sub.as_int;
        while (sc) {
            rev = wk_bt_cell(sc->value, rev);
            sc = (WkBtCell *)(intptr_t)sc->next;
        }
        cell = (WkBtCell *)(intptr_t)cell->next;
    }
    int64_t result = 0;
    WkBtCell *r = (WkBtCell *)(intptr_t)rev;
    while (r) {
        WkBtCell *tmp = (WkBtCell *)(intptr_t)r->next;
        r->next = result;
        result = (int64_t)(intptr_t)r;
        r = tmp;
    }
    return turi_int(result);
}
static TuriValue native_bt_length(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t cnt = 0;
    WkBtCell *c = (n > 0) ? (WkBtCell *)(intptr_t)a[0].as_int : NULL;
    while (c) { cnt++; c = (WkBtCell *)(intptr_t)c->next; }
    return turi_int(cnt);
}
static TuriValue native_bt_print(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    WkBtCell *c = (n > 0) ? (WkBtCell *)(intptr_t)a[0].as_int : NULL;
    while (c) { printf("%lld\n", (long long)c->value); c = (WkBtCell *)(intptr_t)c->next; }
    return turi_nil();
}
static TuriValue native_bt_apply_fat(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 2) return turi_int(0);
    return turi_call(env, a[0], &a[1], 1);
}

/* R6 (turi-interpret-flip-residual-plan): tuple.tur's Eq[Tuple2] instance is
 * pure-turi but bottoms out in `tuple2-eq-carrier?`, an inline-C body that casts
 * each Tuple2 to a { e1, e2 } struct and calls two element comparators through C
 * function pointers.  Re-implement it as a native: read both fields (a make-
 * struct Tuple2 is a TuriStruct; a carrier int points at an int64[2] {e1,e2}),
 * and invoke the comparators (turi closures) via turi_call. */
static int64_t wk_tuple2_field(TuriValue t, int idx) {
    bool found = false;
    TuriValue f = turi_struct_field(t, (uint32_t)idx, &found);
    if (found) return (f.tag == TURI_BOOL) ? (f.as_bool ? 1 : 0) : f.as_int;
    int64_t *p = (int64_t *)(intptr_t)t.as_int;
    return p ? p[idx] : 0;
}
static TuriValue native_tuple2_eq_carrier(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 4) return turi_bool(false);
    int64_t a1 = wk_tuple2_field(a[0], 0), a2 = wk_tuple2_field(a[0], 1);
    int64_t b1 = wk_tuple2_field(a[1], 0), b2 = wk_tuple2_field(a[1], 1);
    TuriValue c1args[2] = { turi_int(a1), turi_int(b1) };
    TuriValue r1 = turi_call(env, a[2], c1args, 2);
    if (turi_is_error(r1) || env->throwing) return r1;  /* propagate callback error */
    bool e1 = (r1.tag == TURI_BOOL) ? r1.as_bool : (r1.as_int != 0);
    if (!e1) return turi_bool(false);
    TuriValue c2args[2] = { turi_int(a2), turi_int(b2) };
    TuriValue r2 = turi_call(env, a[3], c2args, 2);
    if (turi_is_error(r2) || env->throwing) return r2;  /* propagate callback error */
    bool e2 = (r2.tag == TURI_BOOL) ? r2.as_bool : (r2.as_int != 0);
    return turi_bool(e2);
}

static void wk_register_backtrack_natives(TuriEnv *env) {
    turi_env_register_native(env, "tuple2-eq-carrier?", native_tuple2_eq_carrier, NULL);
    turi_env_register_native(env, "bt-nil",        native_bt_nil,       NULL);
    turi_env_register_native(env, "bt-cons",       native_bt_cons,      NULL);
    turi_env_register_native(env, "mzero",         native_bt_nil,       NULL);
    turi_env_register_native(env, "mreturn",       native_bt_mreturn,   NULL);
    turi_env_register_native(env, "mplus",         native_bt_mplus,     NULL);
    turi_env_register_native(env, "mbind",         native_bt_mbind,     NULL);
    turi_env_register_native(env, "bt-length",     native_bt_length,    NULL);
    turi_env_register_native(env, "bt-print",      native_bt_print,     NULL);
    turi_env_register_native(env, "bt-apply-fat",  native_bt_apply_fat, NULL);
}

/* -------------------------------------------------------------------------
 * SX1 (solver-extension-plan): stdlib/trail.tur -- backtrackable state.
 *
 * Every binding in trail.tur is inline-C over src/runtime/trail.c, which the
 * tree-walker cannot execute, so without these shims the whole module resolves
 * to nothing under --interpret.
 *
 * Unlike the backtrack.tur block above -- which had to REIMPLEMENT its cons
 * cell (`wk_bt_cell`) because the compiled layout lived only in emitted C --
 * nothing is reimplemented here.  src/runtime/trail.c is in TUR_CORE_SOURCES,
 * so this process already has the real trail linked; each shim is a direct
 * call, and the interpreter therefore shares one trail implementation with the
 * compiled path rather than approximating it.  A stamp or generation bug can
 * only be in the one place.
 *
 * Representations, matching the compiled `defopaque`s: `BtCell` and `GCell` are
 * `:ptr` and `Mark` is a packed `:int`, and all three box as `turi_int` -- the
 * same handle-as-int64 convention the String fallbacks below use.
 *
 * bt-scope and with-untrailed get NO shim on purpose: they are ordinary
 * Turmeric over these primitives (stdlib/trail.tur), so shimming the
 * primitives makes the brackets work for free -- the same reason backtrack.tur's
 * workers needed none.
 * ---------------------------------------------------------------------- */

static TuriValue native_bt_cell_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int((int64_t)(intptr_t)tur_bt_cell_new((n > 0) ? a[0].as_int : 0));
}
static TuriValue native_bt_lvar_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int((int64_t)(intptr_t)tur_bt_lvar_new((n > 0) ? a[0].as_int : 0));
}
static TuriValue native_bt_cell_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n > 0) tur_bt_cell_free((void *)(intptr_t)a[0].as_int);
    return turi_nil();
}
static TuriValue native_bt_get(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n == 0) return turi_int(0);
    return turi_int(tur_bt_cell_get((void *)(intptr_t)a[0].as_int));
}
static TuriValue native_bt_bound(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n == 0) return turi_bool(false);
    return turi_bool(tur_bt_cell_bound((void *)(intptr_t)a[0].as_int));
}
static TuriValue native_bt_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_bool(false);
    return turi_bool(tur_bt_cell_set((void *)(intptr_t)a[0].as_int, a[1].as_int));
}

/* A GCell is the same struct; what makes it never-trailed is that the write is
 * bracketed by pause/resume.  trail.tur's g-set! does exactly this, and getting
 * it wrong here would silently make the per-cell opt-out a trailed cell -- a
 * wrong answer the interpreter would produce and the compiled path would not. */
static TuriValue native_g_set(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 2) return turi_nil();
    tur_trail_pause();
    tur_bt_cell_set((void *)(intptr_t)a[0].as_int, a[1].as_int);
    tur_trail_resume();
    return turi_nil();
}

static TuriValue native_bt_mark(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_int(tur_trail_mark_packed());
}
static TuriValue native_bt_undo_to(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n == 0) return turi_bool(false);
    return turi_bool(tur_trail_undo_to_packed(a[0].as_int));
}
static TuriValue native_bt_commit_to(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n == 0) return turi_bool(false);
    return turi_bool(tur_trail_commit_to_packed(a[0].as_int));
}
static TuriValue native_bt_level(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_int(tur_trail_level_i64());
}
static TuriValue native_bt_depth(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    return turi_int(tur_trail_depth_i64());
}
static TuriValue native_untrailed_begin(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    tur_trail_pause();
    return turi_nil();
}
static TuriValue native_untrailed_end(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    tur_trail_resume();
    return turi_nil();
}
static TuriValue native_trail_reset(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    tur_trail_reset();
    return turi_nil();
}

static void wk_register_trail_natives(TuriEnv *env) {
    turi_env_register_native(env, "bt-cell-new",     native_bt_cell_new,     NULL);
    turi_env_register_native(env, "bt-lvar-new",     native_bt_lvar_new,     NULL);
    turi_env_register_native(env, "bt-cell-free",    native_bt_cell_free,    NULL);
    turi_env_register_native(env, "bt-get",          native_bt_get,          NULL);
    turi_env_register_native(env, "bt-bound?",       native_bt_bound,        NULL);
    turi_env_register_native(env, "bt-set!",         native_bt_set,          NULL);
    /* g-cell-new / g-cell-free are the SAME allocator and free as the BtCell
     * pair -- trail.tur spells them separately only so the never-trailed cell
     * gets a distinct type at the language level. */
    turi_env_register_native(env, "g-cell-new",      native_bt_cell_new,     NULL);
    turi_env_register_native(env, "g-cell-free",     native_bt_cell_free,    NULL);
    turi_env_register_native(env, "g-get",           native_bt_get,          NULL);
    turi_env_register_native(env, "g-set!",          native_g_set,           NULL);
    turi_env_register_native(env, "bt-mark",         native_bt_mark,         NULL);
    turi_env_register_native(env, "bt-undo-to!",     native_bt_undo_to,      NULL);
    turi_env_register_native(env, "bt-commit-to!",   native_bt_commit_to,    NULL);
    turi_env_register_native(env, "bt-level",        native_bt_level,        NULL);
    turi_env_register_native(env, "bt-depth",        native_bt_depth,        NULL);
    turi_env_register_native(env, "untrailed-begin", native_untrailed_begin, NULL);
    turi_env_register_native(env, "untrailed-end",   native_untrailed_end,   NULL);
    turi_env_register_native(env, "trail-reset!",    native_trail_reset,     NULL);
}

static void wk_register_proc_fs_natives(TuriEnv *env) {
    turi_env_register_native(env, "process/spawn-raw",    native_process_spawn,     NULL);
    turi_env_register_native(env, "process/child-of-raw", native_process_child_of,  NULL);
    turi_env_register_native(env, "process/wait-raw",     native_process_wait,      NULL);
    turi_env_register_native(env, "fs/tmpfile",       native_fs_tmpfile,        NULL);
    turi_env_register_native(env, "fs/tmpfile-path",  native_fs_tmpfile_path,   NULL);
    turi_env_register_native(env, "fs/tmpfile-fd",    native_fs_tmpfile_fd,     NULL);
    turi_env_register_native(env, "fs/tmpfile-free",  native_fs_tmpfile_free,   NULL);
    /* fs-functions-compiled-only: the rest of stdlib/fs.tur, plus
     * fs/read-string (fs-string.tur). */
    turi_env_register_native(env, "fs/read-text",     native_fs_read_text,      NULL);
    turi_env_register_native(env, "fs/read-string",   native_fs_read_string,    NULL);
    turi_env_register_native(env, "fs/write-text",    native_fs_write_text,     NULL);
    turi_env_register_native(env, "fs/append-text",   native_fs_append_text,    NULL);
    turi_env_register_native(env, "fs/read-lines",    native_fs_read_lines,     NULL);
    turi_env_register_native(env, "fs/read-dir",      native_fs_read_dir,       NULL);
    turi_env_register_native(env, "fs/glob",          native_fs_glob,           NULL);
    turi_env_register_native(env, "fs/paths-free",    native_fs_paths_free,     NULL);
    turi_env_register_native(env, "fs/path-join",     native_fs_path_join,      NULL);
    turi_env_register_native(env, "fs/dup-cstr",      native_fs_dup_cstr,       NULL);
    turi_env_register_native(env, "fs/free-cstr",     native_fs_free_cstr,      NULL);
    turi_env_register_native(env, "fs/stat",          native_fs_stat,           NULL);
    turi_env_register_native(env, "fs/lstat",         native_fs_lstat,          NULL);
    turi_env_register_native(env, "fs/stat-free",     native_fs_stat_free,      NULL);
    turi_env_register_native(env, "fs/stat-size",     native_fs_stat_size,      NULL);
    turi_env_register_native(env, "fs/stat-mtime",    native_fs_stat_mtime,     NULL);
    turi_env_register_native(env, "fs/stat-mode",     native_fs_stat_mode,      NULL);
    turi_env_register_native(env, "fs/stat-atime",    native_fs_stat_atime,     NULL);
    turi_env_register_native(env, "fs/exists?",       native_fs_exists,         NULL);
    turi_env_register_native(env, "fs/file?",         native_fs_file_p,         NULL);
    turi_env_register_native(env, "fs/dir?",          native_fs_dir_p,          NULL);
    turi_env_register_native(env, "fs/walk-dir?",     native_fs_walk_dir_p,     NULL);
    turi_env_register_native(env, "fs/symlink?",      native_fs_symlink_p,      NULL);
    turi_env_register_native(env, "fs/mkdir",         native_fs_mkdir,          NULL);
    turi_env_register_native(env, "fs/mkdirp",        native_fs_mkdirp,         NULL);
    turi_env_register_native(env, "fs/rmdir",         native_fs_rmdir,          NULL);
    turi_env_register_native(env, "fs/rm",            native_fs_rm,             NULL);
    turi_env_register_native(env, "fs/rename",        native_fs_rename,         NULL);
    turi_env_register_native(env, "fs/copy",          native_fs_copy,           NULL);
    turi_env_register_native(env, "fs/chmod",         native_fs_chmod,          NULL);
    turi_env_register_native(env, "fs/symlink",       native_fs_symlink,        NULL);
    turi_env_register_native(env, "fs/readlink",      native_fs_readlink,       NULL);
    turi_env_register_native(env, "fs/realpath",      native_fs_realpath,       NULL);
    turi_env_register_native(env, "fs/file-dev",      native_fs_file_dev,       NULL);
    turi_env_register_native(env, "fs/file-ino",      native_fs_file_ino,       NULL);
}

/* -------------------------------------------------------------------------
 * R1 (turi-interpret-flip-residual-plan): serial.tur Serializable instances.
 *
 * serialize packs a length-prefixed little-endian byte buffer (int64* header
 * word 0 = data length, data starts at word 1 -- the same layout as Bytes);
 * deserialize reads it back.  Registered under the elaborator instance-binding
 * names so (.serialize x) dispatch and the direct __inst_* calls both resolve.
 * ---------------------------------------------------------------------- */
static TuriValue native_serialize_int(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t v = (n > 0) ? a[0].as_int : 0;
    int64_t *buf = (int64_t *)malloc(sizeof(int64_t) + 8);
    if (!buf) return turi_nil();
    buf[0] = 8;
    uint8_t *p = (uint8_t *)(buf + 1);
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xff);
    return wk_int_ptr(buf);
}
static TuriValue native_deserialize_int(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_int(0);
    int64_t *b = (int64_t *)(intptr_t)a[0].as_int;
    if (b[0] < 8) return turi_int(0);
    uint8_t *p = (uint8_t *)(b + 1);
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= ((uint64_t)p[i]) << (8 * i);
    return turi_int((int64_t)v);
}
static TuriValue native_serialize_bool(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t v = 0;
    if (n > 0) v = (a[0].tag == TURI_BOOL) ? (a[0].as_bool ? 1 : 0) : (a[0].as_int != 0);
    int64_t *buf = (int64_t *)malloc(sizeof(int64_t) + 1);
    if (!buf) return turi_nil();
    buf[0] = 1;
    *(uint8_t *)(buf + 1) = (uint8_t)v;
    return wk_int_ptr(buf);
}
static TuriValue native_deserialize_bool(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_int(0);
    int64_t *b = (int64_t *)(intptr_t)a[0].as_int;
    if (b[0] < 1) return turi_int(0);
    return turi_int(*(uint8_t *)(b + 1) ? 1 : 0);
}

static void wk_register_serial_natives(TuriEnv *env) {
    turi_env_register_native(env, "__inst_Serializable_serialize_int",     native_serialize_int,     NULL);
    turi_env_register_native(env, "__inst_Serializable_deserialize_int",   native_deserialize_int,   NULL);
    turi_env_register_native(env, "__inst_Serializable_serialize_bool",    native_serialize_bool,    NULL);
    turi_env_register_native(env, "__inst_Serializable_deserialize_bool",  native_deserialize_bool,  NULL);
}

/* -------------------------------------------------------------------------
 * R1 (turi-interpret-flip-residual-plan): serial.tur Bytes native shims.
 *
 * Bytes is a malloc'd int64_t* whose word 0 holds the length and whose data
 * starts at word 1 (the compiled ABI).  bytes-alloc/len/data/free re-implement
 * that layout exactly.
 * ---------------------------------------------------------------------- */
static TuriValue native_bytes_alloc(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t len = (n > 0) ? a[0].as_int : 0;
    if (len < 0) len = 0;
    /* `8 + len` wraps on a 32-bit size_t (the wasm32 libturi), and the
     * memset below then runs past a tiny block. */
    if ((uint64_t)len > SIZE_MAX - sizeof(int64_t) || !turi_prov_alloc_ok(env, len, 1))
        return turi_errorf("bytes-alloc: length %lld out of range", (long long)len);
    int64_t *buf = (int64_t *)malloc(sizeof(int64_t) + (size_t)len);
    if (!buf) return turi_nil();
    buf[0] = len;
    memset(buf + 1, 0, (size_t)len);
    return wk_int_ptr(buf);
}
static TuriValue native_bytes_len(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_int(0);
    return turi_int(((int64_t *)(intptr_t)a[0].as_int)[0]);
}
static TuriValue native_bytes_data(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_nil();
    return wk_int_ptr((int64_t *)(intptr_t)a[0].as_int + 1);
}
static TuriValue native_bytes_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n > 0 && a[0].as_int) free((void *)(intptr_t)a[0].as_int);
    return turi_nil();
}

static void wk_register_bytes_natives(TuriEnv *env) {
    turi_env_register_native(env, "bytes-alloc", native_bytes_alloc, NULL);
    turi_env_register_native(env, "bytes-len",   native_bytes_len,   NULL);
    turi_env_register_native(env, "bytes-data",  native_bytes_data,  NULL);
    turi_env_register_native(env, "bytes-free",  native_bytes_free,  NULL);
}

/* -------------------------------------------------------------------------
 * R1 (turi-interpret-flip-residual-plan): taskgroup.tur TaskGroupBlock shims.
 *
 * Replica of taskgroup.tur's TaskGroupBlock.  We include cancel_reason in the
 * allocation (the canonical documented layout) so cancel-with-reason is safe;
 * taskgroup.tur's own `task-group-new` inline-C declares and allocates the same
 * trailing field, so the two layouts agree -- keep them in step when either
 * side gains a field.
 *
 * The cancel native does NOT touch the per-fiber thread-local cancelled flag
 * (tur_fiber_set_cancelled) that the inline-C body sets: under --interpret no
 * fibers are running, and the fixtures observe only the group's own flag.
 * ---------------------------------------------------------------------- */
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t done_cond;
    int64_t task_count;
    int64_t completed_count;
    bool cancelled;
    bool done;
    int64_t cancel_reason;
} WkTaskGroup;

static TuriValue native_task_group_new(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)a; (void)n; (void)ud;
    WkTaskGroup *g = (WkTaskGroup *)malloc(sizeof(WkTaskGroup));
    if (!g) return turi_nil();
    pthread_mutex_init(&g->lock, NULL);
    pthread_cond_init(&g->done_cond, NULL);
    g->task_count = 0; g->completed_count = 0;
    g->cancelled = false; g->done = false; g->cancel_reason = 0;
    return wk_int_ptr(g);
}
static TuriValue native_task_group_cancel(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_nil();
    WkTaskGroup *g = (WkTaskGroup *)(intptr_t)a[0].as_int;
    pthread_mutex_lock(&g->lock);
    g->cancelled = true; g->done = true; g->cancel_reason = 0;
    pthread_cond_broadcast(&g->done_cond);
    pthread_mutex_unlock(&g->lock);
    return turi_nil();
}
static TuriValue native_task_group_wait(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_nil();
    WkTaskGroup *g = (WkTaskGroup *)(intptr_t)a[0].as_int;
    pthread_mutex_lock(&g->lock);
    while (!g->done) pthread_cond_wait(&g->done_cond, &g->lock);
    pthread_mutex_unlock(&g->lock);
    return turi_nil();
}
static TuriValue native_task_group_cancelled(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_bool(false);
    WkTaskGroup *g = (WkTaskGroup *)(intptr_t)a[0].as_int;
    pthread_mutex_lock(&g->lock);
    bool c = g->cancelled;
    pthread_mutex_unlock(&g->lock);
    return turi_bool(c);
}
static TuriValue native_task_group_free(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    if (n < 1 || !a[0].as_int) return turi_nil();
    WkTaskGroup *g = (WkTaskGroup *)(intptr_t)a[0].as_int;
    pthread_mutex_destroy(&g->lock);
    pthread_cond_destroy(&g->done_cond);
    free(g);
    return turi_nil();
}

static void wk_register_taskgroup_natives(TuriEnv *env) {
    turi_env_register_native(env, "task-group-new",        native_task_group_new,       NULL);
    turi_env_register_native(env, "task-group-cancel",     native_task_group_cancel,    NULL);
    turi_env_register_native(env, "task-group-wait",       native_task_group_wait,      NULL);
    turi_env_register_native(env, "task-group-cancelled?", native_task_group_cancelled, NULL);
    turi_env_register_native(env, "task-group-free",       native_task_group_free,      NULL);
}

/* -------------------------------------------------------------------------
 * Native overrides for typeclass instance methods with inline-C bodies.
 * These are registered under the elaborator-generated C binding names
 * (e.g. __inst_Show_show_int) so that eval_apply can find them when a
 * function has an EX_INLINE_C body.
 * ---------------------------------------------------------------------- */

/* Show [int].show: format int64 as decimal string */
static TuriValue native_show_int(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    int64_t v = (n > 0) ? a[0].as_int : 0;
    char *buf = (char *)malloc(32);
    if (!buf) return turi_nil();
    snprintf(buf, 32, "%lld", (long long)v);
    /* Note: this leaks 'buf'. Acceptable for interpreter mode. */
    return turi_cstr(buf);
}

/* show-float: standalone show function for floats (used in show-float fixture) */
static TuriValue native_show_float_fn(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double v = (n > 0 && a[0].tag == TURI_FLOAT) ? a[0].as_float : 0.0;
    char *buf = (char *)malloc(64);
    if (!buf) return turi_nil();
    snprintf(buf, 64, "%g", v);
    return turi_cstr(buf);
}

/* ---- Show instance-method fallbacks: return an OWNED String -----------------
 * show-owned-result-plan stage 4/5: the stdlib `Show` renders to an owned
 * `String`, and its numeric/float instance bodies are inline-C the tree-walker
 * cannot execute.  These fallbacks build a real String (via tur_string_from_*)
 * and box the handle as turi_int -- the same representation string_native.c
 * uses -- so `(show x)` under `--interpret` returns a releasable String, not a
 * bare cstr (which string/to-cstr / string/release would then misread). */
static TuriValue show_str_of_cstr(const char *s) {
    return turi_int((int64_t)(intptr_t)tur_string_from_cstr(s));
}
static TuriValue native_show_int_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return turi_int((int64_t)(intptr_t)tur_string_from_int((n > 0) ? a[0].as_int : 0));
}
static TuriValue native_show_uint_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    char buf[24];
    snprintf(buf, sizeof buf, "%llu",
             (unsigned long long)((n > 0) ? (uint64_t)a[0].as_int : 0));
    return show_str_of_cstr(buf);
}
static TuriValue native_show_float_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    double v = (n > 0 && a[0].tag == TURI_FLOAT) ? a[0].as_float : 0.0;
    char buf[32];
    snprintf(buf, sizeof buf, "%g", v);
    return show_str_of_cstr(buf);
}
static TuriValue native_show_bool_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    bool v = (n > 0 && a[0].tag == TURI_BOOL) ? a[0].as_bool : false;
    return show_str_of_cstr(v ? "true" : "false");
}
static TuriValue native_show_cstr_str(TuriEnv *env, TuriValue *a, uint32_t n, void *ud) {
    (void)env; (void)ud;
    return show_str_of_cstr((n > 0 && a[0].tag == TURI_CSTR) ? json_arg_cstr(a[0]) : "");
}

/* show-string-fputs: write a cstr to stdout with no trailing newline.
 *
 * stdlib/typeclass-show.tur spells this as an inline-C `fputs`, which the
 * tree-walker cannot execute -- so `print-show` (the only caller) aborted the
 * whole program under `--interpret` even though `show` / `show-line` interpret
 * fine.  Overriding it natively keeps `print-show` on the interpreted path. */
static TuriValue native_show_string_fputs(TuriEnv *env, TuriValue *a,
                                          uint32_t n, void *ud) {
    (void)env; (void)ud;
    const char *s = (n > 0) ? json_arg_cstr(a[0]) : NULL;
    if (s) fputs(s, stdout);
    return turi_nil();
}

void wk_register_typeclass_natives(TuriEnv *env) {
    /* Show typeclass instances -- return owned String (stage 4/5).  Signed
     * fixed-width types carry as int64 in the interpreter, so they share the
     * int fallback; unsigned share the %llu fallback. */
    turi_env_register_native(env, "__inst_Show_show_int",     native_show_int_str,   NULL);
    turi_env_register_native(env, "__inst_Show_show_int8",    native_show_int_str,   NULL);
    turi_env_register_native(env, "__inst_Show_show_int16",   native_show_int_str,   NULL);
    turi_env_register_native(env, "__inst_Show_show_int32",   native_show_int_str,   NULL);
    turi_env_register_native(env, "__inst_Show_show_uint8",   native_show_uint_str,  NULL);
    turi_env_register_native(env, "__inst_Show_show_uint16",  native_show_uint_str,  NULL);
    turi_env_register_native(env, "__inst_Show_show_uint32",  native_show_uint_str,  NULL);
    turi_env_register_native(env, "__inst_Show_show_uint64",  native_show_uint_str,  NULL);
    turi_env_register_native(env, "__inst_Show_show_float",   native_show_float_str, NULL);
    turi_env_register_native(env, "__inst_Show_show_float32", native_show_float_str, NULL);
    /* NOTE: do NOT register the carrier-fallback `__inst_Show_show_T` here.
     * The `_T` suffix is the ABSTRACT/carrier mangling; pre-binding it would
     * silently HIJACK any user Show instance over a carrier-typed receiver
     * (opaque handle, rc<T>, ...) and mis-render it.  Leaving it unbound lets
     * the user's own instance method resolve. */
    turi_env_register_native(env, "__inst_Show_show_bool",  native_show_bool_str,  NULL);
    turi_env_register_native(env, "__inst_Show_show_cstr",  native_show_cstr_str,  NULL);
    /* Standalone cstr show helpers (NOT the Show class): used by fixtures that
     * call bare show-int/show-float and expect a cstr. */
    turi_env_register_native_typed(env, "show-float", native_show_float_fn, NULL, TUR_NRT_CSTR);
    turi_env_register_native_typed(env, "show-int",   native_show_int,      NULL, TUR_NRT_CSTR);
    /* print-show's output helper -- inline-C in the stdlib, native here. */
    turi_env_register_native(env, "show-string-fputs",
                             native_show_string_fputs, NULL);
}

/* Native implementation of tur-contract-check (bool * cstr -> void).
 * Panics (exit 1) if the condition is false; otherwise returns nil. */
TuriValue native_contract_check(TuriEnv *env, TuriValue *args,
                                        uint32_t n, void *ud) {
    (void)env; (void)ud;
    bool cond = true;
    if (n >= 1) {
        TuriValue a = args[0];
        if (a.tag == TURI_BOOL)      cond = a.as_bool;
        else if (a.tag == TURI_INT)  cond = (a.as_int != 0);
        else if (a.tag == TURI_NIL)  cond = false;
    }
    if (!cond) {
        const char *msg = (n >= 2 && args[1].tag == TURI_CSTR && args[1].as_cstr)
                          ? args[1].as_cstr : "Assertion failed";
        turi_host_exit_guard(env, msg);
        fprintf(stderr, "panic at\n%s\n", msg);
        fflush(stderr);
        exit(1);
    }
    return turi_nil();
}

/* Native implementation of tur-contract-check-at (bool * cstr * cstr * int ->
 * void): tur-contract-check, naming the predicate's site the way a compiled
 * build's `tur_panic_at` does -- `panic at boom.tur:2: msg`. */
TuriValue native_contract_check_at(TuriEnv *env, TuriValue *args,
                                   uint32_t n, void *ud) {
    (void)ud;
    bool cond = true;
    if (n >= 1) {
        TuriValue a = args[0];
        if (a.tag == TURI_BOOL)      cond = a.as_bool;
        else if (a.tag == TURI_INT)  cond = (a.as_int != 0);
        else if (a.tag == TURI_NIL)  cond = false;
    }
    if (!cond) {
        const char *msg = (n >= 2 && args[1].tag == TURI_CSTR && args[1].as_cstr)
                          ? args[1].as_cstr : "Assertion failed";
        const char *file = (n >= 3 && args[2].tag == TURI_CSTR && args[2].as_cstr)
                           ? args[2].as_cstr : NULL;
        long long line = (n >= 4 && args[3].tag == TURI_INT) ? (long long)args[3].as_int : 0;
        turi_host_exit_guard(env, msg);
        if (file && *file) fprintf(stderr, "panic at %s:%lld: %s\n", file, line, msg);
        else               fprintf(stderr, "panic at\n%s\n", msg);
        fflush(stderr);
        exit(1);
    }
    return turi_nil();
}

/* Native implementation of tur-contract-check-inv (obj pred msg -> void).
 * Calls pred(obj); panics if it returns false. */
TuriValue native_contract_check_inv(TuriEnv *env, TuriValue *args,
                                            uint32_t n, void *ud) {
    (void)ud;
    if (n < 3) return turi_nil();
    TuriValue obj  = args[0];
    TuriValue pred = args[1];
    const char *msg = (args[2].tag == TURI_CSTR && args[2].as_cstr)
                      ? args[2].as_cstr : "Invariant failed";
    if (pred.tag != TURI_CLOSURE || !pred.as_closure) {
        turi_host_exit_guard(env, msg);
        fprintf(stderr, "panic at\n%s (bad predicate)\n", msg);
        fflush(stderr);
        exit(1);
    }
    TuriValue result = turi_call(env, pred, &obj, 1);
    if (turi_is_error(result) || env->throwing) return result;  /* propagate callback error */
    bool ok = true;
    if (result.tag == TURI_BOOL)     ok = result.as_bool;
    else if (result.tag == TURI_INT) ok = (result.as_int != 0);
    else if (result.tag == TURI_NIL) ok = false;
    if (!ok) {
        turi_host_exit_guard(env, msg);
        fprintf(stderr, "panic at\n%s\n", msg);
        fflush(stderr);
        exit(1);
    }
    return turi_nil();
}

/* Native contract-enabled? -- always returns true in worker mode. */
TuriValue native_contract_enabled(TuriEnv *env, TuriValue *args,
                                          uint32_t n, void *ud) {
    (void)env; (void)args; (void)n; (void)ud;
    return turi_bool(true);
}

/* PS3 (playground-session-hygiene-plan): documentation natives.  The only
 * compiled definition of doc-lookup is an inline-C body in the generated
 * stdlib/docstrings.tur, which the tree-walker cannot run and nothing preloads,
 * so every interpreter -- the playground included -- answered `(doc ...)` with
 * "unknown function or operator 'doc-lookup'".  Both read the generated table
 * directly (src/turi/docstrings.c). */

/* (doc-lookup name) -- the docstring for `name`, or 0 when there is none: the
 * same answers as the tur/docstrings module this overrides when it is loaded. */
static TuriValue native_doc_lookup(TuriEnv *env, TuriValue *args, uint32_t n,
                                   void *ud) {
    (void)env; (void)ud;
    if (n < 1 || args[0].tag != TURI_CSTR || !args[0].as_cstr) return turi_int(0);
    const char *doc = tur_docstring_lookup(args[0].as_cstr);
    return doc ? turi_cstr(doc) : turi_int(0);
}

/* (doc-print name) -- what the `doc` macro expands to: print the documentation
 * for a builtin, special form, or stdlib name, or say there is none. */
static TuriValue native_doc_print(TuriEnv *env, TuriValue *args, uint32_t n,
                                  void *ud) {
    (void)ud;
    if (!turi_env_has_cap(env, TURI_CAP_IO))
        return turi_error("doc-print: capability denied (io)");
    const char *name = (n >= 1 && args[0].tag == TURI_CSTR) ? args[0].as_cstr : NULL;
    const char *doc  = name ? tur_doc_prefer(name, tur_docstring_lookup(name)) : NULL;
    puts(doc ? doc : "No documentation found.");
    return turi_nil();
}

/* -------------------------------------------------------------------------
 * Public entry point: register the full interpreter native override set.
 *
 * This is the exact sequence src/main.c's cmd_eval ran inline; relocated here
 * so the WASM REPL (src/web/wasm_glue.c) and `tur repl` (src/turi/repl.c) call
 * the same block and cannot drift.  Call AFTER turi_env_preload_*.
 * ---------------------------------------------------------------------- */
/* ============================================================================
 * SYNTAX natives -- first-class syntax objects (TURI_SYNTAX wrapping a
 * compiler Form*).  Stage 1 of docs/archive/macro-system-direction-plan.md:
 * the value plumbing that macro-time evaluation (Stage 2's defmacro*) will
 * run on, landed first as REPL/interpreter surface so it is exercisable on
 * its own.  Forms constructed here are allocated from env->sym_arena
 * (env-lifetime; never scratch) and symbols intern into env->st.
 * ==========================================================================*/

static const char *sx_tag_name(TuriTag t) {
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

/* Arg guard: the wrapped Form* when args[i] is a syntax object, else NULL. */
static Form *sx_arg(TuriValue *a, uint32_t n, uint32_t i) {
    if (i >= n || a[i].tag != TURI_SYNTAX) return NULL;
    return a[i].as_syntax;
}

/* The forms whose payload is a list of items.  The brace data literals
 * (`#map{...}`, `#set{...}`, and the `#fx{...}` / bare `#{...}` map) carry the
 * same payload as F_LIST, so syntax-len / -nth / -first / -rest read their
 * items too: a macro taking `#map{:k v ...}` walks it as k, v, ... */
static bool sx_is_seq(const Form *f) {
    return f && (f->tag == F_LIST || f->tag == F_VEC || f->tag == F_MAP ||
                 f->tag == F_SET || f->tag == F_MAP_LITERAL ||
                 f->tag == F_SET_LITERAL);
}

/* Read the first form of `text` the way read-string does; NULL when it does
 * not parse.  Spans are relative to `text` (file id 0). */
static Form *sx_read_first(TuriEnv *e, const char *text) {
    /* Copy the source into the env-lifetime arena so any Form slices that
     * borrow from it stay valid after the caller's string dies. */
    size_t len = strlen(text);
    char *src = (char *)arena_alloc(&e->sym_arena, len + 1);
    memcpy(src, text, len + 1);

    /* The reader reports through the diagnostic file registry, which the
     * enclosing eval (or, when called from a defmacro* body, the enclosing
     * COMPILE) owns right now -- snapshot the whole registry and the
     * had-error flag, parse under a temporary file entry, put both back.
     * diag_files_restore deliberately skips id 0, so the saved table is put
     * back whole with diag_files_replace -- which, unlike re-registering
     * each entry, does not read through them: an entry can point into an
     * env an embedder has since freed. */
    bool saved_had = diag_had_error();
    const SourceFile *saved_files[DIAG_MAX_FILES];
    size_t n_saved = diag_files_save(saved_files, DIAG_MAX_FILES);
    diag_reset();
    SourceFile sfile = {0};
    sfile.path        = "<read-string>";
    sfile.src         = src;
    sfile.len         = len;
    sfile.file_id     = 0;
    sfile.reader_type = e->reader_type;
    diag_register_file(&sfile);

    uint32_t nforms = 0;
    Form **forms = read_all_with_registry(&e->sym_arena, &e->st, &sfile,
                                          e->reader_macros, &nforms);
    bool bad = (!forms || nforms == 0 || diag_had_error());
    diag_reset();
    diag_files_replace(saved_files, n_saved);
    if (saved_had) diag_force_had_error();
    /* First form only (Clojure read-string semantics). */
    return bad ? NULL : forms[0];
}

static TuriValue native_read_string(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].tag != TURI_CSTR || !a[0].as_cstr)
        return turi_errorf("read-string: expected a string, got %s",
                           n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    Form *f = sx_read_first(e, a[0].as_cstr);
    if (!f) return turi_errorf("read-string: could not parse \"%s\"", a[0].as_cstr);
    return turi_syntax_val(f);
}

/* ---- read-string-at (xml-html-followups-plan A5) ------------------------
 *
 * A macro that reads code out of a string literal -- tur-html's `${...}`
 * holes -- gets forms whose spans point into "<read-string>", so a type
 * error in the code is reported nowhere useful.  read-string-at moves them
 * to where the text sits in the user's file. */

/* Children of a form, for the span walk: the forms carrying a list payload. */
static bool sx_has_items(const Form *f) {
    switch (f->tag) {
        case F_LIST: case F_VEC: case F_MAP: case F_SET:
        case F_MAP_LITERAL: case F_SET_LITERAL:
        case F_QUOTE: case F_QUASIQUOTE:
        case F_UNQUOTE: case F_UNQUOTE_SPLICING:
        case F_TYPE_ANN: case F_CONTRACT_TYPE:
        case F_READER_COND: case F_RANGE_VAR:
            return true;
        default:
            return false;
    }
}

/* Give every form under f the span `s` (the fallback). */
static void sx_set_span_all(Form *f, Span s) {
    if (!f) return;
    f->span = s;
    if (sx_has_items(f))
        for (uint32_t i = 0; i < f->as.list.len; i++)
            sx_set_span_all(f->as.list.items[i], s);
}

typedef struct {
    const SourceFile *sf;
    Span anchor;
    const uint32_t *map;   /* source offset of each byte of the text, and one past */
    uint32_t n;            /* bytes of text */
} SxSpanMap;

/* Line and column of source offset p, counted from the anchor's start. */
static void sx_line_col(const SxSpanMap *m, uint32_t p, uint32_t *line, uint32_t *col) {
    uint32_t l = m->anchor.line, last_nl = UINT32_MAX;
    for (uint32_t q = m->anchor.off_start; q < p && q < m->sf->len; q++)
        if (m->sf->src[q] == '\n') { l++; last_nl = q; }
    *line = l;
    *col = last_nl == UINT32_MAX ? m->anchor.col_start + (p - m->anchor.off_start)
                                 : p - last_nl;
}

static void sx_respan(Form *f, const SxSpanMap *m) {
    if (!f) return;
    uint32_t lo = f->span.off_start <= m->n ? f->span.off_start : m->n;
    uint32_t hi = f->span.off_end <= m->n ? f->span.off_end : m->n;
    if (hi < lo) hi = lo;
    Span s = m->anchor;
    s.off_start = m->map[lo];
    s.off_end   = m->map[hi];
    uint32_t el, ec;
    sx_line_col(m, s.off_start, &s.line, &s.col_start);
    sx_line_col(m, s.off_end, &el, &ec);
    s.col_end = (el == s.line && ec > s.col_start) ? ec : s.col_start + 1;
    f->span = s;
    if (sx_has_items(f))
        for (uint32_t i = 0; i < f->as.list.len; i++)
            sx_respan(f->as.list.items[i], m);
}

/* Map bytes k..k+n of the anchor literal's VALUE to source offsets.  The
 * anchor is a "..." literal (its simple escapes are two source bytes for
 * one value byte) or a raw reader-macro call `#name{...}` (a backslash
 * escapes the next byte the same way).  False when the source is not the
 * anchor's, or an escape the walk does not model (\x.., \u{..}) comes
 * first. */
static bool sx_map_text(const SourceFile *sf, Span anchor, uint64_t k,
                        uint32_t n, uint32_t *map) {
    if (!sf || !sf->src || anchor.off_end > sf->len ||
        anchor.off_start >= anchor.off_end)
        return false;
    const char *src = sf->src;
    uint32_t p = anchor.off_start, end = anchor.off_end;
    bool str = src[p] == '"';
    if (str) {
        p++;
    } else if (src[p] == '#') {
        while (p < end && src[p] != '{' && src[p] != '(' && src[p] != '[') p++;
        if (p >= end) return false;
        p++;
    } else {
        return false;
    }
    uint64_t t = 0;
    while (t <= k + n) {
        if (t >= k) map[t - k] = p;
        if (t == k + n) break;
        if (p >= end) return false;
        if (src[p] == '\\') {
            if (p + 1 >= end) return false;
            if (str && !strchr("ntr0\\\"'abfve", src[p + 1])) return false;
            p += 2;
        } else {
            p++;
        }
        t++;
    }
    return true;
}

static TuriValue native_read_string_at(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    Form *anchor = sx_arg(a, n, 1);
    if (n < 3 || a[0].tag != TURI_CSTR || !a[0].as_cstr || !anchor || a[2].tag != TURI_INT)
        return turi_errorf("read-string-at: expected (read-string-at text anchor-syntax offset)");
    const char *text = a[0].as_cstr;
    int64_t k = a[2].as_int;
    /* The user's file, looked up while the enclosing compile's registry is
     * still in place (sx_read_first swaps it out). */
    const SourceFile *sf = diag_source_file(anchor->span.file_id);
    Form *f = sx_read_first(e, text);
    if (!f) return turi_errorf("read-string-at: could not parse \"%s\"", text);
    uint32_t tn = (uint32_t)strlen(text);
    uint32_t *map = (uint32_t *)arena_alloc(&e->sym_arena, sizeof(uint32_t) * (tn + 1));
    if (k >= 0 && map && sx_map_text(sf, anchor->span, (uint64_t)k, tn, map)) {
        SxSpanMap m = { sf, anchor->span, map, tn };
        sx_respan(f, &m);
    } else {
        sx_set_span_all(f, anchor->span);
    }
    return turi_syntax_val(f);
}

static TuriValue native_syntax_tag(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    Form *f = sx_arg(a, n, 0);
    if (!f) return turi_errorf("syntax-tag: expected a syntax object, got %s",
                               n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    return turi_cstr(form_tag_name(f->tag));
}

static TuriValue native_syntax_len(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    Form *f = sx_arg(a, n, 0);
    if (!f) return turi_errorf("syntax-len: expected a syntax object, got %s",
                               n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    return turi_int(sx_is_seq(f) ? (int64_t)f->as.list.len : 0);
}

static TuriValue native_syntax_first(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    Form *f = sx_arg(a, n, 0);
    if (!f) return turi_errorf("syntax-first: expected a syntax object, got %s",
                               n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    if (!sx_is_seq(f) || f->as.list.len == 0) return turi_nil();
    return turi_syntax_val(f->as.list.items[0]);
}

static TuriValue native_syntax_rest(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    Form *f = sx_arg(a, n, 0);
    if (!f) return turi_errorf("syntax-rest: expected a syntax object, got %s",
                               n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    if (!sx_is_seq(f) || f->as.list.len <= 1)
        return turi_syntax_val(form_list(&e->sym_arena, f ? f->span : SPAN_UNKNOWN, NULL, 0));
    uint32_t len = f->as.list.len - 1;
    Form **items = (Form **)arena_alloc(&e->sym_arena, len * sizeof(Form *));
    for (uint32_t i = 0; i < len; i++) items[i] = f->as.list.items[i + 1];
    return turi_syntax_val(form_list(&e->sym_arena, f->span, items, len));
}

static TuriValue native_syntax_nth(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    Form *f = sx_arg(a, n, 0);
    if (!f || n < 2 || a[1].tag != TURI_INT)
        return turi_errorf("syntax-nth: expected (syntax-nth stx idx)");
    int64_t idx = a[1].as_int;
    if (!sx_is_seq(f) || idx < 0 || (uint64_t)idx >= f->as.list.len) return turi_nil();
    return turi_syntax_val(f->as.list.items[idx]);
}

/* Tag predicates. ud carries the FormTag to test (int-encoded). */
static TuriValue native_syntax_tag_p(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e;
    Form *f = sx_arg(a, n, 0);
    if (!f) return turi_bool(false);
    return turi_bool(f->tag == (FormTag)(intptr_t)ud);
}

static TuriValue native_syntax_to_int(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    Form *f = sx_arg(a, n, 0);
    if (!f) return turi_errorf("syntax->int: expected a syntax object, got %s",
                               n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    if (f->tag == F_INT)  return turi_int(f->as.i);
    if (f->tag == F_BOOL) return turi_int(f->as.b ? 1 : 0);
    return turi_errorf("syntax->int: form is %s, not an int literal",
                       form_tag_name(f->tag));
}

static TuriValue native_syntax_to_float(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    Form *f = sx_arg(a, n, 0);
    if (!f) return turi_errorf("syntax->float: expected a syntax object, got %s",
                               n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    if (f->tag == F_FLOAT) return turi_float(f->as.f);
    if (f->tag == F_INT)   return turi_float((double)f->as.i);
    return turi_errorf("syntax->float: form is %s, not a float literal",
                       form_tag_name(f->tag));
}

static TuriValue native_syntax_to_str(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    Form *f = sx_arg(a, n, 0);
    if (!f) return turi_errorf("syntax->str: expected a syntax object, got %s",
                               n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    if (f->tag != F_STR)
        return turi_errorf("syntax->str: form is %s, not a string literal",
                           form_tag_name(f->tag));
    /* F_STR slices are not NUL-terminated; copy into the value pool. */
    char *s = (char *)turi_val_alloc(e, f->as.s.len + 1);
    memcpy(s, f->as.s.p, f->as.s.len);
    s[f->as.s.len] = '\0';
    return turi_cstr(s);
}

static TuriValue native_syntax_sym_name(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    Form *f = sx_arg(a, n, 0);
    if (!f) return turi_errorf("syntax-sym-name: expected a syntax object, got %s",
                               n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    if (f->tag != F_SYM && f->tag != F_KEYWORD)
        return turi_errorf("syntax-sym-name: form is %s, not a symbol/keyword",
                           form_tag_name(f->tag));
    return turi_cstr(f->as.sym->name);
}

static TuriValue native_syntax_to_string(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    Form *f = sx_arg(a, n, 0);
    if (!f) return turi_errorf("syntax->string: expected a syntax object, got %s",
                               n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    Buf b;
    buf_init(&b);
    form_print(&b, f);
    char *s = (char *)turi_val_alloc(e, b.len + 1);
    memcpy(s, b.data, b.len);
    s[b.len] = '\0';
    buf_free(&b);
    return turi_cstr(s);
}

static TuriValue native_int_to_syntax(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].tag != TURI_INT)
        return turi_errorf("int->syntax: expected an int, got %s",
                           n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    return turi_syntax_val(form_int(&e->sym_arena, SPAN_UNKNOWN, a[0].as_int));
}

static TuriValue native_float_to_syntax(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].tag != TURI_FLOAT)
        return turi_errorf("float->syntax: expected a float, got %s",
                           n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    return turi_syntax_val(form_float(&e->sym_arena, SPAN_UNKNOWN, a[0].as_float));
}

static TuriValue native_bool_to_syntax(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].tag != TURI_BOOL)
        return turi_errorf("bool->syntax: expected a bool, got %s",
                           n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    return turi_syntax_val(form_bool(&e->sym_arena, SPAN_UNKNOWN, a[0].as_bool));
}

static TuriValue native_str_to_syntax(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].tag != TURI_CSTR || !a[0].as_cstr)
        return turi_errorf("str->syntax: expected a string, got %s",
                           n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    size_t len = strlen(a[0].as_cstr);
    char *copy = (char *)arena_alloc(&e->sym_arena, len + 1);
    memcpy(copy, a[0].as_cstr, len + 1);
    return turi_syntax_val(form_str(&e->sym_arena, SPAN_UNKNOWN, copy, (uint32_t)len));
}

static TuriValue native_sym_to_syntax(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1)
        return turi_errorf("sym->syntax: expected a name (string or :Sym)");
    /* Dual arg shape like str->sym: a real cstr, or a :Sym int carrier. */
    const Symbol *sym = NULL;
    if (a[0].tag == TURI_CSTR && a[0].as_cstr) {
        StrSlice sl = { a[0].as_cstr, (uint32_t)strlen(a[0].as_cstr) };
        sym = symtab_intern(&e->st, sl);
    } else if (a[0].tag == TURI_INT && a[0].as_int) {
        sym = (const Symbol *)(intptr_t)a[0].as_int;
    }
    if (!sym)
        return turi_errorf("sym->syntax: expected a name (string or :Sym), got %s",
                           sx_tag_name(a[0].tag));
    return turi_syntax_val(form_sym(&e->sym_arena, SPAN_UNKNOWN, sym));
}

/* Shared body for syntax-list / syntax-vec.  ud: 0 = list, 1 = vec.
 * Every element must itself be a syntax object; the result inherits the
 * first element's span so diagnostics against constructed forms still point
 * somewhere real. */
static TuriValue native_syntax_seq(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    bool vec = ud != NULL;
    Form **items = (n == 0) ? NULL
                            : (Form **)arena_alloc(&e->sym_arena, n * sizeof(Form *));
    for (uint32_t i = 0; i < n; i++) {
        if (a[i].tag != TURI_SYNTAX)
            return turi_errorf("%s: arg %u is %s, not a syntax object",
                               vec ? "syntax-vec" : "syntax-list",
                               i, sx_tag_name(a[i].tag));
        items[i] = a[i].as_syntax;
    }
    Span span = (n > 0 && items[0]) ? items[0]->span : SPAN_UNKNOWN;
    return turi_syntax_val(vec ? form_vec(&e->sym_arena, span, items, n)
                               : form_list(&e->sym_arena, span, items, n));
}

static TuriValue native_syntax_cons(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    Form *hd = sx_arg(a, n, 0);
    Form *tl = sx_arg(a, n, 1);
    if (!hd || !tl)
        return turi_errorf("syntax-cons: expected (syntax-cons stx stx-list)");
    /* Mirror the CT evaluator's cons: list tail prepends; nil tail makes a
     * one-element list; any other tail makes a two-element list. */
    uint32_t tail_len = 0;
    if (tl->tag == F_LIST) tail_len = tl->as.list.len;
    else if (tl->tag != F_NIL) tail_len = 1;
    Form **items = (Form **)arena_alloc(&e->sym_arena, (tail_len + 1) * sizeof(Form *));
    items[0] = hd;
    if (tl->tag == F_LIST) {
        for (uint32_t i = 0; i < tail_len; i++) items[i + 1] = tl->as.list.items[i];
    } else if (tl->tag != F_NIL) {
        items[1] = tl;
    }
    return turi_syntax_val(form_list(&e->sym_arena, hd->span, items, tail_len + 1));
}

static TuriValue native_kw_to_syntax(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].tag != TURI_CSTR || !a[0].as_cstr)
        return turi_errorf("kw->syntax: expected a name string (without the colon), got %s",
                           n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    StrSlice sl = { a[0].as_cstr, (uint32_t)strlen(a[0].as_cstr) };
    const Symbol *sym = symtab_intern(&e->st, sl);
    return turi_syntax_val(form_keyword(&e->sym_arena, SPAN_UNKNOWN, sym));
}

static TuriValue native_nil_to_syntax(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)a; (void)n; (void)ud;
    return turi_syntax_val(form_nil(&e->sym_arena, SPAN_UNKNOWN));
}

static TuriValue native_syntax_type_ann(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    Form *inner = sx_arg(a, n, 0);
    if (!inner)
        return turi_errorf("syntax-type-ann: expected a syntax object, got %s",
                           n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    return turi_syntax_val(form_type_ann(&e->sym_arena, inner->span, inner));
}

static TuriValue native_syntax_quote(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    Form *inner = sx_arg(a, n, 0);
    if (!inner)
        return turi_errorf("syntax-quote: expected a syntax object, got %s",
                           n >= 1 ? sx_tag_name(a[0].tag) : "no argument");
    return turi_syntax_val(form_quote(&e->sym_arena, inner->span, inner));
}

/* syntax-append: concatenate list-shaped syntax objects into one list form.
 * The lowering target for `~@` splices inside a defmacro* quasiquote:
 * `(a ~@xs b)` lowers to
 * (syntax-append (syntax-list <a>) xs (syntax-list <b>)). */
static TuriValue native_syntax_append(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    uint32_t total = 0;
    for (uint32_t i = 0; i < n; i++) {
        Form *p = sx_arg(a, n, i);
        if (!p || (p->tag != F_LIST && p->tag != F_NIL))
            return turi_errorf("syntax-append: part %u is %s, not a list-shaped "
                               "syntax object (a ~@ splice needs a list)",
                               i, (a[i].tag == TURI_SYNTAX && a[i].as_syntax)
                                      ? form_tag_name(a[i].as_syntax->tag)
                                      : sx_tag_name(a[i].tag));
        if (p->tag == F_LIST) total += p->as.list.len;
    }
    Form **items = (total == 0) ? NULL
        : (Form **)arena_alloc(&e->sym_arena, total * sizeof(Form *));
    uint32_t out = 0;
    Span span = SPAN_UNKNOWN;
    for (uint32_t i = 0; i < n; i++) {
        Form *p = a[i].as_syntax;
        if (p->tag != F_LIST) continue;
        if (span.line == 0 && p->span.line > 0) span = p->span;
        for (uint32_t j = 0; j < p->as.list.len; j++) items[out++] = p->as.list.items[j];
    }
    return turi_syntax_val(form_list(&e->sym_arena, span, items, total));
}

static TuriValue native_syntax_eq(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    /* Deep structural equality, same semantics as the CT evaluator's `=`
     * (forms.c form_equal).  Named syntax=? because the `=` operator's
     * overload set is scalar-only -- precedent: sym=?. */
    Form *fa = sx_arg(a, n, 0);
    Form *fb = sx_arg(a, n, 1);
    if (!fa || !fb)
        return turi_errorf("syntax=?: expected two syntax objects");
    return turi_bool(form_equal(fa, fb));
}

static TuriValue native_syntax_gensym(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)ud;
    const char *prefix = "g";
    if (n >= 1 && a[0].tag == TURI_CSTR && a[0].as_cstr) prefix = a[0].as_cstr;
    /* Same freshness contract as the elaborator's gensym_fresh: skip any
     * candidate already interned in this env's symbol table. */
    static uint32_t counter = 0;
    char name_buf[128];
    for (;;) {
        snprintf(name_buf, sizeof(name_buf), "%s_%u", prefix, counter++);
        StrSlice sl = { name_buf, (uint32_t)strlen(name_buf) };
        if (!symtab_contains(&e->st, sl)) {
            const Symbol *sym = symtab_intern(&e->st, sl);
            return turi_syntax_val(form_sym(&e->sym_arena, SPAN_UNKNOWN, sym));
        }
    }
}

static TuriValue native_syntax_error(TuriEnv *e, TuriValue *a, uint32_t n, void *ud) {
    (void)e; (void)ud;
    const char *msg = (n >= 1 && a[0].tag == TURI_CSTR && a[0].as_cstr)
                          ? a[0].as_cstr : "syntax error";
    Form *f = sx_arg(a, n, 1);
    if (f && f->span.line > 0)
        return turi_errorf("syntax-error at %u:%u: %s",
                           f->span.line, f->span.col_start, msg);
    return turi_errorf("syntax-error: %s", msg);
}

static void wk_register_syntax_natives(TuriEnv *env) {
    turi_env_register_native_typed(env, "read-string",     native_read_string,     NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "read-string-at",  native_read_string_at,  NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-tag",      native_syntax_tag,      NULL, TUR_NRT_CSTR);
    turi_env_register_native_typed(env, "syntax-len",      native_syntax_len,      NULL, TUR_NRT_INT);
    turi_env_register_native_typed(env, "syntax-first",    native_syntax_first,    NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-rest",     native_syntax_rest,     NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-nth",      native_syntax_nth,      NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-list?",    native_syntax_tag_p,    (void *)(intptr_t)F_LIST,    TUR_NRT_BOOL);
    turi_env_register_native_typed(env, "syntax-vec?",     native_syntax_tag_p,    (void *)(intptr_t)F_VEC,     TUR_NRT_BOOL);
    turi_env_register_native_typed(env, "syntax-sym?",     native_syntax_tag_p,    (void *)(intptr_t)F_SYM,     TUR_NRT_BOOL);
    turi_env_register_native_typed(env, "syntax-keyword?", native_syntax_tag_p,    (void *)(intptr_t)F_KEYWORD, TUR_NRT_BOOL);
    turi_env_register_native_typed(env, "syntax-int?",     native_syntax_tag_p,    (void *)(intptr_t)F_INT,     TUR_NRT_BOOL);
    turi_env_register_native_typed(env, "syntax-float?",   native_syntax_tag_p,    (void *)(intptr_t)F_FLOAT,   TUR_NRT_BOOL);
    turi_env_register_native_typed(env, "syntax-str?",     native_syntax_tag_p,    (void *)(intptr_t)F_STR,     TUR_NRT_BOOL);
    turi_env_register_native_typed(env, "syntax-nil?",     native_syntax_tag_p,    (void *)(intptr_t)F_NIL,     TUR_NRT_BOOL);
    turi_env_register_native_typed(env, "syntax->int",     native_syntax_to_int,   NULL, TUR_NRT_INT);
    turi_env_register_native_typed(env, "syntax->float",   native_syntax_to_float, NULL, TUR_NRT_FLOAT);
    turi_env_register_native_typed(env, "syntax->str",     native_syntax_to_str,   NULL, TUR_NRT_CSTR);
    turi_env_register_native_typed(env, "syntax-sym-name", native_syntax_sym_name, NULL, TUR_NRT_CSTR);
    turi_env_register_native_typed(env, "syntax->string",  native_syntax_to_string, NULL, TUR_NRT_CSTR);
    turi_env_register_native_typed(env, "int->syntax",     native_int_to_syntax,   NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "float->syntax",   native_float_to_syntax, NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "bool->syntax",    native_bool_to_syntax,  NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "str->syntax",     native_str_to_syntax,   NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "sym->syntax",     native_sym_to_syntax,   NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-list",     native_syntax_seq,      NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-vec",      native_syntax_seq,      (void *)1, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-cons",     native_syntax_cons,     NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax=?",        native_syntax_eq,       NULL, TUR_NRT_BOOL);
    turi_env_register_native_typed(env, "kw->syntax",      native_kw_to_syntax,    NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "nil->syntax",     native_nil_to_syntax,   NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-type-ann", native_syntax_type_ann, NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-quote",    native_syntax_quote,    NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-append",   native_syntax_append,   NULL, TUR_NRT_SYNTAX);
    turi_env_register_native_typed(env, "syntax-gensym",   native_syntax_gensym,   NULL, TUR_NRT_SYNTAX);
    /* syntax-error never returns normally (its value is a propagating
     * error), but it types as Syntax so `(if p good-stx (syntax-error ...))`
     * unifies in a defmacro* body. */
    turi_env_register_native_typed(env, "syntax-error",    native_syntax_error,    NULL, TUR_NRT_SYNTAX);
}

/* libturi-preload-natives-are-untyped: the return type of every built-in
 * native registered without one (native_sigs.inc, generated from the stdlib
 * declarations the natives override).  The elaborator types a call to a name
 * the program does not bind from this process-wide registry; an embedder's env
 * rarely has the stdlib module that declares `int->str` or `str-concat` loaded
 * (a sandboxed env cannot load one), so those calls typed as :int -- a typed
 * wrapper returning :cstr failed with TUR-E0708 -- and every one of them
 * warned TUR-W0040 "unknown name".  Recorded once per registry generation; an
 * entry already present (an embedder's own, or a _typed registration) wins. */
static const struct { const char *name; TurNativeRetType ret; } k_builtin_native_sigs[] = {
#include "native_sigs.inc"
};

static void turi_native_sigs_install_builtins(void) {
    static uint64_t installed_gen;   /* 0: never */
    uint64_t gen = tur_native_sig_generation();
    if (installed_gen == gen) return;
    for (size_t i = 0; i < sizeof k_builtin_native_sigs / sizeof k_builtin_native_sigs[0]; i++)
        if (!tur_native_sig_lookup(k_builtin_native_sigs[i].name, NULL))
            tur_native_sig_register(k_builtin_native_sigs[i].name, k_builtin_native_sigs[i].ret);
    installed_gen = gen;
}

void turi_env_register_interpreter_natives(TuriEnv *env) {
    if (!env) return;
    /* Register native overrides for stdlib inline-C functions. */
    wk_register_stdlib_natives(env);
    /* Contract runtime helpers: override contract.tur's inline-C
     * tur-contract-check / tur-contract-check-inv (which the simple inline-C
     * executor cannot run -- they call tur_panic) so the :pre/:post/:type
     * lowering and the assert!/require!/ensure!/invariant! macros actually
     * panic on a violated contract under --interpret. */
    turi_env_register_native(env, "tur-contract-check",
                             native_contract_check, NULL);
    turi_env_register_native(env, "tur-contract-check-at",
                             native_contract_check_at, NULL);
    turi_env_register_native(env, "tur-contract-check-inv",
                             native_contract_check_inv, NULL);
    turi_env_register_native(env, "contract-enabled?",
                             native_contract_enabled, NULL);
    /* PS3: `doc` and the stdlib doc table (see native_doc_print). */
    turi_env_register_native(env, "doc-lookup", native_doc_lookup, NULL);
    turi_env_register_native(env, "doc-print",  native_doc_print,  NULL);
    /* R1 (turi-interpret-flip-residual-plan): safe.tur box/unbox/array-get/-set
     * over the int64-carrier layout, and the typeclass instance-method overrides
     * (Show/Eq inline-C bodies the tree-walker cannot run). */
    wk_register_safe_natives(env);
    wk_register_typeclass_natives(env);
    /* R1: comonad.tur Identity/Pair cell accessors (loaded on demand by user
     * code; the natives override the inline-C bodies). */
    wk_register_comonad_natives(env);
    /* R1: mutex.tur pthread handle ops (loaded on demand). */
    wk_register_mutex_natives(env);
    /* R1: future.tur refcounted FutureCell + serial.tur Bytes (loaded on demand). */
    wk_register_future_natives(env);
    wk_register_bytes_natives(env);
    /* R1: taskgroup.tur TaskGroupBlock handle ops (loaded on demand). */
    wk_register_taskgroup_natives(env);
    /* R1: chan.tur bounded sync/async channel ops (loaded on demand). */
    wk_register_chan_natives(env);
    /* R3: backtrack.tur cons-stream monad primitives (loaded on demand). */
    wk_register_backtrack_natives(env);
    /* SX1: trail.tur backtrackable-state cells over the real src/runtime/trail.c
     * (auto-loaded, so these always have a module body to override). */
    wk_register_trail_natives(env);
    /* R1: process.tur spawn/wait + fs.tur tmpfile OS-handle ops (loaded on demand). */
    wk_register_proc_fs_natives(env);
    /* R1: serial.tur Serializable int/bool instances (loaded on demand). */
    wk_register_serial_natives(env);
    /* SYM (turi): first-class :Sym ops over the auto-loaded sym.tur. */
    wk_register_sym_natives(env);
    /* SEQ (turi): lazy-Seq bridges over turi_call + generator advance.  The seq
     * modules are loaded on demand by user code; the natives override the
     * inline-C bodies. */
    wk_register_seq_natives(env);
    /* JSON (turi): tagged-AST JSON engine over layout-exact node structs,
     * overriding json.tur's malloc/recurse inline-C bodies (auto-loaded under
     * -Xjson-reader, or via an explicit (load "stdlib/json.tur")). */
    wk_register_json_natives(env);
    /* SCHEMA (turi): runtime schema validator over the JSON nodes, overriding
     * schema.tur's inline-C constructors/decoder/accessors (Layer 2). */
    wk_register_schema_natives(env);
    /* SYNTAX (turi): first-class syntax objects (TURI_SYNTAX) -- Stage 1 of
     * docs/archive/macro-system-direction-plan.md. */
    wk_register_syntax_natives(env);
    turi_native_sigs_install_builtins();
}
