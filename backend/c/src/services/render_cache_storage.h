#ifndef VR_RENDER_CACHE_STORAGE_H
#define VR_RENDER_CACHE_STORAGE_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* Private namespace per uid. A job directory's lock travels with fd 7 to
 * FFmpeg, so even an orphaned encoder keeps its reservation until exit. */
typedef struct { int root; char name[64]; } vr_cache_lease;

static uint64_t cache_global_bytes(void) {
    const char *s=getenv("VIDEOROLL_V2_ASS_CACHE_GLOBAL_MIB");
    if (!s||!*s||strspn(s,"0123456789")!=strlen(s)) return UINT64_C(2048)<<20;
    errno=0;
    uint64_t n=strtoull(s,NULL,10);
    return errno||n>(UINT64_MAX>>20)?UINT64_C(2048)<<20:n<<20;
}

static int cache_namespace(void) {
    const char *base=getenv("VIDEOROLL_V2_ASS_CACHE_DIR");
    if (!base||!*base) base="/tmp";
    if (*base!='/'||(mkdir(base,0700)&&errno!=EEXIST)) return -1;
    const int flags=O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW;
    int parent=open(base,flags);
    if (parent<0) return -1;
    char name[64];
    snprintf(name,sizeof(name),"videoroll-ass-v1-%ju",(uintmax_t)geteuid());
    int root=mkdirat(parent,name,0700)&&errno!=EEXIST?-1:openat(parent,name,flags);
    close(parent);
    struct stat st;
    if (root<0) return -1;
    if (fstat(root,&st)||st.st_uid!=geteuid()||(st.st_mode&0077)) {
        close(root);return -1;
    }
    return root;
}

/* Consumes fd. Never follow links or recursively remove directories. */
static bool cache_discard(int root,const char *name,int fd) {
    DIR *dir=fdopendir(fd);
    if (!dir) {close(fd);return false;}
    struct dirent *entry;
    while ((entry=readdir(dir))) {
        if (strcmp(entry->d_name,".")&&strcmp(entry->d_name,".."))
            (void)unlinkat(fd,entry->d_name,0);
    }
    bool removed=unlinkat(root,name,AT_REMOVEDIR)==0;
    closedir(dir);
    return removed;
}

static bool cache_scan(int root,uint64_t *reserved) {
    int fd=openat(root,".",O_RDONLY|O_CLOEXEC|O_DIRECTORY);
    if (fd<0) return false;
    DIR *dir=fdopendir(fd);
    if (!dir) {close(fd);return false;}
    bool okay=false;
    for (;;) {
        errno=0;
        struct dirent *entry=readdir(dir);
        if (!entry) {okay=!errno;break;}
        const char *name=entry->d_name;
        if (strncmp(name,"job-",4)) continue;
        size_t n=strspn(name+4,"0123456789");
        if (!n||name[4+n]!='-'||strlen(name+5+n)!=16||strspn(name+5+n,"0123456789abcdef")!=16) continue;
        uint64_t bytes=strtoull(name+4,NULL,10);
        if (errno||!bytes) break;
        int job=openat(root,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if (job<0) break;
        if (!flock(job,LOCK_EX|LOCK_NB)) {
            if (!cache_discard(root,name,job)) break;
        } else {
            int cause=errno;
            close(job);
            if (cause!=EWOULDBLOCK||bytes>UINT64_MAX-*reserved) break;
            *reserved+=bytes;
        }
    }
    closedir(dir);
    return okay;
}

static int cache_acquire(vr_cache_lease *lease,uint64_t budget,uint32_t width,uint32_t height,
                         size_t batch,size_t states,const char **reason) {
    *reason="cache directory unavailable";
    int root=cache_namespace(),job=-1;
    if (root<0) return -1;
    if (flock(root,LOCK_EX)) {close(root);return -1;}
    uint64_t reserved=0,limit=cache_global_bytes(),nonce;
    struct statvfs fs;
    if (!cache_scan(root,&reserved)||fstatvfs(root,&fs)||!fs.f_frsize) goto done;
    /* PNG upper estimate (including blank), concat files, block rounding
     * and directory entries, in addition to retained texture bytes. */
    __uint128_t png=(__uint128_t)width*height*5+65536;
    __uint128_t need=budget+png*(batch+1)+((__uint128_t)states+batch+8)*(fs.f_frsize+256);
    if (reserved>limit||need>limit-reserved) {*reason="global cache budget exhausted";goto done;}
    if (need+reserved>(__uint128_t)fs.f_bavail*fs.f_frsize) {*reason="insufficient cache disk space";goto done;}
    if (getrandom(&nonce,sizeof(nonce),0)!=(ssize_t)sizeof(nonce)) goto done;
    snprintf(lease->name,sizeof(lease->name),"job-%" PRIu64 "-%016" PRIx64,(uint64_t)need,nonce);
    if (mkdirat(root,lease->name,0700)) goto done;
    job=openat(root,lease->name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (job<0||flock(job,LOCK_EX|LOCK_NB)) {
        if (job>=0) close(job);
        job=-1;
        (void)unlinkat(root,lease->name,AT_REMOVEDIR);
    } else {
        lease->root=root;
        *reason="event cache build failed";
    }
done:
    (void)flock(root,LOCK_UN);
    if (job<0) close(root);
    return job;
}

static void cache_release(vr_cache_lease *lease,int job) {
    if (!flock(lease->root,LOCK_EX)) (void)cache_discard(lease->root,lease->name,job);
    else close(job);
    close(lease->root);
}
#endif
