# match-constructor-patterns-on-int-scrutinee-accepted

**Severity: high (SIGSEGV, no diagnostic).** A `match` whose arms are
constructor patterns accepts a scrutinee of type `int` -- a literal, or a call
whose result is `int` -- and the compiled program reads the integer as a
pointer to the sum.

## Repro

```turmeric
(defn main [] : int
  (println (match 5 (Some v) v (None) -1))
  0)
```

`tur check` reports nothing. `tur run` dies with SIGSEGV (gcc warns
`array subscript 0 is outside array bounds of 'tur_adt_Option[0]'`), `tur jit`
exits 1, and `tur --interpret` stops with `match: no arm matched`.

The realistic way to hit it is a function that returns a plain value, read as
if it returned an `Option`. `mutmap-get` returns `V` (0 when the key is
absent), so this memoizer crashes on its first cache hit, with or without
`--enable=owned-containers`:

```turmeric
(defn main [] : int
  (let [cache (:: (mutmap-new) (MutableMap int int))]
    (mutmap-set! cache (hash 3) 3 9)
    (println (match (mutmap-get cache (hash 3) 3)
               (Some v) v
               (None) -1)))
  0)
```

The miss path happens to work, since 0 reads as a null pointer, which the
emitted `switch (__scrut ? __scrut->tag : 0)` takes for `None`.

## Root cause

`elab_match` (`src/compiler/elab_structs.c`, the block after the literal-match
path, "If the scrutinee type is not already TY_ADT ...") retypes a scrutinee
that is not an ADT to the ADT of the first constructor pattern. That is a
deliberate leniency for an un-annotated parameter, which defaults to `TY_INT`,
and the CONV-S1/B2 comment there says matching it "proves it IS that ADT". But
the branch cannot tell a defaulted `int` from a real one: nothing records that
a type was defaulted, so a literal, an annotated `int` and an instantiated
`V = int` are retyped alike.

## Fix directions

- Refuse the retyping when the scrutinee's `int` is known to be real: an
  integer literal, a binding or call result whose type came from an
  annotation or a type argument. Keep it for an un-annotated parameter (the
  binding still carries the default) and for a call whose declared result is
  itself un-annotated.
- Or record "defaulted" on the binding and the call result when the default
  is applied, and retype only those.
- Either way the refusal is a plain type error ("match: scrutinee is `int`,
  but `(Some v)` is a pattern of `Option`"), and the suite tells how much
  legacy untyped code still leans on the leniency.

Found 2026-12-04 while probing owned-containers-plan P5 with a memoizer.
