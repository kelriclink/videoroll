#define _GNU_SOURCE
#include "videoroll/terminal_cleanup_scan.h"
#include "videoroll/error_policy.h"
#include "videoroll/terminal_cleanup_fs.h"
#include "videoroll/terminal_cleanup_lock.h"
#include "videoroll/terminal_cleanup_plan.h"
#include "videoroll/terminal_cleanup_stage.h"
#include "storage_retention_sql.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LOCK_KEY "'orchestrator.storage_resource_cleanup'"
#define OWNED " key=" LOCK_KEY " AND value_json->>'lock_owner'=$1 AND (value_json->>'lock_until')::timestamptz>clock_timestamp()"
/* Same eligibility at discovery and under the parent lock. Missing/invalid
 * published TTL is zero, never an implicit permission to remove media. */
#define ELIGIBLE " isfinite(t.updated_at) AND ((t.status::text='failed' AND t.updated_at<=now()-$1::bigint*interval '1 second')" \
    " OR ((t.status::text='published' OR (t.status::text='canceled' AND t.stopped_status IS NULL))" \
    " AND days>0 AND t.updated_at<=now()-days*interval '86400 seconds'))"

static const char page_sql[]=VR_STORAGE_RETENTION_CTE
    ", checkpoint AS (SELECT value_json->>'rust_scan_after_at' AS stamp,value_json->>'rust_scan_after_id' AS task"
    " FROM app_settings WHERE key=" LOCK_KEY ")"
    " SELECT t.id::text,to_char(t.updated_at AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'),"
    " EXISTS(SELECT 1 FROM assets WHERE task_id=t.id AND NOT starts_with(storage_key,'v2/')) OR"
    " EXISTS(SELECT 1 FROM subtitles WHERE task_id=t.id AND NOT starts_with(storage_key,'v2/'))"
    " FROM tasks t CROSS JOIN parsed CROSS JOIN checkpoint WHERE" ELIGIBLE
    " AND CASE WHEN pg_input_is_valid(stamp,'timestamptz') AND pg_input_is_valid(task,'uuid')"
    " THEN (t.updated_at,t.id)>(stamp::timestamptz,task::uuid) ELSE true END"
    " ORDER BY t.updated_at,t.id LIMIT $2::int";

typedef struct {
    vr_db_pool *db;
    vr_terminal_cleanup_lease lease;
    const volatile sig_atomic_t *stop;
    int root;
    char failed[32];
    size_t scanned,matched,removed,deferred;
} scan;
typedef struct {char id[37],stamp[80];bool has_rows;} candidate;

static bool enabled(const char *name){
    const char *v=getenv(name);
    return v&&(!strcmp(v,"true")||!strcmp(v,"1"));
}
bool vr_terminal_scan_enabled(void){
    return enabled("VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP")&&enabled("VIDEOROLL_V2_ALLOW_V1_SCHEDULED_CLEANUP");
}
static int setting(const char *name,int fallback,int min,int max){
    const char *v=getenv(name);
    if(!v||!*v||isspace((unsigned char)*v))return fallback;
    char *end=NULL;errno=0;
    long long n=strtoll(v,&end,10);
    if(errno||*end)return fallback;
    return n<min?min:n>max?max:(int)n;
}
static bool running(scan *s){return !s->stop||!*s->stop;}
static bool renew(void *ctx,vr_error *e){
    scan *s=ctx;
    return vr_terminal_cleanup_renew(s->db,&s->lease,e);
}
static bool due(scan *s,bool *ready,vr_error *e){
    vr_db_result *r=NULL;
    bool ok=vr_db_query_params(s->db,"SELECT CASE WHEN pg_input_is_valid(due,'timestamptz') THEN due::timestamptz<=now() ELSE true END"
        " FROM (SELECT value_json->>'rust_scan_next_due_at' AS due FROM app_settings WHERE key=" LOCK_KEY ") d",0,NULL,&r,e);
    if(ok)*ready=!vr_db_result_rows(r)||!strcmp(vr_db_result_value(r,0,0,NULL),"t");
    vr_db_result_free(r);return ok;
}
static bool exec(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_error *e){
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);
    vr_db_result_free(r);return ok;
}
/* Fence the lease in the very transaction doing the destructive work. Do not
 * call the pool-based renewal while holding this row lock. */
