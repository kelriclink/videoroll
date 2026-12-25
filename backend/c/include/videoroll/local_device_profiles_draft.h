#ifndef VIDEOROLL_LOCAL_DEVICE_PROFILES_DRAFT_H
#define VIDEOROLL_LOCAL_DEVICE_PROFILES_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_local_device_profiles_authority vr_local_device_profiles_authority;
typedef enum {VR_DEVICE_POLICY_HELD=0,VR_DEVICE_POLICY_READ,VR_DEVICE_POLICY_SAVED,
    VR_DEVICE_POLICY_COMMIT_UNKNOWN,VR_DEVICE_POLICY_COMMITTED_READBACK_HELD} vr_device_policy_outcome;
int vr_local_device_profiles_get_draft(vr_db_pool *,const vr_local_device_profiles_authority *,const atomic_bool *,vr_device_policy_outcome *,char **,vr_error *);
int vr_local_device_profiles_put_draft(vr_db_pool *,const vr_local_device_profiles_authority *,const char *,size_t,const atomic_bool *,vr_device_policy_outcome *,char **,vr_error *);
#endif
