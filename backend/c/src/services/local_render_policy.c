#include "videoroll/local_render_policy.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define INPUT_MAX (4U*1024U*1024U)
#define NODE_MAX 200000U
typedef struct {const char *s;size_t n;} span;
typedef struct {bool some;uint64_t n;} opt_int;
typedef struct {
    bool enabled;
    uint64_t slots;
    span codec,preset,control;
    opt_int quality,bitrate,depth;
} device_profile_value;
typedef struct {
    device_profile_value intel,nvidia;
    bool allow_device_codec,software_fallback;
    span uuid;
    uint64_t min_free;
} policy_value;
typedef struct {
    bool burn_in,soft_sub,use_intel;
    span codec,preset,control,ass_style;
    opt_int quality,bitrate;
} render_profile_value;
static int fail(vr_error *e,int status,const char *msg){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);
    return status;
}
static span lit(const char *s){return (span){s,strlen(s)};}
static span string(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};}
static bool eq(span s,const char *b){size_t n=strlen(b);return s.s&&s.n==n&&!memcmp(s.s,b,n);}
static yyjson_val *last(yyjson_val *obj,const char *name){
    yyjson_val *key,*v,*out=NULL;size_t i,n;
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,key,v){if(eq(string(key),name))out=v;}}
    return out;
}
static bool all_keys(yyjson_val *obj,const char *const *names,size_t count){
    if(!yyjson_is_obj(obj))return false;
    yyjson_val *key,*v;size_t i,n;
    yyjson_obj_foreach(obj,i,n,key,v){
        (void)v;bool found=false;
        for(size_t k=0U;k<count;++k)if(eq(string(key),names[k])){found=true;break;}
        if(!found)return false;
    }
    return true;
}
static bool optional(yyjson_val *v){return !v||yyjson_is_null(v);}
static bool digit(unsigned char c){return c>='0'&&c<='9';}
static bool uint_text(span s,uint64_t *out){
    size_t i=0U;if(s.n&&s.s[0]=='+')++i;
    if(i==s.n)return false;
    uint64_t x=0U;
    for(;i<s.n;++i){
        unsigned char c=(unsigned char)s.s[i];if(!digit(c))return false;
        unsigned int d=(unsigned int)(c-'0');if(x>(UINT64_MAX-d)/10U)return false;
        x=x*10U+d;
    }
    *out=x;return true;
}
static bool int_text(span s,int64_t *out){
    bool negative=s.n&&s.s[0]=='-';
    if(negative){++s.s;--s.n;if(s.n&&s.s[0]=='+')return false;}
    uint64_t n;
    if(!uint_text(s,&n))return false;
    if(negative){
        if(n>UINT64_C(9223372036854775808))return false;
        *out=n==UINT64_C(9223372036854775808)?INT64_MIN:-(int64_t)n;
    }else{
        if(n>(uint64_t)INT64_MAX)return false;
        *out=(int64_t)n;
    }
    return true;
}
static span raw_number(yyjson_val *v){return yyjson_is_raw(v)?(span){yyjson_get_raw(v),yyjson_get_len(v)}:(span){NULL,0U};}
static bool uint_value(yyjson_val *v,uint64_t max,uint64_t *out){
    span s=raw_number(v);uint64_t n;
    if(!s.s||!uint_text(s,&n)||n>max)return false;
    *out=n;return true;
}
static bool int_value(yyjson_val *v,int64_t *out){
    span s=raw_number(v);int64_t n;
    if(!s.s||eq(s,"-0")||!int_text(s,&n))return false;
    *out=n;return true;
}
/* Explicit envelope for JSON Value. Retain exact integer tokens, and
 * recognize bounded decimal floats as noninteger typed values. */
