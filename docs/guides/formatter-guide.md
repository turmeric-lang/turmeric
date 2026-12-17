---
title: Formatter Guide
category: Editor and IDE
description: `tur format` CLI and web REPL Format button
tags:
  - style
---

# Code Formatting in Turmeric

Turmeric ships a built-in formatter that produces canonical, consistent style
for `.tur` source files. It is a pure pretty-printer: it reads source text,
walks the `Form` tree produced by the existing reader, and re-emits formatted
output. It never touches the elaborator or code generator, so it works on any
syntactically valid file regardless of type errors.

## CLI usage

```sh
# Format a file and print to stdout
tur format myfile.tur

# Format stdin and print to stdout
tur format < myfile.tur

# Overwrite a file in-place
tur format myfile.tur > myfile.tur.tmp && mv myfile.tur.tmp myfile.tur

# Check whether a file is already formatted (exits 1 if not)
tur format --check myfile.tur

# Show a unified diff of what formatting would change
tur format --diff myfile.tur
```

`tur format` reads with the reader the file's extension selects (`.tur.sweet`
is sweet-exp, `.scm` is Scheme), and a `#lang` line takes over when the
extension says plain Turmeric. Input on stdin carries no extension, so name
its dialect with `--lang` -- the same vocabulary as `tur fmt --lang`, which
takes a reader name (`sweet`, `neoteric`, `r7rs`, ...) or any base
`tur dialects` lists (`saffron/sweet`, `turmeric/neoteric`, ...):

```sh
tur format --lang sweet < buffer.tur.sweet
```

Prefer `tur fmt`, which has the same `--lang` and also formats in place.

`tur fmt` on a directory skips `build/`, `.git/`, the `.tur*-cache` directories
and `*.html.tur` files -- the template spice's markup inputs, which are not
Turmeric source. A file named on the command line is formatted regardless.

The `--check` flag is useful in CI:

```sh
# Fail the build if any .tur file is not canonically formatted
find stdlib -name '*.tur' | xargs -n1 tur format --check
```

## Web REPL

The Try Turmeric web interface has a **Format** button in the editor toolbar
(between Clear and Share). It calls `turi_wasm_format()` from the WASM module
and replaces the editor contents with the formatted output.

Keyboard shortcut: `Alt+Shift+F` (or `Option+Shift+F` on macOS).

## Formatting rules

### Line width

The line width is **80 columns**. A form is emitted on one line if it fits;
otherwise it is broken into a block layout. Only what cannot be broken -- a
long string literal or URL, a comment, a line of inline C -- runs past 80.

Indentation is two spaces.

### Line breaking

