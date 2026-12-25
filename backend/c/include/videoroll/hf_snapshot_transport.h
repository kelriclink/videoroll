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
#endif