static bool qualified_number(span s){
    uint64_t u;int64_t i;
    if(uint_text(s,&u)||int_text(s,&i))return true;
    size_t pos=0U,digits=0U,fraction=0U;bool point=false;
    if(s.n&&s.s[0]=='-')++pos;
    for(;pos<s.n;++pos){
        unsigned char c=(unsigned char)s.s[pos];
        if(c=='.'&&!point&&digits){point=true;continue;}
        if(!digit(c)||++digits>15U)return false;
        if(point)++fraction;
    }
    return point&&fraction!=0U;
}
static bool qualify(yyjson_val *v,unsigned int depth,size_t *count){
    if(++*count>NODE_MAX)return false;
    if(yyjson_is_raw(v))return qualified_number(raw_number(v));
    if(!yyjson_is_arr(v)&&!yyjson_is_obj(v))return true;
    if(depth>=127U)return false;
    yyjson_val *key,*item;size_t i,n;
    if(yyjson_is_arr(v)){yyjson_arr_foreach(v,i,n,item){if(!qualify(item,depth+1U,count))return false;}}
    else{yyjson_obj_foreach(v,i,n,key,item){if(!qualify(item,depth+1U,count))return false;}}
    return true;
}
static bool bool_value(yyjson_val *v,bool *out){
    if(!yyjson_is_bool(v))return false;
    *out=yyjson_get_bool(v);return true;
}
static bool opt_string(yyjson_val *v,span *out){
    *out=string(v);return out->s||optional(v);
}
static bool opt_number(yyjson_val *v,uint64_t max,opt_int *out){
    if(optional(v)){*out=(opt_int){0};return true;}
    uint64_t n;if(!uint_value(v,max,&n))return false;
    *out=(opt_int){true,n};return true;
}
/* Serde-derived structures accept a sequence in declaration order. Only
 * the final DeviceProfile.bit_depth has #[serde(default)] for an omitted
 * sequence element; missing other positional fields remains a type error. */
