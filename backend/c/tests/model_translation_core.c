/* Guarded isolated test only. No real credentials, production DB or URL. */
#include "videoroll/model_translation.h"
#include "videoroll/model_usage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

typedef struct {vr_db_pool *db;const char *endpoint;unsigned calls,written;} observation;
static void observed(void *opaque,const vr_model_result *result){
    observation *o=opaque;vr_error e;vr_error_clear(&e);
    o->calls++;
    if(vr_model_usage_record(o->db,o->endpoint,"fixture","test_thinking",NULL,result,&e))o->written++;
}
static int policy(void){
    uint64_t delay=0;
    for(unsigned limit=0;limit<=12U;limit++){
        for(unsigned i=0;i<=12U;i++){
            for(int kind=VR_MODEL_PENDING;kind<=VR_MODEL_LOCAL_ERROR;kind++){
                for(long status=400;status<=599;status++){
                    for(unsigned malformed=0;malformed<=1U;malformed++){
                        vr_model_result r={.outcome=(vr_model_outcome)kind,.status=status};
                        unsigned max=limit<1U?1U:limit>11U?11U:limit;
                        bool format=kind==VR_MODEL_SUCCESS&&malformed;
                        bool expected=i+1U<max&&(format||kind==VR_MODEL_TRANSPORT_ERROR||kind==VR_MODEL_READ_ERROR||
                            (kind==VR_MODEL_HTTP_ERROR&&(status==429||status==500||status==502||status==503||status==504)));
                        bool actual=vr_model_translation_retry_delay(limit,i,&r,malformed!=0U,&delay);
                        if(expected!=actual||(actual&&delay!=(format?2000U:1000U*(1U<<(i>3U?3U:i)))))return 1;
                    }
                }
            }
        }
    }
    vr_model_result r={.outcome=VR_MODEL_HTTP_ERROR,.status=429,.has_retry_after=true,.retry_after=120};
    if(!vr_model_translation_retry_delay(7,0,&r,false,&delay)||delay!=120000)return 1;
    r.retry_after=0.2;
    if(!vr_model_translation_retry_delay(7,2,&r,false,&delay)||delay!=4000)return 1;
    r.retry_after=1e100;
    if(!vr_model_translation_retry_delay(7,0,&r,false,&delay)||delay!=86400000)return 1;
    puts("PASS typed retry/backoff policy boundaries");return 0;
}
int main(int argc,char **argv){
    if(argc==2&&!strcmp(argv[1],"policy"))return policy();
    if(argc<7)return 2;
    const char *dsn=getenv("VR_MODEL_USAGE_TEST_DSN"),*guard=getenv("VR_MODEL_USAGE_TEST_GUARD");
    if(!dsn||!guard||strlen(guard)!=32U)return 2;
    vr_db_pool *db=NULL;vr_error e;vr_error_clear(&e);
    if(!vr_db_pool_open(dsn,1U,2U,&db,&e))return 2;
    const char *params[]={guard};vr_db_result *r=NULL;
    bool allowed=vr_db_query_params(db,"SELECT 1 FROM app_settings WHERE key='test.model_usage.guard' AND value_json->>'nonce'=$1",1,params,&r,&e)&&vr_db_result_rows(r)==1U;
    vr_db_result_free(r);
    if(!allowed){vr_db_pool_close(db);return 2;}
    vr_model_provider provider={.endpoint=argv[1],.api_type=argv[2],.enable_thinking=!strcmp(argv[3],"true"),
        .fast_mode=!strcmp(argv[4],"true"),.reasoning_effort=argv[5],.api_key="synthetic-model-key",.api_key_length=19U,
        .timeout_seconds=5U,.max_retries=5U};
    static const char body[]="{\"model\":\"fixture\",\"messages\":[],\"temperature\":0.1,\"response_format\":{\"type\":\"json_object\"},\"max_tokens\":100,\"chat_template_kwargs\":{\"enable_thinking\":true}}";
    observation o={.db=db,.endpoint=argv[1]};
    vr_model_translation *translation=NULL;
    if(!vr_model_translation_start(&provider,body,sizeof(body)-1U,256U*1024U,observed,&o,&translation,&e)){
        vr_db_pool_close(db);return 2;
    }
    if(!strcmp(argv[6],"cancel-first"))vr_model_translation_cancel(translation);
    while(vr_model_translation_result(translation)->outcome==VR_MODEL_PENDING){
        if(!vr_model_translation_poll(translation,20U,&e))break;
        if(vr_model_translation_fallback_pending(translation)&&!strcmp(argv[6],"cancel-fallback"))
            vr_model_translation_cancel(translation);
    }
    /* Repeated terminal polls/cancel are deliberate regression checks. */
    for(unsigned i=0;i<4U;i++)(void)vr_model_translation_poll(translation,0U,&e);
    vr_model_translation_cancel(translation);
    const vr_model_result *result=vr_model_translation_result(translation);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=yyjson_mut_obj(doc);yyjson_mut_doc_set_root(doc,root);
    yyjson_mut_obj_add_int(doc,root,"outcome",result->outcome);
    yyjson_mut_obj_add_int(doc,root,"status",result->status);
    yyjson_mut_obj_add_int(doc,root,"rejection",result->rejection);
    yyjson_mut_obj_add_uint(doc,root,"attempts",vr_model_translation_attempts(translation));
    yyjson_mut_obj_add_uint(doc,root,"observed",o.calls);
    yyjson_mut_obj_add_uint(doc,root,"written",o.written);
    if(result->envelope){
        yyjson_val *v=yyjson_doc_get_root(result->envelope);
        yyjson_val *choice=yyjson_arr_get_first(yyjson_obj_get(v,"choices"));
        yyjson_val *content=yyjson_obj_get(yyjson_obj_get(choice,"message"),"content");
        if(content)yyjson_mut_obj_add_val(doc,root,"content",yyjson_val_mut_copy(doc,content));
    }
    char *json=yyjson_mut_write(doc,0,NULL);
    vr_model_translation_free(translation);vr_db_pool_close(db);yyjson_mut_doc_free(doc);
    if(!json)return 2;
    puts(json);free(json);return 0;
}
