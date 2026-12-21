#ifndef VIDEOROLL_PUBLISH_DRAFT_H
#define VIDEOROLL_PUBLISH_DRAFT_H

#include "videoroll/db.h"

#include <stddef.h>

int vr_publish_meta_draft_read(vr_db_pool *database, const char *storage_root,
                               const char *task_id, char **response,
                               size_t *response_length, vr_error *error);
int vr_publish_meta_draft_generate(vr_db_pool *database, const char *storage_root,
                                   const char *task_id, const char *request_body,
                                   size_t request_body_length, char **response,
                                   size_t *response_length, vr_error *error);

#endif
