#ifndef VIDEOROLL_BILIBILI_JOB_H
#define VIDEOROLL_BILIBILI_JOB_H
#include "videoroll/db.h"
int vr_bilibili_job_read(vr_db_pool *db,const char *job_id,char **response,vr_error *error);
#endif
