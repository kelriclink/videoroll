/* Pure typed parser driver, no runtime configuration/URL/credential access. */
#include "videoroll/subtitle_model_proxy_test.h"
#include "videoroll/crypto.h"
#include <stdio.h>
#include <stdlib.h>
int main(void){
    size_t cap=2U*1024U*1024U+1U;
    char *raw=malloc(cap);
    if(!raw)return 2;
    size_t n=fread(raw,1U,cap,stdin);
    if(ferror(stdin)){vr_crypto_clear(raw,n);free(raw);return 2;}
    char *response=NULL;bool plain=false;
    int status=vr_subtitle_model_proxy_test_preflight(raw,n,NULL,&response,&plain);
    vr_crypto_clear(raw,n);free(raw);
    if(!response)return 2;
    printf("%d\n%d\n%s",status,plain?1:0,response);
    free(response);return 0;
}
