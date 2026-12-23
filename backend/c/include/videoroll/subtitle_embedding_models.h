#ifndef VIDEOROLL_SUBTITLE_EMBEDDING_MODELS_H
#define VIDEOROLL_SUBTITLE_EMBEDDING_MODELS_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Read only server-configured root. No user-supplied path, mkdir, or delete. */
int vr_subtitle_embedding_models_read(vr_db_pool *db,const atomic_bool *cancelled,
                                       char **response,vr_error *error);
#endif
