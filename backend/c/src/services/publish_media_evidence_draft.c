#define _GNU_SOURCE
#include "videoroll/publish_media_evidence_draft.h"
#include "videoroll/publish_all_prepare_draft.h"
#include "videoroll/storage.h"
#include "subtitle_request.h"
#include <yyjson.h>
#include <linux/openat2.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <poll.h>
#include <pthread.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <locale.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#define KEY_MAX 1024U
#define EVIDENCE_MAX 8U
#define PROBE_MAX (256U*1024U)
#define MEDIA_MAX (UINT64_C(128)*1024U*1024U*1024U)
#define PROBE_TIMEOUT 30.0
#define HASH_TIMEOUT 180.0
typedef struct{
    char id[37],sha[65],registry_sha[65],dub_job[37],dub_workflow[37],dub_model[37],dub_digest[65];
    uint64_t size,registry_size;
    bool has_sha,has_size,registry,live;
} ledger;
typedef struct{
    int fd;vr_publish_media_kind kind;char key[KEY_MAX+1U],sha[65];
    uint64_t size;struct stat identity;ledger before;bool video_probed;
} media;
struct vr_publish_media_process_authority {
    pid_t pid,tid;dev_t net_dev,mnt_dev;ino_t net_ino,mnt_ino;
    bool sole_reaper,private_net_mnt,trusted_runtime;
};
/* No constructor or setter exists in the draft. A compile flag alone
 * cannot mint authority. Future isolated supervisor must establish
 * private nonpropagating mount/net/no-route state and exclusive reaper
 * before registration; token never supplied by HTTP/fixture marker. */
