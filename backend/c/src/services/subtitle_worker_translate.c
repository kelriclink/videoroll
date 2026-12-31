#define _POSIX_C_SOURCE 200809L
#include "subtitle_worker_translate.h"
#include "videoroll/model_translation.h"
#include "videoroll/model_usage.h"
#include "videoroll/translation_checkpoint.h"
#include "videoroll/translation_glossary.h"
#include "videoroll/translation_memory.h"
#include "videoroll/translation_quality.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static bool fail(vr_error *e,vr_error_code code,const char *message){
    vr_error_set(e,code,"%s",message);return false;
}

bool vr_subtitle_translation_model(vr_subtitle_execution *s,const char *provider_id,
    const char *model_id,vr_model_provider *model,vr_error *e){
    const char *key="subtitle.model_providers";
    vr_db_result *r=NULL;
    if(!vr_db_query_params(s->db,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key=$1),'{}')::text",
        1,&key,&r,e)){s->db_failed=true;return false;}
    size_t n=0;
    const char *raw=vr_db_result_value(r,0,0,&n);
    yyjson_doc *settings=raw&&n<VR_SUBTITLE_CHECKPOINT_LIMIT?yyjson_read(raw,n,0):NULL;
    vr_db_result_free(r);
    bool ok=settings?vr_model_provider_resolve(yyjson_doc_get_root(s->profile.profile),yyjson_doc_get_root(settings),
        provider_id,model_id,model,e):fail(e,VR_ERROR_INVALID_CONFIGURATION,"invalid subtitle translation settings");
    yyjson_doc_free(settings);return ok;
}

static bool alive(const vr_subtitle_execution *s){
    return !s->stale&&!s->paused&&!s->db_failed&&!s->commit_uncertain;
}

static bool wait_guard(vr_subtitle_execution *s,uint64_t ms,vr_error *e){
    while(ms){
        if(!vr_subtitle_guard(s,e))return false;
        unsigned step=ms<200U?(unsigned)ms:200U;
        struct timespec delay={0,(long)step*1000000L};
        while(nanosleep(&delay,&delay)<0&&errno==EINTR)
            if(!vr_subtitle_guard(s,e))return false;
        ms-=step;
    }
    return true;
}

bool vr_subtitle_translation_options(const vr_model_provider *model,yyjson_mut_doc *d,
    yyjson_mut_val *body,vr_error *e){
    bool cerebras=!strcmp(model->api_type,"cerebras");
    if(model->enable_thinking){
        if(!yyjson_mut_obj_put(body,yyjson_mut_str(d,"stream"),yyjson_mut_true(d)))goto oom;
        if(cerebras){
            yyjson_mut_obj_remove_key(body,"response_format");
            yyjson_mut_obj_remove_key(body,"chat_template_kwargs");
            yyjson_mut_val *limit=yyjson_mut_obj_remove_key(body,"max_tokens");
            if((limit&&!yyjson_mut_obj_put(body,yyjson_mut_str(d,"max_completion_tokens"),limit))||
                !yyjson_mut_obj_put(body,yyjson_mut_str(d,"reasoning_format"),yyjson_mut_str(d,"parsed")))goto oom;
        }else if(!yyjson_mut_obj_put(body,yyjson_mut_str(d,"enable_thinking"),yyjson_mut_true(d)))goto oom;
    }
    return vr_model_provider_apply_openai_options(model,d,body,e);
oom:
    return fail(e,VR_ERROR_OUT_OF_MEMORY,"cannot encode translation options");
}

typedef struct { unsigned remaining,retries; } request_budget;

