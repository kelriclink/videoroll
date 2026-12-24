#ifndef VR_RAG_SYNTHETIC_RANK_H
#define VR_RAG_SYNTHETIC_RANK_H
#include <stddef.h>
#include <stdbool.h>

#define VR_RAG_RANK_MAX_ROWS 1500U
#define VR_RAG_RANK_MAX_DIMENSIONS 4096U
#define VR_RAG_RANK_MAX_RESULTS 20U
#define VR_RAG_RANK_MAX_MODEL_BYTES 4096U

typedef struct {const char *data;size_t length;} vr_rag_rank_model;
typedef struct {
    bool has_vector;const float *vector;size_t count;
    vr_rag_rank_model model; /* NULL,0 is None; non-NULL,0 is Some("") */
    bool has_limit;size_t limit;
} vr_rag_rank_query;
typedef struct {
    double lexical;float confidence;bool term;
    /* Stored JSON numeric values, before f32 cast. NULL means absent or
     * unqualified nonnumeric Value: original matching_emb falls back. */
    const double *vector;size_t count;vr_rag_rank_model model;
} vr_rag_rank_row;
typedef struct {size_t index;double score;} vr_rag_rank_hit;
typedef struct {size_t count;vr_rag_rank_hit items[VR_RAG_RANK_MAX_RESULTS];} vr_rag_rank_result;
typedef enum {
    VR_RAG_RANK_OK,VR_RAG_RANK_INVALID_VECTOR,VR_RAG_RANK_ZERO_VECTOR,VR_RAG_RANK_HELD
} vr_rag_rank_status;
/* Dormant pure synthetic post-fetch math. Caller-supplied lexical scores
 * and fixed vectors only; no vector generation, model, corpus, DB or
 * SearchHit content. Finite lexical/confidence [0,1] and model length
 * are qualified inputs; holds leave no partial ranking. */
vr_rag_rank_status vr_rag_synthetic_rank(const vr_rag_rank_query *,
    const vr_rag_rank_row *,size_t,vr_rag_rank_result *);
#endif
