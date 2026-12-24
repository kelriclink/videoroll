#define _POSIX_C_SOURCE 200809L
#include "videoroll/rag_synthetic_rank.h"
#include "yyjson.h"
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static float typed_float(double value){
    if(value>(double)FLT_MAX)return INFINITY;
    if(value<-(double)FLT_MAX)return -INFINITY;
    return (float)value;
}
static bool model(yyjson_val *value,vr_rag_rank_model *out){
    *out=(vr_rag_rank_model){0};
    if(!value||yyjson_is_null(value))return true;
    if(!yyjson_is_str(value))return false;
    *out=(vr_rag_rank_model){yyjson_get_str(value),yyjson_get_len(value)};return true;
}
static bool query_fields(yyjson_val *root,vr_rag_rank_query *query,float data[VR_RAG_RANK_MAX_DIMENSIONS]){
    if(!yyjson_is_obj(root)||!model(yyjson_obj_get(root,"model"),&query->model))return false;
    yyjson_val *limit=yyjson_obj_get(root,"limit"),*vector=yyjson_obj_get(root,"vector");
    if(limit&&!yyjson_is_null(limit)){
        if(!yyjson_is_uint(limit)||yyjson_get_uint(limit)>SIZE_MAX)return false;
        query->has_limit=true;query->limit=(size_t)yyjson_get_uint(limit);
    }
    if(vector&&!yyjson_is_null(vector)){
        if(!yyjson_is_arr(vector))return false;
        query->has_vector=true;query->count=yyjson_arr_size(vector);
        query->vector=data;
        if(query->count>VR_RAG_RANK_MAX_DIMENSIONS)return true;
        for(size_t i=0;i<query->count;++i){
            yyjson_val *v=yyjson_arr_get(vector,i);
            if(!yyjson_is_num(v))return false;
            data[i]=typed_float(yyjson_get_num(v));
        }
    }
    return true;
}
static bool row_fields(yyjson_val *raw,vr_rag_rank_row *row,double **owned){
    yyjson_val *lexical=yyjson_obj_get(raw,"lexical"),*confidence=yyjson_obj_get(raw,"confidence"),
        *kind=yyjson_obj_get(raw,"kind"),*vector=yyjson_obj_get(raw,"vector");
    if(!yyjson_is_obj(raw)||!yyjson_is_num(lexical)||!yyjson_is_num(confidence)||
       !yyjson_is_str(kind)||!model(yyjson_obj_get(raw,"model"),&row->model))return false;
    row->lexical=yyjson_get_num(lexical);row->confidence=typed_float(yyjson_get_num(confidence));
    row->term=yyjson_get_len(kind)==4U&&!memcmp(yyjson_get_str(kind),"term",4U);
    if(yyjson_is_arr(vector)){
        row->count=yyjson_arr_size(vector);
        if(row->count<16U||row->count>VR_RAG_RANK_MAX_DIMENSIONS)return true;
        double *data=malloc(row->count*sizeof(*data));
        if(!data)return false;
        for(size_t i=0;i<row->count;++i){
            yyjson_val *v=yyjson_arr_get(vector,i);
            if(!yyjson_is_num(v)){free(data);return true;} /* original lexical fallback */
            data[i]=yyjson_get_num(v);
        }
        row->vector=data;*owned=data;
    }
    return true;
}
static const char *status_name(vr_rag_rank_status status){
    switch(status){
        case VR_RAG_RANK_OK:return "ok";
        case VR_RAG_RANK_INVALID_VECTOR:return "invalid_vector";
        case VR_RAG_RANK_ZERO_VECTOR:return "zero_vector";
        default:return "held";
    }
}
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t n;int rc=0;
    while((n=getline(&line,&cap,stdin))>=0){
        if(n>16LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *input=yyjson_read(line,(size_t)n,0);
        yyjson_val *root=input?yyjson_doc_get_root(input):NULL,*raw=yyjson_obj_get(root,"rows");
        vr_rag_rank_query query={0};float vector[VR_RAG_RANK_MAX_DIMENSIONS];
        size_t count=yyjson_is_arr(raw)?yyjson_arr_size(raw):0U;
        vr_rag_rank_row *rows=NULL;double **owned=NULL;
        vr_rag_rank_result ranking={0};vr_rag_rank_status code=VR_RAG_RANK_HELD;
        bool valid=query_fields(yyjson_obj_get(root,"query"),&query,vector)&&yyjson_is_arr(raw);
        if(valid){
            /* Validate query independently first: do not inspect rows on an
             * invalid vector, matching original request-before-DB ordering. */
            code=vr_rag_synthetic_rank(&query,NULL,0U,&ranking);
            if(code==VR_RAG_RANK_OK){
                if(count>VR_RAG_RANK_MAX_ROWS)valid=false;
                if(valid&&count){
                    rows=calloc(count,sizeof(*rows));owned=calloc(count,sizeof(*owned));
                    valid=rows&&owned;
                    for(size_t i=0;valid&&i<count;++i)valid=row_fields(yyjson_arr_get(raw,i),&rows[i],&owned[i]);
                }
                code=valid?vr_rag_synthetic_rank(&query,rows,count,&ranking):VR_RAG_RANK_HELD;
            }
        }
        yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *out=doc?yyjson_mut_obj(doc):NULL;
        valid=out&&yyjson_mut_obj_add_str(doc,out,"status",status_name(code));
        if(valid&&code==VR_RAG_RANK_OK){
            yyjson_mut_val *array=yyjson_mut_obj_add_arr(doc,out,"hits");valid=array!=NULL;
            for(size_t i=0;valid&&i<ranking.count;++i){
                yyjson_mut_val *hit=yyjson_mut_obj(doc);
                valid=hit&&yyjson_mut_obj_add_uint(doc,hit,"index",ranking.items[i].index)&&
                    yyjson_mut_obj_add_real(doc,hit,"score",ranking.items[i].score)&&yyjson_mut_arr_append(array,hit);
            }
        }
        if(valid)yyjson_mut_doc_set_root(doc,out);
        char *response=valid?yyjson_mut_write(doc,0,NULL):NULL;
        if(response)puts(response);else rc=2;
        if(owned)for(size_t i=0;i<count;++i)free(owned[i]);
        free(owned);free(rows);free(response);yyjson_mut_doc_free(doc);yyjson_doc_free(input);
        if(rc)break;
    }
    free(line);return rc;
}
