#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_knowledge_execution.h"
#include "videoroll/embedding_snapshot_execution.h"
#include "videoroll/subtitle_embedding_text.h"
#include "videoroll/subtitle_knowledge_validate.h"
#include "videoroll/crypto.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static inline int held(vr_error *e){
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"knowledge embedding writes are not qualified");return 501;
}
#if defined(VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES) && VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
static bool gate(void){
    const char *s=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    return s&&(!strcmp(s,"1")||!strcmp(s,"true"));
}
static bool alive(const atomic_bool *cancel,int64_t deadline){
    return vr_knowledge_term_active(cancel,deadline);
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
static bool uuid(const char *s){
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;++i){char c=s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }return true;
}
/* Prove whole stored Value before projecting only the fields load_db uses.
 * No unrelated stored settings or catalog credentials leave PostgreSQL. */
#define PROOF(v) "CASE WHEN octet_length(" v "::text)>2097152 THEN 'bounded' " \
    "WHEN jsonb_path_exists(" v ",'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') " \
    "OR jsonb_path_exists(" v ",'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 'invalid' " \
    "WHEN jsonb_path_exists(" v ",'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 'bounded' ELSE 'ok' END"
/* Reserve one statement timeout for persistence, not three complete
 * provider timeouts for every remaining row of a batch. */
#define SQL_RESERVE_MS 5000
static int persist(vr_db_pool *db,const vr_knowledge_term_row *row,vr_knowledge_term_policy policy,
                   vr_embedding_execution_snapshot *config,const char *text,size_t n,const char hash[65],
                   const atomic_bool *cancel,int64_t deadline,char id[37],vr_knowledge_effects *effects,vr_error *e){
    if(!alive(cancel,deadline)||effects->uncertain)return 503;
    vr_embedding_vector vector={0};const vr_embedding_vector *v=NULL;const char *model="",*bind_hash="";
    if(n){
        if(!alive(cancel,deadline-SQL_RESERVE_MS))return 503;
        vr_embed_exec_outcome result=vr_embedding_execution_run(config,text,n,deadline-SQL_RESERVE_MS,cancel,&vector,e);
        if(result==VR_EMBED_EXEC_DEADLINE)return 503;
        if(result!=VR_EMBED_EXEC_OK&&!strcmp(vr_embedding_execution_provider(config),"local"))effects->uncertain=true;
        if(result==VR_EMBED_EXEC_HELD||effects->uncertain)return 501;
        if(result==VR_EMBED_EXEC_OK){v=&vector;model=vr_embedding_execution_model_key(config);bind_hash=hash;}
        else if(strcmp(row->kind,"term")||strcmp(vr_embedding_execution_provider(config),"openai"))return 502;
        /* Original openai term fallback: previous vector/model/hash remain;
         * no fabricated model key or hash on a failed embed. */
    }
    if(!alive(cancel,deadline))return 503;
    vr_db_transaction *tx=NULL;
    if(!vr_db_transaction_begin(db,&tx,e))return 500;
    int rc=500;
    if(!command(tx,"SET LOCAL statement_timeout='5000ms'",e))goto done;
    rc=vr_knowledge_item_write_embedding(tx,row,policy,v,model,bind_hash,cancel,deadline,id,e);
    if(rc!=200)goto done;
    if(!alive(cancel,deadline)){rc=503;goto done;}
    bool committed=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!committed){effects->uncertain=true;rc=500;goto done;}
    ++effects->commits;return 200;
