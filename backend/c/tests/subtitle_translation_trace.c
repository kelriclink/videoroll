#define _POSIX_C_SOURCE 200809L
#include "subtitle_worker_translate.h"
#include "subtitle_translation_trace.h"
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const vr_native_subtitle_lease lease={
    .task_id="00000000-0000-4000-8000-000000000001",.workflow_id="00000000-0000-4000-8000-000000000002",
    .job_id="00000000-0000-4000-8000-000000000003",.lease_token="00000000-0000-4000-8000-000000000004"};

/* Test the real worker's request and curl decoder; the fixture controls the lease. */
bool __wrap_vr_subtitle_check(vr_subtitle_execution *s,bool force,vr_error *e){(void)s;(void)force;(void)e;return true;}
bool __wrap_vr_subtitle_guard(void *s,vr_error *e){(void)s;(void)e;return true;}

static void sql(vr_db_pool *db,const char *query,const char *expected){
    vr_db_result *r=NULL;vr_error e={0};
    if(!vr_db_query_params(db,query,0,NULL,&r,&e)){fprintf(stderr,"%s: %s\n",query,e.message);abort();}
    if(expected){
        const char *value=vr_db_result_value(r,0,0,NULL);
        if(!value||strcmp(value,expected)){fprintf(stderr,"%s: expected %s, got %s\n",query,expected,value?value:"NULL");abort();}
    }
    vr_db_result_free(r);
}
static void wait_deltas(vr_db_pool *db,const char *expected){
    for(unsigned i=0;i<400;i++){
        vr_db_result *r=NULL;vr_error e={0};
        assert(vr_db_query_params(db,"SELECT count(*) FROM translation_agent_events WHERE action='translation_thinking.delta'",0,NULL,&r,&e));
        bool ready=!strcmp(vr_db_result_value(r,0,0,NULL),expected);
        vr_db_result_free(r);
        if(ready)return;
        nanosleep(&(struct timespec){0,10000000L},NULL);
    }
    abort();
}
static void send_all(int fd,const char *data,size_t size){
    while(size){ssize_t n=send(fd,data,size,0);if(n<0&&errno==EINTR)continue;assert(n>0);data+=n;size-=(size_t)n;}
}
static void chunk(int fd,const char *data,size_t size){
    char len[32];int n=snprintf(len,sizeof(len),"%zx\r\n",size);
    send_all(fd,len,(size_t)n);send_all(fd,data,size);send_all(fd,"\r\n",2);
}
#define CHUNK(fd,text) chunk(fd,text,sizeof(text)-1)

static void reasoning(int fd,const char *scalar,size_t count){
    const char prefix[]="data: {\"choices\":[{\"delta\":{\"reasoning\":\"";
    const char suffix[]="\"}}]}\n\n";
    size_t n=strlen(scalar),total=sizeof(prefix)-1+n*count+sizeof(suffix)-1;
    char *s=malloc(total);assert(s);
    memcpy(s,prefix,sizeof(prefix)-1);
    for(size_t i=0;i<count;i++)memcpy(s+sizeof(prefix)-1+i*n,scalar,n);
    memcpy(s+total-(sizeof(suffix)-1),suffix,sizeof(suffix)-1);
    chunk(fd,s,total);free(s);
}

typedef struct {vr_db_pool *db;char url[128];} fixture;
static void *request(void *ptr){
    fixture *f=ptr;
    vr_subtitle_execution s={.db=f->db,.lease=lease};
    vr_model_provider p={.endpoint=f->url,.api_type="openai",.model="fixture",.reasoning_effort="default",
        .enable_thinking=true,.timeout_seconds=15};
    yyjson_mut_doc *payload=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *body=yyjson_mut_obj(payload);
    yyjson_mut_doc_set_root(payload,body);
    assert(yyjson_mut_obj_add_str(payload,body,"model","fixture"));
    vr_model_result r;vr_error e={0};
    if(!vr_subtitle_translation_chat(&s,&p,"subtitle_translate",payload,&r,&e)){fprintf(stderr,"%s\n",e.message);abort();}
    assert(!strcmp(yyjson_get_str(vr_subtitle_translation_content(r.envelope)),"{\"items\":[]}"));
    yyjson_doc_free(r.envelope);yyjson_mut_doc_free(payload);
    return NULL;
}

