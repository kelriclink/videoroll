#include "videoroll/desktop_grants_policy.h"
#include "videoroll/agent_verification.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

static bool equal(vr_desktop_span s,const char *text) {
    size_t n=strlen(text);return s.data&&s.length==n&&!memcmp(s.data,text,n);
}
static bool utf8(vr_desktop_span s,size_t *chars) {
    if(!s.data||s.length>INT32_MAX)return false;
    int32_t i=0,n=(int32_t)s.length;size_t count=0;
    while(i<n){UChar32 cp;U8_NEXT((const uint8_t *)s.data,i,n,cp);if(cp<0)return false;++count;}
    if(chars)*chars=count;
    return true;
}
static bool trim(vr_desktop_span *s) {
    size_t start=0,n=0;
    if(!utf8(*s,NULL)||!vr_management_trim_unicode_space(s->data,s->length,&start,&n))return false;
    s->data+=start;s->length=n;return true;
}
static bool ascii_header(vr_desktop_span s) {
    if(!s.data||s.length>VR_DESKTOP_GRANT_URI_MAX)return false;
    for(size_t i=0;i<s.length;i++){
        unsigned char c=(unsigned char)s.data[i];if(c!='\t'&&(c<32U||c>=127U))return false;
    }
    return true;
}
static bool prefix(vr_desktop_span s,const char *text) {
    size_t n=strlen(text);return s.data&&s.length>=n&&!memcmp(s.data,text,n);
}
static bool suffix(vr_desktop_span s,const char *text) {
    size_t n=strlen(text);return s.data&&s.length>=n&&!memcmp(s.data+s.length-n,text,n);
}
static bool contains(vr_desktop_span s,const char *needle) {
    size_t n=strlen(needle);if(n>s.length||!s.data)return false;
    for(size_t i=0;i<=s.length-n;i++)if(!memcmp(s.data+i,needle,n))return true;
    return false;
}
const char *vr_desktop_kind_name(vr_desktop_kind k) {
    return k==VR_DESKTOP_LOGIN?"login":k==VR_DESKTOP_PUBLISH?"publish":NULL;
}
bool vr_desktop_cookie_extract(const vr_desktop_span *headers,size_t count,vr_desktop_span *cookie) {
    if(!cookie)return false;
    *cookie=(vr_desktop_span){0};
    if(!headers||count>128U)return false;
    for(size_t i=0;i<count;i++) {
        vr_desktop_span h=headers[i];
        if(!ascii_header(h))continue;
        size_t offset=0;
        while(offset<=h.length) {
            const char *end=memchr(h.data+offset,';',h.length-offset);
            size_t finish=end?(size_t)(end-h.data):h.length;
            vr_desktop_span pair={h.data+offset,finish-offset};
            if(trim(&pair)) {
                const char *eq=memchr(pair.data,'=',pair.length);
                if(eq) {
                    size_t n=(size_t)(eq-pair.data);
                    vr_desktop_span name={pair.data,n},value={eq+1,pair.length-n-1U};
                    if(equal(name,"videoroll_admin_device")&&value.length<2048U&&trim(&value)) {
                        *cookie=value;return true;
                    }
                }
            }
            if(!end)break;
            offset=finish+1U;
        }
    }
    return false;
}
static void hex_bytes(const unsigned char *raw,size_t n,char *out) {
    static const char digits[]="0123456789abcdef";
    for(size_t i=0;i<n;i++){out[2U*i]=digits[raw[i]>>4];out[2U*i+1U]=digits[raw[i]&15U];}
    out[n*2U]=0;
}
bool vr_desktop_hash(vr_desktop_span raw,char output[65]) {
    if(!output)return false;
    output[0]=0;
    if(!raw.data||raw.length>VR_DESKTOP_GRANT_URI_MAX)return false;
    unsigned char digest[32];
    bool ok=vr_crypto_sha256((const unsigned char *)raw.data,raw.length,digest);
    if(ok)hex_bytes(digest,sizeof(digest),output);
    vr_crypto_clear(digest,sizeof(digest));return ok;
}
bool vr_desktop_fingerprint(vr_desktop_span raw,char output[65]) {
    static const char label[]="videoroll-desktop-session:v1:";
    if(!output)return false;
    output[0]=0;
    if(raw.length>2048U||!trim(&raw))return false;
    char buffer[sizeof(label)-1U+2048U];
    memcpy(buffer,label,sizeof(label)-1U);memcpy(buffer+sizeof(label)-1U,raw.data,raw.length);
    bool ok=vr_desktop_hash((vr_desktop_span){buffer,sizeof(label)-1U+raw.length},output);
    vr_crypto_clear(buffer,sizeof(buffer));return ok;
}
bool vr_desktop_token_generate(char output[44]) {
    if(!output)return false;
    output[0]=0;
    unsigned char bytes[32];size_t n=0;
    bool ok=vr_crypto_random_bytes(bytes,sizeof(bytes));
    if(ok) {
        /* Original concatenates two v4 RFC4122 UUID byte arrays. */
        for(size_t i=0;i<32;i+=16){bytes[i+6]=(bytes[i+6]&0x0fU)|0x40U;bytes[i+8]=(bytes[i+8]&0x3fU)|0x80U;}
        ok=vr_crypto_base64url_encode(bytes,sizeof(bytes),output,44U,&n)&&n==43U;
    }
    vr_crypto_clear(bytes,sizeof(bytes));
    if(!ok)vr_crypto_clear(output,44U);
    return ok;
}
static bool normalize_uuid(vr_desktop_span raw,char output[37]) {
    unsigned char uuid[16];
    if(!trim(&raw)||!vr_agent_uuid_parse(raw.data,raw.length,uuid))return false;
    char hex[33];hex_bytes(uuid,16U,hex);
    size_t j=0;
    for(size_t i=0;i<32;i++){if(i==8U||i==12U||i==16U||i==20U)output[j++]='-';output[j++]=hex[i];}
    output[j]=0;return true;
}
static bool is_kind(vr_desktop_span raw,const char *kind) {
    size_t n=strlen(kind);if(raw.length!=n)return false;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)raw.data[i];if(c>='A'&&c<='Z')c=(unsigned char)(c+'a'-'A');
        if(c!=(unsigned char)kind[i])return false;
    }return true;
}
static bool parse_kind(vr_desktop_span raw,vr_desktop_kind *k) {
    if(!trim(&raw))return false;
    if(is_kind(raw,"login")){*k=VR_DESKTOP_LOGIN;return true;}
    if(is_kind(raw,"publish")){*k=VR_DESKTOP_PUBLISH;return true;}
    return false;
}
static bool bounded_depth(vr_desktop_span raw) {
    bool quoted=false,escape=false;unsigned depth=0;
    if(!raw.data)return false;
    for(size_t i=0;i<raw.length;i++) {
        char c=raw.data[i];
        if(quoted){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quoted=false;}
        else if(c=='"')quoted=true;
        else if(c=='{'||c=='['){if(++depth>127U)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !depth&&!quoted;
}
static bool json_span(vr_json_document *doc,vr_json_value value,vr_desktop_span *out) {
    return vr_json_value_is_string(doc,value,&out->data,&out->length);
}
vr_desktop_result vr_desktop_create_parse(vr_desktop_span body,vr_desktop_request *out) {
    if(!out)return VR_DESKTOP_INTERNAL;
    memset(out,0,sizeof(*out));
    if(body.length>VR_DESKTOP_GRANT_BODY_MAX)return VR_DESKTOP_PAYLOAD_TOO_LARGE;
    vr_json_document *doc=NULL;vr_error ignored;
    if(!bounded_depth(body)||!vr_json_parse(body.data,body.length,VR_DESKTOP_GRANT_BODY_MAX,&doc,&ignored))return VR_DESKTOP_INVALID_PAYLOAD;
    vr_json_value root=vr_json_root_value(doc),kind=NULL,resource=NULL;
    if(vr_json_value_is_object(doc,root)&&vr_json_object_key_count(doc,"desktop_type")==1U&&vr_json_object_key_count(doc,"resource_id")==1U) {
        kind=vr_json_object_get_value(doc,root,"desktop_type");resource=vr_json_object_get_value(doc,root,"resource_id");
    } else if(vr_json_value_is_array(doc,root)&&vr_json_value_size(doc,root)==2U) {
        kind=vr_json_array_get_value(doc,root,0);resource=vr_json_array_get_value(doc,root,1);
    }
    vr_desktop_result r=VR_DESKTOP_INVALID_PAYLOAD;
    vr_desktop_span k={0},id={0};size_t count=0;
    vr_desktop_request parsed={0};
    if(json_span(doc,kind,&k)&&json_span(doc,resource,&id)&&utf8(id,&count)) {
        if(!count||count>128U)r=VR_DESKTOP_RESOURCE_LENGTH;
        else if(!parse_kind(k,&parsed.kind))r=VR_DESKTOP_UNSUPPORTED_TYPE;
        else if(!normalize_uuid(id,parsed.resource))r=VR_DESKTOP_INVALID_UUID;
        else{*out=parsed;r=VR_DESKTOP_OK;}
    }
    vr_json_document_free(doc);return r;
}
/* Percent is forbidden across original URI as in Rust. Reject controls
 * and path dot-components even when immediately followed by query or
 * fragment; do not trust WHATWG normalisation to repair a path. */
static bool safe_path(vr_desktop_span path) {
    size_t offset=0;
    while(offset<=path.length) {
        const char *end=memchr(path.data+offset,'/',path.length-offset);
        size_t finish=end?(size_t)(end-path.data):path.length;
        vr_desktop_span part={path.data+offset,finish-offset};
        if(equal(part,".")||equal(part,".."))return false;
        if(!end)break;
        offset=finish+1U;
    }
    return true;
}
static bool query_parameter(vr_desktop_span query,const char *name,vr_desktop_span header,
                            char buffer[VR_DESKTOP_GRANT_URI_MAX+1U],vr_desktop_span *value) {
    vr_desktop_span found={0};size_t offset=0;
    if(query.data)while(offset<=query.length) {
        const char *end=memchr(query.data+offset,'&',query.length-offset);
        size_t finish=end?(size_t)(end-query.data):query.length;
        vr_desktop_span pair={query.data+offset,finish-offset};
        const char *eq=memchr(pair.data,'=',pair.length);
        if(eq) {
            size_t n=(size_t)(eq-pair.data);
            vr_desktop_span key={pair.data,n},v={eq+1,pair.length-n-1U};
            if(equal(key,name)&&v.length){found=v;break;}
        }
        if(!end)break;
        offset=finish+1U;
    }
    bool from_query=found.data!=NULL;
    if(!from_query)found=ascii_header(header)?header:(vr_desktop_span){"",0};
    if(found.length>VR_DESKTOP_GRANT_URI_MAX)return false;
    for(size_t i=0;i<found.length;i++)buffer[i]=from_query&&found.data[i]=='+'?' ':found.data[i];
    buffer[found.length]=0;
    *value=(vr_desktop_span){buffer,found.length};return trim(value);
}
vr_desktop_result vr_desktop_scope_parse(vr_desktop_span source,vr_desktop_span grant_header,
                                        vr_desktop_span resource_header,vr_desktop_scope *out) {
    if(!out)return VR_DESKTOP_INTERNAL;
    memset(out,0,sizeof(*out));
    if(!ascii_header(source)||!trim(&source)||!prefix(source,"/")||prefix(source,"//")||
        contains(source,"%")||contains(source,"\\")||contains(source,"/../")||
        suffix(source,"/..")||contains(source,"/./")||suffix(source,"/.")||contains(source,"\t"))
        return VR_DESKTOP_PATH_FORBIDDEN;
    size_t end=0;while(end<source.length&&source.data[end]!='?'&&source.data[end]!='#')++end;
    vr_desktop_span path={source.data,end},query={0};
    if(end<source.length&&source.data[end]=='?') {
        size_t q=end+1U;while(q<source.length&&source.data[q]!='#')++q;
        query=(vr_desktop_span){source.data+end+1U,q-end-1U};
    }
    if(!safe_path(path))return VR_DESKTOP_PATH_FORBIDDEN;
    while(path.length&&path.data[path.length-1U]=='/')--path.length;
    vr_desktop_scope parsed={0};
    if(prefix(path,"/social-login/"))parsed.kind=VR_DESKTOP_LOGIN;
    else if(prefix(path,"/social-publish/"))parsed.kind=VR_DESKTOP_PUBLISH;
    else return VR_DESKTOP_PATH_FORBIDDEN;
    char grant[VR_DESKTOP_GRANT_URI_MAX+1U],resource[VR_DESKTOP_GRANT_URI_MAX+1U];
    vr_desktop_span g={0},id={0};
    vr_desktop_result r=VR_DESKTOP_GRANT_REQUIRED;
    if(query_parameter(query,"grant",grant_header,grant,&g)&&query_parameter(query,"resource",resource_header,resource,&id)&&g.length&&id.length) {
        if(!normalize_uuid(id,parsed.resource))r=VR_DESKTOP_RESOURCE_INVALID;
        else if(g.length>1024U)r=VR_DESKTOP_GRANT_INVALID;
        else if(!vr_desktop_hash(g,parsed.token_hash))r=VR_DESKTOP_INTERNAL;
        else {
            parsed.consume=suffix(path,"/websockify");
            *out=parsed;r=VR_DESKTOP_OK;
        }
    }
    vr_crypto_clear(grant,sizeof(grant));vr_crypto_clear(resource,sizeof(resource));return r;
}
static bool secure_equal(vr_desktop_span value,const char *owner) {
    return value.data&&value.length==64U&&owner&&strlen(owner)==64U&&
        vr_crypto_constant_time_equal((const unsigned char *)value.data,(const unsigned char *)owner,64U);
}
vr_desktop_fence vr_desktop_grant_fence(const vr_desktop_scope *req,const char owner[65],
    bool found,vr_desktop_span subject,vr_desktop_span status,bool expired,
    vr_desktop_span json,int64_t *next_count) {
    if(next_count)*next_count=-1;
    if(!req||!owner||!found||!equal(status,"active")||!secure_equal(subject,owner))return VR_DESKTOP_FENCE_DENY;
    if(expired)return VR_DESKTOP_FENCE_EXPIRE;
    vr_json_document *doc=NULL;vr_error ignored;
    if(json.length>65536U||!bounded_depth(json)||!vr_json_parse(json.data,json.length,65536U,&doc,&ignored))return VR_DESKTOP_FENCE_DENY;
    vr_json_value root=vr_json_root_value(doc);
    vr_desktop_span kind={0},resource={0},fingerprint={0};
    vr_desktop_fence r=VR_DESKTOP_FENCE_DENY;
    if(json_span(doc,vr_json_object_get_last_value(doc,root,"desktop_type"),&kind)&&
       json_span(doc,vr_json_object_get_last_value(doc,root,"resource_id"),&resource)&&
       json_span(doc,vr_json_object_get_last_value(doc,root,"session_fingerprint"),&fingerprint)&&
       vr_desktop_kind_name(req->kind)&&equal(kind,vr_desktop_kind_name(req->kind))&&
       equal(resource,req->resource)&&secure_equal(fingerprint,owner)) {
        if(!req->consume)r=VR_DESKTOP_FENCE_STATIC;
        else {
            int64_t limit=0,count=-1;
            (void)vr_json_value_i64(doc,vr_json_object_get_last_value(doc,root,"reconnect_limit"),&limit);
            (void)vr_json_value_i64(doc,vr_json_object_get_last_value(doc,root,"reconnect_count"),&count);
            if(limit<1||limit>12||count<0)r=VR_DESKTOP_FENCE_REVOKE;
            else if(count>=limit)r=VR_DESKTOP_FENCE_EXHAUSTED;
            else {
                if(next_count)*next_count=count+1;
                r=count+1>=limit?VR_DESKTOP_FENCE_CONSUME_FINAL:VR_DESKTOP_FENCE_CONSUME_ACTIVE;
            }
        }
    }
    vr_json_document_free(doc);return r;
}
