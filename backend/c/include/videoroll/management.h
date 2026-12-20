#ifndef VIDEOROLL_MANAGEMENT_H
#define VIDEOROLL_MANAGEMENT_H

#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>

bool vr_management_dubbing_summary_json(vr_db_pool *database, char **json,
                                        size_t *json_length, vr_error *error);
bool vr_management_render_connection_json(vr_db_pool *database,
                                          const char *request_origin,
                                          char **json, size_t *json_length,
                                          vr_error *error);
bool vr_management_render_server_url(vr_db_pool *database,
                                     const char *request_origin,
                                     char **server_url,
                                     size_t *server_url_length,
                                     vr_error *error);
bool vr_management_trim_unicode_space(const char *value, size_t length,
                                      size_t *start, size_t *trimmed_length);
bool vr_management_render_connection_update_json(vr_db_pool *database,
                                                 const char *request_body,
                                                 size_t request_body_length,
                                                 char **json,
                                                 size_t *json_length,
                                                 vr_error *error);

#endif
