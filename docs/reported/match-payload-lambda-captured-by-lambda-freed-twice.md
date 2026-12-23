# A lambda taken out of a matched sum and captured by another lambda is freed twice

**Status: open.** Not started.

**Severity:** high (a heap-use-after-free in a program with no `unsafe` and
no flag; eight lines). Base compiler. Found 2026-12-23 by the ownership
generator (`tools/spike/owned-fuzz.py`, seed 1 program 147 of its fifth
round; run 60 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).
With `--enable=owned-sig` it failed the same way until 2026-12-23; that
pass now marks such a lambda as borrowing what it captured (its hole 33),
so the flag-on build is clean. The flag-off build still fails.

## Repro

```turmeric
(defn somef [k : int] : (Option (fn [int] int))
  (Some (fn [x : int] : int (+ x k))))
(defn main [] : int
  (match (somef 2)
    (Some m9) (let [f10 : (fn [int] int) (fn [x : int] : int (+ x (m9 4)))]
                (println (f10 1)))
    (None) (println 0))
  0)
```

Built with `TUR_CC_FLAGS="-fsanitize=address ..."`: prints nothing and
stops with `heap-use-after-free` in `tur_closure_drop`. Without the
sanitizer it is a double `free`.

The lambda `f10` need not be called, and the `let` may sit in one branch of
an `if` inside the arm.

Other forms, each a `heap-use-after-free` with no flag (all in
`tools/spike/probes/n536.tur` and `n537.tur`, which pass with
`--enable=owned-sig`):

- the lambda written in place and called:
  `(Some m) (println ((fn [x : int] : int (+ x (m 4))) 1))`;
- the lambda handed to a function, and `m` used afterwards:
  `(Some m) (do (println (app (fn [x : int] : int (+ x (m 4))) 1)) (println (m 2)))`;
- a named scrutinee matched twice, `(let [o (somef 2)] (match o ...) (match o ...))`,
  or a function that does the match called twice with the same `o`;
- a global scrutinee, `(def ^mut cb : (Option (fn [int] int)) ...)`: the
  first `match` binds a lambda that captures the payload, a second `match`
  on `cb` then calls the freed lambda.

A sum the base compiler never frees hides it: with
`(defdata Two (T2 (fn [int] int) (fn [int] int)) (T0))` the same capture
frees the payload once and leaks the other one.

## Root cause

Two owners for the payload lambda `m9`:

- The capturing lambda's captured data owns it. `f10`'s drop glue releases
  every captured function value that is `^fat` unless the lambda is marked
  `fat_captures_borrowed` (`src/compiler/emit_expr.c:324`, twin at
  `src/compiler/emit_fns.c:6637`):

  ```c
  static void drop_glue___env_17(void *__p) {
      ...
      TUR_CLOSURE_DROP(__e->m9);
      free(...);
  }
  ```

  and `f10` is dropped where its `let` ends.
- The `match` owns it too. After the arms, the scrutinee temporary's drop
  releases the payload:

  ```c
  switch (_un_unsc_un21_22.tag) {
  case 1:
      TUR_CLOSURE_DROP(_un_unsc_un21_22.as.Some._0);
  ```

`m9` is a payload binding, a borrow of the scrutinee, but the capture is
treated as a move of it.

What `--enable=owned-sig` does, as one possible shape for the fix
(`src/compiler/elab_ownsig.c`, the `EX_CLOSURE` case, "hole 33"): a lambda
whose captured function handles are not all moved into it is marked
`fat_captures_borrowed`, so its drop glue leaves them to their owner. Where
the lambda is the handle's only holder (it leaves the arm, and the
scrutinee is a temporary) the capture stays a move.

## Fix directions

- Mark a lambda that captures a `match` payload binding of a function type
  as borrowing it (`fat_captures_borrowed`, per capture rather than per
  lambda if other captures of the same lambda are owned), when the lambda
  does not outlive the arm.
- Where the lambda does outlive the arm (it is the arm's value, or stored),
  the capture has to be the owner and the scrutinee's drop has to skip that
  payload.
- A fixture under `tests/fixtures/` with the repro, opted into
  `tests/run-leak-check.sh` (`requires.leak-check`), since `run.sh` builds
  fixture programs without a sanitizer and would only see the double free
  if the allocator aborts.
