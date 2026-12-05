#ifndef TUR_ASYNC_PAYLOAD_H
#define TUR_ASYNC_PAYLOAD_H

/* await-of-spawn-returning-option-segfaults: which `async` payloads ride the
 * future's one int64 slot as a pointer to a heap box of the value.
 *
 * A future holds one word.  A scalar payload goes into it as its bits
 * (elab_async_payload_rides_slot, the typed spawn's wrapper).  A by-value
 * aggregate -- `(Option int)`, `(Result int cstr)`, a `defstruct` record, any
 * SR1/SR2a sum or product monomorph -- does not fit, and before this the
 * spawn called its thunk through `int64_t (*)(void *)` anyway, so the future
 * held the struct's first word (an `(Option int)`'s TAG), and the await,
 * typed `int`, handed that word to a `match` that read it as a pointer to the
 * sum: a SIGSEGV with no diagnostic.
 *
 * For such a payload both halves now agree on one representation, the one a
 * CPS slot already gives a by-value aggregate (Tier C, `slot_box_ty` in
 * emit_cps_ir.c): the spawn's wrapper calls the thunk at its real prototype
 * and stores a malloc'd copy of the value; the await is typed at the payload
 * (elab_await) and reads the value back out of the box.  The direct await
 * copies it and frees the box when it owns the future (`(await (async ..))`);
 * a CPS await hands the box to its continuation, which copies it on entry,
 * and registers it with the reap list when it owns the future.  A future the
 * program holds keeps its box, as it keeps itself: it may be awaited again.
 *
 * The admitted set mirrors slot_box_ty's: a CONCRETE by-value product or sum
 * whose def needs no drop glue, so the box is a plain bitwise copy with no
 * ownership to move.  A payload that owns something (drop glue), a heap ADT
 * (already a pointer), a carrier-represented sum (already the int64 word) or a
 * type-variable-elemented application keeps the status-quo `int` read.
 *
 * Both sides MUST consult this one predicate, on the elaborated (unresolved)
 * payload type: a spawn that boxes for an await that does not unbox -- or the
 * reverse -- is the bug this fixes. */

#include "types.h"

static inline bool async_payload_is_boxed(const Type *t) {
    if (!t) return false;
    if (t->kind != TY_ADT && t->kind != TY_APP) return false;
    if (t->kind == TY_APP && !type_app_is_concrete_adt(t)) return false;
    if (type_is_heap_adt(*t) || type_is_heap_struct(*t)) return false;
    if (!type_is_byvalue_adt_product(*t)) return false;
    const AdtDef *d = t->kind == TY_ADT ? t->as.adt_.def : type_adt_app_def(t);
    if (!d) return false;
    return !d->needs_drop_glue;
}

#endif /* TUR_ASYNC_PAYLOAD_H */
