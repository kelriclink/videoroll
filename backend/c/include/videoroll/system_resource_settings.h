#ifndef VIDEOROLL_SYSTEM_RESOURCE_SETTINGS_H
#define VIDEOROLL_SYSTEM_RESOURCE_SETTINGS_H
#include "videoroll/db.h"
#include "videoroll/system_resource_local_sampler.h"
/* Fixed effective setting, read-only transaction. Validate bounded entire
 * stored JSONB Value in PostgreSQL before exposing only enabled boolean
 * as minimal profile JSON. No raw setting leaves PostgreSQL.
 * Absolute monotonic deadline; transaction-local server timeouts, but
 * existing synchronous libpq I/O/pool acquisition cannot hard-deadline.
 */
bool vr_resource_settings_profile(vr_db_pool *,int64_t deadline,const atomic_bool *cancelled,
    char **profile,vr_error *error);
/* Off-event-loop actual settings loader before every cache submission. */
vr_resource_cache_job *vr_resource_local_sampler_submit_db(vr_resource_cache *,vr_db_pool *,
    const unsigned char *device_env,size_t env_length,uint32_t timeout,const atomic_bool *cancelled,
    vr_resource_cache_state *immediate,vr_error *error);
#endif
