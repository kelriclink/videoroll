#ifndef VIDEOROLL_DUBBING_SETTINGS_CONTROL_DRAFT_H
#define VIDEOROLL_DUBBING_SETTINGS_CONTROL_DRAFT_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>

/* Original three separate typed PUT settings handlers. No raw ingress
 * constructor, caller or route registration. Fresh empty output required. */
typedef enum {
    VR_DUBBING_SETTING_PROVIDER,
    VR_DUBBING_SETTING_BATCH,
    VR_DUBBING_SETTING_MOSS_BATCH
} vr_dubbing_setting_operation;
typedef struct vr_dubbing_settings_authority vr_dubbing_settings_authority;
unsigned int vr_dubbing_settings_control_draft(const vr_config *,vr_db_pool *,vr_dubbing_setting_operation,
    const vr_dubbing_settings_authority *,const char *content_type,size_t content_type_len,
    const char *body,size_t length,const atomic_bool *,char **response,bool *plain_error);
#endif
