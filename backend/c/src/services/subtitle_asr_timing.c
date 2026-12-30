#include "videoroll/subtitle_asr_timing.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>

#define INPUT_MAX (8U*1024U*1024U)
#define OUTPUT_MAX (32U*1024U*1024U)
#define MAX_NODES 1000000U
#define MAX_CUES 10000U
#define MAX_SPANS VR_ASR_TIMING_MAX_SPANS
#define MIN_MS UINT64_C(120)
#define SHIFT UINT64_C(450)
typedef vr_asr_timing_span timing;
typedef struct {const char *s;size_t n;} span;
typedef struct {uint64_t magnitude,denominator;bool negative,decimal;} number;

static uint64_t min(uint64_t a,uint64_t b){return a<b?a:b;}
static uint64_t max(uint64_t a,uint64_t b){return a>b?a:b;}
static uint64_t add(uint64_t a,uint64_t b){return a>UINT64_MAX-b?UINT64_MAX:a+b;}
static uint64_t sub(uint64_t a,uint64_t b){return a<b?0U:a-b;}
static uint64_t diff(uint64_t a,uint64_t b){return a>b?a-b:b-a;}
static uint64_t clamp(uint64_t x,uint64_t low,uint64_t high){return min(max(x,low),high);}
static size_t partition(const timing *spans,size_t n,uint64_t edge,bool end){
    size_t lo=0U,hi=n;
    while(lo<hi){
        size_t mid=lo+(hi-lo)/2U;
        bool before=end?spans[mid].end_ms<=edge:spans[mid].start_ms<edge;
        if(before)lo=mid+1U;else hi=mid;
    }
    return lo;
}
/* Same ordered passes as Rust: local range refinement, collision correction
 * for originally disjoint neighbors only, then all-or-nothing validation. */
bool vr_asr_timing_refine(timing *cues,size_t count,const timing *spans,size_t ns,uint64_t end_limit){
    if(count>MAX_CUES||ns>250000U||(!cues&&count)||(!spans&&ns))return false;
    if(!ns||!count)return true;
    timing *original=malloc(count*sizeof(*original));
    if(!original)return false;
    memcpy(original,cues,count*sizeof(*cues));
    bool monotone=true;
    for(size_t i=1;i<ns;++i){
        if(spans[i-1U].start_ms>spans[i].start_ms||spans[i-1U].end_ms>spans[i].end_ms){monotone=false;break;}
    }
    for(size_t i=0;i<count;++i){
        timing *cue=&cues[i];size_t lo=0U,hi=ns;
        if(monotone){
            lo=partition(spans,ns,cue->start_ms,true);
            hi=partition(spans,ns,cue->end_ms,false);
            if(lo>hi)lo=hi;
        }
        bool found=false;uint64_t a=UINT64_MAX,b=0U;
        for(size_t j=lo;j<hi;++j){
            if(spans[j].start_ms<cue->end_ms&&spans[j].end_ms>cue->start_ms){
                found=true;a=min(a,spans[j].start_ms);b=max(b,spans[j].end_ms);
            }
        }
        if(found){
            uint64_t start=clamp(a,sub(cue->start_ms,SHIFT),add(cue->start_ms,SHIFT));
            uint64_t end=min(clamp(b,sub(cue->end_ms,SHIFT),add(cue->end_ms,SHIFT)),end_limit);
            if(sub(end,start)>=MIN_MS){cue->start_ms=start;cue->end_ms=end;}
        }
    }
    for(size_t i=1;i<count;++i){
        if(original[i-1U].end_ms<=original[i].start_ms&&cues[i-1U].end_ms>cues[i].start_ms){
            uint64_t low=add(cues[i-1U].start_ms,MIN_MS),high=sub(cues[i].end_ms,MIN_MS);
            if(low>high)goto rollback;
            /* Rust divides each operand separately: both odd loses one ms. */
            uint64_t boundary=clamp(cues[i-1U].end_ms/2U+cues[i].start_ms/2U,low,high);
            cues[i-1U].end_ms=boundary;cues[i].start_ms=boundary;
        }
    }
    for(size_t i=0;i<count;++i){
        if(cues[i].end_ms<=cues[i].start_ms||diff(cues[i].start_ms,original[i].start_ms)>SHIFT||
           diff(cues[i].end_ms,original[i].end_ms)>SHIFT)goto rollback;
        if(i&&original[i-1U].end_ms<=original[i].start_ms&&cues[i-1U].end_ms>cues[i].start_ms)goto rollback;
    }
    free(original);return true;
rollback:
    memcpy(cues,original,count*sizeof(*cues));free(original);return true;
}
static int fail(vr_error *e,int status,const char *detail){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",detail);
    return status;
}
static span string(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};}
static bool eq(span s,const char *b){size_t n=strlen(b);return s.s&&s.n==n&&!memcmp(s.s,b,n);}
static yyjson_val *last(yyjson_val *obj,const char *name){
    yyjson_val *key,*v,*r=NULL;size_t i,n;
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,key,v)if(eq(string(key),name))r=v;}
    return r;
}
/* Whole Value number qualification, exact integer variants and bounded
 * decimal significand. Float/exponents outside qualified subset hold. */
