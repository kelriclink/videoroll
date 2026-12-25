#ifndef VIDEOROLL_HF_SNAPSHOT_TRANSPORT_H
#define VIDEOROLL_HF_SNAPSHOT_TRANSPORT_H
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include "videoroll/error.h"

/* Dormant no-proxy, no-redirect pinned HF HTTPS-only transport. Numeric
 * macro must be 1 for any execution. Never called by a normal HTTP route.
 * Proxy endpoints require separate operator qualification; no fallback.
 * No file transfer or writes occur here. */
typedef struct {
    bool attempted,has_status,headers_complete,body_complete;
    long status;
    uint64_t elapsed_ms;
    char *body;size_t body_length,body_capacity;
} vr_hf_result;
void vr_hf_result_clear(vr_hf_result *);
bool vr_hf_probe_get(const char *url,const atomic_bool *cancel,vr_hf_result *,vr_error *);
bool vr_hf_manifest_get(const char *url,const char *token,size_t token_n,
                       const atomic_bool *cancel,vr_hf_result *,vr_error *);
/* B147 owner-scoped pull stream. Initial URI is generated only from a
 * typed B112/B138 plan and qualified member path; no arbitrary URL.
 * Token is independently bound to that plan/account by trusted operator.
 * On failed open with non-NULL stream, cleanup uncertain: retain and
 * poison owner, no further calls. Read returns bytes OR EOF, never both.
 * Close consumes only on true, supports abort; no file IO. */
struct vr_whisper_snapshot_plan;
typedef struct vr_hf_blob_stream vr_hf_blob_stream;
bool vr_hf_manifest_get_plan(const struct vr_whisper_snapshot_plan *,bool operator_qualified,
    bool credential_bound,const char *token,size_t token_len,int64_t deadline_ms,const atomic_bool *,vr_hf_result *,vr_error *);
bool vr_hf_blob_open(const struct vr_whisper_snapshot_plan *,const char *member,size_t member_len,
    bool operator_qualified,bool credential_bound,const char *token,size_t token_len,
    uint64_t byte_budget,int64_t deadline_ms,const atomic_bool *,vr_hf_blob_stream **,vr_error *);
bool vr_hf_blob_read(vr_hf_blob_stream *,unsigned char *,size_t capacity,size_t *n,bool *eof,vr_error *);
bool vr_hf_blob_close(vr_hf_blob_stream **,vr_error *);
/* No network/cleanup: detach borrowed cancellation and poison retained stream. */
void vr_hf_blob_retain_uncertain(vr_hf_blob_stream *);
#endif
