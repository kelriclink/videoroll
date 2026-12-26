#define _GNU_SOURCE
#include "videoroll/model_snapshot_operator.h"
#include "model_snapshot_domain_private.h"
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
#include "model_download_settings_private.h"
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
    unsigned runtime_status;const char *runtime_detail;bool runtime_uncertain;
} op_context;
typedef struct {
    vr_model_fs_owner *fs;
    vr_hf_blob_stream *blob;
    const vr_whisper_snapshot_plan *plan; /* borrowed only during execute */
    char *token;size_t token_len;
    bool credential_bound,runtime_loaded;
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
       !i->credential_bound||!i->settings_db||!i->settings_lane||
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
    t->plan=plan;t->credential_bound=c->input->credential_bound;
    vr_model_fs_result acquired=vr_model_fs_acquire(&c->input->root,tuple->name,true,deadline,cancel,&t->fs);
    if(acquired!=VR_MODEL_FS_OK||!t->fs){
        if(t->fs||acquired==VR_MODEL_FS_UNCERTAIN||acquired==VR_MODEL_FS_OK){*out=t;return VR_SNAPSHOT_OP_UNCERTAIN;}
        wipe_token(t);free(t);return VR_SNAPSHOT_OP_NO_EFFECT;
    }
    *out=t;
    if(!root_path_matches(c->input)||check(t)!=VR_SNAPSHOT_OP_DONE)return VR_SNAPSHOT_OP_UNCERTAIN;
    return VR_SNAPSHOT_OP_DONE;
}
static vr_snapshot_op probe(void *c,void *tx,bool *prior){(void)c;op_tx *t=tx;return mapped(vr_model_fs_probe(t->fs,prior));}
/* Rust reads subtitle.asr proxy after root/probe/force. Only direct
 * public HF is qualified. Do not obtain raw proxy credential or token
 * until the owner, config generation and direct path are proven. */
