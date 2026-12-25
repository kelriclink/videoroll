#include "videoroll/bilibili_prepared_meta.h"
#include "videoroll/json.h"
#include <openssl/evp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define INPUT_MAX (2U*1024U*1024U)
#define OUTPUT_MAX (4U*1024U*1024U)
#define TEXT_MAX 65536U
#define META_MAX (64U*1024U)
typedef struct {const char *data;size_t length;} meta_text;

static bool white(UChar32 c){
    return(c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static meta_text trim(meta_text t){
    int32_t l=0,r=(int32_t)t.length;
    while(l<r){int32_t n=l;UChar32 c;U8_NEXT((const uint8_t*)t.data,n,r,c);if(!white(c))break;l=n;}
    while(r>l){int32_t n=r;UChar32 c;U8_PREV((const uint8_t*)t.data,l,n,c);if(!white(c))break;r=n;}
    return(meta_text){t.data+l,(size_t)(r-l)};
}
static bool scalars(meta_text t,size_t *count,bool *control){
    if(!t.data||t.length>TEXT_MAX)return false;
    size_t n=0;bool blocked=false;
    for(int32_t i=0;i<(int32_t)t.length;){
        UChar32 c;U8_NEXT((const uint8_t*)t.data,i,(int32_t)t.length,c);
        if(c<0)return false;
        n++;if(u_charType(c)==U_CONTROL_CHAR)blocked=true;
    }
    *count=n;if(control)*control=blocked;return true;
}
static bool integer(yyjson_val *v,int64_t *out){
    if(yyjson_is_sint(v)){*out=yyjson_get_sint(v);return true;}
    if(yyjson_is_uint(v)){uint64_t n=yyjson_get_uint(v);if(n>INT64_MAX)return false;*out=(int64_t)n;return true;}
    return false;
}
static meta_text string(yyjson_val *v){
    return yyjson_is_str(v)?(meta_text){yyjson_get_str(v),yyjson_get_len(v)}:(meta_text){"",0};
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
static yyjson_doc *metadata_doc(meta_text raw){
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
static bool keyeq(yyjson_val *v,const char *s){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));
}
static bool base_field(yyjson_val *k){
    static const char *const fields[]={"title","desc","typeid","tags","copyright","source","cover","topic_id","mission_id"};
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);i++)if(keyeq(k,fields[i]))return true;
    return false;
}
static bool str_default(yyjson_val *root,const char *key,bool required,meta_text *out){
    yyjson_val *v=yyjson_obj_get(root,key);
    if(!v&&!required){*out=(meta_text){"",0};return true;}
    if(!yyjson_is_str(v))return false;
    *out=string(v);return true;
}
static bool opt_int(yyjson_val *root,const char *key,bool *has,int64_t *out){
    yyjson_val *v=yyjson_obj_get(root,key);*has=v&&!yyjson_is_null(v);
    return !*has||integer(v,out);
}
static bool scalar_limit(yyjson_val *v,size_t max){
    size_t n;return yyjson_is_str(v)&&scalars(string(v),&n,NULL)&&n<=max;
}
static bool extra_valid(yyjson_val *k,yyjson_val *v){
    int64_t n=0;bool i=integer(v,&n),nul=yyjson_is_null(v);
    if(keyeq(k,"activity_name"))return scalar_limit(v,120);
    if(keyeq(k,"dynamic"))return scalar_limit(v,2000);
    if(keyeq(k,"neutral_mark"))return nul||scalar_limit(v,2000);
    if(keyeq(k,"dtime"))return nul||(i&&n>0);
    if(keyeq(k,"desc_v2"))return nul||yyjson_is_arr(v)||yyjson_is_obj(v);
    if(keyeq(k,"subtitle")){
        yyjson_val *lan=yyjson_obj_get(v,"lan");
        return yyjson_is_obj(v)&&yyjson_obj_size(v)==2&&integer(yyjson_obj_get(v,"open"),&n)&&
            (n==0||n==1)&&yyjson_is_str(lan)&&yyjson_get_len(lan)<=32U;
    }
    if(keyeq(k,"up_selection_reply")||keyeq(k,"up_close_reply")||keyeq(k,"up_close_danmu")||keyeq(k,"up_close_danmaku"))return yyjson_is_bool(v);
    if(keyeq(k,"desc_format_id"))return i&&n==9999;
    if(keyeq(k,"recreate"))return i&&(n==-1||n==1);
    if(keyeq(k,"interactive")||keyeq(k,"act_reserve_create")||keyeq(k,"no_disturbance")||
       keyeq(k,"no_reprint")||keyeq(k,"dolby")||keyeq(k,"lossless_music")||keyeq(k,"is_only_self"))
        return nul||(i&&(n==0||n==1));
    if(keyeq(k,"web_os"))return i&&n>=1&&n<=3;
    if(keyeq(k,"is_360"))return nul||(i&&(n==-1||n==1));
    if(keyeq(k,"human_type2"))return nul||(i&&n>=0);
    return false;
}
static bool simple_key(yyjson_val *k){
    size_t n=yyjson_get_len(k);const unsigned char *s=(const unsigned char *)yyjson_get_str(k);
    if(!n||n>100)return false;
    for(size_t i=0;i<n;i++)if(!((s[i]>='a'&&s[i]<='z')||(s[i]>='A'&&s[i]<='Z')||
        (s[i]>='0'&&s[i]<='9')||s[i]=='_'))return false;
    return true;
}