static bool chat(vr_subtitle_execution *s,const vr_model_provider *model,request_budget *budget,
    const char *operation,yyjson_mut_doc *payload,vr_model_result *result,vr_error *e){
    *result=(vr_model_result){.outcome=VR_MODEL_LOCAL_ERROR};
    yyjson_mut_doc *d=yyjson_mut_doc_mut_copy(payload,NULL);
    if(!d)return fail(e,VR_ERROR_OUT_OF_MEMORY,"cannot copy translation request");
    yyjson_mut_val *body=yyjson_mut_doc_get_root(d);
    bool cerebras=!strcmp(model->api_type,"cerebras");
    bool ok=false;
    if(vr_subtitle_translation_options(model,d,body,e)){
        for(unsigned i=0;i<2;i++){
            if(budget){
                if(!budget->remaining){fail(e,VR_ERROR_UNAVAILABLE,"translation request budget exhausted");break;}
                budget->remaining--;
            }
            if(!vr_subtitle_check(s,true,e))break;
            char *raw=yyjson_mut_write(d,0,NULL);
            if(!raw)goto oom;
            ok=vr_subtitle_chat_request(s->db,&s->lease,model,operation,raw,vr_subtitle_guard,s,result,e);
            free(raw);
            if(ok||i||!model->enable_thinking||cerebras||result->outcome!=VR_MODEL_HTTP_ERROR||
                result->status!=400||result->rejection!=VR_MODEL_REJECT_THINKING)break;
            yyjson_mut_obj_remove_key(body,"enable_thinking");
            yyjson_mut_obj_remove_key(body,"chat_template_kwargs");
            vr_error_clear(e);
        }
    }
    yyjson_mut_doc_free(d);return ok;
oom:
    yyjson_mut_doc_free(d);return fail(e,VR_ERROR_OUT_OF_MEMORY,"cannot encode translation request");
}

bool vr_subtitle_translation_chat(vr_subtitle_execution *s,const vr_model_provider *model,
    const char *operation,yyjson_mut_doc *payload,vr_model_result *result,vr_error *e){
    return chat(s,model,NULL,operation,payload,result,e);
}

/* Task/UI values count retries after the first request. The legacy provider
 * setting counts total attempts. Neither may exceed eleven attempts. */
static request_budget batch_budget(const vr_subtitle_execution *s,const vr_model_provider *model,size_t count){
    yyjson_val *v=yyjson_obj_get(yyjson_doc_get_root(s->profile.profile),"translate_max_retries");
    if(!yyjson_is_uint(v))v=yyjson_obj_get(yyjson_doc_get_root(s->profile.translation_settings),"default_max_retries");
    uint64_t n=yyjson_is_uint(v)?yyjson_get_uint(v):model->max_retries?model->max_retries-1U:0;
    unsigned retries=n>10?10:(unsigned)n;
    /* Reserve productive subranges and targeted repairs, but never reset the
     * retry allowance on split. Count compatibility fallback HTTP calls too. */
    unsigned calls=count>31?64:2U*(unsigned)count+1U+retries;
    return (request_budget){calls>64?64:calls,retries};
}

static bool can_shrink(const vr_model_result *r,const vr_error *e){
    if(r->outcome==VR_MODEL_HTTP_ERROR)return r->status==413||r->rejection==VR_MODEL_REJECT_CONTEXT;
    if(r->outcome!=VR_MODEL_SUCCESS)return false;
    yyjson_val *choice=yyjson_arr_get_first(yyjson_obj_get(yyjson_doc_get_root(r->envelope),"choices"));
    const char *stop=yyjson_get_str(yyjson_obj_get(choice,"finish_reason"));
    return (stop&&!strcmp(stop,"length"))||!strcmp(e->message,"translation is not a JSON object")||
        !strcmp(e->message,"translation repair omitted rows");
}

static void usage(vr_subtitle_execution *s,const vr_model_provider *m,const char *op,
    const vr_model_result *r,bool parsed,const vr_translation_rows *rows){
    vr_error ignored={0};
    bool valid=parsed&&vr_translation_context_eligible(rows);
    for(size_t i=0;valid&&i<rows->count;i++)valid=strlen(rows->rows[i].text)==rows->rows[i].length;
    (void)vr_model_translation_usage(s->db,m->endpoint,m->model,op,s->lease.task_id,r,valid,&ignored);
}

yyjson_val *vr_subtitle_translation_content(yyjson_doc *reply){
    yyjson_val *choice=yyjson_arr_get_first(yyjson_obj_get(yyjson_doc_get_root(reply),"choices"));
    return yyjson_obj_get(yyjson_obj_get(choice,"message"),"content");
}

