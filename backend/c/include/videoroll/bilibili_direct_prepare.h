#ifndef VIDEOROLL_BILIBILI_DIRECT_PREPARE_H
#define VIDEOROLL_BILIBILI_DIRECT_PREPARE_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/publish_media_evidence_draft.h"
#include <stdbool.h>
#include <stdatomic.h>

/* Candidate only: after typed request, metadata/media-reference and account
 * qualification, but BEFORE required review/ownership/pin/admission.
 * Never a durable prepared-admission proof. No raw credential is returned. */
typedef struct {
    char task_id[37],batch_id[37],account_id[37],cookie_fingerprint[65];
    char credential_row_digest[65],platform_row_digest[65];
    bool has_batch,has_account,has_fingerprint;
    char *archive_meta_json,*media_plan_json;
} vr_bili_direct_candidate;
/* Pure typed task/account identity preflight for the private direct
 * media authority. Same DTO decoder; no DB, secret or media access. */
int vr_bili_direct_scope_identity_draft(const char *body,size_t length,char task[37],char account[37],
    bool *has_account,bool *plain_error,vr_error *);
void vr_bili_direct_candidate_clear(vr_bili_direct_candidate *candidate);
/* Full direct typed DTO and business ordering, with read-only account
 * qualification. Default compiled gate returns 501 before DB/secret access.
 * No HTTP alias or caller. A future caller must independently qualify exact
 * review(force=false), original transaction and live filesystem/asset proof. */
int vr_bili_direct_prepare_candidate(vr_db_pool *db,const vr_config *config,
    const char *body,size_t length,const atomic_bool *cancel,
    vr_bili_direct_candidate *candidate,bool *plain_error,vr_error *error);

/* Internal credential qualification, not a cookie transport API. NULL
 * account selects original default settings/config fallback. Explicit
 * account never falls back and yields rotation-bound fingerprint only.
 * Hard-off unless separate reviewed compile gate is enabled. */
/* New locked route reads exact credential-row/policy SHA in the same
 * original qualification read, never re-decodes in final transaction. */
int vr_bili_direct_prepare_bound_draft(vr_db_pool *,const vr_config *,vr_publish_media_scope *,
    const char *,size_t,const atomic_bool *,vr_bili_direct_candidate *,bool *,vr_error *);
int vr_bili_prepared_credential_fingerprint_bound_draft(vr_db_pool *,const vr_config *,vr_publish_media_scope *,
    const char *task,const char *account,bool *has,char fingerprint[65],char row_digest[65],const atomic_bool *,vr_error *);
int vr_bili_prepared_credential_fingerprint(vr_db_pool *db,const vr_config *config,
    const char *account_id,bool *has_fingerprint,char output[65],vr_error *error);

/* Dormant fixed official member check. Hard-off before DB/credentials/network
 * unless separate named-control and named-check compile gates are enabled.
 * No caller, route or arbitrary URL; normalized Cookie stays private. */
int vr_bilibili_named_account_check(vr_db_pool *db,const char *account_id,
    const atomic_bool *cancel,const atomic_bool *stopping,int64_t deadline_ms,
    char **response,vr_error *error);
#endif
