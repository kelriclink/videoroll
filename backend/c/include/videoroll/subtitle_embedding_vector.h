#ifndef VIDEOROLL_SUBTITLE_EMBEDDING_VECTOR_H
#define VIDEOROLL_SUBTITLE_EMBEDDING_VECTOR_H

#include "videoroll/error.h"
#include <stdbool.h>

#define VR_EMBEDDING_VECTOR_MAX_DIMENSIONS 4096U
#define VR_EMBEDDING_RESPONSE_MAX_BYTES (1024U * 1024U)

typedef enum {
    VR_EMBEDDING_LOCAL,
    VR_EMBEDDING_OPENAI
} vr_embedding_response_kind;

typedef struct {
    float values[VR_EMBEDDING_VECTOR_MAX_DIMENSIONS];
    size_t count;
} vr_embedding_vector;

/* Inactive pure response parser only; no endpoint, runtime, provider or DB.
 * Caller must route validated settings to the correct provider. */
bool vr_subtitle_embedding_response(vr_embedding_response_kind kind,
                                     size_t expected_dimensions,
                                     const char *json, size_t json_length,
                                     vr_embedding_vector *out, vr_error *error);

/* Returns an owned, bounded pgvector-style literal in the original Rust
 * representation. The pure RAG variant also rejects all-zero vectors. */
bool vr_subtitle_embedding_vector_literal(const vr_embedding_vector *vector,
                                           char **literal, vr_error *error);
bool vr_subtitle_embedding_rag_literal(const vr_embedding_vector *vector,
                                       char **literal, vr_error *error);

#endif
