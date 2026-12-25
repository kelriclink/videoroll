#define _POSIX_C_SOURCE 200809L
#include "videoroll/maintenance_cleanup_fixture.h"
#include "videoroll/storage.h"
#include "videoroll/terminal_native.h"
#include "videoroll/terminal_pending.h"
#include "videoroll/json.h"
#include "videoroll/crypto.h"
#include "videoroll/workdir_cleanup_lock.h"
#include <unistd.h>
#include "subtitle_request.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PLAN_ROWS_LIMIT 20000U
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
static const char page_sql[]=
 "SELECT t.id::text,t.updated_at::text,"
 " (EXISTS(SELECT 1 FROM assets a WHERE a.task_id=t.id) OR EXISTS(SELECT 1 FROM subtitles s WHERE s.task_id=t.id)),isfinite(t.updated_at)"
 " FROM tasks t WHERE t.status::text IN ('published','failed','canceled')"
 " AND (t.status::text<>'canceled' OR t.stopped_status IS NULL)"
 " AND ($1::timestamptz IS NULL OR (t.updated_at,t.id)>($1::timestamptz,$2::uuid))"
 " AND NOT EXISTS(SELECT 1 FROM dubbing_jobs d WHERE d.task_id=t.id AND d.status IN"
 " ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested','paused','preview_ready','needs_review'))"
 " AND NOT EXISTS(SELECT 1 FROM subtitle_jobs s WHERE s.task_id=t.id AND s.status::text IN('queued','running'))"
 " AND NOT EXISTS(SELECT 1 FROM render_jobs r WHERE r.task_id=t.id AND r.status::text IN('queued','running'))"
 " AND NOT EXISTS(SELECT 1 FROM operation_inbox o WHERE o.task_id=t.id AND o.status IN('pending','awaiting','running','processing','unknown'))"
 " AND NOT EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id AND w.state IN('running','paused','unknown'))"
 " ORDER BY t.updated_at,t.id LIMIT 128";
bool vr_cleanup_fixture_page(vr_db_pool *db,const char *after_time,const char *after_id,
    const atomic_bool *cancel,vr_cleanup_page *out,vr_error *e) {
    if(!out)return false;memset(out,0,sizeof(*out));int64_t end=deadline();
    if(!db||!active(cancel,end)||(after_time==NULL)!=(after_id==NULL)||
       (after_time&&(!*after_time||strlen(after_time)>=80U||!canonical_task(after_id))))return fail(e,"invalid cleanup page cursor");
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    const char *p[]={after_time,after_id};
    if(!begin(db,&tx,true,e)||!query(tx,page_sql,2,p,&r,e)||vr_db_result_rows(r)>VR_CLEANUP_PAGE)goto done;
    for(size_t i=0;i<vr_db_result_rows(r);++i){
        vr_cleanup_page_row *row=&out->rows[i];bool finite=false;
        if(!active(cancel,end)||!copy_text(r,i,0,row->id,sizeof(row->id))||!canonical_task(row->id)||
           !copy_text(r,i,1,row->updated,sizeof(row->updated))||!flag(r,i,2,&row->has_rows)||!flag(r,i,3,&finite)||!finite)goto done;
        ++out->count;
    }
    ok=active(cancel,end);
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(!ok){memset(out,0,sizeof(*out));if(e->code==VR_ERROR_NONE)fail(e,"cleanup page retained outside fixture bounds");}
    return ok;
}
void vr_cleanup_fixture_task_clear(vr_cleanup_task_plan *p) {
    if(!p)return;for(size_t i=0;i<p->count;++i)free(p->keys[i].key);memset(p,0,sizeof(*p));
}
static bool resource_key(const char *key,const char *task,bool *known) {
    *known=false;const char *slash=strchr(key,'/');
    size_t n=slash?(size_t)(slash-key):strlen(key);
    for(size_t i=0;i<sizeof(prefixes)/sizeof(prefixes[0]);++i)
        if(strlen(prefixes[i])==n&&!memcmp(key,prefixes[i],n))*known=true;
    if(!*known||!slash)return false;
    const char *second=strchr(slash+1,'/');char parsed[37];
    return second&&vr_subtitle_uuid(slash+1,(size_t)(second-slash-1),parsed)&&!strcmp(parsed,task);
}
static bool add_key(vr_cleanup_task_plan *out,const char *key,size_t n,bool explicit_row) {
    if(!key||n>1024U||memchr(key,0,n)||!vr_storage_key_valid(key,n))return false;
    for(size_t i=0;i<out->count;++i)if(strlen(out->keys[i].key)==n&&!memcmp(out->keys[i].key,key,n)){
        out->keys[i].explicit_row|=explicit_row;return true;
    }
    if(out->count==VR_CLEANUP_KEYS)return false;
    char *copy=malloc(n+1U);if(!copy)return false;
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
    *safe=true;if(!seen||!query(tx,sql,1,&task,&r,e)||vr_db_result_rows(r)>BATCH_LIMIT)goto done;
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
                if(count==BATCH_KEYS_LIMIT||!(seen[count]=strdup(keys[j]))){valid=false;break;}
                ++count;current=true;
            }
        }
        vr_json_document_free(doc);if(!valid)goto done;
        if(current){bool acceptable=false;if(!flag(r,i,1,&acceptable))goto done;*safe&=acceptable;}
    }
    ok=active(cancel,end);
