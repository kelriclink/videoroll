#ifndef VR_SUBTITLE_WORKER_MEMORY_H
#define VR_SUBTITLE_WORKER_MEMORY_H

#include "subtitle_external_ledger.h"
#include "videoroll/translation_batch.h"

/* Examples belong to the original source coordinates, even after splitting. */
yyjson_doc *vr_subtitle_memory_recall(vr_db_pool *db,const char *task,const char *lang,
    const char *domain,const vr_translation_rows *batch,size_t start,vr_error *error);
bool vr_subtitle_memory_store(vr_db_transaction *tx,const vr_subtitle_execution *s,vr_error *error);

#endif