static bool owned(vr_db_transaction *tx,scan *s,vr_error *e){
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,"SELECT 1 FROM app_settings WHERE" OWNED " FOR UPDATE",
        1,(const char *[]){s->lease.owner},&r,e)&&vr_db_result_rows(r)==1;
    vr_db_result_free(r);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_CONFLICT,"terminal scan lease lost");
    return ok;
}
static bool process(scan *s,const char *id,const vr_terminal_orphans *files,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    vr_cleanup_task_plan plan={0};vr_terminal_stage *stages=NULL;
    size_t removed=0;bool ok=false,committed=false;
    if(!renew(s,e)||!vr_db_transaction_begin(s->db,&tx,e)||
       !exec(tx,"SET LOCAL lock_timeout='250ms'",0,NULL,e)||!exec(tx,"SET LOCAL statement_timeout='5s'",0,NULL,e)||
       !owned(tx,s,e))goto done;
    if(!vr_terminal_cleanup_legacy_locked(tx,id,(const char *const *)files->keys,files->count,NULL,&plan,e)){
        /* Parent contention is handled by SKIP LOCKED. A failed table fence,
         * canceled query or allocation failure is not a bad candidate: abort
         * the page before advancing its durable cursor. */
        if(!vr_error_is_database_failure(e)&&(e->code==VR_ERROR_CONFLICT||e->code==VR_ERROR_INVALID_ARGUMENT)){
            s->deferred++;vr_error_clear(e);ok=true;
        }
        goto done;
    }
    if(!plan.reference_fence_observed||!plan.native_batch_safe){ok=true;goto done;}
    if(!exec(tx,"SELECT 1 FROM app_settings WHERE key='storage.retention' FOR SHARE",0,NULL,e)||
       !vr_db_transaction_query(tx,VR_STORAGE_RETENTION_CTE
        " SELECT (extract(epoch FROM t.updated_at)*1000000)::bigint FROM tasks t CROSS JOIN parsed"
        " WHERE t.id=$2::uuid AND" ELIGIBLE,2,(const char *[]){s->failed,id},&r,e))goto done;
    if(!vr_db_result_rows(r)){ok=true;goto done;}
    const char *stamp=vr_db_result_value(r,0,0,NULL);
    if(!stamp)goto done;
    int64_t cutoff=strtoll(stamp,NULL,10);
    stages=calloc(plan.count,sizeof(*stages));
    if(!stages){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"terminal stage allocation failed");goto done;}
    for(size_t i=0;i<plan.count;i++){
        if(!running(s))goto done;
        if(plan.keys[i].kind!=VR_CLEANUP_LEGACY_SNAPSHOT)continue;
        const char *key=plan.keys[i].key,*p[]={id,key};
        if(!exec(tx,"SAVEPOINT legacy_key",0,NULL,e))goto done;
        vr_error item={0};uint64_t bytes=0;
        bool deleted=exec(tx,"DELETE FROM subtitles WHERE task_id=$1::uuid AND storage_key=$2",2,p,&item)&&
                     exec(tx,"DELETE FROM assets WHERE task_id=$1::uuid AND storage_key=$2",2,p,&item);
        if(!deleted){*e=item;goto done;}
        vr_terminal_file_result result=vr_terminal_stage_before(s->root,s->lease.owner,
            s->scanned*VR_CLEANUP_KEYS+i,key,NULL,&stages[i],&bytes,cutoff,&item);
        if(result==VR_TERMINAL_FILE_ERROR||result==VR_TERMINAL_FILE_CANCELLED){*e=item;goto done;}
        if(result==VR_TERMINAL_FILE_REMOVED||result==VR_TERMINAL_FILE_MISSING)removed++;
        else if(!exec(tx,"ROLLBACK TO SAVEPOINT legacy_key",0,NULL,e))goto done;
        if(!exec(tx,"RELEASE SAVEPOINT legacy_key",0,NULL,e))goto done;
    }
    if(!removed){ok=true;goto done;}
    for(size_t i=0;i<plan.count;i++)if(!vr_terminal_stage_verify_before(s->root,&stages[i],cutoff,e))goto done;
    if(!running(s)||!owned(tx,s,e))goto done;
    committed=vr_db_transaction_commit(tx,e);tx=NULL;
    if(committed){s->matched++;s->removed+=removed;ok=true;}
