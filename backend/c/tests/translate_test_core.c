/* Test-only diagnostic plan/response and numeric loopback one-shot transport.
 * No production handler, database, external provider, or real key. */
#include "videoroll/translate_test.h"
#include "videoroll/model_client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static yyjson_mut_val *run(yyjson_mut_doc *d,yyjson_val *c){
    yyjson_mut_val *result=yyjson_mut_obj(d);
    yyjson_val *body=yyjson_obj_get(c,"body");
    const char *raw=yyjson_get_str(body);size_t n=yyjson_get_len(body);
    vr_error e;vr_error_clear(&e);vr_translate_test_input in={0};vr_translate_test_plan plan={0};
    yyjson_mut_doc *response=NULL;vr_model_client *client=NULL;
    char *payload=NULL;size_t bytes=0;
    int code=vr_translate_test_parse(raw,n,&in,&e);
    if(code!=200)goto done;
    if(!vr_translate_test_prepare(&in,yyjson_obj_get(c,"settings"),yyjson_obj_get(c,"profile"),yyjson_obj_get(c,"catalog"),
                                  yyjson_get_str(yyjson_obj_get(c,"index_endpoint")),&plan,&e)){
        code=e.code==VR_ERROR_NOT_FOUND?404:e.code==VR_ERROR_UNAVAILABLE?502:e.code==VR_ERROR_INVALID_ARGUMENT?400:500;
        goto done;
    }
    yyjson_mut_obj_add_val(d,result,"payload",yyjson_mut_val_mut_copy(d,yyjson_mut_doc_get_root(plan.body)));
    yyjson_mut_obj_add_strcpy(d,result,"operation",plan.operation);
    yyjson_mut_obj_add_uint(d,result,"timeout_seconds",plan.provider.timeout_seconds);
    yyjson_mut_obj_add_bool(d,result,"has_token",plan.provider.api_key_length!=0U);
    yyjson_mut_obj_add_val(d,result,"user_agent",plan.user_agent?yyjson_mut_strcpy(d,plan.user_agent):yyjson_mut_null(d));
    yyjson_val *envelope=yyjson_obj_get(c,"envelope");
    if(yyjson_get_bool(yyjson_obj_get(c,"run"))){
        /* Reuse reviewed numeric loopback transport; diagnostic is a single
         * call, NOT subtitle translation_chat thinking fallback. Index header
         * explicitly remains plan-only in this fixture. */
        if(plan.index_translate){code=501;goto done;}
        payload=yyjson_mut_write(plan.body,0,&bytes);
        if(!payload||!vr_model_client_start(plan.provider.endpoint,plan.provider.api_key,plan.provider.api_key_length,
            payload,bytes,256U*1024U,plan.provider.timeout_seconds*1000U,&client,&e)){code=500;goto done;}
        while(vr_model_client_result(client)->outcome==VR_MODEL_PENDING)
            if(!vr_model_client_poll(client,20,&e))break;
        const vr_model_result *r=vr_model_client_result(client);
        if(r->outcome!=VR_MODEL_SUCCESS){code=502;goto done;}
        envelope=yyjson_doc_get_root(r->envelope);
    }
    if(envelope){
        if(!vr_translate_test_response(&in,plan.index_translate,envelope,&response,&e)){code=502;goto done;}
        yyjson_mut_obj_add_val(d,result,"response",yyjson_mut_val_mut_copy(d,yyjson_mut_doc_get_root(response)));
    }
done:
    yyjson_mut_obj_add_sint(d,result,"status",code);
    if(code!=200)yyjson_mut_obj_add_strcpy(d,result,"error",e.message);
    free(payload);vr_model_client_free(client);yyjson_mut_doc_free(response);vr_translate_test_input_clear(&in);vr_translate_test_plan_clear(&plan);
    return result;
}
int main(void){
    size_t cap=16U*1024U*1024U;char *input=malloc(cap+1U);if(!input)return 2;
    size_t n=fread(input,1,cap+1U,stdin);if(n>cap){free(input);return 2;}
    yyjson_doc *source=yyjson_read(input,n,0);free(input);if(!source)return 2;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *array=yyjson_mut_arr(d);yyjson_mut_doc_set_root(d,array);
    size_t i,m;yyjson_val *c;yyjson_arr_foreach(yyjson_doc_get_root(source),i,m,c)yyjson_mut_arr_append(array,run(d,c));
    char *raw=yyjson_mut_write(d,0,NULL);yyjson_mut_doc_free(d);yyjson_doc_free(source);
    if(!raw)return 2;
    puts(raw);free(raw);return 0;
}
