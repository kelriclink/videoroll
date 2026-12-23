#ifndef VIDEOROLL_BILIBILI_DISCOVERY_H
#define VIDEOROLL_BILIBILI_DISCOVERY_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Public-only dashboard, called by a single bounded worker at a time. */
unsigned int vr_bilibili_discovery(vr_db_pool *, bool refresh, const atomic_bool *, char **);
void vr_bilibili_discovery_cleanup(void);
#endif
