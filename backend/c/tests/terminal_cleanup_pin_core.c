#define _GNU_SOURCE
#include "videoroll/terminal_cleanup_file.h"
#include "videoroll/terminal_cleanup_fs.h"
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
int main(int argc,char **argv){
    if(argc!=4)return 2;
    int fd=open(argv[1],O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(fd<0)return 2;
    puts("ready");fflush(stdout);
    if(getchar()!=10){close(fd);return 2;}
    vr_error error;vr_terminal_orphans out={0};uint64_t bytes=0;
    bool ok=vr_terminal_orphans_scan_at(fd,argv[2],NULL,&out,&error);
    vr_terminal_file_result removed=vr_terminal_remove_file_at(fd,argv[3],NULL,&bytes,&error);
    printf("%d %zu %d\n",(int)ok,out.count,(int)removed);
    vr_terminal_orphans_clear(&out);close(fd);return 0;
}
