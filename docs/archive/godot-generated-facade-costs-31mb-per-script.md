# turmeric-godot: every script pays ~31 MB for the generated facade, and every reload pays it again

> **Status:** Resolved 2026-11-29 in `turmeric-godot` (branch
> `claude/gifted-clarke-2c66lh`, "Evaluate only the slice of the generated
> facade a script names").

## What was done

Fix direction 2, in a simpler form than "bind on first use". No generated
wrapper calls another -- each is one call onto a `godot-call*` native, typed
with the handle types -- so the part of the facade a script can reach is
exact and can be read off its text: the 52 `defopaque` handle types, plus
every wrapper whose name appears in the source as a symbol. `_reload`
evaluates that slice instead of the whole string
(`src/bridge/facade_slice.{h,cpp}`).

A script with an `import` or a `load` reaches files the slice does not read,
so it gets the whole facade, as before.

The generator (`tools/gen_godot_facade.py`) now fails rather than emit a
facade that would slice wrongly: a top-level form that is neither `defn` nor
`defopaque`, or a wrapper that names another.

Same probe as below, Godot 4.3 on Linux x86-64:

| | before | after |
| --- | --- | --- |
| per script | 32.7 MB | 1.6 MB |
| per reload | 28.5 MB | 1.2 MB |
| 20 scripts loaded | 741 MB | 120 MB |
| wall, 20 loads + 10 reloads | 1.7 s | 0.38 s |

`examples/spike/scripts/facade_slice.gd` is the regression driver. It asserts
that a named wrapper works, that a reload takes the new source's slice, that
the fallback still runs, and -- on Linux -- that a script and a reload each
stay under 8 MB.

## What is left

The prelude's own cost: 1.6 MB per script and 1.2 MB per reload. Direction 3
(pin the prelude and rewind to it on reload, `turi_env_rewind_to_prelude`)
was tried and changed nothing measurable, so it is not the prelude's closures
that a reload leaves behind. It is the interpreter's per-eval arenas, which
it holds until the env is freed. That is libturi's policy, stated in
`turi_env_reset`'s contract, and a hundred saves is about 120 MB.

---

# The report as filed

**Summary:** Each `TurmericScript` evaluates the 2234-wrapper generated facade
into its own interpreter env. That costs about 31 MB of resident memory per
script, and a reload of one script adds about 27 MB that is never returned. A
project of 20 scripts sits at 741 MB before a frame runs, and ten saves of one
file in the editor add another 285 MB.

**Severity:** Medium. Nothing breaks, and a small project never notices. It
is the default execution mode's cost, it scales with script count, and in an
editor session it grows on every save.

Found 2026-11-29 while measuring the JIT route
([jit-godot-embedding-spike](jit-godot-embedding-spike.md)). It is
not about the JIT: the numbers below are the interpreter alone.

## Repro

Linux x86-64, Godot 4.3-stable headless, turmeric-godot `main` at `9708d81`
against turmeric v0.73.0. A project holding 20 copies of
`examples/paddle-pong-tur/scripts/ball.tur` (34 lines) as `scripts/s00.tur` ..
`s19.tur`, the extension's `bin/` and `.gdextension` beside them, and this
driver:

```gdscript
extends SceneTree

func rss_kb() -> int:
	var out := []
	OS.execute("cat", ["/proc/%d/statm" % OS.get_process_id()], out)
	return int(String(out[0]).split(" ")[1]) * 4

func _init() -> void:
	print("start %d kB" % rss_kb())
	var scripts := []
	for i in 20:
		scripts.append(load("res://scripts/s%02d.tur" % i))
	print("20 loaded %d kB" % rss_kb())
	for r in 10:
		scripts[0].reload()
	print("10 reloads %d kB" % rss_kb())
	quit(0)
```

(`FileAccess` reads `/proc` files as empty, hence the `cat`.)

```
start        87,020 kB
20 loaded   740,508 kB      32.7 MB per script
10 reloads 1,025,696 kB     28.5 MB per reload
```

## Root cause

`TurmericScript::_reload` (`turmeric-godot/src/turmeric_script.cpp`) evaluates
two baked-in sources into the script's own `TuriEnv` before the user's code:
`TG_PRELUDE_SOURCE` (25 kB, the curated `node/...` wrappers) and
`TG_GENERATED_FACADE_SOURCE` (372 kB, one wrapper per method of the 53
allowlisted classes). Skipping each in turn, same probe:

| env holds | per script | per reload |
| --- | --- | --- |
| prelude + generated facade + script | 32.7 MB | 28.5 MB |
| prelude + script | 1.6 MB | 1.2 MB |
| a two-line script alone | 0.2 MB | 0.02 MB |

So the facade is about 31 MB of the 32.7, and the prelude most of the rest.

The reload half is `turi_env_reset` followed by evaluating both sources
again. The interpreter keeps its closures for the life of the process by
design, so the previous generation's 2234 wrappers stay allocated when the
next generation is built.

The AOT fast path avoids all of it: with a warm cache it skips the interpreter
pass, and the same 20 scripts load in 93 MB.

## Fix directions

1. **Evaluate the facade once and share it.** The wrappers are identical for
   every script. One base env that script envs look names up through would
   make the cost per process instead of per script.
   [libturi-per-embed-env-and-peripherals](history/libturi-per-embed-env-and-peripherals.md)
   item 8 left copy-on-write envs deferred; this is the case for them.
2. **Bind facade wrappers on first use.** A script calls a handful of the
   2234. Resolving `label/set-text` when it is first named, from a table,
   avoids evaluating the other 2233.
3. **Keep the facade across a reload.** The reload only needs to drop the
   user's definitions. Resetting to a snapshot taken after the prelude and
   facade, instead of to the bare natives, would remove the per-reload cost
   even without sharing.

Direction 3 is the smallest change and fixes the editor case; 1 or 2 fixes
the per-script cost.
