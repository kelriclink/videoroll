#define _GNU_SOURCE
#include "videoroll/youdub_cleanup_draft.h"
#include <openssl/evp.h>
#include <sqlite3.h>
#include <linux/openat2.h>
#include <sys/syscall.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <time.h>
/* Separate native cache authority: exact supervisor, no issuer. Owns
 * exclusively quiescent private runtime and stopped SQLite producers,
 * not the normal shared storage root. No path argument from HTTP. */
struct vr_youdub_cleanup_authority {
    vr_db_pool *db;vr_cleanup_fixture_fs *terminal;pid_t pid,tid;
    char runtime[1024];dev_t dev,mnt_dev,net_dev;ino_t ino,mnt_ino,net_ino;uint64_t mount;
    bool parallel,private_namespaces,all_native_stopped,exclusive_runtime;
};
struct vr_youdub_cleanup_proof {
    const vr_youdub_cleanup_authority *authority;
    vr_youdub_cleanup_candidate candidate;
    vr_youdub_cleanup_paths paths;
    int root,pipeline,task,ledger,failed_close_fd;sqlite3 *sqlite;
    struct stat root_id,ledger_id,pipeline_id,task_id;
    bool root_proven,ledger_proven,pipeline_proven,task_proven,release_held;
};
static const vr_youdub_cleanup_authority *registered=NULL;
static bool hold(vr_error *e,const char *why){vr_error_set(e,VR_ERROR_CONFLICT,"%s",why);return false;}
static bool authority(const vr_youdub_cleanup_authority *a,vr_db_pool *db,vr_cleanup_fixture_fs *fs){
#if defined(VR_ENABLE_QUALIFIED_YOUDUB_CLEANUP) && VR_ENABLE_QUALIFIED_YOUDUB_CLEANUP == 1
    struct stat m,n;
    return a&&a==registered&&a->db==db&&a->terminal==fs&&a->pid==getpid()&&a->tid==(pid_t)syscall(SYS_gettid)&&
        a->private_namespaces&&a->all_native_stopped&&a->exclusive_runtime&&a->runtime[0]=='/'&&
        memchr(a->runtime,0,sizeof(a->runtime))&&a->runtime[1]&&a->runtime[strlen(a->runtime)-1]!='/'&&
        !stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&
        n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
#else
    (void)a;(void)db;(void)fs;(void)registered;return false;
#endif
}
static bool uuid(const char s[37]){
    if(!s||strnlen(s,37U)!=36U)return false;
    for(size_t i=0;i<36U;++i){
        if(i==8U||i==13U||i==18U||i==23U){if(s[i]!='-')return false;}
        else if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    }return true;
}
static bool native_match(const vr_youdub_cleanup_candidate *c){
    static const unsigned char oid[16]={0x6b,0xa7,0xb8,0x12,0x9d,0xad,0x11,0xd1,0x80,0xb4,0x00,0xc0,0x4f,0xd4,0x30,0xc8};
    static const char prefix[]="VideoRoll-v2-YouDub:";
    unsigned char digest[EVP_MAX_MD_SIZE];unsigned n=0;char expect[37];EVP_MD_CTX *ctx=NULL;
    if(!c||!uuid(c->task)||!uuid(c->flow)||!uuid(c->job)||!uuid(c->native))return false;
    ctx=EVP_MD_CTX_new();bool ok=ctx&&EVP_DigestInit_ex(ctx,EVP_sha1(),NULL)==1&&
        EVP_DigestUpdate(ctx,oid,sizeof(oid))==1&&EVP_DigestUpdate(ctx,prefix,sizeof(prefix)-1U)==1&&
        EVP_DigestUpdate(ctx,c->flow,36U)==1&&EVP_DigestFinal_ex(ctx,digest,&n)==1&&n==20U;
    EVP_MD_CTX_free(ctx);if(!ok)return false;
    digest[6]=(digest[6]&15U)|0x50U;digest[8]=(digest[8]&63U)|0x80U;
    int written=snprintf(expect,sizeof(expect),"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
       digest[0],digest[1],digest[2],digest[3],digest[4],digest[5],digest[6],digest[7],digest[8],digest[9],
       digest[10],digest[11],digest[12],digest[13],digest[14],digest[15]);
    return written==36&&!strcmp(c->native,expect);
}
bool vr_youdub_cleanup_paths_draft(const vr_youdub_cleanup_candidate *c,vr_youdub_cleanup_paths *p){
    if(!p||!native_match(c))return false;
    static const char *const prefixes[]={"workfolder/local/source__","workfolder/_uploads/",
        ".videoroll-local-render/",".videoroll-local-render-layout-v2/",".videoroll-local-p1-mux-v1/"};
    vr_youdub_cleanup_paths next={0};
    for(size_t i=0;i<5U;++i){
        int n=snprintf(next.relative[i],sizeof(next.relative[i]),"%s%s",prefixes[i],i<2U?c->native:c->job);
        if(n<=0||(size_t)n>=sizeof(next.relative[i]))return false;
    }*p=next;return true;
}
static const char candidates_sql[]=
 "SELECT d.task_id::text,d.workflow_id::text,d.job_id::text,d.model_job_id::text"
 " FROM vr2_dubbing_runs d JOIN vr2_jobs j ON j.id=d.job_id JOIN vr2_workflows w ON w.id=d.workflow_id JOIN tasks t ON t.id=d.task_id"
 " WHERE j.task_id=d.task_id AND j.workflow_id=w.id AND w.task_id=t.id AND t.runtime_owner='rust' AND j.state='succeeded'"
 " AND j.result->>'engine'='youdub' AND j.result->>'native_id'=d.model_job_id::text AND j.result->>'video_key'=d.output_video_key"
 " AND w.state IN ('succeeded','failed','canceled') AND t.status::text IN ('published','failed','canceled')"
 " AND (t.status::text<>'canceled' OR t.stopped_status IS NULL)"
 " AND NOT EXISTS(SELECT 1 FROM vr2_workflows x WHERE x.task_id=t.id AND x.state IN ('running','paused','unknown'))"
 " AND NOT EXISTS(SELECT 1 FROM vr2_jobs x WHERE x.task_id=t.id AND x.state IN ('pending','running','awaiting','unknown'))"
 " AND NOT EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=w.id AND e.kind='storage.youdub_cache_cleaned' AND e.details->>'native_id'=d.model_job_id::text)"
 " ORDER BY t.updated_at,d.job_id LIMIT 512";
