#define _GNU_SOURCE
#include "videoroll/subtitle_model_delete_draft.h"
#include "model_fs_journal_private.h"
#include "model_fs_domain_private.h"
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

/* Legacy caller-asserted proof entries remain hard-off. The separate
 * opaque managed-domain entry is the only actual private operator. */
static bool delete_authority(void){return false;}
#define HOLD "{ \"detail\":\"model deletion execution is not qualified\" }"
#if defined(VR_WITH_UNQUALIFIED_MODEL_DELETE_OPERATOR) && VR_WITH_UNQUALIFIED_MODEL_DELETE_OPERATOR == 1 && \
    defined(VR_WITH_UNQUALIFIED_MODEL_FS_OWNER) && VR_WITH_UNQUALIFIED_MODEL_FS_OWNER == 1 && \
    defined(VR_WITH_MANAGED_MODEL_DOMAIN) && VR_WITH_MANAGED_MODEL_DOMAIN == 1
struct vr_model_delete_retained {
    vr_model_fs_owner *owner;
    vr_model_fs_domain *domain;
    int root,fd,q;
    int uncertain_fd,uncertain_errno; /* exact historical close failure, never retry */
    char *approved_root;
    char selected[65],qname[48];
    struct stat original,q_st;
    unsigned char before[32],after[32];
    bool moved,removing,q_created,embedding;
};
#define WALK_MAX 100000U
#define DEPTH_MAX 32U
#define PATH_MAX_BYTES 4096U
#define WALK_MS 30000LL
static bool canceled(const atomic_bool *c){return c&&atomic_load(c);}
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0||t.tv_sec<0||
       t.tv_nsec<0||t.tv_nsec>=1000000000L||
       (uint64_t)t.tv_sec>(uint64_t)(INT64_MAX-999)/1000U)return -1;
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
static void delete_close_failure(vr_model_delete_retained *t,int fd,int err){
    if(t->uncertain_fd<0){t->uncertain_fd=fd;t->uncertain_errno=err?err:EIO;}
    vr_model_fs_retain_uncertain(t->owner);vr_model_fs_domain_retain_uncertain(t->domain);
}
static bool close_once(vr_model_delete_retained *t,int *fd){
    if(*fd<0)return true;
    int n=*fd;*fd=-1;
    if(close(n)==0)return true;
    delete_close_failure(t,n,errno);return false;
}
static int open_child(vr_model_delete_retained *t,int parent,const char *leaf,struct stat *out){
    int fd=guarded(parent,leaf,O_PATH|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return -1;
    struct stat named;
    if(fstat(fd,out)!=0||fstatat(parent,leaf,&named,AT_SYMLINK_NOFOLLOW)!=0||!stamp(out,&named,false)||!owner_type(out)){
        (void)close_once(t,&fd);errno=EPERM;return -1;
    }
    return fd;
}
static bool named_identity(vr_model_delete_retained *t,int parent,const char *leaf,int fd,const struct stat *expected){
    struct stat pinned,named;
    int check=guarded(parent,leaf,O_PATH|O_NOFOLLOW|O_CLOEXEC);
    bool ok=check>=0&&fstat(fd,&pinned)==0&&fstat(check,&named)==0&&same(&pinned,expected)&&same(&named,expected);
    return close_once(t,&check)&&ok;
}
typedef struct {
    vr_model_fs_owner *owner;vr_model_fs_domain *domain;int root;
    vr_model_delete_retained *retained;
    const char *approved_root;
    const atomic_bool *cancel;int64_t deadline;size_t entries,queued;
    EVP_MD_CTX *hash;
} walk;
static bool current_root(vr_model_fs_domain *d,const char *expected,bool embedding){
    const char *root=NULL;
    return expected&&(embedding?vr_model_fs_domain_embedding_root(d,expected,&root):vr_model_fs_domain_whisper_root(d,&root))==VR_MODEL_FS_OK&&root&&!strcmp(root,expected);
}
static bool alive(const walk *w){
    int64_t n=now_ms();
    return n>=0&&n<w->deadline&&!canceled(w->cancel)&&current_root(w->domain,w->approved_root,w->retained->embedding)&&
       vr_model_fs_verify_root_fd(w->owner,w->root)==VR_MODEL_FS_OK;
}
static int cmp(const void *a,const void *b){return strcmp(*(char *const*)a,*(char *const*)b);}
static void names_free(char **names,size_t n){for(size_t i=0;i<n;++i)free(names[i]);free(names);}
static bool names_read(int fd,walk *w,char ***out,size_t *count){
    *out=NULL;*count=0;
    int child=guarded(fd,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(child<0)return false;
    DIR *d=fdopendir(child);if(!d){(void)close_once(w->retained,&child);return false;}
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
    int scan_fd=dirfd(d);
    if(closedir(d)!=0){delete_close_failure(w->retained,scan_fd,errno);ok=false;}
    if(!ok){names_free(list,*count);*count=0;return false;}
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
            struct stat before;int child=open_child(w->retained,fd,names[i],&before);
            if(child<0){ok=false;break;}
            ok=fingerprint(w,child,&before,names[i],depth+1U,path_bytes+strlen(names[i])+1U)&&
               named_identity(w->retained,fd,names[i],child,&before);
            if(!close_once(w->retained,&child))ok=false;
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
       !owner_type(st)||!named_identity(w->retained,parent,leaf,fd,st))return false;
    ++w->entries;
    if(S_ISDIR(st->st_mode)){
        char **names=NULL;size_t count=0;
        if(!names_read(fd,w,&names,&count))return false;
        bool ok=true;
        for(size_t i=0;i<count&&ok;++i){
            struct stat before;int child=open_child(w->retained,fd,names[i],&before);
            if(child<0){ok=false;break;}
            ok=erase(w,fd,names[i],child,&before,depth+1U,path_bytes+strlen(names[i])+1U);if(!close_once(w->retained,&child))ok=false;
        }
        names_free(names,count);w->queued-=count;if(!ok)return false;
    }
    return alive(w)&&named_identity(w->retained,parent,leaf,fd,st)&&alive(w)&&
        unlinkat(parent,leaf,S_ISDIR(st->st_mode)?AT_REMOVEDIR:0)==0;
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
static bool sync_dir(vr_model_delete_retained *t,int parent,const char *leaf,int pinned,const struct stat *st){
    int fd=guarded(parent,leaf,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return false;
    bool ok=named_identity(t,parent,leaf,pinned,st)&&named_identity(t,parent,leaf,fd,st)&&fsync(fd)==0;
    return close_once(t,&fd)&&ok;
}
static bool path_ok(vr_model_delete_retained *t,bool cleanup){
    return current_root(t->domain,t->approved_root,t->embedding)&&
       vr_model_fs_root_path_matches(t->owner,t->approved_root,cleanup)==VR_MODEL_FS_OK;
}
static bool release_known(vr_model_delete_retained *t){
    if(!t->owner||!path_ok(t,true))return false;
    if(!close_once(t,&t->fd)||!close_once(t,&t->q)||!close_once(t,&t->root))return false;
    return current_root(t->domain,t->approved_root,t->embedding)&&vr_model_fs_release(&t->owner)==VR_MODEL_FS_OK;
}
static unsigned int delete_domain(vr_model_fs_domain *domain,const char *embedding_root,bool authenticated,bool canonical_raw_target,
    const char *name,size_t length,int64_t deadline,const atomic_bool *cancel,
    vr_model_delete_retained **retained,const char **response){
    if(!response||!retained)return 500U;
    if(*retained)return 409U;
    *response=HOLD;
    if(!domain)return 501U;
    if(!authenticated){*response="{\"detail\":\"Unauthorized\"}";return 401U;}
    if(!canonical_raw_target){*response="{\"detail\":\"Not Found\"}";return 404U;}
    char selected[65];
    bool embedding=embedding_root!=NULL;
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    bool enabled=gate&&(!strcmp(gate,"1")||!strcmp(gate,"true"));
    /* Rust embedding delete validates the writes gate before the name. */
    if(embedding&&!enabled){*response="{\"detail\":\"conflict: V1 embedding model deletion disabled\"}";return 409U;}
    /* Rust Whisper remove_model validates name before actual writes gate. */
    if(!name_valid(name,length,selected)){
        *response=embedding?"{\"detail\":\"invalid input: invalid model name (allowed: [A-Za-z0-9._-], max 64 chars)\"}":"{\"detail\":\"invalid input: invalid model name\"}";return 400U;
    }
    if(!enabled){
        *response="{\"detail\":\"conflict: V1 model deletion disabled\"}";return 409U;
    }
    if(!cancel||canceled(cancel))return 503U;
    const char *root=NULL;
    if((embedding?vr_model_fs_domain_embedding_root(domain,embedding_root,&root):vr_model_fs_domain_whisper_root(domain,&root))!=VR_MODEL_FS_OK)return 501U;
    int64_t now=now_ms();if(now<0||now>=deadline)return 503U;
    vr_model_delete_retained *t=calloc(1,sizeof(*t));if(!t)return 500U;
    t->domain=domain;t->embedding=embedding;t->root=t->fd=t->q=t->uncertain_fd=-1;memcpy(t->selected,selected,strlen(selected)+1U);
    t->approved_root=strdup(root);if(!t->approved_root){free(t);return 500U;}
    bool retain=false,restore_allowed=false;
    unsigned status=501U;
    const char *acquired_root=NULL;
    vr_model_fs_result entered=embedding?vr_model_fs_domain_embedding_writer_acquire(domain,embedding_root,selected,deadline,cancel,&t->owner,&acquired_root):vr_model_fs_domain_whisper_writer_acquire(domain,selected,deadline,cancel,&t->owner,&acquired_root);
    if(entered!=VR_MODEL_FS_OK||!t->owner||!acquired_root||strcmp(acquired_root,t->approved_root)){
        if(entered==VR_MODEL_FS_BUSY){*response="{\"detail\":\"conflict: model is in use or ownership is busy\"}";status=409U;}
        retain=t->owner!=NULL||entered==VR_MODEL_FS_UNCERTAIN||entered==VR_MODEL_FS_OK;
        goto done;
    }
    if(!path_ok(t,false)||vr_model_fs_root_dup(t->owner,&t->root)!=VR_MODEL_FS_OK){retain=true;goto done;}
    now=now_ms();if(now<0||now>=deadline){retain=true;goto done;}
    walk w={.owner=t->owner,.domain=t->domain,.retained=t,.approved_root=t->approved_root,
        .root=t->root,.cancel=cancel,.deadline=deadline-now<WALK_MS?deadline:now+WALK_MS};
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
    t->fd=open_child(t,t->root,selected,&t->original);
    if(t->fd<0||!stamp(&t->original,&named,false)||!digest(&w,t->fd,&t->original,t->before)||!alive(&w)||
       !named_identity(t,t->root,selected,t->fd,&t->original)||!path_ok(t,false)){retain=true;goto done;}
    if(!random_name(t->qname))goto done;
    /* Durable intent precedes creation of the quarantine namespace. A
     * failed journal acknowledgement retains the exact EX owner and no
     * orphan is inferred to be ours. */
    if(!alive(&w)||vr_model_fs_delete_journal(t->owner,VR_MODEL_DEL_INTENT,t->qname,t->fd,-1,t->before)!=VR_MODEL_FS_OK){
        retain=true;goto done;
    }
    if(!alive(&w)||mkdirat(t->root,t->qname,0700)!=0){retain=true;goto done;}
    t->q_created=true;retain=true;
    t->q=open_child(t,t->root,t->qname,&t->q_st);
    if(t->q<0||!S_ISDIR(t->q_st.st_mode)||t->q_st.st_uid!=geteuid()||(t->q_st.st_mode&0777U)!=0700U||
       !alive(&w)||!named_identity(t,t->root,t->qname,t->q,&t->q_st)||!named_identity(t,t->root,selected,t->fd,&t->original)||
       fsync(t->root)||!alive(&w)||vr_model_fs_delete_journal(t->owner,VR_MODEL_DEL_QUARANTINE,t->qname,t->fd,t->q,t->before)!=VR_MODEL_FS_OK||
       !alive(&w)||vr_model_fs_delete_journal(t->owner,VR_MODEL_DEL_MOVE_INTENT,t->qname,t->fd,t->q,t->before)!=VR_MODEL_FS_OK)goto done;
    if(!alive(&w)||no_replace(t->root,selected,t->q,"model")!=0)goto done; /* uncertain rename, retain */
    t->moved=true;
    if(!named_identity(t,t->q,"model",t->fd,&t->original)||!sync_dir(t,t->root,t->qname,t->q,&t->q_st)||fsync(t->root)||
       !alive(&w)||vr_model_fs_delete_journal(t->owner,VR_MODEL_DEL_MOVED,t->qname,t->fd,t->q,t->before)!=VR_MODEL_FS_OK)goto done;
    restore_allowed=true;
    struct stat staged;
    if(fstat(t->fd,&staged)!=0||!stamp(&staged,&t->original,true)||
       !digest(&w,t->fd,&staged,t->after)||memcmp(t->before,t->after,32U))goto done;
    if(!alive(&w)||!path_ok(t,false)||
       !alive(&w)||vr_model_fs_delete_journal(t->owner,VR_MODEL_DEL_ERASE_INTENT,t->qname,t->fd,t->q,t->before)!=VR_MODEL_FS_OK)goto done;
    w.entries=0;w.queued=0;t->removing=true;restore_allowed=false;
    if(!erase(&w,t->q,"model",t->fd,&staged,0U,0U))goto done;
    if(!alive(&w)||!named_identity(t,t->root,t->qname,t->q,&t->q_st)||
       !sync_dir(t,t->root,t->qname,t->q,&t->q_st)||!alive(&w)||unlinkat(t->root,t->qname,AT_REMOVEDIR)!=0)goto done;
    t->q_created=false;t->moved=false;
    if(fsync(t->root)||!path_ok(t,false)||
       !alive(&w)||vr_model_fs_delete_journal(t->owner,VR_MODEL_DEL_REMOVED,t->qname,t->fd,t->q,t->before)!=VR_MODEL_FS_OK)goto done;
    retain=false;status=200U;*response="{\"deleted\":true}";
done:
    /* Only confirmed rename+durability, no destructive progress, same
     * full fingerprint/root/owner and no-replace exact restore allowed. */
    if(restore_allowed&&t->moved&&!t->removing&&t->q>=0&&t->fd>=0&&t->owner&&
       vr_model_fs_verify_root_fd(t->owner,t->root)==VR_MODEL_FS_OK&&path_ok(t,false)&&!canceled(cancel)){
        struct stat check;int64_t n=now_ms();
        walk verify={.owner=t->owner,.domain=t->domain,.retained=t,.approved_root=t->approved_root,
            .root=t->root,.cancel=cancel,.deadline=n>=0&&n<deadline?(deadline-n<WALK_MS?deadline:n+WALK_MS):0};
        if(n>=0&&named_identity(t,t->root,t->qname,t->q,&t->q_st)&&named_identity(t,t->q,"model",t->fd,&t->original)&&
           fstat(t->fd,&check)==0&&stamp(&check,&t->original,true)&&digest(&verify,t->fd,&check,t->after)&&
           !memcmp(t->before,t->after,32U)&&
           alive(&verify)&&vr_model_fs_delete_journal(t->owner,VR_MODEL_DEL_RESTORE_INTENT,t->qname,t->fd,t->q,t->before)==VR_MODEL_FS_OK&&
           alive(&verify)&&no_replace(t->q,"model",t->root,selected)==0){
            t->moved=false;
            if(named_identity(t,t->root,selected,t->fd,&t->original)&&named_identity(t,t->root,t->qname,t->q,&t->q_st)&&
               sync_dir(t,t->root,t->qname,t->q,&t->q_st)&&alive(&verify)&&unlinkat(t->root,t->qname,AT_REMOVEDIR)==0){
                t->q_created=false;if(!fsync(t->root)&&path_ok(t,true)&&
                   alive(&verify)&&vr_model_fs_delete_journal(t->owner,VR_MODEL_DEL_RESTORED,t->qname,t->fd,t->q,t->before)==VR_MODEL_FS_OK)
                    retain=false;
            }
        }
    }
    retain=retain||t->q_created||t->moved||t->uncertain_fd>=0;
    if(!retain&&t->owner&&!release_known(t))retain=true;
    if(retain){
        vr_model_fs_retain_uncertain(t->owner);vr_model_fs_domain_retain_uncertain(domain);
        *retained=t;*response=HOLD;return 501U;
    }
    /* A 200 means durable terminal journal acknowledgement and known
     * release of EX followed by current receipt scope. If delivery loses
     * authority after a confirmed effect, do not retry or fake rollback. */
    if(status==200U||status==404U||status==400U){
        bool current=current_root(domain,t->approved_root,t->embedding);
        int64_t terminal=now_ms();
        if(!current||canceled(cancel)||terminal<0||terminal>=deadline){
            status=503U;*response="{\"detail\":\"model deletion acknowledgement interrupted\"}";
        }
    }
    free(t->approved_root);free(t);return status;
}
unsigned int vr_subtitle_model_delete_domain(vr_model_fs_domain *d,bool a,bool c,
    const char *name,size_t length,int64_t deadline,const atomic_bool *cancel,
    vr_model_delete_retained **retained,const char **response){
    return delete_domain(d,NULL,a,c,name,length,deadline,cancel,retained,response);
}
#ifdef VR_PRIVATE_EMBEDDING_DELETE_OPERATOR
/* Internal, separately linked entry. Only the qualified settings owner
 * can call it with the root returned by its real config transaction. */
unsigned int vr_subtitle_embedding_delete_domain(vr_model_fs_domain *d,const char *root,bool a,bool c,
    const char *name,size_t length,int64_t deadline,const atomic_bool *cancel,
    vr_model_delete_retained **retained,const char **response){
    if(!root)return 501U;
    return delete_domain(d,root,a,c,name,length,deadline,cancel,retained,response);
}
#endif
#else
unsigned int vr_subtitle_model_delete_domain(vr_model_fs_domain *d,bool a,bool c,
    const char *name,size_t length,int64_t deadline,const atomic_bool *cancel,
    vr_model_delete_retained **retained,const char **response){
    (void)d;(void)a;(void)c;(void)name;(void)length;(void)deadline;(void)cancel;
    if(!response||!retained)return 500U;
    if(*retained)return 409U;
    *response=HOLD;return 501U;
}
#endif
/* Old caller-asserted proof API never authorizes filesystem effects,
 * even in the managed domain build. Only opaque domain entry can run. */
unsigned int vr_subtitle_model_delete_owned(bool embedding,bool authenticated,bool canonical_raw,
    bool writes_enabled,const char *name,size_t length,const vr_model_delete_proof *proof,
    int64_t deadline,const atomic_bool *cancel,vr_model_delete_retained **retained,const char **response){
    (void)embedding;(void)authenticated;(void)canonical_raw;(void)writes_enabled;
    (void)name;(void)length;(void)proof;(void)deadline;(void)cancel;
    if(!response||!retained)return 500U;
    if(*retained)return 409U;
    *response=HOLD;(void)delete_authority();return 501U;
}
unsigned int vr_subtitle_model_delete_draft(bool embedding,bool authenticated,
    bool canonical_raw_target,bool writes_enabled,const char *name,size_t length,
    const atomic_bool *cancel,const char **response){
    (void)embedding;(void)authenticated;(void)canonical_raw_target;(void)writes_enabled;
    (void)name;(void)length;(void)cancel;
    if(!response)return 500U;*response=HOLD;return 501U;
}
