#include "videoroll/sau_canonical_policy.h"
#include "sau_process_bridge_internal.h"
#include "sau_native_runtime.h"
#include "videoroll/crypto.h"
#include "yyjson.h"
#include "../infra/serde_number.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INPUT_LIMIT (1024U*1024U)
#define OUTPUT_LIMIT (2U*1024U*1024U)
#define PARSER_LIMIT (16U*1024U*1024U)
typedef struct {unsigned char *data;size_t size;bool allow_real;} output;
typedef struct {const char *key;size_t length,index;yyjson_val *value;} entry;

static bool safe_depth(const unsigned char *raw,size_t n){
    size_t depth=0;bool quote=false,escape=false;
    for(size_t i=0;i<n;++i){
        unsigned char c=raw[i];
        if(quote){
            if(escape)escape=false;
            else if(c=='\\')escape=true;
            else if(c=='"')quote=false;
        }else if(c=='"')quote=true;
        else if(c=='{'||c=='['){if(++depth>=128U)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !quote&&!depth;
}
static bool integer_subset(const char *s,size_t n){
    bool negative=n&&s[0]=='-';
    size_t i=negative?1U:0U;
    if(i==n||(negative&&n==2U&&s[1]=='0'))return false; /* Rust -0 is -0.0 */
    uint64_t value=0,limit=negative?UINT64_C(9223372036854775808):UINT64_MAX;
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c<'0'||c>'9')return false;
        uint64_t digit=(uint64_t)(c-'0');
        if(value>(limit-digit)/10U)return false;
        value=value*10U+digit;
    }
    return true;
}
/* Inspect every original value including superseded duplicate members.
 * Rust parses them before replacement. No ambiguous numeric input is
 * accepted merely because a later duplicate overwrites it. */
static bool supported_values(yyjson_val *v,bool allow_real){
    if(yyjson_is_raw(v))return integer_subset(yyjson_get_raw(v),yyjson_get_len(v));
    if(yyjson_is_real(v))return allow_real&&isfinite(yyjson_get_real(v));
    if(yyjson_is_arr(v)){
        yyjson_arr_iter it=yyjson_arr_iter_with(v);yyjson_val *child;
        while((child=yyjson_arr_iter_next(&it))!=NULL)if(!supported_values(child,allow_real))return false;
    }else if(yyjson_is_obj(v)){
        yyjson_obj_iter it=yyjson_obj_iter_with(v);yyjson_val *key;
        while((key=yyjson_obj_iter_next(&it))!=NULL)
            if(yyjson_equals_str(key,"$serde_json::private::RawValue")||
               !supported_values(yyjson_obj_iter_get_val(key),allow_real))return false;
    }
    return true;
}
static bool append(output *out,const char *s,size_t n){
    if(n>OUTPUT_LIMIT-out->size)return false;
    memcpy(out->data+out->size,s,n);out->size+=n;return true;
}
static bool literal(output *out,const char *s){return append(out,s,strlen(s));}

