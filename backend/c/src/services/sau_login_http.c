#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_login_service.h"
#include "videoroll/sau_native_read.h"
#include "videoroll/social_accounts.h"
#include "videoroll/management.h"
#include "videoroll/agent_verification.h"
#include "videoroll/crypto.h"
#include "videoroll/workdir_cleanup_lock.h"
#include <yyjson.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

static bool stopped(const atomic_bool *c){return c&&atomic_load(c);}
static unsigned detail(char **body,unsigned status,const char *literal){
    *body=strdup(literal);return *body?status:500U;
}
static bool safe_config_string(const char *s){
    if(!s||!s[0])return false;
    size_t n=strlen(s);
    if(n>4096U)return false;
    for(int32_t i=0;i<(int32_t)n;){
        UChar32 cp;U8_NEXT((const uint8_t *)s,i,(int32_t)n,cp);
        if(cp<0||cp<32||(cp>=127&&cp<=159))return false;
    }
    return true;
}
static bool uuid(const char *s){
    unsigned char bytes[16];
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;i++){
        unsigned char c=(unsigned char)s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }
    return vr_agent_uuid_parse(s,36U,bytes);
}
static bool platform_canonical(const char *s){
    return s&&(!strcmp(s,"douyin")||!strcmp(s,"xiaohongshu")||!strcmp(s,"kuaishou"));
}
static bool name_canonical(const char *s,size_t n){
    if(!s||!n||n>64U)return false;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)s[i];
        bool alpha=(c>='0'&&c<='9')||(c>='a'&&c<='z')||(c>='A'&&c<='Z');
        if(!alpha&&(!i||(c!='.'&&c!='_'&&c!='-')))return false;
    }
    return true;
}

/* Chrono DateTime<Utc> serde uses uppercase T/Z, four-digit ordinary
 * years, and AutoSi 0/3/6/9 fractional digits. Use the shared tested exact
 * RFC3339 calendar parser. Hold exotic years/leap seconds and malformed
 * or noncanonical precision; they are not original PG timestamp receipts. */
static bool login_created_at(const yyjson_val *value){
    if(!yyjson_is_str(value))return false;
    const char *s=yyjson_get_str(value);size_t n=yyjson_get_len(value);
    if(!s||(n!=20U&&n!=24U&&n!=27U&&n!=30U)||memchr(s,0,n)||
       s[10]!='T'||s[n-1U]!='Z'||(s[17]=='6'&&s[18]=='0'))return false;
    if(n>20U&&s[19]!='.')return false;
    int64_t seconds=0;uint32_t nano=0;
    if(!vr_workdir_cleanup_parse_instant(s,n,&seconds,&nano))return false;
    /* AutoSi omits trailing zero groups (000/000000/000000000). */
    return n==20U||(n==24U?nano!=0U:n==27U?nano%1000000U!=0U:nano%1000U!=0U);
}
/* One actual Rust login admission receipt, not an arbitrary success or a
 * claim that the browser login completed. The local sidecar owns its DB. */
static bool login_receipt(const char *raw,const char *platform,const char *name,size_t name_n){
    if(!raw||!name_canonical(name,name_n))return false;
    yyjson_doc *d=yyjson_read(raw,strlen(raw),0);yyjson_val *o=d?yyjson_doc_get_root(d):NULL;
    yyjson_val *id=yyjson_obj_get(o,"id"),*p=yyjson_obj_get(o,"platform"),*n=yyjson_obj_get(o,"account_name"),
        *state=yyjson_obj_get(o,"state"),*url=yyjson_obj_get(o,"browser_url"),*created=yyjson_obj_get(o,"created_at");
    bool ok=yyjson_is_obj(o)&&yyjson_obj_size(o)==8U&&yyjson_is_str(id)&&yyjson_get_len(id)==36U&&uuid(yyjson_get_str(id))&&
        yyjson_is_str(p)&&yyjson_get_len(p)==strlen(platform)&&!memcmp(yyjson_get_str(p),platform,strlen(platform))&&
        yyjson_is_str(n)&&yyjson_get_len(n)==name_n&&!memcmp(yyjson_get_str(n),name,name_n)&&
        yyjson_is_str(state)&&yyjson_get_len(state)==8U&&!memcmp(yyjson_get_str(state),"starting",8U)&&
        yyjson_is_null(yyjson_obj_get(o,"message"))&&yyjson_is_null(yyjson_obj_get(o,"finished_at"))&&
        yyjson_is_str(url)&&yyjson_get_len(url)==strlen(yyjson_get_str(url))&&safe_config_string(yyjson_get_str(url))&&
        !strncmp(yyjson_get_str(url),"/social-login/",14U)&&!strchr(yyjson_get_str(url),'\\')&&
        login_created_at(created);
    yyjson_doc_free(d);return ok;
}
static unsigned login_plain(char **body,bool *plain,unsigned status,const char *text){
    *plain=true;return detail(body,status,text);
}
/* Rust gateway LoginRequest denies unknown fields, native Start ignores
 * them. Both accept Serde's one-element positional struct sequence. */
