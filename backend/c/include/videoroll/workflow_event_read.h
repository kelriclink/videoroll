#ifndef VIDEOROLL_WORKFLOW_EVENT_READ_H
#define VIDEOROLL_WORKFLOW_EVENT_READ_H

#include "videoroll/db.h"

/* Dormant V2 read core. No HTTP entry point, authorization or workflow
 * mutation; the caller supplies an already-parsed canonical UUID.
 * 200: owned JSON array (caller frees), 400: invalid core input,
 * 500: invalid typed/DB result, 503: bounded qualification unavailable.
 * Missing workflow and existing workflow without events both return [].
 * Selected first 500 rows only, PostgreSQL date ordering without tie key. */
unsigned int vr_workflow_events_read(vr_db_pool *database,
                                     const char *workflow_id,
                                     char **response, size_t *response_length,
                                     vr_error *error);

#endif
