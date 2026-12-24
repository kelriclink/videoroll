#include "videoroll/bilibili_tag_resolution_core.h"
#include "videoroll/json.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/ucasemap.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define TAG_INPUT_MAX (1024U*1024U)
#define TAG_EXPLICIT_MAX 1000U
#define TAG_TEXT_MAX 65536U
#define TAG_AUDIT_MAX (2U*1024U*1024U)
#define TAG_COUNT 10U
typedef struct { vr_bili_tag_text tag; char *lower; size_t lower_length; } tag_entry;
typedef struct { tag_entry entries[TAG_COUNT]; size_t count; UCaseMap *map; } tags;

static bool white(UChar32 cp) {
    return (cp>=9 && cp<=13) || cp==32 || cp==0x85 || cp==0xa0 ||
        cp==0x1680 || (cp>=0x2000 && cp<=0x200a) || cp==0x2028 ||
        cp==0x2029 || cp==0x202f || cp==0x205f || cp==0x3000;
}
static bool str_valid(vr_bili_tag_text t) {
    if (!t.data || t.length>TAG_TEXT_MAX) return false;
    for (int32_t i=0;i<(int32_t)t.length;) {
        UChar32 cp;U8_NEXT((const uint8_t *)t.data,i,(int32_t)t.length,cp);
        if (cp<0) return false;
    }
    return true;
}
static vr_bili_tag_text trim(vr_bili_tag_text t) {
    int32_t left=0,right=(int32_t)t.length;
    while (left<right) {
        int32_t n=left;UChar32 cp;U8_NEXT((const uint8_t *)t.data,n,right,cp);
        if (!white(cp)) break;
        left=n;
    }
    while (right>left) {
        int32_t n=right;UChar32 cp;U8_PREV((const uint8_t *)t.data,left,n,cp);
        if (!white(cp)) break;
        right=n;
    }
    return (vr_bili_tag_text){t.data+left,(size_t)(right-left)};
}
static bool equal(vr_bili_tag_text t,const char *s) {
    return t.length==strlen(s) && !memcmp(t.data,s,t.length);
}
static bool generic(vr_bili_tag_text t) {
    return equal(t,"生活记录")||equal(t,"记录")||equal(t,"热门")||
        equal(t,"视频分享")||equal(t,"分享")||equal(t,"videoroll");
}
static bool misleading(vr_bili_tag_text t) {
    return equal(t,"原创")||equal(t,"首发")||equal(t,"独家")||
        equal(t,"自制")||equal(t,"独家首发");
}
static bool ascii_brand(vr_bili_tag_text t) {
    static const char name[]="videoroll";
    if (t.length!=sizeof(name)-1U) return false;
    for (size_t i=0;i<t.length;i++) {
        unsigned char c=(unsigned char)t.data[i];
        if (c>='A' && c<='Z') c=(unsigned char)(c+('a'-'A'));
        if (c!=(unsigned char)name[i]) return false;
    }
    return true;
}
static vr_bili_tag_text unhash(vr_bili_tag_text t) {
    t=trim(t);
    size_t at=0;
    while (at<t.length) {
        if (t.data[at]=='#') { at++;continue; }
        if (t.length-at>=3U && !memcmp(t.data+at,"＃",3U)) { at+=3U;continue; }
        break;
    }
    return trim((vr_bili_tag_text){t.data+at,t.length-at});
}
static bool short_tag(vr_bili_tag_text t) {
    unsigned chars=0;
    for (int32_t i=0;i<(int32_t)t.length;) {
        UChar32 cp;U8_NEXT((const uint8_t *)t.data,i,(int32_t)t.length,cp);
        if (cp<0 || ++chars>20U) return false;
    }
    return true;
}
static void clear_tags(tags *t) {
    for (size_t i=0;i<t->count;i++) free(t->entries[i].lower);
    if (t->map) ucasemap_close(t->map);
}
static bool add(tags *t,vr_bili_tag_text v) {
    if (!v.length || t->count==TAG_COUNT) return true;
    UErrorCode e=U_ZERO_ERROR;
    int32_t need=ucasemap_utf8ToLower(t->map,NULL,0,v.data,(int32_t)v.length,&e);
    if (e!=U_BUFFER_OVERFLOW_ERROR && U_FAILURE(e)) return false;
    if (need<0 || need==INT32_MAX) return false;
    char *lower=malloc((size_t)need+1U);
    if (!lower) return false;
    e=U_ZERO_ERROR;
    int32_t n=ucasemap_utf8ToLower(t->map,lower,need+1,v.data,(int32_t)v.length,&e);
    if (U_FAILURE(e) || n<0) { free(lower);return false; }
    for (size_t i=0;i<t->count;i++) {
        if (t->entries[i].lower_length==(size_t)n && !memcmp(t->entries[i].lower,lower,(size_t)n)) {
            free(lower);return true;
        }
    }
    t->entries[t->count++]=(tag_entry){v,lower,(size_t)n};
    return true;
}
/* Opaque audit Value numbers: exact i64/u64 and short decimal tokens only,
 * consistent with the prior bounded JSONB views. Hold exponent/long decimal
 * or negative-zero spellings rather than silently change serde wire types. */
