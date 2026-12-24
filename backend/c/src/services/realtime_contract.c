#include "videoroll/realtime_contract.h"
#include "yyjson.h"
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

typedef struct {const char *s;size_t n;} slice;
static bool eq(slice s,const char *v){size_t n=strlen(v);return s.s&&s.n==n&&!memcmp(s.s,v,n);}
static slice str(yyjson_val *v){return yyjson_is_str(v)?(slice){yyjson_get_str(v),yyjson_get_len(v)}:(slice){NULL,0};}
static slice trim(slice s){
    const uint8_t *u=(const uint8_t*)s.s;int32_t a=0,z=(int32_t)s.n;
    while(a<z){int32_t i=a;UChar32 cp;U8_NEXT(u,i,z,cp);if(cp<0||!u_isUWhiteSpace(cp))break;a=i;}
    while(a<z){int32_t i=z;UChar32 cp;U8_PREV(u,a,i,cp);if(cp<0||!u_isUWhiteSpace(cp))break;z=i;}
    return (slice){s.s+a,(size_t)(z-a)};
}
static yyjson_val *last(yyjson_val *obj,const char *name){
    if(!yyjson_is_obj(obj))return NULL;
    yyjson_val *found=NULL,*k,*v;size_t i,max;
    yyjson_obj_foreach(obj,i,max,k,v)if(eq(str(k),name))found=v;
    return found;
}
/* serde_json default recursion limit rejects 128 nested containers. */
static bool depth_ok(yyjson_val *v,unsigned depth){
    if(!yyjson_is_ctn(v))return true;
    if(depth>=127U)return false;
    size_t i,max;yyjson_val *k,*item;
    if(yyjson_is_obj(v)){yyjson_obj_foreach(v,i,max,k,item){(void)k;if(!depth_ok(item,depth+1U))return false;}}
    else {yyjson_arr_foreach(v,i,max,item)if(!depth_ok(item,depth+1U))return false;}
    return true;
}
static yyjson_doc *parse(const char *s,size_t n){
    if(!s)return NULL;
    yyjson_doc *d=yyjson_read(s,n,0);
    if(d&&!depth_ok(yyjson_doc_get_root(d),0U)){yyjson_doc_free(d);return NULL;}
    return d;
}
static bool uuid(slice s,char out[37]){
    if(s.n==45U&&!strncasecmp(s.s,"urn:uuid:",9U)){s.s+=9U;s.n=36U;}
    else if(s.n==38U&&s.s[0]=='{'&&s.s[37]=='}'){++s.s;s.n=36U;}
    if(s.n!=32U&&s.n!=36U)return false;
    size_t i=0;
    for(size_t j=0;j<36U;++j){
        if(j==8U||j==13U||j==18U||j==23U){
            if(s.n==36U&&s.s[i++]!='-')return false;
            out[j]='-';continue;
        }
        char c=s.s[i++];if(c>='A'&&c<='F')c=(char)(c+'a'-'A');
        if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
        out[j]=c;
    }
    out[36]=0;return true;
}
static bool topic_valid(slice s){
    if(eq(s,"tasks")||eq(s,"queue")||eq(s,"resources")||eq(s,"agents")||eq(s,"publishing"))return true;
    char canonical[37];return s.n>5U&&!memcmp(s.s,"task:",5U)&&uuid((slice){s.s+5U,s.n-5U},canonical);
}
bool vr_realtime_has_topic(const vr_realtime_topics *t,const char *s){
    if(!t||!s)return false;
    for(size_t i=0;i<t->count;++i)if(!strcmp(t->values[i],s))return true;
    return false;
}
static bool insert(vr_realtime_topics *t,slice s){
    if(s.n>VR_REALTIME_TOPIC_BYTES)return false;
    char key[VR_REALTIME_TOPIC_BYTES+1U];memcpy(key,s.s,s.n);key[s.n]=0;
    size_t p=0;while(p<t->count&&strcmp(t->values[p],key)<0)++p;
    if(p<t->count&&!strcmp(t->values[p],key))return true;
    if(t->count>=VR_REALTIME_TOPIC_LIMIT)return false;
    memmove(t->values+p+1U,t->values+p,(t->count-p)*sizeof(t->values[0]));
    memcpy(t->values[p],key,s.n+1U);++t->count;return true;
}
static bool add_topic(vr_realtime_topics *t,const char *s){return insert(t,(slice){s,strlen(s)});}
static const char *topics_parse(yyjson_val *v,vr_realtime_topics *out){
    memset(out,0,sizeof(*out));
    if(!yyjson_is_arr(v))return "topics must be an array";
    if(yyjson_arr_size(v)>VR_REALTIME_TOPIC_LIMIT)return "too many realtime subscription topics";
    size_t i,max;yyjson_val *item;
    yyjson_arr_foreach(v,i,max,item){
        if(!yyjson_is_str(item))return "realtime subscription topic must be a string";
        slice s=trim(str(item));
        if(!topic_valid(s)||!insert(out,s))return "invalid realtime subscription topics";
    }
    return NULL;
}
static bool plain_header(const char *s,size_t n){
    if(!s||!n||n>4096U)return false;
    for(size_t i=0;i<n;++i){unsigned char c=(unsigned char)s[i];if(c<=0x20U||c>=0x7fU||c=='%'||c=='\\')return false;}
    return true;
}
static char *copy(slice s){
    char *p=malloc(s.n+1U);if(p){memcpy(p,s.s,s.n);p[s.n]=0;}return p;
}
static bool authority(slice source,slice *hostname,unsigned *port,unsigned default_port){
    if(!source.n)return false;
    size_t end=source.n,start_port=source.n;
    if(source.s[0]=='['){
        const char *close=memchr(source.s,']',source.n);if(!close||close==source.s+1U)return false;
        end=(size_t)(close-source.s)+1U;
        if(end<source.n){if(source.s[end]!=':')return false;start_port=end+1U;}
    }else{
        const char *colon=memchr(source.s,':',source.n);
        if(colon){end=(size_t)(colon-source.s);start_port=end+1U;}
    }
    if(!end)return false;
    *hostname=(slice){source.s,end};*port=default_port;
    if(end<source.n){
        if(start_port>=source.n)return false;
        unsigned value=0;
        for(size_t i=start_port;i<source.n;++i){
            unsigned char c=(unsigned char)source.s[i];if(c<'0'||c>'9')return false;
            value=value*10U+(unsigned)(c-'0');if(value>65535U)return false;
        }
        *port=value;
    }
    return true;
}
bool vr_realtime_origin_allowed(const char *origin,size_t n,const char *host,size_t m){
    if(!plain_header(origin,n)||!plain_header(host,m))return false;
    bool https=n>=8U&&!strncasecmp(origin,"https://",8U),http=n>=7U&&!strncasecmp(origin,"http://",7U);
    if(!https&&!http)return false;
    size_t prefix=https?8U:7U;
    if(n==prefix)return false;
    for(size_t i=prefix;i<n;++i)if(origin[i]=='@'||origin[i]=='?'||origin[i]=='#'||(origin[i]=='/'&&i+1U<n))return false;
    for(size_t i=0;i<m;++i)if(host[i]=='/'||host[i]=='?'||host[i]=='#'||host[i]=='@')return false;
    size_t end=n-(origin[n-1U]=='/'?1U:0U);
    slice raw_origin,raw_host;unsigned o_port,h_port,def=https?443U:80U;
    if(!authority((slice){origin+prefix,end-prefix},&raw_origin,&o_port,def)||
       !authority((slice){host,m},&raw_host,&h_port,def)||o_port!=h_port)return false;
    char *o=copy((slice){origin,n});CURLU *u=curl_url();char *oh=NULL,*op=NULL;
    bool ok=false;
    if(!o||!u)goto done;
    if(curl_url_set(u,CURLUPART_URL,o,CURLU_DISALLOW_USER)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_HOST,&oh,0)!=CURLUE_OK||curl_url_get(u,CURLUPART_PORT,&op,CURLU_DEFAULT_PORT)!=CURLUE_OK)goto done;
    char expected[6];size_t width=0;unsigned value=o_port;
    do{expected[width++]=(char)('0'+value%10U);value/=10U;}while(value);
    for(size_t i=0;i<width/2U;++i){char tmp=expected[i];expected[i]=expected[width-i-1U];expected[width-i-1U]=tmp;}
    expected[width]=0;
    /* Compare actual raw Host to canonical origin. Never normalize Host
     * through a URL parser (otherwise e.g. 127.1 aliases 127.0.0.1).
     * Also reject origin spelling that canonicalizes to something else. */
    size_t len=strlen(oh);
    ok=len==raw_origin.n&&len==raw_host.n&&!strncasecmp(oh,raw_origin.s,len)&&
        !strncasecmp(oh,raw_host.s,len)&&!strcmp(op,expected);
