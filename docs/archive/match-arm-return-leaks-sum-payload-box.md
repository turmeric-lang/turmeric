# match-arm-return-leaks-sum-payload-box

Severity: medium (a leak on every call, with or without
`--enable=owned-containers`; plus a C compile error in one tail shape). Found
probing a realistic validate-and-total program and resolved 2026-12-06.

A `let`-bound `(Result Item cstr)` or `(Option P)` -- a by-value sum whose
payload struct is a box of its own -- was never freed when anything in the
`let`'s body `return`ed, on any path:

```turmeric
(defstruct Item [id : int kind : int qty : int])

(defn validate [it : Item] : (Result Item cstr)
  (if (< (.qty it) 0) (Err "negative qty") (Ok it)))

(defn qty-or-neg [it : Item] : int
  (let [r (validate it)]
    (match r
      (Ok x) (.qty x)
      (Err e) (return -1))))     ; the Ok box leaked, on the Ok path too
```

The same `match` without the `return`, or on `(validate it)` directly, was
clean. A loop that totals validated items leaked one box per item.

In tail position, the struct-returning form did not compile at all:

```turmeric
(defn take-p [n : int] : P
  (let [o (mkp n)]
    (match o
      (Some a) (return a)       ; C error: `return ((void)0);`
      (None) (P 0 0))))
```

## Cause

- **The box free was gated off by any `return`.** `emit_let_value`
  (`src/compiler/emit_expr.c`) collects the value-struct payload box free
  (`let_binding_vsp_box_freeable`) only under `!body_has_return_or_throw`,
  because a trailing free is jumped past by an early `return`. The spine drop
  next to it had already moved to the early-exit channel
  (byval-spine-drop-past-early-exit); the box free had not.
- **A tail `return` under open scope drops was emitted twice.**
  `emit_tail` (`src/compiler/emit_fns.c`) handles a `return` in tail position
  as its value. With the scope-drop channel open, it wraps that value in a
  `do` so the drops run after it, and emitting the `do`'s one item -- the
  `return` -- wrote the whole return statement and left `(void)0`, which the
  tail emitter then returned a second time.

## Resolution

- The box free is collected when the body returns too. The walk that admits it
  (`vsp_box_binding_escapes`) already counts `(return r)` as an escape, so
  only `r` points at the box: it is freed on the fall-through path and,
  through the early-exit channel, at each `return` once its value is in a
  temp. The payload's glue -- which drops what the payload owns, and which a
  copy handed out by the `return` would share -- runs on the channel only
  where the exits carry no pointer out (the spine drop's signature gate,
  `current_fn_spine_drop_safe`, and `emit_spine_exits_unaliased`); elsewhere a
  returning path frees the box alone.
- `emit_tail` sends a tail `return` through the statement emitter whenever a
  frame or the scope-drop list is open, as it already did for a `return` with
  owed drops. That emitter hoists the value, runs the exits and returns once.

Still leaking (separately): an `(Option Act)` whose `Act` holds a closure,
matched in a function the closure call routes through CPS, leaks the box and
the closure, as before.

Fixture: `match-arm-return-frees-sum-payload-box` (`requires.leak-check`).
