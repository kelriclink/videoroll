#include "videoroll/render_event_cache.h"
#include "render_event_cache_plan.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#define INPUT_MAX (8U*1024U*1024U)
#define MAX_NODES 1000000U
#define MAX_RAW_BOUNDARIES 250000U
typedef struct {const char *s;size_t n;} span;
typedef struct {uint64_t *v;size_t n,cap;} boundaries;
/* Qualified parser result: NONE is original parse failure, HOLD is
 * syntactically numeric but outside the tested native subset. */
typedef enum {NONE,VALID,HOLD} numeric;
typedef struct {uint64_t magnitude,denominator;bool negative,decimal;} number;
static int fail(vr_error *e,int status,const char *detail){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",detail);return status;
}
static span string(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};}
static bool eq(span s,const char *b){size_t n=strlen(b);return s.s&&s.n==n&&!memcmp(s.s,b,n);}
static yyjson_val *last(yyjson_val *obj,const char *name){
    yyjson_val *key,*v,*r=NULL;size_t i,n;
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,key,v)if(eq(string(key),name))r=v;}
    return r;
}
static bool read_number(yyjson_val *v,number *out){
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v),i=0U,digits=0U,fraction=0U;
    number x={.denominator=1U};if(!s||!n)return false;
    if(s[i]=='-'){x.negative=true;++i;}
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!x.decimal&&digits){x.decimal=true;continue;}
        if(c<'0'||c>'9')return false;
        unsigned int d=(unsigned int)(c-'0');if(x.magnitude>(UINT64_MAX-d)/10U||++digits>20U)return false;
        x.magnitude=x.magnitude*10U+d;if(x.decimal){if(++fraction>15U)return false;x.denominator*=10U;}
    }
    if(!digits||(x.decimal&&(digits>15U||!fraction))||(!x.decimal&&x.negative&&x.magnitude>UINT64_C(9223372036854775808)))return false;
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
static bool real(yyjson_val *v,double *out){
    number x;if(!read_number(v,&x))return false;
    double d=(double)x.magnitude/(double)x.denominator;*out=x.negative?-d:d;return true;
}
static bool white(UChar32 c){
    return (c>=9&&c<=13)||c==0x20||c==0x85||c==0xa0||c==0x1680||
      (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static span trim(span s,bool left,bool right){
    size_t a=0U,b=0U;bool found=false;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t at=i;UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);
        if(!white(c)){if(!found)a=(size_t)at;found=true;b=(size_t)i;}
    }
    if(!found)return (span){s.s,0U};
    if(!left)a=0U;
    if(!right)b=s.n;
    return (span){s.s+a,b-a};
}
static bool digit(unsigned char c){return c>='0'&&c<='9';}
/* Rust ASCII whitespace intentionally excludes vertical tab. */
static bool ascii_space(unsigned char c){return c==' '||c=='\t'||c=='\n'||c=='\r'||c=='\f';}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
static size_t find_tag(span s,size_t offset,const char *tag,bool fold){
    size_t len=strlen(tag);
    for(size_t i=offset;i+len<=s.n;++i){
        size_t j=0U;
        for(;j<len;++j){
            unsigned char a=(unsigned char)s.s[i+j],b=(unsigned char)tag[j];
            if(fold)a=lower(a);
            if(a!=b)break;
        }
        if(j==len)return i;
    }
    return s.n;
}
static bool function_tag(span s,const char *tag){
    size_t offset=0U,len=strlen(tag);
    while(offset<s.n){
        size_t found=find_tag(s,offset,tag,true);if(found==s.n)break;
        size_t i=found+len;
        while(i<s.n&&ascii_space((unsigned char)s.s[i]))++i;
        if(i<s.n&&s.s[i]=='(')return true;
        offset=i;
    }
    return false;
}
static bool karaoke_tag(span s,const char *tag){
    size_t offset=0U,len=strlen(tag);
    while(offset<s.n){
        size_t found=find_tag(s,offset,tag,false);if(found==s.n)break;
        size_t i=found+len;
        while(i<s.n&&ascii_space((unsigned char)s.s[i]))++i;
        if(i<s.n&&digit((unsigned char)s.s[i]))return true;
        offset=i;
    }
    return false;
}
static bool prefix(span s,const char *tag){size_t n=strlen(tag);return s.n>=n&&!memcmp(s.s,tag,n);}
/* Rust str::lines: LF, strip preceding CR only for CRLF, no
 * final synthetic empty row. Standalone CR is not a line delimiter. */
static bool next_line(span text,size_t *pos,span *line){
    if(*pos>=text.n)return false;
    size_t begin=*pos,end=begin;
    while(end<text.n&&text.s[end]!='\n')++end;
    *pos=end<text.n?end+1U:end;
    size_t n=end-begin;
    if(end<text.n&&n&&text.s[end-1U]=='\r')--n;
    *line=(span){text.s+begin,n};return true;
}
static bool dialogue_fields(span line,span fields[10]){
    if(!prefix(line,"Dialogue:"))return false;
    span s=trim((span){line.s+9U,line.n-9U},true,false);
    size_t n=0U,begin=0U;
    for(size_t i=0;i<s.n&&n<9U;++i){
        if(s.s[i]==','){fields[n++]=(span){s.s+begin,i-begin};begin=i+1U;}
    }
    if(n!=9U)return false;
    fields[9]=(span){s.s+begin,s.n-begin};return true;
}
static bool ass_static(span text){
    static const char *const functions[]={"\\t","\\move","\\fad","\\fade"};
    static const char *const karaoke[]={"\\k","\\K","\\kf","\\ko","\\kt"};
    for(size_t i=0;i<sizeof(functions)/sizeof(functions[0]);++i)if(function_tag(text,functions[i]))return false;
    for(size_t i=0;i<sizeof(karaoke)/sizeof(karaoke[0]);++i)if(karaoke_tag(text,karaoke[i]))return false;
    span line,fields[10];size_t pos=0U;
    while(next_line(text,&pos,&line)){
        if(dialogue_fields(line,fields)&&trim(fields[8],true,true).n)return false;
    }
    return true;
}
/* Rust f64::from_str decimal grammar. A valid exponent spelling or
 * longer significand is an explicit hold, not a fabricated parse failure.
 * Nonfinite spellings are NONE here because all call sites require finite.
 * No component trimming after outer trim. */
