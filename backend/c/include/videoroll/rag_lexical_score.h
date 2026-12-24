#ifndef VR_RAG_LEXICAL_SCORE_H
#define VR_RAG_LEXICAL_SCORE_H
#include <stdbool.h>
#include <stddef.h>
#define VR_RAG_SCORE_MAX_INPUT (1024U*1024U)
#define VR_RAG_SCORE_MAX_KEYWORDS 1024U
typedef struct {const char *data;size_t length;} vr_rag_score_span;
typedef struct {
    double score;
    size_t query_tokens,document_tokens,hits;
    bool exact_substring;
} vr_rag_lexical_score_result;
/* Dormant native lexical score, not retrieval or vector fusion. String
 * keyword entries only (NULL,0 means non-string Value). Explicit UTF-8
 * lengths; empty query token set returns zero without inspecting document
 * or keywords. ICU Unicode data is the qualified support version;
 * unassigned codepoints and size/shape bounds are conservative holds. */
bool vr_rag_lexical_score(vr_rag_score_span query,vr_rag_score_span document,
    const vr_rag_score_span *keywords,size_t count,vr_rag_lexical_score_result *);
#endif
