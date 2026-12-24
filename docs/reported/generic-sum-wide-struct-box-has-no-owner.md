# A generic sum's by-value monomorph boxes a wide struct, and nothing owns the box

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/generic-sum-wide-struct-box-has-no-owner.0.tur` runs clean with no flag, runs clean with `owned-containers` and runs clean with `owned-sig`. Of the 16 fixtures this report names, built with `owned-sig` and none of their own flags: 12 run clean, 4 leak. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh generic-sum-wide-struct-box-has-no-owner`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

**Severity: low-medium (a leak of 16+ bytes per construction).**
Flag-independent, compiled path. Filed 2026-12-03, executing
owned-containers-plan P7 (a global sum that holds a plain struct).

## Repro

```turmeric
(defstruct Pos [x : int y : int])
(defdata Hold [A] (Has Pos A) (Gone))
(defn main [] : int
  (let [h (Has (Pos 3 4) 5)
        k h]
    (println (match k (Has p v) (+ (. p y) v) (Gone) 0)))
  0)
```

Built with `-fsanitize=address`: `16 byte(s) leaked in 1 allocation(s)`,
allocated in `ctor_Hold_Has__int` (freed since 2026-12-13, see "A copy"
below). The same for a `^mut` global of
`(Hold int)` on every `set!` (with or without `--enable=owned-containers`),
and for a local `(Hold (Vec int))`, which leaks its Vec too (a local sum of
containers is not dropped yet: the generic twin of
[sum-with-container-arm-node-never-freed](sum-with-container-arm-node-never-freed.md)).

## Narrowed 2026-12-13: a local that is only read

A `let` local of a fresh value that nothing copies or keeps frees its box
at scope exit now:

```turmeric
(let [h (Has (Pos k 4) 5)]
  (match h (Has p v) (+ (. p y) v) (Gone) 0))
```

The scope-exit free of a sum's payload box (`let_binding_vsp_box_freeable`,
`src/compiler/emit_expr.c`) and its CPS reap
(`emit_let_binding_vsp_box_reapable`) asked only the stdlib Option/Result
rule (`adt_field_is_ros_pointer_box`). While they ask and emit, the walk
they share (`boxed_struct_payload_walk`) now also counts a field
`adt_field_is_wide_box` boxes in a generic defdata's by-value monomorph,
the rule the typedef and the constructor key on (`g_vsp_wide_box`). The
walk's other clients (the erased carrier cell, the owned-container glue, the
match-temporary free, `rc/of`) keep their own answers. The escape walk is the
one `(Option Pt)` already uses, so a copy, a store, a return or a hand-off to
a keeping callee keeps the box, as before. The same goes for a local a fresh
call returns, a value with two boxes (`(Hold Pos)`), an `(Option Shape)`
over a wide by-value sum, those locals in a performing function, freed by
the entry boundary's reap after every resume, and a local in a self-tail-call
loop, freed before each jump. The loop's arguments are read first, which
matters for a struct wider than 16 bytes, whose binder borrows the box.
Fixture
`generic-sum-wide-struct-box-freed` (leak-checked, both flag arms; 528 B in
33 allocations before, 0 now).

### A copy (2026-12-13)

The repro above frees its box now. A bare copy in the same `let`, `k h`
(or `(:: h (Hold int))`), is another name for the local: it shares the box,
its own init is not fresh, so nothing frees through it. So the escape walk
asks the question of the copy as well: the box stays in when the copy
escapes in the body or in any later init, a copy of the copy included
(`vsp_let_init_escapes_d`, `src/compiler/emit_expr.c`). Only for plain
data: every field of every constructor a scalar or a struct of scalars
(`vsp_sum_plain_data`), so the shared box is all a copy shares, on either
flag arm. `(Option Pt)` takes the same road. A copy that is stored, returned
or captured by a lambda that outlives the scope keeps the box, as before.
Fixture `generic-sum-wide-struct-copy-freed` (leak-checked, both flag arms;
18504 B in 1056 allocations before, 0 now).

### A local lent to a callee (2026-12-13)

`(let [h (Has ..)] (rd h))` frees the box when `rd` keeps none of it. The
callee's `nonretain_sum_param_mask` takes only Option/Result and
type-variable parameters, and has consumers (the drop-after stamp) that
were never audited for a user sum. So a user generic sum's parameter gets
its own mask, `nonretain_vsp_param_mask` (`src/compiler/elab_fns.c`),
inferred by the same walk (`vsp_param_is_nonretaining`,
`src/compiler/emit_core.c`), where a hand-off to another callee's bit is a
read too (`rd2` lending on to `rd`). Only the `let` local's scope-exit
free reads it, and only for plain data (`g_esc_vsp_plain`): there a match
binder is a copy and the box is all a callee could keep. A callee that
stores the value, returns it, or performs keeps the box. Fixture
`generic-sum-wide-struct-lent-freed` (leak-checked, both flag arms; 12960
B in 759 allocations before, 0 now); `generic-sum-wide-struct-field-match`,
whose `(hold-sum h)` leaked 16 B, is leak-checked now too.

