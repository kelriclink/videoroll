#ifndef VIDEOROLL_V2_SETTINGS_READ_DRAFT_H
#define VIDEOROLL_V2_SETTINGS_READ_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_settings_read_owner vr_v2_settings_read_owner;
typedef enum {VR_V2_SETTINGS_HELD=0,VR_V2_SETTINGS_READ,VR_V2_SETTINGS_INVALID,
    VR_V2_SETTINGS_CONFLICT,VR_V2_SETTINGS_PATCHED,VR_V2_SETTINGS_PATCH_UNKNOWN,VR_V2_SETTINGS_PATCH_ACK_HELD,
    VR_V2_SETTINGS_NOT_FOUND} vr_v2_settings_read_state;
typedef struct {
    vr_v2_settings_read_state state;
    unsigned status;
    char *body;
    size_t length;
    bool mutation_attempted,commit_acknowledged;
} vr_v2_settings_read_result;
/* Native protected settings list/read, private fixture-only, no issuer.
 * Result must be zeroed. Only masked result crosses DB boundary; caller
 * owns a successful response. No route registration. Generic PUT excludes
 * rag (separate B215), and holds unqualified credential-bearing auto model/security branches. */
bool vr_v2_settings_read(vr_v2_settings_read_owner *,vr_db_pool *,
    const atomic_bool *,vr_v2_settings_read_result *,vr_error *);
bool vr_v2_settings_patch(vr_v2_settings_read_owner *,vr_db_pool *,
    const atomic_bool *,vr_v2_settings_read_result *,vr_error *);
#endif
