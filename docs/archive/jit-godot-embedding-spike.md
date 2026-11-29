# Research spike: should turmeric-godot use the JIT instead of shelling out to `cc`?

> **Status:** Closed 2026-11-29 with a verdict. The spike was run end to end in
> a real Godot on Linux; the earlier Windows stand-in and macOS AOT
> measurements are kept below as history.

**Verdict.** In-process JIT compilation is

- **(a) viable in a Godot host -- yes.** The real shim, linked against a
  JIT-enabled `libturi`, loads in Godot 4.3, compiles `paddle-pong`'s scripts
  in process with no subprocess and no `cc`, and the game's assertions pass
  through the result.
- **(b) fast enough to drop the on-disk cache -- no.** The compile is about 5x
  faster than the subprocess build, but the cache was never only saving a
  compile. A project of 20 scripts starts in 0.26 s and 93 MB from a warm
  cache, and in 9.6 s and 935 MB through the JIT.
- **(c) not a replacement, and not the answer to the problem this spike was
  opened for.** The JIT stops *running* a C toolchain; it still *reads* one.
  On a machine with no libc development headers it fails at the first
  `#include` and the script falls back to the interpreter. What it is good
  for is the opposite case from the one question 5 guessed: an editor
  session's reload of a script that just changed, where the cache cannot hit.

Nothing here should be landed as a second path. The scratch code is in the
history of `turmeric-godot` branch `claude/gifted-clarke-2c66lh` (commits
`88ed090` to `b320a85`, `scons jit=yes`) and is reverted at its tip.

> **Follow-up, same day.** The two reports this spike left behind were both
> executed, and they change two of the findings below without changing the
> verdict.
>
> - [godot-generated-facade-costs-31mb-per-script](godot-generated-facade-costs-31mb-per-script.md):
>   the interpreter pass now costs 1.6 MB per script, not 33.
> - [jit-embedding-is-not-toolchain-free](jit-embedding-is-not-toolchain-free.md):
>   `libturi` has the Turmeric-to-image entry point itself, links normally,
>   and compiles from a sysroot pack where there are no C headers. The scratch
>   route was rebuilt on it (`b320a85`): paddle-pong passes through the JIT
>   with `/usr/include` hidden and `TUR_JIT_SYSROOT` set.
>
> The startup table, re-measured with both in place:
>
> | route | wall | RSS after 20 loads | RSS after 10 reloads |
> | --- | --- | --- | --- |
> | interpreter | 0.38 s | 120 MB | 133 MB |
> | AOT, cold cache | 26 s | 123 MB | 123 MB |
> | AOT, warm cache | 0.37 s | 91 MB | 91 MB |
> | JIT, nothing cached | 9.5 s | 311 MB | 314 MB |
>
> So the interpreter now starts as fast as a warm cache and within 30 MB of
> it, and the JIT's 9.5 s is all compile. Question 4's answer stands -- the
> cache stays -- but for the plainer reason: a compile per script per launch.
> Question 5's first sentence no longer holds as written: with a pack, the
> JIT does run on a machine with no toolchain. What it costs to do so is
> still the 0.2 s and ~10 MB per script in that table, and a pack to ship.

## What was run

Linux x86-64 (Ubuntu 24.04, gcc 13.3, 4 cores), Godot 4.3-stable headless,
turmeric `main` at `b867af5b` (v0.73.0) built Release with `-DTUR_JIT=ON
-DCMAKE_POSITION_INDEPENDENT_CODE=ON`, turmeric-godot `main` at `9708d81`.
Baseline first: the unmodified shim passes all 30 headless drivers, pong
under the subprocess AOT route included.

The scratch route keeps the staging layer and swaps only the back half, as
the 2026-09-09 note below predicted:

```
stage tg-godot.tur + <script>.tur + a synthetic root        (unchanged text)
  -> compile_to_c            (the compiler's front half, in process)
  -> jit_try_split_preamble  (swap the runtime preamble for its declarations)
  -> tur_jit_compile_image   (c2mir + MIR link + eager generation)
  -> tur_jit_image_sym       (per manifest row, and its __ffi shim)
```

It is `repl_jit_build` ([src/driver/jit.c](../../src/driver/jit.c)) rewritten
against what an embedder can link. `AotImage` wraps the resident image, and
`aot_dispatch` is untouched: it cannot tell which route produced the pointer.

