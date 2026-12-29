#ifndef VIDEOROLL_OUTBOX_PUBLISH_CLEANUP_H
#define VIDEOROLL_OUTBOX_PUBLISH_CLEANUP_H

#include "videoroll/db.h"

/* Consume one due rust.publish.cleanup event in native-only mode. Only DB
 * references, retention, batch and delivery ledgers change; no file I/O.
 * Acknowledged is true only after confirmed COMMIT (including dedup ACK).
 * False return may include unconfirmed COMMIT: read durable state using the
 * same event/operation key; never create a replacement event on error. */
bool vr_outbox_publish_cleanup(vr_db_pool *db, const char *event_id,
                               bool *acknowledged, vr_error *error);

#endif
