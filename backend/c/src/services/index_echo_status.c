#define _GNU_SOURCE
#include "videoroll/index_echo_status.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/config.h"
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define STATE_LIMIT 4096U
#define HEALTH_LIMIT (256U * 1024U)
static const char rev2[]="b06ca93bc5643fbf98b6d4cd3e63e67cf403eeea";
static const char rev9[]="71baf9657268d85049409c857c4a977196ec8bfd";
static bool stopped(const atomic_bool *flag){return flag && atomic_load(flag);}
static int64_t mono_ms(void){struct timespec t;return clock_gettime(CLOCK_MONOTONIC,&t)==0?t.tv_sec*1000LL+t.tv_nsec/1000000LL:-1;}
static const char *absolute_env(const char *key){const char *s=getenv(key);return s&&s[0]=='/'?s:NULL;}
static bool exists(const char *path){struct stat s;return path&&stat(path,&s)==0;}

/* Rust trim uses Unicode whitespace. A bounded UTF-8 string is required. */
static bool trim(char *text,size_t len) {
    if (len>INT32_MAX || memchr(text,0,len)) return false;
    int32_t first=-1,last=0,i=0;
    while (i<(int32_t)len) {
        int32_t start=i;
        UChar32 cp; U8_NEXT((const uint8_t*)text,i,(int32_t)len,cp);
        if (cp<0) return false;
        if (!u_isUWhiteSpace(cp)) { if (first<0) first=start; last=i; }
    }
    if (first<0) { text[0]=0; return true; }
    memmove(text,text+first,(size_t)(last-first)); text[last-first]=0; return true;
}
static char *revision(void) {
    const char *runtime=absolute_env("VIDEOROLL_V2_INDEX_ECHO_RUNTIME");
    if (!runtime) return strdup("");
    char *path=NULL;
    if (asprintf(&path,"%s/model-selection",runtime)<0) return NULL;
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NONBLOCK);
    int err=errno; free(path);
    if (fd<0) {
        if (err!=ENOENT) return strdup("");
        const char *env=getenv("VIDEOROLL_V2_INDEX_ECHO_MODEL_REVISION");
        /* Reject non-UTF8 or oversized environment data; don't report bogus revision. */
        if (!env || strlen(env)>STATE_LIMIT) return strdup("");
        char *copy=strdup(env);
        char *checked=strdup(env);
        bool okay=copy && checked && trim(checked,strlen(checked));
        free(checked);
        if (okay) return copy;
        free(copy); return strdup("");
    }
    char buf[STATE_LIMIT+1U];
    size_t n=0; struct stat st;
    bool okay=fstat(fd,&st)==0 && S_ISREG(st.st_mode) && st.st_size>=0 && (uint64_t)st.st_size<=STATE_LIMIT;
    while(okay&&n<sizeof(buf)) {
        ssize_t r=read(fd,buf+n,sizeof(buf)-n);
        if(r<0&&errno==EINTR)continue;
        if(r<0){okay=false;break;}
        if(!r)break;
        n+=(size_t)r;
    }
    close(fd);
    if(!okay||n>STATE_LIMIT||!trim(buf,n))return strdup("");
    return strdup(strcmp(buf,"2B")==0?rev2:strcmp(buf,"9B")==0?rev9:"");
}
static bool installed(const char *rev) {
    char *checked=strdup(rev);
    bool good=checked&&trim(checked,strlen(checked))&&*checked;
    free(checked);
    return good &&
        exists(absolute_env("VIDEOROLL_V2_INDEX_ECHO_PYTHON")) &&
        exists(absolute_env("VIDEOROLL_V2_INDEX_ECHO_SCRIPT")) &&
        exists(absolute_env("VIDEOROLL_V2_INDEX_ECHO_UPSTREAM")) &&
        absolute_env("VIDEOROLL_V2_INDEX_ECHO_RUNTIME");
}

/* Fixed argv, no shell, no service start/stop. New child process group;
 * close inherited FDs. Drain stdout with monotonic deadline and bounded
 * output, kill/reap only this child/group on timeout or disconnect. */
