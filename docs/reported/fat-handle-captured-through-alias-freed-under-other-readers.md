# fat-handle-captured-through-alias-freed-under-other-readers

Severity: high (heap-use-after-free, default build, no flag, no `unsafe`).
Found 2026-12-24 by three probes written against an `owned-sig` rule
(`tools/spike/probes/n580.tur`, `n581.tur`, `n582.tur`). **Open.**

A lambda that captures a `^fat` function value frees it with its own
captured data, as if the capture moved the handle in. Nothing checks that
the lambda is the handle's only reader. Three shapes, each a
heap-use-after-free under AddressSanitizer with no flag:

```turmeric
;; 1. the function calls the handle again after the lambda is gone
(defn both [^fat next : (fn [int] int)] : int
  (let [_n next]
    (let [g (fn [c : int] : int (+ (_n c) 1))]
      (println (g 2)))
    (_n 2)))

;; 2. two lambdas capture it: the second free reads the first's
(defn two [^fat next : (fn [int] int)] : int
  (let [_n next]
    (let [g (fn [c : int] : int (+ (_n c) 1))
          h (fn [c : int] : int (+ (_n c) 2))]
      (+ (g 5) (h 5)))))

;; 3. the lambda is made in a loop, once a turn
(defn looped [^fat next : (fn [int] int)] : int
  (let [_n       next
        ^mut i   0
        ^mut acc 0]
    (while (< i 3)
      (let [g (fn [c : int] : int (+ (_n c) i))]
        (set! acc (+ acc (g 1))))
      (set! i (+ i 1)))
    acc))

(defn main [] : int
  (let [a 10]
    (println (both (fn [x : int] : int (+ x a)))))
  0)
```

```sh
TUR_RUNTIME=source \
  TUR_CC_FLAGS="-O1 -g -std=c99 -fsanitize=address -L$PWD/build/src" \
  ./build/tur build tools/spike/probes/n580.tur -o /tmp/n580 && /tmp/n580
# ERROR: AddressSanitizer: heap-use-after-free ... in both__cps
```

## Root cause

The env's drop glue (`src/compiler/emit_fns.c`, the `cap->is_fat &&
!fd->closure->fat_captures_borrowed` arm near line 6637, and its twin in
`src/compiler/emit_expr.c` near line 324) releases every `^fat` capture.
Its comment says this is sound "because the capture is MOVED into this env
(elab marks the source consumed ... an aliasing second capture is a
use-after-consume error)". For a capture of the local `_n` that names the
parameter, no such error is raised: the three programs build with no
diagnostic.

## With `--enable=owned-sig`

Each of the three is a leak instead (24 B), since the pass marks the
lambda as borrowing the handle unless it is the handle's only reader
(`fat_sole_reader`, `src/compiler/elab_ownsig.c`). The first two are
warned (TUR-W0731); the third is not.

Until 2026-12-26 that rule left out a handle that is a parameter the
function only borrows, so two more shapes of this defect read freed
memory with the flag as they do with none: `(defn use [^fat f : (fn
[int] int) a : int] : int (run (fn [] (f a))))` called as `(use (adder
i) 4)`, and called twice on one named local. With the flag both are
clean now and pinned (`tests/fixtures/owned-sig-fat-param-kept-or-lent`,
probe `tools/spike/probes/n656.tur`); with no flag both still read
freed memory, which is this report.

## A fourth shape: the lambda is returned, and the call is an argument (2026-12-27)

Found by `tools/spike/owned-fuzz.py` (seed 138 program 211), cut down:

```turmeric
(defn adder [k : int] : (fn [int] int) (fn [x : int] : int (+ x k)))
(defn fatwrap [^fat f : (fn [int] int)] : (fn [int] int)
  (fn [x : int] : int (+ (f x) 1)))
(defn call2 [g : (fn [int] int) k : int] : int (g k))
(defn main [] : int
  (println (call2 (fatwrap (adder 1)) 2))
  0)
```

The ordinary build, no flag, no sanitizer: **segmentation fault, nothing
printed** (exit 139). Under AddressSanitizer: heap-use-after-free in
`tur_closure_drop`, reached from the drop of the lambda `fatwrap`
returned; the `adder` lambda it captured was already freed. The other
reader here is the caller, which frees the temporary `(adder 1)` itself.
Bound to a name first (`(let [g (fatwrap (adder 1))] (g 2))`), or called
in place (`((fatwrap (adder 1)) 2)`), the same program is clean.

With `--enable=owned-sig`: prints 4, no leak.

The generator's seed 137 program 175 stops on the shape already named
above, `(fatrun (adder 4) 2)` with `fatrun` the `use` of that paragraph;
it does so in a function with no `perform` too.

## Fix directions

- Raise the use-after-consume error the comment relies on: a second
  mention of a `^fat` local (or the parameter it names) after a lambda
  captured it, a second lambda that captures it, a capture inside a loop.
- Or have the env borrow the handle unless the capture is provably the
  last use, which is what `fat_sole_reader` checks for the flag.
