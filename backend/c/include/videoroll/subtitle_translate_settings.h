#ifndef VIDEOROLL_SUBTITLE_TRANSLATE_SETTINGS_H
#define VIDEOROLL_SUBTITLE_TRANSLATE_SETTINGS_H
#include "videoroll/db.h"
int vr_subtitle_translate_settings_read(vr_db_pool *db,char **response,
                                       const char **detail,vr_error *error);
#endif
