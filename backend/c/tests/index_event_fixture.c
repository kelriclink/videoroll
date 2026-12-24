#define _POSIX_C_SOURCE 200809L
#include "videoroll/index_event_fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void){
    char *line=NULL;size_t cap=0;ssize_t n;
    while((n=getline(&line,&cap,stdin))>=0){
        yyjson_doc *in=(size_t)n<=2U*1024U*1024U?yyjson_read(line,(size_t)n,0):NULL;
        yyjson_mut_doc *out=in?vr_index_event_fixture(yyjson_doc_get_root(in)):NULL;
        char *encoded=out?yyjson_mut_write(out,0,NULL):NULL;
        puts(encoded?encoded:"{\"status\":\"held\"}");
        free(encoded);yyjson_mut_doc_free(out);yyjson_doc_free(in);
    }
    free(line);return ferror(stdin)||ferror(stdout)?1:0;
}
