/* TEST ONLY. Synthetic translation flow exercising dormant helpers together.
 * No production entry point, DB, filesystem checkpoint, or full LLM prompt.
 * Network is restricted by model_client to numeric local mock HTTP. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/model_translation.h"
#include "videoroll/translation_batch.h"
#include "videoroll/translation_checkpoint.h"
#include "videoroll/translation_glossary.h"
#include "videoroll/translation_quality.h"
#include "videoroll/translation_memory.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROWS 4U
#define CHECKPOINT_ID "fixture-v1"
static const char *const texts[ROWS]={"alpha resistor 10V","beta capacitor","gamma transistor","delta diode"};
static const char glossary_raw[]="{\"resistor\":\"电阻\",\"capacitor\":\"电容\",\"transistor\":\"晶体管\",\"diode\":\"二极管\"}";

typedef struct {
    vr_model_provider provider;
    vr_translation_rows batch,partial;
    char *memory,*summary,*context;size_t memory_n,summary_n,context_n;
    unsigned requests,attempts,cancel_after;
    const char *error;bool recoverable;
} fixture;
typedef struct {char *content;size_t length;} response;
static void observed(void *opaque,const vr_model_result *r){(void)r;((fixture*)opaque)->attempts++;}
static bool copy_row(vr_translation_row *r,const char *text,size_t n){
    char *copy=malloc(n+1U);if(!copy)return false;
    if(n)memcpy(copy,text,n);
    copy[n]=0;free(r->text);r->text=copy;r->length=n;return true;
}
static bool rows_from(yyjson_val *array,vr_translation_rows *rows){
    if(!yyjson_is_arr(array)||yyjson_arr_size(array)!=ROWS)return false;
    rows->rows=calloc(ROWS,sizeof(*rows->rows));if(!rows->rows)return false;rows->count=ROWS;
    size_t i,n;yyjson_val *v;
    yyjson_arr_foreach(array,i,n,v){
        if(!yyjson_is_str(v)||!copy_row(&rows->rows[i],yyjson_get_str(v),yyjson_get_len(v)))return false;
    }
    return true;
}
static yyjson_mut_val *rows_json(yyjson_mut_doc *doc,const vr_translation_rows *rows){
    yyjson_mut_val *array=yyjson_mut_arr(doc);
    for(size_t i=0;i<rows->count;i++){
        const vr_translation_row *r=&rows->rows[i];
        yyjson_mut_arr_append(array,yyjson_mut_strncpy(doc,r->text?r->text:"",r->length));
    }
    return array;
}
static yyjson_doc *immutable(yyjson_mut_doc *doc){
    size_t n=0;char *raw=yyjson_mut_write(doc,0,&n);
    yyjson_doc *out=raw?yyjson_read(raw,n,0):NULL;free(raw);return out;
}
static bool replace_memory(fixture *f,yyjson_mut_doc *doc){
    size_t n=0;char *raw=yyjson_mut_write(doc,0,&n);
    if(!raw)return false;
    free(f->memory);f->memory=raw;f->memory_n=n;return true;
}
static bool restore(fixture *f,yyjson_val *raw){
    yyjson_mut_doc *state=NULL;vr_error e;vr_error_clear(&e);bool accepted=false;
    if(!vr_translation_checkpoint_restore(yyjson_get_str(raw),yyjson_get_len(raw),VR_TRANSLATION_CHECKPOINT_PARTIAL,
       true,1U,CHECKPOINT_ID,sizeof(CHECKPOINT_ID)-1U,ROWS,&accepted,&state,&e))return false;
    if(!accepted&&!vr_translation_checkpoint_new_partial(CHECKPOINT_ID,sizeof(CHECKPOINT_ID)-1U,ROWS,&state,&e))return false;
    yyjson_doc *read=immutable(state);yyjson_mut_doc_free(state);
    if(!read)return false;
    yyjson_val *root=yyjson_doc_get_root(read),*summary=yyjson_obj_get(root,"summary");
    bool ok=rows_from(yyjson_obj_get(root,"rows"),&f->partial);
    f->memory=yyjson_val_write(yyjson_obj_get(root,"update"),0,&f->memory_n);
    f->summary_n=yyjson_get_len(summary);f->summary=malloc(f->summary_n+1U);
    if(f->summary){memcpy(f->summary,yyjson_get_str(summary),f->summary_n);f->summary[f->summary_n]=0;}
    yyjson_doc_free(read);
    return ok&&f->memory&&f->summary;
}
static bool init_context(fixture *f,yyjson_val *glossary){
    vr_error e;vr_error_clear(&e);
    yyjson_doc *base=yyjson_read("{\"context\":{\"batch\":{\"segment_start\":10,\"segment_end\":13},\"scene\":{\"scene_id\":2,\"batch_offset\":0,\"batch_count\":4}}}",
        strlen("{\"context\":{\"batch\":{\"segment_start\":10,\"segment_end\":13},\"scene\":{\"scene_id\":2,\"batch_offset\":0,\"batch_count\":4}}}"),0);
    yyjson_mut_doc *context=base?yyjson_doc_mut_copy(base,NULL):NULL;yyjson_doc_free(base);
    yyjson_mut_doc *constraints=NULL;
    if(!context||!vr_translation_constraints(&f->batch,glossary,NULL,&constraints,&e)){
        yyjson_mut_doc_free(context);return false;
    }
    yyjson_mut_val *copy=yyjson_mut_val_mut_copy(context,yyjson_mut_doc_get_root(constraints));
    bool ok=copy&&yyjson_mut_obj_add_val(context,yyjson_mut_doc_get_root(context),"translation_constraints",copy);
    if(ok)f->context=yyjson_mut_write(context,0,&f->context_n);
    yyjson_mut_doc_free(context);yyjson_mut_doc_free(constraints);
    return ok&&f->context;
}
static vr_translation_rows slice(vr_translation_rows *r,vr_translation_range range){
    return (vr_translation_rows){.rows=r->rows+range.start,.count=range.end-range.start};
}
static yyjson_mut_doc *make_payload(const vr_translation_rows *source,const vr_translation_rows *draft,
                                   yyjson_val *issues,yyjson_val *context){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return NULL;
    yyjson_mut_val *root=yyjson_mut_obj(d),*messages=yyjson_mut_arr(d),*rows=yyjson_mut_arr(d);
    yyjson_mut_doc_set_root(d,root);
    bool repair=draft!=NULL;
    bool include[ROWS]={0};
    if(repair){
        size_t i,n;yyjson_val *issue;
        yyjson_arr_foreach(issues,i,n,issue){
            yyjson_val *type=yyjson_obj_get(issue,"type"),*idx=yyjson_obj_get(issue,"idx");
            const char *t=yyjson_get_str(type);uint64_t id=yyjson_get_uint(idx);
            if(t&&!strcmp(t,"number_mismatch"))continue;
            if(yyjson_is_uint(idx)&&id>0U&&id<=source->count)include[id-1U]=true;
        }
    }
    for(size_t i=0;i<source->count;i++){
        if(repair&&!include[i])continue;
        yyjson_mut_val *row=yyjson_mut_obj(d);
        yyjson_mut_obj_add_uint(d,row,"i",i);
        yyjson_mut_obj_add_val(d,row,"source",yyjson_mut_strncpy(d,source->rows[i].text,source->rows[i].length));
        if(repair){
            const vr_translation_row *r=&draft->rows[i];
            yyjson_mut_obj_add_val(d,row,"draft",yyjson_mut_strncpy(d,r->text?r->text:"",r->length));
        }
        yyjson_mut_arr_append(rows,row);
    }
    yyjson_mut_val *content=rows;
    if(repair){
        content=yyjson_mut_obj(d);
        yyjson_mut_obj_add_val(d,content,"repair_rows",rows);
        yyjson_mut_obj_add_val(d,content,"issues",yyjson_val_mut_copy(d,issues));
        yyjson_val *constraints=yyjson_obj_get(context,"translation_constraints");
        yyjson_mut_obj_add_val(d,content,"translation_constraints",constraints?yyjson_val_mut_copy(d,constraints):yyjson_mut_arr(d));
    }
    char *user=yyjson_mut_val_write(content,0,NULL);
    char *ctx=context?yyjson_val_write(context,0,NULL):strdup("null");
    if(!user||!ctx){free(user);free(ctx);yyjson_mut_doc_free(d);return NULL;}
    yyjson_mut_val *system=yyjson_mut_obj(d),*reference=yyjson_mut_obj(d),*message=yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d,system,"role","system");yyjson_mut_obj_add_str(d,system,"content",repair?"Synthetic repair fixture":"Synthetic translate fixture");
    yyjson_mut_obj_add_str(d,reference,"role","system");yyjson_mut_obj_add_strcpy(d,reference,"content",ctx);
    yyjson_mut_obj_add_str(d,message,"role","user");yyjson_mut_obj_add_strcpy(d,message,"content",user);
    yyjson_mut_arr_append(messages,system);yyjson_mut_arr_append(messages,reference);yyjson_mut_arr_append(messages,message);
    yyjson_mut_obj_add_str(d,root,"model","fixture");yyjson_mut_obj_add_val(d,root,"messages",messages);
    free(user);free(ctx);return d;
}
static bool request(fixture *f,const vr_translation_rows *source,const vr_translation_rows *draft,
                    yyjson_val *issues,yyjson_val *context,response *out){
    memset(out,0,sizeof(*out));f->recoverable=false;
    if(f->cancel_after&&f->requests>=f->cancel_after){f->error="canceled_before_next_request";return false;}
    yyjson_mut_doc *payload=make_payload(source,draft,issues,context);
    size_t n=0;char *body=payload?yyjson_mut_write(payload,0,&n):NULL;yyjson_mut_doc_free(payload);
    if(!body){f->error="fixture_allocation";return false;}
    vr_error e;vr_error_clear(&e);vr_model_translation *op=NULL;
    bool ok=vr_model_translation_start(&f->provider,body,n,256U*1024U,observed,f,&op,&e);free(body);
    if(!ok){f->error="model_setup";return false;}
    f->requests++;
    while(vr_model_translation_result(op)->outcome==VR_MODEL_PENDING)if(!vr_model_translation_poll(op,20U,&e))break;
    const vr_model_result *r=vr_model_translation_result(op);
    ok=r->outcome==VR_MODEL_SUCCESS;
    if(ok){
        yyjson_val *root=yyjson_doc_get_root(r->envelope),*choice=yyjson_arr_get_first(yyjson_obj_get(root,"choices"));
        yyjson_val *value=yyjson_obj_get(yyjson_obj_get(choice,"message"),"content");
        const char *s=yyjson_get_str(value);
        if(s){out->length=yyjson_get_len(value);out->content=malloc(out->length+1U);if(out->content){memcpy(out->content,s,out->length);out->content[out->length]=0;}}
        ok=out->content!=NULL;
        if(!ok){f->error="missing_content";f->recoverable=true;}
    }else{
        f->recoverable=r->outcome==VR_MODEL_TRANSPORT_ERROR||r->outcome==VR_MODEL_READ_ERROR||
            (r->outcome==VR_MODEL_HTTP_ERROR&&(r->status==408||r->status==413||r->status==502||r->status==503||r->status==504||r->rejection==VR_MODEL_REJECT_CONTEXT));
        f->error=r->status==401?"repair_denied":r->status==503?"provider_503":"model_failed";
    }
    vr_model_translation_free(op);return ok;
}
static bool apply_rows(fixture *f,vr_translation_range range,const vr_translation_rows *src){
    if(src->count!=range.end-range.start)return false;
    for(size_t i=0;i<src->count;i++)if(src->rows[i].length&&!copy_row(&f->partial.rows[range.start+i],src->rows[i].text,src->rows[i].length))return false;
    return true;
}
static yyjson_doc *missing_issues(const vr_translation_rows *rows){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *a=yyjson_mut_arr(doc);yyjson_mut_doc_set_root(doc,a);
    for(size_t i=0;i<rows->count;i++)if(!rows->rows[i].length){
        yyjson_mut_val *issue=yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc,issue,"idx",i+1U);yyjson_mut_obj_add_str(doc,issue,"type","missing_translation");
        yyjson_mut_obj_add_str(doc,issue,"severity","error");yyjson_mut_arr_append(a,issue);
    }
    yyjson_doc *out=immutable(doc);yyjson_mut_doc_free(doc);return out;
}
static bool learn(fixture *f,yyjson_val *parsed,const vr_translation_rows *source,yyjson_val *context,const vr_translation_rows *values){
    if(!vr_translation_context_eligible(values))return true;
    vr_error e;vr_error_clear(&e);yyjson_val *update=yyjson_obj_get(parsed,"context_update");
    yyjson_val *scene=yyjson_obj_get(yyjson_obj_get(context,"context"),"scene");
    yyjson_val *sid=yyjson_obj_get(scene,"scene_id");uint64_t scene_id=yyjson_is_uint(sid)?yyjson_get_uint(sid):1U;
    if(yyjson_is_obj(update)){
        size_t n=0;char *raw=yyjson_val_write(update,0,&n);yyjson_mut_doc *memory=NULL;
        bool ok=raw&&vr_translation_memory_merge(f->memory,f->memory_n,raw,n,source,scene_id,false,&memory,&e);
        free(raw);
        if(ok)ok=replace_memory(f,memory);
        yyjson_mut_doc_free(memory);if(!ok)return false;
    }
    char *summary=NULL;size_t n=0;
    if(!vr_translation_running_summary(parsed,true,true,&summary,&n,&e))return false;
    if(n){free(f->summary);f->summary=summary;f->summary_n=n;}else free(summary);
    return true;
}
static bool repair(fixture *f,const vr_translation_rows *source,const vr_translation_rows *draft,
                   yyjson_val *issues,yyjson_val *context,vr_translation_rows *repaired){
    response r={0};vr_error e;vr_error_clear(&e);
    if(!request(f,source,draft,issues,context,&r))return false;
    bool ok=vr_translation_repair(r.content,r.length,draft,issues,repaired,&e);free(r.content);
    if(!ok){f->error="invalid_repair";f->recoverable=e.code==VR_ERROR_UNAVAILABLE;}
    return ok;
}
static bool batch_run(fixture *f,yyjson_val *glossary,size_t *last_width){
    vr_error e;vr_error_clear(&e);vr_translation_adaptive *plan=NULL;
    if(!vr_translation_adaptive_start(&f->partial,ROWS,true,&plan,&e)){f->error="plan_setup";return false;}
    bool done=false,ok=false;
    for(;;){
        vr_translation_range range;
        vr_translation_plan_status status=vr_translation_adaptive_next(plan,&f->partial,&range,&e);
        if(status==VR_TRANSLATION_PLAN_DONE){done=true;break;}
        if(status==VR_TRANSLATION_PLAN_ERROR){f->error="plan_failed";break;}
        vr_translation_rows source=slice(&f->batch,range),values={0},repaired={0};
        yyjson_mut_doc *context_mut=NULL;yyjson_doc *context=NULL,*parsed=NULL,*issues=NULL;
        response r={0};bool proceed=false;
        if(!vr_translation_sub_batch_context(f->context,f->context_n,range.start,range.end,f->summary,f->summary_n,&context_mut,&e)||
           !(context=immutable(context_mut))){f->error="context_prepare";goto subset_done;}
        if(!request(f,&source,NULL,NULL,yyjson_doc_get_root(context),&r)){
            if(f->recoverable&&vr_translation_adaptive_after_error(plan,true,&e))proceed=true;
            goto subset_done;
        }
        if(!vr_translation_parse(r.content,r.length,source.count,&values,&parsed,&e)){
            f->error="invalid_translation";
            if(e.code==VR_ERROR_UNAVAILABLE&&vr_translation_adaptive_after_error(plan,true,&e))proceed=true;
            goto subset_done;
        }
        if(!learn(f,yyjson_doc_get_root(parsed),&source,yyjson_doc_get_root(context),&values)||
           !apply_rows(f,range,&values)){f->error="partial_merge";goto subset_done;}
        issues=missing_issues(&values);
        if(!issues){f->error="fixture_allocation";goto subset_done;}
        if(yyjson_arr_size(yyjson_doc_get_root(issues))){
            if(repair(f,&source,&values,yyjson_doc_get_root(issues),yyjson_doc_get_root(context),&repaired)){
                if(!apply_rows(f,range,&repaired)){f->error="repair_merge";goto subset_done;}
            }else if(!f->recoverable)goto subset_done;
        }
        if(!vr_translation_adaptive_after_repair(plan,&f->partial,&e)){f->error="repair_missing";goto subset_done;}
        proceed=true;
subset_done:
        free(r.content);vr_translation_rows_clear(&values);vr_translation_rows_clear(&repaired);
        yyjson_mut_doc_free(context_mut);yyjson_doc_free(context);yyjson_doc_free(parsed);yyjson_doc_free(issues);
        if(!proceed)break;
    }
    *last_width=vr_translation_adaptive_width(plan);vr_translation_adaptive_free(plan);
    if(!done)return false;
    /* Full-batch final quality gate, one targeted non-numeric repair. */
    yyjson_doc *ctx=yyjson_read(f->context,f->context_n,0),*issues=NULL;
    yyjson_mut_doc *quality=NULL,*protected_memory=NULL;
    vr_translation_rows repaired={0};
    if(!ctx||!vr_translation_quality_issues(&f->batch,&f->partial,yyjson_obj_get(yyjson_doc_get_root(ctx),"translation_constraints"),&quality,&e)||
       !(issues=immutable(quality))){f->error="quality_failed";goto quality_done;}
    bool affected=false;size_t i,n;yyjson_val *item;
    yyjson_arr_foreach(yyjson_doc_get_root(issues),i,n,item){
        const char *type=yyjson_get_str(yyjson_obj_get(item,"type"));
        if(type&&strcmp(type,"number_mismatch")){affected=true;break;}
    }
    if(affected){
        if(repair(f,&f->batch,&f->partial,yyjson_doc_get_root(issues),yyjson_doc_get_root(ctx),&repaired)){
            if(!apply_rows(f,(vr_translation_range){0,ROWS},&repaired)){f->error="repair_merge";goto quality_done;}
        }else if( !strcmp(f->error,"canceled_before_next_request")||vr_translation_quality_blocking(yyjson_doc_get_root(issues)))goto quality_done;
        yyjson_doc_free(issues);issues=NULL;yyjson_mut_doc_free(quality);quality=NULL;
        if(!vr_translation_quality_issues(&f->batch,&f->partial,yyjson_obj_get(yyjson_doc_get_root(ctx),"translation_constraints"),&quality,&e)||
           !(issues=immutable(quality))){f->error="quality_failed";goto quality_done;}
    }
    if(vr_translation_quality_blocking(yyjson_doc_get_root(issues))){f->error="hard_quality_failed";goto quality_done;}
    if(!vr_translation_protect_glossary(f->memory,f->memory_n,glossary,&protected_memory,&e)||!replace_memory(f,protected_memory)){
        f->error="memory_protect";goto quality_done;
    }
    ok=true;f->error=NULL;
