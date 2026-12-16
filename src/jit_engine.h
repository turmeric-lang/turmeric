/* jit_engine.h -- the in-process MIR JIT engine behind `tur jit` (Phase J1).
 *
 * Built under -DTUR_JIT=ON into tur_jit_obj, which BOTH `tur` and libturi
 * pick up (I4, docs/archive/mir-interp-tier-plan.md section 2.4).  cmd_jit
 * (src/driver/jit.c) compiles against this header unconditionally and reports the
 * missing capability when TUR_HAVE_JIT is not defined.  See jit_engine.c and
 * docs/archive/jit-engine-plan.md section 3.2.
 *
 * ---------------------------------------------------------------------
 * EMBEDDING (I4)
 * ---------------------------------------------------------------------
 * A C host that links libturi can use this API directly instead of shelling
 * out to `tur jit`.  Three things the host is responsible for:
 *
 * 1. Probe with `#ifdef TUR_HAVE_JIT`.  libturi defines it PUBLIC-ly when
 *    the library was built with an engine, so the probe propagates to your
 *    target automatically -- no manual define, and no link error if the
 *    library happens to have been built without one.
 *
 * 2. Export your own symbols.  The engine resolves the compiled program's
 *    externals with dlsym(RTLD_DEFAULT) -- everything but the runtime's own
 *    functions, which come from a table in this library -- so a host whose
 *    symbols are not exported will see the JIT'd code fail to find the
 *    runtime data it is linked against ("import of undefined item
 *    g_tur_args").  With CMake that is
 *    `set_target_properties(<host> PROPERTIES ENABLE_EXPORTS TRUE)`; by
 *    hand it is `-rdynamic` / `-Wl,--export-dynamic`.  `tur` and the
 *    tur_jit_embed test both set it.
 *
 * 3. Fall back to the tree-walking interpreter, not to cc.  `tur jit`'s
 *    step-6 fallback shells out to a C compiler; an embedded host generally
 *    has no toolchain at runtime, so the fallback that is actually
 *    available to it is turi_eval (already linked -- same library).
 *    tests/turi/jit-embed.c shows both paths.
 *
 * 4. Install the interpreter's FFI, if your host evaluates Turmeric that
 *    calls C.  Call tur_jit_ffi_install() (below) once, before the first
 *    turi_eval.  The interpreter calls an `extern-c` function -- and routes
 *    `call-ptr`, and calls a loaded spice's exports -- through thunks the
 *    engine compiles at runtime; `tur`'s own main() installs that provider,
 *    and nothing installs it for an embedder.  Without it an extern-c call
 *    is an error naming this function (it used to answer nil, quietly).
 *    tests/release-sdk/ffi-host.c is the smallest host that does it.
 *
 * Note the platform constraint that comes with this: a process that JITs is
 * a JIT application.  On Apple platforms that means MAP_JIT and, for a
 * notarized binary with hardened runtime, the
 * com.apple.security.cs.allow-jit entitlement -- and it is unavailable on
 * iOS.  A host that cannot accept that should build libturi without
 * TUR_JIT and use the interpreter, which generates no code at all. */
#ifndef TUR_JIT_ENGINE_H
#define TUR_JIT_ENGINE_H

#include <stdbool.h>
#include <stddef.h>

/* Outcomes of a JIT attempt.  Anything other than TUR_JIT_OK means the
 * program did NOT run and the caller should take the plan's step-6 fallback
 * to the cc path (with a diagnostic; c2mir already printed the specifics
 * for COMPILE failures). */
enum {
    TUR_JIT_OK          = 0,   /* ran; *prog_rc holds the program's exit code */
    TUR_JIT_ERR_COMPILE = 1,   /* c2mir rejected the C (subset gap / inline-C) */
    TUR_JIT_ERR_LINK    = 2,   /* an autolinked library could not be loaded */
    TUR_JIT_ERR_RUN     = 3,   /* engine-level failure setting up execution */
    /* tur_jit_compile_turmeric only: */
    TUR_JIT_ERR_FRONT   = 4,   /* the Turmeric did not compile to C (diagnostics printed) */
    TUR_JIT_ERR_UNSUPPORTED = 5, /* the spice vendors C sources, which cannot be MIR-linked */
};

/* Compile `csrc` (the emitted C, post hoist_tur_include_directives) in
 * process and run its main with prog_argc/prog_argv.  `autolink` is the
 * resolved __tur_autolink__ flag string (may be NULL); -l entries are
 * dlopen'd RTLD_GLOBAL so dlsym can reach them.  `include_dirs` is where
 * `#include "hamt.h"` et al. resolve -- the caller (cmd_jit) supplies the
 * Turmeric tree / SDK dirs it already knows how to find. */
int tur_jit_execute(const char *csrc, size_t csrc_len, const char *autolink,
                    const char **include_dirs, int n_include_dirs,
                    int prog_argc, char **prog_argv, int *prog_rc);

