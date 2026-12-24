#ifndef VR_TRACE_COUNTER_FIXTURE_H
#define VR_TRACE_COUNTER_FIXTURE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Offline diagnostic. No text input/output or actual trace data. */
#define VR_TRACE_FIXTURE_MAX_EVENTS 256U
#define VR_TRACE_FIXTURE_MAX_MARKERS 50000U
typedef struct {unsigned kind;size_t count;} vr_trace_marker;
/* shape: 0 absent, 1 null, 2 non-object, 3 object.
 * markers use static 1/3/4-byte fictional scalar classes, not strings. */
typedef struct {unsigned shape;vr_trace_marker content,primary,fallback;} vr_trace_choice;
typedef struct {
    unsigned line; /* 0 valid,1 DONE,2 invalid UTF8,3 wrong prefix,4 malformed,5 empty,6 virtual finish,7 trimmed */
    uint64_t now_ms;
    bool flush_ok,error_nonnull;
    unsigned choices; /* 0 empty,1 array,2 object "0" */
    vr_trace_choice delta,message;
} vr_trace_marker_event;
typedef struct {
    size_t seen,saved,pending_chars,pending_bytes;
    bool truncated,done,flushed;
} vr_trace_counter_snapshot;
bool vr_trace_count_fixture(bool agent_output,const vr_trace_marker_event *events,size_t count,
                            vr_trace_counter_snapshot *snapshots);
#endif
