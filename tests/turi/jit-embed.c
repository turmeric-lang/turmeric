/* I4 (docs/archive/mir-interp-tier-plan.md section 2.4): the JIT engine is
 * reachable from a plain libturi embedder.
 *
 * Before I4 the engine was compiled onto the `tur` executable only, so a C
 * host that linked libturi could evaluate Turmeric with the tree-walking
 * interpreter but had no way to reach the in-process JIT short of shelling
 * out to `tur jit`.  This test is the proof that it can now, and that a host
 * built WITHOUT a JIT still works by falling back to the interpreter.
 *
 * The two halves are deliberately compared against each other:
 *
 *   - turi_eval  -- evaluates Turmeric source with the tree-walker.  Always
 *                   available; this is the fallback an embedded host takes
 *                   when TUR_HAVE_JIT is not defined (an embedder has no cc
 *                   at runtime, so `tur jit`'s step-6 cc fallback is not
 *                   available to it -- the interpreter is).
 *   - tur_jit_*  -- compiles and runs a C translation unit in process and
 *                   calls a function out of the resulting image.
 *
 * Both compute the same value, so a mismatch is a real signal rather than
 * two independent assertions that happen to sit in one file.
 *
 * Compile with:
 *   cmake --build build --target tur_jit_embed
 *   ./build/tur_jit_embed
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "turi/eval.h"

#ifdef TUR_HAVE_JIT
#include "jit_engine.h"
#include "jit_vfs.h"      /* tur_jit_vfs_stats: did a compile touch the disk? */
#include "platform_fs.h"  /* mkdir(path, mode) on Windows */
#include <sys/stat.h>
#include <unistd.h>
#endif

static int failures = 0;

/* The same computation, expressed once in Turmeric and once in C. */
#define EXPECTED 4950
static const char TURMERIC_SRC[] =
    "(defn sum-to [n : int acc : int] : int"
    "  (if (= n 0) acc (sum-to (- n 1) (+ acc n))))"
    "(sum-to 99 0)";

#ifdef TUR_HAVE_JIT
static const char C_SRC[] =
    "long long embed_sum_to(long long n) {\n"
    "    long long acc = 0;\n"
    "    while (n != 0) { acc += n; n -= 1; }\n"
    "    return acc;\n"
    "}\n";
#endif

static long long eval_via_interpreter (void) {
    TuriEnv *env = turi_env_new ();
    if (env == NULL) {
        fprintf (stderr, "FAIL [interp]: turi_env_new returned NULL\n");
        failures++;
        return -1;
    }
    TuriValue v = turi_eval (env, TURMERIC_SRC);
    long long got = -1;
    if (v.tag == TURI_ERROR) {
        fprintf (stderr, "FAIL [interp]: %s\n", v.as_error);
        failures++;
    } else if (v.tag != TURI_INT) {
        fprintf (stderr, "FAIL [interp]: expected int, got tag %d\n", v.tag);
        failures++;
    } else {
        got = (long long) v.as_int;
        printf ("PASS [interp] sum-to 99 => %lld\n", got);
    }
    turi_env_free (env);
    return got;
}

#ifdef TUR_HAVE_JIT
static long long eval_via_jit (void) {
    TurJitImage *img = NULL;
    int rc = tur_jit_compile_image (C_SRC, sizeof C_SRC - 1,
                                    NULL,      /* no autolink flags */
                                    NULL, 0,   /* no include dirs needed */
                                    &img);
    if (rc != TUR_JIT_OK || img == NULL) {
        fprintf (stderr, "FAIL [jit]: compile_image rc=%d\n", rc);
        failures++;
        return -1;
    }
    /* MIR item lookup by name -- unlike dlsym it also sees static functions,
     * which is what lets the single-TU spice emission keep static linkage. */
    long long (*fn) (long long) =
        (long long (*) (long long)) tur_jit_image_sym (img, "embed_sum_to");
    if (fn == NULL) {
        fprintf (stderr, "FAIL [jit]: image has no embed_sum_to\n");
        failures++;
        tur_jit_image_free (img);
        return -1;
    }
    long long got = fn (99);
    printf ("PASS [jit] embed_sum_to(99) => %lld\n", got);
    tur_jit_image_free (img);
    return got;
}
#endif

#ifdef TUR_HAVE_JIT
/* The case an embedder actually has: Turmeric source, not C.  The same
 * function as TURMERIC_SRC, as an exported defn of a module, compiled through
 * tur_jit_compile_turmeric and called by the mangled name the manifest gives.
 *
 * This is also the link test for it.  The target links libturi and MIR the
 * ordinary way -- no --whole-archive, no object files named out of a build
 * tree -- so it fails to link if the front half leaves the archive, and fails
 * here ("import of undefined item ...") if the runtime a JIT'd program calls
 * stops being pulled in with the engine. */
