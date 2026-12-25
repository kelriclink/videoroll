#define _GNU_SOURCE
#include "videoroll/subtitle_model_delete_draft.h"
#include "videoroll/management.h"
#include "videoroll/subtitle_embedding_models.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fs.h>
#include <linux/openat2.h>
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* No private registered owner exists; all public execution entries
 * hard false before inputs/env/FD/FS, even if macros defined. */
static bool delete_authority(void){return false;}
#define HOLD "{ \"detail\":\"model deletion execution is not qualified\" }"
#if defined(VR_WITH_UNQUALIFIED_MODEL_DELETE_OPERATOR) && VR_WITH_UNQUALIFIED_MODEL_DELETE_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1
struct vr_model_delete_retained {
    vr_model_fs_owner *owner;
    int root,fd,q;
    char *approved_root;
    char selected[65],qname[48];
    struct stat original,q_st;
    unsigned char before[32],after[32];
    bool moved,removing,q_created;
};
#define WALK_MAX 100000U
#define DEPTH_MAX 32U
#define PATH_MAX_BYTES 4096U
#define WALK_MS 30000LL
static bool canceled(const atomic_bool *c){return c&&atomic_load(c);}
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return -1;
    return (int64_t)t.tv_sec*1000LL+t.tv_nsec/1000000LL;
}
static bool alnum(unsigned char c){
    return(c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');
}
static bool name_valid(const char *name,size_t length,char out[65]){
    size_t start=0,n=0;
    if(!name||!length||length>4096U||memchr(name,0,length)||
       memchr(name,'/',length)||memchr(name,'%',length)||memchr(name,'?',length)||
       !vr_management_trim_unicode_space(name,length,&start,&n)||!n||n>64U)return false;
    const unsigned char *s=(const unsigned char *)name+start;
    if(!alnum(s[0]))return false;
    for(size_t i=0;i<n;i++)if(!alnum(s[i])&&s[i]!='.'&&s[i]!='_'&&s[i]!='-')return false;
    memcpy(out,s,n);out[n]=0;return true;
}
static int guarded(int parent,const char *leaf,uint64_t flags){
#ifdef SYS_openat2
    struct open_how how={.flags=flags,.resolve=RESOLVE_BENEATH|RESOLVE_NO_XDEV|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    return (int)syscall(SYS_openat2,parent,leaf,&how,sizeof(how));
#else
    (void)parent;(void)leaf;(void)flags;errno=ENOSYS;return -1;
#endif
}
static bool same(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid;
}
static bool stamp(const struct stat *a,const struct stat *b,bool staged_root){
    return same(a,b)&&a->st_size==b->st_size&&a->st_nlink==b->st_nlink&&
       a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
       (staged_root||(a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec));
}
static bool owner_type(const struct stat *s){
    return (s->st_uid==geteuid()||s->st_uid==0)&&!(s->st_mode&0022U)&&
      (S_ISDIR(s->st_mode)||(S_ISREG(s->st_mode)&&s->st_nlink==1));
}
static int open_child(int parent,const char *leaf,struct stat *out){
    int fd=guarded(parent,leaf,O_PATH|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return -1;
    struct stat named;
    if(fstat(fd,out)!=0||fstatat(parent,leaf,&named,AT_SYMLINK_NOFOLLOW)!=0||!stamp(out,&named,false)||!owner_type(out)){
        close(fd);errno=EPERM;return -1;
    }
    return fd;
}
static bool named_identity(int parent,const char *leaf,int fd,const struct stat *expected){
    struct stat pinned,named;
    int check=guarded(parent,leaf,O_PATH|O_NOFOLLOW|O_CLOEXEC);
    bool ok=check>=0&&fstat(fd,&pinned)==0&&fstat(check,&named)==0&&same(&pinned,expected)&&same(&named,expected);
    if(check>=0)close(check);return ok;
}
typedef struct {
    vr_model_fs_owner *owner;int root;
    const atomic_bool *cancel;int64_t deadline;size_t entries,queued;
    EVP_MD_CTX *hash;
} walk;
static bool alive(const walk *w){
    int64_t n=now_ms();return n>=0&&n<w->deadline&&!canceled(w->cancel)&&vr_model_fs_verify_root_fd(w->owner,w->root)==VR_MODEL_FS_OK;
}
static int cmp(const void *a,const void *b){return strcmp(*(char *const*)a,*(char *const*)b);}
static void names_free(char **names,size_t n){for(size_t i=0;i<n;++i)free(names[i]);free(names);}
static bool names_read(int fd,walk *w,char ***out,size_t *count){
    *out=NULL;*count=0;
    int child=guarded(fd,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(child<0)return false;
    DIR *d=fdopendir(child);if(!d){close(child);return false;}
    char **list=NULL;size_t cap=0;bool ok=true;
    for(;;){
        if(!alive(w)){ok=false;break;}
        errno=0;struct dirent *ent=readdir(d);if(!ent){if(errno)ok=false;break;}
        if(!strcmp(ent->d_name,".")||!strcmp(ent->d_name,".."))continue;
        if(w->queued>=WALK_MAX||*count>=WALK_MAX-w->queued){ok=false;break;}
        if(*count==cap){size_t next=cap?cap*2U:16U;if(next>WALK_MAX)next=WALK_MAX;
            char **p=realloc(list,next*sizeof(*list));if(!p){ok=false;break;}list=p;cap=next;}
        if(!(list[*count]=strdup(ent->d_name))){ok=false;break;}
        ++*count;
    }
    closedir(d);if(!ok){names_free(list,*count);*count=0;return false;}
    if(*count>1U)qsort(list,*count,sizeof(*list),cmp);
    w->queued+=*count;*out=list;return true;
}
static bool hash_fields(walk *w,const char *name,const struct stat *s,bool root){
    uint64_t fields[]={(uint64_t)s->st_dev,(uint64_t)s->st_ino,(uint64_t)s->st_mode,
       (uint64_t)s->st_uid,(uint64_t)s->st_gid,(uint64_t)s->st_size,(uint64_t)s->st_nlink,
       (uint64_t)s->st_mtim.tv_sec,(uint64_t)s->st_mtim.tv_nsec,root?0U:(uint64_t)s->st_ctim.tv_sec,
       root?0U:(uint64_t)s->st_ctim.tv_nsec,(uint64_t)strlen(name)};
    return EVP_DigestUpdate(w->hash,fields,sizeof(fields))==1&&EVP_DigestUpdate(w->hash,name,strlen(name))==1;
}
static bool fingerprint(walk *w,int fd,const struct stat *s,const char *name,unsigned depth,size_t path_bytes){
    if(!alive(w)||depth>DEPTH_MAX||path_bytes>PATH_MAX_BYTES||w->entries>=WALK_MAX||!owner_type(s))return false;
    ++w->entries;if(!hash_fields(w,name,s,depth==0U))return false;
    if(S_ISDIR(s->st_mode)){
        char **names=NULL;size_t count=0;
        if(!names_read(fd,w,&names,&count))return false;
        bool ok=true;
        for(size_t i=0;i<count&&ok;++i){
            struct stat before;int child=open_child(fd,names[i],&before);
            if(child<0){ok=false;break;}
            ok=fingerprint(w,child,&before,names[i],depth+1U,path_bytes+strlen(names[i])+1U)&&
               named_identity(fd,names[i],child,&before);
            close(child);
        }
        names_free(names,count);w->queued-=count;if(!ok)return false;
    }
    struct stat after;
    return fstat(fd,&after)==0&&stamp(s,&after,depth==0U)&&alive(w);
}
static bool digest(walk *w,int fd,const struct stat *st,unsigned char out[32]){
    w->entries=0;w->queued=0;w->hash=EVP_MD_CTX_new();unsigned int n=0;
    bool ok=w->hash&&EVP_DigestInit_ex(w->hash,EVP_sha256(),NULL)==1&&
        fingerprint(w,fd,st,"",0U,0U)&&EVP_DigestFinal_ex(w->hash,out,&n)==1&&n==32U;
    EVP_MD_CTX_free(w->hash);w->hash=NULL;return ok;
}
/* After removal starts, any error is partial/uncertain and quarantine is
 * retained. No restore or recursive cleanup outside this exact candidate. */
static bool erase(walk *w,int parent,const char *leaf,int fd,const struct stat *st,unsigned depth,size_t path_bytes){
    if(!alive(w)||depth>DEPTH_MAX||path_bytes>PATH_MAX_BYTES||w->entries>=WALK_MAX||
       !owner_type(st)||!named_identity(parent,leaf,fd,st))return false;
    ++w->entries;
    if(S_ISDIR(st->st_mode)){
        char **names=NULL;size_t count=0;
        if(!names_read(fd,w,&names,&count))return false;
        bool ok=true;
        for(size_t i=0;i<count&&ok;++i){
            struct stat before;int child=open_child(fd,names[i],&before);
            if(child<0){ok=false;break;}
            ok=erase(w,fd,names[i],child,&before,depth+1U,path_bytes+strlen(names[i])+1U);close(child);
        }
        names_free(names,count);w->queued-=count;if(!ok)return false;
    }
    return alive(w)&&named_identity(parent,leaf,fd,st)&&unlinkat(parent,leaf,S_ISDIR(st->st_mode)?AT_REMOVEDIR:0)==0;
}
static bool random_name(char name[48]){
    unsigned char v[16];size_t at=0;
    while(at<sizeof(v)){ssize_t n=getrandom(v+at,sizeof(v)-at,GRND_NONBLOCK);if(n<0&&errno==EINTR)continue;if(n<=0)return false;at+=(size_t)n;}
    static const char hex[]="0123456789abcdef";
    memcpy(name,".vr-del-",8U);for(size_t i=0;i<16U;++i){name[8U+2U*i]=hex[v[i]>>4];name[9U+2U*i]=hex[v[i]&15];}
    name[40]=0;return true;
}
static int no_replace(int from,const char *name,int to,const char *dest){
#ifdef SYS_renameat2
    return (int)syscall(SYS_renameat2,from,name,to,dest,RENAME_NOREPLACE);
#else
    (void)from;(void)name;(void)to;(void)dest;errno=ENOSYS;return -1;
#endif
}
static bool close_once(int *fd){
    if(*fd<0)return true;int n=*fd;*fd=-1;return close(n)==0;
}
static bool sync_dir(int parent,const char *leaf,int pinned,const struct stat *st){
    int fd=guarded(parent,leaf,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return false;
    bool ok=named_identity(parent,leaf,pinned,st)&&named_identity(parent,leaf,fd,st)&&fsync(fd)==0;
    if(close(fd))ok=false;return ok;
}
static bool root_text(const vr_model_delete_proof *proof,bool embedding){
    if(!proof||!proof->operator_qualified||!proof->config_generation_qualified||
       !proof->root.exclusive_all_writers_and_active_model_users||!proof->approved_root||proof->approved_root[0]!='/'||
       strnlen(proof->approved_root,4097U)>4096U||!proof->root.root_leaf)return false;
    const char *expected=getenv("SUBTITLE_WHISPER_MODEL_DIR");char *selected=NULL;
    if(embedding){
        if(proof->effective_embedding_root_len>8192U||
           (!proof->effective_embedding_root&&proof->effective_embedding_root_len))return false;
        if(vr_subtitle_embedding_root_select(proof->effective_embedding_root,proof->effective_embedding_root_len,
            NULL,0,&selected)!=200||!selected){free(selected);return false;}
        expected=selected;
    }else if(!expected)expected="/models/whisper";
    bool ok=!strcmp(proof->approved_root,expected);
    free(selected);return ok;
}
static bool path_ok(vr_model_delete_retained *t,bool cleanup){
    return vr_model_fs_root_path_matches(t->owner,t->approved_root,cleanup)==VR_MODEL_FS_OK;
}
static bool release_known(vr_model_delete_retained *t){
    if(!t->owner||!path_ok(t,true))return false;
    if(!close_once(&t->fd)||!close_once(&t->q)||!close_once(&t->root))return false;
    return vr_model_fs_release(&t->owner)==VR_MODEL_FS_OK;
}
unsigned int vr_subtitle_model_delete_owned(bool embedding,bool authenticated,bool canonical_raw_target,
    bool writes_enabled,const char *name,size_t length,const vr_model_delete_proof *proof,
    int64_t deadline,const atomic_bool *cancel,vr_model_delete_retained **retained,const char **response){
    if(!response||!retained)return 500U;
    if(*retained)return 409U; /* do not overwrite exact retained evidence */
    *response=HOLD;
    if(!delete_authority())return 501U;
    if(!authenticated){*response="{\"detail\":\"Unauthorized\"}";return 401U;}
    if(!canonical_raw_target){*response="{\"detail\":\"Not Found\"}";return 404U;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    bool enabled=writes_enabled&&gate&&(!strcmp(gate,"true")||!strcmp(gate,"1"));
    const char *disabled=embedding?"{\"detail\":\"conflict: V1 embedding model deletion disabled\"}":"{\"detail\":\"conflict: V1 model deletion disabled\"}";
    if(embedding&&!enabled){*response=disabled;return 409U;}
    char selected[65];
    if(!name_valid(name,length,selected)){
        *response=embedding?"{\"detail\":\"invalid input: invalid model name (allowed: [A-Za-z0-9._-], max 64 chars)\"}":"{\"detail\":\"invalid input: invalid model name\"}";return 400U;
    }
    if(!enabled){*response=disabled;return 409U;}
    if(canceled(cancel))return 503U;
    if(!root_text(proof,embedding))return 501U;
    int64_t now=now_ms();if(now<0||now>=deadline)return 503U;
    vr_model_delete_retained *t=calloc(1,sizeof(*t));if(!t)return 500U;
    t->root=t->fd=t->q=-1;memcpy(t->selected,selected,strlen(selected)+1U);
    t->approved_root=strdup(proof->approved_root);if(!t->approved_root){free(t);return 500U;}
    bool retain=false,restore_allowed=false;
    unsigned status=501U;
    vr_model_fs_result entered=vr_model_fs_acquire(&proof->root,selected,true,deadline,cancel,&t->owner);
    if(entered!=VR_MODEL_FS_OK||!t->owner){
        if(entered==VR_MODEL_FS_BUSY){*response="{\"detail\":\"conflict: model is in use or ownership is busy\"}";status=409U;}
        retain=t->owner!=NULL||entered==VR_MODEL_FS_UNCERTAIN||entered==VR_MODEL_FS_OK;
        goto done;
    }
    if(!path_ok(t,false)||vr_model_fs_root_dup(t->owner,&t->root)!=VR_MODEL_FS_OK){retain=true;goto done;}
    now=now_ms();if(now<0){retain=true;goto done;}
    walk w={.owner=t->owner,.root=t->root,.cancel=cancel,.deadline=now+WALK_MS};
    if(deadline<w.deadline)w.deadline=deadline;
    struct stat named;
    if(fstatat(t->root,selected,&named,AT_SYMLINK_NOFOLLOW)!=0){
        if(errno==ENOENT&&alive(&w)){
            *response=embedding?"{\"deleted\":true}":"{\"detail\":\"resource not found: model not found\"}";status=embedding?200U:404U;
        }else{*response="{\"detail\":\"internal server error\"}";status=500U;retain=!alive(&w);}
        goto done;
    }
    if(!S_ISDIR(named.st_mode)){
        *response=embedding?"{\"detail\":\"invalid input: embedding model must be a real directory\"}":"{\"detail\":\"invalid input: model must be a real directory\"}";status=400U;goto done;
    }
    t->fd=open_child(t->root,selected,&t->original);
    if(t->fd<0||!stamp(&t->original,&named,false)||!digest(&w,t->fd,&t->original,t->before)||!alive(&w)||
       !named_identity(t->root,selected,t->fd,&t->original)||!path_ok(t,false)){retain=true;goto done;}
    if(!random_name(t->qname))goto done;
    if(mkdirat(t->root,t->qname,0700)!=0){retain=errno!=EEXIST;goto done;}
    t->q_created=true;retain=true;
    t->q=open_child(t->root,t->qname,&t->q_st);
    if(t->q<0||!S_ISDIR(t->q_st.st_mode)||t->q_st.st_uid!=geteuid()||(t->q_st.st_mode&0777U)!=0700U||
       !alive(&w)||!named_identity(t->root,t->qname,t->q,&t->q_st)||!named_identity(t->root,selected,t->fd,&t->original))goto done;
    if(no_replace(t->root,selected,t->q,"model")!=0)goto done; /* uncertain rename, retain */
    t->moved=true;
    if(!named_identity(t->q,"model",t->fd,&t->original)||!sync_dir(t->root,t->qname,t->q,&t->q_st)||fsync(t->root))goto done;
    restore_allowed=true;
    struct stat staged;
    if(fstat(t->fd,&staged)!=0||!stamp(&staged,&t->original,true)||
       !digest(&w,t->fd,&staged,t->after)||memcmp(t->before,t->after,32U))goto done;
    if(!alive(&w)||!path_ok(t,false))goto done;
    w.entries=0;w.queued=0;t->removing=true;restore_allowed=false;
    if(!erase(&w,t->q,"model",t->fd,&staged,0U,0U))goto done;
    if(!alive(&w)||!named_identity(t->root,t->qname,t->q,&t->q_st)||
       !sync_dir(t->root,t->qname,t->q,&t->q_st)||unlinkat(t->root,t->qname,AT_REMOVEDIR)!=0)goto done;
    t->q_created=false;t->moved=false;
    if(fsync(t->root)||!path_ok(t,false))goto done;
    retain=false;status=200U;*response="{\"deleted\":true}";
done:
    /* Only confirmed rename+durability, no destructive progress, same
     * full fingerprint/root/owner and no-replace exact restore allowed. */
    if(restore_allowed&&t->moved&&!t->removing&&t->q>=0&&t->fd>=0&&t->owner&&
       vr_model_fs_verify_root_fd(t->owner,t->root)==VR_MODEL_FS_OK&&path_ok(t,false)&&!canceled(cancel)){
        struct stat check;int64_t n=now_ms();
        walk verify={.owner=t->owner,.root=t->root,.cancel=cancel,.deadline=n>=0?n+WALK_MS:0};
        if(deadline<verify.deadline)verify.deadline=deadline;
        if(n>=0&&named_identity(t->root,t->qname,t->q,&t->q_st)&&named_identity(t->q,"model",t->fd,&t->original)&&
           fstat(t->fd,&check)==0&&stamp(&check,&t->original,true)&&digest(&verify,t->fd,&check,t->after)&&
           !memcmp(t->before,t->after,32U)&&no_replace(t->q,"model",t->root,selected)==0){
            t->moved=false;
            if(named_identity(t->root,selected,t->fd,&t->original)&&named_identity(t->root,t->qname,t->q,&t->q_st)&&
               sync_dir(t->root,t->qname,t->q,&t->q_st)&&unlinkat(t->root,t->qname,AT_REMOVEDIR)==0){
                t->q_created=false;if(!fsync(t->root)&&path_ok(t,true))retain=false;
            }
        }
    }
    retain=retain||t->q_created||t->moved;
    if(!retain&&t->owner&&!release_known(t))retain=true;
    if(retain){vr_model_fs_retain_uncertain(t->owner);*retained=t;*response=HOLD;return 501U;}
    free(t->approved_root);free(t);return status;
}
#else
unsigned int vr_subtitle_model_delete_owned(bool embedding,bool authenticated,bool canonical_raw,
    bool writes_enabled,const char *name,size_t length,const vr_model_delete_proof *proof,
    int64_t deadline,const atomic_bool *cancel,vr_model_delete_retained **retained,const char **response){
    (void)embedding;(void)authenticated;(void)canonical_raw;(void)writes_enabled;
    (void)name;(void)length;(void)proof;(void)deadline;(void)cancel;
    if(!response||!retained)return 500U;
    if(*retained)return 409U;
    *response=HOLD;(void)delete_authority();return 501U;
}
#endif
unsigned int vr_subtitle_model_delete_draft(bool embedding,bool authenticated,
    bool canonical_raw_target,bool writes_enabled,const char *name,size_t length,
    const atomic_bool *cancel,const char **response){
    (void)embedding;(void)authenticated;(void)canonical_raw_target;(void)writes_enabled;
    (void)name;(void)length;(void)cancel;
    if(!response)return 500U;*response=HOLD;return 501U;
}
