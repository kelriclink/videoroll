#ifndef VIDEOROLL_BILIBILI_JOB_H
#define VIDEOROLL_BILIBILI_JOB_H
#include "videoroll/db.h"
#include <stdatomic.h>
unsigned int vr_bilibili_job_read(vr_db_pool *db,const char *job_id,const atomic_bool *,char **response);
/* Orchestrator-only public account projection; never transfer raw credentials. */
unsigned int vr_bilibili_accounts_read(vr_db_pool *,const atomic_bool *,char **response);
#endif
