#ifndef VIDEOROLL_SAU_NATIVE_READ_H
#define VIDEOROLL_SAU_NATIVE_READ_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Standalone native SAU account DTO read only; never select storage secrets. */
unsigned int vr_sau_native_accounts(vr_db_pool *,const char *platform,const atomic_bool *,char **body);
unsigned int vr_sau_native_session(vr_db_pool *,const char *id,const atomic_bool *,char **body);
/* Typed mutation core only: no HTTP registration until raw ingress gate qualifies. */
unsigned int vr_sau_native_session_cancel(vr_db_pool *,const char *id,const atomic_bool *,char **body);
unsigned int vr_sau_native_account_disable(vr_db_pool *,const char *id,const atomic_bool *,char **body);
#endif
