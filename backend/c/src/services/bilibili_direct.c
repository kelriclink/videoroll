#include "videoroll/bilibili_direct.h"
#include "videoroll/storage.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define INPUT_LIMIT (2U*1024U*1024U)
typedef struct {const char *s;size_t n;} text;
typedef struct {text kind,key;} media;
typedef struct {media video;text title;} part;
static bool equals(text t,const char *str){return t.n==strlen(str)&&!memcmp(t.s,str,t.n);}
static bool same(text x,text y){return x.n==y.n&&!memcmp(x.s,y.s,x.n);}
static text string(yyjson_val *v){return (text){yyjson_get_str(v),yyjson_get_len(v)};}
static bool unique(yyjson_val *obj,const char *const *keys,size_t count){
    if(!yyjson_is_obj(obj)||count>64U)return false;
    uint64_t seen=0U;size_t i,max;yyjson_val *key,*value;
    yyjson_obj_foreach(obj,i,max,key,value){
        (void)value;
        text name=string(key);
        for(size_t k=0;k<count;k++)if(equals(name,keys[k])){
            uint64_t bit=UINT64_C(1)<<k;
            if(seen&bit)return false;
            seen|=bit;
        }
    }
    return true;
}
static bool ref_parse(yyjson_val *v,media *out){
    static const char *const keys[]={"type","key"};
    if(!unique(v,keys,2U))return false;
    yyjson_val *kind=yyjson_obj_get(v,"type"),*key=yyjson_obj_get(v,"key");
    if((kind&&!yyjson_is_str(kind))||!yyjson_is_str(key))return false;
    out->kind=kind?string(kind):(text){"storage",7U};out->key=string(key);return true;
}
static bool part_parse(yyjson_val *v,part *out){
    static const char *const keys[]={"video","title"};
    if(!unique(v,keys,2U)||!ref_parse(yyjson_obj_get(v,"video"),&out->video))return false;
    yyjson_val *title=yyjson_obj_get(v,"title");
    if(!yyjson_is_str(title))return false;
    out->title=string(title);return true;
}
static bool fail(vr_error *e,const char *message){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"%s",message);return false;}
static bool check_ref(media input,vr_error *e){
    if(!equals(input.kind,"storage"))return fail(e,"native Bilibili requires storage inputs; S3 bridge not configured");
    if(!vr_storage_key_valid(input.key.s,input.key.n))return fail(e,"invalid storage key");
    return true;
}
static bool title_valid(text t){
    size_t start,n;int32_t pos=0;size_t count=0;
    if(!vr_management_trim_unicode_space(t.s,t.n,&start,&n)||!n)return false;
    while(pos<(int32_t)t.n){
        UChar32 cp;U8_NEXT((const uint8_t*)t.s,pos,(int32_t)t.n,cp);
        if(cp<0||++count>80U)return false;
    }
    return true;
}
static yyjson_mut_val *ref_json(yyjson_mut_doc *doc,media input){
    yyjson_mut_val *v=yyjson_mut_obj(doc);
    if(!v||!yyjson_mut_obj_add_val(doc,v,"type",yyjson_mut_strncpy(doc,input.kind.s,input.kind.n))||
       !yyjson_mut_obj_add_val(doc,v,"key",yyjson_mut_strncpy(doc,input.key.s,input.key.n)))return NULL;
    return v;
}
static yyjson_mut_val *item_json(yyjson_mut_doc *doc,media input,text title,const char *kind){
    yyjson_mut_val *v=yyjson_mut_obj(doc);
    if(!v||!yyjson_mut_obj_add_val(doc,v,"key",yyjson_mut_strncpy(doc,input.key.s,input.key.n))||
       !yyjson_mut_obj_add_val(doc,v,"title",yyjson_mut_strncpy(doc,title.s,title.n))||
       !yyjson_mut_obj_add_str(doc,v,"kind",kind))return NULL;
    return v;
}
static yyjson_mut_val *part_json(yyjson_mut_doc *doc,part input){
    yyjson_mut_val *v=yyjson_mut_obj(doc),*r=ref_json(doc,input.video);
    if(!v||!r||!yyjson_mut_obj_add_val(doc,v,"video",r)||
       !yyjson_mut_obj_add_val(doc,v,"title",yyjson_mut_strncpy(doc,input.title.s,input.title.n)))return NULL;
    return v;
}
int vr_bilibili_direct_media_plan(const char *raw,size_t length,char **response,vr_error *e){
    *response=NULL;vr_error_clear(e);int status=500;
    if(!raw||!length||length>INPUT_LIMIT){fail(e,"invalid JSON body");return 400;}
    yyjson_doc *input=yyjson_read(raw,length,0U);yyjson_mut_doc *out=NULL;
    if(!input){fail(e,"invalid JSON body");return 400;}
    yyjson_val *root=yyjson_doc_get_root(input);
    static const char *const keys[]={"video","video_parts","cover","force_retry","typeid_mode"};
    if(!unique(root,keys,5U))goto data_error;
    media video,cover;part parts[2];memset(parts,0,sizeof(parts));
    bool force=false,have_cover=false;size_t count=0;
    text mode={"bilibili_predict",16U};
    yyjson_val *v=yyjson_obj_get(root,"force_retry");
    if(v){if(!yyjson_is_bool(v))goto data_error;force=yyjson_get_bool(v);}
    v=yyjson_obj_get(root,"typeid_mode");
    if(v){if(!yyjson_is_str(v))goto data_error;mode=string(v);}
    if(!ref_parse(yyjson_obj_get(root,"video"),&video))goto data_error;
    v=yyjson_obj_get(root,"video_parts");
    if(v){
        if(!yyjson_is_arr(v))goto data_error;
        size_t i,max;yyjson_val *p;
        yyjson_arr_foreach(v,i,max,p){
            part parsed;if(!part_parse(p,&parsed))goto data_error;
            if(count<2U)parts[count]=parsed;
            count++;
        }
    }
    v=yyjson_obj_get(root,"cover");
    if(v&&!yyjson_is_null(v)){if(!ref_parse(v,&cover))goto data_error;have_cover=true;}
    if(force){vr_error_set(e,VR_ERROR_CONFLICT,"force_retry risks duplicate external archives; reconcile before retry");status=409;goto done;}
    if(!equals(mode,"meta")&&!equals(mode,"bilibili_predict")&&!equals(mode,"ai_summary")){
        vr_error_set(e,VR_ERROR_CONFLICT,"unsupported Bilibili typeid_mode");status=409;goto done;
    }
    if(!check_ref(video,e))goto invalid;
    if(count!=0U&&count!=2U){fail(e,"video_parts must contain P1 and P2");goto invalid;}
    if(count==2U){
        if(!check_ref(parts[0].video,e)||!check_ref(parts[1].video,e))goto invalid;
        if(!same(parts[0].video.key,video.key)||same(parts[0].video.key,parts[1].video.key)){
            fail(e,"P1 must match video.key and P2 must be distinct");goto invalid;
        }
        for(size_t i=0;i<2U;i++)if(!title_valid(parts[i].title)){fail(e,"part title must contain 1–80 characters");goto invalid;}
    }
    if(have_cover&&!check_ref(cover,e))goto invalid;
    out=yyjson_mut_doc_new(NULL);if(!out)goto done;
    yyjson_mut_val *obj=yyjson_mut_obj(out),*plan=yyjson_mut_arr(out),*video_parts=yyjson_mut_arr(out);
    if(!obj||!plan||!video_parts)goto done;
    if(!count){
        yyjson_mut_val *item=item_json(out,video,(text){"",0U},"video_final");
        if(!item||!yyjson_mut_arr_append(plan,item))goto done;
    }else for(size_t i=0;i<2U;i++){
        yyjson_mut_val *item=item_json(out,parts[i].video,parts[i].title,i==0?"video_final":"video_dubbed");
        yyjson_mut_val *p=part_json(out,parts[i]);
        if(!item||!p||!yyjson_mut_arr_append(plan,item)||!yyjson_mut_arr_append(video_parts,p))goto done;
    }
    yyjson_mut_val *video_json=ref_json(out,video);
    yyjson_mut_val *cover_key=have_cover?yyjson_mut_strncpy(out,cover.key.s,cover.key.n):yyjson_mut_null(out);
    if(!video_json||!cover_key||!yyjson_mut_obj_add_val(out,obj,"video",video_json)||
       !yyjson_mut_obj_add_val(out,obj,"video_parts",video_parts)||
       !yyjson_mut_obj_add_val(out,obj,"parts",plan)||
       !yyjson_mut_obj_add_val(out,obj,"cover_key",cover_key)||
       !yyjson_mut_obj_add_val(out,obj,"typeid_mode",yyjson_mut_strncpy(out,mode.s,mode.n)))goto done;
    yyjson_mut_doc_set_root(out,obj);*response=yyjson_mut_write(out,0U,NULL);
    if(!*response)goto done;
    status=200;goto done;
data_error:
    status=422;goto done;
invalid:
    status=400;
done:
    yyjson_mut_doc_free(out);yyjson_doc_free(input);return status;
}
