#ifndef VIDEOROLL_BILI_SUBTITLE_MANUAL_DRAFT_H
#define VIDEOROLL_BILI_SUBTITLE_MANUAL_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <stdint.h>
typedef struct vr_bili_subtitle_manual_ticket vr_bili_subtitle_manual_ticket;
typedef struct {
    /* Exact protected V2 caller/DB proof, no issuer in repository. */
    bool (*current_actor)(void *,vr_db_pool *,vr_db_transaction *exact_tx,const char *marker,bool write,vr_error *);
    void *context;
} vr_bili_subtitle_manual_operator;
typedef enum { VR_BILI_SUBTITLE_MANUAL_HELD,VR_BILI_SUBTITLE_MANUAL_INVALID,
    VR_BILI_SUBTITLE_MANUAL_NOT_FOUND,VR_BILI_SUBTITLE_MANUAL_CONFLICT,
    VR_BILI_SUBTITLE_MANUAL_OK,VR_BILI_SUBTITLE_MANUAL_COMMITTED_RETAINED,VR_BILI_SUBTITLE_MANUAL_UNKNOWN_RETAINED } vr_bili_subtitle_manual_result;
typedef struct {
    char publish[37],task[37],workflow[37],request_sha256[65],event[37];
    bool committed;char *body;
} vr_bili_subtitle_manual_receipt;
/* Dormant V2 read-only list/detail. A future typed Option<i64> extractor
 * supplies has_limit and limit (zero when absent). Exact opaque one-use
 * read ticket binds list/limit or detail/publication; no V1 wildcard enabled. */
vr_bili_subtitle_manual_result vr_bili_subtitle_list_draft(vr_db_pool *,const char *,const vr_bili_subtitle_manual_operator *,vr_bili_subtitle_manual_ticket *,bool has_limit,
    int64_t limit,const atomic_bool *,char **body,vr_error *);
vr_bili_subtitle_manual_result vr_bili_subtitle_detail_draft(vr_db_pool *,const char *,const vr_bili_subtitle_manual_operator *,vr_bili_subtitle_manual_ticket *,
    const char *publish,const atomic_bool *,char **body,vr_error *);
/* Separate opaque unminted one-use operator ticket binds exact DB/marker,
 * publication and raw body SHA. Unknown retains ticket/IDs, no replay. */
vr_bili_subtitle_manual_result vr_bili_subtitle_resolve_draft(vr_db_pool *,const char *,const vr_bili_subtitle_manual_operator *,
    vr_bili_subtitle_manual_ticket *,const char *publish,const char *json,size_t length,const atomic_bool *,vr_bili_subtitle_manual_receipt *,vr_error *);
#endif
