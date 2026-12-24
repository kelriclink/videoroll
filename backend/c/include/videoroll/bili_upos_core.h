#ifndef VIDEOROLL_BILI_UPOS_CORE_H
#define VIDEOROLL_BILI_UPOS_CORE_H
#include <stddef.h>
#include <stdint.h>
/* Dormant numeric-only synthetic multipart arithmetic. No real files,
 * account, upload IDs, etags, URLs, transport, or publication. */
typedef struct {uint64_t chunks,workers,part_number,chunk,start,size,end,total;} vr_bili_upos_plan;
typedef struct {uint64_t number,length,label;} vr_bili_upos_completion;
int vr_bili_upos_numeric_plan(uint64_t size,uint64_t chunk_size,uint64_t requested,uint64_t idx,
    vr_bili_upos_plan *plan,const char **detail);
/* Input order represents synthetic completion order. On success records
 * are sorted by number, with original exact count/total/continuity only;
 * this does not verify actual uploaded bytes or part content. */
int vr_bili_upos_numeric_completions(uint64_t size,uint64_t chunks,vr_bili_upos_completion *records,
    size_t count,const char **detail);
#endif
