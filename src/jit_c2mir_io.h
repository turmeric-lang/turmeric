/* jit_c2mir_io.h -- force-included ahead of external/mir/c2mir/c2mir.c
 * (cmake/mir.cmake), and nowhere else.
 *
 * c2mir opens every header with fopen().  Routing that one call through
 * tur_c2mir_fopen lets the engine serve headers from memory -- the runtime's
 * own (hamt.h) and a captured set of system headers (a sysroot pack) -- so a
 * compile does not depend on what the machine has under /usr/include.  See
 * jit_vfs.h.
 *
 * It is a macro over the vendored source rather than an edit to it because
 * external/mir is a synced copy (external/mir/VENDORED.md).  The honest shape
 * is an open hook in struct c2mir_options; when the fork grows one, this
 * header goes away. */
#ifndef TUR_JIT_C2MIR_IO_H
#define TUR_JIT_C2MIR_IO_H

#include <stdio.h>

FILE *tur_c2mir_fopen (const char *name, const char *mode);

/* Function-like, and defined after <stdio.h> has declared the real one, so
 * the declaration is left alone and only c2mir's own calls are rerouted. */
#define fopen(name, mode) tur_c2mir_fopen ((name), (mode))

#endif
