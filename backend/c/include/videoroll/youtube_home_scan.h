#ifndef VIDEOROLL_YOUTUBE_HOME_SCAN_H
#define VIDEOROLL_YOUTUBE_HOME_SCAN_H

#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/youtube_home_feed.h"
#include <stdatomic.h>

#include <stddef.h>

bool vr_youtube_home_scan_run_json(vr_db_pool *database, const vr_config *config,
                                   char **json, size_t *json_length,
                                   vr_error *error);

/* Runs once only when the product setting, schedule and shared lease allow.
 * A successful no-op sets *ran=false. A running scan owns its heartbeat. */
bool vr_youtube_home_scan_run_due(vr_db_pool *database, const vr_config *config,
                                  bool *ran, vr_error *error);

/* Dormant scheduled tick continuation. No actual feed, credential access,
 * remote request, worker or timer registration. Sole owner of handle and DB
 * pool outlives it. Hard-off normal compilation. Synthetic owned DB only. */
typedef struct vr_youtube_home_due vr_youtube_home_due;
typedef struct {bool owned_database_validated,isolated_synthetic_feed;} vr_youtube_home_due_gate;
typedef struct {size_t limit;bool long_only;uint64_t min_duration_seconds;} vr_youtube_home_due_options;
typedef enum {VR_HOME_DUE_HELD=0,VR_HOME_DUE_SKIPPED,VR_HOME_DUE_CLAIMED,VR_HOME_DUE_ERROR,VR_HOME_DUE_CONFLICT} vr_youtube_home_due_result;
/* configured_ttl is the already parsed source TTL (900 default), clamped
 * 30..3600; this adapter does not read ambient environment. */
vr_youtube_home_due_result vr_youtube_home_due_claim(vr_db_pool *,const vr_youtube_home_due_gate *,
    int64_t configured_ttl,const atomic_bool *,vr_youtube_home_due **,vr_youtube_home_due_options *,vr_error *);
/* Separate dormant manual force admission; requires independently proven
 * authenticated synthetic manual context and an additional compile gate.
 * Does not activate the existing live manual endpoint. */
vr_youtube_home_due_result vr_youtube_home_force_claim(vr_db_pool *,const vr_youtube_home_due_gate *,
    bool trusted_manual_fixture,int64_t configured_ttl,const atomic_bool *,
    vr_youtube_home_due **,vr_youtube_home_due_options *,vr_error *);
/* Owned typed options only; no settings/credential or mutation. */
bool vr_youtube_home_due_view(const vr_youtube_home_due *,vr_youtube_home_due_options *);
/* Renewal only on exact active owner; no expired lease revival. */
bool vr_youtube_home_due_renew(vr_youtube_home_due *,const atomic_bool *,vr_error *);
/* Consume a qualified synthetic selected feed once. Each item is durable
 * and independently committed, with atomic workflow intake and lease fence.
 * No media/actual feed/worker entry point. */
bool vr_youtube_home_due_consume(vr_youtube_home_due *,const vr_youtube_home_feed *,
    const atomic_bool *,char **json,size_t *json_length,vr_error *);
typedef enum {VR_HOME_DUE_INPUT_ERROR,VR_HOME_DUE_LEASE_LOST,VR_HOME_DUE_EXECUTION_ERROR} vr_youtube_home_due_failure;
bool vr_youtube_home_due_fail(vr_youtube_home_due *,vr_youtube_home_due_failure,vr_error *);
/* Memory release only; uncertain lease expires rather than blind cleanup. */
void vr_youtube_home_due_free(vr_youtube_home_due *);
#endif
