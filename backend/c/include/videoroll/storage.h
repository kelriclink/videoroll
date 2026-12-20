#ifndef VIDEOROLL_STORAGE_H
#define VIDEOROLL_STORAGE_H

#include "videoroll/error.h"

#include <stdbool.h>
#include <stddef.h>

/* Reads a regular file below the configured root without following symlinks. */
bool vr_storage_read_file(const char *storage_root, const char *storage_key,
                         size_t max_bytes, char **contents,
                         size_t *contents_length, vr_error *error);

#endif
