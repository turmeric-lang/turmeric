# Investigation: the owned-sig spike's last silent leak (captured `^mut` cells)

> Status: Investigated 2026-12-19; leak A built 2026-12-19 (run 32 of the
> plan); leak B built 2026-12-19 as a counted cell (run 33 of the plan; see
> "Leak B, as built" below). Part of the
> [owned-signatures spike](owned-signatures-spike-plan.md). Two leaks, not one:
> a gap in the spike (cheap, the emitter half already exists) and a base-compiler
> leak (a counted cell, more work, small reach today).

## The question

After run 31, two owned fixtures leak under `--enable=owned-sig` and say
nothing: `owned-container-in-mut-cell-dropped` and `owned-vec-push-moves`. The
plan put both down to "a `^mut` local a lambda captures lives in a heap cell
nobody frees". Measuring them shows two different leaks with different fixes.

## How a captured `^mut` is built

`elab_let_mut_to_cell` (`src/compiler/elab_forms.c`) rewrites

```turmeric
(let [^mut v (vec-of 1 2)
      f      (fn [] : int (vec-len v))]
  (set! v (vec-of 1 2 3))
  (f))
```

into a `let` that binds `v` to the initial value, then a hidden
`__tur_mutcell_N` to `(TurMutCell v)` (`stdlib/pair.tur`: `(defstruct ^heap
TurMutCell [A] (v A))`), and re-binds the name as an alias. Every read is
`(.v cell)` and every `set!` is a field store marked `mut_cell_write`. The base
compiler frees the cell box at the `let`'s end when it can prove every lambda
that captured it is dead by then (`let_binding_mut_cell_freeable`,
`src/compiler/emit_expr.c`). It also frees the box from a closure's env when
that one closure owns it (`owned_by_capture`), and from a shared env's glue
(`cell_owned_by_share`). Otherwise the box is never freed.

## Measurements

Built with `-fsanitize=address`, run with leak detection, one fixture function
at a time (each wrapped in its own `main`):

| `owned-container-in-mut-cell-dropped` | flag off | `owned-sig` | `owned-containers` |
| --- | --- | --- | --- |
| `one-write` | 112 B / 4 | 112 B / 4 | clean |
| `loop-writes` | 336 B / 12 | 336 B / 12 | clean |
| `map-writes` | 1,088 B / 4 | 1,088 B / 4 | clean |
| `two-lambdas` | 112 B / 4 | 112 B / 4 | clean |
| `lambda-writes` | 112 B / 4 | 112 B / 4 | clean |
| `reader-passed` | 112 B / 4 | 112 B / 4 | clean |
| `writer-passed` | 464 B / 12 | 464 B / 12 | clean |
| `literal-passed` | 168 B / 6 | 168 B / 6 | clean |
| whole fixture | 2,728 B / 58 | 2,728 B / 58 | clean |

`owned-vec-push-moves`: 344 B / 13 flag off, **8 B / 1** under both `owned-sig`
and `owned-containers`. That one allocation is `ctor_TurMutCell_TurMutCell__int`.

## Leak A: the spike never frees a container held in a cell

In the first fixture the cell box is freed: each lambda is only called, so the
base compiler's proof holds. What leaks is the vector inside it: the one each
`set!` replaces, and the last one. The trace says why:

```
osig: unfreed given 'v' line 14 (type (Vec int), ground)
```

The pass sees the initial `v` handed to the `TurMutCell` constructor, a generic
`^heap` struct it has no free for, and gives it up. It has no rule for a cell as
an owner. So under `owned-sig` this fixture frees **nothing** it allocates: the
counts equal the flag-off ones, byte for byte. This is a gap in the spike, not
in the base compiler.

`owned-containers` frees all eight shapes with `ov_cell_own`
(`src/compiler/elab_ownsig_drops.c`, about 230 lines with its walker). It decides,
per cell, that the cell owns its container, and records it on the cell's binding
(`owned_cell_dropw`, `owned_cell_desc`). The emitter does the rest, and only
where the base compiler already frees the cell. A `set!` drops the value it
replaces (`emit_stmt.c`). The cell's free drops the last value, at scope exit,
from an env's glue and in the CPS reap (`emit_mut_cell_box_free`). A cell that
leaks keeps its value, which is no worse than today.

