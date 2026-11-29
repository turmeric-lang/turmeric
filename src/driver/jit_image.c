/* jit_image.c -- Turmeric source to a resident JIT image, for any host.
 *
 * libturi's engine API (jit_engine.h) takes C.  What turns Turmeric into the
 * C it wants -- the emission posture, the manifest sink, the include hoist,
 * the autolink scan, the split-preamble swap and its fallback ladder -- used
 * to be `repl_jit_build`, a static function inside the `tur` executable's
 * driver.  An embedder could not call it, and the one that tried copied it
 * (docs/archive/jit-embedding-is-not-toolchain-free.md, part 2).
 *
 * This file is that sequence with a public front door,
 * tur_jit_compile_turmeric.  It is compiled into tur_jit_obj, which both
 * `tur` and libturi carry, and libturi now carries the driver's front half
 * (tur_front) beside it -- so a host that links libturi and MIR has the whole
 * path, and `tur repl`'s spice build is one caller of it among others.
 *
 * Everything here is JIT-only; a build without an engine compiles nothing. */
#include "driver.h"

#ifdef TUR_HAVE_JIT

#include "compiler/emit.h"             /* g_emit_ffi_export_shims */
#include "compiler/jit_prune.h"
#include "compiler/refine_discharge.h"
#include "jit_engine.h"
#include "runtime/globals.h"           /* g_interpret_mode */

#ifdef _WIN32
/* c2mir carries baked-in system-header paths for Linux and macOS
 * (/usr/include and friends) and nothing for Windows, so on MinGW every
 * `#include <winsock2.h>` in the emitted C fails with "error in opening
 * file" before parsing even starts.  Caller-supplied include_dirs are added
 * to c2mir's SYSTEM header search too, so the fix belongs here, not in MIR:
 * hand it the UCRT include dir of the same toolchain the cc fallback would
 * use, found by walking PATH for cc.exe and taking <bindir>/../include.
 * TUR_JIT_SYS_INCLUDE overrides the probe outright.  Returns false when
 * neither yields a directory -- the engine then fails to open the header and
 * falls back to cc, exactly as before this function existed. */
static bool jit_win_sys_include_dir(char *out, size_t cap) {
    const char *env = getenv("TUR_JIT_SYS_INCLUDE");
    struct stat st;
    if (env && *env) {
        snprintf(out, cap, "%s", env);
        return stat(out, &st) == 0;
    }
    const char *path = getenv("PATH");
    if (!path) return false;
    while (*path) {
        const char *sep = strchr(path, ';');
        size_t len = sep ? (size_t)(sep - path) : strlen(path);
        if (len > 0 && len < 3800) {
            char probe[4096];
            snprintf(probe, sizeof(probe), "%.*s/cc.exe", (int)len, path);
            if (stat(probe, &st) == 0) {
                snprintf(out, cap, "%.*s/../include", (int)len, path);
                return stat(out, &st) == 0;
            }
        }
        if (!sep) break;
        path = sep + 1;
    }
    return false;
}
#endif

/* The engine's `#include "hamt.h"` (et al.) include path: the Turmeric tree
 * (dev checkout, walking up from the executable) or the installed SDK.
 * On Windows also the toolchain's system include dir (see
 * jit_win_sys_include_dir).  Fills inc0/inc1/inc2 (caller-owned, >= 4096
 * each) and incs[0..2]; returns the count (0 when nothing was found). */
int jit_sdk_include_dirs(char *inc0, size_t cap0,
                                char *inc1, size_t cap1,
                                char *inc2, size_t cap2,
                                const char *incs[3]) {
    int n = 0;
    char root[4096] = "";
    const char *env = getenv("TUR_SDK_ROOT");
    if (env && *env) {
        snprintf(root, sizeof(root), "%s/share/turmeric", env);
        struct stat st;
        char probe[4200];
        snprintf(probe, sizeof(probe), "%s/src/runtime/hamt.h", root);
        if (stat(probe, &st) != 0) snprintf(root, sizeof(root), "%s", env);
    } else {
        char exe[4096] = "";
        if (drv_get_exe_path(exe, sizeof(exe)) == 0) {
            char dir[4096];
            drv_dir_of_path(exe, dir, sizeof(dir));
            for (int d = 0; d < 8; d++) {
                char probe[4200];
                struct stat st;
                snprintf(probe, sizeof(probe), "%s/src/runtime/hamt.h", dir);
                if (stat(probe, &st) == 0) { snprintf(root, sizeof(root), "%s", dir); break; }
                snprintf(probe, sizeof(probe),
                         "%s/share/turmeric/src/runtime/hamt.h", dir);
                if (stat(probe, &st) == 0) {
                    snprintf(root, sizeof(root), "%s/share/turmeric", dir);
                    break;
                }
                char *sl = strrchr(dir, '/');
#ifdef _WIN32
                /* GetModuleFileName hands back backslashes; a '/'-only split
                 * ended the walk at depth 0 and the JIT lost hamt.h. */
                {
                    char *bs = strrchr(dir, '\\');
                    if (bs && (!sl || bs > sl)) sl = bs;
                }
#endif
                if (!sl || sl == dir) break;
                *sl = '\0';
            }
        }
    }
    if (root[0]) {
        snprintf(inc0, cap0, "%s/src", root);
        snprintf(inc1, cap1, "%s/src/runtime", root);
        incs[n++] = inc0;
        incs[n++] = inc1;
    }
#ifdef _WIN32
    if (jit_win_sys_include_dir(inc2, cap2)) {
        incs[n++] = inc2;
    }
#else
    (void)inc2; (void)cap2;
#endif
    return n;
}

