# owned-let-read-lent-to-a-taking-call

Severity: high (use after free under `--enable=owned-containers`). Found
and resolved 2026-12-06.

A read of an element, bound by a `let` and then handed to a call that takes
an element out of the same container, compiled. The take freed the element
while the callee still had it:

```turmeric
(defstruct NV [q : int tags : (Vec int)])
(defn mk [q : int] : NV (NV q (vec-of q)))
(def ^mut gv : (Vec NV) (vec-new))

(defn popper [^borrow x : NV] : int
  (do (vec-pop! gv) (vec-len (.tags x))))   ; x was gv's last element

(defn main [] : int
  (vec-push! gv (mk 1))
  (vec-push! gv (mk 2))
  (let [x (vec-get gv 1)]
    (println (popper x)))                   ; heap-use-after-free
  0)
```

The same read written in place, `(popper (vec-get gv 1))`, was refused
(TUR-E0720). So were the `let` forms where the take came before a later
use of `x`. The gap was the use that is the call's own argument. Every
container shape had it: a global place, as above, `(Vec (Vec int))`, a
function parameter's container lent to a function value
(`(let [x (vec-get v 1)] (f x))`), and a field of the borrow passed on,
`(f (.tags x))`.

## Cause

The order walk over a `let`-bound read's scope (`ov_order`,
`src/compiler/elab_owned.c`) flags a use of the borrow that comes after a
call that may drop or take. It walks a call's operands first and then the
call's own effect. So the borrow as an argument was seen before the drop,
and nothing used it after. The read was also never committed to the
function's held-read facts (`ov_held_commit`), so a caller handing in the
dropping function value was not checked either.

## Resolution

`ov_order`: a call one of whose arguments is the borrow, or a field path of
it, lends the borrow for as long as it runs (`ov_order_lends_g`).

- If the call may drop, replace or take an element of the borrow's
  container, the read is refused: "lent to a call that may take an element
  out of the global it was read from while the call runs", or "... drop or
  replace an element of its container ...".
- The held-read facts are committed at that call, so a caller is checked
  against a callback that drops through the container.

Fixtures: `errors/owned-let-read-lent-to-a-taking-call` (a global place's
element lent to a function that pops the global) and
`errors/owned-let-read-lent-to-a-dropping-callback` (a parameter's element
lent to a callback; the caller hands a callback that pops the container it
also passed).

A global declared without `^mut` was not covered until the same day:
[owned-non-mut-global-container-elements-untracked](owned-non-mut-global-container-elements-untracked.md).
