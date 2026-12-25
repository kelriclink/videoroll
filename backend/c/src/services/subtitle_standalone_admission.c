#include "subtitle_standalone_admission.h"
#include "videoroll/json.h"
#include <stdlib.h>
#include <string.h>

#define BODY_LIMIT (2U*1024U*1024U)
#define CONFIG_LIMIT (4U*1024U*1024U)
/* Original serde_json Value has a 127-container parser limit. Admission
 * stays on existing bounded C JSON parsing; do not pass raw duplicates to
 * the shared request mapper. This is not a raw-path admission change. */
static bool depth_ok(const char *s,size_t n) {
    size_t depth=0;bool quote=false,escape=false;
    for(size_t i=0;i<n;++i) {
        unsigned char c=(unsigned char)s[i];
        if(quote){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;
        else if(c=='{'||c=='['){if(++depth>=128U)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !quote&&!depth;
}
bool vr_standalone_normalize(const char *body,size_t length,char **normalized,size_t *n,vr_error *e) {
    *normalized=NULL;*n=0;
    vr_json_document *input=NULL,*copy=NULL;
    bool ok=false;
    if(!body||length>BODY_LIMIT||!depth_ok(body,length)) {
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid subtitle job JSON");goto done;
    }
    if(!vr_json_parse(body,length,BODY_LIMIT,&input,e))goto done;
    vr_json_value root=vr_json_root_value(input);
    if(!vr_json_value_is_object(input,root)) {
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"subtitle job must be an object");goto done;
    }
    if(!vr_json_clone_object_last(input,root,&copy,e)||!vr_json_write(copy,normalized,n,e))goto done;
    if(*n>BODY_LIMIT){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"subtitle job exceeds configured bounds");goto done;}
    ok=true;
done:
    vr_json_document_free(input);vr_json_document_free(copy);
    if(!ok){free(*normalized);*normalized=NULL;*n=0;}
    return ok;
}
/* Original restart_at eagerly decodes the prior opaque JSONB Value only
 * after unknown/paused/other-stage conflicts. Bound the DB projection, and
 * retain the explicit original JSON null/scalar/array. */
#define CONFIG_PROOF \
    "CASE WHEN configuration IS NULL THEN 'invalid'" \
    " WHEN octet_length(configuration::text)>4194304 THEN 'bounded'" \
    " WHEN jsonb_path_exists(configuration,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')" \
    " OR jsonb_path_exists(configuration,'strict $.** ? (@.type() == \"number\" && (@ >= 1e309 || @ <= -1e309))') THEN 'invalid'" \
    " WHEN jsonb_path_exists(configuration,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 'bounded'" \
    " ELSE 'ok' END"

bool vr_standalone_latest(vr_db_transaction *tx,const char *task,const char *overrides,vr_db_result **row,vr_error *e) {
    static const char sql[]=
        "WITH selected AS MATERIALIZED (SELECT w.id,w.state,w.current_stage,w.configuration"
        " FROM vr2_workflows w WHERE w.task_id=$1::uuid ORDER BY generation DESC LIMIT 1 FOR UPDATE OF w),"
        "checked AS MATERIALIZED (SELECT *," CONFIG_PROOF " AS proof FROM selected)"
        " SELECT id::text,state,current_stage,CASE WHEN proof='ok' THEN"
        " jsonb_build_object('saved',configuration,'changes',$2::jsonb)::text END,proof FROM checked";
    return vr_db_transaction_query(tx,sql,2,(const char*const[]){task,overrides},row,e);
}
static bool proof_ok(const char *proof,vr_error *e) {
    if(proof&&!strcmp(proof,"ok"))return true;
    vr_error_set(e,VR_ERROR_INTERNAL,proof&&!strcmp(proof,"bounded")?
        "workflow configuration exceeds qualified bounds":"invalid workflow configuration");
    return false;
}
/* Both compared JSON values share one immutable parsed document. Numeric
 * int vs float subtypes are retained, unlike bare PG jsonb equality.
 * Requested keys are normalized by the accepted config mapper. */
static bool equal_field(const vr_json_document *doc,vr_json_value parent,
    const char *key,vr_json_value value) {
    vr_json_value current=vr_json_object_get_value(doc,parent,key);
    return current&&vr_json_values_equal(doc,current,value);
}
bool vr_standalone_prior(const vr_db_result *row,bool compare,bool *match,vr_error *e) {
    if(match)*match=false;
    if(!proof_ok(vr_db_result_value(row,0U,4U,NULL),e))return false;
    size_t n=0;
    const char *raw=vr_db_result_value(row,0U,3U,&n);
    vr_json_document *doc=NULL;
    if(!raw||!vr_json_parse(raw,n,CONFIG_LIMIT+BODY_LIMIT,&doc,e)) {
        vr_error_set(e,VR_ERROR_INTERNAL,"invalid workflow configuration projection");return false;
    }
    vr_json_value root=vr_json_root_value(doc);
    vr_json_value saved=vr_json_object_get_value(doc,root,"saved");
    vr_json_value changes=vr_json_object_get_value(doc,root,"changes");
    bool ok=saved&&vr_json_value_is_object(doc,changes);
    bool same=ok;
    if(ok&&compare) {
        for(size_t i=0;same&&i<vr_json_value_size(doc,changes);++i) {
            const char *key=NULL;size_t len=0;vr_json_value v=NULL;
            if(!vr_json_object_entry_at(doc,changes,i,&key,&len,&v)||memchr(key,0,len)){same=false;break;}
            if((!strcmp(key,"subtitle")||!strcmp(key,"render"))&&vr_json_value_is_object(doc,v)) {
                vr_json_value parent=vr_json_object_get_value(doc,saved,key);
                for(size_t j=0;same&&j<vr_json_value_size(doc,v);++j) {
                    const char *name=NULL;size_t bytes=0;vr_json_value field=NULL;
                    if(!vr_json_object_entry_at(doc,v,j,&name,&bytes,&field)||memchr(name,0,bytes)||
                       !equal_field(doc,parent,name,field))same=false;
                }
            } else same=equal_field(doc,saved,key,v);
        }
    }
    vr_json_document_free(doc);
    if(!ok){vr_error_set(e,VR_ERROR_INTERNAL,"invalid workflow configuration projection");return false;}
    if(match)*match=same;
    return true;
}
/* Exact mode0 standalone restart: prior scalar/array/null retained; ordinary
 * standalone clears prior execution policy; selective inherits only the
 * original scheduler top-level removals and nested subtitle/render merge.
 * The operation-inbox insert is idempotent and receipt lookup is postcommit. */
bool vr_standalone_insert(vr_db_transaction *tx,const char *task,const char *overrides,bool selective,vr_db_result **row,vr_error *e) {
    static const char sql[]=
        "WITH prev AS (SELECT generation,configuration FROM vr2_workflows WHERE task_id=$1::uuid ORDER BY generation DESC LIMIT 1),"
        " base AS (SELECT COALESCE((SELECT generation FROM prev),0)+1 AS generation,"
        " COALESCE((SELECT configuration FROM prev),'{}'::jsonb) AS config),"
        " workflow AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        " SELECT gen_random_uuid(),$1::uuid,generation,'running','subtitle',"
        " CASE WHEN jsonb_typeof(config)<>'object' THEN config WHEN $3::boolean THEN"
        " ((config-ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'after_render_publish','after_render_input','subtitle_resume_plan']::text[])"
        " || ($2::jsonb-ARRAY['subtitle','render']::text[])"
        " || CASE WHEN ($2::jsonb) ? 'subtitle' THEN jsonb_build_object('subtitle',"
        " CASE WHEN jsonb_typeof(config->'subtitle')='object' AND jsonb_typeof(($2::jsonb)->'subtitle')='object'"
        " THEN (config->'subtitle')||(($2::jsonb)->'subtitle') ELSE ($2::jsonb)->'subtitle' END) ELSE '{}'::jsonb END"
        " || CASE WHEN ($2::jsonb) ? 'render' THEN jsonb_build_object('render',"
        " CASE WHEN jsonb_typeof(config->'render')='object' AND jsonb_typeof(($2::jsonb)->'render')='object'"
        " THEN (config->'render')||(($2::jsonb)->'render') ELSE ($2::jsonb)->'render' END) ELSE '{}'::jsonb END)"
        " - ARRAY['p1_first','parallel_echo','parallel_youdub','post_publish_p2','post_publish_auto_append']::text[]"
        " ELSE ((config-ARRAY['source_recovery','manual_download_only','manual_download_enqueued',"
        " 'after_render_publish','after_render_input','legacy_auto_runtime_profile','subtitle','render','selective_retranslate',"
        " 'subtitle_resume_plan','auto_publish','auto_publish_platforms','auto_dub_p2','dubbing','publish',"
        " 'auto_publish_dubbing_job_id']::text[])||$2::jsonb)"
        " - ARRAY['p1_first','parallel_echo','parallel_youdub','post_publish_p2','post_publish_auto_append']::text[] END"
        " FROM base RETURNING id,generation),"
        " job AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " SELECT gen_random_uuid(),id,$1::uuid,'subtitle',generation,'vr2:'||id::text||':subtitle:'||generation::text,'{}'::jsonb,5,'rust-v2'"
        " FROM workflow ON CONFLICT(operation_key) DO NOTHING RETURNING id),"
        " task AS (UPDATE tasks SET status='downloaded',error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid),"
        " event AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),id,NULL,'workflow.restarted_from_stage',jsonb_build_object('generation',generation,'stage','subtitle') FROM workflow)"
        " SELECT id::text FROM workflow";
    return vr_db_transaction_query(tx,sql,3,(const char*const[]){task,overrides,selective?"true":"false"},row,e);
}
int vr_standalone_receipt(vr_db_pool *db,const char *flow,bool selective,char **body,vr_error *e) {
    /* Rust restart_at commits then decodes WorkflowInfo as its own query.
     * No response from an insert CTE or guessed pending state. */
    static const char flow_sql[]=
        "SELECT CASE WHEN id IS NULL OR task_id IS NULL OR generation IS NULL OR state IS NULL OR current_stage IS NULL"
        " OR created_at IS NULL OR updated_at IS NULL OR NOT isfinite(created_at) OR NOT isfinite(updated_at)"
        " OR extract(year FROM created_at AT TIME ZONE 'UTC')>262142 OR extract(year FROM updated_at AT TIME ZONE 'UTC')>262142"
        " THEN 'invalid' ELSE " CONFIG_PROOF " END FROM vr2_workflows WHERE id=$1::uuid";
    static const char job_sql[]=
        "SELECT state,jsonb_build_object('job_id',id,'status',CASE WHEN state IN ('pending','awaiting') THEN 'queued' ELSE state END)::text"
        " FROM vr2_jobs WHERE workflow_id=$1::uuid AND stage='subtitle' ORDER BY created_at DESC LIMIT 1";
    vr_db_result *row=NULL;int code=500;*body=NULL;
    if(!vr_db_query_params(db,flow_sql,1,(const char*const[]){flow},&row,e))goto done;
    if(vr_db_result_rows(row)!=1U){vr_error_set(e,VR_ERROR_NOT_FOUND,"workflow %s",flow);code=404;goto done;}
    if(!proof_ok(vr_db_result_value(row,0U,0U,NULL),e))goto done;
    vr_db_result_free(row);row=NULL;
    if(!vr_db_query_params(db,job_sql,1,(const char*const[]){flow},&row,e))goto done;
    if(vr_db_result_rows(row)!=1U) {
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",selective?"selective subtitle stage not queued":"native subtitle stage not durably queued");
        code=502;goto done;
    }
    const char *state=vr_db_result_value(row,0U,0U,NULL);
    if(!state){vr_error_set(e,VR_ERROR_INTERNAL,"invalid subtitle state");goto done;}
    if(strcmp(state,"pending")&&strcmp(state,"awaiting")&&strcmp(state,"running")&&strcmp(state,"succeeded")&&(selective||strcmp(state,"failed"))) {
        if(selective)vr_error_set(e,VR_ERROR_CONFLICT,"subtitle stage state %s not ready",state);
        else vr_error_set(e,VR_ERROR_CONFLICT,"%s",!strcmp(state,"unknown")?"subtitle result is uncertain; do not reschedule":"native subtitle stage is not schedulable");
        code=409;goto done;
    }
    size_t n=0;const char *raw=vr_db_result_value(row,0U,1U,&n);
    if(!raw||!(*body=malloc(n+1U))){vr_error_set(e,VR_ERROR_INTERNAL,"subtitle result unavailable");goto done;}
    memcpy(*body,raw,n+1U);code=200;
done:
    vr_db_result_free(row);return code;
}
