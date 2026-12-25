#include "videoroll/publish_review_model_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define REVIEW_TEXT_MAX (2U*1024U*1024U)
#define REVIEW_ENVELOPE_MAX 65536U
#define REVIEW_RISK_MAX 20U
#define REVIEW_WIDTH_MAX 12000U
#define REVIEW_OVERLAP_MAX 300U
typedef struct { char *data; size_t length; } owned_text;
typedef struct { bool approved; owned_text reason, tags[REVIEW_RISK_MAX]; size_t count; } report;

static bool unicode_white(UChar32 cp) {
    return (cp>=9 && cp<=13) || cp==32 || cp==0x85 || cp==0xa0 ||
        cp==0x1680 || (cp>=0x2000 && cp<=0x200a) || cp==0x2028 ||
        cp==0x2029 || cp==0x202f || cp==0x205f || cp==0x3000;
}
static bool valid(vr_review_text text) {
    if (!text.data || text.length>REVIEW_TEXT_MAX) return false;
    for (int32_t i=0;i<(int32_t)text.length;) {
        UChar32 cp;U8_NEXT((const uint8_t *)text.data,i,(int32_t)text.length,cp);
        if (cp<0) return false;
    }
    return true;
}
static size_t advance(vr_review_text text,size_t start,size_t count) {
    int32_t p=(int32_t)start;
    while (p<(int32_t)text.length && count--) {
        UChar32 cp;U8_NEXT((const uint8_t *)text.data,p,(int32_t)text.length,cp);
        (void)cp;
    }
    return (size_t)p;
}
void vr_review_model_plan_clear(vr_review_model_plan *plan) {
    if (plan) { free(plan->windows);memset(plan,0,sizeof(*plan)); }
}
int vr_review_model_plan_make(vr_review_text title,vr_review_text summary,
                              vr_review_text subtitle,vr_review_text rules,
                              bool context_set,uint64_t context,
                              vr_review_model_plan *plan,const char **detail) {
    if (!plan || !detail) return 500;
    memset(plan,0,sizeof(*plan));
    *detail="review core input exceeds qualified bounds";
    if (!valid(title)||!valid(summary)||!valid(subtitle)||!valid(rules)) return 501;
    if (!context_set) context=32768U;
    /* Rust measures byte lengths for metadata overhead, then scalar
     * lengths for windows. All lengths are already bounded. */
    uint64_t overhead=(uint64_t)(title.length+summary.length+rules.length+4096U+1024U);
    uint64_t budget=context>overhead?context-overhead:0;
    if (budget<1024U) {
        *detail="AI review model context too small for rules and metadata";
        return 502;
    }
    uint64_t width=budget/4U;
    if (width<256U) width=256U;
    if (width>REVIEW_WIDTH_MAX) width=REVIEW_WIDTH_MAX;
    plan->width=(size_t)width;
    plan->overlap=plan->width/8U;
    if (plan->overlap>REVIEW_OVERLAP_MAX) plan->overlap=REVIEW_OVERLAP_MAX;
    size_t start=0,capacity=0;
    for (;;) {
        if (plan->count==capacity) {
            capacity=capacity?capacity*2U:8U;
            vr_review_window *p=realloc(plan->windows,capacity*sizeof(*p));
            if (!p) {
                vr_review_model_plan_clear(plan);
                *detail="review core allocation failed";return 500;
            }
            plan->windows=p;
        }
        size_t end=advance(subtitle,start,plan->width);
        plan->windows[plan->count++]=(vr_review_window){start,end-start};
        if (end==subtitle.length) break;
        start=advance(subtitle,start,plan->width-plan->overlap);
    }
    *detail=NULL;
    return 200;
}
static owned_text limited(vr_review_text text,size_t max) {
    int32_t left=0,right=(int32_t)text.length;
    while (left<right) {
        int32_t p=left;UChar32 cp;U8_NEXT((const uint8_t *)text.data,p,right,cp);
        if (!unicode_white(cp)) break;
        left=p;
    }
    while (right>left) {
        int32_t p=right;UChar32 cp;U8_PREV((const uint8_t *)text.data,left,p,cp);
        if (!unicode_white(cp)) break;
        right=p;
    }
    vr_review_text trimmed={text.data+left,(size_t)(right-left)};
    size_t cut=advance(trimmed,0,max);
    bool ellipsis=cut<trimmed.length && max>1U;
    if (ellipsis) cut=advance(trimmed,0,max-1U);
    size_t n=cut+(ellipsis?3U:0U);
    char *p=malloc(n+1U);
    if (!p) return (owned_text){NULL,0};
    memcpy(p,trimmed.data,cut);
    if (ellipsis) memcpy(p+cut,"…",3U);
    p[n]='\0';
    return (owned_text){p,n};
}
static yyjson_val *last(yyjson_val *object,const char *key) {
    yyjson_val *k,*v,*found=NULL;size_t i,n,len=strlen(key);
    yyjson_obj_foreach(object,i,n,k,v) {
        if (yyjson_get_len(k)==len && !memcmp(yyjson_get_str(k),key,len)) found=v;
    }
    return found;
}
/* Qualify the entire parsed Value before extracting any fields. Serde can
 * reject even ignored duplicate values. yyjson/serde near-maximum number
 * and recursion boundary differences are deliberately held, not approved. */