static bool cell(vr_db_result *r,size_t i,size_t j,char dst[37]){
    size_t n=0;const char *v=vr_db_result_value(r,i,j,&n);
    if(!v||n!=36U)return false;memcpy(dst,v,36U);dst[36]=0;return uuid(dst);
}
bool vr_youdub_cleanup_candidates_draft(vr_db_pool *db,vr_cleanup_fixture_fs *fs,const char *owner,
    const vr_youdub_cleanup_authority *a,const atomic_bool *cancel,vr_youdub_cleanup_page *out,vr_error *e){
    if(!out||out->count||!authority(a,db,fs)||!vr_cleanup_fixture_scope_lease_matches_draft(fs,db,owner,e)||
       (cancel&&atomic_load(cancel)))return hold(e,"YouDub candidate authority unavailable");
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_youdub_cleanup_page page={0};bool ok=false;
    if(!vr_db_transaction_begin(db,&tx,e)||!vr_cleanup_fixture_db_identity_tx_draft(fs,db,tx,e)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='1000ms'",0,NULL,&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,candidates_sql,0,NULL,&r,e)||vr_db_result_rows(r)>VR_YOUDUB_CANDIDATES)goto done;
    for(size_t i=0;i<vr_db_result_rows(r);++i){
        vr_youdub_cleanup_candidate c={0};
        if((cancel&&atomic_load(cancel))||!cell(r,i,0,c.task)||!cell(r,i,1,c.flow)||!cell(r,i,2,c.job)||!cell(r,i,3,c.native))goto done;
        if(native_match(&c))page.rows[page.count++]=c;
    }*out=page;ok=true;
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static int open_beneath(int parent,const char *name,int flags){
    struct open_how how={.flags=(uint64_t)(flags|O_CLOEXEC|O_NOFOLLOW),.resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS|RESOLVE_NO_XDEV};
    return (int)syscall(SYS_openat2,parent,name,&how,sizeof(how));
}
static bool mount(int fd,uint64_t expected){
    struct statx x={0};return !statx(fd,"",AT_EMPTY_PATH|AT_STATX_SYNC_AS_STAT,STATX_MNT_ID,&x)&&
        (x.stx_mask&STATX_MNT_ID)&&x.stx_mnt_id==expected;
}
static bool inode(const struct stat *x,const struct stat *y){
    return x->st_dev==y->st_dev&&x->st_ino==y->st_ino&&x->st_mode==y->st_mode&&x->st_uid==y->st_uid&&x->st_gid==y->st_gid;
}
static int root_open(const char *path){
    int slash=open("/",O_PATH|O_DIRECTORY|O_CLOEXEC);if(slash<0)return -1;
    struct open_how how={.flags=O_RDONLY|O_DIRECTORY|O_CLOEXEC,.resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    int fd=(int)syscall(SYS_openat2,slash,path+1,&how,sizeof(how));close(slash);return fd;
}
static bool root_exact(const vr_youdub_cleanup_proof *p){
    const vr_youdub_cleanup_authority *a=p->authority;struct stat st,held;
    int named=root_open(a->runtime);
    bool ok=named>=0&&!fstat(named,&st)&&!fstat(p->root,&held)&&inode(&st,&held)&&inode(&held,&p->root_id)&&
       held.st_dev==a->dev&&held.st_ino==a->ino&&mount(named,a->mount)&&mount(p->root,a->mount);
    if(named>=0)close(named);return ok;
}
static bool exact_regular(const vr_youdub_cleanup_proof *p,const char *path,int fd,const struct stat *expected){
    int named=open_beneath(p->root,path,O_RDONLY);struct stat st,held;
    bool ok=named>=0&&!fstat(named,&st)&&!fstat(fd,&held)&&S_ISREG(st.st_mode)&&st.st_nlink==1&&
        st.st_uid==geteuid()&&!(st.st_mode&022)&&inode(&st,&held)&&inode(&st,expected)&&mount(named,p->authority->mount)&&mount(fd,p->authority->mount);
    if(named>=0)close(named);return ok;
}
static bool sidecars_absent(const vr_youdub_cleanup_proof *p){
    static const char *const names[]={"data/youdub.sqlite-wal","data/youdub.sqlite-shm","data/youdub.sqlite-journal"};
    int data=open_beneath(p->root,"data",O_RDONLY|O_DIRECTORY);if(data<0)return false;
    bool ok=true;struct stat st;
    for(size_t i=0;i<3U;++i){const char *name=strchr(names[i],'/')+1;if(!fstatat(data,name,&st,AT_SYMLINK_NOFOLLOW)||errno!=ENOENT){ok=false;break;}}
    close(data);return ok;
}
static int read_authorizer(void *opaque,int action,const char *table,const char *column,const char *db,const char *origin){
    (void)opaque;
    if(action==SQLITE_SELECT&&origin==NULL)return SQLITE_OK;
    if(action==SQLITE_READ&&table&&column&&db&&!strcmp(db,"main")&&!strcmp(table,"tasks")&&!origin&&
       (!strcmp(column,"id")||!strcmp(column,"status")||!strcmp(column,"session_path")))return SQLITE_OK;
    return SQLITE_DENY;
}
static int vm_deadline(void *opaque){
    const struct timespec *end=opaque;struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC,&now)||now.tv_sec>end->tv_sec||
       (now.tv_sec==end->tv_sec&&now.tv_nsec>=end->tv_nsec);
}
static bool sqlite_native(vr_youdub_cleanup_proof *p,vr_error *e){
    char task_lock[96],ledger_path[1100],session[1200];
    int n=snprintf(task_lock,sizeof(task_lock),".native-task-locks/%s.lock",p->candidate.native);
    int ln=snprintf(ledger_path,sizeof(ledger_path),"%s/data/youdub.sqlite",p->authority->runtime);
    int sn=snprintf(session,sizeof(session),"%s/%s",p->authority->runtime,p->paths.relative[0]);
    if(n<=0||(size_t)n>=sizeof(task_lock)||ln<=0||(size_t)ln>=sizeof(ledger_path)||sn<=0||(size_t)sn>=sizeof(session))return false;
    p->pipeline=open_beneath(p->root,".native-pipeline.lock",O_RDONLY);
    if(p->pipeline<0||fstat(p->pipeline,&p->pipeline_id)||!exact_regular(p,".native-pipeline.lock",p->pipeline,&p->pipeline_id))
        return hold(e,"YouDub native pipeline descriptor unavailable");
    p->pipeline_proven=true;
    if(flock(p->pipeline,LOCK_EX|LOCK_NB))return hold(e,"YouDub native pipeline lock unavailable");
    /* Always take exclusive outer lock (stricter than parallel SH). Keep
     * exact per-task lock too in parallel mode; never mkdir/create lock. */
    if(p->authority->parallel){
        p->task=open_beneath(p->root,task_lock,O_RDONLY);
        if(p->task<0||fstat(p->task,&p->task_id)||!exact_regular(p,task_lock,p->task,&p->task_id))
            return hold(e,"YouDub native task descriptor unavailable");
        p->task_proven=true;
        if(flock(p->task,LOCK_EX|LOCK_NB))return hold(e,"YouDub native task lock unavailable");
    }
    p->ledger=open_beneath(p->root,"data/youdub.sqlite",O_RDONLY);
    unsigned char header[100];
    if(p->ledger<0||fstat(p->ledger,&p->ledger_id)||!exact_regular(p,"data/youdub.sqlite",p->ledger,&p->ledger_id))
        return hold(e,"YouDub SQLite ledger descriptor unavailable");
    p->ledger_proven=true;
    if(!root_exact(p)||!sidecars_absent(p)||pread(p->ledger,header,sizeof(header),0)!=(ssize_t)sizeof(header)||
       memcmp(header,"SQLite format 3",16U)||header[18]!=1U||header[19]!=1U)
        return hold(e,"YouDub SQLite rollback-mode stable ledger not qualified");
    /* No WAL/SHM/journal, no writable SQLite, exclusive stopped native
     * owner. Stock SQLite filename reopen is permitted only under these
     * stricter maintenance assumptions; no general VFS/path access. */
    if(sqlite3_open_v2(ledger_path,&p->sqlite,SQLITE_OPEN_READONLY|SQLITE_OPEN_NOMUTEX|SQLITE_OPEN_NOFOLLOW,NULL)!=SQLITE_OK||
       sqlite3_db_readonly(p->sqlite,"main")!=1||sqlite3_busy_timeout(p->sqlite,2000)!=SQLITE_OK||
       sqlite3_db_config(p->sqlite,SQLITE_DBCONFIG_TRUSTED_SCHEMA,0,NULL)!=SQLITE_OK||
       sqlite3_set_authorizer(p->sqlite,read_authorizer,NULL)!=SQLITE_OK)return false;
    struct timespec end;if(clock_gettime(CLOCK_MONOTONIC,&end))return false;end.tv_sec+=2;
    sqlite3_progress_handler(p->sqlite,1000,vm_deadline,&end);
    sqlite3_stmt *stmt=NULL;bool ok=false;
    if(sqlite3_prepare_v2(p->sqlite,"SELECT status,session_path FROM tasks WHERE id=?1",-1,&stmt,NULL)!=SQLITE_OK||
       sqlite3_bind_text(stmt,1,p->candidate.native,36,SQLITE_STATIC)!=SQLITE_OK||sqlite3_step(stmt)!=SQLITE_ROW||
       sqlite3_column_type(stmt,0)!=SQLITE_TEXT||sqlite3_column_type(stmt,1)!=SQLITE_TEXT)goto done;
    const unsigned char *status=sqlite3_column_text(stmt,0),*stored=sqlite3_column_text(stmt,1);
    ok=status&&stored&&sqlite3_column_bytes(stmt,0)==9&&!memcmp(status,"succeeded",9U)&&
       sqlite3_column_bytes(stmt,1)==sn&&!memcmp(stored,session,(size_t)sn)&&sqlite3_step(stmt)==SQLITE_DONE;
done:
    sqlite3_finalize(stmt);sqlite3_progress_handler(p->sqlite,0,NULL,NULL);
    return ok&&root_exact(p)&&sidecars_absent(p)&&exact_regular(p,"data/youdub.sqlite",p->ledger,&p->ledger_id)&&
        exact_regular(p,".native-pipeline.lock",p->pipeline,&p->pipeline_id)&&
        (!p->authority->parallel||exact_regular(p,task_lock,p->task,&p->task_id));
}
static bool query_true(vr_db_transaction *tx,const char *sql,int n,const char *const *v,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,v,&r,e);
    const char *answer=ok&&vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;ok=answer&&!strcmp(answer,"t");
    vr_db_result_free(r);return ok;
}
static bool locked_pg(vr_db_transaction *tx,const vr_youdub_cleanup_candidate *c,vr_error *e){
    /* Producer fence already owns physical pipeline/inbox/tasks etc. Lock
     * exact event side table before repeat idempotency and parent proof. */
    vr_db_result *r=NULL;
    if(!query_true(tx,"SELECT EXISTS(SELECT 1 FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname='public' AND c.relname='workflow_events' AND c.relkind IN ('r','p'))",0,NULL,e))return false;
    if(!vr_db_transaction_query(tx,"LOCK TABLE public.workflow_events IN SHARE ROW EXCLUSIVE MODE NOWAIT",0,NULL,&r,e)){vr_db_result_free(r);return false;}
    vr_db_result_free(r);r=NULL;
    const char *v[]={c->task,c->flow,c->job,c->native};
    if(!vr_db_transaction_query(tx,"SELECT status::text FROM tasks WHERE id=$1::uuid AND runtime_owner='rust'"
       " AND status::text IN ('published','failed','canceled') AND (status::text<>'canceled' OR stopped_status IS NULL)"
       " FOR UPDATE SKIP LOCKED",1,v,&r,e)||vr_db_result_rows(r)!=1){vr_db_result_free(r);return false;}
    const char *status=vr_db_result_value(r,0,0,NULL);bool published=status&&!strcmp(status,"published");vr_db_result_free(r);
    if(!query_true(tx,"SELECT EXISTS(SELECT 1 FROM vr2_dubbing_runs d JOIN vr2_jobs j ON j.id=d.job_id"
       " JOIN vr2_workflows w ON w.id=d.workflow_id WHERE d.task_id=$1::uuid AND d.workflow_id=$2::uuid AND d.job_id=$3::uuid AND d.model_job_id=$4::uuid"
       " AND j.task_id=$1::uuid AND j.workflow_id=$2::uuid AND j.state='succeeded' AND j.result->>'engine'='youdub'"
       " AND j.result->>'native_id'=$4::uuid::text AND j.result->>'video_key'=d.output_video_key AND w.task_id=$1::uuid"
       " AND w.state IN ('succeeded','failed','canceled') AND NOT EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=$2::uuid"
       " AND e.kind='storage.youdub_cache_cleaned' AND e.details->>'native_id'=$4::uuid::text))",4,v,e))return false;
    if(!query_true(tx,"SELECT NOT EXISTS(SELECT 1 FROM storage_objects o WHERE o.manual_hold_until>now() AND"
       " (EXISTS(SELECT 1 FROM assets a WHERE a.task_id=$1::uuid AND a.storage_key=o.storage_key)"
       " OR EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=o.storage_key AND ((r.owner_type='task' AND r.owner_id=$1::uuid)"
       " OR (r.owner_type='workflow' AND r.owner_id=$2::uuid)))))",2,v,e))return false;
    /* Conservative publication/dubbing and render/ployout holds in
     * addition to global producer fence. No auto-retention policy yet. */
    if(!query_true(tx,"SELECT NOT (EXISTS(SELECT 1 FROM operation_inbox WHERE task_id=$1::uuid AND status IN ('pending','queued','awaiting','running','processing','dispatching','accepted','unknown'))"
       " OR EXISTS(SELECT 1 FROM render_executions WHERE task_id=$1::uuid AND runtime_engine='rust-v2' AND (state IN ('queued','running','uploading','paused','unknown') OR lease_until>now()))"
       " OR EXISTS(SELECT 1 FROM playout_asset_links p JOIN assets a ON a.id=p.asset_id WHERE a.task_id=$1::uuid)"
       " OR EXISTS(SELECT 1 FROM render_executions e JOIN assets a ON e.uploaded_asset_id=a.id WHERE a.task_id=$1::uuid)"
       " OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1::uuid AND state<>'published')"
       " OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1::uuid AND state NOT IN ('submitted','published','failed'))"
       " OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=$1::uuid AND w.generation=(SELECT MAX(generation) FROM vr2_workflows WHERE task_id=$1::uuid)"
       " AND w.state<>'canceled' AND jsonb_typeof(w.configuration->'post_publish_p2')='string' AND NOT EXISTS"
       " (SELECT 1 FROM vr2_bilibili_p2_appends p WHERE p.publish_job_id::text=w.configuration->>'post_publish_p2' AND p.state='published')))",1,v,e))return false;
    /* All historical batches safe is stricter than original current-only;
     * no invented permission for superseded failures. */
    return !published||query_true(tx,"SELECT NOT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1::uuid AND"
       " (state<>'succeeded' OR finished_at IS NULL OR NOT isfinite(finished_at) OR finished_at>now()-interval '24 hours'))",1,v,e);
}
static bool retain_close(vr_youdub_cleanup_proof *p,vr_error *e){
    p->release_held=true;
    if(p->authority&&p->authority==registered&&authority(p->authority,p->authority->db,p->authority->terminal))
        vr_cleanup_fixture_scope_hold_draft(p->authority->terminal);
    return hold(e,"YouDub cleanup descriptor release uncertain; retained");
}
static bool close_consumed(vr_youdub_cleanup_proof *p,int *fd){
    int own=*fd;*fd=-1;
    if(close(own)==0)return true;
    p->failed_close_fd=own;return false; /* evidence only, never retry */
}
static bool current_release_owner(const vr_youdub_cleanup_proof *p){
    return p&&p->authority&&authority(p->authority,p->authority->db,p->authority->terminal)&&
        (p->root<0|| (p->root_proven&&root_exact(p)));
}
bool vr_youdub_cleanup_proof_close_draft(vr_youdub_cleanup_proof **pp,vr_error *e){
    if(!pp||!*pp)return false;vr_youdub_cleanup_proof *p=*pp;
    if(p->release_held)return hold(e,"YouDub cleanup release retained; no retry");
    if(!current_release_owner(p))return retain_close(p,e);
    char task_lock[96];int n=snprintf(task_lock,sizeof(task_lock),".native-task-locks/%s.lock",p->candidate.native);
    if(n<=0||(size_t)n>=sizeof(task_lock))return retain_close(p,e);
    /* Verify all acquired identities before the first release, and repeat
     * immediately before each individual consumption. A partially opened
     * fd whose initial identity cannot be proved is deliberately retained. */
    if((p->ledger>=0&&(!p->ledger_proven||!exact_regular(p,"data/youdub.sqlite",p->ledger,&p->ledger_id)))||
       (p->task>=0&&(!p->task_proven||!exact_regular(p,task_lock,p->task,&p->task_id)))||
       (p->pipeline>=0&&(!p->pipeline_proven||!exact_regular(p,".native-pipeline.lock",p->pipeline,&p->pipeline_id))))
        return retain_close(p,e);
    if(p->sqlite){
        if(!current_release_owner(p)||!p->ledger_proven||p->ledger<0||
           !exact_regular(p,"data/youdub.sqlite",p->ledger,&p->ledger_id)||
           sqlite3_close(p->sqlite)!=SQLITE_OK)return retain_close(p,e);
        p->sqlite=NULL;
    }
    if(p->ledger>=0&&(!current_release_owner(p)||!exact_regular(p,"data/youdub.sqlite",p->ledger,&p->ledger_id)||
       !close_consumed(p,&p->ledger)))return retain_close(p,e);
    if(p->task>=0&&(!current_release_owner(p)||!exact_regular(p,task_lock,p->task,&p->task_id)||
       !close_consumed(p,&p->task)))return retain_close(p,e);
    if(p->pipeline>=0&&(!current_release_owner(p)||!exact_regular(p,".native-pipeline.lock",p->pipeline,&p->pipeline_id)||
       !close_consumed(p,&p->pipeline)))return retain_close(p,e);
    if(p->root>=0&&(!current_release_owner(p)||!close_consumed(p,&p->root)))return retain_close(p,e);
    *pp=NULL;free(p);return true;
}
bool vr_youdub_cleanup_prove_draft(vr_db_pool *db,vr_cleanup_fixture_fs *fs,vr_db_transaction *tx,const char *owner,
    const vr_youdub_cleanup_authority *a,const vr_youdub_cleanup_candidate *c,vr_youdub_cleanup_proof **out,vr_error *e){
    if(!out||*out||!authority(a,db,fs)||!native_match(c)||!vr_cleanup_fixture_scope_verify_draft(fs,db,VR_CLEANUP_SCOPE_TERMINAL,e)||
       !vr_cleanup_fixture_fence_owned_draft(fs,tx,e)||!vr_cleanup_fixture_fence_lease_draft(fs,tx,owner,e)||
       !vr_cleanup_fixture_db_identity_tx_draft(fs,db,tx,e)||!locked_pg(tx,c,e))return hold(e,"YouDub exact parent/receipt/lease hold");
    vr_youdub_cleanup_proof *p=calloc(1,sizeof(*p));if(!p)return false;
    p->authority=a;p->candidate=*c;p->root=p->pipeline=p->task=p->ledger=p->failed_close_fd=-1;
    p->root=root_open(a->runtime);
    if(p->root<0||fstat(p->root,&p->root_id)||!S_ISDIR(p->root_id.st_mode)||!root_exact(p))goto reject;
    p->root_proven=true;
    if(!vr_youdub_cleanup_paths_draft(c,&p->paths)||!sqlite_native(p,e))goto reject;
    *out=p;return true;
reject:
    if(!vr_youdub_cleanup_proof_close_draft(&p,e))*out=p;
    return false;
}
/* No removal/event completion entrypoint: typed successful SQLite/PG
 * proof is not a removal receipt. B188 terminal join remains held until
 * exact native five-directory journal and observed effect settlement. */
