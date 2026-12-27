/* Source-only fixture; it has no real model domain or filesystem operation. */
#include "../src/services/private_whisper_delete_h1.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define TOKEN "fixture-token-0123456789-0123456789"
#define PREFIX "DELETE /api/v1/subtitle/models/"
#define HEAD " HTTP/1.1\r\nHost: localhost\r\n"
#define AUTH "x-videoroll-v2-internal-token: " TOKEN "\r\n"
static void check(const char *wire,int want,const char *selected){
    char name[65]={0};
    int got=vr_private_whisper_delete_frame_fixture(wire,strlen(wire),TOKEN,name);
    assert(got==want);
    assert(!strcmp(name,selected?selected:""));
}
int main(void){
    check(PREFIX "large-v3-turbo" HEAD AUTH "\r\n",0,"large-v3-turbo");
    check(PREFIX "openvino.whisper" HEAD "Authorization: Bearer " TOKEN "\r\nContent-Length: 0\r\n\r\n",0,"openvino.whisper");
    check(PREFIX "large-v3-turbo" HEAD "\r\n",401,NULL);
    check(PREFIX "large-v3-turbo" HEAD "x-videoroll-v2-internal-token:\r\nAuthorization: Bearer " TOKEN "\r\n\r\n",401,NULL);
    check(PREFIX "large-v3-turbo" HEAD AUTH AUTH "\r\n",400,NULL);
    check(PREFIX "large-v3-turbo" HEAD AUTH "Cookie: dummy=x\r\n\r\n",501,NULL);
    check(PREFIX "download" HEAD AUTH "\r\n",405,NULL);
    check(PREFIX "upload" HEAD AUTH "\r\n",405,NULL);
    check(PREFIX ".." HEAD AUTH "\r\n",404,NULL);
    check(PREFIX "-invalid" HEAD AUTH "\r\n",400,NULL);
    check(PREFIX "%2e%2e" HEAD AUTH "\r\n",501,NULL);
    check(PREFIX "parent/child" HEAD AUTH "\r\n",404,NULL);
    check(PREFIX "model?x=1" HEAD AUTH "\r\n",501,NULL);
    check(PREFIX "model" HEAD AUTH "Content-Length: 1\r\n\r\nx",501,NULL);
    check(PREFIX "model" HEAD AUTH "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n",400,NULL);
    check(PREFIX "model" HEAD AUTH "\r\nGET / HTTP/1.1\r\n\r\n",400,NULL);
    puts("PASS literal bodyless Whisper DELETE admission (no model effect)");
    return 0;
}
