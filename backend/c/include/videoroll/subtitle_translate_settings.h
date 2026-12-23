#ifndef VIDEOROLL_SUBTITLE_TRANSLATE_SETTINGS_H
#define VIDEOROLL_SUBTITLE_TRANSLATE_SETTINGS_H
#include "videoroll/db.h"
bool vr_subtitle_translate_base_view_json(const char *raw,size_t length,char **response,vr_error *error);
int vr_subtitle_translate_settings_read(vr_db_pool *db,char **response,
                                       const char **detail,vr_error *error);
int vr_subtitle_translate_settings_write(vr_db_pool *db,const char *body,size_t length,char **response,const char **detail,vr_error *error);
#endif
