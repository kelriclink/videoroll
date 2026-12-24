#include "videoroll/translation_virtual_receipt.h"
#include "videoroll/translate_test.h"
#include "videoroll/model_usage.h"
#include <stdio.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#define RESPONSE_MAX (256U*1024U)
#include "vr_translation_receipt_fixture.inc"

/* A closed marker vocabulary, no arbitrary strings or bytes accepted. */
static const char *const content[]={
    "[]",
    "[{}]",
    "[{\"message\":{\"content\":null}}]",
    "[{\"message\":{\"content\":\" \\t\\u3000\"}}]",
    "[{\"message\":{\"content\":\" fixture-output \"}}]",
    "[{\"message\":{\"content\":\"{\\\"translation\\\":\\\" fixture-output \\\"}\"}}]",
    "[{\"message\":{\"content\":\"{}\"}}]",
    "[{\"message\":{\"content\":\"{\\\"translation\\\":false}\"}}]",
    "[{\"message\":{\"content\":\"{\\\"translation\\\":\\\"\\u3000\\\"}\"}}]",
    "[{\"message\":{\"content\":\"{\\\"translation\\\":\\\"first\\\",\\\"translation\\\":\\\"last\\\"}\"}}]",
    "[{\"message\":{\"content\":\"[1]\"}}]",
    "[{\"message\":{\"content\":\"null\"}}]",
    "[{\"message\":{\"content\":42}}]",
    "[{\"message\":{\"content\":\" \\u00a0fixture-output\\u3000 \"}}]"
};
static const char *const usages[]={
    "null","{}","{\"prompt_tokens\":2,\"completion_tokens\":3}",
    "{\"prompt_tokens\":0,\"input_tokens\":8,\"completion_tokens\":-1,\"output_tokens\":9}",
    "{\"prompt_tokens\":1.0,\"input_tokens\":8,\"completion_tokens\":\"2\",\"output_tokens\":9}",
    "{\"prompt_tokens\":2147483648,\"completion_tokens\":2147483647}",
    "{\"prompt_tokens\":9223372036854775808,\"input_tokens\":3,\"completion_tokens\":2,\"total_tokens\":1}",
    "{\"prompt_tokens\":-9223372036854775808,\"completion_tokens\":9223372036854775807,\"total_tokens\":-1}",
    "{\"prompt_tokens\":2,\"completion_tokens\":3,\"total_tokens\":10}",
    "{\"prompt_tokens\":1,\"prompt_tokens\":9,\"total_tokens\":0}",
    "[]"
};
static const char *const errors[]={
    NULL,"TransportError","HttpError","OversizedResponse","OversizedResponse",
    "ResponseReadError","InvalidResponseJson"
};
bool vr_translation_virtual_receipt(const vr_translation_virtual_input *in,yyjson_mut_doc **out){
    if(!out)return false;
    *out=NULL;
    if(!in||in->outcome>=sizeof(errors)/sizeof(errors[0])||
        in->content_marker>=sizeof(content)/sizeof(content[0])||
        in->usage_marker>=sizeof(usages)/sizeof(usages[0]))return false;
    bool success=in->outcome==0,missing=in->outcome==1;
    bool status_ok=in->status>=200&&in->status<=299;
    if(missing?in->status!=0:in->status<100||in->status>999)return false;
    if(!missing&&((in->outcome==2)==status_ok))return false;
    /* Save outcome deliberately irrelevant to caller; attempt always recorded
     * in the virtual receipt before application-level output validation. */
    (void)in->save_ok;
    vr_model_token_counts counts={0};
    yyjson_doc *envelope=NULL;
    yyjson_mut_doc *reply=NULL;
    unsigned public_status=502;
    if(success){
        char fixture[1024];
        int n=snprintf(fixture,sizeof(fixture),"{\"choices\":%s,\"usage\":%s}",
                       content[in->content_marker],usages[in->usage_marker]);
        if(n<0||(size_t)n>=sizeof(fixture))return false;
        envelope=yyjson_read(fixture,(size_t)n,0);
        if(!envelope)return false;
        yyjson_val *root=yyjson_doc_get_root(envelope);
        counts=vr_model_usage_counts(last(root,"usage"));
        char source[]="fixture-source";
        vr_translate_test_input input={.source=source,.source_length=sizeof(source)-1};
        vr_error err={0};
        if(vr_translate_test_response(&input,in->raw_mode,root,&reply,&err))public_status=200;
        else if(err.code!=VR_ERROR_UNAVAILABLE){yyjson_doc_free(envelope);return false;}
    }
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=d?yyjson_mut_obj(d):NULL,*receipt=d?yyjson_mut_obj(d):NULL;
    yyjson_mut_val *body=reply&&d?yyjson_mut_val_mut_copy(d,yyjson_mut_doc_get_root(reply)):
        (d?yyjson_mut_obj(d):NULL);
    int32_t latency=in->elapsed_high||in->elapsed_low>INT32_MAX?INT32_MAX:(int32_t)in->elapsed_low;
    bool ok=obj&&receipt&&body&&
        yyjson_mut_obj_add_val(d,obj,"receipt",receipt)&&
        yyjson_mut_obj_add_uint(d,obj,"attempts",1)&&
        yyjson_mut_obj_add_bool(d,receipt,"success",success)&&
        (missing?yyjson_mut_obj_add_null(d,receipt,"status"):yyjson_mut_obj_add_uint(d,receipt,"status",in->status))&&
        yyjson_mut_obj_add_int(d,receipt,"input",counts.input_tokens)&&
        yyjson_mut_obj_add_int(d,receipt,"output",counts.output_tokens)&&
        yyjson_mut_obj_add_int(d,receipt,"total",counts.total_tokens)&&
        yyjson_mut_obj_add_int(d,receipt,"latency",latency)&&
        (success?yyjson_mut_obj_add_null(d,receipt,"error_type"):yyjson_mut_obj_add_str(d,receipt,"error_type",errors[in->outcome]))&&
        (success?yyjson_mut_obj_add_null(d,receipt,"error_message"):yyjson_mut_obj_add_str(d,receipt,"error_message","model HTTP/transport/response failure"))&&
        yyjson_mut_obj_add_null(d,receipt,"task_id")&&
        yyjson_mut_obj_add_uint(d,obj,"status",public_status)&&
        (reply||yyjson_mut_obj_add_str(d,body,"detail","upstream temporarily unavailable"))&&
        yyjson_mut_obj_add_val(d,obj,"body",body);
    yyjson_mut_doc_free(reply);yyjson_doc_free(envelope);
    if(!ok){yyjson_mut_doc_free(d);return false;}
    yyjson_mut_doc_set_root(d,obj);*out=d;return true;
}
