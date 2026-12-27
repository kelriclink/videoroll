/* Test-only file-removal client. */
#include "videoroll/terminal_cleanup_file.h"
#include <inttypes.h>
#include <stdio.h>
int main(int argc,char **argv){
    if(argc!=3)return 2;
    vr_error error;vr_error_clear(&error);
    uint64_t bytes=0;
    vr_terminal_file_result result=vr_terminal_remove_file(argv[1],argv[2],NULL,&bytes,&error);
    printf("{\"result\":%d,\"bytes\":%" PRIu64 "}\n",(int)result,bytes);
    return 0;
}
