#ifndef VIDEOROLL_DESKTOP_GRANTS_POLICY_H
#define VIDEOROLL_DESKTOP_GRANTS_POLICY_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define VR_DESKTOP_GRANT_BODY_MAX 4096U
#define VR_DESKTOP_GRANT_URI_MAX 8192U
#define VR_DESKTOP_GRANT_TTL 300
#define VR_DESKTOP_GRANT_RECONNECT 8
typedef struct {const char *data;size_t length;} vr_desktop_span;
typedef enum {VR_DESKTOP_LOGIN,VR_DESKTOP_PUBLISH} vr_desktop_kind;
typedef enum {
 VR_DESKTOP_OK,VR_DESKTOP_PAYLOAD_TOO_LARGE,VR_DESKTOP_INVALID_PAYLOAD,
 VR_DESKTOP_RESOURCE_LENGTH,VR_DESKTOP_UNSUPPORTED_TYPE,VR_DESKTOP_INVALID_UUID,
 VR_DESKTOP_PATH_FORBIDDEN,VR_DESKTOP_GRANT_REQUIRED,VR_DESKTOP_RESOURCE_INVALID,
 VR_DESKTOP_GRANT_INVALID,VR_DESKTOP_INTERNAL
} vr_desktop_result;
typedef struct {vr_desktop_kind kind;char resource[37];} vr_desktop_request;
typedef struct {
    vr_desktop_kind kind;char resource[37],token_hash[65];bool consume;
} vr_desktop_scope;
typedef enum {
 VR_DESKTOP_FENCE_DENY,VR_DESKTOP_FENCE_EXPIRE,VR_DESKTOP_FENCE_REVOKE,
 VR_DESKTOP_FENCE_EXHAUSTED,VR_DESKTOP_FENCE_STATIC,
 VR_DESKTOP_FENCE_CONSUME_ACTIVE,VR_DESKTOP_FENCE_CONSUME_FINAL
} vr_desktop_fence;
/* Pure policy only: no auth, DB, HTTP, raw ingress, or live grant issuance. */
const char *vr_desktop_kind_name(vr_desktop_kind);
bool vr_desktop_cookie_extract(const vr_desktop_span *headers,size_t count,vr_desktop_span *cookie);
bool vr_desktop_hash(vr_desktop_span raw,char output[65]);
bool vr_desktop_fingerprint(vr_desktop_span raw,char output[65]);
bool vr_desktop_token_generate(char output[44]);
vr_desktop_result vr_desktop_create_parse(vr_desktop_span body,vr_desktop_request *out);
vr_desktop_result vr_desktop_scope_parse(vr_desktop_span original_uri,vr_desktop_span grant_header,
                                        vr_desktop_span resource_header,vr_desktop_scope *out);
vr_desktop_fence vr_desktop_grant_fence(const vr_desktop_scope *requested,const char owner[65],
    bool found,vr_desktop_span subject,vr_desktop_span status,bool expired,
    vr_desktop_span scope_json,int64_t *next_count);
#endif
