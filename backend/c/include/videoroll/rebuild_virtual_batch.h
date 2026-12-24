#ifndef VR_REBUILD_VIRTUAL_BATCH_H
#define VR_REBUILD_VIRTUAL_BATCH_H
#include "videoroll/knowledge_vector_bind.h"
#include <stdint.h>
typedef struct {
    vr_embedding_text_span id;
    vr_embedding_text_fields fields;
    const vr_embedding_text_span *aliases;size_t alias_count;
    vr_knowledge_vector_outcome outcome;
    const vr_embedding_vector *vector;
    /* Fictional transaction event outcomes, never actual database calls. */
    bool savepoint_ok,update_error,rollback_ok,release_ok;
    uint64_t affected;
} vr_rebuild_virtual_row;
typedef struct {
    bool selected_qualified,load_qualified,begin_ok,commit_ok;
    vr_embedding_text_span provider,model;
    size_t expected_dimensions;
    const vr_rebuild_virtual_row *rows;size_t row_count;
} vr_rebuild_virtual_input;
/* Allocated internal simulation result only. No actual transaction, SQL,
 * DB/config/provider, credentials/model/host/files/network or live receipt. */
char *vr_rebuild_virtual_batch(const vr_rebuild_virtual_input *);
#endif