unsigned vr_sau_login_http(const vr_config *cfg,vr_db_pool *db,bool native,const char *platform,
    const char *raw,size_t len,const atomic_bool *cancel,char **body,bool *plain){
    if(!body||!plain)return 500U;
    *body=NULL;*plain=false;
    if(stopped(cancel))return detail(body,503U,"{\"detail\":\"service temporarily unavailable\"}");
    if(len>2U*1024U*1024U)return login_plain(body,plain,413U,"Failed to buffer the request body: length limit exceeded");
    if(!raw||!len)return login_plain(body,plain,400U,"Failed to parse the request body as JSON");
    size_t cap=yyjson_read_max_memory_usage(len,YYJSON_READ_NUMBER_AS_RAW);
    if(!cap||cap>64U*1024U*1024U)return detail(body,503U,"{\"detail\":\"SAU login JSON exceeds qualified bounds\"}");
    void *arena=malloc(cap);yyjson_alc alc;yyjson_doc *d=NULL;
    if(!arena)return 500U;
    if(yyjson_alc_pool_init(&alc,arena,cap))d=yyjson_read_opts((char *)(void *)raw,len,YYJSON_READ_NUMBER_AS_RAW,&alc,NULL);
    unsigned status=500U;yyjson_val *v=NULL;
    if(!d){status=login_plain(body,plain,400U,"Failed to parse the request body as JSON");goto done;}
    yyjson_val *root=yyjson_doc_get_root(d);bool ok=false;
    if(yyjson_is_arr(root)){
        ok=yyjson_arr_size(root)==1U;if(ok)v=yyjson_arr_get(root,0U);
    }else if(yyjson_is_obj(root)){
        yyjson_obj_iter it=yyjson_obj_iter_with(root);yyjson_val *key;ok=true;
        while((key=yyjson_obj_iter_next(&it))!=NULL){
            if(yyjson_get_len(key)==12U&&!memcmp(yyjson_get_str(key),"account_name",12U)){
                if(v){ok=false;break;}v=yyjson_obj_iter_get_val(key);
            }else if(!native){ok=false;break;}
        }
    }
    if(!ok||!yyjson_is_str(v)){status=login_plain(body,plain,422U,"Failed to deserialize the JSON body into the target type");goto done;}
    if(stopped(cancel)){status=detail(body,503U,"{\"detail\":\"service temporarily unavailable\"}");goto done;}
    if(native){
        const bool enabled=cfg&&cfg->sau_external_login;
        const char *name=yyjson_get_str(v);
        /* The native validator takes C strings. Preserve the disabled and
         * platform validation order before rejecting an embedded NUL. */
        if(enabled&&platform&&memchr(name,0,yyjson_get_len(v))){
            status=detail(body,400U,"{\"detail\":\"invalid input: invalid account name\"}");
            goto done;
        }
        status=vr_sau_native_session_start(db,enabled,platform,name,
            cfg?cfg->sau_login_browser_url:NULL,cancel,body);
        goto done;
    }
    if(!platform_canonical(platform)){status=detail(body,400U,"{\"detail\":\"invalid input: unsupported SAU platform\"}");goto done;}
    const char *name=yyjson_get_str(v);size_t n=yyjson_get_len(v),offset=0,count=0;
    if(!vr_management_trim_unicode_space(name,n,&offset,&n)||!n||n>400U)goto bad_name;
    name+=offset;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT((const uint8_t*)name,i,(int32_t)n,cp);
        if(cp<0||cp<32||(cp>=127&&cp<=159)||++count>100U)goto bad_name;}
    status=vr_social_login_session_start(cfg,platform,name,n,cancel,body);
    if(status==200U&&!login_receipt(*body,platform,name,n)){
        /* Upstream may already have admitted a session. Never retry or
         * synthesize its identifier when acknowledgement is uncertain. */
        if(*body){vr_crypto_clear(*body,strlen(*body));free(*body);*body=NULL;}
        status=detail(body,502U,"{\"detail\":\"upstream temporarily unavailable\"}");
    }
    goto done;
bad_name:
    status=detail(body,400U,"{\"detail\":\"invalid input: invalid SAU account name\"}");
done:
    yyjson_doc_free(d);vr_crypto_clear(arena,cap);free(arena);return status;
}