static bool qualified(yyjson_val *v,unsigned depth) {
    if (yyjson_is_real(v)) {
        double n=yyjson_get_real(v);
        if (!isfinite(n) || fabs(n)>1e308) return false;
    }
    if (yyjson_is_obj(v)) {
        if (depth>=127U) return false;
        yyjson_val *k,*item;size_t i,n;
        yyjson_obj_foreach(v,i,n,k,item) { (void)k;if (!qualified(item,depth+1U)) return false; }
    } else if (yyjson_is_arr(v)) {
        if (depth>=127U) return false;
        yyjson_val *item;size_t i,n;
        yyjson_arr_foreach(v,i,n,item) if (!qualified(item,depth+1U)) return false;
    }
    return true;
}
static void report_clear(report *r) {
    free(r->reason.data);
    for (size_t i=0;i<r->count;i++) free(r->tags[i].data);
    memset(r,0,sizeof(*r));
}
static int parse_report(vr_review_text envelope,report *r,const char **detail) {
    yyjson_doc *outer=NULL,*inner=NULL;
    int status=502;
    memset(r,0,sizeof(*r));
    if (!envelope.data) { *detail="synthetic response missing";return 502; }
    if (envelope.length>REVIEW_ENVELOPE_MAX) {
        *detail="review envelope exceeds qualified bounds";return 501;
    }
    outer=yyjson_read(envelope.data,envelope.length,0);
    if (!outer) { *detail="AI review response JSON invalid";goto done; }
    yyjson_val *root=yyjson_doc_get_root(outer);
    if (!qualified(root,0)) { status=501;*detail="review JSON exceeds qualified bounds";goto done; }
    /* serde Value::pointer uses object key "0" or array index 0. */
    yyjson_val *choices=last(root,"choices");
    yyjson_val *choice=yyjson_is_obj(choices)?last(choices,"0"):yyjson_arr_get(choices,0);
    yyjson_val *content=last(last(choice,"message"),"content");
    if (!yyjson_is_str(content)) { *detail="AI review response content missing";goto done; }
    inner=yyjson_read(yyjson_get_str(content),yyjson_get_len(content),0);
    if (!inner) { *detail="AI review response is not strict JSON";goto done; }
    yyjson_val *v=yyjson_doc_get_root(inner);
    if (!qualified(v,0)) { status=501;*detail="review JSON exceeds qualified bounds";goto done; }
    yyjson_val *approved=last(v,"approved");
    if (!yyjson_is_bool(approved)) { *detail="AI review did not return boolean approved";goto done; }
    r->approved=yyjson_get_bool(approved);
    yyjson_val *reason=last(v,"reason");
    vr_review_text why=yyjson_is_str(reason)?(vr_review_text){yyjson_get_str(reason),yyjson_get_len(reason)}:
        (vr_review_text){"AI 未给出原因",strlen("AI 未给出原因")};
    r->reason=limited(why,160U);
    if (!r->reason.data) goto memory;
    yyjson_val *tags=last(v,"risk_tags"),*tag;size_t i,n;
    yyjson_arr_foreach(tags,i,n,tag) {
        if (!yyjson_is_str(tag)) continue;
        if (r->count==REVIEW_RISK_MAX) break;
        owned_text t=limited((vr_review_text){yyjson_get_str(tag),yyjson_get_len(tag)},40U);
        if (!t.data) goto memory;
        r->tags[r->count++]=t;
    }
    status=200;*detail=NULL;goto done;
memory:
    status=500;*detail="review core allocation failed";
done:
    yyjson_doc_free(inner);yyjson_doc_free(outer);
    if (status!=200) report_clear(r);
    return status;
}
static bool same(owned_text a,owned_text b) {
    return a.length==b.length && !memcmp(a.data,b.data,a.length);
}
static bool replace_reason(owned_text *reason,const char *prefix,size_t prefix_n,owned_text tail) {
    char *p=malloc(prefix_n+tail.length+1U);
    if (!p) return false;
    memcpy(p,prefix,prefix_n);memcpy(p+prefix_n,tail.data,tail.length);
    p[prefix_n+tail.length]=0;
    free(reason->data);*reason=(owned_text){p,prefix_n+tail.length};
    return true;
}
struct vr_review_model_accumulator {
    owned_text risks[REVIEW_RISK_MAX],reason;
    size_t risk_n,checked,total;
    bool approved,failed;
};
vr_review_model_accumulator *vr_review_model_accumulator_new(size_t total){
    if(!total)return NULL;
    vr_review_model_accumulator *a=calloc(1,sizeof(*a));
    if(a){a->approved=true;a->total=total;}
    return a;
}
void vr_review_model_accumulator_free(vr_review_model_accumulator *a){
    if(!a)return;
    free(a->reason.data);
    for(size_t k=0;k<a->risk_n;k++)free(a->risks[k].data);
    free(a);
}
int vr_review_model_accumulator_accept(vr_review_model_accumulator *a,
    vr_review_text envelope,bool *complete,const char **detail){
    if(!detail||!complete)return 500;
    *complete=false;*detail="review core allocation failed";
    if(!a||a->failed||!a->approved||a->checked>=a->total)return 500;
    report r={0};
    int status=parse_report(envelope,&r,detail);
    if(status!=200){a->failed=true;return status;}
    a->checked++;
    for(size_t j=0;j<r.count;j++){
        bool duplicate=false;
        for(size_t k=0;k<a->risk_n;k++)if(same(a->risks[k],r.tags[j]))duplicate=true;
        if(a->risk_n<REVIEW_RISK_MAX&&!duplicate){
            a->risks[a->risk_n++]=r.tags[j];r.tags[j]=(owned_text){NULL,0};
        }
    }
    char prefix[96];int n=0;
    if(!r.approved){
        a->approved=false;
        n=snprintf(prefix,sizeof(prefix),"第 %zu/%zu 批未通过：",a->checked,a->total);
    }
    bool ok=n>=0&&(size_t)n<sizeof(prefix)&&replace_reason(&a->reason,prefix,(size_t)n,r.reason);
    report_clear(&r);
    if(!ok){a->failed=true;*detail="review core allocation failed";return 500;}
    *complete=!a->approved||a->checked==a->total;*detail=NULL;return 200;
}
int vr_review_model_accumulator_finish(vr_review_model_accumulator *a,char **response,const char **detail){
    if(!response||!detail)return 500;
    *response=NULL;*detail="review core allocation failed";
    if(!a||a->failed||!a->checked||(a->approved&&a->checked!=a->total))return 500;
    if(a->approved&&a->total>1U){
        char all[96];int n=snprintf(all,sizeof(all),"全部 %zu 批审核通过",a->total);
        if(n<0||(size_t)n>=sizeof(all)||!replace_reason(&a->reason,all,(size_t)n,(owned_text){"",0}))return 500;
    }
    int status=500;
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=out?yyjson_mut_obj(out):NULL,*tags=out?yyjson_mut_arr(out):NULL;
    if(!root||!tags||
       !yyjson_mut_obj_add_bool(out,root,"approved",a->approved)||
       !yyjson_mut_obj_add_val(out,root,"reason",yyjson_mut_strncpy(out,a->reason.data,a->reason.length))||
       !yyjson_mut_obj_add_val(out,root,"risk_tags",tags)||
       !yyjson_mut_obj_add_uint(out,root,"batches_total",(uint64_t)a->total)||
       !yyjson_mut_obj_add_uint(out,root,"batches_checked",(uint64_t)a->checked))goto done;
    for(size_t k=0;k<a->risk_n;k++)if(!yyjson_mut_arr_append(tags,yyjson_mut_strncpy(out,a->risks[k].data,a->risks[k].length)))goto done;
    yyjson_mut_doc_set_root(out,root);
    *response=yyjson_mut_write(out,0,NULL);
    if(*response){status=200;*detail=NULL;}
done:
    yyjson_mut_doc_free(out);return status;
}
int vr_review_model_aggregate(const vr_review_model_plan *plan,
                              const vr_review_text *envelopes,size_t count,
                              char **response,const char **detail){
    if(!response||!detail)return 500;
    *response=NULL;*detail="review core allocation failed";
    if(!plan||!plan->windows||!plan->count||(count&&!envelopes))return 500;
    vr_review_model_accumulator *a=vr_review_model_accumulator_new(plan->count);
    if(!a)return 500;
    int status=500;bool complete=false;
    for(size_t i=0;i<plan->count;i++){
        status=vr_review_model_accumulator_accept(a,i<count?envelopes[i]:(vr_review_text){NULL,0},&complete,detail);
        if(status!=200||complete)break;
    }
    if(status==200&&complete)status=vr_review_model_accumulator_finish(a,response,detail);
    vr_review_model_accumulator_free(a);return status;
}
