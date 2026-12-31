#define _POSIX_C_SOURCE 200809L
#include "videoroll/terminal_cleanup_plan.h"
#include "videoroll/storage.h"
#include "videoroll/terminal_native.h"
#include "videoroll/terminal_pending.h"
#include "videoroll/json.h"
#include "subtitle_request.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BATCH_LIMIT 1000U
#define BATCH_KEYS_LIMIT 4096U
#define BATCH_JSON_LIMIT (2U*1024U*1024U)
static const char *const prefixes[]={"raw","final","sub","work","log","meta","dub"};
static bool active(const atomic_bool *cancel,int64_t deadline) {
    struct timespec now;
    return (!cancel||!atomic_load(cancel))&&clock_gettime(CLOCK_MONOTONIC,&now)==0&&(int64_t)now.tv_sec<deadline;
}
static int64_t deadline(void) {
    struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC,&now)==0?(int64_t)now.tv_sec+15LL:-1;
}
static bool fail(vr_error *e,const char *text) {vr_error_set(e,VR_ERROR_CONFLICT,"%s",text);return false;}
static bool uuid(const char *s,char out[37]) {
    return s&&strlen(s)<=45U&&vr_subtitle_uuid(s,strlen(s),out);
}
static bool canonical_task(const char *s) {
    char out[37];return uuid(s,out)&&!strcmp(s,out);
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e) {
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,p,r,e);
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e) {
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,bool readonly,vr_error *e) {
    return vr_db_transaction_begin(db,tx,e)&&
        (!readonly||command(*tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY",e))&&
        command(*tx,"SET LOCAL statement_timeout='1000ms'",e)&&command(*tx,"SET LOCAL lock_timeout='250ms'",e);
}
static bool flag(vr_db_result *r,size_t row,size_t col,bool *out) {
    const char *s=vr_db_result_value(r,row,col,NULL);
    if(!s||(*s!='t'&&*s!='f')||s[1])return false;
    *out=*s=='t';return true;
}
static bool copy_text(vr_db_result *r,size_t row,size_t col,char *dst,size_t cap) {
    size_t n=0;const char *s=vr_db_result_value(r,row,col,&n);
    if(!s||n>=cap||memchr(s,0,n))return false;
    memcpy(dst,s,n);dst[n]=0;return true;
}
void vr_terminal_cleanup_plan_clear(vr_cleanup_task_plan *p) {
    if(!p)return;
    for(size_t i=0;i<p->count;++i)free(p->keys[i].key);
    memset(p,0,sizeof(*p));
}
bool vr_terminal_cleanup_resource_key(const char *key,const char *task,bool *known) {
    if(!key||!task||!known)return false;
    *known=false;const char *slash=strchr(key,'/');
    size_t n=slash?(size_t)(slash-key):strlen(key);
    for(size_t i=0;i<sizeof(prefixes)/sizeof(prefixes[0]);++i)
        if(strlen(prefixes[i])==n&&!memcmp(key,prefixes[i],n))*known=true;
    if(!*known||!slash)return false;
    const char *second=strchr(slash+1,'/');char parsed[37];
    return second&&vr_subtitle_uuid(slash+1,(size_t)(second-slash-1),parsed)&&!strcmp(parsed,task);
}
static bool no_memory(vr_error *e) {
    vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"cleanup plan allocation failed");return false;
}
static bool add_key(vr_cleanup_task_plan *out,const char *key,size_t n,bool explicit_row,vr_error *e) {
    if(!key||n>1024U||memchr(key,0,n)||!vr_storage_key_valid(key,n))return false;
    for(size_t i=0;i<out->count;++i)if(strlen(out->keys[i].key)==n&&!memcmp(out->keys[i].key,key,n)){
        out->keys[i].explicit_row|=explicit_row;return true;
    }
    if(out->count==VR_CLEANUP_KEYS)return false;
    char *copy=malloc(n+1U);if(!copy)return no_memory(e);
    memcpy(copy,key,n);copy[n]=0;out->keys[out->count++]=(vr_cleanup_key){copy,explicit_row,VR_CLEANUP_HOLD};return true;
}
static int cmp_key(const void *a,const void *b) {
    return strcmp(((const vr_cleanup_key*)a)->key,((const vr_cleanup_key*)b)->key);
}
static bool terminal(const char *status,bool stopped) {
    return !strcmp(status,"published")||!strcmp(status,"failed")||(!strcmp(status,"canceled")&&!stopped);
}
/* Batch currentness: latest target per platform/account, not latest batch.
 * Ignore original historical [] marker; malformed/noncurrent batches are
 * still shape-validated, as Rust iterates every row. */
static bool target_key(const vr_json_document *doc,vr_json_value target,char out[1042]) {
    const char *platform=NULL,*account=NULL,*key=NULL;size_t pn=0,an=0,kn=0;
    if(!vr_json_value_is_string(doc,vr_json_object_get_value(doc,target,"platform"),&platform,&pn)||
       memchr(platform,0,pn))return false;
    bool valid=false;static const char *const names[]={"bilibili","douyin","xiaohongshu","kuaishou"};
    for(size_t i=0;i<4U;++i)if(strlen(names[i])==pn&&!memcmp(platform,names[i],pn))valid=true;
    if(!valid)return false;
    if(!vr_json_value_is_string(doc,vr_json_object_get_value(doc,target,"account_id"),&account,&an)||!an){account="default";an=7U;}
    if(an>1024U||memchr(account,0,an)||pn+an+2U>1042U)return false;
    memcpy(out,platform,pn);out[pn]=':';memcpy(out+pn+1U,account,an);out[pn+1U+an]=0;
    if(vr_json_value_is_string(doc,vr_json_object_get_value(doc,target,"key"),&key,&kn)&&kn&&
       (kn!=pn+an+1U||memcmp(key,out,kn)))return false;
    return true;
}
static bool batch_safe(vr_db_transaction *tx,const char *task,const atomic_bool *cancel,int64_t end,bool *safe,vr_error *e) {
    static const char sql[]=
     "SELECT CASE WHEN octet_length(expected_targets::text)<=2097152 THEN expected_targets::text END,"
     " COALESCE(state='succeeded' AND finished_at IS NOT NULL AND isfinite(finished_at)"
     " AND finished_at<=now()-interval '24 hours' AND (cleanup_enqueued_at IS NULL OR isfinite(cleanup_enqueued_at)),false)"
     " FROM publish_batches WHERE task_id=$1::uuid ORDER BY created_at DESC,id DESC LIMIT 1001";
    vr_db_result *r=NULL;char **seen=calloc(BATCH_KEYS_LIMIT,sizeof(*seen));size_t count=0;bool ok=false;
    if(!seen)return no_memory(e);
    *safe=true;if(!query(tx,sql,1,&task,&r,e)||vr_db_result_rows(r)>BATCH_LIMIT)goto done;
    for(size_t i=0;i<vr_db_result_rows(r);++i){
        size_t n=0;const char *raw=vr_db_result_value(r,i,0,&n);vr_json_document *doc=NULL;
        if(!active(cancel,end)||!raw||!vr_json_parse(raw,n,BATCH_JSON_LIMIT,&doc,e))goto done;
        vr_json_value root=vr_json_root_value(doc);size_t len=vr_json_value_size(doc,root);
        if(!vr_json_value_is_array(doc,root)||len>64U){vr_json_document_free(doc);goto done;}
        bool current=false,valid=true;char keys[64][1042];
        for(size_t j=0;j<len&&valid;++j){
            valid=target_key(doc,vr_json_array_get_value(doc,root,j),keys[j]);
            for(size_t k=0;k<j&&valid;++k)if(!strcmp(keys[k],keys[j]))valid=false;
            if(!valid)break;
            bool prior=false;for(size_t k=0;k<count;++k)if(!strcmp(seen[k],keys[j])){prior=true;break;}
            if(!prior){
                if(count==BATCH_KEYS_LIMIT){valid=false;break;}
                if(!(seen[count]=strdup(keys[j]))){valid=no_memory(e);break;}
                ++count;current=true;
            }
        }
        vr_json_document_free(doc);if(!valid)goto done;
        if(current){bool acceptable=false;if(!flag(r,i,1,&acceptable))goto done;*safe&=acceptable;}
    }
    ok=active(cancel,end);
done:
    for(size_t i=0;i<count;++i)free(seen[i]);
    free(seen);
    vr_db_result_free(r);
    return ok;
}
bool vr_terminal_cleanup_batch_safe(vr_db_transaction *tx,const char *task,
    const atomic_bool *cancel,bool *safe,vr_error *e){
    if(!tx||!canonical_task(task)||!safe||!e)return false;
    int64_t end=deadline();
    return active(cancel,end)&&batch_safe(tx,task,cancel,end,safe,e);
}
static const char foreign_sql[]=
 "SELECT EXISTS(SELECT 1 FROM assets WHERE storage_key=$1 AND task_id<>$2::uuid)"
 " OR EXISTS(SELECT 1 FROM subtitles WHERE storage_key=$1 AND task_id<>$2::uuid)"
 " OR EXISTS(SELECT 1 FROM storage_object_refs WHERE storage_key=$1)"
 " OR EXISTS(SELECT 1 FROM storage_objects WHERE storage_key=$1)";
static const char native_sql[]=
 "SELECT EXISTS(SELECT 1 FROM storage_objects o WHERE o.storage_key=$1 AND o.state='live'"
 " AND (o.manual_hold_until IS NULL OR o.manual_hold_until<=now())"
 " AND NOT EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=$1"
 " AND NOT ((r.owner_type='task' AND r.owner_id=$2::uuid) OR"
 " (r.owner_type='workflow' AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=r.owner_id"
 " AND w.task_id=$2::uuid AND w.state IN ('succeeded','failed','canceled')))))"
 " AND NOT EXISTS(SELECT 1 FROM assets a WHERE a.storage_key=$1 AND a.task_id<>$2::uuid)"
 " AND NOT EXISTS(SELECT 1 FROM subtitles s WHERE s.storage_key=$1 AND s.task_id<>$2::uuid))";
static bool plan_locked(bool scheduled,vr_db_transaction *tx,const char *task,const char *const orphan_keys[],
    size_t orphan_count,const atomic_bool *cancel,vr_cleanup_task_plan *out,vr_error *e) {
    if(!out||!e)return false;
    vr_error_clear(e);
    memset(out,0,sizeof(*out));
    int64_t end=deadline();
    if(!active(cancel,end)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"cleanup plan interrupted");return false;
    }
    if(!tx||!canonical_task(task)||orphan_count>VR_CLEANUP_KEYS||(!orphan_keys&&orphan_count))
        return fail(e,"invalid cleanup task plan");
    vr_db_result *r=NULL;bool ok=false;
    char status[24];
    if(!query(tx,"SELECT status::text,stopped_status::text FROM tasks WHERE id=$1::uuid FOR UPDATE SKIP LOCKED",1,&task,&r,e))goto done;
    if(vr_db_result_rows(r)==0U){ok=true;goto done;}
    if(vr_db_result_rows(r)!=1U||!copy_text(r,0,0,status,sizeof(status)))goto done;
    out->parent_selected=true;out->parent_terminal=terminal(status,!vr_db_result_is_null(r,0,1));
    if(!out->parent_terminal){ok=true;goto done;}
    if(!vr_terminal_task_busy_snapshot(tx,task,&out->parent_busy,e))goto done;
    if(out->parent_busy){ok=true;goto done;}
    static const char *const source_sql[]={
      "SELECT CASE WHEN octet_length(storage_key)<=1024 THEN storage_key END FROM assets WHERE task_id=$1::uuid LIMIT 1001 FOR UPDATE",
      "SELECT CASE WHEN octet_length(storage_key)<=1024 THEN storage_key END FROM subtitles WHERE task_id=$1::uuid LIMIT 1001 FOR UPDATE"};
    for(size_t table=0;table<2U;++table){
        if(!query(tx,source_sql[table],1,&task,&r,e)||vr_db_result_rows(r)>VR_CLEANUP_KEYS)goto done;
        if(!table)out->assets=vr_db_result_rows(r);else out->subtitles=vr_db_result_rows(r);
        for(size_t i=0;i<vr_db_result_rows(r);++i){
            size_t n=0;const char *key=vr_db_result_value(r,i,0,&n);
            bool known=false;
            if(scheduled&&!vr_terminal_cleanup_resource_key(key,task,&known))continue;
            if(!active(cancel,end)||!add_key(out,key,n,true,e))goto done;
        }
    }
    for(size_t i=0;i<orphan_count;++i){
        bool known=false;const char *key=orphan_keys[i];
        if(!active(cancel,end)||!key||!vr_terminal_cleanup_resource_key(key,task,&known)||!add_key(out,key,strlen(key),false,e))goto done;
    }
    /* Match all UUID forms accepted by native_key_task. Filter by owner
     * before materialization so unrelated registered objects cannot exhaust
     * this task's 1000-key budget. The C parser still validates each key. */
    static const char native_keys[]=
        "SELECT CASE WHEN octet_length(storage_key)<=1024 THEN storage_key END "
        "FROM storage_objects WHERE state='live' AND starts_with(storage_key,'v2/') "
        "AND split_part(storage_key,'/',2) IN ('raw','sub','render','dubbing','artifacts','youtube-meta','subtitles') "
        "AND lower(split_part(storage_key,'/',3)) IN "
        "(lower($1),replace(lower($1),'-',''),'{'||lower($1)||'}','urn:uuid:'||lower($1)) LIMIT 1001";
    if(!scheduled&&(!query(tx,native_keys,1,&task,&r,e)||vr_db_result_rows(r)>VR_CLEANUP_KEYS))goto done;
    for(size_t i=0;!scheduled&&i<vr_db_result_rows(r);++i){
        size_t n=0;const char *key=vr_db_result_value(r,i,0,&n);char owner[37];
        if(!active(cancel,end))goto done;
        if(!key)goto done;
        if(vr_terminal_native_key_task(key,n,owner)&&!strcmp(owner,task)&&!add_key(out,key,n,false,e))goto done;
    }
    if(!out->count){ok=true;goto done;}
    if(!command(tx,"LOCK TABLE assets, subtitles, storage_objects, storage_object_refs, render_executions IN SHARE ROW EXCLUSIVE MODE NOWAIT",e))goto done;
    if(scheduled){
        /* Recheck after fencing, in case a pin appeared during enumeration. */
        if(!vr_terminal_task_busy_snapshot(tx,task,&out->parent_busy,e))goto done;
        if(out->parent_busy){ok=true;goto done;}
    }
    out->reference_fence_observed=true;out->native_batch_safe=true;
    if(!strcmp(status,"published")&&!batch_safe(tx,task,cancel,end,&out->native_batch_safe,e))goto done;
    if(scheduled&&!out->native_batch_safe){ok=true;goto done;}
    for(size_t i=0;i<out->count;++i){
        vr_cleanup_key *key=&out->keys[i];const char *p[]={key->key,task};bool answer=false,known=false;char owner[37];
        if(!active(cancel,end))goto done;
        if(!strncmp(key->key,"v2/",3U)){
            if(!out->native_batch_safe||!vr_terminal_native_key_task(key->key,strlen(key->key),owner)||strcmp(owner,task))continue;
            if(!query(tx,native_sql,2,p,&r,e)||!flag(r,0,0,&answer))goto done;
            if(answer)key->kind=VR_CLEANUP_NATIVE_SNAPSHOT;
        }else{
            bool belongs=vr_terminal_cleanup_resource_key(key->key,task,&known);
            if((known&&!belongs)||(!belongs&&!key->explicit_row))continue;
            if(!query(tx,foreign_sql,2,p,&r,e)||!flag(r,0,0,&answer))goto done;
            if(scheduled&&!answer&&(!query(tx,"SELECT EXISTS(SELECT 1 FROM app_settings WHERE "
                "starts_with(key,'storage.pending_delete.') AND value_json->>'storage_key'=$1)",
                1,p,&r,e)||!flag(r,0,0,&answer)))goto done;
            if(!answer)key->kind=VR_CLEANUP_LEGACY_SNAPSHOT;
        }
    }
    qsort(out->keys,out->count,sizeof(out->keys[0]),cmp_key);ok=active(cancel,end);
done:
    vr_db_result_free(r);
    if(!ok){
        vr_terminal_cleanup_plan_clear(out);
        if(e->code==VR_ERROR_NONE&&!active(cancel,end))vr_error_set(e,VR_ERROR_UNAVAILABLE,"cleanup plan interrupted");
        if(e->code==VR_ERROR_NONE)fail(e,"invalid or oversized cleanup candidate");
    }
    return ok;
}

bool vr_terminal_cleanup_plan_locked(vr_db_transaction *tx,const char *task,const char *const keys[],
    size_t count,const atomic_bool *cancel,vr_cleanup_task_plan *out,vr_error *e){
    return plan_locked(false,tx,task,keys,count,cancel,out,e);
}
bool vr_terminal_cleanup_legacy_locked(vr_db_transaction *tx,const char *task,const char *const keys[],
    size_t count,const atomic_bool *cancel,vr_cleanup_task_plan *out,vr_error *e){
    return plan_locked(true,tx,task,keys,count,cancel,out,e);
}
bool vr_terminal_cleanup_plan_read(vr_db_pool *db,const char *task,const char *const orphan_keys[],
    size_t orphan_count,const atomic_bool *cancel,vr_cleanup_task_plan *out,vr_error *e) {
    if(!out||!e)return false;
    vr_error_clear(e);
    memset(out,0,sizeof(*out));
    vr_db_transaction *tx=NULL;
    bool ok=db&&begin(db,&tx,false,e)&&vr_terminal_cleanup_plan_locked(tx,task,orphan_keys,orphan_count,cancel,out,e);
    if(tx)vr_db_transaction_rollback(tx);
    return ok;
}
