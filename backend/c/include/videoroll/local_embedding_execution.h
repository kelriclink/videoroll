#ifndef VIDEOROLL_LOCAL_EMBEDDING_EXECUTION_H
#define VIDEOROLL_LOCAL_EMBEDDING_EXECUTION_H
#include "videoroll/embedding_snapshot_execution.h"
/* Dormant OpenVINO local source adapter for B96 loaded settings. No request
 * may supply process/permit/ownership authority; no operator registered.
 * Hard false before path inspection/device/process and no actual runtime. */
vr_embed_exec_outcome vr_local_embedding_execute(const char *model_dir,const char *model,
    const char *device,double timeout_seconds,size_t dimensions,const char *text,size_t length,
    const atomic_bool *cancel,vr_embedding_vector *out,vr_error *error);
#endif