static bool read_number(yyjson_val *v,number *out){
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v),i=0U,digits=0U,fraction=0U;
    number x={.denominator=1U};if(!s||!n)return false;
    if(s[i]=='-'){x.negative=true;++i;}
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!x.decimal&&digits){x.decimal=true;continue;}
        if(c<'0'||c>'9')return false;
        unsigned int d=(unsigned int)(c-'0');
        if(x.magnitude>(UINT64_MAX-d)/10U||++digits>20U)return false;
        x.magnitude=x.magnitude*10U+d;
        if(x.decimal){if(++fraction>15U)return false;x.denominator*=10U;}
    }
    if(!digits||(x.decimal&&(digits>15U||!fraction))||
        (!x.decimal&&x.negative&&x.magnitude>UINT64_C(9223372036854775808)))return false;
    if(out)*out=x;
    return true;
}
static bool qualify(yyjson_val *v,unsigned int depth,size_t *nodes){
    if(++*nodes>MAX_NODES)return false;
    if(yyjson_is_raw(v))return read_number(v,NULL);
    if(!yyjson_is_obj(v)&&!yyjson_is_arr(v))return true;
    if(depth>=127U)return false;
    yyjson_val *key,*item;size_t i,n;
    if(yyjson_is_obj(v)){yyjson_obj_foreach(v,i,n,key,item){if(!qualify(item,depth+1U,nodes))return false;}}
    else{yyjson_arr_foreach(v,i,n,item){if(!qualify(item,depth+1U,nodes))return false;}}
    return true;
}
static bool u64(yyjson_val *v,uint64_t *out){
    number x;if(!read_number(v,&x)||x.negative||x.decimal)return false;
    *out=x.magnitude;return true;
}
static bool real(yyjson_val *v,double *out){
    number x;if(!read_number(v,&x))return false;
    double d=(double)x.magnitude/(double)x.denominator;*out=x.negative?-d:d;return true;
}
static int tuple_compare(const void *aa,const void *bb){
    const timing *a=aa,*b=bb;
    if(a->start_ms!=b->start_ms)return a->start_ms<b->start_ms?-1:1;
    return a->end_ms==b->end_ms?0:a->end_ms<b->end_ms?-1:1;
}
/* Exact Rust Option: invalid/unavailable is None, empty is Some([]).
 * Preserve the original possibility of a clipped span ending before its
 * start when both lie just beyond duration. */
typedef bool (*timing_uint_reader)(yyjson_val *,uint64_t *);
static bool parse_spans(yyjson_val *value,uint64_t offset,uint64_t duration,timing *spans,size_t *count,timing_uint_reader read_uint){
    if(!count||!spans)return false;
    *count=0U;yyjson_val *available=last(value,"available"),*rows=last(value,"spans");
    if(!yyjson_is_bool(available)||!yyjson_get_bool(available)||!yyjson_is_arr(rows)||yyjson_arr_size(rows)>MAX_SPANS)return false;
    yyjson_val *row;size_t i,n;
    yyjson_arr_foreach(rows,i,n,row){
        uint64_t a,b;
        if(!read_uint(last(row,"start_ms"),&a)||!read_uint(last(row,"end_ms"),&b)||a>=b||b>add(duration,50U))return false;
        b=min(b,duration);
        if(a>=b)return false;
        if(offset>UINT64_MAX-a||offset>UINT64_MAX-b)return false;
        spans[i]=(timing){offset+a,offset+b};
    }
    *count=yyjson_arr_size(rows);qsort(spans,*count,sizeof(*spans),tuple_compare);return true;
}
static bool timing_value_uint(yyjson_val *value,uint64_t *out){
    if(!yyjson_is_uint(value))return false;
    *out=yyjson_get_uint(value);return true;
}
bool vr_asr_timing_parse_value(yyjson_val *value,uint64_t offset,uint64_t duration,
    vr_asr_timing_span spans[VR_ASR_TIMING_MAX_SPANS],size_t *count){
    return parse_spans(value,offset,duration,spans,count,timing_value_uint);
}
static yyjson_mut_val *span_array(yyjson_mut_doc *d,const timing *values,size_t n){
    yyjson_mut_val *arr=yyjson_mut_arr(d);
    if(!arr)return NULL;
    for(size_t i=0;i<n;++i){
        yyjson_mut_val *tuple=yyjson_mut_arr(d);
        if(!tuple||!yyjson_mut_arr_add_uint(d,tuple,values[i].start_ms)||
           !yyjson_mut_arr_add_uint(d,tuple,values[i].end_ms)||!yyjson_mut_arr_add_val(arr,tuple))return NULL;
    }
    return arr;
}
static bool optional(yyjson_val *v){return !v||yyjson_is_null(v);}
/* Synthetic typed SubtitleCue fixture uses object-form Value input.
 * Positional typed rows are outside this fixture supported subset. */
