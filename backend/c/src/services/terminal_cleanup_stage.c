#define _GNU_SOURCE
#include "videoroll/terminal_cleanup_stage.h"
#include "videoroll/storage.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/openat2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define STAGING ".videoroll-terminal-cleanup"
#define MAX_STAGES 20000U

static int child(int parent,const char *name,int flags){
    const struct open_how how={.flags=(uint64_t)(unsigned)(flags|O_CLOEXEC|O_NOFOLLOW),
        .resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    return (int)syscall(SYS_openat2,parent,name,&how,sizeof(how));
}
static bool same(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&
        (a->st_mode&S_IFMT)==(b->st_mode&S_IFMT);
}
static bool newer_than(const struct stat *st,int64_t cutoff){
    if(cutoff==INT64_MAX)return false;
    int64_t seconds=cutoff/1000000, micros=cutoff%1000000;
    if(micros<0){seconds--;micros+=1000000;}
    return st->st_mtim.tv_sec>seconds||
           (st->st_mtim.tv_sec==seconds&&st->st_mtim.tv_nsec>micros*1000);
}
static bool live(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static bool error(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",s);return false;}
static vr_terminal_file_result fail(vr_error *e,vr_terminal_file_result r,const char *s){
    vr_error_set(e,r==VR_TERMINAL_FILE_UNSAFE?VR_ERROR_INVALID_ARGUMENT:VR_ERROR_UNAVAILABLE,"%s",s);
    return r;
}
static bool safe_key(const char *key){
    if(!key)return false;
    size_t n=strlen(key),reserved=sizeof(STAGING)-1U;
    return vr_storage_key_valid(key,n)&&
       !(n>=reserved&&!memcmp(key,STAGING,reserved)&&(n==reserved||key[reserved]=='/'));
}
static bool private_dir(int fd){
    struct stat st;
    return fstat(fd,&st)==0&&S_ISDIR(st.st_mode)&&st.st_uid==geteuid()&&!(st.st_mode&0077);
}
static bool named_quarantine(int root,int q){
    struct stat held,named;
    return fstat(q,&held)==0&&fstatat(root,STAGING,&named,AT_SYMLINK_NOFOLLOW)==0&&
        S_ISDIR(named.st_mode)&&same(&held,&named);
}
static int quarantine(int root,bool create){
    if(create&&mkdirat(root,STAGING,0700)){
        if(errno!=EEXIST)return -1;
    }else if(create&&fsync(root))return -1;
    int fd=child(root,STAGING,O_RDONLY|O_DIRECTORY);
    if(fd>=0&&(!private_dir(fd)||!named_quarantine(root,fd))){close(fd);errno=EPERM;return -1;}
    return fd;
}
/* Return a pinned parent and the final component inside *owned. */
static int parent_of(int root,const char *key,char **owned,char **leaf){
    *owned=strdup(key);if(!*owned)return -1;
    int parent=fcntl(root,F_DUPFD_CLOEXEC,3);
    if(parent<0){free(*owned);*owned=NULL;return -1;}
    char *part=*owned,*slash;
    while((slash=strchr(part,'/'))){
        *slash=0;
        int next=child(parent,part,O_RDONLY|O_DIRECTORY);
        int saved=errno;close(parent);errno=saved;
        if(next<0){free(*owned);*owned=NULL;return -1;}
        parent=next;part=slash+1;
    }
    *leaf=part;return parent;
}
static bool write_all(int fd,const char *p,size_t n){
    while(n){
        ssize_t count=write(fd,p,n);
        if(count<0&&errno==EINTR)continue;
        if(count<=0)return false;
        p+=(size_t)count;n-=(size_t)count;
    }
    return true;
}
static bool write_origin(int stage,const char *key,const struct stat *st,const struct stat *parent){
    char value[1200];
    int n=snprintf(value,sizeof(value),"VR2\n%ju\n%ju\n%ju\n%ju\n%s",
                   (uintmax_t)st->st_dev,(uintmax_t)st->st_ino,
                   (uintmax_t)parent->st_dev,(uintmax_t)parent->st_ino,key);
    if(n<=0||(size_t)n>=sizeof(value))return false;
    int fd=openat(stage,"origin",O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0)return false;
    bool ok=write_all(fd,value,(size_t)n)&&fsync(fd)==0;
    if(close(fd))ok=false;
    return ok;
}
static bool read_number(char **cursor,uintmax_t *value){
    char *end=NULL,*p=*cursor;
    if(*p<'0'||*p>'9')return false;
    errno=0;*value=strtoumax(p,&end,10);
    if(errno||!end||*end!='\n')return false;
    *cursor=end+1;return true;
}
static bool read_origin(int stage,char key[1025],uintmax_t *device,uintmax_t *inode,
                        uintmax_t *parent_device,uintmax_t *parent_inode){
    int fd=child(stage,"origin",O_RDONLY);
    if(fd<0)return false;
    struct stat st;char value[1200];size_t n=0;
    bool ok=fstat(fd,&st)==0&&S_ISREG(st.st_mode)&&st.st_size>0&&
        (uintmax_t)st.st_size<sizeof(value)&&st.st_uid==geteuid()&&!(st.st_mode&0077);
    while(ok&&n<(size_t)st.st_size){
        ssize_t got=read(fd,value+n,(size_t)st.st_size-n);
        if(got<0&&errno==EINTR)continue;
        if(got<=0){ok=false;break;}n+=(size_t)got;
    }
    close(fd);
    if(!ok||memchr(value,0,n))return false;
    value[n]=0;
    if(strncmp(value,"VR2\n",4))return false;
    char *p=value+4;
    if(!read_number(&p,device)||!read_number(&p,inode)||
       !read_number(&p,parent_device)||!read_number(&p,parent_inode))return false;
    size_t length=strlen(p);
    if(length>1024U||!safe_key(p))return false;
    memcpy(key,p,length+1U);return true;
}
static bool move_noreplace(int from,const char *name,int to,const char *target){
    return renameat2(from,name,to,target,RENAME_NOREPLACE)==0;
}
/* Do not remove a receipt until no unrecognized entries remain. */
static bool stage_shape(int stage,bool *origin,bool *content){
    *origin=false;*content=false;
    int fresh=child(stage,".",O_RDONLY|O_DIRECTORY);
    if(fresh<0)return false;
    DIR *dir=fdopendir(fresh);
    if(!dir){close(fresh);return false;}
    bool ok=true;size_t count=0;
    for(;;){
        errno=0;struct dirent *entry=readdir(dir);
        if(!entry){if(errno)ok=false;break;}
        if(!strcmp(entry->d_name,".")||!strcmp(entry->d_name,".."))continue;
        if(++count>2U){ok=false;break;}
        if(!strcmp(entry->d_name,"origin"))*origin=true;
        else if(!strcmp(entry->d_name,"content"))*content=true;
        else{ok=false;break;}
    }
    closedir(dir);return ok;
}
static bool settle_at(int root,int q,const char *name,bool restore,vr_error *e){
    if(!named_quarantine(root,q)||!name||!*name||strchr(name,'/')||!strcmp(name,".")||!strcmp(name,".."))
        return error(e,"terminal cleanup stage name is unsafe");
    int stage=child(q,name,O_RDONLY|O_DIRECTORY);
    if(stage<0||!private_dir(stage)){if(stage>=0)close(stage);return error(e,"terminal cleanup stage is unsafe");}
    bool has_origin=false,has_content=false,ok=false;
    char key[1025];uintmax_t device=0,inode=0,parent_device=0,parent_inode=0;
    if(!stage_shape(stage,&has_origin,&has_content))goto done;
    if(has_content){
        if(!has_origin||!read_origin(stage,key,&device,&inode,&parent_device,&parent_inode))goto done;
        struct stat st;
        if(fstatat(stage,"content",&st,AT_SYMLINK_NOFOLLOW)||!S_ISREG(st.st_mode)||
           (uintmax_t)st.st_dev!=device||(uintmax_t)st.st_ino!=inode)goto done;
        if(restore){
            char *owned=NULL,*leaf=NULL;
            int parent=parent_of(root,key,&owned,&leaf);
            if(parent<0){free(owned);goto done;}
            struct stat parent_stat;
            bool original_parent=fstat(parent,&parent_stat)==0&&S_ISDIR(parent_stat.st_mode)&&
                (uintmax_t)parent_stat.st_dev==parent_device&&(uintmax_t)parent_stat.st_ino==parent_inode;
            bool moved=original_parent&&move_noreplace(stage,"content",parent,leaf);
            if(moved){
                struct stat actual;
                moved=fstatat(parent,leaf,&actual,AT_SYMLINK_NOFOLLOW)==0&&same(&st,&actual)&&
                    fsync(parent)==0&&fsync(stage)==0;
            }
            close(parent);free(owned);
            if(!moved)goto done;
        }else{
            if(unlinkat(stage,"content",0)||fsync(stage))goto done;
        }
    }
    if(has_origin&&unlinkat(stage,"origin",0))goto done;
    if(fsync(stage)||unlinkat(q,name,AT_REMOVEDIR)||fsync(q))goto done;
    ok=true;
done:
    close(stage);
    return ok?true:error(e,"terminal cleanup stage needs recovery or inspection");
}

vr_terminal_file_result vr_terminal_stage_file(int root,const char *owner,
    unsigned long long sequence,const char *key,const atomic_bool *cancel,
    vr_terminal_stage *item,uint64_t *released,vr_error *e){
    return vr_terminal_stage_before(root,owner,sequence,key,cancel,item,released,INT64_MAX,e);
}
vr_terminal_file_result vr_terminal_stage_before(int root,const char *owner,
    unsigned long long sequence,const char *key,const atomic_bool *cancel,
    vr_terminal_stage *item,uint64_t *released,int64_t updated_us,vr_error *e){
    if(!item||!released||!e)return VR_TERMINAL_FILE_ERROR;
    memset(item,0,sizeof(*item));*released=0;vr_error_clear(e);
    if(root<0||!owner||!*owner||strchr(owner,'/')||!safe_key(key))
        return fail(e,VR_TERMINAL_FILE_UNSAFE,"invalid terminal cleanup stage arguments");
    if(!live(cancel))return VR_TERMINAL_FILE_CANCELLED;
    char *owned=NULL,*leaf=NULL;
    int parent=parent_of(root,key,&owned,&leaf);
    if(parent<0)return errno==ENOENT?VR_TERMINAL_FILE_MISSING:
        fail(e,VR_TERMINAL_FILE_UNSAFE,"terminal storage parent unavailable or unsafe");
    int file=child(parent,leaf,O_PATH);
    if(file<0){
        int saved=errno;close(parent);free(owned);
        return saved==ENOENT?VR_TERMINAL_FILE_MISSING:
            fail(e,VR_TERMINAL_FILE_UNSAFE,"terminal storage file unavailable or unsafe");
    }
    struct stat held,named,parent_stat;
    vr_terminal_file_result result=VR_TERMINAL_FILE_ERROR;
    int q=-1,stage=-1;bool created=false;
    if(fstat(parent,&parent_stat)||!S_ISDIR(parent_stat.st_mode)||
       fstat(file,&held)||!S_ISREG(held.st_mode)||fstatat(parent,leaf,&named,AT_SYMLINK_NOFOLLOW)||
       !S_ISREG(named.st_mode)||!same(&held,&named)){
        result=fail(e,VR_TERMINAL_FILE_UNSAFE,"terminal storage file changed or is not regular");goto done;
    }
    /* Check the pinned inode, not an earlier path lookup. */
    if(newer_than(&named,updated_us)){
        result=VR_TERMINAL_FILE_UNSAFE;goto done;
    }
    if(!live(cancel)){result=VR_TERMINAL_FILE_CANCELLED;goto done;}
    q=quarantine(root,true);
    if(q<0){fail(e,VR_TERMINAL_FILE_ERROR,"terminal cleanup staging root unavailable");goto done;}
    int n=snprintf(item->name,sizeof(item->name),"%s-%llu",owner,sequence);
    if(n<=0||(size_t)n>=sizeof(item->name)||mkdirat(q,item->name,0700))goto done;
    created=true;
    stage=child(q,item->name,O_RDONLY|O_DIRECTORY);
    if(stage<0||!private_dir(stage)||!write_origin(stage,key,&held,&parent_stat)||fsync(stage)||fsync(q))goto done;
    if(!live(cancel)){result=VR_TERMINAL_FILE_CANCELLED;goto done;}
    if(!named_quarantine(root,q))goto done;
    if(!move_noreplace(parent,leaf,stage,"content")){
        int saved=errno;
        result=(saved==EXDEV||saved==ENOSYS||saved==EOPNOTSUPP||saved==EINVAL)
            ?VR_TERMINAL_FILE_UNSAFE:
            fail(e,VR_TERMINAL_FILE_FAILED,"terminal storage file removal failed");
        goto done;
    }
    item->moved=true;
    if(!named_quarantine(root,q)||fstatat(stage,"content",&named,AT_SYMLINK_NOFOLLOW)||
       !same(&held,&named)||fsync(parent)||fsync(stage))goto done;
    if(held.st_nlink==1&&held.st_blocks>0){
        uint64_t blocks=(uint64_t)held.st_blocks;
        *released=blocks>UINT64_MAX/512U?UINT64_MAX:blocks*512U;
    }
    result=VR_TERMINAL_FILE_REMOVED;
done:
    if(stage>=0)close(stage);
    if(created&&!item->moved){
        vr_error ignored;vr_error_clear(&ignored);
        if(!settle_at(root,q,item->name,true,&ignored))result=VR_TERMINAL_FILE_ERROR;
    }
    if(q>=0)close(q);
    close(file);close(parent);free(owned);
    if(result==VR_TERMINAL_FILE_ERROR&&e->code==VR_ERROR_NONE)
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"terminal cleanup staging failed");
    return result;
}
bool vr_terminal_stage_verify(int root,const vr_terminal_stage *item,vr_error *e){
    return vr_terminal_stage_verify_before(root,item,INT64_MAX,e);
}
bool vr_terminal_stage_verify_before(int root,const vr_terminal_stage *item,int64_t updated_us,vr_error *e){
    if(!item||!e)return false;
    if(!item->moved)return true;
    if(!item->name[0]||strchr(item->name,'/')||!strcmp(item->name,".")||!strcmp(item->name,".."))
        return error(e,"terminal cleanup stage name is unsafe");
    int q=quarantine(root,false);
    if(q<0)return error(e,"terminal cleanup staging root unavailable");
    int stage=child(q,item->name,O_RDONLY|O_DIRECTORY);
    bool ok=false,origin=false,content=false;
    char key[1025];uintmax_t device=0,inode=0,parent_device=0,parent_inode=0;
    if(stage<0||!private_dir(stage)||!stage_shape(stage,&origin,&content)||!origin||!content||
       !read_origin(stage,key,&device,&inode,&parent_device,&parent_inode))goto done;
    struct stat st;
    if(fstatat(stage,"content",&st,AT_SYMLINK_NOFOLLOW)||!S_ISREG(st.st_mode)||newer_than(&st,updated_us)||
       (uintmax_t)st.st_dev!=device||(uintmax_t)st.st_ino!=inode)goto done;
    char *owned=NULL,*leaf=NULL;
    int parent=parent_of(root,key,&owned,&leaf);
    if(parent<0){free(owned);goto done;}
    struct stat parent_stat,named;
    bool parent_ok=fstat(parent,&parent_stat)==0&&S_ISDIR(parent_stat.st_mode)&&
        (uintmax_t)parent_stat.st_dev==parent_device&&(uintmax_t)parent_stat.st_ino==parent_inode;
    errno=0;
    bool absent=fstatat(parent,leaf,&named,AT_SYMLINK_NOFOLLOW)<0&&errno==ENOENT;
    ok=parent_ok&&absent&&named_quarantine(root,q);
    close(parent);free(owned);
done:
    if(stage>=0)close(stage);
    close(q);
    return ok?true:error(e,"terminal cleanup staged path changed before commit");
}
bool vr_terminal_stage_settle(int root,vr_terminal_stage *item,bool restore,vr_error *e){
    if(!item||!e)return false;
    if(!item->moved)return true;
    int q=quarantine(root,false);
    if(q<0)return error(e,"terminal cleanup staging root unavailable");
    bool ok=settle_at(root,q,item->name,restore,e);
    close(q);if(ok)item->moved=false;
    return ok;
}
bool vr_terminal_stage_recover(int root,const atomic_bool *cancel,
    vr_terminal_stage_guard guard,void *context,vr_error *e){
    if(root<0||!e)return false;
    int q=quarantine(root,false);
    if(q<0)return errno==ENOENT?true:error(e,"terminal cleanup staging root unavailable");
    int fresh=child(q,".",O_RDONLY|O_DIRECTORY);
    if(fresh<0){close(q);return error(e,"terminal cleanup staging scan failed");}
    DIR *dir=fdopendir(fresh);
    if(!dir){close(fresh);close(q);return error(e,"terminal cleanup staging scan failed");}
    size_t count=0;bool ok=true;
    for(;;){
        errno=0;struct dirent *entry=readdir(dir);
        if(!entry){if(errno)ok=false;break;}
        if(!strcmp(entry->d_name,".")||!strcmp(entry->d_name,".."))continue;
        if(++count>MAX_STAGES||!live(cancel)||(guard&&!guard(context,e))||
           !settle_at(root,q,entry->d_name,true,e)){ok=false;break;}
    }
    closedir(dir);close(q);
    if(!ok&&e->code==VR_ERROR_NONE)error(e,"terminal cleanup staging recovery failed");
    return ok;
}