quality_done:
    vr_translation_rows_clear(&repaired);yyjson_doc_free(ctx);yyjson_doc_free(issues);yyjson_mut_doc_free(quality);yyjson_mut_doc_free(protected_memory);
    return ok;
}
int main(int argc,char **argv){
    if(argc!=2)return 2;
    char *input=malloc(128U*1024U);if(!input)return 2;
    size_t n=fread(input,1,128U*1024U,stdin);yyjson_doc *options=yyjson_read(input,n,0);free(input);
    if(!options)return 2;
    fixture f={0};f.provider=(vr_model_provider){.endpoint=argv[1],.api_type="openai",.reasoning_effort="default",
        .api_key="synthetic-model-key",.api_key_length=19U,.timeout_seconds=5U,.max_retries=1U};
    f.cancel_after=(unsigned)yyjson_get_uint(yyjson_obj_get(yyjson_doc_get_root(options),"cancel_after"));
    f.provider.enable_thinking=yyjson_get_bool(yyjson_obj_get(yyjson_doc_get_root(options),"thinking"));
    f.batch.rows=calloc(ROWS,sizeof(*f.batch.rows));f.batch.count=ROWS;
    if(!f.batch.rows)return 2;
    for(size_t i=0;i<ROWS;i++)if(!copy_row(&f.batch.rows[i],texts[i],strlen(texts[i])))return 2;
    yyjson_doc *g=yyjson_read(glossary_raw,sizeof(glossary_raw)-1U,0);
    yyjson_val *glossary=yyjson_doc_get_root(g);vr_error e;vr_error_clear(&e);
    if(!vr_translation_glossary_validate(glossary,&e)||
      !restore(&f,yyjson_obj_get(yyjson_doc_get_root(options),"checkpoint"))||!init_context(&f,glossary))return 2;
    size_t width=0;bool ok=batch_run(&f,glossary,&width);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=yyjson_mut_obj(doc);yyjson_mut_doc_set_root(doc,root);
    yyjson_mut_obj_add_bool(doc,root,"ok",ok);yyjson_mut_obj_add_uint(doc,root,"requests",f.requests);
    yyjson_mut_obj_add_uint(doc,root,"attempts",f.attempts);yyjson_mut_obj_add_uint(doc,root,"width",width);
    if(f.error)yyjson_mut_obj_add_strcpy(doc,root,"error",f.error);
    yyjson_mut_obj_add_val(doc,root,"rows",rows_json(doc,&f.partial));
    yyjson_mut_val *checkpoint=yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc,checkpoint,"revision",2U);yyjson_mut_obj_add_str(doc,checkpoint,"fingerprint",CHECKPOINT_ID);
    yyjson_mut_obj_add_val(doc,checkpoint,"rows",rows_json(doc,&f.partial));
    yyjson_doc *memory=yyjson_read(f.memory,f.memory_n,0);
    yyjson_mut_obj_add_val(doc,checkpoint,"update",yyjson_val_mut_copy(doc,yyjson_doc_get_root(memory)));
    yyjson_mut_obj_add_val(doc,checkpoint,"summary",yyjson_mut_strncpy(doc,f.summary,f.summary_n));
    yyjson_mut_obj_add_val(doc,root,"checkpoint",checkpoint);
    char *json=yyjson_mut_write(doc,0,NULL);
    yyjson_doc_free(memory);yyjson_mut_doc_free(doc);yyjson_doc_free(g);yyjson_doc_free(options);
    vr_translation_rows_clear(&f.batch);vr_translation_rows_clear(&f.partial);free(f.memory);free(f.summary);free(f.context);
    if(!json)return 2;
    puts(json);free(json);return 0;
}
