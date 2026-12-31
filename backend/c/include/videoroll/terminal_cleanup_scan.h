#ifndef VIDEOROLL_TERMINAL_CLEANUP_SCAN_H
#define VIDEOROLL_TERMINAL_CLEANUP_SCAN_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <signal.h>

bool vr_terminal_scan_enabled(void);
int vr_terminal_scan_tick(vr_db_pool *,const vr_config *,const volatile sig_atomic_t *stop);
#endif
