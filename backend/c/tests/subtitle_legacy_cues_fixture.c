/* Synthetic offline CLI only, no filesystem assets or workers. */
#include "videoroll/subtitle_legacy_cues.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#define INPUT_CAP (8U*1024U*1024U+1U)
int main(void){
    char *raw=malloc(INPUT_CAP);
    if(!raw)return 2;
    size_t n=fread(raw,1U,INPUT_CAP,stdin);
    if(ferror(stdin)){free(raw);return 2;}
    char *response=NULL;vr_error error;
    int status=vr_subtitle_legacy_cues(raw,n,&response,&error);
    free(raw);
    bool ok=true;
    if(status==200&&response)printf("{\"status\":200,\"body\":%s}\n",response);
    else{
        yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
        yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
        if(obj){
            yyjson_mut_doc_set_root(doc,obj);
            if(!yyjson_mut_obj_add_int(doc,obj,"status",status)||
               !yyjson_mut_obj_add_strcpy(doc,obj,"detail",error.message))obj=NULL;
        }
        char *line=obj?yyjson_mut_write(doc,0,NULL):NULL;
        if(line)puts(line);else ok=false;
        free(line);yyjson_mut_doc_free(doc);
    }
    free(response);
    return ok?0:2;
}
