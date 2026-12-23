#ifndef VIDEOROLL_SUBTITLE_KNOWLEDGE_H
#define VIDEOROLL_SUBTITLE_KNOWLEDGE_H
#include "videoroll/db.h"

/* Original knowledge-management list and gated deletion. */
bool vr_knowledge_list(vr_db_pool *db,const char *const filters[6],
                       char **response,vr_error *error);
int vr_knowledge_delete(vr_db_pool *db,const char *id,const char **detail,
                         vr_error *error);
#endif