static const vr_publish_media_process_authority *registered_authority=NULL;
struct vr_publish_media_scope{
    vr_db_pool *db;const vr_config *cfg;const vr_publish_media_process_authority *authority;
    char task[37];char *root_path,*shared_path,*binary_path;
    int root,shared,binary;struct stat root_id,binary_id;bool direct,direct_consumed,direct_commit_pending,direct_commit_uncertain;vr_db_transaction *direct_tx;
    char binary_sha[65];media entries[EVIDENCE_MAX];size_t count;pid_t pending_child;bool pending_group,tainted;
};
typedef struct {const atomic_bool *cancel;double end;} duration_guard;
static int fail(vr_error *e,int s,const char *m){
    vr_error_set(e,s==400?VR_ERROR_INVALID_ARGUMENT:s==409?VR_ERROR_CONFLICT:s==501||s==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",m);return s;
}
static bool authority_valid(const vr_publish_media_process_authority *a){
    if(!a||a!=registered_authority||!a->sole_reaper||!a->private_net_mnt||!a->trusted_runtime||
       a->pid!=getpid()||a->tid!=(pid_t)syscall(SYS_gettid))return false;
    struct sigaction child;struct stat net,mnt;
    /* Custom handlers could reap even without SA_NOCLDWAIT. */
    return !sigaction(SIGCHLD,NULL,&child)&&child.sa_handler==SIG_DFL&&!(child.sa_flags&SA_NOCLDWAIT)&&
      !stat("/proc/self/ns/net",&net)&&!stat("/proc/self/ns/mnt",&mnt)&&
      net.st_dev==a->net_dev&&net.st_ino==a->net_ino&&mnt.st_dev==a->mnt_dev&&mnt.st_ino==a->mnt_ino;
}
static bool owner_uuid(const char *s){char c[37];return s&&strlen(s)==36&&vr_subtitle_uuid(s,36,c)&&!strcmp(s,c);}
static const char *kind_name(vr_publish_media_kind k){
    switch(k){case VR_MEDIA_FINAL:return "video_final";case VR_MEDIA_COVER:return "cover_image";
    case VR_MEDIA_DUB:return "video_dubbed";case VR_MEDIA_RAW:return "video_raw";case VR_MEDIA_METADATA:return "metadata_json";}return NULL;
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static double now(void){struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return -1.0;return (double)t.tv_sec+(double)t.tv_nsec/1e9;}
static bool guarded(void *context,vr_error *e){
    duration_guard *g=context;double n=now();if(!active(g->cancel)||n<0||n>=g->end){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"media evidence canceled or deadline exceeded");return false;
    }return true;
}
static bool hex(const char *s){
    if(!s||strlen(s)!=64)return false;
    for(size_t i=0;i<64;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')||(s[i]>='A'&&s[i]<='F')))return false;
    return true;
}
static bool number(const char *s,uint64_t *out){
    if(!s||!*s)return false;uint64_t n=0;
    for(;*s;s++){if(*s<'0'||*s>'9'||n>(UINT64_MAX-(unsigned)(*s-'0'))/10U)return false;n=n*10U+(unsigned)(*s-'0');}
    *out=n;return true;
}
static bool uuidcol(vr_db_result *r,size_t c,char out[37]){
    const char *v=vr_db_result_value(r,0,c,NULL);if(!owner_uuid(v))return false;memcpy(out,v,37);return true;
}
static bool optional_sha(vr_db_result *r,size_t c,char out[65],bool *present){
    *present=false;if(vr_db_result_is_null(r,0,c))return true;size_t n=0;
    const char *v=vr_db_result_value(r,0,c,&n);if(!v)return false;if(!n)return true;
    if(n!=64||strlen(v)!=n||!hex(v))return false;memcpy(out,v,65);*present=true;return true;
}
static bool optional_size(vr_db_result *r,size_t c,uint64_t *out,bool *present){
    *present=false;if(vr_db_result_is_null(r,0,c))return true;
    const char *v=vr_db_result_value(r,0,c,NULL);if(!number(v,out)||*out>MEDIA_MAX)return false;*present=true;return true;
}
static bool root_equal(const struct stat *a,const struct stat *b){return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&S_ISDIR(b->st_mode);}
static bool same(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&
      a->st_nlink==b->st_nlink&&a->st_size==b->st_size&&a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
      a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec&&S_ISREG(b->st_mode);
}
static int open_under(int root,const char *relative,uint64_t flags,bool no_mount){
    if(!relative||!vr_storage_key_valid(relative,strlen(relative)))return -1;
    struct open_how how={.flags=flags|O_CLOEXEC,.resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    if(no_mount)how.resolve|=RESOLVE_NO_XDEV;
    return (int)syscall(SYS_openat2,root,relative,&how,sizeof(how));
}
static int absolute(const char *path,uint64_t flags){
    if(!path||path[0]!='/'||!path[1]||strlen(path)>4096)return -1;
    int slash=open("/",O_PATH|O_DIRECTORY|O_CLOEXEC);if(slash<0)return -1;
    int fd=open_under(slash,path+1,flags,false);close(slash);return fd;
}
static bool trusted_root(const struct stat *s){
    return S_ISDIR(s->st_mode)&&(s->st_uid==0||s->st_uid==geteuid())&&!(s->st_mode&(S_IWGRP|S_IWOTH));
}
static bool trusted_executable(const struct stat *s){
    return S_ISREG(s->st_mode)&&s->st_uid==0&&!(s->st_mode&(S_IWGRP|S_IWOTH|S_ISUID|S_ISGID))&&
      (s->st_mode&(S_IXUSR|S_IXGRP|S_IXOTH))&&s->st_size>0&&(uint64_t)s->st_size<=UINT64_C(134217728);
}
static bool root_current(vr_publish_media_scope *s){
    struct stat a,b,c,d;int root=absolute(s->root_path,O_PATH|O_DIRECTORY),shared=-1;
    bool ok=root>=0&&s->root>=0&&!fstat(root,&a)&&!fstat(s->root,&c)&&trusted_root(&a)&&trusted_root(&c)&&
       root_equal(&s->root_id,&a)&&root_equal(&a,&c);
    if(!s->direct){
        shared=absolute(s->shared_path,O_PATH|O_DIRECTORY);
        ok=ok&&shared>=0&&s->shared>=0&&!fstat(shared,&b)&&!fstat(s->shared,&d)&&
          trusted_root(&b)&&trusted_root(&d)&&root_equal(&a,&b)&&root_equal(&a,&d);
    }
    if(root>=0)close(root);if(shared>=0)close(shared);return ok;
}
static bool binary_current(vr_publish_media_scope *s){
    if(s->direct)return s->binary<0&&!s->binary_path;
    struct stat a,b;int fd=absolute(s->binary_path,O_RDONLY|O_NONBLOCK);
    bool ok=fd>=0&&!fstat(fd,&a)&&!fstat(s->binary,&b)&&trusted_executable(&a)&&same(&s->binary_id,&a)&&same(&a,&b);
    if(fd>=0)close(fd);return ok;
}
static void scope_free(vr_publish_media_scope *s){
    if(!s)return;for(size_t i=0;i<s->count;i++)if(s->entries[i].fd>=0)close(s->entries[i].fd);
    if(s->root>=0)close(s->root);if(s->shared>=0)close(s->shared);if(s->binary>=0)close(s->binary);
    free(s->root_path);free(s->shared_path);free(s->binary_path);free(s);
}
int vr_publish_media_scope_open_draft(vr_db_pool *db,const vr_config *cfg,const char *task,
    const char *expected,const vr_publish_media_process_authority *authority,const atomic_bool *cancel,vr_publish_media_scope **out,vr_error *e){
    if(!out||*out)return fail(e,501,"publication media output scope must be empty");
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"publication media evidence not qualified");
#endif
    if(!authority_valid(authority)||!db||!cfg||!owner_uuid(task)||!hex(expected)||!cfg->storage_root||!cfg->social_storage_root||
      !cfg->ffprobe_binary||!cfg->social_publish_allowed||!active(cancel))return fail(e,501,"publication media runtime not qualified");
    vr_publish_media_scope *s=calloc(1,sizeof(*s));if(!s)return 500;
    s->root=s->shared=s->binary=-1;s->db=db;s->cfg=cfg;s->authority=authority;memcpy(s->task,task,37);
    s->root_path=strdup(cfg->storage_root);s->shared_path=strdup(cfg->social_storage_root);s->binary_path=strdup(cfg->ffprobe_binary);
    int rc=500;struct stat shared,after;uint64_t size=0;double t=now();duration_guard g={cancel,t+30};
    if(!s->root_path||!s->shared_path||!s->binary_path||t<0)goto done;
    s->root=absolute(s->root_path,O_PATH|O_DIRECTORY);s->shared=absolute(s->shared_path,O_PATH|O_DIRECTORY);
    if(s->root<0||s->shared<0||fstat(s->root,&s->root_id)||fstat(s->shared,&shared)||
       !trusted_root(&s->root_id)||!trusted_root(&shared)||!root_equal(&s->root_id,&shared)){
        rc=fail(e,409,"conflict: SAU and V2 media roots are not identical trusted directories");goto done;
    }
    s->binary=absolute(s->binary_path,O_RDONLY|O_NONBLOCK);
    if(s->binary<0||fstat(s->binary,&s->binary_id)||!trusted_executable(&s->binary_id)||
       !vr_storage_fd_sha256_controlled(s->binary,s->binary_sha,&size,guarded,&g,e)||
       size!=(uint64_t)s->binary_id.st_size||strcasecmp(expected,s->binary_sha)||fstat(s->binary,&after)||
       !same(&s->binary_id,&after)||!binary_current(s)||!root_current(s)){
        rc=fail(e,501,"publication ffprobe executable/root identity not qualified");goto done;
    }
    *out=s;return 200;
done:scope_free(s);return rc;
}
int vr_publish_media_direct_scope_open_draft(vr_db_pool *db,const vr_config *cfg,const char *task,
    const vr_publish_media_process_authority *authority,const atomic_bool *cancel,vr_publish_media_scope **out,vr_error *e){
    if(!out||*out)return fail(e,501,"Bilibili direct media output scope must be empty");
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"Bilibili direct media evidence not qualified");
#endif
    if(!authority_valid(authority)||!db||!cfg||!owner_uuid(task)||!cfg->native_bilibili_allowed||!cfg->storage_root||
       cfg->storage_root[0]!='/'||!cfg->storage_root[1]||strlen(cfg->storage_root)>4096||
       !vr_storage_key_valid(cfg->storage_root+1,strlen(cfg->storage_root+1))||!active(cancel))
        return fail(e,501,"Bilibili direct media scope not qualified");
    vr_publish_media_scope *s=calloc(1,sizeof(*s));if(!s)return 500;
    s->direct=true;s->root=s->shared=s->binary=-1;s->db=db;s->cfg=cfg;s->authority=authority;memcpy(s->task,task,37);
    s->root_path=strdup(cfg->storage_root);
    if(!s->root_path){scope_free(s);return 500;}
    /* Root remains unopened until actual new intent, after original
     * prior receipt under task/batch locks; existing receipt survives
     * retained-media removal or currently absent physical root. */
    *out=s;return 200;
}
static int direct_identity(vr_publish_media_scope *s,vr_db_pool *db,const vr_config *cfg,const char *task,
    const atomic_bool *cancel,vr_error *e){
    if(!s||!s->direct||s->tainted||!authority_valid(s->authority)||!db||s->db!=db||!cfg||s->cfg!=cfg||!cfg->native_bilibili_allowed||
       !task||strcmp(s->task,task)||!cfg->storage_root||strcmp(s->root_path,cfg->storage_root)||!active(cancel)||
       (s->root>=0&&!root_current(s)))return fail(e,501,"Bilibili direct media authority/task not qualified");
    return 200;
}
int vr_publish_media_direct_scope_verify_draft(vr_publish_media_scope *s,vr_db_pool *db,const vr_config *cfg,const char *task,
    const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"Bilibili direct media evidence not qualified");
#endif
    int status=direct_identity(s,db,cfg,task,cancel,e);if(status!=200)return status;
    return !s->direct_consumed?200:fail(e,501,"Bilibili direct media scope already bound to one transaction");
}
int vr_publish_media_direct_scope_bind_tx_draft(vr_publish_media_scope *s,vr_db_pool *db,const vr_config *cfg,const char *task,
    vr_db_transaction *tx,const atomic_bool *cancel,vr_error *e){
    if(!tx)return fail(e,501,"Bilibili direct final transaction not qualified");
    int status=vr_publish_media_direct_scope_verify_draft(s,db,cfg,task,cancel,e);if(status!=200)return status;
    s->direct_tx=tx;s->direct_consumed=true;return 200;
}
int vr_publish_media_direct_scope_bound_draft(vr_publish_media_scope *s,vr_db_pool *db,const vr_config *cfg,const char *task,
    vr_db_transaction *tx,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"Bilibili direct media evidence not qualified");
