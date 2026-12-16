/* libturi-preload-natives-are-untyped: an embedder's env types calls to the
 * built-in natives the way the stdlib declares them.
 *
 * An env created through libturi has the interpreter's ~950 natives but
 * usually not the stdlib modules they override (a sandboxed env cannot load
 * one), so a call to `int->str` or `str-concat` reached the elaborator's
 * runtime-dispatch fallback: typed :int, with TUR-W0040 "unknown name ...
 * typo?".  A typed wrapper returning :cstr failed with TUR-E0708.  The
 * generated src/turi/native_sigs.inc now gives each one a return type.
 *
 * Checked in a plain and a sandboxed env: the string helpers elaborate with no
 * W0040; a :cstr wrapper elaborates and returns its string; the same call in
 * an :int function is the type error it is compiled; a typo still warns.
 *
 * Runs with ASAN_OPTIONS=detect_leaks=0 (process-lifetime interpreter). */
#include <stdio.h>
#include <string.h>

#include "turi/env.h"
#include "turi/eval.h"

static int failures = 0;
static char g_codes[2048];

static void sink(TuriEnv *e, int lvl, const char *code, const char *f, uint32_t l,
                 uint32_t c, uint32_t c2, const char *m, void *ud) {
    (void)e; (void)lvl; (void)f; (void)l; (void)c; (void)c2; (void)m; (void)ud;
    if (code && strlen(g_codes) + strlen(code) + 2 < sizeof g_codes) {
        strcat(g_codes, code);
        strcat(g_codes, " ");
    }
}

static TuriValue eval(TuriEnv *env, const char *src) {
    g_codes[0] = '\0';
    return turi_eval(env, src);
}

static void check(TuriEnv *env, const char *env_name, const char *src,
                  const char *want_repr, const char *want_code, const char *forbid_code) {
    TuriValue v = eval(env, src);
    char buf[256];
    turi_value_repr(buf, sizeof buf, v);
    if (want_repr && strcmp(buf, want_repr) != 0) {
        fprintf(stderr, "FAIL [%s] %s: got %s, want %s (diags: %s)\n",
                env_name, src, buf, want_repr, g_codes);
        failures++;
        return;
    }
    if (want_code && !strstr(g_codes, want_code)) {
        fprintf(stderr, "FAIL [%s] %s: no %s (diags: %s)\n", env_name, src, want_code, g_codes);
        failures++;
        return;
    }
    if (forbid_code && strstr(g_codes, forbid_code)) {
        fprintf(stderr, "FAIL [%s] %s: %s (diags: %s)\n", env_name, src, forbid_code, g_codes);
        failures++;
        return;
    }
    printf("PASS [%s] %s\n", env_name, src);
}

static void run(TuriEnv *env, const char *name) {
    turi_env_set_diag_sink(env, sink, NULL);
    check(env, name, "(int->str 5)", "\"5\"", NULL, "TUR-W0040");
    check(env, name, "(str-concat \"a\" \"b\")", "\"ab\"", NULL, "TUR-W0040");
    check(env, name, "(show-float 7.1)", "\"7.1\"", NULL, "TUR-W0040");
    check(env, name, "(sym->str 'abc)", "\"abc\"", NULL, "TUR-W0040");
    check(env, name, "(defn wrap [w : cstr] : cstr (str-concat \"a\" w))", NULL, NULL, "TUR-E0708");
    check(env, name, "(wrap \"z\")", "\"az\"", NULL, NULL);
    /* The type the stdlib declares, so the mistake compiled code rejects. */
    check(env, name, "(defn wrong [] : int (int->str 5))", NULL, "TUR-E0709", NULL);
    /* Not a native: still the typo warning. */
    check(env, name, "(definitely-not-a-native 1)", NULL, "TUR-W0040", NULL);
}

int main(void) {
    turi_init(false);
    TuriEnv *plain = turi_env_new();
    TuriEnv *sandboxed = turi_env_new_sandboxed();
    run(plain, "plain");
    run(sandboxed, "sandboxed");
    turi_env_free(plain);
    turi_env_free(sandboxed);
    if (failures) {
        fprintf(stderr, "native-sigs-embed: %d failure(s)\n", failures);
        return 1;
    }
    printf("native-sigs-embed: all passed\n");
    return 0;
}