static yyjson_val *struct_field(yyjson_val *v,const char *name,size_t index){
    return yyjson_is_arr(v)?yyjson_arr_get(v,index):last(v,name);
}
static bool struct_shape(yyjson_val *v,const char *const *keys,size_t min,size_t max,bool sequence){
    if(yyjson_is_arr(v))return sequence&&yyjson_arr_size(v)>=min&&yyjson_arr_size(v)<=max;
    return all_keys(v,keys,max);
}
static bool parse_device_shape(yyjson_val *v,device_profile_value *out,bool sequence){
    static const char *const keys[]={"enabled","slots","codec","quality","preset","rate_control","bitrate_kbps","bit_depth"};
    if(!struct_shape(v,keys,7U,8U,sequence))return false;
    device_profile_value x={0};
    x.codec=string(struct_field(v,"codec",2U));x.control=string(struct_field(v,"rate_control",5U));
    if(!x.codec.s||!x.control.s||!bool_value(struct_field(v,"enabled",0U),&x.enabled)||
       !uint_value(struct_field(v,"slots",1U),UINT64_MAX,&x.slots)||
       !opt_number(struct_field(v,"quality",3U),UINT8_MAX,&x.quality)||
       !opt_string(struct_field(v,"preset",4U),&x.preset)||
       !opt_number(struct_field(v,"bitrate_kbps",6U),UINT32_MAX,&x.bitrate)||
       !opt_number(struct_field(v,"bit_depth",7U),UINT8_MAX,&x.depth))return false;
    *out=x;return true;
}
static bool parse_device(yyjson_val *v,device_profile_value *out){return parse_device_shape(v,out,false);}
static bool parse_policy_shape(yyjson_val *v,policy_value *out,bool sequence){
    static const char *const keys[]={"intel","nvidia","allow_device_codec","software_fallback","nvidia_uuid","nvidia_min_free_mib"};
    if(!struct_shape(v,keys,6U,6U,sequence))return false;
    policy_value x={0};
    if(!parse_device_shape(struct_field(v,"intel",0U),&x.intel,sequence)||
       !parse_device_shape(struct_field(v,"nvidia",1U),&x.nvidia,sequence)||
       !bool_value(struct_field(v,"allow_device_codec",2U),&x.allow_device_codec)||
       !bool_value(struct_field(v,"software_fallback",3U),&x.software_fallback)||
       !opt_string(struct_field(v,"nvidia_uuid",4U),&x.uuid)||
       !uint_value(struct_field(v,"nvidia_min_free_mib",5U),UINT64_MAX,&x.min_free))return false;
    *out=x;return true;
}
static bool parse_policy(yyjson_val *v,policy_value *out){return parse_policy_shape(v,out,false);}
static policy_value default_policy(void){
    return (policy_value){
      .intel={.enabled=true,.slots=2U,.codec=lit("av1"),.control=lit("auto")},
      .nvidia={.enabled=true,.slots=1U,.codec=lit("h264"),.quality={true,23U},.preset=lit("p5"),.control=lit("cqp")},
      .allow_device_codec=false,.software_fallback=true,.min_free=8192U};
}
static const char *normalized_codec(span s){
    if(eq(s,"h264")||eq(s,"avc"))return "h264";
    if(eq(s,"hevc")||eq(s,"h265"))return "hevc";
    if(eq(s,"av1"))return "av1";
    return NULL;
}
static bool one_of(span s,const char *const *words,size_t count){
    for(size_t i=0U;i<count;++i)if(eq(s,words[i]))return true;
    return false;
}
static bool device_valid(const device_profile_value *p,bool nvidia){
    const char *codec=normalized_codec(p->codec);
    bool is_task=eq(p->codec,"task"),is_hevc=codec&&!strcmp(codec,"hevc");
    if(!is_task&&(!codec||(nvidia&&!strcmp(codec,"av1"))))return false;
    if(p->depth.some&&(!nvidia||(p->depth.n!=8U&&
       !(p->depth.n==10U&&(is_task||is_hevc)))))return false;
    if(p->slots<1U||p->slots>3U||(p->quality.some&&p->quality.n>(nvidia?51U:63U)))return false;
    if(p->preset.s){
        static const char *const nv[]={"p1","p2","p3","p4","p5","p6","p7"};
        static const char *const in[]={"ultrafast","superfast","veryfast","faster","fast","medium","slow","slower","veryslow","placebo"};
        if(nvidia){
            if(!one_of(p->preset,nv,sizeof(nv)/sizeof(nv[0])))return false;
        }else if(!one_of(p->preset,in,sizeof(in)/sizeof(in[0]))){
            uint64_t q;if(!uint_text(p->preset,&q)||q>13U)return false;
        }
    }
    bool rate=eq(p->control,"vbr")||eq(p->control,"cbr");
    if(!rate&&!eq(p->control,"auto")&&!eq(p->control,"cqp"))return false;
    if(p->bitrate.some&&(p->bitrate.n<100U||p->bitrate.n>120000U))return false;
    return !rate||p->bitrate.some;
}
static bool valid_uuid(span s){
    if(!s.s||s.n<=4U||s.n>64U||memcmp(s.s,"GPU-",4U))return false;
    for(size_t i=4U;i<s.n;++i){
        unsigned char c=(unsigned char)s.s[i];
        if(!digit(c)&&!(c>='a'&&c<='f')&&!(c>='A'&&c<='F')&&c!='-')return false;
    }
    return true;
}
static const char *validation_error(policy_value p){
    if(!device_valid(&p.intel,false))return "invalid intel render profile";
    if(!device_valid(&p.nvidia,true))return "invalid nvidia render profile";
    if(p.min_free<1024U||p.min_free>32768U||(p.uuid.s&&!valid_uuid(p.uuid)))return "invalid NVIDIA UUID or reserved memory";
    return NULL;
}
static bool add_span(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,span s){
    yyjson_mut_val *v=s.s?yyjson_mut_strncpy(d,s.s,s.n):yyjson_mut_null(d);
    return v&&yyjson_mut_obj_add_val(d,o,key,v);
}
static bool add_opt(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,opt_int n){
    yyjson_mut_val *v=n.some?yyjson_mut_uint(d,n.n):yyjson_mut_null(d);
    return v&&yyjson_mut_obj_add_val(d,o,key,v);
}
static yyjson_mut_val *encode_device(yyjson_mut_doc *d,device_profile_value p){
    yyjson_mut_val *o=yyjson_mut_obj(d);
    if(!o||!yyjson_mut_obj_add_bool(d,o,"enabled",p.enabled)||!yyjson_mut_obj_add_uint(d,o,"slots",p.slots)||
       !add_span(d,o,"codec",p.codec)||!add_opt(d,o,"quality",p.quality)||!add_span(d,o,"preset",p.preset)||
       !add_span(d,o,"rate_control",p.control)||!add_opt(d,o,"bitrate_kbps",p.bitrate)||!add_opt(d,o,"bit_depth",p.depth))return NULL;
    return o;
}
static yyjson_mut_val *encode_policy(yyjson_mut_doc *d,policy_value p){
    yyjson_mut_val *o=yyjson_mut_obj(d),*intel=encode_device(d,p.intel),*nvidia=encode_device(d,p.nvidia);
    if(!o||!intel||!nvidia||!yyjson_mut_obj_add_val(d,o,"intel",intel)||!yyjson_mut_obj_add_val(d,o,"nvidia",nvidia)||
       !yyjson_mut_obj_add_bool(d,o,"allow_device_codec",p.allow_device_codec)||
       !yyjson_mut_obj_add_bool(d,o,"software_fallback",p.software_fallback)||!add_span(d,o,"nvidia_uuid",p.uuid)||
       !yyjson_mut_obj_add_uint(d,o,"nvidia_min_free_mib",p.min_free))return NULL;
    return o;
}
static int policy_get(yyjson_val *root,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    yyjson_val *row=last(root,"row"),*cap=last(root,"capacity_text");
    int64_t version=0,capacity=1,n;
    bool configured=!optional(row);
    if(!optional(cap)){
        span s=string(cap);if(!s.s)return fail(e,503,"synthetic capacity outside qualified text");
        if(int_text(s,&n))capacity=n<1?1:n>6?6:n;
    }
    policy_value p=default_policy();
    if(configured){
        if(!yyjson_is_obj(row)||!int_value(last(row,"version"),&version)||version<INT32_MIN||version>INT32_MAX)
            return fail(e,503,"synthetic stored version outside qualified i32");
        yyjson_val *stored=last(row,"profiles");
        /* Serde struct sequence representations are not part of the qualified
         * stored-object subset. Explicit hold instead of fabricated rejection. */
        if(yyjson_is_arr(stored)||yyjson_is_arr(last(stored,"intel"))||yyjson_is_arr(last(stored,"nvidia")))
            return fail(e,503,"synthetic stored policy sequence outside qualified object shape");
        if(!parse_policy(stored,&p))return fail(e,400,"stored render device policy is invalid");
        const char *reason=validation_error(p);if(reason)return fail(e,400,reason);
    }
    *body=yyjson_mut_obj(d);yyjson_mut_val *profiles=encode_policy(d,p);
    if(!*body||!profiles||!yyjson_mut_obj_add_int(d,*body,"version",version)||
       !yyjson_mut_obj_add_bool(d,*body,"configured",configured)||
       !yyjson_mut_obj_add_val(d,*body,"profiles",profiles)||!yyjson_mut_obj_add_int(d,*body,"node_capacity",capacity))
        return fail(e,500,"unable to allocate synthetic render policy");
    return 200;
}
static int codec_choice(yyjson_val *root,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    device_profile_value p;bool override,nvidia;
    span task=string(last(root,"task_codec"));
    if(!task.s||!parse_device(last(root,"device"),&p)||
       !bool_value(last(root,"override_allowed"),&override)||!bool_value(last(root,"nvidia"),&nvidia))
        return fail(e,503,"synthetic codec choice outside qualified typed fields");
    const char *codec=normalized_codec(override&&!eq(p.codec,"task")?p.codec:task);
    if(nvidia&&codec&&!strcmp(codec,"av1"))codec=NULL;
    *body=codec?yyjson_mut_strcpy(d,codec):yyjson_mut_null(d);
    return *body?200:fail(e,500,"unable to allocate synthetic codec choice");
}
static bool default_bool(yyjson_val *v,bool *out){return !v||bool_value(v,out);}
static bool default_string(yyjson_val *v,span *out){
    if(!v)return true;
    *out=string(v);return out->s!=NULL;
}
static bool parse_render(yyjson_val *v,render_profile_value *out){
    if(!yyjson_is_obj(v))return false;
    render_profile_value p={.burn_in=true,.codec=lit("h264"),.ass_style=lit("clean_white")};
    if(!default_bool(last(v,"burn_in"),&p.burn_in)||!default_bool(last(v,"soft_sub"),&p.soft_sub)||
       !default_bool(last(v,"use_intel_gpu"),&p.use_intel)||!default_string(last(v,"video_codec"),&p.codec)||
       !opt_number(last(v,"video_crf"),UINT8_MAX,&p.quality)||!opt_string(last(v,"video_preset"),&p.preset)||
       !opt_string(last(v,"rate_control"),&p.control)||!opt_number(last(v,"bitrate_kbps"),UINT32_MAX,&p.bitrate)||
       !default_string(last(v,"ass_style"),&p.ass_style))return false;
    *out=p;return true;
}
static int overlay_profile(yyjson_val *root,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *e){
    render_profile_value base;
    device_profile_value p;
    span codec=string(last(root,"selected_codec"));
    if(!codec.s||!parse_render(last(root,"base"),&base)||!parse_device(last(root,"device"),&p))
        return fail(e,503,"synthetic device profile outside qualified typed fields");
    base.codec=codec;
    if(p.quality.some)base.quality=p.quality;
    if(p.preset.s)base.preset=p.preset;
    base.control=p.control;
    base.bitrate=p.bitrate;
    *body=yyjson_mut_obj(d);
    if(!*body||!yyjson_mut_obj_add_bool(d,*body,"burn_in",base.burn_in)||
       !yyjson_mut_obj_add_bool(d,*body,"soft_sub",base.soft_sub)||!add_span(d,*body,"video_codec",base.codec)||
       !yyjson_mut_obj_add_bool(d,*body,"use_intel_gpu",base.use_intel)||!add_opt(d,*body,"video_crf",base.quality)||
       !add_span(d,*body,"video_preset",base.preset)||!add_span(d,*body,"rate_control",base.control)||
       !add_opt(d,*body,"bitrate_kbps",base.bitrate)||!add_span(d,*body,"ass_style",base.ass_style))
        return fail(e,500,"unable to allocate synthetic device render profile");
    return 200;
}
int vr_local_render_policy(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic local policy input outside qualified bounds");
    yyjson_doc *input=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!input)return fail(error,400,"synthetic local policy JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(input);size_t count=0U;
    int status=503;yyjson_mut_doc *out=NULL;yyjson_mut_val *body=NULL;
    if(!qualify(root,0U,&count)){status=fail(error,503,"synthetic local policy Value outside qualified bounds");goto done;}
    out=yyjson_mut_doc_new(NULL);
    if(!out){status=fail(error,500,"unable to allocate synthetic local policy");goto done;}
    span op=string(last(root,"op"));
    if(eq(op,"policy_get"))status=policy_get(root,out,&body,error);
    else if(eq(op,"choose_codec"))status=codec_choice(root,out,&body,error);
    else if(eq(op,"device_profile"))status=overlay_profile(root,out,&body,error);
    else status=fail(error,503,"synthetic local policy operation outside qualified bounds");
    if(status!=200)goto done;
    yyjson_mut_doc_set_root(out,body);
    *response=yyjson_mut_write(out,0U,NULL);
    if(!*response){status=fail(error,500,"unable to encode synthetic local policy");goto done;}
    vr_error_clear(error);
done:
    yyjson_mut_doc_free(out);yyjson_doc_free(input);return status;
}

