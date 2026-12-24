#include "videoroll/bili_subtitle_plan_core.h"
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
static vr_bili_subtitle_plan_text string(yyjson_val *v){
    return yyjson_is_str(v)?(vr_bili_subtitle_plan_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_bili_subtitle_plan_text){"",0};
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
static yyjson_doc *decoded_doc(vr_bili_subtitle_plan_text raw){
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
static bool equal(vr_bili_subtitle_plan_text a,vr_bili_subtitle_plan_text b){
    return a.length==b.length&&(!a.length||!memcmp(a.data,b.data,a.length));
}
static bool valid_text(vr_bili_subtitle_plan_text text){
    if(!text.data||text.length>TEXT_MAX)return false;
    for(int32_t i=0;i<(int32_t)text.length;){UChar32 cp;U8_NEXT((const uint8_t*)text.data,i,(int32_t)text.length,cp);if(cp<0)return false;}
    return true;
}
static vr_bili_subtitle_plan_text trim(vr_bili_subtitle_plan_text t){
    int32_t l=0,r=(int32_t)t.length;
    while(l<r){int32_t n=l;UChar32 c;U8_NEXT((const uint8_t*)t.data,n,r,c);if(!white(c))break;l=n;}
    while(r>l){int32_t n=r;UChar32 c;U8_PREV((const uint8_t*)t.data,l,n,c);if(!white(c))break;r=n;}
    return(vr_bili_subtitle_plan_text){t.data+l,(size_t)(r-l)};
}
static unsigned char lower(unsigned char c){
    if(c>='A'&&c<='Z')return (unsigned char)(c-'A'+'a');
    return c=='_'?'-':c;
}
static bool lang_eq(vr_bili_subtitle_plan_text t,const char *s){
    size_t n=strlen(s);if(t.length!=n)return false;
    for(size_t i=0;i<n;i++)if(lower((unsigned char)t.data[i])!=(unsigned char)s[i])return false;
    return true;
}
enum lang {OTHER,ZH,EN};
static enum lang language(vr_bili_subtitle_plan_text text){
    vr_bili_subtitle_plan_text t=trim(text);
    if(lang_eq(t,"en")||lang_eq(t,"english")||lang_eq(t,"eng")||
        (t.length>=3&&lower((unsigned char)t.data[0])=='e'&&lower((unsigned char)t.data[1])=='n'&&lower((unsigned char)t.data[2])=='-'))return EN;
    if(lang_eq(t,"zh")||lang_eq(t,"chinese")||lang_eq(t,"cmn")||lang_eq(t,"zh-cn")||lang_eq(t,"zh-hans"))return ZH;
    return OTHER;
}
static int fail(const char **detail,int code,const char *message){*detail=message;return code;}
static int output(yyjson_mut_doc *doc,yyjson_mut_val *v,char **json,const char **detail){
    if(!doc||!v){yyjson_mut_doc_free(doc);return fail(detail,500,"synthetic subtitle plan projection unavailable");}
    yyjson_mut_doc_set_root(doc,v);
    size_t n=0;*json=yyjson_mut_write(doc,0,&n);yyjson_mut_doc_free(doc);
    if(!*json)return fail(detail,500,"synthetic subtitle plan projection unavailable");
    if(n>OUTPUT_MAX){free(*json);*json=NULL;return fail(detail,501,"synthetic subtitle plan output outside qualified bounds");}
    *detail=NULL;return 200;
}
static bool add(yyjson_mut_doc *doc,yyjson_mut_val *arr,const char *lan,const char *key){
    yyjson_mut_val *v=yyjson_mut_obj(doc);
    return v&&yyjson_mut_obj_add_strcpy(doc,v,"lan",lan)&&yyjson_mut_obj_add_strcpy(doc,v,"key",key)&&yyjson_mut_arr_append(arr,v);
}
int vr_bili_subtitle_select_tracks(vr_bili_subtitle_plan_text raw,vr_bili_subtitle_plan_text legacy_target,
    vr_bili_subtitle_plan_text legacy_source,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;
    if(!valid_text(legacy_source)||!valid_text(legacy_target))return fail(detail,501,"synthetic legacy language outside qualified bounds");
    yyjson_doc *doc=decoded_doc(raw);
    if(!doc)return fail(detail,501,"synthetic subtitle snapshot outside qualified Value bounds");
    yyjson_val *root=yyjson_doc_get_root(doc),*source_key=yyjson_obj_get(root,"source_language"),
        *target_key=yyjson_obj_get(root,"target_language");
    vr_bili_subtitle_plan_text source=legacy_source,target=legacy_target;
    if(source_key)source=yyjson_is_str(source_key)?string(source_key):(vr_bili_subtitle_plan_text){"auto",4};
    else{
        yyjson_val *v=yyjson_obj_get(yyjson_obj_get(root,"youtube_subtitle"),"language");
        if(yyjson_is_str(v))source=string(v);
    }
    if(yyjson_is_str(target_key))target=string(target_key);
    else{
        yyjson_val *v=yyjson_obj_get(yyjson_obj_get(root,"selective_translation_profile"),"target_lang");
        if(yyjson_is_str(v))target=string(v);
    }
    bool translated=yyjson_is_true(yyjson_obj_get(root,"translation"));
    enum lang s=language(source),t=language(target);
    yyjson_doc_free(doc);
    /* Inert selection callback substitutes for original cue/SRT/hash work. */
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=out?yyjson_mut_arr(out):NULL;
    if(!arr)return output(out,NULL,json,detail);
    bool ok=true;
    if(translated&&t==ZH)ok=add(out,arr,"zh","translated");
    else if(s==ZH)ok=add(out,arr,"zh","source");
    if(ok){
        if(s==EN)ok=add(out,arr,"en","source");
        else if(translated&&t==EN)ok=add(out,arr,"en","translated");
    }
    if(!ok)return output(out,NULL,json,detail);
    if(!yyjson_mut_arr_size(arr)){yyjson_mut_doc_free(out);return fail(detail,409,"no verified Chinese or English native subtitle language");}
    return output(out,arr,json,detail);
}
static int order(const void *a,const void *b){
    int64_t x=*(const int64_t*)a,y=*(const int64_t*)b;
    return x<y?-1:x>y?1:0;
}
int vr_bili_subtitle_project_cids(vr_bili_subtitle_plan_text raw,bool owner_mode,int64_t aid,
    vr_bili_subtitle_plan_text bvid,int16_t expected,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;
    if(!valid_text(bvid))return fail(detail,501,"synthetic subtitle archive identifier outside qualified bounds");
    yyjson_doc *doc=decoded_doc(raw);
    if(!doc)return fail(detail,501,"synthetic subtitle archive Value outside qualified bounds");
    yyjson_val *root=yyjson_doc_get_root(doc),*data=yyjson_obj_get(root,"data");
    yyjson_val *identity=owner_mode?yyjson_obj_get(data,"archive"):data;
    yyjson_val *bv=yyjson_obj_get(identity,"bvid");
    int64_t actual=0;bool have_aid=integer(yyjson_obj_get(identity,"aid"),&actual);
    int status=409;const char *message=owner_mode?"subtitle owner archive identity mismatch":"subtitle archive identity mismatch";
    int64_t *ids=NULL,*sorted=NULL;yyjson_mut_doc *out=NULL;
    if((owner_mode?(!have_aid||actual!=aid):(have_aid&&actual!=aid))||
        (yyjson_is_str(bv)&&!equal(string(bv),bvid)))goto done;
    status=502;message="Bilibili archive pages not ready";
    yyjson_val *pages=yyjson_obj_get(data,owner_mode?"videos":"pages");
    if(!yyjson_is_arr(pages))goto done;
    size_t count=yyjson_arr_size(pages);
    status=500;message="synthetic subtitle CID projection unavailable";
    if(count){
        ids=malloc(count*sizeof(*ids));sorted=malloc(count*sizeof(*sorted));if(!ids||!sorted)goto done;
    }
    status=502;message="Bilibili pages have invalid cid";
    yyjson_val *page;size_t i,n;
    yyjson_arr_foreach(pages,i,n,page)if(!integer(yyjson_obj_get(page,"cid"),&ids[i]))goto done;
    message="Bilibili pages not ready or do not match published parts";
    if(expected<0||count!=(size_t)expected)goto done;
    for(i=0;i<count;i++){if(ids[i]<=0)goto done;sorted[i]=ids[i];}
    if(count>1)qsort(sorted,count,sizeof(*sorted),order);
    for(i=1;i<count;i++)if(sorted[i]==sorted[i-1])goto done;
    out=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=out?yyjson_mut_arr(out):NULL;
    bool ok=arr!=NULL;
    for(i=0;ok&&i<count;i++)ok=yyjson_mut_arr_append(arr,yyjson_mut_sint(out,ids[i]));
    status=output(out,ok?arr:NULL,json,detail);out=NULL;message=NULL;
done:
    yyjson_mut_doc_free(out);free(ids);free(sorted);yyjson_doc_free(doc);
    return message?fail(detail,status,message):status;
}
