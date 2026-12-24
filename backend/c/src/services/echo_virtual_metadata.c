#include "videoroll/echo_virtual_metadata.h"
#include "yyjson.h"
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unicode/utf8.h>
#define CAP (1024U*1024U)
#define NODES 65536U
typedef struct {const char *s;size_t n;} span;
typedef enum {NONE,VALID,HOLD} numeric;
static span string(yyjson_val *v){return (span){yyjson_get_str(v),yyjson_get_len(v)};}
static bool eq(span a,const char *b){return a.s&&a.n==strlen(b)&&!memcmp(a.s,b,a.n);}
static yyjson_val *last(yyjson_val *obj,const char *key){
    yyjson_val *k,*v,*r=NULL;size_t i,n;
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,k,v){if(eq(string(k),key))r=v;}}
    return r;
}
static bool digit(unsigned char c){return c>='0'&&c<='9';}
static bool folded(span a,const char *b){
    if(a.n!=strlen(b))return false;
    for(size_t i=0;i<a.n;i++){unsigned char c=(unsigned char)a.s[i];if(c>='A'&&c<='Z')c=(unsigned char)(c+32);if(c!=(unsigned char)b[i])return false;}
    return true;
}
/* Finite qualified decimal: exact integer numerator/denominator below 2^53.
 * Explicitly hold valid exponent or excessive precision, rather than guess. */
