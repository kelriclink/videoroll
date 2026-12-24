#ifndef VIDEOROLL_REMOTE_AUTO_YOUTUBE_H
#define VIDEOROLL_REMOTE_AUTO_YOUTUBE_H

#include "videoroll/db.h"

#include <stddef.h>

/* Pure typed shape rejection. No credentials, URL, ledger or dispatch. */
bool vr_remote_youtube_request_shape(const char *body,size_t length,vr_error *error);

/* Handles the public Bearer-authenticated POST route. Returns an HTTP status. */
int vr_remote_auto_youtube_post(vr_db_pool *database,
                                const char *authorization_header,
                                const char *idempotency_header,
                                const char *body, size_t body_length,
                                char **response_json, size_t *response_length,
                                vr_error *error);

/* Protected V1 intake, durable enqueue only. */
int vr_auto_youtube_post(vr_db_pool *database,const char *body,size_t body_length,
                         char **response,size_t *response_length,vr_error *error);

/* V1 existing-task automatic restart, durable admission only. */
int vr_auto_youtube_start(vr_db_pool *database,const char *task_id,
                          char **response,size_t *response_length,vr_error *error);

#endif
