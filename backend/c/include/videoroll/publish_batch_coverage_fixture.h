#ifndef VIDEOROLL_PUBLISH_BATCH_COVERAGE_FIXTURE_H
#define VIDEOROLL_PUBLISH_BATCH_COVERAGE_FIXTURE_H
#include <stddef.h>

/* Dormant hypothetical coverage display on supplied fictional newest-first
 * rows only. No target/account resolution, actual current-batch lookup or
 * action, receipt, DB, state update, retention, retry, cleanup or publish.
 * Input array rows: {markers:[already-projected distinct inert strings],
 * state:fictional string}. Empty historical marker lists are skipped.
 * Output only zero-based supplied row ordinals and display labels. */
typedef struct { const char *data; size_t length; } vr_publish_batch_coverage_text;
int vr_publish_batch_coverage_display(vr_publish_batch_coverage_text raw,
    char **json,const char **detail);
#endif
