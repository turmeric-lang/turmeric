# A continuation stored in a global and resumed from a later top-level call ran freed memory

**Severity: high (use-after-free; the program spun forever or printed
garbage).** Compiled path, flag-independent. Found 2026-12-06 while fixing
[cps-recursive-sum-spine-never-dropped](../reported/cps-recursive-sum-spine-never-dropped.md).
Fixed the same day.

## Repro

```turmeric
(defeffect Ask [] : int)
(defn w4 [] : int (+ 1 (perform (Ask))))
(def ^mut saved 0)
(defn start1 [] : int
  (handle (w4) (Ask [] k) (do (set! saved k) 0)))
(defn step [v : int] : int (resume saved v))
(defn main [] : int
  (println (start1))   ; 0
  (println (step 5))   ; 6 -- read freed memory before the fix
  0)
```

`effect-stored-k-in-global` passed only because its `main` was itself a CPS
function, so the whole program was one outermost DK entry. A non-CPS `main`
calls `start1` and `step` as two separate entries.

## Root cause

Every outermost DK entry frees its reap list on exit (`__dk_reap_run`,
`src/compiler/emit_dk_runtime.c`): the continuation frames, closure envs and
copies it allocated. `(set! saved k)` stores `dk_copy_range(k, NULL)` and
registers that copy with `__dk_reap_keep`. The copy shares its original
frames' envs. So when `start1`'s entry exited, it freed the stored copy and
everything that copy points at. `step`'s resume then ran freed frames.

## Fix

- The global store also records the global's address (`__dk_kslot_note`,
  emitted by `emit_letraw` in `src/compiler/emit_cps_ir.c`). The table holds
  64 slots, and a store that does not fit pins the reaper (`tur_dk_pinned`).
- At an outermost exit, if any noted slot is non-zero, `__dk_reap_run` does
  not free. It parks the list instead: it merges the entries into one
  reap-list segment (kind 6) that stays at index 0. A later entry's exit frees
  the parked segment along with its own entries, once no noted slot holds a
  continuation (e.g. after `(set! saved 0)`).
- `__dk_reap_ptr_once` and `__dk_reap_closure_once` skip a pointer the parked
  segment already holds, so nothing is freed twice.

Under `TUR_GC_ON` the collector owns these blocks, and nothing changes.

Fixture: `effect-stored-k-resumed-from-a-later-call` (leak-checked). It
covers a single resume, a generator resumed three times from separate calls
with unrelated CPS work in between, a reset, and a restart.
