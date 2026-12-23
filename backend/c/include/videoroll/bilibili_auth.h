#ifndef VIDEOROLL_BILIBILI_AUTH_H
#define VIDEOROLL_BILIBILI_AUTH_H
#include "videoroll/db.h"
#include <stddef.h>
/* GET/PUT flags only. Never returns stored credentials. */
/* Resolves legacy or dbplain/Fernet default credential; caller cleanses it. */
bool vr_bilibili_cookie_header(vr_db_pool *db,char **header,size_t *length,vr_error *error);
int vr_bilibili_auth_settings(vr_db_pool *db,const char *body,size_t length,
                              char **response,vr_error *error);
#endif