#endif
    int status=direct_identity(s,db,cfg,task,cancel,e);if(status!=200)return status;
    return tx&&s->direct_tx==tx?200:fail(e,501,"Bilibili direct final transaction not owned");
}
int vr_publish_media_direct_commit_begin_draft(vr_publish_media_scope *s,vr_db_transaction *tx,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"Bilibili direct commit proof not qualified");
#endif
    if(!s||!s->direct||!authority_valid(s->authority)||!tx||s->direct_tx!=tx||s->direct_commit_pending||s->direct_commit_uncertain)
        return fail(e,501,"Bilibili direct commit transaction not qualified");
    s->direct_commit_pending=true;return 200;
}
int vr_publish_media_direct_commit_end_draft(vr_publish_media_scope *s,bool committed,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"Bilibili direct commit proof not qualified");
#endif
    if(!s||!s->direct||!s->direct_commit_pending||!authority_valid(s->authority))return fail(e,503,"Bilibili direct commit confirmation unavailable");
    s->direct_tx=NULL;
    if(!committed){s->direct_commit_uncertain=true;return fail(e,503,"Bilibili direct commit outcome uncertain");}
    s->direct_commit_pending=false;return 200;
}
static int direct_root(vr_publish_media_scope *s,vr_error *e){
    if(s->root>=0)return root_current(s)?200:fail(e,409,"Bilibili direct storage root changed");
    int root=absolute(s->root_path,O_PATH|O_DIRECTORY);struct stat identity;
    if(root<0||fstat(root,&identity)||!trusted_root(&identity)){
        if(root>=0)close(root);return fail(e,409,"Bilibili direct storage root not qualified");
    }
    s->root=root;s->root_id=identity;
    if(!root_current(s))return fail(e,409,"Bilibili direct storage root changed");
    return 200;
}
/* Exact ledger fields only. Always read a fixed task+kind+key; transaction
 * callers may additionally lock task and these exact rows. */
