#ifndef VR_DICTIONARY_VECTOR_ROW_H
#define VR_DICTIONARY_VECTOR_ROW_H
#include "videoroll/knowledge_vector_bind.h"
#include <yyjson.h>
typedef struct {
    bool typed,entry_found,load_qualified;
    vr_embedding_text_span gate,entry_id,status,rag_domain,provider,model;
    bool confidence_present;
    double confidence;
    /* Already-materialized fictional Entry Value, not DB rows or raw JSON. */
    const yyjson_val *item;
    size_t expected_dimensions;
    vr_knowledge_vector_outcome outcome;
    const vr_embedding_vector *vector;
} vr_dictionary_vector_row_input;
typedef struct {bool ready;unsigned status;const char *detail;char *row;} vr_dictionary_vector_row_result;
/* Pure internal synthetic row bind parameters. No actual ID allocation,
 * DB/SQL/config/model/provider, credentials, network or live receipt. */
vr_dictionary_vector_row_result vr_dictionary_vector_row(const vr_dictionary_vector_row_input *);
#endif
