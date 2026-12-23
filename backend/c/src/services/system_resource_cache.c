#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_cache.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_CAP 8U
#define KEY_CAP 4096U
#define FULL_TTL 3000U
#define NVIDIA_TTL 10000U
typedef struct {bool present;char text[KEY_CAP+1U];} key;
struct vr_resource_cache_job {
    atomic_uint refs;
    atomic_int state;
    atomic_bool cancelled;
    int64_t deadline;
    key device;
    vr_resource_snapshot_token value;
};
struct vr_resource_cache {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t thread;
    bool stopping,exited;
    unsigned int capacity,count;
    vr_resource_cache_job *queue[MAX_CAP],*active;
    vr_resource_cache_clock clock;
    vr_resource_cache_nvidia_fixture nvidia;
    vr_resource_cache_snapshot_fixture snapshot;
    void *arg;
    bool full_valid,nvidia_valid;
    int64_t full_at,nvidia_at;
    key full_key;
    vr_resource_snapshot_token full_value;
    vr_resource_nvidia_token nvidia_value;
};
static bool fresh(int64_t now,int64_t stamp,uint64_t ttl){
    return now>=0&&stamp>=0&&now>=stamp&&((uint64_t)now-(uint64_t)stamp)<ttl;
}
static bool same_key(const key *a,const key *b){return a->present==b->present&&(!a->present||!strcmp(a->text,b->text));}
static bool set_key(key *out,const char *s){
    *out=(key){0};if(!s)return true;
    size_t n=strnlen(s,KEY_CAP+1U);if(n>KEY_CAP)return false;
    out->present=true;memcpy(out->text,s,n+1U);return true;
}
static void unref(vr_resource_cache_job *job){
    if(job&&atomic_fetch_sub_explicit(&job->refs,1U,memory_order_acq_rel)==1U)free(job);
}
static vr_resource_cache_state state(vr_resource_cache_job *job){
    return (vr_resource_cache_state)atomic_load_explicit(&job->state,memory_order_acquire);
}
static void abandon(vr_resource_cache_job *job,vr_resource_cache_state why){
    if(!job)return;
    int expected=VR_RESOURCE_PENDING;
    if(atomic_compare_exchange_strong_explicit(&job->state,&expected,(int)why,memory_order_acq_rel,memory_order_acquire))
        atomic_store_explicit(&job->cancelled,true,memory_order_release);
}
static vr_resource_cache_state expire(vr_resource_cache_job *job,int64_t now){
    if(now<0||now>=job->deadline)abandon(job,VR_RESOURCE_TIMEOUT);
    return state(job);
}
/* Worker writes value before release CAS. A concurrent cancellation wins
 * or completion wins; only successful completion may publish full cache. */
static bool succeed(vr_resource_cache_job *job,vr_resource_snapshot_token value){
    job->value=value;
    int expected=VR_RESOURCE_PENDING;
    return atomic_compare_exchange_strong_explicit(&job->state,&expected,VR_RESOURCE_OK,memory_order_release,memory_order_acquire);
}
static void failed(vr_resource_cache_job *job){
    int expected=VR_RESOURCE_PENDING;
    (void)atomic_compare_exchange_strong_explicit(&job->state,&expected,VR_RESOURCE_FAILED,memory_order_release,memory_order_acquire);
}
/* Called under manager lock. Remove abandoned queued waiters without
 * freeing handles retained by callers. Actual active fixture keeps slot. */
static void prune(vr_resource_cache *c,int64_t now){
    unsigned int next=0;
    for(unsigned int i=0;i<c->count;++i){
        vr_resource_cache_job *job=c->queue[i];
        if(expire(job,now)==VR_RESOURCE_PENDING)c->queue[next++]=job;
        else unref(job);
    }
    for(unsigned int i=next;i<c->count;++i)c->queue[i]=NULL;
    c->count=next;
}
static vr_resource_cache_job *pop(vr_resource_cache *c){
    vr_resource_cache_job *job=c->queue[0];
    for(unsigned int i=1;i<c->count;++i)c->queue[i-1U]=c->queue[i];
    c->queue[--c->count]=NULL;return job;
}
/* One worker owns cache sequencing, matching Rust's one awaited Mutex.
 * No coalescing across distinct earlier FIFO keys; recheck cache at head.
 * Callbacks occur without manager lock; handles/manager remain alive. */