static bool translate_once(vr_subtitle_execution *s,const vr_model_provider *model,
    const vr_translation_prompt_profile *profile,const vr_translation_rows *source,const char *context,const char *research,
    bool summary,request_budget *budget,vr_translation_rows *rows,yyjson_doc **parsed,bool *shrink,vr_error *e){
    yyjson_mut_doc *payload=NULL;
    *shrink=false;
    if(!vr_translation_context_prompt(model,profile,source,research,strlen(research),context,strlen(context),summary,&payload,e)){
        static const char budget_error[]="translation prompt exceeds context budget";
        *shrink=e->code==VR_ERROR_UNAVAILABLE&&!strncmp(e->message,budget_error,sizeof(budget_error)-1);
        return false;
    }
    bool ok=false;
    unsigned attempts=budget->retries+1;
    for(unsigned i=0;;i++){
        vr_model_result r;
        bool request=chat(s,model,budget,"subtitle_translate",payload,&r,e);
        bool malformed=false;
        if(request){
            yyjson_val *content=vr_subtitle_translation_content(r.envelope);
            if(yyjson_is_str(content)){
                ok=vr_translation_parse(yyjson_get_str(content),yyjson_get_len(content),source->count,rows,parsed,e);
                malformed=!ok&&e->code==VR_ERROR_UNAVAILABLE;
            }else fail(e,VR_ERROR_UNAVAILABLE,"subtitle translation content missing");
            usage(s,model,"subtitle_translate",&r,ok,rows);
        }
        *shrink=!ok&&alive(s)&&e->code==VR_ERROR_UNAVAILABLE&&can_shrink(&r,e);
        yyjson_doc_free(r.envelope);
        if(ok||!alive(s)||e->retry_after_seconds||e->db_fault!=VR_DB_FAULT_NONE||!budget->remaining)break;
        uint64_t ms=0;
        if(!budget->retries||!vr_model_translation_retry_delay(attempts,i,&r,malformed&&source->count==1,&ms)||
            !wait_guard(s,ms,e))break;
        budget->retries--;
        vr_error_clear(e);
    }
    yyjson_mut_doc_free(payload);return ok;
}

static bool repair(vr_subtitle_execution *s,const vr_model_provider *model,
    const vr_translation_prompt_profile *profile,const vr_translation_rows *source,
    request_budget *budget,vr_translation_rows *draft,yyjson_val *constraints,yyjson_val *issues,bool *shrink,vr_error *e){
    yyjson_mut_doc *payload=NULL;bool needed=false;
    *shrink=false;
    if(!vr_translation_repair_prompt(model,profile,source,draft,constraints,issues,&needed,&payload,e)){
        *shrink=e->code==VR_ERROR_UNAVAILABLE;return false;
    }
    if(!needed)return true;
    vr_model_result r;
    vr_translation_rows repaired={0};
    bool ok=chat(s,model,budget,"subtitle_translate_repair",payload,&r,e);
    if(ok){
        yyjson_val *content=vr_subtitle_translation_content(r.envelope);
        ok=yyjson_is_str(content)?vr_translation_repair(yyjson_get_str(content),yyjson_get_len(content),draft,issues,&repaired,e):
            fail(e,VR_ERROR_UNAVAILABLE,"subtitle translation repair content missing");
        usage(s,model,"subtitle_translate_repair",&r,ok,&repaired);
    }
    if(ok){vr_translation_rows_clear(draft);*draft=repaired;}
    else *shrink=alive(s)&&e->code==VR_ERROR_UNAVAILABLE&&can_shrink(&r,e);
    yyjson_doc_free(r.envelope);yyjson_mut_doc_free(payload);return ok;
}

