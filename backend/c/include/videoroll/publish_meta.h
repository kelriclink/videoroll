#ifndef VIDEOROLL_PUBLISH_META_H
#define VIDEOROLL_PUBLISH_META_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>

int vr_publish_meta_save(vr_db_pool *database, const char *storage_root,
                         const char *task_id, const char *body, size_t body_length,
                         char **response, vr_error *error);
bool vr_publish_meta_normalize_json(const char *body, size_t body_length,
                                    char **normalized, vr_error *error);

#endif
