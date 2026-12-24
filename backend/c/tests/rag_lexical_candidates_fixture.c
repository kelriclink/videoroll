#define _POSIX_C_SOURCE 200809L
#include "videoroll/rag_lexical_candidates.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void){
    char *line=NULL;size_t cap=0;ssize_t length;int rc=0;
    while((length=getline(&line,&cap,stdin))>=0){
        if(length>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *input=yyjson_read(line,(size_t)length,0);
        yyjson_val *raw=input?yyjson_doc_get_root(input):NULL;
        vr_rag_lexical_candidates result={0};
        bool okay=yyjson_is_str(raw)&&vr_rag_candidates_generate(yyjson_get_str(raw),yyjson_get_len(raw),&result);
        yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
        bool valid=obj&&yyjson_mut_obj_add_bool(doc,obj,"ok",okay);
        if(valid&&okay){
            yyjson_mut_val *array=yyjson_mut_obj_add_arr(doc,obj,"candidates");valid=array!=NULL;
            for(size_t i=0;valid&&i<result.count;++i)
                valid=yyjson_mut_arr_append(array,yyjson_mut_strncpy(doc,result.values[i],result.lengths[i]));
        }
        if(valid)yyjson_mut_doc_set_root(doc,obj);
        char *response=valid?yyjson_mut_write(doc,0,NULL):NULL;
        if(response)puts(response);else rc=2;
        free(response);vr_rag_candidates_clear(&result);yyjson_mut_doc_free(doc);yyjson_doc_free(input);
        if(rc)break;
    }
    free(line);return rc;
}
