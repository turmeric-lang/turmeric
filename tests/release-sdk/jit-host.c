/* jit-host.c -- a C host that compiles Turmeric with nothing but a release
 * archive: include/, lib/libturi.a, lib/libtur_mir.a and share/turmeric/stdlib.
 *
 * tests/check-release-sdk.sh builds this against the STAGED tree and runs it
 * from outside the checkout.  It is the check that the embedding entry point
 * has an installed form: before tur_jit_compile_turmeric, the half of the
 * compiler that turns Turmeric into C was a set of object files inside a
 * build tree, and the archive shipped an engine no embedder could feed
 * (docs/archive/jit-embedding-is-not-toolchain-free.md, part 2).
 *
 * usage: jit-host <stdlib dir> <dir holding sdk-root.tur and sdk-mod.tur>
 * Prints the value of (sdk-mod/answer 41). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jit_engine.h"

int main (int argc, char **argv) {
#ifndef TUR_HAVE_JIT
    (void) argc; (void) argv;
    fprintf (stderr, "jit-host: this libturi has no JIT engine\n");
    return 3;
#else
    if (argc != 3) {
        fprintf (stderr, "usage: %s <stdlib dir> <module dir>\n", argv[0]);
        return 2;
    }
    char root[4200];
    snprintf (root, sizeof root, "%s/sdk-root.tur", argv[2]);
    const char *incs[1] = { argv[2] };
    TurJitTurmericOptions opts;
    memset (&opts, 0, sizeof opts);
    opts.include_dirs = incs;
    opts.n_include_dirs = 1;
    opts.stdlib_dir = argv[1];
    tur_jit_set_quiet_warnings (true);

    TurJitImage *img = NULL;
    char *manifest = NULL;
    int rc = tur_jit_compile_turmeric (root, &opts, &img, &manifest);
    if (rc != TUR_JIT_OK) {
        fprintf (stderr, "jit-host: compile failed, rc=%d %s\n", rc, tur_jit_last_error ());
        return 1;
    }
    /* "sdk-mod/answer -> <mangled> :: (:int) -> :int" */
    const char *line = manifest ? strstr (manifest, "sdk-mod/answer -> ") : NULL;
    if (line == NULL) {
        fprintf (stderr, "jit-host: manifest has no sdk-mod/answer\n%s\n", manifest ? manifest : "");
        return 1;
    }
    line += strlen ("sdk-mod/answer -> ");
    char mangled[256];
    size_t n = strcspn (line, " \n");
    if (n == 0 || n >= sizeof mangled) return 1;
    memcpy (mangled, line, n);
    mangled[n] = '\0';
    free (manifest);

    long long (*answer) (long long) = (long long (*) (long long)) tur_jit_image_sym (img, mangled);
    if (answer == NULL) {
        fprintf (stderr, "jit-host: image has no %s\n", mangled);
        return 1;
    }
    printf ("%lld\n", answer (41));
    tur_jit_image_free (img);
    return 0;
#endif
}