/* Direct serde typed raw map differs from stored last-wins Value. */
static bool unique_fields(yyjson_val *v){
    if(!yyjson_is_obj(v)||yyjson_obj_size(v)>16U)return false;
    yyjson_val *key,*item;size_t i,n;
    yyjson_obj_foreach(v,i,n,key,item){
        (void)item;span k=string(key);yyjson_val *other,*ignored;size_t j,m;
        yyjson_obj_foreach(v,j,m,other,ignored){
            (void)ignored;if(j>=i)break;span o=string(other);
            if(k.n==o.n&&!memcmp(k.s,o.s,k.n))return false;
        }
    }return true;
}
static bool unique_struct(yyjson_val *v){return yyjson_is_arr(v)||unique_fields(v);}
int vr_local_render_update_decode_draft(const char *raw,size_t n,int32_t *version,char **profile,const char **semantic,vr_error *e){
    if(!version||!profile||*profile||!semantic||*semantic||!raw||n>INPUT_MAX)return fail(e,503,"render policy request outside qualified bounds");
    yyjson_doc *d=yyjson_read(raw,n,YYJSON_READ_NUMBER_AS_RAW);yyjson_mut_doc *out=NULL;
    if(!d)return fail(e,400,"render device policy JSON invalid");
    yyjson_val *v=yyjson_doc_get_root(d),*p=struct_field(v,"profiles",1U);size_t count=0;int64_t expected=0;
    static const char *const keys[]={"expected_version","profiles"};policy_value data;int code=422;
    if(!qualify(v,0,&count)){code=fail(e,503,"render policy request outside qualified typed bounds");goto done;}
    if(!struct_shape(v,keys,2U,2U,true)||!unique_struct(v)||!unique_struct(p)||
       !unique_struct(struct_field(p,"intel",0U))||!unique_struct(struct_field(p,"nvidia",1U))||
       !int_value(struct_field(v,"expected_version",0U),&expected)||expected<INT32_MIN||expected>INT32_MAX||
       !parse_policy_shape(p,&data,true)){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"render device policy data invalid");goto done;}
    out=yyjson_mut_doc_new(NULL);yyjson_mut_val *encoded=out?encode_policy(out,data):NULL;
    if(!encoded){code=fail(e,500,"render policy encoding failed");goto done;}
    yyjson_mut_doc_set_root(out,encoded);size_t written=0;char *text=yyjson_mut_write(out,0U,&written);
    if(!text||written>INPUT_MAX){free(text);code=fail(e,500,"render policy encoding failed");goto done;}
    *profile=text;*version=(int32_t)expected;*semantic=validation_error(data);code=200;
