#ifndef VIDEOROLL_TERMINAL_CLEANUP_RUN_H
#define VIDEOROLL_TERMINAL_CLEANUP_RUN_H
#include "videoroll/db.h"
#include "videoroll/config.h"
#include <stdatomic.h>
/* Runs manual shared storage and YouDub cleanup in a detached worker.
 * The response is owned by the caller. */
int vr_terminal_cleanup_execute(vr_db_pool *,const vr_config *,const atomic_bool *,
                                char **response,const char **detail,vr_error *);
#endif
