#ifndef VIDEOROLL_SAU_LOGIN_SERVICE_H
#define VIDEOROLL_SAU_LOGIN_SERVICE_H
#include "videoroll/db.h"
#include "videoroll/config.h"
#include <stdatomic.h>

/* Dormant synthetic admission/queue intent, no HTTP, credential or worker
 * registration. These facts must never come from request input. */
typedef enum { VR_SAU_LOGIN_DISABLED=0, VR_SAU_LOGIN_ISOLATED_FIXTURE=1 } vr_sau_login_authority;
typedef struct {
    vr_sau_login_authority authority;
    bool raw_target_validated, internal_auth_validated, owned_database_validated;
} vr_sau_login_gate;
typedef struct {
    bool enabled, check_enabled;
    unsigned timeout_whole_seconds; /* validated/configured Rust Duration::as_secs */
    const char *display, *browser_url;
} vr_sau_login_config;
/* Actual protected HTTP preflight/qualified orchestrator proxy. The C
 * standalone role still has no native login consumer and returns the
 * original disabled-start conflict after structural extraction. */
unsigned vr_sau_login_http(const vr_config *,bool native,const char *platform,
        const char *json,size_t length,const atomic_bool *,char **body,bool *plain);
/* Typed structural extraction. HTTP extractor/framing details intentionally held. */
unsigned vr_sau_login_start_json(vr_db_pool *,const vr_sau_login_gate *,
    const vr_sau_login_config *,const char *platform,const char *json,size_t len,
    const atomic_bool *,char **body);
unsigned vr_sau_login_cancel_uuid(vr_db_pool *,const vr_sau_login_gate *,
    const char *id,const atomic_bool *,char **body);

typedef struct {
    char id[37], platform[65], account_name[65];
} vr_sau_login_work;
typedef enum {
    VR_SAU_LOGIN_ERROR=0, VR_SAU_LOGIN_NO_WORK, VR_SAU_LOGIN_OK,
    VR_SAU_LOGIN_HELD
} vr_sau_login_result;
/* No recovery filesystem or browser execution; only the queue ledger.
 * Rejected/uncertain work is held, never falsely marked succeeded. */
vr_sau_login_result vr_sau_login_recover(vr_db_pool *,const vr_sau_login_gate *,
    const atomic_bool *,unsigned long *changed);
vr_sau_login_result vr_sau_login_claim(vr_db_pool *,const vr_sau_login_gate *,
    const vr_sau_login_config *,const atomic_bool *,vr_sau_login_work *);
vr_sau_login_result vr_sau_login_canceled(vr_db_pool *,const vr_sau_login_gate *,
    const vr_sau_login_work *,const atomic_bool *,bool *canceled);
/* Static outcome messages only, no secret/success API. */
typedef enum {
    VR_SAU_LOGIN_INVALID_REQUEST, VR_SAU_LOGIN_STALE_FILE,
    VR_SAU_LOGIN_CANCELED, VR_SAU_LOGIN_START_FAILED,
    VR_SAU_LOGIN_TIMEOUT, VR_SAU_LOGIN_STATE_UNAVAILABLE,
    VR_SAU_LOGIN_FAILED, VR_SAU_LOGIN_PROCESS_FAILED, VR_SAU_LOGIN_INVALID_STORAGE
} vr_sau_login_failure;
vr_sau_login_result vr_sau_login_finish_failure(vr_db_pool *,const vr_sau_login_gate *,
    const vr_sau_login_work *,vr_sau_login_failure,const atomic_bool *);
#endif
