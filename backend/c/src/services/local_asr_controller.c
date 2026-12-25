#define _POSIX_C_SOURCE 200809L
#include "videoroll/local_asr_controller.h"
#include "local_asr_plan_private.h"
#include "videoroll/model_client.h"
#include "videoroll/crypto.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static bool fail(vr_error *e,vr_error_code code,const char *s){vr_error_set(e,code,"%s",s);return false;}
#if defined(VR_WITH_UNQUALIFIED_LOCAL_ASR) && VR_WITH_UNQUALIFIED_LOCAL_ASR == 1
#define FRAME_REQUEST (256U*1024U)
#define FRAME_RESPONSE (12U*1024U*1024U)
#define CAPACITY 32U
#define QUARANTINE 40U
typedef struct {void *child;char *identity;int64_t last,idle_at,unload_at;bool unloaded;} resident;
typedef struct wait_node {struct wait_node *next;} wait_node;
typedef struct {
    unsigned used;
    wait_node *head,*tail;
    resident idle[2];
    vr_local_asr_stats stats;
} lane;
struct vr_local_asr_controller {
    pthread_mutex_t lock;pthread_cond_t changed;
    lane pools[2];vr_local_asr_owned_ops ops;
    unsigned inflight,quarantine_n,held_guard_n;
    bool poisoned,closing;
    void *quarantine[QUARANTINE],*held_guards[QUARANTINE];
};
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool canceled(const atomic_bool *c){return c&&atomic_load(c);}
static bool before(int64_t deadline){int64_t t=now_ms();return t>=0&&t<deadline;}
static uint64_t duration(int64_t from,int64_t to){return to>=from?(uint64_t)(to-from):0U;}
static int64_t cleanup_deadline(void){int64_t now=now_ms();return now>=0?now+5000:-1;}
static void add_waiter(lane *l,wait_node *w){
    w->next=NULL;if(l->tail)l->tail->next=w;else l->head=w;l->tail=w;
}
static void remove_waiter(lane *l,wait_node *w){
    wait_node **p=&l->head;
    while(*p&&*p!=w)p=&(*p)->next;
    if(*p)*p=w->next;
    l->tail=NULL;for(wait_node *n=l->head;n;n=n->next)l->tail=n;
}
static bool wait_short(vr_local_asr_controller *c,int64_t until){
    int64_t now=now_ms();if(now<0||now>=until)return false;
    int64_t target=now+50<until?now+50:until;
    struct timespec ts={.tv_sec=(time_t)(target/1000),.tv_nsec=(long)(target%1000)*1000000L};
    int rc=pthread_cond_timedwait(&c->changed,&c->lock,&ts);
    return rc==0||rc==ETIMEDOUT;
}
/* Caller holds lock. A reap failure retains exact opaque ownership and
 * poisons controller. No signals to stale/reaped PIDs or blind retries. */
static bool reap_locked(vr_local_asr_controller *c,void *child,vr_error *e){
    if(!child)return true;
    int64_t deadline=cleanup_deadline();
    if(deadline>=0&&c->ops.reap(c->ops.context,child,deadline,e))return true;
    c->poisoned=true;
    if(c->quarantine_n<QUARANTINE)c->quarantine[c->quarantine_n++]=child;
    /* Capacity bound 32 inflight + 3 residents makes overflow impossible
     * absent a broken trusted seam. Poison retains existing ownership. */
    return fail(e,VR_ERROR_UNAVAILABLE,"local ASR child reap unconfirmed");
}
/* Operation admission linearizes under lock; a callback previously
 * admitted can already be in flight when another operation poisons.
 * This is not a guarantee that poison cancels admitted callbacks. */
