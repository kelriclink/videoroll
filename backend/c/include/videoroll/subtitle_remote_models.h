#ifndef VIDEOROLL_SUBTITLE_REMOTE_MODELS_H
#define VIDEOROLL_SUBTITLE_REMOTE_MODELS_H
#include "videoroll/db.h"
#include <stdatomic.h>
#include <pthread.h>
/* Production: read-only saved provider/URL admission only; no network or
 * credential decoding. Optional isolated-test build has literal loopback mock. */
int vr_subtitle_remote_models_read(vr_db_pool *db,pthread_mutex_t *lane,const char *id,const atomic_bool *cancel,char **response,vr_error *error);
#endif
