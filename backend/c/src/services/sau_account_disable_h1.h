#ifndef VR_SAU_ACCOUNT_DISABLE_H1_PRIVATE_H
#define VR_SAU_ACCOUNT_DISABLE_H1_PRIVATE_H
#include "videoroll/config.h"
#include <stdatomic.h>
/* OFF-default standalone private endpoint for literal raw DELETE
 * /accounts/{canonical UUID}. Exclusive nonblocking exact loopback listener
 * ownership transfers on entry. Caller owns immutable config and stop flag.
 * Startup opens a dedicated PG session; no caller-supplied authorization
 * header/pooled SQL handle. Consume and retire on first authenticated,
 * canonical bodyless request admitted to DB (including missing/busy).
 * Returns 0 for orderly stop/known response, -1 if effect or delivery is
 * uncertain. Never replays; no production/main HTTP integration. */
int vr_sau_account_disable_h1_run(int listener,const vr_config *config,
    const atomic_bool *stop,vr_error *error);
#endif