The formatter measures each form's **flat width** -- the column count it would
occupy if rendered on a single line with no breaks -- and checks it against the
columns left on the current line. What has to follow the form on that line
counts too: the closing `)))` of the forms it ends, and the rest of a header (a
`defn`'s `: int` after its parameter vector). A call that fits up to column 80
on its own is broken if its closers would land past it. The decision is
per-form, not per-file: a form that fits stays inline; one that does not is
broken into a block layout.

Four things force a break regardless of width:

1. **Interior newlines.** A form whose flat rendering contains a literal newline
   (a multi-line string, a multi-line inline-C block) is unmeasurable, so every
   enclosing inline check declines and the form is broken.
2. **Interior comments.** The flat printer has no way to re-emit comments (the
   AST carries no comment nodes), so a form whose source span contains a `;`
   comment is reported as unmeasurable. This prevents the formatter from
   silently deleting a comment by collapsing the form around it -- and it
   propagates upward, so a comment inside a vector nested in a call that would
   itself fit cannot be flattened away one level up.
3. **Multi-pair `let` / `let*` / `loop`.** A binding vector with two or more
   pairs is always broken one pair per line, per the house style.
4. **A body of two or more forms.** One line is one expression. A `defn`,
   `defmacro`, `fn`, `let`, `loop`, `do`, `when`, `unless` or `while` whose
   body holds two or more forms is always broken, one form per line, however
   short: `(defn main [] : int (println "hi") 0)` is three lines.

Rules 3 and 4 are enforced at measurement time (the form is reported as
unmeasurable), so they propagate: a multi-pair `let` nested inside an `if`
test forces the `if` to break too.

### Try inline first

Every form tries a one-line rendering first, unless one of the rules above
forbids it. `(defn add [x : int y : int] : int (+ x y))` and
`(fn [x : int] : int (* x 10))` stay on one line when they fit; a single-pair
`let` does too. A form that does not fit takes its block layout:

| Form | Layout |
|---|---|
| `defn` | `(defn name params :ret\n  body...)` |
| `defmacro` | same as `defn` |
| `fn` | `(fn params\n  body...)` |
| `let` | `(let [bindings...]\n  body...)` -- each binding pair on its own line |
| `if` | `(if test\n  then\n  else)` |
| `when` / `unless` | `(when test\n  body...)` |
| `do` | `(do\n  form...)` |
| `case` | `(case expr\n  pat result...)` -- each arm on its own line |
| `cond` | `(cond test1 body1\n      test2 body2)` -- tests and bodies in two columns |
| `loop` | `(loop [bindings]\n  body...)` |
| `handle` | `(handle expr\n  arm...)` |
| `defclass` | `(defclass Name [params]\n  method...)` |
| `definstance` | `(definstance Name Class Type\n  impl...)` |
| `defpackage` / `defscript` | `(defpackage name\n  :key value...)` -- one field per line |
| `defeffect` | `(defeffect Name [] :ret)` |

A `defn` or `fn` signature stays on the opening line whole: the parameter
vector, any effect rows and frames (`#fx{IO}`, `#reads v`), and the result type
(with its `^attr`s, as in `^fat :ptr<void>`). If the parameter vector does not
fit, it breaks one parameter per line.

### Regular function calls

- If the whole form fits on the current line, emit it inline.
- Otherwise emit the head and first argument on the opening line, then each
  remaining argument on its own line, indented **two spaces** from the opening
  paren -- not aligned under the first argument.

```turmeric
(println (str-concat "Hello there, my good friend "
           (str-concat name ", and welcome!")))
```

### Keyword arguments

When a call's trailing arguments alternate `:keyword value` -- `:refer [...]`
in an import, `:as name`, an options tail -- each pair stays together on a
line of its own when the call breaks. A call that starts with them keeps its
first pair on the opening line.

```turmeric
(import raylib/core
  :refer [init-window window-should-close begin-drawing end-drawing
          clear-background set-target-fps])
```

### Vectors, maps, sets

- `[...]` -- inline if total width fits. Otherwise a vector of plain names,
  numbers and strings **fills** its lines, aligned one past the `[` (the
  `:refer` above); any other vector goes one element per line, keeping a
  `name : type` pair together.
- `#map{...}` / `#{...}` maps -- inline if total width fits; otherwise one
  key-value pair per line, entries aligned one past the opening brace.
- **A map that is the value of a key** -- a map entry, a keyword argument, a
  manifest field -- and does not fit opens a **block**: the brace stays on the
  key's line, the entries go one indent past the key, one per line, and the
  values line up in a column after the widest key. Hanging the entries off the
  brace instead moves each level of nesting right by the key's width plus the
  brace's; a manifest three levels deep ran past 100 columns that way.

  ```turmeric
  (defpackage demo
    :name "demo"
    :spices #map{
      "raylib" #map{
        :url    "https://github.com/turmeric-lang/turmeric-spices"
        :ref    "main"
        :subdir "spices/raylib"}
      "test"   #map{:path "../test"}})
  ```

- `#set{...}` sets -- inline. (The `#s(...)` set form breaks one element per
  line.)
- `#fx{...}` effect rows are preserved in their explicit spelling.

### Blank lines

One blank line is kept between top-level forms (two before a `;;` section
header, when the source had them). Inside a form, a blank line between two body
forms, two keyword pairs or two map entries is kept where the source had one --
it is how a `defmodule` keeps its imports apart from its definitions -- and
runs of them collapse to one. A blank line right after a form's header is
dropped.

### Comments

- `;;` and `;;;` comments at the top level are emitted on their own line.
- Inline `;` comments after an expression are preserved on the same line.

### Type annotations

`:keyword` type annotations stay on the same line as the expression they
annotate and are never line-wrapped independently.

### Quote / quasiquote sugar

Sugar forms are preserved: `'x`, `` `x ``, `,x`, `,@x` stay as-is rather
than being expanded to their `(quote ...)` equivalents.

### Inline C blocks

`` ```c ... ``` `` blocks are emitted verbatim; the formatter does not
reformat embedded C.

### Dialects whose layout is their syntax

A sweet-exp buffer (`turmeric/sweet`, `saffron/sweet`, `r7rs/sweet`) is
**checked and kept as written**. Its indentation is part of its meaning, so
the formatter parses it -- a syntax error still fails the run -- and returns
the text with only the ends normalized: no leading blank lines and exactly one
trailing newline. A Scheme (`r7rs`) buffer is re-indented and never reprinted.
Every other reader goes through the pretty-printer described above.

## Example

Before formatting:

```turmeric
(defn add [x : int y : int] : int (+ x y))
(defn main [] : int (println (add 1 2)) 0)
(defn describe [n : int] : cstr (if (< n 0) "negative" (if (= n 0) "zero" (str-concat "positive: " (int->str n)))))
```

```sweet-exp
defn add [x : int y : int] : int
  {x + y}
defn main [] : int
  println(add(1 2))
  0
defn describe [n : int] : cstr
  if {n < 0}
    "negative"
    if {n = 0} "zero" str-concat("positive: " int->str(n))
```

After `tur format` (a sweet-exp file is kept as written -- see
[Dialects whose layout is their syntax](#dialects-whose-layout-is-their-syntax)).
`add` fits and stays on one line; `main` has a body of two forms, so it breaks
however short it is; `describe` breaks at the `if` until what is left fits:

```turmeric
(defn add [x : int y : int] : int (+ x y))

(defn main [] : int
  (println (add 1 2))
  0)

(defn describe [n : int] : cstr
  (if (< n 0)
    "negative"
    (if (= n 0) "zero" (str-concat "positive: " (int->str n)))))
```

```sweet-exp
defn add [x : int y : int] : int
  {x + y}
defn main [] : int
  println(add(1 2))
  0
defn describe [n : int] : cstr
  if {n < 0}
    "negative"
    if {n = 0} "zero" str-concat("positive: " int->str(n))
```

## See also

- `src/compiler/fmt.h` -- Public C API (`fmt_print`, `FmtOptions`)
- `src/compiler/fmt.c` -- Formatter implementation
- [lsp-guide.md](lsp-guide.md) -- `textDocument/formatting` runs the same
  document formatter as `tur fmt`