done:yyjson_mut_doc_free(out);yyjson_doc_free(d);return code;
}
int vr_local_render_policy_view_draft(const char *raw,size_t n,bool configured,int32_t version,const char *capacity_text,char **response,vr_error *e){
    if(!response||*response||(!configured&&(raw||n||version))||(configured&&(!raw||n>INPUT_MAX)))return fail(e,503,"render device policy view outside qualified bounds");
    yyjson_doc *d=NULL;yyjson_mut_doc *out=NULL;policy_value p=default_policy();int64_t capacity=1,value;int code=500;
    if(capacity_text&&int_text(lit(capacity_text),&value))capacity=value<1?1:value>6?6:value;
    if(configured){
        d=yyjson_read(raw,n,YYJSON_READ_NUMBER_AS_RAW);size_t count=0;yyjson_val *root=d?yyjson_doc_get_root(d):NULL;
        if(!root){code=fail(e,400,"stored render device policy is invalid");goto done;}
        if(!qualify(root,0,&count)){code=fail(e,503,"stored render device policy outside qualified bounds");goto done;}
        if(!parse_policy_shape(root,&p,true)){code=fail(e,400,"stored render device policy is invalid");goto done;}
        const char *reason=validation_error(p);if(reason){code=fail(e,400,reason);goto done;}
    }
    out=yyjson_mut_doc_new(NULL);yyjson_mut_val *body=out?yyjson_mut_obj(out):NULL,*profiles=out?encode_policy(out,p):NULL;
    if(!body||!profiles||!yyjson_mut_obj_add_int(out,body,"version",version)||!yyjson_mut_obj_add_bool(out,body,"configured",configured)||
       !yyjson_mut_obj_add_val(out,body,"profiles",profiles)||!yyjson_mut_obj_add_int(out,body,"node_capacity",capacity))goto done;
    yyjson_mut_doc_set_root(out,body);size_t written=0;char *text=yyjson_mut_write(out,0U,&written);
    if(!text||written>INPUT_MAX){free(text);goto done;}
    *response=text;code=200;
done:if(code==500)vr_error_set(e,VR_ERROR_INTERNAL,"render policy view encoding failed");
    yyjson_mut_doc_free(out);yyjson_doc_free(d);return code;
}