static int ledger_read(vr_db_transaction *tx,const char *task,vr_publish_media_kind kind,const char *key,bool lock,ledger *out,vr_error *e){
    memset(out,0,sizeof(*out));const char *k=kind_name(kind),*p[]={task,k,key};vr_db_result *r=NULL;int rc=500;
    if(!k)return fail(e,501,"publication media kind not qualified");
    const char *q=lock?
      "SELECT a.id::text,a.sha256,a.size_bytes::text FROM assets a JOIN tasks t ON t.id=a.task_id WHERE a.task_id=$1::uuid AND a.kind::text=$2 AND a.storage_key=$3 AND t.runtime_owner='rust' ORDER BY a.created_at DESC,a.id DESC LIMIT 1 FOR UPDATE OF a":
      "SELECT a.id::text,a.sha256,a.size_bytes::text FROM assets a JOIN tasks t ON t.id=a.task_id WHERE a.task_id=$1::uuid AND a.kind::text=$2 AND a.storage_key=$3 AND t.runtime_owner='rust' ORDER BY a.created_at DESC,a.id DESC LIMIT 1";
    if(!vr_db_transaction_query(tx,q,3,p,&r,e))goto done;
    if(vr_db_result_rows(r)!=1||!uuidcol(r,0,out->id)||!optional_sha(r,1,out->sha,&out->has_sha)||!optional_size(r,2,&out->size,&out->has_size)){
       rc=fail(e,409,"conflict: original asset does not belong to Rust task");goto done;
    }
    vr_db_result_free(r);r=NULL;
    q=lock?"SELECT state='live',checksum_sha256,size_bytes::text FROM storage_objects WHERE storage_key=$1 FOR UPDATE":
           "SELECT state='live',checksum_sha256,size_bytes::text FROM storage_objects WHERE storage_key=$1";
    if(!vr_db_transaction_query(tx,q,1,&key,&r,e))goto done;
    out->registry=vr_db_result_rows(r)==1U;
    if(out->registry){bool digest=false,size=false;const char *v=vr_db_result_value(r,0,0,NULL);
        out->live=v&&!strcmp(v,"t");
        if(!out->live||!optional_sha(r,1,out->registry_sha,&digest)||!digest||
           !optional_size(r,2,&out->registry_size,&size)||!size){rc=fail(e,409,"conflict: publication media registry identity mismatch");goto done;}}
    if(!strncmp(key,"v2/",3)&&!out->registry){rc=fail(e,409,"conflict: native media registry missing");goto done;}
    if(kind==VR_MEDIA_DUB){
       vr_db_result_free(r);r=NULL;const char *params[]={task,key};
       /* Both original compatibility views project this single physical
        * row (migrations 20261123000023/26); lock exact chosen proof. */
       q=lock?"SELECT id::text,workflow_id::text,dubbing_model_job_id::text,encode(sha256(convert_to(jsonb_build_array(generation,dubbing_source_video_key,dubbing_source_srt_key,dubbing_output_video_key,dubbing_model_status,dubbing_run_created_at)::text,'UTF8')),'hex') FROM operation_inbox WHERE task_id=$1::uuid AND dubbing_output_video_key=$2 AND runtime_engine='rust-v2' AND stage='dubbing' AND status='succeeded' AND dubbing_model_status='succeeded' ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE":
              "SELECT id::text,workflow_id::text,dubbing_model_job_id::text,encode(sha256(convert_to(jsonb_build_array(generation,dubbing_source_video_key,dubbing_source_srt_key,dubbing_output_video_key,dubbing_model_status,dubbing_run_created_at)::text,'UTF8')),'hex') FROM operation_inbox WHERE task_id=$1::uuid AND dubbing_output_video_key=$2 AND runtime_engine='rust-v2' AND stage='dubbing' AND status='succeeded' AND dubbing_model_status='succeeded' ORDER BY created_at DESC,id DESC LIMIT 1";
       bool digest=false;
       if(!vr_db_transaction_query(tx,q,2,params,&r,e))goto done;
       if(vr_db_result_rows(r)!=1||!uuidcol(r,0,out->dub_job)||!uuidcol(r,1,out->dub_workflow)||!uuidcol(r,2,out->dub_model)||
          !optional_sha(r,3,out->dub_digest,&digest)||!digest){rc=fail(e,409,"conflict: P2 dubbing job has not succeeded for this task");goto done;}
    }
    rc=200;
done:vr_db_result_free(r);return rc;
}
static int snapshot(vr_publish_media_scope *s,vr_publish_media_kind kind,const char *key,ledger *out,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;int rc=500;
    if(!vr_db_transaction_begin(s->db,&tx,e)||!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='5s'",0,NULL,&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    rc=ledger_read(tx,s->task,kind,key,false,out,e);
done:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return rc;
}
static bool ledger_same(const ledger *a,const ledger *b){
    return !strcmp(a->id,b->id)&&a->has_sha==b->has_sha&&a->has_size==b->has_size&&
       a->registry==b->registry&&a->live==b->live&&!strcmp(a->sha,b->sha)&&a->size==b->size&&
       !strcmp(a->registry_sha,b->registry_sha)&&a->registry_size==b->registry_size&&
       !strcmp(a->dub_job,b->dub_job)&&!strcmp(a->dub_workflow,b->dub_workflow)&&!strcmp(a->dub_model,b->dub_model)&&!strcmp(a->dub_digest,b->dub_digest);
}
static bool ledger_matches(const ledger *l,const char *sha,uint64_t n){
    return n>0&&(!l->has_sha||!strcasecmp(l->sha,sha))&&(!l->has_size||l->size==n)&&
       (!l->registry||(l->live&&!strcmp(l->registry_sha,sha)&&l->registry_size==n));
}
/* A historical legacy row may become correctly registered between
 * independent target transactions. Original pin permits the exact live
 * hash/size only; no native, deleted, different or changed asset accepted. */
static bool ledger_compatible(const media *m,const ledger *l){
    if(ledger_same(&m->before,l))return true;
    if(!strncmp(m->key,"v2/",3)||m->before.registry||!l->registry||!ledger_matches(l,m->sha,m->size))return false;
    ledger copy=*l;copy.registry=false;copy.live=false;copy.registry_sha[0]=0;copy.registry_size=0;
    return ledger_same(&m->before,&copy);
}
static bool file_current(vr_publish_media_scope *s,const media *m){
    struct stat a,b;int named=open_under(s->root,m->key,O_RDONLY|O_NONBLOCK,true);
    bool ok=named>=0&&!fstat(m->fd,&a)&&!fstat(named,&b)&&same(&m->identity,&a)&&same(&a,&b);
    if(named>=0)close(named);return ok;
}

/* The fd protocol never accepts a pathname or arbitrary input descriptor
 * from metadata/media. No file/network protocols even for nested demuxers.
 * Unsupported installed ffprobe builds must hold, not fall back to file:. */
static char *const probe_argv[]={(char*)"ffprobe",(char*)"-v",(char*)"error",
    (char*)"-protocol_whitelist",(char*)"fd",
    (char*)"-format_whitelist",(char*)"mov,mp4,m4a,3gp,3g2,mj2,matroska,webm",
    (char*)"-show_entries",(char*)"format=duration,format_name,bit_rate:stream=codec_type,codec_name,width,height,pix_fmt,bits_per_raw_sample,avg_frame_rate,r_frame_rate,bit_rate",
    (char*)"-of",(char*)"json",(char*)"-fd",(char*)"0",(char*)"fd:",NULL};
static char *const probe_env[]={(char*)"LANG=C",(char*)"LC_ALL=C",(char*)"TZ=UTC",NULL};
static void child_probe(pid_t parent,int source,int output,int sink,int binary){
    struct sigaction action={.sa_handler=SIG_DFL};sigset_t empty;
    if(sigemptyset(&action.sa_mask)||sigemptyset(&empty))_exit(127);
    for(int signal_number=1;signal_number<NSIG;signal_number++){
        if(signal_number==SIGKILL||signal_number==SIGSTOP)continue;
        if(sigaction(signal_number,&action,NULL)!=0&&errno!=EINVAL)_exit(127);
    }
    struct rlimit cpu={30,30},as={UINT64_C(1073741824),UINT64_C(1073741824)},files={64,64},core={0,0};
    if(setpgid(0,0)||prctl(PR_SET_PDEATHSIG,SIGKILL)||getppid()!=parent||
       prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0)||setrlimit(RLIMIT_CPU,&cpu)||setrlimit(RLIMIT_AS,&as)||
       setrlimit(RLIMIT_NOFILE,&files)||setrlimit(RLIMIT_CORE,&core)||
       dup2(source,STDIN_FILENO)<0||dup2(output,STDOUT_FILENO)<0||dup2(sink,STDERR_FILENO)<0||dup3(binary,3,O_CLOEXEC)<0)
        _exit(127);
    if(syscall(SYS_close_range,4U,UINT_MAX,0U)!=0||sigprocmask(SIG_SETMASK,&empty,NULL)!=0)_exit(127);
    /* Exact opened executable; no PATH, shell, inherited auth or loader
     * environment. Pinned executable digest and immutable trusted system
     * loader/runtime remain operator preconditions. */
    syscall(SYS_execveat,3,"",probe_argv,probe_env,AT_EMPTY_PATH);_exit(127);
}
static bool decimal(const char *s,size_t n){
    size_t i=0,digits=0;if(i<n&&(s[i]=='+'||s[i]=='-'))i++;
    while(i<n&&s[i]>='0'&&s[i]<='9'){i++;digits++;}
    if(i<n&&s[i]=='.'){i++;while(i<n&&s[i]>='0'&&s[i]<='9'){i++;digits++;}}
    if(!digits)return false;
    if(i<n&&(s[i]=='e'||s[i]=='E')){i++;if(i<n&&(s[i]=='+'||s[i]=='-'))i++;
        size_t at=i;while(i<n&&s[i]>='0'&&s[i]<='9')i++;if(at==i)return false;}
    return i==n;
}
static bool valid_probe(const char *value,size_t length){
    yyjson_doc *d=yyjson_read(value,length,0);if(!d)return false;
    yyjson_val *r=yyjson_doc_get_root(d),*format=yyjson_obj_get(r,"format"),*dur=yyjson_obj_get(format,"duration"),
       *streams=yyjson_obj_get(r,"streams");bool valid=false;
    if(yyjson_is_str(dur)&&yyjson_get_len(dur)>0&&yyjson_get_len(dur)<=64){
        const char *s=yyjson_get_str(dur);char *end=NULL;size_t n=yyjson_get_len(dur);
        locale_t locale=newlocale(LC_NUMERIC_MASK,"C",(locale_t)0);
        if(locale&&strlen(s)==n&&decimal(s,n)){
            errno=0;double duration=strtod_l(s,&end,locale);
            if(end==s+n&&errno!=ERANGE&&isfinite(duration)&&duration>=0.1&&yyjson_is_arr(streams)){
                yyjson_val *v;size_t i,count;
                yyjson_arr_foreach(streams,i,count,v)if(yyjson_equals_str(yyjson_obj_get(v,"codec_type"),"video")){valid=true;break;}
            }
        }
        if(locale)freelocale(locale);
    }
    yyjson_doc_free(d);return valid;
}
/* Exclusive unreaped child ownership is a qualification requirement: no
 * global SIGCHLD handler may consume it. WNOWAIT keeps group leader PID
 * reserved until the owned group has been killed and leader reaped. */
