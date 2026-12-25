#ifndef VIDEOROLL_SUBTITLE_MODEL_DELETE_DRAFT_H
#define VIDEOROLL_SUBTITLE_MODEL_DELETE_DRAFT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
#include "videoroll/model_fs_owner.h"
/* Source-only destructive lifecycle; no HTTP caller or qualified owner
 * operator. No path from request may select a root. Both normal endpoints
 * retain the existing preflight and return held when enabled. */
unsigned int vr_subtitle_model_delete_draft(bool embedding,bool authenticated,
    bool canonical_raw_target,bool writes_enabled,const char *name,size_t length,
    const atomic_bool *cancel,const char **response);
/* Future qualified owner supplies immutable config/root proof after
 * typed extraction/auth, no request-selected root. No private authority
 * currently exists. Caller initializes *retained=NULL; on uncertainty
 * retain exact owner/descriptors, poison owner domain; no recovery retry. */
typedef struct {
    const char *approved_root;
    const char *effective_embedding_root;size_t effective_embedding_root_len;
    bool operator_qualified,config_generation_qualified;
    vr_model_fs_root_proof root;
} vr_model_delete_proof;
typedef struct vr_model_delete_retained vr_model_delete_retained;
unsigned int vr_subtitle_model_delete_owned(bool embedding,bool authenticated,bool canonical_raw,
    bool writes_enabled,const char *name,size_t length,const vr_model_delete_proof *,
    int64_t monotonic_deadline,const atomic_bool *,vr_model_delete_retained **retained,const char **response);
#endif
