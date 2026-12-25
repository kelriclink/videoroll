#ifndef VIDEOROLL_EMBEDDING_SNAPSHOT_EXECUTION_H
#define VIDEOROLL_EMBEDDING_SNAPSHOT_EXECUTION_H
#include "videoroll/subtitle_embedding_vector.h"
#include <stdatomic.h>
#include <stdint.h>
#include <yyjson.h>

/* B92 transport/settings dependency. Opaque loaded snapshot, never exposes
 * credential. Default build refuses open/run. HELD (security/local adapter/
 * cancellation/qualification) must NOT be mistaken for remote failure. */
typedef struct vr_embedding_execution_snapshot vr_embedding_execution_snapshot;
typedef enum {VR_EMBED_EXEC_OK,VR_EMBED_EXEC_FAILED,VR_EMBED_EXEC_HELD} vr_embed_exec_outcome;
bool vr_embedding_execution_open(yyjson_val *raw,const char *configured_env_key,
    vr_embedding_execution_snapshot **out,vr_error *error);
void vr_embedding_execution_close(vr_embedding_execution_snapshot *);
const char *vr_embedding_execution_provider(const vr_embedding_execution_snapshot *);
const char *vr_embedding_execution_model_key(const vr_embedding_execution_snapshot *);
size_t vr_embedding_execution_dimensions(const vr_embedding_execution_snapshot *);
/* Remaining per-inference envelope includes existing remote retries and backoff. */
uint64_t vr_embedding_execution_budget_ms(const vr_embedding_execution_snapshot *);
vr_embed_exec_outcome vr_embedding_execution_run(const vr_embedding_execution_snapshot *,
    const char *text,size_t length,const atomic_bool *cancel,vr_embedding_vector *out,vr_error *error);
#endif
