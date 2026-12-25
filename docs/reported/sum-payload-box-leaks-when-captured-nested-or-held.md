# The box a sum keeps a struct payload in leaks when the sum is captured, nested, held in a struct, or handed back by a function that performs

**Severity:** low (16 bytes a call; no memory error, right answers).
Filed 2026-12-25 from the owned-signatures work. The same with and
without `--enable=owned-sig`, which says nothing about any of them.

`(Some (Pt 3 k))` keeps the struct in a 16-byte box. The base compiler
frees that box where the local that holds the `Option` ends its scope
(`let_binding_vsp_box_freeable`, `src/compiler/emit_expr.c`; in a
function the CPS backend lowers, `emit_let_binding_vsp_box_reapable`).
Five shapes where nothing frees it:

## Repro

```turmeric
(defstruct Pt [x : int y : int])
(defstruct W [o : (Option Pt) n : int])
(defn idf [i : int] : int (+ i 0))
(defn pts [o : (Option Pt)] : int
  (match o
    (Some p) (+ (. p x) (. p y))
    (None)   0))
(defeffect Ask [n : int] : int)
(defn work [i : int] : int
  (let [j (perform (Ask i))]
    (+ j i)))

;; 1. captured by a lambda that stays in the function
(defn captured [i : int] : int
  (let [o (Some (Pt 3 (idf i)))
        f (fn [z : int] : int (+ z (pts o)))]
    (f 1)))

;; 2. inside another Some
(defn nested [i : int] : int
  (let [o (Some (Some (Pt 3 (idf i))))]
    (match o (Some q) (pts q) (None) 0)))

;; 3. held in a struct's field
(defn held [i : int] : int
  (let [w (W (Some (Pt 3 (idf i))) 2)]
    (+ (pts (. w o)) (. w n))))

;; 4. handed back by a function that performs
(defn mk [i : int] : (Option Pt)
  (let [o (Some (Pt 3 (idf i)))]
    (do (work i) o)))
(defn handed-back [i : int] : int (pts (mk i)))

;; 5. handed back from one arm of an `if`, by a function that performs
(defn mk2 [i : int] : (Option Pt)
  (let [o (Some (Pt 3 (idf i)))]
    (if (> (work i) 20) o (None))))
(defn handed-back-arm [i : int] : int (pts (mk2 i)))

(defn run [i : int n : int acc : int] : int
  (if (= i n)
    acc
    (run (+ i 1) n
      (+ acc (handle (+ (captured i) (+ (nested i) (+ (held i)
                        (+ (handed-back i) (handed-back-arm i)))))
               (Ask [n] k) (resume k n))))))
(defn main [] : int
  (println (run 0 30 0))
  0)
```

Build with `TUR_CC_FLAGS="-O1 -g -fsanitize=address"` and run with
`ASAN_OPTIONS=detect_leaks=1 LSAN_OPTIONS=use_stacks=0:use_registers=0`.

## Measured (2026-12-25, each shape alone, 30 calls)

| Shape | In a function that performs | With no effect in the program |
| --- | --- | --- |
| 1. captured by a lambda that stays | 480 B in 30 | 480 B in 30 |
| 2. inside another `Some` | 480 B in 30 | 464 B in 29 |
| 3. held in a struct's field | 480 B in 30 | 480 B in 30 |
| 4. handed back | 480 B in 30 | clean |
| 5. handed back from one `if` arm | 480 B in 30 | clean |

The numbers are the same with `--enable=owned-sig`. Shapes 1 to 3 do
not need the effect; 4 and 5 are the CPS backend's only.

## Root cause (not traced past the first test)

- 4 and 5: the comment over `emit_let_binding_vsp_mut_reapable` says it
  for the `^mut` case and it holds here: "a performing function's result
  is no fresh box to its caller". The caller's free of a fresh call's box
  asks `call_returns_fresh_sum_box_reaped`, which does not admit these.
- 1: the escape walk reads a capture as an escape, and the lambda's env
  does not own the box.
- 2: `adt_app_has_boxed_struct_payload` asks whether the payload is a
  struct; here it is a sum that holds one.
- 3: a struct local's field frees (`struct_scp_field_mask`) cover a
  field that holds a lambda, not a field whose sum keeps a box.

## Fix directions

Each is the base compiler's. With `--enable=owned-sig` the pass could
take the box instead: its drop of a sum already frees the box of a value
a `set!` replaces (`osig_build_drop_replaced`), and would need a mark
that turns the base compiler's own free off for that local, as
`osig_frees_fns` does for lambdas.

Probe `tools/spike/probes/n644.tur` pins the five under the flag.
