#define _POSIX_C_SOURCE 200809L
#include "videoroll/terminal_youdub.h"
#include "videoroll/terminal_cleanup_plan.h"
#include "videoroll/terminal_pending.h"
#include "subtitle_request.h"
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool live(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static bool canonical(const char *id){
    char result[37];
    return id&&strlen(id)==36U&&vr_subtitle_uuid(id,36U,result)&&!strcmp(id,result);
}
bool vr_terminal_youdub_identity(const vr_terminal_youdub_candidate *c){
    static const unsigned char namespace_oid[16]={
        0x6b,0xa7,0xb8,0x12,0x9d,0xad,0x11,0xd1,0x80,0xb4,0x00,0xc0,0x4f,0xd4,0x30,0xc8};
    static const char prefix[]="VideoRoll-v2-YouDub:";
    if(!c||!canonical(c->task)||!canonical(c->flow)||!canonical(c->job)||!canonical(c->native))return false;
    EVP_MD_CTX *md=EVP_MD_CTX_new();unsigned char digest[EVP_MAX_MD_SIZE];unsigned n=0;
    bool ok=md&&EVP_DigestInit_ex(md,EVP_sha1(),NULL)==1&&
        EVP_DigestUpdate(md,namespace_oid,sizeof(namespace_oid))==1&&
        EVP_DigestUpdate(md,prefix,sizeof(prefix)-1U)==1&&
        EVP_DigestUpdate(md,c->flow,36U)==1&&EVP_DigestFinal_ex(md,digest,&n)==1&&n==20U;
    EVP_MD_CTX_free(md);
    if(!ok)return false;
    digest[6]=(unsigned char)((digest[6]&0x0fU)|0x50U);
    digest[8]=(unsigned char)((digest[8]&0x3fU)|0x80U);
    char id[37];
    int written=snprintf(id,sizeof(id),"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        digest[0],digest[1],digest[2],digest[3],digest[4],digest[5],digest[6],digest[7],digest[8],digest[9],
        digest[10],digest[11],digest[12],digest[13],digest[14],digest[15]);
    return written==36&&!strcmp(id,c->native);
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const params[],
                  vr_db_result **result,vr_error *e){
    vr_db_result_free(*result);*result=NULL;
    return vr_db_transaction_query(tx,sql,n,params,result,e);
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return vr_db_transaction_begin(db,tx,e)&&
       query(*tx,"SET LOCAL statement_timeout='5s'",0,NULL,r,e)&&
       query(*tx,"SET LOCAL lock_timeout='250ms'",0,NULL,r,e);
}
static bool cell(vr_db_result *r,size_t row,size_t col,char value[37]){
    size_t length=0;const char *p=vr_db_result_value(r,row,col,&length);
    if(!p||length!=36U)return false;
    memcpy(value,p,36U);value[36]=0;return canonical(value);
}
static bool flag(vr_db_result *r,bool *out){
    const char *s=vr_db_result_value(r,0,0,NULL);
    if(!s||s[1]||(*s!='t'&&*s!='f'))return false;
    *out=*s=='t';return true;
}
static const char candidates_sql[]=
 "SELECT d.task_id::text,d.workflow_id::text,d.job_id::text,d.model_job_id::text"
 " FROM vr2_dubbing_runs d JOIN vr2_jobs j ON j.id=d.job_id"
 " JOIN vr2_workflows w ON w.id=d.workflow_id JOIN tasks t ON t.id=d.task_id"
 " WHERE j.task_id=d.task_id AND j.workflow_id=w.id AND w.task_id=t.id"
 " AND t.runtime_owner='rust' AND j.state='succeeded' AND j.result->>'engine'='youdub'"
 " AND j.result->>'native_id'=d.model_job_id::text AND j.result->>'video_key'=d.output_video_key"
 " AND w.state IN ('succeeded','failed','canceled') AND t.status::text IN ('published','failed','canceled')"
 " AND (t.status::text<>'canceled' OR t.stopped_status IS NULL)"
 " AND NOT EXISTS(SELECT 1 FROM vr2_workflows x WHERE x.task_id=t.id AND x.state IN ('running','paused','unknown'))"
 " AND NOT EXISTS(SELECT 1 FROM vr2_jobs x WHERE x.task_id=t.id AND x.state IN ('pending','running','awaiting','unknown'))"
 " AND NOT EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=w.id"
 " AND e.kind='storage.youdub_cache_cleaned' AND e.details->>'native_id'=d.model_job_id::text)"
 " ORDER BY t.updated_at,d.job_id LIMIT 512";
bool vr_terminal_youdub_candidates(vr_db_pool *db,const atomic_bool *cancel,
    vr_terminal_youdub_page *out,vr_error *e){
    if(!db||!out||!e)return false;
    memset(out,0,sizeof(*out));vr_error_clear(e);
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!live(cancel)||!begin(db,&tx,&r,e)||!query(tx,candidates_sql,0,NULL,&r,e)||
       vr_db_result_rows(r)>VR_YOUDUB_CANDIDATES)goto done;
    for(size_t i=0;i<vr_db_result_rows(r);i++){
        if(!live(cancel))goto done;
        vr_terminal_youdub_candidate c={0};
        if(!cell(r,i,0,c.task)||!cell(r,i,1,c.flow)||!cell(r,i,2,c.job)||!cell(r,i,3,c.native))goto done;
        if(vr_terminal_youdub_identity(&c))out->rows[out->count++]=c;
    }
    ok=true;
done:
    vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    if(!ok){
        memset(out,0,sizeof(*out));
        if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouDub candidate query failed");
    }
    return ok;
}
static const char confirmed_sql[]=
 "SELECT EXISTS(SELECT 1 FROM vr2_dubbing_runs d JOIN vr2_jobs j ON j.id=d.job_id"
 " JOIN vr2_workflows w ON w.id=d.workflow_id"
 " WHERE d.task_id=$1::uuid AND d.workflow_id=$2::uuid AND d.job_id=$3::uuid AND d.model_job_id=$4::uuid"
 " AND j.task_id=$1::uuid AND j.workflow_id=$2::uuid AND j.state='succeeded'"
 " AND j.result->>'engine'='youdub' AND j.result->>'native_id'=$4::uuid::text"
 " AND j.result->>'video_key'=d.output_video_key AND w.task_id=$1::uuid"
 " AND w.state IN ('succeeded','failed','canceled')"
 " AND NOT EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=$2::uuid"
 " AND e.kind='storage.youdub_cache_cleaned' AND e.details->>'native_id'=$4::uuid::text))";
