#ifndef VIDEOROLL_BILIBILI_DISCOVERY_H
#define VIDEOROLL_BILIBILI_DISCOVERY_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Public-only dashboard, called by a single bounded worker at a time. */
unsigned int vr_bilibili_discovery(vr_db_pool *, bool refresh, const atomic_bool *, char **);
void vr_bilibili_discovery_cleanup(void);
/* Independent public-only trusted discovery. No constructor or exported
 * authority; fixed origin/pin, legacy/fixture cache excluded. Normal
 * build holds 501 before DB/network. Fresh empty output required. */
typedef struct vr_bili_discovery_authority vr_bili_discovery_authority;
unsigned int vr_bilibili_discovery_qualified(vr_db_pool *,bool refresh,const vr_bili_discovery_authority *,
    const atomic_bool *cancel,const atomic_bool *stopping,int64_t deadline_ms,char **);
#endif
