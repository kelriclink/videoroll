#include "videoroll/segment_count_fixture.h"
#include <math.h>
static bool whitespace(unsigned m){return m>=15U&&m<=21U;}
static bool delimiter(unsigned m){return m>=6U&&m<=14U;}
static bool qualified(const unsigned *m,size_t n,size_t max){
    if((n&&!m)||n>VR_SEGMENT_FIXTURE_LIMIT||max<10U||max>500U)return false;
    for(size_t i=0;i<n;i++)if(m[i]>23U)return false;
    return true;
}
static void trim(const unsigned *m,size_t *a,size_t *b){
    while(*a<*b&&whitespace(m[*a]))++*a;
    while(*b>*a&&whitespace(m[*b-1U]))--*b;
}
static size_t weight(const unsigned *m,size_t a,size_t b){
    size_t w=0;for(size_t i=a;i<b;i++)if(!whitespace(m[i]))++w;return w?w:1U;
}
static void emit(vr_segment_count *out,size_t *n,size_t max,size_t len,size_t w){
    if(*n&&out[*n-1U].length+1U+len<=max){
        /* Source checks a candidate with a separator, but appends without it. */
        out[*n-1U].length+=len;out[*n-1U].weight+=w;
    }else out[(*n)++]=(vr_segment_count){len,w};
}
static void unit(const unsigned *m,size_t a,size_t b,size_t max,vr_segment_count *out,size_t *n){
    trim(m,&a,&b);if(a==b)return;
    size_t len=b-a,w=weight(m,a,b);
    if(len<=max){emit(out,n,max,len,w);return;}
    if(w==len){
        for(size_t i=a;i<b;){
            size_t part=b-i<max?b-i:max;emit(out,n,max,part,part);i+=part;
        }
        return;
    }
    size_t i=a,part=0,nonwhite=0;
    while(i<b){
        while(i<b&&whitespace(m[i]))++i;
        size_t begin=i;
        while(i<b&&!whitespace(m[i]))++i;
        size_t token=i-begin;if(!token)break;
        if(part&&part+1U+token>max){emit(out,n,max,part,nonwhite);part=0;nonwhite=0;}
        part=part?part+1U+token:token;nonwhite+=token;
    }
    if(part)emit(out,n,max,part,nonwhite);
}
bool vr_segment_chunk_counts(const unsigned *m,size_t n,size_t max,vr_segment_count *out,size_t *count){
    if(!out||!count||!qualified(m,n,max))return false;
    *count=0;size_t a=0;
    for(size_t i=0;i<n;i++)if(delimiter(m[i])){unit(m,a,i+1U,max,out,count);a=i+1U;}
    unit(m,a,n,max,out,count);return true;
}
static bool valid_ms(int64_t ms){return ms>=-172800000&&ms<=172800000;}
bool vr_segment_fallback_counts(const unsigned *m,size_t n,size_t max,
                                uint32_t max_sec_ms,int64_t start_ms,int64_t end_ms,
                                int64_t duration_ms,bool decoded,unsigned quality,
                                vr_segment_projection *out,size_t *count){
    if(!out||!count||!qualified(m,n,max)||max_sec_ms<1000U||max_sec_ms>30000U||
       !valid_ms(start_ms)||!valid_ms(end_ms)||!valid_ms(duration_ms)||quality>15U)return false;
    *count=0;
    if(!decoded||duration_ms<=0)return true;
    size_t a=0,b=n;trim(m,&a,&b);if(a==b)return true;
    double audio=(double)duration_ms/1000.,start=fmin(fmax((double)start_ms/1000.,0.),audio);
    double end=fmin(fmax((double)end_ms/1000.,0.),audio),max_seconds=(double)max_sec_ms/1000.;
    if(end<=start)return true;
    if(end-start<=max_seconds*2.&&b-a<=max*2U){
        out[0]=(vr_segment_projection){{b-a,weight(m,a,b)},start,end,quality};*count=1U;return true;
    }
    vr_segment_count chunks[VR_SEGMENT_FIXTURE_LIMIT];size_t k=0;
    if(!vr_segment_chunk_counts(m+a,b-a,max,chunks,&k))return false;
    size_t total=0,consumed=0;for(size_t i=0;i<k;i++)total+=chunks[i].weight;
    if(!total)total=1;
    double cursor=start,duration=end-start;
    for(size_t i=0;i<k;i++){
        consumed+=chunks[i].weight;
        double boundary=i+1U==k?end:fmin(start+duration*((double)consumed/(double)total),end);
        out[i]=(vr_segment_projection){chunks[i],cursor,fmax(boundary,cursor),quality};
        cursor=boundary;
    }
    *count=k;return true;
}
