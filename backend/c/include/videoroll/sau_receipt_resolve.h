#ifndef VIDEOROLL_SAU_RECEIPT_RESOLVE_H
#define VIDEOROLL_SAU_RECEIPT_RESOLVE_H

#include "videoroll/db.h"
#include <stdatomic.h>

/* Authenticated operator endpoint. Records evidence for a settled browser
 * execution without calling the platform or acquiring worker authority. */
int vr_sau_receipt_resolve(vr_db_pool *db, const char *task, const char *job,
                           const char *body, size_t length,
                           const atomic_bool *cancel, char **response,
                           bool *plain_error, vr_error *error);

#endif