static bool encode_number(output *out,yyjson_val *v){
    char rendered[64];
    size_t n=vr_serde_write_number(v,rendered);
    return n && append(out,rendered,n);
}
static bool string(output *out,const char *s,size_t n){
    static const char hex[]="0123456789abcdef";
    if(!literal(out,"\""))return false;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        const char *esc=NULL;
        switch(c){
        case '"':esc="\\\"";break;case '\\':esc="\\\\";break;
        case '\b':esc="\\b";break;case '\t':esc="\\t";break;
        case '\n':esc="\\n";break;case '\f':esc="\\f";break;case '\r':esc="\\r";break;
        default:break;
        }
        if(esc){if(!literal(out,esc))return false;}
        else if(c<0x20U){
            char seq[6]={'\\','u','0','0',hex[c>>4U],hex[c&15U]};
            if(!append(out,seq,sizeof(seq)))return false;
        }else if(!append(out,s+i,1U))return false;
    }
    return literal(out,"\"");
}
static int key_compare(const entry *a,const entry *b){
    size_t n=a->length<b->length?a->length:b->length;
    int cmp=memcmp(a->key,b->key,n);
    if(cmp)return cmp;
    return a->length<b->length?-1:a->length>b->length?1:0;
}
static int entry_compare(const void *ap,const void *bp){
    const entry *a=ap,*b=bp;int cmp=key_compare(a,b);
    if(cmp)return cmp;
    return a->index<b->index?-1:a->index>b->index?1:0;
}
static bool encode(output *,yyjson_val *,bool);
static bool object(output *out,yyjson_val *v,bool root){
    size_t count=yyjson_obj_size(v);
    /* <= input bytes, and every entry requires multiple input bytes. */
    if(count>INPUT_LIMIT/3U)return false;
    size_t bytes=(count+1U)*sizeof(entry);
    entry *entries=malloc(bytes);
    if(!entries)return false;
    yyjson_obj_iter it=yyjson_obj_iter_with(v);yyjson_val *key;size_t i=0;
    bool origins=false;
    while((key=yyjson_obj_iter_next(&it))!=NULL){
        const char *s=yyjson_get_str(key);size_t n=yyjson_get_len(key);
        if(n==7U&&!memcmp(s,"origins",7U))origins=true;
        entries[i]=(entry){s,n,i,yyjson_obj_iter_get_val(key)};++i;
    }
    if(root&&!origins){entries[i]=(entry){"origins",7U,i,NULL};++i;}
    qsort(entries,i,sizeof(*entries),entry_compare);
    bool okay=literal(out,"{"),first=true;
    for(size_t j=0;okay&&j<i;){
        size_t last=j;
        while(last+1U<i&&!key_compare(&entries[j],&entries[last+1U]))++last;
        const entry *e=&entries[last];
        okay=(first||literal(out,","))&&string(out,e->key,e->length)&&literal(out,":")&&
             (e->value?encode(out,e->value,false):literal(out,"[]"));
        first=false;j=last+1U;
    }
    if(okay)okay=literal(out,"}");
    vr_crypto_clear(entries,bytes);free(entries);
    return okay;
}
static bool encode(output *out,yyjson_val *v,bool root){
    if(yyjson_is_raw(v))return append(out,yyjson_get_raw(v),yyjson_get_len(v));
    if(yyjson_is_num(v))return out->allow_real&&encode_number(out,v);
    if(yyjson_is_str(v))return string(out,yyjson_get_str(v),yyjson_get_len(v));
    if(yyjson_is_null(v))return literal(out,"null");
    if(yyjson_is_bool(v))return literal(out,yyjson_get_bool(v)?"true":"false");
    if(yyjson_is_obj(v))return object(out,v,root);
    if(yyjson_is_arr(v)){
        yyjson_arr_iter it=yyjson_arr_iter_with(v);yyjson_val *child;bool first=true;
        if(!literal(out,"["))return false;
        while((child=yyjson_arr_iter_next(&it))!=NULL){
            if((!first&&!literal(out,","))||!encode(out,child,false))return false;
            first=false;
        }
        return literal(out,"]");
    }
    return false;
}
static const char *root_shape_error(yyjson_val *root){
    if(!yyjson_is_obj(root))return "storage_state root must be an object";
    yyjson_obj_iter it=yyjson_obj_iter_with(root);yyjson_val *key,*cookies=NULL,*origins=NULL;
    while((key=yyjson_obj_iter_next(&it))!=NULL){
        const char *s=yyjson_get_str(key);size_t n=yyjson_get_len(key);
        if(n==7U&&!memcmp(s,"cookies",7U))cookies=yyjson_obj_iter_get_val(key);
        else if(n==7U&&!memcmp(s,"origins",7U))origins=yyjson_obj_iter_get_val(key);
    }
    if(!yyjson_is_arr(cookies))return "storage_state must contain a cookies array";
    if(origins&&!yyjson_is_arr(origins))return "storage_state origins must be an array";
    return NULL;
}
static void clear_output(output *out){
    if(out->data){vr_crypto_clear(out->data,OUTPUT_LIMIT);free(out->data);}
    *out=(output){0};
}
static vr_sau_canonical_result canonical_detail(const unsigned char *raw,size_t n,output *out,
    const char **invalid,bool allow_real){
    *out=(output){.allow_real=allow_real};if(invalid)*invalid=NULL;
    if(n>INPUT_LIMIT){if(invalid)*invalid="storage_state exceeds 1 MiB";return VR_SAU_CANONICAL_REJECTED;}
    if(!raw||!n||!safe_depth(raw,n)){if(invalid)*invalid="storage_state must be valid UTF-8 JSON";return VR_SAU_CANONICAL_REJECTED;}
    const yyjson_read_flag flags=allow_real?YYJSON_READ_NOFLAG:YYJSON_READ_NUMBER_AS_RAW;
    size_t pool_size=yyjson_read_max_memory_usage(n,flags);
    if(!pool_size||pool_size>PARSER_LIMIT)return VR_SAU_CANONICAL_RESOURCE_LIMIT;
    void *pool=malloc(pool_size);
    if(!pool)return VR_SAU_CANONICAL_RESOURCE_LIMIT;
    yyjson_alc alc;yyjson_doc *doc=NULL;vr_sau_canonical_result result=VR_SAU_CANONICAL_REJECTED;
    if(!yyjson_alc_pool_init(&alc,pool,pool_size)){result=VR_SAU_CANONICAL_RESOURCE_LIMIT;goto done;}
    yyjson_read_err error;
    doc=yyjson_read_opts((char *)(void *)raw,n,flags,&alc,&error);
    if(!doc){
        if(error.code==YYJSON_READ_ERROR_MEMORY_ALLOCATION)result=VR_SAU_CANONICAL_RESOURCE_LIMIT;
        else if(invalid)*invalid="storage_state must be valid UTF-8 JSON";
        goto done;
    }
    yyjson_val *root=yyjson_doc_get_root(doc);
    if(!supported_values(root,allow_real)){result=VR_SAU_CANONICAL_UNSUPPORTED_NUMBER;goto done;}
    const char *shape=root_shape_error(root);if(shape){if(invalid)*invalid=shape;goto done;}
    out->data=malloc(OUTPUT_LIMIT);
    if(!out->data){result=VR_SAU_CANONICAL_RESOURCE_LIMIT;goto done;}
    if(!encode(out,root,true)){result=VR_SAU_CANONICAL_RESOURCE_LIMIT;goto done;}
    result=VR_SAU_CANONICAL_OK;
done:
    yyjson_doc_free(doc);
    vr_crypto_clear(pool,pool_size);free(pool);
    if(result!=VR_SAU_CANONICAL_OK)clear_output(out);
    return result;
}
static vr_sau_canonical_result canonical(const unsigned char *raw,size_t n,output *out){
    return canonical_detail(raw,n,out,NULL,false);
}
vr_sau_canonical_result vr_sau_canonical_compare(const unsigned char *left,size_t left_len,
    const unsigned char *right,size_t right_len,bool *equal){
    if(!equal)return VR_SAU_CANONICAL_REJECTED;
    *equal=false;
    output a={0},b={0};
    vr_sau_canonical_result result=canonical(left,left_len,&a);
    if(result==VR_SAU_CANONICAL_OK)result=canonical(right,right_len,&b);
    if(result==VR_SAU_CANONICAL_OK)*equal=a.size==b.size&&vr_crypto_constant_time_equal(a.data,b.data,a.size);
    clear_output(&a);clear_output(&b);return result;
}
vr_sau_canonical_result vr_sau_canonical_test_digest(const unsigned char *raw,size_t length,
    unsigned char digest[32],size_t *canonical_length){
    if(!digest||!canonical_length)return VR_SAU_CANONICAL_REJECTED;
    vr_crypto_clear(digest,32U);*canonical_length=0;
    output out={0};vr_sau_canonical_result result=canonical(raw,length,&out);
    if(result==VR_SAU_CANONICAL_OK){
        if(vr_crypto_sha256(out.data,out.size,digest))*canonical_length=out.size;
        else {vr_crypto_clear(digest,32U);result=VR_SAU_CANONICAL_RESOURCE_LIMIT;}
    }
    clear_output(&out);return result;
}