```
[turmeric res://scripts/ball.tur AOT] JIT image: front 33.4 ms + post 0.8 ms
  + engine 174.1 ms = 208.3 ms; emitted C 12487 lines, c2mir saw 8504 lines
  (split on); 110 exports, 110 ffi shims
[turmeric-godot AOT] first dispatch routed via AOT: ball/_process
[turmeric-godot AOT] first dispatch routed via AOT: paddle/_process
[pong] all assertions passed
```

With the route forced on for every driver under `examples/spike`, all 28
pass. Six script loads got an image. Nineteen were refused by the front half
and ran interpreted -- the staging layer's refusals (the variadic `godot-call`
family and the rest of
[godot-aot-staged-build-lacks-godot-natives](../reported/godot-aot-staged-build-lacks-godot-natives.md)),
which are the same for either back half because it is the same staged text.

## The six questions

### 1. Does the shim link and load with a JIT-enabled `libturi`? Yes, given three things

Each was found by failing first.

- **`libtur_mir.a`**, as the Windows note below says. Linking without it still
  succeeds while nothing references the engine, and gives a JIT-less shim.
- **The compiler's front half, which is not in `libturi.a`.** The embedding
  API takes *C*: `tur_jit_compile_image(csrc, ...)`. What turns Turmeric into
  C is `compile_to_c`, in the `tur_front` OBJECT library
  ([src/CMakeLists.txt:563](../../src/CMakeLists.txt)) that the `tur`
  executable and the browser module link. It has no archive and no installed
  form, so the scratch build names five `.o` files inside a CMake build tree.
  The sequence around it -- the emission flags, the manifest sink, the include
  hoist, the split-preamble swap -- is `static` inside `driver/jit.c`.
- **`libturi.a` whole.** JIT'd code resolves the runtime by name when the
  image links. A static archive contributes only the members something
  references, so a normally linked shim exports 590 `tur_*` symbols where the
  whole archive exports 616, and the image fails with
  `import of undefined item tur_set_contract_handler`.

One thing the AOT route needs and this one does not: promoting the extension
to the global symbol scope. With that step skipped
(`TURMERIC_GODOT_JIT_NO_PROMOTE=1`) both scripts still link and run. The
engine's `dlsym(RTLD_DEFAULT)` is called from inside the extension, and glibc
answers it from the calling object's own scope. Not checked on musl.

### 2. W^X inside a host process -- works on stock Linux; macOS still open

