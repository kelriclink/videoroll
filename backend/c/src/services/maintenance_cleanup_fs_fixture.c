#define _GNU_SOURCE
#include "videoroll/maintenance_cleanup_fixture.h"
#include "videoroll/storage.h"
#include "videoroll/workdir_cleanup_lock.h"
#include "subtitle_request.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/stat.h>
#include <linux/openat2.h>
#include <inttypes.h>
#include <limits.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define WALK_CAP 4096U
#define WALK_DEPTH 32U
struct vr_cleanup_operator_authority {
    vr_db_pool *db;pid_t pid,tid;dev_t mnt_dev,net_dev,root_dev,quarantine_dev;
    ino_t mnt_ino,net_ino,root_ino,quarantine_ino;uint64_t mount;
    char root[PATH_MAX],database_system_id[32];vr_cleanup_scope_kind kind;
    bool all_producers_stopped,exclusive_root,exclusive_database,recursive_private_mount,no_routes;
};
/* No registration/constructor or external setter exists. A future
 * independently verified stopped-supervisor must mint authority. */
static const vr_cleanup_operator_authority *registered_authority=NULL;
struct vr_cleanup_fixture_fs {
    int fd,quarantine;uint64_t mount;struct stat identity,quarantine_identity;
    char root[PATH_MAX],marker[PATH_MAX],lease_owner[96];unsigned sequence;
    const vr_cleanup_operator_authority *authority;vr_db_pool *db;vr_cleanup_scope_kind kind;
    vr_db_transaction *fence_tx;bool commit_pending,commit_confirmed,tainted;
    size_t active_stages,retained_count;vr_cleanup_fixture_stage *retained[VR_CLEANUP_KEYS];
};
struct vr_cleanup_fixture_stage {
    vr_cleanup_fixture_fs *fs;int parent,fd,journal;char *name,*key;char staged[32],journal_name[48];
    struct stat identity,parent_identity,journal_identity;unsigned char digest[32];uint64_t allocated;
    bool exact,renamed,resolved,journal_created;
};
typedef struct {
    const atomic_bool *cancel;int64_t end;uint64_t mount;size_t count;
    uint64_t bytes;EVP_MD_CTX *hash;
    char **keys;size_t key_count;
} scan;
static bool refused(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_CONFLICT,"%s",s);return false;}
static int64_t now_sec(void){struct timespec t;return clock_gettime(CLOCK_MONOTONIC,&t)==0?(int64_t)t.tv_sec:-1;}
static bool active(scan *s){int64_t n=now_sec();return n>=0&&n<s->end&&(!s->cancel||!atomic_load(s->cancel));}
static bool mount_id(int fd,uint64_t *m){
    struct statx st={0};
    return statx(fd,"",AT_EMPTY_PATH|AT_SYMLINK_NOFOLLOW,STATX_MNT_ID,&st)==0&&
        (st.stx_mask&STATX_MNT_ID)&&(*m=st.stx_mnt_id,true);
}
static bool same_mount(int fd,uint64_t m){uint64_t got=0;return mount_id(fd,&got)&&got==m;}
static bool same_inode(const struct stat *a,const struct stat *b){return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid;}
static bool same_stamp(const struct stat *a,const struct stat *b){
    return same_inode(a,b)&&a->st_size==b->st_size&&a->st_nlink==b->st_nlink&&
       a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec;
}
static bool private_namespace(void){
    char a[128],b[128];ssize_t an=readlink("/proc/self/ns/mnt",a,sizeof(a)),bn=readlink("/proc/1/ns/mnt",b,sizeof(b));
    if(an<=0||bn<=0||an==(ssize_t)sizeof(a)||bn==(ssize_t)sizeof(b)||(an==bn&&!memcmp(a,b,(size_t)an)))return false;
    an=readlink("/proc/self/ns/net",a,sizeof(a));bn=readlink("/proc/1/ns/net",b,sizeof(b));
    return an>0&&bn>0&&an!=(ssize_t)sizeof(a)&&bn!=(ssize_t)sizeof(b)&&(an!=bn||memcmp(a,b,(size_t)an));
}
static bool authority_valid(const vr_cleanup_operator_authority *a){
    if(!a||a!=registered_authority||a->pid!=getpid()||a->tid!=(pid_t)syscall(SYS_gettid)||!a->db||
       !a->all_producers_stopped||!a->exclusive_root||!a->exclusive_database||!a->recursive_private_mount||!a->no_routes||
       !memchr(a->root,0,sizeof(a->root))||!memchr(a->database_system_id,0,sizeof(a->database_system_id))||
       !a->database_system_id[0]||!private_namespace())return false;
    for(const char *p=a->database_system_id;*p;++p)if(*p<'0'||*p>'9')return false;
    struct stat m,n;
    return stat("/proc/self/ns/mnt",&m)==0&&stat("/proc/self/ns/net",&n)==0&&
        m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
}
static int beneath(int root,const char *path,uint64_t flags,bool same_mount_only){
    if(!path||!vr_storage_key_valid(path,strlen(path)))return -1;
    struct open_how how={.flags=flags|O_CLOEXEC,.resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    if(same_mount_only)how.resolve|=RESOLVE_NO_XDEV;
    return (int)syscall(SYS_openat2,root,path,&how,sizeof(how));
}
static int root_open(const char *path){
    if(!path||path[0]!='/'||!path[1]||strlen(path)>=PATH_MAX)return -1;
    int slash=open("/",O_PATH|O_DIRECTORY|O_CLOEXEC);if(slash<0)return -1;
    int fd=beneath(slash,path+1,O_RDONLY|O_DIRECTORY,false);close(slash);return fd;
}
static bool root_exact(const vr_cleanup_fixture_fs *fs){
    if(!fs||!authority_valid(fs->authority)||strcmp(fs->root,fs->authority->root)||fs->mount!=fs->authority->mount||
       fs->identity.st_dev!=fs->authority->root_dev||fs->identity.st_ino!=fs->authority->root_ino||
       fs->quarantine_identity.st_dev!=fs->authority->quarantine_dev||fs->quarantine_identity.st_ino!=fs->authority->quarantine_ino)return false;
    struct stat a,b;int named=root_open(fs->root);
    bool ok=named>=0&&fstat(named,&a)==0&&same_inode(&a,&fs->identity)&&
        fstat(fs->fd,&b)==0&&same_inode(&b,&a)&&same_mount(named,fs->mount)&&
        fstat(fs->quarantine,&b)==0&&same_inode(&b,&fs->quarantine_identity)&&
        fstatat(fs->fd,".quarantine",&a,AT_SYMLINK_NOFOLLOW)==0&&same_inode(&a,&b)&&
        same_mount(fs->quarantine,fs->mount);
    if(named>=0)close(named);return ok;
}
static bool names(int fd,char ***out,size_t *count);
static void free_names(char **v,size_t n);
bool vr_cleanup_fixture_fs_create(vr_cleanup_fixture_fs **out,const char **root,vr_error *e){
    (void)out;(void)root;
    /* Old generated-marker API no longer mints an effect-capable root.
     * Pure smoke retained; real authority has no issuer. */
    return refused(e,"synthetic cleanup requires private root/operator authority");
}
bool vr_cleanup_fixture_fs_bind_draft(vr_db_pool *db,const vr_cleanup_operator_authority *a,
    vr_cleanup_scope_kind kind,vr_cleanup_fixture_fs **out,const char **root,vr_error *e){
    if(!out||*out||!root||*root)return refused(e,"cleanup root output must be empty");
#if !defined(VR_ENABLE_QUALIFIED_MAINTENANCE_ROOT_OPERATOR) || VR_ENABLE_QUALIFIED_MAINTENANCE_ROOT_OPERATOR != 1
    return refused(e,"cleanup root operator not qualified");
#endif
    if(!authority_valid(a)||a->db!=db||a->kind!=kind||geteuid()!=0||
       (kind!=VR_CLEANUP_SCOPE_WORKDIR&&kind!=VR_CLEANUP_SCOPE_TERMINAL))return refused(e,"cleanup root authority not qualified");
    vr_cleanup_fixture_fs *f=calloc(1,sizeof(*f));if(!f)return false;f->fd=f->quarantine=-1;
    f->authority=a;f->db=db;f->kind=kind;strcpy(f->root,a->root);strcpy(f->marker,a->root);
    f->fd=root_open(f->root);
    if(f->fd<0||fstat(f->fd,&f->identity)!=0||f->identity.st_uid!=0||
       (f->identity.st_mode&0777)!=0700||!mount_id(f->fd,&f->mount)||f->mount!=a->mount||
       f->identity.st_dev!=a->root_dev||f->identity.st_ino!=a->root_ino)goto done;
    f->quarantine=beneath(f->fd,".quarantine",O_RDONLY|O_DIRECTORY,true);
    if(f->quarantine<0||fstat(f->quarantine,&f->quarantine_identity)!=0||
       f->quarantine_identity.st_uid!=0||(f->quarantine_identity.st_mode&0777)!=0700||
       f->quarantine_identity.st_dev!=a->quarantine_dev||f->quarantine_identity.st_ino!=a->quarantine_ino||
       !root_exact(f))goto done;
    char **list=NULL;size_t count=0;if(!names(f->quarantine,&list,&count))goto done;
    free_names(list,count);
    /* Never adopt an old/crashed quarantine. Separate recovery authority
     * must inspect its durable journal and DB outcome. */
    if(count||!root_exact(f))goto done;
    *out=f;*root=f->root;return true;
done:
    if(f->quarantine>=0)close(f->quarantine);if(f->fd>=0)close(f->fd);free(f);
    return refused(e,"cleanup root/quarantine identity not qualified; retained");
}
const char *vr_cleanup_fixture_fs_marker(const vr_cleanup_fixture_fs *f){return root_exact(f)?f->marker:NULL;}
bool vr_cleanup_fixture_scope_db_verify_draft(vr_cleanup_fixture_fs *f,vr_db_pool *db,vr_error *e){
    return (f&&!f->tainted&&f->db==db&&root_exact(f))||refused(e,"cleanup root/db/producer authority not qualified");
}
bool vr_cleanup_fixture_scope_verify_draft(vr_cleanup_fixture_fs *f,vr_db_pool *db,vr_cleanup_scope_kind kind,vr_error *e){
    return (f&&!f->tainted&&f->db==db&&f->kind==kind&&root_exact(f))||refused(e,"cleanup root/db/producer authority not qualified");
}
bool vr_cleanup_fixture_db_identity_tx_draft(vr_cleanup_fixture_fs *f,vr_db_pool *db,vr_db_transaction *tx,vr_error *e){
    if(!f||!tx||f->db!=db||!root_exact(f))return refused(e,"cleanup exact database identity not qualified");
    const char *p[]={f->authority->database_system_id,f->marker};vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
       " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b91.synthetic.cleanup' AND value_json=to_jsonb($2::text))",2,p,&r,e);
    const char *v=ok&&vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");
    vr_db_result_free(r);return ok||refused(e,"cleanup exact database identity changed");
}
static bool fence_bind(vr_cleanup_fixture_fs *f,vr_db_transaction *tx,vr_error *e){
    if(!f||!tx||f->tainted||f->fence_tx||f->commit_pending||f->active_stages||!f->lease_owner[0]||!root_exact(f))return refused(e,"cleanup producer fence owner not qualified");
    f->fence_tx=tx;f->commit_confirmed=false;return true;
}
static bool true_row(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    const char *v=ok&&vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;ok=v&&!strcmp(v,"t");
    vr_db_result_free(r);return ok;
}
bool vr_cleanup_fixture_producer_fence_draft(vr_db_pool *db,vr_cleanup_fixture_fs *f,vr_db_transaction *tx,
    vr_cleanup_scope_kind kind,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_MAINTENANCE_ROOT_OPERATOR) || VR_ENABLE_QUALIFIED_MAINTENANCE_ROOT_OPERATOR != 1
    return refused(e,"cleanup producer fence not qualified");
