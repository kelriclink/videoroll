#include "workflow_start_private.h"
#include "workflow_pause_sql.h"
#include <stdlib.h>
#include <string.h>
#define MAX_WORKFLOW_BODY (4U*1024U*1024U)
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
/* Only runs after the shared admission transaction's acknowledged id.
 * Reuse B224's original exact WorkflowInfo detail projection; no route. */
bool vr_v2_workflow_start(vr_v2_workflow_start_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,vr_v2_workflow_start_result *out,vr_error *e){
    if(!vr_v2_workflow_start_admit(o,db,cancel,out,e))return false;
    if(out->state==VR_V2_START_REJECTED)return true;
    if(out->state!=VR_V2_START_ACK_HELD||
       !vr_v2_workflow_start_read_permitted(o,db,cancel,out->workflow_id))return false;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    char *body=NULL;size_t len=0;bool ok=false;
    if(!vr_db_transaction_begin(db,&tx,e)||
       !command(tx,"SET TRANSACTION READ ONLY",e)||
       !command(tx,"SET LOCAL statement_timeout='3s'",e)||
       !command(tx,"SET LOCAL lock_timeout='250ms'",e)||
       !vr_v2_workflow_start_read_fence(o,db,cancel,out->workflow_id,tx,e)||
       !vr_db_transaction_query(tx,vr_workflow_detail_projection_sql(),1,
        (const char *const[]){out->workflow_id},&r,e)||vr_db_result_type(r)!=VR_DB_RESULT_ROWS||
       vr_db_result_rows(r)!=1||vr_db_result_columns(r)!=3)goto done;
    const char *severity=vr_db_result_value(r,0,0,NULL),*count=vr_db_result_value(r,0,1,NULL);
    const char *raw=vr_db_result_value(r,0,2,&len);
    if(!severity||strcmp(severity,"0")||!count||strcmp(count,"1")||!raw||len<2||
       len>MAX_WORKFLOW_BODY||raw[0]!='{'||raw[len-1]!='}'||memchr(raw,0,len))goto done;
    body=malloc(len+1U);
    if(!body){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"native workflow detail allocation failed");goto done;}
    memcpy(body,raw,len);body[len]=0;
    if(!vr_v2_workflow_start_read_fence(o,db,cancel,out->workflow_id,tx,e))goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok||!vr_v2_workflow_start_read_permitted(o,db,cancel,out->workflow_id)){ok=false;goto done;}
    out->state=VR_V2_START_READ;out->status=200;out->body=body;out->length=len;body=NULL;
    vr_error_clear(e);
done:
    vr_db_result_free(r);free(body);
    if(tx)vr_db_transaction_rollback(tx);
    if(!ok&&e&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native workflow start acknowledged, detail held");
    return ok;
}