static numeric decimal(span s,double *out){
    if(!s.n)return NONE;
    size_t i=0U,digits=0U,fraction=0U;
    bool negative=false,dot=false,exponent=false,too_long=false;uint64_t magnitude=0U,denominator=1U;
    if(s.s[i]=='+'||s.s[i]=='-'){negative=s.s[i]=='-';++i;}
    for(;i<s.n;++i){
        unsigned char c=(unsigned char)s.s[i];
        if(c=='.'&&!dot){dot=true;continue;}
        if(!digit(c))break;
        if(++digits>15U)too_long=true;
        if(dot){++fraction;if(fraction>15U)too_long=true;}
        if(!too_long){magnitude=magnitude*10U+(uint64_t)(c-'0');if(dot)denominator*=10U;}
    }
    if(!digits)return NONE;
    if(i<s.n&&(s.s[i]=='e'||s.s[i]=='E')){
        exponent=true;++i;if(i<s.n&&(s.s[i]=='+'||s.s[i]=='-'))++i;
        size_t start=i;while(i<s.n&&digit((unsigned char)s.s[i]))++i;
        if(i==start)return NONE;
    }
    if(i!=s.n)return NONE;
    if(too_long||exponent)return HOLD;
    double x=(double)magnitude/(double)denominator;*out=negative?-x:x;return VALID;
}
static bool unsigned_decimal(span s,uint64_t *out){
    size_t i=0U;if(s.n&&s.s[0]=='+')++i;
    if(i==s.n)return false;
    uint64_t x=0U;
    for(;i<s.n;++i){
        unsigned char c=(unsigned char)s.s[i];if(!digit(c))return false;
        unsigned int d=(unsigned int)(c-'0');if(x>(UINT64_MAX-d)/10U)return false;x=x*10U+d;
    }
    *out=x;return true;
}
static numeric rational(span s,double *fps){
    s=trim(s,true,true);size_t slash=0U;while(slash<s.n&&s.s[slash]!='/')++slash;
    if(slash==s.n)return NONE;
    double a,b;numeric n=decimal((span){s.s,slash},&a);
    if(n!=VALID)return n;
    numeric d=decimal((span){s.s+slash+1U,s.n-slash-1U},&b);
    if(d!=VALID)return d;
    if(!isfinite(a)||!isfinite(b)||a<=0.0||b<=0.0)return NONE;
    *fps=a/b;return VALID;
}
static uint64_t round_u64(double x){
    double r=round(x);return r<=0.0?0U:r>=18446744073709551616.0?UINT64_MAX:(uint64_t)r;
}
static numeric timestamp(span s,uint64_t *us){
    s=trim(s,true,true);size_t i=0U,j=0U;
    while(i<s.n&&s.s[i]!=':')++i;
    if(i==s.n)return NONE;
    uint64_t h,m;
    if(!unsigned_decimal((span){s.s,i},&h))return NONE;
    j=i+1U;while(j<s.n&&s.s[j]!=':')++j;
    if(j==s.n||!unsigned_decimal((span){s.s+i+1U,j-i-1U},&m))return NONE;
    double seconds;numeric n=decimal((span){s.s+j+1U,s.n-j-1U},&seconds);
    if(n!=VALID)return n;
    if(m>=60U||!isfinite(seconds)||seconds<0.0||seconds>=60.0)return NONE;
    double total=(double)h*3600.0;total+=(double)m*60.0;total+=seconds;
    if(!isfinite(total)||total<0.0||total>(double)UINT64_MAX/1000000.0)return NONE;
    *us=round_u64(total*1000000.0);return VALID;
}
static bool push_boundary(boundaries *b,uint64_t x,int *status){
    if(b->n>=MAX_RAW_BOUNDARIES){*status=503;return false;}
    if(b->n==b->cap){
        size_t cap=b->cap?b->cap*2U:256U;
        uint64_t *p=realloc(b->v,cap*sizeof(*p));if(!p){*status=500;return false;}b->v=p;b->cap=cap;
    }
    b->v[b->n++]=x;return true;
}
static int boundary_cmp(const void *aa,const void *bb){
    uint64_t a=*(const uint64_t*)aa,b=*(const uint64_t*)bb;return a==b?0:a<b?-1:1;
}
bool vr_render_band_nonoverlapping(const char *ass,size_t size){
    if(size>VR_RENDER_ASS_LIMIT)return false;
    span text={ass,size},line,fields[10];
    size_t pos=0U;
    uint64_t previous_end=0U;
    while(next_line(text,&pos,&line)){
        if(!prefix(line,"Dialogue:"))continue;
        uint64_t start,end;
        if(!dialogue_fields(line,fields)||timestamp(fields[1],&start)!=VALID||
           timestamp(fields[2],&end)!=VALID||end<=start||start<previous_end)return false;
        previous_end=end;
    }
    return true;
}
static yyjson_mut_val *plan_result(yyjson_mut_doc *d,yyjson_mut_val *plan,const char *reason){
    yyjson_mut_val *v=yyjson_mut_obj(d);
    if(!v)return NULL;
    if(plan){if(!yyjson_mut_obj_add_val(d,v,"plan",plan))return NULL;}
    else if(!yyjson_mut_obj_add_null(d,v,"plan"))return NULL;
    if(!yyjson_mut_obj_add_strcpy(d,v,"reason",reason))return NULL;
    return v;
}
size_t vr_render_cache_batch(uint32_t width,uint32_t height,uint64_t budget){
    /* Budget transient PNGs separately from retained textures. Allow for
     * RGBA scanlines, compression overhead and small image metadata. */
    uint64_t pixels=(uint64_t)width*height;
    if(!pixels||pixels>(UINT64_MAX-65536U)/5U)return 1U;
    uint64_t capacity=budget/(5U*pixels+65536U);
    size_t limit=pixels<=320000U?256U:128U;
    if(capacity>limit)return limit;
    return capacity?(size_t)capacity:1U;
}

