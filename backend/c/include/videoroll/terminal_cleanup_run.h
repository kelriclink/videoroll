#ifndef VIDEOROLL_TERMINAL_CLEANUP_RUN_H
#define VIDEOROLL_TERMINAL_CLEANUP_RUN_H
#include "videoroll/db.h"
#include "videoroll/config.h"
#include <stdatomic.h>
/* Runs in a detached worker. Response is owned by the caller.
 * YouDub cleanup is not yet migrated and returns 501 when candidates exist. */
int vr_terminal_cleanup_execute(vr_db_pool *,const vr_config *,const atomic_bool *,
                                char **response,const char **detail,vr_error *);
#endif
