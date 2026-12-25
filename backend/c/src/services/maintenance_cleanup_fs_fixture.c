#define _GNU_SOURCE
#include "videoroll/maintenance_cleanup_fixture.h"
#include "videoroll/storage.h"
#include "subtitle_request.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/stat.h>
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
struct vr_cleanup_fixture_fs {
    int fd,quarantine;uint64_t mount;struct stat identity,quarantine_identity;
    char root[80],marker[80];unsigned sequence;
};
struct vr_cleanup_fixture_stage {
    vr_cleanup_fixture_fs *fs;int parent,fd;char *name;char staged[32];
    struct stat identity;unsigned char digest[32];uint64_t allocated;bool exact;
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
static bool same_inode(const struct stat *a,const struct stat *b){return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode;}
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
static bool root_exact(const vr_cleanup_fixture_fs *fs){
    if(!fs||!private_namespace())return false;
    struct stat a,b;int named=open(fs->root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    bool ok=named>=0&&fstat(named,&a)==0&&same_inode(&a,&fs->identity)&&
        fstat(fs->fd,&b)==0&&same_inode(&b,&a)&&same_mount(named,fs->mount)&&
        fstat(fs->quarantine,&b)==0&&same_inode(&b,&fs->quarantine_identity)&&
        fstatat(fs->fd,".quarantine",&a,AT_SYMLINK_NOFOLLOW)==0&&same_inode(&a,&b)&&
        same_mount(fs->quarantine,fs->mount);
    if(named>=0)close(named);return ok;
}
bool vr_cleanup_fixture_fs_create(vr_cleanup_fixture_fs **out,const char **root,vr_error *e){
    if(!out||!root)return false;*out=NULL;*root=NULL;
    if(geteuid()!=0||!private_namespace())return refused(e,"synthetic cleanup requires owned isolated namespaces");
    vr_cleanup_fixture_fs *f=calloc(1,sizeof(*f));if(!f)return false;f->fd=f->quarantine=-1;
    (void)snprintf(f->root,sizeof(f->root),"/tmp/vr-b91-cleanup-XXXXXXXX");
    if(!mkdtemp(f->root))goto done;
    f->fd=open(f->root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(f->fd<0||fstat(f->fd,&f->identity)!=0||f->identity.st_uid!=0||
       (f->identity.st_mode&0777)!=0700||!mount_id(f->fd,&f->mount)||
       mkdirat(f->fd,".quarantine",0700)!=0)goto done;
    f->quarantine=openat(f->fd,".quarantine",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(f->quarantine<0||fstat(f->quarantine,&f->quarantine_identity)!=0||
       !root_exact(f))goto done;
    (void)snprintf(f->marker,sizeof(f->marker),"%s",f->root);
    *out=f;*root=f->root;return true;
done:
    /* Never delete an uncertain/partial root; retained for fixture review. */
    if(f->quarantine>=0)close(f->quarantine);if(f->fd>=0)close(f->fd);free(f);
    return refused(e,"unable to establish exact synthetic cleanup root");
}
const char *vr_cleanup_fixture_fs_marker(const vr_cleanup_fixture_fs *f){return root_exact(f)?f->marker:NULL;}
void vr_cleanup_fixture_fs_close(vr_cleanup_fixture_fs **fp){
    if(!fp||!*fp)return;vr_cleanup_fixture_fs *f=*fp;*fp=NULL;
    close(f->quarantine);close(f->fd);free(f);
}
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
void vr_cleanup_fixture_stage_hold(vr_cleanup_fixture_stage **sp){
    if(!sp||!*sp)return;vr_cleanup_fixture_stage *s=*sp;*sp=NULL;
    if(s->fd>=0)close(s->fd);if(s->parent>=0)close(s->parent);free(s->name);free(s);
}
bool vr_cleanup_fixture_stage_key(vr_cleanup_fixture_fs *f,const char *key,const atomic_bool *cancel,vr_cleanup_fixture_stage **out,vr_error *e){
    if(!out)return false;*out=NULL;
    if(!root_exact(f)||!key||strlen(key)>1024U||!vr_storage_key_valid(key,strlen(key))||
       !strncmp(key,".quarantine",11U)||(cancel&&atomic_load(cancel)))return refused(e,"invalid synthetic staging key");
    vr_cleanup_fixture_stage *s=calloc(1,sizeof(*s));char *copy=strdup(key);
    if(!s||!copy){free(s);free(copy);return false;}
    s->fs=f;s->fd=-1;s->parent=openat(f->fd,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    char *cursor=copy,*slash;
    while(s->parent>=0&&(slash=strchr(cursor,'/'))!=NULL){
        *slash=0;struct stat st;int next=child_open(s->parent,cursor,f->mount,&st);
        close(s->parent);s->parent=next;if(next>=0&&!S_ISDIR(st.st_mode)){close(next);s->parent=-1;}
        cursor=slash+1;
    }
    if(s->parent>=0){s->name=strdup(cursor);if(s->name)s->fd=child_open(s->parent,s->name,f->mount,&s->identity);}
    free(copy);
    if(s->fd<0||!fingerprint(s,cancel,s->digest,&s->allocated)||!root_exact(f)||
       !named_same(s->parent,s->name,&s->identity,f->mount)||(cancel&&atomic_load(cancel))||f->sequence==UINT_MAX)goto reject;
    (void)snprintf(s->staged,sizeof(s->staged),"object-%u",++f->sequence);
    if(rename_noreplace(s->parent,s->name,f->quarantine,s->staged)!=0)goto reject;
    /* Once rename succeeded, never forget evidence on a later failure. */
    *out=s;unsigned char actual[32];uint64_t bytes=0;
    s->exact=named_same(f->quarantine,s->staged,&s->identity,f->mount)&&
        fingerprint(s,cancel,actual,&bytes)&&bytes==s->allocated&&!memcmp(actual,s->digest,sizeof(actual));
    if(!s->exact)return refused(e,"synthetic quarantine identity uncertain; retained");
    return true;
reject:
    vr_cleanup_fixture_stage_hold(&s);return refused(e,"synthetic staging refused before rename");
}
static bool staged_exact(vr_cleanup_fixture_stage *s){
    unsigned char actual[32];uint64_t bytes=0;
    return s&&s->exact&&root_exact(s->fs)&&named_same(s->fs->quarantine,s->staged,&s->identity,s->fs->mount)&&
       fingerprint(s,NULL,actual,&bytes)&&bytes==s->allocated&&!memcmp(actual,s->digest,sizeof(actual));
}
bool vr_cleanup_fixture_restore(vr_cleanup_fixture_stage **sp,vr_error *e){
    if(!sp||!staged_exact(*sp))return refused(e,"synthetic rollback cannot prove quarantine identity");
    vr_cleanup_fixture_stage *s=*sp;
    if(rename_noreplace(s->fs->quarantine,s->staged,s->parent,s->name)!=0||
       !named_same(s->parent,s->name,&s->identity,s->fs->mount))return refused(e,"synthetic rollback retained without overwrite");
    vr_cleanup_fixture_stage_hold(sp);return true;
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
    if(!sp||!staged_exact(*sp))return refused(e,"synthetic finalization cannot prove quarantine identity");
    vr_cleanup_fixture_stage *s=*sp;size_t count=0;
    if(!remove_owned(s->fs->quarantine,s->staged,s->fs->mount,0U,&count))
        return refused(e,"synthetic quarantine finalization incomplete; retained evidence");
    *released=s->allocated;vr_cleanup_fixture_stage_hold(sp);return true;
}
