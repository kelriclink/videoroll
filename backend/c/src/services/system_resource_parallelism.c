#define _GNU_SOURCE
#include "videoroll/system_resource_parallelism.h"
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define PATH_CAP 4096U
#define PART_CAP 64U
#define NAME_CAP 255U
#define SELF_CAP (64U*1024U)
#define MOUNT_CAP (512U*1024U)
#define FILE_CAP 4096U
#define MOUNT_COUNT_CAP 8U
#define MOUNT_FIELDS_CAP 256U
typedef struct {const unsigned char *p;size_t n;} span;
typedef struct {unsigned char *p;size_t n;} blob;
typedef struct {size_t count;char names[PART_CAP][NAME_CAP+1U];} path_parts;
typedef struct {int fds[PART_CAP+1U];size_t count;} chain;
typedef enum {GROUP_NONE=0,GROUP_V1,GROUP_V2} group_kind;

static blob read_fixed(int dir,const char *name,size_t cap){
    blob b={0};if(dir<0)return b;
    int fd=openat(dir,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return b;
    struct stat st;if(fstat(fd,&st)||!S_ISREG(st.st_mode)){close(fd);return b;}
    b.p=malloc(cap+1U);if(!b.p){close(fd);return b;}
    while(b.n<=cap){
        ssize_t got=read(fd,b.p+b.n,cap+1U-b.n);
        if(got<0&&errno==EINTR)continue;
        if(got<0){free(b.p);b=(blob){0};break;}
        if(!got)break;
        b.n+=(size_t)got;
        if(b.n>cap){free(b.p);b=(blob){0};break;}
    }
    close(fd);if(b.p)b.p[b.n]=0;return b;
}
static bool next_line(span *s,span *out,bool strip_cr){
    if(!s->n)return false;
    const unsigned char *nl=memchr(s->p,'\n',s->n);
    size_t n=nl?(size_t)(nl-s->p):s->n;
    *out=(span){s->p,n};
    if(strip_cr&&nl&&n&&out->p[n-1U]=='\r')--out->n;
    size_t used=n+(nl?1U:0U);s->p+=used;s->n-=used;return true;
}
static bool utf8(span s){
    if(!s.p||s.n>INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)s.n;){UChar32 cp;U8_NEXT(s.p,i,(int32_t)s.n,cp);if(cp<0)return false;}
    return true;
}
static span trim(span s){
    int32_t a=0,b=(int32_t)s.n;
    while(a<b){int32_t i=a;UChar32 cp;U8_NEXT(s.p,i,b,cp);if(cp<0||!u_isUWhiteSpace(cp))break;a=i;}
    while(a<b){int32_t i=b;UChar32 cp;U8_PREV(s.p,a,i,cp);if(cp<0||!u_isUWhiteSpace(cp))break;b=i;}
    return (span){s.p+a,(size_t)(b-a)};
}
static bool equals(span s,const char *text){size_t n=strlen(text);return s.n==n&&!memcmp(s.p,text,n);}
static bool uint_value(span s,uint64_t *out){
    size_t i=s.n&&s.p[0]=='+'?1U:0U;if(i==s.n)return false;
    uint64_t n=0;
    for(;i<s.n;++i){unsigned char c=s.p[i];if(c<'0'||c>'9')return false;uint64_t d=(uint64_t)(c-'0');
        if(n>(UINT64_MAX-d)/10U)return false;
        n=n*10U+d;
    }
    *out=n;return true;
}
static bool cpu_controller(span s){
    if(!utf8(s))return false;
    while(1){
        const unsigned char *comma=memchr(s.p,',',s.n);
        size_t n=comma?(size_t)(comma-s.p):s.n;
        if(equals((span){s.p,n},"cpu"))return true;
        if(!comma)return false;
        s.p+=n+1U;s.n-=n+1U;
    }
}
static bool parts(span s,path_parts *out){
    *out=(path_parts){0};
    if(!s.n||s.n>PATH_CAP||s.p[0]!='/')return false;
    ++s.p;--s.n;
    while(s.n){
        const unsigned char *slash=memchr(s.p,'/',s.n);size_t n=slash?(size_t)(slash-s.p):s.n;
        if(n){
            if(n>NAME_CAP||out->count>=PART_CAP||equals((span){s.p,n},".")||equals((span){s.p,n},".."))return false;
            /* Kernel paths with escaped whitespace/control bytes are not
             * decoded by original std; conservative no ambiguous path. */
            for(size_t i=0;i<n;++i)if(s.p[i]<=0x20U||s.p[i]==0x7fU||s.p[i]=='\\')return false;
            memcpy(out->names[out->count],s.p,n);out->names[out->count++][n]=0;
        }
        if(!slash)break;
        s.p+=n+1U;s.n-=n+1U;
    }
    return true;
}
static group_kind membership(int proc,path_parts *group){
    blob b=read_fixed(proc,"cgroup",SELF_CAP);if(!b.p)return GROUP_NONE;
    span s={b.p,b.n},l;group_kind kind=GROUP_NONE;path_parts selected={0};
    while(next_line(&s,&l,false)){
        const unsigned char *a=memchr(l.p,':',l.n);if(!a)continue;
        size_t left=l.n-(size_t)(a-l.p)-1U;
        const unsigned char *z=memchr(a+1,':',left);if(!z)continue;
        span controllers={a+1,(size_t)(z-a-1)};
        group_kind k=!controllers.n?GROUP_V2:cpu_controller(controllers)?GROUP_V1:GROUP_NONE;
        if(k==GROUP_NONE||(kind!=GROUP_NONE&&k==GROUP_V2))continue;
        span path={z+1,left-controllers.n-1U};
        path_parts candidate;
        if(!parts(path,&candidate)){kind=GROUP_NONE;continue;}
        selected=candidate;kind=k;
    }
    free(b.p);*group=selected;return kind;
}
static void close_chain(chain *c){while(c->count)close(c->fds[--c->count]);}
static bool open_chain(int root,const path_parts *p,size_t skip,chain *out){
    *out=(chain){0};if(root<0||skip>p->count)return false;
    int fd=fcntl(root,F_DUPFD_CLOEXEC,3);
    if(fd<0)return false;
    struct stat st;if(fstat(fd,&st)||!S_ISDIR(st.st_mode)){close(fd);return false;}
    out->fds[out->count++]=fd;
    for(size_t i=skip;i<p->count;++i){
        fd=openat(fd,p->names[i],O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if(fd<0){close_chain(out);return false;}
        out->fds[out->count++]=fd;
    }
    return true;
}
static uint64_t minimum(uint64_t a,uint64_t b){return a<b?a:b;}
static uint64_t quota_v2(int root,const path_parts *group){
    chain c;if(!open_chain(root,group,0,&c))return UINT64_MAX;
    struct stat st;
    if(fstatat(c.fds[c.count-1U],"cgroup.controllers",&st,AT_SYMLINK_NOFOLLOW)||S_ISLNK(st.st_mode)){
        close_chain(&c);return UINT64_MAX;
    }
    uint64_t quota=UINT64_MAX;
    for(size_t i=c.count;i>0;--i){
        blob b=read_fixed(c.fds[i-1U],"cpu.max",FILE_CAP);
        if(!b.p)continue;
        span input={b.p,b.n},l;
        if(!utf8(input)){free(b.p);continue;}
        /* Original v2 parses first line split literal space, early ends
         * hierarchy traversal if either token absent. */
        if(!next_line(&input,&l,true)){free(b.p);break;}
        const unsigned char *space=memchr(l.p,' ',l.n);
        if(!space){free(b.p);break;}
        span limit={l.p,(size_t)(space-l.p)},period={space+1,l.n-limit.n-1U};
        const unsigned char *second=memchr(period.p,' ',period.n);
        if(second)period.n=(size_t)(second-period.p);
        uint64_t q,p;
        if(uint_value(limit,&q)&&uint_value(period,&p)&&p>0)quota=minimum(quota,q/p);
        free(b.p);
    }
    close_chain(&c);return quota;
}
static bool read_number(int dir,const char *name,uint64_t *out){
    blob b=read_fixed(dir,name,FILE_CAP);if(!b.p)return false;
    span s={b.p,b.n};bool okay=utf8(s)&&uint_value(trim(s),out);free(b.p);return okay;
}
static bool v1_chain(int root,const path_parts *group,size_t skip,uint64_t *quota){
    chain c;if(!open_chain(root,group,skip,&c))return false;
    *quota=UINT64_MAX;
    for(size_t i=c.count;i>0;--i){
        uint64_t q,p;int fd=c.fds[i-1U];
        if(read_number(fd,"cpu.cfs_quota_us",&q)&&read_number(fd,"cpu.cfs_period_us",&p)&&p>0)*quota=minimum(*quota,q/p);
    }
    close_chain(&c);return true;
}
static bool begins(const path_parts *group,const path_parts *prefix){
    if(prefix->count>group->count)return false;
    for(size_t i=0;i<prefix->count;++i)if(strcmp(group->names[i],prefix->names[i]))return false;
    return true;
}
static int approved_fd(span path,const vr_resource_parallelism_mount *approved,size_t count){
    for(size_t i=0;approved&&i<count;++i)if(approved[i].mount_path&&equals(path,approved[i].mount_path))
        return approved[i].directory_fd;
    return -1;
}
static uint64_t mountinfo_v1(int proc,const path_parts *group,const vr_resource_parallelism_mount *approved,size_t count){
    blob b=read_fixed(proc,"mountinfo",MOUNT_CAP);if(!b.p)return UINT64_MAX;
    span input={b.p,b.n},l;uint64_t quota=UINT64_MAX;
    while(next_line(&input,&l,true)){
        if(!utf8(l))break;
        l=trim(l);
        span fields[MOUNT_FIELDS_CAP];size_t n=0;
        for(;;){
            if(n>=MOUNT_FIELDS_CAP){n=0;break;}
            const unsigned char *space=memchr(l.p,' ',l.n);size_t len=space?(size_t)(space-l.p):l.n;
            fields[n++]=(span){l.p,len};
            if(!space)break;
            l.p+=len+1U;l.n-=len+1U;
        }
        if(n<8U)break;
        if(!equals(fields[n-3U],"cgroup")||!cpu_controller(fields[n-1U]))continue;
        path_parts prefix;
        if(!parts(fields[3],&prefix))break;
        if(!begins(group,&prefix))continue;
        /* Match first original qualifying mount. Do not chase an arbitrary
         * mountinfo path into host namespace; only approved supplied FD. */
        int fd=approved_fd(fields[4],approved,count);
        if(fd>=0)(void)v1_chain(fd,group,prefix.count,&quota);
        break;
    }
    free(b.p);return quota;
}
uint64_t vr_resource_parallelism_quota(int proc,int cg,const vr_resource_parallelism_mount *approved,size_t count){
    if(count>MOUNT_COUNT_CAP)return UINT64_MAX;
    path_parts p;group_kind kind=membership(proc,&p);
    if(kind==GROUP_V2)return quota_v2(cg,&p);
    if(kind!=GROUP_V1)return UINT64_MAX;
    static const char *mounts[]={"cpu","cpu,cpuacct"};
    for(size_t i=0;i<2U;++i){
        if(cg<0)break;
        int fd=openat(cg,mounts[i],O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if(fd<0)continue;
        uint64_t quota;bool found=v1_chain(fd,&p,0,&quota);close(fd);
        if(found)return quota;
    }
    return mountinfo_v1(proc,&p,approved,count);
}
uint64_t vr_resource_parallelism_combine(bool affinity_ok,uint64_t affinity_count,int64_t online,uint64_t quota){
    if(!quota)quota=1U;
    if(affinity_ok&&affinity_count)return minimum(affinity_count,quota);
    return online>0?minimum((uint64_t)online,quota):0U;
}
uint64_t vr_resource_parallelism_estimate(int proc,int cg,const vr_resource_parallelism_mount *approved,size_t count){
    uint64_t quota=vr_resource_parallelism_quota(proc,cg,approved,count);
    /* Original current Linux std uses fixed cpu_set_t, not dynamic masks;
     * fallback sysconf when affinity unavailable/empty. */
    cpu_set_t set;CPU_ZERO(&set);
    bool affinity_ok=sched_getaffinity(0,sizeof(set),&set)==0;
    int cpus=affinity_ok?CPU_COUNT(&set):0;
    long online=cpus>0?0:sysconf(_SC_NPROCESSORS_ONLN);
    return vr_resource_parallelism_combine(affinity_ok,cpus>0?(uint64_t)cpus:0U,(int64_t)online,quota);
}
