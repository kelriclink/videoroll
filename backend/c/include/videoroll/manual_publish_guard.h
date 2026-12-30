#ifndef VIDEOROLL_MANUAL_PUBLISH_GUARD_H
#define VIDEOROLL_MANUAL_PUBLISH_GUARD_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>
/* Read-only pre-credential admission checks. Never decrypts credentials,
 * invokes review, changes workflow/receipt/assets, or admits a publish. */
int vr_manual_publish_guard(vr_db_pool *db,const vr_config *config,const char *task_id,
    const char *body,size_t length,const atomic_bool *cancel,bool *plain_error,vr_error *error);
/* Bilibili single-target admission or existing SAU single-target receipt.
 * A NULL response selects read-only preflight with no admission. */
int vr_manual_publish_action(vr_db_pool *,const vr_config *,const char *,const char *,size_t,
    const atomic_bool *,char **response,bool *plain_error,vr_error *);
#endif
