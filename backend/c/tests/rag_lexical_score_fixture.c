#define _POSIX_C_SOURCE 200809L
#include "videoroll/rag_lexical_score.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>

static vr_rag_score_span span(yyjson_val *v){
    return yyjson_is_str(v)?(vr_rag_score_span){yyjson_get_str(v),yyjson_get_len(v)}:
        (vr_rag_score_span){NULL,0U};
}
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t n;int rc=0;
    while((n=getline(&line,&cap,stdin))>=0){
        if(n>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *input=yyjson_read(line,(size_t)n,0);
        yyjson_val *root=input?yyjson_doc_get_root(input):NULL;
        yyjson_val *raw=yyjson_obj_get(root,"keywords");
        size_t count=yyjson_is_arr(raw)?yyjson_arr_size(raw):0U;
        bool valid=yyjson_is_obj(root);
        vr_rag_score_span *keywords=NULL;
        if(valid&&count&&count<=VR_RAG_SCORE_MAX_KEYWORDS){
            keywords=calloc(count,sizeof(*keywords));valid=keywords!=NULL;
            for(size_t i=0;valid&&i<count;++i)keywords[i]=span(yyjson_arr_get(raw,i));
        }
        vr_rag_lexical_score_result score={0};
        bool okay=valid&&vr_rag_lexical_score(span(yyjson_obj_get(root,"query")),
             span(yyjson_obj_get(root,"doc")),keywords,count,&score);
        yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *out=doc?yyjson_mut_obj(doc):NULL;
        valid=out&&yyjson_mut_obj_add_bool(doc,out,"ok",okay);
        if(valid&&okay)valid=yyjson_mut_obj_add_real(doc,out,"score",score.score)&&
            yyjson_mut_obj_add_uint(doc,out,"query_tokens",score.query_tokens)&&
            yyjson_mut_obj_add_uint(doc,out,"document_tokens",score.document_tokens)&&
            yyjson_mut_obj_add_uint(doc,out,"hits",score.hits)&&
            yyjson_mut_obj_add_bool(doc,out,"exact_substring",score.exact_substring);
        if(valid)yyjson_mut_doc_set_root(doc,out);
        char *response=valid?yyjson_mut_write(doc,0,NULL):NULL;
        if(response)puts(response);else rc=2;
        free(response);free(keywords);yyjson_mut_doc_free(doc);yyjson_doc_free(input);
        if(rc)break;
    }
    free(line);return rc;
}
