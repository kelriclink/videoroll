#ifndef VIDEOROLL_V2_RAG_EMBEDDING_DRAFT_H
#define VIDEOROLL_V2_RAG_EMBEDDING_DRAFT_H
#include "videoroll/config.h"
#include <stdatomic.h>
typedef struct vr_v2_rag_embedding_owner vr_v2_rag_embedding_owner;
typedef enum {
    VR_RAG_EMBEDDING_HELD=0,VR_RAG_EMBEDDING_OK,VR_RAG_EMBEDDING_ERROR,
    VR_RAG_EMBEDDING_ATTEMPT_UNKNOWN,VR_RAG_EMBEDDING_RECEIPT_HELD
} vr_v2_rag_embedding_state;
typedef struct {
    vr_v2_rag_embedding_state state;
    unsigned status;
    char *body;
    size_t length;
} vr_v2_rag_embedding_result;
/* Protected native POST /rag/embedding draft. No route, constructor or
 * operator authority. Result must be empty; caller owns success body.
 * Attempt unknown and receipt held are distinct non-retry states. */
bool vr_v2_rag_embedding_run(vr_v2_rag_embedding_owner *,const vr_config *,
    const atomic_bool *,vr_v2_rag_embedding_result *,vr_error *);
#endif
