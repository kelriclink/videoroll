#ifndef VR_WORKFLOW_CANCEL_PRIVATE_H
#define VR_WORKFLOW_CANCEL_PRIVATE_H
#include "videoroll/db.h"
/* For the native protected workflow owner and existing YouDub controller
 * only; not public route authority. The caller must hold the exact Task
 * and Workflow row locks and pass original batch and workflow-state fence.
 * No commit or rollback here. A non-200 result cannot establish absence of
 * writes; caller owns transaction/uncertain outcome. */
typedef struct {
    bool risky, ordinary;
    char risky_job[37];
} vr_workflow_cancel_observation;
int vr_native_workflow_cancel_locked(vr_db_transaction *tx,const char *flow,
    const char *flow_task,vr_workflow_cancel_observation *observed,vr_error *error);
#endif
