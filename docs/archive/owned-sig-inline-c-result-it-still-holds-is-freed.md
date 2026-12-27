# owned-sig: a container an inline-C function returns while still holding it is freed by the caller

**Status: resolved 2026-12-24** (the day it was filed; hole 35 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).
The repro below prints `7` twice under AddressSanitizer with the flag, and
`tests/fixtures/inline-c-tur-ret-heap-result` passes with the flag forced
on. See [Resolution](#resolution).

**Severity (when open):** high under `--enable=owned-sig` (use of freed
memory in a program that is right without the flag, with no error and no
warning that names the cause). No effect without the flag.

## Repro (as filed)

````turmeric
```c
static void *stash;
```

(defn keep [v : (Vec int)] : nil
  ```c
  stash = (void *)(intptr_t)v;
  ```)
(defn kept [] : (Vec int)
  ```c
  return (__TUR_RET__)(intptr_t)stash;
  ```)

(defn main [] : int
  (let [v : (Vec int) (vec-new)]
    (vec-push! v 7)
    (keep v)
    (println (vec-get (kept) 0))
    (println (vec-get (kept) 0))
    0))
````

Built with AddressSanitizer, before the fix:

- no flag: prints `7` twice, no error;
- `--enable=owned-sig`: `heap-use-after-free`. The only diagnostic is
  `TUR-W0731` on `v` ("handed to inline C, so it leaks unless the code it
  went to frees it"), which is about `keep`, not about `kept`.

The suite has the same shape: `tests/fixtures/inline-c-tur-ret-heap-result`
passes without the flag and is the one fixture of 4,943 that reads freed
memory with it forced on (`tools/spike/owned-suite.sh --enable=owned-sig
--asan`, WRONG list).

## Cause (as filed)

The pass cannot read a C body, so it judges an inline-C function by its
signature. A container in the declared return type is taken to be a new
value: the caller binds it to a hidden local and frees it after its reader
(`(vec-get (kept) 0)` frees the vector after the read). `kept` hands back
the vector `stash` still points to, so the first call frees it and the
second reads it.

The same convention already holds for `(Option T)` and `(Result T E)`
boxes an inline-C body returns (CLAUDE.md, "No Lazy `:int` Stand-Ins": the
box is owned by the caller, "do not declare `option`/`result` for a box
something else owns"). For containers it is new with this flag, and no
existing program was written to it.

## Fix directions (as filed)

1. **Do not free what user inline C returns unless it says so.** Take a
   container result of inline C outside the library as a view of nobody
   (never freed here, `TUR-W0731` naming the function), and let `^own` on
   the result, or a marker of that kind, state that it is new. Sound by
   default; programs whose inline C does build a new container leak until
   annotated. This follows the order the owner set: soundness, then leaks.
2. **Keep the convention and refuse what can be seen.** A body that
   returns a `static` or an argument could be flagged by a textual scan of
   the C; it would not see a pointer reached any other way.
3. **Keep the convention and document it** (the state today:
   [owned-sig-guide](../guides/owned-sig-guide.md#what-it-does-not-check)).

## Resolution

Direction 1, in `src/compiler/elab_ownsig.c` (`callee_summary`,
`user_leaf`):

- What a function written in inline C **outside the library** returns is
  no longer the caller's to free. It is taken as a value the body still
  holds: read, never freed here, and refused where an owner is needed.
  This covers a container and a sum or struct that holds one (the same
  defect existed through `tur_some_ptr(held)`; the box of an `Option` or
  `Result` is still freed as it is without the flag).
- `^own` before the return type (`(defn make-row [n : int] ^own : (Vec
  int) ...)`) says each call makes a new value, which the caller then
  frees. `^borrow` there says the body holds it. With nothing written the
  build warns once per function (`TUR-W0732`), because a new container
  such a body made now leaks.
- Two forms a call through a function type reaches are refused, since a
  function value's result is the caller's: a function written in C with
  no `^own` on its result used as a value, and a lambda written in C that
  returns a value with an owner (`tur explain TUR-E0724 fn-value`).

Checked: probes `n548` to `n563` and `n391` under
`tools/spike/owned-probes.sh` (each form, with nothing written, with
`^borrow` and with `^own`), the fixtures
`tests/fixtures/owned-sig-inline-c-result-marks` and
`tests/fixtures/errors/owned-sig-inline-c-fn-as-value`, and
`inline-c-tur-ret-heap-result` and `r7rs-threads-lifecycle` (the two
programs of the suite with this shape) with the flag forced on under
AddressSanitizer.

What the fix does not do is in the user guide, not here:
[owned-sig-guide](../guides/owned-sig-guide.md#what-it-does-not-check)
(`^own` on a body is trusted, not checked).
