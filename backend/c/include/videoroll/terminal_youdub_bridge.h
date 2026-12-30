#ifndef VIDEOROLL_TERMINAL_YOUDUB_BRIDGE_H
#define VIDEOROLL_TERMINAL_YOUDUB_BRIDGE_H
#include "videoroll/config.h"
#include "videoroll/terminal_youdub.h"
#include <stdatomic.h>
#include <stdint.h>
typedef enum {
    VR_YOUDUB_BRIDGE_OK,
    VR_YOUDUB_BRIDGE_SKIPPED,
    VR_YOUDUB_BRIDGE_CANCELLED,
    VR_YOUDUB_BRIDGE_LEASE_LOST,
    VR_YOUDUB_BRIDGE_UNCERTAIN
} vr_youdub_bridge_status;
typedef struct {bool eligible;uint64_t deleted_dirs,deleted_bytes;} vr_youdub_bridge_result;
typedef bool (*vr_youdub_bridge_guard)(void *,vr_error *);
/* Runs the configured original bridge with fixed cleanup arguments.
 * Runtime, task and job identities must already have been validated by the
 * caller's locked database proof. Guard renews the shared cleanup lease
 * before spawn and while the child runs. Only eligible OK results contain counts. */
vr_youdub_bridge_status vr_terminal_youdub_bridge(const vr_config *,
    const vr_terminal_youdub_candidate *,const atomic_bool *,vr_youdub_bridge_guard,
    void *guard_context,int timeout_ms,vr_youdub_bridge_result *,vr_error *);
#endif