MIR reserves 128 MB of `PROT_EXEC` address space per image and flips pages
between `PROT_WRITE|PROT_EXEC` and `PROT_READ|PROT_EXEC` as it generates:
6605 round trips for pong's two images (`strace`). Godot on a default Linux
allows that. A host that forbids writable-and-executable mappings (an SELinux
`execmem` denial, systemd's `MemoryDenyWriteExecute`) would refuse it; that
was not tested. The macOS hardened-runtime half is exactly as open as it was:
no Mac was available.

### 3. `constructor` -- nothing for the shim to do

`tur_jit_compile_image` looks up `__tur_static_init` and calls it before it
returns ([src/jit_engine.c](../../src/jit_engine.c), "S1b, applied to the
no-main case"). The shim needs no init ordering of its own.

### 4. What happens to the cache? It stays

Compiling one script (`ball.tur`, 34 lines; 12,487 lines of emitted C, of
which c2mir is handed 8,504 once the runtime preamble is swapped for its
declarations):

| | wall |
| --- | --- |
| JIT, in process | 200-265 ms (front half ~30, c2mir ~135, link ~11, generation ~20) |
| JIT with `tur_jit_set_preamble_cache`, second script on | ~139 ms |
| `tur build --shared` subprocess, same staged tree | 1.05-1.3 s |

So the Windows note's ratio holds up in a real project, at about 5x here.
What does not hold up is its conclusion. Starting a project -- 20 scripts
loaded, then one of them reloaded 10 times
(`tools/jit-spike/mem-probe.sh` on the scratch branch):

| route | wall | RSS after 20 loads | RSS after 10 reloads |
| --- | --- | --- | --- |
| interpreter | 1.7 s | 741 MB | 1026 MB |
| AOT, cold cache | 23.5 s | 743 MB | 743 MB |
| AOT, warm cache | **0.26 s** | **93 MB** | 93 MB |
| JIT, nothing cached | 9.6 s | 935 MB | 1211 MB |

A warm cache skips two things, not one: the compile, and the interpreter pass
that every other route runs first to learn the script's inspector exports and
signals (the fast path reads them from a sidecar instead). That pass is the
expensive part -- about 33 MB per script, which is its own defect:
[godot-generated-facade-costs-31mb-per-script](godot-generated-facade-costs-31mb-per-script.md).
The JIT image adds about 7 MB per script on top, plus roughly 60 MB once for
the C front end's high-water mark. A freed image's memory is reused: a reload
grows RSS by 27.6 MB under the JIT against 28.5 MB interpreted, so the image
itself leaves nothing behind.

Throughput of the generated code, `aot-bench-heavy` (50 nested calls per
`hot()`):

| route | per call |
| --- | --- |
| interpreter | 16,800 ns |
| MIR JIT | 1,030-1,085 ns |
| `cc -O2` library | 550-630 ns |

Sixteen times the interpreter, a little over half of `cc`.

The time is where the 2026-09-09 note said it would be: every image
recompiles the `tg-godot` declarations module, 110 exports of it, to reach a
34-line script. Compiling that once per process instead of once per script
would need one image to resolve against another, which the engine's resolver
(`dlsym`) does not do.

### 5. Replacement or second path? Neither solves "no toolchain on the player's machine"

The spike's premise was that "the JIT removes the external compiler: c2mir is
vendored into `libturi`". It removes the compiler *process*. Per compile,
inside Godot, the route read (`strace`):

- **114 system headers under `/usr/include`** -- `stdio.h`, `pthread.h`,
  `sys/select.h` and what they pull in. They come with `libc6-dev`, not with
  libc.
- **35 stdlib `.tur` files**, which compiled-mode elaboration preloads from
  `TUR_STDLIB_DIR`. The interpreter path the shim uses today reads none.
- **`src/runtime/hamt.h`** from the turmeric tree.

With `/usr/include` hidden (a mount namespace):

```
<tur-jit>:89:10: error in opening file sys/select.h
[turmeric res://scripts/ball.tur AOT] turmeric-godot JIT: engine could not compile the image
[pong] all assertions passed
```

The failure is clean -- the script runs interpreted -- but it is the failure a
player's machine would produce every time. Windows is the same shape by
construction: the engine finds the UCRT include directory by walking `PATH`
for `cc.exe` (`jit_win_sys_include_dir`, [src/driver/jit.c](../../src/driver/jit.c)),
so it works where MinGW is installed. That one is read from the code, not
re-measured.

So the machines where the JIT works and the subprocess route does not are few:
both need a development toolchain's files, and only one of them executes it.
The browser module shows what closing that gap costs -- it embeds a musl
header subset (`tools/wasm-jit/headers.txt`) -- and that work is filed as
[jit-embedding-is-not-toolchain-free](jit-embedding-is-not-toolchain-free.md).

Which turns question 5's guess around. It supposed a shipped game wants the
JIT and an editor session may still want AOT. Measured, a shipped game wants
neither compiler: the 0.26 s / 93 MB row is a game whose libraries were built
somewhere else. The editor is where the JIT earns anything, on a reload of a
script that was just edited, where the cache misses by definition and 0.2 s
beats 1.1 s.

Shipping prebuilt libraries does not work today either, for a smaller reason:
the cache key hashes the `tur` binary's path and mtime
(`tur_identity`, `turmeric-godot/src/aot/aot_cache.cpp`). With a warm cache
and `TUR_BIN=/nonexistent/tur` both pong scripts miss, fail the build with
exit 127 and run interpreted. Noted in
[godot-binding-shipping-breadth-plan](../upcoming/godot/godot-binding-shipping-breadth-plan.md).

### 6. Fixture-level correctness -- no JIT-only divergence on Linux x86-64

`TUR=./build-rel/tur bash tests/run-jit.sh`: **4238 passed, 22 failed, 71
skipped.** All 22 are refinement and contract checks, the class the harness's
own header says is red on any Release binary. Six of them were run through
`tests/run.sh` on the same build and fail the same way there, so they say
nothing about the JIT.

19 of the passes went through the `cc` fallback: the arc, atomic,
cancellation, future, promise, work-stealing and thread-local fixtures, whose
C c2mir rejects. An embedder has no `cc` fallback
([src/jit_engine.h](../../src/jit_engine.h), embedding note 3), so in Godot
those programs would run interpreted.

## Smaller findings

- **The split preamble is load-bearing for an image build, not an
  optimization.** With it off, the full translation unit fails with
  `error in opening file stdatomic.h`. `tur jit` survives the same switch
  because it prunes the unit first, which an image whose exports are `static`
  cannot do. The split engages only when the emitted preamble's hash matches
  the runtime `libturi` carries, so the stdlib on disk and the linked
  `libturi` have to come from the same build.
- **The route has the AOT route's reach exactly.** `score.tur` is refused for
  calling `(godot-call ...)` under either back half.

## What was not measured

- macOS at all, so question 2's hardened-runtime half and MAP_JIT.
- Windows inside a real Godot. The stand-in result below still stands alone.
- arm64, and a `template_release` build of the shim.
- Scripts loaded from more than one thread. `compile_to_c` works on process
  globals, and nothing here loaded two scripts at once; see
  [godot-shim-threading-under-workerthreadpool](../reported/godot-shim-threading-under-workerthreadpool.md).
- A project of distinct scripts. The startup table loads 20 copies of one.
- A host that denies writable-and-executable memory.

## Reproducing

The scratch code is not on any branch tip. `b320a85` is its last form, on
`libturi`'s own entry point; `88ed090` is the first, which copied the driver
and is what the numbers in the six questions were measured with.

```sh
# turmeric, with tur_jit_compile_turmeric (jit_engine.h)
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DCMAKE_POSITION_INDEPENDENT_CODE=ON
cmake --build build-rel -j

# turmeric-godot
git checkout b320a85
scons platform=linux arch=x86_64 target=template_debug jit=yes
cd examples/paddle-pong-tur
TURMERIC_GODOT_AOT=1 TURMERIC_GODOT_JIT=1 \
TURMERIC_GODOT_JIT_SDK=/path/to/turmeric \
  godot --headless --path . --script scripts/pong_driver.gd

# ...and on a machine with no C headers
tur jit --capture-sysroot sys.pack          # once, where there are headers
TUR_JIT_SYSROOT=sys.pack TURMERIC_GODOT_AOT=1 TURMERIC_GODOT_JIT=1 ... godot ...
```

`TUR_JIT_TIMING=1` adds the engine's phase breakdown, and
`TURMERIC_GODOT_JIT_PREAMBLE_CACHE=1` turns the preamble cache on.
`tools/jit-spike/mem-probe.sh` at the same commit is the startup table.

---

# History

Everything below is the spike as it stood before the 2026-11-29 run: two
dated partial answers, then the original text.

> **QUESTION 1 ANSWERED YES, 2026-09-08, ON WINDOWS.** The spike says to try
> Linux or macOS first "where the JIT is known to work". Windows turned out to
> be both the harder case and the one where the answer matters most, so it went
> first. All three legs pass.
>
> Measured with a stand-in plugin rather than the real shim -- a DLL that links
> libturi exactly as the GDExtension does, loaded with `LoadLibrary` by a host
> that stands in for Godot. That isolates "can the JIT work inside a
> dynamically-loaded module" from "does godot-cpp build", which is a 20-minute
> question with a different answer.
>
> ```
>   [plugin] compile rc=0
>   JIT-compiled go() = 42
> ```
>
> 1. **A JIT-enabled `libturi` links into a plugin.** One requirement the shim
>    does not meet today: `libturi.a` carries `U MIR_gen` / `U MIR_link`, so
>    `libtur_mir.a` must join the link line. `SConstruct` links only `libturi.a`
>    and has no option for a second archive.
>
>    Note the trap on the way: linking *succeeds* without `tur_mir` as long as
>    nothing references the JIT, because a static archive contributes only the
>    members something needs. A shim that links a JIT-enabled libturi but never
>    calls the embedding API is green and JIT-less.
>
> 2. **MIR survives being inside a dynamically-loaded module.** The plugin
>    compiled C in-process and ran it. No W^X or executable-memory problem
>    appeared on Windows -- which answers the Windows half of question 2 and
>    leaves the macOS hardened-runtime half open.
>
> 3. **JIT'd code calls an exported symbol in the plugin.** This is the one that
>    matters for the natives. The compiled source was
>    `extern int godot_answer(int); int go(void){ return godot_answer(21); }`,
>    `godot_answer` was `__declspec(dllexport)` in the plugin, and it returned
>    42. `MIR_link` resolved it through `jit_import_resolver` ->
>    `dlsym(RTLD_DEFAULT)` ([jit_engine.c:424](../../src/jit_engine.c)).
>
>    **So the AOT route's import-library problem does not exist here.** A PE DLL
>    cannot link with unresolved symbols, so the staged-subprocess route needs
>    the extension's DLL on its link line (MinGW `ld` links against a DLL
>    directly; godot-cpp also emits a `liblib<name>.a` implib, unconsumed). The JIT route
>    has no link step to fail: it needs the entry points EXPORTED, which is one
>    attribute or link flag.
>
> ### What this does NOT show
>
> - Not inside Godot. No engine, no `.gdextension`, no script lifecycle. It
>   shows the mechanism, not the integration.
> - Not the real shim -- a stand-in plugin with one exported function.
> - Windows only, Release libturi only. The macOS `MAP_JIT` / hardened-runtime
>   question (spike question 2) is untouched, and J5 in
>   [godot-binding-refresh-plan.md](godot-binding-refresh-plan.md)
>   records that MIR's interpreter tier is *not* an escape hatch there.
> ### Question 4 answered too: the cache is not needed on this route
>
> The spike says question 4 "turns entirely on" measured compile time, so it was
> measured. Windows, Release `-DTUR_JIT=ON` build, warm:
>
> | | JIT (`tur jit`) | cc path (`tur build`) | cc + `--runtime=split` |
> | --- | --- | --- | --- |
> | 6-line program | **103 ms** | 1378 ms | 1208 ms |
>
> Roughly **13x**, and that understates it: the shim's AOT path adds staging --
> creating the cache tree, writing `build.tur` and the source -- plus a
> **subprocess spawn**, which CLAUDE.md records as costing about 50x more on
> Windows than on Linux. The 1378 ms is `tur build` invoked directly, with none
> of that.
>
> The more useful number is how it scales, because a Godot script is not six
> lines:
>
> | program | lines | JIT total |
> | --- | --- | --- |
> | `bench` | 6 | 103 ms |
> | `structural-eq` | 438 | 95.5 ms |
> | `hkt-stdlib-suite` | 722 | 96.5 ms |
>
> Essentially **flat**. c2mir is 84% of the time (86 ms of 103) and the runtime
> preamble is the bulk of what it parses, so compile cost is dominated by a
> fixed cost rather than by the script. A 722-line program is not measurably
> dearer than a 6-line one.
>
> At ~100 ms per load the on-disk cache stops earning its keep: that is below
> perceptible for a script load, and comparable to what the cache's own hash,
> stat and `dlopen` would cost. Deleting `aot_cache.cpp`'s staging, hashing and
> subprocess machinery would remove a great deal of surface area, including all
> of its platform-specific parts -- which is what the spike hoped for.
>
> **Caveat that keeps this from being a licence to delete:** iOS cannot JIT and
> Web has no JIT, and per J4 in the refresh plan those platforms cannot use the
> `dlopen`-based AOT path either -- their fallback is the interpreter. So the
> cache is a desktop-scoped question, and "when is it bypassed" remains a better
> framing than "delete it".
>
> ### Method note
>
> The first attempt returned NULL and looked like a JIT failure. It was not: I
> had declared `tur_jit_compile_image` with an invented 5-parameter signature
> against a real 6-parameter one. C linkage does not check signatures, so it
> linked cleanly and passed garbage. That is exactly the silent ABI mismatch the
> native signature table exists to prevent -- committed here by hand, in a probe
> written to investigate it.

**Summary:** The Godot GDExtension compiles every `.tur` script by staging a
transient project and running `tur build --shared` as a **subprocess**, which
means every machine that runs a Turmeric-scripted Godot game needs a working C
toolchain. `libturi` can now carry the MIR JIT and already exposes an embedding
API. Spike whether the shim should compile in-process instead.

**Severity:** Enhancement / research. The AOT path works; this is about whether
the product is shippable to non-developers.

**Type:** Timeboxed research spike. Platform-independent motivation, but see the
Windows note -- that is where it goes from "nice" to "load-bearing."

---

> ### MEASURED 2026-09-09 -- question 4 has a number, and question 5 has an answer
>
> From the AOT-natives work in
> [godot-aot-staged-build-lacks-godot-natives.md](../reported/godot-aot-staged-build-lacks-godot-natives.md),
> which made a real script AOT-compile end to end for the first time. Measured on
> macOS arm64 with `tur` v0.46.0 and Godot 4.3, not reasoned about.
>
> **Question 4 -- "measure compile time for a representative script".**
> `examples/paddle-pong-tur/scripts/ball.tur` (34 lines of gameplay) stages to
> 669 lines of Turmeric, because the declarations module carries the `godot-*`
> `extern-c` prototypes plus the baked-in prelude. That emits **10,364 lines of
> C** and a full `tur build --shared` -- fork, elaborate, emit, invoke `cc`,
> link -- takes **0.50 s wall, stable across three runs.** Per script, cold.
>
> So the on-disk cache cannot be deleted on the strength of speed alone: half a
> second per script at load is fine for one script and is 25 s for fifty. But
> most of that 0.50 s is the *declarations module*, not the user's code -- the
> user's 34 lines are 4,751 of the 10,364 emitted lines and the shared
> `tg-godot` module is the other 5,610. An in-process route that compiles the
> declarations once per process instead of once per script attacks exactly the
> dominant term, which the subprocess route structurally cannot.
>
> **Question 5 -- "replacement or second path?"** The AOT work settles part of
> this: whatever compiles, compiles the *same source*. The declarations module
> and the script rewriting in `aot/aot_natives.cpp` are route-independent -- the
> JIT would elaborate exactly that text, because compiled-mode elaboration is
> what makes the declarations necessary in the first place (see the 2026-09-07
> finding at the top of the AOT report). A JIT path therefore reuses the staging
> layer wholesale and replaces only `std::system("tur build --shared")` +
> `dlopen` with `tur_jit_compile_image` + `tur_jit_image_sym`. That is a much
> smaller second path than this spike assumed when it wrote "two paths mean two
> things to keep correct".
>
> **Question 3 is now load-bearing, not incidental.** `__tur_static_init` is
> what the emitted `__attribute__((constructor))` calls, and the staged library
> genuinely uses it -- `__tur_fatbox_init()` and `atexit(tur_region_shutdown)`
> live there. c2mir discards `constructor`, so an in-process route must call it
> explicitly or the image's fat-closure boxes are never filled.
>
> **Still unanswered by this work:** questions 1 (does MIR survive inside a
> Godot plugin), 2 (W^X in a host process), and 6 (fixture-level JIT
> correctness). Nothing here touched the JIT.

## The problem with the current design

`aot_cache.cpp` in `../turmeric-godot` does this per script:

1. Stage `<project>/.godot/turmeric-cache/<hash>/` with a `build.tur` and a copy
   of the source.
2. `std::system()` a `tur build --shared ...` command line.
3. `dlopen` the resulting shared library and `dlsym` each export from the
   manifest.

Step 2 is the problem. It requires, on the end user's machine:

- the `tur` binary,
- a C compiler that `tur` can invoke,
- and on Windows, a whole MSYS2/UCRT64 installation.

That is a reasonable ask of a *developer* and an unreasonable one of anyone who
just wants to run a game. It also puts a process spawn and a full C compile on
the script-load path, which is why the cache exists at all.

The JIT removes the external compiler: c2mir is vendored into `libturi`, which
the GDExtension **already statically links**.

## What already exists in our favour

- **`libturi` propagates the JIT to embedders.** Under `-DTUR_JIT=ON` the
  library gets `tur_mir` on its link line and `TUR_HAVE_JIT=1` in its
  *public* preprocessor interface
  ([src/CMakeLists.txt:535](../../src/CMakeLists.txt)) -- explicitly so "an
  embedding host gets MIR on its link line ... so a host can write one `#ifdef`
  and fall back to the tree-walking interpreter when the library was built
  without a JIT." The GDExtension is exactly that host.
- **There is a supported embedding API.** `tur_jit_compile_image` /
  `tur_jit_image_sym` / `tur_jit_image_free`, with `tests/turi/jit-embed.c` as
  a worked example that cross-checks `turi_eval` against a JIT'd image
  ([docs/guides/jit-guide.md](../guides/jit-guide.md), "Embedding").
- **The shapes line up.** `tur_jit_image_sym` is the natural replacement for
  `dlsym` in `aot_image.cpp`, which already models an image as "a handle plus a
  table of resolved symbol pointers" -- see `AotImage` in
  `../turmeric-godot/src/aot/aot_image.h`. The dispatch layer above it
  (`aot_dispatch`) should not need to care which produced the pointer.

## Open questions the spike must answer

1. **Does the GDExtension still link and load with a JIT-enabled `libturi`?**
   Cheapest possible first step: rebuild `libturi` with `-DTUR_JIT=ON`, relink
   the shim, load it in Godot. Answers "does MIR survive being inside a Godot
   plugin" before any code is written.
2. **W^X inside a host process.** A JIT allocating RWX pages inside an
   application the JIT does not control is a different proposition from doing it
   in `tur`. On macOS this is the MAP_JIT/hardened-runtime question (the plan
   notes the arm64 macOS MAP_JIT gate is closed for `tur` --
   [jit-engine-plan.md:70](jit-engine-plan.md) -- but Godot ships
   with its own entitlements and codesigning). On Windows it is the EDR /
   antivirus question. Neither is answered by `tur`'s own JIT working.
3. **`constructor` attribute.** c2mir discards it, so the embedding path must
   call `__tur_static_init` explicitly (the guide says so outright). Confirm the
   shim's init ordering has somewhere sensible to do that.
4. **What happens to the cache?** If compiles are in-process and fast, the
   on-disk cache may become unnecessary -- the REPL's JIT path already takes
   this position: "Every load compiles fresh, which is the point -- there is no
   cached artifact to go stale" ([jit-guide.md:310](../guides/jit-guide.md)).
   Deleting `aot_cache.cpp`'s staging/hashing/subprocess machinery would remove
   a great deal of surface area, including all of its platform-specific parts.
   Measure compile time for a representative script before assuming this.
5. **Is this a replacement or a second path?** A shipped game wants JIT (no
   toolchain); an editor session may still want AOT (debuggable artifacts, and
   the JIT is opt-in at build time so a `libturi` without it must still work).
   Two paths mean two things to keep correct -- decide deliberately, and note
   that `TUR_HAVE_JIT` was designed for exactly this fallback shape.
6. **Does the JIT reach the same fixture-level correctness?** `tests/run-jit.sh`
   is the whole-corpus JIT run; the archived findings list real JIT-only
   divergences (reactor fixtures aborting under MIR, GC/RC/weak fixtures on
   macOS). Scripts in Godot are not fixtures, but the failure classes carry.

## The Windows intersection

On Linux and macOS this spike buys convenience. On Windows it is close to
load-bearing: requiring MSYS2 to run a Godot game is not a shippable story, and
the AOT path there depends on the most fragile platform code in the shim
(`cmd.exe` quoting, `std::system` exit-code decoding, `.dll` cache naming) --
all of which the JIT path would delete rather than fix.

But it compounds risk rather than avoiding it: it needs a Windows JIT to exist
at all. Sequence [jit-windows-support-spike.md](jit-windows-support-spike.md)
first, or at minimum read its question 1 before planning anything Windows-shaped
here. That spike's questions 3 and 4 (emitted `__asm__`, executable memory) hit
this path unchanged.

## Method

- Do question 1 on Linux or macOS first, where the JIT is known to work. It is a
  rebuild and a relink, and it either loads or it does not.
- Only then attempt a single script end-to-end through
  `tur_jit_compile_image` + `tur_jit_image_sym`, bypassing `aot_cache` entirely
  -- a scratch branch in `../turmeric-godot`, not a refactor of the real path.
- Record findings; do not land a dual-path design out of the spike.

## Exit criteria

A verdict on whether in-process JIT compilation is (a) viable in a Godot host,
(b) fast enough to drop the on-disk cache, and (c) worth maintaining alongside
or instead of the AOT path. Plus a measured script compile time, since question
4 turns entirely on it.

## Related

- [jit-windows-support-spike.md](jit-windows-support-spike.md) -- sequence that
  one first for anything Windows-shaped.
- [docs/guides/jit-guide.md](../guides/jit-guide.md) -- "Embedding" section.
- [docs/upcoming/windows-remaining-plan.md](../upcoming/windows-remaining-plan.md) -- WIN2.
