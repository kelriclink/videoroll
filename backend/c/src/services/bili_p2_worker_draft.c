#define _POSIX_C_SOURCE 200809L
#include "videoroll/bili_p2_worker_draft.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>
#define OWNER "native_bilibili_p2"
struct vr_bili_p2_worker {
    vr_db_pool *db;vr_bili_p2_worker_operator op;
    char marker[37],publish[37],task[37],dub[37],key[1025],title[321],state[16],claimed[96],updated[96],finished[96],filename[201],attempt_string[16];
    char *operator_evidence;bool historical,resumed;
    int64_t aid,cid,first_cid;int32_t attempt;
    vr_bili_p2_source_proof proof;
    bool initial,upload_gate,submit_gate,upload_armed,upload_seen,before_edit,edit_armed,edit_seen,settled,poisoned,refs_clean;
    int64_t gate_started[2];
};
static bool authority(void){
#if defined(VR_ENABLE_QUALIFIED_BILI_P2_WORKER_DRAFT) && VR_ENABLE_QUALIFIED_BILI_P2_WORKER_DRAFT == 1
    return false; /* independent actual runtime registry issuer absent */
#else
    return false;
#endif
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool uuid(const char *s){if(!s||strlen(s)!=36)return false;for(size_t i=0;i<36;i++){char c=s[i];if(i==8||i==13||i==18||i==23){if(c!='-')return false;}else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}return true;}
static bool distinct(const char *a,const char *b){char x[128],y[128];ssize_t n=readlink(a,x,sizeof(x)),m=readlink(b,y,sizeof(y));return n>0&&m>0&&n<(ssize_t)sizeof(x)&&m<(ssize_t)sizeof(y)&&(n!=m||memcmp(x,y,(size_t)n));}
static bool scope(const char *marker,const vr_bili_p2_worker_operator *op,vr_error *e){
    return authority()&&uuid(marker)&&op&&op->current_actor&&distinct("/proc/self/ns/net","/proc/1/ns/net")&&
        distinct("/proc/self/ns/mnt","/proc/1/ns/mnt")&&op->current_actor(op->context,marker,e);
}
static bool own(vr_bili_p2_worker *p,const atomic_bool *c,vr_error *e){return p&&!p->poisoned&&!p->settled&&active(c)&&scope(p->marker,&p->op,e);}
static bool copy(char *d,size_t cap,const char *s){if(!s||!*s||strlen(s)>=cap)return false;memcpy(d,s,strlen(s)+1);return true;}
static bool positive(const char *s,int64_t *n){if(!s||!*s)return false;char *end=NULL;errno=0;long long v=strtoll(s,&end,10);if(errno||!end||*end||v<=0)return false;*n=(int64_t)v;return true;}
static bool filename(const char *s){if(!s||!*s||strlen(s)>200)return false;for(size_t i=0;s[i];i++){unsigned char c=(unsigned char)s[i];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c=='.'))return false;}return true;}
static bool bvid(const char *s){return s&&s[0]=='B'&&s[1]=='V'&&strlen(s)<=32;}
static const char *v(vr_db_result *r,size_t i){return vr_db_result_value(r,0,i,NULL);}
static bool q(vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_db_result **r,vr_error *e){vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,args,r,e);}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,vr_db_result **r,vr_error *e){return vr_db_transaction_begin(db,tx,e)&&q(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e);}
static bool commit(vr_db_transaction **tx,vr_error *e){vr_db_transaction *t=*tx;*tx=NULL;return vr_db_transaction_commit(t,e);}
static vr_bili_p2_claim_view view(vr_bili_p2_worker *p){return (vr_bili_p2_claim_view){p->publish,p->task,p->dub,p->key,p->title,p->state,p->claimed,p->updated,*p->filename?p->filename:NULL,p->operator_evidence,p->aid,p->cid,p->attempt,p->historical};}
static bool current_source(vr_bili_p2_worker *p,vr_error *e){
    vr_db_result *r=NULL;vr_bili_p2_claim_view w=view(p);
    bool enabled=vr_db_query_params(p->db,"SELECT COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'bilibili')='boolean' THEN (value_json->>'bilibili')::boolean ELSE true END FROM app_settings WHERE key='publish.platforms'),true)",
        0,NULL,&r,e)&&vr_db_result_rows(r)==1&&v(r,0)&&!strcmp(v(r,0),"t");
    vr_db_result_free(r);return enabled&&p->op.current_source(p->op.context,&w,&p->proof,e);
}
static vr_bili_p2_worker_result poison(vr_bili_p2_worker *p){if(p)p->poisoned=true;return VR_P2_WORKER_UNKNOWN_RETAINED;}
static bool captured(vr_bili_p2_worker *p,vr_db_result *r){
    int64_t attempt=0;
    if(vr_db_result_rows(r)!=1||!uuid(v(r,0))||!uuid(v(r,1))||!uuid(v(r,2))||!copy(p->publish,sizeof(p->publish),v(r,0))||
        !copy(p->task,sizeof(p->task),v(r,1))||!copy(p->dub,sizeof(p->dub),v(r,2))||!positive(v(r,3),&p->aid)||!copy(p->key,sizeof(p->key),v(r,4))||
        !copy(p->title,sizeof(p->title),v(r,5))||!v(r,6)||!positive(v(r,7),&attempt)||attempt>32||!copy(p->attempt_string,sizeof(p->attempt_string),v(r,7))||!v(r,10))return false;
    p->attempt=(int32_t)attempt;p->resumed=!strcmp(v(r,6),"uploaded");if(!p->resumed&&strcmp(v(r,6),"queued"))return false;
    p->historical=!strcmp(v(r,10),"rust-historical-p2-append");if(!p->historical&&strcmp(v(r,10),"rust-v2"))return false;
    if(v(r,8)&&(!filename(v(r,8))||!copy(p->filename,sizeof(p->filename),v(r,8))))return false;
    if(v(r,9)&&!positive(v(r,9),&p->cid))return false;
    if((p->resumed&&(!*p->filename||!p->cid))||(!p->resumed&&(*p->filename||p->cid)))return false;
    if(v(r,11)){if(strlen(v(r,11))>65536)return false;p->operator_evidence=strdup(v(r,11));if(!p->operator_evidence)return false;}
    if(v(r,13)&&!copy(p->finished,sizeof(p->finished),v(r,13)))return false;
    return true;
}
/* Exact original task/dub/aid/key/title/receipt/attempt/clock and state.
 * Claim clock is refreshed only by the owned admission transaction. */
