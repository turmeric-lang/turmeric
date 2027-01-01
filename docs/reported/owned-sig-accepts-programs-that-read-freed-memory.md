# `owned-sig` accepts 17 programs that read freed memory

> **Status:** Open, filed 2027-01-01. **All 17 are refused since the same
> day** (thirty-sixth part of the plan's step 8), and so are two more
> faults found while varying them. `bash tools/spike/owned-old-errors.sh`
> exits 0: 151 refused, 27 with no memory error, 0 read freed memory.
> The suite with the flag forced on has run on the fixed build: the same
> 8 wrong programs as before the fix, none new. **Still to do before this
> report is closed:** the leak compare against no flag has not finished on
> the fixed build.
>
> Found while preparing to remove `owned-containers`: its error fixtures
> had never been run under `owned-sig`. "17" below is the count on the day
> it was found.

**Severity: high (`--enable=owned-sig` only).** A program that is correct
with no flag builds with the flag, with no error and no warning, and reads
or frees memory that is already freed.

## What

`tests/fixtures/errors/` holds 178 programs written for
`--enable=owned-containers`, each one refused by that flag because it would
read or free memory twice. Run under `--enable=owned-sig`:

| With `owned-sig` | With no flag | Programs |
| --- | --- | --- |
| refused | any | 134 |
| builds, no memory error | clean or leak | 27 |
| **builds, reads freed memory** | **clean (10) or leak (7), no memory error** | **17** |

All 17 are one fault seen five ways: **the pass does not check aliasing.**
It frees the element a `vec-set!`, a pop or a take replaces, and it lets a
function hold a read of an element across a call, and it never asks whether
that call can reach the same container by another name.

| Fixture (`tests/fixtures/errors/`) | Shape | With `owned-sig` | With no flag |
| --- | --- | --- | --- |
| `owned-callback-drops-through-wrapper` | a function value handed beside the container it changes | heap-use-after-free | leak, 112 B |
| `owned-callback-drops-under-held-read` | a function value handed beside the container it changes | heap-use-after-free | leak, 168 B |
| `owned-callback-drops-under-lent-read` | a function value handed beside the container it changes | heap-use-after-free | leak, 168 B |
| `owned-let-read-lent-to-a-dropping-callback` | a function value handed beside the container it changes | heap-use-after-free | clean |
| `owned-global-lent-beside-taking-callback` | a function value handed beside the container it changes | heap-use-after-free | clean |
| `owned-same-container-two-params` | one container handed for two parameters | heap-use-after-free | clean |
| `owned-same-container-lent-read` | one container handed for two parameters | heap-use-after-free | clean |
| `owned-same-container-through-wrapper` | one container handed for two parameters | heap-use-after-free | clean |
| `owned-read-lent-beside-its-container` | one container handed for two parameters | heap-use-after-free | clean |
| `owned-global-lent-taken-by-callee` | a global lent to a call that also changes it by name | heap-use-after-free | clean |
| `owned-global-named-and-param-taken` | a global lent to a call that also changes it by name | heap-use-after-free | clean |
| `owned-container-lent-across-handler` | a read held across code the function cannot see (a handler, an escaped lambda) | heap-use-after-free | clean |
| `owned-read-lent-across-handler` | a read held across code the function cannot see (a handler, an escaped lambda) | heap-use-after-free | clean |
| `owned-escaped-lambda-reentered-under-read` | a read held across code the function cannot see (a handler, an escaped lambda) | heap-use-after-free | leak, 56 B |
| `owned-glued-sum-read-kept` | a read used after its container replaced the element | heap-use-after-free | leak, 160 B |
| `owned-let-lambda-element-read-called-after-drop` | a read used after its container replaced the element | heap-use-after-free | leak, 656 B |
| `owned-returns-read-kept` | a read used after its container replaced the element | double-free | leak, 264 B |

## Minimal repro

`tests/fixtures/errors/owned-callback-drops-under-held-read/input.tur`:

```turmeric
(defn run [vs : (Vec (Vec int)) f : (fn [] int)] : int
  (let [x (vec-get vs 0)]
    (f)
    (vec-len x)))

(defn go [k : int] : int
  (let [v (vec-of (vec-of 1 2))]
    (run v (fn [] : int (do (vec-set! v 0 (vec-of 9)) 0)))))

(defn main [] : int (do (println (go 1)) 0))
```

`run` holds `x`, a read of `vs`'s first element, across `(f)`. The lambda
replaces that element, and under `owned-sig` the `vec-set!` frees what it
replaces. `(vec-len x)` then reads freed memory (`heap-use-after-free` in
`vec_hylen`). With no flag the `vec-set!` frees nothing: the program leaks
168 B and is otherwise correct. `owned-containers` refuses it with
TUR-E0720 at the call of `run`.

## To run it again

```sh
bash tools/spike/owned-old-errors.sh            # all 178, about 8 minutes
bash tools/spike/owned-old-errors.sh 'owned-same-container'
```

It prints one line per fixture (verdict with `owned-sig`, verdict with no
flag) and exits 1 while any fixture is unsound with the flag and not with
none.

## Why it was not seen

Every check of `owned-sig` so far ran programs written for it or generated
for it: the 333 owned programs, the probes, the matrices, the generator,
and the suite with the flag forced on. None of those runs puts these 178
under `owned-sig`: each has a `flags` file of its own that names
`owned-containers`. The generator writes no program that hands one
container to a call twice.

The plan's R1 row "no use of freed memory" said "none known", and R1 was
marked met on 2027-01-01 on that statement. The statement was wrong, and
the plan is corrected.

## Fix directions

The old flag's rules are the list of what must be refused or made safe.
In the order the table groups them:

1. A call that hands a container to one parameter and, to another, a
   function value that captures or names that container, where the callee
   holds a read of an element across a call of the function value: refuse
   at the caller (`owned-containers`' TUR-E0720).
2. One container handed for two parameters of a callee that holds a read
   through one while it replaces or takes through the other: refuse at the
   caller.
3. A global lent to a callee that changes the global by name under its
   read: refuse.
4. A read of an element held across a call of code the function cannot
   see (an installed handler, a function-valued global or parameter):
   refuse, or copy the read.
5. A read used after its own container replaced the element, in one
   function: refuse at the use.

Each needs a function's summary to say two more things than it does:
which parameters it holds an element read of across a call, and through
which parameters or globals it may drop, replace or take an element.
`owned-containers` computes both (`src/compiler/elab_owned.c`), which is
one reason not to delete that file before this is done.

## What was done (2027-01-01)

Direction 1 to 5 above, as refusals, in `src/compiler/elab_ownsig.c`
(`alias_args`, and a summary that records `cap_disc` and which global a
function discards from). The plan's
[thirty-sixth part](../upcoming/owned-signatures-spike-plan.md) has the
rules and the numbers. Varying the 17 found more than the 17:

| Also accepted, and read freed memory | Now |
| --- | --- |
| a read of an element held across a call of a `def`-bound global that holds a function value (the call was read as a call of a C function) | refused |
| a generic getter, `(defn get-it [A] [v : (Vec A) i : int] : A (vec-get v i))`, whose result was a view of nobody | refused when the element is used after the container changed |
| a let-bound lambda that captured a read, called after the container replaced the element | refused |
| a read of a `(Option Pos)` element (a sum the vector frees through glue) used after `vec-set!`, or pushed into a second vector | refused |

**What keeps them refused:** 19 error fixtures,
`tests/fixtures/errors/owned-sig-*` (the 17 programs under this flag, and
the first two rows above), which `tests/run.sh` runs; probes `n833` to
`n846`; and `tools/spike/owned-old-errors.sh`, which exits 1 if any of the
178 reads freed memory under the flag and not without it.

**What it cost:** nothing measured. The 333 owned programs are 211 clean,
18 leak, 104 refused, as before; the other 864 probes are as before,
except `n206`, which gained a TUR-W0733; the suite with the flag forced
on has the same 8 wrong programs and one refusal fewer.

**The first cut of the fix was itself wrong.** Pushed before the forced-on
suite had run, it made `generic-map-assoc-sig-tyvar-value`, refused until
then, build and read freed memory (an element of a fresh map, read through
a cast), and it refused `sum-passthrough-param-not-dropped`, which built.
The forced-on suite found both; both are fixed (`n847`, `n848`).

**What is not known:** whether there is a twentieth. The 17 sat unseen
for weeks because one corpus had not been run; the rules above come from
that corpus and from varying it by hand, not from a proof.

## What this blocks

- R1 of [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md):
  the project owner decided it met before this was found, and has not
  been asked again since.
- Removing `owned-containers`: no longer, once the leak compare is in. Of
  its 178 error fixtures, 151 are refused under
  `owned-sig` and 27 are not (22 run clean, 5 leak, none with a memory
  error); those 27 are programs the old flag refuses and this one accepts,
  and each needs a look when its fixture is ported.
