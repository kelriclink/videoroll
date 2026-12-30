#define _POSIX_C_SOURCE 200809L
#include "videoroll/knowledge_http.h"
#include "videoroll/subtitle_dictionary.h"
#include "videoroll/subtitle_knowledge_import_validate.h"
#include "videoroll/subtitle_knowledge_rebuild_preflight.h"
#include "videoroll/subtitle_knowledge_validate.h"
#include "videoroll/crypto.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char marker;
struct vr_diagnostic_route_owner {
    const char *identity;
    vr_db_pool *pool;
    pthread_mutex_t *lane;
};

bool vr_knowledge_snapshot_owner(const vr_diagnostic_route_owner *o,vr_db_pool *db,pthread_mutex_t *lane){
    return o && o->identity==&marker && db && db==o->pool && lane && lane==o->lane;
}

/* Rust SQLx materializes the whole stored serde_json::Value before
 * view()/load_db. Prove its bounded decoding shape before projecting only
 * the embedding settings; never copy unrelated nested credentials. The
 * original load returns before provider/persistence effects. Likewise hold
 * all effects unless the read-only connection release is acknowledged. */
static bool snapshot_command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
static bool snapshot_lock(pthread_mutex_t *lane,int64_t deadline,const atomic_bool *cancel){
    int64_t now=vr_knowledge_term_now_ms();
    if(now<0||now>=deadline)return false;
    if(deadline-now>3000)deadline=now+3000;
    while(vr_knowledge_term_active(cancel,deadline)){
        int rc=pthread_mutex_trylock(lane);
        if(!rc)return true;
        if(rc!=EBUSY)return false;
        const struct timespec pause={.tv_nsec=10000000L};
        (void)nanosleep(&pause,NULL);
    }
    return false;
}
int vr_knowledge_snapshot_load(const vr_diagnostic_route_owner *o,vr_db_pool *db,pthread_mutex_t *lane,
    int64_t deadline,const atomic_bool *cancel,vr_embedding_execution_snapshot **cfg,bool *uncertain,vr_error *e){
    if(!vr_knowledge_snapshot_owner(o,db,lane)||!cfg||*cfg||!uncertain||*uncertain||!e)return 501;
    if(!vr_knowledge_term_active(cancel,deadline))return 503;
    static const char sql[]=
        "WITH raw AS MATERIALIZED (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'null'::jsonb) v),"
        "checked AS MATERIALIZED (SELECT v,CASE WHEN octet_length(v::text)>4194304 THEN 'bounded' "
        "WHEN jsonb_path_exists(v,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') "
        "OR jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 'invalid' "
        "WHEN jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') "
        "OR jsonb_path_exists(v,'lax $.**.\"$serde_json::private::RawValue\"') THEN 'bounded' ELSE 'ok' END proof FROM raw) "
        "SELECT proof,CASE WHEN proof='ok' THEN (CASE WHEN jsonb_typeof(v)='object' THEN "
        "COALESCE((SELECT jsonb_object_agg(k,v->k) FROM unnest(ARRAY["
        "'rag_embedding_provider','rag_embedding_model','rag_embedding_dimensions','rag_embedding_timeout_seconds',"
        "'rag_embedding_model_dir','rag_embedding_device']) AS fields(k) WHERE v ? k),'{}'::jsonb) "
        "|| CASE WHEN jsonb_typeof(v->'rag_embedding_openai')='object' THEN jsonb_build_object('rag_embedding_openai',"
        "COALESCE((SELECT jsonb_object_agg(k,(v->'rag_embedding_openai')->k) FROM unnest(ARRAY["
        "'api_key_enc','base_url','timeout_seconds']) AS fields(k) WHERE (v->'rag_embedding_openai') ? k),'{}'::jsonb)) "
        "ELSE '{}'::jsonb END ELSE '{}'::jsonb END)::text END FROM checked";
    vr_db_result *r=NULL;vr_db_transaction *tx=NULL;
    size_t n=0;char *buf=NULL;int rc=500;
    /* Share the short settings read with the other diagnostics. Neither
     * provider work nor a knowledge write may hold this lock. */
    if(!snapshot_lock(lane,deadline,cancel))return 503;
    if(!vr_knowledge_term_active(cancel,deadline)){rc=503;goto release;}
    if(!vr_db_transaction_begin(db,&tx,e))goto release;
    if(!snapshot_command(tx,"SET TRANSACTION READ ONLY",e)||
       !snapshot_command(tx,"SET LOCAL statement_timeout='3000ms'",e))goto release;
    if(!vr_knowledge_term_active(cancel,deadline)){rc=503;goto release;}
    if(!vr_db_transaction_query(tx,sql,0,NULL,&r,e)||vr_db_result_rows(r)!=1U||vr_db_result_columns(r)!=2U)goto release;
    const char *proof=vr_db_result_value(r,0,0,NULL);
    if(!proof)goto release;
    if(!strcmp(proof,"bounded")){rc=501;goto release;}
    if(strcmp(proof,"ok"))goto release; /* known decode failure => original database 500 */
    const char *raw=vr_db_result_value(r,0,1,&n);
    if(!raw||!n||n>4194304U||memchr(raw,0,n)){rc=501;goto release;}
    buf=calloc(1,n+YYJSON_PADDING_SIZE);
    if(!buf)goto release;
    memcpy(buf,raw,n);rc=200;
release:
    vr_db_result_free(r);
    /* Read only: no durable effect to invent. A failed ACK quarantines the
     * connection and interrupts the batch, even if earlier rows committed. */
    if(tx&&!vr_db_transaction_rollback_checked(tx))rc=503;
    (void)pthread_mutex_unlock(lane);
    if(!vr_knowledge_term_active(cancel,deadline))rc=503;
    if(rc!=200){if(buf){vr_crypto_clear(buf,n+YYJSON_PADDING_SIZE);free(buf);}return rc;}
    yyjson_doc *doc=yyjson_read_opts(buf,n,YYJSON_READ_INSITU,NULL,NULL);
    rc=500;
    if(doc){
        if(vr_embedding_execution_open(yyjson_doc_get_root(doc),getenv("SUBTITLE_RAG_EMBEDDING_API_KEY"),cfg,e)){
            rc=200;
        }else if(e->code==VR_ERROR_INVALID_ARGUMENT){
            char detail[sizeof(e->message)];
            (void)snprintf(detail,sizeof(detail),"invalid input: %.239s",e->message);
            vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"%s",detail);
            rc=400;
        }else if(e->code==VR_ERROR_UNAVAILABLE)rc=502; /* stored credential could not be recovered */
        else if(e->code==VR_ERROR_INVALID_CONFIGURATION)rc=501;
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
        *plain=false;
    }
    if(rc==200&&doc)*response=yyjson_mut_write(doc,0,NULL);
    yyjson_mut_doc_free(doc);
    if(rc==200&&!*response){
        rc=500;
        *plain=false;
    }
    bool partial_import=op==VR_KNOW_IMPORT&&effects.commits&&rc!=200;
    if(partial_import){
        /* An error after a per-row commit is not safe to retry as a batch.
         * This count includes repeated updates to the same item. */
        free(*response);
        *response=NULL;
        *plain=false;
        detail=effects.uncertain?"knowledge import partially committed and the last write outcome is unknown":
            "knowledge import partially committed; check imported items before retrying";
    }
    if(!*response&&rc!=200){
        if(rc==500&&!effects.uncertain&&!partial_import){
            detail=effects.commits?"knowledge write committed but response unavailable":"internal server error";
            *plain=false;
        }
        if(!detail)detail=rc==400&&error.code==VR_ERROR_INVALID_ARGUMENT&&error.message[0]?error.message:
            rc==501?"knowledge embedding configuration unsupported":
            rc==502?"upstream temporarily unavailable":
            rc==503?"knowledge write interrupted":"knowledge write failed";
        if(*plain)*response=strdup(detail);
        else{
            doc=yyjson_mut_doc_new(NULL);
            yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
            if(obj&&yyjson_mut_obj_add_strcpy(doc,obj,"detail",detail)&&
               (!partial_import||(yyjson_mut_obj_add_uint(doc,obj,"committed_rows",effects.commits)&&
                yyjson_mut_obj_add_bool(doc,obj,"write_outcome_unknown",effects.uncertain)))){
                yyjson_mut_doc_set_root(doc,obj);
                *response=yyjson_mut_write(doc,0,NULL);
            }
            yyjson_mut_doc_free(doc);
        }
    }
    return *response?rc:500;
}
