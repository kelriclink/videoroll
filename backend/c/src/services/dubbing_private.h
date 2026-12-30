#ifndef VR_DUBBING_PRIVATE_H
#define VR_DUBBING_PRIVATE_H

#include "dubbing_worker.h"
#include "render_input.h"
#include <time.h>
#include <yyjson.h>

typedef struct {
    vr_db_pool *db;
    const vr_config *config;
    vr_native_stage_lease lease;
    char generation[16],native[37],ticket[37],pin_key[96];
    const char *params[5]; /* job, workflow, task, token, generation */
    time_t heartbeat;
    vr_render_asset video,srt;
    vr_dispatch_profile profile;
    uint32_t dimensions[2],scales[2];
    const char *video_size,*srt_size;
    char *pin,*progress,*tts_path,*tts_proof;
    bool local_ready;
    bool pinned,remote,lost;
} vr_dubbing;

#define DUB_LEASE "id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid AND lease_token=$4::uuid" \
    " AND generation=$5::int AND stage='dubbing' AND state='running' AND lease_until>clock_timestamp()"
#define DUB_UNPAUSED "NOT EXISTS(SELECT 1 FROM app_settings WHERE key='workflow.global_pause' AND value_json->'paused'='true'::jsonb)"

bool vr_dub_guard(void *context,vr_error *error);
bool vr_dub_renew(vr_dubbing *d,vr_error *error);
bool vr_dub_bridge(vr_dubbing *d,yyjson_doc **result,vr_error *error);
bool vr_dub_probe_audio(vr_dubbing *d,int fd,vr_error *error);
bool vr_dub_handoff(vr_dubbing *d,yyjson_val *result,vr_error *error);
bool vr_dub_one(vr_db_transaction *tx,const char *sql,int n,const char *const *params,vr_error *error);
bool vr_dub_lock(vr_dubbing *d,vr_db_transaction *tx,vr_error *error);
#endif
