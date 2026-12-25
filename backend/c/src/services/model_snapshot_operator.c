#define _GNU_SOURCE
#include "videoroll/model_snapshot_operator.h"
/* No registration or constructor for real privileged operator exists.
 * Public inputs, macros and booleans never authorize actual effects. */
static bool snapshot_operator_authority(void){return false;}
#if defined(VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR) && VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING) && VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
#include "videoroll/hf_snapshot_transport.h"
#include "videoroll/crypto.h"
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
typedef struct {
    const vr_whisper_snapshot_plan *plan;
    const vr_snapshot_operator_input *input;
} op_context;
typedef struct {
    vr_model_fs_owner *fs;
    vr_hf_blob_stream *blob;
    const vr_whisper_snapshot_plan *plan; /* borrowed only during execute */
    char *token;size_t token_len;
    bool credential_bound;
} op_tx;
static bool active(int64_t deadline,const atomic_bool *cancel){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return false;
    int64_t now=(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
    return now>=0&&now<deadline&&(!cancel||!atomic_load(cancel));
}
static bool approved_path(const char *s,const char *leaf){
    if(!s||!leaf||s[0]!='/'||!s[1])return false;
    size_t n=strnlen(s,8193U);if(n>8192U||s[n-1U]=='/')return false;
    size_t at=1U;
    for(size_t i=1U;i<=n;++i){
        if(i<n&&s[i]!='/'){
            unsigned char c=(unsigned char)s[i];if(c<32U||c==127U||c=='\\')return false;continue;
        }
        size_t len=i-at;if(!len||len>255U||(len==1U&&s[at]=='.')||
           (len==2U&&!memcmp(s+at,"..",2U)))return false;
        if(i==n)return strlen(leaf)==len&&!memcmp(s+at,leaf,len);
        at=i+1U;
    }
    return false;
}
static bool root_path_matches(const vr_snapshot_operator_input *i){
    /* Read-only proof of configured lexical root against supplied
     * descriptor identity. No root creation or arbitrary request path.
     * Traversal may cross mounts before the configured root; exact final
     * mount pinned and B144 requires same mount anchor/root and no child
     * crossing. No fallback if openat2/statx unavailable. */
#ifdef SYS_openat2
    if(!approved_path(i->approved_root,i->root.root_leaf))return false;
    int slash=open("/",O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(slash<0)return false;
    struct open_how h={.flags=O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,
        .resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    int fd=(int)syscall(SYS_openat2,slash,i->approved_root+1,&h,sizeof(h));close(slash);
    if(fd<0)return false;
    struct stat a,b;struct statx x={0};
    bool ok=!fstat(fd,&a)&&!fstat(i->root.root_fd,&b)&&S_ISDIR(a.st_mode)&&S_ISDIR(b.st_mode)&&
        a.st_dev==b.st_dev&&a.st_ino==b.st_ino&&a.st_uid==b.st_uid&&a.st_mode==b.st_mode&&
        (uint64_t)a.st_dev==i->root.root_dev&&(uint64_t)a.st_ino==i->root.root_ino&&
        !statx(fd,"",AT_EMPTY_PATH|AT_SYMLINK_NOFOLLOW,STATX_MNT_ID,&x)&&
        (x.stx_mask&STATX_MNT_ID)&&x.stx_mnt_id==i->root.root_mount;
    if(close(fd))ok=false;return ok;
#else
    (void)i;return false;
#endif
}
static bool gate(const vr_whisper_snapshot_plan *plan,const vr_snapshot_operator_input *i){
    const char *v=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!plan||!i||!i->authenticated||!i->canonical_raw||!i->operator_qualified||
       !i->config_generation_qualified||!i->direct_transport_qualified||
       !i->root.exclusive_all_writers_and_active_model_users||!v||(strcmp(v,"1")&&strcmp(v,"true"))||
       i->token_len>8192U||(i->token_len&&(!i->token||!i->credential_bound))||
       !approved_path(i->approved_root,i->root.root_leaf)||
       i->embedding_root!=vr_snapshot_plan_is_embedding(plan))return false;
    if(i->embedding_root){
#if !defined(VR_WITH_UNQUALIFIED_EMBEDDING_SNAPSHOT) || VR_WITH_UNQUALIFIED_EMBEDDING_SNAPSHOT != 1
        return false;
#else
        const char *root=vr_snapshot_plan_embedding_root(plan);
        if(!root||strcmp(root,i->approved_root))return false;
#endif
    }else{
        const char *root=getenv("SUBTITLE_WHISPER_MODEL_DIR");if(!root)root="/models/whisper";
        if(strcmp(root,i->approved_root))return false;
    }
    for(size_t j=0;j<i->token_len;++j){
        unsigned char c=(unsigned char)i->token[j];
        if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||
            c=='-'||c=='_'||c=='.'||c=='~'||c=='+'||c=='/'||c=='='))return false;
    }
    return true;
}
static void wipe_token(op_tx *t){
    if(t->token){vr_crypto_clear(t->token,t->token_len);free(t->token);t->token=NULL;}
    t->token_len=0;
}
static vr_snapshot_op mapped(vr_model_fs_result result){
    if(result==VR_MODEL_FS_OK)return VR_SNAPSHOT_OP_DONE;
    if(result==VR_MODEL_FS_UNCERTAIN)return VR_SNAPSHOT_OP_UNCERTAIN;
    return VR_SNAPSHOT_OP_NO_EFFECT;
}
static vr_snapshot_op check(op_tx *t){return t&&t->fs?mapped(vr_model_fs_verify(t->fs)):VR_SNAPSHOT_OP_UNCERTAIN;}
static vr_snapshot_op own_lock(void *opaque,const vr_whisper_snapshot_plan *plan,int64_t deadline,
    const atomic_bool *cancel,void **out){
    op_context *c=opaque;
    if(!out||*out||!c||c->plan!=plan||!gate(plan,c->input)||!active(deadline,cancel)||
       !root_path_matches(c->input))return VR_SNAPSHOT_OP_NO_EFFECT;
    const vr_snapshot_request_result *tuple=vr_whisper_snapshot_tuple(plan);
    if(!tuple||!tuple->ready)return VR_SNAPSHOT_OP_NO_EFFECT;
    op_tx *t=calloc(1,sizeof(*t));if(!t)return VR_SNAPSHOT_OP_NO_EFFECT;
    t->plan=plan;t->credential_bound=c->input->credential_bound;t->token_len=c->input->token_len;
    if(t->token_len){
        t->token=malloc(t->token_len);if(!t->token){free(t);return VR_SNAPSHOT_OP_NO_EFFECT;}
        memcpy(t->token,c->input->token,t->token_len);
    }
    vr_model_fs_result acquired=vr_model_fs_acquire(&c->input->root,tuple->name,true,deadline,cancel,&t->fs);
    if(acquired!=VR_MODEL_FS_OK||!t->fs){
        if(t->fs||acquired==VR_MODEL_FS_UNCERTAIN){*out=t;return VR_SNAPSHOT_OP_UNCERTAIN;}
        wipe_token(t);free(t);return VR_SNAPSHOT_OP_NO_EFFECT;
    }
    *out=t;
    if(!root_path_matches(c->input)||check(t)!=VR_SNAPSHOT_OP_DONE)return VR_SNAPSHOT_OP_UNCERTAIN;
    return VR_SNAPSHOT_OP_DONE;
}
static vr_snapshot_op probe(void *c,void *tx,bool *prior){(void)c;op_tx *t=tx;return mapped(vr_model_fs_probe(t->fs,prior));}
static vr_snapshot_op manifest(void *ctx,void *tx,const char *url,int64_t deadline,const atomic_bool *cancel,char **raw,size_t *n){
    op_context *c=ctx;op_tx *t=tx;*raw=NULL;*n=0;
    vr_snapshot_op proof=check(t);if(proof!=VR_SNAPSHOT_OP_DONE)return proof;
    if(!root_path_matches(c->input))return VR_SNAPSHOT_OP_UNCERTAIN;
    const char *bound=vr_whisper_snapshot_manifest_url(t->plan);
    if(!bound||!url||strcmp(bound,url)||!active(deadline,cancel))return VR_SNAPSHOT_OP_NO_EFFECT;
    vr_hf_result res={0};vr_error e={0};
    bool got=vr_hf_manifest_get_plan(t->plan,true,t->credential_bound,t->token,t->token_len,deadline,cancel,&res,&e);
    proof=check(t);
    if(proof!=VR_SNAPSHOT_OP_DONE||!root_path_matches(c->input)){
        vr_hf_result_clear(&res);return VR_SNAPSHOT_OP_UNCERTAIN;
    }
    if(!got||!res.has_status||res.status<200L||res.status>=300L||!res.body_complete||!res.body||
       res.body_length>2U*1024U*1024U){vr_hf_result_clear(&res);return VR_SNAPSHOT_OP_NO_EFFECT;}
    *raw=res.body;*n=res.body_length;res.body=NULL;vr_hf_result_clear(&res);return VR_SNAPSHOT_OP_DONE;
}
static vr_snapshot_op blob_open(void *ctx,void *tx,const char *url,const char *member,size_t len,
    uint64_t remaining,int64_t deadline,const atomic_bool *cancel){
    op_context *c=ctx;op_tx *t=tx;
    vr_snapshot_op proof=check(t);if(proof!=VR_SNAPSHOT_OP_DONE)return proof;
    if(!root_path_matches(c->input))return VR_SNAPSHOT_OP_UNCERTAIN;
    if(t->blob||!url||!member||!active(deadline,cancel))return VR_SNAPSHOT_OP_NO_EFFECT;
    char *expected=NULL;
    if(!vr_whisper_snapshot_blob_url(t->plan,member,len,&expected))return VR_SNAPSHOT_OP_NO_EFFECT;
    bool same=!strcmp(expected,url);free(expected);
    if(!same)return VR_SNAPSHOT_OP_NO_EFFECT;
    vr_error e={0};
    bool opened=vr_hf_blob_open(t->plan,member,len,true,t->credential_bound,t->token,t->token_len,
        remaining,deadline,cancel,&t->blob,&e);
    proof=check(t);
    if(proof!=VR_SNAPSHOT_OP_DONE||!root_path_matches(c->input))return VR_SNAPSHOT_OP_UNCERTAIN;
    if(!opened)return t->blob?VR_SNAPSHOT_OP_UNCERTAIN:VR_SNAPSHOT_OP_NO_EFFECT;
    return t->blob?VR_SNAPSHOT_OP_DONE:VR_SNAPSHOT_OP_UNCERTAIN;
}
static vr_snapshot_op blob_read(void *ctx,void *tx,unsigned char *b,size_t cap,size_t *n,bool *eof,
    int64_t deadline,const atomic_bool *cancel){
    (void)ctx;op_tx *t=tx;*n=0;*eof=false;
    vr_snapshot_op proof=check(t);if(proof!=VR_SNAPSHOT_OP_DONE)return proof;
    if(!t->blob||!active(deadline,cancel))return VR_SNAPSHOT_OP_NO_EFFECT;
    vr_error e={0};bool read=vr_hf_blob_read(t->blob,b,cap,n,eof,&e);
    proof=check(t);
    if(proof!=VR_SNAPSHOT_OP_DONE){*n=0;*eof=false;return VR_SNAPSHOT_OP_UNCERTAIN;}
    if(!read){*n=0;*eof=false;return VR_SNAPSHOT_OP_NO_EFFECT;} /* known owned stream, abort later */
    return VR_SNAPSHOT_OP_DONE;
}
static vr_snapshot_op blob_close(void *ctx,void *tx){
    (void)ctx;op_tx *t=tx;vr_error e={0};
    return vr_hf_blob_close(&t->blob,&e)?VR_SNAPSHOT_OP_DONE:VR_SNAPSHOT_OP_UNCERTAIN;
}
static vr_snapshot_op file_create(void *ctx,void *tx,const char *path,size_t len){(void)ctx;op_tx *t=tx;return mapped(vr_model_fs_file(t->fs,path,len,false));}
static vr_snapshot_op file_write(void *ctx,void *tx,const unsigned char *p,size_t n){(void)ctx;op_tx *t=tx;return mapped(vr_model_fs_write(t->fs,p,n));}
#define FS_OP(n,f) static vr_snapshot_op n(void *ctx,void *tx){(void)ctx;op_tx *t=tx;return mapped(f(t->fs));}
FS_OP(stage,vr_model_fs_stage)
FS_OP(file_sync_close,vr_model_fs_sync_close)
FS_OP(backup_move,vr_model_fs_backup)
FS_OP(promote,vr_model_fs_promote)
FS_OP(restore,vr_model_fs_restore)
FS_OP(backup_remove,vr_model_fs_remove_backup)
FS_OP(stage_remove,vr_model_fs_remove_stage)
static vr_snapshot_op inspect(void *ctx,void *tx,uint64_t *n){
    op_context *c=ctx;op_tx *t=tx;
    vr_snapshot_op result=mapped(vr_model_fs_inspect(t->fs,n));
    if(result!=VR_SNAPSHOT_OP_DONE)return result;
    return root_path_matches(c->input)?VR_SNAPSHOT_OP_DONE:VR_SNAPSHOT_OP_UNCERTAIN;
}
static bool abort_handles(void *ctx,void *tx){
    (void)ctx;op_tx *t=tx;vr_error e={0};
    if(t->blob&&!vr_hf_blob_close(&t->blob,&e))return false;
    return vr_model_fs_abort_file(t->fs)==VR_MODEL_FS_OK;
}
static bool unlock(void *ctx,void *tx){
    op_context *c=ctx;op_tx *t=tx;
    if(t->blob||!root_path_matches(c->input)||vr_model_fs_release(&t->fs)!=VR_MODEL_FS_OK)return false;
    wipe_token(t);free(t);return true;
}
#endif
bool vr_snapshot_operator_execute(const vr_whisper_snapshot_plan *plan,const vr_snapshot_operator_input *i,
    int64_t deadline,const atomic_bool *cancel,vr_snapshot_staging_result *r){
    if(!r||r->retained_tx||r->ownership_uncertain)return false;
    *r=(vr_snapshot_staging_result){.status=503,.detail="snapshot operator not qualified"};
    if(!snapshot_operator_authority())return false;
#if defined(VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR) && VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING) && VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    if(!gate(plan,i)||!active(deadline,cancel))return false;
    op_context context={plan,i};
    vr_snapshot_staging_ops ops={.context=&context,.lock=own_lock,.probe=probe,.manifest=manifest,
        .stage=stage,.blob_open=blob_open,.file_create=file_create,.blob_read=blob_read,
        .file_write=file_write,.file_sync_close=file_sync_close,.blob_close=blob_close,
        .backup_move=backup_move,.promote=promote,.restore=restore,.backup_remove=backup_remove,
        .stage_remove=stage_remove,.inspect_promoted=inspect,.abort_handles=abort_handles,.unlock=unlock};
    bool ok=vr_whisper_snapshot_stage_execute(plan,true,true,&ops,deadline,cancel,r);
    if(r->retained_tx){
        /* Retained owner has no borrowed plan/context or token copy.
         * It contains exact owned FS/stream handles (stream may internally
         * retain its own curl credentials until verified recovery). */
        op_tx *retained=r->retained_tx;retained->plan=NULL;wipe_token(retained);
        vr_model_fs_retain_uncertain(retained->fs);vr_hf_blob_retain_uncertain(retained->blob);
    }
    return ok;
#else
    (void)plan;(void)i;(void)deadline;(void)cancel;return false;
#endif
}