done:if(tx&&!vr_db_transaction_rollback_checked(tx))effects->uncertain=true;
    id[0]=0;return rc;
}
static vr_embedding_text_span span(const char *s){return (vr_embedding_text_span){s,s?strlen(s):0U};}
static bool text_from(const vr_embedding_text_fields *fields,yyjson_val *aliases,
    vr_embedding_alias_policy policy,char **text,size_t *n,char hash[65]){
    size_t count=yyjson_is_arr(aliases)?yyjson_arr_size(aliases):0U;
    if(count>VR_EMBEDDING_TEXT_MAX_ALIASES)return false;
    vr_embedding_text_span *spans=count?calloc(count,sizeof(*spans)):NULL;
    if(count&&!spans)return false;
    if(count){yyjson_val *v;size_t i,len;
        yyjson_arr_foreach(aliases,i,len,v)if(yyjson_is_str(v))
            spans[i]=(vr_embedding_text_span){yyjson_get_str(v),yyjson_get_len(v)};
    }
    bool ok=vr_subtitle_embedding_text(fields,spans,count,policy,text,n,hash);free(spans);return ok;
}
static const char *embed_error(const vr_error *e,char out[384]){
    /* Only the shared embedding adapter's static/numeric errors reach here;
     * never copy arbitrary DB errors or a provider response body. */
    if(!e||!e->message[0])return "stage is not available: embedding request failed";
    const char *prefix=e->code==VR_ERROR_INVALID_ARGUMENT?"invalid input: ":"stage is not available: ";
    (void)snprintf(out,384U,"%s%s",prefix,e->message);return out;
}
static bool row_error(yyjson_mut_doc *d,yyjson_mut_val *errors,size_t cap,
                      const char *key,const char *value,const char *detail){
    if(yyjson_mut_arr_size(errors)>=cap)return true;
    yyjson_mut_val *obj=yyjson_mut_obj(d);
    return obj&&yyjson_mut_obj_add_strcpy(d,obj,key,value)&&
        yyjson_mut_obj_add_strcpy(d,obj,"error",detail)&&yyjson_mut_arr_append(errors,obj);
}
#endif

int vr_knowledge_item_execute(vr_db_pool *db,const char *body,size_t length,
    const vr_diagnostic_route_owner *owner,pthread_mutex_t *lane,vr_knowledge_effects *effects,
    const atomic_bool *cancel,int64_t deadline,char id[37],const char **detail,vr_error *e){
    if(!id||id[0]||!detail||!e||!effects||effects->uncertain)return 500;
    *detail="knowledge embedding writes are not qualified";
#if !defined(VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES) || VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES != 1 || \
    !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)db;(void)body;(void)length;(void)owner;(void)lane;(void)effects;(void)cancel;(void)deadline;return held(e);
#else
    if(!effects||effects->uncertain||!vr_knowledge_snapshot_owner(owner,db,lane))return 501;
    if(!db||!alive(cancel,deadline))return 503;
    vr_knowledge_term_row row={0};vr_embedding_execution_snapshot *cfg=NULL;
    int rc=vr_knowledge_item_prepare_embedding(body,length,&row,detail,e);
    if(rc!=200)goto done;
    /* The shared typed extractor checks the original write gate after
     * decoding, before business validation. Recheck before any settings
     * read/provider access, even if future caller changes admission. */
    if(!gate()){rc=409;*detail="conflict: V1 knowledge writes disabled";goto done;}
    rc=vr_knowledge_snapshot_load(owner,db,lane,deadline,cancel,&cfg,&effects->uncertain,e);
    if(rc!=200){*detail="knowledge embedding settings unavailable";goto done;}
    rc=persist(db,&row,VR_KNOWLEDGE_TERM_ADVISORY_DEDUPE,cfg,row.embedding_text,
        row.embedding_text_length,row.embedding_text_hash,cancel,deadline,id,effects,e);
    *detail=rc==200?NULL:rc==501?"knowledge embedding execution held":
        rc==502?"upstream temporarily unavailable":rc==503?"knowledge write interrupted":"knowledge write failed";
done:vr_embedding_execution_close(cfg);vr_knowledge_term_row_clear(&row);return rc;
#endif
}
int vr_knowledge_import_execute_rows(vr_db_pool *db,const char *format,yyjson_val *rows,
    const char *lang,size_t lang_n,const char *domain,size_t domain_n,
    const vr_diagnostic_route_owner *owner,pthread_mutex_t *lane,vr_knowledge_effects *effects,
    const atomic_bool *cancel,int64_t deadline,yyjson_mut_doc **response,vr_error *e){
    if(!response||*response||!e||!effects||effects->uncertain)return 500;
#if !defined(VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES) || VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES != 1 || \
    !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)db;(void)format;(void)rows;(void)lang;(void)lang_n;(void)domain;(void)domain_n;
    (void)owner;(void)lane;(void)effects;(void)cancel;(void)deadline;return held(e);
