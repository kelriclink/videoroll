#include "videoroll/youtube_source_provider_result.h"
#include "yyjson.h"
#include <expat.h>
#include <unicode/utf8.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <limits.h>

#define FLAT_CAP (20U*1024U*1024U)
#define RSS_CAP (2U*1024U*1024U)
#define ITEM_CAP 200000U
#define HASH_PROBE_CAP 1024U
#define TEXT_CAP 8192U
#define ATOM "http://www.w3.org/2005/Atom"
#define YT "http://www.youtube.com/xml/schemas/2015"
typedef struct {const char *s;size_t n;} span;
typedef struct {
    vr_youtube_subscription_item *items;size_t count,capacity;
    char (*keys)[12];size_t slots,seen;
} accumulator;
typedef enum {DATE_NONE,DATE_OK,DATE_HOLD} date_result;
typedef enum {SEEN_NEW,SEEN_DUP,SEEN_HOLD,SEEN_ERROR} seen_result;
static bool active(const atomic_bool *cancel){return !cancel||!atomic_load(cancel);}
static vr_source_provider_outcome result(vr_source_provider_outcome state,const char *message,const char **detail){
    if(detail)*detail=message;
    return state;
}
static bool equal(span s,const char *v){return s.n==strlen(v)&&!memcmp(s.s,v,s.n);}
static bool utf8(const unsigned char *s,size_t n){
    if((!s&&n)||n>(size_t)INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 c;U8_NEXT(s,i,(int32_t)n,c);if(c<0)return false;}
    return true;
}
static bool white(UChar32 c){return(c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
    (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;}
static span trim(span s){
    int32_t first=-1,last=0;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t at=i;UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);
        if(c<0)return (span){s.s,0};
        if(!white(c)){if(first<0)first=at;last=i;}
    }
    return first<0?(span){s.s,0}:(span){s.s+first,(size_t)(last-first)};
}
static bool id_valid(span id){
    if(id.n!=11U)return false;
    for(size_t i=0;i<11U;i++){
        unsigned char c=(unsigned char)id.s[i];
        if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'))return false;
    }
    return true;
}
static uint64_t id_hash(const char *p){
    uint64_t h=UINT64_C(14695981039346656037);
    for(size_t i=0;i<11U;i++){h^=(unsigned char)p[i];h*=UINT64_C(1099511628211);}
    return h;
}
static bool rehash(accumulator *a,size_t slots){
    char (*keys)[12]=calloc(slots,sizeof(*keys));if(!keys)return false;
    for(size_t i=0;i<a->slots;i++)if(a->keys[i][0]){
        size_t pos=(size_t)(id_hash(a->keys[i])&(uint64_t)(slots-1U));
        size_t probes=0;
        while(keys[pos][0]){
            if(++probes>HASH_PROBE_CAP){free(keys);return false;}
            pos=(pos+1U)&(slots-1U);
        }
        memcpy(keys[pos],a->keys[i],12U);
    }
    free(a->keys);a->keys=keys;a->slots=slots;return true;
}
static seen_result remember(accumulator *a,span id){
    if(!a->slots&&!rehash(a,1024U))return SEEN_ERROR;
    size_t pos=(size_t)(id_hash(id.s)&(uint64_t)(a->slots-1U));
    size_t probes=0;
    while(a->keys[pos][0]){
        if(!memcmp(a->keys[pos],id.s,11U))return SEEN_DUP;
        if(++probes>HASH_PROBE_CAP)return SEEN_HOLD;
        pos=(pos+1U)&(a->slots-1U);
    }
    if(a->seen>=ITEM_CAP)return SEEN_HOLD;
    if((a->seen+1U)*10U>=a->slots*7U){
        if(!rehash(a,a->slots*2U))return SEEN_ERROR;
        pos=(size_t)(id_hash(id.s)&(uint64_t)(a->slots-1U));
        probes=0;
        while(a->keys[pos][0]){
            if(++probes>HASH_PROBE_CAP)return SEEN_HOLD;
            pos=(pos+1U)&(a->slots-1U);
        }
    }
    memcpy(a->keys[pos],id.s,11U);a->keys[pos][11]=0;++a->seen;return SEEN_NEW;
}
static bool append(accumulator *a,span id,bool dated,int64_t epoch,uint32_t ns){
    if(a->count==a->capacity){
        size_t cap=a->capacity?a->capacity*2U:128U;
        if(cap>ITEM_CAP)cap=ITEM_CAP;
        if(cap<=a->count)return false;
        vr_youtube_subscription_item *data=realloc(a->items,cap*sizeof(*data));if(!data)return false;
        a->items=data;a->capacity=cap;
    }
    vr_youtube_subscription_item *item=&a->items[a->count++];
    memset(item,0,sizeof(*item));memcpy(item->id,id.s,11U);
    item->has_date=dated;item->epoch=epoch;item->nanoseconds=ns;return true;
}
static void clear(accumulator *a){free(a->items);free(a->keys);memset(a,0,sizeof(*a));}
void vr_source_provider_feed_clear(vr_source_provider_feed *f){if(f){free(f->items);*f=(vr_source_provider_feed){0};}}

