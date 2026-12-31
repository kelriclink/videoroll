#ifndef VIDEOROLL_BILIBILI_NATIVE_QUEUE_H
#define VIDEOROLL_BILIBILI_NATIVE_QUEUE_H
#include "videoroll/config.h"
#include "videoroll/db.h"
#include <stdatomic.h>

/* One production direct Bilibili operation. Do not run against a Rust worker
 * assigned the same queue. No HTTP request input or transport injection. */
bool vr_bilibili_native_tick(vr_db_pool *,const vr_config *,const atomic_bool *,bool *worked,vr_error *);
bool vr_bili_subtitle_native_tick(vr_db_pool *,const vr_config *,const atomic_bool *,bool *worked,vr_error *);
bool vr_bili_p2_native_tick(vr_db_pool *,const vr_config *,const atomic_bool *,bool *worked,vr_error *);
#endif
