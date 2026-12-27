#define _GNU_SOURCE
#include "videoroll/terminal_cleanup_fs.h"
#include "videoroll/storage.h"
#include "subtitle_request.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MAX_VISITS 100000U
#define MAX_DEPTH 128U
#define SCAN_SECONDS 30

typedef struct {
    const atomic_bool *cancel;
    int64_t until;
    size_t visits;
    vr_terminal_orphans *orphans;
} orphan_scan;

static bool active(orphan_scan *scan){
    struct timespec now;
    return (!scan->cancel||!atomic_load(scan->cancel))&&
        clock_gettime(CLOCK_MONOTONIC,&now)==0&&(int64_t)now.tv_sec<scan->until;
}
static int open_child(int parent,const char *name,int flags){
    const struct open_how how={
        .flags=(uint64_t)(unsigned)(flags|O_NOFOLLOW|O_CLOEXEC),
        .resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS
    };
    return (int)syscall(SYS_openat2,parent,name,&how,sizeof(how));
}
static bool same_node(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&
        (a->st_mode&S_IFMT)==(b->st_mode&S_IFMT);
}
static bool same_directory(const struct stat *a,const struct stat *b){
    return same_node(a,b)&&a->st_mtim.tv_sec==b->st_mtim.tv_sec&&
        a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&a->st_ctim.tv_sec==b->st_ctim.tv_sec&&
        a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool walk(int fd,const char *path,unsigned depth,orphan_scan *scan){
    if(depth>MAX_DEPTH||++scan->visits>MAX_VISITS||!active(scan))return false;
    struct stat before,after;
    if(fstat(fd,&before))return false;
    size_t length=strlen(path);
    if(!vr_storage_key_valid(path,length))return false;
    if(S_ISREG(before.st_mode)){
        if(scan->orphans->count==VR_CLEANUP_KEYS)return false;
        char *key=strdup(path);
        if(!key)return false;
        scan->orphans->keys[scan->orphans->count++]=key;
        return true;
    }
    if(!S_ISDIR(before.st_mode))return false;
    int fresh=open_child(fd,".",O_RDONLY|O_DIRECTORY);
    if(fresh<0)return false;
    DIR *dir=fdopendir(fresh);
    if(!dir){close(fresh);return false;}
    bool ok=true;
    for(;;){
        errno=0;struct dirent *entry=readdir(dir);
        if(!entry){if(errno)ok=false;break;}
        if(!strcmp(entry->d_name,".")||!strcmp(entry->d_name,".."))continue;
        if(!active(scan)){ok=false;break;}
        char next[1025];
        int n=snprintf(next,sizeof(next),"%s/%s",path,entry->d_name);
        struct stat named,opened;
        if(n<0||(size_t)n>=sizeof(next)||
           fstatat(dirfd(dir),entry->d_name,&named,AT_SYMLINK_NOFOLLOW)||
           (!S_ISDIR(named.st_mode)&&!S_ISREG(named.st_mode))){ok=false;break;}
        int child=open_child(dirfd(dir),entry->d_name,S_ISDIR(named.st_mode)?O_RDONLY|O_DIRECTORY:O_PATH);
        if(child<0||fstat(child,&opened)||!same_node(&named,&opened)||
           !walk(child,next,depth+1U,scan)){
            if(child>=0)close(child);
            ok=false;break;
        }
        close(child);
    }
    if(fstat(dirfd(dir),&after)||!same_directory(&before,&after))ok=false;
    closedir(dir);
    return ok;
}
static int compare_key(const void *a,const void *b){
    return strcmp(*(char *const *)a,*(char *const *)b);
}
void vr_terminal_orphans_clear(vr_terminal_orphans *out){
    if(!out)return;
    for(size_t i=0;i<out->count;i++)free(out->keys[i]);
    memset(out,0,sizeof(*out));
}
bool vr_terminal_orphans_scan_at(int rootfd,const char *task,
                              const atomic_bool *cancel,vr_terminal_orphans *out,vr_error *e){
    if(!out||!e)return false;
    memset(out,0,sizeof(*out));vr_error_clear(e);
    char normalized[37];
    if(rootfd<0||!task||strlen(task)!=36U||
       !vr_subtitle_uuid(task,36U,normalized)||strcmp(task,normalized)){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid terminal cleanup scan arguments");return false;
    }
    struct timespec now;
    if(clock_gettime(CLOCK_MONOTONIC,&now))goto error;
    orphan_scan scan={.cancel=cancel,.until=(int64_t)now.tv_sec+SCAN_SECONDS,.orphans=out};
    struct stat root_stat;
    if(fstat(rootfd,&root_stat)||!S_ISDIR(root_stat.st_mode))goto error;
    static const char *const prefixes[]={"raw","final","sub","work","log","meta","dub"};
    bool ok=active(&scan);
    for(size_t i=0;i<sizeof(prefixes)/sizeof(prefixes[0])&&ok;i++){
        int prefix=open_child(rootfd,prefixes[i],O_RDONLY|O_DIRECTORY);
        if(prefix<0){if(errno==ENOENT)continue;ok=false;break;}
        int dir=open_child(prefix,task,O_RDONLY|O_DIRECTORY);
        int err=errno;close(prefix);
        if(dir<0){if(err==ENOENT)continue;ok=false;break;}
        char path[64];
        int n=snprintf(path,sizeof(path),"%s/%s",prefixes[i],task);
        ok=n>0&&(size_t)n<sizeof(path)&&walk(dir,path,0U,&scan);
        close(dir);
    }
    if(!ok||!active(&scan))goto error;
    qsort(out->keys,out->count,sizeof(out->keys[0]),compare_key);
    return true;
error:
    vr_terminal_orphans_clear(out);
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"terminal cleanup storage scan failed or unsafe");
    return false;
}

bool vr_terminal_orphans_scan(const char *storage_root,const char *task,
                              const atomic_bool *cancel,vr_terminal_orphans *out,vr_error *e){
    if(!out||!e)return false;
    memset(out,0,sizeof(*out));vr_error_clear(e);
    char *root=storage_root?realpath(storage_root,NULL):NULL;
    if(!root){vr_error_set(e,VR_ERROR_UNAVAILABLE,"terminal cleanup storage scan failed or unsafe");return false;}
    int fd=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    free(root);
    if(fd<0){vr_error_set(e,VR_ERROR_UNAVAILABLE,"terminal cleanup storage scan failed or unsafe");return false;}
    bool ok=vr_terminal_orphans_scan_at(fd,task,cancel,out,e);
    close(fd);return ok;
}
