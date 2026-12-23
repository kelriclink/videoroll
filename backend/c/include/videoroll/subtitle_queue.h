#ifndef VIDEOROLL_SUBTITLE_QUEUE_H
#define VIDEOROLL_SUBTITLE_QUEUE_H
#include "videoroll/db.h"
/* Read-only native broker snapshot. No job claims or concurrency changes. */
bool vr_subtitle_broker_snapshot(vr_db_pool *db,char **response,vr_error *error);
#endif
