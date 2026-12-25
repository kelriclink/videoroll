#ifndef VR_SAU_RECEIPT_ATTEST_INTERNAL_H
#define VR_SAU_RECEIPT_ATTEST_INTERNAL_H
#include "videoroll/sau_receipt_attest_draft.h"
/* Same exact consumed operator ticket and transaction; no arbitrary
 * aggregate call. Both independent source gates are hard off. */
bool vr_sau_attest_tx_scope_private(const vr_sau_attest_ticket *,vr_db_transaction *,const char *task,const char *job,const char *batch,vr_error *);
bool vr_publish_sau_attested_reconcile_private(vr_db_transaction *,const vr_sau_attest_ticket *,const char *task,const char *job,
    const char *batch,const char *account,const char *platform,const char *external_id,const char *attest,vr_error *);
#endif
