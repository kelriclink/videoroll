#ifndef VIDEOROLL_PUBLISH_ALL_V1_H
#define VIDEOROLL_PUBLISH_ALL_V1_H

#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>

/* The caller has validated the typed request and found no durable receipt.
 * The admission transaction checks for a receipt again before writing. */
int vr_publish_all_mixed_v1(vr_db_pool *, const vr_config *, const char *task,
    const char *request_json, const char *fingerprint, const atomic_bool *,
    char **response, vr_error *);

#endif