bool vr_subtitle_translation_merge(yyjson_val *prior,yyjson_val *update,const vr_translation_rows *source,
    uint64_t scene,yyjson_val *glossary,bool parallel,yyjson_doc **out,vr_error *e){
    *out=NULL;
    yyjson_mut_doc *merged=NULL,*protected=NULL;
    char *base=prior?yyjson_val_write(prior,0,NULL):strdup("null");
    char *delta=update?yyjson_val_write(update,0,NULL):strdup("null");
    char *raw=NULL;bool ok=false;
    if(!base||!delta)goto oom;
    if(parallel||yyjson_is_obj(update)){
        if(!vr_translation_memory_merge(base,strlen(base),delta,strlen(delta),source,scene,parallel,&merged,e))goto done;
        raw=yyjson_mut_write(merged,0,NULL);
    }else raw=strdup(base);
    if(!raw)goto oom;
    if(glossary){
        if(!vr_translation_protect_glossary(raw,strlen(raw),glossary,&protected,e))goto done;
        *out=yyjson_mut_val_imut_copy(yyjson_mut_doc_get_root(protected),NULL);
    }else *out=yyjson_read(raw,strlen(raw),0);
    if(!*out)goto oom;
    ok=true;goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"cannot save subtitle translation memory");
done:
    free(base);free(delta);free(raw);yyjson_mut_doc_free(merged);yyjson_mut_doc_free(protected);return ok;
}

static bool restore_partial(vr_subtitle_execution *s,const char *key,const char *identity,bool resume,
    vr_translation_rows *rows,yyjson_doc **update,char **summary,vr_error *e){
    char *raw=NULL;
    size_t n=0;
    bool restored=false;
    yyjson_mut_doc *doc=NULL;
    vr_error ignored={0};
    if(resume&&vr_storage_read_file(s->config->storage_root,key,VR_SUBTITLE_CHECKPOINT_LIMIT,&raw,&n,&ignored)&&
        !vr_translation_checkpoint_restore(raw,n,VR_TRANSLATION_CHECKPOINT_PARTIAL,true,1,identity,64,
            rows->count,&restored,&doc,e)){free(raw);return false;}
    free(raw);
    yyjson_mut_val *o=yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *saved=yyjson_mut_obj_get(o,"rows"),*text;
    size_t i,count;
    yyjson_mut_arr_foreach(saved,i,count,text){
        if(strlen(yyjson_mut_get_str(text))!=yyjson_mut_get_len(text)){restored=false;break;}
    }
    yyjson_mut_val *note=yyjson_mut_obj_get(o,"summary");
    if(restored&&strlen(yyjson_mut_get_str(note))!=yyjson_mut_get_len(note))restored=false;
    bool ok=true;
    if(restored){
        yyjson_mut_arr_foreach(saved,i,count,text){
            rows->rows[i]=(vr_translation_row){strdup(yyjson_mut_get_str(text)),yyjson_mut_get_len(text)};
            if(!rows->rows[i].text){ok=false;break;}
        }
        *update=yyjson_mut_val_imut_copy(yyjson_mut_obj_get(o,"update"),NULL);
        *summary=strdup(yyjson_mut_get_str(note));
        ok=ok&&*update&&*summary;
    }else ok=(*summary=strdup(""))!=NULL;
    yyjson_mut_doc_free(doc);
    return ok||fail(e,VR_ERROR_OUT_OF_MEMORY,"cannot restore partial subtitle translation");
}

static bool write_partial(vr_subtitle_execution *s,const char *key,const char *identity,
    const vr_translation_rows *rows,yyjson_val *update,const char *summary,vr_error *e){
    yyjson_mut_doc *doc=NULL;
    if(!vr_translation_checkpoint_new_partial(identity,64,rows->count,&doc,e))return false;
    yyjson_mut_val *root=yyjson_mut_doc_get_root(doc),*a=yyjson_mut_obj_get(root,"rows");
    bool ok=yyjson_mut_obj_put(root,yyjson_mut_str(doc,"update"),update?yyjson_val_mut_copy(doc,update):yyjson_mut_null(doc))&&
        yyjson_mut_obj_put(root,yyjson_mut_str(doc,"summary"),yyjson_mut_strcpy(doc,summary));
    for(size_t i=0;ok&&i<rows->count;i++){
        const vr_translation_row *r=&rows->rows[i];
        ok=yyjson_mut_arr_replace(a,i,yyjson_mut_strncpy(doc,r->text?r->text:"",r->length))!=NULL;
    }
    size_t len=0;
    char *raw=ok?yyjson_mut_write(doc,0,&len):NULL;
    ok=raw&&len<=VR_SUBTITLE_CHECKPOINT_LIMIT&&vr_subtitle_save_checkpoint(s,key,raw,len,e);
    if(!ok&&e->code==VR_ERROR_NONE)fail(e,VR_ERROR_INTERNAL,"cannot save partial subtitle translation");
    free(raw);yyjson_mut_doc_free(doc);return ok;
}

