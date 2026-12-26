/* B251 exact upload-specific temporary name/flock and no-replace atomic
 * rename. Reuses current stream write and installed inode predicates but
 * not consuming rollback-on-failure helpers: unknown effects retain owner. */
#include "videoroll/native_raw_upload_storage_private.h"
#include <openssl/crypto.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
struct vr_native_raw_storage_owner {
    int root_fd,root_parent_fd;dev_t root_dev;ino_t root_ino;uint64_t root_mount,root_parent_mount;
    struct stat root_parent_id;char root_name[256];pid_t pid,tid;
    const atomic_bool *cancel;char task[37],bound_task[37],bound_file[37],bound_key[160];uint64_t bound_cap;
    bool synthetic_private_root,exclusive_writer;
    atomic_bool consumed;
};
struct vr_native_raw_storage {
    vr_native_raw_storage_owner *owner;
    vr_storage_new_stream stream;vr_storage_new_file file;
    EVP_MD_CTX *digest_ctx;uint64_t cap,bytes;
    char key[160],file_id[37],digest[65];
    int dir_v2,dir_artifacts;struct stat dir_v2_id,dir_artifacts_id,dir_task_id;
    bool poisoned,synced,close_uncertain,confirmed,db_attempted,db_ack;
};
static bool raw_storage_authority(const vr_native_raw_storage_owner *o){(void)o;return false;}
static bool raw_upload_uuid(const char *s){
    if(!s||strnlen(s,37U)!=36U)return false;
    for(size_t i=0;i<36U;i++){
        bool sep=i==8U||i==13U||i==18U||i==23U;
        if(sep?s[i]!='-':!strchr("0123456789abcdef",s[i]))return false;
    }
    return true;
}
static bool raw_mount(int fd,uint64_t id){
    struct statx x;return statx(fd,"",AT_EMPTY_PATH|AT_SYMLINK_NOFOLLOW,STATX_MNT_ID,&x)==0&&
        (x.stx_mask&STATX_MNT_ID)&&x.stx_mnt_id==id;
}
static bool raw_named(int,const char *,const struct stat *,uint64_t,mode_t);
static bool raw_root(const vr_native_raw_storage_owner *o,const atomic_bool *c){
    struct stat st,parent;
    return raw_storage_authority(o)&&o&&c&&c==o->cancel&&!atomic_load(c)&&
        o->synthetic_private_root&&o->exclusive_writer&&o->pid==getpid()&&
        o->tid==(pid_t)syscall(SYS_gettid)&&o->root_fd>=0&&o->root_parent_fd>=0&&
        strnlen(o->root_name,sizeof(o->root_name))<sizeof(o->root_name)&&o->root_name[0]&&
        strcmp(o->root_name,".")&&strcmp(o->root_name,"..")&&!strchr(o->root_name,'/')&&
        !fstat(o->root_parent_fd,&parent)&&S_ISDIR(parent.st_mode)&&parent.st_dev==o->root_parent_id.st_dev&&
        parent.st_ino==o->root_parent_id.st_ino&&raw_mount(o->root_parent_fd,o->root_parent_mount)&&
        (fcntl(o->root_fd,F_GETFL)&O_ACCMODE)==O_RDONLY&&fcntl(o->root_fd,F_GETFD)>=0&&
        (fcntl(o->root_fd,F_GETFD)&FD_CLOEXEC)!=0&&
        !fstat(o->root_fd,&st)&&S_ISDIR(st.st_mode)&&st.st_dev==o->root_dev&&st.st_ino==o->root_ino&&raw_mount(o->root_fd,o->root_mount)&&
        raw_named(o->root_parent_fd,o->root_name,&st,o->root_mount,S_IFDIR);
}
static bool raw_current(vr_native_raw_storage *s,const atomic_bool *c){
    return s&&!s->poisoned&&raw_root(s->owner,c)&&atomic_load(&s->owner->consumed)&&
        !strcmp(s->owner->bound_task,s->owner->task)&&!strcmp(s->owner->bound_file,s->file_id)&&!strcmp(s->owner->bound_key,s->key)&&s->owner->bound_cap==s->cap;
}
static bool raw_held(vr_native_raw_storage *s,vr_error *e){
    if(s)s->poisoned=true;
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"native raw upload storage outcome held");return false;
}
/* Single named statx observation includes type, inode, device and mount. No
 * arbitrary second open of a final path; held stream fd remains authoritative. */
