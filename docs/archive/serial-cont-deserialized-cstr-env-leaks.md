# A serial continuation's `cstr` frame env rebuilt from bytes is never freed

**RESOLVED 2026-12-13.** A rebuilt frame owns its string when the frame's
callee only reads it. See "Resolution" at the end.

**Severity:** low (a leak of one string per `cstr`-env frame per rebuild).

`tur_serial_cont_deserialize` (`src/compiler/emit_dk_runtime.c`)
rematerializes a frame's `cstr` env as a fresh heap string (`malloc(sl + 1)`)
and hands it to `dk_frame` with no ownership flag, so `dk_free` -- through
`serial-cont-free`, `serial-resume-owned` or `resume-cont!` -- releases the
node and not the string.  Found 2026-11-29 under `run-leak-check`-style
builds while landing
[serial-receiver-effect-under-if-closure-or-leaf](serial-receiver-effect-under-if-closure-or-leaf.md);
the same program with a pure callee leaks the same bytes on the commit before
it.

## Repro

```turmeric
(load "stdlib/serial.tur")
(defn page2 [env : cstr hole : int] : int (+ hole 40))
(def ^mut saved (:: 0 ptr<void>))
(defn keep [k : serial-cont] : int (let [b (serial-cont->bytes k)] (set! saved b) 0))
(defn run [] : int (serial-reset (page2 "x" (serial-shift keep 0))))
(defn main [] : int
  (println (run))
  (println (match (bytes->serial-cont saved)
             (Ok k)  (let [r (k 2)] (serial-cont-free k) r)
             (Err m) 0))
  (serial-bytes-free saved)
  0)
```

Built with `-fsanitize=address` and run with `detect_leaks=1`: `Direct leak
of 2 byte(s) ... tur_serial_cont_deserialize`.  An `int` env does not leak.

## Fix directions

- Mark the rebuilt node `env_owned` with `env_size = sl + 1`: `dk_free` then
  frees the string, and `dk_copy_node` already duplicates an owned env for a
  copy.  Two things to settle first: `env_size` is a `uint16_t`, so a longer
  string needs another route; and a frame callee that hands its `cstr` env
  back as its value (a `cont<cstr>` reset) would then return a string the
  chain frees -- copy it out, or keep such frames unowned.

## Resolution (2026-12-13)

The second fix direction's concern decides who may own the string: a frame
callee that keeps its `cstr` parameter, or hands it back as its value, must
not have it freed under it. That is exactly the question the callee's
pointer-scalar non-retaining bit answers (`nonretain_ptr_param_mask`,
`elab_fns.c`): set only when every use of the parameter is discarded or
flows into another non-retaining sink, and when the function's result is a
kind that cannot carry a pointer. An inline-C body never gets it.

- `SkReg` carries `env_free`. The serial frame registration
  (`emit_cps_ir.c`) sets it for a `cstr` env whose callee has that bit for
  the env's parameter -- the second one for a `$2L` frame, the first for
  `$2R` and a `$E` do-tail frame.
- `tur_serial_cont_deserialize` (`emit_dk_runtime.c`) rebuilds such a frame
  with `dk_frame_owning` and a strdup / free pair (`__sk_env_strdup`,
  `__sk_env_strfree`), not `env_owned`, so the `uint16_t env_size` puts no
  limit on the string's length. A resume runs a copy, which gets a string
  of its own; `dk_free` releases each, through `serial-cont-free`,
  `serial-resume-owned` and `resume-cont!` alike.
- A colored frame (a callee an effect escapes, rebuilt as a resume frame)
  keeps the old behaviour: its `__cps` twin may leave the argument in a
  continuation a handler holds past the chain.

A frame whose callee keeps or returns its string still leaves it
allocated, which is now the only case, and stays correct: the string is
never freed under it. Fixture `serial-cont-cstr-env-freed` (leak-checked)
covers both hole sides, the do-tail config frame rebuilt by `resume-cont!`,
repeated resumes of one rebuilt chain, and a callee that stores its string in
a global and reads it afterwards. The JIT split runtime is regenerated.