**Feasibility check (not committed).** For one run, the spike called
`ov_cell_own` on every `let` it walked. The whole fixture went from 2,728 B to
464 B with the right output (`3 30 2 c 8 6 19 11 9`) and no ASan error. Seven of
the eight shapes became clean. The one left, `writer-passed`, hands its
lambda to `call-n`, a Turmeric callee. `ov_cell_own` trusts such a callee only
through `owned-containers`' own callee facts (`ov_param_only_called`,
`ov_facts_final`), which the spike does not compute. So the emitter half works
with the spike as it is; only the decision has to be the spike's own.

**What building it takes.** About 200 lines in `elab_ownsig.c`: the same
conditions as `ov_cell_own`, with the spike's summaries in place of
`owned-containers`' callee facts:

- the cell is built from a fresh container whose elements own nothing;
- each read `(.v cell)` is an argument of a static call that lends it (the
  spike's summary: not consumed, not kept, its value no view of it) and whose
  value is not tracked;
- no other argument of that call can write the cell;
- each `set!` of it stores a fresh container;
- each lambda over it is bound by the `let` and only called, there or by a
  callee whose parameter only calls it (`calls_param` and nothing else).

When those hold, the pass sets the two fields on the cell binding and stops
treating the initial value as given up. Expected: the fixture becomes CLEAN,
as it is under `owned-containers` (owned score 175 to 176). The shapes
`owned-containers` leaves open stay open
([owned-container-in-mut-cell-never-dropped](../reported/owned-container-in-mut-cell-never-dropped.md):
a read beside a write, a lambda that escapes, a cell of containers of
containers, a struct or sum in a cell). It moves no ordinary fixture
that we know of: they are not leak-checked.

**Built (2026-12-19).** `cell_own` in `elab_ownsig.c`, with the conditions
above. Two things the list did not foresee. `vec-of` is not a call: it is a
`let` that binds the first element, fills a local vector in place and hands it
back, so "fresh" looks through a `let`, `do` and `if`, and takes a `let`'s own
local when every other mention of it is lent to a call (`vec-push!`) or thrown
away (`vec-push-each__` ends on the vector itself). And `writer-passed` needed
no callee facts: the spike's summary of `call-n` says it neither takes over nor
keeps its lambda parameter, which is the lending test reads already use. All
eight shapes are clean; so is the whole fixture, with the same output. The
plan's "The rules" and run 32 have the measurements.

## Leak B: a cell orphaned by a freed lambda

In `owned-vec-push-moves`, `^mut i` is captured by a fresh lambda on every turn
of a loop, and each lambda is pushed into a vector that outlives the loop. Under
`owned-sig` the vector and the lambdas in it are freed, but the cell is not.
No one lambda owns it, so `owned_by_capture` does not apply. They escape, so the
`let` cannot prove them dead. The env's glue never touches a cell it does not
own. Flag off, the whole closure leaks, cell included. So this is the
"every leak reveals another leak" shape: freeing the lambdas uncovered the
cell. It is a base-compiler leak; `owned-containers` has it too. It is already
reported:
[owned-place-drop-orphans-captured-mut-cell](../archive/owned-place-drop-orphans-captured-mut-cell.md).

**Reach.** 23 fixtures' programs allocate a captured `^mut` cell (the cell
constructor appears in their emitted C). Under `owned-sig` they were each
built with ASan and run with leak detection, counting the leaked blocks whose
allocation goes through the cell constructor:

- 5 leak nothing.
- 3 leak something else, but no cell.
- 3 are refused under `owned-sig`.
- 11 leak a cell, but always next to something that holds it and is not freed
  either: a generator's state (`gen-capture-mut-shared`, the `seq-builders-*`
  family, `mut-owning-field-struct-captured-by-lambda`), or a closure. There
  the cell belongs to the generator or closure, and would be freed with it.
- **1**, `owned-vec-push-moves`, leaks the cell and nothing else.

So leak B is real but narrow today. It grows as more holders of lambdas get
freed: each one that a pass learns to free orphans the cells its lambdas
captured.

**What fixing it takes: a counted cell.** Each env that captures the cell
holds one count, and so does the `let`. The env's glue and the `let`'s end each
release one, and the last release drops the value and frees the box. A cell
already freed some other way (freeable, `owned_by_capture`, `cell_owned_by_share`)
stays as it is; counting only replaces "never freed". The work is in the
base compiler:

