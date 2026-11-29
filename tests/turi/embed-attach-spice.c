/* notebook-cells-cannot-call-inline-c-spices: turi_env_attach_spice and
 * turi_env_attach_spice_for_module -- an embedder (the notebook) runs a
 * spice's compiled code for the calls the tree-walking interpreter cannot
 * make, the way `tur repl` binds the spice it is started in.
 *
 * Builds a fixture spice in a temp dir whose exports cover each binding rule:
 *   add-loop   -- body IS inline C (a loop the interpreter declines)
 *   wrapped    -- a Turmeric wrapper over a PRIVATE inline-C helper; importing
 *                 the module must not replace the compiled export with it
 *   box-new/-get/-free -- a `defopaque` handle API (shimmed as int class)
 *   tagged-id  -- generic only in a phantom index, never instantiated: no
 *                 definition in the image, so it must not have a shim either
 *                 (a shim calling it left the .so undloadable)
 *   pt-sum / pt-make / b3-sum / b3-make -- by-value records as parameter
 *                 and result, small (passed by value) and large (`const T *`):
 *                 packed from the session's record value, rebuilt from the
 *                 compiled result -- each through a private inline-C helper, so
 *                 only the compiled path can answer
 *   answer     -- shadowed by a host native: the bare name keeps the host's,
 *                 the qualified name reaches the export
 *   greet / even-word? -- a :cstr and a :bool return come back as a string
 *                 and a boolean, not as the bare word
 *   dep-twice  -- calls into a :spices dep (afdep/util): the image is built
 *                 from the spice root with the dep linked in, and the dep's
 *                 exports are not the image's
 *   apply-sum / count-if / pf-apply / pf-sample / crv-new + crv-at + crv-free --
 *                 `^fat` callback parameters: a session closure crosses as a
 *                 fat box around the image's `__ffi_cb<k>` trampoline, which
 *                 calls back into the interpreter -- with a float, a bool
 *                 result, a record argument, a record result, and a callback
 *                 the compiled side stores and calls on a later export call
 *                 (plot's renderers)
 *   papply-sum / pcount3 / ppf-apply / ppf-sample / pb3 / fb3 -- PLAIN
 *                 `(fn ...)` parameters.  A scalar signature is a
 *                 `tur_poly_fn_t { env, fn }` in C, which the shim builds
 *                 from the same box (env the box, fn the trampoline); one
 *                 with a record is fat-normalized, the same word as `^fat`.
 *                 pb3 / fb3 pass a wide record, which crosses as a box
 *                 pointer.  Each also calls a private inline-C helper, so
 *                 only the compiled path can answer
 *   sq / rc / sh-area1 / sh-total / sh-free -- plot-typed-api-has-no-ffi-shim:
 *                 an existential package (`AnySh`, as plot's `AnyRenderer`)
 *                 crosses as the compiled box's word, alone and in a
 *                 `(Vec AnySh)`
 *   pf-vsum / fv-sum / cv-len / bv-count -- `(Vec T)` parameters: a vec of
 *                 records is packed into the boxes compiled code keeps a
 *                 record in; a vec of floats, cstrs or bools is the
 *                 session's own vec
 *   fv-push2 / pf-push2 -- compiled code pushes into the vec it was handed
 *                 and returns it: the session sees the push, and the
 *                 `(Vec T)` result comes back as a session vec
 *   fv-hold / hold-sum / hold-free -- compiled code keeps a session vec past
 *                 every value the session holds: the sweep must not free it
 *   draw-twice (afx/draw) -- inline C `extern`-calls a PRIVATE `^export-as`
 *                 defn of afx/core, as plot's per-kind drawing calls
 *                 `plot_ctx_line_style`: a `--shared` image needs that
 *                 definition's external linkage, or dlopen(RTLD_NOW) refuses
 *                 the whole image
 *
 * Needs a `tur` to build the image: TUR_BIN (ctest sets it), else ./build/tur.
 * Linked with ENABLE_EXPORTS (-rdynamic): the image resolves the runtime it
 * shares with the host (tur_string_release, ...) against the executable.
 *
 *   cmake --build build --target tur_embed_attach_spice
 *   TUR_BIN=$PWD/build/tur ./build/tur_embed_attach_spice
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "turi/eval.h"

static int failures = 0;

#define CHECK(cond, msg) do {                                   \
    if (cond) { printf("PASS [%s]\n", msg); }                   \
    else { fprintf(stderr, "FAIL [%s]\n", msg); failures++; }   \
} while (0)

static void write_file(const char *dir, const char *rel, const char *text) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", dir, rel);
    FILE *f = fopen(p, "w");
    if (!f) { fprintf(stderr, "FAIL [cannot write %s]\n", p); failures++; return; }
    fputs(text, f);
    fclose(f);
}

static void make_dir(const char *dir, const char *rel) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", dir, rel);
    mkdir(p, 0755);
}

static bool is_int(TuriValue v, int64_t want) {
    return v.tag == TURI_INT && v.as_int == want;
}

static bool is_float(TuriValue v, double want) {
    if (v.tag != TURI_FLOAT) {
        if (turi_is_error(v)) fprintf(stderr, "  got error: %s\n", turi_error_message(v));
        else fprintf(stderr, "  got tag %d\n", (int)v.tag);
        return false;
    }
    double d = v.as_float - want;
    if (d < 0) d = -d;
    if (d > 1e-9) fprintf(stderr, "  got %.17g, want %.17g\n", v.as_float, want);
    return d <= 1e-9;
}

static TuriValue native_seven(TuriEnv *env, TuriValue *args, uint32_t n, void *ud) {
    (void)env; (void)args; (void)n; (void)ud;
    return turi_int(7);
}

static const char *FIXTURE =
    "(defmodule afx/core\n"
    "  (import afdep/util :refer [twice])\n"
    "  (export add-loop wrapped box-new box-get box-free tagged-id Pt pt-sum answer\n"
    "          greet even-word? dep-twice B3 pt-make b3-sum b3-make\n"
    "          apply-sum count-if Pf pf-apply pf-sample Crv crv-new crv-at crv-free\n"
    "          papply-sum pcount3 ppf-apply ppf-sample pb3 fb3\n"
    "          sq rc sh-area1 sh-total sh-free sh-free-all pf-vsum fv-sum cv-len bv-count\n"
    "          fv-push2 pf-push2 Hold fv-hold hold-sum hold-free\n"
    "          kept-free f32-vsum f32-push2 fn-vsum fn-drop vv-sum pv-sum vv-push\n"
    "          Grp grp-vsum grps-vsum Ser ser-sum ser-make ser-hold fv-make)\n"
    "  (defn apply-sum [^fat f : (fn [float] float) n : int] : float\n"
    "    ```c\n"
    "    double s = 0;\n"
    "    for (int64_t i = 0; i < n; i++) s += TUR_APPLY1_T(double, double, f, (double)i + 0.5);\n"
    "    return s;\n"
    "    ```)\n"
    "  (defn count-if [^fat p : (fn [int] bool) n : int] : int\n"
    "    ```c\n"
    "    int64_t c = 0;\n"
    "    for (int64_t i = 0; i < n; i++) if (TUR_APPLY1_T(int64_t, int64_t, p, i)) c++;\n"
    "    return c;\n"
    "    ```)\n"
    "  (defstruct Pf [x : float y : float])\n"
    "  (defn pf-apply [^fat f : (fn [Pf] float) x : float] : float\n"
    "    (+ (f (Pf x (* x 2.0))) (__triple-f x)))\n"
    "  (defn pf-sample [^fat f : (fn [float] Pf) t : float] : float\n"
    "    (let [p (f t)] (+ (. p x) (+ (. p y) (__triple-f 0.0)))))\n"
    "  (defn __triple-f [x : float] : float\n"
    "    ```c\n"
    "    double r = 0;\n"
    "    for (int i = 0; i < 3; i++) r += x;\n"
    "    return r;\n"
    "    ```)\n"
    "  (defopaque Crv :ptr<void>)\n"
    "  (defn __crv-new-raw [^fat f : (fn [float] float)] : ptr<void>\n"
    "    ```c\n"
    "    int64_t *c = (int64_t *)malloc(sizeof(int64_t));\n"
    "    for (int i = 0; i < 1; i++) c[i] = f;\n"
    "    return (void *)c;\n"
    "    ```)\n"
    "  (defn __crv-at-raw [c : ptr<void> x : float] : float\n"
    "    ```c\n"
    "    int64_t f = 0;\n"
    "    for (int i = 0; i < 1; i++) f = ((int64_t *)c)[i];\n"
    "    return TUR_APPLY1_T(double, double, f, x);\n"
    "    ```)\n"
    "  (defn crv-new [^fat f : (fn [float] float)] : Crv (:: (__crv-new-raw f) Crv))\n"
    "  (defn crv-at [c : Crv x : float] : float (__crv-at-raw (:: c ptr<void>) x))\n"
    "  (defn crv-free [c : Crv] : nil (__box-free-raw (:: c ptr<void>)))\n"
    "  (defn papply-sum [f : (fn [float] float)] : float\n"
    "    (+ (__triple-f 0.0) (+ (f 0.5) (+ (f 1.5) (f 2.5)))))\n"
    "  (defn pcount3 [p : (fn [int] bool)] : int\n"
    "    (+ (__triple-raw 0) (+ (if (p 1) 1 0) (+ (if (p 2) 1 0) (if (p 3) 1 0)))))\n"
    "  (defn ppf-apply [f : (fn [Pf] float) x : float] : float\n"
    "    (+ (__triple-f 0.0) (f (Pf x (* x 2.0)))))\n"
    "  (defn ppf-sample [f : (fn [float] Pf) t : float] : float\n"
    "    (let [p (f t)] (+ (__triple-f (. p x)) (. p y))))\n"
    "  (defn dep-twice [x : int] : int (+ 1 (twice x)))\n"
    "  (defn add-loop [a : int b : int] : int\n"
    "    ```c\n"
    "    int64_t s = a;\n"
    "    for (int64_t i = 0; i < b; i++) s += 1;\n"
    "    return s;\n"
    "    ```)\n"
    "  (defn __triple-raw [x : int] : int\n"
    "    ```c\n"
    "    int64_t r = 0;\n"
    "    for (int i = 0; i < 3; i++) r += x;\n"
    "    return r;\n"
    "    ```)\n"
    "  (defn wrapped [x : int] : int (+ 1 (__triple-raw x)))\n"
    "  (defopaque Box :ptr<void>)\n"
    "  (defn __box-new-raw [v : int] : ptr<void>\n"
    "    ```c\n"
    "    int64_t *b = (int64_t *)malloc(2 * sizeof(int64_t));\n"
    "    for (int i = 0; i < 2; i++) b[i] = v;\n"
    "    return (void *)b;\n"
    "    ```)\n"
    "  (defn __box-get-raw [b : ptr<void>] : int\n"
    "    ```c\n"
    "    int64_t *p = (int64_t *)b;\n"
    "    int64_t s = 0;\n"
    "    for (int i = 0; i < 2; i++) s += p[i];\n"
    "    return s;\n"
    "    ```)\n"
    "  (defn __box-free-raw [b : ptr<void>] : nil\n"
    "    ```c\n"
    "    for (int i = 0; i < 1; i++) free(b);\n"
    "    ```)\n"
    "  (defn box-new [v : int] : Box (:: (__box-new-raw v) Box))\n"
    "  (defn box-get [b : Box] : int (__box-get-raw (:: b ptr<void>)))\n"
    "  (defn box-free [b : Box] : nil (__box-free-raw (:: b ptr<void>)))\n"
    "  (defopaque Tagged [n] :int)\n"
    "  (defn tagged-id [n] [t : (Tagged n)] : (Tagged n) t)\n"
    "  (defstruct Pt [x : int y : int])\n"
    "  (defn pt-sum [p : Pt] : int (+ (__triple-raw (. p x)) (. p y)))\n"
    "  (defn pt-make [x : int y : int] : Pt (Pt (__triple-raw x) y))\n"
    "  (defstruct B3 [a : int b : int c : int])\n"
    "  (defn pb3 [f : (fn [B3] int)] : int (+ (__triple-raw 0) (f (B3 1 20 300))))\n"
    "  (defn fb3 [^fat f : (fn [B3] int)] : int (+ (__triple-raw 0) (f (B3 4 50 600))))\n"
    "  (defn b3-sum [r : B3] : int (+ (__triple-raw (. r a)) (+ (. r b) (. r c))))\n"
    "  (defn b3-make [a : int b : int c : int] : B3 (B3 (__triple-raw a) b c))\n"
    "  (defn ^export-as \"afx_bump\" __bump [x : int] : int\n"
    "    ```c\n"
    "    int64_t r = x;\n"
    "    for (int i = 0; i < 1; i++) r += 1;\n"
    "    return r;\n"
    "    ```)\n"
    "  (defclass Sh [a] (sh-area [self : a] : float))\n"
    "  (defstruct Sq [s : float])\n"
    "  (defstruct Rc [w : float h : float])\n"
    "  (definstance Sh [Sq] (sh-area [self] (* (. self s) (. self s))))\n"
    "  (definstance Sh [Rc] (sh-area [self] (* (. self w) (. self h))))\n"
    "  (defalias AnySh (exists [a] [(Sh a)] a))\n"
    "  (defn sq [s : float] : AnySh (pack (Sq s) (exists [a] [(Sh a)] a)))\n"
    "  (defn rc [w : float h : float] : AnySh (pack (Rc w h) (exists [a] [(Sh a)] a)))\n"
    "  (defn sh-area1 [^borrow x : AnySh] : float (+ (__triple-f 0.0) (open x [a v] (sh-area v))))\n"
    "  (defn __sh-sum [xs : (Vec AnySh) i : int n : int acc : float] : float\n"
    "    (if (>= i n) acc (__sh-sum xs (+ i 1) n (+ acc (sh-area1 (vec-get xs i))))))\n"
    "  (defn sh-total [^borrow xs : (Vec AnySh)] : float (__sh-sum xs 0 (vec-len xs) 0.0))\n"
    "  (defn sh-free-all [xs : (Vec AnySh)] : nil\n"
    "    ```c\n"
    "    typedef struct { int64_t *data; int64_t len; int64_t cap; } V;\n"
    "    V *v = (V *)(intptr_t)xs;\n"
    "    for (int64_t i = 0; i < v->len; i++) {\n"
    "      RcControlBlock *cb = (RcControlBlock *)(intptr_t)v->data[i];\n"
    "      gc_unregister_block(cb);\n"
    "      if (cb->value) cb->drop_fn(cb->value);\n"
    "      free(cb);\n"
    "    }\n"
    "    /* The image runtime's registry of rc blocks lives as long as the\n"
    "     * process; drop it once empty, or LeakSanitizer reports it. */\n"
    "    if (gc_all_blocks_count == 0) {\n"
    "      free(gc_all_blocks);\n"
    "      gc_all_blocks = NULL;\n"
    "      gc_all_blocks_capacity = 0;\n"
    "    }\n"
    "    ```)\n"
    "  (defn sh-free [x : AnySh] : nil\n"
    "    ```c\n"
    "    /* As rc_free_queue_drain releases a pack, minus the queue (whose\n"
    "     * buffer would outlive the test). */\n"
    "    for (int i = 0; i < 1; i++) {\n"
    "      RcControlBlock *cb = (RcControlBlock *)x;\n"
    "      gc_unregister_block(cb);\n"
    "      if (cb->value) cb->drop_fn(cb->value);\n"
    "      free(cb);\n"
    "    }\n"
    "    /* The image runtime's registry of rc blocks lives as long as the\n"
    "     * process; drop it once empty, or LeakSanitizer reports it. */\n"
    "    if (gc_all_blocks_count == 0) {\n"
    "      free(gc_all_blocks);\n"
    "      gc_all_blocks = NULL;\n"
    "      gc_all_blocks_capacity = 0;\n"
    "    }\n"
    "    ```)\n"
    "  (defn __pf-vs [ps : (Vec Pf) i : int n : int acc : float] : float\n"
    "    (if (>= i n) acc\n"
    "      (__pf-vs ps (+ i 1) n (+ acc (let [p (vec-get ps i)] (+ (. p x) (* 2.0 (. p y))))))))\n"
    "  (defn pf-vsum [ps : (Vec Pf)] : float (+ (__triple-f 0.0) (__pf-vs ps 0 (vec-len ps) 0.0)))\n"
    "  (defn __fv-s [xs : (Vec float) i : int n : int acc : float] : float\n"
    "    (if (>= i n) acc (__fv-s xs (+ i 1) n (+ acc (vec-get xs i)))))\n"
    "  (defn fv-sum [xs : (Vec float)] : float (+ (__triple-f 0.0) (__fv-s xs 0 (vec-len xs) 0.0)))\n"
    "  (defn __slen [s : cstr] : int\n"
    "    ```c\n"
    "    int64_t n = 0;\n"
    "    for (; s[n]; n++) {}\n"
    "    return n;\n"
    "    ```)\n"
    "  (defn __cv-l [xs : (Vec cstr) i : int n : int acc : int] : int\n"
    "    (if (>= i n) acc (__cv-l xs (+ i 1) n (+ acc (__slen (vec-get xs i))))))\n"
    "  (defn cv-len [xs : (Vec cstr)] : int (__cv-l xs 0 (vec-len xs) 0))\n"
    "  (defn __bv-c [xs : (Vec bool) i : int n : int acc : int] : int\n"
    "    (if (>= i n) acc (__bv-c xs (+ i 1) n (+ acc (if (vec-get xs i) 1 0)))))\n"
    "  (defn bv-count [xs : (Vec bool)] : int (+ (__triple-raw 0) (__bv-c xs 0 (vec-len xs) 0)))\n"
    "  (defn fv-push2 [xs : (Vec float) x : float] : (Vec float)\n"
    "    (do (vec-push! xs (+ x (__triple-f 0.0))) xs))\n"
    "  (defn pf-push2 [ps : (Vec Pf) x : float] : (Vec Pf)\n"
    "    (do (vec-push! ps (Pf x (+ x (__triple-f 0.0)))) ps))\n"
    "  (defopaque Hold :ptr<void>)\n"
    "  (defn __hold-raw [xs : (Vec float)] : ptr<void>\n"
    "    ```c\n"
    "    int64_t *c = (int64_t *)malloc(sizeof(int64_t));\n"
    "    for (int i = 0; i < 1; i++) c[i] = (int64_t)(intptr_t)xs;\n"
    "    return (void *)c;\n"
    "    ```)\n"
    "  (defn __hold-sum-raw [h : ptr<void>] : float\n"
    "    ```c\n"
    "    typedef struct { int64_t *data; int64_t len; int64_t cap; } V;\n"
    "    V *v = (V *)(intptr_t)((int64_t *)h)[0];\n"
    "    double s = 0;\n"
    "    for (int64_t i = 0; i < v->len; i++) {\n"
    "      union { int64_t i; double d; } u;\n"
    "      u.i = v->data[i];\n"
    "      s += u.d;\n"
    "    }\n"
    "    return s;\n"
    "    ```)\n"
    "  (defn fv-hold [xs : (Vec float)] : Hold (:: (__hold-raw xs) Hold))\n"
    "  (defn hold-sum [h : Hold] : float (__hold-sum-raw (:: h ptr<void>)))\n"
    "  (defn hold-free [h : Hold] : nil (__box-free-raw (:: h ptr<void>)))\n"
    "  (defn __kept [op : int v : (Vec float)] : nil\n"
    "    ```c\n"
    "    /* Vecs compiled code made and handed out, freed at the end of the test\n"
    "     * (the session copies them; the compiled original is not its to free). */\n"
    "    typedef struct { int64_t *data; int64_t len; int64_t cap; } V;\n"
    "    static void *kept[16];\n"
    "    static int nk = 0;\n"
    "    if (op == 0) { if (nk < 16) kept[nk++] = (void *)(intptr_t)v; return; }\n"
    "    for (int i = 0; i < nk; i++) { free(((V *)kept[i])->data); free(kept[i]); }\n"
    "    free(((V *)(intptr_t)v)->data);   /* op 1's own empty vec */\n"
    "    free((void *)(intptr_t)v);\n"
    "    nk = 0;\n"
    "    ```)\n"
    "  (defn kept-free [] : nil (__kept 1 (:: (vec-new) (Vec float))))\n"
    "  (defn __f32s [xs : (Vec float32) i : int n : int acc : float32] : float32\n"
    "    (if (>= i n) acc (__f32s xs (+ i 1) n (+ acc (vec-get xs i)))))\n"
    "  (defn f32-vsum [xs : (Vec float32)] : float32\n"
    "    (+ (__f32s xs 0 (vec-len xs) (:: 0.0 float32)) (:: (__triple-f 0.0) float32)))\n"
    "  (defn f32-push2 [xs : (Vec float32) x : float32] : (Vec float32)\n"
    "    (do (vec-push! xs (+ x (:: (__triple-f 0.0) float32))) xs))\n"
    "  (defn __fns [fs : (Vec (fn [float] float)) x : float i : int n : int acc : float] : float\n"
    "    (if (>= i n) acc (__fns fs x (+ i 1) n (+ acc ((vec-get fs i) x)))))\n"
    "  (defn fn-vsum [fs : (Vec (fn [float] float)) x : float] : float\n"
    "    (+ (__triple-f 0.0) (__fns fs x 0 (vec-len fs) 0.0)))\n"
    "  (defn fn-drop [fs : (Vec (fn [float] float))] : int\n"
    "    (do (vec-drop-last! fs) (+ (__triple-raw 0) (vec-len fs))))\n"
    "  (defn __vvs [vs : (Vec (Vec float)) i : int n : int acc : float] : float\n"
    "    (if (>= i n) acc\n"
    "      (__vvs vs (+ i 1) n (+ acc (let [v (vec-get vs i)] (__fv-s v 0 (vec-len v) 0.0))))))\n"
    "  (defn vv-sum [vs : (Vec (Vec float))] : float (+ (__triple-f 0.0) (__vvs vs 0 (vec-len vs) 0.0)))\n"
    "  (defn __pvs [vs : (Vec (Vec Pf)) i : int n : int acc : float] : float\n"
    "    (if (>= i n) acc\n"
    "      (__pvs vs (+ i 1) n (+ acc (let [v (vec-get vs i)] (__pf-vs v 0 (vec-len v) 0.0))))))\n"
    "  (defn pv-sum [vs : (Vec (Vec Pf))] : float (+ (__triple-f 0.0) (__pvs vs 0 (vec-len vs) 0.0)))\n"
    "  (defn vv-push [vs : (Vec (Vec float))] : (Vec (Vec float))\n"
    "    (let [v (vec-of 0.25 (__triple-f 0.0))]\n"
    "      (do (__kept 0 v) (vec-push! vs v) vs)))\n"
    "  (defstruct Grp [label : cstr pts : (Vec Pf)])\n"
    "  (defn grp-vsum [g : Grp] : float\n"
    "    (let [ps (. g pts)] (+ (__triple-f 0.0) (__pf-vs ps 0 (vec-len ps) 0.0))))\n"
    "  (defn __grps [gs : (Vec Grp) i : int n : int acc : float] : float\n"
    "    (if (>= i n) acc (__grps gs (+ i 1) n (+ acc (grp-vsum (vec-get gs i))))))\n"
    "  (defn grps-vsum [gs : (Vec Grp)] : float (__grps gs 0 (vec-len gs) 0.0))\n"
    "  (defstruct Ser [label : cstr xs : (Vec float)])\n"
    "  (defn ser-sum [s : Ser] : float (fv-sum (. s xs)))\n"
    "  (defn ser-make [x : float] : Ser\n"
    "    (let [v (vec-of x (+ x (__triple-f 0.0)))]\n"
    "      (do (__kept 0 v) (Ser \"made\" v))))\n"
    "  (defn ser-hold [s : Ser] : Hold (fv-hold (. s xs)))\n"
    "  (defn fv-make [x : float] : (Vec float) (vec-of x (+ x (__triple-f 0.0))))\n"
    "  (defn answer [] : int 42)\n"
    "  (defn greet [] : cstr\n"
    "    ```c\n"
    "    static const char *const g[] = { \"hello\", \"world\" };\n"
    "    for (int i = 0; i < 1; i++) {}\n"
    "    return g[0];\n"
    "    ```)\n"
    "  (defn even-word? [n : int] : bool\n"
    "    ```c\n"
    "    int64_t m = n;\n"
    "    for (; m >= 2; m -= 2) {}\n"
    "    return m == 0;\n"
    "    ```))\n";

