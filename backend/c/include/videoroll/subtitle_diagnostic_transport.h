#ifndef VIDEOROLL_SUBTITLE_DIAGNOSTIC_TRANSPORT_H
#define VIDEOROLL_SUBTITLE_DIAGNOSTIC_TRANSPORT_H
#include "videoroll/model_client.h"
#include <stdatomic.h>

/* Dormant shared HTTPS POST transport. No route registration or environment
 * enable switch. Normal builds refuse execution before DNS/credentials.
 * Future experimental compile definition requires independent ingress and
 * egress qualification; never pass a request-controlled unchecked endpoint. */
typedef struct {
    vr_model_result model;
    bool attempted, timeout;
    /* ASR wire mode owns exact response octets, never logs them. */
    char *raw;size_t raw_length,raw_capacity;
    bool raw_complete;
} vr_subtitle_diagnostic_result;
void vr_subtitle_diagnostic_result_clear(vr_subtitle_diagnostic_result *);
bool vr_subtitle_diagnostic_https_post(const char *endpoint,const char *token,size_t token_n,
    const char *payload,size_t payload_n,const char *user_agent,uint64_t timeout_ms,
    size_t max_bytes,bool chat,const atomic_bool *cancel,
    vr_subtitle_diagnostic_result *out,vr_error *error);
/* Only ASR fixture wire shapes: fixed multipart boundary or JSON. The
 * separate unqualified ASR compile flag must also be numeric 1. */
#define VR_ASR_WIRE_BOUNDARY "vr-asr-test-canonical-boundary-5f47c0c9"
bool vr_subtitle_diagnostic_asr_post(const char *endpoint,const char *token,size_t token_n,
    const char *payload,size_t payload_n,bool multipart,const atomic_bool *cancel,
    vr_subtitle_diagnostic_result *out,vr_error *error);
/* B228 only. Hard off unminted wire owner; no other caller's limits
 * are enlarged. Exact one attempted 90s/5MiB raw HTTPS JSON POST. */
#define VR_RAG_EMBEDDING_RESPONSE_CAP (5U*1024U*1024U)
typedef struct vr_rag_embedding_wire_owner vr_rag_embedding_wire_owner;
bool vr_rag_embedding_https_post(vr_rag_embedding_wire_owner *,const char *url,
    const char *token,size_t token_n,const char *payload,size_t payload_n,
    const atomic_bool *cancel,vr_subtitle_diagnostic_result *out,vr_error *error);
#endif
