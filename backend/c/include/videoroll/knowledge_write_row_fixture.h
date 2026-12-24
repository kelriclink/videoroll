#ifndef VR_KNOWLEDGE_WRITE_ROW_FIXTURE_H
#define VR_KNOWLEDGE_WRITE_ROW_FIXTURE_H

#include <stdbool.h>
#include <stddef.h>
#include "yyjson.h"

#define VR_KNOWLEDGE_WRITE_ROW_BYTES (1024U*1024U)
#define VR_KNOWLEDGE_WRITE_ROW_ALIASES 1024U

typedef struct {const char *data;size_t length;} vr_knowledge_write_span;
typedef struct {
    vr_knowledge_write_span kind,target_lang,term,translation,domain,title,content,description,status,created_by;
    const vr_knowledge_write_span *aliases;
    size_t alias_count;
    const yyjson_val *sources; /* already projected synthetic Vec<Value> */
    double confidence;
    bool virtual_existing;
    vr_knowledge_write_span literal,model,hash; /* nullable literal, inert markers only */
} vr_knowledge_write_row_input;

/* Dormant post-embedding generic Upsert bind data/virtual branch only.
 * Inputs are synthetic, already typed and bounded. Source objects must
 * qualify as the original validates before filtering. Storage aliases are
 * trimmed, not reused for embedding. Vector/model/hash are supplied fixed
 * fictional markers, never generated or interpreted as vectors or SQL.
 * Result is internal bind data and virtual retention diagnostics, no real
 * lookup, ID allocation, DB, config/credentials, persistence or live route.
 * NUL/unsupported normalization or source Value shapes conservatively hold.
 * Caller owns the returned document; failures leave output NULL. */
bool vr_knowledge_write_row(const vr_knowledge_write_row_input *,yyjson_mut_doc **);

#endif
