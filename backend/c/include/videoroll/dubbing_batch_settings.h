#ifndef VIDEOROLL_DUBBING_BATCH_SETTINGS_H
#define VIDEOROLL_DUBBING_BATCH_SETTINGS_H

#include "videoroll/dubbing_status.h"

typedef enum {
    VR_DUBBING_SETTING_PROVIDER,
    VR_DUBBING_SETTING_BATCH,
    VR_DUBBING_SETTING_MOSS_BATCH
} vr_dubbing_setting_operation;

/* Update YouDub provider or batch settings. The HTTP caller
 * checks authorization and JSON content type before dispatching. */
unsigned int vr_dubbing_settings_update(const vr_config *config, vr_db_pool *database,
    vr_dubbing_setting_operation operation, const char *body, size_t length, const atomic_bool *cancel,
    char **response, bool *plain_error);

#endif
