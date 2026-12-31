#ifndef VR_BILI_WORKER_CREDENTIAL_SINK_H
#define VR_BILI_WORKER_CREDENTIAL_SINK_H
#include "videoroll/config.h"
#include "videoroll/db.h"
/* Internal synchronous borrowed material only. Never export provider
 * secret or pointer; exact explicit enqueue fingerprint and current
 * publication-binding hash checked before any qualified use. Default
 * account has NULL fingerprint, never fallback for selected account. */
typedef bool (*vr_bili_worker_credential_consumer)(void *,const char *,size_t,const char *,size_t,const char binding[65],vr_error *);
int vr_bili_worker_consume_credential(vr_db_pool *,const vr_config *,const char *marker,const char *account,const char *fingerprint,
    const char *binding,vr_bili_worker_credential_consumer,void *,vr_error *);
/* A continuation must possess its own subtitle lease or P2 claim timestamp,
 * and resolve the original actor from a confirmed receipt, never user input. */
int vr_bili_followup_credential(vr_db_pool *,const vr_config *,const char *stage,const char *claim,bool subtitle,
    vr_bili_worker_credential_consumer,void *,vr_error *);
#endif
