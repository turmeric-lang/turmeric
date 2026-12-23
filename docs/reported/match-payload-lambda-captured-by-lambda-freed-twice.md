# A lambda taken out of a matched sum and captured by another lambda is freed twice

**Status: open.** Not started.

**Severity:** high (a heap-use-after-free in a program with no `unsafe` and
no flag; eight lines). Base compiler. Found 2026-12-23 by the ownership
generator (`tools/spike/owned-fuzz.py`, seed 1 program 147 of its fifth
round; run 60 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).
`--enable=owned-sig` accepts the program and it fails the same way.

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
