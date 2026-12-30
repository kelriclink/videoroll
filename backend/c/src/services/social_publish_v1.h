#ifndef VIDEOROLL_SOCIAL_PUBLISH_V1_H
#define VIDEOROLL_SOCIAL_PUBLISH_V1_H

#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>
#include <yyjson.h>

/* Called after the task action has validated the target and request shape. */
int vr_social_publish_v1(vr_db_pool *db, const vr_config *config, const char *task,
    const char *platform, const char *account, yyjson_val *video, yyjson_val *cover,
    yyjson_val *meta, yyjson_val *options, const atomic_bool *cancel,
    char **response, vr_error *error);
int vr_publish_review_ensure_social_v1(vr_db_pool *db, const char *root, const char *task,
    const char *meta, const atomic_bool *cancel, vr_error *error);
int vr_social_publish_check_root(const vr_config *, vr_error *);
int vr_social_publish_select_media(vr_db_pool *, const char *task, const char *kind,
    yyjson_val *selection, char **key, vr_error *);
int vr_social_publish_check_media(const vr_config *, const char *key, bool video,
    const atomic_bool *, vr_error *);
bool vr_publish_task_media_key(const char *task, const char *key);

#endif