done:
    curl_free(oh);curl_free(op);if(u)curl_url_cleanup(u);free(o);return ok;
}
typedef struct {yyjson_mut_doc *doc;yyjson_mut_val *root;bool ok;} builder;
static builder begin(void){
    builder b={.doc=yyjson_mut_doc_new(NULL)};
    if(b.doc){b.root=yyjson_mut_obj(b.doc);b.ok=b.root!=NULL;if(b.root)yyjson_mut_doc_set_root(b.doc,b.root);}
    return b;
}
static void add_string(builder *b,const char *key,const char *value){
    if(b->ok)b->ok=value&&yyjson_mut_obj_add_str(b->doc,b->root,key,value);
}
static void add_uint(builder *b,const char *key,uint64_t n){if(b->ok)b->ok=yyjson_mut_obj_add_uint(b->doc,b->root,key,n);}
static void add_topics(builder *b,const vr_realtime_topics *t){
    if(!b->ok)return;
    yyjson_mut_val *a=yyjson_mut_arr(b->doc);if(!a){b->ok=false;return;}
    for(size_t i=0;i<t->count;++i)if(!yyjson_mut_arr_add_strcpy(b->doc,a,t->values[i])){b->ok=false;return;}
    b->ok=yyjson_mut_obj_add_val(b->doc,b->root,"topics",a);
}
static void add_value(builder *b,const char *key,yyjson_val *v){
    if(!b->ok)return;
    yyjson_mut_val *copy=v?yyjson_val_mut_copy(b->doc,v):yyjson_mut_null(b->doc);
    b->ok=copy&&yyjson_mut_obj_add_val(b->doc,b->root,key,copy);
}
static bool finish(builder *b,char **out){
    if(!out){yyjson_mut_doc_free(b->doc);return false;}
    *out=b->ok?yyjson_mut_write(b->doc,0,NULL):NULL;
    yyjson_mut_doc_free(b->doc);return *out!=NULL;
}
static bool error_message(const char *detail,char **out){
    builder b=begin();add_string(&b,"type","error");add_string(&b,"detail",detail);return finish(&b,out);
}
bool vr_realtime_ready(const char *id,char **out){
    builder b=begin();add_string(&b,"type","ready");add_string(&b,"connection_id",id);add_uint(&b,"heartbeat_seconds",20U);return finish(&b,out);
}
bool vr_realtime_heartbeat(char **out){builder b=begin();add_string(&b,"type","heartbeat");return finish(&b,out);}
bool vr_realtime_client(vr_realtime_state *state,const char *raw,size_t n,char **out,unsigned *close_code,bool *clear_login){
    if(!state||!out||!close_code||!clear_login)return false;
    *out=NULL;*close_code=0;*clear_login=false;
    if(n>VR_REALTIME_MESSAGE_LIMIT){*close_code=1009U;return true;}
    yyjson_doc *d=parse(raw,n);if(!d)return error_message("invalid JSON",out);
    yyjson_val *v=yyjson_doc_get_root(d);slice op=str(last(v,"op"));
    bool ok=true;
    if(eq(op,"pong")){}
    else if(eq(op,"set_subscriptions")){
        vr_realtime_topics next;const char *error=topics_parse(last(v,"topics"),&next);
        if(error)ok=error_message(error,out);
        else{
            vr_realtime_topics dirty={0};
            /* Original dirty may retain removed subscriptions until flush.
             * Pruning them is observationally equivalent: re-adding any
             * removed topic always marks it dirty. State stays <=32. */
            for(size_t i=0;i<next.count;++i)
                if(!vr_realtime_has_topic(&state->subscribed,next.values[i])||
                   vr_realtime_has_topic(&state->dirty,next.values[i]))(void)add_topic(&dirty,next.values[i]);
            *clear_login=!vr_realtime_has_topic(&next,"publishing")||!vr_realtime_has_topic(&state->subscribed,"publishing");
            state->subscribed=next;state->dirty=dirty;
            builder b=begin();add_string(&b,"type","subscribed");add_topics(&b,&next);ok=finish(&b,out);
        }
    }else ok=error_message("unsupported operation",out);
    yyjson_doc_free(d);return ok;
}
void vr_realtime_gap(vr_realtime_state *state){if(state)state->dirty=state->subscribed;}
static builder event_start(const char *id,const char *name,const vr_realtime_topics *topics){
    builder b=begin();add_uint(&b,"v",1U);add_string(&b,"type","event");add_string(&b,"event_id",id);
    add_string(&b,"name",name);add_topics(&b,topics);return b;
}
bool vr_realtime_notification(vr_realtime_state *state,const char *raw,size_t n,const char *event_id,const char *occurred_at,char **out){
    if(!state||!out)return false;
    *out=NULL;yyjson_doc *d=n<=VR_REALTIME_MESSAGE_LIMIT?parse(raw,n):NULL;
    vr_realtime_topics all,matching={0};char task[37];bool deleted=false,valid=false;
    if(d){
        yyjson_val *v=yyjson_doc_get_root(d);
        if(!topics_parse(last(v,"topics"),&all)&&all.count){
            deleted=eq(str(last(v,"kind")),"task.deleted");
            valid=!deleted||uuid(str(last(v,"entity_id")),task);
        }
    }
    if(!valid){yyjson_doc_free(d);vr_realtime_gap(state);return true;}
    for(size_t i=0;i<all.count;++i)if(vr_realtime_has_topic(&state->subscribed,all.values[i])){
        (void)add_topic(&matching,all.values[i]);(void)add_topic(&state->dirty,all.values[i]);
    }
    yyjson_doc_free(d);
    if(!matching.count||!deleted)return true;
    builder b=event_start(event_id,"task.deleted",&matching);
    add_string(&b,"entity_id",task);add_string(&b,"occurred_at",occurred_at);
    if(b.ok){
        yyjson_mut_val *data=yyjson_mut_obj(b.doc);
        b.ok=data&&yyjson_mut_obj_add_str(b.doc,data,"id",task)&&yyjson_mut_obj_add_val(b.doc,b.root,"data",data);
    }
    return finish(&b,out);
}
bool vr_realtime_flush(vr_realtime_state *state,char **out){
    if(!state||!out)return false;
    *out=NULL;if(!state->dirty.count)return true;
    builder b=begin();add_string(&b,"type","resync_required");add_string(&b,"reason","committed_changes");add_topics(&b,&state->dirty);
    state->dirty=(vr_realtime_topics){0};return finish(&b,out);
}
bool vr_realtime_snapshot(const char *topic,const char *data,size_t n,const char *id,const char *at,char **out){
    if(!out)return false;
    *out=NULL;
    if(!topic||n>1024U*1024U)return false;
    const char *name=!strcmp(topic,"resources")?"system.resources.sample":!strcmp(topic,"queue")?"queue.broker.snapshot":
        !strcmp(topic,"publishing")?"login_session.updated":NULL;
    if(!name)return false;
    yyjson_doc *d=parse(data,n);if(!d)return false;
    vr_realtime_topics t={0};(void)add_topic(&t,topic);
    builder b=event_start(id,name,&t);yyjson_val *root=yyjson_doc_get_root(d);
    if(!strcmp(topic,"publishing")){add_value(&b,"entity_id",last(root,"id"));add_string(&b,"occurred_at",at);}
    add_value(&b,"data",root);bool ok=finish(&b,out);yyjson_doc_free(d);return ok;
}

