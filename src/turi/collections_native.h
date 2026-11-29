#ifndef TURI_COLLECTIONS_NATIVE_H
#define TURI_COLLECTIONS_NATIVE_H

/* -------------------------------------------------------------------------
 * Collection native overrides (Vec / Set / Map / HAMT) for the tree-walking
 * interpreter.
 *
 * These implementations back the inline-C bodies of stdlib/vec.tur, set.tur,
 * map.tur and hamt.tur under --interpret.  They were relocated out of the
 * `tur` CLI (main.c) into tur_core so that every consumer of libturi -- the
 * `tur` binary, turi_eval C-API embedders, the WASM REPL, and the interpreter
 * test harnesses -- resolves the same native overrides.  See
 * docs/archive/history/turi-interp-collections-libturi-plan.md.
 * ---------------------------------------------------------------------- */

#include "eval.h"   /* TuriEnv, TuriValue, turi_env_register_native */

/* Register every Vec / Set / Map / HAMT native override on `env`.  Called
 * automatically from turi_env_new so collections are always available to
 * interpreter embedders. */
void turi_register_collection_natives(TuriEnv *env);

/* The Vec natives, callable from another native (the fs natives build a
 * (Vec cstr) result): a fresh tracked Vec, a push that records the element
 * tag, and the untracking free. */
TuriValue turi_native_vec_new(TuriEnv *env);
TuriValue turi_native_vec_push(TuriEnv *env, TuriValue vec, TuriValue elem);
TuriValue turi_native_vec_free(TuriEnv *env, TuriValue vec);
/* A Vec's length, and its element `i` as native_vec_get reads it (re-tagged
 * from the recorded element tag, so a struct element is a TURI_STRUCT).  For
 * the REPL's display of a Vec whose elements have no Show
 * (repl-show-uses-wrong-instance-for-vec-elements).  0 / nil for a non-Vec. */
size_t    turi_vec_len(TuriValue vec);
TuriValue turi_vec_elem(TuriValue vec, size_t i);
/* plot-typed-api-has-no-ffi-shim: the spice FFI hands a Vec's buffer to
 * compiled code.  Afterwards it re-tags every cell with the element's tag
 * (cells compiled code wrote were never tagged), or empties the vec to
 * refill it from the compiled copy of a vec of records. */
void      turi_vec_retag_all(TuriValue vec, uint8_t tag);
void      turi_vec_truncate(TuriValue vec);
/* A vec compiled code made, which the session reads in place: vec-free frees
 * it as a bare header (it has no tracking slot), and the session never frees
 * it otherwise -- it is not tracked. */
void      turi_vec_mark_foreign(void *hdr);

/* Exposed for wk_register_sym_natives (interpreter_natives.c): MapKey[Sym] reuses the
 * int-carrier comparator and the cstr box (a Sym is a one-word interned
 * pointer). */
TuriValue native_mk_cmp_int(TuriEnv *env, TuriValue *a, uint32_t n, void *ud);
TuriValue native_mk_box_cstr(TuriEnv *env, TuriValue *a, uint32_t n, void *ud);

#endif /* TURI_COLLECTIONS_NATIVE_H */
