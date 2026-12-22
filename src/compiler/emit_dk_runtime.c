/* emit_dk_runtime.c -- DK delimited-control runtime prelude emitters
 * (cps-backend-unification U7, step 1: "relocate the runtime").
 *
 * Relocated verbatim out of emit_cps.c so the load-bearing DK runtime is no
 * longer entangled with the direct-style lowering functions that U7 deletes.
 * Both the direct emitter (emit_cps.c) and the native CT-IR backend
 * (emit_cps_ir.c) generate calls into the C emitted here. The emitted text is
 * byte-identical to the pre-relocation emitters -- this is a pure code move.
 *
 * See emit_dk_runtime.h for the model and
 * docs/archive/cps-backend-unification-u7-readiness-plan.md for the cut
 * sequence this is the first step of.
 */

#include "emit_dk_runtime.h"
#include "globals.h"  /* compiler config globals */
#include "types.h"    /* TY_CSTR: __dk_discontinue's message payload */

/* ---- (call/cc f) / (escape f): undelimited escape-continuation runtime ---- */

void emit_cps_callcc_prelude(Buf *out) {
    buf_puts(out,
"/* call-cc-completion: undelimited escape-continuation runtime.\n"
" * (call/cc f)/(escape f) set up a landing here; the continuation handle f\n"
" * receives is &tur_escape_cont. Invoking it (tur_escape_resume) is a one-shot\n"
" * upward escape: it longjmps back to the call/cc site delivering the value.\n"
" * Capture is O(1) and unbounded -- no TUR_CONT_MAX_CAPTURED_FRAMES ceiling. */\n"
"typedef struct tur_escape_cont {\n"
"    tur_jmp_buf buf;\n"
"    int64_t result;  /* value delivered by tur_escape_resume */\n"
"    bool    valid;   /* false once the call/cc prompt has returned */\n"
/* cps-defer-skipped-on-abortive-effect: the DK runtime's pending-perform list
 * as it was when the landing was armed, and the hook that fires the records
 * above it.  tur_escape_resume calls the hook BEFORE it jumps: the records
 * live on the C frames of the dk_perform calls the escape abandons, and once
 * the longjmp has landed the landing's own calls reuse that stack -- a walk
 * from the landing read clobbered records (a SIGSEGV at -O1 and above). */
"    void   *dk_pp;   /* g_dk_pend_perform at the landing */\n"
"    void  (*abandon)(void *to);  /* fires the records above dk_pp, or NULL */\n"
"} tur_escape_cont;\n"
"/* r7rs-lang-plan R6 (D7): the prompts currently on the stack.  `valid` lives\n"
" * in the prompt's own frame, so once that frame has returned the flag is a\n"
" * dead stack word and reads as whatever ran there since -- a stale (k v)\n"
" * then longjmp'd into garbage instead of reporting.  A continuation is live\n"
" * iff its prompt is in this set; a landing truncates the set to itself, since\n"
" * everything pushed above it was escaped over. */\n"
"#if defined(__GNUC__) || defined(__clang__)\n"
"static TUR_THREAD_LOCAL tur_escape_cont **tur_escape_live;\n"
"static TUR_THREAD_LOCAL int tur_escape_live_n, tur_escape_live_cap;\n"
"#else\n"
"/* A front end without thread-locals (c2mir, `tur jit`): the host keeps a\n"
" * real per-thread slot each (src/runtime/tur_tls.c), as emit_rt_tls does. */\n"
"extern void **tur_tls_escape_live_ptr(void);\n"
"extern int *tur_tls_escape_live_n_ptr(void);\n"
"extern int *tur_tls_escape_live_cap_ptr(void);\n"
"#define tur_escape_live (*(tur_escape_cont ***)tur_tls_escape_live_ptr())\n"
"#define tur_escape_live_n (*tur_tls_escape_live_n_ptr())\n"
"#define tur_escape_live_cap (*tur_tls_escape_live_cap_ptr())\n"
"#endif\n"
"/* A fiber's escapes move with it (tur_fiber_block_resume), so they are read\n"
" * afresh on its side of a yield (TUR_TLS_FRESH). */\n"
"#if defined(TUR_TLS_FRESH) && !defined(tur_escape_live)\n"
"TUR_TLS_FRESH(tur_escape_cont **, tur_escape_live, tur_escape_live__at);\n"
"TUR_TLS_FRESH(int, tur_escape_live_n, tur_escape_live_n__at);\n"
"TUR_TLS_FRESH(int, tur_escape_live_cap, tur_escape_live_cap__at);\n"
"#define tur_escape_live (*tur_escape_live__at())\n"
"#define tur_escape_live_n (*tur_escape_live_n__at())\n"
"#define tur_escape_live_cap (*tur_escape_live_cap__at())\n"
"#endif\n");
    buf_puts(out,
"/* #lang r7rs's dynamic environment (stdlib/r7rs/prelude.tur, r7rs-dyn-ref__):\n"
" * the dynamic-wind stack, the exception-handler stack, parameterize's\n"
" * bindings, and the value a re-entered continuation delivers.  Per thread:\n"
" * as process globals, one thread's raise called another thread's handler and\n"
" * a pop on one removed another's\n"
" * (docs/archive/r7rs-dynamic-environment-shared-across-threads.md).  And per\n"
" * fiber, since it belongs to the code that is running: tur_fiber_block_resume\n"
" * swaps it like the escapes.  All zero on a new thread or fiber, which the\n"
" * prelude reads as the empty list. */\n"
"typedef struct { tur_tagged_t w[4]; } tur_r7rs_dynenv;\n"
"#if defined(__GNUC__) || defined(__clang__)\n"
"static TUR_THREAD_LOCAL tur_r7rs_dynenv tur_r7rs_dyn;\n"
"#else\n"
"extern void **tur_tls_r7rs_dyn_ptr(void);\n"
"#define tur_r7rs_dyn (*(tur_r7rs_dynenv *)tur_tls_r7rs_dyn_ptr())\n"
"#endif\n"
"#if defined(TUR_TLS_FRESH) && !defined(tur_r7rs_dyn)\n"
"TUR_TLS_FRESH(tur_r7rs_dynenv, tur_r7rs_dyn, tur_r7rs_dyn__at);\n"
"#define tur_r7rs_dyn (*tur_r7rs_dyn__at())\n"
"#endif\n");
    buf_puts(out,
"static void tur_escape_live_push(tur_escape_cont *cc) {\n"
"    if (tur_escape_live_n == tur_escape_live_cap) {\n"
"        tur_escape_live_cap = tur_escape_live_cap ? tur_escape_live_cap * 2 : 16;\n"
"        tur_escape_live = (tur_escape_cont **)realloc(tur_escape_live, (size_t)tur_escape_live_cap * sizeof *tur_escape_live);\n"
"        if (!tur_escape_live) { fprintf(stderr, \"tur: oom\\n\"); abort(); }\n"
"    }\n"
"    tur_escape_live[tur_escape_live_n++] = cc;\n"
"}\n"
"static void tur_escape_live_pop(tur_escape_cont *cc) {\n"
"    for (int i = tur_escape_live_n; i > 0; i--)\n"
"        if (tur_escape_live[i - 1] == cc) { tur_escape_live_n = i - 1; return; }\n"
"}\n"
"static int64_t tur_escape_resume(int64_t k, int64_t v) {\n"
"    tur_escape_cont *cc = (tur_escape_cont *)(intptr_t)k;\n"
"    int live = 0;\n"
"    for (int i = 0; i < tur_escape_live_n && cc; i++) if (tur_escape_live[i] == cc) { live = 1; break; }\n"
"    if (!live || !cc->valid) {\n"
"        fflush(stdout);\n"
"        fprintf(stderr, \"tur: continuation invoked after its call/cc prompt returned\\n\");\n"
"        abort();\n"
"    }\n"
"    cc->result = v;\n"
"    if (cc->abandon) cc->abandon(cc->dk_pp);   /* while the abandoned frames still exist */\n"
"    TUR_LONGJMP(cc->buf);\n"
"    return 0; /* unreachable */\n"
"}\n"
"/* (cont? k) on a call/cc / escape k: invocable iff tur_escape_resume would\n"
" * accept it.  The live set is the runtime's, so the program half asks here\n"
" * rather than reading its own copy (cont-pred-on-escape-cont-fails-to-link). */\n"
"static bool tur_escape_is_live(int64_t k) {\n"
"    tur_escape_cont *cc = (tur_escape_cont *)(intptr_t)k;\n"
"    for (int i = 0; i < tur_escape_live_n && cc; i++) if (tur_escape_live[i] == cc) return cc->valid;\n"
"    return false;\n"
"}\n"
"/* An `any`-typed call/cc: the resume value is a 16-byte box, and `result`\n"
" * carries one word -- so (k v) hands over a heap copy's address and the\n"
" * landing reads and frees it (emit_callcc).  One malloc per escape. */\n"
"static int64_t __tur_escape_box_any(tur_tagged_t v) {\n"
"    tur_tagged_t *b = (tur_tagged_t *)malloc(sizeof *b);\n"
"    if (!b) { fprintf(stderr, \"tur: oom\\n\"); abort(); }\n"
"    *b = v;\n"
"    return (int64_t)(intptr_t)b;\n"
"}\n"
"\n");
}

/* Bridge: a cloneable continuation whose captured context is a DK chain.
 * Reuses the emitted tur_cloneable_cont struct -- the DK chain rides in `env`,
 * resume dispatches to dk_invoke (multi-shot), clone copies the chain, drop
 * frees it. Emitted after both the cloneable runtime and the DK machine. */
void emit_cps_cloneable_bridge_prelude(Buf *out) {
    buf_puts(out,
"/* cps-transform-plan (CPS9): cloneable continuation <-> DK bridge.\n"
" * The reified delimited context (a DK chain) rides in the cloneable cont's\n"
" * env; resume = dk_invoke (multi-shot, copies internally), clone = chain\n"
" * copy, drop = dk_free. Reuses the existing tur_cloneable_cont machinery. */\n"
"static int64_t __dk_cont_fn(void *env, int64_t value) {\n"
"    return (int64_t)dk_invoke((DK *)env, (tur_dkw)value);\n"
"}\n"
"static void *__dk_env_clone(const void *env) {\n"
"    return (void *)dk_copy_range((const DK *)env, NULL);\n"
"}\n"
"static void __dk_env_drop(void *env) { dk_free((DK *)env); }\n"
"\n");
}

/* resume-of-cont-typed-param-is-a-no-op: __dk_resume_word resumes a handler
 * continuation OUTSIDE the case that bound it -- passed to a helper, stored in
 * a cell -- for a direct-emitted `resume` (emit_effects_resume).  The word is
 * one of two things, depending on the case that made it: the DK chain
 * dk_perform handed a one-shot case, or, for a `^multishot` / fn-payload /
 * __Shift case (case_is_multishot, emit_cps_ir.c), that chain wrapped as a
 * tur_cloneable_cont by the bridge above.  The helper cannot know which case
 * its `k` came from, so it asks: a wrapper's first word is its cont_fn, and a
 * handler case's wrapper always carries __dk_cont_fn there, a value no DK's
 * first word (its DKKind) can hold.  `bridged` says whether the bridge -- and
 * so any wrapper -- is in the program; without it every word is a chain.
 * noinline: inlined into a case that passes a wrapper, gcc's -Warray-bounds
 * flags the chain arm's store into the 32-byte wrapper, which never runs.
 * Emitted after the DK machine and, when present, the bridge. */
void emit_dk_resume_word_prelude(Buf *out, bool bridged) {
    buf_puts(out,
"__attribute__((unused, noinline))\n"
"static tur_dkw __dk_resume_word(tur_dkw k, tur_dkw w) {\n"
/* resume-of-non-continuation-int-crashes: an `int` k may be any number, and
 * a small one was dereferenced as a DK.  No chain or wrapper lives in the
 * first page, so report it as the interpreter does instead of crashing. */
"    if ((uintptr_t)k < 4096) {\n"
"        fflush(stdout);\n"
"        fprintf(stderr, \"tur: resume: not a continuation (%lld)\\n\", (long long)k);\n"
"        abort();\n"
"    }\n");
    if (bridged)
        buf_puts(out,
"    if (*(int64_t (* const *)(void *, int64_t))k == __dk_cont_fn)\n"
"        return (tur_dkw)__dk_cont_fn(((tur_cloneable_cont *)k)->env, (int64_t)w);\n");
    buf_puts(out,
"    ((DK *)k)->consumed = 1;   /* (cont? k), as emit_resume marks it */\n"
"    return dk_invoke((DK *)k, w);\n"
"}\n\n");
    /* cont-query-on-wrapped-handler-k-reads-past-wrapper: (cont? k) asks the
     * same question of the same two shapes.  A bare chain is live until a
     * resume marks it consumed.  A wrapper is resumed through __dk_cont_fn,
     * which dk_invokes a COPY of its chain, so the wrapped chain is never
     * consumed and the wrapper stays resumable: it is live.  Reading
     * `consumed` straight off a wrapper read past its 32 bytes. */
    buf_puts(out,
"__attribute__((unused, noinline))\n"
"static bool __dk_cont_live_word(tur_dkw k) {\n"
"    if ((uintptr_t)k < 4096) return false;   /* nor is any small number */\n");
    if (bridged)
        buf_puts(out,
"    if (*(int64_t (* const *)(void *, int64_t))k == __dk_cont_fn) return true;\n");
    buf_puts(out,
"    return !((DK *)k)->consumed;\n"
"}\n\n");
}

/* Serial marshaling runtime: the fixed tagged context frames + the resume /
 * serialize / deserialize builtins. Emitted after the DK machine prelude,
 * gated on preamble_uses_serial (emit_module.c). */
