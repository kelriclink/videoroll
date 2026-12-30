#include "videoroll/subtitle_auto_profile.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/model_provider.h"
#include "videoroll/secret_compat.h"
#include <yyjson.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define PROFILE_MAX (4U*1024U*1024U)
_Static_assert(PROFILE_MAX==4194304U,"update GET SQL byte limit with PROFILE_MAX");
static const char defaults[]=
    "{\"formats\":[\"srt\",\"ass\"],\"burn_in\":true,\"soft_sub\":false,"
    "\"ass_style\":\"clean_white\",\"video_codec\":\"av1\","
    "\"use_intel_gpu\":false,\"video_preset\":null,\"video_crf\":null,"
    "\"primary_font_scale_percent\":100,\"secondary_font_scale_percent\":100,"
    "\"asr_engine\":\"auto\",\"asr_language\":\"auto\",\"asr_model\":null,"
    "\"prefer_youtube_subtitles\":true,\"youtube_subtitle_mode\":\"target\","
    "\"translate_enabled\":true,\"translate_provider\":\"openai\","
    "\"translate_model_provider_id\":\"\",\"translate_model_id\":\"\","
    "\"target_lang\":\"zh\",\"translate_style\":\"口语自然\","
    "\"translate_enable_summary\":true,\"bilingual\":false,"
    "\"auto_publish\":true,\"auto_publish_platforms\":[],"
    "\"publish_typeid_mode\":\"ai_summary\",\"publish_title_prefix\":\"【熟肉】\","
    "\"auto_dub_p2\":false,\"auto_dub_p2_prefix\":\"【熟肉/中配】\","
    "\"publish_translate_title\":true,\"publish_use_youtube_cover\":true,"
    "\"publish_enable_reprint\":true}";

