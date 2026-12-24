/* Offline synthetic fixture only. No model, audio, storage or worker. */
#include "videoroll/subtitle_selective_merge.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define INPUT_CAP (24U*1024U*1024U)
int main(void){
    char *raw=malloc(INPUT_CAP+1U);
    if(!raw)return 2;
    size_t n=fread(raw,1U,INPUT_CAP+1U,stdin);
    if(ferror(stdin)||n>INPUT_CAP){free(raw);return 2;}
    yyjson_doc *doc=yyjson_read(raw,n,0);
    free(raw);
    if(!doc)return 2;
    yyjson_val *root=yyjson_doc_get_root(doc),*s=yyjson_obj_get(root,"snapshot");
    yyjson_val *idx=yyjson_obj_get(root,"indices"),*repl=yyjson_obj_get(root,"replacements");
    if(!yyjson_is_str(s)||!yyjson_is_arr(idx)||!yyjson_is_arr(repl)){yyjson_doc_free(doc);return 2;}
    size_t ni=yyjson_arr_size(idx),nr=yyjson_arr_size(repl);
    if(ni>10000U||nr>10000U){yyjson_doc_free(doc);return 2;}
    uint64_t *indices=calloc(ni?ni:1U,sizeof(*indices));
    vr_selective_replacement *replacements=calloc(nr?nr:1U,sizeof(*replacements));
    if(!indices||!replacements){free(indices);free(replacements);yyjson_doc_free(doc);return 2;}
    size_t i,count;yyjson_val *v;bool ok=true;
    yyjson_arr_foreach(idx,i,count,v){
        if(!yyjson_is_uint(v)){ok=false;break;}
        indices[i]=yyjson_get_uint(v);
    }
    yyjson_arr_foreach(repl,i,count,v){
        if(!yyjson_is_str(v)){ok=false;break;}
        replacements[i]=(vr_selective_replacement){yyjson_get_str(v),yyjson_get_len(v)};
    }
    if(!ok){free(indices);free(replacements);yyjson_doc_free(doc);return 2;}
    char *response=NULL;vr_error error;
    int status=vr_subtitle_selective_merge(yyjson_get_str(s),yyjson_get_len(s),indices,ni,replacements,nr,&response,&error);
    if(status==200&&response)printf("{\"status\":200,\"body\":%s}\n",response);
    else {
        yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);
        yyjson_mut_val *obj=out?yyjson_mut_obj(out):NULL;
        if(obj){yyjson_mut_doc_set_root(out,obj);
            if(!yyjson_mut_obj_add_int(out,obj,"status",status)||
               !yyjson_mut_obj_add_strcpy(out,obj,"detail",error.message))obj=NULL;
        }
        char *line=obj?yyjson_mut_write(out,0,NULL):NULL;
        if(line)puts(line);else ok=false;
        free(line);yyjson_mut_doc_free(out);
    }
    free(response);free(indices);free(replacements);yyjson_doc_free(doc);
    return ok?0:2;
}