static bool runtime_settings(op_context *c,op_tx *t,int64_t deadline,const atomic_bool *cancel){
    if(t->runtime_loaded){c->runtime_uncertain=true;c->runtime_detail="model settings lifecycle uncertain";c->runtime_status=503;return false;}
    t->runtime_loaded=true;
    char *direct=NULL;
    md_cfg_result cfg=md_cfg_project(c->input->settings_db,c->input->settings_lane,false,deadline,cancel,&direct);
    if(cfg!=MD_CFG_OK){
        c->runtime_status=cfg==MD_CFG_IO?500U:503U;c->runtime_detail="model download settings unavailable";
        c->runtime_uncertain=cfg==MD_CFG_UNCERTAIN;
        return false;
    }
    bool blank=!strcmp(direct,"1");free(direct);
    if(!blank){c->runtime_status=503U;c->runtime_detail="configured model proxy not qualified";return false;}
    if(getenv("VIDEOROLL_V2_TEST_HF_BASE")){
        c->runtime_status=503U;c->runtime_detail="model registry override not qualified";return false;
    }
    if(!t->credential_bound||!active(deadline,cancel)||check(t)!=VR_SNAPSHOT_OP_DONE||
       !root_path_matches(c->input)){
        c->runtime_status=503U;c->runtime_detail="model download credential owner not qualified";return false;
    }
    /* Actual Rust precedence: HF_TOKEN first when set, then fallback.
     * Empty/invalid/non-ASCII/oversized value held rather than silently
     * reinterpreting as another account or dropping authorization. */
    const char *token=getenv("HF_TOKEN");if(!token)token=getenv("HUGGING_FACE_HUB_TOKEN");
    if(!token)return true;
    size_t n=strnlen(token,8193U);
    if(!n||n>8192U){c->runtime_status=503U;c->runtime_detail="model credential not qualified";return false;}
    for(size_t j=0;j<n;++j){
        unsigned char ch=(unsigned char)token[j];
        if(!((ch>='A'&&ch<='Z')||(ch>='a'&&ch<='z')||(ch>='0'&&ch<='9')||
            ch=='-'||ch=='_'||ch=='.'||ch=='~'||ch=='+'||ch=='/'||ch=='=')){
            c->runtime_status=503U;c->runtime_detail="model credential not qualified";return false;
        }
    }
    t->token=malloc(n);if(!t->token){c->runtime_status=500U;c->runtime_detail="internal server error";return false;}
    memcpy(t->token,token,n);t->token_len=n;return true;
}
static vr_snapshot_op manifest(void *ctx,void *tx,const char *url,int64_t deadline,const atomic_bool *cancel,char **raw,size_t *n){
    op_context *c=ctx;op_tx *t=tx;*raw=NULL;*n=0;
    vr_snapshot_op proof=check(t);if(proof!=VR_SNAPSHOT_OP_DONE)return proof;
    if(!root_path_matches(c->input))return VR_SNAPSHOT_OP_UNCERTAIN;
    const char *bound=vr_whisper_snapshot_manifest_url(t->plan);
    if(!bound||!url||strcmp(bound,url)||!active(deadline,cancel))return VR_SNAPSHOT_OP_NO_EFFECT;
    if(!runtime_settings(c,t,deadline,cancel)){
        vr_snapshot_op proof_after=check(t);
        if(c->runtime_uncertain||proof_after==VR_SNAPSHOT_OP_UNCERTAIN||!root_path_matches(c->input))return VR_SNAPSHOT_OP_UNCERTAIN;
        return VR_SNAPSHOT_OP_NO_EFFECT;
    }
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
    if(!r||r->retained_tx||r->ownership_uncertain||r->promoted)return false;
    *r=(vr_snapshot_staging_result){.status=503,.detail="snapshot operator not qualified"};
    if(!snapshot_operator_authority())return false;
#if defined(VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR) && VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING) && VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    if(!gate(plan,i)||!active(deadline,cancel))return false;
    op_context context={.plan=plan,.input=i};
    vr_snapshot_staging_ops ops={.context=&context,.lock=own_lock,.probe=probe,.manifest=manifest,
        .stage=stage,.blob_open=blob_open,.file_create=file_create,.blob_read=blob_read,
        .file_write=file_write,.file_sync_close=file_sync_close,.blob_close=blob_close,
        .backup_move=backup_move,.promote=promote,.restore=restore,.backup_remove=backup_remove,
        .stage_remove=stage_remove,.inspect_promoted=inspect,.abort_handles=abort_handles,.unlock=unlock};
    bool ok=vr_whisper_snapshot_stage_execute(plan,true,true,&ops,deadline,cancel,r);
    if(!ok&&!r->ownership_uncertain&&context.runtime_status){
        r->status=context.runtime_status;r->detail=context.runtime_detail;
    }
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

/* Standalone Whisper-domain operator. The old public input/HTTP authority
 * remains false. Only this private controller binds the concrete staging
 * callbacks to an already acquired, actual domain EX owner. */
#if defined(VR_WITH_MANAGED_MODEL_DOMAIN) && VR_WITH_MANAGED_MODEL_DOMAIN == 1 && \
    defined(VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR) && VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING) && VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
