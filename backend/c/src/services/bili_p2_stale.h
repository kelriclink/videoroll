#ifndef VR_BILI_P2_STALE_H
#define VR_BILI_P2_STALE_H

#include "videoroll/db.h"

/* Keep the claim clock, upload receipt, attempt and media reference. A lost
 * reply can mean either external operation succeeded. Only explicit owner
 * verification may settle a historical unknown, never a new claim. */
static inline bool vr_bili_p2_expire_claims(vr_db_transaction *tx, bool historical_only,
                                          unsigned long *changed, vr_error *error) {
    const char *args[] = {historical_only ? "true" : "false"};
    vr_db_result *result = NULL;
    bool ok = vr_db_transaction_query(tx,
        "UPDATE operation_inbox SET p2_state='unknown',"
        " p2_last_error='P2 worker stopped during external side effect; manual verification required',"
        " updated_at=now() WHERE p2_state IN ('uploading','submitting')"
        " AND p2_claimed_at < now() - interval '30 minutes'"
        " AND (runtime_engine='rust-historical-p2-append' OR"
        " (NOT $1::boolean AND runtime_engine='rust-v2' AND stage='publish'))",
        1, args, &result, error) && vr_db_result_affected_rows(result, changed);
    vr_db_result_free(result);
    return ok;
}
#endif
