#ifndef VIDEOROLL_AUTH_H
#define VIDEOROLL_AUTH_H

#include "videoroll/config.h"
#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>

bool vr_auth_load_admin_password_hash(vr_db_pool *database, char *output,
                                      size_t output_capacity, vr_error *error);
bool vr_auth_admin_cookie_valid(const char *internal_api_secret,
                                const char *password_hash,
                                const char *cookie_header);
bool vr_auth_request_authorized(vr_db_pool *database, const vr_config *config,
                                const char *authorization_header,
                                const char *internal_token_header,
                                const char *cookie_header,
                                vr_error *error);
bool vr_auth_internal_service_token(const vr_config *config, char *output,
                                    size_t output_capacity, vr_error *error);
bool vr_auth_password_hash_verify(const char *password, size_t password_length,
                                  const char *encoded_hash);

#endif
