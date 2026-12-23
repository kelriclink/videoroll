#include "videoroll/subtitle_context_delta.h"
#include "videoroll/subtitle_context_memory.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define INPUT_MAX (4U*1024U*1024U)

int main(void) {
    static char raw[INPUT_MAX+1U];
    size_t n=fread(raw,1U,sizeof(raw),stdin);
    if (ferror(stdin) || n>INPUT_MAX) return 2;
    vr_json_document *input=NULL,*before=NULL,*after=NULL,*changed_doc=NULL,*segments=NULL;
    char *a=NULL,*b=NULL,*changed=NULL,*affected=NULL,*rows=NULL;
    vr_error e;
    int rc=2;
    if (!vr_json_parse(raw,n,INPUT_MAX,&input,&e)) goto done;
    vr_json_value root=vr_json_root_value(input);
    if (!vr_subtitle_context_memory_normalize(input,vr_json_object_get_last_value(input,root,"before"),&a,&e) ||
        !vr_subtitle_context_memory_normalize(input,vr_json_object_get_last_value(input,root,"after"),&b,&e) ||
        !vr_json_parse(a,strlen(a),INPUT_MAX,&before,&e) ||
        !vr_json_parse(b,strlen(b),INPUT_MAX,&after,&e) ||
        !vr_subtitle_context_changed_terms(before,after,&changed,&e) ||
        !vr_json_parse(changed,strlen(changed),INPUT_MAX,&changed_doc,&e)) goto done;
    vr_json_value row=vr_json_object_get_last_value(input,root,"rows");
    if (row!=NULL) {
        size_t len;
        if (!vr_json_value_write(input,row,INPUT_MAX,&rows,&len,&e) ||
            !vr_json_parse(rows,len,INPUT_MAX,&segments,&e)) goto done;
    }
    if (!vr_subtitle_context_affected_indices(changed_doc,segments,&affected,&e)) {
        if (affected!=NULL) goto done;
        puts(e.message);rc=0;goto done;
    }
    printf("{\"before\":%s,\"after\":%s,\"changed_terms\":%s,\"affected_indices\":%s}\n",a,b,changed,affected);
    rc=0;
done:
    free(a);free(b);free(changed);free(affected);free(rows);
    vr_json_document_free(input);vr_json_document_free(before);vr_json_document_free(after);
    vr_json_document_free(changed_doc);vr_json_document_free(segments);
    return rc;
}