/* Caller must clear full buffer including prefix and NUL. No canonical
 * bytes leave the internal admission API except as DB text bind. */
static vr_sau_canonical_result import_secret(const unsigned char *raw,size_t n,char **secret,size_t *length,const char **invalid,bool allow_real){
    if(!secret||!length)return VR_SAU_CANONICAL_REJECTED;
    *secret=NULL;*length=0;output out={0};
    vr_sau_canonical_result r=canonical_detail(raw,n,&out,invalid,allow_real);
    if(r==VR_SAU_CANONICAL_OK){
        *secret=malloc(out.size+12U);
        if(!*secret)r=VR_SAU_CANONICAL_RESOURCE_LIMIT;
        else{memcpy(*secret,"dbplain:v1:",11U);memcpy(*secret+11U,out.data,out.size);(*secret)[out.size+11U]=0;*length=out.size+11U;}
    }
    clear_output(&out);return r;
}
vr_sau_canonical_result vr_sau_import_secret_checked(const unsigned char *raw,size_t n,char **secret,size_t *length,const char **invalid){
    return import_secret(raw,n,secret,length,invalid,false);
}
vr_sau_canonical_result vr_sau_native_import_secret(const unsigned char *raw,size_t n,char **secret,size_t *length,const char **invalid){
    return import_secret(raw,n,secret,length,invalid,true);
}
#ifdef VR_SAU_ACCOUNT_WRITE_DRAFT
vr_sau_canonical_result vr_sau_account_write_secret(const unsigned char *raw,size_t n,char **secret,size_t *length){
    return vr_sau_import_secret_checked(raw,n,secret,length,NULL);
}
#endif
/* Keep existing test digest/compare untouched. A separate non-exported
 * borrowed-byte adapter uses the exact qualified canonical subset only
 * after the dedicated worker has minted private runtime authority. */
static bool canonical_registry_authority(void){return vr_sau_runtime_current();}
bool vr_sau_canonical_process_consume_private(const unsigned char *raw,size_t n,vr_sau_refresh_consumer consumer,void *ctx,vr_error *e){
#if defined(VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE) && VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE == 1
    if(canonical_registry_authority()&&consumer){
        output out={0};bool ok=canonical_detail(raw,n,&out,NULL,true)==VR_SAU_CANONICAL_OK&&consumer(ctx,(const char*)out.data,out.size,e);
        clear_output(&out);return ok;
    }
#else
    (void)raw;(void)n;(void)consumer;(void)ctx;
#endif
    (void)e;return false;
}