#include "model_fs_domain_private.h"
#include <openssl/evp.h>
#include <yyjson.h>
typedef struct {
    vr_model_fs_domain *domain;
    vr_model_fs_owner *fs;
    const vr_whisper_snapshot_plan *plan;
    const char *root;
    vr_snapshot_settings_owner *settings;
    int64_t deadline;
    const atomic_bool *cancel;
    char generation[65];
    bool config_loaded,body_verified,entry_open,has_hash,has_size;
    uint64_t expected_size,streamed_size;
    unsigned char expected_hash[32];
    vr_hf_blob_stream *blob;
    yyjson_doc *manifest;
    yyjson_val *siblings;
    size_t count,index;
    EVP_MD_CTX *hash;
} domain_snapshot_tx;
struct vr_snapshot_domain_run {
    const void *marker;
    domain_snapshot_tx *preowned;
    const vr_whisper_snapshot_plan *plan;
    const vr_snapshot_staging_ops *ops;
    int64_t deadline;
    const atomic_bool *cancel;
    bool issued,terminal_held;
};
static const unsigned char domain_run_marker=0x91;
static bool anonymous_direct(void){
    /* Presence only, never load/copy or silently drop an account token. */
    return !getenv("HF_TOKEN")&&!getenv("HUGGING_FACE_HUB_TOKEN")&&
           !getenv("VIDEOROLL_V2_TEST_HF_BASE");
}
static bool exact_hex(const char *s,size_t n){
    if(!s)return false;
    for(size_t i=0;i<n;++i)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    return true;
}
static bool immutable_plan(const vr_whisper_snapshot_plan *plan){
    const vr_snapshot_request_result *t=vr_whisper_snapshot_tuple(plan);
    return plan&&!vr_snapshot_plan_is_embedding(plan)&&t&&t->ready&&strlen(t->revision)==40U&&
           exact_hex(t->revision,40U)&&vr_whisper_snapshot_manifest_url(plan);
}
/* Only the digest of a bounded whole UTF8 settings Value and its physical
 * version is returned. Missing original row is a distinct generation;
 * no raw URL, proxy credential or other settings cross PostgreSQL. */
