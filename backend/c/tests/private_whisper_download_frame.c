/* Source-only literal raw H1 + typed immutable plan fixture. Never open a
 * domain, DB, provider connection or model directory. */
#define _POSIX_C_SOURCE 200809L
#include "../src/services/private_whisper_download_h1.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define TOKEN "fixture-token-0123456789-0123456789"
#define REV "0123456789abcdef0123456789abcdef01234567"
static void check(const char *path,const char *auth,const char *media,const char *body,int want,const char *name){
    char request[2048],actual[65]={0};
    int n=snprintf(request,sizeof(request),"POST %s HTTP/1.1\r\nHost: localhost\r\n%sContent-Type: %s\r\nContent-Length: %zu\r\n\r\n%s",
        path,auth,media,strlen(body),body);
    assert(n>0&&(size_t)n<sizeof(request));
    assert(vr_private_whisper_download_frame_fixture(request,(size_t)n,TOKEN,actual)==want);
    assert(!strcmp(actual,name?name:""));
}
#define PATH "/api/v1/subtitle/models/download"
#define AUTH "x-videoroll-v2-internal-token: " TOKEN "\r\n"
#define MIME "application/json"
#define VALID "{\"model\":\"large-v3\",\"revision\":\"" REV "\"}"
int main(void){
    assert(setenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES","false",1)==0);
    check(PATH,AUTH,MIME,VALID,409,NULL);
    assert(setenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES","true",1)==0);
    check(PATH,AUTH,MIME,VALID,0,"large-v3");
    check(PATH,"Authorization: Bearer " TOKEN "\r\n",MIME,VALID,0,"large-v3");
    check(PATH,"",MIME,VALID,401,NULL);
    check(PATH,"x-videoroll-v2-internal-token:\r\nAuthorization: Bearer " TOKEN "\r\n",MIME,VALID,401,NULL);
    check(PATH,AUTH AUTH,MIME,VALID,400,NULL);
    check(PATH,AUTH,"text/plain",VALID,501,NULL);
    check(PATH "?x=1",AUTH,MIME,VALID,404,NULL);
    check(PATH,AUTH,MIME,"{\"model\":\"large-v3\"}",501,NULL); /* mutable main */
    check(PATH,AUTH,MIME,"{\"engine\":\"embedding\",\"model\":\"BAAI/bge-m3\",\"revision\":\"" REV "\"}",501,NULL);
    puts("PASS private raw Whisper snapshot immutable plan admission (no effects)");
    return 0;
}
