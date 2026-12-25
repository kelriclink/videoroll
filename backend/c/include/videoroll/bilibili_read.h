#ifndef VIDEOROLL_BILIBILI_READ_H
#define VIDEOROLL_BILIBILI_READ_H
#include "videoroll/db.h"
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
/* Worker-only. Deadline is CLOCK_MONOTONIC milliseconds; cancellation never
 * touches HTTP sessions. Caller owns the atomic flags for the entire call. */
int vr_bilibili_metadata_read(vr_db_pool *db,bool categories,const atomic_bool *cancelled,
                              const atomic_bool *stopping,int64_t deadline_ms,
                              char **response,vr_error *error);
/* Independent owner-bound default-account metadata authority. No
 * constructor, caller Cookie, destination or exported credential. */
typedef struct vr_bili_metadata_authority vr_bili_metadata_authority;
int vr_bilibili_metadata_read_qualified(vr_db_pool *db,bool categories,const vr_bili_metadata_authority *authority,
    const atomic_bool *cancelled,const atomic_bool *stopping,int64_t deadline_ms,char **response,vr_error *error);
#endif
