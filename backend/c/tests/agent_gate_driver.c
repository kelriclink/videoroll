#define _POSIX_C_SOURCE 200809L
#include "videoroll/agent_gate_fixture.h"
#include <stdio.h>
#include <stdlib.h>
static vr_agent_gate_text text(yyjson_val *v){
    return yyjson_is_str(v)?(vr_agent_gate_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_agent_gate_text){0};
}
int main(void){
    char *line=NULL;size_t cap=0U;ssize_t n;int rc=0;
    while((n=getline(&line,&cap,stdin))>=0){
        if(n>8LL*1024LL*1024LL){rc=2;break;}
        yyjson_doc *d=yyjson_read(line,(size_t)n,0);
        yyjson_val *r=d?yyjson_doc_get_root(d):NULL,*raw=yyjson_obj_get(r,"known");
        vr_agent_gate_known known[256];size_t count=yyjson_is_arr(raw)?yyjson_arr_size(raw):257U;
        bool okay=count<=256U;
        for(size_t i=0;okay&&i<count;++i){
            yyjson_val *row=yyjson_arr_get(raw,i),*score=yyjson_obj_get(row,"score");
            known[i]=(vr_agent_gate_known){text(yyjson_obj_get(row,"kind")),text(yyjson_obj_get(row,"title")),yyjson_get_num(score)};
            okay=known[i].kind.data&&known[i].title.data&&yyjson_is_num(score);
        }
        yyjson_mut_doc *output=NULL;vr_error error;
        vr_agent_gate_status status=okay?vr_agent_gate_fixture(text(yyjson_obj_get(r,"source")),yyjson_obj_get(r,"result"),known,count,&output,&error):VR_AGENT_GATE_HELD;
        if(status==VR_AGENT_GATE_MISSING_TERMS)puts("{\"error\":\"research gate response missing terms\"}");
        else if(status==VR_AGENT_GATE_HELD)puts("{\"held\":true}");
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
