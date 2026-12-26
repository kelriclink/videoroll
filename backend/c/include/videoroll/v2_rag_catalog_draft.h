#ifndef VIDEOROLL_V2_RAG_CATALOG_DRAFT_H
#define VIDEOROLL_V2_RAG_CATALOG_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_rag_catalog_owner vr_v2_rag_catalog_owner;
typedef enum {VR_V2_RAG_HELD=0,VR_V2_RAG_READ,VR_V2_RAG_NOT_FOUND,
    VR_V2_RAG_DELETED,VR_V2_RAG_DELETE_UNKNOWN,VR_V2_RAG_DELETE_ACK_HELD,
    VR_V2_RAG_INVALID,VR_V2_RAG_CREATED,VR_V2_RAG_CREATE_UNKNOWN,VR_V2_RAG_CREATE_ACK_HELD} vr_v2_rag_state;
typedef struct {
    vr_v2_rag_state state;
    unsigned status;
    char *body;
    size_t length;
} vr_v2_rag_result;
/* Protected native RAG request owner, no route or constructor. Empty result
 * required. True means exact read/404/204 result; unknown delete cannot retry.
 * DELETE_ACK_HELD means COMMIT positively acknowledged, but owner/cancel
 * changed before handoff; retained evidence, not unknown or retry. CREATE follows the same one-shot/evidence rule. Body
 * belongs to caller, not an owner cache. */
bool vr_v2_rag_catalog_run(vr_v2_rag_catalog_owner *owner,vr_db_pool *db,
    const atomic_bool *cancelled,vr_v2_rag_result *result,vr_error *error);
#endif
