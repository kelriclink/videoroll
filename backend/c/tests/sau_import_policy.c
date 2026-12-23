#include "videoroll/sau_import_policy.h"
#include <stdio.h>
#include <stdlib.h>
int main(void){
    const size_t limit=1024U*1024U+1U;
    unsigned char *bytes=malloc(limit);
    if(!bytes)return 2;
    size_t size=fread(bytes,1U,limit,stdin);
    if(ferror(stdin)){free(bytes);return 2;}
    vr_sau_import_result r=vr_sau_import_shape(bytes,size);
    const char *message=vr_sau_import_error(r);
    if(message)printf("ERR\n%s",message);
    else printf("OK");
    free(bytes);
    return 0;
}
