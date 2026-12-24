#include "videoroll/echo_text_diagnostics.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <string.h>
#define INPUT_MAX (1024U*1024U)
#define TAIL_MAX 65536U
#define FULL_MAX 65536U
typedef struct {const char *s;size_t n;} span;
typedef enum {NONE,VALID,HOLD} numeric;
static int fail(vr_error *e,int status,const char *msg){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);
    return status;
}
static span string(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};}
static bool eq(span a,const char *b){size_t n=strlen(b);return a.s&&a.n==n&&!memcmp(a.s,b,n);}
static bool prefix(span a,const char *b){size_t n=strlen(b);return a.n>=n&&!memcmp(a.s,b,n);}
static yyjson_val *last(yyjson_val *obj,const char *name){
    yyjson_val *k,*v,*out=NULL;size_t i,n;
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,k,v){if(eq(string(k),name))out=v;}}
    return out;
}
static bool contains(span s,const char *tag){
    size_t n=strlen(tag);
    for(size_t i=0U;i+n<=s.n;++i)if(!memcmp(s.s+i,tag,n))return true;
    return false;
}
static bool next_line(span s,size_t *pos,span *line){
    if(*pos>=s.n)return false;
    size_t begin=*pos,end=begin;
    while(end<s.n&&s.s[end]!='\n')++end;
    *pos=end<s.n?end+1U:end;
    size_t n=end-begin;
    if(end<s.n&&n&&s.s[end-1U]=='\r')--n;
    *line=(span){s.s+begin,n};return true;
}
static bool split_once(span s,char sep,span *a,span *b){
    size_t i=0U;while(i<s.n&&s.s[i]!=sep)++i;
    if(i==s.n)return false;
    *a=(span){s.s,i};*b=(span){s.s+i+1U,s.n-i-1U};return true;
}
static bool digit(unsigned char c){return c>='0'&&c<='9';}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
static bool folded_eq(span s,const char *b){
    size_t n=strlen(b);if(s.n!=n)return false;
    for(size_t i=0U;i<n;++i)if(lower((unsigned char)s.s[i])!=(unsigned char)b[i])return false;
    return true;
}
/* Rust f64::from_str spellings: no trimming, optional sign, valid decimal
 * including leading/trailing dot, case-insensitive NaN/Inf. A valid exponent
 * or >15 decimal digits receives an explicit hold rather than guessed parse. */
static numeric decimal(span s,double *out){
    if(!s.n)return NONE;
    size_t i=0U,digits=0U;
    bool negative=false,dot=false,too_long=false,exponent=false;
    if(s.s[i]=='+'||s.s[i]=='-'){negative=s.s[i]=='-';++i;}
    span base={s.s+i,s.n-i};
    if(folded_eq(base,"nan")){*out=NAN;return VALID;}
    if(folded_eq(base,"inf")||folded_eq(base,"infinity")){*out=negative?-INFINITY:INFINITY;return VALID;}
    uint64_t magnitude=0U,denominator=1U;
    for(;i<s.n;++i){
        unsigned char c=(unsigned char)s.s[i];
        if(c=='.'&&!dot){dot=true;continue;}
        if(!digit(c))break;
        if(++digits>15U)too_long=true;
        if(!too_long){magnitude=magnitude*10U+(uint64_t)(c-'0');if(dot)denominator*=10U;}
    }
    if(!digits)return NONE;
    if(i<s.n&&(s.s[i]=='e'||s.s[i]=='E')){
        exponent=true;++i;if(i<s.n&&(s.s[i]=='+'||s.s[i]=='-'))++i;
        size_t start=i;while(i<s.n&&digit((unsigned char)s.s[i]))++i;
        if(i==start)return NONE;
    }
    if(i!=s.n)return NONE;
    if(exponent||too_long)return HOLD;
    double value=(double)magnitude/(double)denominator;*out=negative?-value:value;
    return VALID;
}
static int32_t as_i32(double value){
    if(isnan(value))return 0;
    if(value<=(double)INT32_MIN)return INT32_MIN;
    if(value>=(double)INT32_MAX)return INT32_MAX;
    return (int32_t)value;
}
static const char *failure_category(span text){
    static const char *const markers[]={
      "VIDEOROLL_ECHO_ERROR token_limit","VIDEOROLL_ECHO_ERROR alignment_overflow",
      "VIDEOROLL_ECHO_ERROR separation_failed","VIDEOROLL_ECHO_ERROR segment_validation"};
    static const char *const labels[]={"token_limit","alignment_overflow","separation_failed","segment_validation"};
    for(size_t i=0U;i<sizeof(markers)/sizeof(markers[0]);++i)if(contains(text,markers[i]))return labels[i];
    return "pipeline_failed";
}
static bool fallback_marker(span text){
    static const char *const markers[]={"FAILED,","fell back to original voice","text-only response","vocal separation unavailable"};
    for(size_t i=0U;i<sizeof(markers)/sizeof(markers[0]);++i)if(contains(text,markers[i]))return true;
    return false;
}
static bool add_count(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,bool present,int32_t value){
    yyjson_mut_val *v=present?yyjson_mut_int(d,value):yyjson_mut_null(d);
    return v&&yyjson_mut_obj_add_val(d,o,key,v);
}
/* This receives already decoded fictional text, not a file or tail-reader.
 * Exact six ASCII spaces before '[' make Rust trim_start deterministic
 * without general whitespace trimming. Later phases retain prior counts. */
