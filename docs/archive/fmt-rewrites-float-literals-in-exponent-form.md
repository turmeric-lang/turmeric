# `tur fmt` rewrites a whole-number float literal in exponent form: `60.0` becomes `6e+01`

> **Status: resolved 2026-12-15.** A float literal the source spelled is now
> printed as spelled. See [Resolution](#resolution).

**Severity:** low (cosmetic; the value was always preserved, but CI's
`fmt --check` then insists on the odd spelling).

Found 2026-12-15 executing the
[manifold spice plan](../upcoming/spices/manifold-spice-plan.md): `tur fmt`
turned a test's `(smooth-out s 60.0 0.0)` into `(smooth-out s 6e+01 0.0)`,
and turmeric-spices' CI, which runs `tur fmt --check`, then requires the
rewritten form.

## Repro

```sh
printf '(f 60.0 360.0 90.0 30.0 0.375)\n' | ./build/tur fmt --stdin
# before: (f 6e+01 3.6e+02 9e+01 3e+01 0.375)
```

## Root cause

`fmt_num_literal` (`src/compiler/fmt.c`) re-renders every float from its
value. To keep high-precision literals exact it searches for the smallest
`%.*g` precision that `strtod` reads back to the same double. For a
whole number of 10 or more that precision is small -- 60.0 needs one
significant digit -- and `%g` switches to exponent notation whenever the
decimal exponent reaches the precision, so the shortest exact spelling is
`6e+01`. The value never changed (`2.6666666666666665` and long `PI` literals
survive), only the spelling.

At the time, 49 `.tur` files in turmeric-spices and 11 in this repo held a
literal in that form, most of them written by the formatter.

## Resolution

The formatter already keeps the source of the file it formats (`g_fmt_src`,
used to print a user reader macro's call as written), and every form keeps its
byte span. `float_source_spelling` (`src/compiler/fmt.c`) takes an `F_FLOAT`'s
source token when the span is known and the token reads back, with `strtod`,
to exactly the form's value followed by exactly its type suffix; the literal
is then printed verbatim. Anything else -- a synthesized form, a span that
does not cover just the literal -- falls through to the shortest-`%g` search
as before.

So an author's spelling survives (`60.0`, `1e+06`, `1.5f32`, a 21-digit `PI`),
and the files already rewritten to `6e+01` are left alone too: no reformatting
churn. Pinned by `fmt-stdin-float-spelling` in `tests/run-fmt.sh`.
