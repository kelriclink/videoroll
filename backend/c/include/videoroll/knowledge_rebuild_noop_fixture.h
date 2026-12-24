#ifndef VIDEOROLL_KNOWLEDGE_REBUILD_NOOP_FIXTURE_H
#define VIDEOROLL_KNOWLEDGE_REBUILD_NOOP_FIXTURE_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Dormant synthetic marker-gated no-inference subset, already-qualified
 * typed parameters and local provider only. Read-only SQL, no raw
 * settings/content transferred, no model callback or update capability.
 * Owned JSON only on success; 501 when any selected row needs embedding.
 */
int vr_knowledge_rebuild_noop_fixture(vr_db_pool *,const char *marker,const char *item_type,
    const char *status,int64_t limit,const atomic_bool *cancelled,char **response,vr_error *error);
#endif
