#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_embedding_text.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static vr_embedding_text_span get(yyjson_val *v,const char *key){
    yyjson_val *value=yyjson_obj_get(v,key);
    if(!value)return (vr_embedding_text_span){"",0U};
    return (vr_embedding_text_span){yyjson_get_str(value),yyjson_get_len(value)};
}
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t length;int rc=0;
    while((length=getline(&line,&cap,stdin))>=0){
        if(length>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *input=yyjson_read(line,(size_t)length,0);
        yyjson_val *root=input?yyjson_doc_get_root(input):NULL,*values=yyjson_obj_get(root,"aliases");
        const char *mode=yyjson_get_str(yyjson_obj_get(root,"mode"));
        vr_embedding_alias_policy policy=VR_EMBEDDING_ALIASES_CREATE;
        bool valid=yyjson_is_obj(root)&&mode;
        if(valid){
            if(!strcmp(mode,"rebuild"))policy=VR_EMBEDDING_ALIASES_REBUILD;
            else if(!strcmp(mode,"promote"))policy=VR_EMBEDDING_ALIASES_PROMOTE;
            else if(strcmp(mode,"create"))valid=false;
        }
        if(policy==VR_EMBEDDING_ALIASES_CREATE&&!yyjson_is_arr(values))valid=false;
        size_t count=yyjson_is_arr(values)?yyjson_arr_size(values):0U;
        vr_embedding_text_span *aliases=NULL;
        if(count>VR_EMBEDDING_TEXT_MAX_ALIASES)valid=false;
        if(valid&&count){
            aliases=calloc(count,sizeof(*aliases));valid=aliases!=NULL;
            for(size_t i=0;valid&&i<count;++i){
                yyjson_val *value=yyjson_arr_get(values,i);
                if(yyjson_is_str(value))aliases[i]=(vr_embedding_text_span){yyjson_get_str(value),yyjson_get_len(value)};
            }
        }
        vr_embedding_text_fields fields={.kind=get(root,"kind"),.domain=get(root,"domain"),
            .term=get(root,"term"),.translation=get(root,"translation"),.title=get(root,"title"),
            .description=get(root,"description"),.content=get(root,"content")};
        char *text=NULL,hash[65]={0};size_t n=0U;
        bool okay=valid&&vr_subtitle_embedding_text(&fields,aliases,count,policy,&text,&n,hash);
        yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *out=doc?yyjson_mut_obj(doc):NULL;
        valid=out&&yyjson_mut_obj_add_bool(doc,out,"ok",okay);
        if(valid&&okay)valid=yyjson_mut_obj_add_val(doc,out,"text",yyjson_mut_strncpy(doc,text,n))&&
            yyjson_mut_obj_add_strcpy(doc,out,"hash",hash)&&yyjson_mut_obj_add_uint(doc,out,"length",n);
        if(valid)yyjson_mut_doc_set_root(doc,out);
        char *response=valid?yyjson_mut_write(doc,0,NULL):NULL;
        if(response)puts(response);else rc=2;
        free(response);free(text);free(aliases);yyjson_mut_doc_free(doc);yyjson_doc_free(input);
        if(rc)break;
    }
    free(line);return rc;
}
