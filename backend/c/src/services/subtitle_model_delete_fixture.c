#define _GNU_SOURCE
#include "videoroll/subtitle_model_delete_fixture.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Never fall back to unanchored resolution if kernel cannot prove it. */
static int guarded(int parent,const char *name,uint64_t flags,bool symlink){
#ifdef SYS_openat2
    struct open_how how={.flags=flags,.resolve=RESOLVE_BENEATH|RESOLVE_NO_XDEV|RESOLVE_NO_MAGICLINKS|
        (symlink?0U:RESOLVE_NO_SYMLINKS)};
    return (int)syscall(SYS_openat2,parent,name,&how,sizeof(how));
#else
    (void)parent;(void)name;(void)flags;(void)symlink;errno=ENOSYS;return -1;
#endif
}
static bool fixture(int root){
    struct stat st;
    if(fstat(root,&st)||!S_ISDIR(st.st_mode)||(st.st_mode&0777U)!=0700U||st.st_uid!=geteuid())return false;
    int fd=guarded(root,".vr-model-delete-fixture",O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC,false);
    if(fd<0)return false;
    static const char marker[]="synthetic-only";
    char bytes[sizeof(marker)];
    bool okay=!fstat(fd,&st)&&S_ISREG(st.st_mode)&&st.st_nlink==1&&st.st_uid==geteuid()&&
        st.st_size==(off_t)(sizeof(marker)-1U);
    if(okay){
        ssize_t n;do n=read(fd,bytes,sizeof(bytes));while(n<0&&errno==EINTR);
        okay=n==(ssize_t)(sizeof(marker)-1U)&&!memcmp(bytes,marker,sizeof(marker)-1U);
    }
    close(fd);return okay;
}
static bool alnum_ascii(unsigned char c){
    return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');
}
static bool name_valid(const char *name){
    if(!name)return false;
    size_t n=strnlen(name,65U);
    if(!n||n>64U||!alnum_ascii((unsigned char)name[0]))return false;
    for(size_t i=1;i<n;++i){
        unsigned char c=(unsigned char)name[i];
        if(!alnum_ascii(c)&&c!='.'&&c!='_'&&c!='-')return false;
    }
    return true;
}
static const char *root_name(vr_model_delete_fixture_root root){
    switch(root){
    case VR_DELETE_ROOT_MODELS:return "models";
    case VR_DELETE_ROOT_MISSING:return "missing-root";
    case VR_DELETE_ROOT_FILE:return "file-root";
    case VR_DELETE_ROOT_ALIAS:return "alias-root";
    case VR_DELETE_ROOT_DANGLING:return "dangling-root";
    case VR_DELETE_ROOT_ABSOLUTE:return "absolute-root";
    case VR_DELETE_ROOT_ESCAPE:return "escape-root";
    case VR_DELETE_ROOT_LOOP:return "loop-root";
    default:return NULL;
    }
}
static bool same_directory(const struct stat *a,const struct stat *b){
    return S_ISDIR(a->st_mode)&&S_ISDIR(b->st_mode)&&a->st_dev==b->st_dev&&a->st_ino==b->st_ino;
}
vr_model_delete_fixture_result vr_model_delete_fixture_inspect(int fixture_fd,
    vr_model_delete_fixture_root which,bool embedding,const char *name){
    const char *root=root_name(which);
    /* The live UTF-8 trim/gate is already separately qualified; this
     * component only accepts validated canonical ASCII names. */
    if(!root||!name_valid(name)||!fixture(fixture_fd))return VR_DELETE_HELD;
    int fd=guarded(fixture_fd,root,O_PATH|O_DIRECTORY|O_CLOEXEC,true);
    if(fd<0){
        int reason=errno;
        /* Rust Whisper canonicalizes root first; embedding's candidate
         * metadata returns NotFound even when the root is absent. */
        if(reason==ENOENT)return embedding?VR_DELETE_ABSENT_OK:VR_DELETE_IO;
        if(reason==ENOTDIR||reason==EACCES||reason==EPERM)return VR_DELETE_IO;
        /* Absolute/escaping symlinks, loops, mount crossings and kernel
         * unsupported are held, not reinterpreted as absent. */
        return VR_DELETE_HELD;
    }
    struct stat metadata;
    if(fstatat(fd,name,&metadata,AT_SYMLINK_NOFOLLOW)){
        int reason=errno;close(fd);
        if(reason==ENOENT)return embedding?VR_DELETE_ABSENT_OK:VR_DELETE_NOT_FOUND;
        return VR_DELETE_IO;
    }
    if(!S_ISDIR(metadata.st_mode)){close(fd);return VR_DELETE_INVALID;}
    /* Pinned direct child of the bounded root, no symbolic link/mount
     * traversal. Compare before/after inode identity; held snapshots
     * are not permission to delete later and never inspect descendants. */
    int child=guarded(fd,name,O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC,false);
    if(child<0){close(fd);return VR_DELETE_HELD;}
    struct stat pinned,current;
    bool okay=!fstat(child,&pinned)&&!fstatat(fd,name,&current,AT_SYMLINK_NOFOLLOW)&&
        same_directory(&metadata,&pinned)&&same_directory(&pinned,&current);
    close(child);close(fd);
    return okay?VR_DELETE_WOULD_REMOVE:VR_DELETE_HELD;
}