static bool number_ok(const char *s,size_t length) {
    size_t i=0,ndigits=0;
    bool negative=length && s[0]=='-';
    if (negative) i++;
    uint64_t value=0;
    bool dot=false,overflow=false;
    for (;i<length;i++) {
        unsigned char c=(unsigned char)s[i];
        if (c=='.' && !dot) { dot=true;continue; }
        if (c<'0'||c>'9') return false;
        ndigits++;
        unsigned digit=(unsigned)(c-'0');
        if (value>(UINT64_MAX-digit)/10U) overflow=true;
        if (!overflow) value=value*10U+digit;
    }
    if (dot) return ndigits<=15U;
    if (overflow || (negative && (value==0U || value>UINT64_C(9223372036854775808)))) return false;
    return true;
}
static bool qualified(yyjson_val *v,unsigned depth) {
    if (yyjson_is_raw(v)) return number_ok(yyjson_get_raw(v),yyjson_get_len(v));
    if (yyjson_is_obj(v)) {
        if (depth>=127U) return false;
        yyjson_val *k,*item;size_t i,n;
        yyjson_obj_foreach(v,i,n,k,item) {(void)k;if (!qualified(item,depth+1U)) return false;}
    } else if (yyjson_is_arr(v)) {
        if (depth>=127U) return false;
        yyjson_val *item;size_t i,n;
        yyjson_arr_foreach(v,i,n,item) if (!qualified(item,depth+1U)) return false;
    }
    return true;
}
/* Malformed recommendation HTTP JSON is represented by fallback; malformed
 * stable analysis is unqualified (the original two reads are not simulated).
 * A valid-but-unqualified Value always holds, not generic fallback. */
static int parse(vr_bili_tag_text raw,bool recommendation,vr_json_document **doc) {
    *doc=NULL;
    if (!raw.data) return 200;
    if (raw.length>TAG_INPUT_MAX) return 501;
    yyjson_doc *numeric=yyjson_read(raw.data,raw.length,YYJSON_READ_NUMBER_AS_RAW);
    if (!numeric) return recommendation?200:501;
    bool ok=qualified(yyjson_doc_get_root(numeric),0);
    yyjson_doc_free(numeric);
    if (!ok) return 501;
    vr_error e;
    if (!vr_json_parse(raw.data,raw.length,TAG_INPUT_MAX,doc,&e))
        return recommendation?200:501;
    return 200;
}
static vr_json_value field(const vr_json_document *d,vr_json_value v,const char *key) {
    return d?vr_json_object_get_last_value(d,v,key):NULL;
}
static bool text_value(const vr_json_document *doc,vr_json_value v,vr_bili_tag_text *t) {
    return vr_json_value_is_string(doc,v,&t->data,&t->length);
}
static bool copy_field(vr_json_document *out,const char *key,const vr_json_document *in,const char *from,vr_error *e) {
    vr_json_value v=in?field(in,vr_json_root_value(in),from):NULL;
    return v?vr_json_object_copy_value(out,key,in,v,e):vr_json_object_set_null(out,key,e);
}

