#include "videoroll/bilibili_type.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define INPUT_MAX (8U*1024U*1024U)
int main(void){
    char *raw=malloc(INPUT_MAX+1U);
    if(!raw)return 1;
    size_t n=fread(raw,1,INPUT_MAX+1U,stdin);
    if(n>INPUT_MAX||ferror(stdin)){free(raw);return 1;}
    yyjson_doc *input=yyjson_read(raw,n,0U);
    free(raw);
    if(!input)return 1;
    yyjson_val *root=yyjson_doc_get_root(input),*model=yyjson_obj_get(root,"model");
    yyjson_val *part=yyjson_obj_get(root,"partition"),*summary=yyjson_obj_get(root,"summary"),
        *text=yyjson_obj_get(root,"text"),*content=yyjson_obj_get(root,"content");
    yyjson_val *cap=yyjson_obj_get(model,"max_output_tokens");
    vr_bili_type_model selected={
        .model=yyjson_get_str(yyjson_obj_get(model,"model")),
        .api_type=yyjson_get_str(yyjson_obj_get(model,"api_type")),
        .fast_mode=yyjson_get_bool(yyjson_obj_get(model,"fast_mode")),
        .reasoning_effort=yyjson_get_str(yyjson_obj_get(model,"reasoning_effort")),
        .has_output_limit=yyjson_is_uint(cap),
        .output_limit=yyjson_get_uint(cap)};
    vr_bili_type_context *context=NULL;char *request=NULL,*response=NULL;vr_error error;
    bool prepared=vr_bili_type_prepare(yyjson_get_str(part),yyjson_get_len(part),
          yyjson_get_str(summary),yyjson_get_len(summary),yyjson_get_str(text),yyjson_get_len(text),
          &selected,&context,&request,&error);
    if(!prepared){
        /* Pure test harness produces status/detail; no production endpoint. */
        int status=error.code==VR_ERROR_INVALID_ARGUMENT?400:error.code==VR_ERROR_UNAVAILABLE?502:500;
        yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=yyjson_mut_obj(out);
        yyjson_mut_doc_set_root(out,obj);
        yyjson_mut_obj_add_sint(out,obj,"status",status);
        yyjson_mut_obj_add_strcpy(out,obj,"error",error.message);
        char *line=yyjson_mut_write(out,0U,NULL);
        if(!line){yyjson_mut_doc_free(out);yyjson_doc_free(input);return 1;}
        puts(line);free(line);yyjson_mut_doc_free(out);
    }else if(vr_bili_type_choose(context,yyjson_get_bool(yyjson_obj_get(root,"available")),
                              yyjson_get_str(content),yyjson_get_len(content),&response,&error)){
        printf("{\"status\":200,\"request\":%s,\"response\":%s}\n",request,response);
    }else{fprintf(stderr,"local choice failure\n");free(request);free(response);vr_bili_type_context_free(context);yyjson_doc_free(input);return 1;}
    free(request);free(response);vr_bili_type_context_free(context);yyjson_doc_free(input);return 0;
}
