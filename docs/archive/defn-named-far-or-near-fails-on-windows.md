# A function named `far` or `near` does not compile on Windows

**Status: RESOLVED 2026-12-04, for a top-level function or global.** `far`,
`near`, `pascal`, `cdecl` (`<minwindef.h>`) and `interface`, `small`, `hyper`
(`<combaseapi.h>`, `<rpcndr.h>`) are guarded like a libc function's name
(`platform_macros`, `tur_name_collides_libc`, `src/compiler/mangle.c`): a
bare global of one of these names is emitted with the `tur_u_` prefix, on
every host, so its C name does not depend on where it was compiled. Pinned by
`tests/fixtures/platform-macro-names`, which the Windows suite runs against
the real headers. Checked on Linux by compiling its emitted C with `-Dfar=
-Dnear= -Dsmall=char -Dinterface=struct -Dpascal=__stdcall -Dcdecl=
-Dhyper=__int64`: no errors, against 572 with the guard taken back out for
`far` and `near`.

**A parameter or struct field of these names was left open, and is resolved
since 2026-12-25:**
[param-or-field-named-far-or-near-fails-on-windows](param-or-field-named-far-or-near-fails-on-windows.md).
The first cut of this fix guarded those too, as the C keywords are, and was
taken back: an inline-C body may name its parameter (`(float)far -
(float)near` in turmeric-spices' `opengl/math`), and renaming it underneath
would have broken Linux and macOS, where that compiles today. They keep
their spelling, and the unit `#undef`s the macro instead.

**Not done: the second fix direction.** `tests/run.sh` printing `tur build
timed out (>10s)` for this failure was not looked into; it needs an
MSYS2/UCRT64 box. The harness prints that line only for exit status 124, so
either the build did run out its ten seconds printing the error cascade, or
something on that host maps a cc failure to 124. Worth a look the next time a
Windows fixture fails to build.

**Severity: low-medium (a C build failure on one platform, with no `.tur`
diagnostic; the same program builds on Linux and macOS).** Found 2026-12-01
from CI on a new fixture, `closure-moved-to-its-destination`, whose
`(defn far ...)` failed the Windows suite.

## Repro

```turmeric
(defn far [k : int] : int (+ k 1))
(defn main [] : int
  (println (far 1))
  0)
```

On MSYS2/UCRT64 (gcc 16.2):

```
error: 'int64_t' redeclared as different kind of symbol
 3390 | static tur_adt_Holder far(int64_t);
error: parameter names (without types) in function declaration
```

`tests/run.sh` reports it as `tur build timed out (>10s)`, which is not what
happened.

## Root cause

A defn's C name is its Turmeric name. MinGW's Windows headers define `far` and
`near` as empty macros (the 16-bit pointer qualifiers), so `far(int64_t)`
loses its name and the declaration reads as something else.

The elaborator guards two families of names today, C keywords
(`tur_name_is_c_keyword`) and libc/libm functions (`tur_name_collides_libc`,
`src/compiler/mangle.c`). Platform header macros are in neither.

## Fix directions

- Add the Windows macro names a program can plausibly use (`far`, `near`,
  and whatever else `windows.h` defines in lowercase, such as `interface` and
  `small`) to the guarded set, so the emitted name gets the guard prefix a C
  keyword gets, on every platform. Guarding only on Windows would make a
  symbol's C name depend on the host.
- Say what failed: a C compiler error should not be labelled a timeout.

The fixture was renamed (`further`) so the suite does not depend on this.
