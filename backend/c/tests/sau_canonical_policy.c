#include "videoroll/sau_canonical_policy.h"
#include "videoroll/crypto.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
static const size_t limit=1024U*1024U+1U;
static const char *status(vr_sau_canonical_result result){
    switch(result){
    case VR_SAU_CANONICAL_OK:return "OK";
    case VR_SAU_CANONICAL_REJECTED:return "REJECTED";
    case VR_SAU_CANONICAL_UNSUPPORTED_NUMBER:return "UNSUPPORTED";
    case VR_SAU_CANONICAL_RESOURCE_LIMIT:return "RESOURCE";
    }
    return "REJECTED";
}
int main(int argc,char **argv){
    if(argc==2&&!strcmp(argv[1],"compare")){
        unsigned char header[4];
        if(fread(header,1U,sizeof(header),stdin)!=sizeof(header))return 2;
        uint32_t n=(uint32_t)header[0]<<24U|(uint32_t)header[1]<<16U|(uint32_t)header[2]<<8U|header[3];
        if(n>=limit)return 2;
        unsigned char *left=malloc(limit),*right=malloc(limit);
        if(!left||!right){free(left);free(right);return 2;}
        size_t l=fread(left,1U,n,stdin),rlen=fread(right,1U,limit,stdin);
        bool equal=false;
        vr_sau_canonical_result r=VR_SAU_CANONICAL_REJECTED;
        if(l==n&&!ferror(stdin))r=vr_sau_canonical_compare(left,l,right,rlen,&equal);
        printf("%s",status(r));
        if(r==VR_SAU_CANONICAL_OK)printf(" %s",equal?"equal":"different");
        vr_crypto_clear(left,limit);vr_crypto_clear(right,limit);free(left);free(right);
        return 0;
    }
    if(argc!=1)return 2;
    unsigned char *bytes=malloc(limit);
    if(!bytes)return 2;
    size_t length=fread(bytes,1U,limit,stdin);
    if(ferror(stdin)){vr_crypto_clear(bytes,limit);free(bytes);return 2;}
    unsigned char digest[32];size_t canonical_length;
    vr_sau_canonical_result r=vr_sau_canonical_test_digest(bytes,length,digest,&canonical_length);
    printf("%s",status(r));
    if(r==VR_SAU_CANONICAL_OK){
        printf(" %zu ",canonical_length);
        for(size_t i=0;i<sizeof(digest);++i)printf("%02x",(unsigned int)digest[i]);
    }
    vr_crypto_clear(digest,sizeof(digest));vr_crypto_clear(bytes,limit);free(bytes);
    return 0;
}
