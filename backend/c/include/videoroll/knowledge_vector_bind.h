#ifndef VR_KNOWLEDGE_VECTOR_BIND_H
#define VR_KNOWLEDGE_VECTOR_BIND_H
#include "videoroll/subtitle_embedding_text.h"
#include "videoroll/subtitle_embedding_vector.h"
#include <stdbool.h>
#include <stddef.h>
typedef enum {VR_KNOWLEDGE_VECTOR_RETURNED,VR_KNOWLEDGE_VECTOR_UNAVAILABLE} vr_knowledge_vector_outcome;
typedef struct {
    /* Qualified fictitious typed Upsert and loaded setting projection. */
    bool validated,load_qualified;
    vr_embedding_text_fields fields;
    const vr_embedding_text_span *aliases;size_t alias_count;
    vr_embedding_text_span provider,model;
    size_t expected_dimensions;
    vr_knowledge_vector_outcome outcome;
    /* Already accepted synthetic binary32 vector, not raw response/IPC. */
    const vr_embedding_vector *vector;
} vr_knowledge_vector_input;
typedef struct {
    bool ready;
    unsigned status; /* 0 internal bind-ready or hold; not HTTP. */
    const char *detail;
    char *literal; /* NULL means no vector */
    char *model; /* owned empty string if no vector */
    char hash[65]; /* empty if no vector */
} vr_knowledge_vector_bind_result;
/* Synthetic calculation of original pre-transaction bind tuple only. No
 * actual config/model/credential, provider, paths, DB, SQL, or live receipt. */
vr_knowledge_vector_bind_result vr_knowledge_vector_bind(const vr_knowledge_vector_input *);
void vr_knowledge_vector_bind_clear(vr_knowledge_vector_bind_result *);
#endif
