#ifndef VIDEOROLL_SAU_NATIVE_SCHEDULER_DRAFT_H
#define VIDEOROLL_SAU_NATIVE_SCHEDULER_DRAFT_H
#include "videoroll/sau_login_process_draft.h"
#include "videoroll/sau_check_process_draft.h"
#include "videoroll/sau_process_claim_bridge.h"
typedef struct vr_sau_native_scheduler vr_sau_native_scheduler;
typedef struct {
    /* Must prove one shared original SAU runtime/check-lock actor for every
     * child adapter. No issuer exists in this repository. */
    bool (*claim_runtime)(void *,void **,vr_error *);
    bool (*current_runtime)(void *,void *,vr_error *);
    bool (*release_runtime)(void *,void *,vr_error *);
    vr_sau_login_process_operator login;
    vr_sau_check_process_operator check;
    vr_sau_process_bridge_operator publish;
    void *context;
} vr_sau_native_scheduler_operator;
typedef struct {
    bool check_enabled,login_enabled,publish_enabled;
    unsigned publish_timeout_seconds;
    const char *marker; /* exact private actor UUID, never HTTP data */
} vr_sau_native_scheduler_config;
typedef enum {
    VR_SAU_SCHED_HELD,VR_SAU_SCHED_IDLE,VR_SAU_SCHED_WORK,
    VR_SAU_SCHED_RETRY,VR_SAU_SCHED_RETAINED
} vr_sau_native_scheduler_result;
typedef struct {
    vr_sau_native_scheduler_result result;
    unsigned wait_ms;
    size_t expired_checks,expired_logins,publish_ack,publish_expired;
    bool skipped_check;
} vr_sau_native_scheduler_receipt;
/* Single-owner state, no concurrent close/tick; configuration and operator
 * context remain valid until close, including retained outcomes. */
bool vr_sau_native_scheduler_new_draft(vr_db_pool *,const vr_config *,
    const vr_sau_native_scheduler_config *,const vr_sau_native_scheduler_operator *,
    vr_sau_native_scheduler **,vr_error *);
vr_sau_native_scheduler_receipt vr_sau_native_scheduler_tick_draft(
    vr_sau_native_scheduler *,const atomic_bool *,vr_error *);
bool vr_sau_native_scheduler_close_draft(vr_sau_native_scheduler **,vr_error *);
#endif
