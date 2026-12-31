#ifndef VR_MODEL_REGISTRY_H
#define VR_MODEL_REGISTRY_H
#include "videoroll/storage.h"

/* Caller owns either a private stage or a shared model-directory lease. */
bool vr_model_revision(int dir, bool installing, vr_storage_digest_guard guard,
                       void *ctx, char hex[65], vr_error *error);
#endif
