#define _GNU_SOURCE
#include "videoroll/model_upload_operator.h"
static bool upload_operator_authority(void){return false;} /* no registered private owner */
#if defined(VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR) && VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT) && VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_DECODER) && VR_WITH_UNQUALIFIED_ZIP_DECODER == 1
#include "videoroll/model_zip_decoder.h"
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
struct vr_model_upload_operator {
    vr_model_fs_owner *fs;vr_zip_decoder *decoder;
    char *root;char name[65];
    uint64_t root_dev,root_ino,root_mount,wire;
    int64_t deadline;const atomic_bool *cancel;
    bool stage,sealed,released,poisoned;
};
static bool live(int64_t deadline,const atomic_bool *cancel){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return false;
    int64_t n=(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
    return n>=0&&n<deadline&&(!cancel||!atomic_load(cancel));
}
static bool path_ok(const char *root,const char *leaf){
    if(!root||!leaf||root[0]!='/'||!root[1])return false;
    size_t n=strnlen(root,4097U);if(n>4096U||root[n-1U]=='/')return false;
    size_t at=1U;
    for(size_t i=1U;i<=n;++i){
        if(i<n&&root[i]!='/'){
            unsigned char c=(unsigned char)root[i];if(c<32U||c==127U||c=='\\')return false;continue;
        }
        size_t len=i-at;
        if(!len||len>255U||(len==1U&&root[at]=='.')||(len==2U&&!memcmp(root+at,"..",2U)))return false;
        if(i==n)return strlen(leaf)==len&&!memcmp(root+at,leaf,len);at=i+1U;
    }
    return false;
}
/* Same read-only root proof as B155 snapshot adapter, no path reopen for
 * FS operations. Future common helper extraction once both integrated. */
static bool root_match(const vr_model_upload_operator *o){
#ifdef SYS_openat2
    int slash=open("/",O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(slash<0)return false;
    struct open_how h={.flags=O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,
        .resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    int fd=(int)syscall(SYS_openat2,slash,o->root+1,&h,sizeof(h));close(slash);
    if(fd<0)return false;
    struct stat st;struct statx x={0};
    bool ok=!fstat(fd,&st)&&S_ISDIR(st.st_mode)&&st.st_uid==geteuid()&&(st.st_mode&0777U)==0700U&&
        (uint64_t)st.st_dev==o->root_dev&&(uint64_t)st.st_ino==o->root_ino&&
        !statx(fd,"",AT_EMPTY_PATH|AT_SYMLINK_NOFOLLOW,STATX_MNT_ID,&x)&&
        (x.stx_mask&STATX_MNT_ID)&&x.stx_mnt_id==o->root_mount;
    if(close(fd))ok=false;return ok;
#else
    (void)o;return false;
#endif
}
static bool name_ok(const char *name){
    if(!name)return false;size_t n=strnlen(name,66U);
    if(!n||n>64U)return false;
    for(size_t i=0;i<n;++i){unsigned char c=(unsigned char)name[i];
        bool alnum=(c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');
        if(!alnum&&(!i||(c!='-'&&c!='_'&&c!='.')))return false;}
    return true;
}
static vr_zip_owned_op zmap(vr_model_fs_result v){
    if(v==VR_MODEL_FS_OK)return VR_ZIP_OWNED_DONE;
    if(v==VR_MODEL_FS_UNCERTAIN)return VR_ZIP_OWNED_UNCERTAIN;
    return VR_ZIP_OWNED_NO_EFFECT;
}
static vr_upload_op_result umap(vr_model_fs_result v){
    if(v==VR_MODEL_FS_OK)return VR_UPLOAD_OP_OK;
    if(v==VR_MODEL_FS_UNCERTAIN)return VR_UPLOAD_OP_UNCERTAIN;
    if(v==VR_MODEL_FS_HELD||v==VR_MODEL_FS_BUSY)return VR_UPLOAD_OP_HELD;
    return VR_UPLOAD_OP_IO;
}
static bool release_inner(vr_model_upload_operator *o){
    if(!o||o->poisoned)return false;
    if(o->released)return true;
    if(o->decoder&&!vr_zip_decoder_close(&o->decoder))return false;
    if(o->stage||!root_match(o)||vr_model_fs_spool_remove(o->fs)!=VR_MODEL_FS_OK||
       vr_model_fs_release(&o->fs)!=VR_MODEL_FS_OK)return false;
    o->released=true;return true;
}
static bool decoder_owned(void *ctx,int fd){return vr_model_fs_spool_verify(ctx,fd);}
static vr_zip_owned_op verify(void *ctx,void *tx,uint64_t wire,bool *prior){
    (void)ctx;vr_model_upload_operator *o=tx;vr_model_fs_spool_info s={0};
    if(!o->sealed||wire!=o->wire||!root_match(o))return VR_ZIP_OWNED_UNCERTAIN;
    vr_zip_owned_op result=zmap(vr_model_fs_spool_info_get(o->fs,&s));
    if(result!=VR_ZIP_OWNED_DONE)return result;
    if(s.size!=wire)return VR_ZIP_OWNED_UNCERTAIN;
    return zmap(vr_model_fs_destination_probe(o->fs,prior));
}
static vr_zip_owned_op archive_open(void *ctx,void *tx,size_t *count){
    (void)ctx;vr_model_upload_operator *o=tx;vr_model_fs_spool_info s={0};
    vr_zip_owned_op result=zmap(vr_model_fs_spool_info_get(o->fs,&s));if(result!=VR_ZIP_OWNED_DONE)return result;
    vr_zip_decoder_proof p={.fd=s.fd,.dev=s.dev,.ino=s.ino,.mount=s.mount,.size=s.size,
        .mtime_sec=s.mtime_sec,.mtime_ns=s.mtime_ns,.ctime_sec=s.ctime_sec,.ctime_ns=s.ctime_ns,
        .owner_context=o->fs,.still_owned=decoder_owned};
    return vr_zip_decoder_open(&p,true,true,o->deadline,o->cancel,&o->decoder,count);
}
static vr_zip_owned_op metadata(void *c,void *tx,size_t i,vr_zip_owned_metadata *m){(void)c;vr_model_upload_operator *o=tx;return vr_zip_decoder_metadata(o->decoder,i,m);}
static vr_zip_owned_op stage(void *c,void *tx){
    (void)c;vr_model_upload_operator *o=tx;vr_zip_owned_op result=zmap(vr_model_fs_stage(o->fs));
    if(result==VR_ZIP_OWNED_DONE)o->stage=true;return result;
}
static vr_zip_owned_op dir_create(void *c,void *tx,const char *p){(void)c;vr_model_upload_operator *o=tx;return zmap(vr_model_fs_directory(o->fs,p,strlen(p)));}
static vr_zip_owned_op file_create(void *c,void *tx,const char *p){(void)c;vr_model_upload_operator *o=tx;return zmap(vr_model_fs_file(o->fs,p,strlen(p),true));}
static vr_zip_owned_op member_open(void *c,void *tx,size_t i){(void)c;vr_model_upload_operator *o=tx;return vr_zip_decoder_member_open(o->decoder,i);}
static vr_zip_owned_op member_read(void *c,void *tx,unsigned char *b,size_t cap,size_t *n,bool *eof,int64_t deadline,const atomic_bool *cancel){
    (void)c;vr_model_upload_operator *o=tx;
    if(deadline!=o->deadline||cancel!=o->cancel)return VR_ZIP_OWNED_UNCERTAIN;
    return vr_zip_decoder_read(o->decoder,b,cap,n,eof);
}
static vr_zip_owned_op file_write(void *c,void *tx,const unsigned char *b,size_t n){(void)c;vr_model_upload_operator *o=tx;return zmap(vr_model_fs_write(o->fs,b,n));}
static vr_zip_owned_op member_close(void *c,void *tx){(void)c;vr_model_upload_operator *o=tx;return vr_zip_decoder_member_close(o->decoder);}
static vr_zip_owned_op file_sync_close(void *c,void *tx){(void)c;vr_model_upload_operator *o=tx;return zmap(vr_model_fs_sync_close(o->fs));}
static vr_zip_owned_op archive_close(void *c,void *tx){(void)c;vr_model_upload_operator *o=tx;return vr_zip_decoder_close(&o->decoder)?VR_ZIP_OWNED_DONE:VR_ZIP_OWNED_UNCERTAIN;}
static vr_zip_owned_op install(void *c,void *tx){
    (void)c;vr_model_upload_operator *o=tx;
    if(o->decoder||!o->stage||!root_match(o))return VR_ZIP_OWNED_UNCERTAIN;
    vr_zip_owned_op result=zmap(vr_model_fs_promote(o->fs));
    if(result==VR_ZIP_OWNED_DONE)o->stage=false;return result;
}
static vr_zip_owned_op inspect(void *c,void *tx,uint64_t *size){
    (void)c;vr_model_upload_operator *o=tx;
    vr_zip_owned_op result=zmap(vr_model_fs_inspect(o->fs,size));
    return result==VR_ZIP_OWNED_DONE&&!root_match(o)?VR_ZIP_OWNED_UNCERTAIN:result;
}
static bool abort_owned(void *c,void *tx,bool stage_created){
    (void)c;vr_model_upload_operator *o=tx;
    if(o->stage!=stage_created||!root_match(o))return false;
    if(o->decoder&&!vr_zip_decoder_close(&o->decoder))return false;
    if(vr_model_fs_abort_file(o->fs)!=VR_MODEL_FS_OK)return false;
    if(o->stage){if(vr_model_fs_remove_stage(o->fs)!=VR_MODEL_FS_OK)return false;o->stage=false;}
    return true;
}
static bool release(void *c,void *tx){(void)c;return release_inner(tx);}
#endif
vr_upload_op_result vr_upload_operator_reserve(const vr_upload_operator_input *i,const char *name,
    int64_t deadline,const atomic_bool *cancel,vr_model_upload_operator **out){
    if(!upload_operator_authority())return VR_UPLOAD_OP_HELD;
#if defined(VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR) && VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT) && VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_DECODER) && VR_WITH_UNQUALIFIED_ZIP_DECODER == 1
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    const char *root=getenv("SUBTITLE_WHISPER_MODEL_DIR");if(!root)root="/models/whisper";
    if(!out||*out||!i||!i->operator_qualified||!i->config_generation_qualified||
       !i->root.exclusive_all_writers_and_active_model_users||!gate||(strcmp(gate,"1")&&strcmp(gate,"true"))||
       !name_ok(name)||!path_ok(i->approved_whisper_root,i->root.root_leaf)||
       strcmp(root,i->approved_whisper_root)||strlen(root)+strlen(name)+1U>4096U||!live(deadline,cancel))
        return VR_UPLOAD_OP_HELD;
    vr_model_upload_operator *o=calloc(1,sizeof(*o));if(!o)return VR_UPLOAD_OP_IO;
    o->root=strdup(root);if(!o->root){free(o);return VR_UPLOAD_OP_IO;}
    memcpy(o->name,name,strlen(name)+1U);o->root_dev=i->root.root_dev;o->root_ino=i->root.root_ino;
    o->root_mount=i->root.root_mount;o->deadline=deadline;o->cancel=cancel;
    if(!root_match(o)){free(o->root);free(o);return VR_UPLOAD_OP_HELD;}
    vr_model_fs_result fs=vr_model_fs_acquire(&i->root,name,true,deadline,cancel,&o->fs);
    if(fs!=VR_MODEL_FS_OK||!o->fs){
        if(o->fs||fs==VR_MODEL_FS_UNCERTAIN){*out=o;vr_upload_operator_retain(o);return VR_UPLOAD_OP_UNCERTAIN;}
        if(fs==VR_MODEL_FS_OK){*out=o;vr_upload_operator_retain(o);return VR_UPLOAD_OP_UNCERTAIN;}
        free(o->root);free(o);return umap(fs);
    }
    *out=o;
    if(!root_match(o)){vr_upload_operator_retain(o);return VR_UPLOAD_OP_UNCERTAIN;}
    bool exists=false;fs=vr_model_fs_probe(o->fs,&exists);
    if(fs!=VR_MODEL_FS_OK||exists)return fs==VR_MODEL_FS_OK?VR_UPLOAD_OP_EXISTS:umap(fs);
    return umap(vr_model_fs_spool_create(o->fs));
#else
    (void)i;(void)name;(void)deadline;(void)cancel;(void)out;return VR_UPLOAD_OP_HELD;
#endif
}
vr_upload_op_result vr_upload_operator_append(vr_model_upload_operator *o,const unsigned char *b,size_t n){
#if defined(VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR) && VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT) && VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_DECODER) && VR_WITH_UNQUALIFIED_ZIP_DECODER == 1
    if(!o||o->sealed||o->poisoned||o->released||!live(o->deadline,o->cancel))return VR_UPLOAD_OP_HELD;
    return umap(vr_model_fs_spool_write(o->fs,b,n));
#else
    (void)o;(void)b;(void)n;return VR_UPLOAD_OP_HELD;
#endif
}
vr_upload_op_result vr_upload_operator_seal(vr_model_upload_operator *o,uint64_t bytes){
#if defined(VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR) && VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT) && VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_DECODER) && VR_WITH_UNQUALIFIED_ZIP_DECODER == 1
    if(!o||o->poisoned||o->sealed||o->released||!live(o->deadline,o->cancel))return VR_UPLOAD_OP_HELD;
    vr_upload_op_result result=umap(vr_model_fs_spool_seal(o->fs,bytes));
    if(result==VR_UPLOAD_OP_OK){o->sealed=true;o->wire=bytes;}
    return result;
#else
    (void)o;(void)bytes;return VR_UPLOAD_OP_HELD;
#endif
}
vr_upload_op_result vr_upload_operator_extract(vr_model_upload_operator *o,vr_upload_operator_receipt *out){
    if(!out||out->committed)return VR_UPLOAD_OP_HELD;
    *out=(vr_upload_operator_receipt){0};
#if defined(VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR) && VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT) && VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_DECODER) && VR_WITH_UNQUALIFIED_ZIP_DECODER == 1
    if(!o||!out||!o->sealed||o->poisoned||o->released||!live(o->deadline,o->cancel))return VR_UPLOAD_OP_HELD;
    vr_zip_owned_extract_ops ops={.verify=verify,.archive_open=archive_open,.metadata=metadata,.stage_create=stage,
        .directory_create=dir_create,.file_create=file_create,.member_open=member_open,.member_read=member_read,
        .file_write=file_write,.member_close=member_close,.file_sync_close=file_sync_close,.archive_close=archive_close,
        .install=install,.inspect_installed=inspect,.abort=abort_owned,.release=release};
    void *tx=o;vr_zip_owned_extract_result r={0};
    bool ok=vr_zip_owned_extract(true,true,&tx,o->wire,&ops,o->deadline,o->cancel,&r);
    out->committed=r.installed; /* confirmed install even if later cleanup uncertain */
    if(r.ownership_uncertain||(ok&&(tx||!o->released||!r.installed))||(!tx&&!o->released)){
        vr_upload_operator_retain(o);return VR_UPLOAD_OP_UNCERTAIN;
    }
    if(!ok){
        if(r.status==400U)return VR_UPLOAD_OP_INVALID;
        if(r.status==413U)return VR_UPLOAD_OP_LIMIT;
        if(r.status==503U&&o->cancel&&atomic_load(o->cancel))return VR_UPLOAD_OP_CANCELLED;
        return r.status==500U?VR_UPLOAD_OP_IO:VR_UPLOAD_OP_HELD;
    }
    size_t a=strlen(o->root),b=strlen(o->name);
    if(a+b+1U>4096U){vr_upload_operator_retain(o);return VR_UPLOAD_OP_UNCERTAIN;}
    memcpy(out->path,o->root,a);out->path[a]='/';memcpy(out->path+a+1U,o->name,b+1U);
    out->path_len=a+b+1U;out->bytes=r.logical_bytes;out->committed=true;
    /* B142 consumed transaction rights, not outer B107 receipt allocation;
     * o->released ensures dispose never releases spool/lock twice. */
    return VR_UPLOAD_OP_OK;
#else
    (void)o;return VR_UPLOAD_OP_HELD;
#endif
}
void vr_upload_operator_retain(vr_model_upload_operator *o){
#if defined(VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR) && VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT) && VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_DECODER) && VR_WITH_UNQUALIFIED_ZIP_DECODER == 1
    if(o){o->poisoned=true;o->cancel=NULL;vr_zip_decoder_retain_uncertain(o->decoder);vr_model_fs_retain_uncertain(o->fs);}
#else
    (void)o;
#endif
}
bool vr_upload_operator_dispose(vr_model_upload_operator **owned){
#if defined(VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR) && VR_WITH_UNQUALIFIED_MODEL_UPLOAD_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT) && VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT == 1 && \
    defined(VR_WITH_UNQUALIFIED_ZIP_DECODER) && VR_WITH_UNQUALIFIED_ZIP_DECODER == 1
    if(!owned||!*owned)return true;
    vr_model_upload_operator *o=*owned;
    if(!release_inner(o)){vr_upload_operator_retain(o);return false;}
    free(o->root);free(o);*owned=NULL;return true;
#else
    return !owned||!*owned;
#endif
}
