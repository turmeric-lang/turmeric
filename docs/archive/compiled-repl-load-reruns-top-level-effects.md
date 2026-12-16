# compiled-repl-load-reruns-top-level-effects

> Status: fixed 2026-12-15, by fix direction 1's outcome through a smaller
> door. The table still keeps the `(load "path")`, but every later turn's
> program gets it as `(__tur-repl-load-defs "path")` (`emit_replayed_load`,
> `src/turi/compiled_turn.c`), and the load expander
> (`load_expand_forms`, `src/compiler/elab_toplevel.c`, `REPL_LOAD_DEFS_HEAD`)
> splices that file -- and the user files it loads in turn -- keeping only
> definitions and directives, the same split a turn's own forms get. A stdlib
> file is spliced whole. Reading the file in `compiled_turn.c` instead would
> have duplicated the expander's path resolution, `#lang` detection and
> visited set. A `(load ...)` typed again is the same replay, since the
> interpreter's session loads a path once and a second load is a no-op there;
> and the defs a turn's own load splices in now initialize their slots again.
> `tests/turi/repl-compiled.sh` compares a nested-load session, with a `^mut`
> def a later turn sets and a repeated load, with and without the flag; both
> new checks fail on the old code (the outer file's `println` ran six times).
>
> A difference that remains, not specific to `load`: a replay reads the file
> as it is NOW, so an edit to a loaded file reaches the next compiled turn's
> definitions, while the interpreter keeps the ones it loaded.

Severity: medium (wrong output under `--enable=compiled-repl`, a prototype;
nothing changes with the flag off). Filed 2026-12-15, found integrating
v0.73.0 into Trowel, whose "Evaluate" sends `(load "<scratch file>")` to the
REPL.

Under `--enable=compiled-repl`, a `(load "file")` turn runs the file's
top-level expressions -- and then runs them again on **every later turn**.

```turmeric
;; ev.tur
(defn sq [x : int] : int (* x x))
(println (sq 7))
(def xs (vec-of 1 2 3))
(println (vec-len xs))
```

```
$ printf '(load "ev.tur")\n(sq 9)\n(+ 1 2)\n' | tur repl --enable=compiled-repl
49
3
=> nil
49
3
=> 81
49
3
=> 3
```

Without the flag the same session prints `49`, `3`, `=> nil`, `=> 81`,
`=> 3`. A `println` typed directly at the prompt runs once, flag or not; only a
loaded file's expressions repeat. Same on v0.73.0 and on `main` at 2026-12-12.

Any front end that evaluates a buffer by loading it -- Trowel's Evaluate does
-- shows the buffer's output again after every command the user types next,
for the rest of the session.

## Root cause

`is_import_head` (`src/turi/compiled_turn.c:155-157`) puts `load` in the same
class as `import`, `require` and `use`. `form_key` then keys the form by its
whole text and the session's definition table keeps it, in order, like an
import. Each compiled turn is the table plus the turn
(aot-compiled-repl-plan C2), so every later turn's program contains
`(load "ev.tur")` again, and loading splices in the file's top-level
expressions along with its definitions.

That is harmless for `import`: a module's body is definitions, so including it
again defines the same things again. A `load`ed file is a script, and its
expressions are effects meant to run once.

## Fix directions

1. **Expand a `load` at the turn that issues it.** Read the file and feed its
   forms through the same split a turn's own forms get: definitions (and real
   imports) into the table, expressions run in this turn only. The table then
   never holds a `load`, and a later turn sees the definitions without the
   effects. This is what `:run` / `:reload` already do ("feed a file's forms
   through the same turn path", the plan's Meta-commands).
2. **Or keep `load` out of the table** and record what it defined instead --
   the same outcome, but it needs the names a load introduced, which 1 gets
   for free.
3. A fixture: a loaded file with a `println`, followed by two expression
   turns, run with and without the flag, the two transcripts equal.
