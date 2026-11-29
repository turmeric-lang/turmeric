/* jit_vfs.h -- the files c2mir reads, when they do not come from disk.
 *
 * c2mir is a C compiler: the emitted program says `#include <stdio.h>` and
 * c2mir opens /usr/include/stdio.h.  That file exists on a machine with a C
 * toolchain installed and on no other, which made "the JIT needs no compiler"
 * true and "the JIT needs no toolchain" false
 * (docs/archive/jit-embedding-is-not-toolchain-free.md).
 *
 * This is the layer under c2mir's fopen (jit_c2mir_io.h).  It holds named
 * in-memory files and answers an open from them:
 *
 *   - files the engine registers itself: the runtime headers an emitted
 *     program includes by name (hamt.h), compiled into libturi;
 *   - a SYSROOT PACK: the system headers one machine's c2mir read, captured
 *     to a single file (tur_jit_sysroot_capture) and loaded on another
 *     (tur_jit_sysroot_load, or TUR_JIT_SYSROOT=<file>).
 *
 * A loaded pack REPLACES the system include directories it was captured
 * from: a path under one of its roots is served from the pack or not at all,
 * never from the host.  Mixing a pack's headers with whatever the host has
 * under the same directory would compile against two libc versions at once.
 * Paths outside the roots (a spice's own headers, a project's) still come
 * from disk.
 *
 * Compiled into tur_mir beside c2mir, so every consumer of that library
 * resolves the hook. */
#ifndef TUR_JIT_VFS_H
#define TUR_JIT_VFS_H

#include <stdbool.h>
#include <stddef.h>

/* Register `path` as an in-memory file.  `data` is borrowed when copy is
 * false and must outlive the process's last compile.  A later registration
 * of the same path replaces the earlier one.  Returns 0, or -1 when out of
 * memory. */
int tur_jit_vfs_add (const char *path, const char *data, size_t len, bool copy);

/* True when `path` is registered. */
bool tur_jit_vfs_has (const char *path);

/* Mark `dir` as a root the registered files replace: an open of a path under
 * it that is not registered fails instead of reaching the disk. */
int tur_jit_vfs_add_root (const char *dir);

/* Recording, for capturing a pack: while on, every file c2mir opens from
 * DISK is remembered by path.  tur_jit_vfs_recorded hands back the list
 * (borrowed; valid until recording is turned on again). */
void tur_jit_vfs_record (bool on);
size_t tur_jit_vfs_recorded (const char *const **paths);

/* Counters since the process started: opens answered from memory, opens
 * that reached the disk, and opens refused because the path was under a
 * replaced root.  For tests and TUR_JIT_TIMING. */
void tur_jit_vfs_stats (size_t *from_memory, size_t *from_disk, size_t *refused);

/* A sysroot pack on disk.
 *
 *   TURMERIC-JIT-SYSROOT 1
 *   target <os>-<arch>-<libc>
 *   root <dir>                 one per replaced include directory
 *   file <byte length> <path>
 *   <that many bytes>
 *   ...
 *   end
 *
 * Text headers, binary-safe bodies.  tur_jit_vfs_pack_write stores each of
 * `paths` as it is on disk now; tur_jit_vfs_pack_load registers every file
 * and root of a pack whose target line is `target`, and keeps the file's
 * bytes for the life of the process.  Both return 0, or -1 with one line in
 * err. */
int tur_jit_vfs_pack_write (const char *out_path, const char *target,
                            const char *const *roots, size_t n_roots,
                            const char *const *paths, size_t n_paths,
                            char *err, size_t err_cap);
int tur_jit_vfs_pack_load (const char *pack_path, const char *target,
                           size_t *n_files, char *err, size_t err_cap);

/* False where the layer cannot serve from memory (no fmemopen: Windows).
 * Registration still succeeds there and opens fall through to the disk. */
bool tur_jit_vfs_serves (void);

#endif