#else
    if(!effects||effects->uncertain||!vr_knowledge_snapshot_owner(owner,db,lane))return 501;
    if(!gate())return 409;
    if(!db||!format||!yyjson_is_arr(rows)||!lang||!domain)return 400;
    size_t total=yyjson_arr_size(rows);yyjson_val *shape;size_t si,sn;
    yyjson_arr_foreach(rows,si,sn,shape)if(!yyjson_is_obj(shape))return 501;
    if(strcmp(format,"json")&&strcmp(format,"csv")&&strcmp(format,"srt"))return 400;
    if(total>2000U)return 400; /* original MAX_ROWS */
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=d?yyjson_mut_obj(d):NULL;
    yyjson_mut_val *ids=obj?yyjson_mut_obj_add_arr(d,obj,"ids"):NULL,*errors=obj?yyjson_mut_obj_add_arr(d,obj,"errors"):NULL;
    size_t imported=0,failed=0,skipped=0;int rc=500;
    if(!ids||!errors)goto done;
    yyjson_val *row;size_t i,n;
    yyjson_arr_foreach(rows,i,n,row){
        if(!alive(cancel,deadline)){rc=503;goto done;}
        size_t bytes=0;char *json=yyjson_val_write(row,0,&bytes);
        if(!json)goto done;
        char *prepared=NULL;const char *detail=NULL;
        int code=vr_knowledge_import_prepare_row(json,bytes,lang,lang_n,domain,domain_n,cancel,&prepared,&detail);
        free(json);
        if(code==204){++skipped;free(prepared);continue;}
        if(code==501||code==503||code>=500){free(prepared);rc=code;goto done;}
        char id[37]={0};
        if(code==200&&prepared)
            code=vr_knowledge_item_execute(db,prepared,strlen(prepared),owner,lane,effects,cancel,deadline,id,&detail,e);
        free(prepared);
        if(effects->uncertain){rc=503;goto done;}
        if(code==501||code==503){rc=code;goto done;} /* no fabricated aggregate success on hold */
        if(code==200&&uuid(id)){
            if(!yyjson_mut_arr_append(ids,yyjson_mut_strcpy(d,id)))goto done;
            ++imported;
        }else{
            char index[32];(void)snprintf(index,sizeof(index),"%zu",i+1U);++failed;
            char message[384];
            if(code==502)detail=embed_error(e,message);
            if(!row_error(d,errors,50U,"row",index,code==200?"knowledge upsert missing id":detail?detail:"knowledge upsert failed"))goto done;
        }
    }
    if(!yyjson_mut_obj_add_strcpy(d,obj,"format",format)||!yyjson_mut_obj_add_uint(d,obj,"parsed",total)||
       !yyjson_mut_obj_add_uint(d,obj,"imported",imported)||!yyjson_mut_obj_add_uint(d,obj,"failed",failed)||
       !yyjson_mut_obj_add_uint(d,obj,"skipped",skipped))goto done;
    yyjson_mut_doc_set_root(d,obj);*response=d;return 200;
done:yyjson_mut_doc_free(d);return rc;
#endif
}
int vr_knowledge_rebuild_execute(vr_db_pool *db,const char *item_type,const char *status,int64_t limit,
    const vr_diagnostic_route_owner *owner,pthread_mutex_t *lane,vr_knowledge_effects *effects,
    const atomic_bool *cancel,int64_t deadline,yyjson_mut_doc **response,vr_error *e){
    if(!response||*response||!e||!effects||effects->uncertain)return 500;
#if !defined(VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES) || VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES != 1 || \
    !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)db;(void)item_type;(void)status;(void)limit;(void)owner;(void)lane;(void)effects;(void)cancel;(void)deadline;return held(e);