static int status_error(vr_error *e,int status,const char *message){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:
        status==501?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",message);
    return status;
}
static bool put(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,yyjson_mut_val *v){
    yyjson_mut_val *k=yyjson_mut_strcpy(d,key);
    return k&&v&&yyjson_mut_obj_put(o,k,v);
}
static bool put_i(yyjson_mut_doc *d,yyjson_mut_val *o,const char *k,int64_t n){
    return put(d,o,k,yyjson_mut_sint(d,n));
}
static bool put_s(yyjson_mut_doc *d,yyjson_mut_val *o,const char *k,meta_text t){
    return put(d,o,k,yyjson_mut_strncpy(d,t.data,t.length));
}
static bool canonical_mut(yyjson_mut_doc *d,char **out,size_t *len){
    size_t n=0;char *raw=yyjson_mut_write(d,0,&n);
    if(!raw)return false;
    vr_error e;vr_json_document *p=NULL;bool ok=vr_json_parse(raw,n,INPUT_MAX,&p,&e)&&
      vr_json_write_canonical(p,OUTPUT_MAX,out,len,&e);
    vr_json_document_free(p);free(raw);return ok;
}
static bool push_tag(yyjson_mut_doc *d,yyjson_mut_val *a,meta_text value){
    value=trim(value);
    if(!value.length)return true;
    if(yyjson_mut_arr_size(a)>10U)return true;
    yyjson_mut_val *item;size_t ix,n;
    yyjson_mut_arr_foreach(a,ix,n,item){
        if(yyjson_mut_is_str(item)&&yyjson_mut_get_len(item)==value.length&&
            !memcmp(yyjson_mut_get_str(item),value.data,value.length))return true;
    }
    yyjson_mut_val *v=yyjson_mut_strncpy(d,value.data,value.length);
    return v&&yyjson_mut_arr_append(a,v);
}
static bool string_tags(yyjson_mut_doc *d,yyjson_mut_val *a,meta_text t){
    size_t begin=0,i=0;
    while(i<t.length){
        size_t sep=t.data[i]==','?1U:
          (i+3<=t.length&&!memcmp(t.data+i,"\xef\xbc\x8c",3))?3U:0U;
        if(sep){
            if(!push_tag(d,a,(meta_text){t.data+begin,i-begin}))return false;
            i+=sep;begin=i;
        }else i++;
    }
    return push_tag(d,a,(meta_text){t.data+begin,t.length-begin});
}
static bool aliases(yyjson_val *k){
    return keyeq(k,"tid")||keyeq(k,"tag")||keyeq(k,"keywords");
}
int vr_bili_prepared_meta(const char *raw,size_t length,char **snapshot,vr_error *e){
    if(!snapshot)return status_error(e,500,"internal server error");
    *snapshot=NULL;vr_error_clear(e);
    if(!raw||length>INPUT_MAX)return status_error(e,501,"Bilibili metadata exceeds qualified Value bounds");
    yyjson_doc *doc=metadata_doc((meta_text){raw,length});
    if(!doc)return status_error(e,501,"Bilibili metadata exceeds qualified Value bounds");
    yyjson_val *root=yyjson_doc_get_root(doc);
    int status=500;const char *message="internal server error";
    yyjson_mut_doc *out=NULL;char *size_raw=NULL;
    if(!yyjson_is_obj(root)){status=400;message="Bilibili meta must be an object";goto done;}
    size_t canonical_len=0;size_raw=yyjson_write(doc,0,&canonical_len);
    if(!size_raw)goto done;
    /* Canonical ordinary JSON is exact; numeric precision and exotic diagnostic
     * keys are held rather than guessed. Serde checks compact Value bytes. */
    if(canonical_len>META_MAX){status=400;message="Bilibili meta exceeds 64 KB";goto done;}
    yyjson_val *tidv=yyjson_obj_get(root,"typeid");
    if(!tidv)tidv=yyjson_obj_get(root,"tid");
    yyjson_val *tags=yyjson_obj_get(root,"tags");
    if(!tags){tags=yyjson_obj_get(root,"tag");if(!tags)tags=yyjson_obj_get(root,"keywords");}
    yyjson_val *cv=yyjson_obj_get(root,"copyright");
    meta_text title,desc,source,cover;
    int64_t tid=0,copyright=1,topic=0,mission=0;bool has_topic=false,has_mission=false;
    size_t ix,n;yyjson_val *item,*key;
    /* Rust normalizes tags before attempting typed ArchiveMeta decode. */
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *o=yyjson_mut_obj(out),*a=yyjson_mut_arr(out);
    if(!o||!a)goto done;
    yyjson_mut_doc_set_root(out,o);
    if(yyjson_is_str(tags)){
        if(!string_tags(out,a,string(tags)))goto done;
    }else if(yyjson_is_arr(tags)){
        yyjson_arr_foreach(tags,ix,n,item){
            if(!yyjson_is_str(item)){status=400;message="Bilibili tags must be strings";goto done;}
            if(!push_tag(out,a,string(item)))goto done;
        }
    }
    status=400;message="Bilibili publish metadata fields invalid";
    if(!str_default(root,"title",true,&title)||!str_default(root,"desc",false,&desc)||
       !str_default(root,"source",false,&source)||!str_default(root,"cover",false,&cover)||
       !integer(tidv,&tid)||tid<0||tid>UINT32_MAX||
       (!yyjson_is_arr(tags)&&!yyjson_is_str(tags))||
       (cv&&(!integer(cv,&copyright)||copyright<0||copyright>UINT8_MAX))||
       !opt_int(root,"topic_id",&has_topic,&topic)||!opt_int(root,"mission_id",&has_mission,&mission))goto done;
    size_t title_n=0;
    if(desc.length>TEXT_MAX||source.length>TEXT_MAX||cover.length>TEXT_MAX||!scalars(title,&title_n,NULL)){status=501;message="Bilibili metadata exceeds qualified text bounds";goto done;}
    message="Bilibili title must contain 1-80 characters";if(!trim(title).length||title_n>80)goto done;
    message="Bilibili partition typeid is required";if(!tid)goto done;
    message="Bilibili requires 1-10 nonempty valid tags";if(!yyjson_mut_arr_size(a)||yyjson_mut_arr_size(a)>10)goto done;
    yyjson_mut_val *tag;
    yyjson_mut_arr_foreach(a,ix,n,tag){
        size_t count=0;meta_text t={yyjson_mut_get_str(tag),yyjson_mut_get_len(tag)};
        if(!scalars(t,&count,NULL)){status=501;message="Bilibili metadata exceeds qualified text bounds";goto done;}
        if(!t.length||count>30)goto done;
    }
    message="Bilibili copyright type must be 1 or 2";if(copyright!=1&&copyright!=2)goto done;
    message="reposted Bilibili video requires original source";if(copyright==2&&!trim(source).length)goto done;
    message="Bilibili topic/mission IDs must be positive (platform eligibility must be checked separately)";
    if((has_topic&&topic<=0)||(has_mission&&mission<=0))goto done;
    yyjson_obj_foreach(root,ix,n,key,item){
        if(base_field(key)||aliases(key))continue;
        if(!extra_valid(key,item)){
            if(!simple_key(key)){status=501;message="unsupported metadata key outside qualified diagnostic bounds";goto done;}
            vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"Bilibili metadata field \"%s\" is unsupported or invalid in native publisher",yyjson_get_str(key));
            message=NULL;goto done;
        }
    }
    status=500;message="internal server error";
    if(!put_s(out,o,"title",title)||!put_s(out,o,"desc",desc)||!put_i(out,o,"typeid",tid)||
       !put(out,o,"tags",a)||!put_i(out,o,"copyright",copyright)||!put_s(out,o,"source",source)||
       !put_s(out,o,"cover",cover)||
       !put(out,o,"topic_id",has_topic?yyjson_mut_sint(out,topic):yyjson_mut_null(out))||
       !put(out,o,"mission_id",has_mission?yyjson_mut_sint(out,mission):yyjson_mut_null(out)))goto done;
    yyjson_obj_foreach(root,ix,n,key,item){
        if(base_field(key)||aliases(key))continue;
        if(!put(out,o,yyjson_get_str(key),yyjson_val_mut_copy(out,item)))goto done;
    }
    size_t ignored=0;if(!canonical_mut(out,snapshot,&ignored))goto done;
    status=200;message=NULL;