extern char **environ;
static char *unit_show(char *const argv[],int64_t timeout,size_t output_limit,bool c_locale,const atomic_bool *flag) {
    if (stopped(flag) || output_limit>128U*1024U) return strdup("unknown");
    int pipefd[2];
    if (pipe2(pipefd,O_CLOEXEC)!=0) return strdup("unknown");
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    int rc=posix_spawn_file_actions_init(&actions);
    bool actions_ok=rc==0, attr_ok=false;
    if (!rc) rc=posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0);
    if (!rc) rc=posix_spawn_file_actions_adddup2(&actions,pipefd[1],STDOUT_FILENO);
    if (!rc) rc=posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,"/dev/null",O_WRONLY,0);
    if (!rc) rc=posix_spawn_file_actions_addclosefrom_np(&actions,3);
    if (!rc) { rc=posix_spawnattr_init(&attr); attr_ok=rc==0; }
    if (!rc) rc=posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP);
    if (!rc) rc=posix_spawnattr_setpgroup(&attr,0);
    pid_t pid=-1;
    char **child_env=NULL;
    if (!rc&&c_locale) {
        size_t count=0;
        while(environ[count])++count;
        child_env=calloc(count+2U,sizeof(*child_env));
        if(!child_env)rc=ENOMEM;
        else {
            size_t next=0;
            for(size_t i=0;i<count;++i)
                if(strncmp(environ[i],"LC_ALL=",7U))child_env[next++]=environ[i];
            child_env[next++]="LC_ALL=C";
            child_env[next]=NULL;
        }
    }
    if (!rc) rc=posix_spawn(&pid,argv[0],&actions,&attr,argv,child_env?child_env:environ);
    free(child_env);
    if (attr_ok) posix_spawnattr_destroy(&attr);
    if (actions_ok) posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);
    if (rc) { close(pipefd[0]); return strdup("unknown"); }
    int flags=fcntl(pipefd[0],F_GETFL);
    bool okay=flags>=0&&fcntl(pipefd[0],F_SETFL,flags|O_NONBLOCK)==0;
    bool eof=false,reaped=false;
    int status=0; char buf[128U*1024U+1U]; size_t n=0;
    int64_t start=mono_ms(), deadline=start+timeout;
    while (okay&&!stopped(flag)&&start>=0&&mono_ms()<deadline) {
        if (!eof) {
            ssize_t got=read(pipefd[0],buf+n,output_limit+1U-n);
            if (got>0) { n+=(size_t)got; if (n>output_limit) {okay=false;break;} }
            else if (got==0)eof=true;
            else if (errno!=EAGAIN&&errno!=EINTR){okay=false;break;}
        }
        /* Retain child PID until stdout EOF so the process group can be
         * safely canceled even if descendants retained its stdout pipe. */
        if(eof&&!reaped) {
            pid_t result=waitpid(pid,&status,WNOHANG);
            if(result==pid)reaped=true;
            else if(result<0&&errno!=EINTR){
                if(errno==ECHILD)reaped=true; /* cannot safely signal a reaped PID */
                okay=false;break;
            }
        }
        if(eof&&reaped)break;
        struct pollfd p={.fd=pipefd[0],.events=POLLIN};
        (void)poll(eof?NULL:&p,eof?0U:1U,20);
    }
    close(pipefd[0]);
    if(!reaped) {
        (void)kill(-pid,SIGKILL);
        while(waitpid(pid,&status,0)<0&&errno==EINTR){}
    }
    if(!okay||!eof||!reaped||!WIFEXITED(status)||WEXITSTATUS(status)!=0||!trim(buf,n))
        return strdup("unknown");
    return strdup(buf);
}

static char *service_state(const atomic_bool *flag) {
    const char *unit=vr_config_index_echo_service_unit();
    char *const argv[]={(char *)vr_config_systemctl_path(),"show",(char *)unit,"--property=ActiveState","--value",NULL};
    return unit_show(argv,3000,STATE_LIMIT,false,flag);
}

char *vr_worker_unit_state(bool alternate,const atomic_bool *flag) {
    const char *unit=getenv(alternate?"WORKER_ALTERNATE_SERVICE_UNIT":"WORKER_SERVICE_UNIT");
    if(!unit||!*unit)unit=alternate?"videoroll-rust@worker.service":"videoroll-rust-worker.service";
    char *const argv[]={(char *)vr_config_systemctl_path(),"show",(char *)unit,
        "-p","LoadState","-p","ActiveState",NULL};
    return unit_show(argv,2000,128U*1024U,true,flag);
}

typedef struct { char *data; size_t len; const atomic_bool *flag; } reply;
static size_t receive(char *bytes,size_t size,size_t nmemb,void *arg) {
    reply *r=arg;
    if (nmemb && size>SIZE_MAX/nmemb) return 0;
    size_t n=size*nmemb;
    if (stopped(r->flag)||n>HEALTH_LIMIT-r->len)return 0;
    memcpy(r->data+r->len,bytes,n);r->len+=n;return n;
}
static int progress(void *arg,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d) {
    (void)a;(void)b;(void)c;(void)d;return stopped(arg)?1:0;
}
/* Origin must be loopback HTTP with no credentials/path/query/fragment.
 * Use libcurl URL parser and replace path with the sole allowed healthz
 * resource. No proxy (local service), redirects or retry. */