static bool observe_child(pid_t child,siginfo_t *si,bool wait){
    memset(si,0,sizeof(*si));int rc;
    do{rc=waitid(P_PID,(id_t)child,si,WEXITED|WNOWAIT|(wait?0:WNOHANG));}while(rc<0&&errno==EINTR);
    return rc==0;
}
static bool stop_owned(vr_publish_media_scope *scope,pid_t child,bool group,bool *exited_ok){
    siginfo_t si;*exited_ok=false;
    if(!authority_valid(scope->authority)||!observe_child(child,&si,false))return false; /* no signal if ownership uncertain */
    if(si.si_pid==child)*exited_ok=si.si_code==CLD_EXITED&&si.si_status==0;
    if(group){if(kill(-child,SIGKILL)!=0&&errno!=ESRCH)return false;}
    if(kill(child,SIGKILL)!=0&&errno!=ESRCH)return false;
    int status;double start=now();if(start<0)return false;
    for(;;){pid_t n=waitpid(child,&status,WNOHANG);
        if(n==child){if(!group||kill(-child,0)==0||errno!=ESRCH)return false;return true;}if(n<0&&errno!=EINTR)return false;
        double t=now();if(t<0||t-start>=5.0)return false;
        (void)poll(NULL,0,50);
    }
}
static int probe(vr_publish_media_scope *s,media *m,const atomic_bool *cancel,vr_error *e){
    if(!authority_valid(s->authority)||!active(cancel)||!binary_current(s)||!root_current(s)||!file_current(s,m))return fail(e,409,"conflict: publication media or probe changed");
    int pipes[2]={-1,-1},sink=-1,input=-1,binary=-1;int rc=500;pid_t child=-1;
    char *buffer=malloc(PROBE_MAX+1U);size_t length=0;bool complete=false,finished=false,group=false,stopped=false,exit_ok=false;
    double start=now(),deadline=start+PROBE_TIMEOUT;pid_t parent=getpid();
    siginfo_t si;
    if(!buffer||start<0||pipe2(pipes,O_CLOEXEC))goto done;
    /* Duplicate all child descriptors above fixed 0..3 to avoid aliases,
     * and provide a dup of opened media independent of path input. */
    sink=open("/dev/null",O_WRONLY|O_CLOEXEC);
    if(sink<0)goto done;int duplicate=fcntl(sink,F_DUPFD_CLOEXEC,10);close(sink);sink=duplicate;
    input=fcntl(m->fd,F_DUPFD_CLOEXEC,10);binary=fcntl(s->binary,F_DUPFD_CLOEXEC,10);
    duplicate=fcntl(pipes[1],F_DUPFD_CLOEXEC,10);close(pipes[1]);pipes[1]=duplicate;
    if(sink<0||input<0||binary<0||pipes[1]<0)goto done;
    if(fcntl(pipes[0],F_SETFL,O_NONBLOCK)!=0)goto done;
    sigset_t all,previous;
    if(!authority_valid(s->authority)||sigfillset(&all)||pthread_sigmask(SIG_SETMASK,&all,&previous)!=0)goto done;
    child=_Fork();
    if(child==0)child_probe(parent,input,pipes[1],sink,binary);
    int restored=pthread_sigmask(SIG_SETMASK,&previous,NULL);
    if(child<0){if(restored!=0)s->tainted=true;goto done;}
    close(pipes[1]);pipes[1]=-1;close(sink);sink=-1;close(input);input=-1;close(binary);binary=-1;
    if(authority_valid(s->authority)&&(setpgid(child,child)==0||getpgid(child)==child))group=true;
    if(restored!=0){s->tainted=true;rc=fail(e,503,"publication probe parent signal mask restoration unconfirmed");goto done;}
    /* Child must establish its own group before executable launch.
     * An unconfirmed group (including already dead child) is fail closed. */
    if(!group){rc=fail(e,503,"publication probe process group not qualified");goto done;}
    for(;;){
        double t=now();if(!active(cancel)||t<0||t>=deadline){rc=fail(e,503,"publication probe canceled or timed out");break;}
        if(!complete){
            ssize_t n=read(pipes[0],buffer+length,PROBE_MAX+1U-length);
            if(n>0){length+=(size_t)n;if(length>PROBE_MAX){rc=fail(e,503,"publication probe output exceeds bounds");break;}}
            else if(!n)complete=true;
            else if(errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR){rc=fail(e,503,"publication probe output unavailable");break;}
        }
        if(!authority_valid(s->authority)||!observe_child(child,&si,false)){rc=fail(e,503,"publication probe child ownership uncertain");break;}
        finished=si.si_pid==child;
        if(complete&&finished){rc=200;break;}
        struct pollfd p={.fd=pipes[0],.events=POLLIN};(void)poll(complete?NULL:&p,complete?0U:1U,50);
    }
done:
    if(child>0){stopped=stop_owned(s,child,group,&exit_ok);
        if(!stopped){s->pending_child=child;s->pending_group=group;s->tainted=true;rc=fail(e,503,"publication probe process cleanup unconfirmed");}
        else if(rc==200&&(!finished||!complete||!exit_ok||!valid_probe(buffer,length)))rc=fail(e,503,"media missing a valid video stream or duration");
    }
    if(pipes[0]>=0)close(pipes[0]);if(pipes[1]>=0)close(pipes[1]);if(sink>=0)close(sink);if(input>=0)close(input);if(binary>=0)close(binary);
    free(buffer);
    if(rc==500)rc=fail(e,503,"publication ffprobe launch unavailable");
    if(rc==200&&(!active(cancel)||!file_current(s,m)||!root_current(s)||!binary_current(s)))rc=fail(e,409,"conflict: publication media or probe changed");
    if(rc==200)m->video_probed=true;
    return rc;
}
static int collect_file(vr_publish_media_scope *s,media *m,bool probe_video,const atomic_bool *cancel,vr_error *e){
    if(!active(cancel)||!root_current(s))return fail(e,503,"publication media canceled or root changed");
    m->fd=open_under(s->root,m->key,O_RDONLY|O_NONBLOCK,true);
    if(m->fd<0||fstat(m->fd,&m->identity)||!S_ISREG(m->identity.st_mode)||m->identity.st_size<=0||
       (m->identity.st_uid!=0&&m->identity.st_uid!=geteuid())||(m->identity.st_mode&(S_IWGRP|S_IWOTH))||
       (!m->before.has_sha&&!m->before.registry&&m->identity.st_nlink!=1)||
       (uint64_t)m->identity.st_size>MEDIA_MAX)return fail(e,409,"conflict: publication media missing, empty or not regular");
    double start=now();if(start<0)return 500;duration_guard g={cancel,start+HASH_TIMEOUT};
    if(!vr_storage_fd_sha256_controlled(m->fd,m->sha,&m->size,guarded,&g,e))return 503;
    if(m->size!=(uint64_t)m->identity.st_size||!ledger_matches(&m->before,m->sha,m->size)||!file_current(s,m)||!root_current(s))
        return fail(e,409,"conflict: original asset checksum, size or identity mismatch");
    return probe_video?probe(s,m,cancel,e):200;
}
int vr_publish_media_asset_draft(vr_publish_media_scope *s,vr_publish_media_kind kind,const char *key,
    const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"publication media evidence not qualified");