done:
    if(message)status_error(e,status,message);
    free(size_raw);yyjson_mut_doc_free(out);yyjson_doc_free(doc);
    return status;
}

bool vr_bili_selected_cookie_fingerprint(const char *cookie,size_t length,
    bool has_rotation,int64_t rotation_micros,char output[65],vr_error *e){
    if(!output)return false;
    output[0]=0;
    if(!cookie||!length||length>16U*1024U){
        status_error(e,501,"selected credential exceeds qualified fingerprint bounds");return false;
    }
    unsigned char hash[EVP_MAX_MD_SIZE],rotation[8],nul=0;
    uint64_t bits=(uint64_t)rotation_micros;
    for(size_t i=0;i<8;i++)rotation[7U-i]=(unsigned char)(bits>>(i*8U));
    EVP_MD_CTX *ctx=EVP_MD_CTX_new();unsigned int n=0;
    bool ok=ctx&&EVP_DigestInit_ex(ctx,EVP_sha256(),NULL)==1&&
      EVP_DigestUpdate(ctx,cookie,length)==1&&EVP_DigestUpdate(ctx,&nul,1)==1&&
      (!has_rotation||EVP_DigestUpdate(ctx,rotation,sizeof(rotation))==1)&&
      EVP_DigestFinal_ex(ctx,hash,&n)==1&&n==32U;
    EVP_MD_CTX_free(ctx);
    if(!ok){status_error(e,500,"credential fingerprint failed");return false;}
    static const char hex[]="0123456789abcdef";
    for(size_t i=0;i<32;i++){output[2*i]=hex[hash[i]>>4];output[2*i+1]=hex[hash[i]&15];}
    output[64]=0;return true;
}
static yyjson_val *as_string(yyjson_val *root,const char *key,bool nonempty){
    yyjson_val *v=yyjson_obj_get(root,key);
    return yyjson_is_str(v)&&(!nonempty||yyjson_get_len(v))?v:NULL;
}
int vr_bili_type_provider_request(const char *profile_json,size_t profile_len,
    const char *translation_json,size_t translation_len,char **request,vr_error *e){
    if(!request)return status_error(e,500,"internal server error");
    *request=NULL;vr_error_clear(e);
    yyjson_doc *p=metadata_doc((meta_text){profile_json,profile_len}),*t=metadata_doc((meta_text){translation_json,translation_len});
    yyjson_mut_doc *out=NULL;int status=501;
    const char *message="effective settings exceed qualified Value bounds";
    if(!p||!t)goto done;
    yyjson_val *profile=yyjson_doc_get_root(p),*translation=yyjson_doc_get_root(t);
    yyjson_val *provider=as_string(profile,"translate_provider",true);
    if(!provider)provider=as_string(translation,"default_provider",false);
    if(provider&&!keyeq(provider,"openai")){status=400;message="当前自动处理翻译方式不支持 AI 分区推荐";goto done;}
    yyjson_val *id=as_string(profile,"translate_model_provider_id",true),*model=as_string(profile,"translate_model_id",false);
    status=500;message="internal server error";
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *o=yyjson_mut_obj(out);if(!o)goto done;
    yyjson_mut_doc_set_root(out,o);
    if(!put_s(out,o,"provider_id",string(id))||!put_s(out,o,"model_id",string(model)))goto done;
    size_t ignored=0;if(!canonical_mut(out,request,&ignored))goto done;
    status=200;message=NULL;
done:
    if(message)status_error(e,status,message);
    yyjson_mut_doc_free(out);yyjson_doc_free(p);yyjson_doc_free(t);return status;
}
int vr_bili_prepared_type_selection(const char *mode,uint32_t original_typeid,
    const char *ai_response,size_t ai_len,bool predicted_present,uint32_t predicted,
    char **audit,vr_error *e){
    if(!audit)return status_error(e,500,"internal server error");
    *audit=NULL;vr_error_clear(e);
    if(!mode||!original_typeid)return status_error(e,501,"unqualified typed partition selection");
    bool ai_mode=!strcmp(mode,"ai_summary"),predict_mode=!strcmp(mode,"bilibili_predict");
    if(!ai_mode&&!predict_mode&&strcmp(mode,"meta"))return status_error(e,501,"unqualified partition mode");
    if(ai_response&&!ai_mode)return status_error(e,501,"unqualified AI result order");
    yyjson_doc *ai=NULL;yyjson_mut_doc *out=NULL;uint32_t selected=original_typeid;bool by_ai=false;
    int status=501;const char *message="unqualified classifier receipt";
    yyjson_val *choice=NULL;
    if(ai_response){
        ai=metadata_doc((meta_text){ai_response,ai_len});if(!ai)goto done;
        choice=yyjson_doc_get_root(ai);if(!yyjson_is_obj(choice))goto done;
        int64_t id=0;
        if(yyjson_is_true(yyjson_obj_get(choice,"ok"))&&integer(yyjson_obj_get(choice,"typeid"),&id)&&
            id>0&&id<=UINT32_MAX){selected=(uint32_t)id;by_ai=true;}
    }
    if(predicted_present){
        if(!predicted||by_ai||(!ai_mode&&!predict_mode)){message="unqualified predictor result order";goto done;}
        selected=predicted;
    }
    status=500;message="internal server error";
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *root=yyjson_mut_obj(out),*ac=choice?yyjson_val_mut_copy(out,choice):yyjson_mut_obj(out);
    if(!root||!ac||(!choice&&!put(out,ac,"ok",yyjson_mut_bool(out,false))))goto done;
    yyjson_mut_doc_set_root(out,root);
    const char *by=by_ai?"ai_summary":predicted_present?"bilibili_predict":"meta";
    if(!put_s(out,root,"mode",(meta_text){mode,strlen(mode)})||
       !put_i(out,root,"selected",selected)||!put_i(out,root,"meta",original_typeid)||
       !put_s(out,root,"selected_by",(meta_text){by,strlen(by)})||
       !put(out,root,"predicted",predicted_present?yyjson_mut_uint(out,predicted):yyjson_mut_null(out))||
       !put(out,root,"ai",ac))goto done;
    size_t ignored=0;if(!canonical_mut(out,audit,&ignored))goto done;
    status=200;message=NULL;
done:
    if(message)status_error(e,status,message);
    yyjson_mut_doc_free(out);yyjson_doc_free(ai);return status;
}

