#define _POSIX_C_SOURCE 200809L
#include "videoroll/local_native_binding.h"
#include "videoroll/crypto.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define REQUEST_MAX (256U*1024U)
#define RESPONSE_MAX (12U*1024U*1024U)
#define IDENTITY_MAX (256U*1024U)
typedef struct native_lease native_lease;
typedef struct {
    char trusted_root[VR_NATIVE_BINDING_PATH_CAP+1U],requested_dir[VR_NATIVE_BINDING_PATH_CAP+1U],
         model_path[VR_NATIVE_BINDING_PATH_CAP+1U];
} embedding_material;
/* Private trusted owner seam, not exposed to any HTTP or request input.
 * Actual authority must own one common process/runtime model-use domain,
 * B125 permit/guard and B121 both permits, immutable executable/library/
 * model/audio descriptors and no descendant escape. It supplies borrowed
 * proof pointers pinned by the lease until confirmed release. No installed
 * implementation, registration or constructor in this source. */
typedef struct {
    bool (*verify_asr)(const vr_local_asr_plan *,int64_t,const atomic_bool *,vr_error *);
    vr_local_asr_owned_outcome (*physical_acquire)(const vr_local_asr_plan *,int64_t,const atomic_bool *,void **,vr_error *);
    bool (*physical_release)(void *,int64_t,vr_error *);
    vr_local_asr_owned_outcome (*resident_acquire)(const vr_local_asr_plan *,int64_t,const atomic_bool *,
        native_lease **,vr_local_child_proof *,vr_error *);
    vr_native_binding_outcome (*embedding_acquire)(const char *,bool,const char *,vr_native_binding_device,
        unsigned /* exactly both permits */,int64_t,const atomic_bool *,native_lease **,vr_local_child_proof *,
        embedding_material *);
    bool (*current)(native_lease *);
    /* Bind complete exact frame to current admitted plan/job/audio/model
     * and resident identity; B121 typed embedding paths/device, B125
     * current per-call physical guard and its permit proof. No raw argv. */
    bool (*frame)(native_lease *,const char *resident_identity,const unsigned char *,size_t,int64_t,const atomic_bool *);
    bool (*release)(native_lease *,int64_t); /* consumes only on true */
} native_authority;
static const native_authority *registered_authority=NULL;
static bool authority(void){return false;} /* independent of all compile macros */
bool vr_local_native_binding_ready(void){
    if(!authority())return false;
    const native_authority *a=registered_authority;
    return a&&a->verify_asr&&a->physical_acquire&&a->physical_release&&a->resident_acquire&&
        a->embedding_acquire&&a->current&&a->frame&&a->release;
}
static bool fail(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",s);return false;}
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static bool active(int64_t d,const atomic_bool *c){
    int64_t n=now_ms();return n>=0&&n<d&&(!c||!atomic_load(c));
}
static int64_t cleanup_deadline(void){
    int64_t n=now_ms();return n>=0&&n<=INT64_MAX-5000?n+5000:-1;
}
static bool cleanup_budget(int64_t deadline){
    int64_t n=now_ms();return n>=0&&deadline>n&&deadline-n>=2100;
}
typedef struct {
    const native_authority *authority;
    native_lease *lease;
    vr_local_child_proof proof;
    vr_local_inference_child *child;
    bool uncertain;
} process;
static bool owned(const process *p){
    return vr_local_native_binding_ready()&&p&&p->authority==registered_authority&&p->lease&&
        p->authority->current(p->lease);
}
static bool release_process(process *p,int64_t deadline){
    if(!owned(p)||p->uncertain||!cleanup_budget(deadline))return false;
    if(p->child&&vr_local_child_close(&p->child)!=VR_LOCAL_CHILD_OK){
        p->uncertain=true;return false;
    }
    if(!active(deadline,NULL)||!owned(p)||!p->authority->release(p->lease,deadline)){
        p->uncertain=true;return false;
    }
    p->lease=NULL;return true;
}
struct vr_native_embedding_owner {process p;bool exchange_attempted;};
/* No second embedding while an exclusive two-permit owner is active or
 * retained. This is solely a quarantine slot, not an extra process pool. */
static atomic_flag embedding_lane=ATOMIC_FLAG_INIT;
static _Atomic(vr_native_embedding_owner *) embedding_owner=NULL;
static vr_native_binding_outcome quarantine_embedding(vr_native_embedding_owner *o){
    if(o&&atomic_load(&embedding_owner)==o)o->p.uncertain=true;
    return VR_NATIVE_BINDING_HELD;
}
vr_native_binding_outcome vr_local_native_embedding_pin(const char *dir,bool use_default,const char *name,
    vr_native_binding_device device,int64_t deadline,const atomic_bool *cancel,vr_native_embedding_pin *pin){
    if(!vr_local_native_binding_ready()||!pin||pin->owner||!dir||!name||device>VR_NATIVE_BINDING_GPU1||!active(deadline,cancel))
        return VR_NATIVE_BINDING_HELD;
    if(atomic_flag_test_and_set(&embedding_lane))return VR_NATIVE_BINDING_HELD;
    if(atomic_load(&embedding_owner))return VR_NATIVE_BINDING_HELD;
    vr_native_embedding_owner *o=calloc(1,sizeof(*o));
    if(!o){atomic_flag_clear(&embedding_lane);return VR_NATIVE_BINDING_NO_EFFECT;}
    o->p.authority=registered_authority;
    /* Always retain exact owner pointer even if future authority is lost
     * after admission, not only after an explicit failure callback. */
    atomic_store(&embedding_owner,o);
    embedding_material material={0};
    vr_native_binding_outcome s=o->p.authority->embedding_acquire(dir,use_default,name,device,2U,
        deadline,cancel,&o->p.lease,&o->p.proof,&material);
    /* Only wrapper allocates/sets owner; callback provides path fields
     * and opaque exact lease separately, not an owner output. */
    if(s==VR_NATIVE_BINDING_NO_EFFECT&&!o->p.lease){atomic_store(&embedding_owner,NULL);free(o);atomic_flag_clear(&embedding_lane);return s;}
    pin->owner=o;
    if(s!=VR_NATIVE_BINDING_DONE||!o->p.lease||!owned(&o->p)||!o->p.proof.verify||!active(deadline,cancel))
        return quarantine_embedding(o);
    memcpy(pin->trusted_root,material.trusted_root,sizeof(pin->trusted_root));
    memcpy(pin->requested_dir,material.requested_dir,sizeof(pin->requested_dir));
    memcpy(pin->model_path,material.model_path,sizeof(pin->model_path));
    return VR_NATIVE_BINDING_DONE;
}
bool vr_local_native_embedding_owned(const vr_native_embedding_owner *o){
    return vr_local_native_binding_ready()&&o&&atomic_load(&embedding_owner)==o&&!o->p.uncertain&&owned(&o->p);
}
vr_native_binding_outcome vr_local_native_embedding_exchange(vr_native_embedding_owner *o,const unsigned char *frame,
    size_t n,size_t cap,int64_t deadline,const atomic_bool *cancel,unsigned char **reply,size_t *bytes){
    if(!vr_local_native_embedding_owned(o)||!reply||*reply||!bytes||*bytes||!frame||
       n<5U||n>REQUEST_MAX+4U||cap<5U||cap>RESPONSE_MAX+4U||o->exchange_attempted||!active(deadline,cancel))
        return VR_NATIVE_BINDING_HELD;
    o->exchange_attempted=true;
    if(!o->p.authority->frame(o->p.lease,NULL,frame,n,deadline,cancel))
        return quarantine_embedding(o);
    vr_local_child_outcome s=vr_local_child_start(&o->p.proof,deadline,cancel,&o->p.child);
    if(s==VR_LOCAL_CHILD_HELD&&!o->p.child)return VR_NATIVE_BINDING_NO_EFFECT;
    if(s!=VR_LOCAL_CHILD_OK||!o->p.child)return quarantine_embedding(o);
    s=vr_local_child_exchange(o->p.child,&o->p.proof,frame,n,cap-4U,deadline,cancel,reply,bytes);
    if(s!=VR_LOCAL_CHILD_OK||!active(deadline,cancel)||!owned(&o->p)||
       !o->p.authority->frame(o->p.lease,NULL,frame,n,deadline,cancel)){
        if(*reply){vr_crypto_clear(*reply,*bytes);free(*reply);*reply=NULL;*bytes=0;}
        return quarantine_embedding(o);
    }
    return VR_NATIVE_BINDING_DONE;
}
bool vr_local_native_embedding_release(vr_native_embedding_owner **owner,bool retain){
    if(!vr_local_native_binding_ready()||!owner||!*owner)return false;
    vr_native_embedding_owner *o=*owner;
    if(atomic_load(&embedding_owner)!=o)return false;
    if(retain||o->p.uncertain||!release_process(&o->p,cleanup_deadline())){
        (void)quarantine_embedding(o);return false;
    }
    atomic_store(&embedding_owner,NULL);free(o);*owner=NULL;atomic_flag_clear(&embedding_lane);return true;
}
typedef struct {process p;char *identity;} resident;
static bool asr_plan(const vr_local_asr_plan *plan){
    const char *id=plan?vr_local_asr_plan_identity(plan):NULL;
    unsigned permits=plan?vr_local_asr_plan_permits(plan):0;
    return plan&&vr_local_asr_plan_engine(plan)==VR_LOCAL_ASR_OPENVINO&&id&&*id&&
        strnlen(id,IDENTITY_MAX+1U)<=IDENTITY_MAX&&permits>=1U&&permits<=2U;
}
static bool asr_verify(void *opaque,const vr_local_asr_plan *plan,int64_t deadline,const atomic_bool *cancel,vr_error *e){
    const native_authority *a=opaque;
    return vr_local_native_binding_ready()&&a==registered_authority&&asr_plan(plan)&&active(deadline,cancel)&&
        a->verify_asr(plan,deadline,cancel,e);
}
static vr_local_asr_owned_outcome physical(void *opaque,const vr_local_asr_plan *plan,int64_t deadline,
    const atomic_bool *cancel,void **guard,vr_error *e){
    const native_authority *a=opaque;
    if(!guard||*guard||!asr_verify(opaque,plan,deadline,cancel,e))return VR_ASR_OWNED_NO_EFFECT;
    return a->physical_acquire(plan,deadline,cancel,guard,e); /* B125 owns uncertain guard */
}
static bool physical_release(void *opaque,void *guard,int64_t deadline,vr_error *e){
    const native_authority *a=opaque;
    return vr_local_native_binding_ready()&&a==registered_authority&&guard&&active(deadline,NULL)&&
        a->physical_release(guard,deadline,e);
}
static vr_local_asr_owned_outcome spawn(void *opaque,const vr_local_asr_plan *plan,int64_t deadline,
    const atomic_bool *cancel,void **child,vr_error *e){
    const native_authority *a=opaque;
    if(!child||*child||!asr_verify(opaque,plan,deadline,cancel,e))return VR_ASR_OWNED_NO_EFFECT;
    resident *r=calloc(1,sizeof(*r));if(!r)return VR_ASR_OWNED_NO_EFFECT;
    r->p.authority=a;r->identity=strdup(vr_local_asr_plan_identity(plan));
    if(!r->identity){free(r);return VR_ASR_OWNED_NO_EFFECT;}
    vr_local_asr_owned_outcome s=a->resident_acquire(plan,deadline,cancel,&r->p.lease,&r->p.proof,e);
    if(s==VR_ASR_OWNED_NO_EFFECT&&!r->p.lease){free(r->identity);free(r);return s;}
    *child=r;
    if(s!=VR_ASR_OWNED_DONE||!r->p.lease||!owned(&r->p)||!r->p.proof.verify||!active(deadline,cancel)){
        r->p.uncertain=true;return VR_ASR_OWNED_UNCERTAIN;
    }
    vr_local_child_outcome op=vr_local_child_start(&r->p.proof,deadline,cancel,&r->p.child);
    if(op==VR_LOCAL_CHILD_OK&&r->p.child)return VR_ASR_OWNED_DONE;
    if(op==VR_LOCAL_CHILD_HELD&&!r->p.child&&release_process(&r->p,cleanup_deadline())){
        free(r->identity);free(r);*child=NULL;return VR_ASR_OWNED_NO_EFFECT;
    }
    r->p.uncertain=true;return VR_ASR_OWNED_UNCERTAIN;
}
static bool alive(void *opaque,void *child){
    resident *r=child;
    return vr_local_native_binding_ready()&&r&&r->p.authority==opaque&&!r->p.uncertain&&owned(&r->p)&&r->p.child&&vr_local_child_alive(r->p.child);
}
static bool exchange(void *opaque,void *child,const unsigned char *frame,size_t n,int64_t deadline,
    const atomic_bool *cancel,unsigned char **reply,size_t *bytes,vr_error *e){
    resident *r=child;
    if(!alive(opaque,r)||!reply||*reply||!bytes||*bytes||!frame||n<5U||n>REQUEST_MAX+4U||!active(deadline,cancel)||
       !r->p.authority->frame(r->p.lease,r->identity,frame,n,deadline,cancel))
        return fail(e,"native OpenVINO ASR frame ownership held");
    vr_local_child_outcome op=vr_local_child_exchange(r->p.child,&r->p.proof,frame,n,RESPONSE_MAX,deadline,cancel,reply,bytes);
    if(op==VR_LOCAL_CHILD_OK&&active(deadline,cancel)&&owned(&r->p)&&
       r->p.authority->frame(r->p.lease,r->identity,frame,n,deadline,cancel))return true;
    if(*reply){vr_crypto_clear(*reply,*bytes);free(*reply);*reply=NULL;*bytes=0;}
    /* B125 owns failed child and must reap; exact B151 poisoned child
     * still has pidfd owner. If owner itself changed, reap will refuse. */
    return fail(e,"native OpenVINO ASR exchange held");
}
static bool reap(void *opaque,void *child,int64_t deadline,vr_error *e){
    resident *r=child;
    if(!vr_local_native_binding_ready()||!r||r->p.authority!=opaque||!release_process(&r->p,deadline))return fail(e,"native ASR child or owner release unconfirmed");
    free(r->identity);free(r);return true;
}
bool vr_local_native_asr_controller_create(vr_local_asr_controller **out,vr_error *e){
    if(!vr_local_native_binding_ready()||!out||*out)return fail(e,"native ASR authority not qualified");
    vr_local_asr_owned_ops ops={.context=(void *)registered_authority,.verify=asr_verify,
        .physical_acquire=physical,.physical_release=physical_release,.spawn=spawn,.alive=alive,.exchange=exchange,.reap=reap};
    return vr_local_asr_controller_create(true,true,&ops,out,e);
}
