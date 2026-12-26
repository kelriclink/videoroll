#include "videoroll/render_profiles.h"
#include "videoroll/local_render_policy.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool enabled(const char *key){
    const char *v=getenv(key);
    return v&&(!strcmp(v,"true")||!strcmp(v,"1"));
}

int vr_render_profiles(vr_db_pool *db,bool write,const char *raw,size_t length,const atomic_bool *cancel,
                       char **response,char detail[512],bool *plain,vr_error *e){
    int rc=500;
    int32_t expected=0;
    char *profile=NULL;
    const char *reason=NULL,*slots=getenv("VIDEOROLL_V2_RENDER_SLOTS");
    vr_db_transaction *tx=NULL;
    vr_db_result *r=NULL;
    strcpy(detail,"internal server error");
    if(write){
        rc=vr_local_render_update_decode_draft(raw?raw:"",length,&expected,&profile,&reason,e);
        if(rc!=200){
            *plain=rc==400||rc==422;
            if(*plain)snprintf(detail,512,"%s",e->message);
            goto done;
        }
        if(!enabled("VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE")&&!enabled("VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL")){
            strcpy(detail,"conflict: V1 RenderWorker controls disabled until explicitly enabled on an isolated or audited deployment");
            rc=409;goto done;
        }
        if(reason){snprintf(detail,512,"invalid input: %s",reason);rc=400;goto done;}
    }
    rc=500;
    if(!vr_db_transaction_begin(db,&tx,e)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(write){
        if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtextextended('app.settings:render.local_devices',0))",
            0,NULL,&r,e))goto done;
        vr_db_result_free(r);r=NULL;
    }
    const char *sql=write?"SELECT version::text FROM app_settings WHERE key='render.local_devices' FOR UPDATE":
        "SELECT version::text,CASE WHEN octet_length(value_json::text)<=4194304 THEN value_json::text END "
        "FROM app_settings WHERE key='render.local_devices'";
    if(atomic_load(cancel)||!vr_db_transaction_query(tx,sql,0,NULL,&r,e))goto done;
    bool configured=vr_db_result_rows(r)>0;
    int32_t version=0;
    if(configured){
        const char *v=vr_db_result_value(r,0,0,NULL);
        if(!v)goto done;
        version=(int32_t)strtol(v,NULL,10);
    }
    if(!write){
        size_t n=0;
        const char *value=configured?vr_db_result_value(r,0,1,&n):NULL;
        rc=vr_local_render_policy_view_draft(value,n,configured,version,slots,response,e);
        if(rc==400)snprintf(detail,512,"invalid input: %s",e->message);
        goto done;
    }
    if(version!=expected){strcpy(detail,"conflict: render device settings changed; reload before saving");rc=409;goto done;}
    if(version==INT32_MAX){strcpy(detail,"conflict: render policy version exhausted");rc=409;goto done;}
    vr_db_result_free(r);r=NULL;
    char next[16];
    snprintf(next,sizeof(next),"%d",version+1);
    if(atomic_load(cancel)||!vr_db_transaction_query(tx,
       "INSERT INTO app_settings(key,value_json,version) VALUES('render.local_devices',$1::jsonb,$2::int) "
       "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=EXCLUDED.version,updated_at=now() "
       "WHERE app_settings.version=$2::int-1 RETURNING version",
       2,(const char *const[]){profile,next},&r,e))goto done;
    if(vr_db_result_rows(r)!=1){strcpy(detail,"conflict: render device settings changed; reload before saving");rc=409;goto done;}
    rc=vr_local_render_policy_view_draft(profile,strlen(profile),true,version+1,slots,response,e);
    if(rc!=200)goto done;
    if(atomic_load(cancel)){rc=503;goto done;}
    if(!vr_db_transaction_commit(tx,e))rc=500;
    tx=NULL;
done:
    if(rc!=200){free(*response);*response=NULL;}
    if(tx)vr_db_transaction_rollback(tx);
    vr_db_result_free(r);
    free(profile);
    return rc;
}
