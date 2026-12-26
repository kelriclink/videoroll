#include "v2_auto_youtube_private.h"
#include "workflow_pause_sql.h"
#include <stdlib.h>
#include <string.h>
#define MAX_TASK_BODY (1U*1024U*1024U)
#define MAX_WORKFLOW_BODY (4U*1024U*1024U)
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
/* Original import postcommit decode is TaskInfo first, then WorkflowInfo
 * for new only, never a second workflow on duplicate. Shared exact SQL. */
static bool detail_read(vr_v2_auto_youtube_owner *o,vr_db_pool *db,const atomic_bool *cancel,
    const vr_v2_import_result *out,bool workflow,char **body,size_t *len,vr_error *e){
    if(!vr_v2_import_read_permitted(o,db,cancel,out)||(workflow&&out->deduped))return false;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    char *copy=NULL;size_t length=0;bool ok=false;
    if(!vr_db_transaction_begin(db,&tx,e)||
       !command(tx,"SET TRANSACTION READ ONLY",e)||
       !command(tx,"SET LOCAL statement_timeout='3s'",e)||
       !command(tx,"SET LOCAL lock_timeout='250ms'",e)||
       !vr_v2_import_read_fence(o,db,cancel,out,tx,e)||
       !vr_db_transaction_query(tx,workflow?vr_workflow_detail_projection_sql():vr_task_info_detail_projection_sql(),1,
        (const char *const[]){workflow?out->workflow_id:out->task_id},&r,e)||
       vr_db_result_type(r)!=VR_DB_RESULT_ROWS||vr_db_result_rows(r)!=1||
       vr_db_result_columns(r)!=(workflow?3U:2U))goto done;
    const char *severity=vr_db_result_value(r,0,0,NULL);
    const char *count=workflow?vr_db_result_value(r,0,1,NULL):"1";
    const char *raw=vr_db_result_value(r,0,workflow?2U:1U,&length);
    if(!severity||strcmp(severity,"0")||!count||strcmp(count,"1")||!raw||length<2U||
       length>(workflow?MAX_WORKFLOW_BODY:MAX_TASK_BODY)||raw[0]!='{'||raw[length-1]!='}'||memchr(raw,0,length))goto done;
    copy=malloc(length+1U);
    if(!copy){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"native import detail allocation failed");goto done;}
    memcpy(copy,raw,length);copy[length]=0;
    if(!vr_v2_import_read_fence(o,db,cancel,out,tx,e))goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok||!vr_v2_import_read_permitted(o,db,cancel,out)){ok=false;goto done;}
    *body=copy;*len=length;copy=NULL;
done:
    vr_db_result_free(r);free(copy);
    if(tx)vr_db_transaction_rollback(tx);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native import acknowledged, detail held");
    return ok;
}
bool vr_v2_auto_youtube(vr_v2_auto_youtube_owner *o,vr_db_pool *db,const atomic_bool *cancel,
    vr_v2_import_result *out,vr_error *e){
    if(!vr_v2_import_admit(o,db,cancel,out,e))return false;
    if(out->state==VR_V2_IMPORT_REJECTED)return true;
    char *task=NULL,*workflow=NULL,*body=NULL;size_t task_len=0,flow_len=0;
    bool ok=false;
    if(out->state!=VR_V2_IMPORT_ACK_HELD||
       !detail_read(o,db,cancel,out,false,&task,&task_len,e)||
       (!out->deduped&&!detail_read(o,db,cancel,out,true,&workflow,&flow_len,e)))goto done;
    if(out->deduped)flow_len=4U;
    const char a[]="{\"task\":",b[]=",\"workflow\":",c[]=",\"deduped\":";
    const char *tail=out->deduped?"true}":"false}";
    size_t size=(sizeof(a)-1U)+task_len+(sizeof(b)-1U)+flow_len+(sizeof(c)-1U)+strlen(tail);
    body=malloc(size+1U);
    if(!body){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"native import response allocation failed");goto done;}
    size_t at=0;
#define APPEND(s,n) do {memcpy(body+at,(s),(n));at+=(n);} while(0)
    APPEND(a,sizeof(a)-1U);APPEND(task,task_len);APPEND(b,sizeof(b)-1U);
    APPEND(out->deduped?"null":workflow,flow_len);APPEND(c,sizeof(c)-1U);APPEND(tail,strlen(tail));
#undef APPEND
    body[at]=0;
    if(at!=size||!vr_v2_import_read_permitted(o,db,cancel,out))goto done;
    out->status=out->deduped?200U:201U;out->body=body;out->length=size;out->state=VR_V2_IMPORT_READ;
    body=NULL;ok=true;vr_error_clear(e);
done:
    free(task);free(workflow);free(body);return ok;
}
