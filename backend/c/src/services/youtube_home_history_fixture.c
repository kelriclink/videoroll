#include "videoroll/youtube_home_history_fixture.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define RAW_MAX (2U*1024U*1024U)
#define TEXT_MAX 65536U
#define LIT(s) ((vr_youtube_home_history_text){(s),sizeof(s)-1U})

static bool valid_text(vr_youtube_home_history_text t) {
    if(!t.data||t.length>TEXT_MAX)return false;
    for(int32_t i=0;i<(int32_t)t.length;){
        UChar32 c;U8_NEXT((const uint8_t*)t.data,i,(int32_t)t.length,c);
        if(c<0)return false;
    }
    return true;
}
static size_t prefix(vr_youtube_home_history_text t,size_t max) {
    size_t n=0;int32_t i=0;
    while(i<(int32_t)t.length&&n<max){UChar32 c;U8_NEXT((const uint8_t*)t.data,i,(int32_t)t.length,c);++n;}
    return(size_t)i;
}
static bool depth_ok(yyjson_val *v,unsigned depth) {
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *k,*item;size_t i,n;
        yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!depth_ok(item,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *item;size_t i,n;
        yyjson_arr_foreach(v,i,n,item)if(!depth_ok(item,depth+1U))return false;
    }
    return true;
}
static yyjson_doc *decoded(vr_youtube_home_history_text raw) {
    if(!raw.data||!raw.length||raw.length>RAW_MAX)return NULL;
    /* Strict finite-number JSON parse first, then retain numeric spelling:
     * Rust Value::as_u64 accepts integer tokens only, including distinction
     * from negative zero, 1.0, exponent forms and integer overflow. */
    yyjson_doc *check=yyjson_read(raw.data,raw.length,0);
    if(!check)return NULL;
    yyjson_doc_free(check);
    yyjson_doc *doc=yyjson_read(raw.data,raw.length,YYJSON_READ_NUMBER_AS_RAW);
    if(doc&&!depth_ok(yyjson_doc_get_root(doc),0)){yyjson_doc_free(doc);doc=NULL;}
    return doc;
}
static yyjson_val *last(yyjson_val *v,const char *key) {
    if(!yyjson_is_obj(v))return NULL;
    yyjson_val *k,*item,*r=NULL;size_t i,n,kl=strlen(key);
    yyjson_obj_foreach(v,i,n,k,item)
        if(yyjson_get_len(k)==kl&&!memcmp(yyjson_get_str(k),key,kl))r=item;
    return r;
}
static bool uint_value(yyjson_val *v,uint64_t *out) {
    if(!yyjson_is_raw(v))return false;
    const char *p=yyjson_get_raw(v);size_t len=yyjson_get_len(v);uint64_t n=0;
    if(!p||!len)return false;
    for(size_t i=0;i<len;++i){
        unsigned char c=(unsigned char)p[i];
        if(c<'0'||c>'9')return false;
        unsigned d=(unsigned)(c-'0');
        if(n>(UINT64_MAX-d)/10U)return false;
        n=n*10U+d;
    }
    *out=n;return true;
}
static uint64_t uint_or(yyjson_val *v,uint64_t fallback) {
    uint64_t n;return uint_value(v,&n)?n:fallback;
}
static int fail(const char **detail,int status,const char *message){*detail=message;return status;}
static int output(yyjson_mut_doc *doc,yyjson_mut_val *root,char **json,const char **detail) {
    if(!root){yyjson_mut_doc_free(doc);return fail(detail,500,"synthetic Home history projection unavailable");}
    yyjson_mut_doc_set_root(doc,root);*json=yyjson_mut_write(doc,0,NULL);yyjson_mut_doc_free(doc);
    if(!*json)return fail(detail,500,"synthetic Home history projection unavailable");
    return 200;
}
/* Filter strings before item cap; truncate scalar count only for log lines.
 * All sample markers remain inert text, with no URL interpretation. */
