#ifndef VIDEOROLL_YOUTUBE_SOURCE_PROCESS_H
#define VIDEOROLL_YOUTUBE_SOURCE_PROCESS_H
#include "videoroll/youtube_source_provider_result.h"
#include <sys/types.h>

/* Source-only synthetic fixture capability, NOT a production execution
 * authority. Supervisor supplies immutable sealed static ELF, private scratch
 * directory, and pre-isolation namespace descriptors. Never actual cookies,
 * proxy credentials, yt-dlp binary, or live network. */
typedef struct {
    bool independently_qualified_fixture, exclusive_reaper;
    int executable_fd, scratch_fd, cookie_fd; /* cookie -1 or synthetic marker */
    int parent_net_fd,parent_mount_fd,host_net_fd,host_mount_fd;
    dev_t scratch_dev; ino_t scratch_ino;
    unsigned char executable_sha256[32];
} vr_youtube_source_process_gate;
typedef struct {
    bool reviewed_default_user_agent_and_empty_extractor_config;
    bool compatibility, proxy_marker; /* only fixed loopback marker */
    bool socket_timeout_present;
    unsigned socket_timeout_seconds; /* exact bounded integer projection */
    /* custom extractor args, real proxy, credentials, noninteger timeout held */
} vr_youtube_source_process_options;
typedef struct vr_youtube_source_process vr_youtube_source_process;
typedef enum {
    VR_SOURCE_PROCESS_HELD=0,VR_SOURCE_PROCESS_READY,VR_SOURCE_PROCESS_FAILED,VR_SOURCE_PROCESS_INTERNAL
} vr_youtube_source_process_outcome;

/* On cleanup uncertainty, sole owner receives an opaque process handle;
 * it MUST be retained and independently reaped, never reuse claim phase.
 * On READY/FAILED, same owner contains a whole typed provider delivery.
 * Never copy handles. Every call hard-disabled in ordinary builds. */
vr_youtube_source_process_outcome vr_youtube_source_process_run(
    vr_youtube_subscription_due *,const vr_youtube_source_process_gate *,
    const vr_youtube_source_process_options *,const atomic_bool *,
    vr_youtube_source_process **,vr_error *);
bool vr_youtube_source_process_apply(vr_youtube_source_process **,
    vr_youtube_subscription_due *,const atomic_bool *,vr_source_provider_outcome *,vr_error *);
/* bounded exact child cleanup; false retains sole ownership */
bool vr_youtube_source_process_clear(vr_youtube_source_process **,vr_error *);
/* Source-only transfer of an exact completed/reaped owned process result.
 * Borrowed body is valid only while retained owner exists; one-shot,
 * mutually exclusive with apply, no execution or decoding here. */
bool vr_youtube_source_process_transfer_draft(vr_youtube_source_process **from,
    vr_youtube_subscription_due *,vr_youtube_subscription_phase,uint64_t sequence,
    const atomic_bool *,vr_youtube_source_process **retained,
    vr_source_provider_delivery *,unsigned char body_sha256[32],vr_error *);
#endif
