/* jit_vfs.c -- see jit_vfs.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L   /* fmemopen */
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "jit_vfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <pthread.h>
#define TUR_JIT_VFS_SERVES 1
static pthread_mutex_t g_vfs_lock = PTHREAD_MUTEX_INITIALIZER;
#define VFS_LOCK() pthread_mutex_lock (&g_vfs_lock)
#define VFS_UNLOCK() pthread_mutex_unlock (&g_vfs_lock)
#else
/* MinGW has no fmemopen, and a compile there is single-threaded up to the
 * point c2mir returns.  The table is kept so callers need no #ifdef; every
 * open goes to the disk. */
#define TUR_JIT_VFS_SERVES 0
#define VFS_LOCK() ((void) 0)
#define VFS_UNLOCK() ((void) 0)
#endif

typedef struct {
  char *path;
  const char *data;
  char *owned;   /* data, when this layer copied it */
  size_t len;
} VfsFile;

static VfsFile *g_files;
static size_t g_n_files, g_cap_files;
static char **g_roots;
static size_t g_n_roots, g_cap_roots;
static char **g_rec;
static size_t g_n_rec, g_cap_rec;
static bool g_recording;
static size_t g_from_memory, g_from_disk, g_refused;

static char *vfs_strdup (const char *s) {
  size_t n = strlen (s) + 1;
  char *d = (char *) malloc (n);
  if (d != NULL) memcpy (d, s, n);
  return d;
}

/* The table is small (a pack is ~120 files) and a compile probes it a few
 * hundred times, so it is kept sorted and searched by bisection. */
static size_t vfs_lower_bound (const char *path) {
  size_t lo = 0, hi = g_n_files;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (strcmp (g_files[mid].path, path) < 0)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo;
}

static VfsFile *vfs_find (const char *path) {
  size_t i = vfs_lower_bound (path);
  return i < g_n_files && strcmp (g_files[i].path, path) == 0 ? &g_files[i] : NULL;
}

int tur_jit_vfs_add (const char *path, const char *data, size_t len, bool copy) {
  char *owned = NULL;
  if (copy) {
    owned = (char *) malloc (len + 1);
    if (owned == NULL) return -1;
    memcpy (owned, data, len);
    owned[len] = '\0';
    data = owned;
  }
  VFS_LOCK ();
  VfsFile *f = vfs_find (path);
  if (f != NULL) {
    free (f->owned);
    f->data = data;
    f->owned = owned;
    f->len = len;
    VFS_UNLOCK ();
    return 0;
  }
  if (g_n_files == g_cap_files) {
    size_t cap = g_cap_files ? g_cap_files * 2 : 64;
    VfsFile *nf = (VfsFile *) realloc (g_files, cap * sizeof *nf);
    if (nf == NULL) {
      VFS_UNLOCK ();
      free (owned);
      return -1;
    }
    g_files = nf;
    g_cap_files = cap;
  }
  char *p = vfs_strdup (path);
  if (p == NULL) {
    VFS_UNLOCK ();
    free (owned);
    return -1;
  }
  size_t at = vfs_lower_bound (path);
  memmove (&g_files[at + 1], &g_files[at], (g_n_files - at) * sizeof *g_files);
  g_files[at].path = p;
  g_files[at].data = data;
  g_files[at].owned = owned;
  g_files[at].len = len;
  g_n_files++;
  VFS_UNLOCK ();
  return 0;
}

bool tur_jit_vfs_has (const char *path) {
  VFS_LOCK ();
  bool has = vfs_find (path) != NULL;
  VFS_UNLOCK ();
  return has;
}

int tur_jit_vfs_add_root (const char *dir) {
  size_t n = strlen (dir);
  while (n > 1 && dir[n - 1] == '/') n--;
  VFS_LOCK ();
  for (size_t i = 0; i < g_n_roots; i++) {
    if (strlen (g_roots[i]) == n && memcmp (g_roots[i], dir, n) == 0) {
      VFS_UNLOCK ();
      return 0;
    }
  }
  if (g_n_roots == g_cap_roots) {
    size_t cap = g_cap_roots ? g_cap_roots * 2 : 8;
    char **nr = (char **) realloc (g_roots, cap * sizeof *nr);
    if (nr == NULL) {
      VFS_UNLOCK ();
      return -1;
    }
    g_roots = nr;
    g_cap_roots = cap;
  }
  char *r = (char *) malloc (n + 1);
  if (r == NULL) {
    VFS_UNLOCK ();
    return -1;
  }
  memcpy (r, dir, n);
  r[n] = '\0';
  g_roots[g_n_roots++] = r;
  VFS_UNLOCK ();
  return 0;
}

/* Caller holds the lock. */
static bool vfs_under_root (const char *path) {
  for (size_t i = 0; i < g_n_roots; i++) {
    size_t n = strlen (g_roots[i]);
    if (strncmp (path, g_roots[i], n) == 0 && (path[n] == '/' || path[n] == '\0')) return true;
  }
  return false;
}

