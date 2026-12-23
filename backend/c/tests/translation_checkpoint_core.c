#include "videoroll/translation_checkpoint.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static yyjson_mut_val *run(yyjson_mut_doc *doc,yyjson_val *input){
    yyjson_mut_val *result=yyjson_mut_obj(doc);
    yyjson_mut_doc *value=NULL;
    vr_error e;vr_error_clear(&e);
    const char *mode=yyjson_get_str(yyjson_obj_get(input,"mode"));
    const char *raw=yyjson_get_str(yyjson_obj_get(input,"raw"));
    size_t n=yyjson_get_len(yyjson_obj_get(input,"raw"));
    bool ok=false,accepted=false;
    if(mode&&!strcmp(mode,"context")){
        yyjson_val *summary=yyjson_obj_get(input,"summary");
        ok=vr_translation_sub_batch_context(raw,n,(size_t)yyjson_get_uint(yyjson_obj_get(input,"start")),
            (size_t)yyjson_get_uint(yyjson_obj_get(input,"end")),yyjson_get_str(summary),yyjson_get_len(summary),&value,&e);
        accepted=ok;
    }else if(mode&&!strcmp(mode,"new")){
        yyjson_val *fingerprint=yyjson_obj_get(input,"fingerprint");
        ok=vr_translation_checkpoint_new_partial(yyjson_get_str(fingerprint),yyjson_get_len(fingerprint),
            (size_t)yyjson_get_uint(yyjson_obj_get(input,"count")),&value,&e);
        accepted=ok;
    }else{
        yyjson_val *fingerprint=yyjson_obj_get(input,"fingerprint");
        ok=vr_translation_checkpoint_restore(raw,n,mode&&!strcmp(mode,"partial")?VR_TRANSLATION_CHECKPOINT_PARTIAL:VR_TRANSLATION_CHECKPOINT_FINAL,
            yyjson_get_bool(yyjson_obj_get(input,"resume")),(unsigned)yyjson_get_uint(yyjson_obj_get(input,"parallelism")),
            yyjson_get_str(fingerprint),yyjson_get_len(fingerprint),(size_t)yyjson_get_uint(yyjson_obj_get(input,"count")),&accepted,&value,&e);
    }
    yyjson_mut_obj_add_bool(doc,result,"ok",ok);
    yyjson_mut_obj_add_bool(doc,result,"accepted",accepted);
    if(accepted&&value)yyjson_mut_obj_add_val(doc,result,"value",yyjson_mut_val_mut_copy(doc,yyjson_mut_doc_get_root(value)));
    if(!ok)yyjson_mut_obj_add_strcpy(doc,result,"error",e.message);
    yyjson_mut_doc_free(value);return result;
}
int main(void){
    const size_t cap=32U*1024U*1024U;
    char *input=malloc(cap+1U);
    if(!input)return 2;
    size_t n=fread(input,1,cap+1U,stdin);
    if(n>cap){free(input);return 2;}
    yyjson_doc *source=yyjson_read(input,n,0);free(input);
    if(!source)return 2;
    yyjson_mut_doc *dest=yyjson_mut_doc_new(NULL);yyjson_mut_val *array=yyjson_mut_arr(dest);
    yyjson_mut_doc_set_root(dest,array);
    size_t i,m;yyjson_val *item;
    yyjson_arr_foreach(yyjson_doc_get_root(source),i,m,item)yyjson_mut_arr_append(array,run(dest,item));
    char *json=yyjson_mut_write(dest,0,NULL);yyjson_mut_doc_free(dest);yyjson_doc_free(source);
    if(!json)return 2;
    puts(json);free(json);return 0;
}
