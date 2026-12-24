#define _POSIX_C_SOURCE 200809L
#include "videoroll/specialist_action_fixture.h"
#include <stdio.h>
#include <stdlib.h>
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t n;int rc=0;
    while((n=getline(&line,&cap,stdin))>=0){
        if(n>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *d=yyjson_read(line,(size_t)n,0);
        yyjson_val *r=d?yyjson_doc_get_root(d):NULL,*term=yyjson_obj_get(r,"term"),*can=yyjson_obj_get(r,"can_search");
        yyjson_mut_doc *output=NULL;vr_error error;
        if(!yyjson_is_str(term)||!yyjson_is_bool(can)||!vr_specialist_action_fixture(
            yyjson_obj_get(r,"value"),(vr_specialist_text){yyjson_get_str(term),yyjson_get_len(term)},
            yyjson_get_bool(can),&output,&error))puts("{\"held\":true}");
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
