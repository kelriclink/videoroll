#ifndef VIDEOROLL_KNOWLEDGE_HTTP_H
#define VIDEOROLL_KNOWLEDGE_HTTP_H
#include "videoroll/subtitle_diagnostic_route.h"
typedef enum {VR_KNOW_ITEM, VR_KNOW_IMPORT, VR_KNOW_REBUILD, VR_KNOW_PROMOTE} vr_knowledge_operation;
/* Called only from the authenticated subtitle HTTP worker. */
int vr_knowledge_http_run(vr_knowledge_operation,vr_db_pool *,pthread_mutex_t *,
    const char *body,size_t length,const char *boundary,const atomic_bool *,char **response,bool *plain);
#endif
