/* Fixed synthetic ffprobe result; EXCLUDE_FROM_ALL test target only.
 * No media parser, no shell, only exact fixture file bytes and EOF. */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <errno.h>

#define VIDEO "synthetic-sau-mixed-p1\n"
static bool canonical_uuid(const char *id){
    for(size_t i=0;i<36;i++){
        if(i==8||i==13||i==18||i==23){if(id[i]!='-')return false;}
        else if(!strchr("0123456789abcdef",id[i])||!id[i])return false;
    }
    return true;
}
static bool fixture_root(const char *root){
    const char prefix[]="/tmp/vr-sau-mixed-";
    if(!root||strncmp(root,prefix,sizeof(prefix)-1U))return false;
    const char *p=root+sizeof(prefix)-1U;size_t n=strlen(p);
    if(n<8U||n>32U)return false;
    for(size_t i=0;i<n;i++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",p[i]))return false;
    return true;
}
int main(int argc,char **argv){
    static const char entries[]="format=duration,format_name,bit_rate:stream=codec_type,codec_name,width,height,pix_fmt,bits_per_raw_sample,avg_frame_rate,r_frame_rate,bit_rate";
    const char *root=getenv("VR_SAU_FIXTURE_ROOT"),*path=argc==8?argv[7]:NULL;
    if(argc!=8||strcmp(argv[1],"-v")||strcmp(argv[2],"error")||strcmp(argv[3],"-show_entries")||
       strcmp(argv[4],entries)||strcmp(argv[5],"-of")||strcmp(argv[6],"json")||!fixture_root(root))return 8;
    size_t n=strlen(root);
    static const char middle[]="/v2/render/",suffix[]="/fixture.mp4";
    if(strlen(path)!=n+sizeof(middle)-1U+36U+sizeof(suffix)-1U||
       memcmp(path,root,n)||memcmp(path+n,middle,sizeof(middle)-1U))return 9;
    const char *part=path+n+sizeof(middle)-1U;
    if(!canonical_uuid(part)||strcmp(part+36,suffix))return 9;
    char id[37];memcpy(id,part,36);id[36]=0;
    int rootfd=-1,v2=-1,render=-1,task=-1,file=-1;int rc=10;struct stat st;
    rootfd=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(rootfd<0||fstat(rootfd,&st)||st.st_uid!=geteuid()||(st.st_mode&077U))goto done;
    v2=openat(rootfd,"v2",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(v2<0)goto done;
    render=openat(v2,"render",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(render<0)goto done;
    task=openat(render,id,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(task<0)goto done;
    file=openat(task,"fixture.mp4",O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(file<0||fstat(file,&st)||!S_ISREG(st.st_mode)||st.st_size!=(off_t)(sizeof(VIDEO)-1U))goto done;
    char buf[sizeof(VIDEO)];size_t pos=0;
    while(pos<sizeof(VIDEO)-1U){
        ssize_t got=read(file,buf+pos,sizeof(VIDEO)-1U-pos);
        if(got<0&&errno==EINTR)continue;
        if(got<=0)goto done;
        pos+=(size_t)got;
    }
    ssize_t extra;
    do{extra=read(file,buf+pos,1);}while(extra<0&&errno==EINTR);
    if(extra!=0||memcmp(buf,VIDEO,sizeof(VIDEO)-1U))goto done;
    puts("{\"format\":{\"duration\":\"1.0\"},\"streams\":[{\"codec_type\":\"video\"}]}");rc=0;
done:
    if(file>=0)close(file);
    if(task>=0)close(task);
    if(render>=0)close(render);
    if(v2>=0)close(v2);
    if(rootfd>=0)close(rootfd);
    return rc;
}
