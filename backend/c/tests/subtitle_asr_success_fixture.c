/* Offline test-only driver. Reads synthetic JSON, never provider/audio. */
#include "videoroll/subtitle_asr_success.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INPUT_CAP (2U*1024U*1024U+1U)
int main(int argc,char **argv) {
    if (argc != 3) return 2;
    vr_asr_test_kind kind;
    if (strcmp(argv[1],"external")==0) kind=VR_ASR_TEST_EXTERNAL;
    else if (strcmp(argv[1],"groq")==0) kind=VR_ASR_TEST_GROQ;
    else if (strcmp(argv[1],"cloudflare")==0) kind=VR_ASR_TEST_CLOUDFLARE;
    else return 2;
    uint64_t elapsed=0U;
    if (*argv[2]=='\0') return 2;
    for (const char *p=argv[2];*p!='\0';++p) {
        if (*p<'0'||*p>'9') return 2;
        unsigned int digit=(unsigned int)(*p-'0');
        if (elapsed>(UINT64_MAX-digit)/10U) return 2;
        elapsed=elapsed*10U+digit;
    }
    char *raw=malloc(INPUT_CAP);
    if (raw==NULL) return 2;
    size_t n=fread(raw,1U,INPUT_CAP,stdin);
    if (ferror(stdin)) {free(raw);return 2;}
    char *response=NULL;
    int status=vr_subtitle_asr_success(kind,raw,n,elapsed,&response);
    if (status==200 && response!=NULL) printf("{\"status\":200,\"body\":%s}\n",response);
    else printf("{\"status\":%d,\"body\":null}\n",status);
    free(response);free(raw);
    return 0;
}
