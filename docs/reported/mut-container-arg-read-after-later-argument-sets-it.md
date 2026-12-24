# mut-container-arg-read-after-later-argument-sets-it

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/mut-container-arg-read-after-later-argument-sets-it.0.tur` leaks 112 B with no flag, leaks 56 B with `owned-containers` and is refused (TUR-E0724) with `owned-sig`. Of the 1 fixture this report names, built with `owned-sig` and none of their own flags: 1 are refused. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh mut-container-arg-read-after-later-argument-sets-it`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

Severity: low (the compiled engines disagree with the interpreter; flag off,
no diagnostic). Some `^mut` locals passed as an earlier argument are read
after a later argument has run. A later argument that `set!`s the local then
changes the value the call receives on the compiled path and the JIT, while
`--interpret` reads it in place. Two cases are still open: a `^mut` rc, and
any such local in a function the CPS backend lowers.

## Fixed (2026-12-13): a container or heap record, outside the CPS backend

`emit_arg_spill_ctype` (`src/compiler/emit_core.c`) now spills a `^mut`
local held as one pointer word -- a container, or a heap record -- ahead of
a later argument that runs code, as it always spilled a scalar. Only a bare
local is spilled, typed by its recorded C type. So is a captured `^mut`'s
read out of its cell, `(.v cell)`, which `emit_arg_keep_order` types by the
read's resolved type. Under `--enable=owned-containers`, `ov_cell_own`
already refuses a cell whose read sits beside a write. Fixture:
`mut-container-arg-read-in-order`.

```turmeric
(defn pick [a : (Vec int) i : int] : int (vec-get a i))
(defn main [] : int
  (let [^mut v (vec-of 1 2)]
    (println (pick v (do (set! v (vec-of 7 8 9)) 0))))   ; 1 on every engine
  0)
```

Under `--enable=owned-containers` that `set!` freed the Vec it replaced,
which the spilled read now holds. The owned walk counts the handle passed as
an earlier argument as held while the later arguments run, just as it counts
an element borrow (`n_eborrow` in `ov_ok`). So that `set!` frees nothing: the
replaced Vec leaks, and is never read after a free.

## Still open

- **A `^mut` rc:** `(rc-n r (do (set! r (rc/of 2)) 3))` reads the new rc
  when compiled (`23`) and the old one under `--interpret` (`13`). The
  `set!` releases the old count, so a spilled copy of the word would read a
  freed block. The spill must take a count of its own (`rc_strong_increment`)
  and release it after the call.
- **A function the CPS backend lowers**, one that performs:
  `(pick v (do (set! v (vec-of 7 8 9)) (perform (Ask))))` reads `7` when
  compiled and `1` interpreted. `atom_must_bind_in_order`
  (`src/passes/cps_ir.c`) binds only a scalar. Binding a Vec there evicts
  the function (SIG-REJECT: a CVar live across the perform cannot hold a
  Vec), so the fix has to read the word through the `^mut`'s own cell
  instead.
- **The saffron operand hoist** (`src/compiler/elab_call.c` ~875) has the
  same scalar-only test. It binds a `let` temp, so the ownership of that
  binding needs settling first. Not probed.
