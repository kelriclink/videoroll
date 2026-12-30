#ifndef VIDEOROLL_SAU_NATIVE_READ_H
#define VIDEOROLL_SAU_NATIVE_READ_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Standalone native SAU account DTO read only; never select storage secrets. */
unsigned int vr_sau_native_accounts(vr_db_pool *,const char *platform,const atomic_bool *,char **body);
unsigned int vr_sau_native_session(vr_db_pool *,const char *id,const atomic_bool *,char **body);
unsigned int vr_sau_native_recheck(vr_db_pool *,const char *,const atomic_bool *,char **);
unsigned int vr_sau_native_import(vr_db_pool *,const char *platform,const char *name,size_t name_length,
    const unsigned char *state,size_t state_length,const atomic_bool *,char **);
/* Native login cancellation only. Account disable remains disconnected. */
unsigned int vr_sau_native_session_cancel(vr_db_pool *,const char *id,const atomic_bool *,char **body);
unsigned int vr_sau_native_account_disable(vr_db_pool *,const char *id,const atomic_bool *,char **body);
/* Typed start admission only; cfg is explicit, no browser execution. */
unsigned int vr_sau_native_session_start(vr_db_pool *,bool enabled,const char *platform,const char *name,const char *browser_url,const atomic_bool *,char **body);
#endif
