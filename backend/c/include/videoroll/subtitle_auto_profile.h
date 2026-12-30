#ifndef VIDEOROLL_SUBTITLE_AUTO_PROFILE_H
#define VIDEOROLL_SUBTITLE_AUTO_PROFILE_H
#include "videoroll/db.h"
bool vr_subtitle_auto_profile_read(vr_db_pool *db,char **response,vr_error *error);
/* Normalize the persisted UI settings, without another database read. */
bool vr_subtitle_auto_profile_normalize(const char *raw,size_t length,char **response,vr_error *error);
int vr_subtitle_auto_profile_write(vr_db_pool *db,const char *body,size_t length,char **response,const char **detail,vr_error *error);
#endif
