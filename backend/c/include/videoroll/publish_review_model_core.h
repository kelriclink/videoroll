#ifndef VIDEOROLL_PUBLISH_REVIEW_MODEL_CORE_H
#define VIDEOROLL_PUBLISH_REVIEW_MODEL_CORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Pure core: no model, DB, transport, publication or approval write.
 * The caller supplies already-cleaned metadata/subtitle and bounded actual
 * or isolated synthetic response envelopes. 501 means conservative hold. */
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
/* Streaming equivalent of aggregate, retaining at most 20 risk tags.
 * One accepted envelope at a time, stop on rejection or first error;
 * finish only after every required window or explicit model rejection. */
typedef struct vr_review_model_accumulator vr_review_model_accumulator;
vr_review_model_accumulator *vr_review_model_accumulator_new(size_t total);
void vr_review_model_accumulator_free(vr_review_model_accumulator *acc);
int vr_review_model_accumulator_accept(vr_review_model_accumulator *acc,
    vr_review_text envelope,bool *complete,const char **detail);
int vr_review_model_accumulator_finish(vr_review_model_accumulator *acc,
    char **response,const char **detail);
#endif
