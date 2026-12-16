# Imported modules share one namespace: `:refer` does not restrict, an alias does not qualify, and the last import wins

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