static int progress_projection(span text,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    const char *phase="preparing";double progress=5.0;
    bool counted=false;int32_t completed=0,total_segments=0;
    span line;size_t pos=0U;
    while(next_line(text,&pos,&line)){
        if(prefix(line,"[5/6]")){phase="merge_audio";progress=85.0;}
        else if(prefix(line,"[6/6]")){phase="merge_video";progress=99.0;}
        else if(prefix(line,"      [")){
            span bracket,after,a,b;
            if(!split_once((span){line.s+7U,line.n-7U},']',&bracket,&after)||
               !split_once(bracket,'/',&a,&b))continue;
            double i=0.0,total=0.0;
            numeric x=decimal(a,&i),y=decimal(b,&total);
            if(x==NONE||y==NONE)continue;
            if(x==HOLD||y==HOLD)return fail(e,503,"synthetic progress fraction outside qualified numerics");
            if(total>0.0&&i<=total){
                phase="tts";progress=10.0+70.0*i/total;counted=true;
                completed=as_i32(i);total_segments=as_i32(total);
            }
        }
    }
    yyjson_mut_val *o=yyjson_mut_obj(d),*stages=yyjson_mut_arr(d),*stage=yyjson_mut_obj(d);
    yyjson_mut_val *amount=isfinite(progress)?yyjson_mut_real(d,progress):yyjson_mut_null(d);
    if(!o||!stages||!stage||!amount||!yyjson_mut_obj_add_strcpy(d,o,"engine","index-echo")||
       !yyjson_mut_obj_add_strcpy(d,o,"current_stage",phase)||
       !add_count(d,o,"segments_completed",counted,completed)||
       !add_count(d,o,"segments_total",counted,total_segments)||
       !yyjson_mut_obj_add_strcpy(d,stage,"name",phase)||!yyjson_mut_obj_add_strcpy(d,stage,"status","running")||
       !yyjson_mut_obj_add_val(d,stage,"progress",amount)||!yyjson_mut_arr_append(stages,stage)||
       !yyjson_mut_obj_add_val(d,o,"stages",stages))return fail(e,500,"unable to allocate synthetic text progress projection");
    *body=o;return 200;
}
int vr_echo_text_diagnostics(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic echo text input outside qualified bounds");
    yyjson_doc *input=yyjson_read(raw,length,0U);
    if(!input)return fail(error,400,"synthetic echo text JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(input);
    int status=503;yyjson_mut_doc *d=NULL;
    if(!yyjson_is_obj(root)||yyjson_obj_size(root)>16U){
        status=fail(error,503,"synthetic echo text wrapper outside qualified bounds");goto done;
    }
    yyjson_val *key,*v;size_t i,n;
    yyjson_obj_foreach(root,i,n,key,v){
        (void)v;
        if(!eq(string(key),"tail")&&!eq(string(key),"full")){
            status=fail(error,503,"synthetic echo text wrapper outside qualified bounds");goto done;
        }
    }
    span tail=string(last(root,"tail")),full=string(last(root,"full"));
    if(!tail.s||!full.s||tail.n>TAIL_MAX||full.n>FULL_MAX){
        status=fail(error,503,"synthetic decoded text outside qualified bounds");goto done;
    }
    d=yyjson_mut_doc_new(NULL);
    if(!d){status=fail(error,500,"unable to allocate synthetic echo text projection");goto done;}
    yyjson_mut_val *progress=NULL;
    status=progress_projection(tail,d,&progress,error);
    if(status!=200)goto done;
    yyjson_mut_val *body=yyjson_mut_obj(d);
    if(!body||!progress||!yyjson_mut_obj_add_val(d,body,"progress",progress)||
       !yyjson_mut_obj_add_strcpy(d,body,"failure_category",failure_category(tail))||
       !yyjson_mut_obj_add_bool(d,body,"fallback_marker",fallback_marker(full))){
        status=fail(error,500,"unable to allocate synthetic echo text projection");goto done;
    }
    yyjson_mut_doc_set_root(d,body);
    *response=yyjson_mut_write(d,0U,NULL);
    if(!*response){status=fail(error,500,"unable to encode synthetic echo text projection");goto done;}
    vr_error_clear(error);status=200;
done:
    yyjson_mut_doc_free(d);yyjson_doc_free(input);return status;
}