static vr_json_value field(const vr_json_document *d,const char *key) {
    return vr_json_object_get_value(d,vr_json_root_value(d),key);
}
static bool equal(const char *s,size_t n,const char *expected) {
    return strlen(expected)==n && !memcmp(s,expected,n);
}
static void trim(const char **s,size_t *n) {
    size_t start=0,len=0;
    if (vr_management_trim_unicode_space(*s,*n,&start,&len)) { *s+=start;*n=len; }
}
static bool ascii_lower(const char *s,size_t n,char *out,size_t capacity) {
    if (n>=capacity) return false;
    for (size_t i=0;i<n;i++) out[i]=s[i]>='A' && s[i]<='Z'?s[i]+('a'-'A'):s[i];
    out[n]='\0';return true;
}
static const char *choice(const vr_json_document *d,const char *key,
                          const char *const *choices,size_t count,const char *fallback) {
    const char *s;size_t n;
    if (vr_json_value_is_string(d,field(d,key),&s,&n))
        for (size_t i=0;i<count;i++) if (equal(s,n,choices[i])) return choices[i];
    return fallback;
}
static bool prefix(vr_json_document *out,const vr_json_document *raw,vr_error *e) {
    static const char left[]="【",right[]="】";
    const char *s;size_t n;
    if (!vr_json_value_is_string(raw,field(raw,"auto_dub_p2_prefix"),&s,&n)) return true;
    trim(&s,&n);
    if (!n || equal(s,n,"【中配】") || equal(s,n,"中配") ||
        equal(s,n,"【熟肉&中配】") || equal(s,n,"熟肉&中配")) return true;
    if (n>=6 && !memcmp(s,left,3) && !memcmp(s+n-3,right,3)) {s+=3;n-=6;}
    trim(&s,&n);
    if (!n || n>28*4U) return true;
    int count=0;
    for (int32_t i=0;i<(int32_t)n;) {
        UChar32 c; U8_NEXT((const uint8_t *)s,i,(int32_t)n,c);
        if (c<0 || ++count>28 || u_charType(c)==U_CONTROL_CHAR ||
            c==0x3010 || c==0x3011 || c=='\\') return true;
    }
    char marked[28*4+6];
    memcpy(marked,left,3);memcpy(marked+3,s,n);memcpy(marked+3+n,right,3);
    return vr_json_object_set_string(out,"auto_dub_p2_prefix",marked,n+6,e);
}
static bool preset(vr_json_document *out,const vr_json_document *raw,const char *codec,vr_error *e) {
    const char *s;size_t n;char buf[64];
    if (!vr_json_value_is_string(raw,field(raw,"video_preset"),&s,&n)) return true;
    trim(&s,&n);
    if (!n) return true;
    if (!strcmp(codec,"h264")) {
        if (!ascii_lower(s,n,buf,sizeof(buf))) return true;
        static const char *const accepted[]={"ultrafast","superfast","veryfast","faster","fast","medium","slow","slower","veryslow","placebo"};
        for (size_t i=0;i<sizeof(accepted)/sizeof(*accepted);i++)
            if (!strcmp(buf,accepted[i])) return vr_json_object_set_string(out,"video_preset",buf,n,e);
        return true;
    }
    size_t i=0;bool negative=s[0]=='-';
    if (s[0]=='+' || negative) i++;
    if (i==n) return true;
    uint64_t magnitude=0,max=negative?2147483648ULL:2147483647ULL;
    for (;i<n;i++) {
        if (s[i]<'0' || s[i]>'9') return true;
        magnitude=magnitude*10U+(unsigned)(s[i]-'0');
        if (magnitude>max) return true;
    }
    int value=negative?0:magnitude>13?13:(int)magnitude;
    int len=snprintf(buf,sizeof(buf),"%d",value);
    return len>0 && vr_json_object_set_string(out,"video_preset",buf,(size_t)len,e);
}
static bool normalize(vr_json_document *out,const vr_json_document *raw,vr_error *e) {
    static const char *const opaque[]={"ass_style","asr_language","asr_model","translate_style",
        "translate_model_provider_id","translate_model_id","target_lang","publish_typeid_mode","publish_title_prefix"};
    static const char *const bools[]={"burn_in","soft_sub","use_intel_gpu","translate_enabled",
        "translate_enable_summary","bilingual","auto_publish","auto_dub_p2","publish_translate_title",
        "publish_use_youtube_cover","publish_enable_reprint"};
    for (size_t i=0;i<sizeof(opaque)/sizeof(*opaque);i++) {
        vr_json_value v=field(raw,opaque[i]);
        if (v && !vr_json_object_copy_value(out,opaque[i],raw,v,e)) return false;
    }
    for (size_t i=0;i<sizeof(bools)/sizeof(*bools);i++) {
        vr_json_value v=field(raw,bools[i]);bool b=false;
        if (v) {
            (void)vr_json_value_is_bool(raw,v,&b);
            if (!vr_json_object_set_bool(out,bools[i],b,e)) return false;
        }
    }
    static const char *const codecs[]={"av1","h264"};
    static const char *const asrs[]={"auto","mock","openvino","cuda-whisper","auto-local","external-whisper","groq-whisper","cloudflare-workers-ai"};
    static const char *const providers[]={"mock","noop","openai","index_translate"};
    static const char *const modes[]={"off","target","auto_source"};
    const char *codec=choice(raw,"video_codec",codecs,2,"av1");
    const char *asr=choice(raw,"asr_engine",asrs,8,"auto");
    const char *provider=choice(raw,"translate_provider",providers,4,"openai");
    const char *mode="target";
    bool pref=true;const char *s;size_t n;
    if (vr_json_value_is_string(raw,field(raw,"youtube_subtitle_mode"),&s,&n))
        mode=choice(raw,"youtube_subtitle_mode",modes,3,"target");
    else if (vr_json_value_is_bool(raw,field(raw,"prefer_youtube_subtitles"),&pref) && !pref) mode="off";
    if (!vr_json_object_set_string(out,"video_codec",codec,strlen(codec),e) ||
        !vr_json_object_set_string(out,"asr_engine",asr,strlen(asr),e) ||
        !vr_json_object_set_string(out,"translate_provider",provider,strlen(provider),e) ||
        !vr_json_object_set_string(out,"youtube_subtitle_mode",mode,strlen(mode),e) ||
        !vr_json_object_set_bool(out,"prefer_youtube_subtitles",strcmp(mode,"off")!=0,e) ||
        !prefix(out,raw,e) || !preset(out,raw,codec,e)) return false;
    vr_json_value formats=field(raw,"formats");
    if (vr_json_value_is_array(raw,formats)) {
        size_t total=vr_json_value_size(raw,formats),count=0;
        const char **items=calloc(total?total:1,sizeof(*items));
        size_t *lens=calloc(total?total:1,sizeof(*lens));
        if (!items || !lens) { free(items);free(lens);return false; }
        for (size_t i=0;i<total;i++) {
            if (vr_json_value_is_string(raw,vr_json_array_get_value(raw,formats,i),&s,&n) &&
                (equal(s,n,"srt") || equal(s,n,"ass"))) { items[count]=s;lens[count++]=n; }
        }
        bool okay=!count || vr_json_object_set_string_array(out,"formats",items,lens,count,e);
        free(items);free(lens);
        if (!okay) return false;
    }
    static const char *const scales[]={"primary_font_scale_percent","secondary_font_scale_percent"};
    for (size_t i=0;i<2;i++) {
        int64_t v=100;
        if (!vr_json_value_i64(raw,field(raw,scales[i]),&v)) v=100;
        if (!vr_json_object_set_i64(out,scales[i],v<25?25:v>300?300:v,e)) return false;
    }
    vr_json_value crf=field(raw,"video_crf"); int64_t v;
    if (crf) {
        if (vr_json_value_i64(raw,crf,&v)) {
            if (!vr_json_object_set_i64(out,"video_crf",v<0?0:v>63?63:v,e)) return false;
        } else if (!vr_json_object_copy_value(out,"video_crf",raw,crf,e)) return false;
    }
    vr_json_value platforms=field(raw,"auto_publish_platforms");
    static const char *const allowed[]={"bilibili","douyin","xiaohongshu","kuaishou"};
    bool seen[4]={0};const char *items[4];size_t lengths[4],count=0;
    if (vr_json_value_is_array(raw,platforms)) {
        for (size_t i=0;i<vr_json_value_size(raw,platforms);i++) {
            if (!vr_json_value_is_string(raw,vr_json_array_get_value(raw,platforms,i),&s,&n)) continue;
            trim(&s,&n);char name[16];
            if (!ascii_lower(s,n,name,sizeof(name))) continue;
            for (size_t j=0;j<4;j++) if (!seen[j] && !strcmp(name,allowed[j])) {
                seen[j]=true;items[count]=allowed[j];lengths[count++]=strlen(allowed[j]);break;
            }
        }
    }
    return vr_json_object_set_string_array(out,"auto_publish_platforms",items,lengths,count,e);
}
bool vr_subtitle_auto_profile_normalize(const char *input,size_t n,char **response,vr_error *e) {
    vr_json_document *raw=NULL,*out=NULL;
    *response=NULL;
    bool okay=vr_json_parse(input,n,PROFILE_MAX,&raw,e) &&
        vr_json_parse(defaults,strlen(defaults),PROFILE_MAX,&out,e) &&
        normalize(out,raw,e) && vr_json_write(out,response,&n,e);
    vr_json_document_free(raw);vr_json_document_free(out);
    if (!okay && e->code==VR_ERROR_NONE) vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"unable to normalize subtitle profile");
    return okay;
}