done:
    for(size_t i=0;i<count;++i)free(seen[i]);free(seen);vr_db_result_free(r);return ok;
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
static bool plan_locked(vr_db_transaction *tx,const char *task,const char *const orphan_keys[],
    size_t orphan_count,const atomic_bool *cancel,vr_cleanup_task_plan *out,vr_error *e) {
    if(!out)return false;memset(out,0,sizeof(*out));int64_t end=deadline();
    if(!tx||!canonical_task(task)||orphan_count>VR_CLEANUP_KEYS||(!orphan_keys&&orphan_count)||!active(cancel,end))
        return fail(e,"invalid cleanup task plan fixture");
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
            if(!active(cancel,end)||!add_key(out,key,n,true))goto done;
        }
    }
    for(size_t i=0;i<orphan_count;++i){
        bool known=false;const char *key=orphan_keys[i];
        if(!active(cancel,end)||!key||!resource_key(key,task,&known)||!add_key(out,key,strlen(key),false))goto done;
    }
    /* Match original registered-native scan, not merely asset rows. Bound
     * the whole scan rather than silently truncate native candidates. */
    if(!query(tx,"SELECT CASE WHEN octet_length(storage_key)<=1024 THEN storage_key END FROM storage_objects WHERE state='live' AND starts_with(storage_key,'v2/') LIMIT 20001",0,NULL,&r,e)||
       vr_db_result_rows(r)>PLAN_ROWS_LIMIT)goto done;
    for(size_t i=0;i<vr_db_result_rows(r);++i){
        size_t n=0;const char *key=vr_db_result_value(r,i,0,&n);char owner[37];
        if(!active(cancel,end))goto done;
        if(!key)goto done;
        if(vr_terminal_native_key_task(key,n,owner)&&!strcmp(owner,task)&&!add_key(out,key,n,false))goto done;
    }
    if(!out->count){ok=true;goto done;}
    if(!command(tx,"LOCK TABLE assets, subtitles, storage_objects, storage_object_refs, render_executions IN SHARE ROW EXCLUSIVE MODE NOWAIT",e))goto done;
    out->reference_fence_observed=true;out->native_batch_safe=true;
    if(!strcmp(status,"published")&&!batch_safe(tx,task,cancel,end,&out->native_batch_safe,e))goto done;
    for(size_t i=0;i<out->count;++i){
        vr_cleanup_key *key=&out->keys[i];const char *p[]={key->key,task};bool answer=false,known=false;char owner[37];
        if(!active(cancel,end))goto done;
        if(!strncmp(key->key,"v2/",3U)){
            if(!out->native_batch_safe||!vr_terminal_native_key_task(key->key,strlen(key->key),owner)||strcmp(owner,task))continue;
            if(!query(tx,native_sql,2,p,&r,e)||!flag(r,0,0,&answer))goto done;
            if(answer)key->kind=VR_CLEANUP_NATIVE_SNAPSHOT;
        }else{
            bool belongs=resource_key(key->key,task,&known);
            if((known&&!belongs)||(!belongs&&!key->explicit_row))continue;
            if(!query(tx,foreign_sql,2,p,&r,e)||!flag(r,0,0,&answer))goto done;
            if(!answer)key->kind=VR_CLEANUP_LEGACY_SNAPSHOT;
        }
    }
    qsort(out->keys,out->count,sizeof(out->keys[0]),cmp_key);ok=active(cancel,end);