static void process(vr_resource_cache *c,vr_resource_cache_job *job){
    int64_t now=c->clock(c->arg);
    if(expire(job,now)!=VR_RESOURCE_PENDING)return;
    if(c->full_valid&&same_key(&c->full_key,&job->device)&&fresh(now,c->full_at,FULL_TTL)){
        (void)succeed(job,c->full_value);return;
    }
    vr_resource_nvidia_token nv;
    if(c->nvidia_valid&&fresh(now,c->nvidia_at,NVIDIA_TTL))nv=c->nvidia_value;
    else{
        bool okay=c->nvidia(c->arg,&job->cancelled,&nv);
        now=c->clock(c->arg);
        if(expire(job,now)!=VR_RESOURCE_PENDING)return;
        if(!okay){failed(job);return;}
        /* A real NVIDIA query failure is represented by cached null, not
         * a fabricated zero. Abandoned callback result is never cached. */
        c->nvidia_valid=true;c->nvidia_at=now;c->nvidia_value=nv;
    }
    if(expire(job,c->clock(c->arg))!=VR_RESOURCE_PENDING)return;
    uint64_t token=0;
    bool okay=c->snapshot(c->arg,job->device.present?job->device.text:NULL,&job->cancelled,nv,&token);
    now=c->clock(c->arg);
    if(expire(job,now)!=VR_RESOURCE_PENDING)return;
    if(!okay){failed(job);return;}
    vr_resource_snapshot_token value={token,nv};
    if(succeed(job,value)){
        c->full_valid=true;c->full_at=now;c->full_key=job->device;c->full_value=value;
    }
}
static void *run(void *arg){
    vr_resource_cache *c=arg;
    pthread_mutex_lock(&c->lock);
    for(;;){
        prune(c,c->clock(c->arg));
        if(c->stopping){
            for(unsigned int i=0;i<c->count;++i){abandon(c->queue[i],VR_RESOURCE_STOPPED);unref(c->queue[i]);c->queue[i]=NULL;}
            c->count=0;c->exited=true;pthread_cond_broadcast(&c->wake);pthread_mutex_unlock(&c->lock);return NULL;
        }
        if(!c->count){pthread_cond_wait(&c->wake,&c->lock);continue;}
        vr_resource_cache_job *job=pop(c);c->active=job;
        pthread_mutex_unlock(&c->lock);
        process(c,job);
        pthread_mutex_lock(&c->lock);
        c->active=NULL;unref(job);
        pthread_cond_broadcast(&c->wake);
    }
}
vr_resource_cache *vr_resource_cache_create(unsigned int capacity,vr_resource_cache_clock clock,
    vr_resource_cache_nvidia_fixture nvidia,vr_resource_cache_snapshot_fixture snapshot,void *arg){
    if(!capacity||capacity>MAX_CAP||!clock||!nvidia||!snapshot)return NULL;
    vr_resource_cache *c=calloc(1,sizeof(*c));if(!c)return NULL;
    if(pthread_mutex_init(&c->lock,NULL)){free(c);return NULL;}
    pthread_condattr_t attr;int rc=pthread_condattr_init(&attr);
    if(rc){pthread_mutex_destroy(&c->lock);free(c);return NULL;}
    rc=pthread_condattr_setclock(&attr,CLOCK_MONOTONIC);
    if(!rc)rc=pthread_cond_init(&c->wake,&attr);
    pthread_condattr_destroy(&attr);
    if(rc){pthread_mutex_destroy(&c->lock);free(c);return NULL;}
    c->capacity=capacity;c->clock=clock;c->nvidia=nvidia;c->snapshot=snapshot;c->arg=arg;
    if(pthread_create(&c->thread,NULL,run,c)){pthread_cond_destroy(&c->wake);pthread_mutex_destroy(&c->lock);free(c);return NULL;}
    return c;
}
vr_resource_cache_job *vr_resource_cache_submit(vr_resource_cache *c,const char *device,uint32_t timeout,
    vr_resource_cache_state *immediate){
    if(immediate)*immediate=VR_RESOURCE_FAILED;
    if(!c||!timeout||timeout>10000U)return NULL;
    int64_t now=c->clock(c->arg);
    if(now<0||now>INT64_MAX-(int64_t)timeout)return NULL;
    key k;if(!set_key(&k,device))return NULL;
    pthread_mutex_lock(&c->lock);
    prune(c,now);
    if(c->stopping||c->count+(c->active?1U:0U)>=c->capacity){
        if(immediate)*immediate=c->stopping?VR_RESOURCE_STOPPED:VR_RESOURCE_BUSY;
        pthread_mutex_unlock(&c->lock);return NULL;
    }
    vr_resource_cache_job *job=calloc(1,sizeof(*job));
    if(!job){pthread_mutex_unlock(&c->lock);return NULL;}
    atomic_init(&job->refs,2U);atomic_init(&job->state,VR_RESOURCE_PENDING);atomic_init(&job->cancelled,false);
    job->deadline=now+(int64_t)timeout;job->device=k;
    c->queue[c->count++]=job;
    pthread_cond_signal(&c->wake);
    pthread_mutex_unlock(&c->lock);
    if(immediate)*immediate=VR_RESOURCE_PENDING;
    return job;
}
vr_resource_cache_state vr_resource_cache_poll(vr_resource_cache_job *job,int64_t now,vr_resource_snapshot_token *out){
    if(!job)return VR_RESOURCE_FAILED;
    vr_resource_cache_state r=expire(job,now);
    if(r==VR_RESOURCE_OK&&out)*out=job->value;
    return r;
}
void vr_resource_cache_cancel(vr_resource_cache_job *job){abandon(job,VR_RESOURCE_CANCELLED);}
void vr_resource_cache_job_free(vr_resource_cache_job *job){if(job){vr_resource_cache_cancel(job);unref(job);}}
void vr_resource_cache_stop(vr_resource_cache *c){
    if(!c)return;
    pthread_mutex_lock(&c->lock);
    c->stopping=true;abandon(c->active,VR_RESOURCE_STOPPED);
    for(unsigned int i=0;i<c->count;++i)abandon(c->queue[i],VR_RESOURCE_STOPPED);
    pthread_cond_broadcast(&c->wake);pthread_mutex_unlock(&c->lock);
}
bool vr_resource_cache_wait_stopped(vr_resource_cache *c,uint32_t timeout){
    if(!c||timeout>10000U)return false;
    struct timespec until;
    if(clock_gettime(CLOCK_MONOTONIC,&until))return false;
    until.tv_sec+=(time_t)(timeout/1000U);until.tv_nsec+=(long)(timeout%1000U)*1000000L;
    if(until.tv_nsec>=1000000000L){++until.tv_sec;until.tv_nsec-=1000000000L;}
    pthread_mutex_lock(&c->lock);
    if(!c->stopping){pthread_mutex_unlock(&c->lock);return false;}
    int rc=0;while(!c->exited&&!rc)rc=pthread_cond_timedwait(&c->wake,&c->lock,&until);
    bool done=c->exited;pthread_mutex_unlock(&c->lock);return done;
}
bool vr_resource_cache_destroy(vr_resource_cache *c){
    if(!c)return false;
    pthread_mutex_lock(&c->lock);bool done=c->stopping&&c->exited;pthread_mutex_unlock(&c->lock);
    if(!done)return false;
    if(pthread_join(c->thread,NULL))return false;
    pthread_cond_destroy(&c->wake);pthread_mutex_destroy(&c->lock);free(c);return true;
}