void tur_jit_vfs_record (bool on) {
  VFS_LOCK ();
  if (on) {
    for (size_t i = 0; i < g_n_rec; i++) free (g_rec[i]);
    g_n_rec = 0;
  }
  g_recording = on;
  VFS_UNLOCK ();
}

size_t tur_jit_vfs_recorded (const char *const **paths) {
  VFS_LOCK ();
  if (paths != NULL) *paths = (const char *const *) g_rec;
  size_t n = g_n_rec;
  VFS_UNLOCK ();
  return n;
}

/* Caller holds the lock. */
static void vfs_note_recorded (const char *path) {
  for (size_t i = 0; i < g_n_rec; i++)
    if (strcmp (g_rec[i], path) == 0) return;
  if (g_n_rec == g_cap_rec) {
    size_t cap = g_cap_rec ? g_cap_rec * 2 : 128;
    char **nr = (char **) realloc (g_rec, cap * sizeof *nr);
    if (nr == NULL) return;
    g_rec = nr;
    g_cap_rec = cap;
  }
  char *p = vfs_strdup (path);
  if (p != NULL) g_rec[g_n_rec++] = p;
}

void tur_jit_vfs_stats (size_t *from_memory, size_t *from_disk, size_t *refused) {
  VFS_LOCK ();
  if (from_memory != NULL) *from_memory = g_from_memory;
  if (from_disk != NULL) *from_disk = g_from_disk;
  if (refused != NULL) *refused = g_refused;
  VFS_UNLOCK ();
}

bool tur_jit_vfs_serves (void) { return TUR_JIT_VFS_SERVES != 0; }

/* c2mir's fopen.  It only ever reads ("r" / "rb"); anything else is not a
 * header and goes straight through. */
FILE *tur_c2mir_fopen (const char *name, const char *mode) {
  if (name == NULL || mode == NULL || mode[0] != 'r') return fopen (name, mode);
#if TUR_JIT_VFS_SERVES
  VFS_LOCK ();
  VfsFile *f = vfs_find (name);
  if (f != NULL) {
    /* fmemopen refuses a zero-length buffer on older libcs; an empty header
     * and a header holding one newline preprocess the same. */
    static const char k_empty[] = "\n";
    const char *data = f->len > 0 ? f->data : k_empty;
    size_t len = f->len > 0 ? f->len : 1;
    g_from_memory++;
    VFS_UNLOCK ();
    /* The stream only reads, so the cast drops no promise that is kept. */
    return fmemopen ((void *) data, len, "r");
  }
  if (vfs_under_root (name)) {
    g_refused++;
    VFS_UNLOCK ();
    return NULL;
  }
  VFS_UNLOCK ();
#endif
  FILE *fp = fopen (name, mode);
  if (fp != NULL) {
    VFS_LOCK ();
    g_from_disk++;
    if (g_recording) vfs_note_recorded (name);
    VFS_UNLOCK ();
  }
  return fp;
}

/* ------------------------------------------------------------------ */
/* sysroot packs                                                        */
/* ------------------------------------------------------------------ */
#define PACK_MAGIC "TURMERIC-JIT-SYSROOT 1\n"

static int pack_fail (char *err, size_t cap, const char *what, const char *arg) {
  if (err != NULL && cap > 0) snprintf (err, cap, "%s%s%s", what, arg ? ": " : "", arg ? arg : "");
  return -1;
}

/* The whole of `path`, NUL-terminated, or NULL.  Plain fopen: this reads the
 * disk on purpose, whatever the table holds. */
static char *pack_slurp (const char *path, size_t *len) {
  FILE *f = fopen (path, "rb");
  if (f == NULL) return NULL;
  size_t cap = 1 << 16, n = 0;
  char *buf = (char *) malloc (cap + 1);
  while (buf != NULL) {
    size_t got = fread (buf + n, 1, cap - n, f);
    n += got;
    if (got == 0) break;
    if (n == cap) {
      char *nb = (char *) realloc (buf, cap * 2 + 1);
      if (nb == NULL) {
        free (buf);
        buf = NULL;
        break;
      }
      buf = nb;
      cap *= 2;
    }
  }
  int bad = ferror (f);
  fclose (f);
  if (buf == NULL || bad) {
    free (buf);
    return NULL;
  }
  buf[n] = '\0';
  *len = n;
  return buf;
}

static int pack_cmp_paths (const void *a, const void *b) {
  return strcmp (*(const char *const *) a, *(const char *const *) b);
}

