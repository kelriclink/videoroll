#ifndef VIDEOROLL_YOUTUBE_HOME_RUN_H
#define VIDEOROLL_YOUTUBE_HOME_RUN_H
#include "videoroll/youtube_home_browse.h"
/* Dormant Home scheduled/manual fixture orchestration. Separate context
 * proof for worker, explicit one-shot CLI or authenticated manual; no HTTP
 * route registration, real scheduler/credential/provider or Worker call. */
typedef struct vr_youtube_home_run vr_youtube_home_run;
typedef enum {VR_HOME_RUN_WORKER_DUE=0,VR_HOME_RUN_CLI_DUE,VR_HOME_RUN_MANUAL_FORCE} vr_youtube_home_run_context;
typedef enum {
    VR_HOME_RUN_HELD=0,VR_HOME_RUN_SKIPPED,VR_HOME_RUN_CONFLICT,VR_HOME_RUN_NEEDS_PAGE,
    VR_HOME_RUN_READY,VR_HOME_RUN_FEED_FAILED,VR_HOME_RUN_COMPLETED,VR_HOME_RUN_FAILED,VR_HOME_RUN_ERROR
} vr_youtube_home_run_state;
typedef struct {
    bool independently_reviewed_owned_run;
    bool worker_fixture_context,cli_fixture_context,authenticated_manual_fixture;
    vr_youtube_home_due_gate due_gate;
} vr_youtube_home_run_gate;
typedef struct {
    vr_youtube_home_run_context context;
    vr_youtube_home_browse_intent page;
    uint64_t heartbeat_interval_seconds;
} vr_youtube_home_run_intent;
typedef struct {
    vr_youtube_home_run_context context;
    bool did_run; /* Rust run_due true only successful execute+finish */
    bool known_failure_recorded;
    unsigned worker_tick_seconds; /* 60 for worker due, 0 otherwise */
} vr_youtube_home_run_summary;
vr_youtube_home_run_state vr_youtube_home_run_begin(vr_db_pool *,const vr_youtube_home_run_gate *,
    vr_youtube_home_run_context,int64_t configured_ttl,const atomic_bool *,vr_youtube_home_run **,vr_error *);
vr_youtube_home_run_state vr_youtube_home_run_get_state(const vr_youtube_home_run *);
bool vr_youtube_home_run_summary_read(const vr_youtube_home_run *,vr_youtube_home_run_summary *);
bool vr_youtube_home_run_view(const vr_youtube_home_run *,vr_youtube_home_run_intent *);
bool vr_youtube_home_run_heartbeat(vr_youtube_home_run *,const atomic_bool *,vr_error *);
vr_youtube_home_run_state vr_youtube_home_run_accept(vr_youtube_home_run *,const vr_youtube_home_browse_page *,const atomic_bool *,vr_error *);
/* READY success only after exact committed B123 report; recorded ordinary
 * feed failure remains FAILED/no JSON, uncertainty HELD/no retry. */
vr_youtube_home_run_state vr_youtube_home_run_finish(vr_youtube_home_run *,const atomic_bool *,char **,size_t *,vr_error *);
/* Native B160 wire still independently hard-false, requires heartbeat and
 * same old credential snapshot qualification. No real credential access. */
vr_youtube_home_run_state vr_youtube_home_run_native(vr_youtube_home_run *,const atomic_bool *,char **,size_t *,vr_error *);
void vr_youtube_home_run_free(vr_youtube_home_run *);
#endif
