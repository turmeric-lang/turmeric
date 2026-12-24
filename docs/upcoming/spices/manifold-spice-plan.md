# `spices/manifold`: from prototype to 1.0

> **Status:** M1-M7 implemented 2026-12-15 in turmeric-spices#141 (one
> commit per phase), which takes tur-manifold to 1.0.0 and adds
> tur-manifold-raylib. Where the work departed from this plan, and why, is
> in [Outcome](#outcome-2026-12-15).
> **Open:** the tags (`manifold-v1.0.0`, `manifold-raylib-v1.0.0`; they wait
> for a `tur` release after v0.73.0), Windows and Linux arm64, wiring
> `bench/bench.tur` into a nightly job, and restoring the `60.0` spellings
> `tur fmt` wrote as `6e+01` once its fix is on `main`.
> **Track:** post-v1 -- nothing on the v1 line depends on this spice.
> **Type:** spice work in `../turmeric-spices/spices/manifold/`, plus one new
> bridge spice (`spices/manifold-raylib`). No compiler or stdlib change is
> planned; anything the work turns up in the compiler goes to
> `docs/reported/` here.
> **Sequencing:** M1 first: it closes stale claims and decides the ownership
> question everything after it builds on. M2 through M5 can go in any order
> once M1 has landed, but M2 (getting a mesh out) is the most useful next.

## 0. Summary

`spices/manifold` wraps [Manifold](https://github.com/elalish/manifold)
v3.5.5 through its C API: constructive solid geometry on triangle meshes that
are guaranteed to stay manifold. The prototype was built to settle **how a
solid is owned**, and it did. `Solid` and `SolidVec` are `^linear` opaque
handles, operations consume their operands so expressions nest, and nine
compile-fail fixtures pin the discipline.

What it cannot do yet is most of what a solid modeller is for:

- **No geometry in or out.** You can build a solid and ask for its volume,
  but you cannot render it, export it, or load a mesh from a file or from
  arrays. Nothing it makes can be looked at.
- **No 2D.** Manifold's `CrossSection` (polygons, offsets, 2D booleans) and
  the operations that lift 2D into 3D (`extrude`, `revolve`) and back down
  (`slice`, `project`) are not wrapped. That is how most practical parts are
  modelled.
- **No callbacks.** Level sets (meshing a signed-distance function),
  `warp`, and per-vertex properties all take a C callback.
- **About a third of the C API's solid functions are wrapped** (29 of 82),
  and none of its cross-section or mesh functions. Splits, plane trims,
  Minkowski sums, hulls of points, arbitrary affine transforms, refinement,
  smoothing, bounding boxes, ray casts, and progress and cancellation are
  missing.

There is also catch-up to do. Two compiler gaps the README documents as open
have since been closed in turmeric, the argument in `types.tur` for `^linear`
over `^affine` + `Drop` has lost its main premise, `solid-status` returns a
status-code `:int`, and the `manifold-v0.1.0` tag the README tells people to
install does not exist.

This plan takes the spice through six phases to a 1.0: catch-up and the
ownership decision (M1), mesh I/O (M2), cross-sections (M3), the remaining
3D operations (M4), callbacks (M5), and a raylib viewer in a bridge spice
(M6), then hardening (M7). Each phase is its own PR and its own tag.

## Outcome (2026-12-15)

Every phase landed, measured as it went. These are the places the result
differs from the plan below, which is kept as written.

- **M1.** The spike kept `^linear`. `^affine` + `Drop` freed correctly in all
  six shapes M1.2 named, but silently leaked a handle overwritten by `set!` or
  captured by a closure, which linear rejects (TUR-E0100). `solid-check` lives
  in `manifold/solid`, not `manifold/error`, because it needs `solid-free`.
  The spike also found that a linear value pushed into an inferred
  `(vec-new)` is not checked:
  [linear-value-pushed-into-inferred-vec-is-not-checked](../../archive/linear-value-pushed-into-inferred-vec-is-not-checked.md)
  (fixed 2026-12-24: the push is TUR-E0110).
- **M2.** The file code is C, in `c/manifold/turmanifold.c`: a spice module
  cannot `load` stdlib's `io.tur`. manifold's OBJ reader takes only
  triangles and parses indices with `std::stoi`, which aborts the program on
  an index too large for an `int`; the spice refuses such a file first.
- **M3.** The 2D twins are `section-union`, `section-translate` and so on, not
  `union` under an alias: imports share one namespace, so `cs/union` was the
  3D `union`
  ([module-imports-share-one-namespace](../../archive/module-imports-share-one-namespace.md),
  fixed 2026-12-24).
  `FillRule` and `JoinType` constructors are prefixed (`FillPositive`,
  `JoinRound`). The `Csg` typeclass of section 5 is moot until that report is
  fixed.
- **M4.** v3.5.5 deprecates the explicit normal index: `calculate-normals`
  uses manifold's standard slot, which it records, so `solid->mesh` carries
  the normals and there is no `-with-normals` variant. `ray-cast` returns a
  linear `RayHits` rather than a `(Vec RayHit)`, so the list is owned like
  everything else. `original-id` is an `(Option int)`.
- **M5.** The spike's answers: doubles cross as doubles (an effect-annotated
  function parameter arrives as a fat closure; the trampoline calls its thunk
  as the compiler does), and pure and allocating closures called from
  oneTBB's workers are clean under ASan and ThreadSanitizer. So
  `level-set-par`, `warp` and `set-properties` shipped. Callbacks are typed
  `#fx{}` (effects refused at compile time) and taken `^borrow` (without it
  a capturing closure leaked its environment per call). `warp` takes one
  function per coordinate, so no struct crosses the C boundary. A
  TSan-only release/acquire pair stands in for oneTBB's join, which TSan
  cannot see. Sentinel arguments became `(Option ...)`.
- **M6.** Also `render-png`, a hidden-window render to a file; the model
  carries a small lit shader because raylib's default does no lighting.
- **M7.** `with-solid` still needs a body that produces a value: a
  `defer`-based macro was refused
  ([defer-of-linear-consume-counts-at-registration](../../archive/defer-of-linear-consume-counts-at-registration.md);
  fixed 2026-12-24, so a `tur` with that fix can take the macro).
  oneTBB is kept; measured, it doubles the build (19 s / 117 MB against
  10 s / 25 MB on eight cores), and a project cannot turn off a dependency's
  `:cmake-deps` option anyway. `tur fmt` was found printing `60.0` as `6e+01`
  and fixed ([fmt-rewrites-float-literals-in-exponent-form](../../archive/fmt-rewrites-float-literals-in-exponent-form.md)).

## 1. What exists today

Verified against turmeric-spices `origin/main` at `880604a` (2026-12-15).

### 1.1 The prototype (0.1.0)

| Module | Contents |
|---|---|
| `manifold/types` | `Solid`, `SolidVec`: `(defopaque ^linear ... :int)` |
| `manifold/solid` | constructors `cube` `cylinder` `sphere` `tetrahedron` `empty-solid`; booleans `union` `difference` `intersection`; transforms `translate` `rotate` `scale` `mirror`; `hull`; `solid-copy` `solid-free` `with-solid`; queries `volume` `surface-area` `genus` `num-vert` `num-edge` `num-tri` `empty?` `solid-status` `solid-ok?` `status-name` |
| `manifold/batch` | `solid-vec-new` `solid-vec-push!` `solid-vec-len` `solid-vec-get` `solid-vec-free` `union-all` `intersection-all` `hull-all` `decompose` |

The ownership convention, which every later phase keeps:

| Kind | Example | `Solid` argument |
|---|---|---|
| Constructor | `cube` | none; returns a fresh one |
| Operation | `union`, `translate` | **consumed**; returns a fresh one |
| Query | `volume` | `^borrow` |
| Copy | `solid-copy` | `^borrow`; returns a second handle sharing the geometry |
| Release | `solid-free` | consumed |

Tests: `tests/manifold/solid_test.tur` and `batch_test.tur` (31 tests, run
under ASan and LeakSanitizer in CI via `TUR_SANITIZE_PROGRAMS=1`), and
`errors/run.sh` with nine compile-fail fixtures that pin a diagnostic code
plus a substring naming the binding at fault.

Build: `:cmake-deps` fetches Manifold v3.5.5 with `:targets ["manifoldc"]`,
`MANIFOLD_PAR=ON` and `MANIFOLD_USE_BUILTIN_TBB=ON`, all static. A cold
`tur fetch` takes about 3 min 45 s serial (about 65 s with
`CMAKE_BUILD_PARALLEL_LEVEL=4`) and leaves about 535 MB under `cmake/build/`.
`MANIFOLD_CROSS_SECTION` and the C API's OBJ reader and writer are on by
default in v3.5.5 (`MANIFOLD_NO_IOSTREAM` defaults OFF), so M2 and M3 need no
new build options.

### 1.2 What has gone stale since the prototype

1. **The README's "What the checker does not catch" table is out of date.**
   Both shapes it lists are compile errors on turmeric `main` since
   2026-11-28:
   - `(volume (cube 1.5 1.5 1.5 true))` -- a fresh linear temporary lent to a
     `^borrow` slot -- is TUR-E0100 ("lent to a ^borrow parameter of
     'volume' and then dropped without being consumed").
   - A `Solid` in a field of a non-`^linear` struct is TUR-E0100 at the field;
     in a vector literal or another phantom slot it is TUR-E0110; in a
     generic container such as `(Option Solid)` the container is linear.

   See [linear-values-without-a-binding-are-not-checked](../../archive/linear-values-without-a-binding-are-not-checked.md)
   and [linear-value-in-a-generic-container-is-not-checked](../../archive/linear-value-in-a-generic-container-is-not-checked.md).
   The README and the `types.tur` header still call the first report open and
   link it under `docs/reported/`. The comment in `errors/run.sh` about not
   pinning those shapes no longer applies either.

2. **The case for `^linear` over `^affine` + `Drop` has lost its premise.**
   `types.tur` says linear was chosen because "a function that takes an
   affine handle by value and never uses it compiles and leaks it". That was
   fixed on 2026-11-27 for Turmeric-bodied functions
   ([owned-drop-parameter-is-never-dropped](../../archive/owned-drop-parameter-is-never-dropped.md)).
   The choice needs to be made again on current evidence; M1.2 does that.

3. **`solid-status` is a status-code `:int`.** It returns a raw
   `ManifoldError` and `status-name` maps it to a string. That is the
   "tagged union as `:int`" shape the repo's typing rule rules out.

4. **The install snippet does not work.** The README pins
   `:ref "manifold-v0.1.0"`; `git ls-remote --tags` shows no `manifold-*` tag.
   The spice also needs a `tur` newer than v0.73.0 (the `:cmake-deps` C++
   runtime and oneTBB link fixes from turmeric#1486), and v0.73.0 is still
   the latest release, so no released `tur` can build it yet.

### 1.3 The neighbours

- **`spices/sdf-raylib`** models with SDF expression trees, meshes them by
  marching cubes, and writes STL, OBJ and glTF. Its handles are `:int`, and
  depending on it would pull raylib into every manifold user. This plan does
  not depend on it. Its exporters show the file formats; M5's level set is
  the place the two could meet later.
- **`spices/raylib`** has a `^linear Model` and `draw-model`, but no way to
  build a mesh from vertex arrays (`load-mesh` is `GenMeshCube`). M6 does
  that upload in the bridge spice's own inline C.
- **`stdlib/numvec.tur`** has `F32Vec`, `F64Vec`, `I32Vec` (all
  `^affine` + `Drop`), which match MeshGL's `float*` / `uint32_t*` arrays.
  They are the array type for mesh data in and out (M2) and for polygon
  points (M3).
- **`spices/linalg`** has dense general matrices, not a 3D affine type. A
  dedicated `Affine3` struct (M4) fits better than depending on it.

## 2. Design decisions that span phases

### 2.1 One owned handle per Manifold object kind

Every C object Manifold hands back that must be deleted gets its own
`defopaque` type with the same owner discipline as `Solid`:

| Type | C object | Phase |
|---|---|---|
| `Solid`, `SolidVec` | `ManifoldManifold`, `ManifoldManifoldVec` | M0 |
| `Mesh` | `ManifoldMeshGL` | M2 |
| `CrossSection`, `CrossSectionVec` | `ManifoldCrossSection`, `...Vec` | M3 |
| `Polygons` (internal only, see M3) | `ManifoldPolygons` | M3 |
| `ExecContext` | `ManifoldExecutionContext` | M5 |

Small value results do **not** become handles. A bounding box, a rectangle,
a ray hit and a point are copied out into a by-value `defstruct` of floats
(`Box3`, `Rect2`, `RayHit`, `Vec3`), and the C object is freed inside the
wrapper. Nothing about them needs an owner.

The handle kind (linear or affine + Drop) follows whatever M1.2 decides for
`Solid`, so the spice has one rule throughout.

### 2.2 Operations keep consuming their operands

Whatever M1.2 decides, the convention in 1.1 stays: operations consume,
queries borrow. It is what makes
`(difference (cube ...) (cylinder ...))` nest without names, and every new
operation (`extrude`, `split`, `minkowski-sum`, `cs-offset`) follows it.
`extrude` and `revolve` consume their `CrossSection`; `slice` and `project`
borrow their `Solid`, because they are queries that return a new 2D object.

### 2.3 Errors are values, and failures become `Result`s

Manifold never fails an operation outright. It returns an empty solid that
carries a `ManifoldError`, and later operations pass that error along. The
spice keeps that model, but gives the code a real type:

```turmeric
(defdata SolidError
  (NonFiniteVertex)
  (NotManifold)
  (VertexIndexOutOfBounds)
  (PropertiesWrongLength)
  (MissingPositionProperties)
  (MergeVectorsDifferentLengths)
  (MergeIndexOutOfBounds)
  (TransformWrongLength)
  (RunIndexWrongLength)
  (FaceIdWrongLength)
  (InvalidConstruction)
  (ResultTooLarge)
  (InvalidTangents)
  (Cancelled))
```

- `solid-status [^borrow s : Solid] : (Option SolidError)` replaces the
  `:int` version.
- `solid-check [s : Solid] : (Result Solid SolidError)` consumes the solid
  and hands it back when it is valid, or frees it and returns the error. It
  forces evaluation of the lazy CSG tree, so it is also the natural point to
  attach an `ExecContext` (M5).
- `error-name [e : SolidError] : cstr` replaces `status-name`.
- Fallible constructors whose input comes from outside (`mesh->solid`,
  `read-obj`, `read-stl`) return `(Result Solid SolidError)` directly
  instead of an empty solid with an error inside. A file that cannot be read
  or parsed gets its own error, so those functions return
  `(Result Solid MeshIoError)`, where `MeshIoError` wraps either a
  `SolidError` or an I/O or parse failure.

`(Result Solid E)` is linear-checked since 2026-11-28, so the `Ok` arm owns
the solid and dropping the result is TUR-E0100.

### 2.4 Module layout and names

New modules sit beside the existing ones; nothing is renamed:

```
manifold/types          all handle types and value structs (Box3, Vec3, ...)
manifold/solid          3D constructors, operations, queries   (grows in M4)
manifold/batch          SolidVec and batch operations          (unchanged)
manifold/error          SolidError, MeshIoError, solid-check   (M1)
manifold/mesh           Mesh, solid<->mesh, arrays in and out  (M2)
manifold/io             OBJ and STL read and write             (M2)
manifold/cross-section  CrossSection and its operations        (M3)
manifold/extrude        extrude revolve slice project          (M3)
manifold/sdf            level-set warp set-properties          (M5)
manifold/context        ExecContext, progress, cancel          (M5)
manifold/quality        circular-segment globals               (M4)
```

`manifold/cross-section` uses the same short names as `manifold/solid`
(`union`, `difference`, `translate`, `hull`, ...), so they are imported with
an alias: `(import manifold/cross-section :as cs)` gives `cs/union`. A
`Csg` typeclass that dispatches `union` on both types would be nicer, but
whether typeclass dispatch keeps linear-argument checking exact is unknown.
It is listed in section 5, not planned.

### 2.5 Callbacks run sequentially

Manifold with `MANIFOLD_PAR=ON` calls `level_set`, `warp` and
`set_properties` callbacks from oneTBB worker threads. Nothing in Turmeric
documents calling a Turmeric closure on a thread the runtime did not start,
and regions, the escape note and allocation all assume it did. M5 therefore
calls the `_seq` variants (`manifold_level_set_seq`) and, where Manifold has
no sequential variant (`warp`, `set_properties`), needs a measured answer
before it ships. See M5 and section 5.

## 3. Phases

Each phase is one PR against turmeric-spices, bumps `:version` in
`build.tur`, updates `:exports` and the README's ownership table, adds
LeakSanitizer-run tests under `tests/manifold/` and a compile-fail fixture
under `errors/` for every new handle type (at least: leaked, used after
free), and is tagged `manifold-vX.Y.0` after it merges. Float probes in the
tests use values with a non-zero fractional part (`1.5`, `0.75`), as the
prototype's do.

### M1 -- catch-up and the ownership decision (0.2.0)

**M1.1 Make the docs true again.**

- README: replace "What the checker does not catch" with what the checker
  now rejects, re-measured on current turmeric `main`. Fix the archive link.
  Same for the header comment in `types.tur`.
- `errors/`: add fixtures for the shapes that are now rejected, and rewrite
  the "What is NOT here" comment in `errors/run.sh`:
  - `manifold-solid-temp-lent-to-borrow.tur` -- `(volume (cube ...))`,
    TUR-E0100, witness `lent to a ^borrow parameter of 'volume'`.
  - `manifold-solid-in-struct-field.tur` -- a `Solid` field in a
    non-`^linear` `defstruct`, TUR-E0100.
  - `manifold-solid-in-vec-literal.tur` -- `[(cube ...) (sphere ...)]`,
    TUR-E0110.
  - `manifold-solid-in-option-dropped.tur` -- `(some (cube ...))` bound and
    dropped, TUR-E0100.

  Take each witness from the actual diagnostic text, not from this plan.
- Install section: say plainly that the spice is untagged and needs a `tur`
  built from `main` until a release after v0.73.0 exists, and give the
  `:path` form for a checkout. Pin `:ref "manifold-v0.2.0"` once M1 is
  tagged, and tag only after a `tur` release that can build the spice.

**M1.2 Decide linear or affine + Drop, and write down why.**

The argument in `types.tur` is out of date (1.2 item 2), so re-run the
measurement that supported it. Build a throwaway `^affine` + `Drop` variant of
`Solid` and run every shape the spice depends on under LeakSanitizer on
current `main`:

1. a temporary lent to a query: `(volume (cube ...))`;
2. an operand consumed by an inline-C operation;
3. a by-value parameter of a Turmeric-bodied helper that ignores it, or
   consumes it on one path;
4. loop accumulation with `(set! acc (union acc part))`;
5. a solid inside `(Result Solid E)` and inside a `SolidVec`;
6. an early `return` and a `?` that leave a live solid behind.

**Recommendation: keep `^linear` unless all six shapes are leak-free and free
nothing twice.** Linear turns a forgotten `solid-free` into a compile error,
which is the main reason to bind a C++ resource through Turmeric rather than
call the C API by hand. If affine passes every shape, switch: modelling code
is nested expressions and queries, and losing `solid-free` and `with-solid`
from every script is a large ergonomic gain. Either way, the outcome and the
measurements go in the `types.tur` header comment, replacing the current
argument. If the spike finds a compiler gap, file it under `docs/reported/`
here and stay linear.

**M1.3 Status as a type.** Land `manifold/error` as in 2.3: `SolidError`,
`solid-status` returning `(Option SolidError)`, `solid-check`, `error-name`.
Keep `solid-ok?`. Remove `status-name` and the `:int` `solid-status`. It is
0.x, so the break is allowed; the changelog entry names both replacements.

**Done when:** the README makes no claim that current `main` contradicts;
`errors/run.sh` pins 13 rejections; the ownership decision is written down
with its measurements; no exported signature uses `:int` for anything but a
count, an index or a segment number.

### M2 -- meshes in and out (0.3.0)

This is the phase that makes the spice usable: a solid you cannot see or
save is a number generator.

**M2.1 `Mesh` and the array boundary** (`manifold/mesh`).

`Mesh` wraps `ManifoldMeshGL`, the 32-bit layout: `float` vertex properties
and `uint32_t` triangle indices, which is what raylib, STL and OBJ want.
`MeshGL64` stays out until someone needs double-precision round-trips.

| Function | Shape |
|---|---|
| `solid->mesh` | `[^borrow s : Solid] : Mesh` (forces evaluation) |
| `solid->mesh-with-normals` | `[^borrow s : Solid normal-idx : int] : Mesh` |
| `mesh->solid` | `[m : Mesh] : (Result Solid SolidError)`, consumes the mesh |
| `mesh-of-arrays` | `[^borrow props : F32Vec n-prop : int ^borrow tris : I32Vec] : (Result Mesh MeshIoError)`, validates lengths |
| `mesh-merge` | `[m : Mesh] : Mesh`, welds coincident vertices (needed after STL import) |
| `mesh-num-vert` `mesh-num-tri` `mesh-num-prop` | `[^borrow m : Mesh] : int` |
| `mesh-props` | `[^borrow m : Mesh] : F32Vec`, a copy |
| `mesh-tris` | `[^borrow m : Mesh] : I32Vec`, a copy |
| `mesh-copy` `mesh-free` | as for `Solid` |

Copies, not views, for `mesh-props` / `mesh-tris`: a view into the
`MeshGL`'s storage would need `(defn ^borrow ...)` view semantics tied to
the mesh's lifetime, and copying a mesh's arrays is cheap next to computing
it. Revisit if M6 shows the copy on a hot path.

**M2.2 File formats** (`manifold/io`).

- **OBJ**, through the C API: `read-obj [text : cstr]` over
  `manifold_read_obj`, and `write-obj [^borrow s : Solid path : cstr]` over
  `manifold_write_obj` with a C callback that writes the buffer to the file.
  The callback is spice-internal C; no Turmeric closure crosses.
- **STL**, in the spice: binary write from a `Mesh` (with per-face normals
  computed in the wrapper), and binary plus ASCII read into
  `mesh-of-arrays` -> `mesh-merge` -> `mesh->solid`. Manifold's own STL and
  3MF support lives in `MANIFOLD_EXPORT`, which pulls in assimp; that is not
  worth the build cost.
- **3MF** is out of scope until there is a concrete user. It would need the
  `zlib` and `xml` spices and is the format slicers prefer, so it is the
  first thing to add after 1.0 if asked for.

Every reader returns `(Result Solid MeshIoError)`. File access uses stdlib
I/O, not hand-rolled `fopen` in inline C, where stdlib has what is needed.

**Tests:** STL and OBJ round-trips keep volume and genus within tolerance;
a mesh with a missing triangle comes back `(Err (NotManifold))`; a truncated
binary STL comes back a parse error, not a crash; `mesh-of-arrays` rejects
an index past the last vertex.

### M3 -- cross-sections and 2D to 3D (0.4.0)

**M3.1 `CrossSection`** (`manifold/cross-section`).

- Constructors: `square [x y : float center : bool]`,
  `circle [r : float segments : int]`, `polygon [^borrow pts : F64Vec]`
  (x0 y0 x1 y1 ..., one contour), `polygons [^borrow contours : ...]` for
  holes, with a `FillRule` ADT (`EvenOdd`, `NonZero`, `Positive`,
  `Negative`), and `cs-empty`.
- Operations, consuming: `union` `difference` `intersection` `hull`
  `translate` `rotate` `scale` `mirror` `simplify`, and
  `offset [cs delta : float join : JoinType miter-limit : float segments : int]`
  with a `JoinType` ADT (`Square`, `Round`, `Miter`, `Bevel`, the four
  values of v3.5.5's `ManifoldJoinType`).
- Batch: `CrossSectionVec` with `union-all` `hull-all` `decompose`, mirroring
  `manifold/batch`.
- Queries, borrowing: `area` `num-vert` `num-contour` `empty?`
  `bounds : Rect2`, and `contours` returning the outline as point arrays.

`ManifoldPolygons` and `ManifoldSimplePolygon` are only ever intermediate
values (the C API's `extrude`, `revolve`, `slice` and `project` speak
`Polygons`, not `CrossSection`). The wrappers convert and free them
internally; they are not exported.

**M3.2 Between dimensions** (`manifold/extrude`).

- `extrude [cs : CrossSection height : float slices : int twist-deg : float scale-x : float scale-y : float] : Solid`
  and a plain `extrude-linear [cs height]`.
- `revolve [cs : CrossSection segments : int degrees : float] : Solid`.
- `slice [^borrow s : Solid height : float] : CrossSection` and
  `project [^borrow s : Solid] : CrossSection`.

**Tests:** extruding a 2.5 x 1.5 square by 0.5 gives 1.875; revolving an
offset square gives the torus volume within tolerance, with genus 1;
slicing a sphere at its equator gives an area near pi r^2; offsetting a
square by 0.25 with `Round` joins adds the right area; a compile-fail fixture
for a leaked `CrossSection`.

### M4 -- the rest of the 3D surface (0.5.0)

All in `manifold/solid` unless noted, following 2.2:

| Group | Functions |
|---|---|
| Splits | `split [a b] : SolidPair`, `split-by-plane [s nx ny nz offset] : SolidPair`, `trim-by-plane [s nx ny nz offset] : Solid` |
| Minkowski | `minkowski-sum`, `minkowski-difference` |
| Hull | `hull-points [^borrow pts : F64Vec] : Solid` |
| Transforms | `transform [s : Solid m : Affine3] : Solid`, with `Affine3` a by-value struct of 12 floats (column-major, as the C API takes them) |
| Composition | `compose [v : SolidVec] : Solid` (no boolean; for disjoint parts), `as-original`, `original-id` |
| Refinement | `refine [s n]`, `refine-to-length`, `refine-to-tolerance`, `simplify`, `set-tolerance` |
| Smoothing | `smooth-out [s min-sharp-angle min-smoothness]`, `smooth-by-normals`, `calculate-normals`, `calculate-curvature` |
| Queries | `bounding-box : Box3`, `epsilon`, `tolerance`, `num-prop`, `num-prop-vert`, `min-gap [^borrow a ^borrow b search-length]` |
| Ray cast | `ray-cast [^borrow s from-xyz to-xyz] : (Vec RayHit)` |
| Quality (`manifold/quality`) | `set-circular-segments!`, `set-min-circular-angle!`, `set-min-circular-edge-length!`, `reset-circular-defaults!` |

`SolidPair` is a `(defstruct ^linear SolidPair [first : Solid second : Solid])`
taken apart with `match`; reading one field with `.first` would drop the
other, which is TUR-E0100 since 2026-11-28. Decide between that and a plain
`(Pair Solid Solid)` once M1.2 has settled the handle kind; pick whichever
needs no `solid-free` of a half the caller did not want.

The quality setters change process-wide state inside Manifold. Their
docstrings say so, and say they are not safe to call while another thread is
building a solid.

### M5 -- callbacks: level sets, warp, properties, progress (0.6.0)

**M5.1 Spike first.** Before any API, answer with a measured test:

1. How a `(fn [float float float] float)` reaches inline C (the
   `tur_poly_fn_t` path in the C integration guide), and whether the three
   doubles and the double result cross it as doubles. Probe with
   non-integral values (`1.25`, `0.375`) and run
   `tests/check-emitted-float-conversions.py` on the spice's emitted C.
2. Whether a capturing closure called from a oneTBB worker thread works at
   all: allocation, the region escape note, `with-region` brackets around the
   call. Expect the answer to be "no", and design for it.

**M5.2 Level sets** (`manifold/sdf`).

`level-set [sdf : (fn [float float float] float) bounds : Box3 edge-length : float level : float tolerance : float] : Solid`,
built on `manifold_level_set_seq`. The C trampoline unpacks the closure from
the context pointer. Docstring: the callback is called on the calling thread,
many times, and must not perform effects. If the spike (M5.1 item 2) shows a
closure that does not allocate can run on worker threads, add a
`level-set-par` that takes a `#fx{}`-pure callback, and only then.

This is also where `sdf-raylib` could meet `manifold`: a bridge that meshes an
`sdf-raylib` expression through `level-set` gives a manifold-checked mesh
that the booleans can use. It is follow-up work, not part of this phase.

**M5.3 Warp and properties.**

`warp [s : Solid f : (fn [float float float] Vec3)] : Solid` and
`set-properties [s : Solid n-prop : int f : ...] : Solid`. Manifold has no
sequential variant of these, so they ship only if the spike shows the
callback is safe on worker threads, or if the wrapper can force the work onto
the calling thread. Otherwise they wait, with a report filed here describing
what blocks them.

**M5.4 Progress and cancellation** (`manifold/context`).

`ExecContext` wraps `ManifoldExecutionContext`: `context-new`,
`context-cancel!`, `context-cancelled?`, `context-progress : float`,
`context-free`, and `with-context [s : Solid ctx : ^borrow ExecContext] : Solid`
to attach it before `solid-check` forces evaluation. Cancellation comes from
another thread by design, so this phase includes a test with a second
Turmeric thread calling `context-cancel!` on a large boolean, and the result
arriving as `(Err (Cancelled))`.

### M6 -- a viewer: `spices/manifold-raylib` (0.1.0)

A separate bridge spice, following `ecs-raylib`, so that `manifold` users do
not fetch raylib and raylib users do not fetch Manifold and oneTBB.

- `solid->model [^borrow s : Solid] : Model`: `solid->mesh-with-normals`,
  then raylib's `Mesh` filled in the bridge's inline C and uploaded with
  `UploadMesh` / `LoadModelFromMesh`. Returns the raylib spice's own `^linear
  Model`, so `draw-model` and `unload-model` work on it unchanged.
- `view [^borrow s : Solid] : void`: a window with an orbit camera, grid and
  axes, closed with Escape. It is the "show me" call for scripts.
- `examples/`: a plate with holes, an extruded and revolved part (M3), a
  level-set gyroid (M5), each viewable.
- Per-part colour: Manifold keeps `original-id` through booleans; colour by
  it through the run index in `MeshGL`, so a union of a red and a blue part
  renders in two colours. This is the feature the SDF plan's comparison table
  said Manifold lacked; check that before claiming it.

Tests that need a window are marked as needing a display and skipped in CI;
`solid->model` vertex and triangle counts are checked headless where raylib
allows it.

### M7 -- hardening to 1.0

- **API review** against the typing rule: no `:int` stand-ins, `bool` for
  flags, ADTs for enums, `(Result ...)` for every fallible constructor.
- **Docstrings:** full blocks on every export, including `Since:` with the
  phase tag; regenerate the spice's API docs.
- **Guide:** `docs/guides/manifold-guide.md` in turmeric-spices (spice
  guides live there, per
  [spices-guide-coverage-plan](spices-guide-coverage-plan.md)): ownership,
  the 2D to 3D workflow, file formats, threading, the viewer. Every turmeric
  snippet gets its sweet-exp twin, checked by `tools/check-guide-pairs.tur
  --spices`.
- **Platforms:** CI covers Linux x86-64 and macOS arm64. Measure Windows
  (MinGW and a static oneTBB) and either add it to CI or say in the README it
  is unsupported. Linux arm64 likewise.
- **Fetch cost:** about two-thirds of the cold-build translation units are
  oneTBB. Measure `MANIFOLD_PAR=OFF` (no oneTBB at all) and, if the
  single-threaded slowdown is acceptable for typical part sizes, document how
  a project can override the option. Record the numbers either way.
- **Licensing:** re-check the README's table against v3.5.5 plus anything
  new these phases link (none is planned; the bridge spice links raylib,
  zlib-licensed).
- **Benchmarks:** a fixed set (two 32k-triangle spheres, a 100-part
  `union-all`, a level-set gyroid) timed in CI's nightly run, so a Manifold
  bump that regresses shows up.
- Tag `manifold-v1.0.0` and `manifold-raylib-v1.0.0`.

## 4. What is deliberately out

- **`MeshGL64`** and double-precision export: no user yet.
- **3MF, glTF, PLY:** after 1.0, on request (2.2 above). The viewer covers
  looking; STL covers printing; OBJ covers interchange.
- **A Manifold version bump** during this plan. v3.5.5 stays pinned until
  M7, so a behaviour change upstream cannot mix with a wrapper change. Bump
  as its own PR afterwards.
- **An OpenSCAD-style DSL.** The function API is the product; a DSL on top of
  it is a different plan if wanted.

## 5. Risks and open questions

- **The ownership spike (M1.2) could reverse the prototype's choice.** That
  is intended: the evidence it rested on is gone. The cost of switching is
  highest now, before any user, and grows with every phase, so M1 goes first.
- **Callbacks on worker threads (M5).** If Turmeric closures cannot run on
  oneTBB threads, level sets still ship (sequential variant) but `warp` and
  `set-properties` may not. That would be a compiler/runtime question, filed
  here, not a spice bug.
- **A `Csg` typeclass over `Solid` and `CrossSection`.** It would let one
  `union` serve both. Whether a typeclass method keeps exact linear-argument
  checking (consumed once, not duplicated through the dictionary) is
  unmeasured. Try it after M3 if the `cs/` alias reads badly in real models.
- **Lazy evaluation hides cost.** A long chain of booleans is free until the
  first query. `solid-check` and `ExecContext` (M5.4) make the evaluation
  point explicit; the guide should say where the time goes.
- **The `tur` release dependency.** Until a `tur` after v0.73.0 is released,
  only people building `tur` from `main` can use the spice. That does not
  block the work, but it blocks the first tag being useful.

## 6. References

- Spice source: <https://github.com/turmeric-lang/turmeric-spices/tree/main/spices/manifold>
- Prototype PR: turmeric-lang/turmeric-spices#137
- Manifold C API at the pinned version:
  <https://github.com/elalish/manifold/blob/v3.5.5/bindings/c/include/manifold/manifoldc.h>
- Resolved reports the prototype produced or relies on:
  [linear-values-without-a-binding-are-not-checked](../../archive/linear-values-without-a-binding-are-not-checked.md),
  [linear-value-in-a-generic-container-is-not-checked](../../archive/linear-value-in-a-generic-container-is-not-checked.md),
  [owned-drop-parameter-is-never-dropped](../../archive/owned-drop-parameter-is-never-dropped.md),
  [affine-drop-handle-consumed-in-one-branch-double-frees](../../archive/affine-drop-handle-consumed-in-one-branch-double-frees.md),
  [cmake-dep-cxx-runtime-not-linked](../../archive/cmake-dep-cxx-runtime-not-linked.md)
- Earlier solid-modelling plan (SDF, raylib):
  [solid-modeling-sdf-raylib-plan](../../archive/history/solid-modeling-sdf-raylib-plan.md)
- [Typing handles, callbacks and results](../../guides/typing-handles-callbacks-results-guide.md),
  [C integration guide](../../guides/c-integration-guide.md) (callbacks from
  inline C)