int tur_jit_vfs_pack_write (const char *out_path, const char *target,
                            const char *const *roots, size_t n_roots,
                            const char *const *paths, size_t n_paths,
                            char *err, size_t err_cap) {
  /* Sorted, so the same headers give the same bytes whatever order c2mir
   * happened to open them in. */
  const char **sorted = (const char **) malloc ((n_paths ? n_paths : 1) * sizeof *sorted);
  if (sorted == NULL) return pack_fail (err, err_cap, "out of memory", NULL);
  memcpy (sorted, paths, n_paths * sizeof *sorted);
  qsort (sorted, n_paths, sizeof *sorted, pack_cmp_paths);

  FILE *out = fopen (out_path, "wb");
  if (out == NULL) {
    free (sorted);
    return pack_fail (err, err_cap, "cannot write", out_path);
  }
  fputs (PACK_MAGIC, out);
  fprintf (out, "target %s\n", target);
  for (size_t i = 0; i < n_roots; i++) fprintf (out, "root %s\n", roots[i]);
  int rc = 0;
  for (size_t i = 0; i < n_paths && rc == 0; i++) {
    if (strchr (sorted[i], '\n') != NULL) continue;   /* cannot be named on a line */
    size_t len = 0;
    char *data = pack_slurp (sorted[i], &len);
    if (data == NULL) {
      rc = pack_fail (err, err_cap, "cannot read", sorted[i]);
      break;
    }
    fprintf (out, "file %zu %s\n", len, sorted[i]);
    fwrite (data, 1, len, out);
    fputc ('\n', out);
    free (data);
  }
  if (rc == 0) fputs ("end\n", out);
  if (ferror (out) && rc == 0) rc = pack_fail (err, err_cap, "write failed", out_path);
  if (fclose (out) != 0 && rc == 0) rc = pack_fail (err, err_cap, "write failed", out_path);
  free (sorted);
  if (rc != 0) remove (out_path);
  return rc;
}

/* One header line of the pack at *at: [*at, eol).  Advances past the newline. */
static bool pack_line (const char *buf, size_t len, size_t *at, const char **line, size_t *n) {
  if (*at >= len) return false;
  const char *nl = (const char *) memchr (buf + *at, '\n', len - *at);
  if (nl == NULL) return false;
  *line = buf + *at;
  *n = (size_t) (nl - (buf + *at));
  *at = (size_t) (nl - buf) + 1;
  return true;
}

/* Walk a pack image.  With apply false nothing is registered and the buffer
 * is not written to: a pack is validated whole before any of it takes effect,
 * because a root registered from a pack whose files then fail to load would
 * hide the host's headers and offer nothing in their place. */
static int pack_walk (char *buf, size_t len, const char *pack_path, const char *target,
                      bool apply, size_t *n_files, char *err, size_t err_cap) {
  const size_t magic = sizeof PACK_MAGIC - 1;
  if (len < magic || memcmp (buf, PACK_MAGIC, magic) != 0)
    return pack_fail (err, err_cap, "not a sysroot pack", pack_path);
  size_t at = magic, n = 0, count = 0;
  const char *line;
  bool target_ok = false;
  while (pack_line (buf, len, &at, &line, &n)) {
    char *l = buf + (line - buf);
    if (n == 3 && memcmp (l, "end", 3) == 0) {
      if (!target_ok) return pack_fail (err, err_cap, "sysroot pack names no target", pack_path);
      if (n_files != NULL) *n_files = count;
      return 0;
    }
    if (n > 7 && memcmp (l, "target ", 7) == 0) {
      /* Headers describe one libc on one architecture.  A pack for another
       * would compile, against the wrong layouts. */
      if (strlen (target) != n - 7 || memcmp (l + 7, target, n - 7) != 0) {
        char got[96];
        snprintf (got, sizeof got, "%.*s (this engine is %s)",
                  (int) (n - 7 < 40 ? n - 7 : 40), l + 7, target);
        return pack_fail (err, err_cap, "sysroot pack is for another target", got);
      }
      target_ok = true;
    } else if (n > 5 && memcmp (l, "root ", 5) == 0) {
      if (apply) {
        l[n] = '\0';   /* the buffer is ours and stays */
        if (tur_jit_vfs_add_root (l + 5) != 0) return pack_fail (err, err_cap, "out of memory", NULL);
      }
    } else if (n > 5 && memcmp (l, "file ", 5) == 0) {
      char *end = NULL;
      unsigned long long flen = strtoull (l + 5, &end, 10);
      if (end == l + 5 || *end != ' ' || end + 1 >= l + n || flen >= len - at
          || buf[at + flen] != '\n')
        return pack_fail (err, err_cap, "sysroot pack is damaged", pack_path);
      if (apply) {
        l[n] = '\0';
        buf[at + flen] = '\0';   /* over the body's trailing newline */
        if (tur_jit_vfs_add (end + 1, buf + at, (size_t) flen, false) != 0)
          return pack_fail (err, err_cap, "out of memory", NULL);
      }
      at += (size_t) flen + 1;
      count++;
    } else {
      return pack_fail (err, err_cap, "sysroot pack is damaged", pack_path);
    }
  }
  return pack_fail (err, err_cap, "sysroot pack is truncated", pack_path);
}

int tur_jit_vfs_pack_load (const char *pack_path, const char *target,
                           size_t *n_files, char *err, size_t err_cap) {
  size_t len = 0;
  char *buf = pack_slurp (pack_path, &len);
  if (buf == NULL) return pack_fail (err, err_cap, "cannot read", pack_path);
  if (pack_walk (buf, len, pack_path, target, false, n_files, err, err_cap) != 0) {
    free (buf);
    return -1;
  }
  /* Registered files borrow from buf, which is kept for the process. */
  return pack_walk (buf, len, pack_path, target, true, n_files, err, err_cap);
}
