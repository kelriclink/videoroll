#ifndef VR_V2_YOUTUBE_SOURCE_MUTATION_DRAFT_H
#define VR_V2_YOUTUBE_SOURCE_MUTATION_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_source_write_owner vr_v2_source_write_owner;
typedef enum {VR_V2_SOURCE_CREATE=1,VR_V2_SOURCE_PATCH,VR_V2_SOURCE_DELETE} vr_v2_source_operation;
typedef enum {VR_V2_SOURCE_NOT_ACKED=0,VR_V2_SOURCE_WRITE_UNKNOWN,VR_V2_SOURCE_COMMITTED_HELD,VR_V2_SOURCE_COMMITTED} vr_v2_source_outcome;
/* No minting/caller. Exact private typed V2 request after original ingress,
 * owned body snapshot. Create/patch return owned Source; DELETE204 no body. */
int vr_v2_youtube_source_mutation_draft(vr_db_pool *,const vr_v2_source_write_owner *,
    vr_v2_source_operation,const char *decoded_id,const char *body,size_t body_len,
    const atomic_bool *,vr_v2_source_outcome *,char **response,size_t *response_len,vr_error *);
#endif
