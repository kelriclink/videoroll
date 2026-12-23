#define _POSIX_C_SOURCE 200809L
#include "videoroll/egress_resolver_stage.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DNS_CAPACITY_MAX 16U
#define EGRESS_DEADLINE_LIMIT_MS 60000LL

struct vr_egress_resolver_job {
    atomic_uint refs;
    atomic_int abandon;
    atomic_bool done;
    vr_egress_target target;
    int64_t deadline_ms;
    vr_egress_resolve_state result;
    vr_egress_rejection rejection;
    struct sockaddr_storage selected;
    vr_egress_resolver_pool *pool;
    unsigned int slot;
};
struct vr_egress_resolver_pool {
    pthread_mutex_t lock;
    pthread_cond_t drained;
    unsigned int capacity;
    unsigned int active;
    bool stopping;
    vr_egress_resolver_fixture resolve;
    void *argument;
    vr_egress_resolver_job *jobs[DNS_CAPACITY_MAX];
};

int64_t vr_egress_resolver_now_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC,&t)!=0) return -1;
    return (int64_t)t.tv_sec*1000LL+t.tv_nsec/1000000LL;
}
static void unref(vr_egress_resolver_job *job) {
    if(job&&atomic_fetch_sub_explicit(&job->refs,1U,memory_order_acq_rel)==1U)free(job);
}
static void abandon(vr_egress_resolver_job *job,vr_egress_resolve_state reason) {
    if(!job)return;
    int expected=VR_EGRESS_RESOLVE_PENDING;
    (void)atomic_compare_exchange_strong_explicit(&job->abandon,&expected,(int)reason,
                                                memory_order_acq_rel,memory_order_acquire);
}
static vr_egress_resolve_state check_deadline(vr_egress_resolver_job *job) {
    int64_t now=vr_egress_resolver_now_ms();
    if(now<0||now>=job->deadline_ms)abandon(job,VR_EGRESS_RESOLVE_TIMEOUT);
    return (vr_egress_resolve_state)atomic_load_explicit(&job->abandon,memory_order_acquire);
}
static vr_egress_resolver_job *job_new(const vr_egress_target *target,int64_t deadline) {
    vr_egress_resolver_job *job=calloc(1,sizeof(*job));
    if(!job)return NULL;
    atomic_init(&job->refs,1U);atomic_init(&job->abandon,VR_EGRESS_RESOLVE_PENDING);
    atomic_init(&job->done,false);job->target=*target;job->deadline_ms=deadline;
    return job;
}
static void *worker(void *opaque) {
    vr_egress_resolver_job *job=opaque;
    vr_egress_resolver_pool *pool=job->pool;
    struct sockaddr_storage addresses[VR_EGRESS_ADDRESS_LIMIT]={0};
    size_t count=0U;
    vr_egress_resolve_state reason=check_deadline(job);
    if(reason==VR_EGRESS_RESOLVE_PENDING) {
        bool ok=pool->resolve(job->target.host,job->target.port,addresses,
                              VR_EGRESS_ADDRESS_LIMIT,&count,pool->argument);
        /* Caller may have gone away while the fixture was blocked. Never
         * publish late addresses nor release this slot until it returns. */
        reason=check_deadline(job);
        if(reason==VR_EGRESS_RESOLVE_PENDING) {
            if(!ok){
                job->result=VR_EGRESS_RESOLVE_DENIED;
                job->rejection=(vr_egress_rejection){403U,"egress DNS resolution failed"};
            }else if(vr_egress_validate_answers(&job->target,addresses,count,&job->selected,&job->rejection))
                job->result=VR_EGRESS_RESOLVE_OK;
            else job->result=VR_EGRESS_RESOLVE_DENIED;
        }
    }
    if(reason!=VR_EGRESS_RESOLVE_PENDING)job->result=reason;
    atomic_store_explicit(&job->done,true,memory_order_release);
    /* The pool's pointer is borrowed only while the actual worker owns its
     * slot. Under lock, retire pointer and count; after unlock never touch
     * pool/callback argument again. A drained pool may now be destroyed. */
    pthread_mutex_lock(&pool->lock);
    pool->jobs[job->slot]=NULL;
    unref(job); /* all worker-owned lifetime ends before reporting idle */
    --pool->active;
    pthread_cond_broadcast(&pool->drained);
    pthread_mutex_unlock(&pool->lock);
    return NULL;
}

