#ifndef VIDEOROLL_SUBTITLE_AGENT_SKILLS_H
#define VIDEOROLL_SUBTITLE_AGENT_SKILLS_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <pthread.h>
/* Metadata-only registry, no instruction execution/resource content reads. */
int vr_subtitle_agent_skills_read(vr_db_pool *db,pthread_mutex_t *config_lane,
                                  const atomic_bool *cancelled,char **response,vr_error *error);
#endif
