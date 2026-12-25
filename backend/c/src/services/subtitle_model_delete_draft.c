#define _GNU_SOURCE
#include "videoroll/subtitle_model_delete_draft.h"
#include "videoroll/management.h"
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

/* No active model/producers exclusion exists in the original Rust handler.
 * A new independently qualified owner must serialize config changes,
 * local inference, worker/model users, upload/download and both deletion
 * paths across Rust/C/Python and retain an exclusive root/candidate proof.
 * No process, caller-supplied root, environment or DB access here. */
typedef enum {MD_ROOT_OK,MD_ROOT_MISSING,MD_ROOT_BUSY,MD_ROOT_IO,MD_ROOT_HELD} md_root_result;
typedef struct md_owner md_owner;
typedef struct {
    /* Success supplies owned readable O_DIRECTORY FD (fsync-capable),
     * not O_PATH. Missing requires independently pinned parent/absence. */
    md_root_result (*enter)(bool embedding,const char qualified_name[65],
        const atomic_bool *cancel,int *root_fd,md_owner **owner);
    bool (*still_owned)(md_owner *,int root_fd);
    /* Must release only the exact acquired exclusive fence and preserve
     * quarantine evidence when requested. Never remove a model or root. */
    void (*leave)(md_owner *,bool retain_evidence);
} md_operator;
static bool delete_authority(void){return false;}
static const md_operator *qualified_owner(void){return NULL;}
#define WALK_MAX 100000U
#define DEPTH_MAX 32U
#define PATH_MAX_BYTES 4096U
#define WALK_MS 30000LL
#define HOLD "{ \"detail\":\"model deletion execution is not qualified\" }"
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
    const md_operator *op;md_owner *owner;int root;
    const atomic_bool *cancel;int64_t deadline;size_t entries,queued;
    EVP_MD_CTX *hash;
} walk;
static bool alive(const walk *w){
    int64_t n=now_ms();return n>=0&&n<w->deadline&&!canceled(w->cancel)&&w->op->still_owned(w->owner,w->root);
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
unsigned int vr_subtitle_model_delete_draft(bool embedding,bool authenticated,
    bool canonical_raw_target,bool writes_enabled,const char *name,size_t length,
    const atomic_bool *cancel,const char **response){
    if(!response)return 500U;*response=HOLD;
    if(!delete_authority())return 501U;
    const md_operator *op=qualified_owner();
    if(!op||!op->enter||!op->still_owned||!op->leave)return 501U;
    if(!authenticated){*response="{\"detail\":\"Unauthorized\"}";return 401U;}
    if(!canonical_raw_target){*response="{\"detail\":\"Not Found\"}";return 404U;}
    const char *disabled=embedding?"{\"detail\":\"conflict: V1 embedding model deletion disabled\"}":"{\"detail\":\"conflict: V1 model deletion disabled\"}";
    if(embedding&&!writes_enabled){*response=disabled;return 409U;}
    char selected[65];
    if(!name_valid(name,length,selected)){
        *response=embedding?"{\"detail\":\"invalid input: invalid model name (allowed: [A-Za-z0-9._-], max 64 chars)\"}":"{\"detail\":\"invalid input: invalid model name\"}";return 400U;
    }
    if(!writes_enabled){*response=disabled;return 409U;}
    if(canceled(cancel))return 503U;
    int root=-1,fd=-1,q=-1;md_owner *owner=NULL;bool retain=false,moved=false,removing=false,q_created=false;
    struct stat root_st,original,q_st;char qname[48];unsigned status=501U;unsigned char before[32],after[32];
    md_root_result entered=op->enter(embedding,selected,cancel,&root,&owner);
    if(entered!=MD_ROOT_OK){
        /* Root absence is only an affirmative embedding receipt from a
         * qualified exact owner, not an uncertain path/access error. */
        if(entered==MD_ROOT_MISSING&&owner&&root<0&&embedding&&op->still_owned(owner,root)&&!canceled(cancel)){*response="{\"deleted\":true}";status=200U;}
        else if(entered==MD_ROOT_MISSING||entered==MD_ROOT_IO){*response="{\"detail\":\"internal server error\"}";status=500U;}
        else if(entered==MD_ROOT_BUSY){*response="{\"detail\":\"conflict: model is in use or ownership is busy\"}";status=409U;}
        retain=entered==MD_ROOT_HELD||(!owner&&root>=0);goto done;
    }
    if(root<0||!owner||!op->still_owned(owner,root)||fstat(root,&root_st)!=0||!S_ISDIR(root_st.st_mode)||!owner_type(&root_st))goto done;
    int64_t now=now_ms();if(now<0)goto done;
    walk w={.op=op,.owner=owner,.root=root,.cancel=cancel,.deadline=now+WALK_MS};
    struct stat named;
    if(fstatat(root,selected,&named,AT_SYMLINK_NOFOLLOW)!=0){
        if(errno==ENOENT&&alive(&w)){
            *response=embedding?"{\"deleted\":true}":"{\"detail\":\"resource not found: model not found\"}";status=embedding?200U:404U;
        }else{*response="{\"detail\":\"internal server error\"}";status=500U;}
        goto done;
    }
    if(!S_ISDIR(named.st_mode)){
        *response=embedding?"{\"detail\":\"invalid input: embedding model must be a real directory\"}":"{\"detail\":\"invalid input: model must be a real directory\"}";status=400U;goto done;
    }
    fd=open_child(root,selected,&original);
    if(fd<0||!stamp(&original,&named,false)||!digest(&w,fd,&original,before)||!alive(&w)||
       !named_identity(root,selected,fd,&original))goto done;
    if(!random_name(qname)||mkdirat(root,qname,0700)!=0)goto done;q_created=true;retain=true;
    q=open_child(root,qname,&q_st);
    if(q<0||!S_ISDIR(q_st.st_mode)||q_st.st_uid!=geteuid()||(q_st.st_mode&0777U)!=0700U||
       !alive(&w)||!named_identity(root,qname,q,&q_st)||!named_identity(root,selected,fd,&original))goto done;
    if(no_replace(root,selected,q,"model")!=0)goto done; /* uncertain rename retained */
    moved=true;
    struct stat staged;
    if(!named_identity(q,"model",fd,&original)||fstat(fd,&staged)!=0||!stamp(&staged,&original,true)||
       !digest(&w,fd,&staged,after)||memcmp(before,after,32U))goto done;
    if(!alive(&w)){
        /* Only before first removal; if cancellation/owner loss makes
         * identity uncertain, do not restore. A later exact recovery may. */
        goto done;
    }
    w.entries=0;w.queued=0;removing=true;
    if(!erase(&w,q,"model",fd,&staged,0U,0U))goto done;
    if(!alive(&w)||!named_identity(root,qname,q,&q_st)||unlinkat(root,qname,AT_REMOVEDIR)!=0||fsync(root)!=0)goto done;
    retain=false;q_created=false;moved=false;status=200U;*response="{\"deleted\":true}";
done:
    /* Before first removal, best-effort no-replace restore only if full
     * identity/fingerprint and exclusive owner still hold. Never restore
     * after destructive progress or replace a newly created destination. */
    if(moved&&!removing&&q>=0&&fd>=0&&owner&&op->still_owned(owner,root)&&!canceled(cancel)){
        struct stat staged;int64_t t=now_ms();
        walk verify={.op=op,.owner=owner,.root=root,.cancel=cancel,.deadline=t>=0?t+WALK_MS:0};
        if(t>=0&&named_identity(root,qname,q,&q_st)&&named_identity(q,"model",fd,&original)&&
           fstat(fd,&staged)==0&&stamp(&staged,&original,true)&&digest(&verify,fd,&staged,after)&&
           !memcmp(before,after,32U)&&no_replace(q,"model",root,selected)==0&&
           named_identity(root,selected,fd,&original)&&named_identity(root,qname,q,&q_st)&&
           unlinkat(root,qname,AT_REMOVEDIR)==0&&fsync(root)==0){retain=false;q_created=false;moved=false;}
    }
    /* Even an empty stage is left on uncertain creation or rename. */
    retain=retain||q_created||moved;
    if(fd>=0)close(fd);if(q>=0)close(q);
    if(owner)op->leave(owner,retain);
    if(root>=0)close(root);
    return status;
}
