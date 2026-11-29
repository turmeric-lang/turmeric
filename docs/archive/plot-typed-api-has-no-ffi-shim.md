# plot's typed API has no FFI shim, so notebook plot cells fall back to the interpreter and stop at its first inline-C body

**Severity:** medium (regression). Since 2026-10-10
([notebook-cells-cannot-call-inline-c-spices](../archive/notebook-cells-cannot-call-inline-c-spices.md))
a notebook cell calls plot compiled, through the spice image the session
attaches. plot's Renderer-typeclass rework (turmeric-spices#113) gave its
public API real types, and those types have no FFI class. So the
constructors and `plot-write-png` get no `__ffi` shim, the binder leaves
their interpreted defns in place, and the first inline-C body they reach is
refused. Every cell of `plot-walkthrough` and the last cell of
`data-analysis` fail. The `linalg`, `stats` and `frame` walkthroughs are
unaffected and run.

Filed 2026-11-28, found while closing the callback item of that report (a
cell's `defn` as a C callback now works; it is not what fails here).

> Status: **resolved 2026-11-29** -- an existential crosses as the
> compiled box's word, a `(Vec T)` as class `'V'` (`:vec`) marshalled by
> its element, and a private `^export-as` defn keeps external linkage, without
> which plot's image never loaded on Linux at all. Every cell of all six
> example notebooks runs; see "Resolved 2026-11-29" at the end.

## Repro

From `turmeric-spices/spices/notebook`, with a `tur` built from `main`:

```
tur build . -o /tmp/tur-nb
ASAN_OPTIONS=detect_leaks=0 /tmp/tur-nb check examples/plot-walkthrough.tur.md
```

```
[] ERROR: eval: inline-C not supported in interpreter mode (function uses a native C implementation; run it with `tur build`/`tur run` instead of `--interpret`)
```

The image itself builds and binds 154 plot exports
(`tur build --shared --bundle-deps spices/plot`). The ones a cell calls are
not among them:

```
plot/decor/axes       -> plot__decor__axes      :: () -> :any
plot/point/points     -> plot__point__points    :: (:any :any :cstr) -> :any
plot/line/function    -> plot__line__function   :: (:fn :float :float :int :any :cstr) -> :any
plot/core/plot-write-png -> plot__core__plot_hywrite_hypng :: (:any :any :cstr) -> :ptr
```

(`ASAN_OPTIONS=detect_leaks=0` because a Debug `libturi` is ASan-built and
the images' own allocations are reported at exit; it does not change the
cell result.)

## Root cause

`ffi_shim_class_for_type` (`src/compiler/emit_module.c`) admits scalars,
opaque handles (`LineStyle`, `PlotOpts` -- these are fine), by-value records
and, since 2026-11-28, `^fat` callbacks. Two of plot's slot types are none
of those, so the export gets class `'?'` and no shim:

- **`AnyRenderer`**, `(exists [a] [(Renderer a)] a)`: every constructor's
  result and the element type of `plot-write-png`'s first parameter. In C a
  `void *` box.
- **`(Vec T)`** parameters: `(Vec Point)` for `points` and `lines`,
  `(Vec Bar)` for the histograms, `(Vec float)` for `density`, and
  `(Vec AnyRenderer)` for `plot-write-png`. In C a vec pointer (or the
  int64 word).

Callbacks are not part of it: `function`'s callback is a supported `:fn`
slot, which a cell's `defn` crosses.
Installing the JIT FFI provider in the notebook would not help either: an
export without a `__ffi` shim is never bound in an embedder
(`tur_ffi_install_spice_bindings_owned`, `src/turi/ffi_thunk.c`), whatever
call path it would then take.

Both are pointer-sized words in C, so the shim itself would be trivial. What
is not trivial is the interpreter side:

- a cell's `(vec-of (Point 0.0 0.1) ...)` holds interpreter records, while
  compiled code reads a `(Vec Point)` whose elements are boxed C records
  (`container_elem_form`, `src/compiler/types.c`) -- a word class would hand
  plot pointers to the wrong layout;
- an `AnyRenderer` made by an interpreted constructor is the interpreter's
  pack, not the C box, so the two cannot be mixed either; and
- turning such results into bare words would take away what a cell can do
  with a value that interprets fine today.

## Fix directions

1. **`AnyRenderer` as a word, end to end.** Class an existential result or
   argument `'i'`: a cell gets the compiled box and only ever hands it back
   to plot. Once every constructor and `plot-write-png` are bound, no
   interpreter-made pack reaches compiled code. A cell that `open`s one
   would then fail, which no example does.
2. **Marshal `(Vec T)` at the boundary.** Build a C vec from the cell's vec
   per call, packing each record element with the `:record` machinery
   (`tur_eval_agg_to_bytes`) into the element box the compiled code expects,
   and the reverse for a `(Vec T)` result. Words and floats need only the
   element copy. Check first whether the interpreter's vec of words already
   has the C layout: the 2026-10-10 frame work relied on a cell's `vec-of`
   and `cons` building the layouts frame reads.
3. **Interim:** mark the plot cells `eval=false` in the example notebooks,
   as the function cell already was, so `nb check` passes on what does run.

## Resolved 2026-11-29

Directions 1 and 2, plus a third wall the report did not see.

- **plot's image did not load on Linux.** `^export-as` gave a defn a
  stable C name but not external linkage, so plot/core's private
  `__ctx-line-style` (`plot_ctx_line_style`, which every module's per-kind
  inline C `extern`-declares) was `static` in its unit. An executable build
  compiles the modules as one unit and never noticed; a `--shared` image is
  a unit per module, left the name undefined, and the loader's
  `dlopen(RTLD_NOW)` refused the whole image -- so on Linux none of plot's
  exports were ever bound, whatever their types (macOS binds lazily, which
  is presumably where "binds 154 exports" was seen). `^export-as` now
  implies `^used` (`elab_fns.c`).
- **An existential is a word.** `ffi_shim_class_for_type`
  (`src/compiler/emit_module.c`) classes `TY_EXISTS` `'i'`: in C it is the
  `void *` box (`repr_of` REPR_HEAP_PTR), so the shim casts it as it casts
  an opaque handle and the manifest spells it `:any`. A cell holds the box
  a compiled constructor made and hands it back. An `open` of one in the
  session computes with the box's address rather than refusing -- filed as
  [interp-open-of-compiled-existential-is-silent](../reported/interp-open-of-compiled-existential-is-silent.md).
  Callback signatures admit it too, so a callback over a renderer would
  cross.
- **A `(Vec T)` is class `'V'`**, spelled `:vec`, for an element that is a
  word (int, pointer, opaque handle, existential), a `float`, a `cstr`, a
  `bool` or a by-value record that compiled code keeps boxed
  (`ffi_vec_elem_supported`). The shim treats it as `'i'`; the host side
  does the work (`src/turi/ffi_thunk.c`):
  - The interpreter's vec box begins with the same `{data, len, cap}`
    words stdlib's bodies read, and its cells are already the compiled
    form of a word, a float's bits or a `cstr`. So a vec of those crosses
    as itself -- one vec, what either side pushes the other sees -- after a
    check that no cell is an interpreter record or closure, with bool cells
    normalised to 0/1. Afterwards every cell gets the element's tag
    (`turi_vec_retag_all`): a float compiled code pushed came back an int.
  - A vec of records is copied into the compiled layout, a malloc'd box of
    the record's C bytes per cell (`tur_eval_agg_to_bytes`), and the copy is
    kept with the binding until the env is freed, since compiled code may
    keep it (`points` stores it in its renderer). If compiled code changed
    its length or cells, the session's vec is refilled from it after the
    call. A record the session pushes later is not seen by a compiled
    holder of the copy: a snapshot.
  - A `(Vec T)` result becomes a fresh session vec. The compiled vec is not
    freed: the signature does not say whether the export made it or hands
    out one it keeps.
  - The element type comes from the module's own defn when it is imported,
    as records' layouts and callbacks' signatures already did
    (`ffi_note_export_vecs`, `src/turi/eval.c`); before that a call says to
    import the module.
- **A vec compiled code may keep is pinned.** With scratch promotion on
  (`tur repl`), the eval-boundary sweep frees every tracked collection no
  session value reaches -- including a vec only a compiled renderer holds,
  as `(density (col->floats ...) ...)` leaves its samples.
  `turi_env_pin_collection` marks the vec's tracking node when it crosses,
  and the sweep, the scratch promotion and the r7rs reclaim treat a pinned
  box as a root (`TuriCollBuf.pinned`). It is freed at teardown or by an
  explicit `vec-free`, like any other.

Every cell of the six example notebooks checks clean, the function cell of
`plot-walkthrough` included (it was `eval=false`); its PNG is
byte-identical to the one a compiled program writes from the same calls.
Pinned by ctest `tur_embed_attach_spice`: a pack out and back and a
`(Vec AnySh)` of packs; vecs of records, floats, cstrs and bools; a push
compiled code makes into a float vec and into a record vec, each seen by
the session, and each returned as a `(Vec T)` result; a vec compiled code
keeps surviving the sweeps of a promoting env (with the pin removed it is a
use-after-free); and another module's inline C calling a private
`^export-as` defn (with the linkage fix reverted, `dlopen` refuses the
image).

## Follow-up 2026-11-29: the element kinds the first cut left out

The first cut left a vec of vecs, of functions and of `float32` without a
class, and a record's vec field half done. Looking into the last turned up a
silent bug: a record's `(Vec Point)` field crossed as the session's vec of
INTERPRETER records, which compiled code read as boxes (garbage, measured);
and a record result's `(Vec float)` field reached the session as the compiled
vec with no element tags, so its floats read back as ints. All of it now goes
through one recursive description per slot, `TurFfiValSpec`
(`src/turi/ffi_thunk.h`), noted from the module's defn on import:

- **`(Vec float32)`**: a compiled cell is the float's 32 bits, the session's a
  double, so it crosses as a converted copy (narrowed in, widened back, and
  written back if compiled code changed it).
- **A parameter's `(Vec (fn ...))`**: a compiled cell is a fat closure handle
  -- the protocol a `^fat` parameter already uses -- so the image carries a
  `<export>__ffi_cb<k>` trampoline for the element's signature and the
  session boxes each function around it, in a copy. Write-back maps a handle
  back to its session function.
- **`(Vec (Vec T))`**: an inner vec's header is the session's, so a vec of
  word vecs is shared and pinned all the way down; one with records,
  float32s or functions inside is copied deep.
- **A record's vec fields**, its own and those of records it holds by value
  (linalg's `lufac` holds two `mat`s): each field's word is marshalled as a
  vec slot is -- pinned when shared, copied when not -- at the byte offset and
  field path the import records (`ffi_val_rec_fields`, `src/turi/eval.c`).
  The emitter admits a record only when every such field is a vec it could
  carry (`ffi_record_vec_fields_ok`); a record that holds a vec of functions
  is declined rather than marshalled wrong.
- **A vec of words compiled code made** -- a `(Vec float)` result, a `mat`'s
  data -- is read in place rather than copied: it stays compiled code's
  (linalg's `mat-free` frees it, and an earlier draft that copied it into a
  session vec double-freed at teardown), its cells get their element tags,
  and it is marked foreign (`turi_vec_mark_foreign`), so the session's
  `vec-free` frees it as the bare `{data, len, cap}` header it is.

Pinned by `tur_embed_attach_spice`'s fourteen further exports: float32 out
and back, a vec of session functions (named and capturing) called from
compiled code and shortened by it, vecs of float vecs and of record vecs, an
inner vec compiled code pushes, a `(Vec Pf)` field alone and in a
`(Vec Grp)`, a `(Vec float)` field in and out, a record field's vec
compiled code keeps surviving the sweeps, and a compiled vec freed by the
session's `vec-free`. With the field marshalling removed, the record checks
read back `9e-310` and the pinned field crashes.

Still not done:

- **A function compiled code makes, in a vec.** A `(Vec (fn ...))` result,
  and a write-back that finds a function the session did not make, are
  refused: the session has no way to call a compiled closure. That would
  take an invoker per signature in the image -- the trampoline's mirror --
  and nothing wants it yet. Note that compiled code re-boxes a function it
  reads from a vec and pushes again (`(vec-push! fs (vec-get fs 0))`
  allocates a `{drop, __tur_fatshim_*, handle}` wrapper, never freed), so
  even the session's own function comes back unrecognisable that way.
- **`Option` / `Result` slots** (linalg's `eigen-sym`) have no class, as
  before.
- A `cstr` the session made in scratch memory and compiled code keeps
  dangles after a rewind, exactly as a plain `:cstr` argument kept by
  compiled code already does.
- A session vec compiled code FREES (a cell's own `mat` handed to
  `mat-free`) is freed again at teardown: the session cannot know an
  export consumes its argument.
