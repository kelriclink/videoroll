#include "videoroll/knowledge_original_search.h"
#include "videoroll/agent_verification.h"
#include "videoroll/rag_lexical_candidates.h"
#include "videoroll/management.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CORPUS " FROM translation_knowledge_items WHERE native_scope IS NULL AND status IN ('approved','auto_approved')" \
    " AND target_lang=$1 AND ($2='' OR domain='' OR domain=$2)"
#define MATCH_VECTOR CORPUS " AND embedding_model=$3 AND embedding IS NOT NULL AND vector_dims(embedding)=$4::int"
#define FIELDS "id,item_type,term,translation,title,content,description,domain"

void vr_original_search_clear(vr_original_search *out){
    for(size_t i=0;i<80;i++)vr_rag_original_hit_clear(&out->owned[i]);
    *out=(vr_original_search){0};
}
static bool project(vr_db_result *rows,vr_original_search *out,bool exact){
    size_t count=vr_db_result_rows(rows);
    if(count>(exact?50U:30U))return false;
    for(size_t i=0;i<count;++i){
        size_t at=out->exact+i;
        vr_rag_original_row row={.score=1.};
        vr_rag_original_span *fields[]={&row.item_type,&row.term,&row.translation,&row.title,&row.content,&row.description,&row.domain};
        const char *id=vr_db_result_value(rows,i,0,NULL);
        if(!id||!vr_agent_uuid_parse(id,strlen(id),row.id))return false;
        for(size_t j=0;j<7;++j){
            fields[j]->data=vr_db_result_value(rows,i,j+1,&fields[j]->length);
            if(!fields[j]->data)return false;
        }
        vr_rag_original_hit *hit=&out->owned[at];
        if(!vr_rag_original_project(&row,false,hit))return false;
        vr_rag_context_hit *item=&out->items[at];
        memcpy(item->id,row.id,sizeof(row.id));
        item->kind=(vr_rag_context_span){hit->kind.data,hit->kind.length};
        item->source_ref=(vr_rag_context_span){hit->source_ref.data,hit->source_ref.length};
        item->content=(vr_rag_context_span){hit->content.data,hit->content.length};
    }
    if(exact)out->exact=count;else out->vectors=count;
    return true;
}
static char *candidates(const char *sample){
    vr_rag_lexical_candidates words={0};
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *arr=d?yyjson_mut_arr(d):NULL;
    char *raw=NULL;
    if(!arr||!vr_rag_candidates_generate(sample,strlen(sample),&words))goto done;
    for(size_t i=0;i<words.count;++i)if(!yyjson_mut_arr_add_str(d,arr,words.values[i]))goto done;
    yyjson_mut_doc_set_root(d,arr);raw=yyjson_mut_write(d,0,NULL);
done:
    yyjson_mut_doc_free(d);vr_rag_candidates_clear(&words);return raw;
}
static bool scan(vr_db_pool *db,const char *const *args,vr_db_result **rows,vr_error *error){
    static const char sql[]="SELECT " FIELDS " FROM (SELECT " FIELDS ","
        " CASE WHEN vector_dims(embedding)=$4::int THEN GREATEST(0,1-(embedding <=> $5::vector)) END AS score"
        MATCH_VECTOR " AND vector_norm(embedding)>0) v WHERE score >= $6::float8 ORDER BY score DESC,id LIMIT $7::int";
    vr_db_transaction *tx=NULL;
    vr_db_result *cmd=NULL;
    if(!vr_db_transaction_begin(db,&tx,error))return false;
    bool ok=vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&cmd,error);
    vr_db_result_free(cmd);cmd=NULL;
    if(ok)ok=vr_db_transaction_query(tx,"SET LOCAL statement_timeout='15s'",0,NULL,&cmd,error);
    vr_db_result_free(cmd);
    if(ok)ok=vr_db_transaction_query(tx,sql,7,args,rows,error);
    return vr_db_transaction_rollback_checked(tx)&&ok;
}

bool vr_original_search_run(vr_db_pool *db,yyjson_val *settings,const char *target,const char *sample,
    size_t top,bool blocking,vr_original_search *out,bool *db_failed,vr_error *error){
    const char *raw=yyjson_get_str(yyjson_obj_get(settings,"rag_domain"));
    if(!raw)raw="";
    size_t start,n;
    if(!vr_management_trim_unicode_space(raw,strlen(raw),&start,&n)||n>4096||top<1||top>30)return false;
    char domain[4097],limit[16],dim[16],score[48];
    memcpy(domain,raw+start,n);domain[n]=0;
    if(!target||!*target)target="zh";
    snprintf(limit,sizeof(limit),"%zu",top>12?50:top*4);
    yyjson_val *threshold=yyjson_obj_get(settings,"rag_min_score");
    double minimum=yyjson_is_num(threshold)?yyjson_get_num(threshold):0.68;
    snprintf(score,sizeof(score),"%.17g",minimum<0?0:minimum>1?1:minimum);
    char *terms=candidates(sample),*literal=NULL;
    vr_db_result *rows=NULL;
    vr_embedding_execution_snapshot *model=NULL;
    vr_embedding_vector vector={0};
    bool ok=false;
    if(!terms)goto done;
    if(strcmp(terms,"[]")){
        if(!vr_db_query_params(db,"SELECT " FIELDS CORPUS " AND item_type='term'"
            " AND normalized_term IN (SELECT jsonb_array_elements_text($3::jsonb))"
            " ORDER BY confidence DESC,updated_at DESC,id LIMIT $4::int",4,
            (const char *const[]){target,domain,terms,limit},&rows,error))goto database;
        if(!project(rows,out,true))goto done;
        vr_db_result_free(rows);rows=NULL;
    }
    if(!vr_embedding_execution_open(settings,getenv("SUBTITLE_RAG_EMBEDDING_API_KEY"),&model,error))goto unavailable;
    snprintf(dim,sizeof(dim),"%zu",vr_embedding_execution_dimensions(model));
    snprintf(limit,sizeof(limit),"%zu",top);
    const char *args[]={target,domain,vr_embedding_execution_model_key(model),dim,NULL,score,limit};
    if(!vr_db_query_params(db,"SELECT 1" MATCH_VECTOR " LIMIT 1",4,args,&rows,error))goto database;
    if(!vr_db_result_rows(rows)){ok=true;goto done;}
    vr_db_result_free(rows);rows=NULL;
    atomic_bool cancel=false;
    if(vr_embedding_execution_run(model,sample,strlen(sample),vr_knowledge_term_now_ms()+90000,&cancel,&vector,error)!=VR_EMBED_EXEC_OK)
        goto unavailable;
    bool zero=true;
    for(size_t i=0;i<vector.count;++i)if(vector.values[i]!=0){zero=false;break;}
    if(zero){vr_error_set(error,VR_ERROR_UNAVAILABLE,"RAG query returned zero vector");goto unavailable;}
    if(!vr_subtitle_embedding_vector_literal(&vector,&literal,error))goto done;
    args[4]=literal;
    if(!scan(db,args,&rows,error))goto database;
    ok=project(rows,out,false);goto done;
unavailable:
    if(!blocking){
        fprintf(stderr,"original RAG embedding unavailable; retaining exact approved terms\n");
        vr_error_clear(error);ok=true;
    }
    goto done;
database:
    *db_failed=true;
done:
    vr_db_result_free(rows);free(terms);free(literal);vr_embedding_execution_close(model);return ok;
}