done:
    vr_db_result_free(r);
    if(!ok){vr_cleanup_fixture_task_clear(out);if(e->code==VR_ERROR_NONE)fail(e,"cleanup task candidate retained outside fixture bounds");}
    return ok;
}

bool vr_cleanup_fixture_task(vr_db_pool *db,const char *task,const char *const orphan_keys[],
    size_t orphan_count,const atomic_bool *cancel,vr_cleanup_task_plan *out,vr_error *e) {
    if(!out)return false;memset(out,0,sizeof(*out));vr_db_transaction *tx=NULL;
    bool ok=db&&begin(db,&tx,false,e)&&plan_locked(tx,task,orphan_keys,orphan_count,cancel,out,e);
    if(tx)vr_db_transaction_rollback(tx);return ok;
}
/* There is no cross-runtime atomic ownership fence yet. Even the original
 * operator opt-ins do not authorize the C mutation route. Keep this gate
 * fail-closed until every legacy and native producer is fenced. */
int vr_cleanup_production_gate(bool terminal,bool enabled,const char **detail) {
    if(!enabled){*detail=terminal?"terminal storage cleanup disabled; enable explicitly":"V1 workdir cleanup disabled; enable explicitly";return 409;}
    *detail="cleanup ownership fence not qualified; retained";return 409;
}
static bool fixture_marker(vr_db_transaction *tx,const char *marker,vr_error *e) {
    vr_db_result *r=NULL;bool yes=false;
    static const char sql[]="SELECT current_database()='postgres' AND inet_server_addr() IS NULL AND EXISTS("
      "SELECT 1 FROM app_settings WHERE key='b91.synthetic.cleanup' AND value_json=to_jsonb($1::text))";
    bool ok=marker&&query(tx,sql,1,&marker,&r,e)&&flag(r,0,0,&yes)&&yes;
    vr_db_result_free(r);return ok;
}
bool vr_cleanup_fixture_db_marker(vr_db_pool *db,vr_cleanup_fixture_fs *fs,vr_error *e){
    const char *marker=vr_cleanup_fixture_fs_marker(fs);vr_db_transaction *tx=NULL;
    bool ok=marker&&vr_cleanup_fixture_scope_db_verify_draft(fs,db,e)&&begin(db,&tx,true,e)&&vr_cleanup_fixture_db_identity_tx_draft(fs,db,tx,e)&&fixture_marker(tx,marker,e);
    if(tx)vr_db_transaction_rollback(tx);return ok;
}
#define TERMINAL_LOCK "orchestrator.storage_resource_cleanup"
static bool lease_check(vr_db_transaction *tx,const char *owner,vr_error *e) {
    vr_db_result *r=NULL;static const char sql[]="SELECT value_json->>'lock_until' FROM app_settings"
      " WHERE key='" TERMINAL_LOCK "' AND value_json->>'lock_owner'=$1 FOR UPDATE";
    struct timespec now;size_t n=0;bool ok=query(tx,sql,1,&owner,&r,e)&&vr_db_result_rows(r)==1U&&
       clock_gettime(CLOCK_REALTIME,&now)==0;
    const char *until=ok?vr_db_result_value(r,0,0,&n):NULL;
    ok=until&&vr_workdir_cleanup_lock_active(until,n,(int64_t)now.tv_sec,(uint32_t)now.tv_nsec);
    vr_db_result_free(r);return ok;
}
bool vr_cleanup_fixture_terminal_acquire(vr_db_pool *db,vr_cleanup_fixture_fs *fs,char owner[96],vr_error *e){
    const char *marker=vr_cleanup_fixture_fs_marker(fs);vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!owner||owner[0])return fail(e,"cleanup lease owner output must be empty");bool commit_attempted=false;unsigned char random[16];char hex[33];static const char digits[]="0123456789abcdef";
    if(!marker||!vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_TERMINAL,e)||!vr_crypto_random_bytes(random,sizeof(random))||!begin(db,&tx,false,e)||!vr_cleanup_fixture_db_identity_tx_draft(fs,db,tx,e)||!fixture_marker(tx,marker,e))goto done;
    for(size_t i=0;i<sizeof(random);++i){hex[i*2]=digits[random[i]>>4U];hex[i*2+1]=digits[random[i]&15U];}hex[32]=0;
    (void)snprintf(owner,96,"c-fixture:%ld:%s",(long)getpid(),hex);
    if(!command(tx,"INSERT INTO app_settings(key,value_json) VALUES('" TERMINAL_LOCK "','{}'::jsonb) ON CONFLICT(key) DO NOTHING",e)||
       !query(tx,"SELECT value_json->>'lock_owner',value_json->>'lock_until' FROM app_settings WHERE key='" TERMINAL_LOCK "' FOR UPDATE",0,NULL,&r,e)||
       vr_db_result_rows(r)!=1U)goto done;
    size_t n=0;const char *other=vr_db_result_value(r,0,0,NULL),*until=vr_db_result_value(r,0,1,&n);struct timespec now;
    if(clock_gettime(CLOCK_REALTIME,&now)!=0)goto done;
    if(other&&*other&&until&&vr_workdir_cleanup_lock_active(until,n,(int64_t)now.tv_sec,(uint32_t)now.tv_nsec))goto done;
    vr_db_result_free(r);r=NULL;
    /* Original default TTL, fixture-only. No production opt-in or env. */
    const char *p[]={owner};
    if(!query(tx,"UPDATE app_settings SET value_json=jsonb_set(jsonb_set(value_json,'{lock_owner}',to_jsonb($1::text)),"
      "'{lock_until}',to_jsonb(to_char((now()+interval '3600 seconds') AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'))),updated_at=now()"
      " WHERE key='" TERMINAL_LOCK "'",1,p,&r,e))goto done;
    unsigned long changed=0;
    if(!vr_db_result_affected_rows(r,&changed)||changed!=1U||!lease_check(tx,owner,e))goto done;
    commit_attempted=true;ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(ok&&!vr_cleanup_fixture_scope_note_lease_draft(fs,owner,e))ok=false;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(!ok){if(commit_attempted)vr_cleanup_fixture_scope_hold_lease_draft(fs,owner);else owner[0]=0;}return ok;
}
bool vr_cleanup_fixture_terminal_release(vr_db_pool *db,vr_cleanup_fixture_fs *fs,const char *owner,vr_error *e){
    const char *marker=vr_cleanup_fixture_fs_marker(fs);vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    if(!marker||!owner||strncmp(owner,"c-fixture:",10U)||!vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_TERMINAL,e)||!vr_cleanup_fixture_scope_note_lease_draft(fs,owner,e)||!begin(db,&tx,false,e)||!vr_cleanup_fixture_db_identity_tx_draft(fs,db,tx,e)||!fixture_marker(tx,marker,e))goto done;
    if(!query(tx,"UPDATE app_settings SET value_json=value_json-'lock_owner'-'lock_until',updated_at=now()"
       " WHERE key='" TERMINAL_LOCK "' AND value_json->>'lock_owner'=$1",1,&owner,&r,e))goto done;
    unsigned long changed=0;if(!vr_db_result_affected_rows(r,&changed)||changed!=1U)goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(ok)ok=vr_cleanup_fixture_scope_release_confirmed_draft(fs,owner,e);
    if(!ok)vr_cleanup_fixture_scope_hold_lease_draft(fs,owner);
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool affected(vr_db_transaction *tx,const char *sql,int n,const char *const p[],size_t *count,vr_error *e){
    vr_db_result *r=NULL;unsigned long value=0;bool ok=query(tx,sql,n,p,&r,e)&&vr_db_result_affected_rows(r,&value);
    vr_db_result_free(r);if(ok&&count)*count=(size_t)value;return ok;
}
/* Legacy pending ledger source port. Only a known original legacy key and
 * an explicit safe failure may call this inside the owned transaction.
 * The staged quarantine path is NOT an original pending key. */
