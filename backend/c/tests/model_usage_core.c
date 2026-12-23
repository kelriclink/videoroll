/* Synthetic test only. The database must contain an exact random isolation
 * guard created by the test, supplied via dedicated environment variables. */
#include "videoroll/model_usage.h"
#include "videoroll/ai_usage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

int main(int argc,char **argv){
    if(argc<4)return 2;
    const char *dsn=getenv("VR_MODEL_USAGE_TEST_DSN"),*guard=getenv("VR_MODEL_USAGE_TEST_GUARD");
    if(!dsn||!guard||strlen(guard)!=32U)return 2;
    vr_db_pool *db=NULL;
    vr_error error;vr_error_clear(&error);
    if(!vr_db_pool_open(dsn,1U,2U,&db,&error))return 2;
    const char *params[]={guard};vr_db_result *r=NULL;
    bool authorized=vr_db_query_params(db,"SELECT 1 FROM app_settings WHERE key='test.model_usage.guard' AND value_json->>'nonce'=$1",1,params,&r,&error)&&vr_db_result_rows(r)==1U;
    vr_db_result_free(r);
    if(!authorized){vr_db_pool_close(db);return 2;}
    const char *body="{\"model\":\"m\",\"messages\":[{\"role\":\"user\",\"content\":\"synthetic\"}]}";
    vr_model_client *client=NULL;
    if(!vr_model_client_start(argv[1],"synthetic-model-key",19U,body,strlen(body),256U*1024U,5000U,&client,&error)){
        vr_db_pool_close(db);return 2;
    }
    while(vr_model_client_result(client)->outcome==VR_MODEL_PENDING)
        if(!vr_model_client_poll(client,20U,&error))break;
    const vr_model_result *result=vr_model_client_result(client);
    const char *endpoint=argc>=5?argv[4]:argv[1];
    const char *task_id=argc>=6?argv[5]:NULL;
    bool written=vr_model_usage_record(db,endpoint,argv[2],argv[3],task_id,result,&error);
    /* Verify reported-only pricing separately (do not store). */
    char *raw=NULL;size_t n=0;yyjson_doc *pricing=NULL;
    if(vr_ai_usage_pricing_json(db,&raw,&n,&error))pricing=yyjson_read(raw,n,0);
    free(raw);
    uint64_t cost=0;
    yyjson_val *usage=result->envelope?yyjson_obj_get(yyjson_doc_get_root(result->envelope),"usage"):NULL;
    bool reported=pricing&&vr_model_usage_reported_cost(yyjson_doc_get_root(pricing),"127.0.0.1",argv[2],usage,&cost);
    printf("{\"outcome\":%d,\"written\":%s,\"reported_cost\":",result->outcome,written?"true":"false");
    if(reported)printf("%" PRIu64,cost);else printf("null");
    puts("}");
    yyjson_doc_free(pricing);vr_model_client_free(client);vr_db_pool_close(db);return 0;
}
