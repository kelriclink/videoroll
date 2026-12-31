#ifndef VR_DUBBING_WORKER_H
#define VR_DUBBING_WORKER_H

#include "videoroll/config.h"
#include "videoroll/native_subtitle_lease.h"

bool vr_dubbing_runtime_ready(const vr_config *config);
void vr_dubbing_observe(vr_db_pool *db,const char *state,const char *job,int error_code);
bool vr_worker_reconcile_exhausted_youdub(vr_db_pool *database,unsigned long *changed,vr_error *error);

/* One scoped YouDub inference or a pinned, render-only continuation.
 * Success with handed_off=false means no eligible job was claimed. */
bool vr_dubbing_tick(vr_db_pool *db,const vr_config *config,const char *task,
    const char *workflow,bool *handed_off,vr_error *error);
/* Ordinary no-model skips or parallel YouDub; automatic publication must be off. */
bool vr_dubbing_resident_tick(vr_db_pool *db,const vr_config *config,bool *worked,vr_error *error);
bool vr_native_dubbing_fail(vr_db_pool *db,const vr_native_stage_lease *lease,
    const char *message,vr_error *error);

#endif
