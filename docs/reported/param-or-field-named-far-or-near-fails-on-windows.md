# A parameter or struct field named `far` or `near` does not compile on Windows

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