bool vr_subtitle_auto_profile_read(vr_db_pool *db,char **response,vr_error *e) {
    vr_db_result *r=NULL;
    *response=NULL;
    /* Rust settings::effective deserializes the whole saved JSONB before
     * normalized_profile can ignore unknown fields. Keep the existing
     * PROFILE_MAX byte limit and raw Value normalization, but hold
     * unqualified rows before transmitting their text to the parser.
     * The SQL text materialization is not a hard PG memory limit. */
    static const char query[]=
        "WITH stored AS (SELECT COALESCE((SELECT value_json FROM app_settings"
        " WHERE key='subtitle.auto_profile'),'{}'::jsonb) AS value)"
        " SELECT CASE WHEN octet_length(value::text)>4194304 THEN NULL"
        " WHEN jsonb_path_exists(value,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
        " OR jsonb_path_exists(value,'strict $.** ? (@.type() == \"number\" && (@ >= 1e309 || @ <= -1e309))') THEN NULL"
        " WHEN jsonb_path_exists(value,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN NULL"
        " ELSE value::text END FROM stored";
    if (!vr_db_query_params(db,query,0,NULL,&r,e)) return false;
    size_t n=0;const char *s=vr_db_result_value(r,0,0,&n);
    if(!s)vr_error_set(e,VR_ERROR_INTERNAL,"subtitle auto profile value exceeds qualified bounds");
    bool okay=s && vr_subtitle_auto_profile_normalize(s,n,response,e);
    vr_db_result_free(r);return okay;
}

