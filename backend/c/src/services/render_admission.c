#define _GNU_SOURCE
#include "render_admission.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

enum { RENDER_SLOTS=3, ASR_SLOTS=2, RENDER_MIB=1100, ASR_MIB=4400 };

static int directory_at(int parent, const char *name, bool create) {
    if (create && mkdirat(parent,name,0777)<0 && errno!=EEXIST) return -1;
    return openat(parent,name,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
}

static int lock_at(int dir, const char *name, bool create, bool exclusive) {
    int fd=openat(dir,name,O_RDWR|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|
        (create?O_CREAT:0)|(exclusive?O_EXCL:0),0666);
    if (fd<0) return -1;
    struct stat meta;
    int cause=0;
    if (fstat(fd,&meta)<0) cause=errno;
    else if (!S_ISREG(meta.st_mode) || meta.st_nlink!=1) cause=EINVAL;
    if (cause) {close(fd);errno=cause;return -1;}
    return fd;
}

/* 1 acquired, 0 contended, -1 failed. */
static int try_lock(int fd) {
    int result;
    do {result=flock(fd,LOCK_EX|LOCK_NB);} while (result<0&&errno==EINTR);
    return result==0?1:errno==EWOULDBLOCK?0:-1;
}

/* Rust and C hold the queue selector while opening or removing tickets.
 * Live tickets are protected for their entire lifetime by a separate lock. */
static int scan_tickets(int dir, char first[256], bool remove_abandoned) {
    first[0]='\0';
    int copy=directory_at(dir,".",false);
    if (copy<0) return -1;
    DIR *entries=fdopendir(copy);
    if (!entries) {int cause=errno;close(copy);errno=cause;return -1;}
    int cause=0;
    for (;;) {
        errno=0;
        struct dirent *entry=readdir(entries);
        if (!entry) {cause=errno;break;}
        const char *name=entry->d_name;
        size_t n=strlen(name);
        if (n<8U||n>=256U||strcmp(name+n-7U,".ticket")) continue;
        int fd=lock_at(dir,name,false,false);
        if (fd<0) {if (errno==ENOENT) continue;cause=errno;break;}
        int state=try_lock(fd);
        if (state<0) cause=errno;
        else if (state==1 && remove_abandoned) (void)unlinkat(dir,name,0);
        else if (state==0 && (!first[0]||strcmp(name,first)<0)) memcpy(first,name,n+1U);
        close(fd);
        if (cause) break;
    }
    closedir(entries);
    if (cause) {errno=cause;return -1;}
    return first[0]?1:0;
}

static int has_waiters(int base, const char *name) {
    int dir=directory_at(base,name,false);
    if (dir<0) return errno==ENOENT?0:-1;
    char first[256];
    int result=scan_tickets(dir,first,false),cause=errno;
    close(dir);errno=cause;
    return result;
}

static unsigned reservation(int fd, unsigned fallback) {
    char value[65];
    ssize_t n=pread(fd,value,sizeof(value)-1U,0);
    if (n<=0) return fallback;
    value[n]='\0';
    char *end;
    errno=0;
    unsigned long amount=strtoul(value,&end,10);
    if (errno||end==value||amount==0||amount>65536U||strspn(end," \r\t\n")!=strlen(end)) return fallback;
    return (unsigned)amount;
}

static bool reserve(int fd,unsigned mib) {
    char amount[32];
    size_t size=(size_t)snprintf(amount,sizeof amount,"%u\n",mib);
    if (ftruncate(fd,0)<0) return false;
    ssize_t n;
    do {n=pwrite(fd,amount,size,0);} while (n<0&&errno==EINTR);
    if (n==(ssize_t)(size)) return true;
    if (n>=0) errno=EIO;
    return false;
}

static int inspect_lanes(int dir, uintmax_t device, const char *name, unsigned slots,
    unsigned fallback, unsigned eligible, unsigned *busy, unsigned *reserved, int *available) {
    char path[96];
    *busy=0;
    for (unsigned i=0;i<slots;++i) {
        if (i) snprintf(path,sizeof(path),"drm-%ju-%s.slot-%u.lock",device,name,i);
        else snprintf(path,sizeof(path),"drm-%ju-%s.lock",device,name);
        int fd=lock_at(dir,path,true,false);
        if (fd<0) return -1;
        int state=try_lock(fd),cause=errno;
        if (state==0) {++*busy;*reserved+=reservation(fd,fallback);}
        if (state==1 && i<eligible && *available<0) *available=fd;
        else close(fd);
        if (state<0) {errno=cause;return -1;}
    }
    return 0;
}

bool vr_render_memory_sample(const char *value,size_t length,struct timespec modified,
    struct timespec now,uint64_t *total,uint64_t *used) {
    double seconds=difftime(now.tv_sec,modified.tv_sec);
    if (seconds<0 || (seconds==0 && now.tv_nsec<modified.tv_nsec) ||
        seconds>5 || (seconds==5 && now.tv_nsec>modified.tv_nsec)) return false;
    /* scanf unsigned conversions accept negative and overflowing counters. */
    const char *ws=" \r\n\t\v\f";
    uint64_t fields[2]={0};
    size_t pos=0;
    for (unsigned i=0;i<2;++i) {
        while (pos<length && value[pos] && strchr(ws,value[pos])) ++pos;
        if (pos<length && value[pos]=='+') ++pos;
        if (pos==length || value[pos]<'0' || value[pos]>'9') return false;
        while (pos<length && value[pos]>='0' && value[pos]<='9') {
            unsigned digit=(unsigned)(value[pos++]-'0');
            if (fields[i]>(UINT64_MAX-digit)/10U) return false;
            fields[i]=fields[i]*10U+digit;
        }
        if (pos<length && (!value[pos] || !strchr(ws,value[pos]))) return false;
    }
    while (pos<length && value[pos] && strchr(ws,value[pos])) ++pos;
    if (pos!=length || !fields[0] || fields[1]>fields[0]) return false;
    *total=fields[0];*used=fields[1];return true;
}

static bool read_memory_sample(const char *pci,uint64_t *total,uint64_t *used) {
    char path[4096],value[128];
    const char *root=getenv("GPU_MEMORY_SAMPLE_DIR");
    if(!root||!*root)root="/run/videoroll-gpu-memory";
    if (root[0]!='/' || snprintf(path,sizeof(path),"%s/%s",root,pci)>=(int)sizeof(path)) return false;
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (fd<0) return false;
    struct stat meta;
    struct timespec now;
    ssize_t n=-1;
    if (fstat(fd,&meta)==0&&S_ISREG(meta.st_mode)&&meta.st_uid==0&&!(meta.st_mode&0022)&&
        meta.st_size>0&&(uintmax_t)meta.st_size<sizeof(value)&&clock_gettime(CLOCK_REALTIME,&now)==0)
        n=read(fd,value,sizeof(value));
    close(fd);
    return n>0 && n==meta.st_size && vr_render_memory_sample(value,(size_t)n,meta.st_mtim,now,total,used);
}

static bool read_i915_memory(const char *sys,uint64_t *total,uint64_t *used) {
    char path[128];
    snprintf(path,sizeof(path),"%s/drm",sys);
    DIR *dir=opendir(path);
    if (!dir) return false;
    bool found=false;
    for (struct dirent *entry;(entry=readdir(dir));) {
        const char *name=entry->d_name;
        if (strncmp(name,"card",4)||!name[4]||strlen(name)>16U||strspn(name+4,"0123456789")!=strlen(name+4)) continue;
        snprintf(path,sizeof(path),"/sys/kernel/debug/dri/%s/i915_gem_objects",name+4);
        found=true;
        break;
    }
    closedir(dir);
    if (!found) return false;
    FILE *file=fopen(path,"re");
    if (!file) return false;
    char line[512];
    uint64_t pages=0,bytes=0;
    bool local=false,have_usage=false;
    while (fgets(line,sizeof(line),file)) {
        if (!strncmp(line,"local0:",7)) {local=true;continue;}
        if (!local) continue;
        if (line[0]!=' '&&line[0]!='\t') break;
        if (sscanf(line," size: %" SCNu64,&pages)==1) continue;
        if (sscanf(line," usage: %" SCNu64,&bytes)==1) have_usage=true;
    }
    fclose(file);
    long page=sysconf(_SC_PAGESIZE);
    if (page<=0||!pages||pages>UINT64_MAX/(uint64_t)page||!have_usage) return false;
    *total=pages*(uint64_t)page;*used=bytes;
    return bytes<=*total;
}

static bool memory_available(dev_t device,unsigned reserved,unsigned candidate,bool asr) {
    const uint64_t mib=UINT64_C(1024)*1024U;
    char sys[80],path[96],driver[256];
    snprintf(sys,sizeof(sys),"/sys/dev/char/%u:%u/device",major(device),minor(device));
    snprintf(path,sizeof(path),"%s/driver",sys);
    ssize_t n=readlink(path,driver,sizeof(driver)-1U);
    if (n<=0||n>=(ssize_t)(sizeof(driver)-1U)) return true;
    driver[n]='\0';
    const char *name=strrchr(driver,'/');
    if (strcmp(name?name+1:driver,"i915")) return true;
    uint64_t total,used;
    char *canonical=realpath(sys,NULL);
    const char *pci=canonical?strrchr(canonical,'/'):NULL;
    bool known=pci&&read_memory_sample(pci+1,&total,&used);
    free(canonical);
    if (!known) known=read_i915_memory(sys,&total,&used);
    return !known||(total-used>=(asr?512U:1024U)*mib && total>=(896U+reserved+candidate+256U)*mib);
}

static int admit(bool asr,unsigned candidate,const char *root, dev_t device, const char *ticket_id,
    double estimate_seconds, unsigned capacity, vr_storage_digest_guard guard,
    void *context, vr_error *error) {
    int root_fd=-1,base=-1,queue=-1,selector=-1,budget=-1,ticket=-1,lane=-1,result=-1;
    char render_queue[96],asr_queue[96],asr_demand[96],budget_name[96],ticket_name[96]={0};
    bool ticket_created=false;
    uintmax_t identity=(uintmax_t)device;
    snprintf(render_queue,sizeof(render_queue),"drm-%ju-render-queue",identity);
    snprintf(asr_queue,sizeof(asr_queue),"drm-%ju-asr-queue",identity);
    snprintf(asr_demand,sizeof(asr_demand),"drm-%ju-asr-demand",identity);
    snprintf(budget_name,sizeof(budget_name),"drm-%ju-admission.lock",identity);
    capacity=capacity<1U?1U:capacity>RENDER_SLOTS?RENDER_SLOTS:capacity;
    if ((root_fd=open(root,O_RDONLY|O_DIRECTORY|O_CLOEXEC))<0||
        (base=directory_at(root_fd,".hardware-admission-v1",true))<0||
        (queue=directory_at(base,asr?asr_queue:render_queue,true))<0||
        (selector=lock_at(queue,"selector.lock",true,false))<0||
        (budget=lock_at(base,budget_name,true,false))<0) goto io_failure;
    for (;;) {
        if (guard&&!guard(context,error)) goto done;
        /* ASR tickets and reservations use the same per-device selector.
         * Render has its own queue selector and also takes the budget lock. */
        int state=try_lock(asr?budget:selector);
        if (state<0) goto io_failure;
        if (state==1) {
            if (ticket<0) {
                struct timespec now;
                if (clock_gettime(CLOCK_REALTIME,&now)<0) goto io_failure;
                int64_t score=(int64_t)now.tv_sec*1000+now.tv_nsec/1000000+
                    (int64_t)(fmin(fmax(estimate_seconds,0.0),1200.0)*1000.0);
                snprintf(ticket_name,sizeof(ticket_name),"%020" PRId64 "-%.36s.ticket",score,ticket_id);
                ticket=lock_at(queue,ticket_name,true,true);
                if (ticket<0) goto io_failure;
                ticket_created=true;
                state=try_lock(ticket);
                if (state!=1) {if (!state) errno=EWOULDBLOCK;goto io_failure;}
            }
            char first[256];
            if (scan_tickets(queue,first,true)<0) goto io_failure;
            if (!strcmp(first,ticket_name)) {
                state=asr?1:try_lock(budget);
                if (state<0) goto io_failure;
                if (state==1) {
                    unsigned other,active,reserved=0;
                    if (inspect_lanes(base,identity,asr?"render":"asr",asr?RENDER_SLOTS:ASR_SLOTS,
                        asr?RENDER_MIB:ASR_MIB,0,&other,&reserved,&lane)<0) goto io_failure;
                    unsigned allowed=other>=2U?0U:other==1U?1U:capacity;
                    int queued=has_waiters(base,asr?render_queue:asr_queue);
                    int demand=asr?0:has_waiters(base,asr_demand);
                    if (queued<0||demand<0) goto io_failure;
                    if ((queued||demand)&&allowed>1U) allowed=1U;
                    if (allowed && inspect_lanes(base,identity,asr?"asr":"render",asr?ASR_SLOTS:RENDER_SLOTS,
                        asr?ASR_MIB:RENDER_MIB,allowed,&active,&reserved,&lane)<0) goto io_failure;
                    if (lane>=0 && active<allowed && memory_available(device,reserved,candidate,asr)) {
                        if (!reserve(lane,candidate)) goto io_failure;
                        result=lane;lane=-1;goto done;
                    }
                    if (lane>=0) {close(lane);lane=-1;}
                    if (!asr && flock(budget,LOCK_UN)<0) goto io_failure;
                }
            }
            if (flock(asr?budget:selector,LOCK_UN)<0) goto io_failure;
        }
        const struct timespec interval={.tv_nsec=250000000};
        (void)nanosleep(&interval,NULL);
    }
io_failure:
    vr_error_set_io(error,VR_ERROR_INTERNAL,errno,asr?"ASR device admission failed":"VAAPI device admission failed");
done:
    if (ticket_created) (void)unlinkat(queue,ticket_name,0);
    int fds[]={lane,ticket,budget,selector,queue,base,root_fd};
    for (size_t i=0;i<sizeof(fds)/sizeof(*fds);++i) if (fds[i]>=0) close(fds[i]);
    return result;
}

int vr_render_admit_vaapi(const char *root, dev_t device, const char *ticket_id,
    double estimate_seconds, unsigned capacity, vr_storage_digest_guard guard,
    void *context, vr_error *error) {
    return admit(false,RENDER_MIB,root,device,ticket_id,estimate_seconds,capacity,guard,context,error);
}

int vr_render_admit_asr(const char *root, dev_t device, const char *ticket_id,
    bool int8, vr_storage_digest_guard guard, void *context, vr_error *error) {
    return admit(true,int8?2400U:ASR_MIB,root,device,ticket_id,0,ASR_SLOTS,guard,context,error);
}
