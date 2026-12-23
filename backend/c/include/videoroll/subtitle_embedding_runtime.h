#ifndef VIDEOROLL_SUBTITLE_EMBEDDING_RUNTIME_H
#define VIDEOROLL_SUBTITLE_EMBEDDING_RUNTIME_H
#include "videoroll/db.h"
/* Read-only PostgreSQL/pgvector diagnostic. No model inference or remote I/O. */
bool vr_subtitle_embedding_runtime_read(vr_db_pool *db,char **response,vr_error *error);
#endif
