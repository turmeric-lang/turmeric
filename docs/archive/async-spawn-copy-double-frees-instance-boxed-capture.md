# A multi-spawned lambda in a generic function double-frees a capture boxed per instance

**Status: RESOLVED 2026-11-29** (found and fixed the same day) -- see
[Resolution](#resolution).

**Severity: high (double free; on `main` since 2026-11-28).** A let-bound
lambda in a generic function, spawned more than once with some spawn not
awaited where it is written, whose captures include a value typed by a type
variable: at an instance where that type is a by-value struct, the program
frees one heap box twice.

Found 2026-11-29 while extending
[async-capturing-body-env-never-freed](../reported/async-capturing-body-env-never-freed.md)'s
shared env to a closure another lambda captures.

## Repro

````turmeric
(defstruct P [a : int b : int])
(defn gid [T] [x : T] : T x)
(defn copied [T] [v : T k : int] : int
  (let [body (fn [] : int (let [q (gid v)] (* k 2)))]
    (+ (drive (async body)) (drive (async body)))))
(defn main [] : nil
  (println (copied (P 3 4) 5)))
````

(`drive` is the helper `tests/fixtures/async-shared-env-generic-capture`
defines: it runs a future to its value and frees it.) Built with
`-fsanitize=address`:

```
ERROR: AddressSanitizer: attempting double-free on 0x502000000010
    #1 drop_glue___env_41__cbox_v
```

## Root cause

A lambda inside a generic is emitted once, against an env layout every
instance shares, where a capture typed by a type variable is one int64 carrier
word. An instance at a by-value struct heap-boxes the struct into that word
and points the env box's HEADER at a glue variant that frees the boxed struct
before the env
([erased-capture-aggregate-box-never-freed](erased-capture-aggregate-box-never-freed.md),
`drop_glue_<env>__cbox_<fields>`, `src/compiler/emit_expr.c`).

The eighth narrowing of the async report gives each spawn of a multi-spawned
closure a byte COPY of its env box, header included, when the env's glue
"frees the box and nothing else" (`closure_env_spawn_copyable`). That test
reads the closure, not the instance: it cannot see the variant. So each copy
carried the same boxed-struct pointer under the same header, and the copy's
drop and the original's each freed it.

The same variant broke the shared (counted) env the twelfth narrowing added on
this branch: the fill overwrote the box's share glue with the variant, so the
first spawn to settle freed a box the let and the other spawn still held (a
heap-use-after-free). That one never reached `main`.

## Resolution

- A capture whose type mentions a type variable is not copyable
  (`spawn_copy_type_has_tyvar`, in `closure_env_spawn_copyable`). Such an env
  takes the counted box instead: one box, one boxed struct, freed by the last
  holder.
- A counted box that an instance boxed a capture into keeps a share glue in
  its header: a second share glue, `__share_drop_glue_<env>__cbox_<fields>`,
  that drops a reference and runs the instance's variant at zero
  (`emit_share_glue_fn`).

Pinned by `tests/fixtures/async-shared-env-generic-capture` (leak-checked:
the copy shape, the shared shape, and one with a spawn inside a capturing
lambda, each at a struct and at an `int`).
