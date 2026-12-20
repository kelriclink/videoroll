#ifndef VIDEOROLL_SETTINGS_WRITE_H
#define VIDEOROLL_SETTINGS_WRITE_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool vr_settings_remote_api_update_json(vr_db_pool *database,
                                        bool token_changed,
                                        const char *token,
                                        size_t token_length,
                                        char **json,
                                        size_t *json_length,
                                        vr_error *error);
bool vr_settings_storage_update_json(vr_db_pool *database,
                                     bool asset_ttl_days_changed,
                                     int64_t asset_ttl_days,
                                     char **json,
                                     size_t *json_length,
                                     vr_error *error);

#endif
