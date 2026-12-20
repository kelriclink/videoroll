#ifndef VIDEOROLL_ALERTS_H
#define VIDEOROLL_ALERTS_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool vr_alerts_list_json(vr_db_pool *database, const char *status,
                         const char *task_id, int64_t limit,
                         char **json, size_t *json_length, vr_error *error);
bool vr_alerts_report_json(vr_db_pool *database, const char *request_body,
                           size_t request_body_length, char **json,
                           size_t *json_length, vr_error *error);
bool vr_alerts_transition_json(vr_db_pool *database, const char *alert_id,
                               bool resolve, char **json, size_t *json_length,
                               vr_error *error);
bool vr_alerts_scan_json(vr_db_pool *database, char **json, size_t *json_length,
                         vr_error *error);

#endif
