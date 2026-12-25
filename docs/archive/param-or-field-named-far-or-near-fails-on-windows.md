# A parameter or struct field named `far` or `near` does not compile on Windows

> **Resolved 2026-12-25.** The names keep their spelling, and a unit that
> uses one as an identifier `#undef`s it after its includes. See "Fix"
> at the end. Checked on every host by compiling the emitted C with the
> macros defined; not run on a Windows box.

**Severity: low-medium (a C build failure on one platform, with no `.tur`
diagnostic; the same program builds on Linux and macOS).** Filed 2026-12-04,
the residue of
[defn-named-far-or-near-fails-on-windows](../archive/defn-named-far-or-near-fails-on-windows.md),
which fixed the same collision for a top-level function or global. Not
reproduced on a Windows box: read off the emitted C and mingw-w64 14's
headers.

## Repro

```turmeric
(defn span [near : float far : float] : float (- far near))
(defstruct Clip [near : float far : float])
(defn main [] : int
  (let [c (Clip 0.5 100.25)]
    (println (span (.near c) (.far c)))
    0))
```

Linux and macOS print `99.75`. The emitted C names the parameters and the
fields as written:

```c
static double span(double near, double far) { ... (far - near) ... }
struct Clip { double near; double far; };
```

MinGW's `<minwindef.h>` has `#define far` and `#define near`, both empty, so
on Windows this is `span(double , double )` with a body of `( - )`, and a
struct of two unnamed members. `pascal` and `cdecl` (the same header) and
`interface`, `small` and `hyper` (`<combaseapi.h>`, `<rpcndr.h>`, when an
inline-C block includes them) go the same way.

`near` and `far` are what a projection matrix calls its clip planes, so this
is not an exotic spelling: `mat4-perspective` takes `near : float far : float`
in turmeric-spices' `opengl/math`, `math/mat4` and `linalg/small`.

## Why the fix for function names does not reach here

A top-level name gets the `tur_u_` guard (`platform_macros`,
`tur_name_collides_libc`, `src/compiler/mangle.c`). Two ways of extending
that to parameters and fields were tried or weighed, and neither is safe as
it stands:

- **Guarding them like C keywords** (`tur_name_is_c_keyword`, which covers
  parameters, locals and fields). A keyword can be renamed underneath an
  inline-C body because the body could never have named it. That does not
  hold here: `far` is an ordinary identifier wherever the macro is absent,
  and inline-C bodies do name it. `opengl/math` and `math/mat4` say
  `(float)far - (float)near` and `(far+near)/(near-far)`. With the parameter
  emitted as `tur_u_far` those bodies stop compiling on Linux and macOS,
  which work today.
- **`#undef far` / `#undef near` after the Windows includes**, as the
  preamble does for `min` and `max`. The headers still use the lowercase
  words themselves: mingw-w64 14's `<mmeapi.h>` declares `struct midihdr_tag
  far *lpNext;` and `<dbt.h>` has `#define DBTFAR far`. Neither is in the
  preamble (`WIN32_LEAN_AND_MEAN` leaves them out), so an inline-C block that
  includes one later -- an audio spice reaching `<mmsystem.h>` -- would meet
  `far` as an undeclared identifier. (Microsoft's own SDK goes further and
  defines `FAR` as `far`; mingw-w64 defines `FAR` empty.) It would also change
  the preamble text, and with it every codegen snapshot.

## Fix direction

Guard the parameter (and the field) with `tur_u_`, and keep an inline-C
body's spelling working by aliasing it for the length of the body:

```c
#pragma push_macro("far")
#undef far
#define far tur_u_far
/* ... the inline-C body ... */
#pragma pop_macro("far")
```

gcc, clang and MSVC all take `push_macro`/`pop_macro`. c2mir does not (it
warns "unknown pragma" and goes on), which leaves the `#define` in place for
the rest of the unit under the JIT; that is the same mapping every later use
would get, so it is harmless, but worth a JIT fixture. A struct field needs
the same alias wherever an inline-C body may reach the field by name, which
is any body in the program, so fields may be better served by a diagnostic
than by a rename. Only fixtures that use these names would see their
snapshot move.

A cheaper stopgap is a warning on Windows hosts, or everywhere: "`far` is a
macro in the Windows headers; this parameter will not compile there".

## Fix (2026-12-25)

Neither direction above, but the second objection's answer. `#undef` was
turned down for two reasons: a Windows header included LATER would meet the
bare word, and the preamble text (so every snapshot) would change. Both go
away if the `#undef` is written after the includes and only when needed.

`platform_macro_undef_splice` (`src/compiler/emit_core.c`) runs once a unit
is finished. It reads the unit's text from the end of the runtime preamble
and the hoisted includes, skipping comments and string and character
literals, and for each of the seven names it finds as an identifier writes
one line at that point:

```c
/* A macro in the Windows headers, a name in this unit. */
#undef far
#undef near
```

- **No renaming.** `static double span(double near, double far)` is emitted
  as before, so an inline-C body that says `(float)far - (float)near` keeps
  working everywhere. A local an inline-C body declares for itself
  (`double near = ...`) is covered too, which no rename could reach.
- **Read off the text, not off the emitter.** The name reaches C as a
  parameter, a struct member, a closure environment's slot, a CPS frame's
  member. The scan does not need to know which.
- **A unit that names none of them is byte-for-byte what it was.** Of the
  5,389 fixture directories, the one whose unit gets a block is the new one.
- **Separate compilation.** A module's header carries its exported structs
  and is read by an importer before the importer's own block, so
  `emit_header` writes the same block after the header's fixed includes. A
  header for a C consumer (`tur emit-h`) is left alone.
- **The same text on every host.** `#undef` of a name that is not a macro
  does nothing.

What it costs, on Windows, in a unit that uses the name: an inline-C body
below the block cannot use the word as the qualifier (`char far *`) or a
Windows macro that expands to it (`DBTFAR`; for `interface`, COM's
`DECLARE_INTERFACE`), and a Windows header that a body includes below its
first line, which is not hoisted, is read without the macro. mingw-w64
defines `FAR`, `NEAR`, `PASCAL` and `CDECL` without going through the
lowercase words, so those are unaffected.

Two stdlib inline-C bodies had a local called `small` (`stdlib/simd.tur`'s
float-to-int conversion and the number parser shared by
`stdlib/r7rs/numsyntax.tur` and `src/compiler/r7rs_numsyntax.inc`). They
would have put `#undef small` into every `#lang r7rs` unit, 146 fixtures,
so they are renamed.

### Checked

- `tests/fixtures/platform-macro-params`: every position (parameter, local,
  by-value and `^heap` struct fields, a closure capture, a value kept across
  a `perform`, an inline-C body naming its parameters and one declaring its
  own locals), all seven names. Compiled and `tur jit` print the same.
- `tests/check-platform-macro-params.sh` (ctest `tur_platform_macro_params`)
  defines the seven macros just above the unit's block and compiles the
  result, with gcc and with clang. The same text with the `#undef` lines
  removed must fail, and does. It also builds
  `tests/fixtures/platform-macro-params-multi-module` with `tur build
  --shared` and does the same for each module's `.c` against the modules'
  `.h` files.
- Before the fix the same simulation gave 15 errors (gcc) for the single
  file and 7 and 4 for the two modules.

The Windows CI legs run the fixture against the real headers.