int vr_bili_tag_resolution(const vr_bili_tag_text *explicit_tags,size_t explicit_count,
    bool automatic,bool external,vr_bili_tag_text analysis,vr_bili_tag_text recommendation,
    char **audit_json,const char **detail) {
    if (!audit_json || !detail) return 500;
    *audit_json=NULL;*detail="tag resolution input exceeds qualified bounds";
    if (explicit_count>TAG_EXPLICIT_MAX || (explicit_count && !explicit_tags)) return 501;
    for (size_t i=0;i<explicit_count;i++) if (!str_valid(explicit_tags[i])) return 501;
    if (automatic && explicit_count==1U && equal(explicit_tags[0],"视频分享")) explicit_count=0;
    vr_json_document *a=NULL,*rec=NULL,*out=NULL;
    tags collected={0};
    int status=parse(analysis,false,&a);
    if (status!=200) goto done;
    UErrorCode u=U_ZERO_ERROR;
    collected.map=ucasemap_open("root",0,&u);
    if (U_FAILURE(u) || !collected.map) goto memory;
    for (size_t i=0;i<explicit_count;i++)
        if (!add(&collected,trim(explicit_tags[i]))) goto memory;
    size_t explicit_unique=collected.count;
    /* Typed Vec<String> conversion is all-or-empty, not per-item filter. */
    vr_json_value generated=a?field(a,vr_json_root_value(a),"tags"):NULL;
    bool valid_array=a && vr_json_value_is_array(a,generated);
    size_t n=valid_array?vr_json_value_size(a,generated):0;
    if (valid_array && n>TAG_EXPLICIT_MAX) { status=501;goto done; }
    for (size_t i=0;i<n;i++) {
        vr_bili_tag_text t;
        if (!text_value(a,vr_json_array_get_value(a,generated,i),&t)) { valid_array=false;break; }
        if (t.length>TAG_TEXT_MAX) { status=501;goto done; }
    }
    if (valid_array) for (size_t i=0;i<n;i++) {
        vr_bili_tag_text t;
        if (!text_value(a,vr_json_array_get_value(a,generated,i),&t)) goto memory;
        t=trim(t);
        if (!t.length || ascii_brand(t) || (external && misleading(t))) continue;
        if (!add(&collected,t)) goto memory;
    }
    const char *source=NULL;
    if (collected.count) {
        source=explicit_unique?(collected.count>explicit_unique?"explicit_and_ai":"explicit"):"ai";
    } else {
        /* A recommendation is reached only if local prefix stayed empty. */
        status=parse(recommendation,true,&rec);
        if (status!=200) goto done;
        if (rec) {
            vr_json_value root=vr_json_root_value(rec),rows=field(rec,root,"data");
            int64_t code;
            if (vr_json_value_i64(rec,field(rec,root,"code"),&code) && code==0 &&
                vr_json_value_is_array(rec,rows)) {
                n=vr_json_value_size(rec,rows);
                if (n>10U) n=10U;
                for (size_t i=0;i<n;i++) {
                    vr_bili_tag_text t;
                    if (!text_value(rec,field(rec,vr_json_array_get_value(rec,rows,i),"tag"),&t)) continue;
                    if (t.length>TAG_TEXT_MAX) { status=501;goto done; }
                    t=unhash(t);
                    if (!t.length || !short_tag(t) || generic(t) || (external && misleading(t))) continue;
                    if (!add(&collected,t)) goto memory;
                }
            }
        }
        if (!collected.count) {
            if (!add(&collected,(vr_bili_tag_text){"视频分享",strlen("视频分享")})) goto memory;
            source="generic_fallback";
        } else source="bilibili_recommendation";
    }
    const char *values[TAG_COUNT];size_t lengths[TAG_COUNT],bytes=0;
    for (size_t i=0;i<collected.count;i++) {
        values[i]=collected.entries[i].tag.data;lengths[i]=collected.entries[i].tag.length;
    }
    vr_error e;
    if (!vr_json_parse("{}",2,2,&out,&e) ||
        !vr_json_object_set_string(out,"source",source,strlen(source),&e) ||
        !vr_json_object_set_string_array(out,"tags",values,lengths,collected.count,&e) ||
        !copy_field(out,"analysis_source",a,"source",&e) ||
        !copy_field(out,"summary",a,"summary",&e) ||
        !copy_field(out,"generated_tags",a,"tags",&e) ||
        !copy_field(out,"chunks",a,"chunks",&e) ||
        !copy_field(out,"cached_candidates",a,"cached_candidates",&e) ||
        !vr_json_write(out,audit_json,&bytes,&e)) goto memory;
    if (bytes>TAG_AUDIT_MAX) { free(*audit_json);*audit_json=NULL;status=501;goto done; }
    status=200;*detail=NULL;goto done;
memory:
    status=500;*detail="tag resolution core allocation failed";
done:
    clear_tags(&collected);vr_json_document_free(out);vr_json_document_free(rec);vr_json_document_free(a);
    return status;
}