static const char MODULE_SRC[] =
    "(defmodule embed-mod\n"
    "  (export sum-to)\n"
    "  (defn sum-to [n : int acc : int] : int\n"
    "    (if (= n 0) acc (sum-to (- n 1) (+ acc n)))))\n";
static const char ROOT_SRC[] =
    "(defmodule embed-root\n"
    "  (import embed-mod))\n";

static int write_text (const char *path, const char *text) {
    FILE *f = fopen (path, "w");
    if (f == NULL) return -1;
    int ok = fputs (text, f) >= 0;
    return fclose (f) == 0 && ok ? 0 : -1;
}

/* The mangled name the manifest gives `qualified`, into out. */
static int manifest_mangled (const char *manifest, const char *qualified,
                             char *out, size_t cap) {
    size_t ql = strlen (qualified);
    for (const char *p = manifest; p != NULL && *p; ) {
        if (strncmp (p, qualified, ql) == 0 && strncmp (p + ql, " -> ", 4) == 0) {
            const char *m = p + ql + 4;
            size_t n = strcspn (m, " \n");
            if (n == 0 || n >= cap) return -1;
            memcpy (out, m, n);
            out[n] = '\0';
            return 0;
        }
        p = strchr (p, '\n');
        if (p != NULL) p++;
    }
    return -1;
}

/* Stage the two modules in a fresh directory; dir receives its path. */
static int stage_modules (char *dir, size_t cap, char *root, size_t root_cap) {
    const char *tmp = getenv ("TMPDIR");
#ifdef _WIN32
    if (tmp == NULL || !*tmp) tmp = getenv ("TEMP");
#endif
    if (tmp == NULL || !*tmp) tmp = "/tmp";
    /* mkdir, not mkdtemp: MinGW has no mkdtemp, and the pid keeps two runs of
     * this test apart, which is all the name has to do. */
    snprintf (dir, cap, "%s/tur-jit-embed-%ld", tmp, (long) getpid ());
    if (mkdir (dir, 0700) != 0) return -1;
    char mod[4200];
    snprintf (mod, sizeof mod, "%s/embed-mod.tur", dir);
    snprintf (root, root_cap, "%s/embed-root.tur", dir);
    return write_text (mod, MODULE_SRC) == 0 && write_text (root, ROOT_SRC) == 0 ? 0 : -1;
}

static void unstage_modules (const char *dir) {
    char p[4200];
    snprintf (p, sizeof p, "%s/embed-mod.tur", dir);
    remove (p);
    snprintf (p, sizeof p, "%s/embed-root.tur", dir);
    remove (p);
    snprintf (p, sizeof p, "%s/sys.pack", dir);
    remove (p);
    rmdir (dir);
}

static long long compile_and_call (const char *root, const char *dir,
                                   const char *stdlib_dir, const char *label) {
    const char *incs[1] = { dir };
    TurJitTurmericOptions opts;
    memset (&opts, 0, sizeof opts);
    opts.include_dirs = incs;
    opts.n_include_dirs = 1;
    opts.stdlib_dir = stdlib_dir;
    TurJitImage *img = NULL;
    char *manifest = NULL;
    int rc = tur_jit_compile_turmeric (root, &opts, &img, &manifest);
    if (rc != TUR_JIT_OK || img == NULL) {
        fprintf (stderr, "FAIL [%s]: tur_jit_compile_turmeric rc=%d (%s)\n", label, rc,
                 tur_jit_last_error ());
        failures++;
        free (manifest);
        return -1;
    }
    char mangled[256];
    if (manifest == NULL
        || manifest_mangled (manifest, "embed-mod/sum-to", mangled, sizeof mangled) != 0) {
        fprintf (stderr, "FAIL [%s]: manifest has no embed-mod/sum-to:\n%s\n", label,
                 manifest ? manifest : "(null)");
        failures++;
        free (manifest);
        tur_jit_image_free (img);
        return -1;
    }
    free (manifest);
    long long (*fn) (long long, long long) =
        (long long (*) (long long, long long)) tur_jit_image_sym (img, mangled);
    if (fn == NULL) {
        fprintf (stderr, "FAIL [%s]: image has no %s\n", label, mangled);
        failures++;
        tur_jit_image_free (img);
        return -1;
    }
    long long got = fn (99, 0);
    printf ("PASS [%s] embed-mod/sum-to (as %s) => %lld\n", label, mangled, got);
    tur_jit_image_free (img);
    return got;
}