/* Pure original login poll state, intentionally separate from actual
 * listener, login DB projection and timers. DB JSONB/serde Value yields
 * unique keys; hold inconsistent caller input rather than infer a DTO. */
#define LOGIN_POLL_BYTES (1024U*1024U)
#define LOGIN_POLL_NODES 4096U

void vr_realtime_login_clear(vr_realtime_login_cache *cache){
    if(!cache)return;
    for(size_t i=0;i<3U;++i){free(cache->last[i]);cache->last[i]=NULL;}
}
static int login_platform(yyjson_val *row){
    slice platform=str(last(row,"platform"));
    return eq(platform,"douyin")?0:eq(platform,"xiaohongshu")?1:eq(platform,"kuaishou")?2:-1;
}
static bool login_value_valid(yyjson_val *v,size_t *budget){
    if(!*budget)return false;
    --*budget;
    size_t i,max;
    yyjson_val *key,*item;
    if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>*budget)return false;
        yyjson_obj_foreach(v,i,max,key,item){
            slice k=str(key);
            if(yyjson_obj_getn(v,k.s,k.n)!=item||!login_value_valid(item,budget))return false;
        }
    }else if(yyjson_is_arr(v)){
        if(yyjson_arr_size(v)>*budget)return false;
        yyjson_arr_foreach(v,i,max,item)if(!login_value_valid(item,budget))return false;
    }
    return true;
}
/* serde_json::Number equality is typed (integer != real); its two
 * finite real zeros compare equal. yyjson's generic number equality
 * crosses numeric representations, so only use it for other scalars. */
