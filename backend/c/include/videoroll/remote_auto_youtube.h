#ifndef VIDEOROLL_REMOTE_AUTO_YOUTUBE_H
#define VIDEOROLL_REMOTE_AUTO_YOUTUBE_H

#include "videoroll/db.h"

#include <stddef.h>

/* Handles the public Bearer-authenticated POST route. Returns an HTTP status. */
int vr_remote_auto_youtube_post(vr_db_pool *database,
                                const char *authorization_header,
                                const char *idempotency_header,
                                const char *body, size_t body_length,
                                char **response_json, size_t *response_length,
                                vr_error *error);

#endif