The same allowance reaches a producer: `(let [h (Has ..)] (do (rd h) h))`
or `(do (match h (Has p v) (set! gq p) ..) h)` hands its caller the only
box, so the producer is stamped `returns_fresh_sum_box` and the caller's
local frees it. `fresh_let_binding_returned` (`src/compiler/elab_fns.c`)
asks its escape question through `sum_box_plain_binding_escapes` when the
local's sum is plain data (`sum_type_plain_data`, `emit_core.c`, which the
emitter's copy and lend rules now share).

Writing it found two older bugs in the same walk, fixed with it (fixture
`sum-param-stored-by-callee-kept`):

- a callee that stores a binder of the whole scrutinee,
  `(match o q (set! g q))`, was stamped non-retaining: the non-strict walk
  did not follow `q`. So a caller freed an `(Option Pt)` argument's box that
  the global still held, a heap-use-after-free on the default build. The
  walk now asks its question of such a binder too (`box_uses_confined`'s
  match arm);
- a `(Hold int)` parameter, passed by pointer, handed to a constructor,
  `(Some h)` or `(Box1 h)`, fed the constructor the pointer: a cc error. The
  `pbp-param-into-ctor` deref covered a non-generic ADT only
  (`emit_expr.c`).

### A match on a fresh call (2026-12-13)

`(match (mk k) (Has p v) ..)` frees the box at the top of the arm that
answers, as `(Option Pt)` already did (`match_scrut_owns_vsp_box`,
`src/compiler/emit_expr.c`). A binder of a struct of at most 16 bytes is a
deref copy. A wider one is an SR4 borrow the body still reads, so a match
that owns the box binds a struct of scalars by copy instead
(`match_binder_copies_wide_box`, both binder sites). The match owns a
generic sum's wide box only when no arm binds the whole value or a wide
by-pointer struct that is not plain (`match_vsp_wide_owned`). Fixture
`generic-sum-wide-struct-match-call-freed` (leak-checked, both flag arms;
29008 B in 1610 allocations before, 0 now).

### Returned from an arm (2026-12-13)

A producer that returns its local from inside an `if` or `match` arm,
`(let [h (Has ..)] (if (> (rd h) 3) h (Gone)))`, is stamped
`returns_fresh_sum_box` when every arm tail is either that local or fresh
itself, and the local escapes nowhere else (`fresh_arm_tails`,
`src/compiler/elab_fns.c`; the escape walk sets the returning tails aside
through `esc_set_ignored_tails`, `src/compiler/emit_core.c`). So the caller's
`let` of the call frees the box. An arm that returns a global, a parameter,
another local, or a local it stashed keeps the producer unstamped (fixture
`sum-local-returned-from-arm-kept`, a value check). Fixture
`generic-sum-wide-struct-arm-returned-freed` (leak-checked, both flag arms;
16192 B in 1012 allocations before, 0 now).

The `let` frees the local on the paths that yield something else, too.
With the arm tails set aside, the escape walk says the box can leave only as
the `let`'s value, so the local's drop compares each box with that value's
and frees it unless the value holds it (`let_binding_vsp_box_handout`,
`src/compiler/emit_expr.c`). On the tail path the drop rides the scope-drop
channel every `return` fires, and the value is the returned word
(`TCO_LRETV_TOKEN` in `emit_scope_drop_entry`; a back edge returns none);
on the value path it runs after the result temp is set, and compares with
that. A self or group tail call with a non-scalar argument keeps the local,
since a back edge would hand the box to the next iteration, and so does a
performing function. This holds whether or not the producer is stamped: an
arm that returns a global, a parameter or another local frees the local
too. Fixture `generic-sum-wide-struct-handout-freed` (leak-checked, both flag
arms; 11488 B in 615 allocations before, 0 now).

### A `cstr` field (2026-12-13)

A payload struct of scalars and `cstr`s is plain data now
(`plain_scalar_kind`, `src/compiler/emit_core.c`): a copy of the string
field points at the string, never into the box, and no glue frees the
string with the box. So a 24-byte `(defstruct Rec [name : cstr x : int y :
int])` is copied out of a match-owned box rather than borrowed, and a local
of the sum read through a copy or lent to a callee that keeps only the
string frees its box. Fixture `generic-sum-wide-struct-cstr-field-freed`
(leak-checked, both flag arms; 19320 B in 805 allocations before, 0 now).

