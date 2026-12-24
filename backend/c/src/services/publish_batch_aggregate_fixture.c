#include "videoroll/publish_batch_aggregate_fixture.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define RAW_MAX (2U*1024U*1024U)
#define MARKER_MAX 65536U
#define TARGET_MAX 64U
#define LATEST_MAX 256U
#define STATE_MAX 4096U

static int fail(const char **detail,int status,const char *message){*detail=message;return status;}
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
static yyjson_doc *decoded(vr_publish_batch_aggregate_text raw){
    if(!raw.data||!raw.length||raw.length>RAW_MAX)return NULL;
    yyjson_doc *doc=yyjson_read(raw.data,raw.length,0);
    if(doc&&!depth_ok(yyjson_doc_get_root(doc),0)){yyjson_doc_free(doc);doc=NULL;}
    return doc;
}
static yyjson_val *last(yyjson_val *v,const char *key,size_t length){
    if(!yyjson_is_obj(v))return NULL;
    yyjson_val *k,*item,*r=NULL;size_t i,n;
    yyjson_obj_foreach(v,i,n,k,item)
        if(yyjson_get_len(k)==length&&!memcmp(yyjson_get_str(k),key,length))r=item;
    return r;
}
#define GET(v,s) last((v),(s),sizeof(s)-1U)
static bool lit(yyjson_val *v,const char *s){
    size_t n=strlen(s);
    return yyjson_is_str(v)&&yyjson_get_len(v)==n&&!memcmp(yyjson_get_str(v),s,n);
}
static bool marker(yyjson_val *v){
    return yyjson_is_str(v)&&yyjson_get_len(v)<=MARKER_MAX;
}
/* A typed String map after decoding the fixture Value. Last duplicate
 * occurrence is authoritative, matching serde_json Value object semantics. */
static bool latest_ok(yyjson_val *v){
    if(!yyjson_is_obj(v)||yyjson_obj_size(v)>LATEST_MAX)return false;
    yyjson_val *k,*item;size_t i,n;
    yyjson_obj_foreach(v,i,n,k,item){
        if(!marker(k))return false;
        if(last(v,yyjson_get_str(k),yyjson_get_len(k))==item&&!marker(item))return false;
    }
    return true;
}
static int output(yyjson_mut_doc *doc,yyjson_mut_val *root,char **json,const char **detail){
    if(!root){yyjson_mut_doc_free(doc);return fail(detail,500,"synthetic aggregate diagnostic unavailable");}
    yyjson_mut_doc_set_root(doc,root);
    *json=yyjson_mut_write(doc,0,NULL);yyjson_mut_doc_free(doc);
    if(!*json)return fail(detail,500,"synthetic aggregate diagnostic unavailable");
    return 200;
}
int vr_publish_batch_aggregate_label(vr_publish_batch_aggregate_text raw,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;*detail=NULL;
    yyjson_doc *doc=decoded(raw);
    if(!doc)return fail(detail,501,"synthetic batch aggregate outside qualified bounds");
    yyjson_val *root=yyjson_doc_get_root(doc),*targets=GET(root,"targets"),
        *latest=GET(root,"latest"),*outcomes=GET(root,"outcomes");
    if(!yyjson_is_arr(targets)||yyjson_arr_size(targets)>TARGET_MAX||!latest_ok(latest)){
        yyjson_doc_free(doc);return fail(detail,501,"synthetic batch aggregate outside qualified bounds");
    }
    bool success=false,failure=false,pending=false;
    yyjson_val *target;size_t i,n;
    yyjson_arr_foreach(targets,i,n,target){
        if(!marker(target)){
            yyjson_doc_free(doc);return fail(detail,501,"synthetic marker outside qualified bounds");
        }
        const char *k=yyjson_get_str(target);size_t len=yyjson_get_len(target);
        yyjson_val *state=last(latest,k,len);
        /* A present typed latest string, even empty or unrecognized, must
         * not fall through to the synthetic outcome. */
        if(!state) state=GET(last(outcomes,k,len),"state");
        if(lit(state,"submitted")||lit(state,"published"))success=true;
        else if(lit(state,"failed")||lit(state,"unknown"))failure=true;
        else pending=true;
    }
    const char *label=!pending&&!failure?"succeeded":pending?"active":success?"partial_failed":"failed";
    yyjson_doc_free(doc);
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);
    return output(out,out?yyjson_mut_str(out,label):NULL,json,detail);
}
int vr_publish_task_aggregate_label(vr_publish_batch_aggregate_text raw,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;*detail=NULL;
    yyjson_doc *doc=decoded(raw);
    if(!doc)return fail(detail,501,"synthetic task aggregate outside qualified bounds");
    yyjson_val *states=yyjson_doc_get_root(doc);
    if(!yyjson_is_arr(states)||yyjson_arr_size(states)>STATE_MAX){
        yyjson_doc_free(doc);return fail(detail,501,"synthetic task aggregate outside qualified bounds");
    }
    bool active=false,all_succeeded=yyjson_arr_size(states)>0,any_success_or_partial=false;
    yyjson_val *v;size_t i,n;
    yyjson_arr_foreach(states,i,n,v){
        if(lit(v,"active")){active=true;all_succeeded=false;}
        else if(lit(v,"succeeded"))any_success_or_partial=true;
        else if(lit(v,"partial_failed")){all_succeeded=false;any_success_or_partial=true;}
        else if(lit(v,"failed"))all_succeeded=false;
        else {yyjson_doc_free(doc);return fail(detail,501,"synthetic batch state label outside qualified bounds");}
    }
    const char *status,*code=NULL,*message=NULL;
    if(active)status="publishing";
    else if(all_succeeded)status="published";
    else if(any_success_or_partial){
        status="publishing";code="PUBLISH_PARTIAL_FAILURE";
        /* Exact original display text, not an instruction to retry. */
        message="one or more publish targets failed; retry only failed targets";
    }else{
        status="failed";code="PUBLISH_FAILED";message="all publish targets failed";
    }
    yyjson_doc_free(doc);
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=out?yyjson_mut_obj(out):NULL;
    bool ok=obj&&yyjson_mut_obj_add_str(out,obj,"status",status)&&
        (code?yyjson_mut_obj_add_str(out,obj,"error_code",code):yyjson_mut_obj_add_null(out,obj,"error_code"))&&
        (message?yyjson_mut_obj_add_str(out,obj,"error_message",message):yyjson_mut_obj_add_null(out,obj,"error_message"));
    return output(out,ok?obj:NULL,json,detail);
}
