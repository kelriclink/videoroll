#include "rag_subtitle.h"
#include "videoroll/agent_verification.h"
#include "videoroll/rag_lexical_score.h"
#include "videoroll/rag_synthetic_rank.h"

#include <stdlib.h>
#include <string.h>

/* Admission and execution use the same snapshot. No embedding, tools, original
 * corpus, Index or unrecognized switches may silently degrade to lexical. */
bool vr_rag_subtitle_supported(yyjson_val *settings,yyjson_val *rag,bool openai){
    yyjson_val *legacy=yyjson_obj_get(settings,"rag_enabled"),*enabled=yyjson_obj_get(rag,"enabled");
    if(!yyjson_is_obj(settings)||!yyjson_is_obj(rag)||(legacy&&!yyjson_is_false(legacy)))return false;
    if(!enabled||yyjson_is_false(enabled))return true;
    if(!openai||!yyjson_is_true(enabled))return false;
    size_t i,n;
    yyjson_val *key,*v;
    yyjson_obj_foreach(rag,i,n,key,v){
        const char *k=yyjson_get_str(key);
        if(!strcmp(k,"enabled"))continue;
        if(!strcmp(k,"collection")){
            const char *s=yyjson_get_str(v);
            if(!s||!*s||strlen(s)>96||strspn(s,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")!=strlen(s))return false;
        }else if(!strcmp(k,"max_items")||!strcmp(k,"max_context_chars")||
                 !strcmp(k,"max_research_steps")||!strcmp(k,"max_web_searches")){
            if(!yyjson_is_uint(v))return false;
        }else if(!strcmp(k,"research_provider_id")||!strcmp(k,"research_model_id")||
                 !strcmp(k,"web_search_endpoint")||!strcmp(k,"web_search_api_key")){
            if(!yyjson_is_null(v)&&!yyjson_is_str(v))return false;
        }else if(!strcmp(k,"research_blocking")){
            if(!yyjson_is_bool(v))return false;
        }else if(!strcmp(k,"use_embedding")||!strcmp(k,"research_enabled")||
                 !strcmp(k,"wiki_enabled")||!strcmp(k,"page_text_enabled")||!strcmp(k,"learn_pending")){
            if(!yyjson_is_false(v))return false;
        }else return false;
    }
    return true;
}

/* Project only scoring data and prompt fields. Keep oversized rows visible as
 * invalid rather than skipping them or letting libpq buffer arbitrary blobs. */
static const char search_sql[]=
    "SELECT id::text,CASE WHEN kind IN ('term','passage','research')"
    " AND (source_ref IS NULL OR octet_length(source_ref)<=2048) THEN kind END,"
    " CASE WHEN octet_length(source_ref)<=2048 THEN source_ref END,"
    " CASE WHEN octet_length(content) BETWEEN 1 AND 20000 THEN content END,"
    " CASE WHEN octet_length(title)<=500 THEN title END,"
    " CASE WHEN octet_length(keywords::text)<=20000 THEN keywords::text END,confidence::text"
    " FROM vr2_knowledge_items WHERE collection=$1 AND (scope='global' OR (scope='task' AND task_id=$2::uuid))"
    " AND (retain_until IS NULL OR retain_until>now()) ORDER BY updated_at DESC LIMIT 1500";

static bool score(const vr_db_result *r,size_t i,vr_rag_score_span query,vr_rag_rank_row *row){
    const char *kind=vr_db_result_value(r,i,1,NULL),*content=vr_db_result_value(r,i,3,NULL);
    const char *title=vr_db_result_value(r,i,4,NULL),*raw=vr_db_result_value(r,i,5,NULL);
    const char *confidence=vr_db_result_value(r,i,6,NULL);
    if(!kind||!content||!title||!raw||!confidence)return false;
    char *end=NULL;
    row->confidence=strtof(confidence,&end);
    if(end==confidence||*end)return false;
    row->term=!strcmp(kind,"term");
    char document[20501];
    size_t t=strlen(title),c=strlen(content);
    if(t>500||c>20000)return false;
    memcpy(document,title,t);document[t]='\n';memcpy(document+t+1,content,c);
    yyjson_doc *doc=yyjson_read(raw,strlen(raw),0);
    yyjson_val *list=yyjson_doc_get_root(doc),*item;
    vr_rag_score_span words[30];
    bool ok=false;
    if(!doc||yyjson_arr_size(list)>30)goto done;
    /* Stored keywords are JSON values, not the typed submission DTO. Match
     * rag::lexical: only direct string elements contribute tokens. Never
     * stringify nested metadata or discard matching title/content. */
    size_t used=0;
    if(yyjson_is_arr(list)){
        size_t j,n;
        yyjson_arr_foreach(list,j,n,item){
            if(!yyjson_is_str(item))continue;
            if(yyjson_get_len(item)>100)goto done;
            words[used++]=(vr_rag_score_span){yyjson_get_str(item),yyjson_get_len(item)};
        }
    }
    vr_rag_lexical_score_result result;
    ok=vr_rag_lexical_score(query,(vr_rag_score_span){document,t+1+c},words,used,&result);
    if(ok)row->lexical=result.score;
done:
    yyjson_doc_free(doc);return ok;
}

static vr_rag_context_span span(const char *s){return (vr_rag_context_span){s,s?strlen(s):0};}

static bool retrieve(vr_subtitle_execution *s,const char *collection,const vr_rag_context_settings *options,
    const vr_rag_context_span *cues,size_t count,vr_rag_score_span query,vr_rag_context_result *out,vr_error *error){
    vr_db_result *r=NULL;
    vr_rag_rank_row *rows=NULL;
    vr_rag_rank_result ranked;
    vr_rag_rank_query request={.has_limit=true,.limit=options->native_max_items};
    vr_rag_context_hit hits[VR_RAG_RANK_MAX_RESULTS]={0};
    bool ok=false;
    if(!vr_subtitle_guard(s,error))goto done;
    if(!vr_db_query_params(s->db,search_sql,2,(const char *const[]){collection,s->lease.task_id},&r,error)){
        s->db_failed=true;goto done;
    }
    size_t n=vr_db_result_rows(r);
    if(n>VR_RAG_RANK_MAX_ROWS||(n&&!(rows=calloc(n,sizeof(*rows)))))goto done;
    for(size_t i=0;i<n;i++){
        if((i%32==0&&!vr_subtitle_guard(s,error))||!score(r,i,query,&rows[i]))goto done;
    }
    if(vr_rag_synthetic_rank(&request,rows,n,&ranked)!=VR_RAG_RANK_OK)goto done;
    for(size_t j=0;j<ranked.count;j++){
        size_t i=ranked.items[j].index;
        const char *id=vr_db_result_value(r,i,0,NULL);
        if(!id||!vr_agent_uuid_parse(id,strlen(id),hits[j].id))goto done;
        hits[j].kind=span(vr_db_result_value(r,i,1,NULL));
        hits[j].source_ref=span(vr_db_result_value(r,i,2,NULL));
        hits[j].content=span(vr_db_result_value(r,i,3,NULL));
    }
    ok=vr_subtitle_guard(s,error)&&vr_rag_context_prepare(options,cues,count,(vr_rag_context_hits){0},
        (vr_rag_context_hits){0},(vr_rag_context_hits){hits,ranked.count},out);
done:
    free(rows);vr_db_result_free(r);return ok;
}

static size_t bounded(yyjson_val *rag,const char *name,size_t fallback,size_t min,size_t max){
    yyjson_val *value=yyjson_obj_get(rag,name);
    uint64_t n=value?yyjson_get_uint(value):fallback;
    return n<min?min:n>max?max:(size_t)n;
}

bool vr_rag_subtitle_prepare(vr_subtitle_execution *s,const vr_asr_overlap_cue *source,
    size_t count,bool openai,vr_rag_context_result *out,vr_error *error){
    *out=(vr_rag_context_result){0};
    yyjson_doc *doc=vr_subtitle_rag_snapshot(&s->profile);
    yyjson_val *rag=yyjson_doc_get_root(doc);
    vr_rag_context_span *cues=NULL;
    char *sample=NULL;
    size_t len=0;
    bool ok=false;
    if(!vr_rag_subtitle_supported(yyjson_doc_get_root(s->profile.translation_settings),rag,openai))goto done;
    if(!yyjson_is_true(yyjson_obj_get(rag,"enabled"))||!count){ok=true;goto done;}
    vr_rag_context_settings options={.native_enabled=true,.native_max_items=bounded(rag,"max_items",8,1,20),
        .max_context_chars=bounded(rag,"max_context_chars",3600,300,8000)};
    const char *collection=yyjson_get_str(yyjson_obj_get(rag,"collection"));
    if(count>VR_RAG_CONTEXT_CUE_LIMIT||!(cues=calloc(count,sizeof(*cues))))goto done;
    for(size_t i=0;i<count;i++)cues[i]=span(source[i].text);
    if(!vr_rag_sample_source(cues,count,&sample,&len))goto done;
    /* Rust samples 3000 scalars, then validates a separate 6000-byte search
     * limit. Only this known, non-blocking input error gets an empty fallback;
     * do not suppress lost leases, DB failures or unqualified corpus data. */
    if(len>6000){
        if(yyjson_is_true(yyjson_obj_get(rag,"research_blocking")))
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"subtitle RAG query exceeds 6000 bytes");
        else ok=true;
        goto done;
    }
    ok=!len||retrieve(s,collection?collection:"translation",&options,cues,count,(vr_rag_score_span){sample,len},out,error);
done:
    free(sample);free(cues);yyjson_doc_free(doc);
    if(!ok&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_UNAVAILABLE,"cannot prepare native subtitle RAG evidence");
    return ok;
}

bool vr_rag_subtitle_metadata(yyjson_mut_doc *d,yyjson_mut_val *o,const vr_rag_context_result *rag){
    static const char hex[]="0123456789abcdef";
    yyjson_mut_val *ids=yyjson_mut_obj_add_arr(d,o,"rag_evidence_ids");
    if(!ids||!yyjson_mut_obj_add_strcpy(d,o,"rag_digest",rag->digest))return false;
    for(size_t i=0;i<rag->evidence_count;i++){
        char id[37];size_t at=0;
        for(size_t j=0;j<16;j++){
            if(j==4||j==6||j==8||j==10)id[at++]='-';
            unsigned char byte=rag->evidence_ids[i][j];
            id[at++]=hex[byte>>4];id[at++]=hex[byte&15];
        }
        id[at]=0;
        if(!yyjson_mut_arr_add_strcpy(d,ids,id))return false;
    }
    return true;
}