static void check_turmeric_and_sysroot (const char *stdlib_dir) {
    char dir[4096], root[4200];
    if (stage_modules (dir, sizeof dir, root, sizeof root) != 0) {
        fprintf (stderr, "FAIL [jit-turmeric]: cannot stage the modules\n");
        failures++;
        return;
    }
    tur_jit_set_quiet_warnings (true);
    long long got = compile_and_call (root, dir, stdlib_dir, "jit-turmeric");
    if (got != EXPECTED) {
        fprintf (stderr, "FAIL [jit-turmeric]: expected %d, got %lld\n", EXPECTED, got);
        failures++;
    }

    /* Then the same compile with the system headers taken away.  A sysroot
     * pack is captured from this machine and loaded; from that point the
     * engine may not open a header from disk, and the file layer counts the
     * opens that did.  Skipped where there is nothing to capture -- which is
     * the machine a pack is FOR, but it has to be made somewhere else. */
    char pack[4200], err[512] = "";
    snprintf (pack, sizeof pack, "%s/sys.pack", dir);
    int n_files = 0;
    if (tur_jit_sysroot_capture (pack, NULL, 0, &n_files, err, sizeof err) != 0) {
        printf ("SKIP [sysroot] no pack captured here: %s\n", err);
        unstage_modules (dir);
        return;
    }
    printf ("PASS [sysroot] captured %d headers for %s\n", n_files, tur_jit_sysroot_target ());
    if (tur_jit_sysroot_load (pack, err, sizeof err) != 0 || !tur_jit_sysroot_active ()) {
        fprintf (stderr, "FAIL [sysroot]: the pack just captured does not load: %s\n", err);
        failures++;
        unstage_modules (dir);
        return;
    }
    size_t mem0 = 0, disk0 = 0, mem1 = 0, disk1 = 0;
    tur_jit_vfs_stats (&mem0, &disk0, NULL);
    got = compile_and_call (root, dir, stdlib_dir, "sysroot");
    tur_jit_vfs_stats (&mem1, &disk1, NULL);
    if (got != EXPECTED) {
        fprintf (stderr, "FAIL [sysroot]: expected %d, got %lld\n", EXPECTED, got);
        failures++;
    }
    if (disk1 != disk0) {
        fprintf (stderr, "FAIL [sysroot]: the compile opened %zu header(s) from disk "
                 "with a pack loaded\n", disk1 - disk0);
        failures++;
    } else if (mem1 == mem0) {
        fprintf (stderr, "FAIL [sysroot]: the compile read nothing from the pack\n");
        failures++;
    } else {
        printf ("PASS [sysroot] compiled with %zu headers from the pack, 0 from disk\n",
                mem1 - mem0);
    }
    /* A second capture would only copy the pack back out, so it is refused. */
    if (tur_jit_sysroot_capture (pack, NULL, 0, NULL, err, sizeof err) == 0) {
        fprintf (stderr, "FAIL [sysroot]: capture succeeded with a pack loaded\n");
        failures++;
    }
    unstage_modules (dir);
}
#endif

int main (int argc, char **argv) {
    const char *stdlib_dir = argc > 1 ? argv[1] : "stdlib";
    (void) stdlib_dir;
    printf ("libturi JIT embedding test\n");
#ifdef TUR_HAVE_JIT
    printf ("  built WITH a JIT (TUR_HAVE_JIT)\n");
#else
    printf ("  built WITHOUT a JIT -- interpreter fallback only\n");
#endif

    long long interp = eval_via_interpreter ();
    if (interp != EXPECTED) {
        fprintf (stderr, "FAIL [interp]: expected %d, got %lld\n",
                 EXPECTED, interp);
        failures++;
    }

#ifdef TUR_HAVE_JIT
    long long jit = eval_via_jit ();
    if (jit != EXPECTED) {
        fprintf (stderr, "FAIL [jit]: expected %d, got %lld\n",
                 EXPECTED, jit);
        failures++;
    }
    /* The point of the test: an embedder reaching the engine gets the same
     * answer the interpreter does. */
    if (interp != jit) {
        fprintf (stderr, "FAIL: engine disagreement -- interp %lld, jit %lld\n",
                 interp, jit);
        failures++;
    } else {
        printf ("PASS [parity] interpreter and JIT agree (%lld)\n", interp);
    }
    check_turmeric_and_sysroot (stdlib_dir);
#else
    /* No JIT in this build: the interpreter result IS the answer, and the
     * host needed no cc subprocess to get it. */
    printf ("SKIP [jit] no engine in this build; fallback path exercised\n");
#endif

    if (failures != 0) {
        fprintf (stderr, "\n%d failure(s)\n", failures);
        return 1;
    }
    printf ("\nall checks passed\n");
    return 0;
}
