#define _GNU_SOURCE
#include "videoroll/bili_subtitle_wire_adapter_draft.h"
#include "videoroll/agent_verification.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/crypto.h"
#include "videoroll/egress_policy.h"
#include "videoroll/storage.h"
#include "bili_worker_credential_sink.h"
#include <curl/curl.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unicode/utf8.h>
#include <unicode/utf16.h>
#include <unicode/uchar.h>
#include <yyjson.h>
#define SRT_MAX (12U*1024U*1024U)
#define TIMELINE_MAX (32U*1024U*1024U)
#define RESPONSE_MAX (2U*1024U*1024U)
#define API "https://api.bilibili.com"
#define MEMBER "https://member.bilibili.com"
typedef struct {char *data;size_t n,cap;} buffer;
typedef struct {char cookie[65536],csrf[1025];} secrets;
typedef struct {const char *key,*value;} field;
typedef struct {buffer body;const atomic_bool *cancel;} response;
typedef struct {const char *s;size_t n;} span;
struct vr_bili_subtitle_wire_adapter{
    vr_db_pool *db;const vr_config *cfg;char marker[37],lease[37],stage[37],fingerprint[65],binding[65];
    unsigned part;char language[3];vr_bili_subtitle_exclusive_actor actor;void *context;
    buffer srt;vr_bili_subtitle_track track;char location[4096];
    bool prepared,uploaded,pre_save_attempted;
};
static bool enabled(void){
#ifdef VR_BILI_PRODUCTION_WORKER
    return true;
#else
    return false;
#endif
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool hold(vr_error *e,const char *s){vr_error_set(e,VR_ERROR_CONFLICT,"%s",s);return false;}
static bool uuid(const char *s){unsigned char b[16];return s&&strlen(s)==36U&&vr_agent_uuid_parse(s,36,b);}
static bool digest(const char *s){if(!s||strlen(s)!=64U)return false;for(size_t i=0;i<64;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;return true;}
static bool lang(const char *s){return s&&(!strcmp(s,"zh")||!strcmp(s,"en"));}
static bool private_scope(const char *marker){
    return enabled()&&uuid(marker);
}
static void clear(buffer *b){if(b->data){vr_crypto_clear(b->data,b->n);free(b->data);}memset(b,0,sizeof(*b));}
static bool append(buffer *b,const void *data,size_t n,size_t limit){
    if(n>limit-b->n)return false;size_t needed=b->n+n+1U;
    if(needed>b->cap){size_t cap=b->cap?b->cap:4096U;while(cap<needed){if(cap>limit/2U){cap=limit+1U;break;}cap*=2U;}
        char *p=realloc(b->data,cap);if(!p)return false;b->data=p;b->cap=cap;}
    if(n)memcpy(b->data+b->n,data,n);b->n+=n;b->data[b->n]=0;return true;
}
static bool hash(const void *p,size_t n,char out[65]){
    unsigned char d[32];if(!vr_crypto_sha256(p,n,d))return false;
    for(size_t i=0;i<32U;i++)(void)snprintf(out+i*2U,3,"%02x",d[i]);vr_crypto_clear(d,sizeof(d));return true;
}
static const char *str(yyjson_val *v){const char *s=yyjson_is_str(v)?yyjson_get_str(v):NULL;return s&&strlen(s)==yyjson_get_len(v)?s:NULL;}
static bool signed_number(yyjson_val *v,int64_t *out){
    if(yyjson_is_sint(v)){*out=yyjson_get_sint(v);return true;}
    if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=(uint64_t)INT64_MAX){*out=(int64_t)yyjson_get_uint(v);return true;}return false;
}
static bool unsigned_number(yyjson_val *v,uint64_t *out){
    if(yyjson_is_uint(v)){*out=yyjson_get_uint(v);return true;}
    if(yyjson_is_sint(v)&&yyjson_get_sint(v)>=0){*out=(uint64_t)yyjson_get_sint(v);return true;}return false;
}
static bool key_owner(const char *task,const char *key){
    if(!uuid(task)||!key||strncmp(key,"v2/",3U)||strlen(key)>1024U||!vr_storage_key_valid(key,strlen(key)))return false;
    const char *category=key+3,*slash=strchr(category,'/');if(!slash)return false;
    static const char *names[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};bool known=false;
    for(size_t i=0;i<7;i++)if(strlen(names[i])==(size_t)(slash-category)&&!memcmp(category,names[i],strlen(names[i])))known=true;
    const char *owner=slash+1,*leaf=strchr(owner,'/');
    return known&&leaf&&leaf[1]&&(size_t)(leaf-owner)==36U&&!memcmp(owner,task,36U);
}
static bool timeline_matches(const char *source,const char *timeline){
    const char suffix[]="/subtitle.srt",replacement[]="/segments.json";size_t n=strlen(source),k=sizeof(suffix)-1U;
    return n>=k&&!memcmp(source+n-k,suffix,k)&&strlen(timeline)==n-k+sizeof(replacement)-1U&&
       !memcmp(source,timeline,n-k)&&!strcmp(timeline+n-k,replacement);
}
static bool fd_same(int fd,const struct stat *expected){
    struct stat a;return fstat(fd,&a)==0&&S_ISREG(a.st_mode)&&a.st_dev==expected->st_dev&&a.st_ino==expected->st_ino&&a.st_mode==expected->st_mode&&
       a.st_size==expected->st_size&&a.st_mtim.tv_sec==expected->st_mtim.tv_sec&&a.st_mtim.tv_nsec==expected->st_mtim.tv_nsec&&
       a.st_ctim.tv_sec==expected->st_ctim.tv_sec&&a.st_ctim.tv_nsec==expected->st_ctim.tv_nsec;
}
static bool read_verified(vr_bili_subtitle_wire_adapter *a,const vr_bili_subtitle_claim_view *v,const char *key,const char *sha,
    uint64_t size,size_t maximum,const atomic_bool *cancel,buffer *out,vr_error *e){
    if(!enabled()||!active(cancel)||!key_owner(v->task,key)||!digest(sha)||!size||size>maximum||
       !a->actor(a->context,v,a->lease,cancel,e))return false;
    uint64_t opened=0;int fd=vr_storage_open_file(a->cfg->storage_root,key,&opened,e);if(fd<0)return false;
    struct stat st;bool ok=false;unsigned char data[65536];
    if(opened!=size||fstat(fd,&st)!=0||!S_ISREG(st.st_mode)||(uint64_t)st.st_size!=size)goto done;
    uint64_t off=0;while(off<size&&active(cancel)){size_t want=size-off<sizeof(data)?(size_t)(size-off):sizeof(data);
       ssize_t n=pread(fd,data,want,(off_t)off);if(n<0&&errno==EINTR)continue;if(n<=0||!append(out,data,(size_t)n,maximum))goto done;off+=(uint64_t)n;}
    char computed[65];ok=off==size&&active(cancel)&&fd_same(fd,&st)&&hash(out->data,out->n,computed)&&!strcmp(computed,sha);
done:vr_crypto_clear(data,sizeof(data));(void)close(fd);if(!ok)clear(out);return ok;
}
static bool trim(span in,span *out){
    if(in.n>INT32_MAX)return false;int32_t i=0;size_t first=in.n,last=in.n;
    while(i<(int32_t)in.n){int32_t at=i;UChar32 c;U8_NEXT((const uint8_t*)in.s,i,(int32_t)in.n,c);
        if(c<0)return false;if(!u_isUWhiteSpace(c)){if(first==in.n)first=(size_t)at;last=(size_t)i;}}
    *out=(span){in.s+first,last-first};return true;
}
static const char *language_code(const char *s){
    if(!s||strlen(s)>1024U)return NULL;span t;if(!trim((span){s,strlen(s)},&t)||t.n>128U)return NULL;
    char lower[129];for(size_t i=0;i<t.n;i++){char c=t.s[i];lower[i]=c=='_'?'-':c>='A'&&c<='Z'?(char)(c-'A'+'a'):c;}lower[t.n]=0;
    if(!strcmp(lower,"en")||!strcmp(lower,"english")||!strcmp(lower,"eng")||!strncmp(lower,"en-",3))return "en";
    if(!strcmp(lower,"zh")||!strcmp(lower,"chinese")||!strcmp(lower,"cmn")||!strcmp(lower,"zh-cn")||!strcmp(lower,"zh-hans"))return "zh";return NULL;
}
static bool units(span s,uint64_t *n){
    if(s.n>INT32_MAX)return false;*n=0;
    for(int32_t i=0;i<(int32_t)s.n;){UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);if(c<0)return false;*n+=(uint64_t)U16_LENGTH(c);}
    return true;
}
static bool stamp(char out[48],uint64_t ms){
    uint64_t seconds=ms/1000U;int n=snprintf(out,48,"%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64 ",%03" PRIu64,seconds/3600U,seconds/60U%60U,seconds%60U,ms%1000U);
    return n>0&&n<48;
}
static bool cue_write(buffer *out,size_t *count,uint64_t start,uint64_t end,span text){
    char first[48],last[48],head[160];if(start>=end||!text.n||++*count>250000U||!stamp(first,start)||!stamp(last,end))return false;
    int n=snprintf(head,sizeof(head),"%zu\n%s --> %s\n",*count,first,last);
    return n>0&&(size_t)n<sizeof(head)&&append(out,head,(size_t)n,SRT_MAX)&&append(out,text.s,text.n,SRT_MAX)&&append(out,"\n\n",2U,SRT_MAX);
}
static bool preferred(UChar32 c){
    return u_isUWhiteSpace(c)||c==0xff0c||c==0x3002||c==0xff01||c==0xff1f||c==0xff1b||c==0x3001||
       c==','||c=='.'||c=='!'||c=='?'||c==';';
}
static bool cue_split(buffer *out,size_t *count,uint64_t start,uint64_t end,span text){
    uint64_t n;if(!units(text,&n))return false;if(n<=180U)return cue_write(out,count,start,end,text);
    /* A source cue is <=20k UTF-8 bytes; at worst one chunk/byte.
     * Keep finite list, exact original preferred punctuation after 90. */
    span *chunks=calloc(text.n,sizeof(*chunks));uint64_t *weights=calloc(text.n,sizeof(*weights));bool ok=false;
    if(!chunks||!weights)goto done;size_t used=0;uint64_t total=0;span rest=text;
    while(rest.n){
        size_t end_at=0,prefer=0;uint64_t length=0;int32_t i=0;
        while(i<(int32_t)rest.n){UChar32 c;U8_NEXT((const uint8_t*)rest.s,i,(int32_t)rest.n,c);if(c<0)goto done;
            unsigned k=(unsigned)U16_LENGTH(c);if(length+k>180U)break;length+=k;end_at=(size_t)i;
            if(length>=90U&&preferred(c))prefer=end_at;}
        if(end_at<rest.n&&prefer)end_at=prefer;if(!end_at)goto done;
        span chunk;if(!trim((span){rest.s,end_at},&chunk))goto done;
        if(chunk.n){uint64_t weight;if(!units(chunk,&weight)||!weight)goto done;chunks[used]=chunk;weights[used++]=weight;total+=weight;}
        rest.s+=end_at;rest.n-=end_at;
    }
    uint64_t duration=end-start;if(!used||duration<(uint64_t)used*100U||!total)goto done;
    uint64_t extra=duration-(uint64_t)used*100U,cumulative=0,from=start;
    for(size_t i=0;i<used;i++){
        cumulative+=weights[i];/* exact floor(extra*cumulative/total), without overflow */
        uint64_t fraction=extra/total*cumulative+(extra%total*cumulative)/total;
        uint64_t to=i+1U==used?end:start+100U*(i+1U)+fraction;
        if(!cue_write(out,count,from,to,chunks[i]))goto done;from=to;
    }ok=true;
done:free(chunks);free(weights);return ok;
}
static bool track_generate(const buffer *timeline,const char *legacy_target,const char *legacy_source,const char *wanted,buffer *out){
    yyjson_doc *d=yyjson_read(timeline->data,timeline->n,0);if(!d)return false;
    yyjson_val *root=yyjson_doc_get_root(d),*src=yyjson_obj_get(root,"source_language"),*tr=yyjson_obj_get(root,"target_language");
    const char *source=src?(str(src)?str(src):"auto"):str(yyjson_obj_get(yyjson_obj_get(root,"youtube_subtitle"),"language"));
    if(!source)source=legacy_source;const char *target=str(tr);
    if(!target)target=str(yyjson_obj_get(yyjson_obj_get(root,"selective_translation_profile"),"target_lang"));if(!target)target=legacy_target;
    const char *s=language_code(source),*t=language_code(target),*key=NULL;bool translated=yyjson_is_true(yyjson_obj_get(root,"translation"));
    if(!strcmp(wanted,"zh")){if(translated&&t&&!strcmp(t,"zh"))key="translated";else if(s&&!strcmp(s,"zh"))key="source";}
    else if(s&&!strcmp(s,"en"))key="source";else if(translated&&t&&!strcmp(t,"en"))key="translated";
    yyjson_val *rows=key?yyjson_obj_get(root,key):NULL,*row;size_t i,n,count=0;bool ok=false;
    if(!key){ok=true;goto done;} /* language absent, not an invalid present track */
    if(!yyjson_is_arr(rows)||yyjson_arr_size(rows)>250000U)goto done;
    yyjson_arr_foreach(rows,i,n,row){
        uint64_t start,end;const char *raw=str(yyjson_obj_get(row,"text"));span text;
        yyjson_val *sec=yyjson_obj_get(row,"secondary_text"),*conf=yyjson_obj_get(row,"confidence");
        if(!yyjson_is_obj(row)||!raw||!unsigned_number(yyjson_obj_get(row,"start_ms"),&start)||
           !unsigned_number(yyjson_obj_get(row,"end_ms"),&end)||(sec&&!yyjson_is_null(sec)&&!str(sec))||
           (conf&&!yyjson_is_null(conf)&&(!yyjson_is_num(conf)||!isfinite(yyjson_get_num(conf))))||!trim((span){raw,strlen(raw)},&text))goto done;
        if(!text.n)continue;
        /* Original independent SRT parser normalizes multiline ambiguity.
         * This source subset qualifies single-line only, preserving exact
         * to_srt -> parse_srt values and UTF16 split; hold others. */
        if(strlen(raw)>20000U||start>=end||memchr(text.s,'\n',text.n)||memchr(text.s,'\r',text.n)||!cue_split(out,&count,start,end,text))goto done;
    }
    ok=count>0U;
done:yyjson_doc_free(d);if(!ok)clear(out);return ok;
}

typedef struct {uint64_t source_size,timeline_size;char target[129],source_language[129],fingerprint[65];} material;
static bool copy_column(vr_db_result *r,size_t col,char *out,size_t cap,bool nullable){
    size_t n=0;const char *s=vr_db_result_value(r,0,col,&n);
    if(!s){if(nullable){*out=0;return true;}return false;}
    if(n>=cap||memchr(s,0,n))return false;memcpy(out,s,n);out[n]=0;return true;
}
static bool size_column(vr_db_result *r,size_t col,uint64_t max,uint64_t *out){
    const char *s=vr_db_result_value(r,0,col,NULL);char *end=NULL;errno=0;
    if(!s||!*s||*s=='-')return false;uintmax_t n=strtoumax(s,&end,10);
    if(errno||!end||*end||!n||n>max)return false;*out=(uint64_t)n;return true;
}
static bool current_material(vr_bili_subtitle_wire_adapter *a,const vr_bili_subtitle_claim_view *v,const char *state,
    const atomic_bool *cancel,material *out,vr_error *e){
    if(!enabled()||!private_scope(a->marker)||!active(cancel)||!v||!uuid(v->task)||!uuid(v->workflow)||!uuid(v->publish_stage)||
       !uuid(v->original_publish_job)||!digest(v->source_sha256)||!digest(v->timeline_sha256)||!digest(v->binding_sha256)||
       !key_owner(v->task,v->source_key)||!key_owner(v->task,v->timeline_key)||!timeline_matches(v->source_key,v->timeline_key)||v->aid<=0||v->expected_parts<1U||v->expected_parts>2U||
       !a->actor(a->context,v,a->lease,cancel,e))return false;
    char aid[32],parts[8];(void)snprintf(aid,sizeof(aid),"%" PRId64,v->aid);(void)snprintf(parts,sizeof(parts),"%u",v->expected_parts);
    const char *p[]={v->task,v->workflow,v->publish_stage,a->lease,v->original_publish_job,v->source_key,v->source_sha256,
       v->timeline_key,v->timeline_sha256,v->bvid,aid,parts,v->account,v->binding_sha256,a->marker,state};
    vr_db_result *r=NULL;bool ok=false;
    static const char sql[]="SELECT so.size_bytes::text,tl.size_bytes::text,"
       " COALESCE(CASE WHEN jsonb_typeof(w.configuration#>'{subtitle,target_lang}')='string' THEN w.configuration#>>'{subtitle,target_lang}' END,'zh'),"
       " COALESCE(CASE WHEN jsonb_typeof(w.configuration#>'{subtitle,asr_language}')='string' THEN w.configuration#>>'{subtitle,asr_language}' END,'auto'),"
       " w.configuration->'bilibili_direct_v1'->>'cookie_fingerprint' FROM vr2_bilibili_subtitle_syncs s"
       " JOIN vr2_jobs j ON j.id=s.publish_job_id AND j.task_id=s.task_id AND j.workflow_id=s.workflow_id"
       " JOIN vr2_workflows w ON w.id=s.workflow_id AND w.task_id=s.task_id JOIN tasks t ON t.id=s.task_id"
       " JOIN publish_jobs p ON p.id::text=w.configuration->'bilibili_direct_v1'->>'publish_job_id' AND p.task_id=s.task_id"
       " JOIN storage_objects so ON so.storage_key=s.source_key AND so.state='live'"
       " JOIN storage_objects tl ON tl.storage_key=$8::text AND tl.state='live'"
       " WHERE s.lease_token::text=$15::text"
       " AND t.id=$1::uuid AND t.runtime_owner='rust' AND w.id=$2::uuid AND j.id=$3::uuid AND j.stage='publish' AND j.state='succeeded'"
       " AND j.result->'native_bilibili'='true'::jsonb AND j.result->'confirmed'='true'::jsonb AND j.result->>'bvid'=$10::text"
       " AND j.result->>'aid'=$11::text AND (j.result->>'parts'=$12::text OR (j.result->>'parts'='1' AND $12::text='2' AND EXISTS("
       " SELECT 1 FROM vr2_bilibili_p2_appends pp WHERE pp.publish_job_id=j.id AND pp.state='published')))"
       " AND j.result->'publication_binding'->>'credential_sha256'=$14::text"
       " AND j.result->'publication_binding'->>'account_id' IS NOT DISTINCT FROM $13::text"
       " AND p.id=$5::uuid AND p.platform::text='bilibili' AND p.state='published'"
       " AND p.account_id IS NOT DISTINCT FROM $13::uuid AND p.bili_account_id IS NOT DISTINCT FROM p.account_id"
       " AND w.configuration->'bilibili_direct_v1'->>'account_id' IS NOT DISTINCT FROM $13::text AND p.bvid=$10::text AND p.aid=$11::text"
       " AND s.lease_token=$4::uuid AND ($16::text IS NULL AND s.state IN ('running','submitting') OR s.state=$16::text)"
       " AND isfinite(s.lease_until) AND s.lease_until>clock_timestamp() AND s.source_key=$6::text"
       " AND s.bvid=$10::text AND s.aid=$11::bigint AND s.expected_parts=$12::smallint AND (s.source_checksum IS NULL OR s.source_checksum=$7::text)"
       " AND so.checksum_sha256=$7::text AND tl.checksum_sha256=$9::text"
       " AND EXISTS(SELECT 1 FROM assets a WHERE a.task_id=t.id AND a.kind='subtitle_srt' AND a.storage_key=so.storage_key AND (a.sha256 IS NULL OR a.sha256='' OR lower(a.sha256)=so.checksum_sha256) AND (a.size_bytes IS NULL OR a.size_bytes=so.size_bytes))"
       " AND EXISTS(SELECT 1 FROM assets a WHERE a.task_id=t.id AND a.kind='segments_json' AND a.storage_key=tl.storage_key AND a.sha256=tl.checksum_sha256 AND a.size_bytes=tl.size_bytes)"
       " AND EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=so.storage_key AND r.owner_type='bilibili_subtitle' AND r.owner_id=j.id AND r.role='native_srt')"
       " AND EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=tl.storage_key AND r.owner_type='bilibili_subtitle' AND r.owner_id=j.id AND r.role='native_srt')"
       " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends x WHERE x.publish_job_id=s.publish_job_id AND (x.state IN ('queued','uploading','uploaded','submitting') OR (x.state='published' AND s.expected_parts=1)))";
    if(!vr_db_query_params(a->db,sql,16,p,&r,e)||vr_db_result_rows(r)!=1U||
       !size_column(r,0,SRT_MAX,&out->source_size)||!size_column(r,1,TIMELINE_MAX,&out->timeline_size)||
       !copy_column(r,2,out->target,sizeof(out->target),false)||!copy_column(r,3,out->source_language,sizeof(out->source_language),false)||
       !copy_column(r,4,out->fingerprint,sizeof(out->fingerprint),true)||(v->account?!digest(out->fingerprint):*out->fingerprint!=0))goto done;
    ok=active(cancel);
done:vr_db_result_free(r);return ok;
}
typedef struct {secrets *s;const char *expected;} consume;
static bool secret_copy(void *context,const char *cookie,size_t n,const char *csrf,size_t m,const char binding[65],vr_error *e){
    consume *c=context;
    if(!digest(binding)||strcmp(binding,c->expected)||!n||n>=sizeof(c->s->cookie)||m<12U||m>80U||memchr(cookie,0,n)||memchr(csrf,0,m))
        return hold(e,"Bilibili subtitle credential binding changed");
    for(size_t i=0;i<n;i++)if((unsigned char)cookie[i]<32U||(unsigned char)cookie[i]==127U)return false;
    for(size_t i=0;i<m;i++)if(!((csrf[i]>='a'&&csrf[i]<='z')||(csrf[i]>='A'&&csrf[i]<='Z')||(csrf[i]>='0'&&csrf[i]<='9')))return false;
    memcpy(c->s->cookie,cookie,n);c->s->cookie[n]=0;memcpy(c->s->csrf,csrf,m);c->s->csrf[m]=0;return true;
}
static bool credential(vr_bili_subtitle_wire_adapter *a,const vr_bili_subtitle_claim_view *v,const material *m,secrets *s,vr_error *e){
    consume c={s,v->binding_sha256};
#ifdef VR_BILI_PRODUCTION_WORKER
    (void)m;return vr_bili_followup_credential(a->db,a->cfg,v->publish_stage,a->lease,true,secret_copy,&c,e)==200;
#else
    return vr_bili_worker_consume_credential(a->db,a->cfg,a->marker,v->account,*m->fingerprint?m->fingerprint:NULL,v->binding_sha256,secret_copy,&c,e)==200;
#endif
}
static size_t receive(char *p,size_t w,size_t n,void *context){
    response *r=context;if(w&&n>SIZE_MAX/w)return 0;size_t k=w*n;return active(r->cancel)&&append(&r->body,p,k,RESPONSE_MAX)?k:0;
}
static int cancelled(void *p,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){(void)a;(void)b;(void)c;(void)d;return active(p)?0:1;}
static curl_socket_t public_socket(void *unused,curlsocktype purpose,struct curl_sockaddr *address){
    (void)unused;struct sockaddr_storage st={0};
    if(!address||purpose!=CURLSOCKTYPE_IPCXN||(size_t)address->addrlen>sizeof(st)||address->socktype!=SOCK_STREAM||(address->family!=AF_INET&&address->family!=AF_INET6))return CURL_SOCKET_BAD;
    if((address->family==AF_INET&&(size_t)address->addrlen!=sizeof(struct sockaddr_in))||(address->family==AF_INET6&&(size_t)address->addrlen!=sizeof(struct sockaddr_in6)))return CURL_SOCKET_BAD;
    memcpy(&st,&address->addr,(size_t)address->addrlen);if(!vr_egress_public_address(&st))return CURL_SOCKET_BAD;
    return socket(address->family,address->socktype,address->protocol);
}
static bool list_add(struct curl_slist **list,const char *text){struct curl_slist *x=curl_slist_append(*list,text);if(!x)return false;*list=x;return true;}
static void header_clear(struct curl_slist *list){for(struct curl_slist *p=list;p;p=p->next)if(p->data)vr_crypto_clear(p->data,strlen(p->data));curl_slist_free_all(list);}
static bool encode_fields(CURL *c,buffer *out,const field *pairs,size_t count,size_t limit){
    for(size_t i=0;i<count;i++){
        char *key=curl_easy_escape(c,pairs[i].key,0),*value=curl_easy_escape(c,pairs[i].value,0);
        bool ok=key&&value&&(!i||append(out,"&",1U,limit))&&append(out,key,strlen(key),limit)&&append(out,"=",1U,limit)&&append(out,value,strlen(value),limit);
        curl_free(key);if(value){vr_crypto_clear(value,strlen(value));curl_free(value);}if(!ok)return false;
    }return true;
}
static bool mime_text(curl_mime *mime,const char *key,const char *value){
    curl_mimepart *p=curl_mime_addpart(mime);return p&&curl_mime_name(p,key)==CURLE_OK&&curl_mime_data(p,value,CURL_ZERO_TERMINATED)==CURLE_OK;
}
typedef enum {PUBLIC_VIEW,OWNER_VIEW,UPLOAD_SRT,PRE_SAVE} endpoint;
static bool call(endpoint target,const secrets *s,const field *query,size_t nq,const field *form,size_t nf,
    const buffer *srt,const char *language,const atomic_bool *cancel,response *r,long *status,vr_error *e){
    if(!enabled()||!active(cancel)||!vr_curl_runtime_init(e))return false;
    static const char *const urls[]={API "/x/web-interface/view",MEMBER "/x/vupre/web/archive/view",API "/x/upload/web/image",API "/x/v2/dm/subtitle/draft/preSave"};
    CURL *c=curl_easy_init();curl_mime *mime=NULL;struct curl_slist *headers=NULL;
    buffer url={0},q={0},f={0},cookie={0};bool ok=false;*status=0;r->cancel=cancel;
    if(!c||!append(&url,urls[target],strlen(urls[target]),65536U)||!encode_fields(c,&q,query,nq,65536U)||
       !append(&url,"?",1U,65536U)||!append(&url,q.data,q.n,65536U)||!append(&cookie,"Cookie: ",8U,65536U)||
       !append(&cookie,s->cookie,strlen(s->cookie),65536U)||!list_add(&headers,cookie.data)||!list_add(&headers,"Referer: " MEMBER "/"))goto done;
#define SET(opt,val) do{if(curl_easy_setopt(c,opt,val)!=CURLE_OK)goto done;}while(0)
    SET(CURLOPT_URL,url.data);SET(CURLOPT_PROTOCOLS_STR,"https");SET(CURLOPT_REDIR_PROTOCOLS_STR,"https");
    SET(CURLOPT_OPENSOCKETFUNCTION,public_socket);SET(CURLOPT_FOLLOWLOCATION,0L);SET(CURLOPT_FRESH_CONNECT,1L);
    SET(CURLOPT_FORBID_REUSE,1L);SET(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);SET(CURLOPT_PROXY,"");SET(CURLOPT_NOPROXY,"*");
    SET(CURLOPT_SSL_VERIFYPEER,1L);SET(CURLOPT_SSL_VERIFYHOST,2L);SET(CURLOPT_NOSIGNAL,1L);SET(CURLOPT_TIMEOUT,45L);
    SET(CURLOPT_USERAGENT,"Mozilla/5.0 VideoRoll-Rust-V2");
    if(target==UPLOAD_SRT){
        if(!srt||!srt->n||srt->n>SRT_MAX||!lang(language)||(mime=curl_mime_init(c))==NULL||
           !mime_text(mime,"bucket","subtitle")||!mime_text(mime,"csrf",s->csrf)||!mime_text(mime,"content_type","application/x-subrip"))goto done;
        char filename[32];(void)snprintf(filename,sizeof(filename),"videoroll.%s.srt",language);curl_mimepart *part=curl_mime_addpart(mime);
        if(!part||curl_mime_name(part,"file")!=CURLE_OK||curl_mime_filename(part,filename)!=CURLE_OK||
           curl_mime_type(part,"application/x-subrip")!=CURLE_OK||curl_mime_data(part,srt->data,srt->n)!=CURLE_OK)goto done;
        SET(CURLOPT_MIMEPOST,mime);
    }else if(target==PRE_SAVE){
        if(!encode_fields(c,&f,form,nf,65536U)||!list_add(&headers,"Content-Type: application/x-www-form-urlencoded"))goto done;
        SET(CURLOPT_POSTFIELDS,f.data);SET(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)f.n);
    }else{SET(CURLOPT_HTTPGET,1L);}
    SET(CURLOPT_HTTPHEADER,headers);SET(CURLOPT_WRITEFUNCTION,receive);SET(CURLOPT_WRITEDATA,r);
    SET(CURLOPT_XFERINFOFUNCTION,cancelled);SET(CURLOPT_XFERINFODATA,cancel);SET(CURLOPT_NOPROGRESS,0L);
    /* One application call, no redirect/retry; internal transport replay
     * remains separately unqualified. */
    ok=curl_easy_perform(c)==CURLE_OK&&curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,status)==CURLE_OK;
