#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_readiness.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static bool frame(unsigned char **raw,size_t *n,size_t cap){
    unsigned char h[4];*raw=NULL;*n=0;
    if(fread(h,1U,4U,stdin)!=4U)return false;
    uint32_t len=(uint32_t)h[0]<<24U|(uint32_t)h[1]<<16U|(uint32_t)h[2]<<8U|h[3];
    if(len==UINT32_MAX)return true;
    if(len>cap)return false;
    *raw=malloc(len?len:1U);if(!*raw)return false;
    if(fread(*raw,1U,len,stdin)!=len){free(*raw);*raw=NULL;return false;}
    *n=len;return true;
}
static unsigned char *file(const char *path,size_t *n){
    *n=0;
    if(strncmp(path,"/tmp/vr-readiness-",18U)||strlen(path)>4096U)return NULL;
    const char *slash=strrchr(path,'/');
    if(!slash||strcmp(slash+1,"synthetic.json"))return NULL;
    size_t dir_len=(size_t)(slash-path);
    char dir[4097];memcpy(dir,path,dir_len);dir[dir_len]=0;
    /* Require the exact single temp directory beneath /tmp, no nested
     * components or symlinks; only the harness's synthetic marker. */
    if(strchr(dir+18,'/'))return NULL;
    int parent=open(dir,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(parent<0)return NULL;
    int marker=openat(parent,".vr_readiness_fixture",O_RDONLY|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
    char marker_text[32];struct stat marker_st;ssize_t marker_got=-1;
    if(marker>=0&&!fstat(marker,&marker_st)&&S_ISREG(marker_st.st_mode))
        marker_got=read(marker,marker_text,sizeof(marker_text));
    if(marker>=0)close(marker);
    if(marker_got!=14||memcmp(marker_text,"synthetic-only",14U)){close(parent);return NULL;}
    int fd=openat(parent,"synthetic.json",O_RDONLY|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
    close(parent);
    if(fd<0)return NULL;
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)){close(fd);return NULL;}
    unsigned char *raw=malloc(4097U);if(!raw){close(fd);return NULL;}
    while(*n<4097U){
        ssize_t got=read(fd,raw+*n,4097U-*n);
        if(got<0&&errno==EINTR)continue;
        if(got<0){free(raw);close(fd);return NULL;}
        if(!got)break;
        *n+=(size_t)got;
    }
    close(fd);return raw;
}
int main(int argc,char **argv){
    char *body=NULL;bool okay=false;
    if(argc==4&&!strcmp(argv[1],"cuda")){
        if(strncmp(argv[2],"/tmp/vr-readiness-",18U))return 2;
        errno=0;char *end=NULL;long long now=strtoll(argv[3],&end,10);
        if(errno||!end||*end)return 2;
        size_t n;unsigned char *raw=file(argv[2],&n);
        okay=vr_resource_cuda_project(raw,n,(int64_t)now,&body);free(raw);
    }else if(argc==2&&!strcmp(argv[1],"key")){
        unsigned char *p=NULL,*e=NULL;size_t pn,en;
        if(!frame(&p,&pn,1024U*1024U)||!frame(&e,&en,4096U)){free(p);free(e);return 2;}
        okay=vr_resource_intel_key_project(p,pn,e,en,&body);free(p);free(e);
    }
    if(okay)puts(body);
    free(body);return okay?0:1;
}