static int add_strings(yyjson_mut_doc *doc,yyjson_mut_val *root,const char *key,
                       yyjson_val *v,size_t cap,size_t chars) {
    yyjson_mut_val *arr=yyjson_mut_arr(doc);
    if(!arr)return 500;
    if(yyjson_is_arr(v)){
        yyjson_val *item;size_t i,n,count=0;
        yyjson_arr_foreach(v,i,n,item){
            if(count>=cap)break;
            if(!yyjson_is_str(item))continue;
            vr_youtube_home_history_text t={yyjson_get_str(item),yyjson_get_len(item)};
            if(!valid_text(t))return 501;
            if(chars)t.length=prefix(t,chars);
            yyjson_mut_val *s=yyjson_mut_strncpy(doc,t.data,t.length);
            if(!s||!yyjson_mut_arr_append(arr,s))return 500;
            ++count;
        }
    }
    return yyjson_mut_obj_add_val(doc,root,key,arr)?200:500;
}

int vr_youtube_home_history_project(vr_youtube_home_history_text response,
    vr_youtube_home_history_text failure,char **json,const char **detail) {
    if(!json||!detail)return 500;
    *json=NULL;*detail=NULL;
    if(failure.data?!valid_text(failure):failure.length!=0)
        return fail(detail,501,"synthetic Home failure marker outside qualified bounds");
    yyjson_doc *in=decoded(response);
    if(!in)return fail(detail,501,"synthetic Home response outside qualified bounds");
    yyjson_val *v=yyjson_doc_get_root(in);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL;
    if(!root){yyjson_doc_free(in);return output(doc,NULL,json,detail);}
    struct counter { const char *source,*dest; } map[]={
        {"discovered_count","home_scan_last_discovered_count"},
        {"started_pipeline_job_ids","home_scan_last_started_count"},
        {"skipped_duplicates","home_scan_last_skipped_duplicates"},
        {"failed_count","home_scan_last_failed_count"},
        {"candidate_count","home_scan_last_candidate_count"},
        {"explicit_shorts_count","home_scan_last_explicit_shorts_count"},
        {"known_duration_count","home_scan_last_known_duration_count"},
        {"unknown_duration_count","home_scan_last_unknown_duration_count"},
        {"below_min_duration_count","home_scan_last_below_min_duration_count"},
        {"kept_unknown_duration_count","home_scan_last_kept_unknown_duration_count"},
        {"eligible_count","home_scan_last_eligible_count"}
    };
    int status=200;
    for(size_t i=0;i<sizeof(map)/sizeof(map[0]);++i) {
        yyjson_val *item=last(v,map[i].source);
        uint64_t n=i==1U?(uint64_t)yyjson_arr_size(item):uint_or(item,0);
        if(!yyjson_mut_obj_add_uint(doc,root,map[i].dest,n)){status=500;break;}
    }
    if(status==200)status=add_strings(doc,root,"home_scan_last_log_lines",last(v,"log_lines"),40U,240U);
    if(status==200)status=add_strings(doc,root,"home_scan_last_sample_urls",last(v,"sample_urls"),10U,0U);
    if(!failure.data&&uint_or(last(v,"failed_count"),0)>0)
        failure=LIT("one or more YouTube Home candidates could not be enqueued");
    if(status==200&&failure.data&&!yyjson_mut_obj_add_strncpy(doc,root,"home_scan_last_error",
                failure.data,prefix(failure,1000U)))status=500;
    yyjson_doc_free(in);
    if(status!=200){
        yyjson_mut_doc_free(doc);
        return fail(detail,status,status==501?"synthetic Home display marker outside qualified bounds":
            "synthetic Home history projection unavailable");
    }
    return output(doc,root,json,detail);
}
int vr_youtube_home_options_project(vr_youtube_home_history_text options,char **json,const char **detail) {
    if(!json||!detail)return 500;
    *json=NULL;*detail=NULL;
    yyjson_doc *in=decoded(options);
    if(!in)return fail(detail,501,"synthetic Home options outside qualified bounds");
    yyjson_val *v=yyjson_doc_get_root(in);
    uint64_t limit=uint_or(last(v,"home_scan_limit"),10);
    if(limit<1U)limit=1U;else if(limit>100U)limit=100U;
    bool long_only=yyjson_is_true(last(v,"home_scan_long_videos_only"));
    uint64_t duration=uint_or(last(v,"home_scan_min_duration_seconds"),180);
    if(duration>86400U)duration=86400U;
    yyjson_doc_free(in);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL;
    bool ok=root&&yyjson_mut_obj_add_uint(doc,root,"limit",limit)&&
        yyjson_mut_obj_add_bool(doc,root,"long_only",long_only)&&yyjson_mut_obj_add_uint(doc,root,"duration",duration);
    return output(doc,ok?root:NULL,json,detail);
}
