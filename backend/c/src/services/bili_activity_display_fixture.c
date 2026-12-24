#include "videoroll/bili_activity_display_fixture.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/ucasemap.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define TEXT_MAX 65536U
#define RAW_MAX (2U * 1024U * 1024U)
#define NAME_MAX 4096U
#define LOWER_MAX (4U * TEXT_MAX)
#define TAG_MAX 4096U
#define LIT(s) ((vr_bili_activity_display_text){(s),sizeof(s)-1U})

static bool white(UChar32 c) {
    return (c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static bool han(UChar32 c) { return c>=0x4e00&&c<=0x9fff; }
static bool ascii_alnum(UChar32 c) {
    return (c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z');
}
/* A deliberately bounded casing domain: common ASCII, Han, whitespace,
 * CJK/fullwidth punctuation/letters and a few explicitly tested contextual
 * lowercase scalars. Other valid text can still be used for display/terms. */
static bool case_domain(UChar32 c) {
    return c<128||han(c)||white(c)||(c>=0x3000&&c<=0x303f)||
        (c>=0xff01&&c<=0xff65)||c==0x0130||c==0x0307||c==0x212a||
        c==0x0391||c==0x03b1||c==0x03a3||c==0x03c3||c==0x03c2;
}
static bool valid(vr_bili_activity_display_text t, size_t max, bool casing) {
    if (!t.data||t.length>max) return false;
    for (int32_t i=0;i<(int32_t)t.length;) {
        UChar32 cp; U8_NEXT((const uint8_t*)t.data,i,(int32_t)t.length,cp);
        if (cp<0||(casing&&(!case_domain(cp)||u_charType(cp)==U_UNASSIGNED))) return false;
    }
    return true;
}
static bool eq(vr_bili_activity_display_text a,vr_bili_activity_display_text b) {
    return a.length==b.length&&(!a.length||!memcmp(a.data,b.data,a.length));
}
static bool starts(vr_bili_activity_display_text a,vr_bili_activity_display_text b) {
    return a.length>=b.length&&!memcmp(a.data,b.data,b.length);
}
static bool contains(vr_bili_activity_display_text a,vr_bili_activity_display_text b) {
    if (!b.length) return true;
    while (a.length>=b.length) {
        const char *found=memchr(a.data,(unsigned char)b.data[0],a.length-b.length+1U);
        if (!found) return false;
        size_t skip=(size_t)(found-a.data);
        if (!memcmp(found,b.data,b.length)) return true;
        a.data=found+1; a.length-=skip+1U;
    }
    return false;
}
static vr_bili_activity_display_text trim(vr_bili_activity_display_text t) {
    int32_t l=0,r=(int32_t)t.length;
    while (l<r) { int32_t n=l;UChar32 c;U8_NEXT((const uint8_t*)t.data,n,r,c);if(!white(c))break;l=n; }
    while (r>l) { int32_t n=r;UChar32 c;U8_PREV((const uint8_t*)t.data,l,n,c);if(!white(c))break;r=n; }
    return (vr_bili_activity_display_text){t.data+l,(size_t)(r-l)};
}
static size_t prefix(vr_bili_activity_display_text t,size_t max,size_t *count) {
    int32_t i=0;size_t n=0;
    while (i<(int32_t)t.length&&n<max) {UChar32 c;U8_NEXT((const uint8_t*)t.data,i,(int32_t)t.length,c);++n;}
    if(count)*count=n;
    return(size_t)i;
}
static vr_bili_activity_display_text bounded(vr_bili_activity_display_text t,size_t max) {
    t=trim(t);t.length=prefix(t,max,NULL);return t;
}
static int fail(const char **detail,int status,const char *message) {*detail=message;return status;}
static int output(yyjson_mut_doc *doc,yyjson_mut_val *root,char **json,const char **detail) {
    if(!root){yyjson_mut_doc_free(doc);return fail(detail,500,"synthetic activity diagnostic unavailable");}
    yyjson_mut_doc_set_root(doc,root);*json=yyjson_mut_write(doc,0,NULL);yyjson_mut_doc_free(doc);
    if(!*json)return fail(detail,500,"synthetic activity diagnostic unavailable");
    return 200;
}
static yyjson_val *last(yyjson_val *v,const char *key) {
    if(!yyjson_is_obj(v))return NULL;
    yyjson_val *k,*item,*r=NULL;size_t i,n,kl=strlen(key);
    yyjson_obj_foreach(v,i,n,k,item)if(yyjson_get_len(k)==kl&&!memcmp(yyjson_get_str(k),key,kl))r=item;
    return r;
}
static bool depth_ok(yyjson_val *v,unsigned depth) {
    if(yyjson_is_obj(v)) {
        if(depth>=127U)return false;
        yyjson_val *k,*item;size_t i,n;
        yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!depth_ok(item,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *item;size_t i,n;
        yyjson_arr_foreach(v,i,n,item)if(!depth_ok(item,depth+1U))return false;
    }
    return true;
}
static vr_bili_activity_display_text string(yyjson_val *v) {
    return yyjson_is_str(v)?(vr_bili_activity_display_text){yyjson_get_str(v),yyjson_get_len(v)}:LIT("");
}
static bool positive(yyjson_val *v,int64_t *out) {
    if(yyjson_is_sint(v)){*out=yyjson_get_sint(v);return *out>0;}
    if(yyjson_is_uint(v)){uint64_t n=yyjson_get_uint(v);if(!n||n>INT64_MAX)return false;*out=(int64_t)n;return true;}
    if(!yyjson_is_str(v))return false;
    vr_bili_activity_display_text t=string(v);
    size_t i=t.length&&t.data[0]=='+'?1U:0U;
    uint64_t n=0;
    if(i==t.length)return false;
    for(;i<t.length;++i){
        unsigned char c=(unsigned char)t.data[i];
        if(c<'0'||c>'9')return false;
        unsigned d=(unsigned)(c-'0');
        if(n>((uint64_t)INT64_MAX-d)/10U)return false;
        n=n*10U+d;
    }
    if(!n)return false;
    *out=(int64_t)n;return true;
}
static bool add_text(yyjson_mut_doc *d,yyjson_mut_val *o,const char *k,vr_bili_activity_display_text t) {
    return yyjson_mut_obj_add_strncpy(d,o,k,t.data,t.length);
}
int vr_bili_activity_display_row(vr_bili_activity_display_text raw,int64_t now,char **json,const char **detail) {
    if(!json||!detail)return 500;
    *json=NULL;*detail=NULL;
    if(!raw.data||!raw.length||raw.length>RAW_MAX)return fail(detail,501,"synthetic activity display outside qualified bounds");
    yyjson_doc *doc=yyjson_read(raw.data,raw.length,0);
    if(!doc||!depth_ok(yyjson_doc_get_root(doc),0)){
        yyjson_doc_free(doc);return fail(detail,501,"synthetic activity display outside qualified bounds");
    }
    yyjson_val *root=yyjson_doc_get_root(doc);
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);yyjson_mut_val *row=NULL;
    if(!out){yyjson_doc_free(doc);return fail(detail,500,"synthetic activity diagnostic unavailable");}
    int64_t id,start,end,state,sid;
    vr_bili_activity_display_text name=string(last(root,"name"));
    vr_bili_activity_display_text desc=string(last(root,"desc"));
    vr_bili_activity_display_text pc=string(last(root,"pc_url"));
    vr_bili_activity_display_text cover=string(last(root,"pc_cover"));
    if(!valid(name,TEXT_MAX,false)||!valid(desc,TEXT_MAX,false)||!valid(pc,TEXT_MAX,false)||!valid(cover,TEXT_MAX,false)){
        yyjson_doc_free(doc);yyjson_mut_doc_free(out);return fail(detail,501,"synthetic activity text outside qualified bounds");
    }
    name=trim(name);size_t name_chars=0;prefix(name,101U,&name_chars);
    if(!positive(last(root,"id"),&id)||!positive(last(root,"stime"),&start)||
       !positive(last(root,"etime"),&end)||!positive(last(root,"state"),&state)||state!=1||
       now<start||now>end||!name_chars||name_chars>100U)row=yyjson_mut_null(out);
    else {
        bool has_sid=positive(last(root,"sid"),&sid)||positive(last(root,"subject_id"),&sid);
        row=yyjson_mut_obj(out);
        bool ok=row&&yyjson_mut_obj_add_int(out,row,"id",id)&&
            (has_sid?yyjson_mut_obj_add_int(out,row,"sid",sid):yyjson_mut_obj_add_null(out,row,"sid"))&&
            add_text(out,row,"name",name)&&add_text(out,row,"desc",bounded(desc,1200U))&&
            yyjson_mut_obj_add_int(out,row,"stime",start)&&yyjson_mut_obj_add_int(out,row,"etime",end)&&
            yyjson_mut_obj_add_int(out,row,"state",1)&&add_text(out,row,"pc_url",bounded(pc,800U))&&
            add_text(out,row,"pc_cover",bounded(cover,800U));
        if(!ok)row=NULL;
    }
    yyjson_doc_free(doc);return output(out,row,json,detail);
}
static bool lowercase(vr_bili_activity_display_text t,char **out,size_t *length) {
    *out=NULL;*length=0;
    UErrorCode e=U_ZERO_ERROR;UCaseMap *map=ucasemap_open("",0,&e);
    if(!map||U_FAILURE(e)){if(map)ucasemap_close(map);return false;}
    e=U_ZERO_ERROR;int32_t need=ucasemap_utf8ToLower(map,NULL,0,t.data,(int32_t)t.length,&e);
    if((U_FAILURE(e)&&e!=U_BUFFER_OVERFLOW_ERROR)||need<0||(uint32_t)need>LOWER_MAX){ucasemap_close(map);return false;}
    char *s=malloc((size_t)need+1U);
    if(!s){ucasemap_close(map);return false;}
    e=U_ZERO_ERROR;int32_t got=ucasemap_utf8ToLower(map,s,need+1,t.data,(int32_t)t.length,&e);
    ucasemap_close(map);
    if(U_FAILURE(e)||got!=need){free(s);return false;}
    s[need]=0;*out=s;*length=(size_t)need;return true;
}
static const char *const generic[]={"视频分享","创作激励","活动投稿","参与活动","创作挑战","有奖活动","同人创作",
    "游戏视频","热门视频","创作者","同人会","bilibili","video","event","game","and","the","for","new","only","with","part"};
static bool relevance_part(vr_bili_activity_display_text part,vr_bili_activity_display_text subject,size_t *offset) {
    if(!part.length)return false;
    for(size_t i=0;i<sizeof(generic)/sizeof(generic[0]);++i)
        if(eq(part,(vr_bili_activity_display_text){generic[i],strlen(generic[i])}))return false;
    bool ascii=true,digits=true;
    for(size_t i=0;i<part.length;++i){unsigned char c=(unsigned char)part.data[i];if(c>=128U)ascii=false;if(c<'0'||c>'9')digits=false;}
    if(ascii)return part.length>=3U&&!digits&&contains(subject,part);
    size_t n=0;offset[0]=0;
    for(int32_t i=0;i<(int32_t)part.length;){UChar32 c;U8_NEXT((const uint8_t*)part.data,i,(int32_t)part.length,c);offset[++n]=(size_t)i;}
    for(size_t len=3U;len<=5U&&len<=n;++len)for(size_t i=0;i+len<=n;++i){
        vr_bili_activity_display_text w={part.data+offset[i],offset[i+len]-offset[i]};
        bool skip=false;
        for(size_t j=0;j<sizeof(generic)/sizeof(generic[0]);++j)
            if(contains((vr_bili_activity_display_text){generic[j],strlen(generic[j])},w)){skip=true;break;}
        if(!skip&&contains(subject,w))return true;
    }
    return false;
}
int vr_bili_activity_display_relevance(vr_bili_activity_display_text name,
    vr_bili_activity_display_text subject,char **json,const char **detail) {
    if(!json||!detail)return 500;
    *json=NULL;*detail=NULL;
    if(!valid(name,NAME_MAX,true)||!valid(subject,TEXT_MAX,true))
        return fail(detail,501,"synthetic activity relevance outside qualified casing domain");
    char *n=NULL,*s=NULL;size_t nl=0,sl=0;
    if(!lowercase(name,&n,&nl)||!lowercase(subject,&s,&sl)){
        free(n);free(s);return fail(detail,500,"synthetic activity lowercase unavailable");
    }
    size_t *offset=malloc((nl+1U)*sizeof(*offset));
    if(!offset){free(n);free(s);return fail(detail,500,"synthetic activity diagnostic unavailable");}
    vr_bili_activity_display_text title={s,sl};
    size_t start=0;bool match=false;
    for(int32_t i=0;i<(int32_t)nl&&!match;){
        int32_t a=i;UChar32 c;U8_NEXT((const uint8_t*)n,i,(int32_t)nl,c);
        if(!ascii_alnum(c)&&!han(c)){
            match=relevance_part((vr_bili_activity_display_text){n+start,(size_t)a-start},title,offset);
            start=(size_t)i;
        }
    }
    if(!match)match=relevance_part((vr_bili_activity_display_text){n+start,nl-start},title,offset);
    free(offset);free(n);free(s);
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);
    return output(out,out?yyjson_mut_bool(out,match):NULL,json,detail);
}
static bool is_videoroll(vr_bili_activity_display_text t) {
    static const char word[]="videoroll";if(t.length!=sizeof(word)-1U)return false;
    for(size_t i=0;i<t.length;++i){unsigned char c=(unsigned char)t.data[i];if(c>='A'&&c<='Z')c=(unsigned char)(c-'A'+'a');if(c!=(unsigned char)word[i])return false;}
    return true;
}
int vr_bili_activity_display_terms(vr_bili_activity_display_text title,const vr_bili_activity_display_text *tags,
    size_t count,char **json,const char **detail) {
    if(!json||!detail)return 500;
    *json=NULL;*detail=NULL;
    if(!valid(title,TEXT_MAX,false)||count>TAG_MAX||(count&&!tags))
        return fail(detail,501,"synthetic discovery terms outside qualified bounds");
    size_t total=title.length;
    for(size_t i=0;i<count;++i){
        if(!valid(tags[i],TEXT_MAX,false)||tags[i].length>RAW_MAX-total)
            return fail(detail,501,"synthetic discovery terms outside qualified bounds");
        total+=tags[i].length;
    }
    const vr_bili_activity_display_text markers[]={LIT("【熟肉/中配】"),LIT("【熟肉&中配】"),LIT("【熟肉】"),LIT("【中配】")};
    for(size_t i=0;i<sizeof(markers)/sizeof(markers[0]);++i)
        while(starts(title,markers[i])){title.data+=markers[i].length;title.length-=markers[i].length;}
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=out?yyjson_mut_arr(out):NULL;
    if(!arr)return output(out,NULL,json,detail);
    size_t taken=0,n=0;vr_bili_activity_display_text saved[4];
    for(size_t i=0;i<=count&&taken<4U;++i){
        vr_bili_activity_display_text t=i?bounded(tags[i-1U],80U):bounded(title,25U);
        if(!t.length||is_videoroll(t)||eq(t,LIT("视频分享")))continue;
        ++taken;bool seen=false;for(size_t j=0;j<n;++j)if(eq(saved[j],t)){seen=true;break;}
        if(seen)continue;
        saved[n++]=t;
        if(!yyjson_mut_arr_append(arr,yyjson_mut_strncpy(out,t.data,t.length)))return output(out,NULL,json,detail);
    }
    return output(out,arr,json,detail);
}
