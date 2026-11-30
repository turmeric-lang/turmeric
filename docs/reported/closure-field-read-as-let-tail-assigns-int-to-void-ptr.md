# A closure field read as a `let`'s tail assigns `int64_t` to a `void *` temp

**Severity: low (a C compiler warning on correct code; the value is the same
bits, so the program runs right).** `tests/run.sh` fails any fixture whose
emitted C mixes pointer and integer representations ("emitted C confuses
scalar representations"), so a fixture cannot use this shape. Found
2026-11-30 while writing `mut-cell-shared-by-struct-lambdas-kept` for
[closure-stored-beyond-its-let-has-no-owner](closure-stored-beyond-its-let-has-no-owner.md).
It reproduces on `main` (`b5e8cc94`).

## Repro

```turmeric
(defstruct Holder [run : (fn [int] int)  tag : int])
(defn mk [k : int] : Holder (Holder (fn [x : int] : int (+ x k)) 1))
(defn get-run [k : int] : (fn [int] int)
  (let [h (mk k)]
    (.run h)))
(defn main [] : int
  (let [g (get-run 3)] (println (g 4)))
  0)
```

Prints `7`. The C compiler warns `assignment to 'void *' from 'long int'
makes pointer from integer without a cast [-Wint-conversion]` on:

```c
void * __t208;
__t208 = (int64_t)(h_15).run;
```

## Root cause

Not traced yet. A boxed closure field is read as an `int64_t` word, and the
`let`'s result temp takes the function's `void *` return type, so the store
needs a `(void *)(intptr_t)` cast that is not emitted. Binding the field first,
`(let [h (mk k) r (.run h)] r)`, emits no warning. A field read through a
parameter, `(defn get-run [h : Holder] : (fn [int] int) (.run h))`, does not
warn either (`fnfield-getter-closure-not-taken`).

## Fix directions

1. Emit the field read in the representation of the slot it lands in. Find
   where a `let` tail's value is stored into the block's result temp, and cast
   a word read into a pointer temp there.
2. Add the repro as a fixture once it emits clean C. `run.sh`'s representation
   check is then what guards it.