static bool raw_named(int parent,const char *name,const struct stat *id,uint64_t mount,mode_t type){
    struct statx x;
    return statx(parent,name,AT_SYMLINK_NOFOLLOW,STATX_BASIC_STATS|STATX_MNT_ID,&x)==0&&
        (x.stx_mask&(STATX_TYPE|STATX_INO|STATX_MNT_ID))==(STATX_TYPE|STATX_INO|STATX_MNT_ID)&&
        (x.stx_mode&S_IFMT)==type&&x.stx_ino==(uint64_t)id->st_ino&&
        x.stx_dev_major==major(id->st_dev)&&x.stx_dev_minor==minor(id->st_dev)&&x.stx_mnt_id==mount;
}
static bool raw_dir_identity(int parent,const char *name,int fd,const struct stat *id,uint64_t mount){
    struct stat st;
    return fd>=0&&!fstat(fd,&st)&&S_ISDIR(st.st_mode)&&st.st_dev==id->st_dev&&st.st_ino==id->st_ino&&
        raw_mount(fd,mount)&&raw_named(parent,name,id,mount,S_IFDIR);
}
static bool raw_chain(vr_native_raw_storage *s,const atomic_bool *c){
    if(!raw_current(s,c))return false;
    uint64_t m=s->owner->root_mount;
    return raw_dir_identity(s->owner->root_fd,"v2",s->dir_v2,&s->dir_v2_id,m)&&
        raw_dir_identity(s->dir_v2,"artifacts",s->dir_artifacts,&s->dir_artifacts_id,m)&&
        raw_dir_identity(s->dir_artifacts,s->owner->task,s->file.directory,&s->dir_task_id,m);
}
static bool raw_file(vr_native_raw_storage *s,const atomic_bool *c,const char *name,uint64_t bytes,struct stat *st){
    int fd=s->stream.fd;
    return raw_chain(s,c)&&fd>=0&&fcntl(fd,F_GETFL)>=0&&(fcntl(fd,F_GETFL)&O_ACCMODE)==O_RDWR&&
        fcntl(fd,F_GETFD)>=0&&(fcntl(fd,F_GETFD)&FD_CLOEXEC)&&!fstat(fd,st)&&S_ISREG(st->st_mode)&&
        st->st_dev==s->file.device&&st->st_ino==s->file.inode&&st->st_nlink==1&&
        st->st_size>=0&&(uint64_t)st->st_size==bytes&&raw_mount(fd,s->owner->root_mount)&&
        raw_named(s->file.directory,name,st,s->owner->root_mount,S_IFREG);
}
static bool raw_same_stat(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_size==b->st_size&&a->st_nlink==b->st_nlink&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool raw_absent(int parent,const char *name){
    struct stat st;return fstatat(parent,name,&st,AT_SYMLINK_NOFOLLOW)<0&&errno==ENOENT;
}
static bool raw_close(vr_native_raw_storage *s,int *fd){
    if(*fd<0)return false;
    if(close(*fd)){s->close_uncertain=true;return false;} /* retain numeric fd, never retry */
    *fd=-1;return true;
}
/* Similar directory traversal invariant as existing new stream: nofollow,
 * no replace, fsync new directory entry. Do not recursively remove created
 * directories or claim missing effect on uncertain syscall. */
static int raw_dir(int parent,const char *name){
    int fd=openat(parent,name,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0&&errno==ENOENT){
        if(mkdirat(parent,name,S_IRWXU)!=0&&errno!=EEXIST)return -1;
        if(fsync(parent)!=0)return -1;
        fd=openat(parent,name,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    }
    return fd;
}
bool vr_native_raw_storage_begin(vr_native_raw_storage_owner *o,const char *task,const char *file,
    const char *key,uint64_t cap,const atomic_bool *c,vr_native_raw_storage **out,vr_error *e){
    if(!out||*out||!raw_root(o,c)||!raw_upload_uuid(task)||!raw_upload_uuid(file)||strcmp(task,o->task)||
       file[14]!='4'||!strchr("89ab",file[19])||!key||strnlen(key,160U)>=160U||!vr_storage_key_valid(key,strlen(key))||!cap)return raw_held(NULL,e);
    char prefix[128];int n=snprintf(prefix,sizeof(prefix),"v2/artifacts/%s/%s.",task,file);
    if(n<=0||(size_t)n>=sizeof(prefix)||strncmp(key,prefix,(size_t)n)||!key[n]||
       strchr(key+n,'/')||strlen(key+n)>5U)return raw_held(NULL,e);
    bool unused=false;if(!atomic_compare_exchange_strong(&o->consumed,&unused,true))return raw_held(NULL,e);
    memcpy(o->bound_task,task,37U);memcpy(o->bound_file,file,37U);memcpy(o->bound_key,key,strlen(key)+1U);o->bound_cap=cap;
    vr_native_raw_storage *s=calloc(1,sizeof(*s));if(!s)return raw_held(NULL,e);
    s->owner=o;s->stream.file=&s->file;s->stream.fd=-1;s->file.directory=-1;s->dir_v2=-1;s->dir_artifacts=-1;s->cap=cap;
    memcpy(s->key,key,strlen(key)+1U);memcpy(s->file_id,file,37U);
    snprintf(s->stream.temp,sizeof(s->stream.temp),"%s.vr2-upload.partial",file);
    snprintf(s->file.name,sizeof(s->file.name),"%s",strrchr(key,'/')+1);
    *out=s; /* retain identity before first possible effect */
    if(!raw_current(s,c))return raw_held(s,e);
    s->dir_v2=raw_dir(o->root_fd,"v2");
    if(s->dir_v2<0||fstat(s->dir_v2,&s->dir_v2_id)||!raw_dir_identity(o->root_fd,"v2",s->dir_v2,&s->dir_v2_id,o->root_mount))return raw_held(s,e);
    s->dir_artifacts=raw_dir(s->dir_v2,"artifacts");
    if(s->dir_artifacts<0||fstat(s->dir_artifacts,&s->dir_artifacts_id)||!raw_dir_identity(s->dir_v2,"artifacts",s->dir_artifacts,&s->dir_artifacts_id,o->root_mount)||
       !raw_dir_identity(o->root_fd,"v2",s->dir_v2,&s->dir_v2_id,o->root_mount))return raw_held(s,e);
    s->file.directory=raw_dir(s->dir_artifacts,task);
    if(s->file.directory<0||fstat(s->file.directory,&s->dir_task_id)||!raw_chain(s,c))return raw_held(s,e);
    s->stream.fd=openat(s->file.directory,s->stream.temp,O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if(s->stream.fd<0)return raw_held(s,e);
    s->stream.temp_created=true;struct stat st;
    if(fstat(s->stream.fd,&st)||!S_ISREG(st.st_mode)||st.st_nlink!=1||!raw_mount(s->stream.fd,o->root_mount))return raw_held(s,e);
    s->file.device=st.st_dev;s->file.inode=st.st_ino;s->stream.identity_known=true;
    if(flock(s->stream.fd,LOCK_EX|LOCK_NB)||!stream_same_temp(&s->stream)||!raw_file(s,c,s->stream.temp,0,&st))return raw_held(s,e);
    s->digest_ctx=EVP_MD_CTX_new();
    if(!s->digest_ctx||EVP_DigestInit_ex(s->digest_ctx,EVP_sha256(),NULL)!=1)return raw_held(s,e);
    return true;
}
bool vr_native_raw_storage_append(vr_native_raw_storage *s,const unsigned char *data,size_t n,const atomic_bool *c,vr_error *e){
    struct stat st;
    if(!raw_current(s,c)||s->confirmed||s->stream.published||!s->digest_ctx||(!data&&n)||!stream_same_temp(&s->stream)||
       s->bytes>s->cap||(uint64_t)n>s->cap-s->bytes||!raw_file(s,c,s->stream.temp,s->bytes,&st))return raw_held(s,e);
    if(!n)return true;
    if(!vr_storage_new_stream_write(&s->stream,(const char *)data,n,e)||
       EVP_DigestUpdate(s->digest_ctx,data,n)!=1||!raw_file(s,c,s->stream.temp,s->bytes+(uint64_t)n,&st))return raw_held(s,e);
    s->bytes+=(uint64_t)n;return true;
}
static bool raw_hash_guard(void *context,vr_error *e){
    vr_native_raw_storage *s=context;struct stat st;
    if(!raw_file(s,s->owner->cancel,s->file.name,s->bytes,&st))return raw_held(s,e);
    return true;
}
bool vr_native_raw_storage_prove(vr_native_raw_storage *s,const atomic_bool *c,uint64_t bytes,const char digest[65],vr_error *e){
    struct stat before,after;char actual[65];uint64_t size=0;
    if(!raw_current(s,c)||!s->confirmed||!digest||bytes!=s->bytes||strcmp(digest,s->digest)||
       !raw_file(s,c,s->file.name,bytes,&before)||!raw_absent(s->file.directory,s->stream.temp)||
       !same_installed_file(&s->file)||!vr_storage_fd_sha256_controlled(s->stream.fd,actual,&size,raw_hash_guard,s,e)||
       size!=bytes||strcmp(actual,digest)||!raw_file(s,c,s->file.name,bytes,&after)||!raw_same_stat(&before,&after)||
       !raw_absent(s->file.directory,s->stream.temp))return raw_held(s,e);
    return true;
}
bool vr_native_raw_storage_publish(vr_native_raw_storage *s,const atomic_bool *c,uint64_t *bytes,char digest[65],vr_error *e){
    if(!raw_current(s,c)||!bytes||!digest||!s->bytes||!s->digest_ctx||s->stream.published||s->confirmed||
       !stream_same_temp(&s->stream))return raw_held(s,e);
    unsigned char hash[32];unsigned int n=0;struct stat st;
    if(!raw_file(s,c,s->stream.temp,s->bytes,&st)||EVP_DigestFinal_ex(s->digest_ctx,hash,&n)!=1||n!=32U||fsync(s->stream.fd)||
       !raw_file(s,c,s->stream.temp,s->bytes,&st)||!stream_same_temp(&s->stream)||!raw_absent(s->file.directory,s->file.name))
        return raw_held(s,e);
    s->synced=true;static const char digits[]="0123456789abcdef";
    for(size_t i=0;i<32U;i++){s->digest[i*2U]=digits[hash[i]>>4U];s->digest[i*2U+1U]=digits[hash[i]&15U];}
    s->digest[64]=0;OPENSSL_cleanse(hash,sizeof(hash));
    /* Atomic no-replace is deliberately stronger than original generated-name
     * rename. Unsupported/ambiguous rename holds; never emulate in place. */
    if(!raw_file(s,c,s->stream.temp,s->bytes,&st)||renameat2(s->file.directory,s->stream.temp,s->file.directory,s->file.name,RENAME_NOREPLACE))return raw_held(s,e);
    s->stream.published=true;s->stream.temp_created=false;
    if(!raw_file(s,c,s->file.name,s->bytes,&st)||!same_installed_file(&s->file)||
       !raw_absent(s->file.directory,s->stream.temp)||fsync(s->file.directory)||!raw_chain(s,c))return raw_held(s,e);
    s->confirmed=true;
    if(!vr_native_raw_storage_prove(s,c,s->bytes,s->digest,e))return false;
    *bytes=s->bytes;memcpy(digest,s->digest,65U);return true;
}
bool vr_native_raw_storage_db_attempt(vr_native_raw_storage *s,const atomic_bool *c,vr_error *e){
    if(!raw_current(s,c)||!s->confirmed||s->db_attempted||s->db_ack||!vr_native_raw_storage_prove(s,c,s->bytes,s->digest,e))return raw_held(s,e);
    s->db_attempted=true;return true;
}
bool vr_native_raw_storage_db_ack(vr_native_raw_storage *s,const atomic_bool *c,vr_error *e){
    if(!raw_current(s,c)||!s->db_attempted||s->db_ack||!vr_native_raw_storage_prove(s,c,s->bytes,s->digest,e))return raw_held(s,e);
    s->db_ack=true;return true;
}
bool vr_native_raw_storage_finish(vr_native_raw_storage **pp,const atomic_bool *c,bool keep,vr_error *e){
    vr_native_raw_storage *s=pp?*pp:NULL;
    if(!raw_current(s,c)||s->close_uncertain||(keep&&(!s->confirmed||!s->db_ack))||(!keep&&s->db_attempted))return raw_held(s,e);
    /* Keep exact flocked O_RDWR inode through cleanup. No unlink after DB
     * attempt; no retry after failed close or ambiguous named operation. */
    const char *name=s->stream.published?s->file.name:s->stream.temp;
    struct stat before,after;
    if(!raw_file(s,c,name,s->bytes,&before))return raw_held(s,e);
    if(keep&&!vr_native_raw_storage_prove(s,c,s->bytes,s->digest,e))return false;
    if(!keep){
        if(unlinkat(s->file.directory,name,0)||fstat(s->stream.fd,&after)||
           !S_ISREG(after.st_mode)||after.st_dev!=before.st_dev||after.st_ino!=before.st_ino||
           after.st_size!=before.st_size||after.st_nlink!=0||!raw_absent(s->file.directory,name)||
           fsync(s->file.directory)||!raw_chain(s,c)||!raw_absent(s->file.directory,name)||
           fstat(s->stream.fd,&after)||after.st_nlink!=0||after.st_dev!=before.st_dev||
           after.st_ino!=before.st_ino||after.st_size!=before.st_size)return raw_held(s,e);
    }
    if(!raw_chain(s,c)||!raw_close(s,&s->stream.fd)||!raw_chain(s,c)||
       (keep?!raw_named(s->file.directory,name,&before,s->owner->root_mount,S_IFREG):!raw_absent(s->file.directory,name))||
       !raw_close(s,&s->file.directory)||
       !raw_dir_identity(s->owner->root_fd,"v2",s->dir_v2,&s->dir_v2_id,s->owner->root_mount)||
       !raw_dir_identity(s->dir_v2,"artifacts",s->dir_artifacts,&s->dir_artifacts_id,s->owner->root_mount)||
       !raw_close(s,&s->dir_artifacts)||!raw_current(s,c)||
       !raw_dir_identity(s->owner->root_fd,"v2",s->dir_v2,&s->dir_v2_id,s->owner->root_mount)||
       !raw_close(s,&s->dir_v2)||!raw_current(s,c))return raw_held(s,e);
    EVP_MD_CTX_free(s->digest_ctx);free(s);*pp=NULL;return true;
}
