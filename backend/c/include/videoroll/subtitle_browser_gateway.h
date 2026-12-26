#ifndef VIDEOROLL_SUBTITLE_BROWSER_GATEWAY_H
#define VIDEOROLL_SUBTITLE_BROWSER_GATEWAY_H
#include <stdbool.h>
#include <stddef.h>

/* Pure policy; no HTTP, auth credential, dispatch or side effect. The caller
 * must prove both facts independently of the raw request's bytes. */
typedef struct {
    bool trusted_complete_raw_target;
    bool browser_authenticated;
} vr_subtitle_gateway_proof;
typedef enum {
    VR_SUBTITLE_GATEWAY_HELD=0,
    VR_SUBTITLE_GATEWAY_NOT_OUTER_ROUTE,
    VR_SUBTITLE_GATEWAY_OUTER_REFUSAL,
    VR_SUBTITLE_GATEWAY_INNER_NOT_FOUND,
    VR_SUBTITLE_GATEWAY_METHOD_NOT_ALLOWED,
    VR_SUBTITLE_GATEWAY_TYPED_REJECT,
    VR_SUBTITLE_GATEWAY_HANDLER_PLAN
} vr_subtitle_gateway_decision;
/* Generic browser domains share raw parser/outer/native matching.
 * Existing subtitle entry point is restricted to its own domain. */
typedef enum {
    VR_BROWSER_DOMAIN_NONE=0,VR_BROWSER_DOMAIN_SUBTITLE,VR_BROWSER_DOMAIN_BILIBILI,VR_BROWSER_DOMAIN_YOUTUBE
} vr_browser_gateway_domain;
typedef enum {
    VR_SUBTITLE_PARAM_NONE=0,VR_SUBTITLE_PARAM_STRING,VR_SUBTITLE_PARAM_UUID
} vr_subtitle_gateway_param;
#define VR_SUBTITLE_GATEWAY_PATH_CAP 2048U
#define VR_SUBTITLE_GATEWAY_TARGET_CAP 4096U
typedef struct {
    vr_subtitle_gateway_decision decision;
    vr_browser_gateway_domain domain;
    unsigned status; /* 0 for held/handler plan (never HTTP success) */
    const char *detail; /* NULL for inner body/extractor hold */
    const char *allow; /* original method mismatch header projection */
    const char *handler,*route_template; /* only present on handler plan */
    const char *parameter_name;
    vr_subtitle_gateway_param parameter_type;
    char parameter[VR_SUBTITLE_GATEWAY_PATH_CAP]; /* decoded once, canonical UUID */
    size_t parameter_length;
    bool query_present;
    size_t query_offset,query_length; /* offsets into untouched caller raw target */
} vr_subtitle_gateway_plan;
/* Absolute origin-form raw target /api/v1/subtitle/... with literal query.
 * Never call a concrete route by normalizing/reassembling the decoded path.
 * Handler plan is an intent, not authorization or evidence of migration. */
vr_subtitle_gateway_plan vr_subtitle_gateway_classify(const vr_subtitle_gateway_proof *,
    const char *method,size_t method_len,const char *raw_target,size_t target_len);
/* Generic exact nested /api/v1/{subtitle,bilibili,youtube}/... policy,
 * same trusted raw-target and browser auth prerequisites. No dispatch. */
typedef vr_subtitle_gateway_proof vr_browser_gateway_proof;
typedef vr_subtitle_gateway_plan vr_browser_gateway_plan;
vr_browser_gateway_plan vr_browser_gateway_classify(const vr_browser_gateway_proof *,
    const char *method,size_t method_len,const char *raw_target,size_t target_len);
/* Refusal only for a normalized nested /bilibili/ path without query.
 * False is a hold, not permission to dispatch; never supplies raw proof. */
bool vr_bilibili_delete_normalized_refusal(const char *path,size_t len);
#endif
