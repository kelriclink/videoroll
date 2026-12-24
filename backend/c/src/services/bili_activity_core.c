#define _GNU_SOURCE
#include "videoroll/bili_activity_core.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/ucasemap.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define INPUT_MAX (1024U*1024U)
#define ROWS_MAX 1000U
#define VERIFY_MAX 100U
#define RULE_CHARS 12000U
typedef struct{char *data;size_t length;} owned;
typedef struct{int64_t topic,mission;bool has_mission;vr_activity_text name;owned rules;} creator;

static bool white(UChar32 c){
    return(c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static vr_activity_text trim(vr_activity_text t){
    int32_t l=0,r=(int32_t)t.length;
    while(l<r){int32_t n=l;UChar32 c;U8_NEXT((const uint8_t*)t.data,n,r,c);if(!white(c))break;l=n;}
    while(r>l){int32_t n=r;UChar32 c;U8_PREV((const uint8_t*)t.data,l,n,c);if(!white(c))break;r=n;}
    return(vr_activity_text){t.data+l,(size_t)(r-l)};
}
static bool scalars(vr_activity_text t,size_t *count){
    if(!t.data||t.length>INPUT_MAX||t.length>INT32_MAX)return false;
    size_t n=0;
    for(int32_t i=0;i<(int32_t)t.length;){UChar32 c;U8_NEXT((const uint8_t*)t.data,i,(int32_t)t.length,c);if(c<0)return false;n++;}
    *count=n;return true;
}
static size_t prefix(vr_activity_text t,size_t n){
    int32_t i=0;while(i<(int32_t)t.length&&n--){UChar32 c;U8_NEXT((const uint8_t*)t.data,i,(int32_t)t.length,c);(void)c;}
    return(size_t)i;
}
static bool eq(vr_activity_text a,vr_activity_text b){return a.length==b.length&&!memcmp(a.data,b.data,a.length);}
static bool lit(vr_activity_text a,const char *s){return eq(a,(vr_activity_text){s,strlen(s)});}
static bool contains(vr_activity_text a,vr_activity_text b){
    return b.length==0U||(b.length<=a.length&&memmem(a.data,a.length,b.data,b.length)!=NULL);
}
static owned copy(vr_activity_text t){
    char *p=malloc(t.length+1U);if(!p)return(owned){NULL,0};
    memcpy(p,t.data,t.length);p[t.length]=0;return(owned){p,t.length};
}
static owned join(vr_activity_text a,vr_activity_text b,bool trimmed){
    size_t n=a.length+b.length+1U;
    char *p=malloc(n+1U);if(!p)return(owned){NULL,0};
    memcpy(p,a.data,a.length);p[a.length]=' ';memcpy(p+a.length+1U,b.data,b.length);p[n]=0;
    if(trimmed){vr_activity_text t=trim((vr_activity_text){p,n});memmove(p,t.data,t.length);n=t.length;p[n]=0;}
    return(owned){p,n};
}
static yyjson_val *last(yyjson_val *v,const char *key){
    yyjson_val *k,*item,*found=NULL;size_t i,n,len=strlen(key);
    yyjson_obj_foreach(v,i,n,k,item)if(yyjson_get_len(k)==len&&!memcmp(yyjson_get_str(k),key,len))found=item;
    return found;
}
static yyjson_val *alias(yyjson_val *v,const char *key,const char *other){
    yyjson_val *a=last(v,key);return a?a:last(v,other); /* present null does not fall back */
}
static vr_activity_text string(yyjson_val *v){
    return yyjson_is_str(v)?(vr_activity_text){yyjson_get_str(v),yyjson_get_len(v)}:(vr_activity_text){"",0};
}
static bool positive(yyjson_val *v,int64_t *out){
    if(yyjson_is_uint(v)){uint64_t n=yyjson_get_uint(v);if(!n||n>INT64_MAX)return false;*out=(int64_t)n;return true;}
    if(yyjson_is_sint(v)){int64_t n=yyjson_get_sint(v);if(n<=0)return false;*out=n;return true;}
    if(!yyjson_is_str(v))return false;
    vr_activity_text t=string(v);size_t i=0;
    if(t.length&&t.data[0]=='+')i++;
    if(i==t.length)return false;
    uint64_t n=0;
    for(;i<t.length;i++){
        unsigned char c=(unsigned char)t.data[i];if(c<'0'||c>'9')return false;
        unsigned d=(unsigned)(c-'0');if(n>((uint64_t)INT64_MAX-d)/10U)return false;n=n*10U+d;
    }
    if(!n)return false;
    *out=(int64_t)n;return true;
}
/* positive creator pair, optional mission, trimmed name and original rules
 * concatenate in the same field order; never turn a public id into mission. */
static int creator_topic(yyjson_val *v,creator *out){
    memset(out,0,sizeof(*out));
    if(!positive(alias(v,"topic_id","id"),&out->topic))return 0;
    out->has_mission=positive(last(v,"mission_id"),&out->mission);
    out->name=trim(string(alias(v,"topic_name","name")));
    static const char *const fields[]={"act_protocol","activity_description","activity_text"};
    vr_activity_text parts[3];size_t n=0,bytes=0;
    for(size_t i=0;i<3;i++){vr_activity_text t=string(last(v,fields[i]));if(trim(t).length){parts[n++]=t;bytes+=t.length;}}
    vr_activity_text desc=trim(string(last(v,"description")));
    bytes+=n?n-1U:0U;bytes+=desc.length+1U;
    char *p=malloc(bytes+1U);if(!p)return -1;
    size_t at=0;
    for(size_t i=0;i<n;i++){if(i)p[at++]=' ';memcpy(p+at,parts[i].data,parts[i].length);at+=parts[i].length;}
    p[at++]=' ';memcpy(p+at,desc.data,desc.length);at+=desc.length;
    vr_activity_text t=trim((vr_activity_text){p,at});
    memmove(p,t.data,t.length);p[t.length]=0;
    out->rules=(owned){p,t.length};return 1;
}
static bool any(vr_activity_text text,const char *const *phrases,size_t n){
    for(size_t i=0;i<n;i++)if(contains(text,(vr_activity_text){phrases[i],strlen(phrases[i])}))return true;
    return false;
}
static bool blocked(vr_activity_text rules){
    static const char *const phrases[]={
        "仅限原创","必须原创","不允许转载","禁止转载","不可转载","不得转载","严禁转载",
        "仅限首发","独家发布","禁止搬运","不得搬运","需要报名","需先报名","报名审核",
        "报名成功","需申请","白名单","仅限受邀","限定UP主","指定UP主","签约UP主","需要实名认证",
        "需先参与","需要@","必须@","必须首发","首发视频","需审核","仅收原创","只收原创",
        "原创限定","非原创不参与","转载不参与","粉丝数","先加入活动","参加资格需",
        "首次公开","指定前缀","指定后缀","投稿≥"};
    return any(rules,phrases,sizeof(phrases)/sizeof(*phrases));
}
static bool repost(vr_activity_text rules){
    static const char *const phrases[]={"允许转载","转载可参加","转载可参与","转载作品可参与","转载作品可以参与"};
    return any(rules,phrases,sizeof(phrases)/sizeof(*phrases));
}
static bool qualified(yyjson_val *v,unsigned depth){
    if(yyjson_is_real(v)){double n=yyjson_get_real(v);if(!isfinite(n)||fabs(n)>1e308)return false;}
    if(yyjson_is_obj(v)){
        if(depth>=127U)return false;
        yyjson_val *k,*item;size_t i,n;yyjson_obj_foreach(v,i,n,k,item){(void)k;if(!qualified(item,depth+1U))return false;}
    }else if(yyjson_is_arr(v)){
        if(depth>=127U)return false;
        yyjson_val *item;size_t i,n;yyjson_arr_foreach(v,i,n,item)if(!qualified(item,depth+1U))return false;
    }
    return true;
}
static yyjson_doc *parse(vr_activity_text raw){
    if(!raw.data)raw=(vr_activity_text){"null",4U};
    if(raw.length>INPUT_MAX)return NULL;
    yyjson_doc *d=yyjson_read(raw.data,raw.length,0);
    if(d&&!qualified(yyjson_doc_get_root(d),0)){yyjson_doc_free(d);d=NULL;}
    return d;
}

int vr_activity_verify(bool has_topic,int64_t topic,bool has_mission,int64_t mission,
    uint8_t copyright,vr_activity_text synthetic_rows,const char **detail){
    if(!detail)return 500;
    *detail=NULL;
    if(!has_topic){
        if(has_mission){*detail="mission_id cannot be used without topic_id";return 400;}
        return 200;
    }
    yyjson_doc *d=parse(synthetic_rows);
    if(!d){*detail="creator rows exceed qualified bounds";return 501;}
    yyjson_val *rows=yyjson_doc_get_root(d);int status=502;
    creator match={0};size_t count=0;
    if(!yyjson_is_arr(rows)){*detail="Bilibili creator-center topic search returned invalid data";goto done;}
    if(yyjson_arr_size(rows)>VERIFY_MAX){*detail="Bilibili creator-center returned too many records";goto done;}
    yyjson_val *v;size_t i,n;
    yyjson_arr_foreach(rows,i,n,v){
        creator c;int got=creator_topic(v,&c);
        if(got<0){status=500;*detail="activity core allocation failed";goto done;}
        if(!got)continue;
        if(c.topic==topic){
            count++;if(count==1U){match=c;continue;}
        }
        free(c.rules.data);
    }
    status=409;
    if(count!=1U||!match.name.length){*detail="Bilibili topic ID not uniquely confirmed by creator center";goto done;}
    if(has_mission){
        if(!match.has_mission||match.mission!=mission){*detail="creator-center mission_id does not match topic_id";goto done;}
        vr_activity_text rules={match.rules.data,match.rules.length};
        if(!rules.length||eq(rules,match.name)||blocked(rules)){*detail="Bilibili activity participation rules cannot be verified safely";goto done;}
        if(copyright==2U&&!repost(rules)){*detail="reposted video is not explicitly allowed by activity rules";goto done;}
    }
    status=200;*detail=NULL;
done:
    free(match.rules.data);yyjson_doc_free(d);return status;
}

int vr_activity_keyword(vr_activity_text activity_name,const vr_activity_text *tags,
    size_t count,vr_activity_text title,char **keyword,size_t *length,const char **detail){
    if(!keyword||!length||!detail)return 500;
    *keyword=NULL;*length=0;*detail="activity keyword exceeds qualified bounds";
    size_t chars=0;
    if(activity_name.data&&!scalars(activity_name,&chars))return 501;
    vr_activity_text term=activity_name.data?trim(activity_name):(vr_activity_text){"",0};
    if(!term.length){
        if(count>ROWS_MAX||(count&&!tags))return 501;
        term=title;
        for(size_t i=0;i<count;i++){
            if(!scalars(tags[i],&chars))return 501;
            if(!lit(tags[i],"视频分享")&&!lit(tags[i],"videoroll")){term=tags[i];break;}
        }
        if(!scalars(term,&chars))return 501;
        term=trim(term);
    }
    if(!scalars(term,&chars))return 501;
    if(!chars||chars>120U){*detail="Bilibili activity search requires a bounded name or tag";return 400;}
    term.length=prefix(term,80U);
    owned s=copy(term);if(!s.data){*detail="activity core allocation failed";return 500;}
    *keyword=s.data;*length=s.length;*detail=NULL;return 200;
}

/* Rust lowercases each char, not the whole string (not final-sigma context). */
static owned name_key(UCaseMap *map,vr_activity_text name){
    char *out=malloc(name.length*4U+1U);if(!out)return(owned){NULL,0};
    size_t used=0;
    for(int32_t i=0;i<(int32_t)name.length;){
        UChar32 c;U8_NEXT((const uint8_t*)name.data,i,(int32_t)name.length,c);
        if(white(c))continue;
        switch(c){case 0xff1a:c=':';break;case 0xff01:c='!';break;case 0xff08:c='(';break;
            case 0xff09:c=')';break;case 0xff0e:c='.';break;default:break;}
        uint8_t scalar[4];int32_t n=0;U8_APPEND_UNSAFE(scalar,n,(uint32_t)c);
        char lower[32];UErrorCode e=U_ZERO_ERROR;
        int32_t len=ucasemap_utf8ToLower(map,lower,(int32_t)sizeof(lower),(const char*)scalar,n,&e);
        if(U_FAILURE(e)||len<0||(size_t)len>name.length*4U-used){free(out);return(owned){NULL,0};}
        memcpy(out+used,lower,(size_t)len);used+=(size_t)len;
    }
    out[used]=0;return(owned){out,used};
}
static bool same_pair(const creator *a,const creator *b){
    return a->topic==b->topic&&a->has_mission==b->has_mission&&(!a->has_mission||a->mission==b->mission);
}
static int pair_order(const void *ap,const void *bp){
    const creator *a=ap,*b=bp;
    if(a->topic!=b->topic)return a->topic<b->topic?-1:1;
    if(a->has_mission!=b->has_mission)return a->has_mission?1:-1;
    return a->mission<b->mission?-1:a->mission>b->mission?1:0;
}
static const char *mapping_status(const creator *pairs,size_t count,vr_activity_text public_rules){
    if(!count)return "creator_name_not_found";
    size_t missions=0;for(size_t i=0;i<count;i++)if(pairs[i].has_mission)missions++;
    if(!missions)return "creator_mission_missing";
    if(missions!=1U||count!=1U)return "creator_mapping_ambiguous";
    vr_activity_text rules={pairs[0].rules.data,pairs[0].rules.length};
    /* Original combined rule phrases have no spaces. Appending a space
     * cannot create one across this boundary, but preserve exact combined
     * string and precedence nonetheless. */
    owned combined=join(rules,public_rules,false);if(!combined.data)return NULL;
    bool restricted=blocked((vr_activity_text){combined.data,combined.length});free(combined.data);
    if(restricted)return "restricted_rules";
    size_t chars=0;
    /* Merged rules may be longer than a single qualified row. */
    if(!scalars(rules,&chars))return NULL;
    if(chars<8U||eq(rules,pairs[0].name))return "rules_unverified";
    if(!repost(rules))return "repost_permission_unverified";
    return "mapped_repost_allowed";
}
int vr_activity_mapping(vr_activity_text name,vr_activity_text synthetic_rows,
    vr_activity_text public_rules,char **json,const char **detail){
    if(!json||!detail)return 500;
    *json=NULL;*detail="activity mapping exceeds qualified bounds";
    size_t chars=0;
    if(!scalars(name,&chars)||!scalars(public_rules,&chars))return 501;
    yyjson_doc *d=parse(synthetic_rows);yyjson_mut_doc *out=NULL;UCaseMap *map=NULL;
    creator *pairs=NULL;size_t count=0;
    owned key={0};
    int status=501;
    if(!d||!yyjson_is_arr(yyjson_doc_get_root(d))||yyjson_arr_size(yyjson_doc_get_root(d))>ROWS_MAX)goto done;
    size_t total=yyjson_arr_size(yyjson_doc_get_root(d));
    pairs=total?calloc(total,sizeof(*pairs)):NULL;
    UErrorCode e=U_ZERO_ERROR;map=ucasemap_open("root",0,&e);
    if((total&&!pairs)||U_FAILURE(e)||!map)goto memory;
    key=name_key(map,name);if(!key.data)goto memory;
    yyjson_val *row;size_t i,n;
    yyjson_arr_foreach(yyjson_doc_get_root(d),i,n,row){
        creator c;int got=creator_topic(row,&c);
        if(got<0)goto memory;
        if(!got)continue;
        owned actual=name_key(map,c.name);
        if(!actual.data){free(c.rules.data);goto memory;}
        bool equal=key.length&&eq((vr_activity_text){key.data,key.length},(vr_activity_text){actual.data,actual.length});
        free(actual.data);
        vr_activity_text rules={c.rules.data,c.rules.length};
        if(!equal||!scalars(rules,&chars)||chars>RULE_CHARS){free(c.rules.data);continue;}
        size_t p=0;for(;p<count;p++)if(same_pair(&pairs[p],&c))break;
        if(p==count){pairs[count++]=c;continue;}
        vr_activity_text previous={pairs[p].rules.data,pairs[p].rules.length};
        if(rules.length&&!contains(previous,rules)){
            owned merged=join(previous,rules,true);
            if(!merged.data){free(c.rules.data);goto memory;}
            free(pairs[p].rules.data);pairs[p].rules=merged;
        }
        free(c.rules.data);
    }
    if(count>1U)qsort(pairs,count,sizeof(*pairs),pair_order);
    const char *classification=mapping_status(pairs,count,public_rules);
    if(!classification)goto memory;
    out=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=out?yyjson_mut_obj(out):NULL,*rows=out?yyjson_mut_arr(out):NULL;
    if(!root||!rows||!yyjson_mut_obj_add_str(out,root,"status",classification)||
       !yyjson_mut_obj_add_val(out,root,"rows",rows))goto memory;
    for(size_t p=0;p<count;p++){
        creator *c=&pairs[p];yyjson_mut_val *v=yyjson_mut_obj(out);
        if(!v||!yyjson_mut_obj_add_int(out,v,"topic_id",c->topic)||
           !yyjson_mut_obj_add_val(out,v,"mission_id",c->has_mission?yyjson_mut_int(out,c->mission):yyjson_mut_null(out))||
           !yyjson_mut_obj_add_val(out,v,"topic_name",yyjson_mut_strncpy(out,c->name.data,c->name.length))||
           !yyjson_mut_obj_add_val(out,v,"act_protocol",yyjson_mut_strncpy(out,c->rules.data,c->rules.length))||
           !yyjson_mut_arr_append(rows,v))goto memory;
    }
    yyjson_mut_doc_set_root(out,root);*json=yyjson_mut_write(out,0,NULL);if(!*json)goto memory;
    status=200;*detail=NULL;goto done;
memory:
    status=500;*detail="activity core allocation failed";
done:
    for(size_t p=0;p<count;p++)free(pairs[p].rules.data);
    free(pairs);free(key.data);if(map)ucasemap_close(map);
    yyjson_mut_doc_free(out);yyjson_doc_free(d);return status;
}
