#ifndef VR_RAG_LEXICAL_CANDIDATES_H
#define VR_RAG_LEXICAL_CANDIDATES_H
#include <stdbool.h>
#include <stddef.h>
#define VR_RAG_CANDIDATE_LIMIT 600U
#define VR_RAG_CANDIDATE_INPUT_LIMIT (1024U*1024U)
typedef struct {
    size_t count;
    char *values[VR_RAG_CANDIDATE_LIMIT];
    size_t lengths[VR_RAG_CANDIDATE_LIMIT];
} vr_rag_lexical_candidates;
/* Dormant exact lexical candidate generation only, not a retrieval query
 * or generic Unicode normalization. Valid UTF-8 length-aware input.
 * Initialize output to zero; caller clears owned output before reuse. */
bool vr_rag_candidates_generate(const char *,size_t,vr_rag_lexical_candidates *);
void vr_rag_candidates_clear(vr_rag_lexical_candidates *);
#endif
