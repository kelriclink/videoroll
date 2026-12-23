#include "videoroll/system_resource_gpu_projection.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static bool framed(unsigned char **bytes,size_t *n){
    unsigned char header[4];
    *bytes=NULL;*n=0;
    if(fread(header,1U,4U,stdin)!=4U)return false;
    uint32_t length=(uint32_t)header[0]<<24U|(uint32_t)header[1]<<16U|(uint32_t)header[2]<<8U|header[3];
    if(length==UINT32_MAX)return true;
    if(length>128U*1024U+1U)return false;
    *bytes=malloc(length?length:1U);if(!*bytes)return false;
    if(fread(*bytes,1U,length,stdin)!=length){free(*bytes);*bytes=NULL;return false;}
    *n=length;return true;
}
int main(int argc,char **argv){
    if(argc!=2)return 2;
    char *body=NULL;bool okay=false;
    if(!strcmp(argv[1],"nvidia")){
        unsigned char *gpu=NULL,*procs=NULL;size_t gn,pn;
        if(!framed(&gpu,&gn)||!framed(&procs,&pn)){free(gpu);free(procs);return 2;}
        static const unsigned char a[]="synthetic CUDA_ASR",b[]="synthetic Demucs MOSS",c[]="synthetic resident",d[]={'x',0xff,'m','o','s','s'};
        const vr_resource_role_specimen roles[]={{1,a,sizeof(a)-1U},{2,b,sizeof(b)-1U},{3,c,sizeof(c)-1U},{4,d,sizeof(d)}};
        okay=vr_resource_nvidia_project(gpu,gn,procs,pn,roles,sizeof(roles)/sizeof(roles[0]),&body);
        free(gpu);free(procs);
    }else if(!strcmp(argv[1],"intel")){
        size_t cap=512U*1024U+1U;unsigned char *raw=malloc(cap);if(!raw)return 2;
        size_t n=fread(raw,1U,cap,stdin);if(!ferror(stdin))okay=vr_resource_pmu_project(raw,n,&body);
        free(raw);
    }
    if(okay)puts(body);
    free(body);return okay?0:1;
}
