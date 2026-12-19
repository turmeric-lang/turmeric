# Captured `^mut` cells the count does not cover still leak

**Severity: low (a leak of 16 bytes per cell -- 8 for the cell, 8 for its
count -- per evaluation of the `let`). No flags needed; the ownership flags
only change whether the closures beside it are freed.**

A `^mut` local that a lambda captures lives in a heap cell (`TurMutCell`).
Since 2026-12-19 a cell that nothing else frees is counted: its `let` and each
env that captures it hold one count, and the last release frees it
([owned-place-drop-orphans-captured-mut-cell](../archive/owned-place-drop-orphans-captured-mut-cell.md)).
`emit_cell_count_decide` (emit_expr.c) counts only cells it can prove safe,
and the `let` releases only on its normal exit. Every other cell is never
freed, as before the count existed. Each shape below was built with
`-fsanitize=address` and run with leak detection on 2026-12-19.

## Shapes that leak

1. **A `let` in tail position whose value is a lambda over the cell**, or a
   struct or `Option` holding one. The `let`'s release is emitted only on
   its normal exit, not on the path that hands the value back, so its count
   is never given back. Probes `tools/spike/probes/n240.tur` (88 bytes in 4
   allocations under `--enable=owned-sig`), `n241.tur` (80 in 4), `n246.tur`
   (40 in 2). A tail `let` whose value is a plain int read of the cell does
   release.

   ```turmeric
   (defn mk [k : int] : (fn [] int)
     (let [^mut n k f (fn [] : int (do (set! n (+ n 1)) n))]
       (set! n (+ n 1))
       f))
   ```

2. **An early `return` out of the `let`.** The release is on the normal exit
   only. 32 bytes in 2 allocations under `--enable=owned-containers`:

   ```turmeric
   (def ^mut g : (fn [int] int) (fn [x : int] : int x))
   (defn install [k : int] : nil
     (let [^mut n k]
       (set! g (fn [x : int] : int (+ x n)))
       (when (> k 100) (return nil))
       (set! n (+ n 1))))
   (defn main [] : int
     (install 1) (install 2) (install 3)
     (println (g 10))
     0)
   ```

   A `throw` out of the body is the same path.

3. **Any cell in a program with a multi-shot handler.** The whole decision is
   gated on `cps_program_resumes_once()`, because a copied continuation would
   copy an env without taking a count. The repro of shape 2 without the
   `return`, plus one `(Pick [] ^multishot k)` handler anywhere in the program:
   80 bytes in 4 allocations.

4. **A cell whose value is a wide box or an rc** (a `cstr` local, for
   example). Not counted. 32 bytes in 2 allocations for three `install` calls
   whose `^mut n : cstr` a stored lambda captures.

5. **A cell captured inside a form the decision does not walk**: a `handle`
   body, `defer`, inline C, a nested `defn`, async, generators, shift/reset,
   call/cc, stm, select, `letrec`. 16 bytes in 1 allocation for a lambda
   stored into a global from inside a `handle` body. A `letrec`-bound lambda
   over a `^mut (Vec int)` local leaks 72 bytes in 3 allocations -- the cell,
   and the vector it holds, which nothing frees once the cell is not -- and
   96 bytes in 4 when the body also `set!`s the cell (the replaced vector
   too); the same lambda bound by `let` is clean (probes `n290`, `n291`,
   measured 2026-12-19; no warning is printed, with or without
   `--enable=owned-sig`).

## Fix directions

- Shapes 1 and 2: release on every exit of the `let`, the tail hand-back and
  the early-return / throw unwinds included. The tail case needs the release
  after the value is computed but before it is returned. The value holds its
  own count through the env, so releasing the `let`'s count is safe there.
- Shape 3: take a count where a continuation copies an env (multi-shot
  resume), then drop the gate.
- Shape 4: the release already calls `emit_mut_cell_box_free`; lifting the
  wide-box / rc exclusion needs probes for each value kind.
- Shape 5: give each form an increment where it captures the cell (the
  investigation's step 2:
  [owned-sig-mut-cell-leak-investigation](../upcoming/owned-sig-mut-cell-leak-investigation.md)).
