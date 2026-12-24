#define _GNU_SOURCE
#include "videoroll/bili_receipt_core.h"
#include "videoroll/json.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define INPUT_MAX (2U*1024U*1024U)
#define OUTPUT_MAX (4U*1024U*1024U)
static const char rate_limited[]="Bilibili confirmed rate limit";
static const char desc_rejected[]="Bilibili confirmed description length rejection";
static const char generic_reject[]="Bilibili rejected upload/submission; inspect redacted publisher logs";

static vr_json_value field(const vr_json_document *d,vr_json_value v,const char *key){
    return vr_json_object_get_last_value(d,v,key);
}
static bool str(const vr_json_document *d,vr_json_value v,vr_bili_receipt_text *out){
    return vr_json_value_is_string(d,v,&out->data,&out->length);
}
static bool contains(vr_bili_receipt_text t,const char *s){
    size_t n=strlen(s);return n<=t.length&&memmem(t.data,t.length,s,n)!=NULL;
}
static bool code(const vr_json_document *d,vr_json_value v,int64_t *out){
    if(vr_json_value_i64(d,v,out))return true;
    vr_bili_receipt_text t;if(!str(d,v,&t)||!t.length)return false;
    size_t i=0;bool negative=t.data[0]=='-';
    if(negative||t.data[0]=='+')i++;
    if(i==t.length)return false;
    uint64_t n=0,max=negative?UINT64_C(9223372036854775808):(uint64_t)INT64_MAX;
    for(;i<t.length;i++){
        unsigned char c=(unsigned char)t.data[i];if(c<'0'||c>'9')return false;
        unsigned digit=(unsigned)(c-'0');if(n>(max-digit)/10U)return false;n=n*10U+digit;
    }
    if(negative&&n==UINT64_C(9223372036854775808))*out=INT64_MIN;
    else *out=negative?-(int64_t)n:(int64_t)n;
    return true;
}
static bool rate(const vr_json_document *d,vr_json_value root){
    int64_t c;
    if(code(d,field(d,root,"code"),&c)&&(c==601||c==406||c==-702))return true;
    static const char *const keys[]={"message","msg"};
    static const char *const phrases[]={"请求频率过高","投稿过于频繁","上传过快","上传视频过快"};
    for(size_t i=0;i<2U;i++){
        vr_bili_receipt_text t;
        if(str(d,field(d,root,keys[i]),&t))
            for(size_t j=0;j<sizeof(phrases)/sizeof(*phrases);j++)if(contains(t,phrases[j]))return true;
    }
    return false;
}
static bool absent(const vr_json_document *d,vr_json_value v){return !v||vr_json_value_is_null(d,v);}
static bool description(const vr_json_document *d,vr_json_value root,vr_json_value data){
    int64_t c;vr_bili_receipt_text message;
    return code(d,field(d,root,"code"),&c)&&c==21010&&
        str(d,field(d,root,"message"),&message)&&contains(message,"简介")&&contains(message,"过长")&&
        absent(d,field(d,data,"bvid"))&&absent(d,field(d,data,"aid"));
}
/* Whole original decoded Value must be qualified, including ignored fields.
 * Opaque aid exact integer and short decimal values only; never emit a
 * different number/type from serde or leak unclassified upstream strings. */
