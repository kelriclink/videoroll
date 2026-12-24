#include "videoroll/embedding_manifest_fixture.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OUTER_CAP (8U*1024U*1024U)
int main(int argc,char **argv){
    if(argc>2||(argc==2&&strcmp(argv[1],"cancel")))return 2;
    char *raw=malloc(OUTER_CAP+1U);if(!raw)return 2;
    size_t n=fread(raw,1U,OUTER_CAP+1U,stdin);
    if(ferror(stdin)||n>OUTER_CAP){free(raw);return 2;}
    yyjson_doc *doc=yyjson_read(raw,n,0);free(raw);if(!doc)return 2;
    yyjson_val *root=yyjson_doc_get_root(doc),*m=yyjson_obj_get(root,"manifest"),*c=yyjson_obj_get(root,"chunks");
    if(!yyjson_is_str(m)||!yyjson_is_str(c)){yyjson_doc_free(doc);return 2;}
    atomic_bool cancelled=ATOMIC_VAR_INIT(false);if(argc==2)atomic_store(&cancelled,true);
    char *out=NULL;const char *error=vr_embedding_manifest_fixture(yyjson_get_str(m),yyjson_get_len(m),
        yyjson_get_str(c),yyjson_get_len(c),&cancelled,&out);
    if(error)puts(error);
    else if(out)puts(out);
    else{yyjson_doc_free(doc);return 2;}
    free(out);yyjson_doc_free(doc);return 0;
}
