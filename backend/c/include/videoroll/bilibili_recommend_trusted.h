#ifndef VIDEOROLL_BILIBILI_RECOMMEND_TRUSTED_H
#define VIDEOROLL_BILIBILI_RECOMMEND_TRUSTED_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Dormant production source; no HTTP caller. Exact fixed trusted endpoint
 * and public IPv4 pins are separately supplied/qualified in a future build.
 * Normal target returns 501 before input, DB, credential or socket access. */
int vr_bili_recommend_trusted(vr_db_pool *db,const char *body,size_t length,
    const atomic_bool *cancel,const atomic_bool *stopping,
    char **response,bool *plain_error,vr_error *error);
#endif
