# A function named `far` or `near` does not compile on Windows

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
