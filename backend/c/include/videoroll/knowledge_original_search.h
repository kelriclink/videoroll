#ifndef VR_KNOWLEDGE_ORIGINAL_SEARCH_H
#define VR_KNOWLEDGE_ORIGINAL_SEARCH_H
#include "videoroll/rag_context_fixture.h"
#include "videoroll/rag_original_hit_fixture.h"
#include "videoroll/subtitle_knowledge_execution.h"

typedef struct {
    vr_rag_original_hit owned[80];
    vr_rag_context_hit items[80];
    size_t exact,vectors;
} vr_original_search;
void vr_original_search_clear(vr_original_search *result);
bool vr_original_search_run(vr_db_pool *db,yyjson_val *settings,const char *target,const char *sample,
    size_t top,bool blocking,vr_original_search *result,bool *db_failed,vr_error *error);
#endif
