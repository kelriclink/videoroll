#ifndef VIDEOROLL_AI_USAGE_H
#define VIDEOROLL_AI_USAGE_H

#include "videoroll/db.h"

#include <stddef.h>
#include <stdint.h>

bool vr_ai_usage_pricing_json(vr_db_pool *database, char **json,
                              size_t *json_length, vr_error *error);
/* HTTP GET qualification; keep the accounting helper above unchanged. */
bool vr_ai_usage_pricing_get_json(vr_db_pool *database, char **json,
                                  size_t *json_length, vr_error *error);
bool vr_ai_usage_pricing_update_json(vr_db_pool *database,
                                     const char *request_body,
                                     size_t request_body_length, char **json,
                                     size_t *json_length, vr_error *error);
bool vr_ai_usage_summary_json(vr_db_pool *database, int64_t hours,
                              int64_t recent_limit, char **json,
                              size_t *json_length, vr_error *error);

#endif
