#ifndef VIDEOROLL_BILIBILI_SETTINGS_H
#define VIDEOROLL_BILIBILI_SETTINGS_H
#include "videoroll/db.h"
#include <stddef.h>
/* Null body reads settings. Non-null body applies a patch. Returns HTTP status. */
int vr_bilibili_settings(vr_db_pool *db, const char *body, size_t length,
                         char **response, vr_error *error);
#endif
