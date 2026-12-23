#ifndef VIDEOROLL_SUBTITLE_AGENTS_H
#define VIDEOROLL_SUBTITLE_AGENTS_H
#include "videoroll/db.h"

/* Original run history read-only projection, with event hydration. */
int vr_subtitle_agent_runs(vr_db_pool *db,const char *const filters[6],
                          bool descendants,const char *id,char **response,
                          const char **detail,vr_error *error);
#endif