vr_egress_resolver_pool *vr_egress_resolver_pool_create(unsigned int capacity,
    vr_egress_resolver_fixture fixture,void *argument) {
    if(!capacity||capacity>DNS_CAPACITY_MAX||!fixture)return NULL;
    vr_egress_resolver_pool *pool=calloc(1,sizeof(*pool));
    if(!pool)return NULL;
    if(pthread_mutex_init(&pool->lock,NULL)!=0){free(pool);return NULL;}
    pthread_condattr_t attr;
    int rc=pthread_condattr_init(&attr);
    if(rc!=0){pthread_mutex_destroy(&pool->lock);free(pool);return NULL;}
    rc=pthread_condattr_setclock(&attr,CLOCK_MONOTONIC);
    if(!rc)rc=pthread_cond_init(&pool->drained,&attr);
    pthread_condattr_destroy(&attr);
    if(rc!=0){pthread_mutex_destroy(&pool->lock);free(pool);return NULL;}
    pool->capacity=capacity;pool->resolve=fixture;pool->argument=argument;
    return pool;
}
static bool candidate(const vr_egress_target *target,vr_egress_target *checked) {
    if(!target)return false;
    size_t n=strnlen(target->canonical_url,sizeof(target->canonical_url));
    vr_egress_rejection error;
    if(n==sizeof(target->canonical_url)||
       !vr_egress_target_candidate(target->canonical_url,n,checked,&error)||
       checked->port!=target->port||checked->https!=target->https||checked->literal!=target->literal||
       strnlen(target->host,sizeof(target->host))==sizeof(target->host)||strcmp(target->host,checked->host))return false;
    if(checked->literal){
        struct sockaddr_storage verified;
        if(!vr_egress_validate_answers(checked,&target->address,1U,&verified,&error))return false;
    }
    return true;
}
vr_egress_resolve_state vr_egress_resolver_submit(vr_egress_resolver_pool *pool,
    const vr_egress_target *target,int64_t deadline,vr_egress_resolver_job **result) {
    if(result)*result=NULL;
    if(!pool||!result)return VR_EGRESS_RESOLVE_FAILED;
    int64_t now=vr_egress_resolver_now_ms();
    if(now<0||deadline<=now)return VR_EGRESS_RESOLVE_TIMEOUT;
    if(deadline-now>EGRESS_DEADLINE_LIMIT_MS)return VR_EGRESS_RESOLVE_DENIED;
    vr_egress_target checked;
    if(!candidate(target,&checked))return VR_EGRESS_RESOLVE_DENIED;
    pthread_mutex_lock(&pool->lock);
    if(pool->stopping){pthread_mutex_unlock(&pool->lock);return VR_EGRESS_RESOLVE_STOPPING;}
    now=vr_egress_resolver_now_ms();
    if(now<0||now>=deadline){pthread_mutex_unlock(&pool->lock);return VR_EGRESS_RESOLVE_TIMEOUT;}
    if(!checked.literal&&pool->active>=pool->capacity){
        pthread_mutex_unlock(&pool->lock);return VR_EGRESS_RESOLVE_BUSY;
    }
    vr_egress_resolver_job *job=job_new(&checked,deadline);
    if(!job){pthread_mutex_unlock(&pool->lock);return VR_EGRESS_RESOLVE_FAILED;}
    if(checked.literal){
        /* Verified literal needs no blocking DNS. No pool/session pointer
         * retained in finished result. A later dial gate must revalidate. */
        job->selected=checked.address;job->result=VR_EGRESS_RESOLVE_OK;
        atomic_store_explicit(&job->done,true,memory_order_release);
        *result=job;pthread_mutex_unlock(&pool->lock);return VR_EGRESS_RESOLVE_OK;
    }
    unsigned int slot=0U;
    while(slot<pool->capacity&&pool->jobs[slot])++slot;
    if(slot==pool->capacity){pthread_mutex_unlock(&pool->lock);unref(job);return VR_EGRESS_RESOLVE_FAILED;}
    job->pool=pool;job->slot=slot;
    pool->jobs[slot]=job;++pool->active;
    atomic_fetch_add_explicit(&job->refs,1U,memory_order_relaxed); /* worker reference */
    pthread_attr_t attr;pthread_t thread;
    int rc=pthread_attr_init(&attr);
    if(!rc){
        rc=pthread_attr_setdetachstate(&attr,PTHREAD_CREATE_DETACHED);
        if(!rc)rc=pthread_create(&thread,&attr,worker,job);
        pthread_attr_destroy(&attr);
    }
    if(rc){
        pool->jobs[slot]=NULL;--pool->active;
        pthread_cond_broadcast(&pool->drained);
        pthread_mutex_unlock(&pool->lock);
        unref(job);unref(job);
        return VR_EGRESS_RESOLVE_FAILED;
    }
    *result=job;
    pthread_mutex_unlock(&pool->lock);
    return VR_EGRESS_RESOLVE_PENDING;
}
vr_egress_resolve_state vr_egress_resolver_poll(vr_egress_resolver_job *job,
    struct sockaddr_storage *selected,vr_egress_rejection *error) {
    if(selected)memset(selected,0,sizeof(*selected));
    if(error)*error=(vr_egress_rejection){0U,NULL};
    if(!job||!selected)return VR_EGRESS_RESOLVE_FAILED;
    vr_egress_resolve_state reason=check_deadline(job);
    if(reason!=VR_EGRESS_RESOLVE_PENDING)return reason;
    if(!atomic_load_explicit(&job->done,memory_order_acquire))return VR_EGRESS_RESOLVE_PENDING;
    /* Recheck cancellation/deadline after acquiring immutable result. */
    reason=check_deadline(job);
    if(reason!=VR_EGRESS_RESOLVE_PENDING)return reason;
    if(job->result==VR_EGRESS_RESOLVE_OK)*selected=job->selected;
    if(error)*error=job->rejection;
    return job->result;
}
void vr_egress_resolver_cancel(vr_egress_resolver_job *job){abandon(job,VR_EGRESS_RESOLVE_CANCELLED);}
void vr_egress_resolver_job_release(vr_egress_resolver_job *job){
    vr_egress_resolver_cancel(job);unref(job);
}
unsigned int vr_egress_resolver_inflight(vr_egress_resolver_pool *pool){
    if(!pool)return 0U;
    pthread_mutex_lock(&pool->lock);unsigned int active=pool->active;pthread_mutex_unlock(&pool->lock);return active;
}
void vr_egress_resolver_pool_stop(vr_egress_resolver_pool *pool){
    if(!pool)return;
    pthread_mutex_lock(&pool->lock);
    pool->stopping=true;
    for(unsigned int i=0;i<pool->capacity;i++)if(pool->jobs[i])vr_egress_resolver_cancel(pool->jobs[i]);
    pthread_mutex_unlock(&pool->lock);
}
bool vr_egress_resolver_pool_drain(vr_egress_resolver_pool *pool,int64_t deadline){
    if(!pool||deadline<0)return false;
    struct timespec end={.tv_sec=(time_t)(deadline/1000LL),.tv_nsec=(long)(deadline%1000LL)*1000000L};
    pthread_mutex_lock(&pool->lock);
    while(pool->active){
        int rc=pthread_cond_timedwait(&pool->drained,&pool->lock,&end);
        if(rc!=0)break;
    }
    bool drained=pool->active==0;
    pthread_mutex_unlock(&pool->lock);return drained;
}
bool vr_egress_resolver_pool_destroy(vr_egress_resolver_pool *pool){
    if(!pool)return false;
    pthread_mutex_lock(&pool->lock);
    const bool safe=pool->stopping&&pool->active==0;
    pthread_mutex_unlock(&pool->lock);
    if(!safe)return false;
    pthread_cond_destroy(&pool->drained);pthread_mutex_destroy(&pool->lock);free(pool);return true;
}
