#ifndef VIDEOROLL_MAINTENANCE_REQUEST_DRAFT_H
#define VIDEOROLL_MAINTENANCE_REQUEST_DRAFT_H
#include "videoroll/maintenance_cleanup_fixture.h"
#include <stdint.h>
/* Exact State-only route selector; no body, path filter or aliases. Raw
 * transport/authentication is separate and currently not qualified. */
typedef enum {VR_MAINTENANCE_NO_ROUTE,VR_MAINTENANCE_TERMINAL_PROGRESS,
    VR_MAINTENANCE_TERMINAL_POST,VR_MAINTENANCE_WORKDIR_GET,VR_MAINTENANCE_WORKDIR_POST} vr_maintenance_route;
vr_maintenance_route vr_maintenance_request_route_draft(const char *,size_t,const char *,size_t);
typedef struct {
    uint64_t scanned_tasks, matched_tasks, matched_assets, matched_subtitles,
        deleted_assets, deleted_subtitles, deleted_objects, pending_objects,
        deleted_bytes,native_deleted_objects;
} vr_terminal_outer_summary;
bool vr_terminal_outer_accept_draft(vr_terminal_outer_summary *,const vr_cleanup_fixture_receipt *,vr_error *);
bool vr_terminal_outer_more_draft(const vr_terminal_outer_summary *);
bool vr_terminal_outer_scanned_draft(vr_terminal_outer_summary *,bool *progress_due);
typedef enum {VR_MAINTENANCE_SHARED,VR_MAINTENANCE_YOUDUB,
    VR_MAINTENANCE_DONE,VR_MAINTENANCE_FAILED} vr_maintenance_phase;
bool vr_terminal_progress_patch_draft(const vr_terminal_outer_summary *,vr_maintenance_phase,
    const char *initial_owner,char **,vr_error *);
/* Original read DTO from bounded stored settings JSON; null input means no
 * settings row. Unknown fields preserved, owner removed, active recomputed. */
bool vr_terminal_progress_read_draft(const char *,size_t,int64_t,uint32_t,char **,vr_error *);
/* Dormant dispatcher. Authenticated route owner is opaque, unminted; scope
 * is retained on uncertainty, never overwritten. Terminal POST is held even
 * after root proof until the independent YouDub operator is qualified. */
typedef struct vr_maintenance_request_owner vr_maintenance_request_owner;
bool vr_maintenance_dispatch_draft(vr_db_pool *,const vr_maintenance_request_owner *,
    const vr_cleanup_operator_authority *,vr_maintenance_route,const atomic_bool *,
    vr_cleanup_fixture_fs **scope,char **response,vr_error *);
#endif
