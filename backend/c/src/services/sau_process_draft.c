#define _GNU_SOURCE
#include "videoroll/sau_process_draft.h"
#include "sau_process_bridge_internal.h"
#include "sau_native_runtime.h"
#include "videoroll/sau_config_policy.h"
#include "videoroll/crypto.h"
#include "videoroll/config.h"
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <pthread.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <unicode/ustring.h>
#include <yyjson.h>
#define META_MAX (2U*1024U*1024U)
#define STATE_MAX (1024U*1024U)
#define ARG_MAX_LOCAL 131072U
struct sau_paths {
    char root[PATH_MAX],cookies[PATH_MAX],executable[PATH_MAX];
    char path_env[PATH_MAX+64],home_env[PATH_MAX+8],cookies_env[PATH_MAX+20],python_env[PATH_MAX+16];
};
static bool configured_directory(char *out,size_t cap,const char *path){
    if(!path||path[0]!='/'||strlen(path)>=cap)return false;
    for(const char *s=path;*s;){
        while(*s=='/')s++;
        const char *end=strchr(s,'/');size_t n=end?(size_t)(end-s):strlen(s);
        if((n==1U&&s[0]=='.')||(n==2U&&s[0]=='.'&&s[1]=='.'))return false;
        s+=n;
    }
    strcpy(out,path);size_t n=strlen(out);while(n>1U&&out[n-1U]=='/')out[--n]=0;return true;
}
static bool load_paths(struct sau_paths *p,vr_error *e){
    if(!configured_directory(p->root,sizeof(p->root),vr_config_sau_runtime_dir())||
       !configured_directory(p->cookies,sizeof(p->cookies),vr_config_sau_cookies_dir())||
       !vr_config_sau_executable(p->executable,sizeof(p->executable),e)||p->executable[0]!='/')return false;
    int a=snprintf(p->path_env,sizeof(p->path_env),"PATH=%s/.venv/bin:/usr/bin:/bin",p->root);
    int b=snprintf(p->home_env,sizeof(p->home_env),"HOME=%s",p->root);
    int c=snprintf(p->cookies_env,sizeof(p->cookies_env),"SAU_COOKIES_DIR=%s",p->cookies);
    int d=snprintf(p->python_env,sizeof(p->python_env),"PYTHONPATH=%s",p->root);
    return a>0&&(size_t)a<sizeof(p->path_env)&&b>0&&(size_t)b<sizeof(p->home_env)&&c>0&&(size_t)c<sizeof(p->cookies_env)&&d>0&&(size_t)d<sizeof(p->python_env);
}
/* Configuration selects paths, never authority: pin a real private service
 * directory and compare its no-follow descriptor with both lstat and material. */
