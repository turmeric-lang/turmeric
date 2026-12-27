# owned-sig: compile time doubles per level on one nesting of `match`

**Status: open (2026-12-24).** The three nestings that were found in real
shapes are fixed (step 6 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).
This one was constructed to defeat that fix and is not.

**Severity:** low (compile time only, `--enable=owned-sig` only; nothing in
the fixtures, the probes or the matrices has the shape).

## Repro

`python3 tools/spike/owned-nest.py` prints it as the `every` shape, marked
KNOWN. At depth 3:

```turmeric
(defn run [k : int] : int
  (let [acc (vec-of (vec-of 0))
        cnt (vec-of 0)]
    (do
      (let [o3 (some (vec-of 3 k))]
        (match o3
          (Some v3)
            (do
              (let [o2 (some (vec-of 2 k))]
                (match o2
                  (Some v2)
                    (do
                      (let [o1 (some (vec-of 1 k))]
                        (match o1
                          (Some v1)
                            (do
                              (vec-push! cnt
                                (+ k (vec-len v1) (vec-len v2) (vec-len v3)))
                              (vec-push! acc v1)
                              0)
                          (None) 0))
                      (vec-push! acc v2)
                      0)
                  (None) 0))
              (vec-push! acc v3)
              0)
          (None) 0))
      (+ (vec-len cnt) (vec-len acc)))))
```

`tur --enable=owned-sig emit-c`, Debug build: 0.5 s at depth 8, 0.7 s at 10,
2.5 s at 12, 10 s at 14 (0.2 s with no flag at every depth). The program is
accepted and its output is right.

## Root cause

`match_needs_take` (`src/compiler/elab_ownsig.c`) walks a `match`'s arms dry
with the payload borrowed; if that is refused, the arms are walked again
with the payload taken. Here every level's trial is refused (the arm moves
its payload into `acc`), so every level is walked twice.

Step 6 remembers a trial's answer by the state of the outer locals the form
mentions. Between a level's two walks the payload above is first a view and
then an owner, and the inner forms mention it (`(vec-len v3)`), so their
keys differ and nothing is reused: `TUR_OSIG_TRIAL_STATS=1` prints
`remembered=0`.

## Fix directions

- Let the key ignore whether a mentioned local is a view or an owner when
  the form only reads it. That needs to know what "only reads" is for every
  use, which is the walk's own logic (callee summaries, lends).
- A budget of trial walks per function, after which a `match` borrows
  without a trial. It bounds the time and refuses a program for its size.
- Decide the take without a trial where the arm plainly moves a binder
  (here, `(vec-push! acc v1)`).