static bool number_ok(const char *s,size_t length){
    size_t i=0,digits=0;bool negative=length&&s[0]=='-',point=false,overflow=false;
    if(negative)i++;
    uint64_t n=0;
    for(;i<length;i++){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!point){point=true;continue;}
        if(c<'0'||c>'9')return false;
        digits++;unsigned digit=(unsigned)(c-'0');
        if(n>(UINT64_MAX-digit)/10U)overflow=true;
        if(!overflow)n=n*10U+digit;
    }
    if(point)return digits<=15U;
    return !overflow&&(!negative||(n>0U&&n<=UINT64_C(9223372036854775808)));
}
static bool qualified(yyjson_val *v,unsigned depth){
    if(yyjson_is_raw(v))return number_ok(yyjson_get_raw(v),yyjson_get_len(v));
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *k,*item;size_t i,n;yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!qualified(item,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *item;size_t i,n;yyjson_arr_foreach(v,i,n,item)if(!qualified(item,depth+1U))return false;
    }
    return true;
}
static bool original_ok(const vr_json_document *d,vr_json_value root,bool upload){
    int64_t n;
    return vr_json_value_i64(d,field(d,root,upload?"OK":"code"),&n)&&n==(upload?1:0);
}
int vr_bili_receipt_classify(vr_bili_receipt_text raw,vr_bili_receipt_mode mode,
                            size_t parts,char **receipt,const char **detail){
    if(!receipt||!detail)return 500;
    *receipt=NULL;*detail="Bilibili receipt Value exceeds qualified bounds";
    if(mode!=VR_BILI_OK_UPLOAD&&mode!=VR_BILI_OK_SUBMIT&&mode!=VR_BILI_SUBMIT_RECEIPT)return 501;
    if(!raw.data||raw.length>INPUT_MAX)return 501;
    yyjson_doc *numeric=yyjson_read(raw.data,raw.length,YYJSON_READ_NUMBER_AS_RAW);
    if(!numeric){*detail="Bilibili returned invalid JSON";return 502;}
    bool ok=qualified(yyjson_doc_get_root(numeric),0);yyjson_doc_free(numeric);
    if(!ok)return 501;
    vr_error e;vr_json_document *d=NULL,*parsed=NULL,*out=NULL;
    char *canonical=NULL;size_t bytes=0,n=0;
    int status=502;
    if(!vr_json_parse(raw.data,raw.length,INPUT_MAX,&parsed,&e)){
        *detail="Bilibili returned invalid JSON";goto done;
    }
    /* Rust Value recursively keeps only the last duplicate; normalize before
     * projecting opaque aid, so superseded values never enter the receipt. */
    if(!vr_json_write_canonical(parsed,OUTPUT_MAX,&canonical,&n,&e)||
       !vr_json_parse(canonical,n,OUTPUT_MAX,&d,&e)){
        status=501;*detail="Bilibili receipt Value exceeds qualified bounds";goto done;
    }
    vr_json_value root=vr_json_root_value(d),data=field(d,root,"data");
    /* read_json's rate check is before submit_once's description check.
     * Only a decoded successful HTTP body is represented by this fixture. */
    if(rate(d,root)){*detail=rate_limited;goto done;}
    if(mode==VR_BILI_SUBMIT_RECEIPT&&description(d,root,data)){*detail=desc_rejected;goto done;}
    if(!original_ok(d,root,mode==VR_BILI_OK_UPLOAD)){*detail=generic_reject;goto done;}
    if(mode!=VR_BILI_SUBMIT_RECEIPT){status=200;*detail=NULL;goto done;}
    vr_bili_receipt_text bvid;
    if(!str(d,field(d,data,"bvid"),&bvid)||bvid.length<2U||bvid.length>32U||memcmp(bvid.data,"BV",2U)){
        *detail="Bilibili archive result lacks a valid BV identifier; outcome uncertain";goto done;
    }
    vr_json_value aid=field(d,data,"aid");
    status=500;*detail="synthetic receipt projection unavailable";
    if(!vr_json_parse("{}",2,2,&out,&e)||
       !vr_json_object_set_bool(out,"confirmed",true,&e)||
       !vr_json_object_set_bool(out,"native_bilibili",true,&e)||
       !vr_json_object_set_string(out,"external_id",bvid.data,bvid.length,&e)||
       !vr_json_object_set_string(out,"bvid",bvid.data,bvid.length,&e)||
       !(aid?vr_json_object_copy_value(out,"aid",d,aid,&e):vr_json_object_set_null(out,"aid",&e))||
       !vr_json_object_set_u64(out,"parts",(uint64_t)parts,&e)||
       !vr_json_write(out,receipt,&bytes,&e))goto done;
    if(bytes>OUTPUT_MAX){free(*receipt);*receipt=NULL;status=501;*detail="Bilibili receipt exceeds qualified bounds";goto done;}
    status=200;*detail=NULL;
done:
    free(canonical);vr_json_document_free(parsed);
    vr_json_document_free(out);vr_json_document_free(d);return status;
}
static bool white(UChar32 c){
    return(c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static vr_bili_receipt_text trim(vr_bili_receipt_text t){
    int32_t l=0,r=(int32_t)t.length;
    while(l<r){int32_t n=l;UChar32 c;U8_NEXT((const uint8_t*)t.data,n,r,c);if(!white(c))break;l=n;}
    while(r>l){int32_t n=r;UChar32 c;U8_PREV((const uint8_t*)t.data,l,n,c);if(!white(c))break;r=n;}
    return(vr_bili_receipt_text){t.data+l,(size_t)(r-l)};
}
int vr_bili_description_proposal(vr_bili_receipt_text desc,bool desc_v2_nonnull,
                                 char **proposal,const char **detail){
    if(!proposal||!detail)return 500;
    *proposal=NULL;*detail="description exceeds qualified bounds";
    if(!desc.data||desc.length>INPUT_MAX)return 501;
    /* Validate UTF8 before trim and count; weighting uses Unicode scalars,
     * not UTF8 bytes, and ASCII (including controls) counts one. */
    for(int32_t i=0;i<(int32_t)desc.length;){UChar32 c;U8_NEXT((const uint8_t*)desc.data,i,(int32_t)desc.length,c);if(c<0)return 501;}
    vr_bili_receipt_text trimmed=trim(desc),result=desc;
    size_t total=0,cut=0;bool prefix_open=true;
    for(int32_t i=0;i<(int32_t)trimmed.length;){
        UChar32 c;U8_NEXT((const uint8_t*)trimmed.data,i,(int32_t)trimmed.length,c);
        total+=c<=0x7f?1U:2U;
        if(prefix_open&&total<=1598U)cut=(size_t)i;
        else prefix_open=false;
    }
    char *shorter=NULL;
    if(total>1600U){
        /* Prefix from a trimmed string can acquire trailing whitespace. */
        vr_bili_receipt_text t=trim((vr_bili_receipt_text){trimmed.data,cut});
        shorter=malloc(t.length+4U);
        if(!shorter){*detail="description proposal allocation failed";return 500;}
        memcpy(shorter,t.data,t.length);memcpy(shorter+t.length,"…",4U);
        result=(vr_bili_receipt_text){shorter,t.length+3U};
    }else if(!desc_v2_nonnull){
        *detail=NULL;return 200;
    }
    /* Never mutate metadata or submit: return only the inert proposed
     * changed description and evidence that desc_v2 would be absent. */
    vr_error e;vr_json_document *out=NULL;size_t bytes=0;
    bool ok=vr_json_parse("{}",2,2,&out,&e)&&
        vr_json_object_set_string(out,"desc",result.data,result.length,&e)&&
        vr_json_object_set_bool(out,"desc_v2_present",false,&e)&&
        vr_json_write(out,proposal,&bytes,&e);
    vr_json_document_free(out);free(shorter);
    if(ok&&bytes>OUTPUT_MAX){free(*proposal);*proposal=NULL;*detail="description proposal exceeds qualified bounds";return 501;}
    *detail=ok?NULL:"description proposal allocation failed";
    return ok?200:500;
}
