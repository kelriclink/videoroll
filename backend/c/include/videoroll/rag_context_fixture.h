#ifndef VR_RAG_CONTEXT_FIXTURE_H
#define VR_RAG_CONTEXT_FIXTURE_H
#include <stdbool.h>
#include <stddef.h>
#define VR_RAG_CONTEXT_CUE_LIMIT 100000U
#define VR_RAG_CONTEXT_HIT_LIMIT 256U
#define VR_RAG_CONTEXT_MAX_INPUT (1024U*1024U)
typedef struct {const char *data;size_t length;} vr_rag_context_span;
typedef struct {
    unsigned char id[16];
    vr_rag_context_span kind,source_ref,content; /* source_ref NULL,0 is None */
} vr_rag_context_hit;
typedef struct {const vr_rag_context_hit *items;size_t count;} vr_rag_context_hits;
typedef struct {
    bool original_enabled,native_enabled;
    size_t original_top_k,native_max_items,max_context_chars;
} vr_rag_context_settings;
typedef struct {
    char *sample,*prompt;size_t sample_length,prompt_length;
    char digest[65];
    unsigned char evidence_ids[30][16];size_t evidence_count;
} vr_rag_context_result;
/* Dormant pure context assembled from already projected synthetic data,
 * never retrieval or dispatch. Input spans are valid UTF-8 incl NUL.
 * Sample is included for local fixture evidence, not the Rust DTO. */
bool vr_rag_sample_source(const vr_rag_context_span *,size_t,char **,size_t *);
bool vr_rag_context_prepare(const vr_rag_context_settings *,const vr_rag_context_span *,size_t,
    vr_rag_context_hits exact,vr_rag_context_hits vector,vr_rag_context_hits native,
    vr_rag_context_result *);
void vr_rag_context_clear(vr_rag_context_result *);
#endif