#undef SET
done:
    if(c)curl_easy_cleanup(c);if(mime)curl_mime_free(mime);header_clear(headers);
    clear(&url);clear(&q);clear(&f);clear(&cookie);return ok;
}
static bool unique_values(yyjson_val *v,unsigned depth){
    if(depth>=127U)return false;
    if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>128U)return false;
        yyjson_val *key,*item;size_t i,n;yyjson_obj_foreach(v,i,n,key,item){
            const char *name=str(key);if(!name)return false;
            yyjson_val *prior,*ignored;size_t j,m;yyjson_obj_foreach(v,j,m,prior,ignored){
                (void)ignored;if(j>=i)break;const char *p=str(prior);if(!p||!strcmp(p,name))return false;}
            if(!unique_values(item,depth+1U))return false;
        }
    }else if(yyjson_is_arr(v)){yyjson_val *item;size_t i,n;yyjson_arr_foreach(v,i,n,item)if(!unique_values(item,depth+1U))return false;}
    else if(yyjson_is_str(v)&&!str(v))return false;
    return true;
}
static yyjson_doc *read_response(response *r,long status,int64_t *platform_code){
    *platform_code=INT64_MIN;if(status<200||status>=300||!r->body.n)return NULL;
    yyjson_doc *d=yyjson_read(r->body.data,r->body.n,0);if(!d)return NULL;
    yyjson_val *v=yyjson_doc_get_root(d);if(!yyjson_is_obj(v)||!unique_values(v,0)||!signed_number(yyjson_obj_get(v,"code"),platform_code)){yyjson_doc_free(d);return NULL;}return d;
}
static bool cids(const vr_bili_subtitle_claim_view *v,yyjson_doc *doc,bool owner,int64_t out[2]){
    yyjson_val *d=yyjson_obj_get(yyjson_doc_get_root(doc),"data"),*archive=owner?yyjson_obj_get(d,"archive"):d;
    yyjson_val *aid=yyjson_obj_get(archive,"aid"),*bv=yyjson_obj_get(archive,"bvid");int64_t n;
    if((owner||aid)&&(!signed_number(aid,&n)||n!=v->aid))return false;
    if(bv&&(!str(bv)||strcmp(str(bv),v->bvid)))return false;
    yyjson_val *pages=yyjson_obj_get(d,owner?"videos":"pages");
    if(!yyjson_is_arr(pages)||yyjson_arr_size(pages)!=v->expected_parts)return false;
    for(unsigned i=0;i<v->expected_parts;i++)if(!signed_number(yyjson_obj_get(yyjson_arr_get(pages,i),"cid"),&out[i])||out[i]<=0||(i&&out[i]==out[0]))return false;
    return true;
}
static bool actual_cids(vr_bili_subtitle_wire_adapter *a,const vr_bili_subtitle_claim_view *v,const material *m,const atomic_bool *cancel,int64_t out[2],vr_error *e){
    secrets *s=calloc(1,sizeof(*s));response r={0};yyjson_doc *doc=NULL;bool ok=false;
    if(!s||!credential(a,v,m,s,e))goto done;
    char aid[32];(void)snprintf(aid,sizeof(aid),"%" PRId64,v->aid);const field query[]={{"aid",aid}};long status=0;int64_t code;
    if(!call(PUBLIC_VIEW,s,query,1,NULL,0,NULL,NULL,cancel,&r,&status,e))goto done;
    doc=read_response(&r,status,&code);if(doc&&code==0){ok=cids(v,doc,false,out);goto done;}
    if(status!=404&&(!doc||code!=-404))goto done;
    yyjson_doc_free(doc);doc=NULL;clear(&r.body);
    material fresh={0};if(!current_material(a,v,NULL,cancel,&fresh,e))goto done;
    vr_crypto_clear(s,sizeof(*s));if(!credential(a,v,&fresh,s,e))goto done;
    if(!call(OWNER_VIEW,s,query,1,NULL,0,NULL,NULL,cancel,&r,&status,e))goto done;
    doc=read_response(&r,status,&code);ok=doc&&code==0&&cids(v,doc,true,out);
done:
    if(s){vr_crypto_clear(s,sizeof(*s));free(s);}yyjson_doc_free(doc);clear(&r.body);
    if(ok&&v->expected_parts==2){
        char cid[32];(void)snprintf(cid,sizeof(cid),"%" PRId64,out[1]);
        vr_db_result *row=NULL;
        ok=vr_db_query_params(a->db,"SELECT 1 FROM operation_inbox WHERE id=$1::uuid AND (p2_state IS NULL"
            " OR (p2_state='published' AND p2_uploaded_cid=$2::bigint))",2,(const char *[]){v->publish_stage,cid},&row,e)
            &&vr_db_result_rows(row)==1U;
        vr_db_result_free(row);
    }
    return ok;
}

