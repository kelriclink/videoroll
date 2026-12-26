#ifndef VIDEOROLL_V2_SETTINGS_READ_DRAFT_H
#define VIDEOROLL_V2_SETTINGS_READ_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_v2_settings_read_owner vr_v2_settings_read_owner;
typedef enum {VR_V2_SETTINGS_HELD=0,VR_V2_SETTINGS_READ,VR_V2_SETTINGS_INVALID} vr_v2_settings_read_state;
typedef struct {
    vr_v2_settings_read_state state;
    unsigned status;
    char *body;
    size_t length;
} vr_v2_settings_read_result;
/* Native protected settings list/read, private fixture-only, no issuer.
 * Result must be zeroed. Only masked result crosses DB boundary; caller
 * owns a successful response. No PUT or route registration. */
bool vr_v2_settings_read(vr_v2_settings_read_owner *,vr_db_pool *,
    const atomic_bool *,vr_v2_settings_read_result *,vr_error *);
#endif
