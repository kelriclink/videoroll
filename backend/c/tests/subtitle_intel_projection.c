#include "videoroll/subtitle_intel_projection.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LINE_CAP (256U*1024U)
static const char *str(yyjson_val *obj,const char *key){
    yyjson_val *v=yyjson_obj_get(obj,key);if(!yyjson_is_str(v))return NULL;
    const char *s=yyjson_get_str(v);return strlen(s)==yyjson_get_len(v)?s:NULL;
}
int main(void){
    char *line=malloc(LINE_CAP);assert(line);
    while(fgets(line,(int)LINE_CAP,stdin)){
        size_t n=strlen(line);assert(n&&line[n-1U]=='\n');
        yyjson_doc *d=yyjson_read(line,n,0);assert(d);
        yyjson_val *o=yyjson_doc_get_root(d);
        vr_intel_projection_input in={
            .node_exists=yyjson_get_bool(yyjson_obj_get(o,"node")),
            .sys_exists=yyjson_get_bool(yyjson_obj_get(o,"sys")),
            .render=str(o,"render"),.vendor=str(o,"vendor"),.pci_id=str(o,"pci_id"),
            .pci_slot=str(o,"pci_slot"),.driver=str(o,"driver"),
            .outcome=(vr_intel_invoke_outcome)yyjson_get_int(yyjson_obj_get(o,"outcome")),
            .result=yyjson_obj_get(o,"result")};
        char *body=NULL;bool ok=vr_subtitle_intel_project(&in,&body);
        if(ok){assert(body);puts(body);}else{assert(!body);puts("null");}
        free(body);yyjson_doc_free(d);
    }
    free(line);return ferror(stdin)?1:0;
}
