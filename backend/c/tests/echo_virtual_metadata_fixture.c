#include "videoroll/echo_virtual_metadata.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#define CAP (1024U*1024U+1U)
int main(void){
    char *raw=malloc(CAP);if(!raw)return 2;
    size_t n=fread(raw,1,CAP,stdin);
    if(ferror(stdin)){free(raw);return 2;}
    vr_echo_metadata_result r=vr_echo_virtual_metadata(raw,n);free(raw);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
    if(!obj||!yyjson_mut_obj_add_int(doc,obj,"status",r.status)||
       (r.held&&!yyjson_mut_obj_add_bool(doc,obj,"held",true))||
       (r.detail&&!yyjson_mut_obj_add_strcpy(doc,obj,"detail",r.detail))||
       (r.has_duration&&!yyjson_mut_obj_add_real(doc,obj,"duration",r.duration))){
        yyjson_mut_doc_free(doc);return 2;
    }
    yyjson_mut_doc_set_root(doc,obj);char *line=yyjson_mut_write(doc,0,NULL);
    bool ok=line!=NULL;if(line)puts(line);free(line);yyjson_mut_doc_free(doc);return ok?0:2;
}
