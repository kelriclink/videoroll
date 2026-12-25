/* Noninstallable isolated service adapter. Never expose a listener. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/desktop_grants.h"
#include "videoroll/crypto.h"
#include <yyjson.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define FIXTURE_SECRET "desktop-grant-test-only-secret"
static bool hex32(const char *s){
    if(!s)return false;
    for(size_t i=0;i<32U;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
/* Exact disposable local Unix socket DSN only. No generic DATABASE_URL,
 * host/port/proxy/default socket or network connection. */
static bool fixture_url(const char *url){
    static const char prefix[]="postgresql://postgres:";
    static const char middle[]="@localhost/postgres?host=%2Ftmp%2Fvr-b93-";
    if(!url||strncmp(url,prefix,sizeof(prefix)-1U))return false;
    const char *p=url+sizeof(prefix)-1U;
    if(!hex32(p)||strncmp(p+32U,middle,sizeof(middle)-1U))return false;
    p+=32U+sizeof(middle)-1U;
    size_t n=0;
    while((p[n]>='a'&&p[n]<='z')||(p[n]>='0'&&p[n]<='9')||p[n]=='_'){
        if(++n>32U)return false;
    }
    if(n!=8U||strcmp(p+n,"%2Fpg"))return false;
    char root[64],dir[80],socket_path[112];
    int a=snprintf(root,sizeof(root),"/tmp/vr-b93-%.*s",(int)n,p);
    int b=snprintf(dir,sizeof(dir),"%s/pg",root);
    int c=snprintf(socket_path,sizeof(socket_path),"%s/.s.PGSQL.5432",dir);
    if(a<=0||(size_t)a>=sizeof(root)||b<=0||(size_t)b>=sizeof(dir)||c<=0||(size_t)c>=sizeof(socket_path))return false;
    struct stat rs,ds,ss;
    return lstat(root,&rs)==0&&S_ISDIR(rs.st_mode)&&rs.st_uid==geteuid()&&(rs.st_mode&0777U)==0700U&&
        lstat(dir,&ds)==0&&S_ISDIR(ds.st_mode)&&
        lstat(socket_path,&ss)==0&&S_ISSOCK(ss.st_mode);
}
static vr_desktop_span span(yyjson_val *v){return (vr_desktop_span){yyjson_get_str(v),yyjson_get_len(v)};}
static vr_desktop_span field(yyjson_val *v,const char *key){return span(yyjson_obj_get(v,key));}
static bool eq(vr_desktop_span s,const char *text){return s.data&&s.length==strlen(text)&&!memcmp(s.data,text,s.length);}
static bool header_array(yyjson_val *input,const char *key,vr_desktop_span *values,size_t capacity,size_t *count){
    yyjson_val *array=yyjson_obj_get(input,key);yyjson_arr_iter it;yyjson_val *v;
    *count=0;if(!array)return true;
    if(!yyjson_arr_iter_init(array,&it))return false;
    while((v=yyjson_arr_iter_next(&it))){
        if(*count>=capacity||!yyjson_is_str(v))return false;
        values[(*count)++]=span(v);
    }
    return true;
}
int main(void){
    const char *url=getenv("VR_DESKTOP_B93_FIXTURE_DATABASE_URL"),*marker=getenv("VR_DESKTOP_B93_FIXTURE_MARKER");
    if(!fixture_url(url)||!marker||strlen(marker)!=32U||!hex32(marker))return 2;
    vr_db_pool *db=NULL;vr_db_result *row=NULL;vr_error err;
    if(!vr_db_pool_open(url,1,3,&db,&err))return 2;
    bool owned=vr_db_query_params(db,"SELECT 1 FROM desktop_b93_test_guard WHERE marker=$1",1,
        (const char *const[]){marker},&row,&err)&&vr_db_result_rows(row)==1U;
    vr_db_result_free(row);if(!owned){vr_db_pool_close(db);return 2;}
    char buf[65536];if(!fgets(buf,sizeof(buf),stdin)||!strchr(buf,'\n')){vr_db_pool_close(db);return 2;}
    yyjson_doc *doc=yyjson_read(buf,strlen(buf),0);vr_crypto_clear(buf,sizeof(buf));
    if(!doc){vr_db_pool_close(db);return 2;}
    yyjson_val *input=yyjson_doc_get_root(doc);
    vr_desktop_span cookies[128],uri[2],grant[2],resource[2];size_t nc,nu,ng,nr;
    if(!header_array(input,"cookies",cookies,128U,&nc)||!header_array(input,"uri",uri,2U,&nu)||
       !header_array(input,"grant",grant,2U,&ng)||!header_array(input,"resource",resource,2U,&nr)){
        yyjson_doc_free(doc);vr_db_pool_close(db);return 2;
    }
    const vr_desktop_grants_gate gate={
        .mode=yyjson_get_bool(yyjson_obj_get(input,"gate"))?VR_DESKTOP_GRANTS_ISOLATED_FIXTURE:VR_DESKTOP_GRANTS_DISABLED,
        .raw_target_validated=yyjson_get_bool(yyjson_obj_get(input,"raw")),
        .ordered_cookie_headers_validated=yyjson_get_bool(yyjson_obj_get(input,"cookies_validated")),
        .trusted_proxy_scope_validated=yyjson_get_bool(yyjson_obj_get(input,"proxy"))
    };
    vr_desktop_grants_reply reply={0};
    unsigned status;
    if(eq(field(input,"op"),"create"))
        status=vr_desktop_grants_issue(db,FIXTURE_SECRET,&gate,cookies,nc,field(input,"body"),&reply);
    else if(eq(field(input,"op"),"authorize")){
        const vr_desktop_grants_proxy_headers h={
            .original_uri=nu?uri[0]:(vr_desktop_span){0},.grant=ng?grant[0]:(vr_desktop_span){0},
            .resource=nr?resource[0]:(vr_desktop_span){0},.original_uri_count=nu,.grant_count=ng,.resource_count=nr};
        status=vr_desktop_grants_authorize(db,FIXTURE_SECRET,&gate,cookies,nc,&h,&reply);
    }else if(eq(field(input,"op"),"preflight")){
        status=vr_desktop_grants_preflight(db,FIXTURE_SECRET,&gate,cookies,nc);
        reply.status=status;reply.detail=status==200U?NULL:"not authorized";
    }else{status=400U;reply.detail="invalid fixture operation";}
    /* Test-only stdout receipt: token generated solely in the owned fixture.
     * Public fields are constrained ASCII syntax by service policy. */
    if(status==200U&&reply.token[0])
        printf("{\"status\":200,\"token\":\"%s\",\"desktop_type\":\"%s\",\"resource_id\":\"%s\",\"expires_at\":\"%s\",\"reconnect_limit\":%u}\n",
          reply.token,reply.desktop_type,reply.resource_id,reply.expires_at,reply.reconnect_limit);
    else if(reply.detail)printf("{\"status\":%u,\"detail\":\"%s\"}\n",status,reply.detail);
    else printf("{\"status\":%u}\n",status);
    vr_desktop_grants_reply_clear(&reply);yyjson_doc_free(doc);vr_db_pool_close(db);return 0;
}