/* jit-ignores-spice-c-includes: the SDK dirs plus the `:c-includes` of the
 * spice enclosing `probe` (and its deps), the -I set `tur build`/`tur run`
 * hand cc (drv_collect_build_aux).  `*owned` holds the spice dirs; free them
 * with jit_free_include_dirs once c2mir is done.  Returns the count. */
int jit_include_dirs_for(const char *probe, const char *const *sdk,
                                int n_sdk, const char ***out, char ***owned,
                                int *n_owned) {
    *owned = NULL;
    *n_owned = 0;
    if (probe && strcmp(probe, "-") != 0) {
        Buf cmk, auxi, auxs;
        buf_init(&cmk); buf_init(&auxi); buf_init(&auxs);
        drv_collect_build_aux(probe, &cmk, &auxi, &auxs, NULL);
        if (auxi.len > 0) *n_owned = drv_include_flag_dirs(auxi.data, owned);
        buf_free(&cmk); buf_free(&auxi); buf_free(&auxs);
    }
    const char **all = (const char **)malloc(((size_t)n_sdk + (size_t)*n_owned + 1)
                                             * sizeof(char *));
    int n = 0;
    if (all) {
        for (int k = 0; k < n_sdk; k++) all[n++] = sdk[k];
        for (int k = 0; k < *n_owned; k++) all[n++] = (*owned)[k];
    }
    *out = all;
    return n;
}

void jit_free_include_dirs(const char **all, char **owned, int n_owned) {
    for (int k = 0; k < n_owned; k++) free(owned[k]);
    free(owned);
    free((void *)all);
}

/* The image compile every in-process build shares (a module set through
 * tur_jit_compile_turmeric below, and the REPL's C1 inline-C defns): swap in the S2 split preamble when
 * its hash matches, compile, and on a failed split attempt retry with the
 * full preamble -- the same ladder as cmd_jit, because the full TU is
 * self-contained against a hole the hash guard cannot see.
 *
 * `prune` drops what nothing live names, as cmd_jit does
 * (src/compiler/jit_prune.h).  Only for a TU whose every entry point is a
 * non-static definition: a static export the manifest names but nothing in the
 * TU calls would be dropped.  The spice build passes false for that reason;
 * C1's one function is reached through its non-static __ffi shim. */
int jit_compile_image_split(Buf *csrc, const char *autolink, bool prune,
                            const char *probe, TurJitImage **out) {
    Buf split_src;
    buf_init(&split_src);
    bool split_used = jit_try_split_preamble(csrc, &split_src);
    bool reduced_used = split_used;
    if (prune) {
        JitPruneStats ps;
        memset(&ps, 0, sizeof ps);
        if (split_used) {
            (void)jit_prune_split_source(&split_src, &ps);
        } else {
            buf_write(&split_src, csrc->data, csrc->len);
            if (jit_prune_full_source(&split_src, &ps)) {
                reduced_used = true;
            } else {
                buf_free(&split_src);
                buf_init(&split_src);
            }
        }
    }

    static char jinc0[4096], jinc1[4096], jinc2[4096];
    const char *jsdk[3];
    int n_jsdk = jit_sdk_include_dirs(jinc0, sizeof(jinc0),
                                      jinc1, sizeof(jinc1),
                                      jinc2, sizeof(jinc2), jsdk);
    /* `probe` (a spice's build.tur) adds that spice's :c-includes, which a
     * reload of a spice whose inline C includes its own headers needs. */
    const char **jincs = NULL;
    char **jspice = NULL;
    int n_jspice = 0;
    int n_jincs = jit_include_dirs_for(probe, jsdk, n_jsdk, &jincs,
                                       &jspice, &n_jspice);

    const Buf *use = reduced_used ? &split_src : csrc;
    int jrc = tur_jit_compile_image(use->data, use->len, autolink,
                                    jincs, n_jincs, out);
    if (jrc != TUR_JIT_OK && reduced_used) {
        /* Say why when the engine knows: an unresolved import here is nearly
         * always a host that does not export its symbols, and the retry's own
         * failure (a header c2mir lacks) would otherwise be the only clue. */
        const char *why = tur_jit_last_error();
        fprintf(stderr,
                "tur: warning: TUR-W0071: split-runtime path failed%s%s; "
                "retrying with the full preamble\n",
                (why && *why) ? ": " : "", (why && *why) ? why : "");
        jrc = tur_jit_compile_image(csrc->data, csrc->len, autolink,
                                    jincs, n_jincs, out);
    }
    jit_free_include_dirs(jincs, jspice, n_jspice);
    buf_free(&split_src);
    return jrc;
}