#else
    if(!effects||effects->uncertain||!vr_knowledge_snapshot_owner(owner,db,lane))return 501;
    if(!gate())return 409;
    if(!db||(item_type&&strcmp(item_type,"term")&&strcmp(item_type,"document"))||limit<1||limit>10000)return 400;
    if(!alive(cancel,deadline))return 503;
    vr_embedding_execution_snapshot *cfg=NULL;vr_db_result *rows=NULL;vr_db_transaction *tx=NULL;
    yyjson_mut_doc *d=NULL;yyjson_mut_val *obj=NULL,*errors=NULL;
    int rc=vr_knowledge_snapshot_load(owner,db,lane,deadline,cancel,&cfg,&effects->uncertain,e);if(rc!=200)goto done;
    rc=500;char limit_text[32];(void)snprintf(limit_text,sizeof(limit_text),"%lld",(long long)limit);
    /* Preserve exact original ordering; bounded all-row materialization
     * rejects rather than truncates. No transaction exists during SELECT. */
    static const char sql[]=
        "WITH selected AS MATERIALIZED (SELECT id,item_type,term,translation,domain,aliases,title,content,description,"
        "last_verified_at,created_at FROM translation_knowledge_items "
        "WHERE ($1::text IS NULL OR item_type=$1) AND ($2::text IS NULL OR status=$2) "
        "ORDER BY CASE WHEN last_verified_at IS NULL THEN 0 ELSE 1 END,last_verified_at ASC,created_at ASC,id ASC LIMIT $3::integer),"
        "proof AS (SELECT coalesce(sum(octet_length(row_to_json(selected)::text)),0)<=33554432 "
        "AND coalesce(bool_and((" PROOF("aliases") ")='ok'),true) AS ok FROM selected)"
        " SELECT id::text,item_type,term,translation,domain,aliases::text,title,content,description FROM selected,proof WHERE proof.ok"
        " ORDER BY CASE WHEN last_verified_at IS NULL THEN 0 ELSE 1 END,last_verified_at ASC,created_at ASC,id ASC";
    /* The proof must distinguish over-budget from an empty selection. */
    static const char count_sql[]=
        "WITH selected AS MATERIALIZED (SELECT id,item_type,term,translation,domain,aliases,title,content,description,last_verified_at,created_at "
        "FROM translation_knowledge_items WHERE ($1::text IS NULL OR item_type=$1) AND ($2::text IS NULL OR status=$2) "
        "ORDER BY CASE WHEN last_verified_at IS NULL THEN 0 ELSE 1 END,last_verified_at ASC,created_at ASC,id ASC LIMIT $3::integer)"
        " SELECT count(*)::text,coalesce(sum(octet_length(row_to_json(selected)::text)),0)<=33554432 "
        "AND coalesce(bool_and((" PROOF("aliases") ")='ok'),true) FROM selected";
    const char *params[]={item_type,status&&*status?status:NULL,limit_text};
    vr_db_transaction *select_tx=NULL;vr_db_result *proof=NULL;
    if(!vr_db_transaction_begin(db,&select_tx,e))goto done;
    if(!command(select_tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY",e)||
       !command(select_tx,"SET LOCAL statement_timeout='5000ms'",e)||
       !vr_db_transaction_query(select_tx,count_sql,3,params,&proof,e)||vr_db_result_rows(proof)!=1U)goto select_end;
    const char *selection_budget=vr_db_result_value(proof,0,1,NULL);
    if(!selection_budget||(strcmp(selection_budget,"t")&&strcmp(selection_budget,"true"))){rc=501;goto select_end;}
    if(!vr_db_transaction_query(select_tx,sql,3,params,&rows,e))goto select_end;
    const char *cnt=vr_db_result_value(proof,0,0,NULL);
    if(!cnt||strtoull(cnt,NULL,10)!=vr_db_result_rows(rows))goto select_end;
    rc=200;
select_end:
    vr_db_result_free(proof);
    if(rc==200){bool ok=vr_db_transaction_commit(select_tx,e);if(!ok)rc=500;}
    else vr_db_transaction_rollback(select_tx);
    if(rc!=200)goto done;
    size_t total=vr_db_result_rows(rows),updated=0,failed=0,skipped=0;
    d=yyjson_mut_doc_new(NULL);obj=d?yyjson_mut_obj(d):NULL;errors=obj?yyjson_mut_obj_add_arr(d,obj,"errors"):NULL;
    rc=500;
    if(!errors||!vr_db_transaction_begin(db,&tx,e)||!command(tx,"SET LOCAL statement_timeout='5000ms'",e))goto done;
    /* Rust holds ONE transaction across the entire loop. Provider requests
     * do not take a shared global DB lane; the transaction owns its lease.
     * On row SQL failure rollback to/release savepoint and continue. */
    for(size_t i=0;i<total;++i){
        if(!alive(cancel,deadline)){rc=503;goto done;}
        const char *id=vr_db_result_value(rows,i,0,NULL);
        if(!uuid(id))goto done;
        vr_embedding_text_span f[7]={0};const size_t columns[]={1,2,3,4,6,7,8};
        bool safe=true;
        for(size_t j=0;j<7;++j){
            f[j].data=vr_db_result_value(rows,i,columns[j],&f[j].length);
            if(!f[j].data||f[j].length>VR_EMBEDDING_TEXT_MAX_BYTES)safe=false;
        }
        size_t aliases_n=0;const char *alias_json=vr_db_result_value(rows,i,5,&aliases_n);
        if(!safe||!alias_json||aliases_n>2U*1024U*1024U){rc=501;goto done;}
        yyjson_doc *aliases=yyjson_read(alias_json,aliases_n,0);
        if(!aliases){rc=501;goto done;}
        vr_embedding_text_fields fields={.kind=f[0],.term=f[1],.translation=f[2],.domain=f[3],.title=f[4],.content=f[5],.description=f[6]};
        char *text=NULL,hash[65];size_t n=0;
        bool text_ok=text_from(&fields,yyjson_doc_get_root(aliases),VR_EMBEDDING_ALIASES_REBUILD,&text,&n,hash);
        yyjson_doc_free(aliases);
        if(!text_ok){free(text);rc=501;goto done;}
        if(!n){++skipped;free(text);continue;}
        if(!alive(cancel,deadline-SQL_RESERVE_MS)){free(text);rc=503;goto done;}
        vr_embedding_vector vector={0};
        vr_embed_exec_outcome outcome=vr_embedding_execution_run(cfg,text,n,deadline-SQL_RESERVE_MS,cancel,&vector,e);
        free(text);
        if(outcome==VR_EMBED_EXEC_DEADLINE){rc=503;goto done;}
        if(outcome!=VR_EMBED_EXEC_OK&&!strcmp(vr_embedding_execution_provider(cfg),"local"))effects->uncertain=true;
        if(outcome==VR_EMBED_EXEC_HELD||effects->uncertain){rc=501;goto done;}
        if(outcome==VR_EMBED_EXEC_FAILED){++failed;char message[384];
            if(!row_error(d,errors,20U,"id",id,embed_error(e,message)))goto done;
            continue;
        }
        char *literal=NULL;
        if(!vr_subtitle_embedding_vector_literal(&vector,&literal,e)){free(literal);rc=501;goto done;}
        if(!alive(cancel,deadline)){free(literal);rc=503;goto done;}
        if(!command(tx,"SAVEPOINT rebuild_embedding_row",e)){free(literal);goto done;}
        const char *model=vr_embedding_execution_model_key(cfg);vr_db_result *result=NULL;
        bool updated_ok=vr_db_transaction_query(tx,
            "UPDATE translation_knowledge_items SET embedding=$2::vector,embedding_model=$3,embedding_text_hash=$4,"
            "last_verified_at=now(),updated_at=now() WHERE id=$1::uuid",
            4,(const char *const[]){id,literal,model,hash},&result,e);
        unsigned long count=0;bool count_ok=updated_ok&&vr_db_result_affected_rows(result,&count);
        free(literal);vr_db_result_free(result);
        if(updated_ok){
            if(!command(tx,"RELEASE SAVEPOINT rebuild_embedding_row",e)||!count_ok)goto done;
            if(count>0)++updated;
            else{++failed;if(!row_error(d,errors,20U,"id",id,"knowledge row disappeared during rebuild"))goto done;}
        }else{
            if(!command(tx,"ROLLBACK TO SAVEPOINT rebuild_embedding_row",e)||
               !command(tx,"RELEASE SAVEPOINT rebuild_embedding_row",e))goto done;
            ++failed;if(!row_error(d,errors,20U,"id",id,"knowledge embedding update failed"))goto done;
        }
    }
    if(!alive(cancel,deadline)){rc=503;goto done;}
    if(!yyjson_mut_obj_add_uint(d,obj,"total",total)||!yyjson_mut_obj_add_uint(d,obj,"updated",updated)||
       !yyjson_mut_obj_add_uint(d,obj,"failed",failed)||!yyjson_mut_obj_add_uint(d,obj,"skipped",skipped)||
       !yyjson_mut_obj_add_strcpy(d,obj,"embedding_model",vr_embedding_execution_model_key(cfg))||
       !yyjson_mut_obj_add_uint(d,obj,"dimensions",vr_embedding_execution_dimensions(cfg)))goto done;
    {bool committed=vr_db_transaction_commit(tx,e);tx=NULL;if(!committed){effects->uncertain=true;goto done;}++effects->commits;}
    yyjson_mut_doc_set_root(d,obj);*response=d;d=NULL;rc=200;
done:if(tx&&!vr_db_transaction_rollback_checked(tx))effects->uncertain=true;
    vr_db_result_free(rows);
    yyjson_mut_doc_free(d);vr_embedding_execution_close(cfg);return rc;
#endif
}
int vr_knowledge_dictionary_execute_row(vr_db_pool *db,const vr_knowledge_term_row *row,
    const vr_diagnostic_route_owner *owner,pthread_mutex_t *lane,vr_knowledge_effects *effects,
    const atomic_bool *cancel,int64_t deadline,char id[37],vr_error *e){
    if(!id||id[0]||!e||!effects||effects->uncertain)return 500;
#if !defined(VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES) || VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES != 1 || \
    !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)db;(void)row;(void)owner;(void)lane;(void)effects;(void)cancel;(void)deadline;return held(e);