done:
    vr_db_result_free(r);
    if(tx&&!vr_db_transaction_rollback_checked(tx))ok=false;
    /* Unconfirmed commits restore, never unlink. If ownership was lost, leave
     * the journal for the next owner's recovery instead of racing it. */
    if(stages){
        for(size_t i=0;i<plan.count;i++)if(stages[i].moved){
            if(!renew(s,e)||!vr_terminal_stage_settle(s->root,&stages[i],!committed,e)){ok=false;break;}
        }
    }
    free(stages);vr_terminal_cleanup_plan_clear(&plan);return ok;
}
static bool page(scan *s,vr_error *e){
    char limit[16],interval[16];vr_db_result *rows=NULL,*saved=NULL;bool ok=false;
    candidate *items=NULL;
    int max=setting("STORAGE_CLEANUP_SCAN_LIMIT",128,128,1024);
    snprintf(limit,sizeof(limit),"%d",max);
    snprintf(interval,sizeof(interval),"%d",setting("STORAGE_CLEANUP_INTERVAL_SECONDS",3600,60,86400));
    if(!vr_terminal_stage_recover(s->root,NULL,renew,s,e)||
       !vr_db_query_params(s->db,page_sql,2,(const char *[]){s->failed,limit},&rows,e))goto done;
    size_t count=vr_db_result_rows(rows);
    items=calloc(count?count:1,sizeof(*items));
    if(!items){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"terminal scan page allocation failed");goto done;}
    for(size_t i=0;i<count;i++){
        const char *id=vr_db_result_value(rows,i,0,NULL),*stamp=vr_db_result_value(rows,i,1,NULL);
        const char *has_rows=vr_db_result_value(rows,i,2,NULL);
        if(!id||strlen(id)!=36||!stamp||strlen(stamp)>=sizeof(items[i].stamp)||!has_rows){
            vr_error_set(e,VR_ERROR_INTERNAL,"invalid terminal scan result");goto done;
        }
        strcpy(items[i].id,id);strcpy(items[i].stamp,stamp);items[i].has_rows=!strcmp(has_rows,"t");
    }
    /* A pool query retains its connection until the result is freed. */
    vr_db_result_free(rows);rows=NULL;
    for(;s->scanned<count&&s->matched<32;s->scanned++){
        if(!running(s))goto done;
        const candidate *item_row=&items[s->scanned];
        vr_terminal_orphans files={0};vr_error item={0};
        bool listed=vr_terminal_orphans_scan_at(s->root,item_row->id,NULL,&files,&item);
        bool success=!listed||(!item_row->has_rows&&!files.count)||process(s,item_row->id,&files,e);
        vr_terminal_orphans_clear(&files);
        if(!listed)s->deferred++;
        if(!success)goto done;
    }
    bool more=s->scanned<count||count==(size_t)max;
    const char *p[]={s->lease.owner,more?items[s->scanned-1].stamp:NULL,more?items[s->scanned-1].id:NULL,interval};
    if(!running(s)||!renew(s,e)||!vr_db_query_params(s->db,
        "UPDATE app_settings SET value_json=value_json||jsonb_build_object('rust_scan_after_at',$2::text,"
        "'rust_scan_after_id',$3::text,'rust_scan_next_due_at',"
        "to_char((clock_timestamp()+$4::int*interval '1 second') AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')),"
        "updated_at=now() WHERE" OWNED " RETURNING 1",4,p,&saved,e)||vr_db_result_rows(saved)!=1)goto done;
    printf("terminal_scan scanned=%zu matched=%zu removed=%zu deferred=%zu more=%d\n",
        s->scanned,s->matched,s->removed,s->deferred,more);fflush(stdout);ok=true;
done:
    free(items);vr_db_result_free(rows);vr_db_result_free(saved);return ok;
}
int vr_terminal_scan_tick(vr_db_pool *db,const vr_config *config,const volatile sig_atomic_t *stop){
    if(!vr_terminal_scan_enabled())return 0;
    scan s={.db=db,.root=-1,.stop=stop};vr_error e={0};bool ready=false,ok=false;
    snprintf(s.failed,sizeof(s.failed),"%" PRIu64,config->cleanup_grace_seconds);
    if(!due(&s,&ready,&e))goto done;
    if(!ready)return 0;
    const char *detail=NULL;
    int rc=vr_terminal_cleanup_acquire(db,&s.lease,&detail,&e);
    if(rc==409)return 0;
    if(rc!=200)goto done;
    if(!due(&s,&ready,&e))goto done;
    if(!ready){ok=true;goto done;}
    char *root=realpath(config->storage_root,NULL);
    if(root){s.root=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);free(root);}
    if(s.root<0){vr_error_set(&e,VR_ERROR_UNAVAILABLE,"storage root unavailable");goto done;}
    ok=page(&s,&e);
done:
    if(s.root>=0)close(s.root);
    vr_error release={0};
    if(s.lease.owner[0]&&!vr_terminal_cleanup_release(db,&s.lease,&release)){
        if(ok||!e.message[0])e=release;
        ok=false;
    }
    if(!ok&&running(&s))fprintf(stderr,"terminal scan incomplete: %s\n",e.message);
    return ok||!running(&s)?0:1;
}
