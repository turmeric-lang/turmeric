# `--enable=owned-containers` reads freed memory on 15 small programs the flag-off build runs correctly

> **Status: RESOLVED 2027-01-01.** `--enable=owned-containers` was removed
> that day (its `EXPERIMENTS[]` row; the name is `TUR-E0310`, an unknown
> experiment), so no program can be built with it and the 14 cannot read
> freed memory that way. Nothing was fixed in `elab_owned.c`: the project
> owner decided on 2026-12-23 that `--enable=owned-sig` replaces the flag.
> Under `owned-sig`, measured 2026-12-24 and since, the 14 are 4 refused
> and 10 run without a sanitizer error and with the right output (4 free
> everything, 6 leak). What follows is the report as filed.

**Severity:** high under the flag (a program that builds with no message
reads freed memory or frees twice); none without it. The flag is an
experiment and off by default.

## What

`tools/spike/probes/` holds 579 programs of 10 to 30 lines, written to
attack ownership rules. None has inline C. Built with
`--enable=owned-containers` under AddressSanitizer, 18 abort. Four of those
abort with no flag too: `g8` calls `ok-val` on an `Err`, and `n536`, `n537`
and `n538` are the base compiler's
([match-payload-lambda-captured-by-lambda-freed-twice](../reported/match-payload-lambda-captured-by-lambda-freed-twice.md),
[mut-struct-with-lambda-through-generic-call-freed-twice](../reported/mut-struct-with-lambda-through-generic-call-freed-twice.md)).
**The other 14 print the right answer with no flag and abort with the
flag**: 13 `heap-use-after-free`, one `double-free`.

`--enable=owned-sig` refuses 4 of the 14 and runs the other 10 without a
sanitizer error and with the right output (4 free everything, 6 leak).

| Shape | Probes | Under the flag |
| --- | --- | --- |
| A `^mut` parameter assigned another container, then an element overwritten through it while a view of the element is live | `n116`, `n135` | heap-use-after-free |
| A generic function copies an element that owns something from one `Vec` to another | `n202` | double-free |
| A view of a `^thread-local` container captured by a lambda stored in a shared global, called after the thread ended | `n362`, `n363` | heap-use-after-free |
| A lambda that captured the lambda a global or a struct field holds, run after that global or field was assigned | `n309`, `n315`, `n329`, `n330`, `n335` | heap-use-after-free |
| A lambda that replaces the field it is being called through | `n327`, `n328` | heap-use-after-free |
| A sum's payload taken by a `match`, then read through a second name or taken again on the next turn of a loop | `n408`, `n453` | heap-use-after-free |

## Repro

The smallest, `n116`:

```turmeric
(defn f [^mut p : (Vec (Vec int))] : int
  (let [vv (vec-of (vec-of 1 2 3))]
    (set! p vv)
    (let [x (vec-get vv 0)]
      (vec-set! p 0 (vec-of 9))
      (vec-len x))))
(defn main [] : int
  (println (f (vec-of (vec-of 4))))
  0)
```

```sh
TUR_CC_FLAGS="-O1 -g -fsanitize=address -L$PWD/build/src" \
  ./build/tur --enable=owned-containers build tools/spike/probes/n116.tur -o /tmp/n116
/tmp/n116
```

Expected: `3` (what the build without the flag prints). Got:

```
ERROR: AddressSanitizer: heap-use-after-free ...
    #0 vec_hylen
    #1 f
freed by thread T0 here:
    #1 tur_hyowned_hydrop_hyword
```

`vv` and `p` are two names for one vector after the `set!`. The
`vec-set!` through `p` frees the element `x` still views.

`n330`, the lambda shape:

```turmeric
(defstruct Panel [on : (Option (fn [int] int)) n : int])
(def ^mut panel : Panel (Panel (None) 0))
(defn main [] : int
  (let [v : (Vec int) (vec-of 1 2 3)]
    (set! (.on panel) (Some (fn [x : int] : int (+ x (vec-len v)))))
    (let [old (. panel on)]
      (set! (.on panel) (None))
      (match old (Some f) (println (f 1)) (None) (println 0)))))
```

Expected `4`. The `set!` of the field frees the closure `old` still
holds (`drop_glue___env_12` in the report).

All 14 at once (about ten minutes; every line that says `got UNSOUND` is
one, less the four named above):

```sh
bash tools/spike/owned-probes.sh --enable=owned-containers | grep UNSOUND
```

A fifteenth is in the matrices of function values on the effects path
(`tools/spike/owned-matrix.py`): `capture` program `Fs4l9d`, a lambda taken
out of an `Option` by a `match`, captured by a second lambda that is put in
a second `Option`. It prints `7 9 0` with no flag and is a
heap-use-after-free with the flag (`python3 tools/spike/owned-matrix.py
--print Fs4l9d` writes it). The other 47 memory errors of that run are the
base compiler's: the same programs fail the same way with no flag.

The probes' `;; expect:` lines are `owned-sig`'s, so the rest of that
command's output (412 "not as expected") says nothing about
`owned-containers`.

## Root cause

Not looked for. Each shape is a second name for a value the analysis
treats as having one: a parameter and a local after `(set! p vv)`, two
vectors after a generic copy, a global and a lambda's capture. R1
(TUR-E0719) refuses some moves that would alias an owner and R2
(TUR-E0720) some reads held across a drop; these fourteen are neither
refused nor counted.

## Fix directions

Only if `owned-containers` is resumed. Each shape is one that
`--enable=owned-sig` met as a numbered hole and closed, so the plan's
"Holes found and closed during the spike" says what the rule was in each
case: a store of a parameter into a parameter gives the callee ownership
(`n135`), a copier over a type variable that owns is left unchecked
(`n202`), a `^thread-local` global's value is kept where a shared lambda
may have captured it (`n362`), a `set!` of a global keeps the old value
where a lambda may still hold it (`n309`, `n315`).