static const char hold_sql[]=
 "SELECT EXISTS(SELECT 1 FROM storage_objects o WHERE o.manual_hold_until>now() AND"
 " (EXISTS(SELECT 1 FROM assets a WHERE a.task_id=$1::uuid AND a.storage_key=o.storage_key)"
 " OR EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=o.storage_key AND"
 " ((r.owner_type='task' AND r.owner_id=$1::uuid) OR (r.owner_type='workflow' AND r.owner_id=$2::uuid)))))";
bool vr_terminal_youdub_lock(vr_db_pool *db,const vr_terminal_youdub_candidate *c,
    const atomic_bool *cancel,vr_db_transaction **locked,vr_error *e){
    if(!db||!c||!locked||!e)return false;
    *locked=NULL;vr_error_clear(e);
    if(!vr_terminal_youdub_identity(c))return true;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false,busy=false,confirmed=false,hold=false,safe=true;
    const char *params[]={c->task,c->flow,c->job,c->native};
    if(!live(cancel)||!begin(db,&tx,&r,e)||
       !query(tx,"SELECT status::text,stopped_status IS NOT NULL FROM tasks WHERE id=$1::uuid"
                 " AND runtime_owner='rust' FOR UPDATE SKIP LOCKED",1,params,&r,e))goto done;
    if(vr_db_result_rows(r)==0U){ok=true;goto done;}
    if(vr_db_result_rows(r)!=1U)goto done;
    const char *status=vr_db_result_value(r,0,0,NULL),*stopped=vr_db_result_value(r,0,1,NULL);
    if(!status||!stopped)goto done;
    bool published=!strcmp(status,"published");
    bool terminal=published||!strcmp(status,"failed")||(!strcmp(status,"canceled")&&!strcmp(stopped,"f"));
    if(!terminal){ok=true;goto done;}
    if(!vr_terminal_task_busy_snapshot(tx,c->task,&busy,e))goto done;
    if(busy){ok=true;goto done;}
    if(!query(tx,confirmed_sql,4,params,&r,e)||!flag(r,&confirmed))goto done;
    if(!confirmed){ok=true;goto done;}
    if(!query(tx,hold_sql,2,params,&r,e)||!flag(r,&hold))goto done;
    if(hold){ok=true;goto done;}
    if(published&&!vr_terminal_cleanup_batch_safe(tx,c->task,cancel,&safe,e))goto done;
    if(!safe){ok=true;goto done;}
    if(!live(cancel))goto done;
    vr_db_result_free(r);r=NULL;
    *locked=tx;tx=NULL;ok=true;
done:
    vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouDub candidate validation failed");
    return ok;
}
