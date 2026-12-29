#ifndef VIDEOROLL_SETTINGS_YOUTUBE_H
#define VIDEOROLL_SETTINGS_YOUTUBE_H

#include "videoroll/config.h"
#include "videoroll/db.h"

#include <stddef.h>
#include <stdint.h>

bool vr_settings_youtube_json(vr_db_pool *database, const vr_config *config,
                              char **json, size_t *json_length,
                              vr_error *error);
bool vr_settings_youtube_update_json(vr_db_pool *database, const vr_config *config,
                                     const char *body, size_t body_length,
                                     char **json, size_t *json_length,
                                     vr_error *error);
bool vr_settings_youtube_test_proxy_json(vr_db_pool *database,
                                         const vr_config *config,
                                         const char *body, size_t body_length,
                                         char **json, size_t *json_length,
                                         vr_error *error);
bool vr_settings_youtube_runtime_input_json(const vr_config *config,
                                            vr_db_pool *database,
                                            char **cookies, size_t *cookies_length,
                                            char **proxy, size_t *proxy_length,
                                            bool *cookies_enabled,
                                            bool *compatibility_enabled,
                                            vr_error *error);
/* RSS selects the same normalized proxy without opening or decrypting a
 * cookie. An enabled cookie or ambiguous stored cookie configuration holds.
 * Caller owns *proxy on success; the value is not a grant to dial it. */
bool vr_settings_youtube_rss_proxy(const vr_config *, vr_db_pool *,
                                    char **proxy, size_t *proxy_length, vr_error *);
bool vr_settings_youtube_scan_input_json(const vr_config *config,
                                         const char *settings_json,
                                         size_t settings_json_length,
                                         char **cookies, size_t *cookies_length,
                                         char **proxy, size_t *proxy_length,
                                         size_t *limit, bool *long_videos_only,
                                         uint64_t *min_duration_seconds,
                                         vr_error *error);

#endif
