#ifndef VIDEOROLL_SECRET_COMPAT_H
#define VIDEOROLL_SECRET_COMPAT_H

#include "videoroll/error.h"

#include <stdbool.h>
#include <stddef.h>

/* Reads original dbplain:v1 values and authenticated Python Fernet values. */
bool vr_secret_compat_decode(const char *encoded, size_t encoded_length,
                             char **plain, size_t *plain_length,
                             vr_error *error);
bool vr_secret_compat_encode(const char *plain, size_t plain_length,
                             char **encoded, size_t *encoded_length,
                             vr_error *error);
void vr_secret_compat_free(char *secret, size_t secret_length);

#endif
