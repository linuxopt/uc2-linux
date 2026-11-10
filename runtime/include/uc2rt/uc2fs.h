/* C ABI of the Rust disc/XBE reader (crates/uc2fs-ffi, a staticlib).
 * Every function checks its pointer arguments for NULL and never unwinds a
 * panic across the boundary (a panic becomes an error return).
 * Paths use '/' or '\', are relative to the disc root and case-insensitive.
 * `path` for uc2fs_open is a Redump/XISO image file or an extracted folder. */
#ifndef UC2RT_UC2FS_H
#define UC2RT_UC2FS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Uc2Disc Uc2Disc;
typedef struct Uc2Xbe Uc2Xbe;

typedef struct Uc2FsStat {
  uint64_t size;     /* 0 for directories */
  uint32_t attrs;    /* Win32 attributes: 0x10 directory, 0x80 normal file */
  uint8_t is_dir;
} Uc2FsStat;

/* Returns NULL on failure and, when err/errlen are given, a NUL-terminated
 * message in err. */
Uc2Disc *uc2fs_open(const char *path, char *err, size_t errlen);
void uc2fs_close(Uc2Disc *);

/* 0, or -ENOENT (missing) / -ENOTDIR (a non-final component is a file) /
 * -EINVAL (bad argument) / -EIO. */
int uc2fs_stat(Uc2Disc *, const char *path, Uc2FsStat *out);

/* Bytes read (0 at/after end of file), or a negative errno (-ENOENT,
 * -EISDIR, -EIO, -EINVAL). */
int64_t uc2fs_read(Uc2Disc *, const char *path, uint64_t off, void *buf, uint64_t len);

/* Calls cb for each entry of directory `dir` ("" or "/" = root). A non-zero
 * cb result stops the iteration and is returned; otherwise returns 0 or a
 * negative errno (-ENOENT, -ENOTDIR, -EIO, -EINVAL). `name` and the stat
 * are valid only during the callback. */
int uc2fs_list(Uc2Disc *, const char *dir,
               int (*cb)(void *user, const char *name, const Uc2FsStat *), void *user);

typedef struct Uc2XbeInfo {
  uint32_t base, entry, kernel_thunk, tls, stack_commit, image_size, title_id,
      n_sections, n_imports;
} Uc2XbeInfo;

typedef struct Uc2XbeSection {
  char name[16];       /* NUL-terminated, truncated to 15 bytes */
  uint32_t va, vsize;
  const uint8_t *raw;  /* raw_size bytes, valid while the Uc2Xbe lives */
  uint32_t raw_size;
} Uc2XbeSection;

typedef struct Uc2XbeTls {
  uint32_t raw_start, raw_end, index_addr, callbacks, zero_fill;
} Uc2XbeTls;

/* Loads and parses default.xbe from the disc. */
Uc2Xbe *uc2xbe_load(Uc2Disc *, char *err, size_t errlen);
void uc2xbe_free(Uc2Xbe *);
void uc2xbe_info(const Uc2Xbe *, Uc2XbeInfo *);
/* 0, or -EINVAL when i is out of range. */
int uc2xbe_section(const Uc2Xbe *, uint32_t i, Uc2XbeSection *);
/* Flat image starting at `base` (headers, sections, zero fill); *len is its
 * length. Valid while the Uc2Xbe lives. NULL if x is NULL. */
const uint8_t *uc2xbe_image(const Uc2Xbe *, uint32_t *len);
/* Kernel ordinal of thunk slot i (0 when out of range). */
uint32_t uc2xbe_import(const Uc2Xbe *, uint32_t i);
/* 0, or -ENOENT when the image has no (readable) TLS directory. */
int uc2xbe_tls(const Uc2Xbe *, Uc2XbeTls *);

#ifdef __cplusplus
}
#endif
#endif