static CURLU *health_url(void) {
    const char *base=getenv("VIDEOROLL_V2_INDEX_ECHO_URL");
    if(!base)base="http://127.0.0.1:8094";
    CURLU *u=curl_url(); if(!u)return NULL;
    char *scheme=NULL,*host=NULL,*path=NULL,*user=NULL,*pass=NULL,*query=NULL,*fragment=NULL;
    bool okay=curl_url_set(u,CURLUPART_URL,base,0)==CURLUE_OK&&
        curl_url_get(u,CURLUPART_SCHEME,&scheme,0)==CURLUE_OK&&
        curl_url_get(u,CURLUPART_HOST,&host,0)==CURLUE_OK&&
        curl_url_get(u,CURLUPART_PATH,&path,0)==CURLUE_OK;
    if(okay) {
        (void)curl_url_get(u,CURLUPART_USER,&user,CURLU_GET_EMPTY);
        (void)curl_url_get(u,CURLUPART_PASSWORD,&pass,CURLU_GET_EMPTY);
        (void)curl_url_get(u,CURLUPART_QUERY,&query,CURLU_GET_EMPTY);
        (void)curl_url_get(u,CURLUPART_FRAGMENT,&fragment,CURLU_GET_EMPTY);
        okay=!strcmp(scheme,"http")&&!strcmp(host,"127.0.0.1")&&!strcmp(path,"/")&&
            (!user||!*user)&&!pass&&!query&&!fragment&&curl_url_set(u,CURLUPART_PATH,"/healthz",0)==CURLUE_OK;
    }
    curl_free(scheme);curl_free(host);curl_free(path);curl_free(user);curl_free(pass);curl_free(query);curl_free(fragment);
    if(!okay){curl_url_cleanup(u);return NULL;}return u;
}
static vr_json_document *health(const atomic_bool *flag) {
    vr_error error; vr_json_document *raw=NULL,*doc=NULL;
    if(stopped(flag)||!vr_curl_runtime_init(&error))return NULL;
    CURLU *url=health_url(); if(!url)return NULL;
    CURL *client=curl_easy_init();
    reply r={.data=malloc(HEALTH_LIMIT),.flag=flag};
    char *canonical=NULL;size_t length=0;long status=0;
    if(!client||!r.data)goto done;
    if(curl_easy_setopt(client,CURLOPT_CURLU,url)!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_PROTOCOLS_STR,"http")!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_FOLLOWLOCATION,0L)!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_PROXY,"")!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_NOSIGNAL,1L)!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_TIMEOUT_MS,3000L)!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_CONNECTTIMEOUT_MS,3000L)!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_WRITEFUNCTION,receive)!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_WRITEDATA,&r)!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_NOPROGRESS,0L)!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_XFERINFOFUNCTION,progress)!=CURLE_OK||
       curl_easy_setopt(client,CURLOPT_XFERINFODATA,flag)!=CURLE_OK||
       curl_easy_perform(client)!=CURLE_OK||
       curl_easy_getinfo(client,CURLINFO_RESPONSE_CODE,&status)!=CURLE_OK||status>=400L||
       !vr_json_parse(r.data,r.len,HEALTH_LIMIT,&raw,&error)||
       !vr_json_write_canonical(raw,HEALTH_LIMIT*4U,&canonical,&length,&error)||
       !vr_json_parse(canonical,length,HEALTH_LIMIT*4U,&doc,&error))goto done;
    bool ok=false;const char *model=NULL;size_t n=0;
    vr_json_value langs=vr_json_object_get_value(doc,vr_json_root_value(doc),"langs");
    bool zh=false;
    if(vr_json_value_is_array(doc,langs))for(size_t i=0;i<vr_json_value_size(doc,langs);++i) {
        const char *text=NULL;size_t len=0;
        if(vr_json_value_is_string(doc,vr_json_array_get_value(doc,langs,i),&text,&len)&&len==2U&&!memcmp(text,"zh",2)) {zh=true;break;}
    }
    char *rev=revision();
    if(!(rev&&*rev&&vr_json_object_bool(doc,"ok",&ok)&&ok&&vr_json_object_string(doc,"model_revision",&model,&n)&&strlen(rev)==n&&!memcmp(rev,model,n)&&zh)) {
        vr_json_document_free(doc);doc=NULL;
    }
    free(rev);
done:
    vr_json_document_free(raw);free(canonical);free(r.data);
    if(client)curl_easy_cleanup(client);
    curl_url_cleanup(url);
    return doc;
}
static bool scalar(vr_db_pool *db,const atomic_bool *flag,const char *sql,char **value,vr_error *error) {
    vr_db_transaction *tx=NULL;vr_db_result *result=NULL;bool okay=false;
    *value=NULL;
    if(stopped(flag)||!vr_db_transaction_begin(db,&tx,error)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&result,error))goto done;
    vr_db_result_free(result);result=NULL;
    if(stopped(flag)||!vr_db_transaction_query(tx,sql,0,NULL,&result,error)||
       vr_db_result_rows(result)!=1U)goto done;
    const char *raw=vr_db_result_value(result,0,0,NULL);
    if(!raw)goto done;
    *value=strdup(raw);okay=*value&&!stopped(flag);
