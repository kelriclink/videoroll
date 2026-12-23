/* Synthetic loopback test. Output only interpreted result metadata and final
 * assistant content; no token, request body or upstream error/raw SSE. */
#include "videoroll/model_client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc,char **argv){
    if(argc<2)return 2;
    const char *body="{\"model\":\"fixture\",\"messages\":[{\"role\":\"user\",\"content\":\"synthetic\"}]}";
    vr_error e;vr_error_clear(&e);
    vr_model_client *client=NULL;
    uint64_t timeout=argc>=3?(uint64_t)strtoull(argv[2],NULL,10):5000U;
    if(!vr_model_client_start(argv[1],"synthetic-model-key",19U,body,strlen(body),256U*1024U,timeout,&client,&e)){
        puts("{\"rejected\":true}");return 0;
    }
    bool cancel=argc>=4&&!strcmp(argv[3],"cancel");
    if(argc>=4&&!strncmp(argv[3],"http://",7U)){
        /* Drive two independent multi handles in the same caller thread.
         * The slow one must still be pending when the fast one finishes. */
        vr_model_client *fast=NULL;
        if(!vr_model_client_start(argv[3],"synthetic-model-key",19U,body,strlen(body),
                                  256U*1024U,timeout,&fast,&e)){vr_model_client_free(client);return 2;}
        while(vr_model_client_result(fast)->outcome==VR_MODEL_PENDING){
            (void)vr_model_client_poll(client,0U,&e);
            if(!vr_model_client_poll(fast,20U,&e))break;
        }
        const vr_model_result *quick=vr_model_client_result(fast);
        const vr_model_result *slow=vr_model_client_result(client);
        bool parallel=quick->outcome==VR_MODEL_SUCCESS&&quick->elapsed_ms<1000U&&slow->outcome==VR_MODEL_PENDING;
        vr_model_client_cancel(client);
        parallel=parallel&&vr_model_client_result(client)->outcome==VR_MODEL_CANCELED;
        vr_model_client_free(fast);vr_model_client_free(client);
        puts(parallel?"{\"parallel\":true}":"{\"parallel\":false}");
        return parallel?0:1;
    }
    unsigned polls=0;
    while(vr_model_client_result(client)->outcome==VR_MODEL_PENDING){
        if(!vr_model_client_poll(client,20U,&e))break;
        if(cancel&&++polls>=3U)vr_model_client_cancel(client);
    }
    const vr_model_result *r=vr_model_client_result(client);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=yyjson_mut_obj(doc);yyjson_mut_doc_set_root(doc,root);
    yyjson_mut_obj_add_int(doc,root,"outcome",r->outcome);
    yyjson_mut_obj_add_int(doc,root,"status",r->status);
    yyjson_mut_obj_add_int(doc,root,"rejection",r->rejection);
    yyjson_mut_obj_add_bool(doc,root,"oversized_declared",r->oversized_declared);
    yyjson_mut_obj_add_bool(doc,root,"has_retry_after",r->has_retry_after);
    yyjson_mut_obj_add_real(doc,root,"retry_after",r->retry_after);
    yyjson_mut_obj_add_uint(doc,root,"elapsed_ms",r->elapsed_ms);
    if(r->envelope){
        yyjson_val *v=yyjson_doc_get_root(r->envelope);
        yyjson_val *choice=yyjson_arr_get_first(yyjson_obj_get(v,"choices"));
        yyjson_val *content=yyjson_obj_get(yyjson_obj_get(choice,"message"),"content");
        yyjson_val *usage=yyjson_obj_get(v,"usage");
        if(content)yyjson_mut_obj_add_val(doc,root,"content",yyjson_val_mut_copy(doc,content));
        if(usage)yyjson_mut_obj_add_val(doc,root,"usage",yyjson_val_mut_copy(doc,usage));
    }
    char *json=yyjson_mut_write(doc,0,NULL);
    vr_model_client_free(client);yyjson_mut_doc_free(doc);
    if(!json)return 2;
    puts(json);free(json);return 0;
}
