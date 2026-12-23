#ifndef VIDEOROLL_SOCIAL_PUBLISH_READ_H
#define VIDEOROLL_SOCIAL_PUBLISH_READ_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Original protected legacy + native mixed SAU state projection only. */
int vr_social_publish_read(vr_db_pool *db,const char *task_id,const char *job_id,
    const atomic_bool *cancel,char **response,vr_error *error);
#endif
