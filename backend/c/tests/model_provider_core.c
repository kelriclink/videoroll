/* Synthetic input only. Never output resolved key or length. */
#include "videoroll/model_provider.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void){
    const size_t cap=2U*1024U*1024U;
    char *input=malloc(cap+1U);
    if(!input)return 2;
    size_t n=fread(input,1,cap+1U,stdin);
    if(n>cap){free(input);return 2;}
    yyjson_doc *doc=yyjson_read(input,n,0);free(input);
    if(!doc)return 2;
    yyjson_val *root=yyjson_doc_get_root(doc);
    vr_model_provider p;
    vr_error e;vr_error_clear(&e);
    bool ok=vr_model_provider_resolve(yyjson_obj_get(root,"profile"),yyjson_obj_get(root,"catalog"),
            yyjson_get_str(yyjson_obj_get(root,"provider_id")),yyjson_get_str(yyjson_obj_get(root,"model_id")),&p,&e);
    yyjson_mut_doc *result=yyjson_mut_doc_new(NULL);
    if(!result){vr_model_provider_clear(&p);yyjson_doc_free(doc);return 2;}
    yyjson_mut_val *out=yyjson_mut_obj(result);yyjson_mut_doc_set_root(result,out);
    if(!ok){
        int status=e.code==VR_ERROR_INVALID_ARGUMENT?400:e.code==VR_ERROR_NOT_FOUND?404:500;
        yyjson_mut_obj_add_int(result,out,"status",status);
        yyjson_mut_obj_add_strcpy(result,out,"error",e.message);
    }else{
        yyjson_mut_obj_add_int(result,out,"status",200);
        yyjson_mut_obj_add_strcpy(result,out,"id",p.id);
        yyjson_mut_obj_add_strcpy(result,out,"endpoint",p.endpoint);
        yyjson_mut_obj_add_strcpy(result,out,"model",p.model);
        yyjson_mut_obj_add_strcpy(result,out,"api_type",p.api_type);
        yyjson_mut_obj_add_bool(result,out,"key_matches_synthetic",p.api_key&&
            p.api_key_length==strlen("synthetic-model-key")&&memcmp(p.api_key,"synthetic-model-key",p.api_key_length)==0);
        yyjson_mut_obj_add_bool(result,out,"key_set",p.api_key!=NULL);
        yyjson_mut_obj_add_real(result,out,"temperature",p.temperature);
        yyjson_mut_obj_add_uint(result,out,"context_window",p.context_window);
        yyjson_mut_obj_add_uint(result,out,"max_output_tokens",p.max_output_tokens);
        yyjson_mut_obj_add_uint(result,out,"timeout_seconds",p.timeout_seconds);
        yyjson_mut_obj_add_uint(result,out,"max_retries",p.max_retries);
        yyjson_mut_obj_add_bool(result,out,"enable_thinking",p.enable_thinking);
        yyjson_mut_obj_add_bool(result,out,"fast_mode",p.fast_mode);
        yyjson_mut_obj_add_bool(result,out,"agent_stream",p.agent_stream);
        yyjson_mut_obj_add_strcpy(result,out,"reasoning_effort",p.reasoning_effort);
        yyjson_mut_val *body=yyjson_mut_obj(result);
        yyjson_mut_obj_add_strcpy(result,body,"model",p.model);
        yyjson_mut_obj_add_real(result,body,"temperature",p.temperature);
        if(p.max_output_tokens)yyjson_mut_obj_add_uint(result,body,"max_tokens",p.max_output_tokens>8192U?8192U:p.max_output_tokens);
        if(p.enable_thinking){
            yyjson_mut_val *kw=yyjson_mut_obj(result);
            yyjson_mut_obj_add_bool(result,kw,"enable_thinking",true);
            yyjson_mut_obj_add_val(result,body,"chat_template_kwargs",kw);
        }
        if(!vr_model_provider_apply_openai_options(&p,result,body,&e)){vr_model_provider_clear(&p);yyjson_doc_free(doc);yyjson_mut_doc_free(result);return 2;}
        yyjson_mut_obj_add_val(result,out,"body",body);
    }
    char *json=yyjson_mut_write(result,0,NULL);
    vr_model_provider_clear(&p);yyjson_mut_doc_free(result);yyjson_doc_free(doc);
    if(!json)return 2;
    puts(json);free(json);return 0;
}
