#include "videoroll/realtime_clock_contract.h"
#include <string.h>

/* Original realtime.rs creates 800ms flush and 20s queue with Skip;
 * heartbeat20s/resource3s/login2s retain Tokio1.54.1 default Burst. */
static const uint64_t period[VR_REALTIME_CLOCK_COUNT]={
    UINT64_C(800000000),UINT64_C(20000000000),UINT64_C(20000000000),
    UINT64_C(3000000000),UINT64_C(2000000000)
};
static bool checked_add(uint64_t a,uint64_t b,uint64_t *out){
    if(a>UINT64_MAX-b)return false;
    *out=a+b;return true;
}
bool vr_realtime_clock_init(vr_realtime_clock *clock,const uint64_t anchors[VR_REALTIME_CLOCK_COUNT]){
    if(!clock||!anchors)return false;
    vr_realtime_clock next={0};
    memcpy(next.next,anchors,sizeof(next.next));
    /* Rust consumes only the initial heartbeat and resource ticks before
     * entering the select loop; Burst always steps from scheduled instant. */
    if(!checked_add(anchors[VR_REALTIME_CLOCK_HEARTBEAT],period[VR_REALTIME_CLOCK_HEARTBEAT],
                    &next.next[VR_REALTIME_CLOCK_HEARTBEAT])||
       !checked_add(anchors[VR_REALTIME_CLOCK_RESOURCES],period[VR_REALTIME_CLOCK_RESOURCES],
                    &next.next[VR_REALTIME_CLOCK_RESOURCES]))return false;
    next.initialized=true;*clock=next;return true;
}
vr_realtime_tick vr_realtime_clock_consume(vr_realtime_clock *clock,vr_realtime_clock_branch branch,
        uint64_t now,const vr_realtime_topics *topics,bool raw_dirty_pending,uint64_t *scheduled){
    if(!clock||!clock->initialized||!topics||!scheduled||
       (unsigned)branch>=(unsigned)VR_REALTIME_CLOCK_COUNT)return VR_REALTIME_TICK_HELD;
    bool enabled=false;
    switch(branch){
        case VR_REALTIME_CLOCK_FLUSH: enabled=raw_dirty_pending;break;
        case VR_REALTIME_CLOCK_QUEUE: enabled=vr_realtime_has_topic(topics,"queue");break;
        case VR_REALTIME_CLOCK_HEARTBEAT: enabled=true;break;
        case VR_REALTIME_CLOCK_RESOURCES: enabled=vr_realtime_has_topic(topics,"resources");break;
        case VR_REALTIME_CLOCK_LOGIN: enabled=vr_realtime_has_topic(topics,"publishing");break;
        default:return VR_REALTIME_TICK_HELD;
    }
    uint64_t timeout=clock->next[branch],p=period[branch],next;
    if(!enabled||now<timeout)return VR_REALTIME_TICK_WAIT;
    /* Tokio Interval::poll_tick uses a strict >5ms missed threshold.
     * Skip aligns to the original deadline grid, Burst adds one period
     * even if overdue. Difference form avoids timeout+5ms overflow. */
    bool skip=branch==VR_REALTIME_CLOCK_FLUSH||branch==VR_REALTIME_CLOCK_QUEUE;
    uint64_t late=now-timeout;
    if(skip&&late>UINT64_C(5000000)){
        if(!checked_add(now,p-late%p,&next))return VR_REALTIME_TICK_HELD;
    }else if(!checked_add(timeout,p,&next))return VR_REALTIME_TICK_HELD;
    clock->next[branch]=next;*scheduled=timeout;return VR_REALTIME_TICK_FIRED;
}
