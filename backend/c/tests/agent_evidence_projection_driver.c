#define _POSIX_C_SOURCE 200809L
#include "videoroll/agent_evidence_projection_fixture.h"
#include "yyjson.h"
#include <float.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(double)==sizeof(uint64_t)&&DBL_MANT_DIG==53&&DBL_MAX_EXP==1024,"fixture binary64 required");
static vr_agent_evidence_span span(yyjson_val *v){
    return yyjson_is_str(v)?(vr_agent_evidence_span){yyjson_get_str(v),yyjson_get_len(v)}:
        (vr_agent_evidence_span){0};
}
static bool is_text(yyjson_val *v,const char *s){
    vr_agent_evidence_span p=span(v);return p.data&&p.length==strlen(s)&&!memcmp(p.data,s,p.length);
}
static int hex(char c){
    if(c>='0'&&c<='9')return c-'0';
    if(c>='a'&&c<='f')return c-'a'+10;
    return -1;
}
static bool uuid(yyjson_val *v,unsigned char id[16]){
    vr_agent_evidence_span p=span(v); if(!p.data||p.length!=36U)return false;
    size_t at=0U;
    for(size_t i=0;i<16U;++i){
        if(i==4U||i==6U||i==8U||i==10U){if(p.data[at++]!='-')return false;}
        int a=hex(p.data[at++]),b=hex(p.data[at++]);if(a<0||b<0)return false;
        id[i]=(unsigned char)(a*16+b);
    }
    return true;
}
static void uuid_text(const unsigned char id[16],char out[37]){
    static const char h[]="0123456789abcdef";size_t at=0U;
    for(size_t i=0;i<16U;++i){
        if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';
        out[at++]=h[id[i]>>4U];out[at++]=h[id[i]&15U];
    }
    out[at]='\0';
}
static bool score(yyjson_val *v,double *out){
    vr_agent_evidence_span s=span(v);if(!s.data||s.length!=16U)return false;
    uint64_t bits=0U;
    for(size_t i=0;i<s.length;++i){int a=hex(s.data[i]);if(a<0)return false;bits=(bits<<4U)|(uint64_t)a;}
    memcpy(out,&bits,sizeof(bits));return true;
}
static bool score_text(double score_value,char out[17]){
    uint64_t bits;memcpy(&bits,&score_value,sizeof(bits));
    return snprintf(out,17U,"%016" PRIx64,bits)==16;
}
static bool hit(yyjson_val *v,vr_agent_evidence_hit *r){
    if(!yyjson_is_obj(v)||!uuid(yyjson_obj_get(v,"id"),r->id)||!score(yyjson_obj_get(v,"score_bits"),&r->score))return false;
    yyjson_val *ref=yyjson_obj_get(v,"source_ref");
    if(ref&&!yyjson_is_null(ref)&&!yyjson_is_str(ref))return false;
    r->kind=span(yyjson_obj_get(v,"kind"));r->title=span(yyjson_obj_get(v,"title"));
    r->source_ref=span(ref);r->content=span(yyjson_obj_get(v,"content"));r->scope=span(yyjson_obj_get(v,"scope"));
    return true;
}
static bool hits(yyjson_val *v,vr_agent_evidence_hit *rows,vr_agent_evidence_hits *out){
    if(!yyjson_is_arr(v)||yyjson_arr_size(v)>VR_AGENT_EVIDENCE_LIST_LIMIT)return false;
    *out=(vr_agent_evidence_hits){rows,yyjson_arr_size(v)};
    for(size_t i=0;i<out->count;++i)if(!hit(yyjson_arr_get(v,i),&rows[i]))return false;
    return true;
}
static bool webrow(yyjson_val *v,vr_agent_evidence_web *row){
    if(!yyjson_is_obj(v))return false;
    *row=(vr_agent_evidence_web){span(yyjson_obj_get(v,"title")),span(yyjson_obj_get(v,"url")),span(yyjson_obj_get(v,"snippet"))};
    return true;
}
static bool weblist(yyjson_val *v,vr_agent_evidence_web *rows,vr_agent_evidence_web_list *out){
    if(!yyjson_is_arr(v)||yyjson_arr_size(v)>VR_AGENT_EVIDENCE_LIST_LIMIT)return false;
    *out=(vr_agent_evidence_web_list){rows,yyjson_arr_size(v)};
    for(size_t i=0;i<out->count;++i)if(!webrow(yyjson_arr_get(v,i),&rows[i]))return false;
    return true;
}
static bool add(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,vr_agent_evidence_span s){
    return yyjson_mut_obj_add_val(d,obj,key,s.data?yyjson_mut_strncpy(d,s.data,s.length):yyjson_mut_null(d));
}
static bool hit_output(yyjson_mut_doc *d,yyjson_mut_val *a,const vr_agent_evidence_hit *h){
    char id[37],bits[17];uuid_text(h->id,id);
    yyjson_mut_val *entry=yyjson_mut_obj(d),*obj=yyjson_mut_obj(d);
    return entry&&obj&&score_text(h->score,bits)&&yyjson_mut_obj_add_strcpy(d,obj,"id",id)&&
        add(d,obj,"kind",h->kind)&&add(d,obj,"title",h->title)&&add(d,obj,"source_ref",h->source_ref)&&
        add(d,obj,"content",h->content)&&add(d,obj,"scope",h->scope)&&yyjson_mut_obj_add_real(d,obj,"score",h->score)&&
        yyjson_mut_obj_add_val(d,entry,"hit",obj)&&yyjson_mut_obj_add_strcpy(d,entry,"score_bits",bits)&&
        yyjson_mut_arr_append(a,entry);
}
static bool serial_output(yyjson_mut_doc *d,yyjson_mut_val *out,const vr_agent_evidence_serial *r){
    yyjson_mut_val *response=yyjson_mut_obj_add_obj(d,out,"result");
    yyjson_mut_val *a=response?yyjson_mut_obj_add_arr(d,response,"results"):NULL;
    yyjson_mut_val *scores=yyjson_mut_obj_add_arr(d,out,"score_bits");
    if(!a||!scores||!add(d,response,"action",r->action)||!add(d,response,"query",r->query))return false;
    for(size_t i=0;i<r->count;++i){
        const vr_agent_evidence_serial_row *h=&r->items[i];
        char id[37],bits[17];uuid_text(h->id,id);
        yyjson_mut_val *o=yyjson_mut_obj(d);
        if(!o||!score_text(h->score,bits)||!yyjson_mut_obj_add_strcpy(d,o,"id",id)||
           !add(d,o,"title",h->title)||!add(d,o,"content",h->content)||!add(d,o,"source",h->source)||
           !yyjson_mut_obj_add_real(d,o,"score",h->score)||!yyjson_mut_arr_append(a,o)||
           !yyjson_mut_arr_add_strcpy(d,scores,bits))return false;
    }
    return true;
}
static vr_agent_evidence_status run_web(yyjson_val *in,yyjson_mut_doc *d,yyjson_mut_val *out){
    yyjson_val *aw=yyjson_obj_get(in,"allow_web"),*pe=yyjson_obj_get(in,"page_enabled"),*ak=yyjson_obj_get(in,"allow_wiki");
    if(!yyjson_is_bool(aw)||!yyjson_is_bool(pe)||!yyjson_is_bool(ak))return VR_AGENT_EVIDENCE_HELD;
    bool allow_web=yyjson_get_bool(aw),page_enabled=yyjson_get_bool(pe),allow_wiki=yyjson_get_bool(ak);
    vr_agent_evidence_web initial[VR_AGENT_EVIDENCE_LIST_LIMIT],wiki[VR_AGENT_EVIDENCE_LIST_LIMIT],page={0};
    vr_agent_evidence_web_list il={0},wl={0};
    if(!weblist(yyjson_obj_get(in,"initial"),initial,&il))return VR_AGENT_EVIDENCE_HELD;
    yyjson_val *pv=yyjson_obj_get(in,"page");const vr_agent_evidence_web *p=NULL;
    if(allow_web&&page_enabled&&il.count&&pv&&!yyjson_is_null(pv)){
        if(!webrow(pv,&page))return VR_AGENT_EVIDENCE_HELD;
        p=&page;
    }
    if(allow_wiki&&!weblist(yyjson_obj_get(in,"wiki"),wiki,&wl))wl=(vr_agent_evidence_web_list){NULL,VR_AGENT_EVIDENCE_LIST_LIMIT+1U};
    vr_agent_evidence_web_result result;
    vr_agent_evidence_status state=vr_agent_evidence_web_merge(allow_web,page_enabled,il,p,allow_wiki,wl,&result);
    if(state!=VR_AGENT_EVIDENCE_OK)return state;
    yyjson_mut_val *arr=yyjson_mut_obj_add_arr(d,out,"web");
    if(!arr)return VR_AGENT_EVIDENCE_HELD;
    for(size_t i=0;i<result.count;++i){
        const vr_agent_evidence_web *r=&result.items[i];yyjson_mut_val *o=yyjson_mut_obj(d);
        if(!o||!add(d,o,"title",r->title)||!add(d,o,"url",r->marker)||!add(d,o,"snippet",r->snippet)||
           !yyjson_mut_arr_append(arr,o))return VR_AGENT_EVIDENCE_HELD;
    }
    return VR_AGENT_EVIDENCE_OK;
}
static vr_agent_evidence_status run(yyjson_val *in,yyjson_mut_doc *d,yyjson_mut_val *out){
    if(!yyjson_is_obj(in))return VR_AGENT_EVIDENCE_HELD;
    yyjson_val *op=yyjson_obj_get(in,"op");
    if(is_text(op,"web"))return run_web(in,d,out);
    vr_agent_evidence_hit a[VR_AGENT_EVIDENCE_LIST_LIMIT],b[VR_AGENT_EVIDENCE_LIST_LIMIT];
    vr_agent_evidence_hits al={0},bl={0};vr_agent_evidence_merge result;
    bool ok=false;
    if(is_text(op,"initial")){
        yyjson_val *e=yyjson_obj_get(in,"original_enabled"),*n=yyjson_obj_get(in,"native_enabled");
        if(!yyjson_is_bool(e)||!yyjson_is_bool(n))return VR_AGENT_EVIDENCE_HELD;
        bool ee=yyjson_get_bool(e),nn=yyjson_get_bool(n);
        if((ee&&!hits(yyjson_obj_get(in,"exact"),a,&al))||(nn&&!hits(yyjson_obj_get(in,"native"),b,&bl)))return VR_AGENT_EVIDENCE_HELD;
        ok=vr_agent_evidence_initial(ee,al,nn,bl,&result);
    }else if(is_text(op,"extra")){
        ok=hits(yyjson_obj_get(in,"initial"),a,&al)&&hits(yyjson_obj_get(in,"extra"),b,&bl)&&
           vr_agent_evidence_extra(al,bl,&result);
    }else if(is_text(op,"serial")){
        vr_agent_evidence_serial serial;
        ok=hits(yyjson_obj_get(in,"rows"),a,&al)&&vr_agent_evidence_serial_result(al,&serial)&&serial_output(d,out,&serial);
        return ok?VR_AGENT_EVIDENCE_OK:VR_AGENT_EVIDENCE_HELD;
    }
    if(!ok)return VR_AGENT_EVIDENCE_HELD;
    yyjson_mut_val *arr=yyjson_mut_obj_add_arr(d,out,"hits");if(!arr)return VR_AGENT_EVIDENCE_HELD;
    for(size_t i=0;i<result.count;++i)if(!hit_output(d,arr,&result.items[i]))return VR_AGENT_EVIDENCE_HELD;
    return VR_AGENT_EVIDENCE_OK;
}
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t n;int rc=0;
    while((n=getline(&line,&cap,stdin))>=0){
        if(n>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *input=yyjson_read(line,(size_t)n,0);yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
        yyjson_mut_val *out=d?yyjson_mut_obj(d):NULL;
        vr_agent_evidence_status state=out?run(input?yyjson_doc_get_root(input):NULL,d,out):VR_AGENT_EVIDENCE_HELD;
        if(state==VR_AGENT_EVIDENCE_OK&&!yyjson_mut_obj_add_bool(d,out,"ok",true))state=VR_AGENT_EVIDENCE_HELD;
        if(state!=VR_AGENT_EVIDENCE_OK){
            yyjson_mut_doc_free(d);d=yyjson_mut_doc_new(NULL);out=d?yyjson_mut_obj(d):NULL;
            if(!out||!yyjson_mut_obj_add_bool(d,out,"ok",false)||
                (state==VR_AGENT_EVIDENCE_PAGE_MISMATCH&&!yyjson_mut_obj_add_strcpy(d,out,"error","page receipt source mismatch")))rc=2;
        }
        if(!rc)yyjson_mut_doc_set_root(d,out);
        char *s=rc?NULL:yyjson_mut_write(d,0,NULL);if(s)puts(s);else rc=2;
        free(s);yyjson_mut_doc_free(d);yyjson_doc_free(input);if(rc)break;
    }
    free(line);return rc;
}
