#ifndef VR_SAU_PROCESS_BRIDGE_INTERNAL_H
#define VR_SAU_PROCESS_BRIDGE_INTERNAL_H
#include "videoroll/sau_process_draft.h"
/* New independent registry issuer deliberately absent. Existing B106,
 * B128 and B150 public draft entry behavior remains unchanged. */
typedef bool (*vr_sau_claim_capture_hook)(void *,vr_db_transaction *,const char *,const vr_sau_draft_work *,vr_error *);
bool vr_sau_publish_claim_with_capture_draft(vr_db_pool *,bool,const char *,unsigned,const atomic_bool *,
    vr_sau_draft_claim_result *,vr_sau_draft_work *,vr_sau_claim_capture_hook,void *,vr_error *);
bool vr_sau_worker_started_snapshot_draft(vr_sau_worker_claim_proof *,vr_sau_worker_claim_view *,const char **started,vr_error *);
typedef struct vr_sau_refresh_commit_proof vr_sau_refresh_commit_proof;
typedef bool (*vr_sau_refresh_write_hook)(void *,vr_db_transaction *,const vr_sau_worker_claim_view *,const char *started,vr_error *);
bool vr_sau_worker_finish_with_refresh_draft(vr_db_pool *,const char *,vr_sau_worker_claim_proof *,
    vr_sau_worker_observer,void *,vr_sau_refresh_write_hook,void *,vr_sau_refresh_commit_proof **,const atomic_bool *,vr_error *);
bool vr_sau_worker_consume_refresh_commit_draft(vr_sau_refresh_commit_proof *,const vr_sau_worker_claim_view *,const char *started,vr_error *);
void vr_sau_worker_refresh_commit_free(vr_sau_refresh_commit_proof *);
/* Synchronous private borrowed dbplain payload, never raw output DTO. */
typedef bool (*vr_sau_refresh_consumer)(void *,const char *canonical,size_t length,vr_error *);
bool vr_sau_canonical_process_consume_private(const unsigned char *,size_t,vr_sau_refresh_consumer,void *,vr_error *);
bool vr_sau_process_consume_refresh_draft(vr_sau_process_draft *,const vr_sau_worker_claim_view *,const char *started,
    vr_sau_refresh_consumer,void *,vr_error *);
bool vr_sau_process_refresh_committed_draft(vr_sau_process_draft *,const vr_sau_worker_claim_view *,const char *started,vr_sau_refresh_commit_proof *,vr_error *);
#endif
