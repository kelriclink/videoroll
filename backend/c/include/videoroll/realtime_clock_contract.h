#ifndef VR_REALTIME_CLOCK_CONTRACT_H
#define VR_REALTIME_CLOCK_CONTRACT_H
#include "videoroll/realtime_contract.h"
#include <stdint.h>

/* Pure injected monotonic nanosecond clock. Not a timer, event loop or
 * selection policy: the caller chooses one branch, just as tokio::select.
 * Enabling a branch never resets its previous deadline. */
typedef enum {
    VR_REALTIME_CLOCK_FLUSH,VR_REALTIME_CLOCK_QUEUE,VR_REALTIME_CLOCK_HEARTBEAT,
    VR_REALTIME_CLOCK_RESOURCES,VR_REALTIME_CLOCK_LOGIN,VR_REALTIME_CLOCK_COUNT
} vr_realtime_clock_branch;
typedef struct {uint64_t next[VR_REALTIME_CLOCK_COUNT];bool initialized;} vr_realtime_clock;
typedef enum {VR_REALTIME_TICK_HELD,VR_REALTIME_TICK_WAIT,VR_REALTIME_TICK_FIRED} vr_realtime_tick;
/* Anchors are the five original interval construction instants in enum
 * order; the login interval is constructed after the two initial ticks.
 * Invalid/overflowing initialization leaves previous state unchanged. */
bool vr_realtime_clock_init(vr_realtime_clock *,const uint64_t anchors[VR_REALTIME_CLOCK_COUNT]);
/* raw_dirty_pending includes removed topics awaiting Rust's dirty drain.
 * Neither unsubscribed branches nor early polls consume a deadline.
 * FIRED outputs the old scheduled instant; all other results leave
 * scheduled and clock unchanged. Overflow is a conservative HELD result. */
vr_realtime_tick vr_realtime_clock_consume(vr_realtime_clock *,vr_realtime_clock_branch,
    uint64_t now,const vr_realtime_topics *,bool raw_dirty_pending,uint64_t *scheduled);
#endif