bool vr_render_cache_worthwhile(const vr_render_cache_plan *plan,uint32_t width,
    uint32_t height,uint64_t budget){
    if(!plan->count||!width||!height)return false;
    size_t batch=vr_render_cache_batch(width,height,budget);
    size_t launches=1U+(plan->count-1U)/batch;
    /* Heuristic milliseconds, excluding encode and composition common to both.
     * Reserve ~0.65 s for blank + first libass startup (short-clip measurements),
     * then charge each further batch. Assume no texture reuse when estimating
     * RGBA raster + PNG encode/decode, and require a 20% margin for variance. */
    double mp=(double)width*height/1e6;
    double live=(double)plan->output_frame_count*(0.20+2.0*mp);
    double cache=300.0+350.0*(double)launches+(double)plan->count*(0.45+14.0*mp)
        +(double)plan->output_frame_count*0.015;
    return cache<=0.8*live;
}

int vr_render_plan_event_cache(const char *ass,size_t size,const char *rate_text,size_t rate_size,
    double duration,vr_render_cache_plan *result){
    *result=(vr_render_cache_plan){0};
    if(size>VR_RENDER_ASS_LIMIT)return 503;
    span text={ass,size},rate={rate_text,rate_size};
    const char *reason=NULL;char dynamic_reason[128];
    boundaries b={0};int status=200;
    if(!ass_static(text)){reason="complex-or-animated-ass";goto encode;}
    double fps;numeric rate_status=rational(rate,&fps);
    if(rate_status==HOLD){status=503;goto done;}
    if(rate_status==NONE){reason="invalid-overlay-frame-rate";goto encode;}
    if(!isfinite(duration)||duration<=0.0){reason="zero-duration-events";goto encode;}
    uint64_t duration_us=round_u64(duration*1000000.0),limit=duration_us?duration_us-1U:0U;
    if(!push_boundary(&b,0U,&status))goto done;
    size_t pos=0U;span line,fields[10];
    while(next_line(text,&pos,&line)){
        if(!dialogue_fields(line,fields))continue;
        uint64_t start,end;
        numeric a=timestamp(fields[1],&start),z=timestamp(fields[2],&end);
        /* Only a pair of Some timestamps is used. If either is known
         * malformed, the original skip is established independently. */
        if(a==NONE||z==NONE)continue;
        if(a==HOLD||z==HOLD){status=503;goto done;}
        if(end<=start)continue;
        if(start<limit&&!push_boundary(&b,start,&status))goto done;
        if(end<limit&&!push_boundary(&b,end,&status))goto done;
    }
    qsort(b.v,b.n,sizeof(*b.v),boundary_cmp);size_t n=0U;
    for(size_t i=0;i<b.n;++i)if(!n||b.v[i]!=b.v[n-1U])b.v[n++]=b.v[i];
    if(n<2U){reason="insufficient-event-boundaries";goto encode;}
    if(n>8192U){snprintf(dynamic_reason,sizeof(dynamic_reason),"too-many-states:%zu>8192",n);reason=dynamic_reason;goto encode;}
    double raw_frames=ceil(duration*fps);
    /* Original debug +1 can overflow if the saturating cast reaches max.
     * Hold this unqualified input rather than invent a wrapped plan. */
    if(!isfinite(raw_frames)||raw_frames>=18446744073709551616.0){status=503;goto done;}
    uint64_t frames=(uint64_t)raw_frames+1U;
    if(frames<90U){snprintf(dynamic_reason,sizeof(dynamic_reason),"too-short:%" PRIu64 "<90",frames);reason=dynamic_reason;goto encode;}
    double savings=(double)n/(double)(frames?frames:1U);
    if(savings>0.20){snprintf(dynamic_reason,sizeof(dynamic_reason),"high-churn:%.3f>0.200",savings);reason=dynamic_reason;goto encode;}
    result->boundaries_us=b.v;
    result->count=n;
    result->output_frame_count=frames;
    result->savings_ratio=savings;
    b.v=NULL;
    reason="eligible";
encode:
    snprintf(result->reason,sizeof(result->reason),"%s",reason);
 done:
    free(b.v);
    return status;
}

