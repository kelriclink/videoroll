/* Pure shape driver for the actual remote parser; no auth/DB/network. */
#include "videoroll/remote_auto_youtube.h"
#include <stdio.h>
#include <string.h>
int main(void){
    char body[32U*1024U+1U];
    size_t n=fread(body,1U,sizeof(body),stdin);
    if(ferror(stdin))return 2;
    vr_error e;
    if(vr_remote_youtube_request_shape(body,n,&e)){
        puts("accept");return 0;
    }
    if(e.code!=VR_ERROR_INVALID_ARGUMENT||
       strcmp(e.message,"invalid input: remote YouTube request must be valid JSON"))return 2;
    puts("reject");return 0;
}
