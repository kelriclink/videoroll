/* Private B193 observe-only source. Not bound to yd_operator and no
 * authority producer. No process creation, signal, unlink or GPU call. */
#include "videoroll/crypto.h"
#include <linux/magic.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/statfs.h>
#include <sys/un.h>

#define YD_PID_FILE "voxcpm-resident.pid"
#define YD_LAUNCH_FILE "voxcpm-resident.launch.json"
#define YD_SOCKET_FILE "voxcpm-resident.sock"
#define YD_PROC_CAP 4096U
#define YD_ARG_CAP (3U*PATH_MAX+32U)
#define YD_ENV_CAP (128U*1024U)
#define YD_PING_CAP 8192U

/* Future owner must mint only while B102 producer/control/start fences
 * held and retain the exact B151-style atomic launch pidfd plus file
 * receipts. Neither old numeric PID nor external bool is authority.
 * No constructor or setter in this tree. */
typedef struct {
    int runtime_fd,control_fd,start_fd,python_fd,bridge_fd,pidfd;
    pid_t pid;uint64_t start_ticks,log_start;uid_t uid;gid_t gid;
    yd_provider launch_provider;
    const char *runtime,*python,*bridge,*vox,*moss,*codec;
    struct stat pid_stamp,launch_stamp;
} yd_observe_scope;
static yd_observe_scope yd_observe_marker={.runtime_fd=-1,.control_fd=-1,.start_fd=-1,.python_fd=-1,.bridge_fd=-1,.pidfd=-1};