static bool collect_rows(vr_translation_rows *dest,size_t start,const vr_translation_rows *from,vr_error *e){
    for(size_t i=0;i<from->count;i++){
        vr_translation_row r=from->rows[i];
        if(!r.length)continue;
        if(strlen(r.text)!=r.length)return fail(e,VR_ERROR_UNAVAILABLE,"subtitle translation row contains NUL");
        char *text=strdup(r.text);
        if(!text)return fail(e,VR_ERROR_OUT_OF_MEMORY,"cannot copy subtitle translation row");
        free(dest->rows[start+i].text);dest->rows[start+i]=(vr_translation_row){text,r.length};
    }
    return true;
}

static yyjson_doc *missing_issues(const vr_translation_rows *rows){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *a=d?yyjson_mut_arr(d):NULL;
    bool ok=a!=NULL;
    for(size_t i=0;ok&&i<rows->count;i++)if(!rows->rows[i].length){
        yyjson_mut_val *item=yyjson_mut_obj(d);
        ok=item&&yyjson_mut_obj_add_uint(d,item,"idx",i+1)&&yyjson_mut_obj_add_str(d,item,"severity","error")&&
            yyjson_mut_obj_add_str(d,item,"type","missing_translation")&&yyjson_mut_arr_append(a,item);
    }
    yyjson_doc *out=ok?yyjson_mut_val_imut_copy(a,NULL):NULL;
    yyjson_mut_doc_free(d);return out;
}

static bool translate_range(vr_subtitle_execution *s,const vr_model_provider *model,
    const vr_translation_prompt_profile *profile,const vr_translation_rows *source,vr_translation_range range,
    const char *context,const char *research,const char *key,const char *identity,bool enable_summary,bool auto_shrink,
    request_budget *budget,vr_translation_rows *out,yyjson_doc **update,char **summary,vr_translation_adaptive *plan,vr_error *e){
    vr_translation_rows batch={source->rows+range.start,range.end-range.start},draft={0};
    yyjson_mut_doc *projected=NULL;
    yyjson_doc *response=NULL,*issues=NULL,*reference=NULL;
    char *raw=NULL,*note=NULL;
    bool ok=false,shrink=false;
    if(!vr_translation_sub_batch_context(context,strlen(context),range.start,range.end,*summary,strlen(*summary),&projected,e))goto done;
    size_t n=0;raw=yyjson_mut_write(projected,0,&n);
    reference=raw?yyjson_read(raw,n,0):NULL;
    if(!reference)goto oom;
    if(!translate_once(s,model,profile,&batch,raw,research,enable_summary,budget,&draft,&response,&shrink,e)){
        if(shrink&&auto_shrink&&batch.count>1){
            vr_error_clear(e);ok=vr_translation_adaptive_after_error(plan,true,e);
        }
        goto done;
    }
    if(vr_translation_context_eligible(&draft)){
        yyjson_val *root=yyjson_doc_get_root(response),*ctx=yyjson_doc_get_root(reference);
        yyjson_val *scene=yyjson_obj_get(yyjson_obj_get(yyjson_obj_get(ctx,"context"),"scene"),"scene_id");
        yyjson_val *delta=yyjson_obj_get(root,"context_update");
        if(yyjson_is_obj(delta)){
            yyjson_doc *next=NULL;
            if(!vr_subtitle_translation_merge(yyjson_doc_get_root(*update),delta,&batch,yyjson_is_uint(scene)?yyjson_get_uint(scene):1,NULL,false,&next,e))goto done;
            yyjson_doc_free(*update);*update=next;
        }
        size_t len=0;
        if(!vr_translation_running_summary(root,enable_summary,true,&note,&len,e))goto done;
        if(len){
            if(strlen(note)!=len){fail(e,VR_ERROR_UNAVAILABLE,"subtitle translation summary contains NUL");goto done;}
            free(*summary);*summary=note;note=NULL;
        }
    }
    issues=missing_issues(&draft);
    if(!issues)goto oom;
    if(!collect_rows(out,range.start,&draft,e)||!write_partial(s,key,identity,out,yyjson_doc_get_root(*update),*summary,e))goto done;
    if(yyjson_arr_size(yyjson_doc_get_root(issues))){
        if(!repair(s,model,profile,&batch,budget,&draft,yyjson_obj_get(yyjson_doc_get_root(reference),"translation_constraints"),
            yyjson_doc_get_root(issues),&shrink,e)){
            if(!auto_shrink||!shrink)goto done;
            vr_error_clear(e);
        }
        if(!collect_rows(out,range.start,&draft,e)||!write_partial(s,key,identity,out,yyjson_doc_get_root(*update),*summary,e))goto done;
    }
    ok=vr_translation_adaptive_after_repair(plan,out,e);goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"cannot assemble subtitle translation rows");
