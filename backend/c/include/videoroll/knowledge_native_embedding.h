#ifndef VR_KNOWLEDGE_NATIVE_EMBEDDING_H
#define VR_KNOWLEDGE_NATIVE_EMBEDDING_H
#include "videoroll/rag_synthetic_rank.h"
#include "videoroll/error.h"

/* Uses only the operator's native endpoint, never V1 credentials. */
bool vr_knowledge_native_embedding(const char *sample, float *values, vr_rag_rank_query *request,
    bool (*guard)(void *,vr_error *),void *context,vr_error *error);
#endif
