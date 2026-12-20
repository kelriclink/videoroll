#ifndef VIDEOROLL_SETTINGS_READ_H
#define VIDEOROLL_SETTINGS_READ_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool vr_settings_storage_json(vr_db_pool *database, bool include_capabilities,
                              bool cleanup_enabled, bool scheduled_cleanup_enabled,
                              uint64_t failed_retention_hours,
                              char **json, size_t *json_length, vr_error *error);
bool vr_settings_remote_api_json(vr_db_pool *database, char **json,
                                 size_t *json_length, vr_error *error);

#endif
