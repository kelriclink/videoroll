#ifndef VIDEOROLL_LOCAL_INFERENCE_CHILD_H
#define VIDEOROLL_LOCAL_INFERENCE_CHILD_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sys/stat.h>
/* Source-only transport. Runtime authority must come from a qualified model-use
 * owner, not a request; it must hold both appropriate exchange permits and
 * the whole-lifetime device/model-use lock and guarantee no child processes
 * escape the native executable. No concrete operator or caller is supplied. */
typedef struct vr_local_inference_child vr_local_inference_child;
typedef enum { VR_LOCAL_CHILD_OK, VR_LOCAL_CHILD_HELD, VR_LOCAL_CHILD_UNCERTAIN } vr_local_child_outcome;
typedef enum { VR_LOCAL_CHILD_LAUNCH, VR_LOCAL_CHILD_EXCHANGE } vr_local_child_phase;
typedef struct {
    int executable_fd, null_fd;
    struct stat executable_identity;
    const char *executable_name; /* canonical trusted deployment path, argv[0] only */
    const char *openvino_root, *silero_root, *gpu_lock, *cache_root;
    unsigned gpu_slots;
    /* Revalidate exact pinned runtime/model revision, library/cache/lock paths,
     * no unapproved filesystem/network side effects, owner/permit authority,
     * and complete requested JSON (including model/audio path and device).
     * No caller-derived environment, command or arbitrary callback authority. */
    bool (*verify)(void *, vr_local_child_phase, const unsigned char *, size_t);
    void *context;
} vr_local_child_proof;
/* Sole synchronous owner/waiter; proof and all selected fields remain immutable through reap. No concurrent calls or pointer sharing.
 * On uncertain launch, *out retains exact child/FD evidence; never retry.
 * Every successful launch requires explicit close and confirmed reap before
 * releasing model-use/physical permits. Deadline absolute CLOCK_MONOTONIC ms. */
vr_local_child_outcome vr_local_child_start(const vr_local_child_proof *,
    int64_t deadline, const atomic_bool *, vr_local_inference_child **out);
/* Actual complete BE32 frame. Owned response is malloc'd only on success.
 * Partial, malformed, canceled or unconfirmed exchange poisons child; only
 * exact close/reap permitted thereafter. No idle pool or model result claim. */
vr_local_child_outcome vr_local_child_exchange(vr_local_inference_child *,
    const vr_local_child_proof *, const unsigned char *, size_t, size_t response_max,
    int64_t deadline, const atomic_bool *, unsigned char **reply, size_t *bytes);
/* Close transport, kill via exact pidfd if still live, bounded sole wait/reap.
 * One attempt; failure retains opaque ownership and permits; never stale numeric signal. */
vr_local_child_outcome vr_local_child_close(vr_local_inference_child **);
/* Nonconsuming exact pidfd/channel observation for B125 resident checkout. */
bool vr_local_child_alive(vr_local_inference_child *);
#endif