static int plan_cache(span text,span rate,double duration,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    vr_render_cache_plan result;
    int status=vr_render_plan_event_cache(text.s,text.n,rate.s,rate.n,duration,&result);
    if(status==503)return fail(e,503,"synthetic event cache numerics or boundaries outside qualified bounds");
    yyjson_mut_val *plan=NULL;
    if(status==200&&result.count){
        plan=yyjson_mut_obj(d);yyjson_mut_val *arr=yyjson_mut_arr(d);
        if(!plan||!arr)status=500;
        for(size_t i=0;status==200&&i<result.count;++i)
            if(!yyjson_mut_arr_add_uint(d,arr,result.boundaries_us[i]))status=500;
        if(status==200&&(!yyjson_mut_obj_add_val(d,plan,"boundaries_us",arr)||
           !yyjson_mut_obj_add_uint(d,plan,"output_frame_count",result.output_frame_count)||
           !yyjson_mut_obj_add_real(d,plan,"savings_ratio",result.savings_ratio)))status=500;
    }
    free(result.boundaries_us);
    if(status==200){*body=plan_result(d,plan,result.reason);if(!*body)status=500;}
    return status==500?fail(e,500,"unable to allocate event cache plan"):200;
}

/* Pure projection of render_optimization.rs::prepare_overlay_band.
 * Explicit resource holds bound style/line work. */
