#ifndef VIDEOROLL_PUBLISH_REVIEW_H
#define VIDEOROLL_PUBLISH_REVIEW_H

#include "videoroll/db.h"

#include <stddef.h>

int vr_publish_review_read(vr_db_pool *database, const char *storage_root,
                           const char *task_id, char **response,
                           size_t *response_length, vr_error *error);

#endif