static bool same_track(const vr_bili_subtitle_track *a,const vr_bili_subtitle_track *b){
    return a&&b&&a->cid==b->cid&&a->part==b->part&&a->language[2]==0&&b->language[2]==0&&
       a->track_sha256[64]==0&&b->track_sha256[64]==0&&!strcmp(a->language,b->language)&&!strcmp(a->track_sha256,b->track_sha256);
}
static bool actor_check(void *context,const vr_bili_subtitle_claim_view *v,const char *lease,const atomic_bool *cancel,vr_error *e){
    vr_bili_subtitle_wire_adapter *a=context;
    return enabled()&&a&&v&&lease&&!strcmp(lease,a->lease)&&active(cancel)&&a->actor(a->context,v,lease,cancel,e);
}
static bool verify_track(void *context,const vr_bili_subtitle_claim_view *v,vr_bili_subtitle_track *out,const atomic_bool *cancel,vr_error *e){
    vr_bili_subtitle_wire_adapter *a=context;
    if(!enabled()||!a||!v||!out||a->pre_save_attempted||a->part>=v->expected_parts||!active(cancel))return hold(e,"Bilibili subtitle actual track adapter held");
    material m={0},after={0};buffer source={0},timeline={0},track={0},other={0};bool ok=false;int64_t cids[2]={0};vr_bili_subtitle_track observed={0};
    if(!current_material(a,v,NULL,cancel,&m,e)||!read_verified(a,v,v->source_key,v->source_sha256,m.source_size,SRT_MAX,cancel,&source,e)||
       !read_verified(a,v,v->timeline_key,v->timeline_sha256,m.timeline_size,TIMELINE_MAX,cancel,&timeline,e))goto done;
    /* Verify duplicate/opaque values independently before track projection. */
    yyjson_doc *structure=yyjson_read(timeline.data,timeline.n,0);
    bool qualified=structure&&unique_values(yyjson_doc_get_root(structure),0);yyjson_doc_free(structure);
    /* Rust native_tracks validates all eligible languages before any send.
     * Qualify the other language even when this adapter owns only one. */
    if(!qualified||!track_generate(&timeline,m.target,m.source_language,a->language,&track)||
       !track_generate(&timeline,m.target,m.source_language,!strcmp(a->language,"zh")?"en":"zh",&other)||(!track.n&&!other.n))goto done;
    if(!track.n&&!a->prepared){out->absent=true;ok=true;goto done;}
    if(!track.n||!hash(track.data,track.n,observed.track_sha256)||!actual_cids(a,v,&m,cancel,cids,e)||
       !current_material(a,v,NULL,cancel,&after,e)||memcmp(&m,&after,sizeof(m)))goto done;
    observed.part=a->part;observed.cid=cids[a->part];memcpy(observed.language,a->language,3U);
    if(a->prepared&&(!same_track(&a->track,&observed)||strcmp(a->stage,v->publish_stage)||strcmp(a->binding,v->binding_sha256)||
       strcmp(a->fingerprint,m.fingerprint)))goto done;
    clear(&a->srt);a->srt=track;memset(&track,0,sizeof(track));a->track=observed;
    memcpy(a->stage,v->publish_stage,37U);memcpy(a->binding,v->binding_sha256,65U);memcpy(a->fingerprint,m.fingerprint,65U);
    a->prepared=true;*out=observed;ok=true;
done:clear(&source);clear(&timeline);clear(&track);clear(&other);return ok?true:hold(e,"Bilibili source/track/CID qualification held");
}
static bool timestamp(char out[32]){
    struct timespec t;if(clock_gettime(CLOCK_REALTIME,&t)!=0||t.tv_sec<0||(uint64_t)t.tv_sec>UINT64_MAX/1000U-1U)return false;
    int n=snprintf(out,32,"%" PRIu64,(uint64_t)t.tv_sec*1000U+(uint64_t)t.tv_nsec/1000000U);return n>0&&n<32;
}
static bool safe_bytes(const void *data,size_t length,const secrets *s){
    size_t n=strlen(s->cookie),m=strlen(s->csrf);
    if((n&&memmem(data,length,s->cookie,n))||(m&&memmem(data,length,s->csrf,m)))return false;
    size_t at=0;
    while(at<n){size_t end=at;while(end<n&&s->cookie[end]!=';')end++;
        const char *eq=memchr(s->cookie+at,'=',end-at);if(eq){const char *v=eq+1,*last=s->cookie+end;
            while(v<last&&(*v==' '||*v=='\t'))v++;while(last>v&&(last[-1]==' '||last[-1]=='\t'))last--;
            size_t k=(size_t)(last-v);if(k>=12U&&memmem(data,length,v,k))return false;}
        at=end+1U;
    }return true;
}
static bool location_valid(const char *s){
    if(!s||!*s||strnlen(s,4096U)>=4096U)return false;
    const char *path=NULL;if(!strncmp(s,"/bfs/subtitle/",14))path=s;
    else if(!strncmp(s,"https://",8)){const char *slash=strchr(s+8,'/');if(!slash)return false;
        static const char *domains[]={"i0.hdslb.com","i1.hdslb.com","i2.hdslb.com","i0.biliimg.com","i1.biliimg.com","i2.biliimg.com"};
        bool host=false;for(size_t i=0;i<sizeof(domains)/sizeof(*domains);i++)if(strlen(domains[i])==(size_t)(slash-s-8)&&!memcmp(s+8,domains[i],strlen(domains[i])))host=true;
        if(!host||strncmp(slash,"/bfs/subtitle/",14))return false;path=slash;
    }else return false;
    if(!path||!path[14]||strstr(path,".."))return false;
    for(const unsigned char *p=(const unsigned char*)path;*p;p++)if(!((*p>='a'&&*p<='z')||(*p>='A'&&*p<='Z')||(*p>='0'&&*p<='9')||*p=='/'||*p=='-'||*p=='_'||*p=='.'))return false;
    return true;
}
static bool matched(vr_bili_subtitle_wire_adapter *a,const vr_bili_subtitle_claim_view *v,const vr_bili_subtitle_track *t){
    return a&&v&&a->prepared&&same_track(&a->track,t)&&!strcmp(a->stage,v->publish_stage)&&!strcmp(a->binding,v->binding_sha256);
}
static bool upload_track(void *context,const vr_bili_subtitle_claim_view *v,const vr_bili_subtitle_track *t,char location[4096],
    const atomic_bool *cancel,vr_error *e){
    vr_bili_subtitle_wire_adapter *a=context;
    if(!enabled()||!location||!matched(a,v,t)||a->uploaded||a->pre_save_attempted||!active(cancel))return hold(e,"Bilibili subtitle preparatory wire held");
    secrets *s=calloc(1,sizeof(*s));response r={0};material m={0};yyjson_doc *doc=NULL;bool ok=false;char sha[65],clock[32];
    if(!s||!hash(a->srt.data,a->srt.n,sha)||strcmp(sha,t->track_sha256)||!current_material(a,v,"running",cancel,&m,e)||
       strcmp(m.fingerprint,a->fingerprint)||!credential(a,v,&m,s,e)||!safe_bytes(a->srt.data,a->srt.n,s)||!timestamp(clock)||
       !a->actor(a->context,v,a->lease,cancel,e))goto done;
    const field query[]={{"csrf",s->csrf},{"t",clock}};long status;int64_t code;
    if(!call(UPLOAD_SRT,s,query,2,NULL,0,&a->srt,t->language,cancel,&r,&status,e))goto done;
    doc=read_response(&r,status,&code);if(!doc||code)goto done;
    const char *actual=str(yyjson_obj_get(yyjson_obj_get(yyjson_doc_get_root(doc),"data"),"location"));
    if(!location_valid(actual)||!safe_bytes(actual,strlen(actual),s))goto done;
    memcpy(a->location,actual,strlen(actual)+1U);memcpy(location,actual,strlen(actual)+1U);a->uploaded=true;ok=true;
done:if(s){vr_crypto_clear(s,sizeof(*s));free(s);}yyjson_doc_free(doc);clear(&r.body);return ok?true:hold(e,"Bilibili subtitle preparatory upload not confirmed");
}
static bool inflight(vr_bili_subtitle_wire_adapter *a,const vr_bili_subtitle_claim_view *v,const vr_bili_subtitle_track *t,vr_error *e){
    char cid[32];(void)snprintf(cid,sizeof(cid),"%" PRId64,t->cid);
    const char *p[]={v->publish_stage,a->lease,cid,t->language,t->track_sha256,v->source_sha256,a->marker};
    vr_db_result *r=NULL;bool ok=vr_db_query_params(a->db,"SELECT EXISTS(SELECT 1 FROM vr2_bilibili_subtitle_syncs"
       " WHERE publish_job_id=$1::uuid AND lease_token=$2::uuid AND state='submitting' AND isfinite(lease_until) AND lease_until>clock_timestamp()"
       " AND inflight_cid=$3::bigint AND inflight_lan=$4::text AND inflight_checksum=$5::text AND source_checksum=$6::text)"
       " AND $2::uuid::text=$7::text",
       7,p,&r,e)&&vr_db_result_rows(r)==1U;
    const char *value=ok?vr_db_result_value(r,0,0,NULL):NULL;ok=value&&!strcmp(value,"t");vr_db_result_free(r);return ok;
}
static bool pre_save(void *context,const vr_bili_subtitle_claim_view *v,const vr_bili_subtitle_track *t,const char *location,
    const atomic_bool *cancel,vr_error *e){
    vr_bili_subtitle_wire_adapter *a=context;
    if(!enabled()||!matched(a,v,t)||!a->uploaded||a->pre_save_attempted||!location_valid(location)||strcmp(location,a->location))
        return hold(e,"Bilibili subtitle exact preSave marker held");
    /* Once B162 durable preSave marker is delivered, one-use even if
     * the final proof/credential fails. No replay on false/timeout. */
    a->pre_save_attempted=true;
    secrets *s=calloc(1,sizeof(*s));response r={0};material m={0};yyjson_doc *doc=NULL;bool ok=false;
    char clock[32],aid[32],cid[32],files[4200];
    if(!s||!current_material(a,v,"submitting",cancel,&m,e)||strcmp(m.fingerprint,a->fingerprint)||
       !inflight(a,v,t,e)||!credential(a,v,&m,s,e)||!safe_bytes(location,strlen(location),s)||!timestamp(clock)||
       !active(cancel)||!a->actor(a->context,v,a->lease,cancel,e))goto done;
    int n=snprintf(files,sizeof(files),"[{\"url\":\"%s\",\"lan\":\"%s\",\"subtitle_id\":0}]",location,t->language);
    if(n<=0||(size_t)n>=sizeof(files))goto done;
    (void)snprintf(aid,sizeof(aid),"%" PRId64,v->aid);(void)snprintf(cid,sizeof(cid),"%" PRId64,t->cid);
    const field query[]={{"csrf",s->csrf},{"t",clock}},form[]={{"oid",cid},{"aid",aid},{"type","1"},{"csrf",s->csrf},{"files",files}};
    long status;int64_t code;
    if(!call(PRE_SAVE,s,query,2,form,5,NULL,NULL,cancel,&r,&status,e))goto done;
    doc=read_response(&r,status,&code);ok=doc&&code==0;
done:if(s){vr_crypto_clear(s,sizeof(*s));free(s);}yyjson_doc_free(doc);clear(&r.body);vr_crypto_clear(files,sizeof(files));
    return ok?true:hold(e,"Bilibili subtitle preSave outcome uncertain; verify before retry");
}
bool vr_bili_subtitle_wire_adapter_new(vr_db_pool *db,const vr_config *cfg,const char *marker,const char *lease,
    unsigned part,const char *language,vr_bili_subtitle_exclusive_actor actor,void *context,vr_bili_subtitle_wire_adapter **out,vr_error *e){
    if(!enabled()||!out||*out||!db||!cfg||!cfg->native_bilibili_allowed||!cfg->native_bilibili_subtitles||!cfg->storage_root||!*cfg->storage_root||
       (cfg->native_bilibili_api_base&&strcmp(cfg->native_bilibili_api_base,API)&&strcmp(cfg->native_bilibili_api_base,API "/"))||
       !private_scope(marker)||!uuid(lease)||part>1U||!lang(language)||!actor)return hold(e,"Bilibili subtitle wire registry authority unavailable");
    vr_bili_subtitle_wire_adapter *a=calloc(1,sizeof(*a));if(!a)return false;
    a->db=db;a->cfg=cfg;a->part=part;a->actor=actor;a->context=context;memcpy(a->marker,marker,37U);memcpy(a->lease,lease,37U);memcpy(a->language,language,3U);*out=a;return true;
}
bool vr_bili_subtitle_wire_adapter_bind(vr_bili_subtitle_wire_adapter *a,vr_bili_subtitle_track_operator *op,vr_error *e){
    if(!enabled()||!a||!op||op->context||op->exclusive_owner||op->verify_track||op->upload_track||op->pre_save)return hold(e,"Bilibili subtitle wire adapter not qualified");
    *op=(vr_bili_subtitle_track_operator){actor_check,verify_track,upload_track,pre_save,a};return true;
}
void vr_bili_subtitle_wire_adapter_free(vr_bili_subtitle_wire_adapter *a){
    if(a){clear(&a->srt);vr_crypto_clear(a,sizeof(*a));free(a);}
}
