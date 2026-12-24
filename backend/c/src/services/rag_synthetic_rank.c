#include "videoroll/rag_synthetic_rank.h"
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool model_valid(vr_rag_rank_model model){
    return model.length<=VR_RAG_RANK_MAX_MODEL_BYTES&&(model.data||!model.length);
}
static bool same_model(vr_rag_rank_model a,vr_rag_rank_model b){
    if(!a.data||!b.data)return a.data==b.data;
    return a.length==b.length&&!memcmp(a.data,b.data,a.length);
}
static vr_rag_rank_status validate_query(const vr_rag_rank_query *query){
    if(!query->has_vector)return VR_RAG_RANK_OK;
    if(!query->vector||query->count<16U||query->count>VR_RAG_RANK_MAX_DIMENSIONS)
        return VR_RAG_RANK_INVALID_VECTOR;
    bool zero=true;
    for(size_t i=0;i<query->count;++i){
        float n=query->vector[i];
        if(!isfinite(n)||fabsf(n)>1000.0f)return VR_RAG_RANK_INVALID_VECTOR;
        if(fabsf(n)>FLT_EPSILON)zero=false;
    }
    return zero?VR_RAG_RANK_ZERO_VECTOR:VR_RAG_RANK_OK;
}
/* Source embedding_vec checks f64 range before converting document
 * components to f32. Then cosine accumulates f64 dot and squared norms
 * in input order. Invalid/unmatched document vectors are not row errors. */
static bool matching_cosine(const vr_rag_rank_query *query,const vr_rag_rank_row *row,double *out){
    if(!query->has_vector||!row->vector||row->count<16U||
       row->count>VR_RAG_RANK_MAX_DIMENSIONS||row->count!=query->count||
       !same_model(row->model,query->model))return false;
    double dot=0.0,aa=0.0,bb=0.0;
    for(size_t i=0;i<row->count;++i){
        double raw=row->vector[i];
        if(!isfinite(raw)||fabs(raw)>1000.0)return false;
        double a=(double)(float)raw,b=(double)query->vector[i];
        dot+=a*b;aa+=a*a;bb+=b*b;
    }
    if(aa<1e-20||bb<1e-20)return false;
    *out=fmin(1.0,fmax(-1.0,dot/(sqrt(aa)*sqrt(bb))));
    return true;
}
static int descending(const void *lhs,const void *rhs){
    const vr_rag_rank_hit *a=lhs,*b=rhs;
    if(a->score>b->score)return -1;
    if(a->score<b->score)return 1;
    /* All retained scores are finite positive. Original stable sort_by
     * retains fetch order on equal total_cmp; explicit index reproduces it. */
    return a->index<b->index?-1:a->index>b->index?1:0;
}
vr_rag_rank_status vr_rag_synthetic_rank(const vr_rag_rank_query *query,
        const vr_rag_rank_row *rows,size_t count,vr_rag_rank_result *out){
    if(!out)return VR_RAG_RANK_HELD;
    *out=(vr_rag_rank_result){0};
    if(!query)return VR_RAG_RANK_HELD;
    /* Original validates the typed request vector before inspecting rows. */
    vr_rag_rank_status status=validate_query(query);
    if(status!=VR_RAG_RANK_OK)return status;
    if(!model_valid(query->model)||count>VR_RAG_RANK_MAX_ROWS||(count&&!rows))
        return VR_RAG_RANK_HELD;
    vr_rag_rank_hit retained[VR_RAG_RANK_MAX_ROWS];
    size_t kept=0U;
    for(size_t i=0;i<count;++i){
        const vr_rag_rank_row *row=&rows[i];
        if(!model_valid(row->model)||!isfinite(row->lexical)||row->lexical<0.0||row->lexical>1.0||
           !isfinite(row->confidence)||row->confidence<0.0f||row->confidence>1.0f)
            return VR_RAG_RANK_HELD;
        double score=row->lexical,cosine;
        if(matching_cosine(query,row,&cosine))
            score=fmin(1.0,fmax(0.0,0.55*score+0.45*((cosine+1.0)/2.0)));
        if(row->term)score=fmin(1.0,score+0.08);
        score*=(double)row->confidence;
        if(score<0.04)continue;
        retained[kept++]=(vr_rag_rank_hit){i,score};
    }
    qsort(retained,kept,sizeof(retained[0]),descending);
    size_t limit=query->has_limit?query->limit:8U;
    if(limit<1U)limit=1U;
    if(limit>VR_RAG_RANK_MAX_RESULTS)limit=VR_RAG_RANK_MAX_RESULTS;
    if(kept>limit)kept=limit;
    memcpy(out->items,retained,kept*sizeof(retained[0]));out->count=kept;
    return VR_RAG_RANK_OK;
}