/* B4 (post-jit-benchmark-resurrection-plan): phase timings of the most
 * recent tur_jit_execute in this process.  compile_ms covers c2mir +
 * MIR_link (+ eager generation when TUR_JIT_GEN=eager); run_ms is the entry
 * thread's wall time, which under the default lazy gen interface includes
 * first-call code generation.  Backs `tur jit --timing-json`. */
void tur_jit_last_timings(double *compile_ms, double *run_ms);

/* Why the most recent tur_jit_execute (or image compile) in this process did
 * not run, in one line: an unresolved import, an import this target refuses,
 * a library it could not load.  Empty after a run that got to main, and for a
 * c2mir COMPILE failure, whose diagnostics went to stderr.  Static storage; do
 * not free.  The browser engine shows it as the reason it fell back
 * (wasm-jit-plan 5.7). */
const char *tur_jit_last_error(void);

/* ------------------------------------------------------------------ */
/* J2 (plan section 3.3): persistent image mode for the REPL.          */
/* ------------------------------------------------------------------ */
/* A TurJitImage is a compiled-and-linked module set (a whole spice) kept
 * resident so its functions can be called repeatedly from the REPL --
 * the in-process replacement for the `tur build --shared` + dlopen path.
 *
 * Lifecycle: tur_jit_compile_image compiles the emitted C, links against
 * this process (same resolver as tur_jit_execute), eagerly generates
 * code, and runs the module's `__tur_static_init` (c2mir discards the
 * constructor attribute, so it must be called explicitly -- the same S1b
 * fact that shaped `main`).  Exported (or static) functions are then
 * resolved by tur_jit_image_sym -- MIR item lookup by name, which unlike
 * dlsym sees static functions, so the single-TU spice emission needs no
 * linkage changes.  tur_jit_image_free tears the context down; any
 * pointer obtained from the image is dead after that, so the caller must
 * rebind before freeing (the REPL's (reload) order).
 *
 * The C front end's state is released as soon as the image is initialized
 * (TUR_JIT_KEEP_C2MIR=1 keeps it to tur_jit_image_free, as before
 * 2026-10-02): it was most of an image's resident memory, ~25 MB of parsed
 * headers and declarations per image, and the REPL keeps images for the whole
 * session (aot-compiled-repl-plan C1). */
typedef struct TurJitImage TurJitImage;

/* Returns TUR_JIT_OK and sets *out on success; on failure returns the
 * TUR_JIT_ERR_* class (diagnostics already printed) and *out is NULL. */
int tur_jit_compile_image(const char *csrc, size_t csrc_len,
                          const char *autolink,
                          const char **include_dirs, int n_include_dirs,
                          TurJitImage **out);

/* Turmeric in, image out: the entry point for a host that has `.tur` source
 * rather than C.
 *
 * Compiles the module set reachable from `path` -- a file whose
 * `(defmodule ...)` imports what it needs -- as one translation unit and
 * leaves it resident, exactly as tur_jit_compile_image does for C.  It is
 * what `tur repl` does to load a spice.
 *
 * *out_manifest (when not NULL) receives the exports manifest, one line per
 * exported defn, in the format `tur build --shared --manifest` writes:
 *
 *     mod/name -> mangled :: (:t1 :t2) -> :ret
 *
 * `mangled` is the name tur_jit_image_sym takes, and `mangled__ffi` is the
 * uniform-signature shim emitted beside every export whose slots are all
 * scalars.  malloc'd; the caller frees it.
 *
 * What the host supplies:
 *
 *   - the stdlib.  Compiled-mode elaboration preloads `.tur` files from
 *     TUR_STDLIB_DIR, or from opts->stdlib_dir when the variable is unset.
 *     Ship the directory with the host; it is this project's own source.
 *   - on a machine with no C toolchain, a sysroot pack (below).  Without one
 *     the engine reads the system's libc headers and fails where there are
 *     none.
 *   - its own symbols, exported (note 2 at the top of this file).  The
 *     runtime's FUNCTIONS resolve from a table built into this library, which
 *     is also what makes a plain `-lturi -ltur_mir` link pull them in; its
 *     data (g_tur_args, ...) is still found with dlsym.
 *   - nothing else.  The runtime header emitted programs include (hamt.h) is
 *     served from this library, so there is no source tree to point at.
 *
 * Returns TUR_JIT_OK, or a TUR_JIT_ERR_* class with diagnostics on stderr and
 * *out_image NULL.  A host has no cc to fall back to; its fallback is the
 * interpreter (turi_eval), which the same library carries.
 *
 * Not reentrant: the compiler's front half works on process globals.  Call it
 * from one thread at a time, and not from inside a turi_eval. */