static bool eqv(yyjson_val *v,const char *s){
    return yyjson_is_str(v)&&equal(yyjson_get_str(v),yyjson_get_len(v),s);
}
static bool one_of(yyjson_val *v,const char *const *choices,size_t n){
    for(size_t i=0;i<n;i++)if(eqv(v,choices[i]))return true;
    return false;
}
static bool controls(const char *s,size_t n,size_t chars){
    int32_t i=0;size_t count=0;
    while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
        if(cp<0||u_charType(cp)==U_CONTROL_CHAR||++count>chars)return true;}
    return false;
}
static bool mutput(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *k,yyjson_mut_val *v){
    yyjson_mut_val *key=yyjson_mut_strcpy(d,k);return key&&v&&yyjson_mut_obj_put(obj,key,v);
}
static int platform_check(yyjson_val *v,const char **detail){
    if(!yyjson_is_arr(v)){*detail="invalid input: auto_publish_platforms must be an array";return 400;}
    if(yyjson_arr_size(v)>4){*detail="invalid input: too many auto publish platform targets";return 400;}
    size_t i,n;yyjson_val *item;
    const char *const allowed[]={"bilibili","douyin","xiaohongshu","kuaishou"};
    yyjson_arr_foreach(v,i,n,item){
        if(!yyjson_is_str(item)){*detail="invalid input: invalid auto publish platform";return 400;}
        if(!one_of(item,allowed,4)){*detail="invalid input: unknown auto publish platform";return 400;}
    }
    return 200;
}
static bool valid_string(yyjson_val *v,size_t max,bool check_control,size_t max_chars){
    return yyjson_is_str(v)&&yyjson_get_len(v)<=max&&
        (!check_control||!controls(yyjson_get_str(v),yyjson_get_len(v),max_chars));
}
static int validate_update(yyjson_val *update,const char **detail){
    static const char *const flags[]={"translate_enabled","bilingual","publish_translate_title","publish_enable_reprint",
        "auto_dub_p2","prefer_youtube_subtitles","translate_enable_summary","auto_publish","burn_in","use_intel_gpu","soft_sub","publish_use_youtube_cover"};
    static const char *const supported[]={"target_lang","asr_language","asr_engine","asr_model","youtube_subtitle_mode","translate_style",
        "translate_provider","translate_model_provider_id","translate_model_id","publish_title_prefix","auto_dub_p2_prefix","auto_publish_platforms",
        "video_codec","video_preset","video_crf","primary_font_scale_percent","secondary_font_scale_percent","formats","publish_typeid_mode"};
    static _Thread_local char message[512];
    if(!yyjson_is_obj(update)){*detail="invalid input: subtitle profile must be a JSON object";return 400;}
    size_t i,n;yyjson_val *key,*v;
    yyjson_obj_foreach(update,i,n,key,v){
        bool flag=one_of(key,flags,sizeof(flags)/sizeof(*flags));
        if(!flag&&!one_of(key,supported,sizeof(supported)/sizeof(*supported))){
            size_t kn=yyjson_get_len(key);const char *k=yyjson_get_str(key);
            if(kn>256||memchr(k,0,kn)||controls(k,kn,256))*detail="conflict: subtitle profile field requires an unported native workflow; not persisted";
            else{
                snprintf(message,sizeof(message),"conflict: subtitle profile field %.*s requires an unported native workflow; not persisted",(int)kn,k);
                *detail=message;
            }
            return 409;
        }
        if(yyjson_is_null(v))continue;
        if(flag&&!yyjson_is_bool(v)){
            snprintf(message,sizeof(message),"invalid input: %s requires bool",yyjson_get_str(key));*detail=message;return 400;
        }
        const char *bad=NULL;
        if(eqv(key,"publish_title_prefix")||eqv(key,"auto_dub_p2_prefix")){
            if(!valid_string(v,160,true,40))bad="invalid publish title prefix";
        }else if(eqv(key,"formats")){
            if(!yyjson_is_arr(v)||yyjson_arr_size(v)==0||yyjson_arr_size(v)>2)bad="formats must contain srt and/or ass";
            else{size_t j,m;yyjson_val *item;yyjson_arr_foreach(v,j,m,item)if(!eqv(item,"srt")&&!eqv(item,"ass"))bad="formats must contain srt and/or ass";}
        }else if(eqv(key,"auto_publish_platforms")){
            int status=platform_check(v,detail);if(status!=200)return status;
        }else if(eqv(key,"primary_font_scale_percent")||eqv(key,"secondary_font_scale_percent")){
            if(!yyjson_is_uint(v)||yyjson_get_uint(v)<25||yyjson_get_uint(v)>300)bad="subtitle font scales must be 25..300";
        }else if(eqv(key,"publish_typeid_mode")){
            if(!one_of(v,(const char *const[]){"meta","ai_summary","bilibili_predict"},3))bad="invalid Bilibili category mode";
        }else if(eqv(key,"video_codec")){
            if(!eqv(v,"av1")&&!eqv(v,"h264"))bad="unsupported automatic render codec";
        }else if(eqv(key,"video_crf")){
            if(!yyjson_is_uint(v)||yyjson_get_uint(v)>63)bad="video_crf must be an integer between 0 and 63";
        }else if(eqv(key,"video_preset")){
            if(!valid_string(v,32,true,32))bad="invalid video preset";
        }else if(eqv(key,"asr_engine")){
            if(!one_of(v,(const char *const[]){"auto","mock","openvino","cuda-whisper","auto-local","external-whisper","groq-whisper","cloudflare-workers-ai"},8))bad="unsupported ASR engine";
        }else if(eqv(key,"asr_model")){
            if(!valid_string(v,1024,true,1024))bad="invalid ASR model";
        }else if(eqv(key,"youtube_subtitle_mode")){
            if(!one_of(v,(const char *const[]){"off","target","auto_source"},3))bad="invalid YouTube subtitle mode";
        }else if(eqv(key,"translate_provider")){
            if(!one_of(v,(const char *const[]){"openai","index_translate","mock","noop"},4))bad="unsupported translation provider";
        }else if(eqv(key,"translate_model_provider_id")){
            if(!valid_string(v,100,false,0))bad="invalid provider id";
        }else if(eqv(key,"translate_model_id")){
            if(!valid_string(v,256,false,0))bad="invalid model id";
        }else if(eqv(key,"target_lang")||eqv(key,"asr_language")||eqv(key,"translate_style")){
            const char *s=yyjson_get_str(v);size_t len=yyjson_get_len(v);
            if(s)trim(&s,&len);
            if(!s||!len||yyjson_get_len(v)>128){
                snprintf(message,sizeof(message),"invalid input: %s cannot be empty/oversized",yyjson_get_str(key));*detail=message;return 400;
            }
        }
        if(bad){snprintf(message,sizeof(message),"invalid input: %s",bad);*detail=message;return 400;}
    }
    return 200;
}
static yyjson_doc *canonical_request(const char *body,size_t n,vr_error *e){
    vr_json_document *in=NULL;char *text=NULL;size_t len=0;yyjson_doc *d=NULL;
    if(vr_json_parse(body,n,PROFILE_MAX,&in,e)&&vr_json_write_canonical(in,PROFILE_MAX,&text,&len,e))d=yyjson_read(text,len,0);
    vr_json_document_free(in);vr_secret_compat_free(text,len);return d;
}
static bool preset_number(const char *s,size_t n,int *value){
    trim(&s,&n);if(!n)return false;
    size_t i=0;bool neg=s[0]=='-';if(neg||s[0]=='+')i++;
    if(i==n)return false;
    uint64_t magnitude=0,max=neg?2147483648ULL:2147483647ULL;
    for(;i<n;i++){if(s[i]<'0'||s[i]>'9')return false;magnitude=magnitude*10U+(unsigned)(s[i]-'0');if(magnitude>max)return false;}
    *value=neg?(magnitude==2147483648ULL?INT32_MIN:-(int)magnitude):(int)magnitude;return true;
}
static yyjson_mut_val *desired_preset(yyjson_mut_doc *d,yyjson_mut_val *obj){
    yyjson_mut_val *p=yyjson_mut_obj_get(obj,"video_preset"),*c=yyjson_mut_obj_get(obj,"video_codec");
    const char *s=yyjson_mut_get_str(p);size_t n=yyjson_mut_get_len(p);
    if(s){trim(&s,&n);if(n){
        if(yyjson_mut_equals_str(c,"h264")){
            char name[64];if(ascii_lower(s,n,name,sizeof(name))){
                const char *const names[]={"ultrafast","superfast","veryfast","faster","fast","medium","slow","slower","veryslow","placebo"};
                for(size_t i=0;i<sizeof(names)/sizeof(*names);i++)if(!strcmp(name,names[i]))return yyjson_mut_strcpy(d,name);
            }
        }else{
            int number;if(preset_number(s,n,&number)){
                char name[8];int written=snprintf(name,sizeof(name),"%d",number<0?0:number>13?13:number);
                if(written>0)return yyjson_mut_strncpy(d,name,(size_t)written);
            }
        }
    }}
    return yyjson_mut_null(d);
}
static bool patch_profile(yyjson_mut_doc *d,yyjson_val *update,const char **detail){
    yyjson_mut_val *obj=yyjson_mut_doc_get_root(d);size_t i,n;yyjson_val *key,*v;
    yyjson_obj_foreach(update,i,n,key,v){
        if(!yyjson_is_null(v)||eqv(key,"video_preset")||eqv(key,"video_crf"))
            if(!mutput(d,obj,yyjson_get_str(key),yyjson_val_mut_copy(d,v)))return false;
    }
    v=yyjson_obj_get(update,"auto_publish_platforms");
    if(v&&!yyjson_is_null(v)){
        yyjson_mut_val *list=yyjson_mut_arr(d);bool seen[4]={0};
        const char *const names[]={"bilibili","douyin","xiaohongshu","kuaishou"};
        yyjson_val *item;yyjson_arr_foreach(v,i,n,item){
            for(size_t j=0;j<4;j++)if(!seen[j]&&eqv(item,names[j])){
                if(!yyjson_mut_arr_append(list,yyjson_mut_strcpy(d,names[j])))return false;
                seen[j]=true;break;
            }
        }
        if(!mutput(d,obj,"auto_publish_platforms",list))return false;
    }
    v=yyjson_obj_get(update,"video_preset");yyjson_val *codec=yyjson_obj_get(update,"video_codec");
    if(v||(codec&&!yyjson_is_null(codec))){
        yyjson_mut_val *want=desired_preset(d,obj);if(!want)return false;
        const char *s=yyjson_get_str(v);size_t len=yyjson_get_len(v);
        if(s){trim(&s,&len);if(len){
            bool h264=yyjson_mut_equals_str(yyjson_mut_obj_get(obj,"video_codec"),"h264");int number;
            if((h264&&yyjson_mut_is_null(want))||(!h264&&(!preset_number(s,len,&number)||number<0||number>13))){
                *detail="invalid input: preset is incompatible with the selected codec (H.264 names or AV1 0..13)";return false;
            }
        }}
        if(!mutput(d,obj,"video_preset",want))return false;
    }
    v=yyjson_obj_get(update,"asr_model");
    if(yyjson_is_str(v)){
        const char *s=yyjson_get_str(v);size_t len=yyjson_get_len(v);trim(&s,&len);
        if(!mutput(d,obj,"asr_model",len?yyjson_mut_strncpy(d,s,len):yyjson_mut_null(d)))return false;
    }
    v=yyjson_obj_get(update,"youtube_subtitle_mode");
    if(yyjson_is_str(v)){
        if(!mutput(d,obj,"prefer_youtube_subtitles",yyjson_mut_bool(d,!eqv(v,"off"))))return false;
    }else{
        v=yyjson_obj_get(update,"prefer_youtube_subtitles");
        if(yyjson_is_bool(v)){
            const char *mode=!yyjson_get_bool(v)?"off":yyjson_mut_equals_str(yyjson_mut_obj_get(obj,"youtube_subtitle_mode"),"auto_source")?"auto_source":"target";
            if(!mutput(d,obj,"youtube_subtitle_mode",yyjson_mut_strcpy(d,mode)))return false;
        }
    }
    return true;
}
static const char *selection_error(vr_error *e){
    static const char *const allowed[]={"select a model in the global model service settings","selected translation provider was removed","selected translation model was removed",
       "provider catalog exceeds configured limit","translation provider base_url absent","unsupported translation provider API type","model maximum output must fit into context",
       "invalid stored translation token","translation base URL invalid","translation base URL requires HTTPS or loopback","invalid selected translation model","invalid stored reasoning effort"};
    static _Thread_local char message[256];
    if(e->code==VR_ERROR_UNAVAILABLE)return "upstream temporarily unavailable";
    if(e->code!=VR_ERROR_INVALID_ARGUMENT&&e->code!=VR_ERROR_NOT_FOUND)return "internal server error";
    for(size_t i=0;i<sizeof(allowed)/sizeof(*allowed);i++)if(!strcmp(e->message,allowed[i])){
        snprintf(message,sizeof(message),"%s%s",e->code==VR_ERROR_NOT_FOUND?"resource not found: ":"invalid input: ",allowed[i]);return message;
    }
    return "invalid input: model selection unavailable";
}
static int selection_status(vr_error *e){return e->code==VR_ERROR_NOT_FOUND?404:e->code==VR_ERROR_UNAVAILABLE?502:e->code==VR_ERROR_INVALID_ARGUMENT?400:500;}
int vr_subtitle_auto_profile_write(vr_db_pool *db,const char *body,size_t length,char **response,const char **detail,vr_error *e){
    *response=NULL;*detail=NULL;int code=500;
    yyjson_doc *in=canonical_request(body,length,e),*original=NULL,*norm=NULL,*catalog=NULL;
    yyjson_mut_doc *stored=NULL;vr_db_transaction *tx=NULL;vr_db_result *res=NULL;
    vr_json_document *raw=NULL,*out=NULL;char *buffer=NULL,*provider=NULL,*model=NULL;size_t bytes=0;
    if(!in){code=400;*detail="invalid JSON body";goto done;}
    yyjson_val *update=yyjson_doc_get_root(in);
    code=validate_update(update,detail);if(code!=200)goto done;code=500;
    if(!vr_db_transaction_begin(db,&tx,e)||!vr_db_transaction_query(tx,
        "SELECT set_config('lock_timeout','250ms',true),set_config('statement_timeout','1s',true)",0,NULL,&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtextextended('app.settings:subtitle.auto_profile',0))",0,NULL,&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    if(!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.auto_profile','{}'::jsonb,0) ON CONFLICT(key) DO NOTHING",0,NULL,&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    if(!vr_db_transaction_query(tx,"SELECT value_json::text FROM app_settings WHERE key='subtitle.auto_profile' FOR UPDATE",0,NULL,&res,e))goto done;
    if(vr_db_result_rows(res)){size_t n;const char *s=vr_db_result_value(res,0,0,&n);if(!s||n>PROFILE_MAX)goto done;original=yyjson_read(s,n,0);if(!original)goto done;}
    vr_db_result_free(res);res=NULL;
    if(original&&yyjson_is_obj(yyjson_doc_get_root(original)))stored=yyjson_doc_mut_copy(original,NULL);
    else{stored=yyjson_mut_doc_new(NULL);if(stored)yyjson_mut_doc_set_root(stored,yyjson_mut_obj(stored));}
    if(!stored||!yyjson_mut_doc_get_root(stored))goto done;
    if(!patch_profile(stored,update,detail)){if(*detail)code=400;goto done;}
    buffer=yyjson_mut_write(stored,0,&bytes);if(!buffer||bytes>PROFILE_MAX)goto done;
    if(!vr_json_parse(buffer,bytes,PROFILE_MAX,&raw,e)||!vr_json_parse(defaults,strlen(defaults),PROFILE_MAX,&out,e)||!normalize(out,raw,e))goto done;
    size_t response_bytes=0;if(!vr_json_write(out,response,&response_bytes,e))goto done;
    norm=yyjson_read(*response,response_bytes,0);if(!norm)goto done;
    yyjson_val *normalized=yyjson_doc_get_root(norm),*prefix=yyjson_obj_get(normalized,"auto_dub_p2_prefix");
    if(!mutput(stored,yyjson_mut_doc_get_root(stored),"auto_dub_p2_prefix",yyjson_val_mut_copy(stored,prefix)))goto done;
    bool model_changed=yyjson_obj_get(update,"translate_model_provider_id")||yyjson_obj_get(update,"translate_model_id");
    bool enables_openai=yyjson_get_bool(yyjson_obj_get(normalized,"translate_enabled"))&&eqv(yyjson_obj_get(normalized,"translate_provider"),"openai")&&
        (yyjson_obj_get(update,"translate_enabled")||yyjson_obj_get(update,"translate_provider"));
    yyjson_val *p=yyjson_obj_get(normalized,"translate_model_provider_id"),*m=yyjson_obj_get(normalized,"translate_model_id");
    bool empty_selection=(!yyjson_is_str(p)||!yyjson_get_len(p))&&(!yyjson_is_str(m)||!yyjson_get_len(m));
    bool no_model=empty_selection&&(eqv(yyjson_obj_get(normalized,"translate_provider"),"index_translate")||!yyjson_get_bool(yyjson_obj_get(normalized,"translate_enabled")));
    if(enables_openai||(model_changed&&!no_model)){
        if(!vr_model_provider_select(normalized,"","",&provider,&model,e)){code=selection_status(e);*detail=selection_error(e);goto done;}
        if(enables_openai&&!strcmp(provider,"index_translate")){code=400;*detail="invalid input: select an OpenAI model service";goto done;}
        if(!strcmp(provider,"index_translate")){
            if(strcmp(model,"Index-Translate-35B-A3B")){code=400;*detail="invalid input: invalid Index-Translate model";goto done;}
        }else{
            if(!vr_db_transaction_query(tx,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.model_providers'),'{}')::text",0,NULL,&res,e))goto done;
            size_t n;const char *s=vr_db_result_value(res,0,0,&n);if(!s||n>PROFILE_MAX)goto done;
            catalog=yyjson_read(s,n,0);if(!catalog)goto done;
            vr_model_provider selected={0};bool ok=vr_model_provider_resolve(normalized,yyjson_doc_get_root(catalog),provider,model,&selected,e);
            vr_model_provider_clear(&selected);
            vr_db_result_free(res);res=NULL;if(!ok){code=selection_status(e);*detail=selection_error(e);goto done;}
        }
    }
    vr_secret_compat_free(buffer,bytes);buffer=NULL;bytes=0;
    buffer=yyjson_mut_write(stored,0,&bytes);if(!buffer||bytes>PROFILE_MAX)goto done;
    if(!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.auto_profile',$1::jsonb,1)"
       " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now()",1,(const char *const[]){buffer},&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    bool committed=vr_db_transaction_commit(tx,e);tx=NULL;if(committed)code=200;
done:
    vr_db_result_free(res);if(tx)vr_db_transaction_rollback(tx);
    yyjson_doc_free(in);yyjson_doc_free(original);yyjson_doc_free(norm);yyjson_doc_free(catalog);yyjson_mut_doc_free(stored);
    vr_json_document_free(raw);vr_json_document_free(out);free(provider);free(model);vr_secret_compat_free(buffer,bytes);
    if(code!=200){free(*response);*response=NULL;}
    if(!*detail)*detail="internal server error";
    return code;
}
