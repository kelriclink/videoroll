#ifndef VIDEOROLL_GC_RECEIPT_RETIRE_DRAFT_H
#define VIDEOROLL_GC_RECEIPT_RETIRE_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_gc_receipt_authority vr_gc_receipt_authority;
typedef enum {VR_GC_RECEIPT_HELD=0,VR_GC_RECEIPT_NO_ATTACHMENTS,
    VR_GC_RECEIPT_STAGED_ROWS,VR_GC_RECEIPT_ROLLBACK_UNKNOWN} vr_gc_receipt_outcome;
/* Internal same-transaction attachment retirement only; does not commit,
 * unlink, mark object deleted or release claim. No authority issuer.
 * STAGED_ROWS means database updates inside caller's still-open GC
 * transaction, not a successful cleanup receipt. */
bool vr_gc_retire_render_receipts_draft(vr_db_pool *,vr_db_transaction *,
    const vr_gc_receipt_authority *,const atomic_bool *,vr_gc_receipt_outcome *,vr_error *);
#endif
