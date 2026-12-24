#ifndef VR_RAG_ORIGINAL_HIT_FIXTURE_H
#define VR_RAG_ORIGINAL_HIT_FIXTURE_H

#include <stdbool.h>
#include <stddef.h>

#define VR_RAG_ORIGINAL_ROW_LIMIT (1024U * 1024U)

typedef struct { const char *data; size_t length; } vr_rag_original_span;
typedef struct {
    unsigned char id[16];
    vr_rag_original_span item_type, term, translation, title, content, description, domain;
    double score;
} vr_rag_original_row;
typedef struct {
    unsigned char id[16];
    vr_rag_original_span kind, title, source_ref, content, scope, key;
    double score;
    char *owned_content, *owned_key;
} vr_rag_original_hit;

/* Dormant typed synthetic Row::hit. Input spans are valid UTF-8, including
 * embedded NUL, and collectively bounded. No lookup, SQL, model, selection
 * or live route. Raw title borrows the input row; content and optional
 * reviewed identity key are owned by the result. Initialize result to zero,
 * clear before reuse. Holds do not return partial output. */
bool vr_rag_original_project(const vr_rag_original_row *, bool reviewed,
                             vr_rag_original_hit *);
void vr_rag_original_hit_clear(vr_rag_original_hit *);

/* Original normalize on an explicitly qualified scalar subset (ASCII,
 * Latin-1, dotted/dotless I, combining accents, Greek, basic CJK, Rust
 * whitespace, selected punctuation/fullwidth/emoji). Claims only the
 * domain exercised by the strict source-extracted differential oracle.
 * Nonqualified input holds; caller receives owned NUL-terminated bytes
 * and their independent length, including internal NUL if present. */
bool vr_rag_original_normalize(vr_rag_original_span, char **, size_t *);

#endif