static bool current(vr_bili_p2_worker *p,vr_db_transaction *tx,vr_db_result **r,vr_error *e){
    char aid[24],cid[24];snprintf(aid,sizeof(aid),"%" PRId64,p->aid);snprintf(cid,sizeof(cid),"%" PRId64,p->cid);
    return q(tx,"SELECT 1 FROM operation_inbox WHERE id=$1::uuid AND task_id=$2::uuid AND p2_dubbing_job_id=$3::uuid AND p2_aid=$4::bigint"
        " AND p2_output_video_key=$5 AND p2_title=$6 AND p2_state=$7 AND p2_attempt=$8::integer"
        " AND p2_claimed_at=$9::timestamptz AND p2_claimed_at>now()-interval '30 minutes' AND updated_at=$10::timestamptz"
        " AND p2_uploaded_filename IS NOT DISTINCT FROM $11::text AND p2_uploaded_cid IS NOT DISTINCT FROM $12::bigint"
        " AND p2_operator_evidence IS NOT DISTINCT FROM $13::text AND runtime_engine=$14 AND p2_finished_at IS NOT DISTINCT FROM $15::timestamptz"
        " AND ((runtime_engine='rust-v2' AND stage='publish') OR (runtime_engine='rust-historical-p2-append' AND status='completed' AND workflow_id IS NULL AND stage IS NULL)) FOR UPDATE",
        15,(const char *const[]){p->publish,p->task,p->dub,aid,p->key,p->title,p->state,p->attempt_string,p->claimed,p->updated,
        *p->filename?p->filename:NULL,p->cid?cid:NULL,p->operator_evidence,p->historical?"rust-historical-p2-append":"rust-v2",*p->finished?p->finished:NULL},r,e)&&vr_db_result_rows(*r)==1;
}
static bool fresh(vr_bili_p2_worker *p,const atomic_bool *c,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=own(p,c,e)&&begin(p->db,&tx,&r,e)&&current(p,tx,&r,e);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool set_clock(vr_bili_p2_worker *p,vr_db_result *r,bool terminal){
    if(vr_db_result_rows(r)!=1||!copy(p->claimed,sizeof(p->claimed),v(r,0))||!copy(p->updated,sizeof(p->updated),v(r,1)))return false;
    const char *finished=v(r,2);
    if(terminal)return finished&&!strcmp(finished,p->updated)&&copy(p->finished,sizeof(p->finished),finished);
    return *p->finished?(finished&&!strcmp(finished,p->finished)):finished==NULL;
}
vr_bili_p2_worker_result vr_bili_p2_worker_claim_draft(vr_db_pool *db,const char *marker,const vr_bili_p2_worker_operator *op,const atomic_bool *c,vr_bili_p2_worker **out,vr_error *e){
    if(!out||*out||!db||!active(c)||!scope(marker,op,e)||!op->prepare||!op->current_source||!op->observe_owner||!op->observe_upload||!op->observe_edit)return VR_P2_WORKER_HELD;
    vr_bili_p2_worker *p=calloc(1,sizeof(*p));if(!p)return VR_P2_WORKER_HELD;p->db=db;p->op=*op;memcpy(p->marker,marker,37);p->gate_started[0]=p->gate_started[1]=-1;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_bili_p2_worker_result result=VR_P2_WORKER_HELD;
    if(!begin(db,&tx,&r,e)||!q(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&r,e)||
        !q(tx,"SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false)",0,NULL,&r,e)||
        vr_db_result_rows(r)!=1||!v(r,0))goto out;
    if(!strcmp(v(r,0),"t")){result=VR_P2_WORKER_EMPTY;goto out;}
    if(strcmp(v(r,0),"f")||!q(tx,"SELECT id::text,task_id::text,p2_dubbing_job_id::text,p2_aid::text,CASE WHEN octet_length(p2_output_video_key)<=1024 THEN p2_output_video_key END,CASE WHEN octet_length(p2_title)<=320 THEN p2_title END,p2_state,p2_attempt::text,"
        " CASE WHEN octet_length(p2_uploaded_filename)<=200 THEN p2_uploaded_filename END,p2_uploaded_cid::text,runtime_engine,CASE WHEN octet_length(p2_operator_evidence)<=65536 THEN p2_operator_evidence END,"
        " (p2_operator_evidence IS NULL OR octet_length(p2_operator_evidence)<=65536) AND (p2_uploaded_filename IS NULL OR octet_length(p2_uploaded_filename)<=200)"
        " AND isfinite(p2_created_at) AND isfinite(updated_at) AND (p2_claimed_at IS NULL OR isfinite(p2_claimed_at)) AND (p2_finished_at IS NULL OR isfinite(p2_finished_at)),p2_finished_at::text"
        " FROM operation_inbox p WHERE p2_state IN ('queued','uploaded') AND ((runtime_engine='rust-v2' AND stage='publish') OR runtime_engine='rust-historical-p2-append')"
        " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_subtitle_syncs s WHERE s.publish_job_id=p.id AND s.state IN ('running','submitting'))"
        " ORDER BY p2_created_at LIMIT 1 FOR UPDATE SKIP LOCKED",0,NULL,&r,e))goto out;
    if(vr_db_result_rows(r)==0){result=VR_P2_WORKER_EMPTY;goto out;}
    if(vr_db_result_rows(r)!=1||!v(r,12)||strcmp(v(r,12),"t")||!captured(p,r)||!own(p,c,e))goto out;
    const char *next=p->resumed?"submitting":"uploading";
    if(!q(tx,"UPDATE operation_inbox SET p2_state=$2,p2_claimed_at=now(),updated_at=now() WHERE id=$1::uuid RETURNING p2_claimed_at::text,updated_at::text,p2_finished_at::text",
        2,(const char *const[]){p->publish,next},&r,e)||!set_clock(p,r,false)||!copy(p->state,sizeof(p->state),next)||!current(p,tx,&r,e)||!own(p,c,e))goto out;
    if(!commit(&tx,e)){*out=p;result=poison(p);goto out;}
    *out=p;result=VR_P2_WORKER_READY;
out:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);if(!*out){free(p->operator_evidence);free(p);}return result;
}
static bool rewrite(vr_bili_p2_worker *p,const char *state,const char *file,int64_t cid,const char *message,const atomic_bool *c,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char id[24];snprintf(id,sizeof(id),"%" PRId64,cid);
    bool terminal=!strcmp(state,"published")||!strcmp(state,"failed")||!strcmp(state,"unknown");
    char claimed[96];memcpy(claimed,p->claimed,sizeof(claimed));
    bool ok=own(p,c,e)&&begin(p->db,&tx,&r,e)&&current(p,tx,&r,e)&&
        q(tx,"UPDATE operation_inbox SET p2_state=$2::text,p2_uploaded_filename=COALESCE($3::text,p2_uploaded_filename),"
        " p2_uploaded_cid=COALESCE($4::bigint,p2_uploaded_cid),p2_last_error=$5::text,updated_at=now(),"
        " p2_finished_at=CASE WHEN $2::text IN ('published','failed','unknown') THEN now() ELSE p2_finished_at END"
        " WHERE id=$1::uuid RETURNING p2_claimed_at::text,updated_at::text,p2_finished_at::text",5,(const char *const[]){p->publish,state,file,cid?id:NULL,message},&r,e)&&
        set_clock(p,r,terminal)&&!strcmp(claimed,p->claimed)&&copy(p->state,sizeof(p->state),state)&&(!file||copy(p->filename,sizeof(p->filename),file));
    if(ok&&cid)p->cid=cid;
    if(ok)ok=current(p,tx,&r,e)&&q(tx,"SELECT 1 FROM operation_inbox WHERE id=$1::uuid AND p2_last_error IS NOT DISTINCT FROM $2::text FOR UPDATE",
        2,(const char *const[]){p->publish,message},&r,e)&&vr_db_result_rows(r)==1&&own(p,c,e)&&commit(&tx,e);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);if(!ok){p->poisoned=true;return false;}return true;
}
static vr_bili_p2_worker_result terminal(vr_bili_p2_worker *p,const char *state,const char *message,const atomic_bool *c,vr_error *e){
    if(!rewrite(p,state,NULL,0,message,c,e))return poison(p);p->settled=true;
    if(!strcmp(state,"unknown"))return VR_P2_WORKER_SETTLED_RETAINED;
    /* Original deletes ref after committed published/failed. Re-lock exact
     * terminal row before deleting so a concurrent new retry cannot lose pin. */
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=scope(p->marker,&p->op,e)&&active(c)&&begin(p->db,&tx,&r,e)&&
        current(p,tx,&r,e)&&
        q(tx,"DELETE FROM storage_object_refs WHERE owner_type='native_bilibili_p2' AND owner_id=$1::uuid",1,(const char *const[]){p->publish},&r,e)&&
        scope(p->marker,&p->op,e)&&active(c)&&commit(&tx,e);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);p->refs_clean=ok;return ok?VR_P2_WORKER_SETTLED:VR_P2_WORKER_SETTLED_RETAINED;
}
static bool json_i64_is(yyjson_val *v,int64_t expected){
    return yyjson_is_sint(v)?yyjson_get_sint(v)==expected:yyjson_is_uint(v)&&expected>=0&&yyjson_get_uint(v)==(uint64_t)expected;
}
static bool owner_read(vr_bili_p2_worker *p,vr_bili_p2_owner_stage stage,vr_bili_p2_owner_observation *o,const atomic_bool *c,vr_error *e){
    vr_bili_p2_claim_view w=view(p);
    if(!fresh(p,c,e)||!current_source(p,e)||!p->op.observe_owner(p->op.context,&w,stage,o,e)||!fresh(p,c,e)||!current_source(p,e))return false;
    if(o->aid!=p->aid||o->p1_cid<=0||o->pages<1||o->pages>2||!memchr(o->bvid,0,sizeof(o->bvid)))return false;
    if(p->proof.original_cid>0&&o->p1_cid!=p->proof.original_cid)return false;
    if(*p->proof.bvid&&strcmp(o->bvid,p->proof.bvid))return false;
    if(o->pages==2&&(!p->cid||o->p2_cid!=p->cid||o->p1_cid==o->p2_cid))return false;
    if(p->operator_evidence){
        yyjson_doc *d=yyjson_read(p->operator_evidence,strlen(p->operator_evidence),0);
        yyjson_val *r=d?yyjson_doc_get_root(d):NULL,*kind=yyjson_obj_get(r,"kind");
        const char *k=yyjson_get_str(kind);
        bool valid=true;
        if(k&&!strcmp(k,"resume_uploaded")){
            yyjson_val *a=yyjson_obj_get(r,"aid"),*c1=yyjson_obj_get(r,"p1_cid"),*c2=yyjson_obj_get(r,"p2_cid");
            valid=json_i64_is(a,p->aid)&&json_i64_is(c1,o->p1_cid)&&json_i64_is(c2,p->cid);
        }
        yyjson_doc_free(d);if(!valid)return false;
    }
    return true;
}
vr_bili_p2_worker_result vr_bili_p2_worker_initial_draft(vr_bili_p2_worker *p,const atomic_bool *c,vr_error *e){
    if(!own(p,c,e)||p->initial||!fresh(p,c,e))return VR_P2_WORKER_HELD;
    vr_bili_p2_claim_view w=view(p);
    if(!p->op.prepare(p->op.context,&w,&p->proof,e)||!fresh(p,c,e)||p->proof.aid!=p->aid||p->proof.historical!=p->historical||
        !memchr(p->proof.bvid,0,sizeof(p->proof.bvid))||!bvid(p->proof.bvid)||(p->historical&&p->proof.original_cid<=0))return poison(p);
    vr_bili_p2_owner_observation o={0};if(!owner_read(p,VR_BILI_P2_OWNER_INITIAL,&o,c,e))return poison(p);
    p->first_cid=o.p1_cid;p->initial=true;
    if(o.pages==2)return terminal(p,"published",NULL,c,e);
    return VR_P2_WORKER_READY;
}
static int64_t ms(void){struct timespec t;return clock_gettime(CLOCK_MONOTONIC,&t)==0?(int64_t)t.tv_sec*1000+t.tv_nsec/1000000:-1;}
static bool gate_config(const vr_bili_p2_gate_config *x){return x&&isfinite(x->base)&&isfinite(x->step)&&isfinite(x->cap)&&x->base>=1&&x->base<=3600&&x->step>=0&&x->step<=3600&&x->cap>=1&&x->cap<=3600;}
static bool number(const char *s,double *n){if(!s||!*s)return false;errno=0;char *end=NULL;double x=strtod(s,&end);if(errno||!end||*end||!isfinite(x))return false;*n=x;return true;}
vr_bili_p2_worker_result vr_bili_p2_worker_reserve_draft(vr_bili_p2_worker *p,bool upload,const vr_bili_p2_gate_config *cfg,const atomic_bool *c,unsigned *wait,vr_error *e){
    if(!wait||!own(p,c,e)||!p->initial||!gate_config(cfg)||!current_source(p,e))return VR_P2_WORKER_HELD;*wait=0;
    if(upload?(p->resumed||p->upload_gate||p->upload_armed||strcmp(p->state,"uploading")):
        (p->submit_gate||p->edit_armed||!p->cid||strcmp(p->state,"submitting")))return VR_P2_WORKER_HELD;
    size_t i=upload?0U:1U;int64_t now=ms();if(now<0)return poison(p);if(p->gate_started[i]<0)p->gate_started[i]=now;
    if(now-p->gate_started[i]>=600000)return vr_bili_p2_worker_fail_draft(p,c,e);
    const char *key=upload?"runtime.bilibili.throttle.upload":"runtime.bilibili.throttle.submit";
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;double clock=0,next=0;bool ok=false,ready=false;
    if(!begin(p->db,&tx,&r,e)||!q(tx,"SELECT pg_advisory_xact_lock(hashtextextended($1::text,0))",1,(const char *const[]){key},&r,e)||!current(p,tx,&r,e)||
        !q(tx,"UPDATE operation_inbox SET p2_claimed_at=now(),updated_at=now() WHERE id=$1::uuid RETURNING p2_claimed_at::text,updated_at::text,p2_finished_at::text",
            1,(const char *const[]){p->publish},&r,e)||!set_clock(p,r,false)||!current(p,tx,&r,e)||
        !q(tx,"SELECT EXTRACT(EPOCH FROM clock_timestamp())::double precision,COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'not_before')='number'"
            " THEN (value_json->>'not_before')::double precision END FROM app_settings WHERE key=$1),0::double precision)",1,(const char *const[]){key},&r,e)||
        vr_db_result_rows(r)!=1||!number(v(r,0),&clock)||!number(v(r,1),&next))goto out;
    double delay=next-clock;
    if(delay<=0){
        char base[40],step[40],cap[40],epoch[40];snprintf(base,sizeof(base),"%.17g",cfg->base);snprintf(step,sizeof(step),"%.17g",cfg->step);snprintf(cap,sizeof(cap),"%.17g",cfg->cap);snprintf(epoch,sizeof(epoch),"%.17g",clock);
        if(!q(tx,"INSERT INTO app_settings(key,value_json,version) VALUES($1,jsonb_build_object('not_before',$2::double precision+LEAST($5::double precision,"
            " $3::double precision+GREATEST((SELECT count(*) FROM tasks WHERE status::text='publishing')+(SELECT count(*) FROM vr2_bilibili_p2_appends WHERE state IN ('queued','uploaded','uploading','submitting'))-1,0)*$4::double precision)),1)"
            " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now()",
            5,(const char *const[]){key,epoch,base,step,cap},&r,e))goto out;
        ready=true;
    }else *wait=(unsigned)(fmax(0.05,fmin(2.0,delay))*1000.0);
    ok=current(p,tx,&r,e)&&own(p,c,e)&&commit(&tx,e);
out:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);if(!ok)return poison(p);
    if(ready){if(upload)p->upload_gate=true;else p->submit_gate=true;return VR_P2_WORKER_READY;}
    return VR_P2_WORKER_WAIT;
}
bool vr_bili_p2_worker_arm_upload_draft(vr_bili_p2_worker *p,const atomic_bool *c,vr_error *e){
    if(!own(p,c,e)||!p->initial||!p->upload_gate||p->upload_armed||p->resumed||strcmp(p->state,"uploading")||!fresh(p,c,e)||!current_source(p,e)||!fresh(p,c,e))return false;
    p->upload_armed=true;return true;
}
vr_bili_p2_worker_result vr_bili_p2_worker_upload_receipt_draft(vr_bili_p2_worker *p,const atomic_bool *c,vr_error *e){
    if(!own(p,c,e)||!p->upload_armed||p->upload_seen||!fresh(p,c,e)||!current_source(p,e))return VR_P2_WORKER_HELD;
    p->upload_seen=true;vr_bili_p2_claim_view w=view(p);vr_bili_p2_upload_observation o={0};
    if(!p->op.observe_upload(p->op.context,&w,&o,e)||!fresh(p,c,e)||!current_source(p,e))return poison(p);
    if(o.result==VR_BILI_P2_WIRE_NO_EFFECT)return terminal(p,"failed","P2 upload or creator-center verification failed; inspect redacted worker log",c,e);
    if(o.result!=VR_BILI_P2_WIRE_OK||o.cid<=0||o.cid==p->first_cid||!memchr(o.filename,0,sizeof(o.filename))||!filename(o.filename))
        return terminal(p,"unknown","P2 upload outcome unknown; manual verification required",c,e);
    if(!rewrite(p,"submitting",o.filename,o.cid,NULL,c,e))return poison(p);
    return VR_P2_WORKER_READY;
}
vr_bili_p2_worker_result vr_bili_p2_worker_before_edit_draft(vr_bili_p2_worker *p,const atomic_bool *c,vr_error *e){
    if(!own(p,c,e)||!p->submit_gate||p->before_edit||!p->cid||strcmp(p->state,"submitting"))return VR_P2_WORKER_HELD;
    vr_bili_p2_owner_observation o={0};if(!owner_read(p,VR_BILI_P2_OWNER_BEFORE_EDIT,&o,c,e)||o.p1_cid!=p->first_cid)
        return vr_bili_p2_worker_fail_draft(p,c,e);
    if(o.pages==2)return terminal(p,"published",NULL,c,e);
    p->before_edit=true;return VR_P2_WORKER_READY;
}
bool vr_bili_p2_worker_arm_edit_draft(vr_bili_p2_worker *p,const atomic_bool *c,vr_error *e){
    if(!own(p,c,e)||!p->before_edit||p->edit_armed||!fresh(p,c,e)||!current_source(p,e)||!rewrite(p,"submitting",NULL,0,NULL,c,e))return false;
    /* A confirmed durable marker consumes the one-use arm even when the
     * final freshness recheck fails. Never re-arm an ambiguous controller. */
    p->edit_armed=true;if(!fresh(p,c,e)){p->poisoned=true;return false;}return true;
}
vr_bili_p2_worker_result vr_bili_p2_worker_edit_receipt_draft(vr_bili_p2_worker *p,const atomic_bool *c,vr_error *e){
    if(!own(p,c,e)||!p->edit_armed||p->edit_seen||!fresh(p,c,e)||!current_source(p,e))return VR_P2_WORKER_HELD;
    p->edit_seen=true;vr_bili_p2_claim_view w=view(p);vr_bili_p2_edit_observation obs={0};
    if(!p->op.observe_edit(p->op.context,&w,&obs,e)||!fresh(p,c,e)||!current_source(p,e))return poison(p);
    if(obs.result!=VR_BILI_P2_WIRE_OK){
        char msg[150];const char *reason="P2 edit may have succeeded; verify author-side CID before resolving";
        if(obs.has_rejection_code){snprintf(msg,sizeof(msg),"Bilibili P2 edit explicitly rejected: code %" PRId64,obs.rejection_code);reason=msg;}
        return terminal(p,"unknown",reason,c,e);
    }
    vr_bili_p2_owner_observation o={0};if(owner_read(p,VR_BILI_P2_OWNER_AFTER_EDIT,&o,c,e)&&o.pages==2&&o.p1_cid==p->first_cid)
        return terminal(p,"published",NULL,c,e);
    return terminal(p,"unknown","P2 edit accepted; author-side CID confirmation pending",c,e);
}
vr_bili_p2_worker_result vr_bili_p2_worker_fail_draft(vr_bili_p2_worker *p,const atomic_bool *c,vr_error *e){
    if(!own(p,c,e)||!fresh(p,c,e))return VR_P2_WORKER_HELD;
    if(!strcmp(p->state,"uploading")&&!p->upload_armed)return terminal(p,"failed","P2 upload or creator-center verification failed; inspect redacted worker log",c,e);
    return terminal(p,"unknown","P2 edit outcome unknown; manual verification required",c,e);
}
bool vr_bili_p2_worker_expire_draft(vr_db_pool *db,const char *marker,const vr_bili_p2_worker_operator *op,const atomic_bool *c,size_t *count,vr_error *e){
    if(!count||*count||!db||!active(c)||!scope(marker,op,e))return false;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;unsigned long n=0;
    bool ok=begin(db,&tx,&r,e)&&q(tx,"UPDATE vr2_bilibili_p2_appends SET state='unknown',"
        " last_error='P2 worker stopped during external side effect; manual verification required',updated_at=now()"
        " WHERE state IN ('uploading','submitting') AND claimed_at<now()-interval '30 minutes'",0,NULL,&r,e)&&
        vr_db_result_affected_rows(r,&n)&&scope(marker,op,e)&&active(c)&&commit(&tx,e);
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);if(ok)*count=(size_t)n;return ok;
}
bool vr_bili_p2_worker_close_draft(vr_bili_p2_worker **ref,vr_error *e){
    if(!ref||!*ref||!authority())return false;vr_bili_p2_worker *p=*ref;
    if(p->poisoned||!p->settled||(!p->refs_clean&&strcmp(p->state,"unknown"))||!scope(p->marker,&p->op,e))return false;
    free(p->operator_evidence);free(p);*ref=NULL;return true;
}
