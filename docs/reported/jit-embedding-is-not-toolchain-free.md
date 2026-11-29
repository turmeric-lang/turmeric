# The JIT still reads a C toolchain's files, and `libturi` cannot compile Turmeric without the driver's objects

**Summary:** Two gaps between "the JIT is vendored into `libturi`" and "a host
can compile Turmeric with nothing else installed". The engine reads the host's
libc headers, the stdlib sources and a runtime header from disk at every
compile, so it fails on a machine without a development toolchain. And
`libturi`'s embedding API takes C, while the code that turns Turmeric into C
is not in the library.

**Severity:** Low, enhancement. `tur jit` on a developer machine is
unaffected. It matters to any plan that counts on the JIT to run where no
toolchain is installed.

Found 2026-11-29 by the Godot embedding spike
([jit-godot-embedding-spike](../archive/jit-godot-embedding-spike.md),
question 5), which is the worked example of both gaps.

## 1. The engine reads system headers from the host

The emitted C includes `<stdio.h>`, `<pthread.h>`, `<sys/select.h>` and more,
and c2mir opens them from the host's include path.

```sh
printf '(defn main [] : int\n  (println "hi")\n  0)\n' > hello.tur
strace -f -e trace=openat -o trace.txt ./build-rel/tur jit hello.tur
grep -v ENOENT trace.txt | grep -o '"/usr/include[^"]*"' | sort -u | wc -l   # 92
```

92 distinct files for a hello program, 114 for a Godot script. On Debian and
Ubuntu they belong to `libc6-dev`, which a machine that only runs software
does not have. Hiding them:

```sh
unshare -m sh -c 'mount -t tmpfs none /usr/include && ./build-rel/tur jit hello.tur'
# <tur-jit>:89:10: error in opening file sys/select.h
# tur: warning: TUR-W0070: jit engine could not compile this program ...;
#      falling back to the cc path
# ...fatal error: sys/select.h: No such file or directory
```

The `cc` fallback needs the same headers, so it fails too.

Windows is the same by construction, though it was not re-measured here.
`JIT_PRELUDE_WIN` ([src/jit_win_prelude.h](../../src/jit_win_prelude.h))
declares the libc surface itself and stuffs the include guards, but the
`#include` lines still have to open a file, and
`jit_win_sys_include_dir` ([src/driver/jit.c](../../src/driver/jit.c)) finds
the directory by walking `PATH` for `cc.exe`.

Per compile the engine also reads the stdlib `.tur` files that compiled-mode
elaboration preloads (35 of them for a Godot script) and
`src/runtime/hamt.h`.

**Fix directions.** The browser module already solves this for its own
target: it embeds a musl header subset at `/sysinclude`
([tools/wasm-jit/headers.txt](../../tools/wasm-jit/headers.txt)). Natively
that does not transfer as is, because the declarations have to match the libc
the process is linked against (`jmp_buf`, `pthread_mutex_t` and `fd_set` are
embedded by value). Two shapes that would:

1. A per-platform prelude that declares the surface the emitted C uses and
   predefines the include guards, as `JIT_PRELUDE_WIN` does, plus empty stub
   headers for the `#include` lines to open. About 106 declarations on
   Windows today.
2. Have the emitter stop including system headers under the JIT and emit the
   declarations it needs.

Either one also wants the stdlib and `hamt.h` embedded in `libturi`, the way
`rt_split_embed.h` embeds the runtime declarations.

## 2. `libturi` has no Turmeric-to-C entry point

`tur_jit_compile_image` takes C source. `compile_to_c` lives in the
`tur_front` OBJECT library ([src/CMakeLists.txt:563](../../src/CMakeLists.txt)),
which `tur` and the browser module link and `libturi.a` does not contain:

```sh
nm build-rel/src/libturi.a | grep -c ' T compile_to_c$'          # 0
nm build-rel/src/libturi.a | grep -c ' T tur_jit_compile_image$' # 1
```

`tur_front` has no archive and is not installed, so an embedder outside this
build tree has nothing to link. The steps around `compile_to_c` that produce a
loadable image -- `g_emit_for_link`, `g_emit_ffi_export_shims`, the manifest
sink, the include hoist, the autolink scan, `jit_try_split_preamble` -- are
`repl_jit_build`, which is `static` in `driver/jit.c`. The Godot spike copied
that function.

Two more things an embedder has to know, neither written down:

- It must link `libturi.a` whole. JIT'd code resolves the runtime by name, and
  a normal archive link leaves out members the host never calls:
  `tur: jit: import of undefined item tur_set_contract_handler`.
- An image build needs the split preamble to engage. Without it the full
  translation unit includes `<stdatomic.h>`, which c2mir has no copy of.
  `tur jit` gets past that by pruning, which a module set with `static`
  exports cannot use.

**Fix direction.** A second embedding entry point in `jit_engine.h` that
takes a root file and include dirs and returns an image plus its manifest --
`repl_jit_build` made public -- with `tur_front` folded into `libturi` under
`TUR_JIT`. `tests/turi/jit-embed.c` would then cross-check the interpreter
against a JIT'd *Turmeric* function instead of a hand-written C one, which is
the case an embedder has.