typedef struct TurJitTurmericOptions {
    const char *const *include_dirs;   /* where (import ...) resolves */
    int                n_include_dirs;
    const char        *stdlib_dir;     /* see above; may be NULL */
    /* A spice's build.tur, or NULL.  Its link flags join the image's and its
     * :c-includes join c2mir's include path. */
    const char        *spice_manifest;
    const char        *extra_autolink; /* more -L/-l flags; may be NULL */
} TurJitTurmericOptions;

int tur_jit_compile_turmeric(const char *path, const TurJitTurmericOptions *opts,
                             TurJitImage **out_image, char **out_manifest);

/* Address of the generated function named `name` (mangled C name), or
 * NULL if the image has no such function item. */
void *tur_jit_image_sym(TurJitImage *img, const char *name);

void tur_jit_image_free(TurJitImage *img);

/* aot-compiled-repl-plan C1: suppress c2mir's WARNINGS (not its errors) for
 * the compiles that follow, returning the previous setting so a caller can put
 * it back.  c2mir warns on things the system headers do that it does not model
 * -- `unknown pragma`, an empty struct -- several lines per compile, which is
 * tolerable once per `tur jit` run and is not at a REPL prompt that compiles
 * an inline-C defn on its first call.  Off by default; `tur jit` keeps them. */
bool tur_jit_set_quiet_warnings(bool quiet);

/* aot-compiled-repl-plan C2 step 2: keep each program tur_jit_execute runs
 * resident instead of tearing its MIR context down when main returns, and
 * generate its code eagerly (a function of an earlier program may be called
 * by a later one, after lazy generation has moved on to another context).  A
 * compiled REPL turn's globals live in host slots that may point into the
 * program -- a string literal, a function -- so the program must outlive its
 * turn.  Returns the previous setting.  Off by default. */
bool tur_jit_set_keep_contexts(bool keep);

/* aot-compiled-repl-plan C2: preprocess the first part every program shares
 * (JIT_PRELUDE, the hoisted prefix, the committed declarations region) once
 * and reuse it while it stays the same, instead of preprocessing it in every
 * compile -- ~45 ms of a REPL turn.  Returns the previous setting.  Off by
 * default: a one-shot run would only pay for it.  TUR_JIT_PREAMBLE_CACHE=1/0
 * overrides either way; not on Windows. */
bool tur_jit_set_preamble_cache(bool on);

/* Install the interpreter's dynamic FFI (EMBEDDING item 4 above): from now
 * on the tree-walker calls C through thunks this engine compiles -- extern-c
 * declarations, call-ptr, a loaded spice's exports.  Process-wide and
 * idempotent; call it before the first turi_eval that declares an extern-c.
 * Defined in turi/jit_ffi.c, which also declares it. */
void tur_jit_ffi_install(void);

/* ------------------------------------------------------------------ */
/* Sysroot packs: compiling on a machine with no C toolchain installed. */
/* ------------------------------------------------------------------ */
/* The engine is a C compiler, and the emitted program says
 * `#include <stdio.h>`: without help it reads the host's libc headers at
 * every compile, and fails where there are none -- which is every machine
 * that only runs software.  A sysroot pack is those headers, captured once on
 * a machine that has them, as one file.  With a pack loaded the engine reads
 * no system header from disk.
 *
 * tur_jit_sysroot_capture writes a pack of what this machine's c2mir reads
 * for `headers` (NULL/0: the engine's standard list, every C11 header plus
 * the POSIX ones the emitted C uses).  `tur jit --capture-sysroot <file>` is
 * the same call.  A program that includes a header outside the pack fails to
 * compile under it, exactly as on a machine without that header.
 *
 * tur_jit_sysroot_load loads one; TUR_JIT_SYSROOT=<file> does the same on the
 * first compile.  A pack loads only on the <os>-<arch>-<libc> it was captured
 * on (tur_jit_sysroot_target), and from then on REPLACES the system include
 * directories: a header under them comes from the pack or not at all.
 *
 * A captured pack holds the capturing machine's libc headers verbatim, so
 * shipping one is shipping them, under that libc's licence (glibc's, on most
 * Linux machines).  The engine itself embeds no headers yet.  It could: musl's
 * are MIT and describe glibc's ABI closely enough on x86-64 that the fixture
 * corpus runs on them but for fibers and continuations
 * (docs/reported/jit-embed-a-default-sysroot.md has the measurements).
 *
 * Both return 0, or -1 with one line in err.  Not on Windows, where c2mir
 * does not read the system headers in the first place (jit_win_prelude.h). */
int tur_jit_sysroot_capture(const char *out_path, const char *const *headers,
                            int n_headers, int *n_files, char *err, size_t err_cap);
int tur_jit_sysroot_load(const char *pack_path, char *err, size_t err_cap);
bool tur_jit_sysroot_active(void);
const char *tur_jit_sysroot_target(void);

#endif /* TUR_JIT_ENGINE_H */
