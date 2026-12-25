#ifndef VR_RAG_SETTINGS_V2_DRAFT_H
#define VR_RAG_SETTINGS_V2_DRAFT_H
#include "videoroll/config.h"
#include "videoroll/db.h"
/* Unminted private exact protected request; no constructor or active route. */
typedef struct vr_rag_settings_v2_request vr_rag_settings_v2_request;
typedef struct {
    unsigned status;char *response;size_t length;
    bool mutation_attempted,commit_confirmed,ownership_uncertain;
} vr_rag_settings_v2_result;
void vr_rag_settings_v2_dispatch(vr_db_pool *,const vr_config *,
    vr_rag_settings_v2_request *,vr_rag_settings_v2_result *,vr_error *);
#endif
