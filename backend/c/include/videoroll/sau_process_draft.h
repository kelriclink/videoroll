#ifndef VIDEOROLL_SAU_PROCESS_DRAFT_H
#define VIDEOROLL_SAU_PROCESS_DRAFT_H
#include "videoroll/sau_worker_observed_draft.h"
#include <sys/stat.h>
#include <sys/types.h>
/* No supplied operator, caller, route or live target. All entry points hard
 * OFF unless separately qualified numeric gate; inputs never HTTP data. */
typedef struct vr_sau_process_draft vr_sau_process_draft;
typedef struct {
    /* Borrowed immutable exact file/directory FD and expected identity.
     * Caller verifies registry ownership/content, private runtime/cgroup
     * ownership, exact executable build and cookie-directory lock. */
    int executable_fd,cwd_fd,cookies_fd,video_fd,cover_fd;
    struct stat executable,cwd,cookies,video,cover;
    const char *metadata_json;size_t metadata_length;
    const char *raw_account_name,*stored_credential_sha256;
    /* Independently decoded/canonicalized actual selected credentials;
     * operator owns and wipes. No raw credential in argv or receipts. */
    const unsigned char *storage_state;size_t storage_state_length;
    unsigned timeout_seconds;
} vr_sau_process_material;
typedef struct {
    bool (*prepare)(void *,const vr_sau_worker_claim_view *,vr_sau_process_material *,
        const atomic_bool *,vr_error *);
    void (*release_material)(void *,vr_sau_process_material *);
    /* Prove exact committed B128/B133 marker and ownership, no second start,
     * private dedicated execution containment and existing pinned descriptors. */
    bool (*authorize_started)(void *,const vr_sau_worker_claim_view *,const char *started_at,
        const atomic_bool *,vr_error *);
    /* Attach the still-blocked exact direct child to independently owned
     * dedicated containment before any exec; verify exact process identity. */
    bool (*attach_child)(void *,pid_t child,const vr_sau_worker_claim_view *,vr_error *);
    /* Independently qualified private sole-reaper/namespace ownership
     * capability, held through exact terminal reap and cleanup; absent
     * implementation in this draft. Never signal on lost capability. */
    bool (*claim_reaper)(void *,const vr_sau_worker_claim_view *,void **opaque,vr_error *);
    bool (*check_reaper)(void *,void *opaque,const vr_sau_worker_claim_view *,vr_error *);
    void (*release_reaper)(void *,void *opaque);
    /* Once child is stopped/reaped, prove all owned descendants ended;
     * only cleanup exact dedicated containment, no broad process signaling. */
    bool (*prove_cleanup)(void *,pid_t child,const vr_sau_worker_claim_view *,vr_error *);
    void *context;
} vr_sau_process_operator;
bool vr_sau_process_draft_new(const vr_sau_process_operator *,vr_sau_process_draft **,vr_error *);
/* B128/B133-compatible preflight callback. Materializes only exclusive
 * owned cookie file, validates exact saved source/metadata and builds argv,
 * does not start process. */
bool vr_sau_process_preflight_draft(void *,const vr_sau_worker_claim_view *,const atomic_bool *,vr_error *);
/* Separate execution entry AFTER proven committed marker, exactly once. */
bool vr_sau_process_launch_draft(vr_sau_process_draft *,const vr_sau_worker_claim_view *,
    const char *started_at,const atomic_bool *,vr_error *);
/* B128-compatible observer retrieves retained actual terminal result only.
 * Never launches a process or invents platform fields. */
bool vr_sau_process_observer_draft(void *,const vr_sau_worker_claim_view *,const char *started_at,
    vr_sau_observed_exit *,const atomic_bool *,vr_error *);
/* Explicit ownership-checked cleanup; on uncertainty retain cookie and
 * state, do not destroy evidence or signal anything broad. */
bool vr_sau_process_draft_close(vr_sau_process_draft **,vr_error *);
#endif
