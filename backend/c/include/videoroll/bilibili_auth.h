#ifndef VIDEOROLL_BILIBILI_AUTH_H
#define VIDEOROLL_BILIBILI_AUTH_H
#include "videoroll/db.h"
#include <stddef.h>
/* GET/PUT flags only. Never returns stored credentials. */
int vr_bilibili_auth_settings(vr_db_pool *db,const char *body,size_t length,
                              char **response,vr_error *error);
#endif
