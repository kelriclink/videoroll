#ifndef VIDEOROLL_LOCAL_ASR_CONTROLLER_H
#define VIDEOROLL_LOCAL_ASR_CONTROLLER_H
#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <yyjson.h>

typedef enum {VR_LOCAL_ASR_OPENVINO,VR_LOCAL_ASR_CUDA} vr_local_asr_engine;
/* Immutable operator-produced identity and ownership evidence. Values are
 * not authorization from a request; actual controller must call a trusted
 * verify seam before admission and again before exchange. No path access
 * or model discovery here. */
typedef struct {
    const char *model_path,*audio_path,*job_id,*language,*runtime_identity,*bridge_sha256;
    uint64_t directory_dev,directory_ino,model_dev,model_ino,model_size,audio_dev,audio_ino;
    int64_t directory_mtime,directory_mtime_ns,model_mtime,model_mtime_ns;
    bool runtime_qualified,model_qualified,audio_qualified,checkpoint_qualified;
    char content_sha256[65]; /* weights, configuration and tokenizer tree */
} vr_local_asr_artifacts;
typedef struct {
    const char *compute_type; /* configured OpenVINO compute type, default int8 */
    int64_t cpu_threads,num_workers;
    unsigned openvino_concurrency,openvino_idle_capacity,openvino_cpu_idle_seconds,openvino_gpu_idle_seconds,cuda_idle_seconds;
    bool cuda_adaptive_enabled;
} vr_local_asr_runtime;
typedef struct vr_local_asr_plan vr_local_asr_plan;
/* Pure typed request/identity plan. No actual subprocess/FS/GPU. */
bool vr_local_asr_prepare(vr_local_asr_engine,const vr_local_asr_artifacts *,
    const vr_local_asr_runtime *,yyjson_val *settings,yyjson_val *request_options,
    uint64_t execution_timeout_ms,vr_local_asr_plan **out,vr_error *);
void vr_local_asr_plan_free(vr_local_asr_plan *);
const vr_local_asr_artifacts *vr_local_asr_plan_artifacts(const vr_local_asr_plan *);
vr_local_asr_engine vr_local_asr_plan_engine(const vr_local_asr_plan *);
const char *vr_local_asr_plan_identity(const vr_local_asr_plan *);
const char *vr_local_asr_plan_request(const vr_local_asr_plan *,size_t *length);
unsigned vr_local_asr_plan_permits(const vr_local_asr_plan *);

/* Process seam belongs to a future independently qualified ASR operator
 * adapter; B121 embedding subprocess implementation is not reused blindly.
 * Cannot create this controller from HTTP/user input. Callbacks receive
 * only opaque process handles and typed plans; never arbitrary argv.
 * Spawn/acquire return DONE (sole owned child, or optional CPU guard),
 * NO_EFFECT (proved no child/guard/effect, NULL output), or UNCERTAIN
 * (unknown effects, keep any returned handle without retry). Invalid
 * outcome/handle combinations are also uncertain. Reap/physical_release
 * consume their handle ONLY on true; false retains it and poisons the
 * controller. Resident process owns any required device lock separately
 * from the per-call physical guard for its entire lifetime, even idle.
 * An operation admitted under the controller lock before poison/closing
 * may already be in flight; no later operation is admitted.
 * Exchange returns one exact framed response allocated by malloc, no
 * extra bytes. Each callback must honor monotonic absolute deadline and
 * cancellation; no controller reentry. Physical guard is acquired before
 * OpenVINO slots, and released exactly once after execution/admission error. */
typedef enum {
    VR_ASR_OWNED_DONE,
    VR_ASR_OWNED_NO_EFFECT,
    VR_ASR_OWNED_UNCERTAIN
} vr_local_asr_owned_outcome;
typedef struct {
    void *context;
    bool (*verify)(void *,const vr_local_asr_plan *,int64_t,const atomic_bool *,vr_error *);
    vr_local_asr_owned_outcome (*physical_acquire)(void *,const vr_local_asr_plan *,int64_t,const atomic_bool *,void **guard,vr_error *);
    bool (*physical_release)(void *,void *guard,int64_t,vr_error *);
    vr_local_asr_owned_outcome (*spawn)(void *,const vr_local_asr_plan *,int64_t,const atomic_bool *,void **owned,vr_error *);
    bool (*alive)(void *,void *owned); /* observation only; never consumes handle */
    bool (*exchange)(void *,void *owned,const unsigned char *,size_t,int64_t,const atomic_bool *,
                     unsigned char **framed,size_t *framed_len,vr_error *);
    bool (*reap)(void *,void *owned,int64_t,vr_error *);
} vr_local_asr_owned_ops;
typedef struct vr_local_asr_controller vr_local_asr_controller;
typedef struct {
    uint64_t queued,running,completed,failed,canceled,admission_expired,last_ms,total_ms,last_queue_ms,total_queue_ms;
    unsigned available_slots,residents;
} vr_local_asr_stats;
/* Both booleans are trusted bootstrap prerequisites, never request
 * flags; compile macro also must be explicitly numeric 1. No route
 * enables this. Actual identity/worker/process qualification remains held. */
bool vr_local_asr_controller_create(bool operator_qualified,bool exclusive_broker_owner,
    const vr_local_asr_owned_ops *,vr_local_asr_controller **,vr_error *);
bool vr_local_asr_controller_infer(vr_local_asr_controller *,const vr_local_asr_plan *,
    const atomic_bool *cancel,yyjson_mut_doc **result,vr_error *);
bool vr_local_asr_controller_stats(vr_local_asr_controller *,vr_local_asr_engine,vr_local_asr_stats *);
bool vr_local_asr_controller_poll_idle(vr_local_asr_controller *,int64_t now_ms,vr_error *);
/* External owner serializes close against new calls and status polls. Only
 * destroy with no inflight. Retain controller/handles on uncertainty. */
bool vr_local_asr_controller_close(vr_local_asr_controller *,vr_error *);
#endif
