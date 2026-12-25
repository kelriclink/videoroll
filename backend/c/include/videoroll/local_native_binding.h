#ifndef VIDEOROLL_LOCAL_NATIVE_BINDING_H
#define VIDEOROLL_LOCAL_NATIVE_BINDING_H
#include "videoroll/local_asr_controller.h"
#include "videoroll/local_inference_child.h"
#define VR_NATIVE_BINDING_PATH_CAP 4096U
typedef enum { VR_NATIVE_BINDING_CPU, VR_NATIVE_BINDING_GPU, VR_NATIVE_BINDING_GPU0, VR_NATIVE_BINDING_GPU1 } vr_native_binding_device;
typedef enum { VR_NATIVE_BINDING_DONE, VR_NATIVE_BINDING_NO_EFFECT, VR_NATIVE_BINDING_HELD } vr_native_binding_outcome;
typedef struct vr_native_embedding_owner vr_native_embedding_owner;
typedef struct {
    char trusted_root[VR_NATIVE_BINDING_PATH_CAP+1U],requested_dir[VR_NATIVE_BINDING_PATH_CAP+1U],
         model_path[VR_NATIVE_BINDING_PATH_CAP+1U];
    vr_native_embedding_owner *owner;
} vr_native_embedding_pin;
/* No public operator constructor or request authority. Only future private
 * exact runtime/whole-life owner registration may activate this binding. */
bool vr_local_native_binding_ready(void);
/* One-shot embedding owner: BOTH shared permits even CPU, runtime/model
 * revision and whole-life physical lock retained until confirmed child reap
 * plus owner release. Unknown retained internally; no second start. */
vr_native_binding_outcome vr_local_native_embedding_pin(const char *requested_dir,bool use_default,
    const char *name,vr_native_binding_device,int64_t,const atomic_bool *,vr_native_embedding_pin *);
bool vr_local_native_embedding_owned(const vr_native_embedding_owner *);
vr_native_binding_outcome vr_local_native_embedding_exchange(vr_native_embedding_owner *,
    const unsigned char *,size_t,size_t,int64_t,const atomic_bool *,unsigned char **,size_t *);
bool vr_local_native_embedding_release(vr_native_embedding_owner **,bool retain_uncertain);
/* B125 remains sole ASR scheduler/pool; this installs actual B151 process
 * callbacks only after qualified opaque owner, OpenVINO only. No CUDA. */
bool vr_local_native_asr_controller_create(vr_local_asr_controller **,vr_error *);
#endif
