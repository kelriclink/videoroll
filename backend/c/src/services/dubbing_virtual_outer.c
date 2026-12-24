#include "videoroll/dubbing_virtual_outer.h"

#define COUNT_MAX UINT64_C(9223372036854775807)

static bool fail(vr_dvo_result *r,unsigned status,const char *detail){
    r->status=status;r->detail=detail;return true;
}

bool vr_dubbing_virtual_outer(const vr_dvo_input *in,vr_dvo_result *r){
    if(!r)return false;
    *r=(vr_dvo_result){0};
    if(!in||in->requested<VR_DVO_ABSENT||in->requested>VR_DVO_TRUE||
       in->prior<VR_DVO_ABSENT||in->prior>VR_DVO_NONBOOL||
       in->lock<VR_DVO_LOCK_OK||in->lock>VR_DVO_LOCK_INVALID||
       in->start<VR_DVO_START_ERROR||in->start>VR_DVO_START_NEW||
       in->python_count>COUNT_MAX||in->rust_count>COUNT_MAX)return false;
    /* Source non-Echo branch never inspects restart. */
    (void)in->restart;
    if(in->model_marker)return fail(r,400U,"invalid input: model selection requires Index-Echo");
    r->attempts|=1U;
    switch(in->lock){
    case VR_DVO_LOCK_OK:break;
    case VR_DVO_LOCK_IO:return fail(r,500U,"internal server error");
    case VR_DVO_LOCK_JOIN:return fail(r,502U,"upstream temporarily unavailable");
    case VR_DVO_LOCK_INVALID:return fail(r,409U,"conflict: YouDub runtime is not a normal directory");
    default:return false;
    }
    bool old_resident=in->original_object&&in->prior==VR_DVO_TRUE;
    bool requested_resident=(in->requested==VR_DVO_ABSENT?old_resident:in->requested==VR_DVO_TRUE)&&in->enabled;
    r->has_requested=true;r->requested=requested_resident;
    /* Fixed provider label is a fictional diagnostic marker, not a provider
     * that can be selected, loaded, connected or started. */
    if(in->enabled&&!in->ready)
        return fail(r,409U,"conflict: YouDub fixture-provider runtime/model is not ready");
    if(!in->enabled||requested_resident!=old_resident){
        r->attempts|=2U;
        if(!in->active_ok)return fail(r,500U,"internal server error");
        r->has_active=true;
        r->active_count=in->rust_count>COUNT_MAX-in->python_count?COUNT_MAX:in->python_count+in->rust_count;
        if(r->active_count>0U)
            return fail(r,409U,"conflict: queued/running YouDub jobs must finish before disabling or changing model residency");
    }
    bool started=false;
    if(requested_resident){
        r->attempts|=4U;
        if(in->start==VR_DVO_START_ERROR)return fail(r,500U,"internal server error");
        started=in->start==VR_DVO_START_NEW;
    }else{
        r->attempts|=8U;
        if(!in->stop_ok)return fail(r,500U,"internal server error");
    }
    r->attempts|=16U;
    if(!in->persist_ok){
        if(started){
            r->attempts|=32U;
            (void)in->compensate_ok; /* ignored fictional compensation outcome */
        }
        return fail(r,500U,"internal server error");
    }
    /* Only represent the successful fixed-marker patch, never configuration
     * or actual persisted state. A late status error leaves this receipt. */
    r->persisted=true;r->preserved_marker=in->original_object;
    r->persisted_enabled=in->enabled;r->persisted_resident=requested_resident;
    r->attempts|=64U|128U;
    if(!in->status_ok)return fail(r,500U,"internal server error");
    r->status=200U;return true;
}
