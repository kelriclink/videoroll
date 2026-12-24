#define _GNU_SOURCE
#include "videoroll/whisper_zip_fixture.h"
#include <zip.h>
#include <zlib.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <linux/fs.h>
#include <unistd.h>

/* Conservative fixture caps (not production 20/40GiB and 100k entries). */
#define WIRE_CAP (8U*1024U*1024U)
#define EXPANDED_CAP (32U*1024U*1024U)
#define FILE_CAP 1024U
#define PATH_CAP 1024U
#define DEPTH_CAP 32U
#define STAGE ".vr-extract-stage"
#define DEST "extracted"
static bool stopped(const atomic_bool *flag){return flag&&atomic_load(flag);}
static bool regular(int fd,struct stat *st){
    return !fstat(fd,st)&&S_ISREG(st->st_mode)&&st->st_nlink==1&&st->st_uid==geteuid();
}
static ssize_t read_retry(int fd,void *buf,size_t n){
    ssize_t r;do r=read(fd,buf,n);while(r<0&&errno==EINTR);return r;
}
static bool marker(int root){
    struct stat st;
    if(fstat(root,&st)||!S_ISDIR(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&0777U)!=0700U)return false;
    int fd=openat(root,".vr-whisper-zip-fixture",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return false;
    static const char expected[]="synthetic-only";
    char buf[sizeof(expected)];
    bool okay=regular(fd,&st)&&st.st_size==(off_t)(sizeof(expected)-1U)&&
        read_retry(fd,buf,sizeof(buf))==(ssize_t)(sizeof(expected)-1U)&&
        !memcmp(buf,expected,sizeof(expected)-1U);
    close(fd);return okay;
}
static vr_zip_result snapshot(int root,const atomic_bool *cancelled,unsigned char **data,size_t *n){
    *data=NULL;*n=0;
    int fd=openat(root,"input.zip",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return VR_ZIP_HELD;
    struct stat st;
    if(!regular(fd,&st)||st.st_size<0){close(fd);return VR_ZIP_HELD;}
    if((uint64_t)st.st_size>WIRE_CAP){close(fd);return VR_ZIP_LIMIT;}
    size_t length=(size_t)st.st_size;
    if(!length){close(fd);return VR_ZIP_INVALID;}
    unsigned char *buf=malloc(length);if(!buf){close(fd);return VR_ZIP_IO;}
    size_t read_at=0;
    while(read_at<length&&!stopped(cancelled)){
        ssize_t got=read_retry(fd,buf+read_at,length-read_at);
        if(got<=0)break;
        read_at+=(size_t)got;
    }
    unsigned char extra=0;ssize_t tail=read_at==length?read_retry(fd,&extra,1U):-1;
    close(fd);
    if(stopped(cancelled)){free(buf);return VR_ZIP_CANCELLED;}
    if(read_at!=length||tail!=0){free(buf);return VR_ZIP_HELD;}
    *data=buf;*n=length;return VR_ZIP_OK;
}
/* Rust normalizes backslash before validating components. libzip 1.11.3
 * replaces raw NUL bytes in filenames with spaces; hold whitespace and
 * non-ASCII conservatively. This C-string view is not a general raw-name
 * proof for Unicode extra fields, hence fixture-only and no activation.
 */
static bool path_for(const char *name,bool *directory,char out[PATH_CAP+1U]){
    if(!name)return false;
    size_t n=strnlen(name,PATH_CAP+1U);if(!n||n>PATH_CAP)return false;
    for(size_t i=0;i<n;++i){
        unsigned char c=(unsigned char)name[i];
        if(c=='\\')c='/';
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.'||c=='/'))return false;
        out[i]=(char)c;
    }
    /* zip 2.x Rust is_dir treats both trailing separators as directory. */
    *directory=out[n-1U]=='/';
    if(*directory)while(n&&out[n-1U]=='/')--n;
    out[n]=0;
    if(!n)return false;
    const char *p=out;unsigned depth=0;
    for(;;){
        const char *slash=strchr(p,'/');size_t span=slash?(size_t)(slash-p):strlen(p);
        if(!span||span>255U||++depth>DEPTH_CAP||(span==1U&&p[0]=='.')||
            (span==2U&&p[0]=='.'&&p[1]=='.'))return false;
        if(!slash)break;
        p=slash+1;
    }
    return true;
}
typedef struct {char path[PATH_CAP+1U];bool directory;uint64_t bytes;uint32_t crc;} entry;
static vr_zip_result inspect(zip_t *zip,zip_uint64_t i,entry *e){
    const char *raw=zip_get_name(zip,i,ZIP_FL_ENC_RAW),*strict=zip_get_name(zip,i,ZIP_FL_ENC_STRICT);
    if(!raw||!strict||strcmp(raw,strict)||!path_for(raw,&e->directory,e->path))return VR_ZIP_INVALID;
    zip_uint8_t os;zip_uint32_t attr;
    if(zip_file_get_external_attributes(zip,i,0,&os,&attr))return VR_ZIP_INVALID;
    if(os==ZIP_OPSYS_UNIX){
        mode_t kind=(mode_t)(attr>>16)&S_IFMT;
        if(kind&&kind!=S_IFREG&&kind!=S_IFDIR)return VR_ZIP_INVALID; /* no symlink/special */
        if(kind==S_IFDIR&&!e->directory)return VR_ZIP_HELD;
        if(kind==S_IFREG&&e->directory)return VR_ZIP_HELD;
    }
    zip_stat_t st;zip_stat_init(&st);
    const zip_uint64_t required=ZIP_STAT_SIZE|ZIP_STAT_CRC|ZIP_STAT_ENCRYPTION_METHOD;
    if(zip_stat_index(zip,i,0,&st)||(st.valid&required)!=required||st.encryption_method!=ZIP_EM_NONE)
        return VR_ZIP_INVALID;
    e->bytes=st.size;e->crc=st.crc;
    if(e->directory&&e->bytes)return VR_ZIP_HELD;
    return VR_ZIP_OK;
}
static int open_dir(int parent,const char *name){
    if(mkdirat(parent,name,0700)&&errno!=EEXIST)return -1;
    return openat(parent,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
}
static bool write_all(int fd,const unsigned char *data,size_t n){
    size_t at=0;
    while(at<n){
        ssize_t sent=write(fd,data+at,n-at);
        if(sent<0&&errno==EINTR)continue;
        if(sent<=0)return false;
        at+=(size_t)sent;
    }
    return true;
}
static vr_zip_result member(zip_t *zip,zip_uint64_t i,int stage,entry *e,
    const atomic_bool *cancelled,uint64_t *total){
    int parent=fcntl(stage,F_DUPFD_CLOEXEC,0);if(parent<0)return VR_ZIP_IO;
    char path[PATH_CAP+1U];memcpy(path,e->path,strlen(e->path)+1U);
    char *p=path,*slash;
    while((slash=strchr(p,'/'))!=NULL){
        *slash=0;int child=open_dir(parent,p);close(parent);
        if(child<0)return VR_ZIP_IO;
        parent=child;p=slash+1;
    }
    if(e->directory){
        int fd=open_dir(parent,p);close(parent);if(fd<0)return VR_ZIP_IO;close(fd);return VR_ZIP_OK;
    }
    /* A normalized duplicate regular member overwrites only inside our
     * private newly-created stage, matching original's ordered extract. */
    int fd=openat(parent,p,O_WRONLY|O_CREAT|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC,0600);
    close(parent);
    if(fd<0)return VR_ZIP_IO;
    struct stat st;
    if(!regular(fd,&st)||ftruncate(fd,0)){close(fd);return VR_ZIP_IO;}
    zip_file_t *in=zip_fopen_index(zip,i,0);
    if(!in){close(fd);return VR_ZIP_INVALID;}
    unsigned char buf[32768];uint64_t copied=0;uLong crc=crc32(0L,Z_NULL,0);
    vr_zip_result result=VR_ZIP_OK;
    for(;;){
        if(stopped(cancelled)){result=VR_ZIP_CANCELLED;break;}
        zip_int64_t got=zip_fread(in,buf,sizeof(buf));
        if(got<0){result=VR_ZIP_INVALID;break;}
        if(!got)break;
        uint64_t bytes=(uint64_t)got;
        if(bytes>EXPANDED_CAP-*total){result=VR_ZIP_LIMIT;break;}
        if(bytes>e->bytes-copied){result=VR_ZIP_INVALID;break;}
        if(!write_all(fd,buf,(size_t)got)){result=VR_ZIP_IO;break;}
        copied+=bytes;*total+=bytes;crc=crc32(crc,buf,(uInt)got);
    }
    if(zip_fclose(in)&&result==VR_ZIP_OK)result=VR_ZIP_INVALID;
    if(result==VR_ZIP_OK&&(copied!=e->bytes||(uint32_t)crc!=e->crc))result=VR_ZIP_INVALID;
    if(result==VR_ZIP_OK&&fsync(fd))result=VR_ZIP_IO;
    if(close(fd)&&result==VR_ZIP_OK)result=VR_ZIP_IO;
    return result;
}
static bool tree_walk(int root,unsigned depth,bool erase,uint64_t *bytes){
    if(depth>DEPTH_CAP)return false;
    int fd=openat(root,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(fd<0)return false;
    DIR *dir=fdopendir(fd);if(!dir){close(fd);return false;}
    bool okay=true;
    for(;;){
        errno=0;struct dirent *row=readdir(dir);
        if(!row){if(errno)okay=false;break;}
        if(!strcmp(row->d_name,".")||!strcmp(row->d_name,".."))continue;
        struct stat st;
        if(fstatat(root,row->d_name,&st,AT_SYMLINK_NOFOLLOW)){okay=false;break;}
        if(S_ISDIR(st.st_mode)){
            int child=openat(root,row->d_name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
            if(child<0){okay=false;break;}
            bool sub=tree_walk(child,depth+1U,erase,bytes);close(child);
            if(!sub||(erase&&unlinkat(root,row->d_name,AT_REMOVEDIR))){okay=false;break;}
        }else if(S_ISREG(st.st_mode)&&st.st_nlink==1&&st.st_uid==geteuid()){
            if(erase){if(unlinkat(root,row->d_name,0)){okay=false;break;}}
            else{
                if(st.st_size<0||(uint64_t)st.st_size>EXPANDED_CAP-*bytes){okay=false;break;}
                *bytes+=(uint64_t)st.st_size;
            }
        }else{okay=false;break;}
    }
    closedir(dir);return okay;
}
vr_zip_result vr_whisper_zip_fixture_extract(int root,const atomic_bool *cancelled,uint64_t *size){
    if(!size)return VR_ZIP_HELD;
    *size=0;
    if(!marker(root))return VR_ZIP_HELD;
    if(stopped(cancelled))return VR_ZIP_CANCELLED;
    struct stat st;
    if(!fstatat(root,DEST,&st,AT_SYMLINK_NOFOLLOW))return VR_ZIP_EXISTS;
    if(errno!=ENOENT)return VR_ZIP_IO;
    unsigned char *data;size_t length;
    vr_zip_result result=snapshot(root,cancelled,&data,&length);
    if(result!=VR_ZIP_OK)return result;
    zip_error_t error;zip_error_init(&error);
    zip_source_t *source=zip_source_buffer_create(data,length,0,&error);
    if(!source){zip_error_fini(&error);free(data);return VR_ZIP_INVALID;}
    zip_t *zip=zip_open_from_source(source,ZIP_RDONLY|ZIP_CHECKCONS,&error);
    zip_error_fini(&error);
    if(!zip){zip_source_free(source);free(data);return VR_ZIP_INVALID;}
    zip_int64_t count=zip_get_num_entries(zip,0);
    if(count<0){zip_discard(zip);free(data);return VR_ZIP_INVALID;}
    if((uint64_t)count>FILE_CAP){zip_discard(zip);free(data);return VR_ZIP_LIMIT;}
    entry *entries=calloc((size_t)(count?count:1),sizeof(*entries));
    if(!entries){zip_discard(zip);free(data);return VR_ZIP_IO;}
    uint64_t expected=0;
    for(zip_uint64_t i=0;i<(zip_uint64_t)count;++i){
        if(stopped(cancelled)){result=VR_ZIP_CANCELLED;break;}
        result=inspect(zip,i,&entries[i]);if(result!=VR_ZIP_OK)break;
        if(entries[i].bytes>EXPANDED_CAP-expected){result=VR_ZIP_LIMIT;break;}
        expected+=entries[i].bytes;
    }
    /* No stage until all entry names/types/declared sizes pass. */
    int stage=-1;
    if(result==VR_ZIP_OK&&stopped(cancelled))result=VR_ZIP_CANCELLED;
    if(result==VR_ZIP_OK){
        if(mkdirat(root,STAGE,0700))result=errno==EEXIST?VR_ZIP_HELD:VR_ZIP_IO;
        else if((stage=openat(root,STAGE,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC))<0)result=VR_ZIP_IO;
    }
    uint64_t total=0;
    for(zip_uint64_t i=0;result==VR_ZIP_OK&&i<(zip_uint64_t)count;++i)
        result=member(zip,i,stage,&entries[i],cancelled,&total);
    free(entries);zip_discard(zip);free(data);
    if(result==VR_ZIP_OK&&stopped(cancelled))result=VR_ZIP_CANCELLED;
    uint64_t logical=0;
    if(result==VR_ZIP_OK&&!tree_walk(stage,0,false,&logical))result=VR_ZIP_IO;
    if(result==VR_ZIP_OK&&stopped(cancelled))result=VR_ZIP_CANCELLED;
    if(result==VR_ZIP_OK){
        struct stat owned,at;
        if(fstat(stage,&owned)||fstatat(root,STAGE,&at,AT_SYMLINK_NOFOLLOW)||
            owned.st_ino!=at.st_ino||owned.st_dev!=at.st_dev)result=VR_ZIP_IO;
        /* Linux no-replace only; never silently fall back to rename(). */
        else if(syscall(SYS_renameat2,root,STAGE,root,DEST,RENAME_NOREPLACE))
            result=errno==EEXIST?VR_ZIP_EXISTS:VR_ZIP_IO;
        else *size=logical;
    }
    if(stage>=0){
        if(result!=VR_ZIP_OK){
            uint64_t ignored=0;
            struct stat owned,at;
            if(fstat(stage,&owned)||fstatat(root,STAGE,&at,AT_SYMLINK_NOFOLLOW)||
                owned.st_ino!=at.st_ino||owned.st_dev!=at.st_dev||
                !tree_walk(stage,0,true,&ignored)||unlinkat(root,STAGE,AT_REMOVEDIR))result=VR_ZIP_IO;
        }
        close(stage);
    }
    return result;
}
