#ifndef VIDEOROLL_ADMIN_AUTH_H
#define VIDEOROLL_ADMIN_AUTH_H

#include "videoroll/config.h"
#include "videoroll/db.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    unsigned int status;
    char body[512];
    char set_cookie[512];
    char retry_after[32];
} vr_admin_auth_reply;

bool vr_admin_login(vr_db_pool *database, const vr_config *config,
                    const char *source_ip, const char *password,
                    size_t password_length, vr_admin_auth_reply *reply,
                    vr_error *error);
bool vr_admin_setup(vr_db_pool *database, const vr_config *config,
                    const char *source_ip, const char *bootstrap_secret,
                    size_t bootstrap_secret_length, const char *password,
                    size_t password_length, vr_admin_auth_reply *reply,
                    vr_error *error);
/* One bounded page; never touches a bucket locked by a login attempt. */
bool vr_admin_collect_expired_login_limits(vr_db_pool *database, unsigned long *removed,
                                          vr_error *error);

#endif
