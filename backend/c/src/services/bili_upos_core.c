#include "videoroll/bili_upos_core.h"
#include <stdlib.h>
#define UPLOAD_MAX_CHUNK (UINT64_C(64)*1024*1024)
#define MAX_SIZE (UINT64_C(80)*1024*1024*1024)
#define MAX_PARTS UINT64_C(25000)
#define UPOS_BUFFER_BUDGET (UINT64_C(128)*1024*1024)
static uint64_t min64(uint64_t a,uint64_t b){return a<b?a:b;}
static uint64_t max64(uint64_t a,uint64_t b){return a>b?a:b;}
static uint64_t parallelism(uint64_t requested,uint64_t chunks,uint64_t chunk_size){
    if(chunks<4||chunk_size==0)return 1;
    /* Caller has qualified the chunk size: saturating multiply cannot overflow. */
    return min64(min64(min64(max64(requested,1),8),chunks),
        max64(UPOS_BUFFER_BUDGET/(chunk_size*2),1));
}
int vr_bili_upos_numeric_plan(uint64_t size,uint64_t chunk_size,uint64_t requested,uint64_t idx,
    vr_bili_upos_plan *plan,const char **detail){
    if(!plan||!detail)return 500;
    *plan=(vr_bili_upos_plan){0};*detail=NULL;
    if(size==0||size>MAX_SIZE){*detail="Bilibili video size must be within 80 GiB";return 400;}
    /* Numeric subset of upos_target only. No URL/token/authority validation. */
    if(chunk_size==0||chunk_size>UPLOAD_MAX_CHUNK){*detail="Bilibili UPOS returned malformed upload metadata";return 502;}
    uint64_t chunks=size/chunk_size+(size%chunk_size!=0);
    if(chunks==0||chunks>MAX_PARTS){*detail="Bilibili upload needs too many parts";return 400;}
    if(idx>=chunks){*detail="synthetic part index outside qualified range";return 501;}
    uint64_t start=idx*chunk_size,length=min64(size-start,chunk_size);
    *plan=(vr_bili_upos_plan){chunks,parallelism(requested,chunks,chunk_size),idx+1,idx,start,length,start+length,size};
    return 200;
}
static int compare(const void *a,const void *b){
    const vr_bili_upos_completion *x=a,*y=b;
    return x->number<y->number?-1:x->number>y->number?1:0;
}
int vr_bili_upos_numeric_completions(uint64_t size,uint64_t chunks,vr_bili_upos_completion *records,
    size_t count,const char **detail){
    if(!detail)return 500;
    *detail=NULL;
    if(size==0||size>MAX_SIZE||chunks==0||chunks>MAX_PARTS||count>MAX_PARTS||(!records&&count)){
        *detail="synthetic completion input outside qualified range";return 501;
    }
    uint64_t completed=0;
    for(size_t i=0;i<count;i++){
        if(records[i].length>UINT64_MAX-completed){*detail="upload byte count overflow";return 400;}
        completed+=records[i].length;
    }
    if(count>1)qsort(records,count,sizeof(*records),compare);
    if(completed!=size||count!=chunks){*detail="Bilibili UPOS incomplete ordered parts";return 502;}
    for(size_t i=0;i<count;i++)if(records[i].number!=(uint64_t)i+1){
        *detail="Bilibili UPOS incomplete ordered parts";return 502;
    }
    return 200;
}
