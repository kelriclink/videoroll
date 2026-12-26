#define _POSIX_C_SOURCE 200809L
#include "videoroll/knowledge_http.h"
#include "videoroll/subtitle_dictionary.h"
#include "videoroll/subtitle_knowledge_import_validate.h"
#include "videoroll/subtitle_knowledge_rebuild_preflight.h"
#include "videoroll/subtitle_knowledge_validate.h"
#include "videoroll/crypto.h"
#include <stdlib.h>
#include <string.h>

static const char marker;
struct vr_diagnostic_route_owner {
    const char *identity;
    vr_db_pool *pool;
    pthread_mutex_t *lane;
};

bool vr_knowledge_snapshot_owner(const vr_diagnostic_route_owner *o,vr_db_pool *db,pthread_mutex_t *lane){
    return o && o->identity==&marker && db && db==o->pool && lane && lane==o->lane;
}

/* One statement captures only the embedding settings. Release the lease
 * and erase the snapshot buffer before the first network operation. */
int vr_knowledge_snapshot_load(const vr_diagnostic_route_owner *o,vr_db_pool *db,pthread_mutex_t *lane,
    int64_t deadline,const atomic_bool *cancel,vr_embedding_execution_snapshot **cfg,bool *uncertain,vr_error *e){
    if(!vr_knowledge_snapshot_owner(o,db,lane)||!cfg||*cfg||!uncertain||*uncertain)return 501;
    if(!vr_knowledge_term_active(cancel,deadline))return 503;
    static const char sql[]=
        "WITH settings AS (SELECT value_json v FROM app_settings WHERE key='subtitle.translate') "
        "SELECT CASE WHEN octet_length(v::text)<=4194304 THEN "
        "(SELECT coalesce(jsonb_object_agg(k,v->k),'{}')::text FROM unnest(ARRAY["
        "'rag_embedding_provider','rag_embedding_model','rag_embedding_dimensions',"
        "'rag_embedding_timeout_seconds','rag_embedding_openai']) AS k WHERE v ? k) END "
        "FROM (SELECT coalesce((SELECT v FROM settings),'{}'::jsonb) v) s";
    vr_db_result *r=NULL;
    if(!vr_db_query_params(db,sql,0,NULL,&r,e))return 500;
    size_t n=0;
    const char *raw=vr_db_result_value(r,0,0,&n);
    char *buf=raw?calloc(1,n+YYJSON_PADDING_SIZE):NULL;
    if(buf)memcpy(buf,raw,n);
    vr_db_result_free(r);
    if(!buf)return 500;
    yyjson_doc *doc=yyjson_read_opts(buf,n,YYJSON_READ_INSITU,NULL,NULL);
    int rc=500;
    if(doc){
        if(vr_embedding_execution_open(yyjson_doc_get_root(doc),getenv("SUBTITLE_RAG_EMBEDDING_API_KEY"),cfg,e)){
            rc=200;
            if(strcmp(vr_embedding_execution_provider(*cfg),"openai")){
                vr_embedding_execution_close(*cfg);
                *cfg=NULL;
                rc=501;
            }
        }else if(e->code==VR_ERROR_INVALID_ARGUMENT)rc=400;
        else if(e->code==VR_ERROR_UNAVAILABLE)rc=501;
    }
    yyjson_doc_free(doc);
    vr_crypto_clear(buf,n+YYJSON_PADDING_SIZE);
    free(buf);
    return rc;
}

int vr_knowledge_http_run(vr_knowledge_operation op,vr_db_pool *db,pthread_mutex_t *lane,
    const char *body,size_t length,const char *boundary,const atomic_bool *cancel,char **response,bool *plain){
    vr_diagnostic_route_owner owner={&marker,db,lane};
    vr_knowledge_effects effects={0};
    vr_error error={0};
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    bool enabled=gate&&(!strcmp(gate,"1")||!strcmp(gate,"true"));
    int64_t now=vr_knowledge_term_now_ms();
    if(now<0)return 500;
    int64_t deadline=now+210000;
    const char *detail=NULL;
    yyjson_mut_doc *doc=NULL;
    int rc=500;
    if(op==VR_KNOW_ITEM){
        char id[37]={0};
        rc=vr_knowledge_upsert_check(body,length,cancel,&detail,plain);
        if(rc==200){
            rc=vr_knowledge_item_execute(db,body,length,&owner,lane,&effects,cancel,deadline,id,&detail,&error);
            if(rc==200){
                doc=yyjson_mut_doc_new(NULL);
                yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
                if(obj&&yyjson_mut_obj_add_strcpy(doc,obj,"id",id))yyjson_mut_doc_set_root(doc,obj);
                else rc=500;
            }
        }
    }else if(op==VR_KNOW_REBUILD){
        vr_knowledge_rebuild_input input={0};
        rc=vr_knowledge_rebuild_parse(body,length,enabled,cancel,&input,response,plain);
        if(rc==200)rc=vr_knowledge_rebuild_execute(db,input.item_type,input.status,input.limit,
            &owner,lane,&effects,cancel,deadline,&doc,&error);
        vr_knowledge_rebuild_input_clear(&input);
    }else if(op==VR_KNOW_PROMOTE){
        rc=vr_dictionary_promote_execute(db,body,length,&owner,lane,&effects,cancel,deadline,response,&error);
    }else if(op==VR_KNOW_IMPORT){
        vr_knowledge_import_batch batch={0};
        if(!enabled){rc=409;detail="conflict: V1 knowledge writes disabled";}
        else rc=vr_knowledge_import_parse_batch(boundary,body,length,cancel,&batch,&detail);
        if(rc==200){
            detail=NULL;
            rc=vr_knowledge_import_execute_rows(db,batch.format,yyjson_doc_get_root(batch.rows),
                batch.lang,batch.lang_len,batch.domain,batch.domain_len,&owner,lane,&effects,cancel,deadline,&doc,&error);
        }
        vr_knowledge_import_batch_clear(&batch);
    }
    if(effects.uncertain){
        free(*response);
        *response=NULL;
        rc=500;
        detail="knowledge write outcome unknown";
    }
    if(rc==200&&doc)*response=yyjson_mut_write(doc,0,NULL);
    yyjson_mut_doc_free(doc);
    if(!*response&&rc!=200){
        if(!detail)detail=rc==501?"knowledge embedding configuration unsupported":
            rc==503?"knowledge write interrupted":"knowledge write failed";
        if(*plain)*response=strdup(detail);
        else{
            doc=yyjson_mut_doc_new(NULL);
            yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
            if(obj&&yyjson_mut_obj_add_strcpy(doc,obj,"detail",detail)){
                yyjson_mut_doc_set_root(doc,obj);
                *response=yyjson_mut_write(doc,0,NULL);
            }
            yyjson_mut_doc_free(doc);
        }
    }
    return *response?rc:500;
}
