# Imported modules share one namespace: `:refer` does not restrict, an alias does not qualify, and the last import wins

> Status: resolved 2026-12-24. An alias and a `:refer` reach their own
> module's export whatever else exports the name, and a plain name another
> module exports is TUR-E0003 unless this module refers it. See "Resolved"
> below.

**Severity:** high (a call can silently reach a different module's function
with the same name; two modules that export one name cannot be used together).

Found 2026-12-15 executing the
[manifold spice plan](../upcoming/spices/manifold-spice-plan.md). The plan
gave `manifold/cross-section` the same verbs as `manifold/solid` (`union`,
`translate`, `hull`, ...) and had users import it `:as cs`. In a program that
also imported `manifold/solid`, `cs/union` called the 3D `union`. Verified on
`main` at `08a1894`; no spice is needed to see it.

## Repro

```turmeric
;; lib/one.tur
(defmodule lib/one
  (export twice other)
  (defn twice [x : int] : int (* 2 x))
  (defn other [x : int] : int (+ 100 x)))
```

```turmeric
;; lib/two.tur
(defmodule lib/two
  (export twice)
  (defn twice [x : int y : int] : int (* 2 (+ x y))))
```

Each of these is run with `tur run -I . <file>`:

| Program | Expected | Got |
| --- | --- | --- |
| `(import lib/one :refer [other])`, then `(twice 5)` | error: `twice` not referred | prints `10` |
| `(import lib/two :as t)`, then `(twice 5 1)` | error: unqualified `twice` unknown | prints `12` |
| `(import lib/two :as t)` `(import lib/one :refer [other])`, then `(t/twice 5 1)` | `12` | TUR-E0002: `twice` takes 1 argument -- `t/twice` is `lib/one`'s |
| `(import lib/one :as o)` `(import lib/two :as t)`, then `(o/twice 5)` | `10` | TUR-E0006: `o/twice` is `lib/two`'s 2-argument `twice`, so `(o/twice 5)` is a partial application |
| `(import lib/one :refer [twice])` `(import lib/two :as t)`, then `(twice 5)` | `10` | `lib/two`'s `twice`, partially applied |

The last three error only because the two `twice`s have different arities.
With the same signature the wrong function runs, with no diagnostic.

## Root cause (partial)

Every import makes every export of the module visible by its plain name, and
a later import's binding replaces an earlier one's. A qualified name
`alias/name` then resolves to whatever `name` is bound to now, not to the
aliased module's export. Two places to start:

- `elab_apply_import` (`src/compiler/elab_module.c:1554`) injects a module's
  `:refer` symbols into the global scope; nothing scopes the rest of its
  exports to the importing module.
- An `:as` alias is recorded (`toplevel_alias_names`, `elab_module.c:1741`)
  only for a top-level import in a session, not for an import in a
  `defmodule` header.

The existing check that refuses to refer one name from two modules
("'%s' is referred from both module ...", `elab_module.c:1600`) suggests
"import it under an alias" as the remedy, which this bug defeats.

## Fix directions

1. Resolve `alias/name` against the aliased module's export table, never the
   global scope.
2. Bind a module's exports by plain name only when they are `:refer`red (or
   when the import has neither `:as` nor `:refer`, if a bare import is meant to
   bring everything in -- the module-system guide says it gives qualified names
   only).
3. Then same-named exports of two modules can coexist, and the referred one
   wins for unqualified uses.

Until then, a spice should keep its exported names unique across its
modules; tur-manifold prefixes its 2D twins with `section-`.

## Resolved (2026-12-24)

Two separate defects, and the root cause above was only the second.

**1. A module's defn rewrote another module's export (rows 3, 4 and 5).**
The export tables and `alias/name` resolution were already right:
`elab_lookup_sym` returned lib/one's own `twice` binding for `o/twice`. The
binding's TYPE was wrong. When lib/two elaborated its `(defn twice ...)`,
`elab_defn` looked the name up, found lib/one's exported `twice`, and took it
for its own pass-1 forward declaration -- the shape is the same, a global
`TY_FN` -- so the early signature update wrote lib/two's arity into lib/one's
binding. Every importer of lib/one then met a two-parameter `twice` behind a
one-parameter C function. `private-name-collision-across-modules` had fixed
this for a PRIVATE name of another module; an exported one "kept the old
behaviour". `binding_owned_elsewhere` (`src/compiler/elab_core.c`) now answers
for both, at the three places that ask whether a name is already this
module's: `elab_defn` (`elab_fns.c`), `elab_pre_declare_toplevel_defn`
(`elab_module.c`) and the pass-1 pre-declaration in `elab_toplevel.c`.

**2. A plain name reached any loaded module's export (rows 1 and 2).** Every
module's exports sit in the one global scope, and only a private binding was
hidden from other modules. `elab_lookup_sym` now refuses a plain name that
resolves to another module's exported binding unless this module refers it
(`elab_plain_name_not_referred`, `elab_module.c`):

```
error [TUR-E0003]: 'twice' is not in scope here: module 'lib/one' exports
it, but this module does not refer it
note: write lib/one/twice, or refer it: (import lib/one :refer [twice])
```

This is the module guide's visibility rule ("Other module, qualified or
`:refer`'d"), now enforced. Left as they were:

- code outside any `defmodule`, which sees every module (a REPL or notebook
  session's top level);
- a `#lang r7rs` file, whose `(import (lib))` brings in a library's whole
  export list;
- the stdlib, a name spelled with its module (`lib/b/Attr`), and
  constructors -- a type is named by its bare name everywhere;
- text the module did not write: another module's macro template or
  typeclass default method expanded in it, or a file it `load`s. The check
  goes by the file the name is written in (`DefModule.file_id`), so a macro
  of `ecs/query` may still expand to `ecs/storage`'s `dense-len` in a module
  that imports neither.

The table above now reads: row 1 and row 2 are TUR-E0003; rows 3 and 4 print
`12` and `10`; row 5 prints `10`. Same on `--interpret`.

Measured before making row 1 and 2 errors: nothing in `tests/fixtures`
relied on an un-referred name outside the r7rs fixtures, and in
turmeric-spices one module did (`glsl/shaders`, `glsl-cat4`) plus 38 test and
example files, most of them `slot-new` of `ecs/entity`. Those gained their
`:refer` entries in the same change; the edits also build on a `tur` without
this fix.

Pinned by `tests/fixtures/module-same-name-exports-by-alias`,
`module-same-name-exports-refer-one`,
`errors/import-refer-does-not-admit-other-exports` and
`errors/import-alias-does-not-admit-plain-name`.
