#ifndef VR_AGENT_EVIDENCE_PROJECTION_FIXTURE_H
#define VR_AGENT_EVIDENCE_PROJECTION_FIXTURE_H

#include <stdbool.h>
#include <stddef.h>

#define VR_AGENT_EVIDENCE_LIST_LIMIT 256U
#define VR_AGENT_EVIDENCE_BYTES (1024U*1024U)

typedef struct {const char *data;size_t length;} vr_agent_evidence_span;
typedef struct {
    unsigned char id[16];
    vr_agent_evidence_span kind,title,source_ref,content,scope;
    double score;
} vr_agent_evidence_hit;
typedef struct {const vr_agent_evidence_hit *items;size_t count;} vr_agent_evidence_hits;
typedef struct {vr_agent_evidence_hit items[10];size_t count;} vr_agent_evidence_merge;
typedef struct {
    unsigned char id[16];
    vr_agent_evidence_span title,content,source;
    double score;
} vr_agent_evidence_serial_row;
typedef struct {
    vr_agent_evidence_span action,query; /* fixed fictional query marker */
    vr_agent_evidence_serial_row items[VR_AGENT_EVIDENCE_LIST_LIMIT];
    size_t count;
} vr_agent_evidence_serial;
typedef struct {vr_agent_evidence_span title,marker,snippet;} vr_agent_evidence_web;
typedef struct {const vr_agent_evidence_web *items;size_t count;} vr_agent_evidence_web_list;
typedef struct {vr_agent_evidence_web items[VR_AGENT_EVIDENCE_LIST_LIMIT];size_t count;} vr_agent_evidence_web_result;
typedef enum {VR_AGENT_EVIDENCE_OK,VR_AGENT_EVIDENCE_HELD,VR_AGENT_EVIDENCE_PAGE_MISMATCH} vr_agent_evidence_status;

/* Dormant typed postfetch synthetic values only. Every output span borrows
 * input storage; source_ref NULL,0 represents None (distinct from "").
 * No actual corpus, lookup, selection, query, network, provider or route.
 * Flags ignore disabled input groups. UUIDs and finite f64 scores stay raw. */
bool vr_agent_evidence_initial(bool,vr_agent_evidence_hits,bool,vr_agent_evidence_hits,vr_agent_evidence_merge *);
bool vr_agent_evidence_extra(vr_agent_evidence_hits,vr_agent_evidence_hits,vr_agent_evidence_merge *);
bool vr_agent_evidence_serial_result(vr_agent_evidence_hits,vr_agent_evidence_serial *);

/* Only fixed fictional marker vocabulary, never real URLs. Optional
 * supplied page replaces first row only when both flags and initial row are
 * present; mismatch precedes any wiki append. Wiki dedup only when enabled. */
vr_agent_evidence_status vr_agent_evidence_web_merge(bool,bool,vr_agent_evidence_web_list,
    const vr_agent_evidence_web *,bool,vr_agent_evidence_web_list,vr_agent_evidence_web_result *);

#endif
