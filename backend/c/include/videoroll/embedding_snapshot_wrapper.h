#ifndef VIDEOROLL_EMBEDDING_SNAPSHOT_WRAPPER_H
#define VIDEOROLL_EMBEDDING_SNAPSHOT_WRAPPER_H
#include "videoroll/model_snapshot_staging.h"
/* Only qualified operator passes true ingress/auth; no user JSON-derived
 * trust. Config load must fetch actual subtitle.translate effective root
 * and bind same immutable config generation to staging lock. No provider
 * credentials returned. Return distinct malloc-owned strings (optional
 * effective root NULL length 0); caller frees even on false. Context owns
 * its own immutable root/config-generation proof, not borrowed outputs. */
typedef struct {
    void *context;
    bool (*load_config)(void *,int64_t,const atomic_bool *,char **effective_root,size_t *root_len,
                        char **approved_root);
} vr_embedding_snapshot_config_ops;
typedef struct {
    vr_snapshot_staging_result staging;
    vr_embedding_download_error request_error;
    /* Response only iff wrapper succeeds; staging.status describes the
     * internal operation, not HTTP response when request_error is set. */
    char *response;
} vr_embedding_snapshot_result;
/* Two experiment macros absent by default. No registered route.
 * Caller zero-initializes result and never reuses retained/uncertain/promoted
 * or response-owning result. Response allocation/serialization failure after promotion does not
 * undo installed model. Caller retains unknown tx/poison and owns response. */
bool vr_embedding_snapshot_execute(const char *,size_t,bool authenticated,bool canonical_raw,
    bool owner_qualified,bool writer_lock_qualified,
    const vr_embedding_snapshot_config_ops *,const vr_snapshot_staging_ops *,int64_t deadline,
    const atomic_bool *,vr_embedding_snapshot_result *);
#endif
