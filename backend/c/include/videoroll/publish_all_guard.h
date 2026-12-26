#ifndef VIDEOROLL_PUBLISH_ALL_GUARD_H
#define VIDEOROLL_PUBLISH_ALL_GUARD_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>
/* Preflight / immutable receipt replay only. Never admits new publication. */
int vr_publish_all_guard(vr_db_pool *db,const vr_config *config,const char *task_id,
    const char *body,size_t length,const atomic_bool *cancel,char **response,bool *plain_error,vr_error *error);
/* Existing receipt projection shared by the dormant prepared transaction.
 * missing is true only for a proven absent original mixed batch; all other
 * errors retain their original guard behavior. Never dispatches. */
int vr_publish_mixed_receipt_tx(vr_db_transaction *tx,const char *task_id,
    const char *fingerprint,const atomic_bool *cancel,char **response,bool *missing,vr_error *error);
/* Pure internal reuse of the original typed request/default/canonical
 * fingerprint and target eligibility; no HTTP route/DB effect. */
int vr_publish_all_decode_draft(const char *body,size_t length,char **canonical,char fingerprint_hex[65],vr_error *);
int vr_publish_all_targets_draft(const char *canonical,bool native_mixed,bool *has_bili,vr_error *);
int vr_publish_all_targets_auto_draft(const char *canonical,bool native_mixed,vr_error *);
/* Conservative original input Value qualification before typed remapping. */
bool vr_publish_mixed_value_qualified(const char *,size_t);
#endif
