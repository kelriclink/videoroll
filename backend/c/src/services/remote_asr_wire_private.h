#ifndef VR_REMOTE_ASR_WIRE_PRIVATE_H
#define VR_REMOTE_ASR_WIRE_PRIVATE_H
#include "videoroll/remote_asr_wire.h"
#include "videoroll/model_client.h"
#include <pthread.h>
/* The only future owner must prove original selected immutable config,
 * credential scope/destination, registered media generation+read-only FD,
 * exclusive writer domain and usage pool exact identity. No constructor. */
typedef struct vr_remote_asr_global vr_remote_asr_global;
struct vr_remote_asr_wire_owner {
    const unsigned char *marker;
    vr_remote_asr_admission *admission;
    const vr_remote_asr_owner *lease_owner;
    vr_remote_asr_kind kind;
    const char *endpoint,*model,*language,*account;
    const char *selected_key;size_t key_length;
    int32_t batch_size,min_silence,speech_pad;
    double vad_threshold;
    /* Future owner pins exact input chunk duration and clamped options. */
    double audio_duration,max_segment_seconds;size_t max_segment_chars;
    bool normalized_options_owned;
    /* Exact original source duration/start (seconds), independently pinned
     * to the same chunk identity/lease, not derived from provider JSON. */
    double source_duration,window_start;
    bool normalized_window_owned;
    /* Original runtime environment/config presence, not provider fields.
     * configured() is env-var presence, even an empty value. */
    bool timing_config_owned,local_inference_configured,cuda_asr_selected;
    /* Original identity bytes and fingerprints are supplied by an independently
     * qualified owner; no local substitute or legacy-match guess. Fresh miss only. */
    const char *checkpoint_identity_json,*checkpoint_fingerprint,*checkpoint_legacy_fingerprint;
    size_t checkpoint_identity_length,checkpoint_index;
    const char *source_video_key,*source_video_sha256,*original_config_endpoint,*checkpoint_workspace_key;
    double checkpoint_window_seconds,checkpoint_overlap_seconds;
    int checkpoint_root_fd,checkpoint_workspace_fd;
    uint64_t checkpoint_root_dev,checkpoint_root_ino,checkpoint_root_mount;
    uint64_t checkpoint_workspace_dev,checkpoint_workspace_ino,checkpoint_workspace_mount;
    bool checkpoint_identity_owned,checkpoint_workspace_owned,checkpoint_cache_miss_owned,checkpoint_writer_exclusive;
    bool checkpoint_local_filesystem;
    /* Cache reader additionally requires independently pinned current-process
     * procfs fd directory and exclusive descriptor table ownership. */
    int checkpoint_proc_fd;uint64_t checkpoint_proc_dev,checkpoint_proc_ino,checkpoint_proc_mount;
    pid_t checkpoint_proc_pid;
    bool checkpoint_proc_owned,checkpoint_fd_table_exclusive;
    /* Private job-scoped global owner; never a public checkpoint mint. */
    vr_remote_asr_global *global;
    bool vad_filter,condition_previous;
    vr_db_pool *usage_pool;pthread_mutex_t *usage_lane;
    int fd;uint64_t dev,ino,mount,size,nlink;
    uint32_t mode,uid,gid;
    unsigned seal_kind; /* 1 sealed memfd, 2 fs-verity, 3 immutable inode */
    int64_t mtime_sec,mtime_ns,ctime_sec,ctime_ns;
    char sha256[65];
    bool selected_config,credential_scope,immutable_media_owner;
    atomic_bool consumed;
};
typedef enum {VR_WIRE_OK,VR_WIRE_HTTP,VR_WIRE_CONNECT,VR_WIRE_TIMEOUT,VR_WIRE_REQUEST,VR_WIRE_BODY,VR_WIRE_OTHER,VR_WIRE_UNKNOWN} vr_wire_class;
/* Raw syntax integer provenance; canonical Value serialization can
 * erase '-0' versus '0' and must not silently validate that span. */
typedef enum {VR_TIMING_LEXICAL_UNKNOWN,VR_TIMING_LEXICAL_UNSIGNED,VR_TIMING_LEXICAL_INVALID} vr_wire_timing_lexical;
typedef struct {
    vr_model_result model;
    vr_wire_timing_lexical timing_lexical;
    vr_wire_class classification;
    bool attempted,quiesced,uncertain;
    vr_remote_asr_wire_retained *retained;
} vr_remote_asr_stream_result;
/* Single-use permit proof in the admission owner's TU, before transport inputs. */
bool vr_remote_asr_wire_claim(vr_remote_asr_admission *,const vr_remote_asr_wire_owner *,
    const vr_remote_asr_attempt *,int64_t deadline);
/* Internal transport only. Hard false independently before owner input,
 * URL, FD, media, credentials, DNS, sockets and callback. */
void vr_remote_asr_stream_attempt(vr_remote_asr_admission *,const vr_remote_asr_wire_owner *,
    const vr_remote_asr_attempt *,int64_t deadline,const atomic_bool *,vr_remote_asr_stream_result *,vr_error *);
#endif
