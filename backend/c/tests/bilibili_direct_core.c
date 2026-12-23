#include "videoroll/bilibili_direct.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#define LIMIT (2U*1024U*1024U)
int main(void){
    char *raw=malloc(LIMIT+1U),*plan=NULL;vr_error error;
    if(!raw)return 1;
    size_t n=fread(raw,1,LIMIT+1U,stdin);
    if(n>LIMIT||ferror(stdin)){free(raw);return 1;}
    int status=vr_bilibili_direct_media_plan(raw,n,&plan,&error);free(raw);
    if(status==200){printf("{\"status\":200,\"plan\":%s}\n",plan);free(plan);return 0;}
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);if(!doc)return 1;
    yyjson_mut_val *obj=yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc,obj);
    yyjson_mut_obj_add_sint(doc,obj,"status",status);
    yyjson_mut_obj_add_strcpy(doc,obj,"error",error.message);
    char *line=yyjson_mut_write(doc,0U,NULL);
    if(!line){yyjson_mut_doc_free(doc);return 1;}
    puts(line);free(line);yyjson_mut_doc_free(doc);return 0;
}