static bool obs_active(const atomic_bool *cancel,int64_t end){
    int64_t now=ms_now();return cancel&&!atomic_load(cancel)&&now>=0&&now<end;
}
static bool obs_decimal(const char *s,size_t n,uint64_t *out){
    if(!n)return false;uint64_t value=0;
    for(size_t i=0;i<n;++i){
        if(s[i]<'0'||s[i]>'9'||value>(UINT64_MAX-(uint64_t)(s[i]-'0'))/10U)return false;
        value=value*10U+(uint64_t)(s[i]-'0');
    }
    *out=value;return true;
}
static bool obs_absent(int dir,const char *name){
    struct stat st;return fstatat(dir,name,&st,AT_SYMLINK_NOFOLLOW)!=0&&errno==ENOENT;
}
static bool obs_path_equal(const char *a,const char *b){return a&&b&&!strcmp(a,b);}
static bool obs_scope(const yd_observe_scope *s,int dir,const yd_paths *p){
    struct stat a,b;
    if(s!=&yd_observe_marker||!p||s->runtime_fd<0||s->control_fd<0||s->start_fd<0||
       s->uid!=geteuid()||s->gid!=getegid()||
       !obs_path_equal(p->runtime,s->runtime)||!obs_path_equal(p->python,s->python)||
       !obs_path_equal(p->bridge,s->bridge)||!obs_path_equal(p->vox,s->vox)||
       !obs_path_equal(p->moss,s->moss)||!obs_path_equal(p->codec,s->codec)||
       fstat(dir,&a)||fstat(s->runtime_fd,&b)||!secure_meta(&a,true)||a.st_dev!=b.st_dev||a.st_ino!=b.st_ino||
       !same_runtime(p->runtime,dir)||!yd_named_lock(dir,s->control_fd,YD_LOCK)||!yd_named_lock(dir,s->start_fd,YD_START_LOCK))return false;
    /* Named-lock metadata is not itself proof of flock/producer ownership;
     * that is why this private unminted scope remains mandatory. */
    return true;
}
static bool obs_read_fd(int fd,char *buffer,size_t cap,size_t *length,const atomic_bool *cancel,int64_t end){
    *length=0;
    while(*length<cap&&obs_active(cancel,end)){
        ssize_t n=read(fd,buffer+*length,cap-*length);
        if(n<0&&errno==EINTR)continue;
        if(n<0)return false;
        if(!n)return obs_active(cancel,end);
        *length+=(size_t)n;
    }
    /* Exact bounded read needs EOF, not a truncated prefix. */
    if(*length!=cap||!obs_active(cancel,end))return false;
    char extra;ssize_t n;
    do{n=read(fd,&extra,1U);}while(n<0&&errno==EINTR&&obs_active(cancel,end));
    return n==0&&obs_active(cancel,end);
}
static bool obs_proc_read(int proc,const char *name,char *buf,size_t cap,size_t *n,const atomic_bool *cancel,int64_t end){
    int fd=openat(proc,name,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return false;struct stat st;
    bool ok=fstat(fd,&st)==0&&S_ISREG(st.st_mode)&&obs_read_fd(fd,buf,cap,n,cancel,end);
    if(close(fd)!=0)ok=false; /* Linux close consumes fd even on uncertainty; no retry. */
    return ok;
}
static bool obs_named_stamp(int dir,const char *name,const struct stat *expected){
    struct stat now;return fstatat(dir,name,&now,AT_SYMLINK_NOFOLLOW)==0&&secure_meta(&now,false)&&
        now.st_nlink==1&&yd_same_stamp(&now,expected);
}
/* Pin before reopening: no opening an untrusted FIFO/device/symlink. */
static bool obs_receipt(int procroot,int dir,const char *name,const struct stat *expected,char *raw,size_t cap,size_t *n,
    const atomic_bool *cancel,int64_t end){
    int pin=openat(dir,name,O_PATH|O_NOFOLLOW|O_CLOEXEC),fd=-1;struct stat a,b;bool ok=false;
    if(pin<0)return false;
    if(fstat(pin,&a)||!secure_meta(&a,false)||a.st_nlink!=1||a.st_size<0||(uint64_t)a.st_size>cap||
       !yd_same_stamp(&a,expected)||!obs_named_stamp(dir,name,expected))goto done;
    char rel[64];int length=snprintf(rel,sizeof(rel),"self/fd/%d",pin);
    if(length<=0||(size_t)length>=sizeof(rel))goto done;
    fd=openat(procroot,rel,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if(fd<0||fstat(fd,&b)||!yd_same_stamp(&a,&b)||!obs_read_fd(fd,raw,cap,n,cancel,end)||
       *n!=(size_t)a.st_size||fstat(fd,&b)||!yd_same_stamp(&a,&b)||!obs_named_stamp(dir,name,expected))goto done;
    ok=true;
done:
    if(fd>=0&&close(fd)!=0)ok=false;
    if(close(pin)!=0)ok=false;return ok;
}
static bool obs_file_receipts(int procroot,int dir,const yd_observe_scope *s,const atomic_bool *cancel,int64_t end){
    char pid[64],launch[YD_PROC_CAP];size_t pn=0,ln=0;uint64_t value=0;
    if(!obs_receipt(procroot,dir,YD_PID_FILE,&s->pid_stamp,pid,sizeof(pid),&pn,cancel,end)||
       !obs_receipt(procroot,dir,YD_LAUNCH_FILE,&s->launch_stamp,launch,sizeof(launch),&ln,cancel,end))return false;
    size_t left=0,right=pn;
    while(left<right&&(pid[left]==' '||pid[left]=='\t'||pid[left]=='\r'||pid[left]=='\n'))++left;
    while(right>left&&(pid[right-1]==' '||pid[right-1]=='\t'||pid[right-1]=='\r'||pid[right-1]=='\n'))--right;
    if(!obs_decimal(pid+left,right-left,&value)||value!=(uint64_t)s->pid)return false;
    yyjson_doc *d=yyjson_read(launch,ln,0);if(!d)return false;
    yyjson_val *root=yyjson_doc_get_root(d),*k,*v;size_t i,n;unsigned p=0,l=0;bool ok=yyjson_is_obj(root);
    yyjson_obj_foreach(root,i,n,k,v){
        if(yyjson_equals_str(k,"pid")){++p;ok=ok&&yyjson_is_uint(v)&&yyjson_get_uint(v)==(uint64_t)s->pid;}
        else if(yyjson_equals_str(k,"log_start")){++l;ok=ok&&yyjson_is_uint(v)&&yyjson_get_uint(v)==s->log_start;}
    }
    yyjson_doc_free(d);return ok&&p==1U&&l==1U;
}
static bool obs_line_id(const char *data,size_t length,const char *key,uint64_t expected,unsigned fields){
    size_t pos=0,count=0,kn=strlen(key);bool ok=true;
    while(pos<length){
        size_t end=pos;while(end<length&&data[end]!='\n')++end;
        if(end-pos>=kn&&!memcmp(data+pos,key,kn)){
            ++count;size_t i=pos+kn;
            for(unsigned field=0;field<fields;++field){
                while(i<end&&(data[i]==' '||data[i]=='\t'))++i;
                size_t start=i;while(i<end&&data[i]>='0'&&data[i]<='9')++i;
                uint64_t v=0;if(!obs_decimal(data+start,i-start,&v)||v!=expected){ok=false;break;}
                if(i<end&&data[i]!=' '&&data[i]!='\t'){ok=false;break;}
            }
            while(i<end&&(data[i]==' '||data[i]=='\t'))++i;
            if(i!=end)ok=false;
        }
        pos=end<length?end+1:end;
    }
    return ok&&count==1U;
}
static bool obs_pidfd(int procroot,int fd,pid_t expected,const atomic_bool *cancel,int64_t end){
    if(fd<0||!obs_active(cancel,end))return false;
    int flags=fcntl(fd,F_GETFD);if(flags<0||!(flags&FD_CLOEXEC))return false;
    char rel[64],link[64],info[YD_PROC_CAP];size_t n=0;
    (void)snprintf(rel,sizeof(rel),"self/fd/%d",fd);
    ssize_t k=readlinkat(procroot,rel,link,sizeof(link));
    if(k!=(ssize_t)(sizeof("anon_inode:[pidfd]")-1U)||memcmp(link,"anon_inode:[pidfd]",(size_t)k))return false;
    (void)snprintf(rel,sizeof(rel),"self/fdinfo/%d",fd);
    if(!obs_proc_read(procroot,rel,info,sizeof(info),&n,cancel,end)||!obs_line_id(info,n,"Pid:",(uint64_t)expected,1U))return false;
    struct pollfd p={.fd=fd,.events=POLLIN};int rc=poll(&p,1,0);
    return rc==0&&obs_active(cancel,end);
}
static bool obs_stat(int proc,const yd_observe_scope *s,const atomic_bool *cancel,int64_t end){
    char raw[YD_PROC_CAP];size_t n=0;
    if(!obs_proc_read(proc,"stat",raw,sizeof(raw),&n,cancel,end))return false;
    size_t head=0;while(head<n&&raw[head]>='0'&&raw[head]<='9')++head;
    uint64_t pid=0;if(!obs_decimal(raw,head,&pid)||pid!=(uint64_t)s->pid||head+2U>=n||raw[head]!=' '||raw[head+1]!='(')return false;
    size_t last=n;while(last>head&&raw[last-1]!=')')--last;
    if(last+3U>=n||raw[last]!=' '||raw[last+2]!=' '||raw[last+1]=='Z'||raw[last+1]=='X'||raw[last+1]=='x')return false;
    size_t pos=last+3U;uint64_t pgrp=0,sid=0,ticks=0;
    for(unsigned field=4U;field<=22U;++field){
        size_t start=pos;while(pos<n&&raw[pos]!=' '&&raw[pos]!='\n')++pos;
        if(pos==start)return false;
        if(field==5U&&!obs_decimal(raw+start,pos-start,&pgrp))return false;
        if(field==6U&&!obs_decimal(raw+start,pos-start,&sid))return false;
        if(field==22U&&!obs_decimal(raw+start,pos-start,&ticks))return false;
        if(pos<n&&raw[pos]==' ')++pos;else if(field<22U)return false;
    }
    return pgrp==(uint64_t)s->pid&&sid==(uint64_t)s->pid&&ticks>0&&ticks==s->start_ticks;
}
static bool obs_ns(int procroot,int proc,const char *kind){
    char self[64],other[32];struct stat a,b;
    (void)snprintf(self,sizeof(self),"self/ns/%s",kind);(void)snprintf(other,sizeof(other),"ns/%s",kind);
    return fstatat(procroot,self,&a,0)==0&&fstatat(proc,other,&b,0)==0&&a.st_dev==b.st_dev&&a.st_ino==b.st_ino;
}
static bool obs_pinned_path(const char *path,int fd,bool executable){
    struct stat a,b;
    return fd>=0&&trusted_entry(path,false,executable)&&fstat(fd,&a)==0&&lstat(path,&b)==0&&
        secure_meta(&a,false)&&yd_same_stamp(&a,&b);
}
static bool obs_program(int proc,const yd_observe_scope *s){
    if(!obs_pinned_path(s->python,s->python_fd,true)||!obs_pinned_path(s->bridge,s->bridge_fd,false))return false;
    int fd=openat(proc,"exe",O_PATH|O_CLOEXEC);if(fd<0)return false;
    struct stat a,b;bool ok=fstat(fd,&a)==0&&fstat(s->python_fd,&b)==0&&yd_same_stamp(&a,&b);
    if(close(fd)!=0)ok=false;return ok;
}
static bool obs_argv(int proc,const yd_observe_scope *s,const atomic_bool *cancel,int64_t end){
    char buf[YD_ARG_CAP];size_t n=0;if(!obs_proc_read(proc,"cmdline",buf,sizeof(buf),&n,cancel,end))return false;
    const char *expected[]={s->python,s->bridge,"--serve"};size_t pos=0;
    for(size_t i=0;i<3U;++i){
        size_t len=strlen(expected[i]);if(pos>=n||len>=n-pos||memcmp(buf+pos,expected[i],len)||buf[pos+len])return false;
        pos+=len+1U;
    }
    return pos==n;
}
static bool obs_environ(int proc,const yd_observe_scope *s,const atomic_bool *cancel,int64_t end){
    /* Linux exposes initial environ as one record. Read bounded privately,
     * compare only original required keys and wipe; never return/log bytes. */
    char *buf=malloc(YD_ENV_CAP);size_t n=0;bool ok=false;if(!buf)return false;
    if(!obs_proc_read(proc,"environ",buf,YD_ENV_CAP,&n,cancel,end)||!n||buf[n-1]!=0)goto done;
    const char *keys[]={"VIDEOROLL_YOUDUB_RUNTIME=","VIDEOROLL_RESIDENT_TTS_PROVIDER=","VIDEOROLL_YOUDUB_STATUS_PROTOCOL=",
        "VOXCPM_OPTIMIZE=","VOXCPM_MODEL_DIR=","MOSS_TTS_MODEL_DIR=","MOSS_TTS_CODEC_DIR="};
    const char *values[]={s->runtime,s->launch_provider==YD_MOSS?"moss-tts":"voxcpm2","2","false",s->vox,s->moss,s->codec};
    unsigned seen=0;size_t pos=0;
    while(pos<n&&obs_active(cancel,end)){
        const char *last=memchr(buf+pos,0,n-pos);if(!last)goto done;
        size_t len=(size_t)(last-(buf+pos));
        for(size_t i=0;i<7U;++i){
            size_t kn=strlen(keys[i]),vn=strlen(values[i]);
            if(len>=kn&&!memcmp(buf+pos,keys[i],kn)){
                if((seen&(1U<<i))||len-kn!=vn||memcmp(buf+pos+kn,values[i],vn))goto done;
                seen|=1U<<i;break;
            }
        }
        pos+=len+1U;
    }
    ok=pos==n&&seen==127U&&obs_active(cancel,end);
done:
    vr_crypto_clear(buf,YD_ENV_CAP);free(buf);return ok;
}
static bool obs_identity(int procroot,int proc,int pidfd,const yd_observe_scope *s,const atomic_bool *cancel,int64_t end){
    struct stat st;struct statfs fs;char status[YD_PROC_CAP];size_t n=0;
    return obs_pidfd(procroot,pidfd,s->pid,cancel,end)&&fstat(proc,&st)==0&&S_ISDIR(st.st_mode)&&st.st_uid==s->uid&&
        fstatfs(proc,&fs)==0&&fs.f_type==PROC_SUPER_MAGIC&&obs_stat(proc,s,cancel,end)&&
        obs_ns(procroot,proc,"pid")&&obs_ns(procroot,proc,"mnt")&&obs_ns(procroot,proc,"net")&&
        obs_proc_read(proc,"status",status,sizeof(status),&n,cancel,end)&&
        obs_line_id(status,n,"Uid:",(uint64_t)s->uid,4U)&&obs_line_id(status,n,"Gid:",(uint64_t)s->gid,4U)&&
        obs_program(proc,s)&&obs_argv(proc,s,cancel,end)&&obs_environ(proc,s,cancel,end)&&
        obs_stat(proc,s,cancel,end)&&obs_pidfd(procroot,pidfd,s->pid,cancel,end);
}
static bool obs_wait(int fd,short events,const atomic_bool *cancel,int64_t end){
    while(obs_active(cancel,end)){
        int64_t now=ms_now();if(now<0||now>=end)return false;
        int64_t remaining=end-now;int timeout=remaining>50?50:(int)remaining;
        struct pollfd p={.fd=fd,.events=events};int k=poll(&p,1,timeout);
        if(k<0&&errno==EINTR)continue;
        if(k<0||(k>0&&(p.revents&(POLLERR|POLLNVAL))))return false;
        if(k>0&&(p.revents&events))return obs_active(cancel,end);
        if(k>0&&(p.revents&POLLHUP))return false;
    }
    return false;
}
static bool obs_socket_stamp(int dir,const yd_observe_scope *s,struct stat *st){
    return fstatat(dir,YD_SOCKET_FILE,st,AT_SYMLINK_NOFOLLOW)==0&&S_ISSOCK(st->st_mode)&&
        st->st_uid==s->uid&&st->st_gid==s->gid&&st->st_nlink==1&&!(st->st_mode&0022U);
}
static bool obs_socket_same(int dir,const yd_observe_scope *s,const struct stat *before){
    struct stat now;return obs_socket_stamp(dir,s,&now)&&yd_same_stamp(&now,before);
}
static bool obs_peer(int fd,const yd_observe_scope *s){
    struct ucred peer={0};socklen_t n=sizeof(peer);
    return getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&peer,&n)==0&&n==sizeof(peer)&&peer.pid==s->pid&&peer.uid==s->uid&&peer.gid==s->gid;
}
static yyjson_val *obs_one(yyjson_val *obj,const char *name){
    if(!yyjson_is_obj(obj))return NULL;
    yyjson_val *k,*v,*found=NULL;size_t i,n;yyjson_obj_foreach(obj,i,n,k,v)
        if(yyjson_equals_str(k,name)){if(found)return NULL;found=v;}
    return found;
}
static bool obs_ping_value(const char *buf,size_t n,const yd_observe_scope *s,yd_state *state,yd_provider *provider){
    yyjson_doc *d=yyjson_read(buf,n,0);if(!d)return false;
    yyjson_val *root=yyjson_doc_get_root(d),*result=obs_one(root,"result"),*p=obs_one(result,"provider"),
        *loaded=obs_one(result,"gpu_loaded"),*idle=obs_one(result,"idle_released"),*pid=obs_one(result,"pid");
    bool ok=yyjson_is_true(obs_one(root,"ok"))&&yyjson_is_uint(pid)&&yyjson_get_uint(pid)==(uint64_t)s->pid&&
        yyjson_is_bool(loaded)&&yyjson_is_bool(idle)&&yyjson_is_str(p)&&yyjson_get_bool(loaded)!=yyjson_get_bool(idle);
    if(ok){
        if(yyjson_equals_str(p,"voxcpm2"))*provider=YD_VOX;
        else if(yyjson_equals_str(p,"moss-tts"))*provider=YD_MOSS;
        else ok=false;
        if(ok&&yyjson_is_true(idle)&&*provider!=YD_MOSS)ok=false;
        if(ok)*state=yyjson_is_true(loaded)?YD_READY:YD_IDLE_RELEASED;
    }
    yyjson_doc_free(d);return ok;
}
/* Exact Rust ping command. No arbitrary frame, run, release or control.
 * Retained owner identity and Unix peer must be validated BEFORE sending. */
static bool obs_ping(int dir,int procroot,int proc,int pidfd,const yd_observe_scope *s,const struct stat *stamp,
    const atomic_bool *cancel,int64_t end,yd_state *state,yd_provider *provider){
    int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);if(fd<0)return false;
    struct sockaddr_un addr={.sun_family=AF_UNIX};bool ok=false;
    int n=snprintf(addr.sun_path,sizeof(addr.sun_path),"/proc/self/fd/%d/%s",dir,YD_SOCKET_FILE);
    if(n<=0||(size_t)n>=sizeof(addr.sun_path)||!obs_active(cancel,end)||!obs_socket_same(dir,s,stamp))goto done;
    int rc=connect(fd,(struct sockaddr*)&addr,(socklen_t)(offsetof(struct sockaddr_un,sun_path)+(size_t)n+1U));
    if(rc!=0){
        if(errno!=EINPROGRESS||!obs_wait(fd,POLLOUT,cancel,end))goto done;
        int error=0;socklen_t size=sizeof(error);
        if(getsockopt(fd,SOL_SOCKET,SO_ERROR,&error,&size)||size!=sizeof(error)||error)goto done;
    }
    if(!obs_peer(fd,s)||!obs_socket_same(dir,s,stamp)||!obs_pidfd(procroot,pidfd,s->pid,cancel,end)||
       !obs_stat(proc,s,cancel,end)||!same_runtime(s->runtime,dir))goto done;
    static const char ping[]="{\"command\":\"ping\"}\n";size_t sent=0;
    while(sent<sizeof(ping)-1U&&obs_wait(fd,POLLOUT,cancel,end)){
        ssize_t k=send(fd,ping+sent,sizeof(ping)-1U-sent,MSG_NOSIGNAL);
        if(k<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;if(k<=0)goto done;sent+=(size_t)k;
    }
    if(sent!=sizeof(ping)-1U)goto done;
    char reply[YD_PING_CAP];size_t used=0;
    while(used<sizeof(reply)&&obs_wait(fd,POLLIN,cancel,end)){
        ssize_t k=recv(fd,reply+used,sizeof(reply)-used,0);
        if(k<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;if(k<=0)goto done;
        const char *line=memchr(reply+used,'\n',(size_t)k);used+=(size_t)k;
        if(line){if(line!=reply+used-1U)goto done;ok=obs_ping_value(reply,used-1U,s,state,provider);break;}
    }
    ok=ok&&obs_peer(fd,s)&&obs_socket_same(dir,s,stamp)&&obs_identity(procroot,proc,pidfd,s,cancel,end);
done:
    if(close(fd)!=0)ok=false;return ok;
}
/* 400ms bounded observation, conservative absence only under proven
 * owner scope and no PID/launch/socket artifacts. Warming requires live
 * exact retained PID identity plus absent socket; busy/malformed/stale/
 * unowned response is uncertain, never interpreted as stopped. */
static bool yd_observe_owned(const yd_observe_scope *s,int dir,const yd_paths *p,yd_resident *out,const atomic_bool *cancel){
    /* Fresh exact B102 yd_clear sentinel; never overwrite prior ownership
     * or absence evidence even if that prior result has no descriptor. */
    if(!out||out->state!=YD_UNCERTAIN||out->pidfd!=-1||out->pid!=0||out->start_ticks!=0U||
       out->provider!=YD_VOX||!obs_scope(s,dir,p))return false;
    int64_t now=ms_now();if(now<0||now>INT64_MAX-400||!cancel||atomic_load(cancel))return false;
    int64_t end=now+400;
    if(s->pid==0){
        if(s->pidfd>=0||s->start_ticks||!obs_absent(dir,YD_PID_FILE)||!obs_absent(dir,YD_LAUNCH_FILE)||
           !obs_absent(dir,YD_SOCKET_FILE)||!obs_scope(s,dir,p)||!obs_active(cancel,end)||
           !obs_absent(dir,YD_PID_FILE)||!obs_absent(dir,YD_LAUNCH_FILE)||!obs_absent(dir,YD_SOCKET_FILE))return false;
        *out=(yd_resident){.state=YD_ABSENT,.pidfd=-1};return true;
    }
    if(s->pid<2||!s->start_ticks||s->pidfd<0||(s->launch_provider!=YD_VOX&&s->launch_provider!=YD_MOSS))return false;
    int procroot=open("/proc",O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC),proc=-1,pidfd=-1;struct statfs fs;
    bool ok=false;yd_state state=YD_UNCERTAIN;yd_provider provider=s->launch_provider;
    if(procroot<0||fstatfs(procroot,&fs)||fs.f_type!=PROC_SUPER_MAGIC)goto done;
    if(!obs_pidfd(procroot,s->pidfd,s->pid,cancel,end)||!obs_file_receipts(procroot,dir,s,cancel,end))goto done;
    pidfd=fcntl(s->pidfd,F_DUPFD_CLOEXEC,3);if(pidfd<0)goto done;
    char name[32];(void)snprintf(name,sizeof(name),"%ld",(long)s->pid);
    proc=openat(procroot,name,O_PATH|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(proc<0||!obs_identity(procroot,proc,pidfd,s,cancel,end))goto done;
    struct stat stamp;
    if(obs_absent(dir,YD_SOCKET_FILE)){
        state=YD_WARMING;ok=obs_absent(dir,YD_SOCKET_FILE);
    }else if(obs_socket_stamp(dir,s,&stamp)){
        ok=obs_ping(dir,procroot,proc,pidfd,s,&stamp,cancel,end,&state,&provider);
    }
    ok=ok&&obs_scope(s,dir,p)&&obs_file_receipts(procroot,dir,s,cancel,end)&&
        obs_identity(procroot,proc,pidfd,s,cancel,end)&&
        (state==YD_WARMING?obs_absent(dir,YD_SOCKET_FILE):obs_socket_same(dir,s,&stamp));
done:
    /* Close every observation descriptor independently. Do not retry
     * Linux close (fd may already be consumed/reused). Only after exact
     * cleanup success may the fresh output receive the retained duplicate.
     * Original producer-owned pidfd never touched; uncertainty stays held. */
    if(proc>=0&&close(proc)!=0)ok=false;
    if(procroot>=0&&close(procroot)!=0)ok=false;
    if(ok){*out=(yd_resident){.state=state,.provider=provider,.pid=s->pid,.start_ticks=s->start_ticks,.pidfd=pidfd};pidfd=-1;}
    if(pidfd>=0&&close(pidfd)!=0)ok=false;
    return ok;
}
