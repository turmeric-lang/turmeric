# A move-only temporary built before a `^multishot` perform in a later argument was used once per resume

**Severity: high (use-after-free).** Compiled path, flag-independent.
Found 2026-12-06 while fixing
[cps-recursive-sum-spine-never-dropped](../reported/cps-recursive-sum-spine-never-dropped.md).
Fixed the same day, by refusing the program.

## Repro

```turmeric
(defeffect Tick [] : int)
(defdata St (SNil) (SCons :int :St))
(defn total [xs : St] : int
  (match xs (SCons v rest) (+ v (total rest)) _ 0))
(defn build [n : int] : St (if (= n 0) (SNil) (SCons n (build (- n 1)))))
(defn ins [xs : St k : int] : St
  (match xs (SCons h t) (SCons h (ins t k)) _ (SCons k (SNil))))
(defn h [] : int (total (ins (build 2) (perform (Tick)))))
(defn main [] : int
  (println (handle (h) (Tick [] ^multishot k) (+ (resume k 1) (resume k 2))))
  0)
```

ASan: heap-use-after-free in `ins`, on the second resume.

## Root cause

`(build 2)` is evaluated, then the perform in the next argument captures the
continuation, which holds the built spine. Each resume re-runs `ins` over
that same spine. `ins` owns its parameter: it takes the spine apart and frees
the cells it does not reuse. So the second resume reads freed cells.

TUR-E0500 already refused the let-bound spelling,
`(let [b (build 2) t (perform (Tick))] (ins b t))`: `b` is unique and live
across a perform answered by a `^multishot` handler. Its walk (`ms2b_walk`,
`src/compiler/elab_effects.c`) followed named bindings only, so the same
value as an unnamed argument went through.

## Fix

`ms2b_walk` counts the performs of the effect it is checking. At each call it
notes the first argument that is a move-only (or linear) value other than a
bare variable, and a perform in any later argument is now E0500. The
argument may be a constructor or a call; a `^borrow` parameter is exempt, as
it is for a named binding.

```
error [TUR-E0500]: a unique (move-only) value of type 'St' passed to 'ins'
in 'h' is built before a perform in a later argument, answered by a
^multishot handler -- each resume re-runs the call with the same value
note: bind the perform's result with `let` first, then build the value
```

The check runs at elaboration, so `tur --interpret` refuses the program too.
No multishot program in the tree tripped it (78 files checked).

Fixture: `errors/multishot-unique-temp-before-perform`.