static bool login_value_equal(yyjson_val *a,yyjson_val *b){
    if(!a||!b||yyjson_get_type(a)!=yyjson_get_type(b))return false;
    if(yyjson_is_num(a)){
        if(yyjson_is_real(a)||yyjson_is_real(b))
            return yyjson_is_real(a)&&yyjson_is_real(b)&&yyjson_get_real(a)==yyjson_get_real(b);
        bool an=yyjson_is_sint(a)&&yyjson_get_sint(a)<0;
        bool bn=yyjson_is_sint(b)&&yyjson_get_sint(b)<0;
        if(an||bn)return an&&bn&&yyjson_get_sint(a)==yyjson_get_sint(b);
        uint64_t av=yyjson_is_sint(a)?(uint64_t)yyjson_get_sint(a):yyjson_get_uint(a);
        uint64_t bv=yyjson_is_sint(b)?(uint64_t)yyjson_get_sint(b):yyjson_get_uint(b);
        return av==bv;
    }
    size_t i,max;
    yyjson_val *key,*item;
    if(yyjson_is_obj(a)){
        if(yyjson_obj_size(a)!=yyjson_obj_size(b))return false;
        yyjson_obj_foreach(a,i,max,key,item){
            slice k=str(key);
            if(!login_value_equal(item,yyjson_obj_getn(b,k.s,k.n)))return false;
        }
        return true;
    }
    if(yyjson_is_arr(a)){
        if(yyjson_arr_size(a)!=yyjson_arr_size(b))return false;
        yyjson_arr_iter other=yyjson_arr_iter_with(b);
        yyjson_arr_foreach(a,i,max,item)if(!login_value_equal(item,yyjson_arr_iter_next(&other)))return false;
        return true;
    }
    return yyjson_equals(a,b);
}
bool vr_realtime_login_poll(vr_realtime_login_cache *cache,const vr_realtime_state *state,
                            const char *raw,size_t n,vr_realtime_login_emit emit,void *ctx){
    if(!cache||!state||!emit)return false;
    if(!vr_realtime_has_topic(&state->subscribed,"publishing"))return true;
    if(n>LOGIN_POLL_BYTES)return false;
    yyjson_doc *doc=parse(raw,n);
    if(!doc)return false;
    yyjson_val *rows=yyjson_doc_get_root(doc),*row;
    bool okay=false,seen[3]={false,false,false};
    char *serialized[3]={NULL,NULL,NULL};
    size_t lengths[3]={0,0,0},i,max,budget=LOGIN_POLL_NODES;
    if(!yyjson_is_arr(rows)||yyjson_arr_size(rows)>3U||!login_value_valid(rows,&budget))goto done;
    yyjson_arr_foreach(rows,i,max,row){
        int slot=login_platform(row);
        if(!yyjson_is_obj(row)||slot<0||seen[slot])goto done;
        seen[slot]=true;
        serialized[slot]=yyjson_val_write(row,0,&lengths[slot]);
        if(!serialized[slot]||lengths[slot]>LOGIN_POLL_BYTES)goto done;
    }
    yyjson_arr_foreach(rows,i,max,row){
        int slot=login_platform(row);
        if(cache->last[slot]){
            yyjson_doc *old=parse(cache->last[slot],strlen(cache->last[slot]));
            if(!old)goto done;
            bool equal=login_value_equal(row,yyjson_doc_get_root(old));
            yyjson_doc_free(old);
            if(equal)continue;
        }
        if(!emit(ctx,serialized[slot],lengths[slot]))goto done;
        free(cache->last[slot]);cache->last[slot]=serialized[slot];serialized[slot]=NULL;
    }
    okay=true;
done:
    for(size_t j=0;j<3U;++j)free(serialized[j]);
    yyjson_doc_free(doc);return okay;
}