#define MAX_BAND_STYLES 512U
#define MAX_BAND_LOGICAL_LINES 50000U
typedef struct {span name;double font,outline;uint32_t margin;} band_style;
static bool same_span(span a,span b){return a.n==b.n&&!memcmp(a.s,b.s,a.n);}
static bool ascii_eq(span s,const char *word){
    size_t n=strlen(word);
    return s.n==n&&find_tag(s,0U,word,true)==0U;
}
static bool split_once(span s,char delimiter,span *left,span *right){
    size_t i=0U;while(i<s.n&&s.s[i]!=delimiter)++i;
    if(i==s.n)return false;
    *left=(span){s.s,i};*right=(span){s.s+i+1U,s.n-i-1U};return true;
}
/* First n-1 fields separated, last field may contain remaining commas. */
static bool split_fields(span s,span *fields,size_t n){
    for(size_t i=0U;i+1U<n;++i){
        span tail;
        if(!split_once(s,',',&fields[i],&tail))return false;
        s=tail;
    }
    fields[n-1U]=s;return true;
}
static bool band_u32(span s,uint32_t *out){
    uint64_t u;
    if(!unsigned_decimal(s,&u)||u>UINT32_MAX)return false;
    *out=(uint32_t)u;return true;
}
static bool band_json_u32(yyjson_val *v,uint32_t *out){
    number x;
    if(!read_number(v,&x)||x.negative||x.decimal||x.magnitude>UINT32_MAX)return false;
    *out=(uint32_t)x.magnitude;return true;
}
static numeric band_float(span s,double *out){
    /* The original Rust style tuple parses NaN/Inf before checking finite.
     * A malformed other field means the whole style is skipped instead. */
    bool negative=s.n&&s.s[0]=='-';
    span base=s;
    if(s.n&&(s.s[0]=='+'||s.s[0]=='-'))base=(span){s.s+1U,s.n-1U};
    if(ascii_eq(base,"nan")){*out=NAN;return VALID;}
    if(ascii_eq(base,"inf")||ascii_eq(base,"infinity")){
        *out=negative?-INFINITY:INFINITY;return VALID;
    }
    return decimal(s,out);
}
static size_t lookup_band_style(const band_style *styles,size_t count,span name){
    for(size_t i=0U;i<count;++i)if(same_span(styles[i].name,name))return i;
    return count;
}
static uint32_t saturate_band_u32(double value){
    if(!(value>0.0))return 0U;
    if(value>=(double)UINT32_MAX)return UINT32_MAX;
    return (uint32_t)value;
}
static uint32_t band_max(uint32_t a,uint32_t b){return a>b?a:b;}
static uint32_t band_min(uint32_t a,uint32_t b){return a<b?a:b;}
int vr_render_prepare_band(const char *ass,size_t size,uint32_t width,uint32_t height,
                          char **result,size_t *script_size,uint32_t *band_height){
    band_style *styles=NULL;char *script=NULL;
    int status=200;
    *result=NULL;
    *script_size=0;
    *band_height=height;
    if(size>VR_RENDER_ASS_LIMIT)return 503;
    span text={ass,size};
    if(!width||!height)goto none;
    static const char *const functions[]={"\\pos","\\move","\\org","\\clip","\\iclip"};
    for(size_t i=0U;i<sizeof(functions)/sizeof(functions[0]);++i)
        if(function_tag(text,functions[i]))goto none;
    for(unsigned int i=1U;i<=9U;++i){
        char an[]="\\an0",p[]="\\p0";
        an[3]=(char)('0'+i);p[2]=(char)('0'+i);
        if(find_tag(text,0U,an,true)!=text.n||find_tag(text,0U,p,true)!=text.n)goto none;
    }
    span line,key,value;size_t pos=0U;bool got_x=false,match_y=false;
    uint32_t res_x=0U;
    while(next_line(text,&pos,&line)){
        if(!split_once(line,':',&key,&value))continue;
        key=trim(key,true,true);value=trim(value,true,true);
        uint32_t resolution;
        if(!got_x&&ascii_eq(key,"playresx")&&band_u32(value,&resolution)){
            res_x=resolution;got_x=true;
        }
        if(ascii_eq(key,"playresy")&&band_u32(value,&resolution)&&resolution==height)match_y=true;
    }
    if(!got_x||res_x!=width||!match_y)goto none;
    styles=calloc(MAX_BAND_STYLES,sizeof(*styles));
    if(!styles){status=500;goto done;}
    size_t count=0U;
    pos=0U;
    while(next_line(text,&pos,&line)){
        if(!prefix(line,"Style: "))continue;
        span fields[23];
        if(!split_fields((span){line.s+7U,line.n-7U},fields,23U))continue;
        span name=trim(fields[0],true,true);
        double font=0.0,outline=0.0;
        uint32_t alignment=0U,margin=0U;
        numeric f=band_float(trim(fields[2],true,true),&font);
        numeric o=band_float(trim(fields[16],true,true),&outline);
        if(f==NONE||o==NONE||!band_u32(trim(fields[18],true,true),&alignment)||
           !band_u32(trim(fields[21],true,true),&margin))continue;
        if(f==HOLD||o==HOLD){status=503;goto done;}
        if(!isfinite(font)||!isfinite(outline)||alignment<1U||alignment>3U)goto none;
        size_t index=lookup_band_style(styles,count,name);
        if(index==count){if(count>=MAX_BAND_STYLES){status=503;goto done;}++count;}
        styles[index]=(band_style){name,font>1.0?font:1.0,outline>0.0?outline:0.0,margin};
    }
    size_t default_style=lookup_band_style(styles,count,(span){"Default",7U});
    if(default_style==count)goto none;
    double required=0.0;
    size_t logical_count=0U;
    pos=0U;
    while(next_line(text,&pos,&line)){
        if(!prefix(line,"Dialogue:"))continue;
        span f[10];
        if(!split_fields(line,f,10U))continue;
        size_t current=lookup_band_style(styles,count,trim(f[3],true,true));
        if(current==count)current=default_style;
        uint32_t event_margin;
        if(!band_u32(trim(f[7],true,true),&event_margin))goto none;
        uint32_t margin=band_max(styles[current].margin,event_margin);
        double sum=0.0;
        span tail=f[9];
        for(;;){
            if(++logical_count>MAX_BAND_LOGICAL_LINES){status=503;goto done;}
            size_t end=find_tag(tail,0U,"\\N",false);
            span logical={tail.s,end},requested={NULL,0U};
            size_t from=0U;
            while(from<logical.n){
                size_t reset=find_tag(logical,from,"{\\r",false);
                if(reset==logical.n)break;
                size_t start=reset+3U;
                size_t close=find_tag(logical,start,"}",false);
                if(close==logical.n)break;
                span name={logical.s+start,close-start};
                name.n=find_tag(name,0U,"\\",false);
                name=trim(name,true,true);
                if(name.n)requested=name; /* Last nonempty even if unknown. */
                from=close+1U;
            }
            if(requested.s){
                size_t index=lookup_band_style(styles,count,requested);
                if(index!=count)current=index;
            }
            const band_style *style=&styles[current];
            margin=band_max(margin,style->margin);
            sum+=style->font*1.22+style->outline*2.0;
            if(end==tail.n)break;
            tail=(span){tail.s+end+2U,tail.n-end-2U};
        }
        double extent=sum+(double)margin+32.0;
        if(extent>required)required=extent;
    }
    uint32_t min_band=band_max(96U,band_min(saturate_band_u32(round((double)height*0.12)),192U));
    uint32_t band=band_min(height,band_max(min_band,saturate_band_u32(required+1.0)));
    if(band%2U&&band<height)++band;
    if((double)band>=(double)height*0.85)goto none;
    /* Replacing one key costs at most 20 bytes, plus final LF. */
    script=malloc(text.n+64U);if(!script){status=500;goto done;}
    size_t used=0U;bool replaced=false;
    pos=0U;
    while(next_line(text,&pos,&line)){
        if(!replaced&&split_once(line,':',&key,&value)&&ascii_eq(trim(key,true,true),"playresy")){
            int n=snprintf(script+used,text.n+64U-used,"PlayResY: %" PRIu32,band);
            if(n<0||(size_t)n>=text.n+64U-used){status=500;goto done;}
            used+=(size_t)n;replaced=true;
        }else{
            if(line.n>=text.n+64U-used){status=500;goto done;}
            memcpy(script+used,line.s,line.n);used+=line.n;
        }
        script[used++]='\n';
    }
    script[used]='\0';
    *band_height=band;
    *script_size=used;
    *result=script;
    script=NULL;
 none:
 done:
    free(script);free(styles);
    return status;
}

static int prepare_band(span text,uint32_t width,uint32_t height,
                        yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    char *script=NULL;
    size_t size;
    uint32_t band;
    int status=vr_render_prepare_band(text.s,text.n,width,height,&script,&size,&band);
    if(status==200){
        *body=script?yyjson_mut_obj(d):yyjson_mut_null(d);
        if(!*body||(script&&(!yyjson_mut_obj_add_uint(d,*body,"height",band)||
           !yyjson_mut_obj_add_val(d,*body,"script",yyjson_mut_strncpy(d,script,size)))))status=500;
    }
    free(script);
    if(status==503)return fail(e,503,"synthetic band styles, numerics or logical rows outside qualified bounds");
    if(status==500)return fail(e,500,"unable to allocate synthetic overlay band projection");
    return status;
}