static bool directory_path_same(const char *path,const struct stat *expected){
    struct passwd pw,*user=NULL;struct group gr,*group=NULL;char pb[16384],gb[16384];
    struct stat before,opened,after;
    if(getpwnam_r("videoroll",&pw,pb,sizeof(pb),&user)||!user||
       getgrnam_r("videoroll",&gr,gb,sizeof(gb),&group)||!group||
       lstat(path,&before)||!S_ISDIR(before.st_mode)||before.st_uid!=pw.pw_uid||before.st_gid!=gr.gr_gid||
       (before.st_mode&07777U)!=0700U)return false;
    int fd=open(path,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(fd<0)return false;
    bool ok=fstat(fd,&opened)==0&&lstat(path,&after)==0;
    const struct stat *rows[]={&opened,&after,expected};
    for(size_t i=0;ok&&i<3U;i++){const struct stat *s=rows[i];
        ok=s&&S_ISDIR(s->st_mode)&&s->st_dev==before.st_dev&&s->st_ino==before.st_ino&&
           s->st_uid==before.st_uid&&s->st_gid==before.st_gid&&s->st_mode==before.st_mode;}
    close(fd);return ok;
}
struct vr_sau_process_draft{
    vr_sau_process_operator op;
    struct sau_paths paths;
    vr_sau_draft_work work;
    char meta_hash[65],name_hash[65],credential_hash[65],started[96],rotation[96];
    char account[65],cookie_name[100],cookie_hash[65],refresh_hash[65],video_path[96],cover_path[96];
    int executable,cwd,cookies,video,cover,cookie;
    struct stat es,ds,cs,vs,ts,ks;
    char *argv[20];size_t argc;
    unsigned timeout;
    bool preflight_attempted,prepared,cookie_created,attempted,terminal,observed,cleanup,uncertain,refresh_attempted,refresh_written;
    pid_t child;
    void *reaper;
    vr_sau_observed_exit result;
};
static bool enabled(void){
#if defined(VR_ENABLE_QUALIFIED_SAU_PROCESS_DRAFT) && VR_ENABLE_QUALIFIED_SAU_PROCESS_DRAFT == 1
    return true;
#else
    return false;
#endif
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool hold(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_CONFLICT,"%s",s);return false;}
static bool private_mount(void){
#ifdef VR_SAU_NATIVE_RUNTIME
    return vr_sau_runtime_current();
#else
    static const char *paths[][2]={{"/proc/self/ns/mnt","/proc/1/ns/mnt"},{"/proc/self/ns/net","/proc/1/ns/net"}};
    for(size_t i=0;i<2;i++){
        char a[128],b[128];ssize_t n=readlink(paths[i][0],a,sizeof(a)),m=readlink(paths[i][1],b,sizeof(b));
        if(n<=0||m<=0||n>=(ssize_t)sizeof(a)||m>=(ssize_t)sizeof(b)||(n==m&&!memcmp(a,b,(size_t)n)))return false;
    }return true;
#endif
}
static bool hash(const void *p,size_t n,char out[65]){
    unsigned char d[32];if(!vr_crypto_sha256(p,n,d))return false;
    for(size_t i=0;i<32;i++)(void)snprintf(out+i*2U,3,"%02x",d[i]);vr_crypto_clear(d,sizeof(d));return true;
}
static bool digest(const char *s){
    if(!s||strlen(s)!=64U)return false;
    for(size_t i=0;i<64U;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;return true;
}
static bool equals_hash(const void *p,size_t n,const char *expected){
    char out[65];return p&&digest(expected)&&hash(p,n,out)&&!strcmp(out,expected);
}
static bool same(const struct stat *a,const struct stat *b,bool regular){
    return a&&b&&a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&a->st_mode==b->st_mode&&(!regular||a->st_nlink==b->st_nlink)&&
       (regular?S_ISREG(a->st_mode)&&S_ISREG(b->st_mode)&&a->st_size==b->st_size&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec:
        S_ISDIR(a->st_mode)&&S_ISDIR(b->st_mode));
}
static bool fd_same(int fd,const struct stat *st,bool regular){
    struct stat a;return fd>=0&&fstat(fd,&a)==0&&same(&a,st,regular);
}
static bool path_same(const char *path,const struct stat *st,bool regular){
    struct stat a;return lstat(path,&a)==0&&same(&a,st,regular);
}
static int dup_owned(int fd,const struct stat *st,bool regular){
    if(!fd_same(fd,st,regular))return -1;int d=fcntl(fd,F_DUPFD_CLOEXEC,32);
    if(d<0)return -1;if(!fd_same(d,st,regular)){close(d);return -1;}return d;
}
static bool platform(const char *s){return s&&(!strcmp(s,"douyin")||!strcmp(s,"xiaohongshu")||!strcmp(s,"kuaishou"));}
static bool bounded(const char *s,size_t cap){return s&&strnlen(s,cap)<cap;}
static const char *text(yyjson_val *v){
    if(!yyjson_is_str(v))return "";const char *s=yyjson_get_str(v);return s&&strlen(s)==yyjson_get_len(v)?s:NULL;
}
static bool span(const char *s,size_t *start,size_t *end){
    if(!bounded(s,ARG_MAX_LOCAL))return false;size_t n=strlen(s);int32_t i=0;size_t first=n,last=n;
    while(i<(int32_t)n){int32_t at=i;UChar32 c;U8_NEXT((const uint8_t*)s,i,(int32_t)n,c);
        if(c<0)return false;if(!u_isUWhiteSpace(c)){if(first==n)first=(size_t)at;last=(size_t)i;}}
    *start=first;*end=last;return true;
}
static char *trimmed(const char *s){
    size_t a,b;if(!span(s,&a,&b))return NULL;return strndup(s+a,b-a);
}
static char *prefix(const char *s,size_t limit){
    if(!bounded(s,ARG_MAX_LOCAL))return NULL;int32_t i=0,n=(int32_t)strlen(s);size_t count=0;
    while(i<n&&count<limit){UChar32 c;U8_NEXT((const uint8_t*)s,i,n,c);if(c<0)return NULL;count++;}
    return strndup(s,(size_t)i);
}
static char *lower(const char *s){
    UErrorCode e=U_ZERO_ERROR;int32_t n=0;u_strFromUTF8(NULL,0,&n,s,-1,&e);
    if(e!=U_BUFFER_OVERFLOW_ERROR&&U_FAILURE(e))return NULL;e=U_ZERO_ERROR;
    UChar *src=malloc((size_t)(n+1)*sizeof(*src));if(!src)return NULL;
    u_strFromUTF8(src,n+1,NULL,s,-1,&e);if(U_FAILURE(e)){free(src);return NULL;}
    e=U_ZERO_ERROR;int32_t m=u_strToLower(NULL,0,src,n,"",&e);
    if(e!=U_BUFFER_OVERFLOW_ERROR&&U_FAILURE(e)){free(src);return NULL;}e=U_ZERO_ERROR;
    UChar *dst=malloc((size_t)(m+1)*sizeof(*dst));if(!dst){free(src);return NULL;}
    u_strToLower(dst,m+1,src,n,"",&e);free(src);if(U_FAILURE(e)){free(dst);return NULL;}
    e=U_ZERO_ERROR;int32_t bytes=0;u_strToUTF8(NULL,0,&bytes,dst,m,&e);
    if(e!=U_BUFFER_OVERFLOW_ERROR&&U_FAILURE(e)){free(dst);return NULL;}e=U_ZERO_ERROR;
    char *out=malloc((size_t)bytes+1U);if(out)u_strToUTF8(out,bytes+1,NULL,dst,m,&e);
    free(dst);if(U_FAILURE(e)){free(out);return NULL;}return out;
}
static bool arg(vr_sau_process_draft *p,const char *s){
    if(!bounded(s,ARG_MAX_LOCAL)||p->argc+1U>=sizeof(p->argv)/sizeof(*p->argv))return false;
    char *v=strdup(s);if(!v)return false;p->argv[p->argc++]=v;p->argv[p->argc]=NULL;return true;
}
static bool tag_list(yyjson_val *a,bool douyin,char **output){
    *output=NULL;if(!yyjson_is_arr(a))return true;
    char *joined=calloc(1,ARG_MAX_LOCAL),*seen[4]={0};size_t used=0,count=0;bool ok=false;
    if(!joined)return false;
    yyjson_val *v;size_t i,n;yyjson_arr_foreach(a,i,n,v){
        if(count>=(douyin?4U:100U))break;if(!yyjson_is_str(v))continue;
        const char *raw=text(v);char *base=trimmed(raw);if(!base)goto done;
        const char *q=base;while(*q=='#')q++;char *tag=trimmed(q);free(base);if(!tag)goto done;
        if(!*tag){free(tag);continue;}
        if(douyin){
            char *key=lower(tag);if(!key){free(tag);goto done;}bool skip=!strcmp(key,"videoroll");
            for(size_t j=0;j<count;j++)if(!strcmp(seen[j],key))skip=true;
            if(skip){free(key);free(tag);continue;}seen[count]=key;
        }
        size_t len=strlen(tag);if(len+1U>ARG_MAX_LOCAL-used-1U){free(tag);goto done;}
        if(count)joined[used++]=',';memcpy(joined+used,tag,len);used+=len;joined[used]=0;free(tag);count++;
    }
    if(count){*output=joined;joined=NULL;}ok=true;
done:for(size_t j=0;j<4U;j++)free(seen[j]);free(joined);return ok;
}
static bool schedule_ok(const char *s){
    if(strlen(s)!=16U||s[4]!='-'||s[7]!='-'||s[10]!=' '||s[13]!=':')return false;
    for(size_t i=0;i<16;i++)if(i!=4&&i!=7&&i!=10&&i!=13&&(s[i]<'0'||s[i]>'9'))return false;
    int y=(s[0]-'0')*1000+(s[1]-'0')*100+(s[2]-'0')*10+s[3]-'0';
    int m=(s[5]-'0')*10+s[6]-'0',d=(s[8]-'0')*10+s[9]-'0',h=(s[11]-'0')*10+s[12]-'0',min=(s[14]-'0')*10+s[15]-'0';
    int days[]={31,28,31,30,31,30,31,31,30,31,30,31};
    if(y<1||m<1||m>12||d<1||h>23||min>59)return false;
    if(m==2&&y%4==0&&(y%100!=0||y%400==0))days[1]=29;return d<=days[m-1];
}
static bool current(vr_sau_process_draft *p,const vr_sau_worker_claim_view *v){
    if(!p||!v||!v->work||!platform(v->work->platform)||!digest(v->metadata_sha256)||!digest(v->account_name_sha256)||!digest(v->stored_credential_sha256))return false;
    const vr_sau_draft_work *w=v->work,*x=&p->work;
    return !strcmp(x->job,w->job)&&!strcmp(x->task,w->task)&&!strcmp(x->event,w->event)&&!strcmp(x->account,w->account)&&
       !strcmp(x->batch,w->batch)&&!strcmp(x->owner,w->owner)&&!strcmp(x->key,w->key)&&!strcmp(x->generation,w->generation)&&
       !strcmp(x->platform,w->platform)&&!strcmp(p->meta_hash,v->metadata_sha256)&&!strcmp(p->name_hash,v->account_name_sha256)&&
       !strcmp(p->credential_hash,v->stored_credential_sha256)&&!strcmp(p->rotation,v->rotated_at?v->rotated_at:"");
}
static bool args(vr_sau_process_draft *p,const char *metadata,size_t n){
    yyjson_doc *d=yyjson_read(metadata,n,0);if(!d)return false;yyjson_val *root=yyjson_doc_get_root(d),*m=yyjson_obj_get(root,"meta");
    const char *cover_key=text(yyjson_obj_get(yyjson_obj_get(root,"cover"),"key")),*video_key=text(yyjson_obj_get(yyjson_obj_get(root,"video"),"key"));
    bool dy=!strcmp(p->work.platform,"douyin"),ok=false;
    char *title=trimmed(text(yyjson_obj_get(m,"title"))),*desc=prefix(text(yyjson_obj_get(m,"desc")),dy?1000U:SIZE_MAX);
    char *tags=NULL,*schedule=trimmed(text(yyjson_obj_get(yyjson_obj_get(root,"platform_options"),"schedule")));
    if(!title||!*title||!desc||!schedule||!cover_key||!video_key||!*video_key||
       (!dy&&*cover_key&&p->cover<0)||!tag_list(yyjson_obj_get(m,"tags"),dy,&tags))goto done;
    if(!arg(p,p->paths.executable)||!arg(p,p->work.platform)||!arg(p,"upload-video")||!arg(p,"--account")||!arg(p,p->account)||
       !arg(p,"--file")||!arg(p,p->video_path)||!arg(p,"--title")||!arg(p,title)||!arg(p,"--desc")||!arg(p,desc))goto done;
    if(tags&&(!arg(p,"--tags")||!arg(p,tags)))goto done;
    if(!dy&&*cover_key&&(!arg(p,"--thumbnail")||!arg(p,p->cover_path)))goto done;
    if(*schedule&&(!schedule_ok(schedule)||!arg(p,"--schedule")||!arg(p,schedule)))goto done;
    /* Dedicated native runtime owns Xvfb :99 for all supported platforms. */
    ok=arg(p,"--headed");
done:free(title);free(desc);free(tags);free(schedule);yyjson_doc_free(d);return ok;
}

static bool state_shape(const unsigned char *bytes,size_t n,bool canonical){
    if(!bytes||!n||n>STATE_MAX)return false;yyjson_doc *d=yyjson_read((const char*)bytes,n,0);if(!d)return false;
    yyjson_val *v=yyjson_doc_get_root(d),*origins=yyjson_obj_get(v,"origins");
    bool ok=yyjson_is_obj(v)&&yyjson_is_arr(yyjson_obj_get(v,"cookies"))&&(yyjson_is_arr(origins)||(!canonical&&!origins));
    yyjson_doc_free(d);return ok;
}
static bool cookie_identity(vr_sau_process_draft *p,struct stat *actual){
    struct stat a,b;
    if(!p->cookie_created||p->cookie<0||!fd_same(p->cookies,&p->cs,false)||fstat(p->cookie,&a)!=0||
       fstatat(p->cookies,p->cookie_name,&b,AT_SYMLINK_NOFOLLOW)!=0||!S_ISREG(a.st_mode)||!S_ISREG(b.st_mode)||
       a.st_dev!=b.st_dev||a.st_ino!=b.st_ino||a.st_uid!=geteuid()||b.st_uid!=geteuid()||
       a.st_mode&0077||b.st_mode&0077||a.st_nlink!=1||b.st_nlink!=1||a.st_dev!=p->ks.st_dev||a.st_ino!=p->ks.st_ino||
       a.st_mode!=p->ks.st_mode||b.st_mode!=p->ks.st_mode||a.st_gid!=p->ks.st_gid||b.st_gid!=p->ks.st_gid)return false;
    if(actual)*actual=a;return true;
}
static bool cookie_cleanup(vr_sau_process_draft *p){
    if(!p->cookie_created)return true;
    if(!cookie_identity(p,NULL)||unlinkat(p->cookies,p->cookie_name,0)!=0||fsync(p->cookies)!=0)return false;
    struct stat a;if(fstatat(p->cookies,p->cookie_name,&a,AT_SYMLINK_NOFOLLOW)==0||errno!=ENOENT)return false;
    p->cookie_created=false;return true;
}
static bool cookie_create(vr_sau_process_draft *p,const unsigned char *bytes,size_t n){
    if(!state_shape(bytes,n,true)||!hash(bytes,n,p->cookie_hash)||!fd_same(p->cookies,&p->cs,false))return false;
    int fd=openat(p->cookies,p->cookie_name,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0)return false;p->cookie=fd;p->cookie_created=true;
    if(fstat(fd,&p->ks)!=0||!cookie_identity(p,NULL))return false;
    size_t wrote=0;while(wrote<n){ssize_t k=write(fd,bytes+wrote,n-wrote);if(k<0&&errno==EINTR)continue;if(k<=0)return false;wrote+=(size_t)k;}
    return fsync(fd)==0&&fsync(p->cookies)==0&&cookie_identity(p,NULL);
}
static bool handles(vr_sau_process_draft *p){
    if(!private_mount()||!path_same(p->paths.executable,&p->es,true)||!directory_path_same(p->paths.root,&p->ds)||
       !directory_path_same(p->paths.cookies,&p->cs)||
       !fd_same(p->executable,&p->es,true)||!fd_same(p->cwd,&p->ds,false)||!fd_same(p->cookies,&p->cs,false)||
       !fd_same(p->video,&p->vs,true)||(p->cover>=0&&!fd_same(p->cover,&p->ts,true)))return false;
    return p->cs.st_uid==geteuid()&&!(p->cs.st_mode&0077)&&cookie_identity(p,NULL);
}
bool vr_sau_process_draft_new(const vr_sau_process_operator *op,vr_sau_process_draft **out,vr_error *e){
    if(!enabled()||!out||*out||!op||!op->prepare||!op->release_material||!op->authorize_started||!op->attach_child||
       !op->prove_cleanup||!op->claim_reaper||!op->check_reaper||!op->release_reaper||!private_mount())
        return hold(e,"SAU process operator not qualified");
    vr_sau_process_draft *p=calloc(1,sizeof(*p));if(!p)return hold(e,"SAU process proof allocation failed");
    if(!load_paths(&p->paths,e)){free(p);return hold(e,"SAU configured paths not qualified");}
    p->op=*op;p->executable=p->cwd=p->cookies=p->video=p->cover=p->cookie=-1;*out=p;return true;
}
bool vr_sau_process_preflight_draft(void *context,const vr_sau_worker_claim_view *v,const atomic_bool *cancel,vr_error *e){
    vr_sau_process_draft *p=context;
    if(!enabled()||!p||p->preflight_attempted||p->prepared||p->cookie_created||p->argc||!v||!v->work||!v->work->account_valid||!platform(v->work->platform)||
       !digest(v->metadata_sha256)||!digest(v->account_name_sha256)||!digest(v->stored_credential_sha256)||
       (v->rotated_at&&!bounded(v->rotated_at,sizeof(p->rotation)))||!private_mount()||!active(cancel))
        return hold(e,"SAU process preflight not qualified");
    p->preflight_attempted=true;
    vr_sau_process_material m={.executable_fd=-1,.cwd_fd=-1,.cookies_fd=-1,.video_fd=-1,.cover_fd=-1};bool ok=false;
    if(!p->op.prepare(p->op.context,v,&m,cancel,e)||!active(cancel))goto done;
    if(!m.metadata_json||!m.metadata_length||m.metadata_length>META_MAX||
       !equals_hash(m.metadata_json,m.metadata_length,v->metadata_sha256)||!bounded(m.raw_account_name,1025U)||
       !equals_hash(m.raw_account_name,strlen(m.raw_account_name),v->account_name_sha256)||
       !vr_sau_account_name(m.raw_account_name,strlen(m.raw_account_name),p->account)||
       !digest(m.stored_credential_sha256)||strcmp(m.stored_credential_sha256,v->stored_credential_sha256)||
       !m.timeout_seconds||m.timeout_seconds>14400U||m.video.st_size<=0||
       (m.cover_fd>=0&&m.cover.st_size<=0)||!path_same(p->paths.executable,&m.executable,true)||
       !directory_path_same(p->paths.root,&m.cwd)||!directory_path_same(p->paths.cookies,&m.cookies)||
       m.cookies.st_uid!=geteuid()||(m.cookies.st_mode&0077)||!state_shape(m.storage_state,m.storage_state_length,true))goto done;
    p->work=*v->work;memcpy(p->meta_hash,v->metadata_sha256,65);memcpy(p->name_hash,v->account_name_sha256,65);
    memcpy(p->credential_hash,v->stored_credential_sha256,65);if(v->rotated_at)memcpy(p->rotation,v->rotated_at,strlen(v->rotated_at)+1U);
    p->timeout=m.timeout_seconds;p->es=m.executable;p->ds=m.cwd;p->cs=m.cookies;p->vs=m.video;p->ts=m.cover;
    p->executable=dup_owned(m.executable_fd,&p->es,true);p->cwd=dup_owned(m.cwd_fd,&p->ds,false);p->cookies=dup_owned(m.cookies_fd,&p->cs,false);
    p->video=dup_owned(m.video_fd,&p->vs,true);if(m.cover_fd>=0)p->cover=dup_owned(m.cover_fd,&p->ts,true);
    if(p->executable<0||p->cwd<0||p->cookies<0||p->video<0||(m.cover_fd>=0&&p->cover<0))goto done;
    int a=snprintf(p->cookie_name,sizeof(p->cookie_name),"%s_%s.json",p->work.platform,p->account);
    int b=snprintf(p->video_path,sizeof(p->video_path),"/proc/%ld/fd/%d",(long)getpid(),p->video);
    int c=snprintf(p->cover_path,sizeof(p->cover_path),"/proc/%ld/fd/%d",(long)getpid(),p->cover);
    if(a<=0||(size_t)a>=sizeof(p->cookie_name)||b<=0||(size_t)b>=sizeof(p->video_path)||c<=0||(size_t)c>=sizeof(p->cover_path)||
       !args(p,m.metadata_json,m.metadata_length)||!active(cancel)||!cookie_create(p,m.storage_state,m.storage_state_length))goto done;
    p->prepared=true;ok=true;
done:
    p->op.release_material(p->op.context,&m);
    if(!ok&&p->cookie_created&&!cookie_cleanup(p))p->uncertain=true;
    return ok?true:hold(e,"SAU descriptor, metadata or credential materialization not qualified");
}
static int64_t monotonic_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static void pause_short(void){struct timespec t={0,20000000L};(void)nanosleep(&t,NULL);}
static void child_failure(int fd){const unsigned char b=1U;(void)write(fd,&b,1U);_exit(127);}
static void child_exec(vr_sau_process_draft *p,int start,int err,int nullfd,pid_t parent){
    struct sigaction reset={0};reset.sa_handler=SIG_DFL;sigemptyset(&reset.sa_mask);
    for(int sig=1;sig<NSIG;sig++)if(sig!=SIGKILL&&sig!=SIGSTOP&&sigaction(sig,&reset,NULL)!=0&&errno!=EINVAL)child_failure(err);
    if(setpgid(0,0)!=0||prctl(PR_SET_PDEATHSIG,SIGKILL)!=0||getppid()!=parent||prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0)!=0||
       fchdir(p->cwd)!=0||dup2(nullfd,STDIN_FILENO)<0||dup2(nullfd,STDOUT_FILENO)<0||dup2(nullfd,STDERR_FILENO)<0)child_failure(err);
    umask(0077);unsigned char go=0;ssize_t n;
    do{n=read(start,&go,1U);}while(n<0&&errno==EINTR);
    if(n!=1||go!=0x5aU||getppid()!=parent)child_failure(err);
    /* Close every inherited nonstandard FD at exec, then preserve only
     * exact executable descriptor for script interpreter execveat. */
#ifdef SYS_close_range
    if(syscall(SYS_close_range,3U,~0U,4U)!=0)child_failure(err); /* CLOSE_RANGE_CLOEXEC */
#else
    child_failure(err);
#endif
    if(fcntl(p->executable,F_SETFD,0)!=0)child_failure(err);
    sigset_t empty;sigemptyset(&empty);if(sigprocmask(SIG_SETMASK,&empty,NULL)!=0)child_failure(err);
    char *const env[]={p->paths.path_env,p->paths.home_env,p->paths.cookies_env,p->paths.python_env,"DISPLAY=:99","LANG=C.UTF-8","PYTHONDONTWRITEBYTECODE=1",NULL};
#ifdef SYS_execveat
    syscall(SYS_execveat,p->executable,"",p->argv,env,AT_EMPTY_PATH);
#endif
    child_failure(err);
}
static bool sole_reaper(vr_sau_process_draft *p,const vr_sau_worker_claim_view *view,vr_error *e){
    struct sigaction a;
    return p->reaper&&private_mount()&&sigaction(SIGCHLD,NULL,&a)==0&&a.sa_handler==SIG_DFL&&!(a.sa_flags&SA_NOCLDWAIT)&&
       p->op.check_reaper(p->op.context,p->reaper,view,e);
}
static bool wait_peek(pid_t child,siginfo_t *out){
    memset(out,0,sizeof(*out));int r;do{r=waitid(P_PID,(id_t)child,out,WEXITED|WNOHANG|WNOWAIT);}while(r<0&&errno==EINTR);
    return r==0;
}
static bool reap_exact(vr_sau_process_draft *p,const vr_sau_worker_claim_view *view,pid_t child,int64_t end,int *status,vr_error *e){
    for(;;){
        if(!sole_reaper(p,view,e))return false;
        pid_t got=waitpid(child,status,WNOHANG);if(got==child)return true;
        if(got<0&&errno!=EINTR)return false;int64_t now=monotonic_ms();if(now<0||now>=end)return false;pause_short();
    }
}
static bool refreshed(vr_sau_process_draft *p,bool *available){
    *available=false;struct stat a;
    /* Replaced inode is not ours to read or delete. Keep evidence. */
    if(!cookie_identity(p,&a)||a.st_size<0)return false;
    if((uint64_t)a.st_size>STATE_MAX)return false; /* retain uncertain original refresh qualification */
    int fd=openat(p->cookies,p->cookie_name,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return false;struct stat b;
    if(fstat(fd,&b)!=0||!same(&a,&b,true)){close(fd);return false;}
    size_t n=(size_t)a.st_size;unsigned char *bytes=malloc(n?n:1U);if(!bytes){close(fd);return false;}
    size_t got=0;while(got<n){ssize_t k=read(fd,bytes+got,n-got);if(k<0&&errno==EINTR)continue;if(k<=0)break;got+=(size_t)k;}
    bool stable=got==n&&fd_same(fd,&a,true)&&cookie_identity(p,NULL);
    if(stable){
        *available=state_shape(bytes,n,false);
#if defined(VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE) && VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE == 1
        if(*available&&!hash(bytes,n,p->refresh_hash))*available=false;
#endif
        if(!*available)stable=false;
    }
    vr_crypto_clear(bytes,n);free(bytes);close(fd);return stable;
}
bool vr_sau_process_launch_draft(vr_sau_process_draft *p,const vr_sau_worker_claim_view *view,
    const char *started,const atomic_bool *cancel,vr_error *e){
    if(!enabled()||!p||!p->prepared||p->attempted||p->uncertain||!current(p,view)||!bounded(started,sizeof(p->started))||!*started)
        return hold(e,"SAU durable start or process proof not qualified");
    /* A committed-marker launch call consumes the one-use proof even if
     * the final ownership/descriptor check fails; never re-arm. */
    p->attempted=true;memcpy(p->started,started,strlen(started)+1U);
    if(!active(cancel)||!handles(p)||!p->op.authorize_started(p->op.context,view,started,cancel,e)||!active(cancel)){
        p->uncertain=true;return hold(e,"SAU final current marker proof held; retain evidence, never re-arm");
    }
    int go[2]={-1,-1},err[2]={-1,-1},nullfd=-1;
    int64_t started_ms=monotonic_ms();
    if(started_ms<0||started_ms>INT64_MAX-(int64_t)p->timeout*1000-10000||
       pipe2(go,O_CLOEXEC)!=0||pipe2(err,O_CLOEXEC|O_NONBLOCK)!=0||
       (nullfd=open("/dev/null",O_RDWR|O_CLOEXEC|O_NOFOLLOW))<0)goto before_spawn;
    struct stat null_info;
    if(fstat(nullfd,&null_info)!=0||!S_ISCHR(null_info.st_mode)||major(null_info.st_rdev)!=1U||minor(null_info.st_rdev)!=3U)goto before_spawn;
    if(!p->op.claim_reaper(p->op.context,view,&p->reaper,e)||!sole_reaper(p,view,e)){
        p->uncertain=true;goto retained;
    }
    sigset_t all,old;sigfillset(&all);
    if(pthread_sigmask(SIG_SETMASK,&all,&old)!=0){p->uncertain=true;goto retained;}
    pid_t parent=getpid(),child=_Fork();
    if(child==0){close(go[1]);close(err[0]);child_exec(p,go[0],err[1],nullfd,parent);}
    bool restored=pthread_sigmask(SIG_SETMASK,&old,NULL)==0;
    if(child<0){if(!restored){p->uncertain=true;goto retained;}goto before_spawn;}
    if(!restored)p->uncertain=true;
    p->child=child;close(go[0]);go[0]=-1;close(err[1]);err[1]=-1;close(nullfd);nullfd=-1;
    bool group=restored&&sole_reaper(p,view,e)&&(setpgid(child,child)==0||getpgid(child)==child)&&getpgid(child)==child;
    bool attached=restored&&group&&sole_reaper(p,view,e)&&p->op.attach_child(p->op.context,child,view,e);
    bool release=attached&&sole_reaper(p,view,e)&&active(cancel)&&handles(p)&&p->op.authorize_started(p->op.context,view,started,cancel,e)&&active(cancel);
    if(release){
        /* Avoid SIGPIPE from a setup-failed child: block and drain only
         * this thread's newly generated pending SIGPIPE. */
        sigset_t sig,old,pending;sigemptyset(&sig);sigaddset(&sig,SIGPIPE);
        if(pthread_sigmask(SIG_BLOCK,&sig,&old)==0){
            bool was_pending=sigpending(&pending)==0&&sigismember(&pending,SIGPIPE)==1;
            unsigned char b=0x5a;ssize_t n;do{n=write(go[1],&b,1U);}while(n<0&&errno==EINTR);
            if(n<0&&errno==EPIPE&&!was_pending){struct timespec zero={0};(void)sigtimedwait(&sig,NULL,&zero);}
            release=n==1;if(pthread_sigmask(SIG_SETMASK,&old,NULL)!=0)p->uncertain=true;
        }else release=false;
    }
    close(go[1]);go[1]=-1;
    int64_t deadline=started_ms+(int64_t)p->timeout*1000;
    bool timeout=false,interrupted=!release,peek_ok=false;siginfo_t info;
    while(release){
        if(!sole_reaper(p,view,e)||!wait_peek(child,&info)){interrupted=true;break;}
        if(info.si_pid==child){peek_ok=true;break;}
        int64_t now=monotonic_ms();if(now<0||!active(cancel)){interrupted=true;break;}
        if(now>=deadline){timeout=true;break;}pause_short();
    }
    /* Never reap before group signal: keep exact child PID reserved even
     * after exit (WNOWAIT). Owned group may be killed only with verified
     * leader and successful containment attach. Otherwise direct child only
     * before exec release; no negative-PID signal on uncertainty. */
    siginfo_t ownership;
    if(!sole_reaper(p,view,e)||!wait_peek(child,&ownership)){p->uncertain=true;goto retained;}
    if(attached&&group&&getpgid(child)==child){
        if(kill(-child,SIGKILL)!=0&&errno!=ESRCH)p->uncertain=true;
    }else if(!release){
        if(ownership.si_pid!=child&&kill(child,SIGKILL)!=0&&errno!=ESRCH)p->uncertain=true;
    }else p->uncertain=true;
    int status=0;int64_t cleanup_start=monotonic_ms();
    if(cleanup_start<0||!sole_reaper(p,view,e)||!reap_exact(p,view,child,cleanup_start+5000,&status,e)){p->uncertain=true;goto retained;}
    p->child=0;
    unsigned char marker=0;ssize_t n;do{n=read(err[0],&marker,1U);}while(n<0&&errno==EINTR);
    close(err[0]);err[0]=-1;
    if(!sole_reaper(p,view,e)||!p->op.prove_cleanup(p->op.context,child,view,e)||p->uncertain||n<0){p->uncertain=true;goto retained;}
    p->op.release_reaper(p->op.context,p->reaper);p->reaper=NULL;
    p->cleanup=true;p->terminal=true;p->result.cleanup_confirmed=true;
    if(n>1||(n==1&&marker!=1U)){p->uncertain=true;goto retained;}
    if(!release||n==1)p->result.kind=VR_SAU_OBS_SPAWN_FAILURE;
    else if(timeout)p->result.kind=VR_SAU_OBS_TIMEOUT;
    else if(interrupted||!peek_ok)p->result.kind=VR_SAU_OBS_INTERRUPTED;
    else if(WIFEXITED(status)){
        p->result.kind=VR_SAU_OBS_EXIT;p->result.exit_code=WEXITSTATUS(status);
        if(!p->result.exit_code&&!refreshed(p,&p->result.refreshed_credential_available)){p->uncertain=true;goto retained;}
    }else if(WIFSIGNALED(status)){p->result.kind=VR_SAU_OBS_SIGNAL;p->result.signal=WTERMSIG(status);}
    else{p->uncertain=true;goto retained;}
    /* Successful refresh remains owned until the exact conditional account
     * update and terminal receipt transaction return a commit proof. */
    if(!p->result.refreshed_credential_available&&!cookie_cleanup(p)){p->uncertain=true;goto retained;}
    return true;
before_spawn:
    if(p->reaper){if(!sole_reaper(p,view,e)){p->uncertain=true;goto retained;}p->op.release_reaper(p->op.context,p->reaper);p->reaper=NULL;}
    /* No child constructed: mark failure after durable start, not retry. */
    p->result=(vr_sau_observed_exit){.kind=VR_SAU_OBS_SPAWN_FAILURE,.cleanup_confirmed=true};
    p->terminal=p->cleanup=true;if(!cookie_cleanup(p))p->uncertain=true;
retained:
    for(size_t i=0;i<2;i++){if(go[i]>=0)close(go[i]);if(err[i]>=0)close(err[i]);}if(nullfd>=0)close(nullfd);
    return p->terminal&&p->cleanup&&!p->uncertain?true:hold(e,"SAU execution or exact cleanup uncertain; retain evidence, never replay");
}
bool vr_sau_process_observer_draft(void *context,const vr_sau_worker_claim_view *view,const char *started,
    vr_sau_observed_exit *out,const atomic_bool *cancel,vr_error *e){
    vr_sau_process_draft *p=context;if(out)memset(out,0,sizeof(*out));
    if(!enabled()||!p||!out||!current(p,view)||!started||strcmp(started,p->started)||!p->attempted||!p->terminal||
       !p->cleanup||p->uncertain||p->observed||!active(cancel))return hold(e,"SAU exact terminal process result not qualified");
    *out=p->result;p->observed=true;return true;
}
bool vr_sau_process_draft_close(vr_sau_process_draft **ref,vr_error *e){
    if(!enabled()||!ref||!*ref)return hold(e,"SAU process proof not qualified");
    vr_sau_process_draft *p=*ref;
    if(p->uncertain||p->reaper||p->child>0||(p->attempted&&!p->cleanup)||p->result.refreshed_credential_available)
        return hold(e,"SAU process/credential evidence retained pending qualified reconciliation");
    if(!cookie_cleanup(p))return hold(e,"SAU exclusive cookie cleanup not confirmed");
    int fds[]={p->executable,p->cwd,p->cookies,p->video,p->cover,p->cookie};
    for(size_t i=0;i<sizeof(fds)/sizeof(*fds);i++)if(fds[i]>=0)close(fds[i]);
    for(size_t i=0;i<p->argc;i++){vr_crypto_clear(p->argv[i],strlen(p->argv[i]));free(p->argv[i]);}
    vr_crypto_clear(p,sizeof(*p));free(p);*ref=NULL;return true;
}

static bool process_refresh_authority(void){return vr_sau_runtime_current();}
typedef struct {vr_sau_refresh_consumer use;void *context;} refresh_sink;
static bool dbplain(void *context,const char *canonical,size_t n,vr_error *e){
    refresh_sink *s=context;static const char prefix[]="dbplain:v1:";
    if(!s->use||!canonical||!n||n>2U*STATE_MAX||memchr(canonical,0,n))return false;
    size_t length=sizeof(prefix)-1U+n;char *out=malloc(length+1U);if(!out)return false;
    memcpy(out,prefix,sizeof(prefix)-1U);memcpy(out+sizeof(prefix)-1U,canonical,n);out[length]=0;
    bool ok=s->use(s->context,out,length,e);vr_crypto_clear(out,length+1U);free(out);return ok;
}
bool vr_sau_process_consume_refresh_draft(vr_sau_process_draft *p,const vr_sau_worker_claim_view *v,const char *started,
    vr_sau_refresh_consumer consumer,void *context,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE) || VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE != 1
    (void)p;(void)v;(void)started;(void)consumer;(void)context;return hold(e,"SAU refreshed registry authority unavailable");
#else
    if(!process_refresh_authority()||!enabled()||!p||!v||!current(p,v)||!started||strcmp(started,p->started)||!consumer||
       !p->attempted||!p->terminal||!p->observed||!p->cleanup||p->uncertain||p->refresh_attempted||
       p->result.kind!=VR_SAU_OBS_EXIT||p->result.exit_code||!p->result.refreshed_credential_available||!digest(p->refresh_hash))
        return hold(e,"SAU refreshed credential ownership not qualified");
    p->refresh_attempted=true;
    struct stat a,b;if(!cookie_identity(p,&a)||a.st_size<=0||(uint64_t)a.st_size>STATE_MAX)return false;
    int fd=openat(p->cookies,p->cookie_name,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);if(fd<0)return false;
    bool ok=false;size_t n=(size_t)a.st_size,got=0;unsigned char *bytes=malloc(n);
    if(!bytes||fstat(fd,&b)!=0||!same(&a,&b,true))goto done;
    while(got<n){ssize_t k=read(fd,bytes+got,n-got);if(k<0&&errno==EINTR)continue;if(k<=0)goto done;got+=(size_t)k;}
    if(!fd_same(fd,&a,true)||!cookie_identity(p,NULL)||!equals_hash(bytes,n,p->refresh_hash))goto done;
    refresh_sink sink={consumer,context};
    ok=vr_sau_canonical_process_consume_private(bytes,n,dbplain,&sink,e);
    if(ok)p->refresh_written=true;
done:
    if(bytes){vr_crypto_clear(bytes,n);free(bytes);}close(fd);return ok?true:hold(e,"SAU refreshed credential file retained for reconciliation");
#endif
}
bool vr_sau_process_refresh_committed_draft(vr_sau_process_draft *p,const vr_sau_worker_claim_view *v,const char *started,
    vr_sau_refresh_commit_proof *ticket,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE) || VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE != 1
    (void)p;(void)v;(void)started;(void)ticket;return hold(e,"SAU refreshed commit authority unavailable");
#else
    if(!process_refresh_authority()||!enabled()||!p||!current(p,v)||!started||strcmp(started,p->started)||
       !p->refresh_attempted||!p->refresh_written||!p->observed||!p->terminal||!p->cleanup||p->uncertain||
       !p->result.refreshed_credential_available||!ticket||!vr_sau_worker_consume_refresh_commit_draft(ticket,v,started,e))
        return hold(e,"SAU refreshed committed proof unavailable");
    char expected[65];bool available=false;memcpy(expected,p->refresh_hash,sizeof(expected));
    if(!refreshed(p,&available)||!available||strcmp(expected,p->refresh_hash)||!cookie_cleanup(p)){
        p->uncertain=true;return hold(e,"SAU credential cleanup uncertain after committed receipt");
    }
    p->result.refreshed_credential_available=false;return true;
#endif
}
