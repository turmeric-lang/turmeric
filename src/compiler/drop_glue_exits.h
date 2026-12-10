/* drop_glue_exits.h -- when a let's injected scope-exit drop still runs on an
 * early exit.
 *
 * elab_let appends a let's scope-exit drops (`is_drop_glue` defers) AFTER its
 * body, so a `return` or a panic out of the body leaves before they are
 * registered.  Both engines then run them on the way out
 * (auto-drop-defers-skipped-on-early-return for the emitter,
 * turi-early-return-skips-injected-drops for the interpreter), and both must
 * skip the same ones: a binding the returned value hands on, and on a panic a
 * binding some leaving arm of the body may already have handed on.  These are
 * those rules, shared so the engines cannot drift.  Defined in emit_core.c. */
#ifndef TUR_DROP_GLUE_EXITS_H
#define TUR_DROP_GLUE_EXITS_H

#include <stdbool.h>
#include <stdint.h>

struct Expr;
struct Binding;

/* Index of the first item of the trailing drop-glue run of the EX_DO `e`
 * (its `n` when there is none). */
uint32_t drop_glue_trailing_start(const struct Expr *e);

/* The binding the injected drop `d` (an EX_DEFER) releases, or NULL when it
 * cannot be named. */
const struct Binding *drop_glue_defer_root(const struct Expr *d);

/* Does the early `return` node `ret` hand `root` on -- in its value, or as a
 * binding moved earlier on its path (return_.moved)?  Then `root`'s drop must
 * not run on that exit. */
bool drop_glue_moved_by_return(const struct Binding *root, const struct Expr *ret);

/* owned-containers-plan P5: is `d` (an EX_DEFER) a container local's scope
 * drop whose local the early `return` `ret` hands over in its value
 * (return_.owned_hands)?  Then it must not run on that exit. */
bool drop_glue_handed_by_return(const struct Expr *d, const struct Expr *ret);

/* caught-panic-skips-scope-exit-drops: may the drop `d` of the EX_DO
 * `do_expr` (one of its trailing drop-glue items) run on the panic exit of a
 * call in the body?  Only when its binding is owned at every such call. */
/* aggregate-mut-captured-by-lambda-copied-compiled: does binding `idx` of the
 * EX_LET `let` hold a `^mut` cell of an rc that the `let` itself frees when it
 * ends (no lambda env or share glue owns it, nothing lets it out)?  Its last
 * rc is released there: by the emitted cell free (emit_mut_cell_box_free),
 * and by the interpreter at the same exit.  Defined in emit_expr.c. */
bool emit_let_rc_cell_released(const struct Expr *let, uint32_t idx);

bool drop_glue_runs_on_panic(const struct Expr *do_expr, const struct Expr *d);

#endif