static bool admit_operation(vr_local_asr_controller *c,int64_t deadline,const atomic_bool *cancel){
    pthread_mutex_lock(&c->lock);
    bool allowed=!c->poisoned&&!c->closing&&!canceled(cancel)&&before(deadline);
    pthread_mutex_unlock(&c->lock);
    return allowed;
}
static void quarantine_unknown(vr_local_asr_controller *c,void *child){
    pthread_mutex_lock(&c->lock);c->poisoned=true;
    if(child&&c->quarantine_n<QUARANTINE)c->quarantine[c->quarantine_n++]=child;
    pthread_cond_broadcast(&c->changed);pthread_mutex_unlock(&c->lock);
}
static bool evict(vr_local_asr_controller *c,resident *r,vr_error *e){
    void *child=r->child;free(r->identity);memset(r,0,sizeof(*r));
    return reap_locked(c,child,e);
}
static unsigned residents(const lane *l){
    return (l->idle[0].child?1U:0U)+(l->idle[1].child?1U:0U);
}
static bool checkout(vr_local_asr_controller *c,lane *l,const vr_local_asr_plan *p,void **child,vr_error *e){
    *child=NULL;
    if(c->poisoned||c->closing)return false;
    for(size_t i=0;i<2U;++i){
        resident *s=&l->idle[i];
        if(s->child&&!strcmp(s->identity,p->identity)){
            void *owned=s->child;free(s->identity);memset(s,0,sizeof(*s));
            if(c->ops.alive(c->ops.context,owned))*child=owned;
            else if(!reap_locked(c,owned,e))return false;
            break;
        }
    }
    /* All entries here are ASR. Different identities conflict in Rust;
     * CUDA pool is separate. Reap conflicting idle owners under lock. */
    for(size_t i=0;i<2U;++i){
        resident *s=&l->idle[i];
        if(s->child&&strcmp(s->identity,p->identity)&&!evict(c,s,e))return false;
    }
    while(residents(l)>=p->idle_capacity){
        size_t i=!l->idle[0].child?1U:!l->idle[1].child?0U:l->idle[0].last<=l->idle[1].last?0U:1U;
        if(!evict(c,&l->idle[i],e))return false;
    }
    return true;
}
static bool retain(vr_local_asr_controller *c,lane *l,const vr_local_asr_plan *p,void *child,vr_error *e){
    /* Sole idle child per identity, not an evict-both policy. */
    if(c->poisoned||c->closing||residents(l)>=p->idle_capacity)return reap_locked(c,child,e);
    for(size_t i=0;i<2U;++i)if(l->idle[i].child&&!strcmp(l->idle[i].identity,p->identity))
        return reap_locked(c,child,e);
    char *key=strdup(p->identity);int64_t now=now_ms();
    if(!key||now<0){free(key);return reap_locked(c,child,e);}
    size_t i=l->idle[0].child?1U:0U;
    l->idle[i]=(resident){.child=child,.identity=key,.last=now,
        .idle_at=now+(int64_t)p->idle_seconds*1000,.unload_at=0};
    if(p->engine==VR_LOCAL_ASR_CUDA&&p->unload_seconds>=15U&&p->unload_seconds<=300U&&p->unload_seconds<p->idle_seconds)
        l->idle[i].unload_at=now+(int64_t)p->unload_seconds*1000;
    return true;
}
static bool optional_num(yyjson_val *o,const char *name){
    yyjson_val *v=yyjson_obj_get(o,name);
    return !v||yyjson_is_null(v)||(yyjson_is_num(v)&&isfinite(yyjson_get_num(v)));
}
static bool typed_openvino(yyjson_val *o){
    if(!yyjson_is_obj(o))return false;
    yyjson_val *v=yyjson_obj_get(o,"text");if(v&&!yyjson_is_str(v))return false;
    v=yyjson_obj_get(o,"language");if(v&&!yyjson_is_null(v)&&!yyjson_is_str(v))return false;
    v=yyjson_obj_get(o,"segments");if(!v)return true;if(!yyjson_is_arr(v))return false;
    yyjson_val *row;size_t i,n;
    yyjson_arr_foreach(v,i,n,row){
        yyjson_val *start=yyjson_obj_get(row,"start"),*end=yyjson_obj_get(row,"end");
        if(!yyjson_is_obj(row)||!yyjson_is_num(start)||!isfinite(yyjson_get_num(start))||
           !yyjson_is_num(end)||!isfinite(yyjson_get_num(end))||!yyjson_is_str(yyjson_obj_get(row,"text"))||
           !optional_num(row,"confidence")||!optional_num(row,"no_speech_prob")||
           !optional_num(row,"avg_logprob")||!optional_num(row,"compression_ratio"))return false;
    }
    return true;
}
/* One complete framed exchange. The owned seam must return exactly one
 * frame, never partial/trailing content. Pure envelope decode reuses the
 * existing canonical JSON decoder rather than accepting duplicate-first. */