#endif
    if(!s||s->direct||s->tainted||!authority_valid(s->authority)||!key||strlen(key)>KEY_MAX||!kind_name(kind)||!vr_publish_all_task_key_draft(s->task,key)||!active(cancel)||!root_current(s))
        return fail(e,409,"conflict: publication media path/owner not qualified");
    for(size_t i=0;i<s->count;i++)if(s->entries[i].kind==kind&&!strcmp(s->entries[i].key,key)){
        media *old=&s->entries[i];ledger current;
        int rc=snapshot(s,kind,key,&current,e);if(rc!=200)return rc;
        return ledger_compatible(old,&current)&&file_current(s,old)?200:fail(e,409,"conflict: publication media receipt changed");
    }
    if(s->count==EVIDENCE_MAX)return fail(e,501,"publication media evidence limit exceeded");
    media m={.fd=-1,.kind=kind};strcpy(m.key,key);int rc=snapshot(s,kind,key,&m.before,e);if(rc!=200)return rc;
    rc=collect_file(s,&m,kind==VR_MEDIA_FINAL,cancel,e);if(rc!=200)goto done;
    ledger after;rc=snapshot(s,kind,key,&after,e);
    if(rc!=200)goto done;
    if(!ledger_same(&m.before,&after)||!file_current(s,&m)||!active(cancel)){
        rc=fail(e,409,"conflict: publication media receipt changed");goto done;
    }
    s->entries[s->count++]=m;return 200;