/* Proleptic Gregorian arithmetic avoids time_t/libc normalization and
 * permits explicit distinction of invalid Chrono vs valid but unqualified
 * dates outside B130's four-digit UTC range. */
static bool valid_date(int y,unsigned m,unsigned d){
    static const unsigned days[]={31U,28U,31U,30U,31U,30U,31U,31U,30U,31U,30U,31U};
    if(m<1U||m>12U||d<1U)return false;
    unsigned end=days[m-1U];if(m==2U&&y%4==0&&(y%100!=0||y%400==0))++end;
    return d<=end;
}
static int64_t civil_days(int y,unsigned m,unsigned d){
    int64_t year=y;year-=m<=2U;
    int64_t era=(year>=0?year:year-399)/400;
    unsigned yoe=(unsigned)(year-era*400),mp=m>2U?m-3U:m+9U;
    unsigned doy=(153U*mp+2U)/5U+d-1U;
    unsigned doe=yoe*365U+yoe/4U-yoe/100U+doy;
    return era*146097+(int64_t)doe-719468;
}
static bool conventional(int64_t epoch){
    return epoch>=civil_days(1,1U,1U)*86400&&epoch<=civil_days(9999,12U,31U)*86400+86399;
}
static date_result chrono_epoch(int64_t epoch){
    if(epoch<civil_days(-262143,1U,1U)*86400||epoch>civil_days(262142,12U,31U)*86400+86399)return DATE_NONE;
    return conventional(epoch)?DATE_OK:DATE_HOLD;
}
static bool digits(span s,size_t at,size_t n,unsigned *out){
    if(at>s.n||n>s.n-at)return false;
    unsigned v=0;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)s.s[at+i];if(c<'0'||c>'9')return false;
        v=v*10U+(unsigned)(c-'0');
    }
    *out=v;return true;
}
static date_result compact_date(span s,int64_t *epoch){
    unsigned y,m,d;
    if(s.n!=8U||!digits(s,0,4,&y)||!digits(s,4,2,&m)||!digits(s,6,2,&d)){
        /* Chrono numeric-width/signed/whitespace year forms outside fixed
         * YYYYMMDD are held, not silently downgraded to undated. */
        span candidate=trim(s);
        size_t start=candidate.n&&(candidate.s[0]=='+'||candidate.s[0]=='-')?1U:0U;
        bool plausible=candidate.n>start;
        for(size_t i=start;i<candidate.n;i++)if(candidate.s[i]<'0'||candidate.s[i]>'9')plausible=false;
        return plausible?DATE_HOLD:DATE_NONE;
    }
    if(!valid_date((int)y,m,d))return DATE_NONE;
    *epoch=civil_days((int)y,m,d)*86400;
    return conventional(*epoch)?DATE_OK:DATE_HOLD;
}
static date_result rfc3339(span s,int64_t *epoch,uint32_t *ns){
    if(s.n<20U||s.s[4]!='-'||s.s[7]!='-'||(s.s[10]!='T'&&s.s[10]!='t'&&s.s[10]!=' ')||
       s.s[13]!=':'||s.s[16]!=':')return DATE_NONE;
    unsigned y,m,d,h,min,sec;
    if(!digits(s,0U,4U,&y)||!digits(s,5U,2U,&m)||!digits(s,8U,2U,&d)||
       !digits(s,11U,2U,&h)||!digits(s,14U,2U,&min)||!digits(s,17U,2U,&sec)||
       !valid_date((int)y,m,d)||h>23U||min>59U||sec>60U)return DATE_NONE;
    size_t i=19U,count=0;uint32_t nanos=0;
    if(s.s[i]=='.'){
        ++i;
        while(i<s.n&&s.s[i]>='0'&&s.s[i]<='9'){
            if(count<9U)nanos=nanos*10U+(uint32_t)(s.s[i]-'0');
            ++count;++i;
        }
        if(!count)return DATE_NONE;
        while(count<9U){nanos*=10U;++count;}
    }
    int sign=0;unsigned oh=0,om=0;
    if(i+1U==s.n&&(s.s[i]=='Z'||s.s[i]=='z'))++i;
    else{
        if(i>=s.n)return DATE_NONE;
        if(s.s[i]=='+'||s.s[i]=='-'){sign=s.s[i++]=='+'?1:-1;}
        else if(s.n-i>=3U&&!memcmp(s.s+i,"\xe2\x88\x92",3U)){sign=-1;i+=3U;}
        else return DATE_NONE;
        if(s.n-i!=5U||s.s[i+2U]!=':'||!digits(s,i,2U,&oh)||!digits(s,i+3U,2U,&om)||oh>23U||om>59U)return DATE_NONE;
        i+=5U;
    }
    if(i!=s.n)return DATE_NONE;
    /* Chrono permits leap nanos >=1e9, B130 intentionally cannot represent. */
    if(sec==60U)return DATE_HOLD;
    *epoch=civil_days((int)y,m,d)*86400+(int64_t)h*3600+(int64_t)min*60+(int64_t)sec-
        (int64_t)sign*((int64_t)oh*3600+(int64_t)om*60);
    *ns=nanos;
    return conventional(*epoch)?DATE_OK:DATE_HOLD;
}
static yyjson_val *last(yyjson_val *obj,const char *name){
    if(!yyjson_is_obj(obj))return NULL;
    yyjson_val *key,*val,*found=NULL;size_t i,n;
    yyjson_obj_foreach(obj,i,n,key,val){
        if(yyjson_get_len(key)==strlen(name)&&!memcmp(yyjson_get_str(key),name,strlen(name)))found=val;
    }
    return found;
}
static span str(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){"",0};}
static bool integer(yyjson_val *v,int64_t *n){
    if(yyjson_is_sint(v)){*n=yyjson_get_sint(v);return true;}
    if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX){*n=(int64_t)yyjson_get_uint(v);return true;}
    return false;
}
static date_result flat_date(yyjson_val *obj,int64_t *epoch){
    static const char *const seconds[]={"timestamp","release_timestamp"},*const dates[]={"upload_date","release_date"};
    for(size_t i=0;i<2U;i++){
        int64_t ts;if(integer(last(obj,seconds[i]),&ts)){
            date_result d=chrono_epoch(ts);
            if(d!=DATE_NONE){*epoch=ts;return d;}
        }
    }
    for(size_t i=0;i<2U;i++){
        yyjson_val *v=last(obj,dates[i]);
        if(yyjson_is_str(v)){date_result d=compact_date(str(v),epoch);if(d!=DATE_NONE)return d;}
    }
    return DATE_NONE;
}
static bool depth(span s){
    unsigned d=0;bool quote=false,esc=false;
    for(size_t i=0;i<s.n;i++){
        char c=s.s[i];
        if(quote){if(esc)esc=false;else if(c=='\\')esc=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;
        else if(c=='{'||c=='['){if(++d>127U)return false;}
        else if(c=='}'||c==']'){if(d)--d;}
    }
    return true;
}
static vr_source_provider_outcome flat(const vr_source_provider_delivery *input,const vr_source_provider_cutoff *cutoff,
    const atomic_bool *cancel,accumulator *a,const char **detail){
    if(input->body_length>FLAT_CAP)return result(VR_SOURCE_PROVIDER_FAILED,"YouTube feed exceeded size budget",detail);
    if(!utf8(input->body,input->body_length))return result(VR_SOURCE_PROVIDER_FAILED,"yt-dlp returned non-UTF8 metadata",detail);
    size_t pos=0;
    while(pos<input->body_length){
        if(!active(cancel))return result(VR_SOURCE_PROVIDER_HELD,"synthetic source decoding interrupted",detail);
        const char *p=(const char*)input->body+pos,*end=memchr(p,'\n',input->body_length-pos);
        size_t n=end?(size_t)(end-p):input->body_length-pos;
        pos+=n+(end?1U:0U);
        span line={p,n};
        if(!depth(line))continue; /* original serde Value recursion bound */
        yyjson_read_err parse_error={0};
        yyjson_doc *doc=yyjson_read_opts((char*)p,n,0,NULL,&parse_error);
        if(!doc){
            if(parse_error.code==YYJSON_READ_ERROR_MEMORY_ALLOCATION)
                return result(VR_SOURCE_PROVIDER_INTERNAL,"YouTube JSONL allocation failed",detail);
            continue; /* original skips malformed JSON lines */
        }
        yyjson_val *root=yyjson_doc_get_root(doc);
        span id=str(last(root,"id")),live=str(last(root,"live_status"));int64_t epoch=0;
        if(id_valid(id)&&!equal(live,"is_live")&&!equal(live,"is_upcoming")){
            date_result d=flat_date(root,&epoch);
            if(d==DATE_HOLD){yyjson_doc_free(doc);return result(VR_SOURCE_PROVIDER_HELD,"YouTube flat date outside qualified range",detail);}
            bool dated=d==DATE_OK;
            if(!cutoff||!cutoff->present||(dated&&epoch>cutoff->epoch)){
                /* Flat timestamps have zero nanos, so equality rejects any
                 * nonnegative cutoff nanos. Dedup AFTER cutoff as Rust. */
                seen_result remembered=remember(a,id);
                if(remembered==SEEN_HOLD){yyjson_doc_free(doc);return result(VR_SOURCE_PROVIDER_HELD,"YouTube feed candidate bound",detail);}
                if(remembered==SEEN_ERROR||(remembered==SEEN_NEW&&!append(a,id,dated,epoch,0U))){
                    yyjson_doc_free(doc);return result(VR_SOURCE_PROVIDER_INTERNAL,"YouTube feed allocation failed",detail);
                }
            }
        }
        yyjson_doc_free(doc);
    }
    return VR_SOURCE_PROVIDER_OK;
}

typedef struct {bool element,text,blocked,overflow;size_t n;char buf[TEXT_CAP+1U];} capture;
typedef struct {
    XML_Parser parser;
    accumulator *a;
    const atomic_bool *cancel;
    unsigned depth;
    size_t nodes;
    bool root_atom,entry,invalid_date;
    capture id,date,*field;
    vr_source_provider_outcome state;
    const char *detail;
} rss_state;
static void stop(rss_state *s,vr_source_provider_outcome code,const char *detail){
    if(s->state==VR_SOURCE_PROVIDER_OK){s->state=code;s->detail=detail;XML_StopParser(s->parser,XML_FALSE);}
}
static bool rss_budget(rss_state *s){
    if(!active(s->cancel)){stop(s,VR_SOURCE_PROVIDER_HELD,"synthetic RSS decoding interrupted");return false;}
    if(++s->nodes>400000U){stop(s,VR_SOURCE_PROVIDER_HELD,"RSS node budget");return false;}
    return true;
}
static void barrier(rss_state *s){if(s->field&&s->depth==3U)s->field->blocked=true;}
static void XMLCALL start(void *arg,const XML_Char *name,const XML_Char **atts){
    (void)atts;rss_state *s=arg;if(!rss_budget(s))return;
    barrier(s);
    if(++s->depth>128U){stop(s,VR_SOURCE_PROVIDER_HELD,"RSS depth budget");return;}
    if(s->depth==1U)s->root_atom=!strcmp(name,ATOM "\x1f" "feed");
    if(!s->root_atom)return;
    if(s->depth==2U){
        s->entry=!strcmp(name,ATOM "\x1f" "entry");
        if(s->entry){memset(&s->id,0,sizeof(s->id));memset(&s->date,0,sizeof(s->date));s->field=NULL;}
    }else if(s->entry&&s->depth==3U){
        if(!s->id.element&&!strcmp(name,YT "\x1f" "videoId")){s->id.element=true;s->field=&s->id;}
        else if(!s->date.element&&!strcmp(name,ATOM "\x1f" "published")){s->date.element=true;s->field=&s->date;}
    }
}
static void XMLCALL chars(void *arg,const XML_Char *text,int length){
    rss_state *s=arg;
    if(!active(s->cancel)){stop(s,VR_SOURCE_PROVIDER_HELD,"synthetic RSS decoding interrupted");return;}
    if(!s->field||s->depth!=3U||s->field->blocked||length<=0)return;
    capture *c=s->field;c->text=true;size_t n=(size_t)length;
    if(n>TEXT_CAP-c->n){c->overflow=true;return;}
    if(c->overflow)return;
    memcpy(c->buf+c->n,text,n);c->n+=n;c->buf[c->n]=0;
}
static void XMLCALL comment(void *arg,const XML_Char *text){
    (void)text;rss_state *s=arg;if(rss_budget(s))barrier(s);
}
static void XMLCALL instruction(void *arg,const XML_Char *target,const XML_Char *data){
    (void)target;(void)data;rss_state *s=arg;if(rss_budget(s))barrier(s);
}
static void XMLCALL cdata_start(void *arg){
    rss_state *s=arg;
    /* roxmltree appends even an empty CDATA text node. Expat may emit no
     * character callback for it; preserve the Some(\"\") distinction. */
    if(s->field&&s->depth==3U&&!s->field->blocked)s->field->text=true;
}
static void entry_finish(rss_state *s){
    if(s->invalid_date||!s->id.text)return;
    if(s->id.overflow){stop(s,VR_SOURCE_PROVIDER_HELD,"RSS video ID text outside bound");return;}
    span id=trim((span){s->id.buf,s->id.n});if(!id_valid(id))return;
    /* Original remembers ID BEFORE checking published node/text. An
     * undated first duplicate suppresses later date-bearing duplicates. */
    seen_result unique=remember(s->a,id);
    if(unique==SEEN_DUP)return;
    if(unique==SEEN_HOLD){stop(s,VR_SOURCE_PROVIDER_HELD,"RSS candidate bound");return;}
    if(unique==SEEN_ERROR){stop(s,VR_SOURCE_PROVIDER_INTERNAL,"RSS allocation failed");return;}
    if(!s->date.text)return;
    if(s->date.overflow){stop(s,VR_SOURCE_PROVIDER_HELD,"RSS date text outside bound");return;}
    int64_t epoch=0;uint32_t nano=0;
    date_result parsed=rfc3339(trim((span){s->date.buf,s->date.n}),&epoch,&nano);
    /* Original builds the entire XML tree before interpreting any entries.
     * Continue syntax validation after an invalid published date, so a
     * malformed suffix still yields original invalid XML first. */
    if(parsed==DATE_NONE){s->invalid_date=true;return;}
    if(parsed==DATE_HOLD){stop(s,VR_SOURCE_PROVIDER_HELD,"YouTube RSS date outside qualified range");return;}
    if(!append(s->a,id,true,epoch,nano))stop(s,VR_SOURCE_PROVIDER_INTERNAL,"RSS allocation failed");
}
static void XMLCALL end(void *arg,const XML_Char *name){
    (void)name;rss_state *s=arg;
    if(!active(s->cancel)){stop(s,VR_SOURCE_PROVIDER_HELD,"synthetic RSS decoding interrupted");return;}
    if(s->depth==3U)s->field=NULL;
    if(s->depth==2U&&s->entry){entry_finish(s);s->entry=false;}
    if(s->depth)--s->depth;
}
static void XMLCALL declaration(void *arg,const XML_Char *version,const XML_Char *encoding,int standalone){
    (void)standalone;
    if((version&&strcmp(version,"1.0"))||(encoding&&strcasecmp(encoding,"UTF-8")&&strcasecmp(encoding,"UTF8")))
        stop(arg,VR_SOURCE_PROVIDER_HELD,"RSS XML declaration outside qualified UTF-8 envelope");
}
static void XMLCALL doctype(void *arg,const XML_Char *name,const XML_Char *system,
    const XML_Char *pub,int internal){
    (void)name;(void)system;(void)pub;(void)internal;
    stop(arg,VR_SOURCE_PROVIDER_HELD,"RSS DTD forbidden");
}
static int XMLCALL external(XML_Parser p,const XML_Char *context,const XML_Char *base,
    const XML_Char *system,const XML_Char *pub){
    (void)context;(void)base;(void)system;(void)pub;
    rss_state *s=XML_GetUserData(p);if(s)stop(s,VR_SOURCE_PROVIDER_HELD,"RSS external entity forbidden");
    return XML_STATUS_ERROR;
}
static vr_source_provider_outcome rss(const vr_source_provider_delivery *input,const atomic_bool *cancel,
    accumulator *a,const char **detail){
    if(input->body_length>RSS_CAP)return result(VR_SOURCE_PROVIDER_FAILED,"YouTube RSS exceeded size budget",detail);
    if(!utf8(input->body,input->body_length))return result(VR_SOURCE_PROVIDER_FAILED,"YouTube RSS non-UTF8",detail);
    rss_state state={.a=a,.cancel=cancel};
    state.parser=XML_ParserCreateNS("UTF-8",'\x1f');
    if(!state.parser)return result(VR_SOURCE_PROVIDER_INTERNAL,"RSS parser allocation failed",detail);
    XML_SetUserData(state.parser,&state);
    XML_SetElementHandler(state.parser,start,end);
    XML_SetCharacterDataHandler(state.parser,chars);
    XML_SetStartCdataSectionHandler(state.parser,cdata_start);
    XML_SetCommentHandler(state.parser,comment);
    XML_SetProcessingInstructionHandler(state.parser,instruction);
    XML_SetXmlDeclHandler(state.parser,declaration);
    XML_SetStartDoctypeDeclHandler(state.parser,doctype);
    XML_SetExternalEntityRefHandler(state.parser,external);
    if(!XML_SetParamEntityParsing(state.parser,XML_PARAM_ENTITY_PARSING_NEVER)){
        XML_ParserFree(state.parser);return result(VR_SOURCE_PROVIDER_HELD,"RSS entity parser policy unavailable",detail);
    }
    const char *body=input->body?(const char*)input->body:"";
    enum XML_Status parsed=XML_Parse(state.parser,body,(int)input->body_length,XML_TRUE);
    enum XML_Error xml_error=XML_GetErrorCode(state.parser);
    XML_ParserFree(state.parser);
    if(state.state!=VR_SOURCE_PROVIDER_OK)return result(state.state,state.detail,detail);
    if(xml_error==XML_ERROR_NO_MEMORY)return result(VR_SOURCE_PROVIDER_INTERNAL,"RSS parser allocation failed",detail);
    if(parsed!=XML_STATUS_OK||state.depth)return result(VR_SOURCE_PROVIDER_FAILED,"invalid YouTube RSS XML",detail);
    if(!state.root_atom)return result(VR_SOURCE_PROVIDER_FAILED,"YouTube RSS response is not an Atom feed",detail);
    if(state.invalid_date)return result(VR_SOURCE_PROVIDER_FAILED,"invalid YouTube RSS published date",detail);
    return VR_SOURCE_PROVIDER_OK;
}
vr_source_provider_outcome vr_source_provider_decode(const vr_source_provider_delivery *input,
    const vr_source_provider_cutoff *cutoff,const atomic_bool *cancel,vr_source_provider_feed *out,const char **detail){
    if(detail)*detail=NULL;
    if(!input||!out||out->items||out->count)return result(VR_SOURCE_PROVIDER_HELD,"provider result ownership is invalid",detail);
    if(!active(cancel))return result(VR_SOURCE_PROVIDER_HELD,"synthetic source decoding interrupted",detail);
    if((input->kind!=VR_SOURCE_PROVIDER_FLAT&&input->kind!=VR_SOURCE_PROVIDER_RSS)||
       (!input->body&&input->body_length)||(cutoff&&cutoff->present&&
          (cutoff->nanoseconds>=1000000000U||input->kind!=VR_SOURCE_PROVIDER_FLAT)))
        return result(VR_SOURCE_PROVIDER_HELD,"provider result shape outside bounds",detail);
    if(!input->transfer_completed)return result(VR_SOURCE_PROVIDER_FAILED,"YouTube source feed transfer failed",detail);
    if(input->kind==VR_SOURCE_PROVIDER_FLAT&&input->process_exit_code!=0)
        return result(VR_SOURCE_PROVIDER_FAILED,"yt-dlp source scan returned failure",detail);
    if(input->kind==VR_SOURCE_PROVIDER_RSS&&(input->http_status<200U||input->http_status>=300U))
        return result(VR_SOURCE_PROVIDER_FAILED,"YouTube RSS request failed",detail);
    accumulator a={0};
    vr_source_provider_outcome state=input->kind==VR_SOURCE_PROVIDER_FLAT?flat(input,cutoff,cancel,&a,detail):rss(input,cancel,&a,detail);
    if(state==VR_SOURCE_PROVIDER_OK&&!active(cancel))state=result(VR_SOURCE_PROVIDER_HELD,"synthetic source decoding interrupted",detail);
    if(state==VR_SOURCE_PROVIDER_OK){out->items=a.items;out->count=a.count;a.items=NULL;}
    clear(&a);return state;
}
bool vr_youtube_subscription_provider_event(vr_youtube_subscription_due *claim,vr_youtube_subscription_phase phase,
    const vr_source_provider_delivery *input,const atomic_bool *cancel,vr_source_provider_outcome *outcome,vr_error *e){
    if(outcome)*outcome=VR_SOURCE_PROVIDER_HELD;
#if !defined(VR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY) || VR_YOUTUBE_SUBSCRIPTION_DUE_REVIEWED_FIXTURE_ONLY != 1
    (void)claim;(void)phase;(void)input;(void)cancel;
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouTube synthetic provider continuation not enabled");return false;
#else
    if(!claim||!input||!outcome||!e||phase>=VR_SUB_FEED_READY||
       (phase==VR_SUB_RSS?input->kind!=VR_SOURCE_PROVIDER_RSS:input->kind!=VR_SOURCE_PROVIDER_FLAT))return false;
    vr_youtube_subscription_intent intent;
    if(!vr_youtube_subscription_view(claim,&intent)||intent.phase!=phase)return false;
    vr_source_provider_feed feed={0};const char *detail=NULL;
    *outcome=vr_source_provider_decode(input,NULL,cancel,&feed,&detail);
    bool applied=false;
    if(*outcome==VR_SOURCE_PROVIDER_OK||*outcome==VR_SOURCE_PROVIDER_FAILED){
        applied=vr_youtube_subscription_attempt(claim,phase,*outcome==VR_SOURCE_PROVIDER_OK,feed.items,feed.count,cancel,e);
    }else vr_error_set(e,VR_ERROR_UNAVAILABLE,"%s",detail?detail:"synthetic provider result held");
    vr_source_provider_feed_clear(&feed);return applied;
#endif
}
