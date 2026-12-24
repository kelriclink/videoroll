#include "videoroll/bili_collection_core.h"
#include "videoroll/json.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define INPUT_MAX (2U*1024U*1024U)
#define OUTPUT_MAX (4U*1024U*1024U)
#define TEXT_MAX 65536U

static bool white(UChar32 c){
    return(c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static bool integer(yyjson_val *v,int64_t *out){
    if(yyjson_is_sint(v)){*out=yyjson_get_sint(v);return true;}
    if(yyjson_is_uint(v)){uint64_t n=yyjson_get_uint(v);if(n>INT64_MAX)return false;*out=(int64_t)n;return true;}
    return false;
}
static vr_bili_collection_text string(yyjson_val *v){
    return yyjson_is_str(v)?(vr_bili_collection_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_bili_collection_text){"",0};
}
/* Qualify opaque Value numbers before canonical clone: the same exact
 * integer/short-decimal family as the prior bounded publication audit core.
 * A valid but unqualified Value is held, never emitted as changed metadata. */
static bool number_ok(const char *s,size_t length){
    size_t i=0,digits=0;bool negative=length&&s[0]=='-',point=false,overflow=false;
    if(negative)i++;
    uint64_t n=0;
    for(;i<length;i++){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!point){point=true;continue;}
        if(c<'0'||c>'9')return false;
        digits++;unsigned digit=(unsigned)(c-'0');
        if(n>(UINT64_MAX-digit)/10U)overflow=true;
        if(!overflow)n=n*10U+digit;
    }
    if(point)return digits<=15U;
    return !overflow&&(!negative||(n>0U&&n<=UINT64_C(9223372036854775808)));
}
static bool qualified(yyjson_val *v,unsigned depth){
    if(yyjson_is_raw(v))return number_ok(yyjson_get_raw(v),yyjson_get_len(v));
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *k,*item;size_t i,n;yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!qualified(item,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *item;size_t i,n;yyjson_arr_foreach(v,i,n,item)if(!qualified(item,depth+1U))return false;
    }
    return true;
}
static yyjson_doc *decoded_doc(vr_bili_collection_text raw){
    if(!raw.data||raw.length>INPUT_MAX)return NULL;
    yyjson_doc *numeric=yyjson_read(raw.data,raw.length,YYJSON_READ_NUMBER_AS_RAW);
    if(!numeric)return NULL;
    bool ok=qualified(yyjson_doc_get_root(numeric),0);yyjson_doc_free(numeric);
    if(!ok)return NULL;
    vr_error e;vr_json_document *parsed=NULL;
    char *canonical=NULL;size_t n=0;
    yyjson_doc *doc=NULL;
    if(vr_json_parse(raw.data,raw.length,INPUT_MAX,&parsed,&e)&&
       vr_json_write_canonical(parsed,OUTPUT_MAX,&canonical,&n,&e))doc=yyjson_read(canonical,n,0);
    free(canonical);vr_json_document_free(parsed);return doc;
}
typedef struct {char buf[321];size_t len;} normalized;
static normalized normalize(vr_bili_collection_text raw){
    normalized out={0};bool started=false,after_ws=false;size_t count=0;
    for(int32_t i=0;i<(int32_t)raw.length&&count<80U;){
        int32_t begin=i;UChar32 cp;U8_NEXT((const uint8_t*)raw.data,i,(int32_t)raw.length,cp);
        if(white(cp)){if(started)after_ws=true;continue;}
        if(after_ws){out.buf[out.len++]=' ';count++;after_ws=false;if(count==80U)break;}
        started=true;
        if(u_charType(cp)==U_CONTROL_CHAR)continue;
        size_t bytes=(size_t)(i-begin);memcpy(out.buf+out.len,raw.data+begin,bytes);out.len+=bytes;count++;
    }
    while(out.len&&out.buf[out.len-1]==' ')out.len--;
    out.buf[out.len]=0;return out;
}
static bool equal(normalized n,vr_bili_collection_text s){return n.len==s.length&&!memcmp(n.buf,s.data,n.len);}
static bool parsed_integer(yyjson_val *v,int64_t *out){
    if(integer(v,out))return true;
    if(!yyjson_is_str(v))return false;
    vr_bili_collection_text t=string(v);size_t i=0;uint64_t x=0;
    bool negative=t.length&&t.data[0]=='-';
    if(negative||(t.length&&t.data[0]=='+'))i++;
    if(i==t.length)return false;
    uint64_t max=negative?UINT64_C(9223372036854775808):(uint64_t)INT64_MAX;
    for(;i<t.length;i++){
        unsigned char c=(unsigned char)t.data[i];if(c<'0'||c>'9')return false;
        unsigned d=(unsigned)(c-'0');if(x>(max-d)/10U)return false;x=x*10U+d;
    }
    *out=negative?(x==UINT64_C(9223372036854775808)?INT64_MIN:-(int64_t)x):(int64_t)x;
    return true;
}
static bool positive(yyjson_val *v,int64_t *out){return parsed_integer(v,out)&&*out>0;}
static bool contains(vr_bili_collection_text t,const char *s){
    size_t n=strlen(s);if(n>t.length)return false;
    for(size_t i=0;i<=t.length-n;i++)if(!memcmp(t.data+i,s,n))return true;
    return false;
}
static bool rate(yyjson_val *root){
    int64_t c=0;
    if(parsed_integer(yyjson_obj_get(root,"code"),&c)&&(c==601||c==406||c==-702))return true;
    static const char *const keys[]={"message","msg"};
    static const char *const phrases[]={"请求频率过高","投稿过于频繁","上传过快","上传视频过快"};
    for(size_t i=0;i<2;i++){
        vr_bili_collection_text t=string(yyjson_obj_get(root,keys[i]));
        for(size_t j=0;j<4;j++)if(contains(t,phrases[j]))return true;
    }
    return false;
}
static bool original_ok(yyjson_val *root){int64_t n;return integer(yyjson_obj_get(root,"code"),&n)&&n==0;}
static int fail(const char **detail,int status,const char *message){*detail=message;return status;}
static int output(yyjson_mut_doc *doc,yyjson_mut_val *v,char **json,const char **detail){
    if(!doc||!v){yyjson_mut_doc_free(doc);return fail(detail,500,"synthetic collection projection unavailable");}
    yyjson_mut_doc_set_root(doc,v);
    size_t n=0;*json=yyjson_mut_write(doc,0,&n);yyjson_mut_doc_free(doc);
    if(!*json)return fail(detail,500,"synthetic collection projection unavailable");
    if(n>OUTPUT_MAX){free(*json);*json=NULL;return fail(detail,501,"synthetic collection output outside qualified bounds");}
    *detail=NULL;return 200;
}
static int none(char **json,const char **detail){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);return output(doc,doc?yyjson_mut_null(doc):NULL,json,detail);
}
static int title_output(normalized title,char **json,const char **detail){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    return output(doc,doc?yyjson_mut_strncpy(doc,title.buf,title.len):NULL,json,detail);
}
static int season_output(int64_t id,normalized title,bool has_section,int64_t section,char **json,const char **detail){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *v=doc?yyjson_mut_obj(doc):NULL;
    bool ok=v&&yyjson_mut_obj_add_int(doc,v,"id",id)&&
        yyjson_mut_obj_add_val(doc,v,"title",yyjson_mut_strncpy(doc,title.buf,title.len))&&
        (!has_section||yyjson_mut_obj_add_int(doc,v,"section",section));
    return output(doc,ok?v:NULL,json,detail);
}
int vr_bili_collection_author(vr_bili_collection_text raw,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;yyjson_doc *doc=decoded_doc(raw);
    if(!doc)return fail(detail,501,"synthetic collection Value outside qualified bounds");
    yyjson_val *root=yyjson_doc_get_root(doc);
    static const char *const keys[]={"uploader","channel","uploader_id","channel_id"};
    normalized title={0};
    for(size_t i=0;i<sizeof(keys)/sizeof(*keys);i++){
        yyjson_val *v=yyjson_obj_get(root,keys[i]);if(!yyjson_is_str(v))continue;
        title=normalize(string(v));if(title.len)break;
    }
    yyjson_doc_free(doc);
    return title.len?title_output(title,json,detail):none(json,detail);
}
int vr_bili_collection_assigned(vr_bili_collection_text raw,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;yyjson_doc *doc=decoded_doc(raw);
    if(!doc)return fail(detail,501,"synthetic collection Value outside qualified bounds");
    yyjson_val *root=yyjson_doc_get_root(doc),*data=yyjson_obj_get(root,"data"),*season;
    int64_t id=0;int status=502;const char *message="Bilibili rejected upload/submission; inspect redacted publisher logs";
    if(rate(root)){status=501;message="synthetic collection response was rejected before decoding stage";goto done;}
    if(integer(yyjson_obj_get(root,"code"),&id)&&id==-404){status=none(json,detail);message=NULL;goto done;}
    if(!original_ok(root))goto done;
    message="archive season data missing";if(!data)goto done;
    if(yyjson_is_null(data)||(yyjson_is_obj(data)&&yyjson_obj_size(data)==0)){
        status=none(json,detail);message=NULL;goto done;
    }
    season=yyjson_obj_get(data,"season");if(!season)season=data;
    if(yyjson_is_null(season)){status=none(json,detail);message=NULL;goto done;}
    message="invalid assigned season identity";if(!positive(yyjson_obj_get(season,"id"),&id))goto done;
    normalized title=normalize(string(yyjson_obj_get(season,"title")));
    message="assigned season title missing";if(!title.len)goto done;
    status=season_output(id,title,false,0,json,detail);message=NULL;
done:
    yyjson_doc_free(doc);return message?fail(detail,status,message):status;
}
int vr_bili_collection_lookup(vr_bili_collection_text title,bool has_known,int64_t known,
    const vr_bili_collection_text *pages,size_t count,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;
    if(!title.data||title.length>TEXT_MAX||(!pages&&count))
        return fail(detail,501,"synthetic collection lookup outside qualified bounds");
    /* Fixture title is the caller-provided already-normalized string. */
    for(int32_t i=0;i<(int32_t)title.length;){UChar32 cp;U8_NEXT((const uint8_t*)title.data,i,(int32_t)title.length,cp);if(cp<0)return fail(detail,501,"synthetic collection lookup outside qualified bounds");}
    bool found=false,multiple=false;int64_t first_id=0,first_section=0;normalized first_title={0};
    for(size_t page=1;page<=100;page++){
        if(page>count)return fail(detail,501,"synthetic collection page missing");
        yyjson_doc *doc=decoded_doc(pages[page-1]);
        if(!doc)return fail(detail,501,"synthetic collection Value outside qualified bounds");
        yyjson_val *root=yyjson_doc_get_root(doc),*data=yyjson_obj_get(root,"data");
        yyjson_val *rows=yyjson_obj_get(data,"seasons");
        const char *message="Bilibili rejected upload/submission; inspect redacted publisher logs";int status=502;
        if(rate(root)){status=501;message="synthetic collection response was rejected before decoding stage";goto page_fail;}
        if(!original_ok(root))goto page_fail;
        message="invalid season list";if(!yyjson_is_arr(rows))goto page_fail;
        yyjson_val *row;size_t i,n;
        yyjson_arr_foreach(rows,i,n,row){
            yyjson_val *s=yyjson_obj_get(row,"season"),*t=yyjson_obj_get(s,"title");
            int64_t id=0,section=0;
            message="malformed season list entry";if(!yyjson_is_str(t)||!positive(yyjson_obj_get(s,"id"),&id))goto page_fail;
            normalized nt=normalize(string(t));bool same_title=equal(nt,title),same_id=has_known&&known==id;
            if(!same_title&&!same_id)continue;
            yyjson_val *sections=yyjson_obj_get(yyjson_obj_get(row,"sections"),"sections");
            message="matching season not ready";
            if(!nt.len||!yyjson_is_arr(sections))goto page_fail;
            yyjson_val *item;size_t j,m;bool ready=false;
            yyjson_arr_foreach(sections,j,m,item)if(positive(yyjson_obj_get(item,"id"),&section)){ready=true;break;}
            if(!ready)goto page_fail;
            if(!same_title||(has_known&&known!=id))continue;
            if(!found){found=true;first_id=id;first_section=section;first_title=nt;}
            else if(first_id!=id)multiple=true;
        }
        int64_t total=0;bool stop=yyjson_arr_size(rows)<30U||
            (integer(yyjson_obj_get(data,"total"),&total)&&total<=(int64_t)(page*30));
        yyjson_doc_free(doc);
        if(stop){
            if(multiple)return fail(detail,409,"multiple matching uploader collections");
            return found?season_output(first_id,first_title,true,first_section,json,detail):none(json,detail);
        }
        continue;
page_fail:
        yyjson_doc_free(doc);return fail(detail,status,message);
    }
    return fail(detail,502,"collection list exceeded page budget");
}
