#ifndef VIDEOROLL_V2_WORKFLOW_READ_H
#define VIDEOROLL_V2_WORKFLOW_READ_H

#include "videoroll/db.h"

/* Dormant V2 WorkflowInfo read core; no HTTP route or authorization.
 * detail=false reads a task's workflows in descending generation order;
 * detail=true reads one workflow by canonical UUID. Unknown/empty task
 * returns []; unknown detail returns 404 (no HTTP error envelope here).
 * 200 returns owned JSON; 400 invalid core input, 500 invalid typed/DB
 * result, 503 unqualified bounds, never partial results. */
unsigned int vr_v2_workflow_read(vr_db_pool *database, const char *id,
                                 bool detail, char **response,
                                 size_t *response_length, vr_error *error);

#endif