static bool domain_generation(domain_snapshot_tx *t,char out[65],bool *uncertain){
    return vr_snapshot_settings_generation(t->settings,t->deadline,t->cancel,out,uncertain);
}
static bool domain_identity(domain_snapshot_tx *t,bool cleanup){
    const char *root=NULL;
    return t&&t->fs&&t->root&&anonymous_direct()&&
        vr_model_fs_domain_whisper_root(t->domain,&root)==VR_MODEL_FS_OK&&root&&
        !strcmp(root,t->root)&&vr_model_fs_root_path_matches(t->fs,t->root,cleanup)==VR_MODEL_FS_OK;
}
static bool domain_boundary(domain_snapshot_tx *t,bool cleanup){
    char digest[65];bool uncertain=false;
    return domain_identity(t,cleanup)&&(!t->config_loaded||
        (domain_generation(t,digest,&uncertain)&&!strcmp(digest,t->generation)&&domain_identity(t,cleanup)));
}
bool vr_snapshot_domain_run_verify(vr_snapshot_domain_run *run,
    const vr_whisper_snapshot_plan *plan,const vr_snapshot_staging_ops *ops,int64_t deadline,const atomic_bool *cancel){
    if(!run||!ops||run->marker!=&domain_run_marker||run->issued||!run->preowned||
       run->plan!=plan||run->ops!=ops||run->deadline!=deadline||run->cancel!=cancel||
       ops->context!=run||!immutable_plan(plan)||!domain_boundary(run->preowned,false))return false;
    run->issued=true;return true;
}
static vr_snapshot_op domain_lock(void *ctx,const vr_whisper_snapshot_plan *plan,int64_t deadline,
    const atomic_bool *cancel,void **out){
    vr_snapshot_domain_run *run=ctx;
    if(!run||run->marker!=&domain_run_marker||!run->issued||!run->preowned||!out||*out||
       plan!=run->plan||deadline!=run->deadline||cancel!=run->cancel)return VR_SNAPSHOT_OP_NO_EFFECT;
    *out=run->preowned;run->preowned=NULL;
    return domain_boundary(*out,false)?VR_SNAPSHOT_OP_DONE:VR_SNAPSHOT_OP_UNCERTAIN;
}
static vr_snapshot_op domain_probe(void *ctx,void *tx,bool *prior){
    (void)ctx;domain_snapshot_tx *t=tx;
    if(!domain_boundary(t,false))return VR_SNAPSHOT_OP_UNCERTAIN;
    return mapped(vr_model_fs_probe(t->fs,prior));
}
static bool unique_field(yyjson_val *obj,const char *name,yyjson_val **out){
    *out=NULL;if(!yyjson_is_obj(obj))return false;
    size_t i,n;yyjson_val *key,*value;size_t want=strlen(name);
    yyjson_obj_foreach(obj,i,n,key,value){
        if(yyjson_get_len(key)==want&&!memcmp(yyjson_get_str(key),name,want)){
            if(*out)return false;*out=value;
        }
    }
    return true;
}
static bool read_sha(yyjson_val *v,unsigned char out[32]){
    const char *s=yyjson_get_str(v);if(!s||yyjson_get_len(v)!=64U||!exact_hex(s,64U))return false;
    for(size_t i=0;i<32U;++i){
        unsigned char a=(unsigned char)s[2U*i],b=(unsigned char)s[2U*i+1U];
        out[i]=(unsigned char)(((a<='9'?a-'0':a-'a'+10)<<4U)|(b<='9'?b-'0':b-'a'+10));
    }
    return true;
}
#define DOMAIN_SNAPSHOT_CAP UINT64_C(549755813888)
static bool read_declared_size(yyjson_val *v,uint64_t *out){
    if(!yyjson_is_uint(v))return false;
    *out=yyjson_get_uint(v);return *out<=DOMAIN_SNAPSHOT_CAP;
}
static bool entry_digest(yyjson_val *row,yyjson_val **name,bool *has,unsigned char hash[32],
    bool *has_size,uint64_t *size){
    yyjson_val *lfs=NULL,*direct=NULL,*nested=NULL,*declared=NULL,*nested_size=NULL;
    *has=false;*has_size=false;*size=0;
    if(!unique_field(row,"rfilename",name)||!yyjson_is_str(*name)||
       !unique_field(row,"sha256",&direct)||!unique_field(row,"lfs",&lfs)||
       !unique_field(row,"size",&declared))return false;
    /* Git blobId is a Git object identity, not a raw file SHA-256.
     * Non-LFS entries without a digest are pinned transport only.
     * Present LFS object must advertise both typed raw SHA and size. */
    if(declared&&!yyjson_is_null(declared)){
        if(!read_declared_size(declared,size))return false;
        *has_size=true;
    }
    if(direct&&!yyjson_is_null(direct)){
        if(!read_sha(direct,hash))return false;*has=true;
    }
    if(lfs&&!yyjson_is_null(lfs)){
        unsigned char decoded[32];uint64_t lfs_size=0;
        if(!unique_field(lfs,"sha256",&nested)||!read_sha(nested,decoded)||
           !unique_field(lfs,"size",&nested_size)||!read_declared_size(nested_size,&lfs_size)||
           (*has&&memcmp(hash,decoded,32U))||(*has_size&&*size!=lfs_size))return false;
        memcpy(hash,decoded,32U);*has=true;*size=lfs_size;*has_size=true;
    }
    return true;
}
static bool domain_manifest_check(domain_snapshot_tx *t,const char *raw,size_t n){
    if(!raw||!n||n>2U*1024U*1024U||t->manifest)return false;
    t->manifest=yyjson_read(raw,n,0);yyjson_val *root=t->manifest?yyjson_doc_get_root(t->manifest):NULL;
    yyjson_val *sha=NULL,*rows=NULL;
    const vr_snapshot_request_result *p=vr_whisper_snapshot_tuple(t->plan);
    if(!unique_field(root,"sha",&sha)||!yyjson_is_str(sha)||yyjson_get_len(sha)!=40U||
       memcmp(yyjson_get_str(sha),p->revision,40U)||!unique_field(root,"siblings",&rows)||!yyjson_is_arr(rows))return false;
    size_t count=yyjson_arr_size(rows);
    if(!count||count>4096U)return false; /* same actual bounded staging ledger */
    uint64_t declared_total=0;
    for(size_t i=0;i<count;++i){
        yyjson_val *name=NULL;bool has=false,has_size=false;unsigned char hash[32];uint64_t size=0;
        if(!entry_digest(yyjson_arr_get(rows,i),&name,&has,hash,&has_size,&size)||!yyjson_get_len(name)||
           yyjson_get_len(name)>4096U||memchr(yyjson_get_str(name),0,yyjson_get_len(name))||
           (has_size&&size>DOMAIN_SNAPSHOT_CAP-declared_total))return false;
        if(has_size)declared_total+=size;
    }
    t->siblings=rows;t->count=count;return true;
}
static vr_snapshot_op domain_manifest(void *ctx,void *tx,const char *url,int64_t deadline,const atomic_bool *cancel,char **raw,size_t *n){
    (void)ctx;domain_snapshot_tx *t=tx;*raw=NULL;*n=0;
    if(deadline!=t->deadline||cancel!=t->cancel||!url||
       strcmp(url,vr_whisper_snapshot_manifest_url(t->plan))||t->config_loaded||!domain_identity(t,false))return VR_SNAPSHOT_OP_UNCERTAIN;
    bool uncertain=false;
    if(!domain_generation(t,t->generation,&uncertain))return uncertain?VR_SNAPSHOT_OP_UNCERTAIN:VR_SNAPSHOT_OP_NO_EFFECT;
    t->config_loaded=true;
    if(!domain_boundary(t,false))return VR_SNAPSHOT_OP_UNCERTAIN;
    vr_hf_result res={0};vr_error e={0};
    bool ok=vr_hf_manifest_get_plan(t->plan,true,true,NULL,0,deadline,cancel,&res,&e);
    if(!domain_boundary(t,false)){vr_hf_result_clear(&res);return VR_SNAPSHOT_OP_UNCERTAIN;}
    /* Existing pinned manifest helper sets body_complete only after actual
     * CURL success/HTTP success; headers_complete belongs to HEAD-like
     * probe receipts, not this bounded manifest body path. */
    if(!ok||!res.attempted||!res.has_status||res.status!=200L||!res.body_complete||
       !domain_manifest_check(t,res.body,res.body_length)){vr_hf_result_clear(&res);return VR_SNAPSHOT_OP_NO_EFFECT;}
    *raw=res.body;*n=res.body_length;res.body=NULL;vr_hf_result_clear(&res);return VR_SNAPSHOT_OP_DONE;
}
static vr_snapshot_op domain_blob_open(void *ctx,void *tx,const char *url,const char *member,size_t len,
    uint64_t remaining,int64_t deadline,const atomic_bool *cancel){
    (void)ctx;domain_snapshot_tx *t=tx;
    if(!domain_boundary(t,false)||deadline!=t->deadline||cancel!=t->cancel||
       t->entry_open||t->blob||t->hash||!t->siblings||t->index>=t->count)return VR_SNAPSHOT_OP_UNCERTAIN;
    yyjson_val *name=NULL;
    if(!entry_digest(yyjson_arr_get(t->siblings,t->index),&name,&t->has_hash,t->expected_hash,
       &t->has_size,&t->expected_size)||(t->has_size&&t->expected_size>remaining)||
       !member||yyjson_get_len(name)!=len||memcmp(yyjson_get_str(name),member,len))return VR_SNAPSHOT_OP_NO_EFFECT;
    char *expected=NULL;
    if(!vr_whisper_snapshot_blob_url(t->plan,member,len,&expected))return VR_SNAPSHOT_OP_NO_EFFECT;
    bool exact=url&&!strcmp(url,expected);free(expected);if(!exact)return VR_SNAPSHOT_OP_NO_EFFECT;
    if(t->has_hash){
        t->hash=EVP_MD_CTX_new();
        if(!t->hash||EVP_DigestInit_ex(t->hash,EVP_sha256(),NULL)!=1)return VR_SNAPSHOT_OP_NO_EFFECT;
    }
    vr_error e={0};t->body_verified=false;t->streamed_size=0;
    uint64_t limit=t->has_size?t->expected_size:remaining;
    bool ok=vr_hf_blob_open(t->plan,member,len,true,true,NULL,0,limit,deadline,cancel,&t->blob,&e);
    if(!domain_boundary(t,false))return VR_SNAPSHOT_OP_UNCERTAIN;
    if(!ok||!t->blob)return t->blob?VR_SNAPSHOT_OP_UNCERTAIN:VR_SNAPSHOT_OP_NO_EFFECT;
    t->entry_open=true;return VR_SNAPSHOT_OP_DONE;
}
static vr_snapshot_op domain_blob_read(void *ctx,void *tx,unsigned char *p,size_t cap,size_t *n,bool *eof,
    int64_t deadline,const atomic_bool *cancel){
    (void)ctx;domain_snapshot_tx *t=tx;*n=0;*eof=false;
    if(!t->blob||!t->entry_open||t->body_verified||deadline!=t->deadline||cancel!=t->cancel||
       !domain_identity(t,false))return VR_SNAPSHOT_OP_UNCERTAIN;
    vr_error e={0};bool ok=vr_hf_blob_read(t->blob,p,cap,n,eof,&e);
    if(!domain_identity(t,false)){*n=0;*eof=false;return VR_SNAPSHOT_OP_UNCERTAIN;}
    if(!ok||*n>cap||(*eof&&*n)){*n=0;*eof=false;return VR_SNAPSHOT_OP_NO_EFFECT;}
    if((uint64_t)*n>DOMAIN_SNAPSHOT_CAP-t->streamed_size||
       (t->has_size&&(uint64_t)*n>t->expected_size-t->streamed_size)){
        *n=0;*eof=false;return VR_SNAPSHOT_OP_NO_EFFECT;
    }
    t->streamed_size+=(uint64_t)*n;
    if(t->has_hash&&*n&&EVP_DigestUpdate(t->hash,p,*n)!=1){*n=0;*eof=false;return VR_SNAPSHOT_OP_NO_EFFECT;}
    if(*eof){
        if(t->has_size&&t->streamed_size!=t->expected_size){*eof=false;return VR_SNAPSHOT_OP_NO_EFFECT;}
        if(t->has_hash){
            unsigned char actual[32];unsigned size=0;
            if(EVP_DigestFinal_ex(t->hash,actual,&size)!=1||size!=32U||memcmp(actual,t->expected_hash,32U)){
                *eof=false;return VR_SNAPSHOT_OP_NO_EFFECT;
            }
        }
        if(!domain_boundary(t,false)){*eof=false;return VR_SNAPSHOT_OP_UNCERTAIN;}
        t->body_verified=true;
    }
    return VR_SNAPSHOT_OP_DONE;
}
static vr_snapshot_op domain_blob_close(void *ctx,void *tx){
    (void)ctx;domain_snapshot_tx *t=tx;vr_error e={0};
    if(!t->entry_open||!t->body_verified||!domain_boundary(t,false)||!vr_hf_blob_close(&t->blob,&e))return VR_SNAPSHOT_OP_UNCERTAIN;
    EVP_MD_CTX_free(t->hash);t->hash=NULL;t->entry_open=t->body_verified=false;++t->index;
    return domain_boundary(t,false)?VR_SNAPSHOT_OP_DONE:VR_SNAPSHOT_OP_UNCERTAIN;
}
static vr_snapshot_op domain_create(void *ctx,void *tx,const char *path,size_t len){
    (void)ctx;domain_snapshot_tx *t=tx;
    if(!t->entry_open||!domain_boundary(t,false)||!t->siblings||t->index>=t->count)return VR_SNAPSHOT_OP_UNCERTAIN;
    yyjson_val *name=NULL;bool has=false,has_size=false;unsigned char expected[32];uint64_t size=0;
    if(!entry_digest(yyjson_arr_get(t->siblings,t->index),&name,&has,expected,&has_size,&size)||
       has_size!=t->has_size||(has_size&&size!=t->expected_size)||
       !path||yyjson_get_len(name)!=len||memcmp(yyjson_get_str(name),path,len)||has!=t->has_hash||
       (has&&memcmp(expected,t->expected_hash,32U)))return VR_SNAPSHOT_OP_UNCERTAIN;
    return mapped(vr_model_fs_file(t->fs,path,len,false));
}
static vr_snapshot_op domain_write(void *ctx,void *tx,const unsigned char *p,size_t n){
    (void)ctx;domain_snapshot_tx *t=tx;
    if(!t->entry_open||!domain_identity(t,false))return VR_SNAPSHOT_OP_UNCERTAIN;
    return mapped(vr_model_fs_write(t->fs,p,n));
}
#define DOMAIN_PHASE(fn,operation,cleanup,condition) static vr_snapshot_op fn(void *ctx,void *tx){ \
    (void)ctx;domain_snapshot_tx *t=tx; \
    if(!(condition)||!domain_boundary(t,cleanup))return VR_SNAPSHOT_OP_UNCERTAIN; \
    vr_snapshot_op r=mapped(operation(t->fs)); \
    return domain_boundary(t,cleanup)?r:VR_SNAPSHOT_OP_UNCERTAIN; \
}
DOMAIN_PHASE(domain_stage,vr_model_fs_stage,false,t->manifest&&t->count)
DOMAIN_PHASE(domain_file_sync,vr_model_fs_sync_close,false,t->entry_open&&t->body_verified)
DOMAIN_PHASE(domain_backup,vr_model_fs_backup,false,t->index==t->count&&!t->entry_open)
DOMAIN_PHASE(domain_promote,vr_model_fs_promote,false,t->index==t->count&&!t->entry_open)
DOMAIN_PHASE(domain_restore,vr_model_fs_restore,true,true)
DOMAIN_PHASE(domain_backup_remove,vr_model_fs_remove_backup,true,true)
DOMAIN_PHASE(domain_stage_remove,vr_model_fs_remove_stage,true,true)
#undef DOMAIN_PHASE
static vr_snapshot_op domain_inspect(void *ctx,void *tx,uint64_t *size){
    (void)ctx;domain_snapshot_tx *t=tx;
    if(t->index!=t->count||!domain_boundary(t,false))return VR_SNAPSHOT_OP_UNCERTAIN;
    vr_snapshot_op r=mapped(vr_model_fs_inspect(t->fs,size));
    return domain_boundary(t,false)?r:VR_SNAPSHOT_OP_UNCERTAIN;
}
static bool domain_abort(void *ctx,void *tx){
    (void)ctx;domain_snapshot_tx *t=tx;vr_error e={0};
    if(!domain_boundary(t,true)||(t->blob&&!vr_hf_blob_close(&t->blob,&e)))return false;
    EVP_MD_CTX_free(t->hash);t->hash=NULL;t->entry_open=false;
    return vr_model_fs_abort_file(t->fs)==VR_MODEL_FS_OK&&domain_boundary(t,true);
}
static void domain_payload_free(domain_snapshot_tx *t){
    if(!t)return;
    EVP_MD_CTX_free(t->hash);t->hash=NULL;
    yyjson_doc_free(t->manifest);t->manifest=NULL;t->siblings=NULL;
}
static bool domain_unlock(void *ctx,void *tx){
    vr_snapshot_domain_run *run=ctx;domain_snapshot_tx *t=tx;
    if(t->blob||!domain_boundary(t,true)||vr_model_fs_release(&t->fs)!=VR_MODEL_FS_OK)return false;
    /* Terminal journal ACK precedes releasing the EX lock. If the supervisor
     * domain subsequently drifts, retain the committed disposition and never
     * re-run a model replacement. */
    const char *root=NULL;
    bool qualified=vr_model_fs_domain_whisper_root(t->domain,&root)==VR_MODEL_FS_OK&&root&&
       !strcmp(t->root,root)&&anonymous_direct();
    if(qualified&&t->config_loaded){
        char generation[65];bool uncertain=false;
        qualified=domain_generation(t,generation,&uncertain)&&!strcmp(generation,t->generation);
    }
    if(!qualified){
        /* Release was ACKed: no transaction remains to restore or retry.
         * Treat the supervisor as held, not promotion ownership unknown. */
        run->terminal_held=true;vr_model_fs_domain_retain_uncertain(t->domain);
    }
    domain_payload_free(t);free(t);return true;
}
static void domain_retain(domain_snapshot_tx *t){
    if(!t)return;
    vr_model_fs_retain_uncertain(t->fs);vr_hf_blob_retain_uncertain(t->blob);
    vr_model_fs_domain_retain_uncertain(t->domain);
    domain_payload_free(t);
    /* No retained transaction may borrow stack context, plan or cancel. */
    t->plan=NULL;t->root=NULL;t->settings=NULL;t->cancel=NULL;
}
#else
bool vr_snapshot_domain_run_verify(vr_snapshot_domain_run *run,
    const vr_whisper_snapshot_plan *plan,const vr_snapshot_staging_ops *ops,int64_t deadline,const atomic_bool *cancel){
    (void)run;(void)plan;(void)ops;(void)deadline;(void)cancel;return false;
}
#endif

