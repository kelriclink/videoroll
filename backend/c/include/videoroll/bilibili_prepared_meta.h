#ifndef VIDEOROLL_BILIBILI_PREPARED_META_H
#define VIDEOROLL_BILIBILI_PREPARED_META_H
#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Internal production preparation stages; no HTTP caller yet. Metadata
 * normalization does not authorize an account, review or publication.
 * Return HTTP-like statuses (200 success, 400 invalid, 501 conservative hold,
 * 500 allocation failure). Results are malloc-owned. */
int vr_bili_prepared_meta(const char *raw,size_t length,char **snapshot,
                           vr_error *error);

/* Exact original explicit-account digest. Caller MUST first qualify the
 * authenticated account row and the canonical decoded Cookie/CSRF pair.
 * This function has no database or credential retrieval and never logs data.
 * Default-account preparation must not call this (Rust fingerprint=None). */
bool vr_bili_selected_cookie_fingerprint(const char *cookie,size_t length,
    bool has_rotation,int64_t rotation_micros,char output[65],vr_error *error);

/* Provider selection from the actual effective settings snapshot. The
 * output is the provider_id/model_id request for canonical provider
 * resolution, not a resolved model or a claim of network availability. */
int vr_bili_type_provider_request(const char *profile_json,size_t profile_len,
    const char *translation_json,size_t translation_len,char **request,
    vr_error *error);

/* Worker-only type selection after real verified classifier/predictor calls.
 * ai_response is the actual same-snapshot validated type recommendation,
 * not a request-provided choice. NULL means original call failed/not attempted.
 * predicted_present is the actual successful platform prediction result.
 * The caller enforces mode-specific call order and must not call predictor
 * after a valid AI choice. No transport or Worker startup here. */
int vr_bili_prepared_type_selection(const char *mode,uint32_t original_typeid,
    const char *ai_response,size_t ai_len,bool predicted_present,uint32_t predicted,
    char **audit,vr_error *error);
/* Original activity discovery request planner; manual topic/mission and disabled
 * settings retain metadata. Actual provider resolution, creator account,
 * live catalogue, shortlist, eligibility, review and freshly verified
 * selection must happen before applying any activity. No selected meta here. */
int vr_bili_activity_discovery_plan(const char *snapshot,size_t length,bool enabled,
    bool is_external,const char *summary,size_t summary_len,char **plan,vr_error *error);
#endif
