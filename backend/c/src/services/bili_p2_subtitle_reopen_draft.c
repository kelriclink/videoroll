#define _POSIX_C_SOURCE 200809L
#include "videoroll/bili_p2_subtitle_reopen_draft.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#define KEY_MAX 1024U
/* Exact digest of every physical operation column EXCEPT the original
 * eight intended reconciliation changes. Never transfer raw P1 receipt,
 * task payload, credential or submitted-track document out of PostgreSQL. */
#define KEEP "encode(sha256(convert_to((to_jsonb(i)-ARRAY['bili_sync_parts','bili_sync_state','bili_sync_attempts','bili_sync_next_attempt_at','bili_sync_lease_token','bili_sync_lease_until','bili_sync_reference_deadline','updated_at']::text[])::text,'UTF8')),'hex')"
static bool authority(void){
#if defined(VR_ENABLE_QUALIFIED_BILI_P2_SUBTITLE_REOPEN_DRAFT) && VR_ENABLE_QUALIFIED_BILI_P2_SUBTITLE_REOPEN_DRAFT == 1
    return false; /* actual independent registry issuer absent */
#else
    return false;
#endif
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool uuid(const char *s){
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;i++){char c=s[i];if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}return true;
}
static bool distinct(const char *a,const char *b){
    char x[128],y[128];ssize_t n=readlink(a,x,sizeof(x)),m=readlink(b,y,sizeof(y));
    return n>0&&m>0&&n<(ssize_t)sizeof(x)&&m<(ssize_t)sizeof(y)&&(n!=m||memcmp(x,y,(size_t)n));
}
static bool scope(vr_db_pool *db,const char *marker,const vr_bili_p2_subtitle_reopen_operator *op,const atomic_bool *c,vr_error *e){
    return authority()&&db&&active(c)&&uuid(marker)&&op&&op->current_actor&&distinct("/proc/self/ns/net","/proc/1/ns/net")&&
        distinct("/proc/self/ns/mnt","/proc/1/ns/mnt")&&op->current_actor(op->context,db,marker,e);
}
static bool digest(const char *s){if(!s||strlen(s)!=64U)return false;for(size_t i=0;i<64U;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;return true;}
static bool copy(char *d,size_t cap,const char *s){if(!s||!*s||strlen(s)>=cap)return false;memcpy(d,s,strlen(s)+1U);return true;}
static const char *v(vr_db_result *r,size_t c){return vr_db_result_value(r,0,c,NULL);}
typedef struct {vr_db_pool *db;const char *marker;const vr_bili_p2_subtitle_reopen_operator *op;const atomic_bool *cancel;} private_scope;
static bool q(const private_scope *a,vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return scope(a->db,a->marker,a->op,a->cancel,e)&&vr_db_transaction_query(tx,sql,n,args,r,e);
}
static bool begin(const private_scope *a,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return scope(a->db,a->marker,a->op,a->cancel,e)&&vr_db_transaction_begin(a->db,tx,e)&&q(a,*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e);
}
static bool commit(vr_db_transaction **tx,vr_error *e){vr_db_transaction *t=*tx;*tx=NULL;return vr_db_transaction_commit(t,e);}
static bool one(vr_db_result *r){unsigned long n=0;return vr_db_result_affected_rows(r,&n)&&n==1;}
static bool timeline_key(const char *source,char out[KEY_MAX+1U]){
    static const char tail[]="/subtitle.srt";size_t n=strlen(source),m=sizeof(tail)-1U;
    if(n<m||memcmp(source+n-m,tail,m))return false;
    int k=snprintf(out,KEY_MAX+1U,"%.*s/segments.json",(int)(n-m),source);return k>0&&(unsigned)k<=KEY_MAX;
}
static bool pin_present(const private_scope *a,vr_db_transaction *tx,const char *source,const char *id,vr_db_result **r,vr_error *e){
    return q(a,tx,"SELECT EXISTS(SELECT 1 FROM storage_object_refs r JOIN storage_objects o ON o.storage_key=r.storage_key"
        " WHERE r.storage_key=$1 AND r.owner_type='bilibili_subtitle' AND r.owner_id=$2::uuid AND r.role='native_srt' AND o.state='live')",
        2,(const char *const[]){source,id},r,e)&&vr_db_result_rows(*r)==1&&v(*r,0)&&!strcmp(v(*r,0),"t");
}
static bool pin(const private_scope *a,vr_db_transaction *tx,const char *source,const char *id,vr_db_result **r,vr_error *e){
    /* Object row remains locked live. Existing same role is a no-op. */
    return q(a,tx,"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES($1,'bilibili_subtitle',$2::uuid,'native_srt') ON CONFLICT DO NOTHING",
        2,(const char *const[]){source,id},r,e)&&pin_present(a,tx,source,id,r,e);
}
typedef enum {ROW_HELD,ROW_REOPENED,ROW_SKIPPED,ROW_UNKNOWN} row_result;
static row_result process(vr_db_pool *db,const char *marker,const vr_bili_p2_subtitle_reopen_operator *op,const char *id,const char *task,const char *dub,const atomic_bool *c,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;row_result result=ROW_HELD;
    char source[KEY_MAX+1U],linked[KEY_MAX+1U],prior[16],kept[65];bool write_attempted=false,timeline_pinned=false;
    private_scope authority_scope={db,marker,op,c};
    if(!scope(db,marker,op,c,e)||!uuid(id)||!uuid(task)||!uuid(dub)||!begin(&authority_scope,&tx,&r,e))goto out;
    /* Match Rust GC-vs-pin lock order: first exact source storage object,
     * then physical publish operation row. No filesystem read. */
    if(!q(&authority_scope,tx,"SELECT CASE WHEN octet_length(o.storage_key)<=1024 THEN o.storage_key END FROM storage_objects o"
        " JOIN vr2_bilibili_subtitle_syncs s ON s.source_key=o.storage_key JOIN vr2_dubbing_runs r ON r.source_srt_key=s.source_key"
        " WHERE s.publish_job_id=$1::uuid AND s.task_id=$2::uuid AND r.job_id=$3::uuid AND r.task_id=$2::uuid AND o.state='live'"
        " FOR UPDATE OF o LIMIT 1",3,(const char *const[]){id,task,dub},&r,e))goto out;
    if(vr_db_result_rows(r)==0){result=ROW_SKIPPED;goto finish;}
    if(vr_db_result_rows(r)!=1||!copy(source,sizeof(source),v(r,0)))goto out;
    /* Both original views are fields on the SAME operation row. Recheck
     * candidate after object lock; preserve exact P1 receipt and track proof.
     * No eligible running/submitting/unknown/failed state is writable. */
    const char *keys[]={id,task,dub,source};
    if(!q(&authority_scope,tx,"SELECT i.bili_sync_state," KEEP " FROM operation_inbox i WHERE i.id=$1::uuid AND i.task_id=$2::uuid"
        " AND i.runtime_engine='rust-v2' AND i.stage='publish' AND i.p2_state='published' AND i.p2_dubbing_job_id=$3::uuid"
        " AND i.bili_sync_source_key=$4 AND i.bili_sync_parts=1 AND i.bili_sync_state IN ('submitted','pending','retry') FOR UPDATE",
        4,keys,&r,e))goto out;
    if(vr_db_result_rows(r)==0){result=ROW_SKIPPED;goto finish;}
    if(vr_db_result_rows(r)!=1||!copy(prior,sizeof(prior),v(r,0))||!digest(v(r,1))||!copy(kept,sizeof(kept),v(r,1)))goto out;
    const char *next=!strcmp(prior,"submitted")?"pending":prior;
    if(!scope(db,marker,op,c,e))goto out;
    write_attempted=true; /* void rollback is not a confirmed no-effect receipt */
    if(!q(&authority_scope,tx,"UPDATE operation_inbox SET bili_sync_parts=2,bili_sync_state=CASE WHEN bili_sync_state='submitted' THEN 'pending' ELSE bili_sync_state END,"
        " bili_sync_attempts=0,bili_sync_next_attempt_at=now(),bili_sync_lease_token=NULL,bili_sync_lease_until=NULL,"
        " bili_sync_reference_deadline=now()+interval '7 days',updated_at=now() WHERE id=$1::uuid AND task_id=$2::uuid"
        " AND runtime_engine='rust-v2' AND stage='publish' AND p2_state='published' AND p2_dubbing_job_id=$3::uuid"
        " AND bili_sync_source_key=$4 AND bili_sync_parts=1 AND bili_sync_state IN ('submitted','pending','retry')",
        4,keys,&r,e)||!one(r))goto out;
    if(!pin(&authority_scope,tx,source,id,&r,e))goto out;
    /* Original retain_timeline optional exact suffix and owned live asset. */
    if(timeline_key(source,linked)){
        if(!q(&authority_scope,tx,"SELECT o.storage_key FROM storage_objects o JOIN assets a ON a.storage_key=o.storage_key"
            " WHERE o.storage_key=$1 AND a.task_id=$2::uuid AND a.kind::text='segments_json' AND o.state='live' FOR UPDATE OF o LIMIT 1",
            2,(const char *const[]){linked,task},&r,e))goto out;
        if(vr_db_result_rows(r)==1){
            if(!v(r,0)||strcmp(v(r,0),linked)||!pin(&authority_scope,tx,linked,id,&r,e))goto out;timeline_pinned=true;
        }else if(vr_db_result_rows(r)!=0)goto out;
    }else {
        /* Distinguish a valid suffix with an unrepresentable resulting key
         * from no matching suffix, so a required pin is never omitted. */
        static const char tail[]="/subtitle.srt";size_t n=strlen(source),m=sizeof(tail)-1U;
        if(n>=m&&!memcmp(source+n-m,tail,m))goto out;
    }
    /* Exact post-write physical reread: every non-mutated column incl
     * result_json, P2 receipt, submitted P1 track proof, inflight fields,
     * source identity, last_error, account/job state stays intact. */
    if(!q(&authority_scope,tx,"SELECT " KEEP ",i.bili_sync_state,i.bili_sync_parts=2 AND i.bili_sync_attempts=0"
        " AND i.bili_sync_next_attempt_at=now() AND i.bili_sync_lease_token IS NULL AND i.bili_sync_lease_until IS NULL"
        " AND i.bili_sync_reference_deadline=now()+interval '7 days' AND i.updated_at=now() FROM operation_inbox i"
        " WHERE i.id=$1::uuid AND i.task_id=$2::uuid AND i.runtime_engine='rust-v2' AND i.stage='publish'"
        " AND i.p2_state='published' AND i.p2_dubbing_job_id=$3::uuid AND i.bili_sync_source_key=$4 FOR UPDATE",
        4,keys,&r,e)||vr_db_result_rows(r)!=1||!v(r,0)||strcmp(v(r,0),kept)||!v(r,1)||strcmp(v(r,1),next)||!v(r,2)||strcmp(v(r,2),"t"))goto out;
    if(!pin_present(&authority_scope,tx,source,id,&r,e)||(timeline_pinned&&!pin_present(&authority_scope,tx,linked,id,&r,e)))goto out;
    result=ROW_REOPENED;
finish:
    if(!scope(db,marker,op,c,e)){result=ROW_HELD;goto out;}
    if(!commit(&tx,e))result=ROW_UNKNOWN;
out:vr_db_result_free(r);if(tx){vr_db_transaction_rollback(tx);if(write_attempted)result=ROW_UNKNOWN;}return result;
}
vr_bili_p2_subtitle_reopen_result vr_bili_p2_subtitle_reopen_draft(vr_db_pool *db,const char *marker,const vr_bili_p2_subtitle_reopen_operator *op,int64_t limit,
    const atomic_bool *cancel,vr_bili_p2_subtitle_reopen_receipt *receipt,vr_error *e){
    if(!receipt||receipt->candidates||receipt->reopened||receipt->skipped||receipt->unknown_publish[0]||receipt->unknown_task[0]||receipt->unknown_dubbing[0]||!db||!scope(db,marker,op,cancel,e))return VR_P2_SUBTITLE_REOPEN_HELD;
    /* The candidate query only returns UUIDs; no user/track/provider data. */
    char cap[8];int64_t n=limit<1?1:limit>100?100:limit;snprintf(cap,sizeof(cap),"%d",(int)n);
    vr_db_result *rows=NULL;vr_error hidden={0};
    if(e)vr_error_set(e,VR_ERROR_CONFLICT,"P2 subtitle reconciliation private outcome held");e=&hidden;
    if(!scope(db,marker,op,cancel,e)||!vr_db_query_params(db,"SELECT a.publish_job_id::text,a.task_id::text,a.dubbing_job_id::text FROM vr2_bilibili_p2_appends a"
        " JOIN vr2_bilibili_subtitle_syncs s ON s.publish_job_id=a.publish_job_id WHERE a.state='published' AND s.expected_parts=1"
        " AND s.state IN ('submitted','pending','retry') ORDER BY a.finished_at LIMIT $1::bigint",
        1,(const char *const[]){cap},&rows,e)){vr_db_result_free(rows);return VR_P2_SUBTITLE_REOPEN_HELD;}
    size_t total=vr_db_result_rows(rows);if(total>(size_t)n){vr_db_result_free(rows);return VR_P2_SUBTITLE_REOPEN_HELD;}
    receipt->candidates=total;
    vr_bili_p2_subtitle_reopen_result result=VR_P2_SUBTITLE_REOPEN_OK;
    for(size_t i=0;i<total;i++){
        const char *id=vr_db_result_value(rows,i,0,NULL),*task=vr_db_result_value(rows,i,1,NULL),*dub=vr_db_result_value(rows,i,2,NULL);
        row_result row=process(db,marker,op,id,task,dub,cancel,e);
        if(row==ROW_REOPENED)receipt->reopened++;
        else if(row==ROW_SKIPPED)receipt->skipped++;
        else {
            if(row==ROW_UNKNOWN){
                /* Unknown is possible only after validated IDs and tx begin. */
                if(uuid(id)&&uuid(task)&&uuid(dub)){memcpy(receipt->unknown_publish,id,37U);memcpy(receipt->unknown_task,task,37U);memcpy(receipt->unknown_dubbing,dub,37U);}
                result=VR_P2_SUBTITLE_REOPEN_UNKNOWN_RETAINED;
            }else result=VR_P2_SUBTITLE_REOPEN_HELD;
            break;
        }
    }
    vr_db_result_free(rows);return result;
}
