#ifndef VIDEOROLL_TERMINAL_CLEANUP_LOCK_H
#define VIDEOROLL_TERMINAL_CLEANUP_LOCK_H
#include "videoroll/db.h"
#include <stdint.h>

/* Zero-initialize before first acquire. Shared Rust/Python terminal-cleanup
 * lease. uncertain means the server
 * may have committed acquisition without a client acknowledgement. */
typedef struct {
    char owner[96];
    int64_t ttl_seconds;
    bool held,uncertain;
} vr_terminal_cleanup_lease;

int vr_terminal_cleanup_acquire(vr_db_pool *,vr_terminal_cleanup_lease *,
                                const char **detail,vr_error *);
/* Same lease, independent gate: never authorizes the physical cleanup API. */
int vr_terminal_release_acquire(vr_db_pool *,vr_terminal_cleanup_lease *,
                                const char **detail,vr_error *);
bool vr_terminal_cleanup_renew(vr_db_pool *,vr_terminal_cleanup_lease *,vr_error *);
bool vr_terminal_cleanup_release(vr_db_pool *,vr_terminal_cleanup_lease *,vr_error *);
#endif