#else
    if(!vr_knowledge_snapshot_owner(owner,db,lane))return 501;
    /* Requires original dictionary entry projection (selected translation,
     * fallback domain, descriptions/sources/confidence and dictionary policy)
     * validated independently by the caller. No live entry lookup here. */
    if(!gate())return 409;
    if(!db||!row||!row->kind||strcmp(row->kind,"term")||!row->aliases_json||
       !row->term||!row->translation||!*row->translation||!row->domain||!row->description||
       !row->title||*row->title||!row->content||*row->content||
       !row->created_by||strcmp(row->created_by,"dictionary_import"))return 400;
    vr_embedding_execution_snapshot *cfg=NULL;char *text=NULL,hash[65];size_t n=0;
    int rc=vr_knowledge_snapshot_load(owner,db,lane,deadline,cancel,&cfg,&effects->uncertain,e);if(rc!=200)goto done;
    yyjson_doc *aliases=yyjson_read(row->aliases_json,strlen(row->aliases_json),0);
    if(!aliases){rc=501;goto done;}
    vr_embedding_text_fields fields={.kind=span("term"),.term=span(row->term),.translation=span(row->translation),
      .domain=span(row->domain),.title=span(""),.content=span(""),.description=span(row->description)};
    bool ok=text_from(&fields,yyjson_doc_get_root(aliases),VR_EMBEDDING_ALIASES_PROMOTE,&text,&n,hash);
    yyjson_doc_free(aliases);
    if(!ok){rc=501;goto done;}
    rc=persist(db,row,VR_KNOWLEDGE_TERM_DICTIONARY_DEDUPE,cfg,text,n,hash,cancel,deadline,id,effects,e);
done:free(text);vr_embedding_execution_close(cfg);return rc;
#endif
}