bool vr_cleanup_fixture_pending(vr_db_transaction *tx,vr_cleanup_fixture_fs *fs,const char *owner,const char *task,const char *key,vr_error *e){
    bool known=false;
    if(!tx||!vr_cleanup_fixture_fence_owned_draft(fs,tx,e)||!owner||strncmp(owner,"c-fixture:",10U)||!canonical_task(task)||
       !fixture_marker(tx,vr_cleanup_fixture_fs_marker(fs),e)||!lease_check(tx,owner,e)||
       !key||strlen(key)>1024U||!resource_key(key,task,&known)||!known||!strncmp(key,"v2/",3U))return false;
    unsigned char bytes[1036],hash[32];char name[88];size_t n=strlen(key);
    memcpy(bytes,"filesystem",10U);bytes[10]=0;memcpy(bytes+11,key,n);
    if(!vr_crypto_sha256(bytes,n+11U,hash))return false;
    static const char digits[]="0123456789abcdef";memcpy(name,"storage.pending_delete.",23U);
    for(size_t i=0;i<32U;++i){name[23U+i*2U]=digits[hash[i]>>4U];name[24U+i*2U]=digits[hash[i]&15U];}name[87]=0;
    const char *p[]={name,key};
    return affected(tx,"INSERT INTO app_settings(key,value_json) VALUES($1,jsonb_build_object('storage_key',$2::text,"
      "'bucket','filesystem','reason','terminal_task_resource_cleanup','requested_at',to_char(now() AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')))"
      " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,updated_at=now()",2,p,NULL,e);
}
bool vr_cleanup_fixture_execute_task(vr_db_pool *db,vr_cleanup_fixture_fs *fs,const char *owner,const char *task,
    const atomic_bool *cancel,vr_cleanup_fixture_receipt *out,vr_error *e){
    if(!out||out->committed||out->commit_uncertain||out->rollback_incomplete||out->finalize_incomplete||
       out->matched_assets||out->matched_subtitles||out->deleted_assets||out->deleted_subtitles||out->deleted_objects||
       out->native_objects||out->retained||out->deleted_bytes)return fail(e,"cleanup receipt output must be empty");
    const char *marker=vr_cleanup_fixture_fs_marker(fs);vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    vr_cleanup_task_plan plan={0};char *orphans[VR_CLEANUP_KEYS]={0};size_t orphan_count=0;
    vr_cleanup_fixture_stage *stages[VR_CLEANUP_KEYS]={0};size_t staged=0;bool ok=false;
    if(!marker||!owner||strncmp(owner,"c-fixture:",10U)||!canonical_task(task)||
       !vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_TERMINAL,e)||!begin(db,&tx,false,e)||
       !vr_cleanup_fixture_producer_fence_draft(db,fs,tx,VR_CLEANUP_SCOPE_TERMINAL,cancel,e)||
       !fixture_marker(tx,marker,e)||!lease_check(tx,owner,e)||!vr_cleanup_fixture_fence_lease_draft(fs,tx,owner,e))goto done;
    if(!vr_cleanup_fixture_fs_orphans(fs,task,cancel,orphans,&orphan_count,e)||
       !plan_locked(tx,task,(const char *const*)orphans,orphan_count,cancel,&plan,e))goto done;
    if(!plan.parent_selected||!plan.parent_terminal||plan.parent_busy||!plan.reference_fence_observed){ok=true;goto done;}
    out->matched_assets=plan.assets;out->matched_subtitles=plan.subtitles;
    for(size_t i=0;i<plan.count;++i){
        vr_cleanup_key *key=&plan.keys[i];
        if(key->kind==VR_CLEANUP_HOLD){++out->retained;continue;}
        if(cancel&&atomic_load(cancel))goto done;
        const char *p[]={key->key,task};bool attached=false;
        if(key->kind==VR_CLEANUP_NATIVE_SNAPSHOT){
            if(!query(tx,"SELECT EXISTS(SELECT 1 FROM render_executions e JOIN assets a ON a.id=e.uploaded_asset_id WHERE a.storage_key=$1)",1,p,&r,e)||
               !flag(r,0,0,&attached))goto done;
            vr_db_result_free(r);r=NULL;
            if(attached){++out->retained;continue;}
        }
        /* Stage first, then exact original business rows; no production
         * claim. Missing/ambiguous paths conservatively retain. */
        vr_cleanup_fixture_stage *s=NULL;vr_error item={0};
        if(!vr_cleanup_fixture_stage_key(fs,key->key,cancel,&s,&item)){
            if(s){stages[staged++]=s;if(e)*e=item;goto done;}
            ++out->retained;continue;
        }
        stages[staged++]=s;size_t assets=0,subs=0;
        if(!affected(tx,"DELETE FROM subtitles WHERE storage_key=$1 AND task_id=$2::uuid",2,p,&subs,e)||
           !affected(tx,"DELETE FROM assets WHERE storage_key=$1 AND task_id=$2::uuid",2,p,&assets,e))goto done;
        if(key->kind==VR_CLEANUP_NATIVE_SNAPSHOT){
            size_t changed=0;
            if(!affected(tx,"DELETE FROM storage_object_refs WHERE storage_key=$1",1,p,NULL,e)||
               !affected(tx,"UPDATE storage_objects SET state='deleted',lease_until=NULL,updated_at=now() WHERE storage_key=$1 AND state='live'",1,p,&changed,e)||changed!=1U)goto done;
            ++out->native_objects;
        }
        out->deleted_assets+=assets;out->deleted_subtitles+=subs;
    }
    if(!vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_TERMINAL,e))goto done;
    if(!staged){ok=true;goto done;}
    if(!lease_check(tx,owner,e)||!vr_cleanup_fixture_fence_lease_draft(fs,tx,owner,e)||!fixture_marker(tx,marker,e)||!vr_cleanup_fixture_db_identity_tx_draft(fs,db,tx,e)||
       (cancel&&atomic_load(cancel))||!vr_cleanup_fixture_fence_commit_begin_draft(fs,tx,e))goto done;
    /* Commit API cannot distinguish failed/unknown delivery. Never restore
     * or finalize after an uncertain commit; preserve quarantine evidence. */
    out->committed=vr_db_transaction_commit(tx,e);tx=NULL;
    bool observed=vr_cleanup_fixture_fence_commit_end_draft(fs,out->committed,e);
    if(!out->committed||!observed){out->commit_uncertain=!out->committed;out->finalize_incomplete=out->committed;vr_cleanup_fixture_scope_hold_lease_draft(fs,owner);goto done;}
    for(size_t i=0;i<staged;++i){
        uint64_t bytes=0;
        if(vr_cleanup_fixture_finalize(&stages[i],&bytes,e)){
            ++out->deleted_objects;
            out->deleted_bytes=UINT64_MAX-out->deleted_bytes<bytes?UINT64_MAX:out->deleted_bytes+bytes;
        }else{++out->retained;out->finalize_incomplete=true;}
    }
    ok=!out->finalize_incomplete;
done:
    vr_db_result_free(r);
    if(tx){
        /* Restore in reverse while the original transaction/fence is
         * still owned; stopped supervisor keeps root exclusive even if
         * a failed SQL statement already released a DB lock. */
        for(size_t i=staged;i>0;--i)if(stages[i-1]&&!vr_cleanup_fixture_restore(&stages[i-1],e)){out->rollback_incomplete=true;ok=false;}
        vr_cleanup_fixture_fence_rollback_draft(fs,tx);vr_db_transaction_rollback(tx);
    }
    for(size_t i=0;i<staged;++i)vr_cleanup_fixture_stage_hold(&stages[i]);
    for(size_t i=0;i<orphan_count;++i)free(orphans[i]);vr_cleanup_fixture_task_clear(&plan);
    if(!out->committed){out->matched_assets=out->matched_subtitles=0;out->deleted_assets=out->deleted_subtitles=out->native_objects=out->deleted_objects=0;out->deleted_bytes=0;}
    return ok;
}
