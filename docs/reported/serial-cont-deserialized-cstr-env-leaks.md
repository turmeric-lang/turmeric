# A serial continuation's `cstr` frame env rebuilt from bytes is never freed

**Severity:** low (a leak of one string per `cstr`-env frame per rebuild).

`tur_serial_cont_deserialize` (`src/compiler/emit_dk_runtime.c`)
rematerializes a frame's `cstr` env as a fresh heap string (`malloc(sl + 1)`)
and hands it to `dk_frame` with no ownership flag, so `dk_free` -- through
`serial-cont-free`, `serial-resume-owned` or `resume-cont!` -- releases the
node and not the string.  Found 2026-11-29 under `run-leak-check`-style
builds while landing
[serial-receiver-effect-under-if-closure-or-leaf](../archive/serial-receiver-effect-under-if-closure-or-leaf.md);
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
