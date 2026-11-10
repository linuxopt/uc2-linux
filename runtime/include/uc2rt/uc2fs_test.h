/* Test-only builders, exported by a uc2fs-ffi staticlib built with the cargo
 * feature `test-builders`. Only the runtime's tests link that build;
 * libuc2rt.so never does. */
#ifndef UC2RT_UC2FS_TEST_H
#define UC2RT_UC2FS_TEST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Uc2TestFile {
  const char *path;      /* '/'-separated, relative to the image root */
  const uint8_t *data;
  size_t len;
} Uc2TestFile;

/* Writes an XISO image containing `files` to `path`. 0 on success, a
 * negative errno on failure. */
int uc2fs_test_write_image(const char *path, const Uc2TestFile *files, size_t n);

#ifdef __cplusplus
}
#endif
#endif