static bool typed_cue(yyjson_val *row,timing *t,size_t *budget){
    if(!yyjson_is_obj(row)||!u64(last(row,"start_ms"),&t->start_ms)||!u64(last(row,"end_ms"),&t->end_ms))return false;
    span text=string(last(row,"text"));
    yyjson_val *s=last(row,"secondary_text"),*conf=last(row,"confidence");span secondary=string(s);
    double x;
    if(!text.s||(!optional(s)&&!secondary.s)||(!optional(conf)&&!real(conf,&x)))return false;
    if(*budget>OUTPUT_MAX-160U)return false;
    *budget+=160U;
    if(text.n>(OUTPUT_MAX-*budget)/6U)return false;
    *budget+=text.n*6U;
    if(secondary.n>(OUTPUT_MAX-*budget)/6U)return false;
    *budget+=secondary.n*6U;
    return true;
}
static yyjson_mut_val *cue_array(yyjson_mut_doc *d,yyjson_val *rows,const timing *times){
    yyjson_mut_val *arr=yyjson_mut_arr(d);if(!arr)return NULL;
    yyjson_val *row;size_t i,n;
    yyjson_arr_foreach(rows,i,n,row){
        span text=string(last(row,"text")),sec=string(last(row,"secondary_text"));
        yyjson_val *confidence=last(row,"confidence");double x;
        yyjson_mut_val *v=yyjson_mut_obj(d);
        if(!v||!yyjson_mut_obj_add_uint(d,v,"start_ms",times[i].start_ms)||
           !yyjson_mut_obj_add_uint(d,v,"end_ms",times[i].end_ms)||
           !yyjson_mut_obj_add_strncpy(d,v,"text",text.s,text.n))return NULL;
        if(sec.s){if(!yyjson_mut_obj_add_strncpy(d,v,"secondary_text",sec.s,sec.n))return NULL;}
        else if(!yyjson_mut_obj_add_null(d,v,"secondary_text"))return NULL;
        if(!optional(confidence)&&(!real(confidence,&x)||!yyjson_mut_obj_add_real(d,v,"confidence",x)))return NULL;
        if(!yyjson_mut_arr_add_val(arr,v))return NULL;
    }
    return arr;
}
int vr_subtitle_asr_timing(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic timing input exceeds bounds");
    yyjson_doc *doc=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return fail(error,400,"synthetic timing JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(doc);
    span op=string(last(root,"op"));size_t nodes=0U;
    int status=503;yyjson_mut_doc *out=NULL;yyjson_mut_val *body=NULL;
    timing spans[MAX_SPANS],*cues=NULL;size_t ns=0U,nc=0U;
    if(!qualify(root,0U,&nodes))goto done;
    if(eq(op,"parse")){
        uint64_t offset,duration;yyjson_val *value=last(root,"value");
        if(!value||!u64(last(root,"offset"),&offset)||!u64(last(root,"duration"),&duration))goto done;
        bool found=parse_spans(value,offset,duration,spans,&ns,u64);
        out=yyjson_mut_doc_new(NULL);
        if(out)body=found?span_array(out,spans,ns):yyjson_mut_null(out);
    }else if(eq(op,"refine")){
        uint64_t end_limit;
        yyjson_val *raw_spans=last(root,"spans"),*rows=last(root,"cues"),*row;
        size_t i,n,budget=2U;
        if(!yyjson_is_arr(raw_spans)||!yyjson_is_arr(rows)||!u64(last(root,"end_limit"),&end_limit))goto done;
        ns=yyjson_arr_size(raw_spans);nc=yyjson_arr_size(rows);
        if(ns>MAX_SPANS||nc>MAX_CUES)goto done;
        yyjson_arr_foreach(raw_spans,i,n,row){
            if(!yyjson_is_arr(row)||yyjson_arr_size(row)!=2U||
               !u64(yyjson_arr_get(row,0),&spans[i].start_ms)||!u64(yyjson_arr_get(row,1),&spans[i].end_ms))goto done;
        }
        cues=calloc(nc?nc:1U,sizeof(*cues));if(!cues){status=500;goto done;}
        yyjson_arr_foreach(rows,i,n,row)if(!typed_cue(row,&cues[i],&budget))goto done;
        if(!vr_asr_timing_refine(cues,nc,spans,ns,end_limit)){status=500;goto done;}
        out=yyjson_mut_doc_new(NULL);
        if(out)body=cue_array(out,rows,cues);
    }else goto done;
    if(!body){status=500;goto done;}
    yyjson_mut_doc_set_root(out,body);
    size_t bytes=0U;
    *response=yyjson_mut_write(out,0U,&bytes);
    if(!*response){status=500;goto done;}
    if(bytes>OUTPUT_MAX){free(*response);*response=NULL;status=503;goto done;}
    status=200;
done:
    free(cues);yyjson_mut_doc_free(out);yyjson_doc_free(doc);
    if(status!=200)return fail(error,status,status==503?"synthetic timing outside qualified bounds":"unable to project native timing");
    vr_error_clear(error);return 200;
}
