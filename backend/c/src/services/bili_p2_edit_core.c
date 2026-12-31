#include "videoroll/bili_p2_edit_core.h"
#include "videoroll/json.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define OWNER_MAX (2U*1024U*1024U)
#define OUTPUT_MAX (4U*1024U*1024U)
#define TEXT_MAX 65536U

static bool white(UChar32 c){
    return(c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static vr_p2_edit_text trim(vr_p2_edit_text t){
    int32_t l=0,r=(int32_t)t.length;
    while(l<r){int32_t n=l;UChar32 c;U8_NEXT((const uint8_t*)t.data,n,r,c);if(!white(c))break;l=n;}
    while(r>l){int32_t n=r;UChar32 c;U8_PREV((const uint8_t*)t.data,l,n,c);if(!white(c))break;r=n;}
    return(vr_p2_edit_text){t.data+l,(size_t)(r-l)};
}
static bool scalars(vr_p2_edit_text t,size_t *count,bool *control){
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
static vr_p2_edit_text string(yyjson_val *v){
    return yyjson_is_str(v)?(vr_p2_edit_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_p2_edit_text){"",0};
}
static yyjson_val *nonnull(yyjson_val *v,const char *key){
    yyjson_val *a=yyjson_obj_get(v,key);return a&&!yyjson_is_null(a)?a:NULL;
}
static yyjson_val *sibling(yyjson_val *owner,yyjson_val *archive,const char *key){
    yyjson_val *v=nonnull(owner,key);return v?v:nonnull(archive,key);
}
static bool omitted(const char *key){
    /* Normalize these separately rather than copying read-side values. */
    return !strcmp(key,"recreate")||!strcmp(key,"human_type2")||!strcmp(key,"act_reserve_create")||
        !strcmp(key,"no_disturbance")||!strcmp(key,"subtitle")||!strcmp(key,"web_os");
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
static yyjson_doc *owner_doc(vr_p2_edit_text raw){
    if(!raw.data||raw.length>OWNER_MAX)return NULL;
    yyjson_doc *numeric=yyjson_read(raw.data,raw.length,YYJSON_READ_NUMBER_AS_RAW);
    if(!numeric)return NULL;
    bool ok=qualified(yyjson_doc_get_root(numeric),0);yyjson_doc_free(numeric);
    if(!ok)return NULL;
    vr_error e;vr_json_document *parsed=NULL;
    char *canonical=NULL;size_t n=0;
    yyjson_doc *doc=NULL;
    if(vr_json_parse(raw.data,raw.length,OWNER_MAX,&parsed,&e)&&
       vr_json_write_canonical(parsed,OUTPUT_MAX,&canonical,&n,&e))doc=yyjson_read(canonical,n,0);
    free(canonical);vr_json_document_free(parsed);return doc;
}
static bool put_text(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,vr_p2_edit_text value){
    return yyjson_mut_obj_add_val(d,obj,key,yyjson_mut_strncpy(d,value.data,value.length));
}
static bool put_part(yyjson_mut_doc *d,yyjson_mut_val *parts,vr_p2_edit_text filename,
                     vr_p2_edit_text title,vr_p2_edit_text desc,int64_t cid){
    yyjson_mut_val *obj=yyjson_mut_obj(d);
    return obj&&put_text(d,obj,"filename",filename)&&put_text(d,obj,"title",title)&&
        put_text(d,obj,"desc",desc)&&yyjson_mut_obj_add_int(d,obj,"cid",cid)&&
        yyjson_mut_arr_append(parts,obj);
}
static int edit_payload(vr_p2_edit_text raw,int64_t aid,vr_p2_edit_text filename,int64_t cid,
    vr_p2_edit_text title,vr_p2_edit_text token,bool inject,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;*detail="owner edit Value exceeds qualified bounds";
    yyjson_doc *d=owner_doc(raw);yyjson_mut_doc *out=NULL;
    if(!d)return 501;
    yyjson_val *owner=yyjson_doc_get_root(d),*archive=yyjson_obj_get(owner,"archive");
    int status=409;
    if(!yyjson_is_obj(archive)){*detail="Bilibili owner archive is missing";goto done;}
    yyjson_val *parts=yyjson_obj_get(owner,"videos");
    if(!yyjson_is_arr(parts)||yyjson_arr_size(parts)!=1U){*detail="P2 append requires exactly one P1 part";goto done;}
    int64_t n=0;
    if(aid<=0||!integer(yyjson_obj_get(archive,"aid"),&n)||n!=aid){*detail="owner archive aid mismatch";goto done;}
    yyjson_val *part=yyjson_arr_get(parts,0);
    if(!yyjson_is_obj(part)){*detail="malformed original P1 part";goto done;}
    int64_t p1_cid=0;vr_p2_edit_text p1_filename=string(yyjson_obj_get(part,"filename"));
    if(!integer(yyjson_obj_get(part,"cid"),&p1_cid)||p1_cid<=0||p1_cid==cid||!p1_filename.length){
        *detail="P1 cid/filename missing or duplicate";goto done;
    }
    size_t unused=0,chars=0;bool control=false;
    if(!scalars(filename,&unused,NULL)||!scalars(title,&chars,NULL)||(inject&&!scalars(token,&unused,&control))){
        status=501;*detail="P2 edit text exceeds qualified bounds";goto done;
    }
    if(cid<=0||!trim(filename).length||filename.length>256U||!trim(title).length||
       chars>80U||(inject&&trim(token).length<12U)||control){
        status=400;*detail="invalid native P2 edit input";goto done;
    }
    static const struct{const char *key,*error;} required[]={
        {"title","owner archive missing title"},{"copyright","owner archive missing copyright"},
        {"tid","owner archive missing tid"},{"tag","owner archive missing tag"},{"desc","owner archive missing desc"}};
    for(size_t i=0;i<sizeof(required)/sizeof(*required);i++)if(!nonnull(archive,required[i].key)){*detail=required[i].error;goto done;}
    if(!integer(nonnull(archive,"tid"),&n)||n<=0){*detail="owner archive has invalid tid";goto done;}
    static const char *const keep[]={
        "title","cover","cover43","copyright","source","tid","tag","desc","desc_v2",
        "desc_format_id","dynamic","recreate","interactive","act_reserve_create","no_disturbance",
        "no_reprint","subtitle","dolby","lossless_music","up_selection_reply","up_close_reply",
        "up_close_danmu","web_os","is_only_self","topic_id","mission_id","is_360","neutral_mark","human_type2"};
    /* The original allowlist does NOT carry creation_statement; preserve
     * that unresolved source behavior, not an inferred declaration policy. */
    out=yyjson_mut_doc_new(NULL);yyjson_mut_val *body=out?yyjson_mut_obj(out):NULL;
    if(!body)goto memory;
    for(size_t i=0;i<sizeof(keep)/sizeof(*keep);i++){
        yyjson_val *v=nonnull(archive,keep[i]);
        if(v&&!omitted(keep[i])&&!yyjson_mut_obj_add_val(out,body,keep[i],yyjson_val_mut_copy(out,v)))goto memory;
    }
    yyjson_val *v=nonnull(archive,"recreate");n=-1;
    if(v && ((!integer(v,&n)&&!integer(yyjson_obj_get(v,"switch"),&n))||(n!=-1&&n!=1))){
        *detail="owner recreate value is not an editable switch";goto done;
    }
    if(!yyjson_mut_obj_add_int(out,body,"recreate",n))goto memory;
    v=nonnull(archive,"human_type2");
    if(v){
        if((!integer(v,&n)&&!integer(yyjson_obj_get(v,"id"),&n))||n<0){*detail="invalid owner human_type2";goto done;}
        if(n>0&&!yyjson_mut_obj_add_int(out,body,"human_type2",n))goto memory;
    }
    static const char *const flags[]={"act_reserve_create","no_disturbance"};
    static const char *const flag_errors[]={"invalid owner act_reserve_create flag","invalid owner no_disturbance flag"};
    for(size_t i=0;i<2U;i++){
        v=sibling(owner,archive,flags[i]);n=0;
        if(v){
            if(!integer(v,&n)){
                if(!yyjson_is_bool(v)){*detail=flag_errors[i];goto done;}
                n=yyjson_get_bool(v)?1:0;
            }
            if(n!=0&&n!=1){*detail=flag_errors[i];goto done;}
        }
        if(!yyjson_mut_obj_add_int(out,body,flags[i],n))goto memory;
    }
    v=sibling(owner,archive,"subtitle");
    n=0;vr_p2_edit_text lan={"",0};
    if(v){
        if(!integer(yyjson_obj_get(v,"open"),&n)){
            yyjson_val *allow=yyjson_obj_get(v,"allow");
            if(!yyjson_is_bool(allow)){*detail="invalid owner subtitle setting";goto done;}
            n=yyjson_get_bool(allow)?0:1;
        }
        if(n!=0&&n!=1){*detail="invalid owner subtitle setting";goto done;}
        lan=string(yyjson_obj_get(v,"lan"));
    }
    yyjson_mut_val *subtitle=yyjson_mut_obj(out);
    if(!subtitle||!yyjson_mut_obj_add_int(out,subtitle,"open",n)||!put_text(out,subtitle,"lan",lan)||
       !yyjson_mut_obj_add_val(out,body,"subtitle",subtitle)||!yyjson_mut_obj_add_int(out,body,"web_os",1))goto memory;
    if(!nonnull(archive,"desc_format_id")&&!yyjson_mut_obj_add_int(out,body,"desc_format_id",9999))goto memory;
    if(!nonnull(archive,"dynamic")&&!yyjson_mut_obj_add_str(out,body,"dynamic",""))goto memory;
    if(!nonnull(archive,"interactive")&&!yyjson_mut_obj_add_int(out,body,"interactive",0))goto memory;
    if(!nonnull(archive,"no_reprint")&&!yyjson_mut_obj_add_int(out,body,"no_reprint",1))goto memory;
    vr_p2_edit_text p1_title=string(yyjson_obj_get(part,"title"));
    if(!p1_title.length)p1_title=string(yyjson_obj_get(archive,"title"));
    if(!p1_title.length){*detail="owner P1 title missing";goto done;}
    yyjson_mut_val *videos=yyjson_mut_arr(out);
    if(!videos||!put_part(out,videos,p1_filename,p1_title,string(yyjson_obj_get(part,"desc")),p1_cid)||
       !put_part(out,videos,filename,title,(vr_p2_edit_text){"",0},cid)||
       !yyjson_mut_obj_add_int(out,body,"aid",aid)||(inject&&!put_text(out,body,"csrf",token))||
       !yyjson_mut_obj_add_val(out,body,"videos",videos))goto memory;
    yyjson_mut_doc_set_root(out,body);size_t bytes=0;
    *json=yyjson_mut_write(out,0,&bytes);if(!*json)goto memory;
    if(bytes>OUTPUT_MAX){free(*json);*json=NULL;status=501;*detail="owner edit body exceeds qualified bounds";goto done;}
    status=200;*detail=NULL;goto done;
memory:
    status=500;*detail="P2 edit core allocation failed";
done:
    yyjson_mut_doc_free(out);yyjson_doc_free(d);return status;
}
int vr_bili_p2_edit_payload(vr_p2_edit_text raw,int64_t aid,vr_p2_edit_text filename,int64_t cid,
    vr_p2_edit_text title,vr_p2_edit_text token,char **json,const char **detail){
    return edit_payload(raw,aid,filename,cid,title,token,true,json,detail);
}
int vr_bili_p2_edit_without_csrf(vr_p2_edit_text raw,int64_t aid,vr_p2_edit_text filename,int64_t cid,
    vr_p2_edit_text title,char **json,const char **detail){
    return edit_payload(raw,aid,filename,cid,title,(vr_p2_edit_text){0},false,json,detail);
}