void emit_cps_serial_runtime_prelude(Buf *out) {
    buf_puts(out,
"/* cps-transform-plan (CPS10 / CPS5.4): serializable continuations.\n"
" * The captured continuation is a DK chain of tagged context frames; it is\n"
" * marshaled by writing each frame's stable tag + env (no code addresses), and\n"
" * rebuilt by mapping the tag back to a frame fn. Buffer layout matches stdlib\n"
" * `bytes` (int64 length prefix, then payload). */\n"
"enum { SK_TAG_ADD = 1, SK_TAG_MUL = 2, SK_TAG_SUBR = 3, SK_TAG_SUBL = 4,\n"
"       SK_TAG_DIVR = 5, SK_TAG_DIVL = 6 };\n"
"static tur_dkw __sk_add (tur_dkw env, tur_dkw v) { return env + v; }\n"
"static tur_dkw __sk_mul (tur_dkw env, tur_dkw v) { return env * v; }\n"
"static tur_dkw __sk_subr(tur_dkw env, tur_dkw v) { return env - v; } /* other - hole */\n"
"static tur_dkw __sk_subl(tur_dkw env, tur_dkw v) { return v - env; } /* hole - other */\n"
"static tur_dkw __sk_divr(tur_dkw env, tur_dkw v) {  /* other / hole */\n"
"    return tur_idiv(env, v);\n"
"}\n"
"static tur_dkw __sk_divl(tur_dkw env, tur_dkw v) {  /* hole / other */\n"
"    return tur_idiv(v, env);\n"
"}\n"
"static DKFrame __sk_frame_for_tag(int tag) {\n"
"    switch (tag) {\n"
"        case SK_TAG_ADD:  return __sk_add;\n"
"        case SK_TAG_MUL:  return __sk_mul;\n"
"        case SK_TAG_SUBR: return __sk_subr;\n"
"        case SK_TAG_SUBL: return __sk_subl;\n"
"        case SK_TAG_DIVR: return __sk_divr;\n"
"        case SK_TAG_DIVL: return __sk_divl;\n"
"        default: return NULL;\n"
"    }\n"
"}\n"
"static int __sk_tag_for_frame(DKFrame f) {\n"
"    if (f == __sk_add)  return SK_TAG_ADD;\n"
"    if (f == __sk_mul)  return SK_TAG_MUL;\n"
"    if (f == __sk_subr) return SK_TAG_SUBR;\n"
"    if (f == __sk_subl) return SK_TAG_SUBL;\n"
"    if (f == __sk_divr) return SK_TAG_DIVR;\n"
"    if (f == __sk_divl) return SK_TAG_DIVL;\n"
"    return 0;  /* not an arithmetic frame -- a call frame (see the registry) */\n"
"}\n"
"/* Call-frame registry: each per-site call frame self-registers (via a C\n"
" * constructor) a stable name <-> DKFrame mapping, so a call frame marshals as\n"
" * its name rather than a code address -- the same name-keyed scheme the\n"
" * interpreter's serial.c uses, here with the emitted C function name. */\n"
"/* env_kind: 0 = int (inline int64), 1 = cstr (length-prefixed bytes),\n"
" * 2 = serializable (marshaled via the env type's Serializable instance). For a\n"
" * serializable env, ser/deser point at __inst_Serializable_{serialize,\n"
" * deserialize}_<T>: ser(env) -> a `bytes` {int64 len; data} buffer; deser(bytes)\n"
" * -> the env value. */\n"
"typedef struct SkReg {\n"
"    const char *name; DKFrame fn; int env_kind;\n"
"    void *(*ser)(int64_t); int64_t (*deser)(void *);\n"
"    struct SkReg *next;\n"
"    DKResumeFrame rfn;   /* a colored frame: rebuilt as a DKK_RESUME_FRAME */\n"
"    int env_free;        /* a cstr env the callee only reads: a rebuilt frame owns it */\n"
"} SkReg;\n"
"static SkReg *__sk_registry = NULL;\n"
"static void __sk_register(SkReg *r) { r->next = __sk_registry; __sk_registry = r; }\n"
"static DKFrame __sk_call_for_name(const char *name) {\n"
"    for (SkReg *r = __sk_registry; r; r = r->next)\n"
"        if (strcmp(r->name, name) == 0) return r->fn;\n"
"    return NULL;\n"
"}\n"
"static SkReg *__sk_reg_by_name(const char *name) {\n"
"    for (SkReg *r = __sk_registry; r; r = r->next)\n"
"        if (strcmp(r->name, name) == 0) return r;\n"
"    return NULL;\n"
"}\n"
"static SkReg *__sk_reg_for_frame(DKFrame f) {\n"
"    for (SkReg *r = __sk_registry; r; r = r->next)\n"
"        if (r->fn == f) return r;\n"
"    return NULL;\n"
"}\n"
"/* A serial chain node's registry entry: a plain frame by its fn, a colored\n"
" * one (a context callee an effect escapes) by its resume fn. */\n"
"static SkReg *__sk_reg_for_node(const DK *q) {\n"
"    if (q->kind != DKK_RESUME_FRAME) return __sk_reg_for_frame(q->fn);\n"
"    for (SkReg *r = __sk_registry; r; r = r->next)\n"
"        if (r->rfn && r->rfn == q->rfn) return r;\n"
"    return NULL;\n"
"}\n"
"static bool __sk_node_is_frame(const DK *q) {\n"
"    return q && (q->kind == DKK_FRAME || q->kind == DKK_RESUME_FRAME);\n"
"}\n"
"#define SK_TAG_CALL 100\n"
"#define SK_ENV_INT  0\n"
"#define SK_ENV_CSTR 1\n"
"#define SK_ENV_SER  2\n");
    buf_puts(out,
"/* Resume a (possibly deserialized) serial continuation on a value. */\n"
"static int64_t tur_serial_cont_resume(int64_t k, int64_t v) {\n"
"    return (int64_t)dk_invoke((DK *)(intptr_t)k, (tur_dkw)v);\n"
"}\n"
/* serial-receiver-effect-under-if-closure-or-leaf (shape 3): resume a serial
 * continuation INTO the resumer's own continuation.  `k` is the context frames
 * over a prompt over `done`; a copy of everything before the `done` gets `next`
 * in its place, so a frame that performs -- a context callee's
 * DKK_RESUME_FRAME, which calls its `__cps` twin on the chain past it --
 * reaches the resumer's handlers, and the frames' value goes on to `next` as a
 * colored call's would.  The copy is reaped at the entry boundary, and handed
 * back once its last node runs uncopied (copy_last), as dk_resume_into's is.
 * Called by a colored function's `(k v)` (the CPS backend's serial resume); a
 * direct-style resume keeps running the chain standalone, with no handlers for
 * a frame to reach. */
"__attribute__((unused))\n"
"static tur_dkw tur_serial_cont_resume_into(int64_t k, tur_dkw v, DK *next) {\n"
"    const DK *sub = (const DK *)(intptr_t)k;\n"
"    if (!sub) { tur_panic(\"resume: not a continuation (0)\"); return 0; }\n"
"    const DK *d = sub;\n"
"    while (d && d->kind != DKK_DONE) d = d->next;\n"
"    DK *c = dk_copy_range(sub, d);\n"
"    if (!c) return dk_run(next, v);\n"
"    DK *last = c;\n"
"    while (last->next) last = last->next;\n"
"    last->next = next; last->borrow_next = true;\n"
"    __dk_reap_keep(c);\n"
"    last->copy_last = true; last->body_env = (tur_dkw)c;\n"
"    return dk_run(c, v);\n"
"}\n"
"/* Marshal to a length-prefixed buffer ([int64 payload_len][int64 n][records]).\n"
" * Each record is self-describing. An arithmetic frame is [tag(1..6)][int64 env].\n"
" * A call frame is [SK_TAG_CALL][name_len][name][env_kind][env]: an int env is an\n"
" * inline int64; a cstr env is [int64 len][bytes] -- so a non-int (cstr) env is\n"
" * marshaled by value, not as a code/heap address. All scalars are memcpy'd. */\n"
"static int64_t tur_serial_cont_serialize(int64_t k) {\n");

    /* SX1 (solver-extension-plan 3.5): refuse to serialize inside a trail
     * scope.  Emitted ONLY when stdlib/trail.tur was autoloaded into this
     * compile -- that is also what puts trail.tur's `__tur_autolink__` marker in
     * the output, which is what pulls src/runtime/trail.c into the link.  Gating
     * on anything looser (the experiment bit, or nothing at all) emits a call to
     * `tur_trail_level` that cc cannot resolve. */
    if (g_trail_autoloaded) {
        buf_puts(out,
"    /* A serialized continuation carries CONTROL.  Trailed writes made under an\n"
"     * open bt-scope are not in it, and the undo information that would put them\n"
"     * back is process-local -- so a blob taken here deserializes into a world\n"
"     * where those writes either never happened or can never be unwound.  Both\n"
"     * are silent wrong answers, so this refuses instead.  See\n"
"     * docs/archive/solver-extension-plan.md 3.5. */\n"
"    /* Declared here because this prelude is emitted well ahead of trail.tur's\n"
"     * own extern-c block.  Same return type, so the two declarations are\n"
"     * compatible and whichever lands first wins. */\n"
"    extern int64_t tur_trail_level_i64(void);\n"
"    extern int64_t tur_trail_depth_i64(void);\n"
"    {\n"
"        int64_t __tur_lvl = tur_trail_level_i64();\n"
"        if (__tur_lvl != 0) {\n"
"            fprintf(stderr,\n"
"                    \"tur: cannot serialize a continuation inside a trail scope \"\n"
"                    \"(bt-scope depth %lld, %lld trailed write(s) outstanding)\\n\"\n"
"                    \"  the trail's undo information is process-local and does \"\n"
"                    \"not travel with the blob\\n\"\n"
"                    \"  serialize outside the enclosing bt-scope, or commit the \"\n"
"                    \"level first with bt-commit-to!\\n\",\n"
"                    (long long)__tur_lvl, (long long)tur_trail_depth_i64());\n"
"            abort();\n"
"        }\n"
"    }\n");
    }
    buf_puts(out,
"    DK *p = (DK *)(intptr_t)k;\n"
"    int64_t n = 0, sz = 8;  /* 8 bytes for the frame count */\n"
"    for (DK *q = p; __sk_node_is_frame(q); q = q->next) {\n"
"        n++;\n"
"        if (q->kind == DKK_FRAME && __sk_tag_for_frame(q->fn)) { sz += 16; continue; }\n"
"        SkReg *r = __sk_reg_for_node(q);\n"
"        const char *nm = r ? r->name : \"\";\n"
"        int64_t L = (int64_t)strlen(nm);\n"
"        sz += 8 + 8 + L + 8;  /* tag + name_len + name + env_kind */\n"
"        if (r && r->env_kind == SK_ENV_CSTR) {\n"
"            const char *s = (const char *)(intptr_t)q->env;\n"
"            sz += 8 + (int64_t)(s ? strlen(s) : 0);  /* str_len + bytes */\n"
"        } else if (r && r->env_kind == SK_ENV_SER && r->ser) {\n"
"            void *b = r->ser((int64_t)q->env);       /* instance bytes {len;data} */\n"
"            int64_t bl = b ? ((int64_t *)b)[0] : 0;\n"
"            sz += 8 + bl; free(b);                    /* len + data */\n"
"        } else { sz += 8; }                            /* inline int64 */\n"
"    }\n"
"    uint8_t *buf = (uint8_t *)malloc((size_t)(8 + sz));\n"
"    if (!buf) abort();\n"
"    memcpy(buf, &sz, 8);\n"
"    uint8_t *c = buf + 8;\n"
"    memcpy(c, &n, 8); c += 8;\n"
"    for (DK *q = p; __sk_node_is_frame(q); q = q->next) {\n"
"        int t = q->kind == DKK_FRAME ? __sk_tag_for_frame(q->fn) : 0;\n"
"        if (t) {\n"
"            int64_t tag = t, env = (int64_t)q->env;\n"
"            memcpy(c, &tag, 8); c += 8; memcpy(c, &env, 8); c += 8;\n"
"            continue;\n"
"        }\n"
"        SkReg *r = __sk_reg_for_node(q);\n"
"        const char *nm = r ? r->name : \"\";\n"
"        int64_t tag = SK_TAG_CALL, L = (int64_t)strlen(nm);\n"
"        int64_t ek = r ? r->env_kind : SK_ENV_INT;\n"
"        memcpy(c, &tag, 8); c += 8;\n"
"        memcpy(c, &L, 8); c += 8;\n"
"        if (L) { memcpy(c, nm, (size_t)L); c += L; }\n"
"        memcpy(c, &ek, 8); c += 8;\n"
"        if (ek == SK_ENV_CSTR) {\n"
"            const char *s = (const char *)(intptr_t)q->env;\n"
"            int64_t sl = (int64_t)(s ? strlen(s) : 0);\n"
"            memcpy(c, &sl, 8); c += 8;\n"
"            if (sl) { memcpy(c, s, (size_t)sl); c += sl; }\n"
"        } else if (ek == SK_ENV_SER && r && r->ser) {\n"
"            void *b = r->ser((int64_t)q->env);\n"
"            int64_t bl = b ? ((int64_t *)b)[0] : 0;\n"
"            memcpy(c, &bl, 8); c += 8;\n"
"            if (bl) { memcpy(c, (int64_t *)b + 1, (size_t)bl); c += bl; }\n"
"            free(b);\n"
"        } else {\n"
"            int64_t env = (int64_t)q->env;\n"
"            memcpy(c, &env, 8); c += 8;\n"
"        }\n"
"    }\n"
"    return (int64_t)(intptr_t)buf;\n"
"}\n");
    /* security-audit-plan M-1: the deserializer used to trust every length,
     * count, tag and env kind in the buffer, and only bytes->serial-cont
     * validated first -- resume-cont! and image/blob-resume! went straight in.
     * The check now lives here, inside the one function every entry point
     * calls, so there is no unvalidated route.  It is also exposed on its own
     * (tur_serial_cont_check) so bytes->serial-cont can turn a bad buffer into
     * an Err instead of a panic.  The codes index tur_serial_cont_errstr; the
     * stdlib maps each to its own "bytes->serial-cont: ..." text. */
    buf_puts(out,
"/* Validate a marshaled buffer without touching the runtime: every record must\n"
" * fit, the frame count must be possible for the bytes present, every tag must\n"
" * be known, every call frame must name a frame THIS program registered, and\n"
" * the record's env kind must be the kind that frame was registered with -- a\n"
" * cstr frame handed an inline int would dereference it.  Returns 0 when the\n"
" * buffer is safe to rebuild, else an SK_ERR_* code. */\n"
"enum { SK_ERR_NULL = 1, SK_ERR_SHORT, SK_ERR_COUNT, SK_ERR_TRUNC_FRAME,\n"
"       SK_ERR_NAME_LONG, SK_ERR_UNKNOWN, SK_ERR_TRUNC_ENV, SK_ERR_ENV_KIND,\n"
"       SK_ERR_TAG, SK_ERR_ENV_MISMATCH };\n"
"static const char *tur_serial_cont_errstr(int code) {\n"
"    switch (code) {\n"
"        case SK_ERR_NULL:         return \"null bytes\";\n"
"        case SK_ERR_SHORT:        return \"short buffer\";\n"
"        case SK_ERR_COUNT:        return \"bad frame count\";\n"
"        case SK_ERR_TRUNC_FRAME:  return \"truncated frame\";\n"
"        case SK_ERR_NAME_LONG:    return \"frame name too long\";\n"
"        case SK_ERR_UNKNOWN:      return \"unknown frame (written by a different program?)\";\n"
"        case SK_ERR_TRUNC_ENV:    return \"truncated env\";\n"
"        case SK_ERR_ENV_KIND:     return \"bad env kind\";\n"
"        case SK_ERR_TAG:          return \"bad frame tag\";\n"
"        case SK_ERR_ENV_MISMATCH: return \"env kind does not match the frame\";\n"
"        default:                  return \"invalid continuation bytes\";\n"
"    }\n"
"}\n"
"static int tur_serial_cont_check(int64_t bytes) {\n"
"    const int64_t *in = (const int64_t *)(intptr_t)bytes;\n"
"    if (!in) return SK_ERR_NULL;\n"
"    int64_t len = in[0];\n"
"    if (len < 8) return SK_ERR_SHORT;\n"
"    const uint8_t *c = (const uint8_t *)(in + 1), *end = c + len;\n"
"    int64_t n; memcpy(&n, c, 8); c += 8;\n"
"    /* No upper bound needed here: every record consumes at least 8 bytes or\n"
"     * fails the walk below, so a buffer that passes holds all n records and\n"
"     * the rebuild's two n-sized arrays are bounded by the input. */\n"
"    if (n < 0) return SK_ERR_COUNT;\n"
"    for (int64_t i = 0; i < n; i++) {\n"
"        int64_t tag;\n"
"        if (end - c < 8) return SK_ERR_TRUNC_FRAME;\n"
"        memcpy(&tag, c, 8); c += 8;\n"
"        if (tag == SK_TAG_CALL) {\n"
"            int64_t L, ek;\n"
"            if (end - c < 8) return SK_ERR_TRUNC_FRAME;\n"
"            memcpy(&L, c, 8); c += 8;\n"
"            if (L < 0 || end - c < L) return SK_ERR_TRUNC_FRAME;\n"
"            char nm[256];\n"
"            if (L >= (int64_t)sizeof nm) return SK_ERR_NAME_LONG;\n"
"            memcpy(nm, c, (size_t)L); nm[L] = 0; c += L;\n"
"            SkReg *reg = __sk_reg_by_name(nm);\n"
"            if (!reg) return SK_ERR_UNKNOWN;\n"
"            if (end - c < 8) return SK_ERR_TRUNC_FRAME;\n"
"            memcpy(&ek, c, 8); c += 8;\n"
"            if (ek != SK_ENV_INT && ek != SK_ENV_CSTR && ek != SK_ENV_SER)\n"
"                return SK_ERR_ENV_KIND;\n"
"            if (ek != reg->env_kind) return SK_ERR_ENV_MISMATCH;\n"
"            if (ek == SK_ENV_SER && !reg->deser) return SK_ERR_ENV_MISMATCH;\n"
"            if (ek == SK_ENV_INT) {\n"
"                if (end - c < 8) return SK_ERR_TRUNC_ENV;\n"
"                c += 8;\n"
"            } else {\n"
"                int64_t sl;\n"
"                if (end - c < 8) return SK_ERR_TRUNC_ENV;\n"
"                memcpy(&sl, c, 8); c += 8;\n"
"                if (sl < 0 || end - c < sl) return SK_ERR_TRUNC_ENV;\n"
"                c += sl;\n"
"            }\n"
"        } else if (tag >= SK_TAG_ADD && tag <= SK_TAG_DIVL) {\n"
"            if (end - c < 8) return SK_ERR_TRUNC_ENV;\n"
"            c += 8;\n"
"        } else {\n"
"            return SK_ERR_TAG;\n"
"        }\n"
"    }\n"
"    return 0;\n"
"}\n");
    buf_puts(out,
"/* serial-cont-deserialized-cstr-env-leaks: the clone/drop pair of a rebuilt\n"
" * frame that owns its cstr env -- a copy of the chain (a resume runs one) gets\n"
" * a string of its own, and dk_free releases each. */\n"
"static tur_dkw __sk_env_strdup(tur_dkw e) {\n"
"    const char *s = (const char *)(intptr_t)e;\n"
"    size_t n = strlen(s) + 1;\n"
"    char *d = (char *)malloc(n);\n"
"    if (!d) abort();\n"
"    memcpy(d, s, n);\n"
"    return (tur_dkw)(intptr_t)d;\n"
"}\n"
"static void __sk_env_strfree(tur_dkw e) { free((void *)(intptr_t)e); }\n"
"/* Rebuild a runnable chain [frames..., prompt, done] from a marshaled buffer.\n"
" * Records are parsed forward, then prepended in reverse so the first-written\n"
" * frame stays at the front of the chain. A cstr env is rematerialized as a\n"
" * fresh heap string, which the rebuilt frame owns when the frame's callee only\n"
" * reads it (SkReg.env_free); one it may keep or hand back stays allocated.\n"
" * The buffer is validated first: a bad one panics (the\n"
" * T2 promise -- a panic, never a wild read), and if a handler catches that\n"
" * panic the caller gets the identity continuation, which is safe to resume. */\n"
"static int64_t tur_serial_cont_deserialize(int64_t bytes) {\n"
"    int err = tur_serial_cont_check(bytes);\n"
"    if (err) {\n"
"        char msg[128];\n"
"        snprintf(msg, sizeof msg, \"cannot rebuild a serialized continuation: %s\",\n"
"                 tur_serial_cont_errstr(err));\n"
"        tur_panic(msg);\n"
"        return (int64_t)(intptr_t)dk_prompt(1, dk_done());\n"
"    }\n"
"    uint8_t *c = (uint8_t *)(intptr_t)bytes + 8;  /* skip the length prefix */\n"
"    int64_t n; memcpy(&n, c, 8); c += 8;\n"
"    DKFrame *fns = (DKFrame *)malloc(sizeof(DKFrame) * (size_t)(n > 0 ? n : 1));\n"
"    DKResumeFrame *rfns = (DKResumeFrame *)calloc((size_t)(n > 0 ? n : 1), sizeof(DKResumeFrame));\n"
"    tur_dkw *envs = (tur_dkw *)malloc(sizeof(tur_dkw) * (size_t)(n > 0 ? n : 1));\n"
"    bool *owns = (bool *)calloc((size_t)(n > 0 ? n : 1), sizeof(bool));\n"
"    if (!fns || !rfns || !envs || !owns) abort();\n"
"    for (int64_t i = 0; i < n; i++) {\n"
"        int64_t tag; memcpy(&tag, c, 8); c += 8;\n"
"        if (tag == SK_TAG_CALL) {\n"
"            int64_t L; memcpy(&L, c, 8); c += 8;\n"
"            char *nm = (char *)malloc((size_t)L + 1);\n"
"            if (!nm) abort();\n"
"            if (L) memcpy(nm, c, (size_t)L);\n"
"            nm[L] = 0; c += L;\n"
"            fns[i] = __sk_call_for_name(nm);\n"
"            SkReg *reg = __sk_reg_by_name(nm); free(nm);\n"
"            rfns[i] = reg->rfn;   /* checked non-NULL */\n"
"            int64_t ek; memcpy(&ek, c, 8); c += 8;\n"
"            if (ek == SK_ENV_CSTR) {\n"
"                int64_t sl; memcpy(&sl, c, 8); c += 8;\n"
"                char *s = (char *)malloc((size_t)sl + 1);\n"
"                if (!s) abort();\n"
"                if (sl) memcpy(s, c, (size_t)sl);\n"
"                s[sl] = 0; c += sl;\n"
"                envs[i] = (tur_dkw)s;\n"
"                owns[i] = reg->env_free && !reg->rfn;\n"
"            } else if (ek == SK_ENV_SER) {\n"
"                int64_t bl; memcpy(&bl, c, 8); c += 8;\n"
"                int64_t *bb = (int64_t *)malloc(sizeof(int64_t) + (size_t)bl);\n"
"                if (!bb) abort();\n"
"                bb[0] = bl;\n"
"                if (bl) memcpy(bb + 1, c, (size_t)bl);\n"
"                c += bl;\n"
"                envs[i] = (tur_dkw)reg->deser(bb);  /* checked non-NULL */\n"
"                free(bb);\n"
"            } else {\n"
"                int64_t env; memcpy(&env, c, 8); c += 8;\n"
"                envs[i] = (tur_dkw)env;\n"
"            }\n"
"        } else {\n"
"            fns[i] = __sk_frame_for_tag((int)tag);\n"
"            int64_t env; memcpy(&env, c, 8); c += 8;\n"
"            envs[i] = (tur_dkw)env;\n"
"        }\n"
"    }\n"
"    DK *chain = dk_prompt(1, dk_done());\n"
"    for (int64_t i = n - 1; i >= 0; i--)\n"
"        chain = rfns[i] ? dk_frame_resume(rfns[i], envs[i], chain)\n"
"              : owns[i] ? dk_frame_owning(fns[i], envs[i], __sk_env_strdup, __sk_env_strfree, chain)\n"
"                        : dk_frame(fns[i], envs[i], chain);\n"
"    free(fns); free(rfns); free(envs); free(owns);\n"
"    return (int64_t)(intptr_t)chain;\n"
"}\n"
"\n");
}

/* ---- runtime prelude: a faithful C port of src/runtime/cps_prompt.c ----- */


/* The landing pad every emitted setjmp/longjmp pair uses.  Emitted
 * UNCONDITIONALLY and early, because its consumers are not all gated the
 * same way: the DK trampoline, the call/cc escape, the shift/reset and
 * handler-node landings, per-fiber panic recovery and cancellation each
 * appear on their own conditions, and several can appear with no
 * delimited control in the program at all.
 */
void emit_tur_jmp_buf_prelude(Buf *out) {
    /* The tail-resume trampoline's landing pad.  Everywhere but Windows this is
     * plain setjmp/longjmp.
     *
     * On win64 it cannot be: `longjmp` there is a genuine SEH unwind
     * (`_setjmpex` + `RtlUnwindEx`), and RtlUnwindEx validates each frame's RSP
     * against the *thread's* stack bounds as recorded in the TEB.  A fiber
     * stack is malloc'd and the TEB knows nothing about it, so every frame on
     * it is out of bounds and the unwind raises STATUS_BAD_STACK (0xc0000028),
     * killing the process before any output.  This is not a cross-stack mistake
     * that bookkeeping could avoid: a setjmp/longjmp pair BOTH on the fiber
     * stack fails identically, which is exactly what a fiber body does -- its
     * direct->cps entry installs its own landing there.
     *
     * GCC's __builtin_setjmp/__builtin_longjmp are a plain SP/FP/PC
     * save-restore with no unwinder and no TEB check, which is all this
     * trampoline ever wanted.  Measured on a fiber stack: 200 re-armed hops,
     * throws 30-40 frames deep, a nested scoped landing that restores the outer
     * one, and a throw after a swapcontext round trip.  The buffer is 5 words
     * by GCC's definition.
     *
     * The `#if` is on __GNUC__ because the builtins are GCC/clang-only, but the
     * OUTER choice is made HERE, at emission, and baked in as a literal -- it
     * must not be a preprocessor test the two halves of an S2 split program can
     * answer differently.  c2mir has no __builtin_setjmp (verified: no such
     * identifier anywhere in c2mir), and it does not define __GNUC__, so a
     * program half compiled by c2mir would take the plain-setjmp branch while
     * the host-compiled runtime half took the builtin one.  setjmp/longjmp must
     * PAIR, so that mismatch is silent: the program exits 0 having printed
     * nothing.
     *
     * The split used to answer this by keeping plain setjmp on both sides.  That
     * was not, as recorded at the time, "the cc path's fiber-stack defect, left
     * in place on the JIT path": win64 SEH broke the JIT path for a SECOND and
     * independent reason.  RtlUnwindEx calls RtlLookupFunctionEntry on every
     * frame between the longjmp and the setjmp, MIR emits no .pdata/.xdata, and a
     * JIT-generated frame in between therefore raises STATUS_BAD_FUNCTION_TABLE
     * (0xC00000FF) -- not STATUS_BAD_STACK (0xC0000028), and with no fiber
     * involved.  The tell was that fiber+effect fixtures PASSED on the JIT path
     * while fiber-free effect fixtures failed.
     *
     * So the split now calls tur_sjlj_set/_jump (src/async/tur_sjlj_x64_win.S),
     * which restore registers and jump without unwinding anything.  The two halves
     * agree on a SYMBOL rather than on a builtin -- an ordinary extern call is
     * something both a real toolchain and c2mir can emit -- so the "must not be a
     * preprocessor test the halves answer differently" rule above is satisfied
     * without deciding anything at emission time.  See
     * docs/archive/jit-windows-support-spike.md, "Resolution: the JIT longjmp",
     * and docs/archive/windows-longjmp-across-fiber-stack-kills-effects.md for the
     * cc path's separate (fiber-stack) defect. */
    if (rt_split_canonical_emission()) {
        /* The two halves must agree, and c2mir has neither __builtin_setjmp nor
         * __GNUC__ -- so the choice cannot be spelled as a test on the compiler.
         * It CAN be spelled as a test on the platform: c2mir predefines _WIN32
         * (mirc_x86_64_win.h), so both halves answer this identically, and the
         * emitted text is byte-for-byte the same on every host -- which is what
         * keeps the split hash stable and the split engaged.  (An emission-time
         * choice here would make the text platform-dependent and silently
         * disengage S2 on whichever host did not generate the artifacts.)
         *
         * tur_sjlj_set/_jump are an ordinary extern call, so neither half needs a
         * builtin: the host-compiled runtime half links async/tur_sjlj_x64_win.S
         * directly, and the c2mir-compiled program half resolves the symbols
         * through jit_engine.c's JIT_SHIMS table. */
        buf_puts(out,
"/* S2 split emission: one mechanism both halves can name.  See\n"
"   src/async/tur_sjlj_x64_win.S -- win64 longjmp is an SEH unwind that dies\n"
"   on a fiber stack, and c2mir has no __builtin_setjmp. */\n"
"#ifdef _WIN32\n"
"typedef void *tur_jmp_buf[30];\n"
"extern int  tur_sjlj_set(void *);\n"
"extern void tur_sjlj_jump(void *);\n"
"#define TUR_SETJMP(b)  tur_sjlj_set(b)\n"
"#define TUR_LONGJMP(b) tur_sjlj_jump(b)\n"
"#else\n"
"typedef jmp_buf tur_jmp_buf;\n"
"#define TUR_SETJMP(b)  setjmp(b)\n"
"#define TUR_LONGJMP(b) longjmp((b), 1)\n"
"#endif\n");
    } else {
        /* One TU and one compiler here, so the halves always agree -- but the
         * JIT's whole-preamble fallback compiles this TU with c2mir, which has
         * no __GNUC__ and would otherwise take plain setjmp: on Windows that
         * is MinGW's SEH longjmp, which cannot unwind MIR's frames (no
         * .pdata).  The middle arm is that case, and uses the split's
         * no-unwind pair, resolved through jit_engine.c's JIT_SHIMS. */
        buf_puts(out,
"#if defined(_WIN32) && defined(__GNUC__)\n"
"typedef void *tur_jmp_buf[5];\n"
"#define TUR_SETJMP(b)  __builtin_setjmp(b)\n"
"#define TUR_LONGJMP(b) __builtin_longjmp((b), 1)\n"
"#elif defined(_WIN32)\n"
"typedef void *tur_jmp_buf[30];\n"
"extern int  tur_sjlj_set(void *);\n"
"extern void tur_sjlj_jump(void *);\n"
"#define TUR_SETJMP(b)  tur_sjlj_set(b)\n"
"#define TUR_LONGJMP(b) tur_sjlj_jump(b)\n"
"#else\n"
"typedef jmp_buf tur_jmp_buf;\n"
"#define TUR_SETJMP(b)  setjmp(b)\n"
"#define TUR_LONGJMP(b) longjmp((b), 1)\n"
"#endif\n");
    }
    /* The delimited-control machine's word: what a DK frame, body or handler
     * receives and returns, and what its env slots hold.  A value is 64 bits --
     * an int64_t, or a float's bits -- so where intptr_t is narrower (wasm32,
     * the browser's JIT engine) the word is int64_t; everywhere else it is
     * intptr_t, the type it has always had.  Emitted with the landing pad
     * because both are needed by consumers gated differently, and spelled as a
     * preprocessor test both halves of an S2 split answer alike (like _WIN32
     * above), so the text is the same on every host. */
    buf_puts(out,
"#if INTPTR_MAX < INT64_MAX\n"
"typedef int64_t tur_dkw;\n"
"#else\n"
"typedef intptr_t tur_dkw;\n"
"#endif\n");
}