static meta_text bounded(meta_text t,size_t count){
    t=trim(t);int32_t i=0,limit=(int32_t)t.length;
    for(size_t n=0;n<count&&i<limit;n++){UChar32 c;U8_NEXT((const uint8_t*)t.data,i,limit,c);(void)c;}
    t.length=(size_t)i;return t;
}
static meta_text trim_start_matches(meta_text t,const char *prefix){
    size_t len=strlen(prefix);
    while(t.length>=len&&!memcmp(t.data,prefix,len)){t.data+=len;t.length-=len;}
    return t;
}
static bool ascii_videoroll(meta_text t){
    static const char value[]="videoroll";
    if(t.length!=sizeof(value)-1U)return false;
    for(size_t i=0;i<t.length;i++){
        unsigned char c=(unsigned char)t.data[i];if(c>='A'&&c<='Z')c=(unsigned char)(c-'A'+'a');
        if(c!=(unsigned char)value[i])return false;
    }
    return true;
}
static bool same(meta_text a,meta_text b){return a.length==b.length&&!memcmp(a.data,b.data,a.length);}
int vr_bili_activity_discovery_plan(const char *snapshot,size_t length,bool enabled,
    bool is_external,const char *summary,size_t summary_len,char **plan,vr_error *e){
    if(!plan)return status_error(e,500,"internal server error");
    *plan=NULL;vr_error_clear(e);
    if((!summary&&summary_len)||summary_len>TEXT_MAX)
        return status_error(e,501,"activity summary exceeds qualified bounds");
    if(summary){
        meta_text st={summary,summary_len};size_t ignored=0;
        if(!scalars(st,&ignored,NULL))return status_error(e,501,"activity summary exceeds qualified bounds");
    }
    /* Revalidate the same normalized metadata shape, not a detached raw
     * activity request. Canonical equality rejects alias/default changes. */
    char *typed=NULL;
    int status=vr_bili_prepared_meta(snapshot,length,&typed,e);
    if(status!=200)return status;
    if(strlen(typed)!=length||memcmp(typed,snapshot,length)){
        free(typed);return status_error(e,501,"activity input is not the canonical typed snapshot");
    }
    yyjson_doc *doc=yyjson_read(typed,length,0);free(typed);
    yyjson_mut_doc *out=NULL;const char *message="internal server error";status=500;
    if(!doc)goto done;
    yyjson_val *meta=yyjson_doc_get_root(doc),*tags=yyjson_obj_get(meta,"tags");
    bool manual=!yyjson_is_null(yyjson_obj_get(meta,"topic_id"))||!yyjson_is_null(yyjson_obj_get(meta,"mission_id"));
    int64_t copyright=0,tid=0;
    if(!integer(yyjson_obj_get(meta,"copyright"),&copyright)||!integer(yyjson_obj_get(meta,"typeid"),&tid))goto done;
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *root=yyjson_mut_obj(out),*audit=yyjson_mut_obj(out);
    if(!root||!audit)goto done;
    yyjson_mut_doc_set_root(out,root);
    const char *reason=manual?"manual_preserved":enabled?"no_verified_selection":"disabled";
    if(!put(out,audit,"enabled",yyjson_mut_bool(out,enabled))||
       !put(out,audit,"selected",yyjson_mut_bool(out,false))||
       !put_s(out,audit,"reason",(meta_text){reason,strlen(reason)})||
       !put(out,root,"audit",audit)||!put(out,root,"discover",yyjson_mut_bool(out,enabled&&!manual)))goto done;
    if(enabled&&!manual){
        meta_text title=string(yyjson_obj_get(meta,"title")),desc=string(yyjson_obj_get(meta,"desc"));
        yyjson_mut_val *video=yyjson_mut_obj(out),*terms=yyjson_mut_arr(out);
        if(!video||!terms||!put_i(out,audit,"copyright",copyright)||
           !put(out,audit,"requires_repost_permission",yyjson_mut_bool(out,copyright==2))||
           !put_s(out,video,"title",bounded(title,80))||!put_s(out,video,"desc",bounded(desc,1200))||
           !put(out,video,"tags",yyjson_val_mut_copy(out,tags))||!put_i(out,video,"typeid",tid)||
           !put_i(out,video,"copyright",copyright)||!put(out,video,"external_source",yyjson_mut_bool(out,is_external))||
           !put(out,video,"requires_repost_permission",yyjson_mut_bool(out,copyright==2))||
           !put_s(out,video,"summary",bounded((meta_text){summary?summary:"",summary_len},1500)))goto done;
        title=trim_start_matches(title,"【熟肉/中配】");
        title=trim_start_matches(title,"【熟肉&中配】");
        title=trim_start_matches(title,"【熟肉】");
        title=trim_start_matches(title,"【中配】");
        meta_text seen[4];size_t taken=0,seen_n=0,count=yyjson_arr_size(tags);
        /* Rust takes first four nonexcluded candidates BEFORE dedup. */
        for(size_t i=0;i<=count&&taken<4;i++){
            meta_text term=i?bounded(string(yyjson_arr_get(tags,i-1)),80):bounded(title,25);
            if(!term.length||ascii_videoroll(term)||same(term,(meta_text){"视频分享",strlen("视频分享")}))continue;
            taken++;bool duplicate=false;
            for(size_t j=0;j<seen_n;j++)if(same(term,seen[j])){duplicate=true;break;}
            if(duplicate)continue;
            seen[seen_n++]=term;
            yyjson_mut_val *value=yyjson_mut_strncpy(out,term.data,term.length);
            if(!value||!yyjson_mut_arr_append(terms,value))goto done;
        }
        if(!put(out,root,"video",video)||!put(out,root,"terms",terms)||
           !put_s(out,root,"recommended_topic_title",bounded(title,80)))goto done;
    }
    size_t ignored=0;if(!canonical_mut(out,plan,&ignored))goto done;
    status=200;message=NULL;
done:
    if(message)status_error(e,status,message);
    yyjson_mut_doc_free(out);yyjson_doc_free(doc);return status;
}
