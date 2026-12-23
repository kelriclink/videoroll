#ifndef VIDEOROLL_PUBLISH_REVIEW_H
#define VIDEOROLL_PUBLISH_REVIEW_H

#include "videoroll/db.h"

#include <stddef.h>
#include <stdatomic.h>

int vr_publish_review_read(vr_db_pool *database, const char *storage_root,
                           const char *task_id, char **response,
                           size_t *response_length, vr_error *error);

int vr_publish_review_run(vr_db_pool *database,const char *storage_root,const char *task_id,
    const char *body,size_t length,const atomic_bool *cancel,char **response,bool *plain_error,vr_error *error);
#endif
