#ifndef VR_SUBTITLE_ASR_SEMANTIC_H
#define VR_SUBTITLE_ASR_SEMANTIC_H
#include <stdbool.h>
#include <stddef.h>
/* A single description is bounded. Grouping accepts a complete timeline. */
#define VR_SEMANTIC_MAX_WORDS 256U
#define VR_SEMANTIC_MAX_TIMELINE_WORDS 250000U
#define VR_SEMANTIC_MAX_WORD_BYTES 256U
#define VR_SEMANTIC_TEXT_CAP (VR_SEMANTIC_MAX_WORDS*(VR_SEMANTIC_MAX_WORD_BYTES+1U)+1U)
typedef struct {
    double start, end;
    const char *text;
    size_t bytes;
    bool has_probability;
    double probability;
} vr_semantic_word;
typedef struct { size_t lo, hi; } vr_semantic_span;
typedef struct {
    char text[VR_SEMANTIC_TEXT_CAP];
    size_t bytes, scalars, nonwhite;
    bool terminal, weak, has_confidence;
    double start, end, confidence;
} vr_semantic_description;
/* groups must have room for n spans. Words must be sorted by start time. */
bool vr_semantic_groups(const vr_semantic_word *words, size_t n, double hard, size_t max_chars,
                        vr_semantic_span *groups, size_t *count);
bool vr_semantic_describe(const vr_semantic_word *words, size_t n, vr_semantic_description *out);
#endif
