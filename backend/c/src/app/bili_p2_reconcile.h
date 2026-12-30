#ifndef VR_APP_BILI_P2_RECONCILE_H
#define VR_APP_BILI_P2_RECONCILE_H

#include <signal.h>

/* Explicit database-only maintenance; never invokes a publisher. */
int vr_bili_p2_reconcile_tick(const volatile sig_atomic_t *stop);

#endif
