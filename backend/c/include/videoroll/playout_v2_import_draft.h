#ifndef VIDEOROLL_PLAYOUT_V2_IMPORT_DRAFT_H
#define VIDEOROLL_PLAYOUT_V2_IMPORT_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_playout_import_owner vr_playout_import_owner;
typedef enum {
    VR_PLAYOUT_IMPORT_HELD=0, VR_PLAYOUT_IMPORT_REJECTED,
    VR_PLAYOUT_IMPORT_HISTORICAL_TRANSFER_HELD, VR_PLAYOUT_IMPORT_STAGE_UNKNOWN,
    VR_PLAYOUT_IMPORT_STAGE_ACK_HELD
} vr_playout_import_state;
typedef struct {
    vr_playout_import_state state;
    unsigned status; /* rejection only; never 201 */
    char link_id[37]; /* acknowledged native staging or qualified historical id */
} vr_playout_import_result;
/* Qualification/preflight/staging only, no media creation/reference/ready.
 * No owner constructor or HTTP route. Held states are never safe retries. */
bool vr_playout_v2_import_stage(vr_playout_import_owner *,vr_db_pool *,
    const atomic_bool *,vr_playout_import_result *,vr_error *);
#endif
