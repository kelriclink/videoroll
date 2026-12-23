#include "knowledge_import_coordinator.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct {
    yyjson_val *outcomes;
    yyjson_mut_doc *doc;
    yyjson_mut_val *calls;
    size_t count,stop_after;
} mock;
static bool alive(void *v){mock *m=v;return m->count<m->stop_after;}
static vr_import_row_result invoke(void *v,const char *raw,size_t length){
    mock *m=v;
    yyjson_doc *parsed=yyjson_read(raw,length,0);
    yyjson_mut_val *copy=parsed?yyjson_val_mut_copy(m->doc,yyjson_doc_get_root(parsed)):NULL;
    yyjson_doc_free(parsed);
    if(!copy||!yyjson_mut_arr_append(m->calls,copy))return (vr_import_row_result){VR_IMPORT_ROW_ABORT,NULL,0U};
    yyjson_val *out=yyjson_arr_get(m->outcomes,m->count++);
    if(yyjson_get_bool(yyjson_obj_get(out,"abort")))return (vr_import_row_result){VR_IMPORT_ROW_ABORT,NULL,0U};
    yyjson_val *error=yyjson_obj_get(out,"error"),*id=yyjson_obj_get(out,"id");
    if(yyjson_is_str(error))return (vr_import_row_result){VR_IMPORT_ROW_ERROR,yyjson_get_str(error),yyjson_get_len(error)};
    if(yyjson_is_str(id))return (vr_import_row_result){VR_IMPORT_ROW_OK,yyjson_get_str(id),yyjson_get_len(id)};
    return (vr_import_row_result){VR_IMPORT_ROW_OK,NULL,0U};
}
int main(int argc,char **argv){
    if(argc!=4)return 2;
    size_t cap=32U*1024U*1024U;
    char *raw=malloc(cap+1U);if(!raw)return 2;
    size_t n=fread(raw,1U,cap+1U,stdin);
    yyjson_doc *input=n<=cap?yyjson_read(raw,n,0):NULL;free(raw);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL,*calls=doc?yyjson_mut_arr(doc):NULL;
    if(!input||!root||!calls){yyjson_doc_free(input);yyjson_mut_doc_free(doc);return 2;}
    yyjson_mut_doc_set_root(doc,root);
    yyjson_val *in=yyjson_doc_get_root(input),*stop=yyjson_obj_get(in,"stop_after");
    mock m={.outcomes=yyjson_obj_get(in,"outcomes"),.doc=doc,.calls=calls,.stop_after=yyjson_is_uint(stop)?(size_t)yyjson_get_uint(stop):SIZE_MAX};
    size_t len=0U;char *rows=yyjson_val_write(yyjson_obj_get(in,"rows"),0,&len),*receipt=NULL;
    const char *detail=NULL;
    int code=rows?vr_test_import_coordinate(argv[1],rows,len,argv[2],strlen(argv[2]),argv[3],strlen(argv[3]),
                          NULL,alive,&m,invoke,&m,&receipt,&detail):500;
    yyjson_doc *answer=receipt?yyjson_read(receipt,strlen(receipt),0):NULL;
    yyjson_mut_val *result=answer?yyjson_val_mut_copy(doc,yyjson_doc_get_root(answer)):yyjson_mut_strcpy(doc,detail?detail:"error");
    bool ok=result&&yyjson_mut_obj_add_uint(doc,root,"code",(uint64_t)code)&&
        yyjson_mut_obj_add_val(doc,root,"result",result)&&yyjson_mut_obj_add_val(doc,root,"calls",calls);
    char *response=ok?yyjson_mut_write(doc,0,NULL):NULL;
    if(response)puts(response);
    free(response);free(rows);free(receipt);yyjson_doc_free(answer);yyjson_doc_free(input);yyjson_mut_doc_free(doc);
    return ok?0:2;
}