void emit_cps_runtime_prelude(Buf *out) {
    buf_puts(out,
"/* CPS substrate (cps-transform-plan): multi-prompt delimited-control machine.\n"
" * Heap-reified continuation chains (DK); a reset is a prompt, a shift slices\n"
" * the chain up to the nearest prompt. Faithful port of src/runtime/cps_prompt.c.\n"
" * Capture is O(depth-of-slice) and unbounded -- no 16-frame ceiling. */\n"
"#define DK_ROOT_TAG 0\n"
/* cps-catch-unwind-cannot-cross-an-effect-capture: a catch-unwind's prompt.
 * No shift targets it (a reset's prompt is tag 1, an await's the root's).
 * A catch prompt a panic must not reach -- one inside a handled body whose
 * handler case panicked, or inside a reset whose shift body did -- is retagged
 * DK_DEAD_CATCH_TAG, so the panic passes it. */
"#define DK_CATCH_TAG (-31337)\n"
"#define DK_DEAD_CATCH_TAG (-31338)\n"
"typedef struct DK DK;\n"
"typedef tur_dkw (*DKFrame)(tur_dkw env, tur_dkw value);\n"
"typedef tur_dkw (*DKBody)(tur_dkw env, DK *subk);\n"
"typedef tur_dkw (*DKHandler)(tur_dkw env, tur_dkw arg, DK *subk);\n"
/* A RESUME frame (multi-suspension continuation lowering, Track A): unlike a
 * plain DKK_FRAME value-transform, it receives its run-time downstream chain
 * `rest` (this node's k->next as spliced by dk_perform -- the reinstalled
 * handler tail) and CONSUMES it (dk_run_impl returns rfn's result rather than
 * continuing the loop).  That is what lets a nested control op inside a lifted
 * continuation thread the correct enclosing handler and deliver exactly once. */
"typedef tur_dkw (*DKResumeFrame)(tur_dkw env, tur_dkw value, DK *rest);\n"
/* E3a (cps-backend-owning-env-teardown): owning-env clone/drop glue.  A frame
 * whose captured env holds an owning value carries this pair so a multi-shot
 * resume gets its own refcounted copy instead of a shared shallow alias; both
 * default NULL, in which case dk_copy_node keeps the shallow env-pointer copy
 * and dk_free never touches the env -- byte-identical to the pre-E3a path. */
"typedef tur_dkw (*DKEnvClone)(tur_dkw env);\n"
"typedef void (*DKEnvDrop)(tur_dkw env);\n"
"typedef enum { DKK_DONE, DKK_FRAME, DKK_PROMPT, DKK_SHIFT, DKK_SHIFT0, DKK_HANDLER, DKK_RESUME_FRAME } DKKind;\n"
"struct DK {\n"
"    DKKind kind; DKFrame fn; tur_dkw env; int tag;\n"
"    DKBody body; tur_dkw body_env;\n"
"    DKHandler handler; tur_dkw handler_env; bool shallow;\n"
/* fn-value-call-cps-frames-held-until-outer-entry, effect half: `tail_inplace`
 * marks a deep handler whose case resumes its continuation exactly once, in
 * tail position, and uses it for nothing else (dk_handler_tail_inplace); a
 * perform it handles may resume the ORIGINAL chain instead of a copy
 * (dk_perform).  `inplace_head` marks the head of such a chain, so the
 * trampoline runs it without freeing it (its nodes have their own owners). */
"    bool tail_inplace; bool inplace_head;\n"
/* `group_end` marks a `handle`'s continuation frame, the last node of its
 * handler group's chain (dk_frame_resume_group_end): when the ORIGINAL runs,
 * the handle has exited, and the group is handed back (__dk_group_release). */
"    bool group_end;\n"
"    DKResumeFrame rfn; DKEnvClone env_clone; DKEnvDrop env_drop; DK *next;\n"
/* Spine unification (cps-multishot-nontail-resume-inner-handle-drops-clause-
 * rest): a handle-continuation frame's `next` is the ACTUAL enclosing chain --
 * one spine serves dk_perform's search, dk_copy_range's boundary, and the
 * H->next delivery alike -- but that chain has its own reap owner, so this
 * node's free must not walk into it.  borrow_next marks exactly that: dk_free
 * frees this node and stops.  Copies never inherit it (dk_copy_node leaves it
 * false): a dk_copy_range copy OWNS every node it copied, including the ones
 * past the borrow point. */
"    bool borrow_next;  /* ->next is borrowed (another chain owns it): dk_free stops here */\n"
/* defer-skipped-on-panic-in-cps-function: a frame that never runs because a
 * panic abandoned its chain still owes the `defer`s pending in the function it
 * continues.  The emitter hands such a frame an unwinder (__dk_with_unwind)
 * that fires them from the frame's env.  __dk_panic_abandon walks the chain
 * a panic abandons -- from the panicking point down to the entry's root --
 * and fires each unwinder once, innermost first; it is called wherever a
 * panic leaves a chain unrun: a frame returning by signal to dk_run_impl, a
 * shift body, a handler case returning by signal to dk_perform, and every
 * panic return the CPS emitter writes in a body that knows its chain.  A
 * frame that RUNS fires them itself at its own panic checks, so dk_run_impl
 * clears the field before calling it.  A copy never inherits it (dk_new
 * zeroes; dk_copy_node leaves it): the originals a perform copies for its
 * handler (dk_perform) never run and are never downstream of a later panic,
 * so a resumed continuation's defers run exactly once, in the copy.  A frame
 * abandoned by an ABORTIVE handler case (one that returns having neither
 * resumed nor kept its continuation) or by an escape is walked the same way,
 * at the moment the case returns or the escape lands (__dk_abort_abandon,
 * __dk_abort_pending, __dk_escape_abandon; cps-defer-skipped-on-abortive-
 * effect, archived). */
"    void (*unwind)(tur_dkw env);\n"
/* Re-opening delivery protocol (cps-case-reopen-marker-kont-truncates-capture):
 * a handler whose case RE-OPENS an outer effect runs with the REAL enclosing
 * chain as its continuation and delivers its own value through it
 * (dk_run(__kont, v) on every exit).  dk_perform's inline branch must then
 * return the case's result verbatim instead of delivering H->next a second
 * time -- the measured failure of the naive real-chain conversion was exactly
 * that double delivery.  The flag is a property of the case FN's protocol, so
 * dk_copy_node carries it (a marker copy's case still delivers for itself). */
"    bool case_delivers;  /* case fn delivers through the chain itself: dk_perform returns its result as-is */\n"
/* effect-nontail-resume-under-outer-handler-splits-the-capture: a case that
 * resumes its `k` only into the chain (dk_resume_into, never dk_invoke) gets
 * a `sub` with no enclosing-handler marker copies -- see dk_case_resumes_into.
 * Copied with the node, as case_delivers is. */
"    bool resume_into;    /* case resumes `k` only into the chain: sub needs no markers */\n");
    buf_puts(out,
"    bool tail_resume;  /* E7: this handler tail-resumes -> dk_perform yields to driver */\n"
"    int hgroup;        /* re-opening: same-handle sibling group id (0 = ungrouped);\n"
"                        * distinguishes this handle's cases from an enclosing\n"
"                        * handle's handlers once a re-install flattens the chain */\n"
"    bool consumed;     /* (cont? k): a handler-case continuation is unconsumed until\n"
"                        * the program `resume`s it; set at the user resume site so\n"
"                        * `cont?` can read `!k->consumed` (matches the fiber path). */\n"
/* fn-value-call-cps-frames-held-until-outer-entry: `ncopy` counts the times
 * dk_copy_node has copied this node (saturating at 255), so a node at 0 has no
 * copy anywhere -- nothing shares its env.  `join_once` marks a heap-join frame
 * (dk_frame_join / dk_frame_resume_join): the original runs at most once, and
 * when it does without ever having been copied, dk_run_impl hands it back
 * (__dk_join_release_node) instead of holding it until the outermost entry
 * returns.  Neither is copied by dk_copy_node.
 *
 * async-repeated-park-holds-frames-until-settle: `env_size` is the size of a
 * frame's env struct when the emitter knows it (dk_env_sized: heap joins and
 * await continuations); `env_owned` marks a copy that holds a private byte
 * copy of that env, freed with the node.  A parked continuation is such a copy
 * (dk_copy_range_owned), and so is every copy made from one, so nothing it
 * leaves behind shares an env with it.  `orphaned` / `orphan_env` are set on
 * the ORIGINALS an await's shift ran only as copies (__dk_await_release): the
 * node is unreachable, and with `orphan_env` -- it parked, and the shift's was
 * the node's only copy -- so is its env.  A park's hand-off frees both
 * (__dk_reap_seg_take).  All of it fits the struct's tail padding. */
"    uint8_t ncopy;     /* times dk_copy_node copied this node (255 = many) */\n"
"    bool join_once;    /* heap-join frame: may be reclaimed when it runs uncopied */\n"
"    bool orphaned;     /* an original an await's shift ran only as copies */\n"
"    bool orphan_env;   /* ...and the shift that parked was its only copy */\n"
"    bool env_owned;    /* this copy owns a private copy of the env */\n"
"    uint16_t env_size; /* sizeof the env struct, 0 when unknown */\n"
/* effect-nontail-resume-under-outer-handler-splits-the-capture: `resume_cut`
 * marks where a handler case's continuation (dk_perform's `sub`) stops being
 * the resumed computation -- the first of the enclosing-handler marker copies
 * (or the `done`) after the re-installed group.  dk_resume_into resumes the
 * part before it and continues into the case's own continuation instead.  Not
 * copied by dk_copy_node: a copy of `sub` (dk_invoke's) runs to its end. */
"    bool resume_cut;   /* dk_perform's sub: the resumed part ends here */\n"
/* effect-nontail-resume-copies-held-until-outer-entry: `resume_once` marks a
 * handler whose case resumes its `k` at most once, NON-tail, on code that can
 * put no frame of the case on the chain before the resume (emit_handle,
 * case_resumes_once; dk_case_resumes_once).  dk_perform hands such a case the
 * ORIGINAL chain instead of a copy, marking its head `resume_inplace` (read and
 * cleared by dk_resume_into), and dk_resume_into SPLICES the rest of the case
 * in after the handler group instead of copying the chain a second time: the
 * spliced frame carries `splice_into`, with the node it was spliced after in
 * its (otherwise unused) body_env, so dk_run_impl takes it back out and frees
 * it when it runs.  resume_once is the case fn's protocol and is copied with
 * the node, as resume_into is; the other two name live chain state and are
 * not. */
"    bool resume_once;    /* case resumes `k` at most once, non-tail, straight-line */\n"
"    bool resume_inplace; /* dk_perform's k: the case was handed the original chain */\n"
"    bool splice_into;    /* a rest-of-case frame spliced into a live chain */\n"
/* ...and the same for a case that performs an OUTER effect before its one
 * resume (`resume_once_dyn`; emit_handle's case_resumes_once_dyn).  Its
 * perform-continuation frame is on the chain, where an enclosing MULTI-SHOT
 * handler, or a shift to an enclosing prompt, could run it -- and the resume
 * -- twice; so dk_perform hands it the original only when nothing outward of
 * the handle can: `ss` says, of every node, that the chain PAST it holds no
 * `multishot` handler (a `^multishot` case, a resumable-payload or shift
 * effect's, or one installed from a runtime table), no prompt but the root's,
 * and no shift.  Computed at dk_new from `next` -- O(1) per node, and O(1)
 * to ask (__dk_ss_after) -- so a node whose next is linked later keeps the
 * value it was created with, and a copy takes its original's, whose chain
 * outward has every blocker the copy's has.  Each is the case fn's
 * protocol or a chain fact, copied with the node. */
"    bool resume_once_dyn; /* resume_once, but through a perform: ask `ss` first */\n"
"    bool multishot;       /* this case may resume its k more than once */\n"
"    bool ss;              /* the chain past this node is single-shot */\n"
"    bool copy_tail;       /* dk_resume_into's copy ends here: body_env is its head */\n"
"    bool k_copied_only;   /* case only copies its k: dk_perform's sub dies with the case */\n"
"    bool k_last;          /* a resume site: the case's last use of this k (emit_resume) */\n"
"    bool copy_last;       /* dk_resume_into's copy ends at this node: body_env is its head */\n"
/* cps-catch-unwind-cannot-cross-an-effect-capture: a catch prompt whose
 * Result is bound by a let it provably does not escape -- the box it makes
 * (and an Err's payload) goes on the reap list for the boundary free. */
"    bool catch_reap;      /* catch prompt: reap the Ok / Err box it makes */\n"
/* cps-cell-promoted-mut-shared-across-multishot-resumes: the env words that
 * are by-reference cells made by __dk_cell_new (bit i = word i), set by
 * dk_env_cells.  A
 * resume copy re-cells them (__dk_cells_fresh), so each run of a `^multishot`
 * k has its own.  Copied by dk_copy_node. */
"    uint32_t cell_mask;   /* env words that are by-reference cells */\n");
    buf_puts(out,
"};\n"
"/* Is the chain from `n` on (n included) single-shot?  See the `ss` field. */\n"
"static bool __dk_ss_after(const DK *n) {\n"
"    return n->ss && !((n->kind == DKK_PROMPT && n->tag != DK_ROOT_TAG\n"
"                       && n->tag != DK_CATCH_TAG && n->tag != DK_DEAD_CATCH_TAG)\n"
"                      || n->kind == DKK_SHIFT || n->kind == DKK_SHIFT0\n"
"                      || (n->kind == DKK_HANDLER && n->multishot));\n"
"}\n"
"static DK *dk_new(DKKind kind, DK *next) {\n"
"    DK *k = (DK *)calloc(1, sizeof(DK)); k->kind = kind; k->next = next;\n"
"    k->ss = next ? __dk_ss_after(next) : true; return k;\n"
"}\n"
"static DK *dk_done(void) { return dk_new(DKK_DONE, NULL); }\n"
"static DK *dk_frame(DKFrame fn, tur_dkw env, DK *next) {\n"
"    DK *k = dk_new(DKK_FRAME, next); k->fn = fn; k->env = env; return k;\n"
"}\n"
"/* E3a: a plain frame whose env is owning -- carries the clone/drop pair fired\n"
" * by dk_copy_node / dk_free.  NULL for both is exactly dk_frame. */\n"
"__attribute__((unused))\n"
"static DK *dk_frame_owning(DKFrame fn, tur_dkw env,\n"
"                           DKEnvClone env_clone, DKEnvDrop env_drop, DK *next) {\n"
"    DK *k = dk_new(DKK_FRAME, next); k->fn = fn; k->env = env;\n"
"    k->env_clone = env_clone; k->env_drop = env_drop; return k;\n"
"}\n"
"static DK *dk_frame_resume(DKResumeFrame fn, tur_dkw env, DK *next) {\n"
"    DK *k = dk_new(DKK_RESUME_FRAME, next); k->rfn = fn; k->env = env; return k;\n"
"}\n"
"/* A heap-join frame (emit_heap_join): the continuation of one non-tail\n"
" * cps->cps call, spliced onto the caller's chain and registered for a\n"
" * single-node reap.  See __dk_join_release_node. */\n"
"__attribute__((unused))\n"
"static DK *dk_frame_join(DKFrame fn, tur_dkw env, DK *next) {\n"
"    DK *k = dk_frame(fn, env, next); k->join_once = true; return k;\n"
"}\n"
"__attribute__((unused))\n"
"static DK *dk_frame_resume_join(DKResumeFrame fn, tur_dkw env, DK *next) {\n"
"    DK *k = dk_frame_resume(fn, env, next); k->join_once = true; return k;\n"
"}\n");
    buf_puts(out,
"__attribute__((unused)) static DK *__dk_with_unwind(DK *k, void (*u)(tur_dkw)) { k->unwind = u; return k; }\n"
/* The chain a panic abandons: fire each never-run frame's unwinder once,
 * innermost first (chain order), down to the entry's root.  Walking an
 * already-walked chain again (a nested driver, then its caller) finds the
 * fields cleared.  An unwinder runs with the signal cleared and raises it
 * again (the emitter writes that into it). */
/* Does catch prompt `k` take the panic in flight?  A catch-unwind (env -1)
 * takes any; a catch-panic-of only a payload of its type. */
"static bool __dk_catch_takes(const DK *k) {\n"
"    return k->kind == DKK_PROMPT && k->tag == DK_CATCH_TAG\n"
"        && ((int)k->env < 0 || (global_panic_payload && global_panic_payload->type_tag == (int)k->env));\n"
"}\n"
/* The walk stops at a catch prompt that takes the panic: the frames past it
 * are not abandoned -- the catch delivers Err to them (__dk_panic_catch). */
"__attribute__((unused)) static void __dk_panic_abandon(DK *k) {\n"
"    for (; k; k = k->next) {\n"
"        if (__dk_catch_takes(k)) break;\n"
"        if (k->unwind) { void (*u)(tur_dkw) = k->unwind; k->unwind = NULL; u(k->env); }\n"
"        if (k->kind == DKK_DONE) break;\n"
"    }\n"
"}\n"
    );
    buf_puts(out,
/* The catch prompts on [k, end) can no longer be reached by the panic in
 * flight: a handler case or a shift body runs outside the delimited part it
 * cut off, so its panic passes them.  Those nodes are dead (the case / body
 * abandoned them; copies are other nodes). */
"__attribute__((unused)) static void __dk_catch_kill(DK *k, const DK *end) {\n"
"    for (; k && k != end; k = k->next) {\n"
"        if (k->kind == DKK_PROMPT && k->tag == DK_CATCH_TAG) k->tag = DK_DEAD_CATCH_TAG;\n"
"        if (k->kind == DKK_DONE) break;\n"
"    }\n"
"}\n"

/* cps-defer-skipped-on-abortive-effect: the chain an ABORTIVE handler case
 * abandons -- the perform's frames up to its handler `H`, exclusive.  When the
 * case returns without having copied its continuation (dk_perform checks
 * `sub->ncopy`: every resume, store and shift-bridge wrap of `k` goes through
 * dk_copy_range, so an uncopied `sub` was neither resumed nor kept), those
 * originals are dead: H->next runs next, and nothing can reach them again.
 * Fire their unwinders then, innermost first, exactly as a panic would.  The
 * walk stops at H by address only -- a re-opening case can have run the
 * handle's continuation and handed the group back (__dk_group_release), so H
 * is never dereferenced.  No signal is pending here, so the unwinder's
 * save/restore of tur_panicking (cps_pend_fire) leaves it clear -- unless a
 * deferred body panics, which the caller then sees as an ordinary panic. */
"__attribute__((unused)) static void __dk_abort_abandon(DK *k, const DK *H) {\n"
"    for (; k && k != H; k = k->next) {\n"
"        if (k->unwind) { void (*u)(tur_dkw) = k->unwind; k->unwind = NULL; u(k->env); }\n"
"        if (k->kind == DKK_DONE) break;\n"
"    }\n"
"}\n"
"/* A handle-continuation resume-frame whose `next` is the ACTUAL enclosing\n"
" * chain, borrowed.  The one spine then serves every consumer: dk_perform's\n"
" * handler search walks straight into the real enclosing handlers, its capture\n"
" * boundary (dk_copy_range(k, H)) stops at the real H, and its delivery\n"
" * (dk_run_impl(H->next, r)) runs the real rest of the program -- exactly once,\n"
" * however many times the handler case resumed its sub-continuation.  The frame\n"
" * fn is a DKResumeFrame, so a COPY of this node threads the COPY's own next\n"
" * (its reified, marker-terminated tail) rather than a baked env pointer to the\n"
" * original chain -- which is what confined a resumed continuation to its\n"
" * delimiter.  borrow_next keeps dk_free out of the enclosing chain (it has its\n"
" * own reap owner). */\n"
"__attribute__((unused))\n"
"static DK *dk_frame_resume_borrow(DKResumeFrame fn, tur_dkw env, DK *next) {\n"
"    DK *k = dk_frame_resume(fn, env, next); k->borrow_next = true; return k;\n"
"}\n"
"/* A `handle`'s continuation frame (emit_handle): see __dk_group_release. */\n"
"__attribute__((unused))\n"
"static DK *dk_frame_resume_group_end(DKResumeFrame fn, tur_dkw env, DK *next) {\n"
"    DK *k = dk_frame_resume_borrow(fn, env, next); k->group_end = true; return k;\n"
"}\n"
"static DK *dk_prompt(int tag, DK *next) {\n"
"    DK *k = dk_new(DKK_PROMPT, next); k->tag = tag; return k;\n"
"}\n"
/* A catch-unwind's prompt; env is catch-panic-of's payload type, -1 for any. */
"__attribute__((unused)) static DK *dk_prompt_catch(int ptype, int reap, DK *next) {\n"
"    DK *k = dk_new(DKK_PROMPT, next); k->tag = DK_CATCH_TAG; k->env = ptype; k->catch_reap = reap != 0; return k;\n"
"}\n"
"static DK *dk_shift_impl(DKKind kind, int tag, DKBody body, tur_dkw env, DK *next) {\n"
"    DK *k = dk_new(kind, next); k->tag = tag; k->body = body; k->body_env = env; return k;\n"
"}\n"
"static DK *dk_shift(int tag, DKBody body, tur_dkw env, DK *next) {\n"
"    return dk_shift_impl(DKK_SHIFT, tag, body, env, next);\n"
"}\n"
"static DK *dk_shift0(int tag, DKBody body, tur_dkw env, DK *next) {\n"
"    return dk_shift_impl(DKK_SHIFT0, tag, body, env, next);\n"
"}\n"
"static DK *dk_handler_impl(int tag, DKHandler fn, tur_dkw env, bool shallow, DK *next) {\n"
"    DK *k = dk_new(DKK_HANDLER, next); k->tag = tag; k->handler = fn; k->handler_env = env; k->shallow = shallow; return k;\n"
"}\n"
"static DK *dk_handler(int tag, DKHandler fn, tur_dkw env, DK *next) {\n"
"    return dk_handler_impl(tag, fn, env, false, next);\n"
"}\n"
"static DK *dk_handler_shallow(int tag, DKHandler fn, tur_dkw env, DK *next) {\n"
"    return dk_handler_impl(tag, fn, env, true, next);\n"
"}\n"
"/* Mark a handler whose case delivers its own value through the real chain\n"
" * (a RE-OPENING case -- see the case_delivers field).  Composes with any of\n"
" * the dk_handler ctors: dk_case_delivers(dk_handler(...)). */\n"
"__attribute__((unused))\n"
"static DK *dk_case_delivers(DK *k) { k->case_delivers = true; return k; }\n");
    buf_puts(out,
/* A delivering case whose every use of `k` is a resume into the chain
 * (emit_handle, term_k_only_resumed): nothing resumes its `sub` with
 * dk_invoke, so dk_perform ends it at `done` instead of copying the enclosing
 * handlers -- a walk over the rest of the chain, which a loop of non-tail
 * resumes grows by a frame a turn. */
"__attribute__((unused))\n"
"static DK *dk_case_resumes_into(DK *k) { k->case_delivers = true; k->resume_into = true; return k; }\n");
    buf_puts(out,
/* A resuming-into case that resumes `k` at most once, non-tail, and can put
 * no frame of its own on the chain before it does (emit_handle,
 * case_resumes_once): dk_perform hands it the original chain. */
"__attribute__((unused))\n"
"static DK *dk_case_resumes_once(DK *k) { dk_case_resumes_into(k); k->resume_once = true; return k; }\n"
"__attribute__((unused))\n"
"static DK *dk_case_resumes_once_dyn(DK *k) { dk_case_resumes_into(k); k->resume_once_dyn = true; return k; }\n"
/* A case that may resume its `k` more than once: a `^multishot` case, or one
 * whose k is a cloneable continuation (emit_handle).  Read through `ss`. */
"__attribute__((unused))\n"
"static DK *dk_case_multishot(DK *k) { k->multishot = true; return k; }\n"
/* Every use of the case's `k` copies the continuation (emit_handle,
 * case_k_copied_only), so dk_perform's `sub` is dead once the case returns. */
"__attribute__((unused))\n"
"static DK *dk_case_k_copied_only(DK *k) { k->k_copied_only = true; return k; }\n");
    buf_puts(out,
"/* E7: a deep handler whose case tail-resumes -- dk_perform yields to the entry\n"
" * driver instead of resuming inline, keeping deep effectful recursion flat. */\n"
"static DK *dk_handler_tail(int tag, DKHandler fn, tur_dkw env, DK *next) {\n"
"    DK *k = dk_handler_impl(tag, fn, env, false, next); k->tail_resume = true; return k;\n"
"}\n"
"/* A dk_handler_tail whose case uses its continuation only for that one tail\n"
" * resume (emit_handle, case_resumes_k_only_in_tail): see dk_perform. */\n"
"__attribute__((unused))\n"
"static DK *dk_handler_tail_inplace(int tag, DKHandler fn, tur_dkw env, DK *next) {\n"
"    DK *k = dk_handler_tail(tag, fn, env, next); k->tail_inplace = true; return k;\n"
"}\n"
"/* Re-opening: stamp the maximal run of consecutive DKK_HANDLER nodes starting at\n"
" * `head` (exactly ONE handle's sibling cases -- the run ends at this handle's\n"
" * continuation frame) with a fresh, shared group id.  dk_case_enclosing_real and\n"
" * dk_perform's re-install then skip only same-group handlers, so an enclosing\n"
" * handle's handlers that become ADJACENT after a chain-flattening re-install are\n"
" * no longer mistaken for this handle's siblings (they carry a different id).\n"
" * The counter is process-wide and bumped from every thread, so it is atomic:\n"
" * a plain ++ lost updates, and a counter that goes BACKWARDS can hand one\n"
" * thread the same id twice -- two handles' cases read as siblings (TSan on\n"
" * threads-effects-tail-resume, security-audit-plan WP5).  Not per-thread: a\n"
" * fiber's chain can pick up ids on more than one worker.  Relaxed, because\n"
" * only uniqueness matters. */\n"
"static volatile uint64_t g_dk_hgroup_ctr = 0;\n"
"static DK *dk_hgroup(DK *head) {\n"
"    int g = (int)TUR_ATOMIC_ADD_FETCH_U64(&g_dk_hgroup_ctr, 1, __ATOMIC_RELAXED);\n"
"    for (DK *p = head; p && p->kind == DKK_HANDLER; p = p->next) p->hgroup = g;\n"
"    return head;\n"
"}\n");
    buf_puts(out,
"/* B3: install a DK handler group from a runtime first-class handler table -- the\n"
" * DK-side analogue of running a with-handler body under a dynamic handler value.\n"
" * Each entry contributes a dk_handler(dk_tag, dk_fn, env, ...) node, chained\n"
" * h1-outer (entry 0 outermost, matching tur_handler_table_concat order and the\n"
" * static handle chain) over `base` (the with-handler continuation frame), then\n"
" * stamped as one hgroup.  The DK case fns + tags were emitted at the handler\n"
" * literal's creation site (colored context). */\n"
"__attribute__((unused))\n"
"static DK *dk_hgroup_from_table(const tur_handler_table_t *t, DK *base) {\n"
"    DK *head = base;\n"
"    if (t) for (int i = t->n_entries - 1; i >= 0; i--) {\n"
"        tur_handler_entry_t *e = &t->entries[i];\n"
"        if (!e->dk_fn) continue;  /* case not DK-emittable -> leave unhandled, don't crash */\n"
"        /* The emitted DK case fns always end in a tail `return dk_tail_resume`,\n"
"         * so install as a tail handler (dk_perform yields the resumed chain to\n"
"         * the entry driver), matching the static handle path. */\n"
"        head = dk_handler_tail(e->dk_tag, (DKHandler)e->dk_fn, (tur_dkw)e->env, head);\n"
"        head->multishot = true;   /* a table case's shape is not known here: see `ss` */\n"
"    }\n"
"    return dk_hgroup(head);\n"
"}\n");
    /* async-repeated-park-holds-frames-until-settle: the byte copy an
     * owning copy holds.  A frame env is a struct of captured words written
     * once at construction and only read after, so a copy of it reads the
     * same as the original -- an owning capture keeps the env's single +1
     * either way (the read-out increfs per run). */
    buf_puts(out,
"static tur_dkw __dk_env_dup(tur_dkw env, size_t size) {\n"
"    void *c = malloc(size);\n"
"    memcpy(c, (const void *)env, size);\n"
"    return (tur_dkw)c;\n"
"}\n"
"/* Record the size of a frame's env struct, so a parked copy can own a copy\n"
" * of it.  Not for an E3a owning frame, whose clone glue already copies it. */\n"
"__attribute__((unused)) static DK *dk_env_sized(DK *k, size_t size) {\n"
"    if (k->env && !k->env_clone && size <= 0xFFFF) k->env_size = (uint16_t)size;\n"
"    return k;\n"
"}\n"
/* cps-cell-promoted-mut-shared-across-multishot-resumes: dk_env_sized, and
 * which of the env's words are by-reference cells. */
"__attribute__((unused)) static DK *dk_env_cells(DK *k, size_t size, uint32_t mask) {\n"
"    if (k->env && !k->env_clone && size <= 0xFFFF && size <= 32 * sizeof(void *)) {\n"
"        k->env_size = (uint16_t)size; k->cell_mask = mask;\n"
"    }\n"
"    return k;\n"
"}\n");
    buf_puts(out,
"static DK *dk_copy_node(const DK *n);\n");
    buf_puts(out,
"static DK *dk_copy_node(const DK *n) {\n"
"    if (n->ncopy != 255) ((DK *)n)->ncopy++;\n"
"    DK *c = dk_new(n->kind, NULL); c->fn = n->fn; c->tag = n->tag;\n"
/* E3a: an owning frame gets an OWNED copy of its env (rc incref / aggregate
 * deep-copy) instead of a shared shallow alias; NULL env_clone keeps the shallow
 * copy.  The clone/drop glue rides along so the copy frees its env symmetrically. */
"    c->env = n->env_clone ? n->env_clone(n->env) : n->env;\n"
"    c->env_clone = n->env_clone; c->env_drop = n->env_drop;\n"
"    c->env_size = n->env_size;\n"
"    if (n->env_owned) { c->env = __dk_env_dup(n->env, n->env_size); c->env_owned = true; }\n"
"    c->body = n->body; c->body_env = n->body_env;\n"
"    c->handler = n->handler; c->handler_env = n->handler_env; c->shallow = n->shallow;\n");
    buf_puts(out,
"    c->tail_resume = n->tail_resume;\n"
"    c->tail_inplace = n->tail_inplace;\n"
"    c->hgroup = n->hgroup;\n");
    buf_puts(out,
/* borrow_next is deliberately NOT copied: dk_copy_range crosses a borrow link
 * like any other ->next, and the copy OWNS everything it copied -- its dk_free
 * must walk the whole copied chain, not stop where the ORIGINAL's ownership
 * boundary happened to sit.  case_delivers IS copied: it describes the case
 * fn's delivery protocol, which a re-installed marker copy shares. */
"    c->case_delivers = n->case_delivers;\n"
"    c->catch_reap = n->catch_reap;   /* a copied catch prompt reaps the box it makes too */\n"
"    c->resume_into = n->resume_into;\n"
"    c->resume_once = n->resume_once;\n"
"    c->resume_once_dyn = n->resume_once_dyn; c->multishot = n->multishot; c->ss = n->ss;\n"
"    c->k_copied_only = n->k_copied_only;\n"
"    c->cell_mask = n->cell_mask;\n"
"    c->rfn = n->rfn; return c;\n"
"}\n"
"static DK *dk_copy_enclosing_handlers(const DK *from) {\n"
"    DK *head = NULL, *tail = NULL;\n"
"    for (const DK *p = from; p && p->kind != DKK_DONE; p = p->next) {\n"
"        if (p->kind != DKK_HANDLER) continue;\n"
"        DK *c = dk_copy_node(p);\n"
"        if (!head) head = tail = c; else { tail->next = c; tail = c; }\n"
"    }\n"
"    DK *done = dk_done();\n"
"    if (!head) return done;\n"
"    tail->next = done; return head;\n"
"}\n"
"/* Effect re-opening: the REAL enclosing chain in effect at the dynamic point a\n"
" * handler case body runs -- i.e. everything past this handle's sibling group,\n"
" * BORROWED.  A re-opening case takes this as its `__kont`: a `perform` in the\n"
" * case dispatches into the real enclosing handlers, its capture crosses into\n"
" * the real intermediate frames (so a multishot outer resume re-runs them per\n"
" * resume), and the case delivers its own value through the same chain\n"
" * (dk_run(__kont, v) on every exit -- the case_delivers protocol; dk_perform\n"
" * then returns the case's result without a second H->next delivery).  This\n"
" * replaced a done-terminated marker COPY, which truncated the capture at the\n"
" * marker and left the pending delivery as a C-stack frame that a tail-resume\n"
" * longjmp silently discarded (cps-case-reopen-marker-kont-truncates-capture).\n"
" * For a deep handler we skip the whole dk_handler sibling group starting at H\n"
" * (its case shares the handle's continuation context, so a sibling effect\n"
" * propagates OUTWARD, matching dk_perform's own `ge` walk); a shallow handler\n"
" * skips only H itself.  The returned chain is borrowed -- the case must only\n"
" * read, thread, or copy it, never free it. */\n"
"__attribute__((unused))\n"
"static DK *dk_case_enclosing_real(const DK *H) {\n"
"    if (!H) return NULL;\n"
"    const DK *ge = H;\n"
"    if (H->shallow) ge = H->next;\n");
    /* Deep skip: a flattening re-install can make an enclosing handle's handlers
     * ADJACENT to H, so "consecutive DKK_HANDLER" over-skips them.  Skip only H's
     * own sibling GROUP (same hgroup).  Unconditional since cps-tramp-resume
     * graduated (2026-07-19); the historical consecutive-HANDLER walk it used to
     * fall back to is gone. */
    buf_puts(out,
"    else while (ge && ge->kind == DKK_HANDLER && ge->hgroup == H->hgroup) ge = ge->next;\n");
    buf_puts(out,
"    return (DK *)ge;\n"
"}\n"
"static DK *dk_copy_range(const DK *from, const DK *stop) {\n"
"    DK *head = NULL, *tail = NULL;\n"
"    for (const DK *p = from; p && p != stop; p = p->next) {\n"
"        DK *c = dk_copy_node(p);\n"
"        if (!head) head = tail = c; else { tail->next = c; tail = c; }\n"
"    }\n"
"    return head;\n"
"}\n"
"/* A copy whose sized frames own their envs (async-repeated-park-holds-\n"
" * frames-until-settle): a parked continuation, which outlives the entry\n"
" * that built the originals. */\n"
"__attribute__((unused)) static DK *dk_copy_range_owned(const DK *from, const DK *stop) {\n"
"    DK *head = dk_copy_range(from, stop);\n"
"    for (DK *c = head; c; c = c->next)\n"
"        if (c->env_size && !c->env_owned) { c->env = __dk_env_dup(c->env, c->env_size); c->env_owned = true; }\n"
"    return head;\n"
"}\n"
"static DK *dk_append(DK *a, DK *b) {\n"
"    if (!a) return b;\n"
"    DK *p = a;\n"
"    while (p->next) p = p->next;\n"
"    p->next = b;\n"
"    return a;\n"
"}\n"
/* E3a: drop each frame's owning env (if any) before freeing the node.
 * A borrow_next node ends the walk: its ->next belongs to another chain (with
 * its own reap entry), so following it would double-free -- and by reap time
 * the borrowed tail may already be gone, so it must not even be read. */
/* r7rs-lang-plan T5: once a re-entrant continuation exists (the R7RS
 * prelude's r7rs-cont-capture__ sets tur_dk_pinned), a copy of the C stack may
 * hold any live DK node, and re-entering it after its CPS entry returned must
 * find the node intact -- so from then on DK memory is never reclaimed, the
 * interpreter's process-lifetime policy.  Nothing else sets the flag, so every
 * other program frees exactly as before. */
"static int tur_dk_pinned = 0;\n"
/* dynamic-returned-closure-env-is-never-freed: tells code emitted later in the
 * TU (__tur_any_closure_drop) that the flag above is in scope. */
"#define TUR_DK_PIN 1\n"
"static void dk_free(DK *k) { if (tur_dk_pinned) return; while (k) { DK *n = k->borrow_next ? NULL : k->next; if (k->env_drop) k->env_drop(k->env); else if (k->env_owned) free((void *)k->env); free(k); k = n; } }\n");
    buf_puts(out,
"/* Free a single spliced node without following ->next -- used to reclaim the\n"
" * one-off shift/perform node whose ->next points into an enclosing continuation\n"
" * (dk_free would walk into that continuation and risk a double free).  See\n"
" * docs/archive/cps-delimited-dk-node-leak.md. */\n"
"__attribute__((unused)) static void dk_free_node(DK *k) { if (tur_dk_pinned) return; if (k && k->env_drop) k->env_drop(k->env); else if (k && k->env_owned) free((void *)k->env); free(k); }\n");
    buf_puts(out,
"/* E2a: direct-entry -> CPS-entry registry (probes/e2a-registry-probe.c). */\n"
"typedef tur_dkw (*__tur_cps_fn)();\n"
/* cps-callback-registry-overflows-past-256: the registry grows.  It was a
 * 256-entry array that dropped every later registration, so the 257th
 * threadable callback missed its lookup, took the direct entry (a fresh DK
 * root) and aborted with "unhandled effect".  A miss cannot be made loud at
 * the fat dispatch: a PURE fn-value in an effectful slot is never registered
 * and takes that same direct entry on purpose. */
"static struct { tur_dkw direct; __tur_cps_fn cps; } *__tur_cps_reg;\n"
"static int __tur_cps_reg_n = 0;\n"
"static int __tur_cps_reg_cap = 0;\n"
"__attribute__((unused)) static void __tur_cps_register(tur_dkw direct, __tur_cps_fn cps) {\n"
"    if (__tur_cps_reg_n == __tur_cps_reg_cap) {\n"
"        int cap = __tur_cps_reg_cap ? __tur_cps_reg_cap * 2 : 256;\n"
"        void *grown = realloc(__tur_cps_reg, (size_t)cap * sizeof(*__tur_cps_reg));\n"
"        if (!grown) { fprintf(stderr, \"tur: out of memory registering a CPS entry\\n\"); abort(); }\n"
"        __tur_cps_reg = grown; __tur_cps_reg_cap = cap;\n"
"    }\n"
"    __tur_cps_reg[__tur_cps_reg_n].direct = direct;\n"
"    __tur_cps_reg[__tur_cps_reg_n].cps = cps; __tur_cps_reg_n++;\n"
"}\n"
"__attribute__((unused)) static __tur_cps_fn __tur_cps_lookup(tur_dkw direct) {\n"
"    for (int i = 0; i < __tur_cps_reg_n; i++)\n"
"        if (__tur_cps_reg[i].direct == direct) return __tur_cps_reg[i].cps;\n"
"    return (__tur_cps_fn)0;\n"
"}\n"
"/* A registry MISS used to be called straight through -- i.e. a call to NULL,\n"
"   which lands as a bare SIGSEGV with nothing pointing at the cause.  Only a\n"
"   value whose CPS entry was registered at startup can thread the handler\n"
"   chain, so a miss is a compiler bug, not a user error; say so and stop. */\n"
"__attribute__((unused)) static __tur_cps_fn __tur_cps_lookup_checked(tur_dkw direct,\n"
"                                                                     const char *who) {\n"
"    __tur_cps_fn f = __tur_cps_lookup(direct);\n"
"    if (!f) {\n"
"        fprintf(stderr, \"tur: internal error: no CPS entry registered for \"\n"
"                        \"effectful fn-value '%s' -- it cannot thread the \"\n"
"                        \"effect handler chain\\n\", who ? who : \"?\");\n"
"        abort();\n"
"    }\n"
"    return f;\n"
"}\n");
    buf_puts(out,
"/* Structural-chain reaping (docs/archive/cps-delimited-dk-node-leak.md).\n"
" * reset/handle install a prompt/handler chain as the current continuation and\n"
" * thread it through the delimited body in TAIL position, so the install site\n"
" * never regains control to free it.  Each chain is self-contained (its tail is\n"
" * dk_done; its frame envs carry the enclosing k as an intptr, not via ->next),\n"
" * so once the outermost dk_run has fully settled every registered chain is dead\n"
" * and dk_free-able without aliasing another.  We register each at construction\n"
" * and reap at the outermost direct->cps entry boundary.  The same registry\n"
" * reclaims per-continuation env structs (plain malloc, freed one-by-one).\n"
" *\n"
" * dk-reap-list-shared-across-threads: the registry, the entry depth and the\n"
" * trampoline's state below are per-thread.  Shared, a CPS entry on one thread\n"
" * pushed onto the list another thread was reallocating, a worker's exit that\n"
" * took the depth to 0 freed every thread's live chains, and a worker's entry\n"
" * overwrote the landing another thread's tail-resume longjmps to.  A fiber\n"
" * carries its own registry and depth across its switches (FiberBlock,\n"
" * tur_fiber_block_resume), since it can resume on another thread. */\n"
/* cps-defer-skipped-on-abortive-effect: the performs whose handler case is
 * running on this C stack, innermost first -- one record per non-tail
 * dk_perform, on its own C frame, pushed before the case runs and popped
 * after.  An abortive case (one that returns having neither resumed nor kept
 * its continuation) looks down this list for the cases it abandoned with
 * itself: a case that re-opened an enclosing effect runs with the real
 * enclosing chain as its continuation (dk_case_enclosing_real), so when THAT
 * effect aborts, the re-opening case's own perform is dead too, and its
 * frames' defers are owed now, not when the C stack unwinds after the rest of
 * the program ran.  Stack-disciplined like g_dk_driver: every longjmp landing
 * resets it to the value it had when the landing was armed, the fiber swap
 * carries the fiber's own (FiberBlock.dk_pend), and an escape landing fires
 * the records it jumped over (__dk_escape_abandon). */
"typedef struct DKPendPerform { DK *k; const DK *H; DK *sub; struct DKPendPerform *up; } DKPendPerform;\n"
/* Is the record's case continuation still held somewhere -- resumed, stored
 * or wrapped (its `sub` was copied)?  A record whose case was handed the
 * original chain (dk_perform's resume_once branch) has no `sub`: its resume
 * longjmps to the driver, which discards the record, so a live one has not
 * resumed and holds nothing. */
"static bool __dk_pp_kept(const DKPendPerform *p) { return p->sub ? p->sub->ncopy != 0 : false; }\n"
"#if defined(__GNUC__) || defined(__clang__)\n"
"static TUR_THREAD_LOCAL DKPendPerform *g_dk_pend_perform;\n"
"static TUR_THREAD_LOCAL void **__dk_reap_v;\n"
"static TUR_THREAD_LOCAL unsigned char *__dk_reap_kind;  /* 1 = DK chain (dk_free), 0 = plain (free) */\n"
"static TUR_THREAD_LOCAL size_t __dk_reap_n;\n"
"static TUR_THREAD_LOCAL size_t __dk_reap_cap;\n"
"static TUR_THREAD_LOCAL int __dk_entry_depth;\n"
"/* The current entry-driver landing; NULL runs a tail resume inline. */\n"
"static TUR_THREAD_LOCAL tur_jmp_buf *g_dk_driver;\n"
"static TUR_THREAD_LOCAL DK *g_dk_resume_chain;\n"
"static TUR_THREAD_LOCAL tur_dkw g_dk_resume_val;\n"
"#else\n"
"/* A front end without thread-locals (c2mir, `tur jit`): the host keeps a\n"
" * real per-thread slot each (src/runtime/tur_tls.c), as emit_rt_tls does. */\n"
"extern void **tur_tls_dk_reap_v_ptr(void);\n"
"extern void **tur_tls_dk_reap_kind_ptr(void);\n"
"extern size_t *tur_tls_dk_reap_n_ptr(void);\n"
"extern size_t *tur_tls_dk_reap_cap_ptr(void);\n"
"extern int *tur_tls_dk_entry_depth_ptr(void);\n"
"extern void **tur_tls_dk_driver_ptr(void);\n"
"extern void **tur_tls_dk_resume_chain_ptr(void);\n"
"extern tur_dkw *tur_tls_dk_resume_val_ptr(void);\n"
"extern void **tur_tls_dk_pend_perform_ptr(void);\n"
"#define g_dk_pend_perform (*(DKPendPerform **)tur_tls_dk_pend_perform_ptr())\n"
"#define __dk_reap_v (*(void ***)tur_tls_dk_reap_v_ptr())\n"
"#define __dk_reap_kind (*(unsigned char **)tur_tls_dk_reap_kind_ptr())\n"
"#define __dk_reap_n (*tur_tls_dk_reap_n_ptr())\n"
"#define __dk_reap_cap (*tur_tls_dk_reap_cap_ptr())\n"
"#define __dk_entry_depth (*tur_tls_dk_entry_depth_ptr())\n"
"#define g_dk_driver (*(tur_jmp_buf **)tur_tls_dk_driver_ptr())\n"
"#define g_dk_resume_chain (*(DK **)tur_tls_dk_resume_chain_ptr())\n"
"#define g_dk_resume_val (*tur_tls_dk_resume_val_ptr())\n"
"#endif\n");
    buf_puts(out,
"/* The fiber's DK state follows it from thread to thread, so a CPS entry on a\n"
" * fiber reads it afresh after the body, which may have yielded and resumed\n"
" * elsewhere (TUR_TLS_FRESH). */\n"
"#if defined(TUR_TLS_FRESH) && !defined(__dk_reap_v)\n"
"TUR_TLS_FRESH(void **, __dk_reap_v, __dk_reap_v__at);\n"
"TUR_TLS_FRESH(unsigned char *, __dk_reap_kind, __dk_reap_kind__at);\n"
"TUR_TLS_FRESH(size_t, __dk_reap_n, __dk_reap_n__at);\n"
"TUR_TLS_FRESH(size_t, __dk_reap_cap, __dk_reap_cap__at);\n"
"TUR_TLS_FRESH(int, __dk_entry_depth, __dk_entry_depth__at);\n"
"TUR_TLS_FRESH(tur_jmp_buf *, g_dk_driver, g_dk_driver__at);\n"
"TUR_TLS_FRESH(DK *, g_dk_resume_chain, g_dk_resume_chain__at);\n"
"TUR_TLS_FRESH(tur_dkw, g_dk_resume_val, g_dk_resume_val__at);\n"
"TUR_TLS_FRESH(DKPendPerform *, g_dk_pend_perform, g_dk_pend_perform__at);\n"
"#define g_dk_pend_perform (*g_dk_pend_perform__at())\n"
"#define __dk_reap_v (*__dk_reap_v__at())\n"
"#define __dk_reap_kind (*__dk_reap_kind__at())\n"
"#define __dk_reap_n (*__dk_reap_n__at())\n"
"#define __dk_reap_cap (*__dk_reap_cap__at())\n"
"#define __dk_entry_depth (*__dk_entry_depth__at())\n"
"#define g_dk_driver (*g_dk_driver__at())\n"
"#define g_dk_resume_chain (*g_dk_resume_chain__at())\n"
"#define g_dk_resume_val (*g_dk_resume_val__at())\n"
"#endif\n");
    buf_puts(out,
"static void __dk_reap_push(void *p, unsigned char kind) {\n"
"    if (__dk_reap_n == __dk_reap_cap) {\n"
"        __dk_reap_cap = __dk_reap_cap ? __dk_reap_cap * 2 : 16;\n"
"        __dk_reap_v = (void **)realloc(__dk_reap_v, __dk_reap_cap * sizeof(void *));\n"
"        __dk_reap_kind = (unsigned char *)realloc(__dk_reap_kind, __dk_reap_cap);\n"
"    }\n"
"    __dk_reap_v[__dk_reap_n] = p; __dk_reap_kind[__dk_reap_n] = kind; __dk_reap_n++;\n"
"}\n"
"__attribute__((unused)) static DK *__dk_reap_keep(DK *k) { __dk_reap_push(k, 1); return k; }\n"
"__attribute__((unused)) static tur_dkw __dk_reap_ptr(tur_dkw p) { __dk_reap_push((void *)p, 0); return p; }\n"
/* stored-k-resumed-from-a-later-entry-uaf: a continuation `(set! g k)` stores
 * in a global is a copy registered on this list, and its frames share envs
 * that are registered here too.  The outermost entry's exit freed them all,
 * so a later top-level call that resumed `g` -- `(start)` then `(later)` from
 * a plain `main` -- ran freed nodes.  Each such global is noted (by address,
 * process-wide: a global is), and while any of them holds a word at an
 * outermost exit, the list is PARKED instead of run: its entries move into
 * one block kept as entry 0 (kind 6), behind which later entries register as
 * usual.  The first outermost exit at which none holds a word runs it all.
 * A parked entry is out of reach of the hand-back searches (a miss keeps the
 * entry for the boundary, as always) but not of the once-registrations, which
 * would otherwise register it twice.  A program that keeps a continuation in
 * a global for good keeps what its entries registered too: a leak, where
 * there was a use-after-free.  More globals than the table holds pin the
 * list, as call/cc does. */
"typedef struct { void **v; unsigned char *kind; size_t n, cap; } __dk_parked;\n"
"static int64_t *__dk_kslot_v[64];\n"
"static int __dk_kslot_n = 0;\n"
"__attribute__((unused)) static void __dk_kslot_note(int64_t *slot) {\n"
"    for (int i = 0; i < __dk_kslot_n; i++) if (__dk_kslot_v[i] == slot) return;\n"
"    if (__dk_kslot_n < 64) __dk_kslot_v[__dk_kslot_n++] = slot; else tur_dk_pinned = 1;\n"
"}\n"
"__attribute__((unused)) static bool __dk_kslots_held(void) {\n"
"    for (int i = 0; i < __dk_kslot_n; i++) if (*__dk_kslot_v[i]) return true;\n"
"    return false;\n"
"}\n"
"__attribute__((unused)) static bool __dk_parked_has(const void *p, unsigned char kind) {\n"
"    if (!__dk_reap_n || __dk_reap_kind[0] != 6) return false;\n"
"    const __dk_parked *s = (const __dk_parked *)__dk_reap_v[0];\n"
"    for (size_t i = s->n; i-- > 0; ) if (s->v[i] == p && s->kind[i] == kind) return true;\n"
"    return false;\n"
"}\n"
"__attribute__((unused)) static void __dk_reap_park(void) {\n"
"    if (!__dk_reap_n) return;\n"
"    __dk_parked *s;\n"
"    size_t from = 0;\n"
"    if (__dk_reap_kind[0] == 6) { s = (__dk_parked *)__dk_reap_v[0]; from = 1; }\n"
"    else if (!(s = (__dk_parked *)calloc(1, sizeof *s))) { tur_dk_pinned = 1; return; }\n"
"    size_t add = __dk_reap_n - from;\n"
"    if (s->n + add > s->cap) {\n"
"        size_t nc = s->cap ? s->cap : 16;\n"
"        while (nc < s->n + add) nc *= 2;\n"
"        void **nv = (void **)realloc(s->v, nc * sizeof(void *));\n"
"        if (nv) s->v = nv;\n"
"        unsigned char *nk = nv ? (unsigned char *)realloc(s->kind, nc) : NULL;\n"
"        if (nk) s->kind = nk;\n"
"        if (!nv || !nk) { if (!from) { free(s->v); free(s->kind); free(s); } tur_dk_pinned = 1; return; }\n"
"        s->cap = nc;\n"
"    }\n"
"    memcpy(s->v + s->n, __dk_reap_v + from, add * sizeof(void *));\n"
"    memcpy(s->kind + s->n, __dk_reap_kind + from, add);\n"
"    s->n += add;\n"
"    __dk_reap_v[0] = (void *)s; __dk_reap_kind[0] = 6; __dk_reap_n = 1;\n"
"}\n"
/* cps-match-sum-payload-box-not-freed: register a plain block unless it is
 * already registered -- a multi-shot resume can deliver one fresh payload box
 * to the same match twice, and each delivery reaches the registration. */
"__attribute__((unused)) static tur_dkw __dk_reap_ptr_once(tur_dkw p) {\n"
"    if (!p || __dk_parked_has((const void *)p, 0)) return p;\n"
"    for (size_t i = __dk_reap_n; i-- > 0; )\n"
"        if (__dk_reap_v[i] == (void *)p && __dk_reap_kind[i] == 0) return p;\n"
"    __dk_reap_push((void *)p, 0);\n"
"    return p;\n"
"}\n"
/* cps-cell-promoted-mut-shared-across-multishot-resumes: a by-reference cell a
 * resume copy may re-cell (__dk_cells_fresh) carries its own size in a 16-byte
 * header before the value, so a `bool`, a narrow integer or a plain-data
 * struct cell is copied at its own size, not as one word.  The header keeps
 * the value 16-byte aligned; the reap list holds the block. */
"__attribute__((unused)) static void *__dk_cell_new(size_t sz) {\n"
"    size_t *h = (size_t *)malloc(16 + sz);\n"
"    h[0] = sz; h[1] = 0;\n"
"    __dk_reap_push((void *)h, 0);\n"
"    return (char *)h + 16;\n"
"}\n"
"/* Register a single spliced node (->next points into an enclosing k) for a\n"
" * single-node free at reap -- dk_free would walk into the enclosing chain.\n"
" * Kind 3, freed like kind 0, but known to be a node: a park's hand-off reads\n"
" * its `orphaned` flag (__dk_reap_seg_take). */\n"
"__attribute__((unused)) static DK *__dk_reap_node(DK *k) { __dk_reap_push(k, 3); return k; }\n");
    buf_puts(out,
/* effect-nontail-resume-copies-held-until-outer-entry: the rest-of-case frame
 * of a resuming-into case (emit_resume) OWNS its env instead of registering
 * it: registered at the resume, the env sat on the reap list above the
 * perform's frame and its env, which then could not be handed back when they
 * ran in place.  The frame's chain frees it (dk_free, env_owned); a copy dups
 * it (dk_copy_node); and when the original runs spliced into a live chain,
 * dk_run_impl registers it right before the frame function reads it, so that
 * function's release (__dk_join_release_env) finds it last.  An env too large
 * for env_size is registered as before. */
"__attribute__((unused))\n"
"static DK *dk_frame_resume_borrow_owned(DKResumeFrame fn, tur_dkw env, size_t size, DK *next) {\n"
"    DK *k = dk_frame_resume_borrow(fn, env, next);\n"
"    if (!env) return k;\n"
"    if (size > 0xFFFF) { __dk_reap_ptr(env); return k; }\n"
"    k->env_owned = true; k->env_size = (uint16_t)size; return k;\n"
"}\n"
);
    /* closure-drop-glue: a boundary-reaped closure env is headered (env[-1] holds
     * its drop-glue), so a bare free of the past-header pointer would be an
     * interior free (corruption).  Reap kind 2 = "headered closure", released
     * through TUR_CLOSURE_DROP (recovers the header, walks owning captures, frees
     * the base). */
    buf_puts(out,
"__attribute__((unused)) static tur_dkw __dk_reap_closure(tur_dkw p) { __dk_reap_push((void *)p, 2); return p; }\n"
/* cps-byvalue-struct-with-closure-field: register a closure a continuation
 * frame was DELIVERED -- a field of a struct a colored call returned -- unless
 * it is registered already.  The frame can run more than once (a multi-shot
 * resume inside the callee, after it built the struct, delivers the same
 * closure each time), and the boundary frees every entry it holds. */
"__attribute__((unused)) static tur_dkw __dk_reap_closure_once(tur_dkw p) {\n"
"    if (!p || __dk_parked_has((const void *)p, 2)) return p;\n"
"    for (size_t i = __dk_reap_n; i-- > 0; )\n"
"        if (__dk_reap_v[i] == (void *)p && __dk_reap_kind[i] == 2) return p;\n"
"    __dk_reap_push((void *)p, 2);\n"
"    return p;\n"
"}\n"
/* closure-let-in-self-tail-loop-leaks: a CPS self-tail loop's backedge frees
 * the closures that turn registered, instead of holding one per turn until the
 * outermost entry returns.  The entry comes OFF the list (order kept, so no
 * entry's mark moves) before the drop, so the boundary never frees it twice.
 * Pinned (a kept continuation may still reach it) or not found (the collector
 * already forgot it), it is left alone. */
"__attribute__((unused)) static void __dk_reap_closure_now(tur_dkw p) {\n"
"    if (tur_dk_pinned) return;\n"
"    for (size_t i = __dk_reap_n; i-- > 0; ) {\n"
"        if (__dk_reap_v[i] == (void *)p && __dk_reap_kind[i] == 2) {\n"
"            memmove(&__dk_reap_v[i], &__dk_reap_v[i + 1], (__dk_reap_n - i - 1) * sizeof(void *));\n"
"            memmove(&__dk_reap_kind[i], &__dk_reap_kind[i + 1], __dk_reap_n - i - 1);\n"
"            __dk_reap_n--;\n"
"            TUR_CLOSURE_DROP(p);\n"
"            return;\n"
"        }\n"
"    }\n"
"}\n"
/* effect-nontail-resume-copies-held-until-outer-entry, fix direction 2: a
 * delivered copy nothing captured is dead once it has run.  Was any node of
 * the chain ever copied (a capture, a store, a park)?  A copy shares its
 * original's envs, and may still be run. */
"__attribute__((unused)) static bool __dk_chain_copied(const DK *k) {\n"
"    for (; k; k = k->borrow_next ? NULL : k->next) if (k->ncopy) return true;\n"
"    return false;\n"
"}\n"
/* Take one registered entry off the reap list, searching down from the top
 * a bounded way (the entry was registered when the chain was made, and what
 * came after it has mostly been handed back by now).  Not found: the
 * boundary reap keeps it, as before.  Order kept, as __dk_reap_closure_now. */
"__attribute__((unused)) static bool __dk_reap_take(void *p, unsigned char kind) {\n"
"    size_t lo = __dk_reap_n > 64 ? __dk_reap_n - 64 : 0;\n"
"    for (size_t i = __dk_reap_n; i-- > lo; ) {\n"
"        if (__dk_reap_v[i] == p && __dk_reap_kind[i] == kind) {\n"
"            memmove(&__dk_reap_v[i], &__dk_reap_v[i + 1], (__dk_reap_n - i - 1) * sizeof(void *));\n"
"            memmove(&__dk_reap_kind[i], &__dk_reap_kind[i + 1], __dk_reap_n - i - 1);\n"
"            __dk_reap_n--;\n"
"            return true;\n"
"        }\n"
"    }\n"
"    return false;\n"
"}\n"
/* cloneable-cont-escaped-chain-leaks: reap kind 4, a cloneable continuation
 * a colored function's `let` owned (emit_let_binding_ccont_owned), dropped
 * through the cloneable runtime's own tur_cloneable_cont_drop.  The drop is
 * reached through a pointer the registration supplies, because this runtime
 * is emitted without the cloneable one wherever no continuation is cloned. */
"typedef void (*__dk_ccont_drop_t)(int64_t);\n"
"static __dk_ccont_drop_t __dk_ccont_drop_fn = 0;\n"
"__attribute__((unused)) static int64_t __dk_reap_ccont_with(int64_t c, __dk_ccont_drop_t drop) {\n"
"    if (!c) return 0;\n"
"    __dk_ccont_drop_fn = drop;\n"
"    __dk_reap_push((void *)(intptr_t)c, 4);\n"
"    return 0;\n"
"}\n"
"#define __dk_reap_ccont(c) __dk_reap_ccont_with((c), tur_cloneable_cont_drop)\n"
/* cps-recursive-sum-spine-never-dropped: reap kind 5, a by-value recursive
 * sum a CPS function's `let` owns (the direct path's scope-exit
 * drop_localowned_<T>).  The value itself is copied into the block, after the
 * drop function: the C local it was bound to is gone by the time the entry
 * boundary runs, but the nodes it points at are not.  The registration site
 * notes the value's words for regions (TUR_REGION_NOTE_WORDS), since the
 * block outlives any bracket it was made in. */
"typedef struct { void (*drop)(void *); size_t n; } __dk_spine_hdr;\n"
"__attribute__((unused)) static void __dk_reap_spine(void (*drop)(void *), const void *v, size_t n) {\n"
"    __dk_spine_hdr *h = (__dk_spine_hdr *)malloc(sizeof(__dk_spine_hdr) + n);\n"
"    if (!h) return;\n"
"    h->drop = drop; h->n = n;\n"
"    memcpy((void *)(h + 1), v, n);\n"
"    __dk_reap_push((void *)h, 5);\n"
"}\n");
    buf_puts(out,
/* sum-local-of-closure-struct-leaks: a payload box whose struct owns closures,
 * released at the entry boundary through the struct's drop glue (which drops
 * the closures, then frees the box) -- a kind-5 block holding the glue and the
 * box.  Registered once: a multi-shot resume can reach the registration of
 * one box twice. */
"typedef struct { void (*glue)(void *); void *p; } __dk_glue_box;\n"
"__attribute__((unused)) static void __dk_glue_box_drop(void *v) {\n"
"    __dk_glue_box *g = (__dk_glue_box *)v; g->glue(g->p);\n"
"}\n"
"__attribute__((unused)) static bool __dk_glue_box_in(void **v, const unsigned char *kind, size_t n, const void *p) {\n"
"    for (size_t i = n; i-- > 0; ) {\n"
"        if (kind[i] != 5) continue;\n"
"        __dk_spine_hdr *h = (__dk_spine_hdr *)v[i];\n"
"        if (h->drop == __dk_glue_box_drop && ((__dk_glue_box *)(h + 1))->p == p) return true;\n"
"    }\n"
"    return false;\n"
"}\n"
"__attribute__((unused)) static void __dk_reap_glue_once(void (*glue)(void *), void *p) {\n"
"    if (!p) return;\n"
"    if (__dk_reap_n && __dk_reap_kind[0] == 6) {\n"
"        __dk_parked *s = (__dk_parked *)__dk_reap_v[0];\n"
"        if (__dk_glue_box_in(s->v, s->kind, s->n, p)) return;\n"
"    }\n"
"    if (__dk_glue_box_in(__dk_reap_v, __dk_reap_kind, __dk_reap_n, p)) return;\n"
"    __dk_glue_box g = { glue, p };\n"
"    __dk_reap_spine(__dk_glue_box_drop, &g, sizeof g);\n"
"}\n"
"__attribute__((unused)) static void __dk_reap_free1(void *p, unsigned char kd) {\n"
"    if (kd == 1) dk_free((DK *)p);\n"
"    else if (kd == 2) TUR_CLOSURE_DROP(p);\n"
"    else if (kd == 4) { if (__dk_ccont_drop_fn) __dk_ccont_drop_fn((int64_t)(intptr_t)p); }\n"
"    else if (kd == 5) { __dk_spine_hdr *__h = (__dk_spine_hdr *)p; __h->drop((void *)(__h + 1)); free(__h); }\n"
"    else if (kd == 6) {\n"
"        __dk_parked *s = (__dk_parked *)p;\n"
"        for (size_t j = 0; j < s->n && !tur_dk_pinned; j++) __dk_reap_free1(s->v[j], s->kind[j]);\n"
"        if (tur_dk_pinned) return;\n"
"        free(s->v); free(s->kind); free(s);\n"
"    }\n"
"    else free(p);\n"
"}\n"
"static void __dk_reap_run(void) {\n"
"#if !(defined(TUR_GC_ON) && TUR_GC_ON)\n"
"    if (__dk_kslot_n && !tur_dk_pinned && __dk_kslots_held()) { __dk_reap_park(); return; }\n"
"#endif\n"
"    for (size_t i = 0; i < __dk_reap_n && !tur_dk_pinned; i++)\n"
"        __dk_reap_free1(__dk_reap_v[i], __dk_reap_kind[i]);\n"
"    free(__dk_reap_v); free(__dk_reap_kind);\n"
"    __dk_reap_v = NULL; __dk_reap_kind = NULL; __dk_reap_n = __dk_reap_cap = 0;\n"
"}\n"
/* r7rs-callcc-memory-never-freed: a NESTED entry's exit.  Only the outermost
 * exit may free what the list holds -- a registered chain can still be in use
 * until the outermost dk_run settles -- so a program whose loop runs inside
 * one CPS entry (a `guard`, a call/cc escape, anything that reaches Turmeric's
 * call/cc) kept every inner entry's registrations until the program ended:
 * 2,000,000 entries for a `guard` in a loop run 1,000,000 times, and every
 * box and chain they name live with them.  Under the collector (`TUR_GC_ON`,
 * a compiled `#lang r7rs` program) nothing needs freeing by hand: forgetting
 * the entry's own registrations is enough, and the collector reclaims
 * whatever nothing else still reaches -- a stack image of a re-entrant
 * continuation included, which is scanned while it is live.  The slots are
 * cleared, since the list's array is itself scanned.  Without a collector
 * this does nothing, and the outermost exit frees everything, as before.
 * The list and the mark are the calling thread's (or fiber's), so this holds
 * with any number of threads. */
"__attribute__((unused)) static void __dk_reap_drop_to(size_t mark) {\n"
"#if defined(TUR_GC_ON) && TUR_GC_ON\n"
"    /* A re-entered continuation can bring back an entry whose mark is past\n"
"     * the list's end: nothing of its is left to drop. */\n"
"    if (mark >= __dk_reap_n) return;\n"
"    for (size_t i = mark; i < __dk_reap_n; i++) __dk_reap_v[i] = NULL;\n"
"    __dk_reap_n = mark;\n"
"#else\n"
"    (void)mark;\n"
"#endif\n"
"}\n");
    /* async-parked-body-chains-never-reaped: a parked async body's share of
     * the reap list.  When a body parks on a pending await, what its entry
     * registered is still needed -- the parked copy shares those frames' envs,
     * and a RESET_CONT frame's env can hold the entry's root -- but the entry
     * has returned, so nothing would ever reap it.  Its entry wrapper used to
     * leave the list and its own depth count as they were, which switched the
     * reaper off for the rest of the thread: the depth never got back to 0.
     *
     * Instead the owning entry MOVES the registrations past its mark into the
     * park record (__dk_reap_seg_take), their order kept, and leaves normally.
     * The resume holds the record's share aside while it runs the parked copy
     * -- off the list, so no last-entry release can take one of them while a
     * copy shares it -- then either puts it back on the list to be reaped
     * with what the run registered (__dk_reap_seg_give, once, when the body
     * settles) or passes it on whole to the next park (__dk_reap_seg_move),
     * which appends only that turn's registrations.  A body that parks on
     * every turn of a long loop so costs amortized O(1) per park, not a copy
     * of everything it holds.  The arrays are malloc'd, so under the collector
     * (TUR_GC_ON) the park record, which a future reaches, keeps them
     * scanned. */
    buf_puts(out,
"typedef struct { void **v; unsigned char *kind; size_t n, cap; } __dk_reap_seg;\n"
"__attribute__((unused)) static void __dk_reap_seg_reserve(__dk_reap_seg *s, size_t k) {\n"
"    if (s->n + k <= s->cap) return;\n"
"    size_t c = s->cap ? s->cap : 16;\n"
"    while (c < s->n + k) c *= 2;\n"
"    s->v = (void **)realloc(s->v, c * sizeof(void *));\n"
"    s->kind = (unsigned char *)realloc(s->kind, c);\n"
"    s->cap = c;\n"
"}\n"
"__attribute__((unused)) static void __dk_reap_seg_add(__dk_reap_seg *s, void *p, unsigned char kind) {\n"
"    __dk_reap_seg_reserve(s, 1);\n"
"    s->v[s->n] = p; s->kind[s->n] = kind; s->n++;\n"
"}\n"
"/* async-repeated-park-holds-frames-until-settle: the originals the parked\n"
" * await's shift left behind are freed here instead of moving: an `orphaned`\n"
" * node, and its env too when `orphan_env` says nothing else shared it then\n"
" * and `ncopy` says nothing copied it since (the entry's code may run on\n"
" * after a park -- a handler case carrying on with its placeholder).  The env\n"
" * is registered right before its node (emit_cont_env, then the frame), so it\n"
" * is the entry just taken; one registered elsewhere stays. */\n"
"__attribute__((unused)) static void __dk_reap_seg_take(__dk_reap_seg *s, size_t mark) {\n"
"    if (mark >= __dk_reap_n) return;\n"
"    size_t k = __dk_reap_n - mark;\n"
"    __dk_reap_seg_reserve(s, k);\n"
"    for (size_t i = mark; i < __dk_reap_n; i++) {\n"
"        void *p = __dk_reap_v[i]; unsigned char kd = __dk_reap_kind[i];\n"
"        __dk_reap_v[i] = NULL;\n"
"        if (kd == 3 && !tur_dk_pinned && ((DK *)p)->orphaned) {\n"
"            DK *d = (DK *)p;\n"
"            if (d->orphan_env && d->ncopy == 1 && s->n && s->v[s->n - 1] == (void *)d->env && s->kind[s->n - 1] == 0) {\n"
"                s->n--;\n"
"                free((void *)d->env);\n"
"            }\n"
"            free(d);\n"
"            continue;\n"
"        }\n"
"        s->v[s->n] = p; s->kind[s->n] = kd; s->n++;\n"
"    }\n"
"    __dk_reap_n = mark;\n"
"}\n"
"/* `from`'s entries go first in `to` (they are the older); `from` is emptied. */\n"
"__attribute__((unused)) static void __dk_reap_seg_move(__dk_reap_seg *to, __dk_reap_seg *from) {\n"
"    if (!to->n) { free(to->v); free(to->kind); *to = *from; }\n"
"    else {\n"
"        __dk_reap_seg_reserve(from, to->n);\n"
"        memcpy(from->v + from->n, to->v, to->n * sizeof(void *));\n"
"        memcpy(from->kind + from->n, to->kind, to->n);\n"
"        from->n += to->n;\n"
"        free(to->v); free(to->kind); *to = *from;\n"
"    }\n"
"    from->v = NULL; from->kind = NULL; from->n = from->cap = 0;\n"
"}\n"
"__attribute__((unused)) static void __dk_reap_seg_give(__dk_reap_seg *s) {\n"
"    for (size_t i = 0; i < s->n; i++) __dk_reap_push(s->v[i], s->kind[i]);\n"
"    free(s->v); free(s->kind);\n"
"    s->v = NULL; s->kind = NULL; s->n = s->cap = 0;\n"
"}\n");
    /* fn-value-call-cps-frames-held-until-outer-entry: a heap-join frame and
     * its env are registered back to back (__dk_reap_ptr(env), then
     * __dk_reap_node(frame)) and are dead once the frame has run: the join is
     * one non-tail call's continuation, delivered exactly once.  Holding them
     * until the outermost entry returns made a self-tail-recursive loop that
     * calls through a function value grow by both per iteration.
     *
     * The release is taken only when it is provably the last reference:
     *   - the node was never copied (`copied` unset), so no captured
     *     continuation, delivery or async park shares its env or will run it;
     *   - it is the LAST entry on the reap list, so nothing registered after it
     *     -- a handle chain, a perform's sub, another frame spliced onto it --
     *     is still outstanding (a released join above it came off the list
     *     with its own release);
     *   - nothing pinned DK memory (r7rs call/cc).
     * Otherwise the boundary reap frees it, as before.  The env goes second,
     * from inside the frame's function once it has read its captures: with the
     * node off the list, the env is the last entry exactly when this release
     * happened, and never when a copy is running (a copied node stays
     * registered above its env).  The slots are cleared because the collector
     * scans the list's array (TUR_GC_ON).
     *
     * An await's continuation (emit_await) releases its env the same way.  On
     * the fast path -- the future already fulfilled -- the frame function is
     * called in place right after the env is registered, so the env is the
     * last entry.  On the shift path every run is a copy's: one inside the
     * shift has the frame and shift nodes registered above the env, and a
     * parked one runs on resume, while the park holds the env off the list
     * (async-parked-body-chains-never-reaped). */
    buf_puts(out,
"__attribute__((unused)) static bool __dk_join_release_node(DK *k) {\n"
"    size_t n = __dk_reap_n;\n"
"    if (tur_dk_pinned || k->ncopy || !n || __dk_reap_v[n - 1] != (void *)k\n"
"        || __dk_reap_kind[n - 1] != 3) return false;\n"
"    __dk_reap_v[n - 1] = NULL; __dk_reap_n = n - 1;\n"
"    free(k); return true;\n"
"}\n"
"/* async-parked-body-chains-never-reaped: an await's shift node, and the\n"
" * frame it shifts over, once dk_run has returned from the shift: the shift\n"
" * arm ran (or parked) a COPY of the frame, so neither original is reachable.\n"
" * Taken back while each is the list's last entry, as a join is.  NULL frame:\n"
" * the shift's next is the caller's continuation, not the await's to free.\n"
" *\n"
" * async-repeated-park-holds-frames-until-settle: the same is true of every\n"
" * original between the shift and the prompt it reached -- only copies of\n"
" * them run from here on -- so each is marked `orphaned`, for the park's\n"
" * hand-off to free.  `parked` (the awaited future is still pending, which\n"
" * only the shift's own park leaves it) means the one copy taken, the shift\n"
" * arm's, was copied on into the park, which owns its envs; an original that\n"
" * no other copy was ever taken of (ncopy 1) then shares its env with\n"
" * nothing: `orphan_env`.  The frame's env goes back here when it is the\n"
" * list's last entry. */\n"
"__attribute__((unused)) static void __dk_await_release(DK *s, DK *f, int parked) {\n"
"    if (tur_dk_pinned) return;\n"
"    s->orphaned = true;\n"
"    for (DK *p = s->next; p && !(p->kind == DKK_PROMPT && p->tag == s->tag) && p->kind != DKK_DONE; p = p->next) {\n"
"        p->orphaned = true;\n"
"        if (parked && p->ncopy == 1 && p->env_size && !p->env_owned) p->orphan_env = true;\n"
"    }\n"
"    size_t n = __dk_reap_n;\n"
"    if (!n || __dk_reap_v[n - 1] != (void *)s || __dk_reap_kind[n - 1] != 3) return;\n"
"    __dk_reap_v[n - 1] = NULL; __dk_reap_n = --n;\n"
"    free(s);\n"
"    if (!f || !n || __dk_reap_v[n - 1] != (void *)f || __dk_reap_kind[n - 1] != 3) return;\n"
"    __dk_reap_v[n - 1] = NULL; __dk_reap_n = --n;\n"
"    tur_dkw fe = f->env; bool fe_free = f->orphan_env;\n"
"    free(f);\n"
"    if (!fe_free || !n || __dk_reap_v[n - 1] != (void *)fe || __dk_reap_kind[n - 1] != 0) return;\n"
"    __dk_reap_v[n - 1] = NULL; __dk_reap_n = n - 1;\n"
"    free((void *)fe);\n"
"}\n"
"");
    buf_puts(out,
"/* fn-value-call-cps-frames-held-until-outer-entry, effect half: a `handle`\n"
" * registers its handler group -- the case handlers, then its continuation\n"
" * frame `end` -- as one chain (__dk_reap_keep), held until the outermost\n"
" * entry.  When the ORIGINAL `end` runs, the handle has exited: only copies of\n"
" * the group ever run again, and a copy shares nothing with the original but\n"
" * `end`'s env.  So it is handed back when it is the list's last entry and\n"
" * `end` was never copied (its env is then unshared, and the frame function\n"
" * releases it, as a join's does). */\n"
"__attribute__((unused)) static bool __dk_group_release(DK *end) {\n"
"    size_t n = __dk_reap_n;\n"
"    if (tur_dk_pinned || end->ncopy || !n || __dk_reap_kind[n - 1] != 1) return false;\n"
"    DK *h = (DK *)__dk_reap_v[n - 1];\n"
"    tur_dkw envs[16]; int ne = 0; bool envs_free = true;\n"
"    const DK *p = h;\n"
"    for (; p && p != end && p->kind == DKK_HANDLER; p = p->next) {\n"
"        if (p->ncopy) envs_free = false;   /* a copy shares its handler env */\n"
"        if (ne < 16) envs[ne++] = p->handler_env; else envs_free = false;\n"
"    }\n"
"    if (p != end) return false;\n"
"    __dk_reap_v[n - 1] = NULL; __dk_reap_n = --n;\n"
"    dk_free(h);   /* stops after `end`: its next is borrowed */\n"
"    /* The case envs were registered right before the group, in case order\n"
"     * (emit_handle): they come off the top in reverse, while they match. */\n"
"    for (int i = ne - 1; envs_free && i >= 0; i--) {\n"
"        if (!envs[i]) continue;\n"
"        if (!n || __dk_reap_v[n - 1] != (void *)envs[i] || __dk_reap_kind[n - 1] != 0) break;\n"
"        __dk_reap_v[n - 1] = NULL; __dk_reap_n = --n;\n"
"        free((void *)envs[i]);\n"
"    }\n"
"    return true;\n"
"}\n"
"__attribute__((unused)) static void __dk_join_release_env(tur_dkw env) {\n"
"    size_t n = __dk_reap_n;\n"
"    if (tur_dk_pinned || !env || !n || __dk_reap_v[n - 1] != (void *)env\n"
"        || __dk_reap_kind[n - 1] != 0) return;\n"
"    __dk_reap_v[n - 1] = NULL; __dk_reap_n = n - 1;\n"
"    free((void *)env);\n"
"}\n");
    buf_puts(out,
/* cps-catch-unwind-cannot-cross-an-effect-capture: a panic with chain `k` in
 * hand.  Abandon the frames up to the nearest catch prompt that takes it (their
 * pending defers fire), and if there is one, consume the panic: *err is the
 * Err box (the payload, as tur_catch_unwind_box's panic arm builds it) and the
 * result's `k` is the chain to deliver it to -- past the prompt, whose Ok
 * boxing it skips.  NULL: nothing on `k` catches it; it keeps propagating. */
/* Returned by value, not through an out-parameter: an address-taken local
 * in dk_run_impl / dk_perform would be a red-zoned stack slot in every frame
 * of a deep chain under ASan. */
"typedef struct { DK *k; tur_dkw err; } DKCaught;\n"
"__attribute__((unused)) static DKCaught __dk_panic_catch(DK *k) {\n"
"    DKCaught c = { NULL, 0 };\n"
"    __dk_panic_abandon(k);\n"
"    for (; k; k = k->next) {\n"
"        if (__dk_catch_takes(k)) break;\n"
"        if (k->kind == DKK_DONE) return c;\n"
"    }\n"
"    if (!k) return c;\n"
"    tur_panicking = 0; tur_panic_in_progress = 0;\n"
"    tur_panic_payload *p = global_panic_payload; global_panic_payload = NULL;\n"
"    c.err = (tur_dkw)tur_box_err((int64_t)(intptr_t)p);\n"
"    if (k->catch_reap) {\n"
"        __dk_reap_ptr(c.err);\n"
"        if (p) { if (p->owns_value && p->value) __dk_reap_ptr((tur_dkw)p->value); __dk_reap_ptr((tur_dkw)p); }\n"
"    }\n"
"    c.k = k->next;\n"
"    return c;\n"
"}\n"
/* A handler case panicked: the perform's chain k..H is dead, and the case ran
 * at H, so only a catch prompt past H can take the panic.  dk_perform consumes
 * the chain, so it delivers the Err itself when one does (the caller returns
 * dk_run(result, *err)); NULL: the panic keeps propagating. */
"__attribute__((unused)) static DKCaught __dk_case_panicked(DK *k, const DK *H) {\n"
"    __dk_catch_kill(k, H);\n"
"    return __dk_panic_catch(k);\n"
"}\n"
    );
    buf_puts(out,
/* dk_resume_into's copy with a borrowed tail has run through its last node:
 * dead when nothing copied it (fix direction 2).  `last` goes with it. */
"static void __dk_copy_last_release(DK *last) {\n"
"    DK *c = (DK *)last->body_env; last->copy_last = false; last->body_env = 0;\n"
"    if (c && !tur_dk_pinned && !__dk_chain_copied(c) && __dk_reap_take(c, 1)) dk_free(c);\n"
"}\n"
    );
    buf_puts(out,
"/* compiled-shift-delimited-by-root: a direct-emitted reset is a setjmp\n"
" * landing (emit_effects_reset), and a shift in a CPS callee runs on that\n"
" * callee's own DK chain, which holds no prompt for it.  A reset-tag shift\n"
" * that reaches its chain's root while a landing is live stores f(v) there\n"
" * and marks it pending; the machine returns as it would at the root, and the\n"
" * entry's exit (__dk_entry_leave), its cleanup done, jumps to the landing --\n"
" * the whole context up to the reset is discarded, as an abortive shift's is.\n"
" * The landing recorded the machine's per-thread state, which the jump\n"
" * restores in case it leaves nested entries too. */\n"
"__attribute__((unused)) static void __dk_reset_save(tur_shift_reset_ctx *rs) {\n"
"    rs->dk_driver = (void *)g_dk_driver; rs->dk_pend = (void *)g_dk_pend_perform;\n"
"    rs->dk_depth = __dk_entry_depth; rs->dk_reap_mark = __dk_reap_n; rs->pending = 0;\n"
"    rs->dk_entries = NULL; rs->dk_chain = NULL; rs->dk_skip = 0;\n"
"}\n"
/* shift-abort-across-nested-dk-entries: an abort leaves every entry between
 * the shift and the landing without running its exit, and the innermost one's
 * exit is the only one that frees its root.  Each entry notes its root on the
 * innermost landing (a record in its own C frame, live until the jump) and
 * unnotes it at its exit; the abort frees what is still noted. */
"typedef struct __dk_entry_rec { DK *root; struct __dk_entry_rec *prev; } __dk_entry_rec;\n"
"__attribute__((unused)) static void __dk_entry_note(__dk_entry_rec *r, DK *root) {\n"
"    tur_shift_reset_ctx *rs = tur_cur_shift_reset;\n"
"    r->root = root; r->prev = NULL;\n"
"    if (rs) { r->prev = (__dk_entry_rec *)rs->dk_entries; rs->dk_entries = r; }\n"
"}\n"
"__attribute__((unused)) static void __dk_entry_unnote(DK *root) {\n"
"    tur_shift_reset_ctx *rs = tur_cur_shift_reset;\n"
"    __dk_entry_rec *r = rs ? (__dk_entry_rec *)rs->dk_entries : NULL;\n"
"    if (r && r->root == root) rs->dk_entries = r->prev;\n"
"}\n"
/* shift-abort-across-nested-dk-entries item 2: a cps->direct call landing
 * (emit_cps_ir.c, cps_reset_landing_open) is wanted only when the caller's
 * chain holds a reset prompt within its entry, and a jump to it delivers the
 * value there. */
"__attribute__((unused)) static int __dk_chain_has_reset(DK *k) {\n"
"    for (; k && k->kind != DKK_DONE; k = k->next)\n"
"        if (k->kind == DKK_PROMPT && k->tag == 1) return 1;\n"
"    return 0;\n"
"}\n"
"__attribute__((unused)) static tur_dkw dk_run(DK *k, tur_dkw v);\n"
"__attribute__((unused)) static tur_dkw __dk_reset_abort_to(DK *k, int64_t w, int skip) {\n"
"    for (; k && k->kind != DKK_DONE; k = k->next)\n"
"        if (k->kind == DKK_PROMPT && k->tag == 1 && skip-- == 0) return dk_run(k->next, (tur_dkw)w);\n"
"    return (tur_dkw)w;\n"
"}\n"
/* direct-shift-outside-lexical-reset-not-abortive: a shift0 runs its receiver
 * with the reset it aborts to removed.  For a direct landing that is a pop;
 * for a call landing whose chain holds another reset prompt past the hidden
 * ones it is one more hidden prompt, so a shift inside the receiver lands on
 * the next reset out on the same chain.  Undone (__dk_reset_unhide) before
 * the shift0 aborts to the landing. */
"__attribute__((unused)) static int __dk_reset_hide(tur_shift_reset_ctx *rs) {\n"
"    if (!rs) return 0;\n"
"    if (rs->dk_chain) {\n"
"        int n = 0;\n"
"        for (DK *k = (DK *)rs->dk_chain; k && k->kind != DKK_DONE; k = k->next)\n"
"            if (k->kind == DKK_PROMPT && k->tag == 1) n++;\n"
"        if (n > rs->dk_skip + 1) { rs->dk_skip++; return 1; }\n"
"    }\n"
"    tur_cur_shift_reset = rs->prev;\n"
"    return 0;\n"
"}\n"
"__attribute__((unused)) static void __dk_reset_unhide(tur_shift_reset_ctx *rs, int hid) {\n"
"    if (!rs) return;\n"
"    if (hid) rs->dk_skip--; else tur_cur_shift_reset = rs;\n"
"}\n"
"__attribute__((unused)) static void __dk_reset_abort(tur_shift_reset_ctx *rs) {\n"
"    rs->pending = 0;\n"
"    for (__dk_entry_rec *r = (__dk_entry_rec *)rs->dk_entries; r; r = r->prev) dk_free(r->root);\n"
"    rs->dk_entries = NULL;\n"
"    g_dk_driver = (tur_jmp_buf *)rs->dk_driver;\n"
"    g_dk_pend_perform = (DKPendPerform *)rs->dk_pend;\n"
"    if (__dk_entry_depth > rs->dk_depth) {\n"
"        __dk_entry_depth = rs->dk_depth;\n"
"        if (__dk_entry_depth == 0) __dk_reap_run(); else __dk_reap_drop_to(rs->dk_reap_mark);\n"
"    }\n"
"    TUR_LONGJMP(rs->buf);\n"
"}\n"
    );
    buf_puts(out,
"static tur_dkw dk_run_impl(DK *k, tur_dkw v, bool root) {\n"
"    while (k) {\n"
"        switch (k->kind) {\n"
"            case DKK_DONE: return v;\n"
"            case DKK_PROMPT: case DKK_HANDLER: {\n"
"                DK *n = k->next;\n"
"                /* A catch prompt reached normally: the thunk returned, so Ok. */\n"
"                if (k->kind == DKK_PROMPT && (k->tag == DK_CATCH_TAG || k->tag == DK_DEAD_CATCH_TAG)) {\n"
"                    v = (tur_dkw)tur_box_ok((int64_t)v);\n"
"                    if (k->catch_reap) __dk_reap_ptr(v);\n"
"                }\n"
"                if (k->copy_last) __dk_copy_last_release(k);\n"
"                k = n; break; }\n"
"            /* cps-body-panic-not-propagated: a frame whose body panicked under a\n"
"             * handler returned by signal; the rest of the chain is the rest of the\n"
"             * program past the panic and must not run.  Its nodes are reap-owned. */\n"
"            case DKK_FRAME: {\n"
"                DK *self = k; tur_dkw senv = k->env;\n"
"                k->unwind = NULL;   /* a run frame fires its own pending defers */\n"
"                v = k->fn(k->env, v);\n"
"                if (tur_panicking) { DKCaught c = __dk_panic_catch(k->next); if (!c.k) return 0; k = c.k; v = c.err; break; }\n"
"                k = k->next;\n"
"                /* The fn is done with its env, so it can follow the node. */\n"
"                if (self->join_once && __dk_join_release_node(self)) __dk_join_release_env(senv);\n"
"                else if (self->copy_last) __dk_copy_last_release(self);\n"
"                break;\n"
"            }\n");
    buf_puts(out,
"            case DKK_RESUME_FRAME:\n"
"                k->unwind = NULL;\n"
"                if (k->join_once) {\n"
"                    DKResumeFrame rf = k->rfn; tur_dkw renv = k->env; DK *rest = k->next;\n"
"                    if (__dk_join_release_node(k)) return rf(renv, v, rest);\n"
"                }\n"
"                if (k->group_end) {\n"
"                    DKResumeFrame rf = k->rfn; tur_dkw renv = k->env; DK *rest = k->next;\n"
"                    if (__dk_group_release(k)) return rf(renv, v, rest);\n"
"                }\n"
"                /* A rest-of-case frame spliced into the chain (dk_resume_into):\n"
"                 * the resumed part has run, so take it back out -- the handler\n"
"                 * group's chain ends at its own frame again -- and free it.  Its\n"
"                 * env goes back from inside the frame function, as a join's. */\n"
"                /* The rest-of-case frame of a dk_resume_into COPY: the copy has\n"
"                 * run up to here.  Uncopied, it is dead: take it off the reap\n"
"                 * list and free it, this frame included (its env goes back from\n"
"                 * the frame function, registered here as a spliced one's is). */\n"
"                if (k->copy_tail) {\n"
"                    DKResumeFrame rf = k->rfn; tur_dkw renv = k->env; DK *rest = k->next;\n"
"                    DK *c = (DK *)k->body_env; k->copy_tail = false; k->body_env = 0;\n"
"                    if (c && !tur_dk_pinned && !__dk_chain_copied(c) && __dk_reap_take(c, 1)) {\n"
"                        DK *p = c; while (p->next != k) p = p->next;\n"
"                        p->borrow_next = true;   /* stop the walk before this frame */\n"
"                        dk_free(c);\n"
"                        if (k->env_owned && renv) __dk_reap_ptr(renv);\n"
"                        free(k);\n"
"                        return rf(renv, v, rest);\n"
"                    }\n"
"                }\n"
"                if (k->splice_into) {\n"
"                    DKResumeFrame rf = k->rfn; tur_dkw renv = k->env; DK *rest = k->next;\n"
"                    DK *prev = (DK *)k->body_env;\n"
"                    if (prev && prev->next == k) prev->next = rest;\n"
"                    k->splice_into = false;\n"
"                    if (k->env_owned && renv) __dk_reap_ptr(renv);   /* the frame fn releases it */\n"
"                    if (!tur_dk_pinned) free(k);\n"
"                    return rf(renv, v, rest);\n"
"                }\n"
"                return k->rfn(k->env, v, k->next);\n"
    );
    buf_puts(out,
"            case DKK_SHIFT:\n"
"            case DKK_SHIFT0: {\n"
"                DK *P = k->next;\n"
"                while (P && !(P->kind == DKK_PROMPT && P->tag == k->tag)\n"
"                         && P->kind != DKK_DONE) P = P->next;\n"
"                bool to_root = (!P || P->kind == DKK_DONE);\n"
"                bool reinstall = (k->kind == DKK_SHIFT);\n"
"                DK *sub = dk_copy_range(k->next, P);\n"
"                DK *tail = reinstall\n"
"                    ? dk_prompt(to_root ? DK_ROOT_TAG : k->tag, dk_done()) : dk_done();\n"
"                sub = dk_append(sub, tail);\n"
"                /* A shift0 with no prompt on this chain removes the landing\n"
"                 * it will abort to for its body, as a direct shift0 does. */\n"
"                tur_shift_reset_ctx *__hrs = (to_root && !reinstall) ? tur_cur_shift_reset : NULL;\n"
"                int __hid = __dk_reset_hide(__hrs);\n"
"                tur_dkw bodyval = k->body(k->body_env, sub);\n"
"                __dk_reset_unhide(__hrs, __hid);\n"
"                dk_free(sub);\n"
"                if (tur_panicking) {\n"
"                    /* The shift body ran at the prompt, outside the part it cut off. */\n"
"                    __dk_catch_kill(k->next, to_root ? NULL : P);\n"
"                    DKCaught c = __dk_panic_catch(k->next); if (!c.k) return bodyval; k = c.k; v = c.err; break;\n"
"                }\n"
"                if (to_root && k->tag != DK_ROOT_TAG) {\n"
"                    /* No prompt on this chain: the reset is a direct landing,\n"
"                     * or there is none (the interpreter's error). */\n"
"                    if (tur_cur_shift_reset) {\n"
"                        int64_t w = (int64_t)bodyval;\n"
"                        memcpy(&tur_cur_shift_reset->result, &w, sizeof w);\n"
"                        tur_cur_shift_reset->pending = 1;\n"
"                        return bodyval;\n"
"                    }\n"
"                    tur_panic(\"shift used outside of any reset boundary\");\n"
"                }\n"
"                if (to_root) return bodyval;\n"
"                k = P->next; v = bodyval; break;\n"
"            }\n"
"        }\n"
"    }\n"
"    (void)root; return v;\n"
"}\n"
"static tur_dkw dk_run(DK *k, tur_dkw v)      { return dk_run_impl(k, v, false); }\n"
"static tur_dkw dk_run_root(DK *k, tur_dkw v) { return dk_run_impl(k, v, true); }\n");
    buf_puts(out,
"/* Forward decl of the bounded driver (defined with the E7 runtime below):\n"
" * dk_invoke consults g_dk_driver (defined with the reap registry above) to\n"
" * know whether running the invoked chain might tail-resume out. */\n"
"static tur_dkw __dk_drive_bounded(DK *first, tur_dkw firstv);\n"
/* cps-cell-promoted-mut-shared-across-multishot-resumes: give the copy `c`
 * (up to `stop`) cells of its own.  Each masked env word names a cell made by
 * __dk_cell_new, whose header says how many bytes it holds; the first frame of
 * the copy to name a cell allocates its replacement,
 * holding the value the cell has now (what the `perform` left: the originals
 * never run once copied), and every later frame of the same copy naming that
 * cell gets the same replacement.  A frame's env is shared with the frame it
 * was copied from, so it is duplicated first (env_owned: freed with the copy).
 * The new cells are reaped like the originals. */
"__attribute__((unused)) static void __dk_cells_fresh(DK *c, const DK *stop) {\n"
"    void *from[32], *to[32]; int nm = 0;\n"
"    for (DK *p = c; p && p != stop; p = p->next) {\n"
"        if (!p->cell_mask || !p->env || !p->env_size) continue;\n"
"        if (!p->env_owned) { p->env = __dk_env_dup(p->env, p->env_size); p->env_owned = true; }\n"
"        void **w = (void **)(intptr_t)p->env;\n"
"        for (int i = 0; i < 32; i++) {\n"
"            if (!(p->cell_mask & (1u << i)) || (size_t)(i + 1) * sizeof(void *) > p->env_size) continue;\n"
"            void *old = w[i], *nw = NULL;\n"
"            if (!old) continue;\n"
"            for (int j = 0; j < nm; j++) if (from[j] == old) { nw = to[j]; break; }\n"
"            if (!nw) {\n"
"                if (nm >= 32) continue;   /* table full: this cell stays shared */\n"
"                size_t sz = ((const size_t *)old)[-2];\n"
"                nw = __dk_cell_new(sz); memcpy(nw, old, sz);\n"
"                from[nm] = old; to[nm] = nw; nm++;\n"
"            }\n"
"            w[i] = nw;\n"
"        }\n"
"    }\n"
"}\n"
"static tur_dkw dk_invoke(DK *sub, tur_dkw w) {\n"
"    DK *c = dk_copy_range(sub, NULL);\n"
"    __dk_cells_fresh(c, NULL);\n"
"    /* A tail-resume inside the invoked chain longjmps to whichever landing\n"
"     * g_dk_driver names.  That landing must be THIS ONE, not the program entry:\n"
"     * dk_invoke is how a NON-tail `resume` runs, so its caller is a handler case\n"
"     * with more clause left to run (`(+ (resume k 1) (resume k 10))`).  Letting\n"
"     * the yield escape to the entry driver unwinds the case, delivering the\n"
"     * first resume's value as the whole handle's value and discarding the rest\n"
"     * -- a silent wrong answer, `2` where the answer is `22`.  See\n"
"     * docs/archive/cps-multishot-nontail-resume-inner-handle-drops-clause-rest.md.\n"
"     *\n"
"     * So install a landing scoped to this invoke and run the trampoline there.\n"
"     * The E7 fast path is untouched -- a tail resume reached without an\n"
"     * intervening dk_invoke still yields all the way to the entry driver, so\n"
"     * deep effectful recursion stays flat.\n"
"     *\n"
"     * `c` is reaped rather than freed on every path in the bounded loop: a\n"
"     * chain resumed in place may still run through it (the reason\n"
"     * __dk_drive_after stopped eagerly freeing a yielded chain -- see\n"
"     * docs/archive/effect-rec-nested-handler-nonterminates.md), and reaping only\n"
"     * ever defers a free to the outermost boundary, never double-frees.\n"
"     * With no driver a longjmp is impossible -- free eagerly as before. */\n"
"    if (g_dk_driver) return __dk_drive_bounded(c, w);\n"
"    tur_dkw r = dk_run_impl(c, w, false);\n"
"    dk_free(c); return r;\n"
"}\n");
    /* discontinue-plan: (discontinue k payload) resumes `sub` by raising the
     * payload at k's perform.  The panic is staged as an emitted panic site
     * stages it (a cstr payload reads as the message, as `panic`'s does; any
     * other is a panic-with payload).  When `sub` is the continuation of the
     * case running now (the innermost pending perform), the perform's ORIGINAL
     * frames are the body's: the ones up to a catch prompt that takes the panic
     * fire their pending defers, innermost first, as a panic there would.  If
     * that prompt is inside the body, the body goes on past it with Err -- run
     * from a copy of `sub`, as dk_invoke runs a resume, so its value comes back
     * to the case -- and `sub` counts as copied, so dk_perform does not abandon
     * the originals again.  Otherwise this returns with the panic still raised,
     * and the case re-raises it at the discontinue (its panic check), where
     * dk_perform's case-panicked path takes it on from the handle.  With
     * nothing above to see the signal (no catch-unwind, no root unwind: another
     * thread), it ends here, as an uncaught panic does. */
    buf_printf(out,
"__attribute__((unused)) static tur_dkw __dk_discontinue(DK *sub, int ptype, tur_dkw payload, const char *file, int line) {\n"
"    sub->consumed = 1;\n"
"    if (tur_panic_in_progress) { tur_panic_root_print(); fprintf(stderr, \"double panic: aborting\\n\"); abort(); }\n"
"    tur_panic_payload *p = ptype == %d\n"
"        ? panic_payload_new(ptype, payload ? strdup((const char *)payload) : NULL, file, line, 1)\n"
"        : panic_payload_new(ptype, (void *)payload, file, line, 0);\n"
"    if (!tur_handler_chain && !tur_root_unwind) {\n"
"        if (p->owns_value) fprintf(stderr, \"panic at %%s:%%d: %%s\\n\", file, line, p->value ? (const char *)p->value : \"(no message)\");\n"
"        else fprintf(stderr, \"panic at %%s:%%d\\n\", file, line);\n"
"        fflush(NULL); abort();\n"
"    }\n"
"    tur_panic_in_progress = 1; global_panic_payload = p; tur_panicking = 1;\n"
"    DKPendPerform *pp = g_dk_pend_perform;\n"
"    if (!pp || pp->sub != sub) return 0;\n"
"    size_t n = 0; DK *o = pp->k;\n"
"    for (; o && o != pp->H; o = o->next, n++) {\n"
"        if (__dk_catch_takes(o)) break;\n"
"        if (o->unwind) { void (*u)(tur_dkw) = o->unwind; o->unwind = NULL; u(o->env); }\n"
"        if (o->kind == DKK_DONE) return 0;\n"
"    }\n"
"    if (!o || o == pp->H || !__dk_catch_takes(o)) return 0;\n"
"    DK *cs = sub; for (size_t i = 0; i < n && cs; i++) cs = cs->next;\n"
"    if (!cs || cs->kind != DKK_PROMPT || cs->tag != DK_CATCH_TAG) return 0;\n"
"    tur_panicking = 0; tur_panic_in_progress = 0; global_panic_payload = NULL;\n"
"    tur_dkw err = (tur_dkw)tur_box_err((int64_t)(intptr_t)p);\n"
"    if (cs->catch_reap) {\n"
"        __dk_reap_ptr(err);\n"
"        if (p->owns_value && p->value) __dk_reap_ptr((tur_dkw)p->value);\n"
"        __dk_reap_ptr((tur_dkw)p);\n"
"    }\n"
"    if (sub->ncopy != 255) sub->ncopy++;\n"
"    DK *c = dk_copy_range(cs->next, NULL);\n"
"    if (g_dk_driver) return __dk_drive_bounded(c, err);\n"
"    tur_dkw r = dk_run_impl(c, err, false);\n"
"    dk_free(c); return r;\n"
"}\n", (int)TY_CSTR);
    /* effect-nontail-resume-under-outer-handler-splits-the-capture: dk_invoke
     * runs a resume on the C stack and hands its value back, so whatever the
     * case does after it -- and the handle's continuation after that -- is not
     * on the chain while the resumed part runs.  An outer handler's capture
     * taken there stopped at the end of the copy: a non-tail outer case printed
     * 11060 for 2060, an abortive one 1420 for 42.  A case that resumes its own
     * `k` in its own body (emit_resume) instead resumes INTO the chain: the
     * copy of `sub` up to its `resume_cut`, then `tail` -- a resume-frame for
     * the rest of the case whose next is the handle's real continuation, or,
     * for a tail resume, that continuation itself (`borrow`).  The case
     * delivers its own value (case_delivers), so nothing runs after it --
     * which is what lets the resume yield the chain to the trampoline driver
     * (as a tail resume does, dk_tail_resume) instead of running it nested: a
     * loop of non-tail resumes then takes no C stack per turn for the turns
     * themselves.  The chain is registered for the boundary reap BEFORE it
     * runs, whoever runs it, and marked so the driver neither frees nor keeps
     * it: registered after (by the driver, on a later yield) it sat above
     * what its run registered and kept the last-entry hand-backs
     * (__dk_join_release_node, __dk_group_release) from taking them -- 12%
     * more peak on a loop opening a handle a turn. */
    buf_puts(out,
"__attribute__((unused))\n"
"static tur_dkw dk_resume_into(DK *sub, tur_dkw v, DK *tail, int borrow) {\n"
/* effect-nontail-resume-copies-held-until-outer-entry: `sub` is the ORIGINAL
 * chain (dk_perform's resume_once branch).  Splice `tail` -- the rest of the
 * case, whose next is the handle's real continuation `ge` -- in after H's
 * group, the node whose next is `ge`, and run the chain in place from its
 * head.  While spliced, the group's own free walks through `tail` into `ge`
 * (borrow_next off), so a chain abandoned before `tail` runs frees it with
 * the group; dk_run_impl unsplices and frees it when it runs.  A tail resume
 * (`borrow`: `tail` IS `ge`) splices nothing.  Yielded to the driver like a
 * tail resume; its nodes have their own owners (inplace_head). */
"    if (sub->resume_inplace) {\n"
"        DK *k = sub; k->resume_inplace = false;\n"
"        DK *H = (DK *)k->body_env; k->body_env = 0;\n"
"        DK *ge = borrow ? tail : tail->next, *p = k;\n"
"        while (p && p->next != ge && p->kind != DKK_DONE) p = p->next;\n"
"        if (p && p->next == ge) {   /* the original case continuation: the chain continues into it */\n"
"            if (!borrow) { p->next = tail; tail->body_env = (tur_dkw)p; tail->splice_into = true; tail->borrow_next = false; }\n"
"            k->inplace_head = true;\n"
"        } else {\n"
"            /* The resume is made from a COPY of the case's continuation (an\n"
"             * enclosing non-tail case captured across it, resume_once_dyn): its\n"
"             * rest is the copy's, not the chain's, so the resumed part is copied\n"
"             * once -- the perform's frames and H's group -- and continues into\n"
"             * `tail`.  The originals never run; the copy is reap-owned. */\n"
"            DK *c = dk_append(dk_copy_range(k, H), dk_copy_range(H, dk_case_enclosing_real(H)));\n"
"            DK *last = c; while (last->next) last = last->next;\n"
"            last->next = tail; last->borrow_next = borrow != 0;\n"
"            __dk_reap_keep(c); c->inplace_head = true; k = c;\n"
"        }\n"
"        if (g_dk_driver) { g_dk_resume_chain = k; g_dk_resume_val = v; TUR_LONGJMP(*g_dk_driver); }\n"
"        return dk_run(k, v);\n"
"    }\n"
"    const DK *cut = sub;\n"
"    while (cut && !cut->resume_cut) cut = cut->next;\n"
"    DK *c = cut && cut != sub ? dk_copy_range(sub, cut) : NULL;\n"
"    if (c) __dk_cells_fresh(c, NULL);\n"
"    if (!c) {   /* not dk_perform's sub: resume it on the C stack */\n"
"        if (!borrow) __dk_reap_keep(tail);   /* one node (borrow_next); frees an owned env */\n"
"        return dk_run(tail, dk_invoke(sub, v));\n"
"    }\n"
"    DK *last = c;\n"
"    while (last->next) last = last->next;\n"
"    last->next = tail; last->borrow_next = borrow != 0;\n"
"    __dk_reap_keep(c);\n"
"    /* Fix direction 2: when `tail` (the rest of the case, owned by `c`) runs,\n"
"     * every node of `c` before it has run or been left behind by a capture;\n"
"     * dk_run_impl hands `c` back then if nothing copied it (copy_tail: the\n"
"     * copy's head in body_env, unused on a resume-frame).  A borrowed tail is\n"
"     * the handle's own frame and is not marked. */\n"
"    if (!borrow) { tail->copy_tail = true; tail->body_env = (tur_dkw)c; }\n"
"    else if (last->kind != DKK_SHIFT && last->kind != DKK_SHIFT0) { last->copy_last = true; last->body_env = (tur_dkw)c; }\n"
"    if (g_dk_driver) {   /* nothing is left to do here: let the driver run it */\n"
"        /* The case's last use of `sub` (k_last), every use a copy\n"
"         * (k_copied_only), and the yield below leaves dk_perform's frame --\n"
"         * the one reader of `sub` after the case -- so it is dead now. */\n"
"        if (sub->k_last && sub->k_copied_only && !tur_dk_pinned && __dk_reap_take(sub, 1)) dk_free(sub);\n"
"        c->inplace_head = true;   /* owned by the reap entry above, not the driver */\n"
"        g_dk_resume_chain = c; g_dk_resume_val = v;\n"
"        TUR_LONGJMP(*g_dk_driver);\n"
"    }\n"
"    return dk_run(c, v);\n"
"}\n");
    buf_puts(out,
"/* ---- E7: trampolined tail-resume (cps-tramp-resume) -------------------- *\n"
" * A tail-resume handler does not resume inline (which nests ~160 B of C stack\n"
" * per resumed perform -> O(N)); instead dk_perform yields the resumed chain to\n"
" * the entry driver, which re-enters it from the top.  The resumed chain runs on\n"
" * past the handle -- the original chain (in place) or a copy of all of it --\n"
" * so nothing is left to deliver once it settles.  (It used to stop at the\n"
" * handle, with the handle's continuation queued on a meta-stack: see\n"
" * docs/archive/effect-copy-path-tail-resume-delivers-out-of-order.md.)  The\n"
" * driver landing and the resume chain and value are per-thread, with the reap\n"
" * registry above. */\n"
"/* tail-resume: yield the resumed chain to the driver (never returns).  With no\n"
" * active driver (dk_perform did NOT take its tail-resume yield branch), fall\n"
" * back to the inline dk_invoke resume -- byte-identical to the non-trampolined\n"
" * path, keeping the two sides consistent. */\n"
"static tur_dkw dk_tail_resume(DK *sub, tur_dkw v) {\n"
"    if (!g_dk_driver) return dk_invoke(sub, v);\n"
"    g_dk_resume_chain = sub; g_dk_resume_val = v;\n"
"    TUR_LONGJMP(*g_dk_driver);\n"
"    return 0; /* unreachable */\n"
"}\n"
"");
    /* cps-self-call-through-join-grows-the-stack: a cps->cps tail call that
     * hands on `__kont` -- `return g__cps(args, __kont)` -- is a C call, and
     * constant-stack only when the C compiler makes it a sibling call (gcc at
     * -O2, not at -O0 or -Og).  The self backedge and the fused groups cover a
     * call in a function's OWN main body; a call from a lifted join (the
     * continuation of a callback whose result feeds the next step: `sum-to`
     * -> f -> dk_run -> sum-to_j0 -> sum-to`) is a different C function, and
     * every link of that cycle is a C call.  At -O0 a ten-million-step loop
     * overflowed the stack.
     *
     * The emitter guards each such call with __dk_tail_deep(): how far the C
     * stack has grown below the trampoline driver's landing.  The driver's
     * `tur_jmp_buf` is a local of the landing frame, so `g_dk_driver` IS an
     * address on that frame, and no new per-thread state is needed.  While
     * the stack is flat (every tail call a sibling call) the test is two
     * loads and a compare and the call is made as before.  Once the growth
     * passes TUR_DK_BOUNCE_DEPTH the site packs its arguments into a heap
     * env, wraps a thunk that makes the call in a resume-frame whose `next`
     * is `__kont`, and yields that node to the driver exactly as a tail
     * resume does (dk_tail_resume): the longjmp pops every frame of the
     * cycle, the driver runs the node, dk_run_impl's DKK_RESUME_FRAME arm
     * tail-calls the thunk, and the thunk frees both and makes the call from
     * a flat stack.  Only pass-through frames lie between a driver landing
     * and a CPS body or resume-frame helper -- the invariant dk_tail_resume
     * already relies on: a `__kont`-threading call exists only in a main
     * body or an LH_RESUME_CONT helper (handler cases and shift bodies have
     * no `__kont`), and every consumer of a dk_run result (an entry wrapper,
     * dk_invoke, an async resume) installs a landing of its own.
     *
     * `inplace_head` keeps the driver from freeing or keeping the node: it is
     * owned by the thunk, which frees it once it has read the arguments out.
     * The threshold is small against the smallest stack a CPS loop can run on
     * (a 1 MiB fiber), and large against a step (~200-300 B at -O0), so a
     * bounce happens once per few hundred steps there and never on a flat
     * stack.  Overridable with -DTUR_DK_BOUNCE_DEPTH=<bytes>. */
    buf_puts(out,
"#ifndef TUR_DK_BOUNCE_DEPTH\n"
"#define TUR_DK_BOUNCE_DEPTH (64u * 1024u)\n"
"#endif\n"
"__attribute__((unused)) static bool __dk_tail_deep(void) {\n"
"    uintptr_t d = (uintptr_t)g_dk_driver;\n"
"    if (!d) return false;\n"
"#if defined(__GNUC__) || defined(__clang__)\n"
"    uintptr_t h = (uintptr_t)__builtin_frame_address(0);\n"
"#else\n"
"    char probe; uintptr_t h = (uintptr_t)&probe;\n"
"#endif\n"
"    return (d > h ? d - h : h - d) > (uintptr_t)TUR_DK_BOUNCE_DEPTH;\n"
"}\n"
"__attribute__((unused)) static tur_dkw __dk_bounce(DK *n) {\n"
"    n->inplace_head = true;   /* the thunk owns it, not the driver */\n"
"    g_dk_resume_chain = n; g_dk_resume_val = 0;\n"
"    TUR_LONGJMP(*g_dk_driver);\n"
"    return 0; /* unreachable */\n"
"}\n"
"");
    buf_puts(out,
"/* Run `first` to completion, absorbing any tail-resume yields it makes, and\n"
" * return its value.  Same trampoline as __dk_drive_after but SCOPED: it\n"
" * restores the previous landing on the way out, so a nested run cannot steal\n"
" * an outer level's yields.  dk_invoke uses it to keep a non-tail resume's\n"
" * tail-resume from unwinding the handler case that called it.\n"
" *\n"
" * Locals are re-read from the resume globals at the top of each iteration (and\n"
" * setjmp is re-armed there) rather than carried across the longjmp, which is\n"
" * what makes them well-defined on the yield path -- the same structure\n"
" * __dk_drive_after uses.  A panic signalled out of the chain returns like a\n"
" * value (cps-body-panic-not-propagated): the wrapper's caller sees the flag. */\n"
"static tur_dkw __dk_drive_bounded(DK *first, tur_dkw firstv) {\n"
"    tur_jmp_buf jb; tur_jmp_buf *saved = g_dk_driver; DKPendPerform *savedpp = g_dk_pend_perform;\n"
"    g_dk_driver = &jb;\n"
"    g_dk_resume_chain = first; g_dk_resume_val = firstv;\n"
"    tur_dkw r;\n"
"    /* `first` -- dk_invoke's copy -- is registered before it runs, so an\n"
"     * escape that longjmps over this frame still leaves it owned, and taken\n"
"     * back below once every run through it is over. */\n"
"    bool first_kept = !(first && first->inplace_head);\n"
"    if (first_kept) __dk_reap_keep(first);\n"
"    for (;;) {\n"
"        DK *ch = g_dk_resume_chain; tur_dkw rv = g_dk_resume_val;\n"
"        bool own = !(ch && ch->inplace_head) && ch != first;   /* an in-place chain has its own owners */\n"
"        if (TUR_SETJMP(jb) == 0) {\n"
"            r = dk_run_impl(ch, rv, false);\n"
"            if (own) __dk_reap_keep(ch);\n"
"            break;\n"
"        }\n"
"        g_dk_pend_perform = savedpp;   /* the yield discarded every record above this landing */\n"
"        if (own) __dk_reap_keep(ch);   /* a chain resumed in place may run through it */\n"
"    }\n"
"    g_dk_driver = saved;\n");
    buf_puts(out,
"    /* effect-nontail-resume-copies-held-until-outer-entry, fix direction 2:\n"
"     * every run through `first` is over -- a chain yielded from inside it ran\n"
"     * in this loop -- so when nothing copied any of its nodes (no capture,\n"
"     * store or park shares its envs or will run it) it is dead now, not at\n"
"     * the outermost entry.  What else points into it holds it borrowed (a\n"
"     * handle's continuation frame, a join) and never follows the link. */\n"
"    if (first_kept && !tur_dk_pinned && !__dk_chain_copied(first) && __dk_reap_take(first, 1)) dk_free(first);\n"
"    return r;\n"
"}\n"
"/* Run the trampoline to completion after a tail-resume longjmp landed in the\n"
" * entry wrapper. Owns its own jmp_buf so further yields land here. */\n"
"static tur_dkw __dk_drive_after(void) {\n"
"    tur_jmp_buf jb; g_dk_driver = &jb; DKPendPerform *savedpp = g_dk_pend_perform;\n"
"    for (;;) {\n"
"        DK *ch = g_dk_resume_chain; tur_dkw rv = g_dk_resume_val;\n"
"        bool own = !(ch && ch->inplace_head);   /* an in-place chain has its own owners */\n"
"        if (TUR_SETJMP(jb) == 0) {\n"
"            tur_dkw r = dk_run_impl(ch, rv, false);\n"
"            if (own) dk_free(ch);\n"
"            return r;\n"
"        }\n"
"        /* Yielded mid-run: `ch` tail-resumed again from deep inside its own\n"
"         * execution.  The chain it yielded may still run through `ch` -- a\n"
"         * perform resumed in place (dk_handler_tail_inplace) hands back the\n"
"         * original chain, whose tail is `ch`'s -- so eagerly freeing it here is\n"
"         * a use-after-free (an inner `perform` under an outer handler resumed\n"
"         * across it -> dk_run_impl walks freed nodes and spins forever).  Hand\n"
"         * `ch` a boundary owner instead -- the same treatment dk_invoke gives a\n"
"         * chain that may tail-resume out -- so it is freed exactly once at the\n"
"         * outermost entry (__dk_reap_run).  See\n"
"         * docs/archive/effect-rec-nested-handler-nonterminates.md. */\n"
"        g_dk_pend_perform = savedpp;   /* the yield discarded every record above this landing */\n"
"        if (own) __dk_reap_keep(ch);   /* was dk_free(ch): premature under nesting */\n"
"    }\n"
"}\n");
    buf_puts(out,
"/* Effect re-opening: the handler node whose case is currently running, set just\n"
" * before dk_perform calls the case.  A re-opening case reads it (into a local, at\n"
" * entry, before any interior perform can overwrite it) to recover its real\n"
" * enclosing chain via dk_case_enclosing_real. */\n"
"static const DK *g_dk_case_reopen_hnode = NULL;\n"
/* fn-value-call-cps-frames-held-until-outer-entry, effect half: the in-place
 * branch.  A deep handler whose case resumes `k` once, in tail position, and
 * uses it for nothing else (dk_handler_tail_inplace) is handed the ORIGINAL
 * chain from the perform rather than a copy of it.  The original IS that
 * continuation: the frames up to H, H's group still installed (a deep handler
 * stays), and then the handle's own continuation and the rest of the program.
 * Run uncopied, the perform's frame and the joins under it are handed back as
 * they run (dk_frame_join), and the trampoline neither frees nor keeps the
 * chain (`inplace_head`): its nodes already have owners. */
/* The performs an abortive case abandoned along with itself.  `ck..cH` is the
 * dead chain just fired.  The record below it on the list is the perform whose
 * case (dynamically) performed this one; that case is dead exactly when the
 * dead chain passes through the first node beyond its handler group
 * (dk_case_enclosing_real), which is where a re-opening case's continuation
 * frames lead -- a perform handled INSIDE the case (a nested handle in its
 * body, a resumed copy's marker) never reaches that node, and the case goes
 * on.  A dead case whose `sub` was copied stops the walk: its continuation
 * lives on in the copy, and so may everything beneath it. */
"static void __dk_abort_pending(DK *ck, const DK *cH, DKPendPerform *p) {\n"
"    for (; p; p = p->up) {\n"
"        const DK *E = dk_case_enclosing_real(p->H);\n"
"        bool on = false;\n"
"        for (const DK *n = ck; n && n != cH; n = n->next) { if (n == E) { on = true; break; } if (n->kind == DKK_DONE) break; }\n"
"        if (!on || __dk_pp_kept(p)) break;\n"
"        __dk_abort_abandon(p->k, p->H);\n"
"        if (tur_panicking) break;\n"
"        ck = p->k; cH = p->H;\n"
"    }\n"
"}\n"
/* An escape (call/ec) is about to land: every record above `to` belongs to a
 * dk_perform whose C frame the longjmp will discard -- its case will not
 * return, so its continuation is dead unless the case copied it.  Fire those,
 * innermost first, and cut the list back.  Called from tur_escape_resume
 * BEFORE the jump (through the landing's `abandon` hook), never from the
 * landing: the records are on the frames being abandoned. */
"__attribute__((unused)) static void __dk_escape_abandon(void *to_) {\n"
"    DKPendPerform *to = (DKPendPerform *)to_;\n"
"    for (DKPendPerform *p = g_dk_pend_perform; p && p != to; p = p->up)\n"
"        if (!__dk_pp_kept(p)) __dk_abort_abandon(p->k, p->H);\n"
"    g_dk_pend_perform = to;\n"
"}\n"
"static tur_dkw dk_perform(int tag, const char *name, tur_dkw arg, DK *k) {\n"
"    DK *H = k;\n"
"    while (H && !(H->kind == DKK_HANDLER && H->tag == tag) && H->kind != DKK_DONE) H = H->next;\n"
"    if (!H || H->kind == DKK_DONE) { fflush(stdout); fprintf(stderr, \"tur: unhandled effect: %s (tag %d)\\n\", name ? name : \"?\", tag); abort(); }\n"
"    if (H->tail_inplace && H->tail_resume && !H->shallow && g_dk_driver) {\n"
"        k->inplace_head = true;\n"
"        g_dk_case_reopen_hnode = H;\n"
"        { tur_dkw r0 = H->handler(H->handler_env, arg, k);  /* ends in dk_tail_resume -> longjmp */\n"
"          if (tur_panicking) { DKCaught pc = __dk_case_panicked(k, H); if (pc.k) return dk_run(pc.k, pc.err); }\n"
"          return r0; }\n"
"    }\n");
    /* effect-copy-path-tail-resume-delivers-out-of-order: the copy branch.  A
     * deep tail-resume case that may keep `k` gets a COPY of the whole chain --
     * the frames up to H, H's group (a deep handler stays), and then the
     * handle's continuation and the rest of the program -- the in-place
     * branch's continuation, copied.  It used to get the copy only up to H's
     * group, ended by marker copies of the enclosing handlers, with the rest
     * (H->next) queued on a meta-stack to run once the copy settled.  An
     * enclosing handler's capture taken inside the copy then stopped at its
     * marker and left the handle's continuation out: a non-tail outer case got
     * its resume's value before `(* 10 _)` had run (10060 for 1060), and an
     * abortive one had its value run through it afterwards (420 for 42) --
     * tests/fixtures/effect-tail-resume-copy-under-outer.  The queued delivery
     * was a copy of the rest too, so this costs what it did. */
    buf_puts(out,
"    if (H->tail_resume && !H->shallow && g_dk_driver) {\n"
"        DK *sub = dk_copy_range(k, NULL);\n"
"        g_dk_case_reopen_hnode = H;  /* re-opening: case reads its enclosing markers */\n"
"        { tur_dkw r0 = H->handler(H->handler_env, arg, sub);  /* ends in dk_tail_resume -> longjmp */\n"
"          if (tur_panicking) { DKCaught pc = __dk_case_panicked(k, H); if (pc.k) return dk_run(pc.k, pc.err); }\n"
"          return r0; }\n"
"    }\n"
    /* effect-nontail-resume-copies-held-until-outer-entry: the in-place branch
     * for a NON-tail resume.  A deep case that resumes `k` at most once, in
     * its own straight-line (or branching) body, with nothing before the
     * resume that could put a frame of the case on the chain
     * (dk_case_resumes_once) is handed the ORIGINAL chain, as a tail in-place
     * case is: its one resume (dk_resume_into) splices the rest of the case in
     * after H's group and yields the chain to the driver, so the perform's
     * frames and the joins under them run uncopied and are handed back as they
     * run, the handler group when its continuation frame runs
     * (__dk_group_release), and the spliced frame when it runs.  It used to
     * get a copy (`sub`) and resume a copy of that (dk_resume_into's `c`), both
     * kept until the outermost entry returned.  A case that answers without
     * resuming returns here, and its k..H are dead, as on the copy path.  The
     * driver is required (the resume must be able to leave this frame), and
     * nothing pinned (r7rs call/cc keeps every node where it is). */
"    if ((H->resume_once || (H->resume_once_dyn && __dk_ss_after(dk_case_enclosing_real(H))))\n"
"        && !H->shallow && g_dk_driver && !tur_dk_pinned) {\n"
"        k->resume_inplace = true; k->body_env = (tur_dkw)H;   /* body_env: unused on a frame or handler */\n"
"        g_dk_case_reopen_hnode = H;\n"
"        DKPendPerform pp = { k, H, NULL, g_dk_pend_perform }; g_dk_pend_perform = &pp;\n"
"        tur_dkw r0 = H->handler(H->handler_env, arg, k);   /* a resume ends in dk_resume_into -> longjmp */\n"
"        g_dk_pend_perform = pp.up;\n"
"        k->resume_inplace = false; k->body_env = 0;\n"
"        if (tur_panicking) { DKCaught pc = __dk_case_panicked(k, H); if (pc.k) return dk_run(pc.k, pc.err); return r0; }\n"
"        __dk_abort_abandon(k, H);   /* answered without resuming: k..H never run */\n"
"        if (!tur_panicking) __dk_abort_pending(k, H, pp.up);\n"
"        if (tur_panicking) { DKCaught pc = __dk_panic_catch(H); if (pc.k) return dk_run(pc.k, pc.err); return r0; }\n"
"        return r0;   /* case_delivers: it delivered through the real chain */\n"
"    }\n"
"    DK *sub = dk_copy_range(k, H);\n");
    buf_puts(out,
"    DK *tail, *encl;\n"
"    if (H->shallow) {\n"
"        tail = encl = H->resume_into ? dk_done() : dk_copy_enclosing_handlers(H->next);\n"
"    } else {\n"
"        /* Deep: re-install H AND its consecutive SIBLING handlers -- the rest of\n"
"         * this handle's dk_handler group (a multi-effect handle emits one\n"
"         * dk_handler node per case, chained: HANDLER(A)->HANDLER(B)->cont-frame).\n"
"         * dk_copy_range(k,H) already copied the siblings BEFORE H; the siblings\n"
"         * AFTER H live in H->next and would otherwise be lost, so a re-perform of\n"
"         * a sibling effect (e.g. perform B in the continuation resumed by the A\n"
"         * case) escaped -> `unhandled effect`.  Re-install the maximal run of\n"
"         * DKK_HANDLER nodes starting at H (it ends at the first non-handler node,\n"
"         * the handle's continuation frame), so the full group is present in the\n"
"         * resumed sub-continuation.  A single-case handle copies just H (identical\n"
"         * to the old dk_handler(tag,...) re-install). */\n"
"        const DK *ge = H;\n");
    /* Same sibling-group boundary fix as dk_case_enclosing_real: skip only H's
     * own hgroup, so a prior re-install that flattened an enclosing handle
     * adjacent to H does not fold it into H's re-installed group. */
    buf_puts(out,
"        while (ge && ge->kind == DKK_HANDLER && ge->hgroup == H->hgroup) ge = ge->next;\n");
    buf_puts(out,
"        /* Terminate the re-installed group with the ENCLOSING handler markers, not\n"
"         * dk_done(): a deep handler leaves the outer handlers in place, so an\n"
"         * effect the group does NOT handle, performed in the resumed continuation,\n"
"         * propagates outward (e.g. inner handles Write, its body also performs Log\n"
"         * which must reach the enclosing Log handler).  dk_done() cut that off ->\n"
"         * `unhandled effect`.  dk_copy_enclosing_handlers(ge) copies the outer\n"
"         * HANDLER markers past this handle's continuation frame; with no enclosing\n"
"         * handler it is [done], i.e. unchanged from before. */\n"
"        encl = H->resume_into ? dk_done() : dk_copy_enclosing_handlers(ge);\n"
"        tail = dk_append(dk_copy_range(H, ge), encl);\n"
"    }\n"
"    encl->resume_cut = true;   /* dk_resume_into: the resumed part ends here */\n"
"    sub = dk_append(sub, tail);\n");
    buf_puts(out,
"    g_dk_case_reopen_hnode = H;  /* re-opening: case reads its enclosing markers */\n");
    buf_puts(out,
"    /* A non-tail deep case that RE-OPENS an outer effect ends its body in that\n"
"     * interior perform; if the outer effect is tail-resumed, dk_tail_resume\n"
"     * longjmps to the entry driver and this dk_perform frame is unwound -- so the\n"
"     * `dk_free(sub)` below never runs and `sub` leaks once per re-opened perform\n"
"     * (O(N), docs/archive/cps-reopen-perform-onode-leak.md).  Give `sub` an owner\n"
"     * that survives the longjmp: register it for a boundary dk_free at the\n"
"     * outermost entry (__dk_reap_run), mirroring how every other per-perform node\n"
"     * on this path is owned.  This is safe against double-free -- only a TAIL case\n"
"     * hands its `sub` to the driver (the E7 branch above, which the driver frees),\n"
"     * and a case body only ever reaps COPIES of `subk`, never `subk`/`sub` itself\n"
"     * -- so reaping is `sub`'s sole disposal on both the return and longjmp paths.\n"
"     * We reap BEFORE the handler call so a longjmp cannot skip the registration. */\n"
"    __dk_reap_keep(sub);\n"
/* ...and only when nothing outward of the handle is multi-shot (`ss`): a
 * resume in a lifted frame of the case (the continuation of a perform, the
 * rest after an earlier resume) is the case's last use of `sub` on paper,
 * but an enclosing ^multishot handler can run that frame again (measured:
 * a use-after-free in the second run). */
"    sub->k_copied_only = H->k_copied_only && __dk_ss_after(dk_case_enclosing_real(H));\n"
"    /* Read before the case runs: a case can run the handle's continuation\n"
"     * frame itself, which hands the handler group -- H -- back\n"
"     * (__dk_group_release). */\n"
"    bool H_delivers = H->case_delivers; DK *H_next = H->next; bool H_kcopy = H->k_copied_only;\n"
"    DKPendPerform pp = { k, H, sub, g_dk_pend_perform }; g_dk_pend_perform = &pp;\n"
"    tur_dkw r = H->handler(H->handler_env, arg, sub);\n"
"    g_dk_pend_perform = pp.up;\n"
"    if (tur_panicking) {   /* the case panicked: the perform's chain never runs */\n"
"        DKCaught pc = __dk_case_panicked(k, H); if (pc.k) return dk_run(pc.k, pc.err); return r;\n"
"    }\n"
/* cps-defer-skipped-on-abortive-effect: the case returned without resuming
 * or keeping `sub` (no copy was ever taken of it), so the perform's original
 * frames up to H are abandoned for good: run the defers pending in them now,
 * before the handle's continuation runs.  A case that resumed (dk_invoke /
 * dk_resume_into copy `sub`), stored `k` (emit_letraw's copy-on-store) or
 * wrapped it for a shift receiver (dk_copy_range(subk)) leaves ncopy > 0 and
 * is not touched: its copies run their own defers when (if) they run.  A
 * deferred body that panics surfaces as a panic of the perform. */
"    if (!sub->ncopy) {\n"
"        __dk_abort_abandon(k, H);\n"
"        if (!tur_panicking) __dk_abort_pending(k, H, pp.up);\n"
"        if (tur_panicking) { DKCaught pc = __dk_panic_catch(H); if (pc.k) return dk_run(pc.k, pc.err); return r; }\n"
"    }\n"
/* case_delivers: a re-opening case already delivered its value through the
 * real chain (its __kont = dk_case_enclosing_real covers H->next); `r` is the
 * value that bubbled back from that delivery, so deliver it AGAIN and the rest
 * of the program runs twice (the measured spurious `1000` in
 * cps-case-reopen-marker-kont-truncates-capture).  Return it verbatim. */
/* Fix direction 2: the case has returned, and every use it made of `sub` was
 * a copy (k_copied_only), so nothing holds it: free it now rather than at the
 * outermost entry.  Its nodes own no env a copy shares (a shallow copy points
 * at the original's; an owning one was cloned per copy). */
"    if (H_kcopy && !tur_dk_pinned && __dk_reap_take(sub, 1)) dk_free(sub);\n"
"    return H_delivers ? r : dk_run_impl(H_next, r, false);\n"
"}\n");
    /* NOTE: the retired `tramp == false` arm also emitted an `__dk_abort_body`
     * helper here.  It went with the arm rather than being hoisted: nothing in
     * the emitter references it, and it appears in zero expected.c snapshots --
     * i.e. it has not been emitted since cps-tramp-resume graduated.  The
     * arm's trailing blank line went with it for the same reason. */
}
