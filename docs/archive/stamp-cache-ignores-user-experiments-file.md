# The JIT and interpreter harnesses' result cache ignored the user experiments file

**Severity: low (wrong test results, harness only).** Found and fixed
2026-12-15, while running fixture slices with `--enable=owned-containers`
forced on through a user experiments file.

## Symptom

`tests/run-jit.sh` and `tests/run-turi.sh` skip a fixture whose stamp matches
the last passing run (`tests/.stamp-cache-jit`, `tests/.stamp-cache-turi`).
The stamp keyed on the input, the binary's mtime and the stdlib, but not on
the user-level experiments file (`$XDG_CONFIG_HOME/turmeric/experiments.tur`,
else `$HOME/.config/...`, `%APPDATA%` on Windows), which the compiler reads
and which turns a flag on for every fixture. That file is how the
owned-containers plan's "flag forced on" runs are made.

So a run with the file, made after a run without it and with no rebuild in
between, replayed the earlier results: every fixture that passed without the
flag "passed" with it, compiled or not. A run without the file after one with
it replayed the other way. The reverse order, or a rebuild in between, gave
real results, which made the replays hard to spot: the same command gave 0
failures on one run and 9 refusals on the next.

`tests/run.sh` is not affected. It points `XDG_CONFIG_HOME` at an empty
directory, so no user file reaches it (UC-3).

## Fix

Both harnesses hash every candidate path of the user file, with its
contents, into `TUR_USER_EXP_HASH`, and the stamp key carries it. A path the
compiler does not read on this host only costs a cache miss. The harnesses
still honour the file, as the flag runs need.

Checked: `generic-sum-from-performing-producer-freed` run through
`run-jit.sh` with the file, without it and with it again prints the TUR-W0060
lifecycle warning only in the runs with it, and `closure-in-escaping-struct-kept`
passes and then fails (its TUR-E0719 refusal) back to back under
`run-turi.sh`.