done:if(s->tainted&&m.fd>=0){s->entries[s->count++]=m;return rc;}if(m.fd>=0)close(m.fd);return rc;
}
int vr_publish_media_direct_asset_tx_draft(vr_publish_media_scope *s,vr_db_transaction *tx,
    vr_publish_media_kind kind,const char *key,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT) || VR_ENABLE_QUALIFIED_LOCKED_BILIBILI_DIRECT != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"Bilibili direct media evidence not qualified");
#endif
    if(!s||!tx||!s->direct||s->direct_tx!=tx||s->tainted||!authority_valid(s->authority)||!active(cancel)||!key||strlen(key)>KEY_MAX||
       (kind!=VR_MEDIA_FINAL&&kind!=VR_MEDIA_DUB&&kind!=VR_MEDIA_COVER)||!vr_publish_all_task_key_draft(s->task,key))
        return fail(e,501,"Bilibili direct locked media scope not qualified");
    for(size_t i=0;i<s->count;i++)if(s->entries[i].kind==kind&&!strcmp(s->entries[i].key,key)){
        const media *m=&s->entries[i];ledger current;int rc=ledger_read(tx,s->task,kind,key,true,&current,e);
        if(rc!=200)return rc;
        return ledger_same(&m->before,&current)&&file_current(s,m)&&root_current(s)?200:fail(e,409,"conflict: Bilibili direct media receipt changed");
    }
    if(s->count==EVIDENCE_MAX)return fail(e,501,"Bilibili direct media evidence limit exceeded");
    media m={.fd=-1,.kind=kind};strcpy(m.key,key);
    int rc=ledger_read(tx,s->task,kind,key,true,&m.before,e);if(rc!=200)return rc;
    rc=direct_root(s,e);if(rc!=200)return rc;
    rc=collect_file(s,&m,false,cancel,e);if(rc!=200)goto done;
    ledger after;rc=ledger_read(tx,s->task,kind,key,true,&after,e);
    if(rc!=200)goto done;
    if(!ledger_same(&m.before,&after)||!file_current(s,&m)||!active(cancel)){
        rc=fail(e,409,"conflict: Bilibili direct media receipt changed");goto done;}
    s->entries[s->count++]=m;return 200;
