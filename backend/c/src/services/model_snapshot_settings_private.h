#ifndef VR_MODEL_SNAPSHOT_SETTINGS_PRIVATE_H
#define VR_MODEL_SNAPSHOT_SETTINGS_PRIVATE_H
#include "videoroll/error.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
/* Trusted startup exclusively owns one actual read-only settings connection.
 * No caller-selected SQL, reconnect, generic query or shared pool. Startup
 * connection acquisition is outside the operation deadline; each generation
 * transaction is nonblocking and bounded by the caller's absolute deadline. */
typedef struct vr_snapshot_settings_owner vr_snapshot_settings_owner;
vr_snapshot_settings_owner *vr_snapshot_settings_open(const char *,vr_error *);
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
vr_snapshot_settings_owner *vr_snapshot_settings_embedding_open(const char *,const char *expected_root,vr_error *);
#endif
void vr_snapshot_settings_close(vr_snapshot_settings_owner *);
bool vr_snapshot_settings_generation(vr_snapshot_settings_owner *,int64_t,const atomic_bool *,char out[65],bool *uncertain);
/* Exact embedding configuration projection, separate from ASR. Returns
 * only the effective approved fixture root and version/value digest, no
 * provider credentials; never returns a request-supplied or Whisper path. */
bool vr_snapshot_settings_embedding_root(vr_snapshot_settings_owner *,int64_t,const atomic_bool *,
    char **root,char digest[65],bool *uncertain);
#endif
