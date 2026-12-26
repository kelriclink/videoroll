#ifndef VR_V2_YOUTUBE_SOURCES_DRAFT_H
#define VR_V2_YOUTUBE_SOURCES_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_youtube_read_owner vr_v2_youtube_read_owner;
/* Source-only decoded Path UUID and raw Query processing, no HTTP caller.
 * detail=false requires no ID; detail=true ignores query semantics but binds
 * its exact bytes to the private request. Successful response owns JSON. */
int vr_v2_youtube_sources_read_draft(vr_db_pool *,const vr_v2_youtube_read_owner *,
    bool detail,const char *decoded_id,const unsigned char *query,size_t query_len,
    const atomic_bool *,char **response,size_t *response_len,vr_error *);
/* Exact native detail SQL, no read or authority granted. */
const char *vr_v2_youtube_source_detail_projection_sql(void);
#endif
