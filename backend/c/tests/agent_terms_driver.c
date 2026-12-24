#define _POSIX_C_SOURCE 200809L
#include "videoroll/agent_terms_fixture.h"
#include <stdio.h>
#include <stdlib.h>
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t n;int rc=0;
    while((n=getline(&line,&cap,stdin))>=0){
        if(n>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *d=yyjson_read(line,(size_t)n,0);
        yyjson_val *r=d?yyjson_doc_get_root(d):NULL,*source=yyjson_obj_get(r,"source");
        yyjson_mut_doc *output=NULL;vr_error error;
        if(!yyjson_is_str(source)||!vr_agent_terms_fixture(yyjson_get_str(source),yyjson_get_len(source),
            yyjson_obj_get(r,"result"),yyjson_obj_get(r,"glossary"),&output,&error))puts("{\"held\":true}");
        else{
            char *s=yyjson_mut_write(output,0,NULL);
            if(!s){rc=2;yyjson_mut_doc_free(output);yyjson_doc_free(d);break;}
            puts(s);free(s);
        }
        if(output)yyjson_mut_doc_free(output);
        if(d)yyjson_doc_free(d);
    }
    free(line);return rc;
}
