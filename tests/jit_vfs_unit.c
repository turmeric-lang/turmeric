/* jit_vfs_unit.c -- the file layer under c2mir's fopen (src/jit_vfs.c).
 *
 * jit_vfs.c is built into tur_mir, which is deliberately unsanitized, so the
 * engine's own tests never run this code under ASan.  This target compiles it
 * directly, with the build's sanitizers, and pins what a sysroot pack depends
 * on:
 *
 *   - a registered file is served from memory, byte for byte, and can be
 *     reopened and repositioned the way c2mir does between nested includes;
 *   - a root REPLACES its directory: a path under it that is not registered
 *     is refused, and a path outside it still reaches the disk;
 *   - a pack round-trips through write and load;
 *   - a damaged pack registers NOTHING.  A root taken from a pack whose files
 *     then fail to load would hide the host's headers and offer nothing in
 *     their place, which is worse than no pack.
 *
 * Skipped on Windows, where the layer passes every open through (no
 * fmemopen) and there is nothing to pin. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "jit_vfs.h"

FILE *tur_c2mir_fopen (const char *name, const char *mode);

static int failures;

static void check (int ok, const char *what) {
    printf ("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

static int write_file (const char *path, const char *data, size_t len) {
    FILE *f = fopen (path, "wb");
    if (f == NULL) return -1;
    size_t n = fwrite (data, 1, len, f);
    return fclose (f) == 0 && n == len ? 0 : -1;
}

static char *read_all (FILE *f, size_t *len) {
    char *buf = (char *) malloc (1 << 16);
    *len = buf ? fread (buf, 1, (1 << 16) - 1, f) : 0;
    if (buf) buf[*len] = '\0';
    return buf;
}

int main (void) {
    if (!tur_jit_vfs_serves ()) {
        printf ("SKIP jit_vfs_unit: this platform does not serve files from memory\n");
        return 0;
    }
    const char *tmp = getenv ("TMPDIR");
    if (tmp == NULL || !*tmp) tmp = "/tmp";
    char dir[512], a[600], b[600], pack[600], bad[600];
    snprintf (dir, sizeof dir, "%s/tur-jit-vfs-unit-%ld", tmp, (long) getpid ());
    char cmd[1200];
    snprintf (cmd, sizeof cmd, "mkdir -p '%s/root/sub' '%s/outside'", dir, dir);
    if (system (cmd) != 0) {
        printf ("FAIL cannot create %s\n", dir);
        return 1;
    }
    snprintf (a, sizeof a, "%s/root/a.h", dir);
    snprintf (b, sizeof b, "%s/root/sub/b.h", dir);
    snprintf (pack, sizeof pack, "%s/test.pack", dir);
    snprintf (bad, sizeof bad, "%s/bad.pack", dir);
    char root[600], outside[600], unlisted[600];
    snprintf (root, sizeof root, "%s/root", dir);
    snprintf (outside, sizeof outside, "%s/outside/c.h", dir);
    snprintf (unlisted, sizeof unlisted, "%s/root/unlisted.h", dir);

    /* Binary-safe on purpose: a NUL and a lone CR in the body, and no
     * trailing newline on one file. */
    static const char A[] = "#define A 1\n\0tail\rmore\n";
    static const char B[] = "int b;";
    check (write_file (a, A, sizeof A - 1) == 0 && write_file (b, B, sizeof B - 1) == 0
           && write_file (outside, "int c;\n", 7) == 0
           && write_file (unlisted, "int u;\n", 7) == 0,
           "fixture files written");

    /* --- recording: what a capture is built from */
    tur_jit_vfs_record (true);
    FILE *f = tur_c2mir_fopen (a, "rb");
    if (f) fclose (f);
    f = tur_c2mir_fopen (b, "r");
    if (f) fclose (f);
    f = tur_c2mir_fopen (a, "r");   /* twice: recorded once */
    if (f) fclose (f);
    f = tur_c2mir_fopen ("/nonexistent/tur/x.h", "r");
    check (f == NULL, "a missing file is NULL");
    tur_jit_vfs_record (false);
    const char *const *rec = NULL;
    size_t n_rec = tur_jit_vfs_recorded (&rec);
    check (n_rec == 2, "two distinct files recorded");

    /* --- pack write */
    char err[256] = "";
    const char *roots[1] = { root };
    check (tur_jit_vfs_pack_write (pack, "unit-target", roots, 1, rec, n_rec, err, sizeof err) == 0,
           "pack written");

    /* --- damaged packs register nothing */
    size_t n = 99;
    check (tur_jit_vfs_pack_load (pack, "another-target", &n, err, sizeof err) != 0
           && strstr (err, "another target") != NULL,
           "a pack for another target is refused");
    check (!tur_jit_vfs_has (a), "...and registered nothing");

    size_t plen = 0;
    FILE *pf = fopen (pack, "rb");
    char *pbytes = pf ? read_all (pf, &plen) : NULL;
    if (pf) fclose (pf);
    check (pbytes != NULL && plen > 40, "pack read back");
    if (pbytes != NULL) {
        /* Every prefix: a pack cut anywhere short of its `end` line. */
        int any_loaded = 0, any_registered = 0;
        for (size_t cut = 0; cut + 1 < plen; cut += (cut < 64 ? 1 : 7)) {
            write_file (bad, pbytes, cut);
            if (tur_jit_vfs_pack_load (bad, "unit-target", NULL, err, sizeof err) == 0) any_loaded = 1;
            if (tur_jit_vfs_has (a) || tur_jit_vfs_has (b)) any_registered = 1;
        }
        check (!any_loaded, "no truncated pack loads");
        check (!any_registered, "...and none registers a file");
        /* A length that runs past the end of the file. */
        char *lie = (char *) malloc (plen + 64);
        const char *fl = strstr (pbytes, "\nfile ");
        if (lie != NULL && fl != NULL) {
            size_t head = (size_t) (fl - pbytes) + 6;
            memcpy (lie, pbytes, head);
            int add = snprintf (lie + head, 32, "99999999");
            const char *sp = strchr (fl + 6, ' ');
            size_t rest = plen - (size_t) (sp - pbytes);
            memcpy (lie + head + add, sp, rest);
            write_file (bad, lie, head + (size_t) add + rest);
            check (tur_jit_vfs_pack_load (bad, "unit-target", NULL, err, sizeof err) != 0
                   && !tur_jit_vfs_has (a),
                   "a file length past the end of the pack is refused");
        }
        free (lie);
        /* The refused root must not be in force either: unlisted.h is under
         * it and still has to come from disk. */
        f = tur_c2mir_fopen (unlisted, "r");
        check (f != NULL, "a refused pack's root hides nothing");
        if (f) fclose (f);
    }
    free (pbytes);

    /* --- the good pack */
    n = 0;
    check (tur_jit_vfs_pack_load (pack, "unit-target", &n, err, sizeof err) == 0 && n == 2,
           "the pack loads, two files");
    check (tur_jit_vfs_has (a) && tur_jit_vfs_has (b), "both are registered");

    /* Served from memory even with the disk copy gone. */
    remove (a);
    size_t mem0 = 0, disk0 = 0, ref0 = 0, mem1 = 0, disk1 = 0, ref1 = 0;
    tur_jit_vfs_stats (&mem0, &disk0, &ref0);
    f = tur_c2mir_fopen (a, "rb");
    check (f != NULL, "a packed file opens after its disk copy is deleted");
    if (f != NULL) {
        size_t len = 0;
        char *got = read_all (f, &len);
        check (got != NULL && len == sizeof A - 1 && memcmp (got, A, len) == 0,
               "...byte for byte, NUL and CR included");
        free (got);
        /* c2mir closes a file while a nested include is read, reopens it and
         * fsetpos()es back to where it was. */
        fpos_t pos;
        rewind (f);
        int c0 = fgetc (f), c1 = fgetc (f);
        int have = fgetpos (f, &pos) == 0;
        int c2 = fgetc (f);
        fclose (f);
        f = tur_c2mir_fopen (a, "rb");
        check (f != NULL && have && fsetpos (f, &pos) == 0 && fgetc (f) == c2
               && c0 == '#' && c1 == 'd',
               "...and resumes at a saved position after a reopen");
        if (f) fclose (f);
    }
    f = tur_c2mir_fopen (b, "r");
    if (f != NULL) {
        size_t len = 0;
        char *got = read_all (f, &len);
        check (got != NULL && len == sizeof B - 1 && memcmp (got, B, len) == 0,
               "a file with no trailing newline keeps its length");
        free (got);
        fclose (f);
    } else {
        check (0, "the second packed file opens");
    }

    /* --- a root replaces its directory */
    f = tur_c2mir_fopen (unlisted, "r");
    check (f == NULL, "a file under the root that is not in the pack is refused");
    if (f) fclose (f);
    f = tur_c2mir_fopen (outside, "r");
    check (f != NULL, "a file outside the root still comes from disk");
    if (f) fclose (f);
    tur_jit_vfs_stats (&mem1, &disk1, &ref1);
    check (mem1 - mem0 == 3 && disk1 - disk0 == 1 && ref1 - ref0 == 1,
           "the counters saw 3 from memory, 1 from disk, 1 refused");

    /* --- an empty file is a file */
    char empty[700];
    snprintf (empty, sizeof empty, "%s/root/empty.h", dir);
    check (tur_jit_vfs_add (empty, "", 0, true) == 0, "an empty file registers");
    f = tur_c2mir_fopen (empty, "r");
    check (f != NULL, "...and opens");
    if (f != NULL) {
        int c = fgetc (f);
        check (c == '\n' || c == EOF, "...reading as nothing but whitespace");
        fclose (f);
    }

    /* --- writes are not ours */
    char out[700];
    snprintf (out, sizeof out, "%s/outside/w.txt", dir);
    f = tur_c2mir_fopen (out, "w");
    check (f != NULL, "a write passes straight through");
    if (f) fclose (f);

    snprintf (cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system (cmd) != 0) printf ("note: could not remove %s\n", dir);
    printf ("%s\n", failures ? "FAILED" : "PASSED");
    return failures ? 1 : 0;
}