/* tur_jit_compile_turmeric -- see jit_engine.h. */
int tur_jit_compile_turmeric(const char *path, const TurJitTurmericOptions *opts,
                             TurJitImage **out_image, char **out_manifest) {
    static const TurJitTurmericOptions k_defaults = {0};
    if (!opts) opts = &k_defaults;
    *out_image = NULL;
    if (out_manifest) *out_manifest = NULL;

    /* The front half finds the stdlib beside the EXECUTABLE.  In an embedding
     * host that is the host's binary, so the host names the directory.  Not
     * overwritten: an environment that already says where it is wins, as it
     * does for `tur`. */
    if (opts->stdlib_dir && *opts->stdlib_dir)
        setenv("TUR_STDLIB_DIR", opts->stdlib_dir, 0);

    /* COMPILED-mode elaboration.  A process that has run the interpreter has
     * g_interpret_mode set (turi_env_new sets it), and inheriting that here
     * would select `#?(:turi ...)` branches into native code and demote
     * unknown names from hard errors to W0040 runtime-dispatch warnings.
     * Cleared for exactly the compile, then put back. */
    refine_discharge_reset();
    bool saved_efl = g_emit_for_link;
    bool saved_interp = g_interpret_mode;
    bool saved_shims = g_emit_ffi_export_shims;
    Buf *saved_sink = g_manifest_sink;
    g_emit_for_link = true;
    g_interpret_mode = false;
    Buf csrc, manifest;
    buf_init(&csrc);
    buf_init(&manifest);
    g_manifest_sink = &manifest;
    g_emit_ffi_export_shims = true;   /* high-arity exports need __ffi shims */
    int rc = compile_to_c(path, &csrc,
                          (const char **)opts->include_dirs,
                          opts->n_include_dirs > 0 ? opts->n_include_dirs : 0,
                          NULL, 0);
    g_emit_ffi_export_shims = saved_shims;
    g_manifest_sink = saved_sink;
    g_emit_for_link = saved_efl;
    g_interpret_mode = saved_interp;
    if (rc != 0) {
        buf_free(&csrc);
        buf_free(&manifest);
        return TUR_JIT_ERR_FRONT;
    }
    hoist_tur_include_directives(&csrc);
    Buf autolink;
    buf_init(&autolink);
    if (!scan_autolink_markers(&csrc, &autolink)) {
        buf_free(&csrc); buf_free(&autolink); buf_free(&manifest);
        return TUR_JIT_ERR_FRONT;
    }

    /* ffi-spices-integration-plan S1: a subprocess build injects the spice's
     * cmake-dep and :link-libs flags into cc's link line; the in-process
     * image's equivalent is the autolink string, whose -L/-l entries the
     * engine dlopens RTLD_GLOBAL before MIR_link resolves.  Without this, a
     * spice that declares its C dependency the recommended way (:cmake-deps /
     * :link-libs, no __tur_autolink__ marker anywhere) compiled fine in
     * process and then failed to resolve the library's symbols.  Vendored
     * :c-sources cannot be MIR-linked in process at all, so that case is
     * refused and the caller takes whatever other route it has. */
    if (opts->spice_manifest && *opts->spice_manifest) {
        Buf cmk, auxi, auxs;
        buf_init(&cmk);
        buf_init(&auxi);
        buf_init(&auxs);
        drv_collect_build_aux(opts->spice_manifest, &cmk, &auxi, &auxs, NULL);
        bool have_aux_sources = auxs.len > 0;
        if (cmk.len > 0) {
            if (autolink.len > 0) autolink.len--;   /* reopen the NUL-terminated buffer */
            buf_write(&autolink, cmk.data, cmk.len);
            buf_putc(&autolink, '\0');
        }
        buf_free(&cmk);
        buf_free(&auxi);
        buf_free(&auxs);
        if (have_aux_sources) {
            buf_free(&csrc);
            buf_free(&autolink);
            buf_free(&manifest);
            return TUR_JIT_ERR_UNSUPPORTED;
        }
    }
    if (opts->extra_autolink && *opts->extra_autolink) {
        if (autolink.len > 0) autolink.len--;
        buf_putc(&autolink, ' ');
        buf_puts(&autolink, opts->extra_autolink);
        buf_putc(&autolink, '\0');
    }

    /* S2: the hash-gated preamble swap, with the full-preamble retry.  Not
     * pruned: a module set's exports are static functions the manifest names
     * and nothing in the TU calls. */
    TurJitImage *img = NULL;
    int jrc = jit_compile_image_split(&csrc,
                                      autolink.len ? autolink.data : NULL,
                                      /*prune=*/false, opts->spice_manifest, &img);
    buf_free(&csrc);
    buf_free(&autolink);
    if (jrc != TUR_JIT_OK) {
        buf_free(&manifest);
        return jrc;
    }

    if (out_manifest) {
        buf_putc(&manifest, '\0');
        *out_manifest = strdup(manifest.data);
    }
    buf_free(&manifest);
    *out_image = img;
    return TUR_JIT_OK;
}

#endif /* TUR_HAVE_JIT */
