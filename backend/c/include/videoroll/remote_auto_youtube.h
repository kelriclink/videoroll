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

/* Dormant staged auth-before-body interface. Normal compilation has no
 * authority to begin/consume. The future reviewed isolated fixture must
 * prove all facts; do not derive from request headers or JSON. */
typedef struct vr_remote_preflight vr_remote_preflight;
typedef struct {
    bool owned_database_validated, raw_target_validated, ordered_headers_validated;
} vr_remote_preflight_gate;
/* *out must be NULL. No reservation or workflow mutation until consume.
 * Caller owns one slot (never copies pointers), DB outlives ticket. */
int vr_remote_preflight_begin(vr_db_pool *,const vr_remote_preflight_gate *,
    const char *authorization,const char *idempotency,vr_remote_preflight **out,vr_error *);
/* Always consumes/clears ticket, even rejection. Abort on transport close.
 * Response output owner must be empty; occupied response is preserved. */
int vr_remote_preflight_consume(vr_remote_preflight **owner,const vr_remote_preflight_gate *,
    const char *body,size_t body_length,char **response,size_t *response_length,vr_error *);
void vr_remote_preflight_abort(vr_remote_preflight **owner);

#endif
