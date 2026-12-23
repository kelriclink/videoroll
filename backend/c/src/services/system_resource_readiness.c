#include "videoroll/system_resource_readiness.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define READINESS_CAP 4096U
#define PROFILE_CAP (1024U*1024U)
#define ENV_CAP 4096U
#define OUTPUT_CAP (16U*1024U)
typedef struct {const char *key;size_t n,index;yyjson_val *value;} entry;
static bool utf8(const unsigned char *s,size_t n){
    if(!s||n>INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT(s,i,(int32_t)n,cp);if(cp<0)return false;}
    return true;
}
static bool nonblank(const unsigned char *s,size_t n){
    if(!utf8(s,n))return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT(s,i,(int32_t)n,cp);if(!u_isUWhiteSpace(cp))return true;}
    return false;
}
static bool depth(const unsigned char *s,size_t n){
    size_t open=0;bool quote=false,escape=false;
    for(size_t i=0;i<n;++i){
        unsigned char c=s[i];
        if(quote){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;
        else if(c=='{'||c=='['){if(++open>=128U)return false;}
        else if(c=='}'||c==']'){if(!open)return false;--open;}
    }
    return !quote&&!open;
}
static yyjson_val *last(yyjson_val *o,const char *name,size_t n){
    if(!yyjson_is_obj(o))return NULL;
    yyjson_obj_iter it=yyjson_obj_iter_with(o);yyjson_val *key,*value=NULL;
    while((key=yyjson_obj_iter_next(&it))!=NULL)
        if(yyjson_get_len(key)==n&&!memcmp(yyjson_get_str(key),name,n))value=yyjson_obj_iter_get_val(key);
    return value;
}
static bool signed_integer(yyjson_val *v,int64_t *out){
    if(!yyjson_is_raw(v))return false;
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v);bool negative=n&&s[0]=='-';
    size_t i=negative?1U:0U;
    if(i==n||(negative&&n==2U&&s[1]=='0'))return false; /* serde_json -0 -> f64 */
    uint64_t number=0,limit=negative?(UINT64_C(1)<<63U):INT64_MAX;
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];if(c<'0'||c>'9')return false;
        uint64_t d=(uint64_t)(c-'0');if(number>(limit-d)/10U)return false;number=number*10U+d;
    }
    *out=negative?(number==(UINT64_C(1)<<63U)?INT64_MIN:-(int64_t)number):(int64_t)number;
    return true;
}
static int keycmp(const entry *a,const entry *b){
    size_t n=a->n<b->n?a->n:b->n;int cmp=memcmp(a->key,b->key,n);
    if(cmp)return cmp;
    return a->n<b->n?-1:a->n>b->n?1:0;
}
static int cmp(const void *ap,const void *bp){
    const entry *a=ap,*b=bp;int result=keycmp(a,b);
    return result?result:a->index<b->index?-1:a->index>b->index?1:0;
}
/* Preserve the entire trusted original value, normalized to serde_json's
 * last decoded duplicate key at every object. No schema invention.
 * Real file trust is not established by this dormant pure helper. */