bool vr_snapshot_operator_execute_whisper_domain(vr_model_fs_domain *domain,const vr_whisper_snapshot_plan *plan,
    vr_snapshot_settings_owner *settings,int64_t deadline,const atomic_bool *cancel,vr_snapshot_staging_result *r){
    if(!r||r->retained_tx||r->ownership_uncertain||r->promoted)return false;
    *r=(vr_snapshot_staging_result){.status=503,.detail="immutable Whisper domain snapshot not qualified"};
#if defined(VR_WITH_MANAGED_MODEL_DOMAIN) && VR_WITH_MANAGED_MODEL_DOMAIN == 1 && \
    defined(VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR) && VR_WITH_UNQUALIFIED_SNAPSHOT_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING) && VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_HF_STREAM) && VR_WITH_UNQUALIFIED_HF_STREAM == 1 && \
    defined(VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD) && VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD == 1 && \
    defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) && VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS == 1
    const char *root=NULL;
    if(!domain||!settings||!immutable_plan(plan)||!anonymous_direct()||!active(deadline,cancel)||
       vr_model_fs_domain_whisper_root(domain,&root)!=VR_MODEL_FS_OK||!root)return false;
    domain_snapshot_tx *t=calloc(1,sizeof(*t));if(!t)return false;
    t->domain=domain;t->root=root;t->plan=plan;t->settings=settings;t->deadline=deadline;t->cancel=cancel;
    const char *acquired_root=NULL;
    vr_model_fs_result entered=vr_model_fs_domain_whisper_writer_acquire(domain,
        vr_whisper_snapshot_tuple(plan)->name,deadline,cancel,&t->fs,&acquired_root);
    if(entered!=VR_MODEL_FS_OK||!t->fs||!acquired_root||strcmp(acquired_root,root)||!domain_boundary(t,false)){
        if(t->fs||entered==VR_MODEL_FS_UNCERTAIN||entered==VR_MODEL_FS_OK){
            domain_retain(t);r->retained_tx=t;r->ownership_uncertain=true;
        }else free(t);
        return false;
    }
    vr_snapshot_domain_run run={.marker=&domain_run_marker,.preowned=t,.plan=plan,.deadline=deadline,.cancel=cancel};
    vr_snapshot_staging_ops ops={.context=&run,.lock=domain_lock,.probe=domain_probe,.manifest=domain_manifest,
        .stage=domain_stage,.blob_open=domain_blob_open,.file_create=domain_create,.blob_read=domain_blob_read,
        .file_write=domain_write,.file_sync_close=domain_file_sync,.blob_close=domain_blob_close,
        .backup_move=domain_backup,.promote=domain_promote,.restore=domain_restore,.backup_remove=domain_backup_remove,
        .stage_remove=domain_stage_remove,.inspect_promoted=domain_inspect,.abort_handles=domain_abort,.unlock=domain_unlock};
    run.ops=&ops;
    bool ok=vr_whisper_snapshot_stage_execute_domain(&run,plan,&ops,deadline,cancel,r);
    if(run.preowned){ /* staging never consumed the exact acquired owner */
        if(!domain_unlock(&run,run.preowned)){
            r->retained_tx=run.preowned;r->ownership_uncertain=true;
            r->status=503;r->detail="snapshot ownership retained; operator recovery required";
        }
        run.preowned=NULL;
    }
    if(r->retained_tx)domain_retain(r->retained_tx);
    if(run.terminal_held){
        r->status=503;r->size=0;
        r->detail=r->promoted?"snapshot promoted and released; final configuration held":"snapshot ownership released; final configuration held";
        return false;
    }
    return ok&&!r->ownership_uncertain;
#else
    (void)domain;(void)plan;(void)settings;(void)deadline;(void)cancel;return false;
#endif
}
