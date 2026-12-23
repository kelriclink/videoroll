#define _GNU_SOURCE
#include "videoroll/bilibili_discovery.h"
#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"
#include "yyjson.h"
#include <curl/curl.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define RANK_CAP (1024U*1024U)
#define PAGE_CAP (256U*1024U)
#define CACHE_CAP (16U*1024U*1024U)
#define PAGE_MAX 50U
#define ROW_MAX (PAGE_MAX*20U)
#define TTL 300
#define FORCE_MIN 60
#define STALE_MAX 3600
static const char note[]="公开活动列表仅供浏览，不代表账号有报名或投稿资格。";
static const char unavailable[]="B站数据暂时不可用";
static char *rank_items;
static const char *rank_source;
static double rank_time;
void vr_bilibili_discovery_cleanup(void){free(rank_items);rank_items=NULL;rank_source=NULL;rank_time=0;}
static bool stopped(const atomic_bool *flag){return flag&&atomic_load(flag);}
static int64_t mono(void){struct timespec t;return clock_gettime(CLOCK_MONOTONIC,&t)==0?t.tv_sec*1000LL+t.tv_nsec/1000000LL:-1;}
static double epoch(void){struct timespec t;return clock_gettime(CLOCK_REALTIME,&t)==0?(double)t.tv_sec+(double)t.tv_nsec/1e9:0;}
static bool iso(double e,bool micros,char out[48]){
    if(!isfinite(e)||e<0||e>253402300799.0)return false;
    int64_t us=(int64_t)(e*1000000.0);
    time_t sec=(time_t)(us/1000000LL);
    struct tm t;
    if(!gmtime_r(&sec,&t))return false;
    char base[32];
    if(!strftime(base,sizeof(base),"%Y-%m-%dT%H:%M:%S",&t))return false;
    if(micros)(void)snprintf(out,48,"%s.%06lld+00:00",base,(long long)(us%1000000LL));
    else (void)snprintf(out,48,"%s+00:00",base);
    return true;
}
static yyjson_doc *read_json(const char *raw,size_t len,size_t cap){
    vr_json_document *d=NULL;vr_error e;char *normalized=NULL;size_t n=0;yyjson_doc *out=NULL;
    if(vr_json_parse(raw,len,cap,&d,&e)&&vr_json_write_canonical(d,cap*4U,&normalized,&n,&e))
        out=yyjson_read(normalized,n,0);
    free(normalized);vr_json_document_free(d);return out;
}
static yyjson_val *get(yyjson_val *v,const char *key){return yyjson_is_obj(v)?yyjson_obj_get(v,key):NULL;}
static bool num_eq(yyjson_val *v,int64_t x){return yyjson_is_int(v)&&
    (yyjson_is_uint(v)?x>=0&&yyjson_get_uint(v)==(uint64_t)x:yyjson_get_sint(v)==x);}
