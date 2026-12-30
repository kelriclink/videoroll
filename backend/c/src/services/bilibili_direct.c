#include "videoroll/bilibili_direct.h"
#include "bilibili_direct_private.h"
#include "videoroll/storage.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

typedef vr_bili_text text;
typedef vr_bili_media_ref media;
typedef vr_bili_media_part part;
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
static int ref_parse(yyjson_val *v,bool sequences,media *out){
    static const char *const keys[]={"type","key"};
    yyjson_val *kind=NULL,*key=NULL;
    bool sequence=sequences&&yyjson_is_arr(v);
    if(sequence){kind=yyjson_arr_get(v,0);key=yyjson_arr_get(v,1);}
    else if(unique(v,keys,2U)){kind=yyjson_obj_get(v,"type");key=yyjson_obj_get(v,"key");}
    else return 422;
    if((kind&&!yyjson_is_str(kind))||!yyjson_is_str(key))return 422;
    if(sequence&&yyjson_arr_size(v)>2U)return 400;
    out->kind=kind?string(kind):(text){"storage",7U};out->key=string(key);return 200;
}
static int part_parse(yyjson_val *v,bool sequences,part *out){
    static const char *const keys[]={"video","title"};
    yyjson_val *source=NULL,*title=NULL;
    bool sequence=sequences&&yyjson_is_arr(v);
    if(sequence){source=yyjson_arr_get(v,0);title=yyjson_arr_get(v,1);}
    else if(unique(v,keys,2U)){source=yyjson_obj_get(v,"video");title=yyjson_obj_get(v,"title");}
    else return 422;
    int status=ref_parse(source,sequences,&out->video);
    if(status!=200)return status;
    if(!yyjson_is_str(title))return 422;
    if(sequence&&yyjson_arr_size(v)>2U)return 400;
    out->title=string(title);return 200;
}
int vr_bili_direct_media_parse(yyjson_val *video,yyjson_val *parts,yyjson_val *cover,
    bool sequences,vr_bili_direct_media *out){
    memset(out,0,sizeof(*out));
    int status=ref_parse(video,sequences,&out->video);
    if(status!=200)return status;
    if(parts){
        if(!yyjson_is_arr(parts))return 422;
        size_t i,max;yyjson_val *item;
        yyjson_arr_foreach(parts,i,max,item){
            part parsed;
            status=part_parse(item,sequences,&parsed);
            if(status!=200)return status;
            if(out->part_count<2U)out->parts[out->part_count]=parsed;
            out->part_count++;
        }
    }
    out->has_cover=cover&&!yyjson_is_null(cover);
    return out->has_cover?ref_parse(cover,sequences,&out->cover):200;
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
int vr_bili_direct_media_plan_build(const vr_bili_direct_media *request,text mode,char **response,vr_error *e){
    *response=NULL;
    int status=500;
    yyjson_mut_doc *out=NULL;
    media video=request->video,cover=request->cover;
    const part *parts=request->parts;
    size_t count=request->part_count;
    bool have_cover=request->has_cover;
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
invalid:
    status=400;
done:
    yyjson_mut_doc_free(out);return status;
}

int vr_bilibili_direct_media_plan(const char *raw,size_t length,char **response,vr_error *e){
    *response=NULL;vr_error_clear(e);
    yyjson_doc *input=raw&&length&&length<=VR_BILI_DIRECT_BODY_MAX?yyjson_read(raw,length,0):NULL;
    if(!input){fail(e,"invalid JSON body");return 400;}
    yyjson_val *root=yyjson_doc_get_root(input),*v;
    static const char *const keys[]={"video","video_parts","cover","force_retry","typeid_mode"};
    vr_bili_direct_media request;
    bool force=false;
    text mode={"bilibili_predict",sizeof("bilibili_predict")-1U};
    int status=422;
    if(!unique(root,keys,5U))goto done;
    v=yyjson_obj_get(root,"force_retry");
    if(v){if(!yyjson_is_bool(v))goto done;force=yyjson_get_bool(v);}
    v=yyjson_obj_get(root,"typeid_mode");
    if(v){if(!yyjson_is_str(v))goto done;mode=string(v);}
    status=vr_bili_direct_media_parse(yyjson_obj_get(root,"video"),yyjson_obj_get(root,"video_parts"),
        yyjson_obj_get(root,"cover"),false,&request);
    if(status!=200)goto done;
    if(force){
        vr_error_set(e,VR_ERROR_CONFLICT,"force_retry risks duplicate external archives; reconcile before retry");
        status=409;
    }else if(!equals(mode,"meta")&&!equals(mode,"bilibili_predict")&&!equals(mode,"ai_summary")){
        vr_error_set(e,VR_ERROR_CONFLICT,"unsupported Bilibili typeid_mode");
        status=409;
    }else status=vr_bili_direct_media_plan_build(&request,mode,response,e);
done:
    yyjson_doc_free(input);return status;
}