/* Dormant synthetic ffprobe-style metadata projection and rate calculation.
 * Only caller-supplied fictional JSON; no probe/process/device/media workload. */
typedef struct {
    uint32_t width,height,bit_depth;
    double duration,fps;
    span rate,pixel_format;
    yyjson_val *stream;
} synthetic_render_info;
typedef enum {INFO_OK,INFO_NO_STREAM,INFO_NO_DURATION,INFO_BAD_DIMENSIONS,INFO_HOLD} info_result;
static bool json_u64_exact(yyjson_val *v,uint64_t *out){
    number x;
    if(!read_number(v,&x)||x.negative||x.decimal)return false;
    *out=x.magnitude;return true;
}
static yyjson_val *first_video_stream(yyjson_val *probe){
    yyjson_val *streams=last(probe,"streams"),*row;size_t i,n;
    if(yyjson_is_arr(streams)){
        yyjson_arr_foreach(streams,i,n,row)
            if(eq(string(last(row,"codec_type")),"video"))return row;
    }
    return NULL;
}
static uint32_t clamped_dim(yyjson_val *stream,const char *key){
    uint64_t n;
    if(!json_u64_exact(last(stream,key),&n))return 0U;
    return n>UINT32_MAX?UINT32_MAX:(uint32_t)n;
}
static uint32_t pixel_depth(span pixel_format,yyjson_val *raw){
    uint64_t n;
    uint32_t depth=0U;
    span text=string(raw);
    if(text.s)(void)band_u32(text,&depth);
    else if(json_u64_exact(raw,&n))depth=(uint32_t)n; /* Rust u64 as u32 wraps. */
    if(depth>=8U&&depth<=16U)return depth;
    span pixel=trim(pixel_format,true,true);
    if(find_tag(pixel,0U,"p010",true)!=pixel.n||find_tag(pixel,0U,"p10le",true)!=pixel.n)return 10U;
    if(find_tag(pixel,0U,"p012",true)!=pixel.n||find_tag(pixel,0U,"p12le",true)!=pixel.n)return 12U;
    if(find_tag(pixel,0U,"p016",true)!=pixel.n||find_tag(pixel,0U,"p16le",true)!=pixel.n)return 16U;
    static const unsigned int depths[]={16U,14U,12U,10U,9U};
    for(size_t i=0U;i<sizeof(depths)/sizeof(depths[0]);++i){
        char tag[8];int nchar=snprintf(tag,sizeof(tag),"p%u",depths[i]);
        if(nchar>0&&find_tag(pixel,0U,tag,true)!=pixel.n)return depths[i];
    }
    static const char *const rgb[]={"rgb48","bgr48","rgba64","bgra64"};
    for(size_t i=0U;i<sizeof(rgb)/sizeof(rgb[0]);++i)
        if(find_tag(pixel,0U,rgb[i],true)==0U&&pixel.n>=strlen(rgb[i]))return 16U;
    return 8U;
}
static info_result read_synthetic_render_info(yyjson_val *probe,synthetic_render_info *out){
    synthetic_render_info x={0};
    x.stream=first_video_stream(probe);
    if(!x.stream)return INFO_NO_STREAM;
    yyjson_val *raw=last(last(probe,"format"),"duration");
    span duration=string(raw);
    if(duration.s){
        numeric result=band_float(duration,&x.duration);
        if(result==HOLD)return INFO_HOLD;
        if(result!=VALID)return INFO_NO_DURATION;
    }else if(!real(raw,&x.duration))return INFO_NO_DURATION;
    if(!isfinite(x.duration)||x.duration<=0.0)return INFO_NO_DURATION;
    x.pixel_format=string(last(x.stream,"pix_fmt"));
    if(!x.pixel_format.s)x.pixel_format=(span){"yuv420p",7U};
    x.bit_depth=pixel_depth(x.pixel_format,last(x.stream,"bits_per_raw_sample"));
    static const char *const rates[]={"avg_frame_rate","r_frame_rate"};
    x.rate=(span){"30/1",4U};x.fps=30.0;
    for(size_t i=0U;i<sizeof(rates)/sizeof(rates[0]);++i){
        span rate=string(last(x.stream,rates[i]));
        if(!rate.s)continue;
        double fps;
        numeric result=rational(rate,&fps);
        if(result==HOLD)return INFO_HOLD;
        if(result==VALID){x.rate=rate;x.fps=fps;break;}
    }
    x.width=clamped_dim(x.stream,"width");x.height=clamped_dim(x.stream,"height");
    if(!x.width||!x.height)return INFO_BAD_DIMENSIONS;
    *out=x;return INFO_OK;
}
static int synthetic_info_body(yyjson_val *probe,yyjson_mut_doc *doc,yyjson_mut_val **body,vr_error *e){
    synthetic_render_info x;
    switch(read_synthetic_render_info(probe,&x)){
        case INFO_NO_STREAM:return fail(e,503,"ffprobe video stream missing");
        case INFO_NO_DURATION:return fail(e,503,"ffprobe video duration missing");
        case INFO_BAD_DIMENSIONS:return fail(e,503,"ffprobe video dimensions invalid");
        case INFO_HOLD:return fail(e,503,"synthetic render metadata numeric outside qualified bounds");
        case INFO_OK:break;
    }
    *body=yyjson_mut_obj(doc);
    if(!*body||!yyjson_mut_obj_add_uint(doc,*body,"width",x.width)||
       !yyjson_mut_obj_add_uint(doc,*body,"height",x.height)||
       !yyjson_mut_obj_add_real(doc,*body,"duration_seconds",x.duration)||
       !yyjson_mut_obj_add_uint(doc,*body,"bit_depth",x.bit_depth)||
       !yyjson_mut_obj_add_val(doc,*body,"frame_rate",yyjson_mut_strncpy(doc,x.rate.s,x.rate.n))||
       !yyjson_mut_obj_add_val(doc,*body,"pixel_format",yyjson_mut_strncpy(doc,x.pixel_format.s,x.pixel_format.n)))
        return fail(e,500,"unable to allocate synthetic render metadata projection");
    return 200;
}
static bool optional_value(yyjson_val *v){return !v||yyjson_is_null(v);}
static int synthetic_adaptive_bitrate(bool av1,yyjson_val *profile,yyjson_val *probe,
                                      yyjson_mut_doc *doc,yyjson_mut_val **body,vr_error *e){
    span codec=string(last(profile,"video_codec"));
    yyjson_val *quality=last(profile,"video_crf"),*control_value=last(profile,"rate_control");
    span control=string(control_value);
    uint64_t q;
    if(!yyjson_is_obj(profile)||!codec.s||
       (!optional_value(quality)&&(!json_u64_exact(quality,&q)||q>UINT8_MAX))||
       (!optional_value(control_value)&&!control.s))
        return fail(e,503,"synthetic render profile outside qualified typed fields");
    double bpp;
    if(av1){
        if(!eq(codec,"av1")||!optional_value(quality)||(control.s&&!eq(control,"auto")))goto none;
        bpp=0.016;
    }else{
        if(!eq(control,"auto"))goto none;
        if(eq(codec,"hevc")||eq(codec,"h265"))bpp=0.024;
        else if(eq(codec,"h264")||eq(codec,"avc"))bpp=0.032;
        else goto none;
    }
    synthetic_render_info x;
    info_result result=read_synthetic_render_info(probe,&x);
    if(result==INFO_HOLD)return fail(e,503,"synthetic render metadata numeric outside qualified bounds");
    if(result!=INFO_OK)goto none;
    yyjson_val *rate_value=last(x.stream,"bit_rate");
    uint64_t source;
    span rate=string(rate_value);
    if(!json_u64_exact(rate_value,&source)&&(!rate.s||!unsigned_decimal(rate,&source)))goto none;
    if(!source||source>UINT64_C(120000000)||!isfinite(x.fps)||x.fps<=0.0||x.fps>240.0)goto none;
    double raw_floor=ceil((double)x.width*(double)x.height*x.fps*bpp);
    uint64_t floor=raw_floor>=18446744073709551616.0?UINT64_MAX:(uint64_t)raw_floor;
    uint64_t scaled=source*3U,headroom=scaled/2U+scaled%2U;
    uint64_t target=headroom>floor?headroom:floor;
    if(target<250000U)target=250000U;
    if(target>120000000U)target=120000000U;
    target=(target/1000U+(target%1000U!=0U?1U:0U))*1000U;
    *body=yyjson_mut_uint(doc,target);
    return *body?200:fail(e,500,"unable to allocate synthetic adaptive rate");
none:
    *body=yyjson_mut_null(doc);
    return *body?200:fail(e,500,"unable to allocate synthetic adaptive rate");
}