static void live(fixture *f){
    int listener=socket(AF_INET,SOCK_STREAM,0);assert(listener>=0);
    struct sockaddr_in addr={.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len=sizeof(addr);
    assert(!bind(listener,(struct sockaddr *)&addr,sizeof(addr))&&!listen(listener,1));
    assert(!getsockname(listener,(struct sockaddr *)&addr,&len));
    snprintf(f->url,sizeof(f->url),"http://127.0.0.1:%u/chat",(unsigned)ntohs(addr.sin_port));
    pthread_t thread;assert(!pthread_create(&thread,NULL,request,f));
    int fd=accept(listener,NULL,NULL);assert(fd>=0);
    char req[4096]={0};size_t used=0;
    while(!strstr(req,"\"stream\":true")){
        ssize_t got=recv(fd,req+used,sizeof(req)-used-1,0);assert(got>0);used+=(size_t)got;
    }
    assert(strstr(req,"Accept: text/event-stream"));
    const char headers[]="HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
    send_all(fd,headers,sizeof(headers)-1);
    /* The first code point straddles HTTP chunks; the completed line flushes live. */
    CHUNK(fd,"data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"\xe5");
    CHUNK(fd,"\xae\x9e时推理\"}}]}\r\n\r\n");
    wait_deltas(f->db,"1");
    CHUNK(fd,"data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"等\"}}]}\n\n");
    sql(f->db,"SELECT count(*) FROM translation_agent_events WHERE action='translation_thinking.delta'","1");
    nanosleep(&(struct timespec){1,100000000L},NULL);
    sql(f->db,"SELECT count(*) FROM translation_agent_events WHERE action='translation_thinking.delta'","1");
    CHUNK(fd,"data: {\"choices\":[{\"message\":{\"reasoning\":\"待\"}}]}\n\n");
    wait_deltas(f->db,"2");
    reasoning(fd,"😀",1023);
    sql(f->db,"SELECT count(*) FROM translation_agent_events WHERE action='translation_thinking.delta'","2");
    reasoning(fd,"😀",1);
    wait_deltas(f->db,"3");
    reasoning(fd,"猫",15000);
    wait_deltas(f->db,"4");
    CHUNK(fd,"data: {\"choices\":[{\"delta\":{\"content\":\"{\\\"items\\\":[]}\"},\"finish_reason\":\"stop\"}]}\n\n");
    CHUNK(fd,"data: [DONE]\n\n");
    CHUNK(fd,"data: {\"choices\":[{\"delta\":{\"reasoning\":\"ignored\"}}]}\n\n");
    send_all(fd,"0\r\n\r\n",5);close(fd);close(listener);
    assert(!pthread_join(thread,NULL));
    sql(f->db,"SELECT status||':'||(result->>'thought_characters')||':'||(result->>'stored_characters')||':'||"
        "(result->>'truncated')||':'||(checkpoint->>'operation') FROM translation_agent_runs","succeeded:16030:16000:true:subtitle_translate");
    sql(f->db,"SELECT string_agg(CASE WHEN char_length(s)<10 THEN s ELSE char_length(s)::text END,',' ORDER BY created_at)"
        " FROM (SELECT event#>>'{output,thinking_delta}' AS s,created_at FROM translation_agent_events"
        " WHERE action='translation_thinking.delta') d","实时推理,等待,1024,14970");
    sql(f->db,"SELECT count(*) FROM translation_agent_events WHERE event#>>'{metadata,truncated}'='true'","2");
    sql(f->db,"SELECT string_agg(kind,',' ORDER BY created_at) FROM workflow_events","agent_run.started,agent_run.step_appended,"
        "agent_run.step_appended,agent_run.step_appended,agent_run.step_appended,agent_run.finished");
}

int main(int argc,char **argv){
    assert(argc==2);char url[160];
    snprintf(url,sizeof(url),"postgresql://postgres:fixture@127.0.0.1:%s/videoroll_test",argv[1]);
    fixture f={0};vr_error e={0};assert(vr_db_pool_open(url,4,2,&f.db,&e));
    live(&f);
    /* A replacement lease interrupts only its predecessor; a stale trace cannot append. */
    vr_translation_trace *old=vr_translation_trace_start(f.db,&lease,"fixture","old");assert(old);
    vr_translation_trace *sibling=vr_translation_trace_start(f.db,&lease,"fixture","sibling");assert(sibling);
    sql(f.db,"SELECT count(*) FROM translation_agent_runs WHERE status='running'","2");
    vr_native_subtitle_lease next=lease;
    strcpy(next.lease_token,"00000000-0000-4000-8000-000000000005");
    sql(f.db,"UPDATE operation_inbox SET lease_token='00000000-0000-4000-8000-000000000005'",NULL);
    const char line[]="data: {\"choices\":[{\"delta\":{\"reasoning\":\"stale\"}}]}";
    vr_translation_trace_line(old,line,sizeof(line)-1);
    vr_translation_trace_finish(old,true);vr_translation_trace_finish(sibling,false);
    assert(!vr_translation_trace_start(f.db,&lease,"fixture","stale"));
    vr_translation_trace *fresh=vr_translation_trace_start(f.db,&next,"fixture","fresh");assert(fresh);
    vr_translation_trace_line(fresh,line,sizeof(line)-1);
    vr_translation_trace_line(fresh,line,sizeof(line)-1); /* tail only flushes on finish */
    vr_translation_trace_finish(fresh,false);
    sql(f.db,"SELECT count(*) FROM translation_agent_runs WHERE status='interrupted'","2");
    sql(f.db,"SELECT (result->>'stored_characters')||':'||error FROM translation_agent_runs WHERE status='failed'","10:provider request failed");
    sql(f.db,"SELECT count(*) FROM translation_agent_events e JOIN translation_agent_runs r ON r.id=e.run_id"
        " WHERE r.status='interrupted' AND e.action<>'translation_thinking.started'","0");
    /* If the workflow event fails, its matching stream batch must roll back. */
    vr_translation_trace *rollback=vr_translation_trace_start(f.db,&next,"fixture","rollback");assert(rollback);
    sql(f.db,"ALTER TABLE workflow_events ADD CONSTRAINT reject_step CHECK (kind<>'agent_run.step_appended') NOT VALID",NULL);
    vr_translation_trace_line(rollback,line,sizeof(line)-1);
    vr_translation_trace_finish(rollback,true);
    sql(f.db,"SELECT status||':'||(result->>'thought_characters')||':'||(result->>'stored_characters')"
        " FROM translation_agent_runs WHERE checkpoint->>'operation'='rollback'","succeeded:5:0");
    sql(f.db,"SELECT count(*) FROM translation_agent_events e JOIN translation_agent_runs r ON r.id=e.run_id"
        " WHERE r.checkpoint->>'operation'='rollback' AND e.action='translation_thinking.delta'","0");
    vr_db_pool_close(f.db);
    puts("PG18: live SSE time/byte batches, scalar cap, event parity, lease fencing and terminal flush passed");
    return 0;
}
