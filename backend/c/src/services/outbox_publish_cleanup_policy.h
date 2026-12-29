#ifndef VIDEOROLL_OUTBOX_PUBLISH_CLEANUP_POLICY_H
#define VIDEOROLL_OUTBOX_PUBLISH_CLEANUP_POLICY_H

/* Exact canonical aggregate join in both the selector and locked recheck. */
#define VR_PUBLISH_CLEANUP_BATCH_JOIN " JOIN publish_batches b ON b.id=CASE WHEN e.aggregate_id COLLATE \"C\"" \
    " ~ '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$' THEN e.aggregate_id::uuid END"

#endif
