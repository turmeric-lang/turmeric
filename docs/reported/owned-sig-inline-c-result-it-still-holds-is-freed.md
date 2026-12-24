# owned-sig: a container an inline-C function returns while still holding it is freed by the caller

**Status: open (2026-12-24).** Known since run 4 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)
and listed under its "Known holes and limits"; filed here so that it is
not only in a plan. Nothing is fixed.

**Severity:** high under `--enable=owned-sig` (use of freed memory in a
program that is right without the flag, with no error and no warning that
names the cause). No effect without the flag.

## Repro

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

Built with AddressSanitizer:

- no flag: prints `7` twice, no error;
- `--enable=owned-sig`: `heap-use-after-free`. The only diagnostic is
  `TUR-W0731` on `v` ("handed to inline C, so it leaks unless the code it
  went to frees it"), which is about `keep`, not about `kept`.

The suite has the same shape: `tests/fixtures/inline-c-tur-ret-heap-result`
passes without the flag and is the one fixture of 4,943 that reads freed
memory with it forced on (`tools/spike/owned-suite.sh --enable=owned-sig
--asan`, WRONG list).

## Cause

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

## Fix directions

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
