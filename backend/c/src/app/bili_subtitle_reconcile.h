#ifndef VR_APP_BILI_SUBTITLE_RECONCILE_H
#define VR_APP_BILI_SUBTITLE_RECONCILE_H

#include <signal.h>

/* Maintenance only; no subtitle claim or platform side effects. */
int vr_bili_subtitle_reconcile_tick(const volatile sig_atomic_t *stop);

#endif
