#include "videoroll/bili_archive_core.h"
#include <stdio.h>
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
static vr_bili_archive_text trim(vr_bili_archive_text t){
    int32_t l=0,r=(int32_t)t.length;
    while(l<r){int32_t n=l;UChar32 c;U8_NEXT((const uint8_t*)t.data,n,r,c);if(!white(c))break;l=n;}
    while(r>l){int32_t n=r;UChar32 c;U8_PREV((const uint8_t*)t.data,l,n,c);if(!white(c))break;r=n;}
    return(vr_bili_archive_text){t.data+l,(size_t)(r-l)};
}
static bool scalars(vr_bili_archive_text t,size_t *count,bool *control){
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
static vr_bili_archive_text string(yyjson_val *v){
    return yyjson_is_str(v)?(vr_bili_archive_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_bili_archive_text){"",0};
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
static yyjson_doc *metadata_doc(vr_bili_archive_text raw){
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
static bool str_default(yyjson_val *root,const char *key,bool required,vr_bili_archive_text *out){
    yyjson_val *v=yyjson_obj_get(root,key);
    if(!v&&!required){*out=(vr_bili_archive_text){"",0};return true;}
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
static bool put(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,yyjson_mut_val *val){
    yyjson_mut_val *k=yyjson_mut_strcpy(d,key);return k&&val&&yyjson_mut_obj_put(obj,k,val);
}
static bool put_text(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,vr_bili_archive_text text){
    return put(d,obj,key,yyjson_mut_strncpy(d,text.data,text.length));
}
static bool put_int(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,int64_t n){
    return put(d,obj,key,yyjson_mut_sint(d,n));
}
static bool put_literal(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,const char *v){
    return put(d,obj,key,yyjson_mut_strcpy(d,v));
}
static int err(char detail[256],int code,const char *message){snprintf(detail,256,"%s",message);return code;}
int vr_bili_archive_body(vr_bili_archive_text raw,bool direct,const vr_bili_archive_part *parts,size_t count,char **json,char detail[256]){
    if(!json||!detail)return 500;
    *json=NULL;detail[0]=0;
    if(!raw.data||raw.length>INPUT_MAX||count>2||(!parts&&count))
        return err(detail,501,"archive metadata/parts exceed qualified bounds");
    yyjson_doc *doc=metadata_doc(raw);
    if(!doc)return err(detail,501,"archive metadata exceeds qualified Value bounds");
    yyjson_val *root=yyjson_doc_get_root(doc),*tags=yyjson_obj_get(root,"tags"),*v=yyjson_obj_get(root,"copyright");
    vr_bili_archive_text title,desc,source,cover;
    int64_t tid=0,copyright=2,topic=0,mission=0;bool has_topic=false,has_mission=false;
    int status=400;yyjson_mut_doc *out=NULL;char *joined=NULL;
    const char *message=direct?"Bilibili direct metadata invalid":"Bilibili metadata schema invalid";
    if(!yyjson_is_obj(root)||!str_default(root,"title",true,&title)||!str_default(root,"desc",false,&desc)||
       !str_default(root,"source",false,&source)||!str_default(root,"cover",false,&cover)||
       !integer(yyjson_obj_get(root,"typeid"),&tid)||tid<0||tid>UINT32_MAX||!yyjson_is_arr(tags)||
       (v&&(!integer(v,&copyright)||copyright<0||copyright>UINT8_MAX))||
       !opt_int(root,"topic_id",&has_topic,&topic)||!opt_int(root,"mission_id",&has_mission,&mission))goto done;
    size_t idx,n;yyjson_val *item;
    yyjson_arr_foreach(tags,idx,n,item){if(!yyjson_is_str(item))goto done;}
    status=501;message="archive metadata exceeds qualified text bounds";
    size_t title_n;
    if(!scalars(title,&title_n,NULL)||desc.length>TEXT_MAX||source.length>TEXT_MAX||cover.length>TEXT_MAX)goto done;
    yyjson_arr_foreach(tags,idx,n,item){size_t len;if(!scalars(string(item),&len,NULL))goto done;}
    status=400;message="Bilibili title must contain 1-80 characters";
    if(!trim(title).length||title_n>80)goto done;
    message="Bilibili partition typeid is required";if(!tid)goto done;
    message="Bilibili requires 1-10 nonempty valid tags";
    if(!yyjson_arr_size(tags)||yyjson_arr_size(tags)>10)goto done;
    size_t joined_n=0;
    yyjson_arr_foreach(tags,idx,n,item){
        vr_bili_archive_text t=string(item);size_t len=0;
        if(!scalars(t,&len,NULL)||!trim(t).length||len>30)goto done;
        joined_n+=t.length+(idx?1U:0U);
    }
    message="Bilibili copyright type must be 1 or 2";if(copyright!=1&&copyright!=2)goto done;
    message="reposted Bilibili video requires original source";if(copyright==2&&!trim(source).length)goto done;
    message="Bilibili topic/mission IDs must be positive (platform eligibility must be checked separately)";
    if((has_topic&&topic<=0)||(has_mission&&mission<=0))goto done;
    yyjson_val *k;
    yyjson_obj_foreach(root,idx,n,k,item){
        if(base_field(k))continue;
        if(!extra_valid(k,item)){
            if(!simple_key(k)){status=501;message="unsupported metadata key outside qualified diagnostic bounds";goto done;}
            snprintf(detail,256,"Bilibili metadata field \"%s\" is unsupported or invalid in native publisher",yyjson_get_str(k));
            message=NULL;goto done;
        }
    }
    status=501;message="archive fabricated parts exceed qualified bounds";
    for(size_t i=0;i<count;i++){size_t len;if(!scalars(parts[i].filename,&len,NULL)||!scalars(parts[i].title,&len,NULL))goto done;}
    status=500;message="synthetic archive body projection unavailable";
    joined=malloc(joined_n+1);if(!joined)goto done;
    size_t pos=0;
    yyjson_arr_foreach(tags,idx,n,item){vr_bili_archive_text t=string(item);if(idx)joined[pos++]=',';memcpy(joined+pos,t.data,t.length);pos+=t.length;}
    joined[pos]=0;
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *obj=yyjson_mut_obj(out),*videos=yyjson_mut_arr(out),*subtitle=yyjson_mut_obj(out);
    if(!obj||!videos||!subtitle)goto done;
    yyjson_mut_doc_set_root(out,obj);
    for(size_t i=0;i<count;i++){
        yyjson_mut_val *part=yyjson_mut_obj(out);
        if(!part||!put_text(out,part,"filename",parts[i].filename)||!put_text(out,part,"title",parts[i].title)||
           !put_literal(out,part,"desc","")||!put_int(out,part,"cid",parts[i].cid)||!yyjson_mut_arr_append(videos,part))goto done;
    }
    if(!put(out,obj,"videos",videos)||(cover.length&&!put_text(out,obj,"cover",cover))||
       !put_literal(out,obj,"cover43","")||!put_text(out,obj,"title",title)||!put_int(out,obj,"copyright",copyright)||
       (copyright==2&&!put_text(out,obj,"source",source))||!put_int(out,obj,"tid",tid)||
       !put_text(out,obj,"tag",(vr_bili_archive_text){joined,joined_n})||!put_text(out,obj,"desc",desc)||
       !put_int(out,obj,"desc_format_id",9999)||!put_int(out,obj,"recreate",-1)||!put_literal(out,obj,"dynamic","")||
       !put_int(out,obj,"interactive",0)||!put_int(out,obj,"act_reserve_create",0)||!put_int(out,obj,"no_disturbance",0)||
       !put_int(out,obj,"no_reprint",1)||!put_int(out,subtitle,"open",0)||!put_literal(out,subtitle,"lan","")||
       !put(out,obj,"subtitle",subtitle)||!put_int(out,obj,"dolby",0)||!put_int(out,obj,"lossless_music",0)||
       !put_int(out,obj,"web_os",3)||(has_topic&&!put_int(out,obj,"topic_id",topic))||
       (has_mission&&!put_int(out,obj,"mission_id",mission))||!put_literal(out,obj,"csrf","synthetic-inert"))goto done;
    yyjson_obj_foreach(root,idx,n,k,item){
        if(base_field(k)||keyeq(k,"activity_name")||yyjson_is_null(item))continue;
        const char *name=keyeq(k,"up_close_danmaku")?"up_close_danmu":yyjson_get_str(k);
        if(!put(out,obj,name,yyjson_val_mut_copy(out,item)))goto done;
    }
    size_t bytes=0;*json=yyjson_mut_write(out,0,&bytes);
    if(!*json)goto done;
    if(bytes>OUTPUT_MAX){free(*json);*json=NULL;status=501;message="archive body exceeds qualified bounds";goto done;}
    status=200;message=NULL;
done:
    if(message)snprintf(detail,256,"%s",message);
    free(joined);yyjson_mut_doc_free(out);yyjson_doc_free(doc);return status;
}