done:if(m.fd>=0)close(m.fd);return rc;
}
int vr_publish_media_probe_adapter_draft(void *context,const vr_config *cfg,const char *task,const char *video,
    const char *cover,bool mixed,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"publication media evidence not qualified");
#endif
    (void)mixed;vr_publish_media_scope *s=context;
    if(!s||s->direct||s->cfg!=cfg||!task||strcmp(s->task,task)||!cfg->storage_root||!cfg->social_storage_root||
       strcmp(s->root_path,cfg->storage_root)||strcmp(s->shared_path,cfg->social_storage_root))
       return fail(e,501,"publication media scope not qualified");
    int rc=vr_publish_media_asset_draft(s,VR_MEDIA_FINAL,video,cancel,e);
    if(rc==200&&cover)rc=vr_publish_media_asset_draft(s,VR_MEDIA_COVER,cover,cancel,e);
    return rc;
}
int vr_publish_media_scope_task_draft(vr_publish_media_scope *s,const char *task,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"publication media evidence not qualified");
#endif
    if(!s||s->direct||s->tainted||!authority_valid(s->authority)||(task&&strcmp(task,s->task))||!active(cancel)||!root_current(s))
        return fail(e,501,"publication media scope authority/task not qualified");
    return 200;
}
int vr_publish_media_shared_scope_verify_draft(vr_publish_media_scope *s,vr_db_pool *db,const vr_config *cfg,const char *task,
    const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"publication media evidence not qualified");
#endif
    if(!s||s->direct||!db||s->db!=db||!cfg||s->cfg!=cfg||!task||!cfg->storage_root||!cfg->social_storage_root||
       strcmp(s->root_path,cfg->storage_root)||strcmp(s->shared_path,cfg->social_storage_root))
       return fail(e,501,"publication media scope database/config not qualified");
    return vr_publish_media_scope_task_draft(s,task,cancel,e);
}
int vr_publish_media_require_draft(vr_publish_media_scope *s,const char *task,const char *root,
    vr_publish_media_kind kind,const char *key,const char *sha,uint64_t size,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"publication media evidence not qualified");
#endif
    if(!s||s->direct||s->tainted||!authority_valid(s->authority)||!task||strcmp(task,s->task)||(root&&strcmp(root,s->root_path))||
        !key||!active(cancel)||!root_current(s))return fail(e,501,"publication retained media proof not qualified");
    for(size_t i=0;i<s->count;i++){
        const media *m=&s->entries[i];
        if(m->kind==kind&&!strcmp(m->key,key)){
            if((sha&&(!hex(sha)||strcasecmp(sha,m->sha)))||(size&&size!=m->size)||!file_current(s,m)||
               (kind==VR_MEDIA_FINAL&&!m->video_probed))return fail(e,409,"conflict: publication retained media evidence mismatch");
            return 200;
        }
    }
    return fail(e,409,"conflict: publication retained media evidence missing");
}
int vr_publish_media_recheck_tx_draft(vr_publish_media_scope *s,vr_db_transaction *tx,const atomic_bool *cancel,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE) || VR_ENABLE_QUALIFIED_PUBLISH_MEDIA_EVIDENCE != 1
    return fail(e,501,"publication media evidence not qualified");
#endif
    if(!s||s->tainted||!authority_valid(s->authority)||!tx||(s->direct&&s->direct_tx!=tx)||!s->count||!active(cancel)||!root_current(s)||!binary_current(s))return fail(e,501,"publication media final recheck not qualified");
    vr_db_result *r=NULL;int rc=500;const char *task=s->task;
    if(!vr_db_transaction_query(tx,"SELECT id FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE",1,&task,&r,e))goto done;
    if(vr_db_result_rows(r)!=1){rc=fail(e,409,"conflict: Rust task ownership changed");goto done;}
    vr_db_result_free(r);r=NULL;
    double start=now();if(start<0)goto done;duration_guard g={cancel,start+HASH_TIMEOUT};
    for(size_t i=0;i<s->count;i++){
        media *m=&s->entries[i];ledger l;
        rc=ledger_read(tx,s->task,m->kind,m->key,true,&l,e);if(rc!=200)goto done;
        char sha[65];uint64_t bytes=0;
        if(!ledger_compatible(m,&l)||!file_current(s,m)||!guarded(&g,e)||
           !vr_storage_fd_sha256_controlled(m->fd,sha,&bytes,guarded,&g,e)||bytes!=m->size||strcmp(sha,m->sha)||
           !ledger_matches(&l,sha,bytes)||!file_current(s,m)||(!s->direct&&m->kind==VR_MEDIA_FINAL&&!m->video_probed)){
            rc=fail(e,409,"conflict: publication media evidence changed");goto done;
        }
    }
    rc=root_current(s)&&binary_current(s)&&guarded(&g,e)?200:fail(e,409,"conflict: publication media scope changed");
done:vr_db_result_free(r);return rc;
}

int vr_publish_media_scope_close_draft(vr_publish_media_scope **scope,vr_error *e){
    if(!scope||!*scope)return 200;
    vr_publish_media_scope *s=*scope;
    /* Never release the owner/descriptor scope while descendant cleanup
     * identity is uncertain. A supervisor must prove final absence under
     * the original ownership fence; do not signal an unknown/reused PID. */
    if(s->direct_commit_pending||s->direct_commit_uncertain)return fail(e,503,"publication media scope retained: direct commit unconfirmed");
    if(s->tainted||s->pending_child>0)return fail(e,503,"publication media scope retained: child cleanup unconfirmed");
    scope_free(s);*scope=NULL;return 200;
}