/* Pure synthetic queue cost and aging score from the original Rust functions.
 * No clock, queue, device, ticket or admission state is read or changed. */
static double cost_clamp(double value,double low,double high){
    if(value<low)return low;
    if(value>high)return high;
    return value;
}
static int estimated_cost_body(yyjson_val *profile,yyjson_val *probe,
                               yyjson_mut_doc *doc,yyjson_mut_val **body,vr_error *e){
    span codec=string(last(profile,"video_codec"));
    if(!yyjson_is_obj(profile)||!codec.s)return fail(e,503,"synthetic cost codec outside qualified typed fields");
    double duration=1800.0,parsed=0.0;
    span duration_text=string(last(last(probe,"format"),"duration"));
    if(duration_text.s){
        numeric n=band_float(duration_text,&parsed);
        if(n==HOLD)return fail(e,503,"synthetic cost duration outside qualified numerics");
        if(n==VALID&&isfinite(parsed)&&parsed>0.0)duration=parsed;
    }
    yyjson_val *stream=first_video_stream(probe);
    double width=1920.0,height=1080.0,fps=30.0;
    if(stream){
        if(real(last(stream,"width"),&parsed))width=parsed;
        if(real(last(stream,"height"),&parsed))height=parsed;
        span rate=string(last(stream,"avg_frame_rate")),a,b;
        /* The estimate parses an unrestricted signed ratio without trim.
         * This deliberately differs from render_info's positive rational parser. */
        if(rate.s&&split_once(rate,'/',&a,&b)){
            double numerator=0.0,denominator=0.0;
            numeric an=band_float(a,&numerator),bn=band_float(b,&denominator);
            if(an!=NONE&&bn!=NONE){
                if(an==HOLD||bn==HOLD)return fail(e,503,"synthetic cost frame rate outside qualified numerics");
                if(isfinite(numerator)&&isfinite(denominator)&&denominator!=0.0){
                    double f=numerator/denominator;
                    if(isfinite(f)&&f>0.0)fps=f;
                }
            }
        }
    }
    double pixels=width*height;
    double codec_factor=find_tag(codec,0U,"av1",true)!=codec.n?1.0:0.8;
    double estimate=duration/2.5;
    estimate*=cost_clamp(pixels/(1920.0*1080.0),0.25,16.0);
    estimate*=cost_clamp(fps/30.0,0.5,4.0);
    estimate*=codec_factor;
    estimate=cost_clamp(estimate,1.0,86400.0);
    if(!isfinite(estimate))return fail(e,503,"synthetic cost arithmetic outside qualified numerics");
    *body=yyjson_mut_real(doc,estimate);
    return *body?200:fail(e,500,"unable to allocate synthetic render cost");
}
static bool json_i64_exact(yyjson_val *v,int64_t *out){
    number x;
    if(!read_number(v,&x)||x.decimal)return false;
    if(x.negative){
        if(x.magnitude==0U||x.magnitude>UINT64_C(9223372036854775808))return false;
        *out=x.magnitude==UINT64_C(9223372036854775808)?INT64_MIN:-(int64_t)x.magnitude;
    }else{
        if(x.magnitude>(uint64_t)INT64_MAX)return false;
        *out=(int64_t)x.magnitude;
    }
    return true;
}
static int render_score_body(yyjson_val *root,yyjson_mut_doc *doc,yyjson_mut_val **body,vr_error *e){
    int64_t now;
    double seconds;
    if(!json_i64_exact(last(root,"now_ms"),&now)||!real(last(root,"seconds"),&seconds)||!isfinite(seconds))
        return fail(e,503,"synthetic render score outside qualified typed fields");
    int64_t delta=(int64_t)(cost_clamp(seconds,0.0,1200.0)*1000.0);
    int64_t score=now>INT64_MAX-delta?INT64_MAX:now+delta;
    *body=yyjson_mut_int(doc,score);
    return *body?200:fail(e,500,"unable to allocate synthetic render score");
}