1. The count. `TurMutCell` is a stdlib struct whose constructor is called with
   one argument in every program, and `emit_mut_cell_box_free` reads its single
   field by shape. Adding a field changes every cell. Cheaper: emit the
   hidden binding's initializer for a counted cell as a box one word larger,
   with the count after the struct, so every field read and write stays the
   same. The shared-env count (`emit_share_glue_fn`) is laid out the same way.
2. The increment, where an env is filled with the cell: the direct emitter's
   closure env, the CPS IR's closures, generator state and async bodies.
3. The release, at the seven places the emitter frees a cell today
   (`emit_mut_cell_box_free` / `emit_dk_cell_reap` callers), plus the env glue
   for a capture it does not own (two twin sites, `emit_expr.c` and
   `emit_fns.c`).
4. Atomic counts when an env can reach another thread (the shared-env glue
   already uses `TUR_ATOMIC_ADD_FETCH_U64`), and no counting where a
   continuation can be resumed twice and an env copied (`cps_owned_drops_kept`,
   as owned drops do).
5. Regions: a cell allocated in a region is freed with `tur_region_free`; the
   count does not change which free is called.

Codegen changes only for programs with a cell that is never freed today, so
the snapshot churn is limited to those fixtures. It is a default-build change,
so `tests/run.sh` is the gate, and a leak-checked fixture per site
(`requires.leak-check`) is how to show each one releases.

## Recommendation

1. Build leak A in the spike now. It is small, its emitter half is proven by
   the experiment above, and it turns the one owned fixture where the spike
   frees nothing into a clean one.
2. Leave leak B reported. One fixture leaks it alone today, the fix touches
   every place an env is filled or freed in the default build, and it is
   better done when freeing generators or other holders of lambdas makes it
   show up more. Re-run the reach measurement then.

## Leak B, as built (2026-12-19)

The user asked for leak B after leak A, so recommendation 2 above was
overridden. It was built as described, with these differences:

- **The count.** It sits after the struct in every `TurMutCell` box (the
  constructor allocates the extra word for every cell, not only counted ones).
  That keeps one constructor per type, and costs 8 bytes per cell.
- **Which cells count.** A cell counts only if it is otherwise never freed
  and every capture is a plain closure (`emit_cell_count_decide`). Generator
  state, async bodies, handlers and the other forms in step 2 are not given an
  increment. A cell they capture is simply not counted, and leaks as before.
- **The releases.** The `let`'s normal exit, the CPS DK reap, and the two env
  glue twins release. Step 3's other free sites never see a counted cell.
- **No counting** where a continuation can resume twice:
  `cps_program_resumes_once()` gates the whole decision.

`owned-vec-push-moves` and the old report's repro are leak-free and
leak-checked now
([owned-place-drop-orphans-captured-mut-cell](../archive/owned-place-drop-orphans-captured-mut-cell.md)).
The cells the count does not cover are open:
[captured-mut-cell-uncounted-shapes-leak](../reported/captured-mut-cell-uncounted-shapes-leak.md).

## How to reproduce

```sh
# per-function counts: wrap one defn of the fixture in its own main
S=/tmp/cell; mkdir -p $S
cp tests/fixtures/owned-container-in-mut-cell-dropped/input.tur $S/f1.tur
TUR_NO_GLOBAL_SPICES=1 TUR_RUNTIME=source \
  TUR_CC_FLAGS="-O1 -g -std=c99 -fsanitize=address -L$PWD/build/src" \
  ./build/tur --enable=owned-sig build $S/f1.tur -o $S/f1.bin
ASAN_OPTIONS=detect_leaks=1 $S/f1.bin          # 2,728 B in 58 allocations
TUR_OSIG_TRACE=1 ./build/tur --enable=owned-sig check $S/f1.tur 2>&1 | grep unfreed

# reach of leak B: programs whose emitted C builds a cell
for f in $(grep -l '\^mut' tests/fixtures/*/input.tur); do
  ./build/tur emit-c "$f" 2>/dev/null | grep -q ctor_TurMutCell && echo "$f"
done
```

Build each of those with ASan as above, run it with
`ASAN_OPTIONS=detect_leaks=1:fast_unwind_on_malloc=0`, and look for leaked
blocks whose stack passes through `ctor_TurMutCell`.
