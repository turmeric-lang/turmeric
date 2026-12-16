/* ffi-host.c -- an embedded interpreter calls C through extern-c.
 *
 * tests/check-release-sdk.sh builds this against the STAGED tree.  The
 * interpreter reaches C through a provider that tur's own main() installs;
 * an embedder has to install it too, and until jit_engine.h declared
 * tur_jit_ffi_install it had nothing to call -- and with no provider every
 * extern-c call quietly answered nil
 * (docs/archive/libturi-ffi-provider-not-exposed-to-embedders.md).
 *
 * usage: ffi-host install   -> prints the value of (labs -7): 7
 *        ffi-host none      -> prints the error the same call gives with no
 *                              provider installed */
#include <stdio.h>
#include <string.h>

#include "jit_engine.h"
#include "turi/env.h"
#include "turi/eval.h"

int main (int argc, char **argv) {
    if (argc != 2) {
        fprintf (stderr, "usage: %s install|none\n", argv[0]);
        return 2;
    }
#ifdef TUR_HAVE_JIT
    if (strcmp (argv[1], "install") == 0) tur_jit_ffi_install ();
#else
    if (strcmp (argv[1], "install") == 0) {
        fprintf (stderr, "ffi-host: this libturi has no JIT engine\n");
        return 3;
    }
#endif
    turi_init (false);
    TuriEnv *env = turi_env_new ();
    TuriValue v = turi_eval (env, "(extern-c labs [x : int] : int) (labs -7)");
    char buf[512];
    turi_value_repr (buf, sizeof buf, v);
    printf ("%s\n", buf);
    return 0;
}
