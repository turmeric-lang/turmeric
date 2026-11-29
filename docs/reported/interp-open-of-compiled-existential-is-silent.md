# An interpreted `open` of an existential a spice image made reads the box's address as the value

**Severity:** low (wrong answer, no error; nothing on the v1 line does it).
Since [plot-typed-api-has-no-ffi-shim](../archive/plot-typed-api-has-no-ffi-shim.md)
an existential crosses the spice FFI as the compiled box's word, so a
notebook cell or `tur repl` session can hold plot's `AnyRenderer` values. An
`open` of one in the session does not refuse: the interpreter binds the bare
int as the packed value and dispatches on it, and the body computes with an
address.

Filed 2026-11-29, found while resolving that report.

## Repro

From `turmeric-spices/spices/notebook`, with the plot image attached (the
notebook does that on import), in a cell:

```turmeric
(import plot/point :refer [points])
(import plot/data  :refer [Point])
(import plot/style :refer [default-point-style])
(def r (points (vec-of (Point 0.5 1.25) (Point 2.5 3.75)) (default-point-style) "pts"))
(println (open r [a v] (legend-label v)))
```

prints a number such as `88510686067432` where a compiled program prints
`pts`. The compiled `renderer-bbox`, which opens the same value inside the
image, answers correctly.

## Root cause

`EX_EXISTS_OPEN` (`src/turi/eval.c`) unwraps the interpreter's own pack (a
`k_exists_rec` record carrying its witnesses) and otherwise binds the value
as it is -- the path for a value that reached `open` unpacked, whose method
calls `EX_EXISTS_DISPATCH` then resolves from the receiver's runtime type. A
compiled box arrives as a `TURI_INT` (the FFI's class `'i'`), which that
path cannot tell from an int payload.

## Fix directions

1. **Mark the compiled box.** Register an existential result's word in the
   handle provenance table (`turi_prov_register`, a new `TURI_HK_EXISTS`
   kind) when `ffi_native_shim` returns it, and have `EX_EXISTS_OPEN`
   refuse a value registered as one -- "a spice image's package; open it in
   compiled code".
2. **Open it for real.** The box is a `tur_existential_t` behind an
   `RcControlBlock`: value word plus witness dictionaries of the image's own
   instances. Opening it in the session would mean calling those
   dictionaries' slots through the FFI -- a much larger change, and nothing
   wants it yet.
