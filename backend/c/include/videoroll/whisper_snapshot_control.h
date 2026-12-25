#ifndef VIDEOROLL_WHISPER_SNAPSHOT_CONTROL_H
#define VIDEOROLL_WHISPER_SNAPSHOT_CONTROL_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
#include "videoroll/snapshot_request_tuple.h"
typedef struct vr_whisper_snapshot_plan vr_whisper_snapshot_plan;
/* Source-only plan; a true return means typed URL plan, NEVER HTTP success.
 * No root/probe, settings/proxy/token, network, model/FS or route access.
 * Existing B109 incremental manifest ledger is a separate dependency. */
bool vr_whisper_snapshot_begin(const char *body,size_t length,const atomic_bool *cancel,
    vr_whisper_snapshot_plan **out,unsigned *status,char **detail);
const vr_snapshot_request_result *vr_whisper_snapshot_tuple(const vr_whisper_snapshot_plan *);
const char *vr_whisper_snapshot_manifest_url(const vr_whisper_snapshot_plan *);
/* Future B109 manifest runner supplies one independently valid rfilename.
 * Returns owned canonical encoded official HF URL; not a local filesystem
 * path or authorization. The actual file stream/redirect/staging is held. */
bool vr_whisper_snapshot_blob_url(const vr_whisper_snapshot_plan *,const char *path,size_t length,char **url);
void vr_whisper_snapshot_free(vr_whisper_snapshot_plan *);
#endif
