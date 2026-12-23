#ifndef VIDEOROLL_SETTINGS_REVIEW_H
#define VIDEOROLL_SETTINGS_REVIEW_H

#include "videoroll/db.h"

#include <stddef.h>

bool vr_settings_review_json(vr_db_pool *database,
                             char **json,
                             size_t *json_length,
                             vr_error *error);
bool vr_settings_review_update_json(vr_db_pool *database,
                                    const char *body,
                                    size_t body_length,
                                    char **json,
                                    size_t *json_length,
                                    vr_error *error);

bool vr_settings_review_json_tx(vr_db_transaction *transaction, char **json, size_t *length, vr_error *error);
#endif
