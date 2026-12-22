#ifndef VIDEOROLL_TASK_CREATE_H
#define VIDEOROLL_TASK_CREATE_H

#include "videoroll/task_read.h"

#include <stddef.h>

/* Create a V1-compatible local or YouTube task and return its TaskRead DTO. */
int vr_task_create_json(vr_db_pool *database, const char *storage_root,
                        const char *body, size_t body_length,
                        vr_json_payload *payload, vr_error *error);

#endif