static bool exchange(vr_local_asr_controller *c,void *child,const char *body,size_t len,
    int64_t deadline,const atomic_bool *cancel,yyjson_doc **reply,vr_error *e){
    *reply=NULL;if(!child||!body||!len||len>FRAME_REQUEST)return fail(e,VR_ERROR_INVALID_ARGUMENT,"local inference request too large");
    unsigned char *frame=malloc(len+4U);if(!frame)return fail(e,VR_ERROR_OUT_OF_MEMORY,"local ASR frame allocation failed");
    frame[0]=(unsigned char)(len>>24U);frame[1]=(unsigned char)(len>>16U);
    frame[2]=(unsigned char)(len>>8U);frame[3]=(unsigned char)len;memcpy(frame+4U,body,len);
    unsigned char *raw=NULL;size_t n=0;
    bool ok=c->ops.exchange(c->ops.context,child,frame,len+4U,deadline,cancel,&raw,&n,e);
    vr_crypto_clear(frame,len+4U);free(frame);
    if(ok){
        if(!raw||n<5U||n>FRAME_RESPONSE+4U)ok=fail(e,VR_ERROR_UNAVAILABLE,"local inference output frame invalid");
        else{
            size_t size=((size_t)raw[0]<<24U)|((size_t)raw[1]<<16U)|((size_t)raw[2]<<8U)|(size_t)raw[3];
            if(!size||size!=n-4U||size>FRAME_RESPONSE)ok=fail(e,VR_ERROR_UNAVAILABLE,"local inference output frame invalid");
            else if(!vr_model_decode_chat((const char*)raw+4U,size,false,FRAME_RESPONSE,reply,e))
                ok=fail(e,VR_ERROR_UNAVAILABLE,"local inference output schema invalid");
        }
    }
    if(raw){if(n<=FRAME_RESPONSE+4U)vr_crypto_clear(raw,n);free(raw);}
    if(!ok){yyjson_doc_free(*reply);*reply=NULL;}
    return ok;
}
static bool output(vr_local_asr_engine engine,yyjson_doc *envelope,uint64_t waited,yyjson_mut_doc **out,vr_error *e){
    yyjson_val *root=yyjson_doc_get_root(envelope),*success=yyjson_obj_get(root,"ok");
    if(!yyjson_is_bool(success)||!yyjson_get_bool(success)){
        const char *err=yyjson_get_str(yyjson_obj_get(root,"error"));
        return fail(e,VR_ERROR_UNAVAILABLE,engine==VR_LOCAL_ASR_CUDA&&err&&!strcmp(err,"cuda_gpu_not_ready")?
            "cuda_gpu_not_ready":"local model inference failed (check runtime, model and device)");
    }
    yyjson_val *v=yyjson_obj_get(root,"result");
    if(!v)return fail(e,VR_ERROR_UNAVAILABLE,"local inference response missing result");
    if(engine==VR_LOCAL_ASR_OPENVINO&&!typed_openvino(v))return fail(e,VR_ERROR_UNAVAILABLE,"local ASR response schema invalid");
    if(!yyjson_is_obj(v))return fail(e,VR_ERROR_UNAVAILABLE,"ASR result outside qualified subset");
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=d?yyjson_val_mut_copy(d,v):NULL;
    if(!obj){yyjson_mut_doc_free(d);return fail(e,VR_ERROR_OUT_OF_MEMORY,"ASR response allocation failed");}
    yyjson_mut_val *diag=yyjson_mut_obj_get(obj,"diagnostics");
    if(yyjson_mut_is_obj(diag)){
        yyjson_mut_val *k=yyjson_mut_strcpy(d,"broker_queue_wait_ms"),*x=yyjson_mut_uint(d,waited);
        if(!k||!x||!yyjson_mut_obj_put(diag,k,x)){yyjson_mut_doc_free(d);return fail(e,VR_ERROR_OUT_OF_MEMORY,"ASR diagnostics allocation failed");}
    }
    yyjson_mut_doc_set_root(d,obj);*out=d;return true;
}
#else
struct vr_local_asr_controller {unsigned unused;};
#endif
bool vr_local_asr_controller_create(bool qualified,bool exclusive,const vr_local_asr_owned_ops *ops,vr_local_asr_controller **out,vr_error *e){
    if(!out||!e)return false;
    *out=NULL;vr_error_clear(e);
#if !defined(VR_WITH_UNQUALIFIED_LOCAL_ASR) || VR_WITH_UNQUALIFIED_LOCAL_ASR != 1
    (void)qualified;(void)exclusive;(void)ops;return fail(e,VR_ERROR_UNAVAILABLE,"local ASR controller not qualified");
#else
    if(!qualified||!exclusive||!ops||!ops->verify||!ops->physical_acquire||!ops->physical_release||
       !ops->spawn||!ops->alive||!ops->exchange||!ops->reap)
        return fail(e,VR_ERROR_UNAVAILABLE,"local ASR exclusive operator/process seam not qualified");
    vr_local_asr_controller *c=calloc(1,sizeof(*c));if(!c)return fail(e,VR_ERROR_OUT_OF_MEMORY,"local ASR controller allocation failed");
    pthread_condattr_t attr;
    if(pthread_mutex_init(&c->lock,NULL)){free(c);return false;}
    if(pthread_condattr_init(&attr)){pthread_mutex_destroy(&c->lock);free(c);return false;}
    int rc=pthread_condattr_setclock(&attr,CLOCK_MONOTONIC);
    if(!rc)rc=pthread_cond_init(&c->changed,&attr);
    pthread_condattr_destroy(&attr);
    if(rc){pthread_mutex_destroy(&c->lock);free(c);return false;}
    c->ops=*ops;*out=c;return true;
#endif
}
bool vr_local_asr_controller_infer(vr_local_asr_controller *c,const vr_local_asr_plan *p,
    const atomic_bool *cancel,yyjson_mut_doc **result,vr_error *e){
    if(!result||!e)return false;
    *result=NULL;vr_error_clear(e);
#if !defined(VR_WITH_UNQUALIFIED_LOCAL_ASR) || VR_WITH_UNQUALIFIED_LOCAL_ASR != 1
    (void)c;(void)p;(void)cancel;return fail(e,VR_ERROR_UNAVAILABLE,"local ASR controller not qualified");
#else
    if(!c||!p||p->adaptive_held||(p->checkpoint_required&&!p->proof.checkpoint_qualified))
        return fail(e,VR_ERROR_UNAVAILABLE,"local ASR adaptive/checkpoint ownership held");
    int64_t queued_at=now_ms();if(queued_at<0)return false;
    int64_t admission_deadline=queued_at+1800000;
    lane *l=&c->pools[p->engine==VR_LOCAL_ASR_CUDA?1:0];
    pthread_mutex_lock(&c->lock);
    if(c->poisoned||c->closing||c->inflight>=CAPACITY){pthread_mutex_unlock(&c->lock);return fail(e,VR_ERROR_UNAVAILABLE,"ASR broker queue full or held");}
    ++c->inflight;++l->stats.queued;
    pthread_mutex_unlock(&c->lock);
    bool admitted=false,expired=false,ok=false,cleanup_ok=true;
    void *guard=NULL,*child=NULL;wait_node w={0};
    int64_t started=queued_at;uint64_t waited=0;yyjson_doc *reply=NULL;
    if(canceled(cancel)||!before(admission_deadline)||
       !c->ops.verify(c->ops.context,p,admission_deadline,cancel,e))goto finish;
    /* OpenVINO hardware admission before semaphore. CPU/no physical lane
     * can return NULL guard; CUDA uses its own runtime-owned GPU lock. */
    if(p->engine==VR_LOCAL_ASR_OPENVINO){
        if(!admit_operation(c,admission_deadline,cancel))goto finish;
        vr_local_asr_owned_outcome acquired=c->ops.physical_acquire(c->ops.context,p,admission_deadline,cancel,&guard,e);
        if(acquired!=VR_ASR_OWNED_DONE){
            if(acquired!=VR_ASR_OWNED_NO_EFFECT||guard)
                quarantine_unknown(c,NULL);
            goto finish;
        }
    }
    pthread_mutex_lock(&c->lock);add_waiter(l,&w);
    for(;;){
        int64_t now=now_ms();
        if(now<0||now>=admission_deadline){expired=true;break;}
        if(canceled(cancel)||c->poisoned||c->closing)break;
        if(l->head==&w&&l->used+p->permits<=2U){
            l->used+=p->permits;--l->stats.queued;++l->stats.running;
            waited=duration(queued_at,now);l->stats.last_queue_ms=waited;l->stats.total_queue_ms+=waited;
            started=now;admitted=true;break;
        }
        if(!wait_short(c,admission_deadline))break;
    }
    remove_waiter(l,&w);pthread_cond_broadcast(&c->changed);
    bool checked=admitted&&checkout(c,l,p,&child,e);
    pthread_mutex_unlock(&c->lock);
    if(!checked)goto finish;
    int64_t execution_deadline=started+(int64_t)p->timeout_ms;
    if(canceled(cancel)||!before(execution_deadline)||
       !c->ops.verify(c->ops.context,p,execution_deadline,cancel,e))goto finish;
    if(!child){
        if(!admit_operation(c,execution_deadline,cancel))goto finish;
        vr_local_asr_owned_outcome spawned=c->ops.spawn(c->ops.context,p,execution_deadline,cancel,&child,e);
        if(spawned!=VR_ASR_OWNED_DONE||!child){
            if(spawned!=VR_ASR_OWNED_NO_EFFECT||child){
                quarantine_unknown(c,child);child=NULL;
            }
            goto finish;
        }
    }
    if(!child||canceled(cancel)||!before(execution_deadline)||
       !c->ops.verify(c->ops.context,p,execution_deadline,cancel,e))goto finish;
    if(!admit_operation(c,execution_deadline,cancel))goto finish;
    if(!exchange(c,child,p->request,p->request_length,execution_deadline,cancel,&reply,e))goto finish;
    if(canceled(cancel)||!before(execution_deadline))goto finish;
    ok=output(p->engine,reply,waited,result,e);
finish:
    yyjson_doc_free(reply);
    pthread_mutex_lock(&c->lock);
    if(child){
        if(ok&&!canceled(cancel)&&!c->poisoned)
            cleanup_ok=retain(c,l,p,child,e);
        else cleanup_ok=reap_locked(c,child,e);
    }
    /* If process ownership uncertain, retain physical admission guard
     * rather than releasing possibly still-used device to unrelated work. */
    if(guard&&(c->poisoned||!cleanup_ok)){
        if(c->held_guard_n<QUARANTINE)c->held_guards[c->held_guard_n++]=guard;
        guard=NULL;
    }
    if(!cleanup_ok||c->poisoned||canceled(cancel))ok=false;
    /* Guard callback completes before reducing inflight so close cannot
     * free the controller while the final owner release still uses ops. */
    if(guard){
        int64_t deadline=cleanup_deadline();
        if(deadline<0||!c->ops.physical_release(c->ops.context,guard,deadline,e)){
            c->poisoned=true;ok=false;
            if(c->held_guard_n<QUARANTINE)c->held_guards[c->held_guard_n++]=guard;
            fail(e,VR_ERROR_UNAVAILABLE,"local ASR physical release unconfirmed");
        }
        guard=NULL;
    }
    if(admitted){
        l->used-=p->permits;--l->stats.running;
        if(ok){++l->stats.completed;l->stats.last_ms=duration(started,now_ms());l->stats.total_ms+=l->stats.last_ms;}
        else if(canceled(cancel))++l->stats.canceled;
        else ++l->stats.failed;
    }else{
        --l->stats.queued;
        if(canceled(cancel))++l->stats.canceled;
        else if(expired||now_ms()>=admission_deadline)++l->stats.admission_expired;
        else ++l->stats.failed;
    }
    --c->inflight;pthread_cond_broadcast(&c->changed);pthread_mutex_unlock(&c->lock);
    if(!ok){yyjson_mut_doc_free(*result);*result=NULL;
        if(canceled(cancel))fail(e,VR_ERROR_UNAVAILABLE,"local ASR canceled");
        else if(!admitted&&(expired||now_ms()>=admission_deadline))fail(e,VR_ERROR_UNAVAILABLE,"ASR GPU admission wait expired");
        else if(admitted&&now_ms()>=started+(int64_t)p->timeout_ms)fail(e,VR_ERROR_UNAVAILABLE,"local ASR deadline exceeded");
        else if(e->code==VR_ERROR_NONE)fail(e,VR_ERROR_UNAVAILABLE,"local ASR execution held");
    }
    return ok;
#endif
}
bool vr_local_asr_controller_stats(vr_local_asr_controller *c,vr_local_asr_engine engine,vr_local_asr_stats *out){
    if(out)memset(out,0,sizeof(*out));
#if !defined(VR_WITH_UNQUALIFIED_LOCAL_ASR) || VR_WITH_UNQUALIFIED_LOCAL_ASR != 1
    (void)c;(void)engine;return false;
#else
    if(!c||!out||(engine!=VR_LOCAL_ASR_CUDA&&engine!=VR_LOCAL_ASR_OPENVINO))return false;
    pthread_mutex_lock(&c->lock);
    lane *l=&c->pools[engine==VR_LOCAL_ASR_CUDA?1:0];*out=l->stats;
    out->available_slots=2U-l->used;out->residents=residents(l);
    pthread_mutex_unlock(&c->lock);return true;
#endif
}
bool vr_local_asr_controller_poll_idle(vr_local_asr_controller *c,int64_t now,vr_error *e){
#if !defined(VR_WITH_UNQUALIFIED_LOCAL_ASR) || VR_WITH_UNQUALIFIED_LOCAL_ASR != 1
    (void)c;(void)now;return fail(e,VR_ERROR_UNAVAILABLE,"local ASR controller not qualified");
#else
    if(!c||!e)return false;
    int64_t observed=now_ms();
    if(observed<0||now<0||now>observed||observed-now>1000)return false;
    pthread_mutex_lock(&c->lock);bool ok=!c->poisoned&&!c->closing;
    for(size_t j=0;ok&&j<2U;++j){
        lane *l=&c->pools[j];
        for(size_t i=0;ok&&i<2U;++i){
            resident *r=&l->idle[i];if(!r->child)continue;
            if(now>=r->idle_at){ok=evict(c,r,e);continue;}
            /* Rust CUDA unload attempts only while no exchange is active;
             * retry every 5s up to final idle eviction. Mutex owns current
             * idle generation; checkout cannot race a stale timer. */
            if(j==1U&&!l->used&&r->unload_at&&now>=r->unload_at&&!r->unloaded){
                static const char unload[]="{\"kind\":\"unload\"}";yyjson_doc *reply=NULL;
                int64_t deadline=now+12000;
                bool got=exchange(c,r->child,unload,sizeof(unload)-1U,deadline,NULL,&reply,e);
                yyjson_val *root=reply?yyjson_doc_get_root(reply):NULL;
                yyjson_val *success=yyjson_obj_get(root,"ok"),*result=yyjson_obj_get(root,"result");
                if(!got||!yyjson_is_bool(success)||!yyjson_get_bool(success)||!result)ok=evict(c,r,e);
                else{
                    yyjson_val *loaded=yyjson_obj_get(result,"loaded");
                    if(yyjson_is_bool(loaded)&&!yyjson_get_bool(loaded))r->unloaded=true;
                    else r->unload_at=now+5000;
                }
                yyjson_doc_free(reply);
            }
        }
    }
    pthread_mutex_unlock(&c->lock);return ok;
#endif
}
bool vr_local_asr_controller_close(vr_local_asr_controller *c,vr_error *e){
#if !defined(VR_WITH_UNQUALIFIED_LOCAL_ASR) || VR_WITH_UNQUALIFIED_LOCAL_ASR != 1
    (void)c;return fail(e,VR_ERROR_UNAVAILABLE,"local ASR controller not qualified");
#else
    if(!c)return true;
    pthread_mutex_lock(&c->lock);
    c->closing=true;pthread_cond_broadcast(&c->changed);
    if(c->inflight||c->poisoned||c->quarantine_n||c->held_guard_n){
        pthread_mutex_unlock(&c->lock);return fail(e,VR_ERROR_UNAVAILABLE,"local ASR ownership retained; active or uncertain child");
    }
    bool ok=true;
    for(size_t j=0;j<2U;++j)for(size_t i=0;i<2U;++i)
        if(!evict(c,&c->pools[j].idle[i],e))ok=false;
    pthread_mutex_unlock(&c->lock);
    if(!ok)return false;
    pthread_cond_destroy(&c->changed);pthread_mutex_destroy(&c->lock);free(c);return true;
#endif
}
