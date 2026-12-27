# fn-value-join-to-fat-param-after-perform-reads-dead-stack

**Summary:** an `if` of two lambdas handed to a `^fat` parameter, after a
`perform` in the same function, makes the callee's thunk read a stack slot
of a frame that has already returned.
**Severity:** medium. AddressSanitizer reports stack-use-after-return; the
ordinary build prints the right answer today. No flag is needed, and
`--enable=owned-sig` changes nothing.

> Status: OPEN, filed 2026-12-27. Found by `tools/spike/owned-fuzz.py`
> (seed 125 program 149 and seed 132 program 17) and cut down. Not
> investigated past the repro.

## Repro

```turmeric
(defeffect Ask [n : int] : int)
(defn thcall [th : (fn [] int)] : int (th))
(defn fatrun [^fat f : (fn [int] int) a : int] : int
  (thcall (fn [] (f a))))
(defn case1 [c : int] : int
  (println (perform (Ask 7)))
  (println (fatrun (if (> c 1)
                     (fn [x : int] : int (+ x 7))
                     (fn [x : int] : int (+ x 1)))
             3))
  0)
(defn main [] : int
  (handle (case1 2)
    (Ask [n] r) (resume r (+ n 32))))
```

```sh
TUR_RUNTIME=source \
  TUR_CC_FLAGS="-O1 -g -std=c99 -fno-strict-aliasing -fsanitize=address -L$PWD/build/src" \
  ./build/tur build repro.tur -o /tmp/repro && /tmp/repro
# ERROR: AddressSanitizer: stack-use-after-return
#   #0 in __fn_9__cps      (the thunk `(fn [] (f a))`)
#   #1 in __fn_9
#   #2 in thcall__cps
#   #3 in fatrun_b0
#   #4 in dk_run_impl
```

The ordinary build prints `39` and `10`, which is right.

## What makes it go away

| Change | Result under AddressSanitizer |
| --- | --- |
| one lambda in place of the `if` | clean |
| a `match` on an `Option` in place of the `if`, both arms lambdas | the same error |
| no `perform` and no handler | clean |

## Root cause

Not known. The frames say the thunk made in `fatrun` runs from the effect
driver (`dk_run_impl`) after `fatrun`'s own frame is gone, and reads
something that lived in a frame: a guess is the box the `if` joins its two
plain functions into, built on the stack of `case1`'s continuation, but
that was not checked.

## Fix directions

- Find which slot it is (`ASAN_OPTIONS=detect_stack_use_after_return=1`
  names the frame and the offset), then give that value the lifetime of
  the thunk that captured it.