static numeric decimal(span s,double *out){
    if(!s.s||!s.n)return NONE;
    size_t i=0,digits=0;bool negative=false,dot=false,long_number=false,exponent=false;
    if(s.s[i]=='+'||s.s[i]=='-'){negative=s.s[i]=='-';i++;}
    span base={s.s+i,s.n-i};
    if(folded(base,"nan")){*out=NAN;return VALID;}
    if(folded(base,"inf")||folded(base,"infinity")){*out=negative?-INFINITY:INFINITY;return VALID;}
    uint64_t m=0,d=1;
    for(;i<s.n;i++){
        unsigned char c=(unsigned char)s.s[i];
        if(c=='.'&&!dot){dot=true;continue;}
        if(!digit(c))break;
        if(++digits>15)long_number=true;
        if(!long_number){m=m*10U+(uint64_t)(c-'0');if(dot)d*=10U;}
    }
    if(!digits)return NONE;
    if(i<s.n&&(s.s[i]=='e'||s.s[i]=='E')){
        exponent=true;i++;if(i<s.n&&(s.s[i]=='+'||s.s[i]=='-'))i++;
        size_t from=i;while(i<s.n&&digit((unsigned char)s.s[i]))i++;
        if(i==from)return NONE;
    }
    if(i!=s.n)return NONE;
    if(long_number||exponent)return HOLD;
    *out=(double)m/(double)d;if(negative)*out=-*out;return VALID;
}
static numeric raw_number(yyjson_val *v,double *out){
    if(!yyjson_is_raw(v))return NONE;
    return decimal((span){yyjson_get_raw(v),yyjson_get_len(v)},out);
}
static bool qualified(yyjson_val *v,size_t depth,size_t *nodes){
    if(++*nodes>NODES||depth>100)return false;
    if(yyjson_is_raw(v)){double d;return raw_number(v,&d)==VALID&&isfinite(d);}
    size_t i,n;yyjson_val *k,*item;
    if(yyjson_is_arr(v)){yyjson_arr_foreach(v,i,n,item){if(!qualified(item,depth+1,nodes))return false;}}
    if(yyjson_is_obj(v)){yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!qualified(item,depth+1,nodes))return false;}}
    return true;
}
static bool white(UChar32 c){
    return (c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static bool nonblank(span s){
    if(!s.s)return false;
    for(int32_t i=0;(size_t)i<s.n;){UChar32 c;U8_NEXT((const uint8_t *)s.s,i,(int32_t)s.n,c);if(c>=0&&!white(c))return true;}
    return false;
}
static vr_echo_metadata_result hold(void){return (vr_echo_metadata_result){.held=true,.status=503};}
static vr_echo_metadata_result err(int status,const char *s){return (vr_echo_metadata_result){.status=status,.detail=s};}
static vr_echo_metadata_result pass(void){return (vr_echo_metadata_result){.status=200};}
static vr_echo_metadata_result duration(yyjson_val *info){
    double d;numeric kind=decimal(string(last(last(info,"format"),"duration")),&d);
    if(kind==HOLD)return hold();
    if(kind!=VALID||!isfinite(d)||d<=0.)return err(503,"Index-Echo media duration invalid");
    yyjson_val *streams=last(info,"streams");bool audio=false,video=false;
    if(yyjson_is_arr(streams)){
        yyjson_val *v;size_t i,n;yyjson_arr_foreach(streams,i,n,v){
            span c=string(last(v,"codec_type"));audio|=eq(c,"audio");video|=eq(c,"video");
        }
    }
    if(!audio||!video)return err(503,"Index-Echo requires video and audio streams");
    return (vr_echo_metadata_result){.status=200,.has_duration=true,.duration=d};
}
static vr_echo_metadata_result manifest(yyjson_val *rows,double d){
    if(!yyjson_is_arr(rows)||!yyjson_arr_size(rows))return err(503,"Index-Echo returned no translated segments");
    double previous=0.;
    yyjson_val *row;size_t i,n;
    yyjson_arr_foreach(rows,i,n,row){
        double start=-1.,end=-1.;
        numeric a=raw_number(last(row,"start"),&start),b=raw_number(last(row,"end"),&end);
        if(a==HOLD||b==HOLD)return hold();
        if(!isfinite(start)||!isfinite(end)||start<0.||start+0.02<previous||end<=start||end>d+0.5||
           !nonblank(string(last(row,"text"))))return err(503,"Index-Echo segment missing translation or has invalid timing");
        previous=end;
    }
    return pass();
}
static bool virtual_bytes(yyjson_val *v,uint64_t *bytes){
    span s={yyjson_get_raw(v),yyjson_get_len(v)};if(!yyjson_is_raw(v)||!s.n)return false;
    uint64_t x=0;for(size_t i=0;i<s.n;i++){unsigned char c=(unsigned char)s.s[i];if(!digit(c)||x>(UINT64_MAX-(uint64_t)(c-'0'))/10U)return false;x=x*10U+(uint64_t)(c-'0');}
    *bytes=x;return true;
}
vr_echo_metadata_result vr_echo_virtual_metadata(const char *raw,size_t n){
    if(!raw||!n||n>CAP)return hold();
    yyjson_doc *doc=yyjson_read(raw,n,YYJSON_READ_NUMBER_AS_RAW);if(!doc)return hold();
    yyjson_val *root=yyjson_doc_get_root(doc);size_t nodes=0;
    vr_echo_metadata_result result=hold();
    if(!qualified(root,0,&nodes))goto done;
    span op=string(last(root,"op"));
    if(eq(op,"duration")){result=duration(last(root,"info"));goto done;}
    double d;if(raw_number(last(root,"duration"),&d)!=VALID||!isfinite(d)||d<=0.)goto done;
    if(eq(op,"manifest")){result=manifest(last(root,"rows"),d);goto done;}
    if(eq(op,"virtual_output")){
        result=duration(last(root,"info"));
        if(result.status!=200)goto done;
        double actual=result.duration;
        if(fabs(actual-d)>1.){result=err(503,"Index-Echo output duration differs from source");goto done;}
        uint64_t bytes;if(!virtual_bytes(last(root,"reported_bytes"),&bytes)){result=hold();goto done;}
        if(bytes>32U*1024U*1024U){result=err(400,"Index-Echo manifest exceeds limit");goto done;}
        span text=string(last(root,"manifest_text"));if(!text.s){result=hold();goto done;}
        yyjson_doc *inner=yyjson_read(text.s,text.n,YYJSON_READ_NUMBER_AS_RAW);
        if(!inner){result=err(503,"Index-Echo manifest invalid");goto done;}
        nodes=0;
        yyjson_val *rows=yyjson_doc_get_root(inner);result=qualified(rows,0,&nodes)?manifest(rows,d):hold();
        yyjson_doc_free(inner);
    }
done:
    yyjson_doc_free(doc);return result;
}
