#ifndef VIDEOROLL_V2_WORKFLOW_JOBS_READ_H
#define VIDEOROLL_V2_WORKFLOW_JOBS_READ_H

#include "videoroll/db.h"

/* Dormant V2 read core. No HTTP entry point, authorization or workflow
 * mutation; the caller supplies an already-parsed canonical UUID.
 * 200: owned JSON array (caller frees), 400: invalid core input,
 * 500: invalid typed/DB result, 503: bounded qualification unavailable.
 * Missing workflow and existing workflow without jobs both return [].
 * Whole response hold if >500 selected rows; original has no limit.
 * Ordered by original created_at and id; no live HTTP handler. */
unsigned int vr_v2_workflow_jobs_read(vr_db_pool *database,
                                     const char *workflow_id,
                                     char **response, size_t *response_length,
                                     vr_error *error);

#endif