Still leaking:

- a `match` on a fresh call's value with no `let` whose payload struct is
  wider than 16 bytes and holds more than scalars and `cstr`s (a closure or
  a container field, say): that binder stays an SR4 borrow of the box, and
  the free runs at the top of the arm, before the body (see "A match on a
  fresh call" above);
- a `^mut` global's every `set!`, and a `(Hold (Vec int))` local;
- the caller's local of a call whose callee performs before returning a
  `let` local. The callee is not stamped `returns_fresh_sum_box`.
  (**Fixed 2026-12-15** for a caller whose `let` keeps the value in: the
  callee is `returns_fresh_sum_box_reaped`, fresh up to the perform, and the
  CPS reap of the caller's local now takes such a call's box too
  (`emit_let_binding_vsp_box_reapable`, `src/compiler/emit_expr.c`), once
  per box, so a `^multishot` resume that hands the same box out twice frees
  it once. A caller that stores the value keeps it. Still leaking: a
  performing caller that hands the value on as its own result, whose caller
  cannot take it. Fixtures `generic-sum-from-performing-producer-freed`
  (leak-checked, both flag arms; 96 B in 6 allocations before) and `-kept`.
  **Fixed 2026-12-14:** one that returns a copy of a `let` local, `(let [h
  (Has ..) j h] j)`. `fresh_let_binding_returned` (`src/compiler/elab_fns.c`)
  now reads the copy's init as the source's when the source is named nowhere
  else in the `let`; a source stored, read after the copy, or copied twice
  still declines. Fixtures `sum-copy-of-let-local-returned-freed`
  (leak-checked; 128 B in 8 allocations before) and
  `sum-copy-of-let-local-returned-kept`.)
- a fresh sum handed straight to a callee that stores it or returns it,
  `(keep-it (Has (Pos i 9) 9))`, `(use (idh (Has ..)))`: the callee is not
  in `nonretain_vsp_param_mask`, so the caller cannot free the box
  (`sum-temporary-arg-to-reader-kept`). 16 B per call;
- a producer's local on a path whose arm does not return it, when a back
  edge in the `let` takes a non-scalar argument, or the function performs
  (see "Returned from an arm");
- the value a producer returns from an arm that names a parameter, a global
  or a second local: the producer is not stamped, so the caller keeps it.

## Fixed 2026-12-14: a fresh sum handed straight to a reader

`(use (Has (Pos i 4) 5))` and `(use (mk i))` used to leak the box on every
call: the temporary has no `let`, so nothing owned it. The call elaborator
now stamps a fresh plain-data sum argument for `drop_after` when the callee
keeps none of that parameter (`nonretain_vsp_param_mask`,
`elab_call.c` stamp_fresh_sum_arg's caller), and the emitter frees its wide
box after the call -- through the pending-drop list, which now records
whether an entry's box is a monomorph's wide box (`vsp_pending_wide`), and
through the CPS deferred drop (kind 3) when the caller performs. Two
arguments, a getter that returns a struct copied out of the payload, and a
performing caller all free (`sum-temporary-arg-to-reader-freed`, 576 B in
36 allocations before).

## Root cause

SR2 gives a generic defdata a by-value monomorph (`tur_adt_Hold__int`), and
the monomorph stores a field wider than a word -- the concrete `Pos` as much
as a type argument instantiated at one -- as an `int64_t` pointer to a
malloc'd box (`types.c`, the monomorph typedef keys off
`adt_field_is_wide_box`; the constructor mallocs the box). The layout keeps
the monomorph in step with the generic int64 carrier a spec reads.

The sum itself flows by value and is a copy type when it holds no move type
(`(Hold int)`): `k` above is a bitwise copy of `h`, so both hold the same
box. No drop glue frees it, and none safely could without knowing that no
copy is left.

Under `--enable=owned-containers` a global whose constructors hold a
container or a closure beside the struct (`(Hold (Vec int))`) is a sum
place, and its `set!` frees the box (fixture `owned-global-struct-sums`):
such a sum is a move type, so the global holds the only copy. A sum of plain
values and structs alone is not a place, for the reason above.

## Fix directions

1. Store a wide by-value field INLINE in the by-value monomorph (as a
   non-generic by-value defdata does), boxing only where the value crosses
   to the int64 carrier. The box would then exist only at the carrier
   boundary, where its owner is the carrier node.
2. Or give the monomorph clone glue that deep-copies the box on copy (as
   `adt_byval_spine_clonable` does for a by-value recursive sum) and drop
   glue that frees it -- costly for a type users read as plain data.
