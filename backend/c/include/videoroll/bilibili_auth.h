#ifndef VIDEOROLL_BILIBILI_AUTH_H
#define VIDEOROLL_BILIBILI_AUTH_H
#include "videoroll/db.h"
#include <stddef.h>
/* GET/PUT flags only. Never returns stored credentials. */
/* Resolves legacy or dbplain/Fernet default credential; caller cleanses it. */
bool vr_bilibili_cookie_header(vr_db_pool *db,char **header,size_t *length,vr_error *error);
/* Fixed DB-owned three-field projection, dbplain/empty only; no key files. */
bool vr_bilibili_cookie_decode_owned_projection(const char *,size_t,char **,size_t *,vr_error *);
/* Dormant named-account rotation core: no route registration or external call.
 * Normal library returns 501 before parsing or accessing the DB. Only a
 * separately qualified explicit build may opt in to the source core. */
int vr_bilibili_named_account_save(vr_db_pool *db,const char *body,size_t length,
                                  char **response,vr_error *error);
int vr_bilibili_auth_settings(vr_db_pool *db,const char *body,size_t length,
                              char **response,vr_error *error);
#endif