/* Match Rust str::trim, then limit Unicode scalar count (not bytes). */
static char *label(yyjson_val *v,size_t max,size_t *length,size_t *chars){
    *length=0;if(chars)*chars=0;
    const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v);
    if(!s||n>INT32_MAX)return strdup("");
    int32_t i=0,first=-1,last=0;
    while(i<(int32_t)n){int32_t a=i;UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
        if(cp<0)return NULL;
        if(!u_isUWhiteSpace(cp)){if(first<0)first=a;last=i;}}
    if(first<0)return strdup("");
    i=first;size_t count=0;
    while(i<last&&count<max){UChar32 cp;U8_NEXT((const uint8_t*)s,i,last,cp);++count;}
    *length=(size_t)(i-first);if(chars)*chars=count;
    char *out=malloc(*length+1U);if(out){memcpy(out,s+first,*length);out[*length]=0;}return out;
}
static bool integer_string(yyjson_val *v,bool trim,int64_t *out){
    const char *p=yyjson_get_str(v);size_t len=yyjson_get_len(v);
    char *owned=NULL;
    if(!p)return false;
    if(trim){owned=label(v,SIZE_MAX,&len,NULL);p=owned;}
    bool ok=p&&len>0&&len<64&&!memchr(p,0,len);
    if(ok){
        size_t i=(p[0]=='+'||p[0]=='-')?1U:0U;
        if(i==len)ok=false;
        for(;ok&&i<len;i++)if(p[i]<'0'||p[i]>'9')ok=false;
        if(ok){char *end=NULL;errno=0;long long n=strtoll(p,&end,10);
            ok=!errno&&(size_t)(end-p)==len;if(ok)*out=n;}
    }
    free(owned);return ok;
}
static int64_t positive(yyjson_val *v){
    int64_t n=0;
    if(yyjson_is_sint(v))n=yyjson_get_sint(v);
    else if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX)n=(int64_t)yyjson_get_uint(v);
    else (void)integer_string(v,false,&n);
    return n>0?n:0;
}
static int64_t number(yyjson_val *v){
    int64_t n=0;
    if(yyjson_is_sint(v))n=yyjson_get_sint(v);
    else if(yyjson_is_uint(v))n=(int64_t)(yyjson_get_uint(v)>INT64_MAX?INT64_MAX:yyjson_get_uint(v));
    else if(yyjson_is_real(v)){double x=yyjson_get_real(v);n=x>=INT64_MAX?INT64_MAX:x<=0?0:(int64_t)x;}
    else (void)integer_string(v,true,&n);
    return n>0?n:0;
}
static bool add_label(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,yyjson_val *v,size_t max){
    size_t len;char *s=label(v,max,&len,NULL);
    bool ok=s&&yyjson_mut_obj_add_strncpy(d,o,key,s,len);free(s);return ok;
}
static bool safe_url(const char *raw,bool cover){
    /* Don't return browser-ambiguous slash/control forms: the link is raw
     * display data, and URL parsers disagree on normalization. */
    for(const unsigned char *p=(const unsigned char*)raw;*p;p++)
        if(*p=='\\'||*p<0x20U||*p==0x7fU)return false;
    CURLU *u=curl_url();if(!u)return false;
    char *scheme=NULL,*host=NULL,*path=NULL,*user=NULL,*pass=NULL;
    bool ok=curl_url_set(u,CURLUPART_URL,raw,0)==CURLUE_OK&&curl_url_get(u,CURLUPART_SCHEME,&scheme,0)==CURLUE_OK&&
        curl_url_get(u,CURLUPART_HOST,&host,0)==CURLUE_OK&&curl_url_get(u,CURLUPART_PATH,&path,0)==CURLUE_OK;
    if(ok){
        (void)curl_url_get(u,CURLUPART_USER,&user,CURLU_GET_EMPTY);(void)curl_url_get(u,CURLUPART_PASSWORD,&pass,CURLU_GET_EMPTY);
        size_t h=strlen(host);
        ok=!strcmp(scheme,"https")&&(!user||!*user)&&!pass&&
            (cover?(h>=10U&&!strcasecmp(host+h-10U,".hdslb.com")):
             ((!strcasecmp(host,"www.bilibili.com")||!strcasecmp(host,"member.bilibili.com"))&&!strncmp(path,"/blackboard/",12U)));
    }
    curl_free(scheme);curl_free(host);curl_free(path);curl_free(user);curl_free(pass);curl_url_cleanup(u);return ok;
}
static char *url_value(yyjson_val *v,bool cover){
    size_t len;char *s=label(v,SIZE_MAX,&len,NULL);if(!s)return NULL;
    if(!len||memchr(s,0,len)){free(s);return NULL;}
    if(cover&&len>=2&&s[0]=='/'&&s[1]=='/'){
        char *full=NULL;if(asprintf(&full,"https:%s",s)<0)full=NULL;free(s);s=full;
    }
    if(!s||!safe_url(s,cover)){free(s);return NULL;}return s;
}
static bool add_url(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,yyjson_val *v,bool cover){
    char *s=url_value(v,cover);
    bool ok=s?yyjson_mut_obj_add_strcpy(d,o,key,s):yyjson_mut_obj_add_null(d,o,key);
    free(s);return ok;
}
static bool bvid_ok(const char *s,size_t n){
    if(n!=12U||s[0]!='B'||s[1]!='V')return false;
    for(size_t i=2;i<n;i++)if(!((s[i]>='a'&&s[i]<='z')||(s[i]>='A'&&s[i]<='Z')||(s[i]>='0'&&s[i]<='9')))return false;
    return true;
}
static yyjson_val *list_of(yyjson_doc *d){
    yyjson_val *root=yyjson_doc_get_root(d);
    yyjson_val *rows=get(get(root,"data"),"list");
    return num_eq(get(root,"code"),0)&&yyjson_is_arr(rows)?rows:NULL;
}
static yyjson_mut_val *rank_parse(yyjson_mut_doc *d,yyjson_doc *payload){
    yyjson_val *rows=list_of(payload);if(!rows)return NULL;
    yyjson_mut_val *arr=yyjson_mut_arr(d);if(!arr)return NULL;
    char seen[20][13];size_t count=0,i,max;yyjson_val *r;
    yyjson_arr_foreach(rows,i,max,r){
        if(!yyjson_is_obj(r))continue;
        size_t n,tn;char *bvid=label(get(r,"bvid"),20,&n,NULL),*title=label(get(r,"title"),120,&tn,NULL);
        if(!bvid||!title){free(bvid);free(title);return NULL;}
        bool dup=false;for(size_t s=0;s<count;s++)if(!strcmp(seen[s],bvid))dup=true;
        if(!bvid_ok(bvid,n)||!tn||dup){free(bvid);free(title);continue;}
        memcpy(seen[count],bvid,13U);
        char link[64];(void)snprintf(link,sizeof(link),"https://www.bilibili.com/video/%s",bvid);
        yyjson_mut_val *o=yyjson_mut_obj(d);yyjson_val *stats=get(r,"stat");
        bool ok=o&&yyjson_mut_obj_add_uint(d,o,"rank",count+1U)&&yyjson_mut_obj_add_strcpy(d,o,"bvid",bvid)&&
          yyjson_mut_obj_add_strncpy(d,o,"title",title,tn)&&add_label(d,o,"category",get(r,"tname"),40)&&
          add_label(d,o,"uploader",get(get(r,"owner"),"name"),55)&&add_url(d,o,"cover",get(r,"pic"),true)&&
          yyjson_mut_obj_add_sint(d,o,"views",number(get(stats,"view")))&&yyjson_mut_obj_add_sint(d,o,"likes",number(get(stats,"like")))&&
          yyjson_mut_obj_add_sint(d,o,"danmaku",number(get(stats,"danmaku")))&&yyjson_mut_obj_add_strcpy(d,o,"url",link)&&yyjson_mut_arr_append(arr,o);
        free(bvid);free(title);if(!ok)return NULL;if(++count>=20U)break;
    }return arr;
}
static bool configured(char base[128]){
    const char *test=getenv("VIDEOROLL_V2_TEST_BILI_DISCOVERY_BASE");
    if(!test){strcpy(base,"https://api.bilibili.com");return true;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_TEST_BILI_DISCOVERY_LOOPBACK");
    if(!gate||strcmp(gate,"true"))return false;
    /* Fixed original test origin, not a configurable outbound destination. */
    if(strcmp(test,"http://127.0.0.1:18196")&&strcmp(test,"http://127.0.0.1:18196/"))return false;
    strcpy(base,"http://127.0.0.1:18196");return true;
}
typedef struct{char *data;size_t len,cap;const atomic_bool *flag;} response;
static size_t collect(char *p,size_t size,size_t n,void *arg){
    response *r=arg;
    if(n&&size>SIZE_MAX/n)return 0;
    size_t b=size*n;if(stopped(r->flag)||b>r->cap-r->len)return 0;
    memcpy(r->data+r->len,p,b);r->len+=b;return b;
}
static int progress(void *arg,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;return stopped(arg)?1:0;
}
static yyjson_doc *fetch(const char *base,const char *resource,size_t cap,long ms,bool activities,const atomic_bool *flag){
    if(ms<=0||stopped(flag))return NULL;
    char url[256];(void)snprintf(url,sizeof(url),"%s%s",base,resource);
    vr_error error;if(!vr_curl_runtime_init(&error))return NULL;
    CURL *c=curl_easy_init();if(!c)return NULL;
    response r={.cap=cap,.data=malloc(cap),.flag=flag};
    struct curl_slist *headers=NULL;
    if(!activities)headers=curl_slist_append(NULL,"Accept: application/json");
    yyjson_doc *doc=NULL;long status=0;
    if(r.data&&(activities||headers)&&curl_easy_setopt(c,CURLOPT_URL,url)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_HTTPHEADER,headers)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_USERAGENT,"Mozilla/5.0 (compatible; VideoRollDashboard/1.0)")==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_REFERER,"https://www.bilibili.com/")==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_PROTOCOLS_STR,"http,https")==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_PROXY,"")==CURLE_OK&&curl_easy_setopt(c,CURLOPT_FOLLOWLOCATION,0L)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_TIMEOUT_MS,ms)==CURLE_OK&&curl_easy_setopt(c,CURLOPT_CONNECTTIMEOUT_MS,ms<4000L?ms:4000L)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_NOSIGNAL,1L)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_WRITEFUNCTION,collect)==CURLE_OK&&curl_easy_setopt(c,CURLOPT_WRITEDATA,&r)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_NOPROGRESS,0L)==CURLE_OK&&curl_easy_setopt(c,CURLOPT_XFERINFOFUNCTION,progress)==CURLE_OK&&
       curl_easy_setopt(c,CURLOPT_XFERINFODATA,flag)==CURLE_OK&&
       curl_easy_perform(c)==CURLE_OK&&curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&status)==CURLE_OK&&
       (activities?status<400L:status>=200L&&status<300L))doc=read_json(r.data,r.len,cap);
    curl_slist_free_all(headers);curl_easy_cleanup(c);free(r.data);return doc;
}
static yyjson_mut_val *feed(yyjson_mut_doc *d,yyjson_mut_val *items,double t,const char *source,bool stale,const char *error){
    yyjson_mut_val *o=yyjson_mut_obj(d);char stamp[48];
    if(!items)items=yyjson_mut_arr(d);
    return o&&items&&yyjson_mut_obj_add_val(d,o,"items",items)&&
      (source&&iso(t,true,stamp)?yyjson_mut_obj_add_strcpy(d,o,"fetched_at",stamp):yyjson_mut_obj_add_null(d,o,"fetched_at"))&&
      (source?yyjson_mut_obj_add_str(d,o,"source",source):yyjson_mut_obj_add_null(d,o,"source"))&&
      yyjson_mut_obj_add_bool(d,o,"stale",stale)&&
      (error?yyjson_mut_obj_add_str(d,o,"error",error):yyjson_mut_obj_add_null(d,o,"error"))?o:NULL;
}
static yyjson_mut_val *rank_feed(yyjson_mut_doc *out,const char *base,bool force,double now,const atomic_bool *flag){
    bool fresh=rank_items&&now-rank_time<TTL&&(!force||now-rank_time<FORCE_MIN),success=false;
    if(base&&!fresh&&!stopped(flag)){
        const char *paths[]={"/x/web-interface/ranking/v2?rid=0&type=all","/x/web-interface/popular?pn=1&ps=20"};
        const char *sources[]={"排行榜","热门综合"};
        for(size_t i=0;i<2&&!stopped(flag);i++){
            yyjson_doc *raw=fetch(base,paths[i],RANK_CAP,8000L,false,flag);
            yyjson_mut_doc *parsed=yyjson_mut_doc_new(NULL);
            yyjson_mut_val *items=raw&&parsed?rank_parse(parsed,raw):NULL;
            if(items){
                yyjson_mut_doc_set_root(parsed,items);char *json=yyjson_mut_write(parsed,0,NULL);
                if(json){free(rank_items);rank_items=json;rank_source=sources[i];rank_time=now;success=true;}
            }
            yyjson_doc_free(raw);yyjson_mut_doc_free(parsed);if(success)break;
        }
    }
    if(rank_items&&now-rank_time<STALE_MAX){
        yyjson_doc *d=yyjson_read(rank_items,strlen(rank_items),0);
        yyjson_mut_val *items=d?yyjson_val_mut_copy(out,yyjson_doc_get_root(d)):NULL;
        yyjson_doc_free(d);if(!items)return NULL;
        bool stale=!(base&&(fresh||success));
        return feed(out,items,rank_time,rank_source,stale,stale?"上游暂时不可用，显示缓存数据":NULL);
    }
    return feed(out,NULL,0,NULL,false,unavailable);
}
static bool cache_key(const char *base,char key[96]){
    unsigned char sha[32];if(!vr_crypto_sha256((const unsigned char*)base,strlen(base),sha))return false;
    strcpy(key,"bilibili.activity_catalog.v2.");
    size_t n=strlen(key);for(size_t i=0;i<32;i++)(void)snprintf(key+n+2*i,3,"%02x",sha[i]);return true;
}
static bool db_cache(vr_db_pool *db,const char *key,const char *value,yyjson_doc **old,const atomic_bool *flag){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error e;bool ok=false;
    const char *args[]={key,value};
    if(stopped(flag)||!vr_db_transaction_begin(db,&tx,&e)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&e))goto done;
    vr_db_result_free(r);r=NULL;
    if(value){
        if(stopped(flag)||!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES($1,$2::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now()",2,args,&r,&e)||stopped(flag))goto done;
        ok=vr_db_transaction_commit(tx,&e);tx=NULL;
    }else{
        if(!vr_db_transaction_query(tx,"SELECT value_json::text FROM app_settings WHERE key=$1",1,args,&r,&e))goto done;
        ok=true;size_t len=0;
        if(vr_db_result_rows(r)==1U){
            const char *raw=vr_db_result_value(r,0,0,&len);
            if(raw&&len<=CACHE_CAP)*old=read_json(raw,len,CACHE_CAP);
            else ok=false;
        }
    }
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool seen_id(const int64_t *seen,size_t count,int64_t id){for(size_t i=0;i<count;i++)if(seen[i]==id)return true;return false;}
/* Shared cache stores only public metadata used by discovery and original
 * Rust activity selection. No creator credentials, mission IDs or eligibility. */
static bool append_public(yyjson_mut_doc *d,yyjson_mut_val *rows,yyjson_val *row,int64_t now,int64_t *seen,size_t *count){
    int64_t id=positive(get(row,"id")),start=positive(get(row,"stime")),end=positive(get(row,"etime"));
    if(!id||!start||!end||start>now||end<now||positive(get(row,"state"))!=1||seen_id(seen,*count,id))return true;
    size_t len,chars;char *name=label(get(row,"name"),101,&len,&chars);
    if(!name)return false;
    if(!len||chars>100U){free(name);return true;}
    int64_t sid=positive(get(row,"sid"));if(!sid)sid=positive(get(row,"subject_id"));
    yyjson_mut_val *o=yyjson_mut_obj(d);
    bool ok=o&&yyjson_mut_obj_add_sint(d,o,"id",id)&&
        (sid?yyjson_mut_obj_add_sint(d,o,"sid",sid):yyjson_mut_obj_add_null(d,o,"sid"))&&
        yyjson_mut_obj_add_strncpy(d,o,"name",name,len)&&add_label(d,o,"desc",get(row,"desc"),1200)&&
        yyjson_mut_obj_add_sint(d,o,"stime",start)&&yyjson_mut_obj_add_sint(d,o,"etime",end)&&
        yyjson_mut_obj_add_int(d,o,"state",1)&&add_label(d,o,"pc_url",get(row,"pc_url"),800)&&
        add_label(d,o,"pc_cover",get(row,"pc_cover"),800)&&yyjson_mut_arr_append(rows,o);
    free(name);if(ok)seen[(*count)++]=id;return ok;
}
static yyjson_mut_val *display_activities(yyjson_mut_doc *d,yyjson_val *rows,int64_t now){
    yyjson_mut_val *items=yyjson_mut_arr(d);if(!items||!yyjson_is_arr(rows))return NULL;
    int64_t seen[ROW_MAX];size_t count=0,i,max;yyjson_val *row;
    yyjson_arr_foreach(rows,i,max,row){
        int64_t id=number(get(row,"id")),start=number(get(row,"stime")),end=number(get(row,"etime"));
        yyjson_val *state=get(row,"state");const char *st=yyjson_get_str(state);
        if(!id||!start||!end||start>now||end<now||seen_id(seen,count,id)||
          !(num_eq(state,1)||(st&&yyjson_get_len(state)==1U&&*st=='1')))continue;
        size_t len;char *title=label(get(row,"name"),110,&len,NULL),*link=url_value(get(row,"pc_url"),false);
        char a[48],b[48];
        if(!title){free(link);return NULL;}
        if(!len||!link||!iso((double)start,false,a)||!iso((double)end,false,b)){free(title);free(link);continue;}
        yyjson_mut_val *o=yyjson_mut_obj(d);
        bool ok=o&&yyjson_mut_obj_add_sint(d,o,"id",id)&&yyjson_mut_obj_add_strncpy(d,o,"title",title,len)&&
            add_label(d,o,"description",get(row,"desc"),240)&&yyjson_mut_obj_add_strcpy(d,o,"start_at",a)&&
            yyjson_mut_obj_add_strcpy(d,o,"end_at",b)&&add_url(d,o,"cover",get(row,"pc_cover"),true)&&
            yyjson_mut_obj_add_strcpy(d,o,"url",link)&&yyjson_mut_obj_add_str(d,o,"eligibility","unknown")&&yyjson_mut_arr_append(items,o);
        free(title);free(link);if(!ok)return NULL;
        seen[count++]=id;if(count>=ROW_MAX)break;
    }return items;
}
static yyjson_mut_val *activity_feed(yyjson_mut_doc *out,yyjson_val *catalog,double now,bool hit,bool stale){
    yyjson_mut_val *items=display_activities(out,get(catalog,"rows"),(int64_t)now);
    if(!items)return NULL;
    yyjson_val *fetched=get(catalog,"fetched_at"),*pages=get(catalog,"pages");
    const char *error=stale?"上游暂时不可用，显示共享缓存":yyjson_is_true(get(catalog,"partial"))?"活动目录部分页面暂不可用":NULL;
    yyjson_mut_val *o=feed(out,items,yyjson_get_num(fetched),"公开活动",stale,error);
    if(!o)return NULL;
    if(!yyjson_is_num(fetched)&&!yyjson_mut_obj_put(o,yyjson_mut_str(out,"fetched_at"),yyjson_mut_null(out)))return NULL;
    return yyjson_mut_obj_add_bool(out,o,"cache_hit",hit)&&
        (pages?yyjson_mut_obj_add_val(out,o,"pages",yyjson_val_mut_copy(out,pages)):yyjson_mut_obj_add_null(out,o,"pages"))?o:NULL;
}
static bool signature(yyjson_val *list,unsigned char out[32]){
    size_t n=yyjson_arr_size(list);
    if(n>PAGE_CAP)return false;
    int64_t *ids=malloc((n?n:1U)*sizeof(*ids));if(!ids)return false;
    size_t count=0,i,max;yyjson_val *row;
    yyjson_arr_foreach(list,i,max,row){int64_t id=positive(get(row,"id"));if(id)ids[count++]=id;}
    bool ok=vr_crypto_sha256((const unsigned char*)ids,count*sizeof(*ids),out);free(ids);return ok;
}
static yyjson_mut_val *catalog_feed(yyjson_mut_doc *out,vr_db_pool *db,const char *base,bool force,double now,const atomic_bool *flag){
    if(!base||stopped(flag))return feed(out,NULL,0,NULL,false,unavailable);
    char key[96];yyjson_doc *old=NULL,*newdoc=NULL;yyjson_mut_doc *build=NULL;yyjson_mut_val *answer=NULL;
    if(!cache_key(base,key)||!db_cache(db,key,NULL,&old,flag))goto done;
    int64_t current=(int64_t)epoch(),age=INT64_MAX;
    yyjson_val *oldroot=old?yyjson_doc_get_root(old):NULL,*fetched=get(oldroot,"fetched_at");
    if(yyjson_is_arr(get(oldroot,"rows"))&&yyjson_is_int(fetched)){
        int64_t t=positive(fetched);if(t>=0&&current>=t)age=current-t;
    }
    if(age<TTL&&(!force||age<FORCE_MIN)){answer=activity_feed(out,oldroot,now,true,false);goto done;}
    build=yyjson_mut_doc_new(NULL);if(!build)goto done;
    yyjson_mut_val *rows=yyjson_mut_arr(build),*root=yyjson_mut_obj(build);if(!rows||!root)goto done;
    int64_t seen[ROW_MAX];size_t count=0,pages=0;
    unsigned char signs[PAGE_MAX][32];size_t sign_count=0;bool partial=false;
    int64_t end=mono()+40000LL;
    for(size_t page=1;page<=PAGE_MAX;page++){
        int64_t remaining=end-mono();
        if(remaining<=0||stopped(flag)){partial=true;break;}
        char path[96];(void)snprintf(path,sizeof(path),"/x/activity/page/list?plat=1%%2C3&pn=%zu&ps=20",page);
        yyjson_doc *raw=fetch(base,path,PAGE_CAP,(long)(remaining<8000LL?remaining:8000LL),true,flag);
        yyjson_val *list=raw?list_of(raw):NULL;
        if(!list){yyjson_doc_free(raw);partial=true;break;}
        pages++;unsigned char sig[32];
        if(!signature(list,sig)){yyjson_doc_free(raw);partial=true;break;}
        bool dup=false;for(size_t i=0;i<sign_count;i++)if(!memcmp(signs[i],sig,32))dup=true;
        if(dup){yyjson_doc_free(raw);break;}
        memcpy(signs[sign_count++],sig,32);
        size_t n=yyjson_arr_size(list),i,max;yyjson_val *row;
        yyjson_arr_foreach(list,i,max,row){
            if(i>=20U)break;
            if(!append_public(build,rows,row,current,seen,&count)){partial=true;break;}
        }
        yyjson_doc_free(raw);
        if(partial||!n||(pages>=2U&&n<20U))break;
    }
    if(stopped(flag))goto done;
    if(partial&&age<STALE_MAX){answer=activity_feed(out,oldroot,now,true,true);goto done;}
    if(!pages)goto done;
    if(!yyjson_mut_obj_add_sint(build,root,"fetched_at",current)||!yyjson_mut_obj_add_val(build,root,"rows",rows)||
       !yyjson_mut_obj_add_uint(build,root,"pages",pages)||!yyjson_mut_obj_add_bool(build,root,"partial",partial)||
       !yyjson_mut_obj_add_bool(build,root,"cache_hit",false)||!yyjson_mut_obj_add_bool(build,root,"stale",false))goto done;
    yyjson_mut_doc_set_root(build,root);
    size_t length;char *serialized=yyjson_mut_write(build,0,&length);
    if(!serialized)goto done;
    if(length<=CACHE_CAP){
        if(partial||db_cache(db,key,serialized,NULL,flag))newdoc=yyjson_read(serialized,length,0);
    }
    free(serialized);
    if(newdoc)answer=activity_feed(out,yyjson_doc_get_root(newdoc),now,false,false);
done:
    yyjson_doc_free(old);yyjson_doc_free(newdoc);yyjson_mut_doc_free(build);
    return answer?answer:feed(out,NULL,0,NULL,false,unavailable);
}
unsigned int vr_bilibili_discovery(vr_db_pool *db,bool force,const atomic_bool *flag,char **body){
    *body=NULL;
    char origin[128];const char *base=configured(origin)?origin:NULL;
    double now=epoch();
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return 500U;
    yyjson_mut_val *root=yyjson_mut_obj(d);
    yyjson_mut_val *ranking=rank_feed(d,base,force,now,flag);
    yyjson_mut_val *activities=catalog_feed(d,db,base,force,now,flag);
    if(!stopped(flag)&&root&&ranking&&activities&&yyjson_mut_obj_add_val(d,root,"ranking",ranking)&&
       yyjson_mut_obj_add_val(d,root,"activities",activities)&&yyjson_mut_obj_add_str(d,root,"note",note)){
        yyjson_mut_doc_set_root(d,root);*body=yyjson_mut_write(d,0,NULL);
    }
    yyjson_mut_doc_free(d);return *body?200U:500U;
}
