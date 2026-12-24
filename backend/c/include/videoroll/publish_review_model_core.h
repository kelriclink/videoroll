#ifndef VIDEOROLL_PUBLISH_REVIEW_MODEL_CORE_H
#define VIDEOROLL_PUBLISH_REVIEW_MODEL_CORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Dormant pure core: no model, DB, transport, publication or approval write.
 * The caller supplies already-cleaned metadata/subtitle and synthetic
 * response envelopes. 501 means conservative migration/fixture hold. */
typedef struct { const char *data; size_t length; } vr_review_text;
typedef struct { size_t offset, length; } vr_review_window;
typedef struct {
    size_t width, overlap, count;
    vr_review_window *windows;
} vr_review_model_plan;
int vr_review_model_plan_make(vr_review_text title, vr_review_text summary,
                              vr_review_text subtitle, vr_review_text rules,
                              bool context_set, uint64_t context,
                              vr_review_model_plan *plan, const char **detail);
void vr_review_model_plan_clear(vr_review_model_plan *plan);
/* Exactly the reached prefix of envelopes is consumed: first rejection
 * stops; missing or invalid reached responses cannot yield approval.
 * Caller owns returned JSON and frees it. */
int vr_review_model_aggregate(const vr_review_model_plan *plan,
                              const vr_review_text *envelopes, size_t count,
                              char **response, const char **detail);
#endif
