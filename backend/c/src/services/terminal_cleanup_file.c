#define _GNU_SOURCE
#include "videoroll/terminal_cleanup_file.h"
#include "videoroll/storage.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int open_child(int parent,const char *name,int flags){
    const struct open_how how={
        .flags=(uint64_t)(unsigned)(flags|O_NOFOLLOW|O_CLOEXEC),
        .resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS
    };
    return (int)syscall(SYS_openat2,parent,name,&how,sizeof(how));
}
static vr_terminal_file_result failed(vr_error *e,vr_terminal_file_result kind,const char *message){
    vr_error_set(e,kind==VR_TERMINAL_FILE_UNSAFE?VR_ERROR_INVALID_ARGUMENT:VR_ERROR_UNAVAILABLE,"%s",message);
    return kind;
}
vr_terminal_file_result vr_terminal_remove_file_at(int rootfd,const char *key,
                                                const atomic_bool *cancel,uint64_t *released,vr_error *e){
    if(!released||!e)return VR_TERMINAL_FILE_ERROR;
    *released=0;vr_error_clear(e);
    if(!key||!vr_storage_key_valid(key,strlen(key)))
        return failed(e,VR_TERMINAL_FILE_UNSAFE,"invalid terminal storage key");
    if(cancel&&atomic_load(cancel))return VR_TERMINAL_FILE_CANCELLED;
    int parent=rootfd>=0?fcntl(rootfd,F_DUPFD_CLOEXEC,3):-1;
    struct stat root_stat;
    if(parent<0)return failed(e,VR_TERMINAL_FILE_ERROR,"terminal storage root unavailable");
    if(fstat(parent,&root_stat)||!S_ISDIR(root_stat.st_mode)){
        close(parent);
        return failed(e,VR_TERMINAL_FILE_ERROR,"terminal storage root unavailable");
    }
    char *path=strdup(key);
    if(!path){close(parent);return failed(e,VR_TERMINAL_FILE_ERROR,"terminal storage allocation failed");}
    vr_terminal_file_result status=VR_TERMINAL_FILE_FAILED;
    char *part=path,*slash;
    while((slash=strchr(part,'/'))!=NULL){
        *slash=0;
        int next=open_child(parent,part,O_RDONLY|O_DIRECTORY);
        if(next<0){
            status=errno==ENOENT?VR_TERMINAL_FILE_MISSING:
                failed(e,VR_TERMINAL_FILE_UNSAFE,"terminal storage parent unavailable or unsafe");
            goto done;
        }
        close(parent);parent=next;part=slash+1;
        if(cancel&&atomic_load(cancel)){status=VR_TERMINAL_FILE_CANCELLED;goto done;}
    }
    int leaf=open_child(parent,part,O_PATH);
    if(leaf<0){
        status=errno==ENOENT?VR_TERMINAL_FILE_MISSING:
            failed(e,VR_TERMINAL_FILE_UNSAFE,"terminal storage file unavailable or unsafe");
        goto done;
    }
    struct stat held,named;
    if(fstat(leaf,&held)||!S_ISREG(held.st_mode)||fstatat(parent,part,&named,AT_SYMLINK_NOFOLLOW)||
       !S_ISREG(named.st_mode)||held.st_dev!=named.st_dev||held.st_ino!=named.st_ino){
        close(leaf);status=failed(e,VR_TERMINAL_FILE_UNSAFE,"terminal storage file changed or is not regular");goto done;
    }
    if(cancel&&atomic_load(cancel)){close(leaf);status=VR_TERMINAL_FILE_CANCELLED;goto done;}
    if(unlinkat(parent,part,0)){
        close(leaf);status=failed(e,VR_TERMINAL_FILE_FAILED,"terminal storage file removal failed");goto done;
    }
    if(held.st_nlink==1&&held.st_blocks>0){
        uint64_t blocks=(uint64_t)held.st_blocks;
        *released=blocks>UINT64_MAX/512U?UINT64_MAX:blocks*512U;
    }
    close(leaf);status=VR_TERMINAL_FILE_REMOVED;
done:
    free(path);close(parent);return status;
}

vr_terminal_file_result vr_terminal_remove_file(const char *storage_root,const char *key,
                                                const atomic_bool *cancel,uint64_t *released,vr_error *e){
    if(!released||!e)return VR_TERMINAL_FILE_ERROR;
    *released=0;vr_error_clear(e);
    if(!storage_root||!key||!vr_storage_key_valid(key,strlen(key)))
        return failed(e,VR_TERMINAL_FILE_UNSAFE,"invalid terminal storage key");
    if(cancel&&atomic_load(cancel))return VR_TERMINAL_FILE_CANCELLED;
    char *root=realpath(storage_root,NULL);
    if(!root)return failed(e,VR_TERMINAL_FILE_ERROR,"terminal storage root unavailable");
    int fd=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    free(root);
    if(fd<0)return failed(e,VR_TERMINAL_FILE_ERROR,"terminal storage root unavailable");
    vr_terminal_file_result result=vr_terminal_remove_file_at(fd,key,cancel,released,e);
    close(fd);return result;
}
