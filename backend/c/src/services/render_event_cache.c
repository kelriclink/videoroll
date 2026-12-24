#include "videoroll/render_event_cache.h"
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
static yyjson_mut_val *plan_result(yyjson_mut_doc *d,yyjson_mut_val *plan,const char *reason){
    yyjson_mut_val *v=yyjson_mut_obj(d);
    if(!v)return NULL;
    if(plan){if(!yyjson_mut_obj_add_val(d,v,"plan",plan))return NULL;}
    else if(!yyjson_mut_obj_add_null(d,v,"plan"))return NULL;
    if(!yyjson_mut_obj_add_strcpy(d,v,"reason",reason))return NULL;
    return v;
}
static int plan_cache(span text,span rate,double duration,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    const char *reason=NULL;char dynamic_reason[128];
    yyjson_mut_val *plan=NULL;boundaries b={0};int status=200;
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
    plan=yyjson_mut_obj(d);yyjson_mut_val *arr=yyjson_mut_arr(d);
    if(!plan||!arr){status=500;goto done;}
    for(size_t i=0;i<n;++i)if(!yyjson_mut_arr_add_uint(d,arr,b.v[i])){status=500;goto done;}
    if(!yyjson_mut_obj_add_val(d,plan,"boundaries_us",arr)||
       !yyjson_mut_obj_add_uint(d,plan,"output_frame_count",frames)||
       !yyjson_mut_obj_add_real(d,plan,"savings_ratio",savings)){status=500;goto done;}
    reason="eligible";
encode:
    *body=plan_result(d,plan,reason);if(!*body)status=500;
done:
    free(b.v);
    if(status==503)return fail(e,503,"synthetic event cache numerics or boundaries outside qualified bounds");
    if(status==500)return fail(e,500,"unable to allocate event cache plan");
    return 200;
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