int vr_render_event_cache(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic event cache input exceeds qualified bounds");
    yyjson_doc *doc=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return fail(error,400,"synthetic event cache JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(doc);span op=string(last(root,"op"));size_t nodes=0U;
    int status=503;yyjson_mut_doc *out=NULL;yyjson_mut_val *body=NULL;
    if(!qualify(root,0U,&nodes)){status=fail(error,503,"synthetic event cache Value outside qualified bounds");goto done;}
    out=yyjson_mut_doc_new(NULL);if(!out){status=fail(error,500,"unable to allocate event cache projection");goto done;}
    span text=string(last(root,"text"));
    if(eq(op,"static")&&text.s){body=yyjson_mut_bool(out,ass_static(text));status=body?200:500;}
    else if(eq(op,"estimated_cost")){
        status=estimated_cost_body(last(root,"profile"),last(root,"probe"),out,&body,error);
        if(status!=200)goto done;
    }
    else if(eq(op,"render_score")){
        status=render_score_body(root,out,&body,error);
        if(status!=200)goto done;
    }
    else if(eq(op,"render_info")){
        status=synthetic_info_body(last(root,"probe"),out,&body,error);
        if(status!=200)goto done;
    }
    else if(eq(op,"adaptive_av1")||eq(op,"adaptive_nvenc")){
        status=synthetic_adaptive_bitrate(eq(op,"adaptive_av1"),last(root,"profile"),last(root,"probe"),out,&body,error);
        if(status!=200)goto done;
    }
    else if(eq(op,"band")&&text.s){
        uint32_t width,height;
        if(!band_json_u32(last(root,"width"),&width)||!band_json_u32(last(root,"height"),&height)){
            status=fail(error,503,"synthetic band dimensions outside qualified bounds");goto done;
        }
        status=prepare_band(text,width,height,out,&body,error);
        if(status!=200)goto done;
    }
    else if(eq(op,"plan")&&text.s){
        span rate=string(last(root,"rate"));double duration;
        if(!rate.s||!real(last(root,"duration"),&duration)){status=fail(error,503,"synthetic plan inputs outside qualified bounds");goto done;}
        status=plan_cache(text,rate,duration,out,&body,error);
        if(status!=200)goto done;
    }else if(eq(op,"rate")&&text.s){
        double fps;numeric n=rational(text,&fps);
        if(n==HOLD){status=fail(error,503,"synthetic rate outside qualified bounds");goto done;}
        body=n==VALID?yyjson_mut_real(out,fps):yyjson_mut_null(out);status=body?200:500;
    }else if(eq(op,"timestamp")&&text.s){
        uint64_t us;numeric n=timestamp(text,&us);
        if(n==HOLD){status=fail(error,503,"synthetic timestamp outside qualified bounds");goto done;}
        body=n==VALID?yyjson_mut_uint(out,us):yyjson_mut_null(out);status=body?200:500;
    }else{status=fail(error,503,"synthetic event cache operation outside qualified bounds");goto done;}
    if(status!=200){status=fail(error,500,"unable to allocate event cache projection");goto done;}
    yyjson_mut_doc_set_root(out,body);
    *response=yyjson_mut_write(out,0U,NULL);
    if(!*response){status=fail(error,500,"unable to encode event cache projection");goto done;}
    vr_error_clear(error);
done:yyjson_mut_doc_free(out);yyjson_doc_free(doc);return status;
}
