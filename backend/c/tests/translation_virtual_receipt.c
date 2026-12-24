#include "videoroll/translation_virtual_receipt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void){
    char line[512];
    while(fgets(line,sizeof(line),stdin)){
        yyjson_doc *doc=yyjson_read(line,strlen(line),0);
        yyjson_val *a=doc?yyjson_doc_get_root(doc):NULL;
        yyjson_mut_doc *reply=NULL;
        bool good=yyjson_is_arr(a)&&yyjson_arr_size(a)==8;
        for(size_t i=0;good&&i<6;i++)good=yyjson_is_uint(yyjson_arr_get(a,i));
        for(size_t i=6;good&&i<8;i++)good=yyjson_is_bool(yyjson_arr_get(a,i));
        if(good){
            vr_translation_virtual_input in={
                yyjson_get_uint(yyjson_arr_get(a,0)),yyjson_get_uint(yyjson_arr_get(a,1)),
                yyjson_get_uint(yyjson_arr_get(a,2)),yyjson_get_uint(yyjson_arr_get(a,3)),
                yyjson_get_uint(yyjson_arr_get(a,4)),yyjson_get_uint(yyjson_arr_get(a,5)),
                yyjson_get_bool(yyjson_arr_get(a,6)),yyjson_get_bool(yyjson_arr_get(a,7))
            };
            good=vr_translation_virtual_receipt(&in,&reply);
        }
        if(good){
            char *s=yyjson_mut_write(reply,0,NULL);
            if(!s){yyjson_mut_doc_free(reply);yyjson_doc_free(doc);return 1;}
            puts(s);free(s);
        }else puts("HOLD");
        yyjson_mut_doc_free(reply);yyjson_doc_free(doc);
    }
    return 0;
}