int main(void) {
    turi_init(false);

    const char *tur = getenv("TUR_BIN");
    static char tur_abs[4096];
    if (!tur || !*tur) {
        if (!realpath("build/tur", tur_abs)) {
            fprintf(stderr, "embed-attach-spice: set TUR_BIN or run from the repo root\n");
            return 2;
        }
        tur = tur_abs;
    }

    char root[] = "/tmp/tur-embed-attach-XXXXXX";
    if (!mkdtemp(root)) { CHECK(0, "mkdtemp for the fixture spice"); return 1; }
    make_dir(root, "afx");
    make_dir(root, "afx/src");
    make_dir(root, "afx/src/afx");
    make_dir(root, "afx/notes");
    make_dir(root, "broken");
    make_dir(root, "broken/src");
    make_dir(root, "broken/src/brk");
    write_file(root, "afx/build.tur",
               "(defpackage afx :name \"afx\"\n"
               "  :spices #map{\"afdep\" #map{:path \"../afdep\"}})\n");
    make_dir(root, "afdep");
    make_dir(root, "afdep/src");
    make_dir(root, "afdep/src/afdep");
    write_file(root, "afdep/build.tur", "(defpackage afdep :name \"afdep\")\n");
    write_file(root, "afdep/src/afdep/util.tur",
               "(defmodule afdep/util (export twice)\n"
               "  (defn twice [x : int] : int\n"
               "    ```c\n"
               "    int64_t r = 0;\n"
               "    for (int i = 0; i < 2; i++) r += x;\n"
               "    return r;\n"
               "    ```))\n");
    write_file(root, "afx/src/afx/core.tur", FIXTURE);
    write_file(root, "afx/src/afx/draw.tur",
               "(defmodule afx/draw (export draw-twice)\n"
               "  (defn draw-twice [x : int] : int\n"
               "    ```c\n"
               "    extern int64_t afx_bump(int64_t);\n"
               "    int64_t r = 0;\n"
               "    for (int i = 0; i < 2; i++) r += afx_bump(x);\n"
               "    return r;\n"
               "    ```))\n");
    write_file(root, "broken/build.tur", "(defpackage brk :name \"brk\")\n");
    write_file(root, "broken/src/brk/core.tur",
               "(defmodule brk/core (export f) (defn f [] : int (undefined-thing)))\n");

    char note[1024];
    snprintf(note, sizeof(note), "%s/afx/notes/walkthrough.tur.md", root);
    const char *imp =
        "(import afx/core :refer [add-loop wrapped box-new box-get box-free Pt pt-sum answer\n"
    "                         pt-make B3 b3-sum b3-make apply-sum count-if\n"
    "                         Pf pf-apply pf-sample crv-new crv-at crv-free\n"
    "                         papply-sum pcount3 ppf-apply ppf-sample pb3 fb3\n"
    "                         sq rc sh-area1 sh-total sh-free sh-free-all pf-vsum fv-sum cv-len\n"
    "                         bv-count fv-push2 pf-push2 fv-hold hold-sum hold-free\n"
    "                         kept-free f32-vsum f32-push2 fn-vsum fn-drop vv-sum pv-sum\n"
    "                         vv-push Grp grp-vsum grps-vsum Ser ser-sum ser-make ser-hold\n"
    "                         fv-make])";

    /* Control: without the image, the first inline-C call is the refusal. */
    TuriEnv *ctl = turi_env_new();
    turi_env_preload_stdlib(ctl, NULL);   /* a module naming (Vec T) elaborates */
    turi_env_set_toplevel_imports(ctl, true);
    turi_env_set_search_path_for(ctl, note);
    TuriValue vc = turi_eval(ctl, imp);
    CHECK(!turi_is_error(vc), "control: the import resolves without an image");
    vc = turi_eval(ctl, "(add-loop 40 2)");
    CHECK(turi_is_error(vc), "control: an inline-C loop is refused by the interpreter");
    turi_env_free(ctl);

    TuriEnv *env = turi_env_new();
    turi_env_preload_stdlib(env, NULL);   /* a module naming (Vec T) elaborates */
    turi_env_set_toplevel_imports(env, true);
    turi_env_set_search_path_for(env, note);
    int n = turi_env_attach_spice_for_module(env, "afx/core", tur);
    /* add-loop wrapped box-new box-get box-free answer greet even-word?
     * dep-twice pt-sum pt-make b3-sum b3-make apply-sum count-if pf-apply
     * pf-sample crv-new crv-at crv-free papply-sum pcount3 ppf-apply
     * ppf-sample pb3 fb3, the fifteen existential and vec exports from sq
     * to hold-free, the fourteen nested-vec exports from kept-free to
     * fv-make, and afx/draw's draw-twice -- not tagged-id (no
     * definition), not the dep's `twice` (not this spice's export). */
    CHECK(n == 56, "attach: binds the fifty-six exports the FFI can marshal");
    CHECK(turi_env_attach_spice_for_module(env, "afx/core", tur) == 0,
          "attach: a module an attached image provides is not loaded twice");
    CHECK(turi_env_attach_spice_for_module(env, "no/such-module", tur) == 0,
          "attach: a module outside any spice is not an error");

    TuriValue v = turi_eval(env, imp);
    CHECK(!turi_is_error(v), "attached: the import still evaluates");
    CHECK(is_int(turi_eval(env, "(add-loop 40 2)"), 42),
          "attached: an inline-C export runs compiled");
    CHECK(is_int(turi_eval(env, "(wrapped 5)"), 16),
          "attached: importing the module keeps a wrapper's compiled export");
    CHECK(is_int(turi_eval(env,
              "(let [b (box-new 7)] (let [s (box-get b)] (box-free b) s))"), 14),
          "attached: an opaque-handle API round-trips through the image");
    CHECK(is_int(turi_eval(env, "(pt-sum (Pt 3 4))"), 13),
          "attached: a small record argument crosses by value");
    CHECK(is_int(turi_eval(env, "(let [p (pt-make 2 5)] (+ (* 100 (. p x)) (. p y)))"), 605),
          "attached: a small record result comes back as a record");
    CHECK(is_int(turi_eval(env, "(b3-sum (B3 3 20 100))"), 129),
          "attached: a large record argument crosses as a pointer");
    CHECK(is_int(turi_eval(env, "(b3-sum (b3-make 1 20 100))"), 129),
          "attached: a large record result feeds the next call");
    CHECK(is_int(turi_eval(env, "(afx/core/answer)"), 42),
          "attached: the qualified name reaches the export");
    CHECK(is_int(turi_eval(env, "(afx/core/dep-twice 20)"), 41),
          "attached: an export calling into a :spices dep runs compiled");
    TuriValue g = turi_eval(env, "(afx/core/greet)");
    CHECK(g.tag == TURI_CSTR && g.as_cstr && strcmp(g.as_cstr, "hello") == 0,
          "attached: a :cstr export returns the string");
    TuriValue ev = turi_eval(env, "(afx/core/even-word? 6)");
    CHECK(ev.tag == TURI_BOOL && ev.as_bool, "attached: a :bool export returns a boolean");
    /* Callbacks.  A float probe with a fractional part (0.5 + i, times
     * 1.5): 0.75 + 2.25 + 3.75. */
    turi_eval(env, "(defn times-1-5 [x : float] : float (* x 1.5))");
    CHECK(is_float(turi_eval(env, "(apply-sum times-1-5 3)"), 6.75),
          "callback: a cell's defn is called back from compiled code");
    CHECK(is_float(turi_eval(env, "(apply-sum times-1-5 3)"), 6.75),
          "callback: a second call reuses the same box");
    CHECK(is_float(turi_eval(env,
              "(let [k 2.5] (apply-sum (fn [x : float] : float (* x k)) 3))"), 11.25),
          "callback: a capturing fn literal crosses too");
    turi_eval(env, "(defn odd-int? [i : int] : bool (= (mod i 2) 1))");
    CHECK(is_int(turi_eval(env, "(count-if odd-int? 7)"), 3),
          "callback: a :bool result reaches the compiled caller");
    turi_eval(env, "(defn pf-sum [p : Pf] : float (+ (. p x) (. p y)))");
    CHECK(is_float(turi_eval(env, "(pf-apply pf-sum 1.25)"), 7.5),
          "callback: a record argument is rebuilt for the cell");
    turi_eval(env, "(defn pf-at [t : float] : Pf (Pf t (* t 3.0)))");
    CHECK(is_float(turi_eval(env, "(pf-sample pf-at 0.75)"), 3.0),
          "callback: a record result is packed for the compiled caller");
    CHECK(is_float(turi_eval(env, "(let [c (crv-new times-1-5)] (let [y (crv-at c 7.1)] (crv-free c) y))"), 7.1 * 1.5),
          "callback: compiled code keeps the handle and calls it on a later call");
    CHECK(turi_is_error(turi_eval(env, "(apply-sum 3 3)")),
          "callback: a non-function in a callback slot is refused");
    /* Plain fn parameters: the same values through the poly carrier. */
    CHECK(is_float(turi_eval(env, "(papply-sum times-1-5)"), 6.75),
          "plain callback: a cell's defn is called through {env, fn}");
    CHECK(is_float(turi_eval(env,
              "(let [k 2.5] (papply-sum (fn [x : float] : float (* x k))))"), 11.25),
          "plain callback: a capturing fn literal crosses too");
    CHECK(is_int(turi_eval(env, "(pcount3 odd-int?)"), 2),
          "plain callback: a :bool result reaches the compiled caller");
    CHECK(is_float(turi_eval(env, "(ppf-apply pf-sum 1.25)"), 3.75),
          "plain callback: a record argument is rebuilt for the cell");
    CHECK(is_float(turi_eval(env, "(ppf-sample pf-at 0.75)"), 4.5),
          "plain callback: a record result is packed for the compiled caller");
    turi_eval(env, "(defn b3-total [r : B3] : int (+ (. r a) (+ (. r b) (. r c))))");
    CHECK(is_int(turi_eval(env, "(pb3 b3-total)"), 321),
          "plain callback: a wide record argument arrives through its box");
    CHECK(is_int(turi_eval(env, "(fb3 b3-total)"), 654),
          "callback: a wide record argument arrives through its box");

    /* plot-typed-api-has-no-ffi-shim. */
    CHECK(is_int(turi_eval(env, "(afx/draw/draw-twice 20)"), 42),
          "export-as: another module's inline C calls a private ^export-as defn");
    CHECK(is_float(turi_eval(env,
              "(let [s (sq 1.5)] (let [a (sh-area1 s)] (sh-free s) a))"), 2.25),
          "existential: a compiled pack crosses out and back as its word");
    CHECK(is_float(turi_eval(env,
              "(let [v (vec-of (sq 1.5) (rc 2.5 0.5))]\n"
              "  (let [t (sh-total v)] (sh-free-all v) t))"), 3.5),
          "existential: a (Vec AnySh) of compiled packs crosses as its words");
    CHECK(is_float(turi_eval(env, "(pf-vsum (vec-of (Pf 0.5 1.25) (Pf 2.25 0.75)))"), 6.75),
          "vec: a vec of records is packed into compiled element boxes");
    CHECK(is_float(turi_eval(env, "(pf-vsum (:: (vec-new) (Vec Pf)))"), 0.0),
          "vec: an empty vec of records crosses");
    CHECK(is_float(turi_eval(env, "(fv-sum (vec-of 0.5 1.25 2.0))"), 3.75),
          "vec: a vec of floats crosses as the session's vec");
    CHECK(is_int(turi_eval(env, "(cv-len (vec-of \"ab\" \"cde\" \"\"))"), 5),
          "vec: a vec of cstrs crosses");
    CHECK(is_int(turi_eval(env, "(bv-count (vec-of true false true true))"), 3),
          "vec: a vec of bools crosses as 0/1 cells");
    CHECK(is_float(turi_eval(env,
              "(let [v (vec-of 0.5 1.25)] (fv-push2 v 2.5) (vec-get v 2))"), 2.5),
          "vec: a float compiled code pushes reads back as a float");
    CHECK(is_int(turi_eval(env,
              "(let [v (vec-of 0.5 1.25)] (fv-push2 v 2.5) (vec-len v))"), 3),
          "vec: the session sees the vec's new length");
    CHECK(is_float(turi_eval(env,
              "(let [r (fv-push2 (vec-of 0.5) 1.25)] (+ (vec-get r 0) (vec-get r 1)))"), 1.75),
          "vec: a (Vec float) result comes back as a session vec");
    CHECK(is_float(turi_eval(env,
              "(let [v (vec-of (Pf 0.5 1.25))] (pf-push2 v 2.5) (. (vec-get v 1) y))"), 2.5),
          "vec: a record compiled code pushes is written back to the session's vec");
    CHECK(is_int(turi_eval(env,
              "(let [v (vec-of (Pf 0.5 1.25))] (pf-push2 v 2.5) (vec-len v))"), 2),
          "vec: the written-back vec has the compiled length");
    CHECK(is_float(turi_eval(env,
              "(let [r (pf-push2 (vec-of (Pf 0.5 1.25)) 2.5)]\n"
              "  (+ (. (vec-get r 0) y) (. (vec-get r 1) x)))"), 3.75),
          "vec: a (Vec Pf) result comes back as session records");

    /* The kinds the first cut left out: float32 cells, function cells,
     * vecs of vecs, and records whose fields are vecs. */
    CHECK(is_float(turi_eval(env,
              "(f32-vsum (vec-of (:: 0.5 float32) (:: 1.25 float32) (:: 2.0 float32)))"),
              3.75),
          "vec: a vec of float32 is narrowed into compiled cells");
    CHECK(is_float(turi_eval(env,
              "(let [v (vec-of (:: 0.5 float32))] (f32-push2 v (:: 1.25 float32)) (vec-get v 1))"),
              1.25),
          "vec: a float32 compiled code pushes is widened back into the session's vec");
    CHECK(is_float(turi_eval(env,
              "(let [r (f32-push2 (vec-of (:: 0.5 float32)) (:: 2.25 float32))]\n"
              "  (+ (vec-get r 0) (vec-get r 1)))"), 2.75),
          "vec: a (Vec float32) result comes back widened");
    turi_eval(env, "(defn plus-0-25 [x : float] : float (+ x 0.25))");
    CHECK(is_float(turi_eval(env, "(fn-vsum (vec-of times-1-5 plus-0-25) 2.5)"), 6.5),
          "vec: a vec of the session's functions is called back from compiled code");
    CHECK(is_float(turi_eval(env,
              "(let [k 0.5] (fn-vsum (vec-of (fn [x : float] : float (* x k))) 2.5))"), 1.25),
          "vec: a capturing fn literal in a vec crosses too");
    CHECK(is_float(turi_eval(env,
              "(let [v (vec-of times-1-5 plus-0-25)] (fn-drop v)\n"
              "  (+ ((vec-get v 0) 2.5) (if (= (vec-len v) 1) 0.0 100.0)))"), 3.75),
          "vec: a vec of functions compiled code shortened reads back as the session's");
    CHECK(is_float(turi_eval(env, "(vv-sum (vec-of (vec-of 0.5 1.25) (vec-of 2.0)))"), 3.75),
          "vec: a vec of float vecs crosses as the session's vecs");
    CHECK(is_float(turi_eval(env,
              "(pv-sum (vec-of (vec-of (Pf 0.5 1.25)) (vec-of (Pf 2.25 0.75) (Pf 0.0 0.5))))"),
              7.75),
          "vec: a vec of record vecs is copied deep");
    CHECK(is_float(turi_eval(env,
              "(let [vs (vec-of (vec-of 0.5))] (vv-push vs) (vec-get (vec-get vs 1) 0))"), 0.25),
          "vec: an inner vec compiled code pushes reads back as floats");
    CHECK(is_float(turi_eval(env,
              "(grp-vsum (Grp \"g\" (vec-of (Pf 0.5 1.25) (Pf 2.25 0.75))))"), 6.75),
          "record: a (Vec Pf) field is copied into compiled element boxes");
    CHECK(is_float(turi_eval(env,
              "(grps-vsum (vec-of (Grp \"a\" (vec-of (Pf 0.5 1.25)))\n"
              "                   (Grp \"b\" (vec-of (Pf 0.0 0.5) (Pf 0.0 0.25)))))"), 4.5),
          "vec: a vec of records with vec fields crosses");
    CHECK(is_float(turi_eval(env, "(ser-sum (Ser \"s\" (vec-of 0.5 1.25)))"), 1.75),
          "record: a (Vec float) field crosses as the session's vec");
    CHECK(is_float(turi_eval(env, "(let [s (ser-make 0.75)] (vec-get (. s xs) 1))"), 0.75),
          "record: a record result's (Vec float) field reads back as floats");
    CHECK(is_float(turi_eval(env,
              "(let [v (fv-make 1.25)] (let [x (vec-get v 1)] (vec-free v) x))"), 1.25),
          "vec: a vec compiled code made is read in place and freed by vec-free");
    turi_eval(env, "(kept-free)");

    turi_eval(env, "(defn wrapped [x : int] : int 0)");
    CHECK(is_int(turi_eval(env, "(wrapped 5)"), 0),
          "attached: a cell's own defn of the same name takes over");
    turi_env_free(env);

    /* A bare name the host already binds keeps the host's binding. */
    TuriEnv *sh = turi_env_new();
    turi_env_preload_stdlib(sh, NULL);   /* a module naming (Vec T) elaborates */
    turi_env_register_native(sh, "answer", native_seven, NULL);
    turi_env_set_search_path_for(sh, note);
    CHECK(turi_env_attach_spice(sh, root, tur) < 0,
          "attach: a directory with no build.tur above it is an error");
    char spice[1100];
    snprintf(spice, sizeof(spice), "%s/afx", root);
    CHECK(turi_env_attach_spice(sh, spice, tur) == 56, "attach by root: same fifty-six bindings");
    CHECK(turi_is_error(turi_eval(sh, "(afx/core/fv-sum (vec-of 0.5 1.25))")),
          "vec: before its module is imported, a vec export says so");
    CHECK(is_int(turi_eval(sh, "(answer)"), 7),
          "attach: a host-bound bare name is not clobbered");
    CHECK(is_int(turi_eval(sh, "(afx/core/answer)"), 42),
          "attach: the shadowed export answers to its qualified name");
    turi_env_free(sh);

    /* plot-typed-api-has-no-ffi-shim: compiled code keeps a session vec that
     * no session value reaches any more -- density stores its samples -- in an
     * env whose eval-boundary sweep frees unreachable collections (`tur repl`
     * turns it on).  The vec is pinned when it crosses, so the forms after it
     * do not free it. */
    TuriEnv *pe = turi_env_new();
    turi_env_preload_stdlib(pe, NULL);   /* a module naming (Vec T) elaborates */
    turi_env_set_toplevel_imports(pe, true);
    turi_env_set_search_path_for(pe, note);
    turi_env_set_scratch_promotion(pe, true);
    CHECK(turi_env_attach_spice_for_module(pe, "afx/core", tur) == 56,
          "pin: the image attaches to a sweeping env");
    CHECK(!turi_is_error(turi_eval(pe,
              "(import afx/core :refer [fv-hold hold-sum hold-free])")),
          "pin: the import evaluates");
    CHECK(!turi_is_error(turi_eval(pe, "(def held (fv-hold (vec-of 0.5 1.25 2.0)))")),
          "pin: compiled code takes the vec");
    for (int i = 0; i < 4; i++)
        turi_eval(pe, "(let [w (vec-of 7 8 9)] (vec-len w))");
    CHECK(is_float(turi_eval(pe, "(hold-sum held)"), 3.75),
          "pin: the vec compiled code kept survives the sweeps after it");
    turi_eval(pe, "(hold-free held)");
    CHECK(!turi_is_error(turi_eval(pe, "(import afx/core :refer [Ser ser-hold])")),
          "pin: the record import evaluates");
    CHECK(!turi_is_error(turi_eval(pe,
              "(def held2 (ser-hold (Ser \"s\" (vec-of 0.5 2.25))))")),
          "pin: compiled code takes a record's vec field");
    for (int i = 0; i < 4; i++)
        turi_eval(pe, "(let [w (vec-of 7 8 9)] (vec-len w))");
    CHECK(is_float(turi_eval(pe, "(hold-sum held2)"), 2.75),
          "pin: a record's vec field compiled code kept survives the sweeps");
    turi_eval(pe, "(hold-free held2)");
    turi_env_free(pe);

    /* A spice that does not build fails once per env, not once per import:
     * once the source is fixed, the same env still answers from its record
     * (no rebuild was attempted) while a fresh env builds and binds it. */
    TuriEnv *bk = turi_env_new();
    snprintf(spice, sizeof(spice), "%s/broken", root);
    CHECK(turi_env_attach_spice(bk, spice, tur) < 0, "broken spice: the attach fails");
    write_file(root, "broken/src/brk/core.tur",
               "(defmodule brk/core (export f) (defn f [] : int 3))\n");
    CHECK(turi_env_attach_spice(bk, spice, tur) < 0,
          "broken spice: a second attach in the same env does not rebuild");
    turi_env_free(bk);
    TuriEnv *fx = turi_env_new();
    CHECK(turi_env_attach_spice(fx, spice, tur) == 1, "fixed spice: a fresh env attaches it");
    turi_env_free(fx);

    char rm[1100];
    snprintf(rm, sizeof(rm), "rm -rf '%s'", root);
    if (system(rm) != 0) fprintf(stderr, "embed-attach-spice: could not remove %s\n", root);

    if (failures == 0) {
        printf("\nAll embed-attach-spice tests passed.\n");
        return 0;
    }
    fprintf(stderr, "\n%d test(s) FAILED.\n", failures);
    return 1;
}
