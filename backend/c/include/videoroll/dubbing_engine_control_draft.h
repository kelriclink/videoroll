#ifndef VIDEOROLL_DUBBING_ENGINE_CONTROL_DRAFT_H
#define VIDEOROLL_DUBBING_ENGINE_CONTROL_DRAFT_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>
/* Control the selected engine after orchestrator authentication. */
unsigned int vr_dubbing_engine_control(const vr_config *,vr_db_pool *,
        const char *body,size_t length,const atomic_bool *cancel,char **response,bool *plain_error);
#endif