done:
    free(note);free(raw);yyjson_mut_doc_free(projected);yyjson_doc_free(response);yyjson_doc_free(reference);
    yyjson_doc_free(issues);vr_translation_rows_clear(&draft);return ok;
}

bool vr_subtitle_openai_batch(vr_subtitle_execution *s,const vr_model_provider *model,
    const vr_translation_prompt_profile *profile,const vr_translation_rows *source,yyjson_val *context,
    const char *research,yyjson_val *glossary,yyjson_val *prior_memory,uint64_t scene,const char *key,const char *identity,
    bool enable_summary,bool auto_shrink,bool resume,size_t *width,vr_translation_rows *out,
    yyjson_doc **memory,char **summary,vr_error *e){
    *out=(vr_translation_rows){0};*memory=NULL;*summary=NULL;
    yyjson_doc *update=NULL,*issues=NULL;
    yyjson_mut_doc *quality=NULL;
    char *raw=yyjson_val_write(context,0,NULL);
    vr_translation_adaptive *plan=NULL;
    bool ok=false,shrink=false;
    out->rows=calloc(source->count,sizeof(*out->rows));
    if(!raw||!out->rows){fail(e,VR_ERROR_OUT_OF_MEMORY,"cannot allocate subtitle translation batch");goto done;}
    out->count=source->count;
    if(!restore_partial(s,key,identity,resume,out,&update,summary,e)||
        !vr_translation_adaptive_start(out,*width,auto_shrink,&plan,e))goto done;
    request_budget budget=batch_budget(s,model,source->count);
    vr_translation_range range;
    vr_translation_plan_status state;
    while((state=vr_translation_adaptive_next(plan,out,&range,e))==VR_TRANSLATION_PLAN_READY){
        if(!translate_range(s,model,profile,source,range,raw,research,key,identity,enable_summary,auto_shrink,
            &budget,out,&update,summary,plan,e))goto done;
    }
    if(state!=VR_TRANSLATION_PLAN_DONE)goto done;
    *width=vr_translation_adaptive_width(plan);
    yyjson_val *constraints=yyjson_obj_get(context,"translation_constraints");
    if(!vr_translation_quality_issues(source,out,constraints,&quality,e))goto done;
    issues=yyjson_mut_val_imut_copy(yyjson_mut_doc_get_root(quality),NULL);
    if(!issues){fail(e,VR_ERROR_OUT_OF_MEMORY,"cannot allocate subtitle quality issues");goto done;}
    if(!repair(s,model,profile,source,&budget,out,constraints,yyjson_doc_get_root(issues),&shrink,e)){
        if(!alive(s)||vr_translation_quality_blocking(yyjson_doc_get_root(issues)))goto done;
        vr_error_clear(e);
    }
    if(!vr_subtitle_translation_merge(prior_memory,yyjson_doc_get_root(update),source,scene,glossary,false,memory,e))goto done;
    ok=true;
done:
    if(!ok){vr_translation_rows_clear(out);yyjson_doc_free(*memory);*memory=NULL;free(*summary);*summary=NULL;}
    vr_translation_adaptive_free(plan);yyjson_doc_free(update);yyjson_doc_free(issues);yyjson_mut_doc_free(quality);free(raw);return ok;
}