static yyjson_mut_val *copy_value(yyjson_mut_doc *doc,yyjson_val *v){
    if(yyjson_is_arr(v)){
        yyjson_mut_val *a=yyjson_mut_arr(doc);if(!a)return NULL;
        yyjson_arr_iter it=yyjson_arr_iter_with(v);yyjson_val *child;
        while((child=yyjson_arr_iter_next(&it))!=NULL){
            yyjson_mut_val *item=copy_value(doc,child);if(!item||!yyjson_mut_arr_append(a,item))return NULL;
        }
        return a;
    }
    if(!yyjson_is_obj(v))return yyjson_val_mut_copy(doc,v);
    yyjson_mut_val *o=yyjson_mut_obj(doc);if(!o)return NULL;
    size_t n=yyjson_obj_size(v);if(!n)return o;
    if(n>READINESS_CAP/3U)return NULL;
    entry *list=malloc(n*sizeof(*list));if(!list)return NULL;
    yyjson_obj_iter it=yyjson_obj_iter_with(v);yyjson_val *key;size_t i=0;
    while((key=yyjson_obj_iter_next(&it))!=NULL){list[i]=(entry){yyjson_get_str(key),yyjson_get_len(key),i,yyjson_obj_iter_get_val(key)};++i;}
    qsort(list,i,sizeof(*list),cmp);
    for(size_t j=0;j<i;){
        size_t k=j;while(k+1U<i&&!keycmp(&list[j],&list[k+1U]))++k;
        entry *e=&list[k];j=k+1U;
        yyjson_mut_val *mk=yyjson_mut_strncpy(doc,e->key,e->n),*mv=copy_value(doc,e->value);
        if(!mk||!mv||!yyjson_mut_obj_add(o,mk,mv)){free(list);return NULL;}
    }
    free(list);return o;
}
static bool reason(const char *why,char **body){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);if(!doc)return false;
    yyjson_mut_val *root=yyjson_mut_obj(doc);
    if(root&&yyjson_mut_obj_add_null(doc,root,"ready")&&yyjson_mut_obj_add_str(doc,root,"reason",why)){
        yyjson_mut_doc_set_root(doc,root);*body=yyjson_mut_write(doc,0,NULL);
    }
    yyjson_mut_doc_free(doc);return *body!=NULL;
}
bool vr_resource_cuda_project(const unsigned char *raw,size_t n,int64_t now,char **body){
    if(!body)return false;
    *body=NULL;
    if(!raw)return reason("probe_not_available",body);
    /* Bound work before scanning arbitrary oversized input. The future file
     * reader must distinguish UTF-8 failure vs a size cutoff. */
    if(n>READINESS_CAP){
        if(n==READINESS_CAP+1U&&!utf8(raw,n))return reason("probe_not_available",body);
        return reason("invalid_probe",body);
    }
    if(!utf8(raw,n))return reason("probe_not_available",body);
    if(!depth(raw,n))return reason("invalid_probe",body);
    yyjson_doc *doc=yyjson_read((const char*)raw,n,YYJSON_READ_NOFLAG);
    if(!doc)return reason("invalid_probe",body);
    yyjson_doc *lexical=yyjson_read((const char*)raw,n,YYJSON_READ_NUMBER_AS_RAW);
    int64_t sampled;
    if(!lexical||!signed_integer(last(yyjson_doc_get_root(lexical),"sampled_at_unix",15U),&sampled)){
        yyjson_doc_free(lexical);yyjson_doc_free(doc);return reason("invalid_probe",body);
    }
    yyjson_doc_free(lexical);
    bool stale=sampled>now||((uint64_t)now-(uint64_t)sampled)>300U;
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=out?copy_value(out,yyjson_doc_get_root(doc)):NULL;
    yyjson_doc_free(doc);
    bool okay=root!=NULL;
    if(okay&&stale){
        yyjson_mut_val *ready=yyjson_mut_str(out,"ready"),*null=yyjson_mut_null(out);
        yyjson_mut_val *why=yyjson_mut_str(out,"reason"),*stale_value=yyjson_mut_str(out,"probe_stale");
        okay=ready&&null&&why&&stale_value&&yyjson_mut_obj_put(root,ready,null)&&yyjson_mut_obj_put(root,why,stale_value);
    }
    if(okay){
        size_t length=0;yyjson_mut_doc_set_root(out,root);*body=yyjson_mut_write(out,0,&length);
        if(length>OUTPUT_CAP){free(*body);*body=NULL;}
    }
    yyjson_mut_doc_free(out);return *body!=NULL;
}
bool vr_resource_intel_key_project(const unsigned char *profile,size_t n,const unsigned char *env,size_t env_n,char **body){
    if(!body)return false;
    *body=NULL;
    if(!profile||n>PROFILE_CAP||env_n>ENV_CAP||!depth(profile,n))return false;
    yyjson_doc *doc=yyjson_read((const char*)profile,n,YYJSON_READ_NOFLAG);
    if(!doc)return false;
    bool enabled=yyjson_is_true(last(yyjson_doc_get_root(doc),"use_intel_gpu",13U));
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=NULL;
    if(out){
        if(!enabled)root=yyjson_mut_null(out);
        else if(nonblank(env,env_n))root=yyjson_mut_strncpy(out,(const char*)env,env_n);
        else root=yyjson_mut_str(out,"/dev/dri/renderD128");
        if(root){yyjson_mut_doc_set_root(out,root);*body=yyjson_mut_write(out,0,NULL);}
    }
    yyjson_mut_doc_free(out);yyjson_doc_free(doc);return *body!=NULL;
}
