# owned-non-mut-global-container-elements-untracked

Severity: high (use after free under `--enable=owned-containers`, plus two
leaks). Found and resolved 2026-12-06.

A global container declared without `^mut` still has mutable contents:
`vec-push!`, `vec-pop!` and `mutmap-take!` all work on it, and under the
flag its elements are owned. A take hands the element to its caller, and
the caller's drop frees it. But such a global was no place, because places
needed `^mut` (`ov_container_place_kind`, `ov_struct_place_def`,
`src/compiler/elab_owned.c`). So the check that refuses a read of a place's
element held across a take (`ov_place_read_check`, and the takes facts keyed
by `owned_place_id`) never ran for it:

```turmeric
(defstruct NV [q : int tags : (Vec int)])
(defn mk [q : int] : NV (NV q (vec-of q)))
(def gv : (Vec NV) (vec-new))                ; no ^mut

(defn popper [^borrow x : NV] : int
  (do (vec-pop! gv) (vec-len (.tags x))))

(defn main [] : int
  (vec-push! gv (mk 1))
  (vec-push! gv (mk 2))
  (println (popper (vec-get gv 1)))          ; heap-use-after-free
  0)
```

The same program with `(def ^mut gv ...)` was refused (TUR-E0720). The
non-`^mut` spelling is the natural one for a registry
(`(def handlers (mutmap-new))`), since a container is a mutable handle.
Other variants freed under the read too:

- a `let`-bound read passed to `popper`;
- a read handed to a function value that pops `gv`;
- a struct global `(def gs (St (vec-new)))` whose field container is popped.

Two leaks came with it:

- a closure replaced in a non-`^mut` registry by `mutmap-set!`;
- a handler that deletes itself from the registry while it runs.

Both are freed on a place, through its counted reads.

Several of the use-after-free variants had been refused before, but only by
accident. `ov_type_reaches` gave up on any non-generic ADT and answered "may
reach", which refused every function-value call with a struct argument
across a held read. That answer was also a false refusal for locals and
parameters, as in this shape:

```turmeric
(defstruct NV [q : int tags : (Vec int)])
(defstruct St [xs : (Vec NV)])
(defn tot-st [^borrow s : St f : (fn [^borrow NV] int)] : int
  (f (vec-get (.xs s) 0)))      ; TUR-E0720, although the caller-side
                                ; check covers what `f` may drop
```

## Resolution

- A global declared without `^mut` whose elements own something
  (`ov_elem_desc`, or closures) is a container place, and a struct global is
  a struct place, with or without `^mut`. Each keeps the fresh-initializer
  requirement. It is never reassigned: the `set!` place rewrite and its R2
  note are guarded on `is_mut` (`src/compiler/elab_forms.c`), so a `set!` of
  one still gets the base language's "immutable; use ^mut" error. Only the
  read and take checks, counted closure reads and thread exit apply to it.
- A `^mut` place that is both kept (returned by a getter, bound by a
  `let`, stored) and freed through (a `set!`, a `vec-set!`) is refused,
  since the kept copy would outlive the free. A place without `^mut` has no
  `set!`, so only its discards free, and a refusal there would be a new
  one: such a program compiled before. So a kept place without `^mut`
  frees nothing its discards replace -- it leaks it, as it did before it
  was a place. `ov_place_go_leaky` puts back the calls it had pointed at
  the freeing `-o` twins, and later discards are left as written.
- `ov_type_reaches` walks a type without parameters through its own
  constructor fields, instead of answering "may reach". `tot-st` compiles;
  a caller that hands it a global together with a callback that pops that
  global is refused at the call (`ov_held_call_check`).

Fixtures:

- `owned-non-mut-global-places` (`requires.leak-check`): a registry whose
  handler is replaced, a handler that deletes itself, a struct-of-containers
  world, a stack of vectors and a cache.
- `errors/owned-non-mut-global-elem-held-across-take`: the program above.
- `owned-non-mut-global-kept-and-replaced`: a Vec and a registry, each
  handed out by a getter and replaced into (no leak check: what the
  discards replace leaks by design).
- `owned-borrow-struct-callback` (`requires.leak-check`): `tot-st` over a
  local.