done:
    vr_db_result_free(result);if(tx)vr_db_transaction_rollback(tx);
    if(!okay){free(*value);*value=NULL;}
    return okay;
}
static bool gate(vr_db_pool *db,const atomic_bool *flag,bool *enabled,vr_error *error) {
    char *value=NULL;
    if(!scalar(db,flag,"SELECT COALESCE((SELECT value_json->'state' IS DISTINCT FROM '\"paused\"'::jsonb FROM app_settings WHERE key='dubbing.index_echo.control'),true)",&value,error))return false;
    *enabled=!strcmp(value,"t");free(value);return true;
}
static bool running_count(vr_db_pool *db,const atomic_bool *flag,int64_t *running,vr_error *error) {
    char *count=NULL;
    static const char sql[]="SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.stage='dubbing' AND "
        "(j.state='awaiting' OR (j.state IN ('running','processing') AND j.lease_until>now()) OR "
        "(w.state IN ('running','paused') AND w.generation=j.generation AND j.state IN ('running','processing')))";
    if(!scalar(db,flag,sql,&count,error))return false;
    char *end=NULL;errno=0;long long n=strtoll(count,&end,10);
    bool okay=!errno&&end!=count&&!*end&&n>=0;
    free(count);if(okay)*running=n;return okay;
}
bool vr_index_echo_status(vr_db_pool *db,const atomic_bool *flag,vr_json_document **output,vr_error *error) {
    *output=NULL;bool enabled=false;int64_t running=0;
    char *rev=revision(),*service=NULL;vr_json_document *h=NULL,*out=NULL;
    bool okay=false;
    if(!rev)goto done;
    bool ready=installed(rev);
    if(!gate(db,flag,&enabled,error))goto done;
    service=service_state(flag);if(!service||stopped(flag))goto done;
    if(ready&&!strcmp(service,"active"))h=health(flag);
    bool healthy=enabled&&h;
    if(!running_count(db,flag,&running,error))goto done;
    free(rev);rev=revision();if(!rev)goto done;
    if(stopped(flag)||!vr_json_parse("{}",2,2,&out,error))goto done;
#define B(k,v) vr_json_object_set_bool(out,k,v,error)
#define S(k,v) vr_json_object_set_string(out,k,v,strlen(v),error)
#define N(k,v) vr_json_object_set_i64(out,k,v,error)
    if(!(S("engine","index-echo:s2st")&&B("installed",ready)&&B("enabled",enabled)&&
         B("accepting_jobs",healthy)&&N("active_jobs",running)&&B("busy",running>0)&&
         S("mode","external_service")&&B("resident",h!=NULL)&&
         (h?B("gpu_loaded",true):(!strcmp(service,"inactive")||!strcmp(service,"failed"))?
          B("gpu_loaded",false):vr_json_object_set_null(out,"gpu_loaded",error))&&
         S("service_state",service)&&S("model",!strcmp(rev,rev9)?"9B":!strcmp(rev,rev2)?"2B":"未知")&&
         S("model_revision",rev)&&N("running_jobs",running)&&
         S("message",!enabled?"配音服务已暂停，新配音任务等待启动":healthy?
          "Index-Echo S2ST 推理服务在线":"Index-Echo S2ST 正在加载或尚未就绪")))goto done;
#undef B
#undef S
#undef N
    static const struct {const char *dest,*source;} fields[]={
        {"gpu_reserved_bytes","reserved_bytes"},{"gpu_allocated_bytes","allocated_bytes"},
        {"gpu_peak_bytes","peak_allocated_bytes"},{"translator_dtype","translator_dtype"},
        {"cold_start_seconds","cold_start_seconds"},{"last_request_seconds","last_request_seconds"},
        {"successful_requests","successful_requests"},{"failed_requests","failed_requests"}};
    for(size_t i=0;i<sizeof(fields)/sizeof(fields[0]);++i){
        vr_json_value v=h?vr_json_object_get_value(h,vr_json_root_value(h),fields[i].source):NULL;
        if(!(v?vr_json_object_copy_value(out,fields[i].dest,h,v,error):vr_json_object_set_null(out,fields[i].dest,error)))goto done;
    }
    *output=out;out=NULL;okay=true;
done:
    free(rev);free(service);vr_json_document_free(h);vr_json_document_free(out);
    return okay;
}
