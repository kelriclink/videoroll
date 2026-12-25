#ifndef VIDEOROLL_WHISPER_SNAPSHOT_CONTROL_H
#define VIDEOROLL_WHISPER_SNAPSHOT_CONTROL_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
#include "videoroll/snapshot_request_tuple.h"
#include "videoroll/subtitle_embedding_download.h" /* B109/B138 explicit dependency */
typedef struct vr_whisper_snapshot_plan vr_whisper_snapshot_plan;
/* Source-only plan; a true return means typed URL plan, NEVER HTTP success.
 * No root/probe, settings/proxy/token, network, model/FS or route access.
 * Existing B109 incremental manifest ledger is a separate dependency. */
bool vr_whisper_snapshot_begin(const char *body,size_t length,const atomic_bool *cancel,
    vr_whisper_snapshot_plan **out,unsigned *status,char **detail);
/* B138 shared plan: typed embedding wrapper after config is loaded.
 * approved_root is independently known operator canonical root, not
 * caller-derived. Exact lexical binding is additional to real fd proof.
 * No FS, provider, credentials or route side effect. */
bool vr_embedding_snapshot_prepare(const vr_embedding_download_request *,
    const vr_embedding_download_config *,const char *approved_root,const atomic_bool *,
    vr_whisper_snapshot_plan **out,vr_embedding_download_error *);
bool vr_snapshot_plan_is_embedding(const vr_whisper_snapshot_plan *);
/* Non-NULL only for embedding, exact selected approved text; not authority. */
const char *vr_snapshot_plan_embedding_root(const vr_whisper_snapshot_plan *);
/* Typed preflight response content-type retained for service caller. */
bool vr_whisper_snapshot_begin_typed(const char *,size_t,const atomic_bool *,vr_whisper_snapshot_plan **,
    unsigned *status,char **detail,bool *plain);
const vr_snapshot_request_result *vr_whisper_snapshot_tuple(const vr_whisper_snapshot_plan *);
const char *vr_whisper_snapshot_manifest_url(const vr_whisper_snapshot_plan *);
/* Future B109 manifest runner supplies one independently valid rfilename.
 * Returns owned canonical encoded official HF URL; not a local filesystem
 * path or authorization. The actual file stream/redirect/staging is held. */
bool vr_whisper_snapshot_blob_url(const vr_whisper_snapshot_plan *,const char *path,size_t length,char **url);
void vr_whisper_snapshot_free(vr_whisper_snapshot_plan *);
#endif
