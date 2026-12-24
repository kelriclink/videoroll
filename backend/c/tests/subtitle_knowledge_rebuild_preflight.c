/* Pure pre-load gate driver: no configuration lookup or rebuild. */
#include "videoroll/subtitle_knowledge_rebuild_preflight.h"
#include "videoroll/crypto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv){
    if(argc!=2)return 2;
    bool enabled=!strcmp(argv[1],"true")||!strcmp(argv[1],"1");
    size_t cap=2U*1024U*1024U+1U;
    char *raw=malloc(cap);if(!raw)return 2;
    size_t n=fread(raw,1U,cap,stdin);
    if(ferror(stdin)){vr_crypto_clear(raw,n);free(raw);return 2;}
    char *response=NULL;bool plain=false;
    int status=vr_subtitle_knowledge_rebuild_preflight(raw,n,enabled,NULL,&response,&plain);
    vr_crypto_clear(raw,n);free(raw);
    if(!response)return 2;
    printf("%d\n%d\n%s",status,plain?1:0,response);free(response);return 0;
}
