#include "videoroll/trace_counter_fixture.h"
#define LIMIT 16000U
static bool marker_ok(vr_trace_marker m){
    return m.kind<=5U&&m.count<=VR_TRACE_FIXTURE_MAX_MARKERS&&
           (m.kind>=3U||m.count==0U);
}
static bool choice_ok(vr_trace_choice c){
    return c.shape<=3U&&marker_ok(c.content)&&marker_ok(c.primary)&&marker_ok(c.fallback);
}
static size_t min(size_t a,size_t b){return a<b?a:b;}
static size_t width(unsigned k){return k==3U?1U:k==4U?3U:4U;}
static void flush(vr_trace_counter_snapshot *s,bool succeeded,uint64_t now,uint64_t *last){
    if(!s->pending_chars)return;
    if(succeeded)s->saved+=s->pending_chars;
    s->pending_chars=0;s->pending_bytes=0;s->flushed=true;*last=now;
}
bool vr_trace_count_fixture(bool agent_output,const vr_trace_marker_event *events,size_t count,
                            vr_trace_counter_snapshot *snapshots){
    if(count>VR_TRACE_FIXTURE_MAX_EVENTS||(count&&(!events||!snapshots)))return false;
    for(size_t i=0;i<count;i++){
        const vr_trace_marker_event *e=&events[i];
        if(e->line>7U||e->choices>2U||e->now_ms>86400000U||
           (i&&e->now_ms<events[i-1U].now_ms)||!choice_ok(e->delta)||!choice_ok(e->message)||
           (e->line==6U&&i+1U!=count))return false;
    }
    vr_trace_counter_snapshot s={0};
    uint64_t last=0;
    for(size_t i=0;i<count;i++){
        const vr_trace_marker_event *e=&events[i];
        uint64_t now=e->now_ms+2000U; /* source initial last=now−2s */
        s.flushed=false;
        if(e->line==6U){flush(&s,e->flush_ok,now,&last);}
        else if(!s.done){
            if(e->line==1U)s.done=true;
            else if((e->line==0U||e->line==7U)&&!e->error_nonnull&&e->choices){
                vr_trace_choice c=e->delta.shape?e->delta:e->message;
                if(c.shape==3U){
                    vr_trace_marker m=agent_output?c.content:c.primary.kind>=3U?c.primary:c.fallback;
                    if(m.kind>=3U){
                        /* Fixed marker counts and bounded script imply no size_t overflow. */
                        s.seen+=m.count;
                        size_t added=min(m.count,LIMIT-s.saved-s.pending_chars);
                        s.pending_chars+=added;s.pending_bytes+=added*width(m.kind);
                        s.truncated=s.seen>LIMIT;
                        if(s.pending_chars&&(now-last>=1000U||s.pending_bytes>=4096U))
                            flush(&s,e->flush_ok,now,&last);
                    }
                }
            }
        }
        snapshots[i]=s;
    }
    return true;
}
