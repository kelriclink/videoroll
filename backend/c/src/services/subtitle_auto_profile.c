#include "videoroll/subtitle_auto_profile.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define PROFILE_MAX (4U*1024U*1024U)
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
bool vr_subtitle_auto_profile_read(vr_db_pool *db,char **response,vr_error *e) {
    vr_db_result *r=NULL;vr_json_document *raw=NULL,*out=NULL;
    *response=NULL;
    if (!vr_db_query_params(db,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}'::jsonb)::text",
                            0,NULL,&r,e)) return false;
    size_t n=0;const char *s=vr_db_result_value(r,0,0,&n);
    bool okay=s && vr_json_parse(s,n,PROFILE_MAX,&raw,e) &&
        vr_json_parse(defaults,strlen(defaults),PROFILE_MAX,&out,e) &&
        normalize(out,raw,e) && vr_json_write(out,response,&n,e);
    vr_db_result_free(r);vr_json_document_free(raw);vr_json_document_free(out);return okay;
}
