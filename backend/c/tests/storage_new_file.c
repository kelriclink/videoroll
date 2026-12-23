#define _POSIX_C_SOURCE 200809L
#include "videoroll/storage.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#define CHECK(expr) do {if (!(expr)) {fprintf(stderr,"check failed line %d\n",__LINE__);return 1;}}while(0)
static bool equals(const char *root,const char *key,const char *value) {
    char *raw=NULL;size_t n;vr_error e;
    bool okay=vr_storage_read_file(root,key,1024U,&raw,&n,&e) &&
              n==strlen(value) && memcmp(raw,value,n)==0;
    free(raw);return okay;
}
typedef struct {const char *root,*value;bool okay;vr_error error;vr_storage_new_file *file;} attempt;
static void *install(void *ptr) {
    attempt *a=ptr;
    a->okay=vr_storage_install_new(a->root,"race/new.json",a->value,strlen(a->value),&a->file,&a->error);
    return NULL;
}
int main(int argc,char **argv) {
    CHECK(argc==2);
    const char *root=argv[1];
    vr_error e;vr_storage_new_file *one=NULL,*two=NULL;
    CHECK(vr_storage_install_new(root,"nested/new.json","one",3U,&one,&e));
    CHECK(equals(root,"nested/new.json","one"));
    CHECK(!vr_storage_install_new(root,"nested/new.json","two",3U,&two,&e));
    CHECK(two==NULL && e.code==VR_ERROR_CONFLICT && equals(root,"nested/new.json","one"));
    CHECK(vr_storage_new_file_finish(one,true,&e));one=NULL;
    CHECK(equals(root,"nested/new.json","one"));
    CHECK(vr_storage_install_new(root,"nested/rollback.json","one",3U,&one,&e));
    CHECK(vr_storage_new_file_finish(one,false,&e));one=NULL;
    char path[1024],moved[1024],target[1024];
    CHECK(snprintf(path,sizeof(path),"%s/nested/rollback.json",root)>0);
    CHECK(access(path,F_OK)!=0);
    CHECK(vr_storage_install_new(root,"nested/replace.json","one",3U,&one,&e));
    CHECK(snprintf(path,sizeof(path),"%s/nested/replace.json",root)>0);
    CHECK(snprintf(moved,sizeof(moved),"%s/nested/old.json",root)>0);
    CHECK(rename(path,moved)==0);
    int fd=open(path,O_CREAT|O_EXCL|O_WRONLY,0600);
    CHECK(fd>=0 && write(fd,"other",5U)==5 && close(fd)==0);
    CHECK(!vr_storage_new_file_finish(one,false,&e));one=NULL;
    CHECK(equals(root,"nested/replace.json","other"));
    CHECK(equals(root,"nested/old.json","one"));
    CHECK(snprintf(target,sizeof(target),"%s/nested",root)>0);
    CHECK(snprintf(path,sizeof(path),"%s/link",root)>0 && symlink(target,path)==0);
    CHECK(!vr_storage_install_new(root,"link/escape.json","bad",3U,&one,&e));
    CHECK(one==NULL && e.code==VR_ERROR_INVALID_ARGUMENT);
    CHECK(snprintf(path,sizeof(path),"%s/nested/escape.json",root)>0 && access(path,F_OK)!=0);
    CHECK(snprintf(target,sizeof(target),"%s/nested/new.json",root)>0);
    CHECK(snprintf(path,sizeof(path),"%s/final-link",root)>0 && symlink(target,path)==0);
    CHECK(!vr_storage_install_new(root,"final-link","bad",3U,&one,&e));
    CHECK(one==NULL && e.code==VR_ERROR_CONFLICT && equals(root,"nested/new.json","one"));
    attempt a={.root=root,.value="left"},b={.root=root,.value="right"};
    pthread_t ta,tb;
    CHECK(pthread_create(&ta,NULL,install,&a)==0 && pthread_create(&tb,NULL,install,&b)==0);
    CHECK(pthread_join(ta,NULL)==0 && pthread_join(tb,NULL)==0);
    CHECK(a.okay!=b.okay);
    attempt *winner=a.okay?&a:&b,*loser=a.okay?&b:&a;
    CHECK(loser->file==NULL && loser->error.code==VR_ERROR_CONFLICT);
    CHECK(equals(root,"race/new.json",winner->value));
    CHECK(vr_storage_new_file_finish(winner->file,true,&e));
    vr_storage_new_stream *writer=NULL;
    CHECK(vr_storage_new_stream_begin(root,"stream/complete.dat",&writer,&e));
    CHECK(snprintf(path,sizeof(path),"%s/stream/complete.dat",root)>0&&access(path,F_OK)!=0);
    CHECK(vr_storage_new_stream_write(writer,"a\0b",3U,&e));
    CHECK(vr_storage_new_stream_write(writer,"xyz",3U,&e));
    CHECK(vr_storage_new_stream_write(writer,NULL,0U,&e));
    int reader=-1;
    CHECK(vr_storage_new_stream_publish(&writer,&one,&reader,&e)&&writer==NULL&&reader>=0);
    CHECK((fcntl(reader,F_GETFL)&O_ACCMODE)==O_RDONLY);
    char binary[6];CHECK(pread(reader,binary,sizeof(binary),0)==6&&memcmp(binary,"a\0bxyz",6U)==0);
    CHECK(write(reader,"no",2U)<0&&close(reader)==0);
    CHECK(vr_storage_new_file_finish(one,true,&e));one=NULL;
    CHECK(vr_storage_new_stream_begin(root,"stream/abort.dat",&writer,&e));
    CHECK(vr_storage_new_stream_write(writer,"incomplete",10U,&e));
    CHECK(vr_storage_new_stream_abort(&writer,&e)&&writer==NULL&&vr_storage_new_stream_abort(&writer,&e));
    CHECK(snprintf(path,sizeof(path),"%s/stream/abort.dat",root)>0&&access(path,F_OK)!=0);
    CHECK(vr_storage_new_stream_begin(root,"stream/collision.dat",&writer,&e));
    CHECK(vr_storage_new_stream_write(writer,"first",5U,&e));
    CHECK(vr_storage_install_new(root,"stream/collision.dat","other",5U,&one,&e));
    CHECK(vr_storage_new_file_finish(one,true,&e));one=NULL;
    CHECK(!vr_storage_new_stream_publish(&writer,&one,&reader,&e)&&writer==NULL&&one==NULL&&reader==-1&&e.code==VR_ERROR_CONFLICT);
    CHECK(equals(root,"stream/collision.dat","other"));
    CHECK(vr_storage_new_stream_begin(root,"stream/invalid.dat",&writer,&e));
    CHECK(!vr_storage_new_stream_write(writer,NULL,1U,&e));
    CHECK(!vr_storage_new_stream_publish(&writer,&one,&reader,&e)&&writer==NULL&&one==NULL&&reader==-1);
    CHECK(snprintf(path,sizeof(path),"%s/stream/invalid.dat",root)>0&&access(path,F_OK)!=0);
    CHECK(!vr_storage_new_stream_begin(root,"link/stream.dat",&writer,&e)&&writer==NULL&&e.code==VR_ERROR_INVALID_ARGUMENT);
    puts("PASS no-replace atomic install, pinned rollback identity, symlink fails closed, concurrent collision, incremental fd read-only publish and abort");
    return 0;
}
