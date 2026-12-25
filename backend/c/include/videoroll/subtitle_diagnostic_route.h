#ifndef VIDEOROLL_SUBTITLE_DIAGNOSTIC_ROUTE_H
#define VIDEOROLL_SUBTITLE_DIAGNOSTIC_ROUTE_H
#include "videoroll/db.h"
#include <pthread.h>
#include <stdatomic.h>
typedef enum {VR_DIAG_ROUTE_TRANSLATE,VR_DIAG_ROUTE_EMBEDDING,VR_DIAG_ROUTE_ASR_EXTERNAL,
    VR_DIAG_ROUTE_ASR_GROQ,VR_DIAG_ROUTE_ASR_CLOUDFLARE,VR_DIAG_ROUTE_KNOWLEDGE} vr_diagnostic_route_kind;
/* Opaque private registered owner, no public constructor/producer. This
 * source draft has no private authority and all execution is held. */
typedef struct vr_diagnostic_route_owner vr_diagnostic_route_owner;
typedef struct {unsigned status;bool plain,ownership_uncertain;char *body;} vr_diagnostic_route_result;
/* Caller zero-initializes result; no overwrite of response or unknown
 * ownership. No credential or snapshot returned; only response DTO. */
void vr_subtitle_diagnostic_route_execute(vr_diagnostic_route_kind,vr_db_pool *,pthread_mutex_t *,
    const vr_diagnostic_route_owner *,const char *body,size_t length,int64_t deadline,
    const atomic_bool *,vr_diagnostic_route_result *);
#include "videoroll/embedding_snapshot_execution.h"
/* B183 separate owner kind; no caller key/config or arbitrary loader.
 * Opaque loaded configuration is consumed only by the B96 writer. */
bool vr_knowledge_snapshot_owner(const vr_diagnostic_route_owner *,vr_db_pool *,pthread_mutex_t *);
int vr_knowledge_snapshot_load(const vr_diagnostic_route_owner *,vr_db_pool *,pthread_mutex_t *,
    int64_t deadline,const atomic_bool *,vr_embedding_execution_snapshot **,bool *uncertain,vr_error *);
#endif
