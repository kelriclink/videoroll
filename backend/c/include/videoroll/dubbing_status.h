#ifndef VIDEOROLL_DUBBING_STATUS_H
#define VIDEOROLL_DUBBING_STATUS_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>
/* Native runtime status, no control or GPU action. Caller frees JSON body. */
unsigned int vr_dubbing_status(const vr_config *, vr_db_pool *, bool summary,
                                const atomic_bool *, char **body);
bool vr_dubbing_moss_installed(const vr_config *config,const char *runtime);
#endif
