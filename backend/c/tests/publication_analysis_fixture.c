/* Debug-only synthetic stdin fixture; no FS, DB, providers or publication. */
#include "videoroll/publication_analysis_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

static vr_analysis_text text(yyjson_val *v) {
    return yyjson_is_str(v)?(vr_analysis_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_analysis_text){NULL,0};
}
static yyjson_mut_val *run(yyjson_mut_doc *out,yyjson_val *v) {
    yyjson_mut_val *root=yyjson_mut_obj(out);if(!root)return NULL;
    const char *detail=NULL;char *json=NULL;int status;
    const char *op=yyjson_get_str(yyjson_obj_get(v,"op"));
    bool response=op && !strcmp(op,"response");
    if(response)status=vr_publication_analysis_response(text(yyjson_obj_get(v,"envelope")),&json,&detail);
    else{
        yyjson_val *raw=yyjson_obj_get(v,"vocabulary");size_t n=yyjson_arr_size(raw);
        vr_analysis_text *words=n?calloc(n,sizeof(*words)):NULL;
        if(n&&!words)return NULL;
        for(size_t i=0;i<n;i++)words[i]=text(yyjson_arr_get(raw,i));
        status=vr_publication_analysis_prepare(text(yyjson_obj_get(v,"title")),
            text(yyjson_obj_get(v,"description")),text(yyjson_obj_get(v,"segments")),words,n,&json,&detail);
        free(words);
    }
    bool ok=yyjson_mut_obj_add_int(out,root,"status",status);
    if(detail)ok=ok&&yyjson_mut_obj_add_strcpy(out,root,"detail",detail);
    if(json){
        yyjson_doc *d=yyjson_read(json,strlen(json),0);
        ok=ok&&d&&yyjson_mut_obj_add_val(out,root,response?"result":"plan",yyjson_val_mut_copy(out,yyjson_doc_get_root(d)));
        yyjson_doc_free(d);
    }
    free(json);return ok?root:NULL;
}
int main(void){
    const size_t cap=32U*1024U*1024U;char *raw=malloc(cap+1U);
    if(!raw)return 2;
    size_t n=fread(raw,1,cap+1U,stdin);
    yyjson_doc *input=n<=cap?yyjson_read(raw,n,0):NULL;free(raw);
    if(!input||!yyjson_is_arr(yyjson_doc_get_root(input))){yyjson_doc_free(input);return 2;}
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *array=out?yyjson_mut_arr(out):NULL;
    if(!array){yyjson_mut_doc_free(out);yyjson_doc_free(input);return 2;}
    yyjson_mut_doc_set_root(out,array);
    yyjson_val *v;size_t i,m;bool ok=true;
    yyjson_arr_foreach(yyjson_doc_get_root(input),i,m,v)
        if(!yyjson_mut_arr_append(array,run(out,v))){ok=false;break;}
    raw=ok?yyjson_mut_write(out,0,NULL):NULL;
    yyjson_mut_doc_free(out);yyjson_doc_free(input);
    if(!raw)return 2;
    puts(raw);free(raw);return 0;
}