#endif
    if(!tx||!vr_cleanup_fixture_scope_verify_draft(f,db,kind,e)||f->fence_tx||f->commit_pending||f->active_stages||
       (cancel&&atomic_load(cancel))||!vr_cleanup_fixture_db_identity_tx_draft(f,db,tx,e))return false;
    /* Real maintenance window only. No other connections to even the
     * exact independently owned DB, all producer processes stopped by
     * supervisor, physical root exclusively held. Null task IDs cannot
     * evade a global active producer check. */
    static const char sole[]="SELECT NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database()) AND backend_type='client backend' AND pid<>pg_backend_pid())";
    static const char physical[]="SELECT count(*)=17 FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace"
        " WHERE n.nspname='public' AND c.relkind IN ('r','p') AND c.relname IN"
        " ('app_settings','tasks','assets','subtitles','pipeline_runs','operation_inbox','render_jobs','subtitle_jobs','dubbing_jobs','render_executions','render_workers','render_worker_enrollments','publish_jobs','publish_batches','storage_objects','storage_object_refs','playout_asset_links')";
    if(!true_row(tx,sole,e)||!true_row(tx,physical,e))return refused(e,"cleanup physical DB exclusivity or producer tables not qualified");
    vr_db_result *r=NULL;
    /* SHARE ROW EXCLUSIVE conflicts with every other INSERT/UPDATE/DELETE
     * ROW EXCLUSIVE, yet permits our own exact transaction. Use fixed
     * physical base names, not vr2 compatibility views, deterministic
     * order, no NOWAIT retries/broad waits or pool checks under locks. */
    bool locked=vr_db_transaction_query(tx,"LOCK TABLE public.app_settings,public.assets,public.dubbing_jobs,"
       "public.operation_inbox,public.pipeline_runs,public.playout_asset_links,public.publish_batches,public.publish_jobs,"
       "public.render_executions,public.render_jobs,public.render_worker_enrollments,public.render_workers,"
       "public.storage_object_refs,public.storage_objects,public.subtitle_jobs,public.subtitles,public.tasks IN SHARE ROW EXCLUSIVE MODE NOWAIT",0,NULL,&r,e);
    vr_db_result_free(r);
    static const char idle[]="SELECT NOT (EXISTS(SELECT 1 FROM operation_inbox WHERE status::text IN ('pending','awaiting','running','processing','unknown'))"
       " OR EXISTS(SELECT 1 FROM pipeline_runs WHERE state::text IN ('submitted','submitting','running','cancel_requested','paused','unknown'))"
       " OR EXISTS(SELECT 1 FROM subtitle_jobs WHERE status::text IN ('queued','running'))"
       " OR EXISTS(SELECT 1 FROM render_jobs WHERE status::text IN ('queued','running'))"
       " OR EXISTS(SELECT 1 FROM dubbing_jobs WHERE status::text IN ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested','paused','preview_ready','needs_review'))"
       " OR EXISTS(SELECT 1 FROM render_executions WHERE state::text IN ('pending','queued','running','uploading','canceled','paused') AND lease_until>clock_timestamp())"
       " OR EXISTS(SELECT 1 FROM publish_jobs WHERE state::text IN ('draft','submitting','unknown') OR (state::text='submitted' AND response_json->>'runtime'='rust' AND response_json->>'receipt_verified'='false' AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL))"
       " OR EXISTS(SELECT 1 FROM storage_objects WHERE state::text='deleting'))";
    if(!locked||!true_row(tx,sole,e)||!true_row(tx,idle,e)||!vr_cleanup_fixture_db_identity_tx_draft(f,db,tx,e)||
       (cancel&&atomic_load(cancel))||!root_exact(f))return refused(e,"cleanup producer fence unavailable or DB active; retained");
    return fence_bind(f,tx,e);
}
bool vr_cleanup_fixture_fence_owned_draft(vr_cleanup_fixture_fs *f,vr_db_transaction *tx,vr_error *e){
    return (f&&tx&&!f->tainted&&f->fence_tx==tx&&!f->commit_pending&&root_exact(f))||refused(e,"cleanup producer fence not owned");
}
bool vr_cleanup_fixture_workdir_candidate_root_draft(vr_cleanup_fixture_fs *f,vr_db_pool *db,
    vr_db_transaction *tx,const char *root,int root_fd,vr_error *e){
    struct stat st;
    if(!vr_cleanup_fixture_scope_verify_draft(f,db,VR_CLEANUP_SCOPE_WORKDIR,e)||
       !vr_cleanup_fixture_fence_owned_draft(f,tx,e)||!root||strcmp(root,f->root)||root_fd<0||
       fstat(root_fd,&st)||!S_ISDIR(st.st_mode)||!same_mount(root_fd,f->mount)||st.st_dev!=f->identity.st_dev||st.st_ino!=f->identity.st_ino)
        return refused(e,"workdir candidate root not bound to exact cleanup scope");
    return true;
}
bool vr_cleanup_fixture_fence_lease_draft(vr_cleanup_fixture_fs *f,vr_db_transaction *tx,const char *owner,vr_error *e){
    if(!vr_cleanup_fixture_fence_owned_draft(f,tx,e)||!owner||!*owner||strlen(owner)>=sizeof(f->lease_owner)||
       (*f->lease_owner&&strcmp(f->lease_owner,owner)))return refused(e,"cleanup exact lease owner not qualified");
    for(const char *p=owner;*p;p++)if((unsigned char)*p<33U||(unsigned char)*p>126U)return refused(e,"cleanup lease token invalid");
    const char *key=f->kind==VR_CLEANUP_SCOPE_TERMINAL?"orchestrator.storage_resource_cleanup":"orchestrator.workdir_maintenance";
    const char *params[]={key,owner};vr_db_result *r=NULL;struct timespec now;
    bool ok=vr_db_transaction_query(tx,"SELECT value_json->>'lock_until' FROM app_settings WHERE key=$1 AND value_json->>'lock_owner'=$2 FOR UPDATE",2,params,&r,e)&&
       vr_db_result_rows(r)==1&&clock_gettime(CLOCK_REALTIME,&now)==0;
    size_t n=0;const char *until=ok?vr_db_result_value(r,0,0,&n):NULL;
    ok=until&&vr_workdir_cleanup_lock_active(until,n,(int64_t)now.tv_sec,(uint32_t)now.tv_nsec);
    vr_db_result_free(r);if(!ok)return refused(e,"cleanup exact lease expired or changed");
    strcpy(f->lease_owner,owner);return true;
}
void vr_cleanup_fixture_scope_hold_draft(vr_cleanup_fixture_fs *f){if(f)f->tainted=true;}
bool vr_cleanup_fixture_scope_lease_matches_draft(vr_cleanup_fixture_fs *f,vr_db_pool *db,const char *owner,vr_error *e){
    if(!vr_cleanup_fixture_scope_verify_draft(f,db,VR_CLEANUP_SCOPE_TERMINAL,e)||
       !owner||!*owner||!f->lease_owner[0]||strcmp(f->lease_owner,owner)||f->fence_tx||f->commit_pending||f->active_stages)
        return refused(e,"terminal progress lease not owned");
    return true;
}
bool vr_cleanup_fixture_scope_note_lease_draft(vr_cleanup_fixture_fs *f,const char *owner,vr_error *e){
    if(!f||f->tainted||!root_exact(f)||!owner||!*owner||strlen(owner)>=sizeof(f->lease_owner)||
       (*f->lease_owner&&strcmp(f->lease_owner,owner)))return refused(e,"cleanup scope lease owner not qualified");
    for(const char *p=owner;*p;p++)if((unsigned char)*p<33U||(unsigned char)*p>126U)return refused(e,"cleanup lease token invalid");
    strcpy(f->lease_owner,owner);return true;
}
bool vr_cleanup_fixture_scope_release_confirmed_draft(vr_cleanup_fixture_fs *f,const char *owner,vr_error *e){
    if(!f||f->tainted||f->fence_tx||f->active_stages||f->commit_pending||!root_exact(f)||!owner||!*owner||
       strcmp(f->lease_owner,owner))return refused(e,"cleanup exact release not qualified");
    f->lease_owner[0]=0;return true;
}
void vr_cleanup_fixture_scope_hold_lease_draft(vr_cleanup_fixture_fs *f,const char *owner){
    if(!f)return;f->tainted=true;
    if(owner&&*owner&&strlen(owner)<sizeof(f->lease_owner)&&(!*f->lease_owner||!strcmp(owner,f->lease_owner)))strcpy(f->lease_owner,owner);
}
bool vr_cleanup_fixture_fence_commit_begin_draft(vr_cleanup_fixture_fs *f,vr_db_transaction *tx,vr_error *e){
    if(!f||!tx||f->fence_tx!=tx||f->tainted||f->commit_pending||!f->active_stages||!f->lease_owner[0]||!root_exact(f))
        return refused(e,"cleanup commit owner not qualified");
    f->commit_pending=true;return true;
}
bool vr_cleanup_fixture_fence_commit_end_draft(vr_cleanup_fixture_fs *f,bool committed,vr_error *e){
    if(!f||!f->commit_pending)return refused(e,"cleanup commit outcome cannot be confirmed");
    f->fence_tx=NULL;
    if(!root_exact(f)){f->tainted=true;return refused(e,"cleanup root identity lost after commit; retain quarantine");}
    if(!committed){f->tainted=true;return refused(e,"cleanup commit outcome uncertain; retain quarantine");}
    f->commit_pending=false;f->commit_confirmed=true;return true;
}
void vr_cleanup_fixture_fence_rollback_draft(vr_cleanup_fixture_fs *f,vr_db_transaction *tx){
    if(f&&tx&&f->fence_tx==tx&&!f->commit_pending){f->fence_tx=NULL;if(f->active_stages)f->tainted=true;}
}
bool vr_cleanup_fixture_fs_close_checked_draft(vr_cleanup_fixture_fs **fp,vr_error *e){
    if(!fp||!*fp)return true;vr_cleanup_fixture_fs *f=*fp;
    if(f->tainted||f->active_stages||f->retained_count||f->fence_tx||f->commit_pending||f->lease_owner[0])return refused(e,"cleanup scope retained: uncertain quarantine or transaction");
    *fp=NULL;close(f->quarantine);close(f->fd);free(f);return true;
}
void vr_cleanup_fixture_fs_close(vr_cleanup_fixture_fs **fp){vr_error e;vr_error_clear(&e);(void)vr_cleanup_fixture_fs_close_checked_draft(fp,&e);}
static int child_open(int parent,const char *name,uint64_t mount,struct stat *st){
    int fd=openat(parent,name,O_PATH|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return -1;
    struct stat named;
    if(fstat(fd,st)!=0||fstatat(parent,name,&named,AT_SYMLINK_NOFOLLOW)!=0||!same_inode(st,&named)||
       !same_mount(fd,mount)||(!S_ISDIR(st->st_mode)&&!S_ISREG(st->st_mode))||
       (S_ISREG(st->st_mode)&&st->st_nlink!=1)){close(fd);errno=EPERM;return -1;}
    return fd;
}
static int cmp_names(const void *a,const void *b){return strcmp(*(char *const *)a,*(char *const *)b);}
static bool names(int fd,char ***out,size_t *count){
    *out=NULL;*count=0;int fresh=openat(fd,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fresh<0)return false;DIR *dir=fdopendir(fresh);if(!dir){close(fresh);return false;}
    char **v=calloc(WALK_CAP,sizeof(*v));bool ok=v!=NULL;
    if(ok){errno=0;struct dirent *item;
        while((item=readdir(dir))!=NULL){
            if(!strcmp(item->d_name,".")||!strcmp(item->d_name,".."))continue;
            if(*count==WALK_CAP||!(v[*count]=strdup(item->d_name))){ok=false;break;}
            ++*count;errno=0;
        }
        if(errno)ok=false;
    }
    closedir(dir);
    if(ok){qsort(v,*count,sizeof(*v),cmp_names);*out=v;return true;}
    for(size_t i=0;i<*count;++i)free(v[i]);free(v);*count=0;return false;
}
static void free_names(char **v,size_t n){for(size_t i=0;i<n;++i)free(v[i]);free(v);}
static bool hash_data(scan *s,const void *v,size_t n){return !s->hash||EVP_DigestUpdate(s->hash,v,n)==1;}
static bool add_bytes(scan *s,const struct stat *st){
    if(st->st_blocks<0)return false;
    uint64_t n=(uint64_t)st->st_blocks;
    if(n>UINT64_MAX/512U||s->bytes>UINT64_MAX-n*512U)return false;
    s->bytes+=n*512U;return true;
}
static bool walk(scan *s,int fd,const struct stat *st,const char *path,unsigned depth,bool root){
    if(!active(s)||depth>WALK_DEPTH||++s->count>WALK_CAP||!same_mount(fd,s->mount))return false;
    size_t len=strlen(path);if(len>1024U||(!root&&!vr_storage_key_valid(path,len)))return false;
    uint64_t fields[]={(uint64_t)st->st_dev,(uint64_t)st->st_ino,(uint64_t)st->st_mode,(uint64_t)st->st_nlink,
       (uint64_t)st->st_size,(uint64_t)st->st_mtim.tv_sec,(uint64_t)st->st_mtim.tv_nsec,
       root?0U:(uint64_t)st->st_ctim.tv_sec,root?0U:(uint64_t)st->st_ctim.tv_nsec,(uint64_t)len};
    if(!hash_data(s,fields,sizeof(fields))||!hash_data(s,path,len))return false;
    if(S_ISREG(st->st_mode)){
        if(st->st_nlink!=1||!add_bytes(s,st))return false;
        if(s->keys){
            if(s->key_count==VR_CLEANUP_KEYS||!(s->keys[s->key_count]=strdup(path)))return false;
            ++s->key_count;
        }
    }else if(S_ISDIR(st->st_mode)){
        char **list=NULL;size_t count=0;if(!names(fd,&list,&count))return false;
        bool ok=true;
        for(size_t i=0;i<count&&ok;++i){
            char next[1025];int n=snprintf(next,sizeof(next),"%s%s%s",path,*path?"/":"",list[i]);struct stat c;
            if(n<0||(size_t)n>=sizeof(next)){ok=false;break;}
            int child=child_open(fd,list[i],s->mount,&c);
            if(child<0){ok=false;break;}
            ok=walk(s,child,&c,next,depth+1U,false);
            struct stat after;if(fstat(child,&after)!=0||!same_stamp(&c,&after))ok=false;
            close(child);
        }
        free_names(list,count);if(!ok)return false;
    }else return false;
    struct stat after;return fstat(fd,&after)==0&&same_stamp(st,&after)&&active(s);
}
static bool uuid_canonical(const char *task){char normalized[37];return task&&strlen(task)==36U&&vr_subtitle_uuid(task,36U,normalized)&&!strcmp(task,normalized);}
bool vr_cleanup_fixture_fs_orphans(vr_cleanup_fixture_fs *f,const char *task,const atomic_bool *cancel,char **keys,size_t *count,vr_error *e){
    if(!count||!keys)return false;*count=0;
    if(!root_exact(f)||!uuid_canonical(task))return refused(e,"invalid synthetic terminal orphan root");
    static const char *const prefixes[]={"raw","final","sub","work","log","meta","dub"};
    scan s={.cancel=cancel,.end=now_sec()+15,.mount=f->mount,.keys=keys};bool ok=true;
    for(size_t i=0;i<7U&&ok;++i){
        struct stat st;int dir=child_open(f->fd,prefixes[i],f->mount,&st);
        if(dir<0){if(errno==ENOENT)continue;ok=false;break;}
        if(!S_ISDIR(st.st_mode)){close(dir);ok=false;break;}
        int sub=child_open(dir,task,f->mount,&st);int err=errno;close(dir);
        if(sub<0){if(err==ENOENT)continue;ok=false;break;}
        char path[64];(void)snprintf(path,sizeof(path),"%s/%s",prefixes[i],task);
        ok=S_ISDIR(st.st_mode)&&walk(&s,sub,&st,path,0U,true);close(sub);
    }
    if(!ok||!root_exact(f)||!active(&s)){
        for(size_t i=0;i<s.key_count;++i){free(keys[i]);keys[i]=NULL;}
        return refused(e,"synthetic orphan scan unsafe or outside bounds");
    }
    *count=s.key_count;return true;
}
static bool fingerprint(vr_cleanup_fixture_stage *st,const atomic_bool *cancel,unsigned char out[32],uint64_t *bytes){
    scan s={.cancel=cancel,.end=now_sec()+15,.mount=st->fs->mount,.hash=EVP_MD_CTX_new()};struct stat now;
    unsigned int len=0;bool ok=s.hash&&EVP_DigestInit_ex(s.hash,EVP_sha256(),NULL)==1&&
        fstat(st->fd,&now)==0&&same_stamp(&st->identity,&now)&&
        walk(&s,st->fd,&now,"",0U,true)&&EVP_DigestFinal_ex(s.hash,out,&len)==1&&len==32U;
    EVP_MD_CTX_free(s.hash);if(ok)*bytes=s.bytes;return ok;
}
static bool named_same(int parent,const char *name,const struct stat *st,uint64_t mount){
    struct stat a;int fd=child_open(parent,name,mount,&a);bool ok=fd>=0&&same_stamp(&a,st);
    if(fd>=0)close(fd);return ok;
}
static int rename_noreplace(int from,const char *name,int to,const char *dest){
    return (int)syscall(SYS_renameat2,from,name,to,dest,RENAME_NOREPLACE);
}
static bool parent_named(vr_cleanup_fixture_stage *s){
    if(!s||!s->key||!root_exact(s->fs))return false;
    const char *slash=strrchr(s->key,'/');if(!slash||slash==s->key)return false;
    size_t n=(size_t)(slash-s->key);char path[1025];if(n>=sizeof(path))return false;
    memcpy(path,s->key,n);path[n]=0;
    int fd=beneath(s->fs->fd,path,O_RDONLY|O_DIRECTORY,true);
    struct stat a,b;bool ok=fd>=0&&!fstat(fd,&a)&&!fstat(s->parent,&b)&&
      same_inode(&a,&b)&&same_inode(&a,&s->parent_identity)&&same_mount(fd,s->fs->mount);
    if(fd>=0)close(fd);return ok;
}
static bool sync_parent(vr_cleanup_fixture_stage *s){
    int fd=openat(s->parent,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);struct stat st;
    bool ok=fd>=0&&!fstat(fd,&st)&&same_inode(&st,&s->parent_identity)&&same_mount(fd,s->fs->mount)&&fsync(fd)==0;
    if(fd>=0)close(fd);return ok;
}
static bool write_all(int fd,const char *data,size_t n){
    while(n){ssize_t k=write(fd,data,n);if(k<0&&errno==EINTR)continue;if(k<=0)return false;data+=(size_t)k;n-=(size_t)k;}return true;
}
static bool journal_exact(vr_cleanup_fixture_stage *s){
    struct stat a,b;
    return s->journal>=0&&fstat(s->journal,&a)==0&&S_ISREG(a.st_mode)&&a.st_nlink==1&&a.st_uid==0&&
       (a.st_mode&0777)==0600&&same_inode(&a,&s->journal_identity)&&same_mount(s->journal,s->fs->mount)&&
       fstatat(s->fs->quarantine,s->journal_name,&b,AT_SYMLINK_NOFOLLOW)==0&&same_inode(&a,&b)&&root_exact(s->fs);
}
static bool journal_event(vr_cleanup_fixture_stage *s,const char *phase){
    char line[80];int n=snprintf(line,sizeof(line),"phase=%s\n",phase);
    bool ok=n>0&&(size_t)n<sizeof(line)&&journal_exact(s)&&write_all(s->journal,line,(size_t)n)&&
       fsync(s->journal)==0&&fsync(s->fs->quarantine)==0&&journal_exact(s);
    if(!ok)s->fs->tainted=true;return ok;
}
static void hex_encode(const unsigned char *v,size_t n,char *out){
    static const char hex[]="0123456789abcdef";
    for(size_t i=0;i<n;i++){out[2*i]=hex[v[i]>>4U];out[2*i+1U]=hex[v[i]&15U];}out[2*n]=0;
}
static bool journal_prepare(vr_cleanup_fixture_stage *s){
    int n=snprintf(s->journal_name,sizeof(s->journal_name),"journal-%s",s->staged);
    if(n<=0||(size_t)n>=sizeof(s->journal_name))return false;
    s->journal=openat(s->fs->quarantine,s->journal_name,O_WRONLY|O_CREAT|O_EXCL|O_APPEND|O_CLOEXEC|O_NOFOLLOW,0600);
    if(s->journal<0){s->fs->tainted=true;return false;}
    s->journal_created=true;
    if(fstat(s->journal,&s->journal_identity)||!journal_exact(s)){s->fs->tainted=true;return false;}
    char path[2049],digest[65],owner[193],header[4096];
    hex_encode((const unsigned char*)s->key,strlen(s->key),path);hex_encode(s->digest,32,digest);
    hex_encode((const unsigned char*)s->fs->lease_owner,strlen(s->fs->lease_owner),owner);
    n=snprintf(header,sizeof(header),"VR-CLEANUP-JOURNAL-1\nkey_hex=%s\nstaged=%s\nlease_hex=%s\ndatabase_system_id=%s\nroot_dev=%ju\nroot_ino=%ju\nmount=%" PRIu64
      "\nparent_dev=%ju\nparent_ino=%ju\nobject_dev=%ju\nobject_ino=%ju\nmode=%ju\nallocated=%" PRIu64 "\nfingerprint=%s\n",
      path,s->staged,owner,s->fs->authority->database_system_id,(uintmax_t)s->fs->identity.st_dev,(uintmax_t)s->fs->identity.st_ino,s->fs->mount,
      (uintmax_t)s->parent_identity.st_dev,(uintmax_t)s->parent_identity.st_ino,(uintmax_t)s->identity.st_dev,
      (uintmax_t)s->identity.st_ino,(uintmax_t)s->identity.st_mode,s->allocated,digest);
    if(n<=0||(size_t)n>=sizeof(header)||!write_all(s->journal,header,(size_t)n)||!journal_event(s,"prepared")){
        s->fs->tainted=true;return false;
    }return true;
}
void vr_cleanup_fixture_stage_hold(vr_cleanup_fixture_stage **sp){
    if(!sp||!*sp)return;vr_cleanup_fixture_stage *s=*sp;
    if((s->renamed||s->journal_created)&&!s->resolved){
        s->fs->tainted=true;
        if(s->fs->retained_count<VR_CLEANUP_KEYS){s->fs->retained[s->fs->retained_count++]=s;*sp=NULL;}
        return; /* no lost FD/ledger, even on cap */
    }
    *sp=NULL;if(s->journal>=0)close(s->journal);if(s->fd>=0)close(s->fd);if(s->parent>=0)close(s->parent);
    free(s->key);free(s->name);free(s);
}
bool vr_cleanup_fixture_stage_key(vr_cleanup_fixture_fs *f,const char *key,const atomic_bool *cancel,vr_cleanup_fixture_stage **out,vr_error *e){
    if(!out||*out)return refused(e,"cleanup stage output must be empty");
    if(!f||!f->fence_tx||!f->lease_owner[0]||f->tainted||f->commit_pending||f->commit_confirmed||f->active_stages>=VR_CLEANUP_KEYS||
       !root_exact(f)||!key||strlen(key)>1024U||!strchr(key,'/')||!vr_storage_key_valid(key,strlen(key))||
       !strncmp(key,".quarantine",11U)||(cancel&&atomic_load(cancel)))return refused(e,"invalid owned staging key or producer fence");
    vr_cleanup_fixture_stage *s=calloc(1,sizeof(*s));char *copy=strdup(key);
    if(!s||!copy){free(s);free(copy);return false;}
    s->fs=f;s->fd=s->journal=-1;s->key=strdup(key);s->parent=openat(f->fd,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    char *cursor=copy,*slash;
    while(s->parent>=0&&(slash=strchr(cursor,'/'))!=NULL){
        *slash=0;struct stat st;int next=child_open(s->parent,cursor,f->mount,&st);
        close(s->parent);s->parent=next;if(next>=0&&!S_ISDIR(st.st_mode)){close(next);s->parent=-1;}
        cursor=slash+1;
    }
    if(s->parent>=0){s->name=strdup(cursor);if(s->name)s->fd=child_open(s->parent,s->name,f->mount,&s->identity);}
    free(copy);
    if(!s->key||s->fd<0||fstat(s->parent,&s->parent_identity)||!parent_named(s)||
       !fingerprint(s,cancel,s->digest,&s->allocated)||!root_exact(f)||
       !named_same(s->parent,s->name,&s->identity,f->mount)||(cancel&&atomic_load(cancel))||f->sequence==UINT_MAX)goto reject;
    (void)snprintf(s->staged,sizeof(s->staged),"object-%u",++f->sequence);
    if(!journal_prepare(s))goto reject;
    if(!parent_named(s)||!named_same(s->parent,s->name,&s->identity,f->mount)||(cancel&&atomic_load(cancel))||
       rename_noreplace(s->parent,s->name,f->quarantine,s->staged)!=0){
        struct stat absent;
        if(parent_named(s)&&named_same(s->parent,s->name,&s->identity,f->mount)&&
           fstatat(f->quarantine,s->staged,&absent,AT_SYMLINK_NOFOLLOW)<0&&errno==ENOENT&&
           journal_event(s,"aborted_before_rename"))s->resolved=true;
        else f->tainted=true;
        goto reject;
    }
    s->renamed=true;++f->active_stages;*out=s;
    /* Durable prepared record existed before rename. Synchronize both
     * directories and exact staged identity before reporting success. */
    unsigned char actual[32];uint64_t bytes=0;
    s->exact=named_same(f->quarantine,s->staged,&s->identity,f->mount)&&parent_named(s)&&sync_parent(s)&&
        fingerprint(s,cancel,actual,&bytes)&&bytes==s->allocated&&!memcmp(actual,s->digest,sizeof(actual))&&journal_event(s,"staged");
    if(!s->exact){f->tainted=true;return refused(e,"cleanup quarantine identity uncertain; retained");}
    return true;
reject:
    vr_cleanup_fixture_stage_hold(&s);if(s)*out=s;
    return refused(e,"cleanup staging refused before rename");
}
static bool staged_exact(vr_cleanup_fixture_stage *s){
    unsigned char actual[32];uint64_t bytes=0;
    return s&&s->renamed&&!s->resolved&&s->exact&&parent_named(s)&&root_exact(s->fs)&&journal_exact(s)&&
       named_same(s->fs->quarantine,s->staged,&s->identity,s->fs->mount)&&
       fingerprint(s,NULL,actual,&bytes)&&bytes==s->allocated&&!memcmp(actual,s->digest,sizeof(actual));
}
bool vr_cleanup_fixture_restore(vr_cleanup_fixture_stage **sp,vr_error *e){
    if(!sp||!staged_exact(*sp))return refused(e,"cleanup rollback cannot prove quarantine identity");
    vr_cleanup_fixture_stage *s=*sp;vr_cleanup_fixture_fs *f=s->fs;
    if(!f->fence_tx||f->commit_pending||f->commit_confirmed||!journal_event(s,"restore_intent")||
       !parent_named(s)||rename_noreplace(f->quarantine,s->staged,s->parent,s->name)!=0||
       !named_same(s->parent,s->name,&s->identity,f->mount)||!sync_parent(s)||!journal_event(s,"restored")){
        f->tainted=true;return refused(e,"cleanup rollback retained without overwrite");
    }
    s->resolved=true;--f->active_stages;vr_cleanup_fixture_stage_hold(sp);return true;
}
static bool remove_owned(int parent,const char *name,uint64_t mount,unsigned depth,size_t *count){
    if(depth>WALK_DEPTH||++*count>WALK_CAP)return false;
    struct stat st;int fd=child_open(parent,name,mount,&st);if(fd<0)return false;
    bool ok=true;
    if(S_ISDIR(st.st_mode)){
        char **list=NULL;size_t n=0;
        ok=names(fd,&list,&n);
        for(size_t i=0;i<n&&ok;++i)ok=remove_owned(fd,list[i],mount,depth+1U,count);
        free_names(list,n);
    }
    struct stat actual;
    /* Directory timestamps legitimately change removing children, but
     * identity and same mount must remain exact in this private quarantine. */
    if(ok&&fstatat(parent,name,&actual,AT_SYMLINK_NOFOLLOW)==0&&same_inode(&actual,&st)&&same_mount(fd,mount))
        ok=unlinkat(parent,name,S_ISDIR(st.st_mode)?AT_REMOVEDIR:0)==0;
    else ok=false;
    close(fd);return ok;
}
bool vr_cleanup_fixture_finalize(vr_cleanup_fixture_stage **sp,uint64_t *released,vr_error *e){
    if(!released)return false;*released=0;
    if(!sp||!staged_exact(*sp))return refused(e,"cleanup finalization cannot prove quarantine identity");
    vr_cleanup_fixture_stage *s=*sp;vr_cleanup_fixture_fs *f=s->fs;size_t count=0;
    if(f->tainted||f->fence_tx||f->commit_pending||!f->commit_confirmed||
       !journal_event(s,"commit_confirmed")||!journal_event(s,"delete_intent")||
       !remove_owned(f->quarantine,s->staged,f->mount,0U,&count)||!journal_event(s,"finalized")){
        f->tainted=true;return refused(e,"cleanup quarantine finalization incomplete; retained evidence");
    }
    *released=s->allocated;s->resolved=true;--f->active_stages;vr_cleanup_fixture_stage_hold(sp);return true;
}
