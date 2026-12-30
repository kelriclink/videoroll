#define _GNU_SOURCE
#include "videoroll/dictionary_import_core.h"
#include <locale.h>
#include <strings.h>
#include <expat.h>
#include <openssl/evp.h>
#include "videoroll/json.h"
#include "videoroll/crypto.h"
#include "videoroll/storage.h"
#include <errno.h>
#include "videoroll/management.h"
#include "yyjson.h"
#include <unicode/ucasemap.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <unistd.h>
#include <string.h>

#define CORE_OUTPUT_MAX (8U*1024U*1024U)
#define CORE_FORM_MAX (8U*1024U)
#define COMPACT_CAP 12U
#define COMPACT_MAX 24U
typedef struct {const char *s;size_t n;} piece;
typedef struct {char *text,*lower;size_t n,lower_n;} compact_item;
typedef struct {compact_item items[COMPACT_MAX];size_t count,limit;UCaseMap *cm;bool failed;} compact_list;
typedef struct {
    yyjson_mut_doc *doc;yyjson_mut_val *array;
    size_t count,charged,jsonl_max_bytes,csv_json_max_bytes;UCaseMap *cm;locale_t numeric_locale;
    piece source,target,domain;
    vr_error *error;
    bool preserve_csv_field_bom; /* default false: original dictionary policy */
} parser;
static piece literal(const char *s) {return (piece){s,strlen(s)};}
static bool equal(piece a,piece b) {return a.n==b.n && memcmp(a.s,b.s,a.n)==0;}
static piece trim(piece p) {
    size_t begin=0U,n=0U;
    if (!vr_management_trim_unicode_space(p.s,p.n,&begin,&n)) return literal("");
    return (piece){p.s+begin,n};
}
static piece nonempty(piece p,piece fallback) {
    p=trim(p);return p.n==0U?trim(fallback):p;
}
static bool utf8(piece p) {
    if (p.n>(size_t)INT32_MAX) return false;
    for(int32_t at=0;at<(int32_t)p.n;) {
        UChar32 cp;U8_NEXT((const uint8_t *)p.s,at,(int32_t)p.n,cp);
        if (cp<0) return false;
    }
    return true;
}
static char *collapse(piece p,size_t *n) {
    *n=0U;
    if (p.n>(size_t)INT32_MAX) return NULL;
    char *out=malloc(p.n+1U);if (out==NULL) return NULL;
    bool pending=false;
    for(int32_t at=0;at<(int32_t)p.n;) {
        int32_t start=at;UChar32 cp;U8_NEXT((const uint8_t *)p.s,at,(int32_t)p.n,cp);
        if (cp<0) {free(out);return NULL;}
        if (u_isUWhiteSpace(cp)) {pending=*n!=0U;continue;}
        if (pending) {out[(*n)++]=' ';pending=false;}
        size_t width=(size_t)(at-start);memcpy(out+*n,p.s+start,width);*n+=width;
    }
    out[*n]='\0';return out;
}
static char *lower(UCaseMap *cm,piece p,size_t *n) {
    *n=0U;
    if (p.n>(size_t)INT32_MAX) return NULL;
    UErrorCode e=U_ZERO_ERROR;
    int32_t needed=ucasemap_utf8ToLower(cm,NULL,0,p.s,(int32_t)p.n,&e);
    if (needed<0 || needed==INT32_MAX || (U_FAILURE(e)&&e!=U_BUFFER_OVERFLOW_ERROR)) return NULL;
    char *out=malloc((size_t)needed+1U);if (out==NULL) return NULL;
    e=U_ZERO_ERROR;
    int32_t actual=ucasemap_utf8ToLower(cm,out,needed+1,p.s,(int32_t)p.n,&e);
    if (U_FAILURE(e)||actual!=needed) {free(out);return NULL;}
    *n=(size_t)actual;out[*n]='\0';return out;
}
static void compact_free(compact_list *list) {
    for(size_t i=0U;i<list->count;++i) {free(list->items[i].text);free(list->items[i].lower);}
}
static bool compact_push(compact_list *list,piece raw) {
    if (list->count==(list->limit?list->limit:COMPACT_CAP)) return true;
    size_t n,key_n;char *clean=collapse(raw,&n);
    if (clean==NULL) return false;
    if (n==0U) {free(clean);return true;}
    char *key=lower(list->cm,(piece){clean,n},&key_n);
    if (key==NULL) {free(clean);return false;}
    for(size_t i=0U;i<list->count;++i)
        if (equal((piece){key,key_n},(piece){list->items[i].lower,list->items[i].lower_n})) {
            free(clean);free(key);return true;
        }
    /* Original compact dedups whole collapsed lower text, then truncates
     * displayed string to 240 scalars. Keep the untruncated key. */
    int32_t at=0;size_t count=0U;
    while(at<(int32_t)n && count<240U) {
        UChar32 cp;U8_NEXT((const uint8_t *)clean,at,(int32_t)n,cp);
        if (cp<0) {free(clean);free(key);return false;}++count;
    }
    n=(size_t)at;clean[n]='\0';
    list->items[list->count++]=(compact_item){clean,key,n,key_n};
    return true;
}
/* Conservatively charge copied text plus node overhead before allocation.
 * Actual serialized JSON is separately bounded; no partial result escapes. */
static bool charge(parser *p,size_t bytes) {
    if (bytes>CORE_OUTPUT_MAX-p->charged) {
        vr_error_set(p->error,VR_ERROR_UNAVAILABLE,"dictionary parser output exceeds bounded core budget");return false;
    }
    p->charged+=bytes;return true;
}
static bool add_string(parser *p,yyjson_mut_val *obj,const char *name,piece value) {
    return value.n<=SIZE_MAX-64U && charge(p,value.n+64U) &&
        yyjson_mut_obj_add_strncpy(p->doc,obj,name,value.s,value.n);
}
static bool array_string(parser *p,yyjson_mut_val *arr,piece value) {
    if (value.n>SIZE_MAX-48U || !charge(p,value.n+48U)) return false;
    yyjson_mut_val *item=yyjson_mut_strncpy(p->doc,value.s,value.n);
    return item!=NULL && yyjson_mut_arr_append(arr,item);
}
typedef struct {parser *p;yyjson_mut_val *arr;bool failed;} tag_scan;
static bool tag_visit(const vr_json_document *doc,vr_json_value value,size_t index,void *ctx) {
    (void)index;tag_scan *s=ctx;piece text;const char *raw;size_t n;
    if (!vr_json_value_is_string(doc,value,&raw,&n)) return true;
    text=(piece){raw,n};
    if (!array_string(s->p,s->arr,text)) {s->failed=true;return false;}
    return true;
}
static bool parser_output(parser *p){
    if(p->doc)return p->array!=NULL;
    p->doc=yyjson_mut_doc_new(NULL);p->array=p->doc?yyjson_mut_arr(p->doc):NULL;
    if(!p->array)return false;
    yyjson_mut_doc_set_root(p->doc,p->array);return true;
}
static bool draft(parser *p,piece term,piece source,piece target,piece definition,
                  const compact_list *translations,bool cedict,piece traditional,piece pinyin,
                  const vr_json_document *doc,vr_json_value tags) {
    if (p->count>=VR_DICTIONARY_CORE_DRAFT_MAX) {
        vr_error_set(p->error,VR_ERROR_UNAVAILABLE,"dictionary parser exceeds draft limit");return false;
    }
    if (!charge(p,512U)) return false;
    if(!parser_output(p))return false;
    yyjson_mut_val *row=yyjson_mut_obj(p->doc);
    if (row==NULL || !add_string(p,row,"term",term) || !add_string(p,row,"source_lang",source) ||
        !add_string(p,row,"target_lang",target) || !add_string(p,row,"definition",definition) ||
        !add_string(p,row,"domain",p->domain) || !add_string(p,row,"pos",literal("")) ||
        !yyjson_mut_obj_add_real(p->doc,row,"quality",cedict?0.72:0.65)) return false;
    yyjson_mut_val *trans=yyjson_mut_obj_add_arr(p->doc,row,"translations");
    yyjson_mut_val *tag_array=yyjson_mut_obj_add_arr(p->doc,row,"tags");
    yyjson_mut_val *aliases=yyjson_mut_obj_add_arr(p->doc,row,"aliases");
    yyjson_mut_val *metadata=yyjson_mut_obj_add_obj(p->doc,row,"metadata");
    if (trans==NULL || tag_array==NULL || aliases==NULL || metadata==NULL ||
        yyjson_mut_obj_add_arr(p->doc,row,"examples")==NULL) return false;
    for(size_t i=0U;i<translations->count;++i)
        if (!array_string(p,trans,(piece){translations->items[i].text,translations->items[i].n})) return false;
    if (cedict) {
        if ((!equal(traditional,term)&&!array_string(p,aliases,traditional)) ||
            !array_string(p,tag_array,literal("cc-cedict")) ||
            !add_string(p,metadata,"traditional",traditional) || !add_string(p,metadata,"pinyin",pinyin)) return false;
    } else {
        if (!add_string(p,metadata,"source",literal("jsonl"))) return false;
        if (vr_json_value_is_array(doc,tags)) {
            tag_scan scan={p,tag_array,false};
            (void)vr_json_array_visit(doc,tags,tag_visit,&scan);
            if (scan.failed) return false;
        }
    }
    if (!yyjson_mut_arr_append(p->array,row)) return false;
    ++p->count;return true;
}
static piece word_next(piece *line) {
    *line=trim(*line);
    int32_t at=0,stop=0;
    while(at<(int32_t)line->n) {
        int32_t old=at;UChar32 cp;U8_NEXT((const uint8_t *)line->s,at,(int32_t)line->n,cp);
        if (u_isUWhiteSpace(cp)) {at=old;break;} stop=at;
    }
    piece word={line->s,(size_t)stop};line->s+=stop;line->n-=(size_t)stop;return word;
}
static bool cedict_line(parser *p,piece line) {
    if (!utf8(line)) {vr_error_set(p->error,VR_ERROR_INVALID_ARGUMENT,"stream did not contain valid UTF-8");return false;}
    line=trim(line);
    if (line.n==0U || line.s[0]=='#') return true;
    piece remain=line,traditional=word_next(&remain),simplified=word_next(&remain);
    if (traditional.n==0U || simplified.n==0U) return true;
    const char *open=memchr(line.s,'[',line.n);
    if (open==NULL) return true;
    const char *close=memchr(open+1,']',line.n-(size_t)(open+1-line.s));
    if (close==NULL) return true;
    piece pinyin={open+1,(size_t)(close-open-1)};
    piece gloss=trim((piece){close+1,line.n-(size_t)(close+1-line.s)});
    if (gloss.n<1U || gloss.s[0]!='/' || gloss.s[gloss.n-1U]!='/') return true;
    while(gloss.n!=0U&&gloss.s[0]=='/') {++gloss.s;--gloss.n;}
    while(gloss.n!=0U&&gloss.s[gloss.n-1U]=='/') --gloss.n;
    compact_list list={.cm=p->cm};
    bool okay=true;
    size_t start=0U;
    for(size_t i=0U;i<=gloss.n&&list.count<COMPACT_CAP;++i) {
        if (i==gloss.n||gloss.s[i]=='/') {
            if (!compact_push(&list,(piece){gloss.s+start,i-start})) {okay=false;break;}
            start=i+1U;
        }
    }
    if (okay&&list.count!=0U)
        okay=draft(p,simplified,nonempty(p->source,literal("zh")),nonempty(p->target,literal("en")),
                   literal(""),&list,true,traditional,pinyin,NULL,NULL);
    compact_free(&list);return okay;
}
static vr_json_value field(const vr_json_document *doc,vr_json_value obj,const char *key) {
    return vr_json_object_get_last_value(doc,obj,key);
}
static piece as_text(const vr_json_document *doc,vr_json_value value) {
    const char *s;size_t n;
    if (!vr_json_value_is_string(doc,value,&s,&n)) return literal("");
    return (piece){s,n};
}
static piece field_text(const vr_json_document *doc,vr_json_value obj,const char *key) {
    return trim(as_text(doc,field(doc,obj,key)));
}
typedef struct {parser *p;compact_list *list;bool had_any,failed;} translation_scan;
static bool translation_visit(const vr_json_document *doc,vr_json_value item,size_t index,void *ctx) {
    (void)index;translation_scan *s=ctx;
    if (!vr_json_value_is_object(doc,item)) return true;
    vr_json_value lang_field=field(doc,item,"lang_code");
    if (lang_field==NULL) lang_field=field(doc,item,"target_lang");
    piece language=trim(as_text(doc,lang_field));
    if (s->p->target.n!=0U && language.n!=0U && !equal(language,s->p->target)) return true;
    s->had_any=true;
    vr_json_value word=field(doc,item,"word");
    if (word==NULL) word=field(doc,item,"translation");
    if (!compact_push(s->list,as_text(doc,word))) {s->failed=true;return false;}
    return s->list->count<COMPACT_CAP;
}
typedef struct {piece text;bool found;} sense_scan;
static bool sense_visit(const vr_json_document *doc,vr_json_value item,size_t index,void *ctx) {
    (void)index;sense_scan *s=ctx;
    vr_json_value gloss=field(doc,item,"glosses");
    vr_json_value first=vr_json_array_get_value(doc,gloss,0U);
    const char *raw;size_t n;
    if (vr_json_value_is_string(doc,first,&raw,&n)) {
        s->text=trim((piece){raw,n});s->found=true;return false;
    }
    return true;
}
static bool jsonl_depth_ok(piece line) {
    unsigned int depth=0U;bool quoted=false,escaped=false;
    for(size_t i=0U;i<line.n;++i) {
        char ch=line.s[i];
        if (quoted) {
            if (escaped) escaped=false;
            else if (ch=='\\') escaped=true;
            else if (ch=='"') quoted=false;
        } else if (ch=='"') quoted=true;
        else if (ch=='{'||ch=='[') {if (++depth>127U) return false;}
        else if (ch=='}'||ch==']') {if (depth==0U) return false;--depth;}
    }
    return true;
}
static bool jsonl_line(parser *p,piece line) {
    /* Original malformed/invalid-UTF8/non-object JSONL is skipped, unlike CEDICT. */
    if (!jsonl_depth_ok(line)) return true;
    vr_json_document *doc=NULL;vr_error parse_error;
    if (!vr_json_parse(line.s,line.n,p->jsonl_max_bytes?p->jsonl_max_bytes:VR_DICTIONARY_CORE_FILE_MAX,&doc,&parse_error)) {
        if (parse_error.code==VR_ERROR_OUT_OF_MEMORY) {
            vr_error_set(p->error,VR_ERROR_OUT_OF_MEMORY,"dictionary JSONL parser allocation failed");return false;
        }
        return true;
    }
    if (!vr_json_root_is_object(doc)) {vr_json_document_free(doc);return true;}
    vr_json_value root=vr_json_root_value(doc);
    piece word=nonempty(field_text(doc,root,"word"),field_text(doc,root,"term"));
    piece language=nonempty(field_text(doc,root,"lang_code"),
                    nonempty(field_text(doc,root,"source_lang"),p->source));
    if (p->source.n!=0U && language.n!=0U && !equal(language,p->source)) {
        vr_json_document_free(doc);return true;
    }
    compact_list list={.cm=p->cm};translation_scan scan={p,&list,false,false};
    vr_json_value translations=field(doc,root,"translations");
    if (vr_json_value_is_array(doc,translations)) (void)vr_json_array_visit(doc,translations,translation_visit,&scan);
    bool okay=!scan.failed;
    sense_scan sense={literal(""),false};
    vr_json_value senses=field(doc,root,"senses");
    if (vr_json_value_is_array(doc,senses)) (void)vr_json_array_visit(doc,senses,sense_visit,&sense);
    if (okay && !scan.had_any && sense.text.n!=0U) {
        size_t lowered_n;char *lowered=lower(p->cm,p->target,&lowered_n);
        if (lowered==NULL) okay=false;
        else if (lowered_n>=2U && memcmp(lowered,"en",2U)==0) okay=compact_push(&list,sense.text);
        free(lowered);
    }
    if (okay && word.n!=0U && list.count!=0U)
        okay=draft(p,word,nonempty(language,p->source),p->target.n==0U?literal("zh"):p->target,
                   sense.text,&list,false,literal(""),literal(""),doc,field(doc,root,"tags"));
    compact_free(&list);vr_json_document_free(doc);return okay;
}

#define CSV_COLUMNS_MAX 4096U
typedef struct {piece value;char *owned;} csv_field;
typedef struct {csv_field fields[CSV_COLUMNS_MAX];size_t n;} csv_record;
static void csv_clear(csv_record *r) {
    for(size_t i=0;i<r->n;++i) free(r->fields[i].owned);
    r->n=0;
}
static bool csv_append(parser *p,csv_record *r,piece v) {
    if(r->n==CSV_COLUMNS_MAX) {
        vr_error_set(p->error,VR_ERROR_UNAVAILABLE,"dictionary parser exceeds column budget");return false;
    }
    /* U8_NEXT consumes precisely the maximal valid UTF8 prefix of a malformed
     * sequence, matching Rust from_utf8_lossy. */
    if(v.n>SIZE_MAX/3U-1U) return false;
    char *s=malloc(v.n*3U+1U);if(!s)return false;
    size_t n=0;
    for(int32_t at=0;at<(int32_t)v.n;) {
        int32_t start=at;UChar32 cp;U8_NEXT((const uint8_t*)v.s,at,(int32_t)v.n,cp);
        if(cp<0){memcpy(s+n,"\xef\xbf\xbd",3);n+=3;}
        else {size_t w=(size_t)(at-start);memcpy(s+n,v.s+start,w);n+=w;}
    }
    s[n]=0;
    piece value={s,n};
    while(!p->preserve_csv_field_bom&&value.n>=3U&&memcmp(value.s,"\xef\xbb\xbf",3)==0){value.s+=3;value.n-=3;}
    r->fields[r->n++]=(csv_field){value,s};return true;
}

/* One byte reader shared by bounded memory API and dormant regular-fd
 * streaming. Refill preserves CSV's state across any chunk boundary. */
#define CSV_CHUNK (64U*1024U)
typedef struct {
    const unsigned char *data;size_t available,at,record_limit;
    int fd;off_t offset,size;unsigned char *chunk;
    const atomic_bool *cancelled;vr_error *error;bool failed;
} csv_input;
static bool stream_cancelled(const atomic_bool *cancelled,vr_error *error);
static bool stream_flush(parser *p,bool okay,vr_dictionary_draft_visitor visitor,
                         void *context,uint64_t *emitted,const atomic_bool *cancelled);
static bool csv_fill(csv_input *in){
    if(in->at<in->available)return true;
    if(in->fd<0||in->offset>=in->size)return false;
    off_t remaining=in->size-in->offset;
    size_t want=remaining<(off_t)CSV_CHUNK?(size_t)remaining:CSV_CHUNK,used=0;
    /* Exact refill of expected bytes makes initial BOM detection stable even
     * on short pread. A truncate/change is failure, never an artificial EOF. */
    while(used<want){
        if(stream_cancelled(in->cancelled,in->error)){in->failed=true;return false;}
        ssize_t got=pread(in->fd,in->chunk+used,want-used,in->offset+(off_t)used);
        if(got<0&&errno==EINTR)continue;
        if(got<=0){
            vr_error_set(in->error,VR_ERROR_UNAVAILABLE,"dictionary archive changed or read failed");
            in->failed=true;return false;
        }
        used+=(size_t)got;
    }
    in->offset+=(off_t)used;in->data=in->chunk;in->available=used;in->at=0;return true;
}
static int csv_peek(csv_input *in){
    if(!csv_fill(in))return in->failed?-2:-1;
    return in->data[in->at];
}
static bool csv_start(csv_input *in){
    if(csv_fill(in)&&in->available-in->at>=3U&&memcmp(in->data+in->at,"\xef\xbb\xbf",3U)==0)
        in->at+=3U;
    return !in->failed;
}
/* csv-core default CRLF terminator, flexible records, no comments, no trim:
 * quote only at field start, doubled quotes in quoted field, permissive
 * trailing bytes after closing quote. Blank records are ignored. */
static bool csv_next(parser *p,csv_input *in,unsigned char delim,char *buffer,csv_record *r){
    csv_clear(r);
    if(stream_cancelled(in->cancelled,in->error))return false;
    int next=csv_peek(in);
    while(next=='\r'||next=='\n'){++in->at;next=csv_peek(in);}
    if(next==-2)return false;
    if(next==-1)return true;
    size_t n=0,record_n=0;enum {START,FIELD,QUOTED,QUOTE_END} state=START;
    for(;;){
        next=csv_peek(in);
        if(next==-2)return false;
        if(next==-1)return csv_append(p,r,(piece){buffer,n});
        if(record_n==in->record_limit){
            vr_error_set(p->error,VR_ERROR_INVALID_ARGUMENT,"dictionary delimited record exceeds 4 MiB bounded streaming limit");return false;
        }
        ++record_n;
        unsigned char ch=(unsigned char)next;++in->at;
        if(state==QUOTED){if(ch=='"')state=QUOTE_END;else buffer[n++]=(char)ch;continue;}
        if(state==QUOTE_END&&ch=='"'){state=QUOTED;buffer[n++]='"';continue;}
        if(state==START&&ch=='"'){state=QUOTED;continue;}
        if(ch==delim||ch=='\r'||ch=='\n'){
            if(!csv_append(p,r,(piece){buffer,n}))return false;
            if(ch!=delim)return true;
            n=0;state=START;continue;
        }
        buffer[n++]=(char)ch;state=FIELD;
    }
}

int vr_csv_visit_records(const char *bytes,size_t length,const atomic_bool *cancelled,
                         vr_csv_record_visitor visit,void *context){
    if(!bytes||!visit||length>5U*1024U*1024U)return 400;
    vr_error e;vr_error_clear(&e);
    parser p={.error=&e,.preserve_csv_field_bom=true};
    csv_input in={.data=(const unsigned char*)bytes,.available=length,.record_limit=length,
        .fd=-1,.error=&e,.cancelled=cancelled};
    csv_record *row=calloc(1,sizeof(*row));
    vr_csv_field_view *fields=calloc(CSV_COLUMNS_MAX,sizeof(*fields));
    char *buffer=malloc(length+1U);size_t index=0;int status=500;
    if(!row||!fields||!buffer)goto done;
    if(!csv_start(&in))goto parse_failed;
    for(;;){
        if(!csv_next(&p,&in,',',buffer,row))goto parse_failed;
        if(!row->n){status=200;break;}
        for(size_t i=0;i<row->n;i++)fields[i]=(vr_csv_field_view){row->fields[i].value.s,row->fields[i].value.n};
        status=visit(context,fields,row->n,index++);
        if(status!=200)break;
    }
    goto done;
parse_failed:
    status=cancelled&&atomic_load(cancelled)?503:e.code==VR_ERROR_UNAVAILABLE?503:500;
done:
    if(row)csv_clear(row);
    free(row);free(fields);free(buffer);return status;
}

static const char *const term_keys[]={"term","word","headword","source","source_term","source text","source_text","expression","simplified","traditional","kanji",NULL};
static const char *const trans_keys[]={"translation","translations","target","target_term","target text","target_text","zh","chinese","meaning_zh",NULL};
static const char *const def_keys[]={"definition","definitions","meaning","gloss","glosses","content","description",NULL};
static bool keys_has(piece k,const char *const *keys) {
    for(;*keys;++keys)if(equal(k,literal(*keys)))return true;
    return false;
}
typedef struct {piece key,value;size_t ordinal;} csv_pair;
static int pair_cmp(const void *av,const void *bv) {
    const csv_pair *a=av,*b=bv;size_t n=a->key.n<b->key.n?a->key.n:b->key.n;
    int c=memcmp(a->key.s,b->key.s,n);if(c)return c;
    return (a->key.n>b->key.n)-(a->key.n<b->key.n);
}
/* Sorted unique keys: zip truncates to min column count; duplicate header
 * last value wins only if that corresponding value actually exists. */
static int pair_order(const void *av,const void *bv){
    int c=pair_cmp(av,bv);if(c)return c;
    const csv_pair *a=av,*b=bv;return (a->ordinal<b->ordinal)-(a->ordinal>b->ordinal);
}
static piece csv_get(csv_pair *pairs,size_t n,const char *const *keys,bool raw) {
    for(;*keys;++keys) {
        csv_pair key={.key=literal(*keys)};
        csv_pair *v=bsearch(&key,pairs,n,sizeof(*pairs),pair_cmp);
        if(v){piece t=trim(v->value);if(raw||t.n)return raw?v->value:t;}
    }
    return literal("");
}
static bool split_visit(const vr_json_document *doc,vr_json_value v,size_t index,void *ctx){
    (void)index;compact_list *list=ctx;
    if(!compact_push(list,as_text(doc,v))){list->failed=true;return false;}
    return list->count<list->limit;
}
static bool split_items(piece input,compact_list *list,size_t json_limit) {
    input=trim(input);
    if(!input.n)return true;
    if(input.s[0]=='['&&jsonl_depth_ok(input)) {
        vr_json_document *doc=NULL;vr_error e;
        if(vr_json_parse(input.s,input.n,json_limit?json_limit:VR_DICTIONARY_CORE_FILE_MAX,&doc,&e)){
            vr_json_value root=vr_json_root_value(doc);
            if(vr_json_value_is_array(doc,root)){
                (void)vr_json_array_visit(doc,root,split_visit,list);
                vr_json_document_free(doc);return !list->failed;
            }
            vr_json_document_free(doc);
        }else if(e.code==VR_ERROR_OUT_OF_MEMORY)return false;
    }
    size_t start=0;
    for(size_t i=0;i<=input.n&&list->count<list->limit;){
        size_t width=0;
        if(i==input.n)width=1;
        else if(input.s[i]=='\r'||input.s[i]=='\n'||input.s[i]==';'||input.s[i]=='|')width=1;
        else if(input.n-i>=3U&&memcmp(input.s+i,"\xef\xbc\x9b",3)==0)width=3;
        else if(input.n-i>=4U&&memcmp(input.s+i,"\\r\\n",4)==0)width=4;
        else if(input.n-i>=2U&&memcmp(input.s+i,"\\n",2)==0)width=2;
        if(width){if(!compact_push(list,(piece){input.s+start,i-start}))return false;i+=width;start=i;}
        else ++i;
    }
    return true;
}
static bool positive_number(locale_t loc,piece v) {
    /* Rust f64 FromStr accepts decimal/exponent/inf, no whitespace or hex.
     * Only the >0 predicate matters; locale-independent parse with yyjson
     * would reject leading +/dot/zeroes, so check grammar and use C locale. */
    if(!v.n||memchr(v.s,0,v.n))return false;
    size_t i=0;if(v.s[i]=='-')return false;if(v.s[i]=='+')++i;
    if(i==v.n)return false;
    piece rest={v.s+i,v.n-i};
    if((rest.n==3&&strncasecmp(rest.s,"inf",3)==0)||(rest.n==8&&strncasecmp(rest.s,"infinity",8)==0))return true;
    bool digits=false;
    while(i<v.n&&v.s[i]>='0'&&v.s[i]<='9'){digits=true;++i;}
    if(i<v.n&&v.s[i]=='.'){++i;while(i<v.n&&v.s[i]>='0'&&v.s[i]<='9'){digits=true;++i;}}
    if(!digits)return false;
    if(i<v.n&&(v.s[i]=='e'||v.s[i]=='E')){
        ++i;if(i<v.n&&(v.s[i]=='+'||v.s[i]=='-'))++i;
        size_t start=i;while(i<v.n&&v.s[i]>='0'&&v.s[i]<='9')++i;if(i==start)return false;
    }
    if(i!=v.n)return false;
    /* CSV fields are backed by owned NUL-terminated buffers; trimming only
     * shortens at whitespace, which terminates strtod_l after validated digits. */
    return strtod_l(v.s,NULL,loc)>0.;
}
static bool compact_array(parser *p,yyjson_mut_val *row,const char *key,const compact_list *list){
    yyjson_mut_val *arr=yyjson_mut_obj_add_arr(p->doc,row,key);if(!arr)return false;
    for(size_t i=0;i<list->count;++i)if(!array_string(p,arr,(piece){list->items[i].text,list->items[i].n}))return false;
    return true;
}
static bool csv_emit(parser *p,piece term,piece translation,piece definition,piece source,piece target,
                     piece domain,piece pos,piece tags,piece aliases,csv_pair *pairs,size_t n,bool header) {
    compact_list trans={.cm=p->cm,.limit=24},taglist={.cm=p->cm,.limit=24},aliaslist={.cm=p->cm,.limit=24};
    bool okay=split_items(translation,&trans,p->csv_json_max_bytes);
    if(okay&&header&&!trans.count){
        size_t lower_n;char *lc=lower(p->cm,p->target,&lower_n);
        if(!lc)okay=false;else if(lower_n>=2&&memcmp(lc,"en",2)==0)okay=split_items(definition,&trans,p->csv_json_max_bytes);
        free(lc);
    }
    if(!okay||!term.n||!trans.count)goto done;
    if(p->count>=VR_DICTIONARY_CORE_DRAFT_MAX){
        vr_error_set(p->error,VR_ERROR_UNAVAILABLE,"dictionary parser exceeds draft limit");okay=false;goto done;
    }
    if(!split_items(tags,&taglist,p->csv_json_max_bytes)||!split_items(aliases,&aliaslist,p->csv_json_max_bytes)||!charge(p,512)||!parser_output(p)){okay=false;goto done;}
    double quality=header?0.55:0.6;
    if(header){
        if(positive_number(p->numeric_locale,csv_get(pairs,n,(const char*const[]){"collins",NULL},true)))quality+=.12;
        if(positive_number(p->numeric_locale,csv_get(pairs,n,(const char*const[]){"oxford",NULL},true)))quality+=.12;
        if(positive_number(p->numeric_locale,csv_get(pairs,n,(const char*const[]){"frq","frequency",NULL},false)))quality+=.08;
    }
    yyjson_mut_val *row=yyjson_mut_obj(p->doc);
    if(!row||!add_string(p,row,"term",term)||!add_string(p,row,"source_lang",source)||
       !add_string(p,row,"target_lang",target)||!add_string(p,row,"definition",definition)||
       !add_string(p,row,"domain",domain)||!add_string(p,row,"pos",pos)||
       !yyjson_mut_obj_add_real(p->doc,row,"quality",quality)||
       !compact_array(p,row,"translations",&trans)||!compact_array(p,row,"tags",&taglist)||
       !compact_array(p,row,"aliases",&aliaslist)||!yyjson_mut_obj_add_arr(p->doc,row,"examples")){
        okay=false;goto done;
    }
    yyjson_mut_val *meta=yyjson_mut_obj_add_obj(p->doc,row,"metadata");
    if(!meta){okay=false;goto done;}
    for(size_t i=0;i<n;++i){
        if(keys_has(pairs[i].key,(const char*const[]){"word","term","translation","definition",NULL}))continue;
        if(!charge(p,pairs[i].key.n+pairs[i].value.n+128)||
           !yyjson_mut_obj_add(meta,yyjson_mut_strncpy(p->doc,pairs[i].key.s,pairs[i].key.n),
                               yyjson_mut_strncpy(p->doc,pairs[i].value.s,pairs[i].value.n))){
            okay=false;goto done;
        }
    }
    okay=yyjson_mut_arr_append(p->array,row);if(okay)++p->count;
done:
    compact_free(&trans);compact_free(&taglist);compact_free(&aliaslist);return okay;
}
static bool delimited_reader(parser *p,csv_input *in,unsigned char delim,
                             vr_dictionary_draft_visitor visitor,void *context,uint64_t *emitted){
    csv_record *row=calloc(1,sizeof(*row)),*header=calloc(1,sizeof(*header));
    csv_pair *pairs=calloc(CSV_COLUMNS_MAX,sizeof(*pairs));
    char *buffer=malloc(in->record_limit+1U);bool okay=false;
    if(!row||!header||!pairs||!buffer)goto done;
    if(!csv_start(in)||!csv_next(p,in,delim,buffer,row))goto done;
    bool term=false,trans=false;
    for(size_t i=0;i<row->n;++i){
        piece v=trim(row->fields[i].value);size_t n;char *s=lower(p->cm,v,&n);if(!s)goto done;
        header->fields[header->n++]=(csv_field){{s,n},s};
        term|=keys_has((piece){s,n},term_keys);
        trans|=keys_has((piece){s,n},trans_keys)||keys_has((piece){s,n},def_keys);
    }
    bool has_header=term&&trans;
    if(has_header&&!csv_next(p,in,delim,buffer,row))goto done;
    while(row->n){
        if(has_header){
            size_t n=row->n<header->n?row->n:header->n;
            /* Dedup sorted keys with original index:
             * 4096-column cap bounds sorting; metadata retains raw values. */
            for(size_t i=0;i<n;++i)pairs[i]=(csv_pair){header->fields[i].value,row->fields[i].value,i};
            qsort(pairs,n,sizeof(*pairs),pair_order);
            size_t unique=0;
            for(size_t i=0;i<n;++i)
                if(!unique||!equal(pairs[i].key,pairs[unique-1].key))pairs[unique++]=pairs[i];
            if(!csv_emit(p,csv_get(pairs,unique,term_keys,false),csv_get(pairs,unique,trans_keys,false),
                csv_get(pairs,unique,def_keys,false),
                nonempty(csv_get(pairs,unique,(const char*const[]){"source_lang","from",NULL},false),p->source),
                nonempty(csv_get(pairs,unique,(const char*const[]){"target_lang","to",NULL},false),nonempty(p->target,literal("zh"))),
                nonempty(csv_get(pairs,unique,(const char*const[]){"domain","field","topic",NULL},false),p->domain),
                csv_get(pairs,unique,(const char*const[]){"pos","part_of_speech","part of speech",NULL},false),
                csv_get(pairs,unique,(const char*const[]){"tag","tags","labels","subject","category",NULL},false),
                csv_get(pairs,unique,(const char*const[]){"alias","aliases","variants","exchange",NULL},false),
                pairs,unique,true))goto done;
        }else if(row->n>=2&&!csv_emit(p,trim(row->fields[0].value),row->fields[1].value,literal(""),
              p->source,p->target.n?p->target:literal("zh"),p->domain,literal(""),literal(""),literal(""),NULL,0,false))goto done;
        if(visitor&&!stream_flush(p,true,visitor,context,emitted,in->cancelled))goto done;
        if(!csv_next(p,in,delim,buffer,row))goto done;
    }
    okay=true;
done:
    if(row)csv_clear(row);
    if(header)csv_clear(header);
    free(row);free(header);free(pairs);free(buffer);return okay;
}
static bool delimited(parser *p,const unsigned char *bytes,size_t len,unsigned char delim){
    csv_input in={.data=bytes,.available=len,.record_limit=len,.fd=-1,.error=p->error};
    return delimited_reader(p,&in,delim,NULL,NULL,NULL);
}


#define VR_XML_DEPTH_MAX 128U
#define VR_XML_EVENTS_MAX 65536U
#define VR_XML_WORK_MAX (16U*1024U*1024U)
typedef enum {XML_OTHER,XML_CONCEPT_TMX,XML_CONCEPT_TBX,XML_GROUP_TMX,XML_GROUP_TBX,XML_TERM_TMX,XML_TERM_TBX,XML_TEXT_NODE} xml_kind;
typedef struct {xml_kind kind;size_t end,offset,length;} xml_event;
typedef struct {
    parser *p;XML_Parser reader;xml_event *events;size_t count;
    size_t stack[VR_XML_DEPTH_MAX],depth,used;
    char *data;size_t capacity;
    bool merge,failed;size_t work,total_work;
    vr_dictionary_draft_visitor visitor;void *context;
    const atomic_bool *cancelled;uint64_t *emitted;
} xml_state;
static void xml_abort(xml_state *x,const char *reason,vr_error_code error) {
    if(!x->failed)vr_error_set(x->p->error,error,reason);
    x->failed=true;(void)XML_StopParser(x->reader,XML_FALSE);
}
static const char *xml_local(const char *name) {
    const char *end=strrchr(name,'\x1f');return end?end+1:name;
}
static bool xml_name(const char *name,const char *ascii) {
    for(;*name&&*ascii;++name,++ascii) {
        unsigned char ch=(unsigned char)*name;
        if(ch>='A'&&ch<='Z')ch=(unsigned char)(ch+('a'-'A'));
        if(ch!=(unsigned char)*ascii)return false;
    }
    return !*name&&!*ascii;
}
static xml_kind xml_type(const char *name) {
    name=xml_local(name);
    if(xml_name(name,"tu"))return XML_CONCEPT_TMX;
    if(xml_name(name,"termentry")||xml_name(name,"conceptentry"))return XML_CONCEPT_TBX;
    if(xml_name(name,"tuv"))return XML_GROUP_TMX;
    if(xml_name(name,"langset"))return XML_GROUP_TBX;
    if(xml_name(name,"seg"))return XML_TERM_TMX;
    if(xml_name(name,"term"))return XML_TERM_TBX;
    return XML_OTHER;
}
static bool xml_store(xml_state *x,const char *bytes,size_t n) {
    if(n>x->capacity-x->used){xml_abort(x,"dictionary XML exceeds text budget",VR_ERROR_UNAVAILABLE);return false;}
    memcpy(x->data+x->used,bytes,n);x->used+=n;return true;
}
static void XMLCALL xml_start(void *ctx,const XML_Char *name,const XML_Char **attrs) {
    xml_state *x=ctx;if(x->failed)return;
    if(x->depth==VR_XML_DEPTH_MAX||x->count==VR_XML_EVENTS_MAX){
        xml_abort(x,"dictionary XML exceeds depth or event budget",VR_ERROR_UNAVAILABLE);return;
    }
    x->merge=false;
    xml_event event={.kind=xml_type(name),.offset=x->used};
    if(event.kind==XML_GROUP_TMX||event.kind==XML_GROUP_TBX) {
        for(size_t i=0;attrs[i];i+=2){
            if(strcmp(xml_local(attrs[i]),"lang")==0){
                piece lang=trim(literal(attrs[i+1]));
                event.length=lang.n;if(!xml_store(x,lang.s,lang.n))return;break;
            }
        }
    }
    x->stack[x->depth++]=x->count;x->events[x->count++]=event;
}
static void XMLCALL xml_end(void *ctx,const XML_Char *name) {
    (void)name;xml_state *x=ctx;if(x->failed)return;
    x->merge=false;
    if(x->depth)x->events[x->stack[--x->depth]].end=x->count;
}
static void XMLCALL xml_characters(void *ctx,const XML_Char *chars,int length) {
    xml_state *x=ctx;if(x->failed||length<=0||!x->depth)return;
    size_t n=(size_t)length;
    if(x->merge){
        if(xml_store(x,chars,n))x->events[x->count-1].length+=n;
        return;
    }
    if(x->count==VR_XML_EVENTS_MAX){xml_abort(x,"dictionary XML exceeds depth or event budget",VR_ERROR_UNAVAILABLE);return;}
    xml_event e={.kind=XML_TEXT_NODE,.offset=x->used,.length=n};
    if(xml_store(x,chars,n)){x->events[x->count++]=e;x->merge=true;}
}
static void XMLCALL xml_comment(void *ctx,const XML_Char *value) {
    (void)value;((xml_state*)ctx)->merge=false;
}
static void XMLCALL xml_pi(void *ctx,const XML_Char *target,const XML_Char *data) {
    (void)target;(void)data;((xml_state*)ctx)->merge=false;
}
static void XMLCALL xml_doctype(void *ctx,const XML_Char *name,const XML_Char *sys,
                               const XML_Char *pub,int internal) {
    (void)name;(void)sys;(void)pub;(void)internal;
    xml_abort(ctx,"dictionary XML DTD is forbidden",VR_ERROR_INVALID_ARGUMENT);
}
static int XMLCALL xml_external(XML_Parser p,const XML_Char *context,const XML_Char *base,
                               const XML_Char *system,const XML_Char *public_id) {
    (void)p;(void)context;(void)base;(void)system;(void)public_id;return XML_STATUS_ERROR;
}
static bool xml_work(xml_state *x,size_t amount) {
    if(x->visitor&&stream_cancelled(x->cancelled,x->p->error))return false;
    if(amount>VR_XML_WORK_MAX-x->work||(x->visitor&&amount>256U*1024U*1024U-x->total_work)){
        vr_error_set(x->p->error,VR_ERROR_UNAVAILABLE,"dictionary XML exceeds traversal budget");return false;
    }
    x->work+=amount;if(x->visitor)x->total_work+=amount;return true;
}
static bool xml_text(xml_state *x,size_t i,char *scratch,piece *out) {
    size_t n=0;
    for(size_t j=i+1;j<x->events[i].end;++j){
        xml_event *e=&x->events[j];if(!xml_work(x,1))return false;
        if(e->kind!=XML_TEXT_NODE)continue;
        if(!xml_work(x,e->length))return false;
        /* Each source text event copied once per term traversal; scratch is
         * input-byte capacity plus maximum event separators. */
        if(n)scratch[n++]=' ';
        memcpy(scratch+n,x->data+e->offset,e->length);n+=e->length;
    }
    *out=(piece){scratch,n};return true;
}
static bool xml_emit(parser *p,piece term,piece source,piece target,const compact_list *translations,bool tmx){
    if(p->count>=VR_DICTIONARY_CORE_DRAFT_MAX){
        vr_error_set(p->error,VR_ERROR_UNAVAILABLE,"dictionary parser exceeds draft limit");return false;
    }
    if(!charge(p,512U)||!parser_output(p))return false;
    yyjson_mut_val *row=yyjson_mut_obj(p->doc);
    if(!row||!add_string(p,row,"term",term)||!add_string(p,row,"source_lang",source)||
       !add_string(p,row,"target_lang",target)||!add_string(p,row,"domain",p->domain)||
       !add_string(p,row,"definition",literal(""))||!add_string(p,row,"pos",literal(""))||
       !yyjson_mut_obj_add_real(p->doc,row,"quality",tmx?.8:.82)||
       !compact_array(p,row,"translations",translations)||!yyjson_mut_obj_add_arr(p->doc,row,"aliases")||
       !yyjson_mut_obj_add_arr(p->doc,row,"examples")||!yyjson_mut_obj_add_obj(p->doc,row,"metadata"))return false;
    yyjson_mut_val *tags=yyjson_mut_obj_add_arr(p->doc,row,"tags");
    if(!tags||!array_string(p,tags,literal(tmx?"tmx":"tbx"))||!yyjson_mut_arr_append(p->array,row))return false;
    ++p->count;return true;
}
static bool xml_concept(xml_state *x,size_t concept,bool tmx,char *scratch) {
    parser *p=x->p;size_t cap=tmx?8U:12U;
    compact_list sources={.cm=p->cm,.limit=cap},targets={.cm=p->cm,.limit=cap};
    piece source=trim(p->source),target=nonempty(p->target,literal("zh"));
    xml_kind group=tmx?XML_GROUP_TMX:XML_GROUP_TBX,part=tmx?XML_TERM_TMX:XML_TERM_TBX;
    bool okay=false;
    for(size_t i=concept+1;i<x->events[concept].end;++i) {
        xml_event *g=&x->events[i];
        if(!xml_work(x,1))goto done;
        if(g->kind!=group||!g->length)continue;
        piece lang={x->data+g->offset,g->length};
        for(size_t j=i+1;j<g->end;++j) {
            if(!xml_work(x,1))goto done;
            if(x->events[j].kind!=part)continue;
            piece raw;if(!xml_text(x,j,scratch,&raw))goto done;
            raw=trim(raw);if(!raw.n)continue;
            if(!source.n)source=lang;
            if(equal(lang,source)&&!compact_push(&sources,raw))goto done;
            if(equal(lang,target)&&!compact_push(&targets,raw))goto done;
            if(tmx)break;
        }
    }
    if(targets.count)for(size_t i=0;i<sources.count;++i){
        if(x->visitor&&stream_cancelled(x->cancelled,p->error))goto done;
        bool emitted=xml_emit(p,(piece){sources.items[i].text,sources.items[i].n},source,target,&targets,tmx);
        if(x->visitor){if(!stream_flush(p,emitted,x->visitor,x->context,x->emitted,x->cancelled))goto done;}
        else if(!emitted)goto done;
    }
    okay=true;
done:
    compact_free(&sources);compact_free(&targets);return okay;
}
static bool xml_parse_core(parser *p,const unsigned char *bytes,size_t length,bool tmx) {
    if(!utf8((piece){(const char*)bytes,length})){
        vr_error_set(p->error,VR_ERROR_INVALID_ARGUMENT,"dictionary XML is not valid UTF-8");return false;
    }
    xml_state x={.p=p,.capacity=length};
    x.events=calloc(VR_XML_EVENTS_MAX,sizeof(*x.events));x.data=malloc(length+1U);
    char *scratch=malloc(length+VR_XML_EVENTS_MAX+1U);bool okay=false;
    x.reader=XML_ParserCreateNS("UTF-8",'\x1f');
    if(!x.events||!x.data||!scratch||!x.reader)goto done;
    XML_SetUserData(x.reader,&x);
    XML_SetElementHandler(x.reader,xml_start,xml_end);
    XML_SetCharacterDataHandler(x.reader,xml_characters);
    XML_SetCommentHandler(x.reader,xml_comment);
    XML_SetProcessingInstructionHandler(x.reader,xml_pi);
    XML_SetStartDoctypeDeclHandler(x.reader,xml_doctype);
    XML_SetExternalEntityRefHandler(x.reader,xml_external);
    if(!XML_SetParamEntityParsing(x.reader,XML_PARAM_ENTITY_PARSING_NEVER))goto done;
    if(XML_Parse(x.reader,(const char*)bytes,(int)length,XML_TRUE)!=XML_STATUS_OK){
        if(!x.failed)vr_error_set(p->error,VR_ERROR_INVALID_ARGUMENT,"malformed dictionary XML");
        goto done;
    }
    for(size_t i=0;i<x.count;++i)
        if(x.events[i].kind==(tmx?XML_CONCEPT_TMX:XML_CONCEPT_TBX)&&!xml_concept(&x,i,tmx,scratch))goto done;
    okay=true;
done:
    if(x.reader)XML_ParserFree(x.reader);
    free(x.events);free(x.data);free(scratch);return okay;
}


static piece path_filename(piece filename) {
    /* Rust Path on Linux: strip trailing separators and . components,
     * except parent '..' never supplies a file name. Backslash is literal. */
    while(filename.n){
        while(filename.n&&filename.s[filename.n-1]=='/')--filename.n;
        size_t start=filename.n;
        while(start&&filename.s[start-1]!='/')--start;
        piece part={filename.s+start,filename.n-start};
        if(equal(part,literal("."))){filename.n=start;continue;}
        if(equal(part,literal("..")))return literal("");
        return part;
    }
    return literal("");
}
static size_t path_dot(piece name) {
    for(size_t i=name.n;i>1;--i)if(name.s[i-1]=='.')return i-1;
    return SIZE_MAX;
}
static char *filename_clean(piece filename,bool slug_mode) {
    if(!slug_mode){
        size_t start=0;
        for(size_t i=0;i<filename.n;++i)if(filename.s[i]=='/'||filename.s[i]=='\\')start=i+1;
        filename.s+=start;filename.n-=start;
    }else filename=trim(filename);
    char *out=malloc(filename.n+1U);if(!out)return NULL;size_t n=0;
    for(int32_t at=0;at<(int32_t)filename.n;){
        UChar32 cp;U8_NEXT((const uint8_t*)filename.s,at,(int32_t)filename.n,cp);
        if(cp<0){free(out);return NULL;}
        if(cp>='A'&&cp<='Z'&&slug_mode)cp+='a'-'A';
        out[n++]=(cp>='A'&&cp<='Z')||(cp>='a'&&cp<='z')||(cp>='0'&&cp<='9')||
                   cp=='.'||cp=='_'||cp=='-'?(char)cp:'-';
    }
    size_t start=0;
    while(start<n&&(out[start]=='-'||out[start]=='.'||(slug_mode&&out[start]=='_')))++start;
    while(n>start&&(out[n-1]=='-'||out[n-1]=='.'||(slug_mode&&out[n-1]=='_')))--n;
    n-=start;
    size_t cap=slug_mode?96U:180U;if(n>cap)n=cap;
    memmove(out,out+start,n);out[n]=0;
    if(!slug_mode&&!n){free(out);out=strdup("dictionary.dat");}
    return out;
}
static char *ascii_lower(piece v) {
    char *s=malloc(v.n+1);if(!s)return NULL;
    for(size_t i=0;i<v.n;++i){unsigned char ch=(unsigned char)v.s[i];s[i]=(char)(ch>='A'&&ch<='Z'?ch+('a'-'A'):ch);}
    s[v.n]=0;return s;
}
static piece form_get(const vr_json_document *doc,const char *key) {
    return field_text(doc,vr_json_root_value(doc),key);
}
static piece form_first(const vr_json_document *doc,const char *key,bool preset,const char *fallback) {
    piece value=form_get(doc,key);return value.n?value:literal(preset?fallback:"");
}
static bool form_ascii_eq(piece value,const char *ascii){
    if(strlen(ascii)!=value.n)return false;
    for(size_t i=0;i<value.n;++i){unsigned char c=(unsigned char)value.s[i];if(c>='A'&&c<='Z')c=(unsigned char)(c+('a'-'A'));if(c!=(unsigned char)ascii[i])return false;}
    return true;
}
static bool form_bool(piece raw,bool fallback,bool *value,vr_error *error) {
    if(!raw.n){*value=fallback;return true;}
    static const char *const yes[]={"true","1","on","yes",NULL},*const no[]={"false","0","off","no",NULL};
    for(size_t i=0;yes[i];++i){
        if(form_ascii_eq(raw,yes[i])){*value=true;return true;}
        if(form_ascii_eq(raw,no[i])){*value=false;return true;}
    }
    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid boolean form field");return false;
}
static bool form_i64(piece raw,int64_t fallback,const char *name,int64_t *value,vr_error *error) {
    if(!raw.n){*value=fallback;return true;}
    size_t i=0;bool neg=raw.s[0]=='-';
    if(neg||raw.s[0]=='+')++i;
    uint64_t n=0,bound=(uint64_t)INT64_MAX+(neg?1U:0U);
    if(i==raw.n)goto bad;
    for(;i<raw.n;++i){
        unsigned char c=(unsigned char)raw.s[i];if(c<'0'||c>'9')goto bad;
        uint64_t d=(uint64_t)(c-'0');if(n>(bound-d)/10U)goto bad;n=n*10U+d;
    }
    *value=neg?(n==(uint64_t)INT64_MAX+1U?INT64_MIN:-(int64_t)n):(int64_t)n;return true;
bad:
    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"%s must be an integer",name);return false;
}
static bool form_fields_valid(const vr_json_document *doc,vr_error *error) {
    vr_json_value root=vr_json_root_value(doc);size_t n=vr_json_value_size(doc,root);
    if(!vr_json_value_is_object(doc,root)||n>128U){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid dictionary form fields or field count exceeds bound");return false;
    }
    for(size_t i=0;i<n;++i){
        const char *key,*v;size_t key_n,v_n;vr_json_value field_value;
        if(!vr_json_object_entry_at(doc,root,i,&key,&key_n,&field_value)||
           !vr_json_value_is_string(doc,field_value,&v,&v_n)||
           key_n>CORE_FORM_MAX||v_n>CORE_FORM_MAX||
           memchr(key,0,key_n)||memchr(v,0,v_n)||!utf8((piece){key,key_n})||!utf8((piece){v,v_n})){
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"dictionary form field must be bounded UTF-8 without NUL");return false;
        }
    }
    return true;
}
bool vr_dictionary_import_config_core(const char *fields,size_t fields_length,const char *filename,
                                     char **config_json,vr_error *error) {
    vr_error_clear(error);
    if(config_json)*config_json=NULL;
    if(!config_json||!fields||!filename||strlen(filename)>CORE_FORM_MAX||!utf8(literal(filename))){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid dictionary configuration arguments");return false;
    }
    vr_json_document *doc=NULL;
    if(!vr_json_parse(fields,fields_length,VR_DICTIONARY_CORE_FILE_MAX,&doc,error))return false;
    char *preset_slug=NULL,*name=NULL,*slug=NULL,*format=NULL,*parsed=NULL,*mode=NULL,*safe=NULL;
    parser p={.error=error};
    if(!form_fields_valid(doc,error))goto done;
    UErrorCode e=U_ZERO_ERROR;p.cm=ucasemap_open("",0,&e);
    p.doc=yyjson_mut_doc_new(NULL);p.array=p.doc?yyjson_mut_obj(p.doc):NULL;
    if(!p.cm||U_FAILURE(e)||!p.array)goto done;
    yyjson_mut_doc_set_root(p.doc,p.array);
    piece preset=form_get(doc,"dictionary_preset");bool use=preset.n!=0;
    if(use){
        preset_slug=filename_clean(preset,true);if(!preset_slug)goto done;
        if(strcmp(preset_slug,"ecdict")!=0){
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"unsupported dictionary_preset: %.*s",(int)preset.n,preset.s);goto done;
        }
    }
    piece file=path_filename(literal(filename));size_t dot=path_dot(file);
    piece stem=file.n?(piece){file.s,dot==SIZE_MAX?file.n:dot}:literal("Dictionary");
    piece raw_name=form_get(doc,"name");
    if(!raw_name.n)raw_name=use?literal("ECDICT"):stem;
    size_t name_n;name=collapse(raw_name,&name_n);if(!name)goto done;
    piece resolved_name=name_n?(piece){name,name_n}:literal("Dictionary");
    piece name_slug=form_first(doc,"slug",use,"ecdict");
    slug=filename_clean(name_slug.n?name_slug:resolved_name,true);if(!slug)goto done;
    char random_slug[sizeof("dictionary-000000000000")];
    if(!slug[0]){
        unsigned char bytes[6];if(!vr_crypto_random_bytes(bytes,sizeof(bytes)))goto done;
        static const char hex[]="0123456789abcdef";memcpy(random_slug,"dictionary-",11);
        for(size_t i=0;i<sizeof(bytes);++i){random_slug[11+i*2]=hex[bytes[i]>>4];random_slug[12+i*2]=hex[bytes[i]&15U];}
        random_slug[23]=0;
    }
    piece fmt=use?literal("ecdict"):form_get(doc,"format_name");
    size_t fmt_n;format=lower(p.cm,fmt.n?fmt:literal("auto"),&fmt_n);if(!format)goto done;
    parsed=strcmp(format,"auto")==0?ascii_lower(dot==SIZE_MAX?literal("csv"):(piece){file.s+dot+1,file.n-dot-1}):strdup(format);
    if(!parsed)goto done;
    if(!keys_has(literal(parsed),(const char*const[]){"csv","ecdict","tsv","tab","cedict","cc-cedict","jsonl","wiktextract","tmx","tbx",NULL})){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"unsupported dictionary format: %s",format);goto done;
    }
    piece raw_mode=form_get(doc,"import_mode");mode=ascii_lower(raw_mode.n?raw_mode:literal("upsert"));if(!mode)goto done;
    if(strcmp(mode,"upsert")!=0&&strcmp(mode,"replace")!=0){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"import_mode must be upsert or replace");goto done;
    }
    int64_t priority,max_entries;bool full,enabled;
    if(!form_i64(form_get(doc,"priority"),0,"priority",&priority,error))goto done;
    if(priority==0&&use)priority=80;
    if(!form_bool(form_get(doc,"full_import"),false,&full,error)||
       !form_i64(form_get(doc,"max_entries"),250000,"max_entries",&max_entries,error))goto done;
    if(use&&max_entries==250000)full=true;
    max_entries=full?0:max_entries==0?250000:max_entries<1?1:max_entries>1000000?1000000:max_entries;
    if(!form_bool(form_get(doc,"enabled"),true,&enabled,error))goto done;
    safe=filename_clean(literal(filename),false);if(!safe)goto done;
    piece target=form_first(doc,"target_lang",use,"zh");if(!target.n)target=literal("zh");
    if(!add_string(&p,p.array,"name",resolved_name)||!add_string(&p,p.array,"slug",literal(slug[0]?slug:random_slug))||
       !add_string(&p,p.array,"description",form_first(doc,"description",use,"Free English to Chinese dictionary database."))||
       !add_string(&p,p.array,"source_lang",form_first(doc,"source_lang",use,"en"))||!add_string(&p,p.array,"target_lang",target)||
       !add_string(&p,p.array,"format_name",literal(format))||!add_string(&p,p.array,"parsed_format",literal(parsed))||
       !add_string(&p,p.array,"license",form_first(doc,"license",use,"MIT"))||
       !add_string(&p,p.array,"license_url",form_first(doc,"license_url",use,"https://github.com/skywind3000/ECDICT/blob/master/LICENSE"))||
       !add_string(&p,p.array,"source_url",form_first(doc,"source_url",use,"https://github.com/skywind3000/ECDICT"))||
       !add_string(&p,p.array,"version",form_first(doc,"version",use,""))||!add_string(&p,p.array,"attribution",form_get(doc,"attribution"))||
       !add_string(&p,p.array,"domain",form_first(doc,"domain",use,""))||
       !yyjson_mut_obj_add_sint(p.doc,p.array,"priority",priority< -1000?-1000:priority>1000?1000:priority)||
       !yyjson_mut_obj_add_bool(p.doc,p.array,"enabled",enabled)||!add_string(&p,p.array,"mode",literal(mode))||
       !yyjson_mut_obj_add_sint(p.doc,p.array,"max_entries",max_entries)||!add_string(&p,p.array,"safe_filename",literal(safe)))goto done;
    *config_json=yyjson_mut_write(p.doc,0,NULL);
done:
    free(preset_slug);free(name);free(slug);free(format);free(parsed);free(mode);free(safe);
    vr_json_document_free(doc);yyjson_mut_doc_free(p.doc);if(p.cm)ucasemap_close(p.cm);
    if(*config_json)return true;
    if(error&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"dictionary config allocation failed");
    return false;
}


typedef struct {
    parser p;vr_db_transaction *tx;char source_id[37],batch_id[37];
    size_t parsed,upserted,skipped;int64_t max_entries;
    double deadline;bool failed,strict;const atomic_bool *cancelled,*stopping;
} persist_state;
static double monotonic_now(void) {
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return -1.;
    return (double)t.tv_sec+(double)t.tv_nsec/1000000000.;
}
static bool persist_time(persist_state *s){
    double now=monotonic_now();
    if((s->cancelled&&atomic_load(s->cancelled))||(s->stopping&&atomic_load(s->stopping))){
        vr_error_set(s->p.error,VR_ERROR_UNAVAILABLE,"dictionary import cancelled");return false;
    }
    if(now<0.||now>=s->deadline){
        vr_error_set(s->p.error,VR_ERROR_UNAVAILABLE,"dictionary import transaction exceeded time budget");return false;
    }
    return true;
}
static bool command(vr_db_transaction *tx,const char *sql,int count,const char *const *params,vr_error *error){
    vr_db_result *result=NULL;
    bool okay=vr_db_transaction_query(tx,sql,count,params,&result,error);
    vr_db_result_free(result);return okay;
}
static bool command_owned(persist_state *s,const char *sql,int count,const char *const *params,vr_error *error){
    if(!s->strict)return command(s->tx,sql,count,params,error);
    vr_db_result *r=NULL;unsigned long rows=0;
    bool ok=vr_db_transaction_query(s->tx,sql,count,params,&r,error)&&vr_db_result_affected_rows(r,&rows)&&rows==1UL;
    vr_db_result_free(r);
    if(!ok&&error&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_CONFLICT,"dictionary required row was not written");
    return ok;
}
static bool returning_id(vr_db_transaction *tx,const char *sql,int count,const char *const *params,char id[37],vr_error *error){
    vr_db_result *result=NULL;bool okay=false;
    if(vr_db_transaction_query(tx,sql,count,params,&result,error)){
        size_t n=0;const char *value=vr_db_result_rows(result)==1?vr_db_result_value(result,0,0,&n):NULL;
        if(value&&n==36){memcpy(id,value,n);id[n]=0;okay=true;}
        else vr_error_set(error,VR_ERROR_INTERNAL,"dictionary import missing durable identifier");
    }
    vr_db_result_free(result);return okay;
}
static char *text_param(piece text,vr_error *error){
    if(memchr(text.s,0,text.n)){
        vr_error_set(error,VR_ERROR_INTERNAL,"dictionary import contains NUL in PostgreSQL text");return NULL;
    }
    return strndup(text.s,text.n);
}
static bool compact_draft_array(const vr_json_document *doc,vr_json_value value,compact_list *list){
    if(!vr_json_value_is_array(doc,value))return false;
    (void)vr_json_array_visit(doc,value,split_visit,list);return !list->failed;
}
static char *compact_to_json(const compact_list *list){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    if(!doc)return NULL;
    yyjson_mut_val *arr=yyjson_mut_arr(doc);char *result=NULL;
    if(!arr)goto done;
    yyjson_mut_doc_set_root(doc,arr);
    for(size_t i=0;i<list->count;++i){
        yyjson_mut_val *v=yyjson_mut_strncpy(doc,list->items[i].text,list->items[i].n);
        if(!v||!yyjson_mut_arr_append(arr,v))goto done;
    }
    result=yyjson_mut_write(doc,0,NULL);
done:
    yyjson_mut_doc_free(doc);return result;
}
static char *compact_join(const compact_list *list,vr_error *error){
    size_t n=0;
    for(size_t i=0;i<list->count;++i){
        if(memchr(list->items[i].text,0,list->items[i].n)){
            vr_error_set(error,VR_ERROR_INTERNAL,"dictionary import contains NUL in PostgreSQL translation_text");return NULL;
        }
        n+=list->items[i].n+(i?3U:0U);
    }
    char *out=malloc(n+1U);if(!out)return NULL;
    size_t pos=0;
    for(size_t i=0;i<list->count;++i){
        if(i){memcpy(out+pos," | ",3);pos+=3;}
        memcpy(out+pos,list->items[i].text,list->items[i].n);pos+=list->items[i].n;
    }
    out[pos]=0;return out;
}
static bool persist_draft(const vr_json_document *doc,vr_json_value row,size_t index,void *ctx){
    (void)index;persist_state *s=ctx;vr_error *error=s->p.error;bool okay=false;
    ++s->parsed;
    if(!persist_time(s))goto fail;
    if(s->max_entries>0&&(int64_t)s->parsed>s->max_entries){++s->skipped;return true;}
    compact_list tr={.cm=s->p.cm,.limit=24U},tags={.cm=s->p.cm,.limit=24U},aliases={.cm=s->p.cm,.limit=24U};
    char *param[14]={0},*lc=NULL;
    piece term=field_text(doc,row,"term");size_t lowered_n=0,norm_n=0,length=0;
    if(!compact_draft_array(doc,field(doc,row,"translations"),&tr))goto done;
    lc=lower(s->p.cm,term,&lowered_n);if(!lc)goto done;
    for(size_t i=0;i<lowered_n;++i)
        if(lc[i]=='_'||lc[i]=='-'||lc[i]==':'||lc[i]=='/'||lc[i]=='|')lc[i]=' ';
    param[3]=collapse((piece){lc,lowered_n},&norm_n);if(!param[3])goto done;
    if(!term.n||!norm_n||!tr.count){++s->skipped;okay=true;goto done;}
    param[0]=text_param(field_text(doc,row,"source_lang"),error);
    param[1]=text_param(nonempty(field_text(doc,row,"target_lang"),literal("zh")),error);
    param[2]=text_param(term,error);
    if(memchr(param[3],0,norm_n)){
        vr_error_set(error,VR_ERROR_INTERNAL,"dictionary import contains NUL in normalized term");goto done;
    }
    param[4]=compact_to_json(&tr);
    param[5]=compact_join(&tr,error);
    param[6]=text_param(field_text(doc,row,"pos"),error);
    param[7]=text_param(field_text(doc,row,"definition"),error);
    param[8]=text_param(field_text(doc,row,"domain"),error);
    if(!compact_draft_array(doc,field(doc,row,"tags"),&tags)||!compact_draft_array(doc,field(doc,row,"aliases"),&aliases))goto done;
    param[9]=compact_to_json(&tags);param[10]=compact_to_json(&aliases);
    /* Existing ten parsers emit examples=[], so no external examples may
     * enter this internal path; enforce the original <=12 integrator bound. */
    vr_json_value examples=field(doc,row,"examples");
    if(!vr_json_value_is_array(doc,examples)||vr_json_value_size(doc,examples)>12U)goto done;
    if(!vr_json_value_write(doc,examples,CORE_OUTPUT_MAX,&param[11],&length,error)||
       !vr_json_value_write(doc,field(doc,row,"metadata"),CORE_OUTPUT_MAX,&param[12],&length,error))goto done;
    double q;
    if(!vr_json_value_number(doc,field(doc,row,"quality"),&q)||q<0.||q>1.)goto done;
    if(!vr_json_value_write(doc,field(doc,row,"quality"),64U,&param[13],&length,error))goto done;
    const char *values[16]={s->source_id,s->batch_id};
    for(size_t i=0;i<14;++i){if(!param[i])goto done;values[i+2]=param[i];}
    okay=command_owned(s,
        "INSERT INTO translation_dictionary_entries "
        "(id,source_id,batch_id,source_lang,target_lang,term,normalized_term,translations,translation_text,pos,definition,domain,tags,aliases,examples,metadata,quality,enabled,updated_at) "
        "VALUES(gen_random_uuid(),$1::uuid,$2::uuid,$3,$4,$5,$6,$7::jsonb,$8,$9,$10,$11,$12::jsonb,$13::jsonb,$14::jsonb,$15::jsonb,$16::double precision,TRUE,now()) "
        "ON CONFLICT(source_id,source_lang,target_lang,normalized_term,domain) DO UPDATE SET "
        "term=EXCLUDED.term,batch_id=EXCLUDED.batch_id,translations=EXCLUDED.translations,translation_text=EXCLUDED.translation_text,"
        "pos=EXCLUDED.pos,definition=EXCLUDED.definition,tags=EXCLUDED.tags,aliases=EXCLUDED.aliases,examples=EXCLUDED.examples,"
        "metadata=EXCLUDED.metadata,quality=EXCLUDED.quality,enabled=TRUE,updated_at=now()",16,values,error);
    if(okay)++s->upserted;
done:
    free(lc);for(size_t i=0;i<14;++i)free(param[i]);
    compact_free(&tr);compact_free(&tags);compact_free(&aliases);
    if(okay)return true;
fail:
    if(error&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"dictionary import row preparation failed");
    s->failed=true;return false;
}
static const char *cfg_text(const vr_json_document *cfg,const char *key){
    const char *value;size_t length;
    if(!vr_json_object_string(cfg,key,&value,&length)||memchr(value,0,length))return NULL;
    return value;
}

static bool stream_identity(const struct stat *a,const struct stat *b);
typedef struct {persist_state *state;int fd;const struct stat *identity;} archive_guard;
static bool archive_unchanged(archive_guard *guard,vr_error *error){
    struct stat current;
    if(fstat(guard->fd,&current)!=0||!stream_identity(guard->identity,&current)){
        vr_error_set(error,VR_ERROR_CONFLICT,"dictionary archive changed after receipt");return false;
    }
    return true;
}
static bool archive_hash_guard(void *context,vr_error *error){
    archive_guard *guard=context;
    return persist_time(guard->state)&&archive_unchanged(guard,error);
}
static bool receipt_sha_valid(const char *hash){
    if(!hash||strlen(hash)!=64U)return false;
    for(size_t i=0;i<64U;++i)
        if(!((hash[i]>='0'&&hash[i]<='9')||(hash[i]>='a'&&hash[i]<='f')))return false;
    return true;
}
static bool persist_stream_visit(const char *json,size_t length,void *context,vr_error *error){
    persist_state *s=context;
    if(!persist_time(s))return false;
    vr_json_document *doc=NULL;
    if(!vr_json_parse(json,length,CORE_OUTPUT_MAX,&doc,error))return false;
    bool okay=vr_json_root_is_object(doc)&&persist_draft(doc,vr_json_root_value(doc),0,s);
    vr_json_document_free(doc);
    if(!okay&&error&&error->code==VR_ERROR_NONE)
        vr_error_set(error,VR_ERROR_INTERNAL,"invalid dictionary streamed draft");
    return okay;
}

/* B194: independent private root and exact DB identity. The owner type
 * is opaque; no registration or issuer exists. A numeric flag alone
 * cannot read a path/DB or allow an archive operation. */
struct vr_dictionary_import_owner {
    vr_db_pool *db;pthread_mutex_t *lane;pid_t pid,tid;
    int root_fd;dev_t root_dev,mnt_dev,net_dev;ino_t root_ino,mnt_ino,net_ino;
    uint64_t mount;char root[701],system_id[32],marker[65];
    bool exclusive_root,exclusive_db,private_mount,no_routes,single_mount_tree;
};
static bool dictionary_owner_authority(void){return false;}
static const vr_dictionary_import_owner *dictionary_registered_owner=NULL;
static bool dictionary_mount(int fd,uint64_t expected){
    struct statx st={0};
    return fd>=0&&statx(fd,"",AT_EMPTY_PATH|AT_SYMLINK_NOFOLLOW,STATX_MNT_ID,&st)==0&&
        (st.stx_mask&STATX_MNT_ID)&&st.stx_mnt_id==expected;
}
static bool dictionary_ns(const vr_dictionary_import_owner *o){
    struct stat m,n,pm,pn;
    return stat("/proc/self/ns/mnt",&m)==0&&stat("/proc/self/ns/net",&n)==0&&
        stat("/proc/1/ns/mnt",&pm)==0&&stat("/proc/1/ns/net",&pn)==0&&
        m.st_dev==o->mnt_dev&&m.st_ino==o->mnt_ino&&n.st_dev==o->net_dev&&n.st_ino==o->net_ino&&
        (m.st_dev!=pm.st_dev||m.st_ino!=pm.st_ino)&&(n.st_dev!=pn.st_dev||n.st_ino!=pn.st_ino);
}
static int dictionary_open(int fd,const char *key,uint64_t flags,bool same_mount){
    struct open_how h={.flags=flags|O_CLOEXEC,.resolve=RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS};
    if(same_mount)h.resolve|=RESOLVE_NO_XDEV;
    return (int)syscall(SYS_openat2,fd,key,&h,sizeof(h));
}
static bool dictionary_owner_current(const vr_dictionary_import_owner *o,vr_db_pool *db,pthread_mutex_t *lane){
    if(!dictionary_owner_authority()||!o||o!=dictionary_registered_owner||!db||!lane||
       o->db!=db||o->lane!=lane||o->root_fd<3||o->pid!=getpid()||o->tid!=(pid_t)syscall(SYS_gettid)||
       !o->exclusive_root||!o->exclusive_db||!o->private_mount||!o->no_routes||!o->single_mount_tree||
       !memchr(o->root,0,sizeof(o->root))||o->root[0]!='/'||!vr_storage_key_valid(o->root+1,strlen(o->root+1))||
       !memchr(o->system_id,0,sizeof(o->system_id))||!o->system_id[0]||
       !memchr(o->marker,0,sizeof(o->marker))||!o->marker[0]||!dictionary_ns(o))return false;
    for(const char *p=o->system_id;*p;p++)if(*p<'0'||*p>'9')return false;
    const char *configured=getenv("SUBTITLE_DICTIONARY_DATA_DIR");
    if(!configured||strcmp(configured,o->root))return false; /* relative/default path held */
    struct stat a,b;int slash=open("/",O_PATH|O_DIRECTORY|O_CLOEXEC);
    if(slash<0)return false;
    int named=dictionary_open(slash,o->root+1,O_PATH|O_DIRECTORY,false);close(slash);
    bool ok=named>=0&&fstat(named,&a)==0&&fstat(o->root_fd,&b)==0&&
        S_ISDIR(a.st_mode)&&S_ISDIR(b.st_mode)&&a.st_uid==geteuid()&&b.st_uid==a.st_uid&&
        (a.st_mode&0777)==0700&&a.st_mode==b.st_mode&&a.st_dev==o->root_dev&&a.st_ino==o->root_ino&&
        a.st_dev==b.st_dev&&a.st_ino==b.st_ino&&dictionary_mount(named,o->mount)&&dictionary_mount(o->root_fd,o->mount);
    if(named>=0)close(named);return ok;
}
static bool dictionary_db_identity(const vr_dictionary_import_owner *o,vr_db_transaction *tx,vr_error *e){
    if(!o||!tx||!dictionary_owner_current(o,o->db,o->lane))return false;
    vr_db_result *r=NULL;const char *p[]={o->system_id,o->marker};
    bool ok=vr_db_transaction_query(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
      " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
      " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b194.synthetic.dictionary' AND value_json=to_jsonb($2::text))",2,p,&r,e);
    const char *v=ok&&vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
/* Preflight the exact generated ancestor chain before the existing
 * no-replace writer opens anything. Missing suffix is safe only under
 * independently proved exclusive same-mount owner, never caller path. */
static bool dictionary_target(const vr_dictionary_import_owner *o,const char *path){
    if(!o||!path||!dictionary_owner_current(o,o->db,o->lane))return false;
    size_t n=strlen(o->root);
    if(strncmp(path,o->root,n)||strncmp(path+n,"/imports/",9U)||!vr_storage_key_valid(path+n+1,strlen(path+n+1)))return false;
    const char *relative=path+n+1,*slash=relative;
    while((slash=strchr(slash,'/'))!=NULL){
        size_t count=(size_t)(slash-relative);char ancestor[1025];
        if(!count||count>=sizeof(ancestor))return false;
        memcpy(ancestor,relative,count);ancestor[count]=0;
        int fd=dictionary_open(o->root_fd,ancestor,O_PATH|O_DIRECTORY,true);
        if(fd<0)return errno==ENOENT&&dictionary_owner_current(o,o->db,o->lane);
        bool ok=dictionary_mount(fd,o->mount);close(fd);if(!ok)return false;
        ++slash;
    }
    return dictionary_owner_current(o,o->db,o->lane);
}
static bool dictionary_archive_current(const vr_dictionary_import_owner *o,const vr_dictionary_stream_receipt *r){
    if(!o||!r||r->fd<0||!r->archive_path||!dictionary_owner_current(o,o->db,o->lane))return false;
    size_t n=strlen(o->root);const char *path=r->archive_path;
    if(strncmp(path,o->root,n)||strncmp(path+n,"/imports/",9U)||!vr_storage_key_valid(path+n+1,strlen(path+n+1)))return false;
    int fd=dictionary_open(o->root_fd,path+n+1,O_RDONLY|O_NOFOLLOW|O_NONBLOCK,true);
    struct stat a,b;
    bool ok=fd>=0&&fstat(fd,&a)==0&&fstat(r->fd,&b)==0&&S_ISREG(a.st_mode)&&S_ISREG(b.st_mode)&&
        a.st_nlink==1&&b.st_nlink==1&&a.st_uid==geteuid()&&a.st_uid==b.st_uid&&a.st_gid==b.st_gid&&a.st_mode==b.st_mode&&
        a.st_size>=0&&(uint64_t)a.st_size==r->size&&stream_identity(&a,&b)&&dictionary_mount(fd,o->mount)&&dictionary_mount(r->fd,o->mount);
    if(fd>=0)close(fd);return ok;
}
static bool persist_impl(vr_db_pool *db,pthread_mutex_t *lane,const atomic_bool *cancelled,const char *fields,size_t fields_length,
                      const char *filename,const char *trusted_archive_path,const unsigned char *bytes,size_t length,
                      int archive_fd,uint64_t expected_size,const char *expected_sha,char **response,vr_error *error,
                      const vr_dictionary_import_owner *owner,const vr_dictionary_stream_receipt *receipt,
                      const atomic_bool *stopping,int64_t owner_deadline,vr_dictionary_owned_evidence *effects){
    vr_error_clear(error);
    if(owner&&(!effects||!receipt||!response||*response||!dictionary_owner_current(owner,db,lane)||
       !dictionary_archive_current(owner,receipt)))return false;
    bool streaming=archive_fd>=0;
    if(response)*response=NULL;
    if(!db||!response||!trusted_archive_path||!trusted_archive_path[0]||
       strlen(trusted_archive_path)>CORE_FORM_MAX||!utf8(literal(trusted_archive_path))||(!streaming&&!bytes)||
       (streaming&&!receipt_sha_valid(expected_sha))){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid internal dictionary import arguments");return false;
    }
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){
        vr_error_set(error,VR_ERROR_CONFLICT,"V1 dictionary writes disabled");return false;
    }
    char *config=NULL,*drafts=NULL,*payload=NULL;vr_json_document *cfg=NULL,*draft_doc=NULL;
    vr_db_result *result=NULL;persist_state s={.p={.error=error}};
    s.cancelled=cancelled;s.stopping=stopping;s.strict=owner!=NULL;
    bool okay=false,enabled=false,locked=false;int64_t priority=0;char priority_buf[32],size_buf[32],hash[65];
    char parsed[32],upserted[32],skipped[32],max_entries[32];unsigned char digest[32];
    struct stat archive_identity;
    archive_guard guard={.state=&s,.fd=archive_fd,.identity=&archive_identity};
    if(!vr_dictionary_import_config_core(fields,fields_length,filename,&config,error)||
       !vr_json_parse(config,strlen(config),CORE_OUTPUT_MAX,&cfg,error))goto done;
    const char *const cfg_keys[]={"name","slug","description","source_lang","target_lang","format_name","license",
       "license_url","source_url","version","attribution","domain"};
    const char *source_params[15];
    for(size_t i=0;i<12U;++i){source_params[i]=cfg_text(cfg,cfg_keys[i]);if(!source_params[i])goto done;}
    const char *format=cfg_text(cfg,"parsed_format"),*mode=cfg_text(cfg,"mode");
    if(!format||!mode||!vr_json_object_i64(cfg,"max_entries",&s.max_entries)||
       !vr_json_object_i64(cfg,"priority",&priority)||!vr_json_object_bool(cfg,"enabled",&enabled))goto done;
    /* The caller must already have durably archived these exact bytes at
     * the internally chosen path. This function never opens, deletes,
     * renames, or archives a path and never repairs uncertain COMMIT. */
    bool delimited_stream=streaming&&keys_has(literal(format),(const char*const[]){"csv","ecdict","tsv","tab",NULL});
    bool xml_stream=streaming&&keys_has(literal(format),(const char*const[]){"tmx","tbx",NULL});
    if(streaming){
        if(!xml_stream&&!delimited_stream&&!keys_has(literal(format),(const char*const[]){"cedict","cc-cedict","jsonl","wiktextract",NULL})){
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"unsupported dictionary streaming format");goto done;
        }
        if(fstat(archive_fd,&archive_identity)!=0||!S_ISREG(archive_identity.st_mode)||archive_identity.st_size<0){
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"dictionary stream requires regular archive fd");goto done;
        }
        /* Original XML parser has a stricter 64MiB bound than raw upload.
         * Reject oversized XML before hashing/transaction; caller retains archive. */
        if(xml_stream){
            if((uint64_t)archive_identity.st_size!=expected_size){
                vr_error_set(error,VR_ERROR_CONFLICT,"dictionary archive size does not match receipt");goto done;
            }
            if(expected_size>VR_DICTIONARY_STREAM_XML_MAX){
                vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"XML dictionary exceeds 64 MiB safe parsing limit");goto done;
            }
        }
        if(expected_size>VR_DICTIONARY_STREAM_FILE_MAX||(uint64_t)archive_identity.st_size>VR_DICTIONARY_STREAM_FILE_MAX){
            vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary upload exceeds 512 MiB");goto done;
        }
        if((uint64_t)archive_identity.st_size!=expected_size){
            vr_error_set(error,VR_ERROR_CONFLICT,"dictionary archive size does not match receipt");goto done;
        }
        double start=monotonic_now();if(start<0.)goto done;s.deadline=start+30.;
        if(owner&&(double)owner_deadline/1000.<s.deadline)s.deadline=(double)owner_deadline/1000.;
        uint64_t actual=0;
        if(!vr_storage_fd_sha256_controlled(archive_fd,hash,&actual,archive_hash_guard,&guard,error)||
           !archive_hash_guard(&guard,error))goto done;
        if(actual!=expected_size||strcmp(hash,expected_sha)!=0){
            vr_error_set(error,VR_ERROR_CONFLICT,"dictionary archive hash does not match receipt");goto done;
        }
        length=(size_t)actual;
    }else{
        if(!vr_dictionary_import_parse_core(format,bytes,length,source_params[3],source_params[4],source_params[11],&drafts,error)||
           !vr_json_parse(drafts,strlen(drafts),CORE_OUTPUT_MAX,&draft_doc,error)||
           !vr_json_value_is_array(draft_doc,vr_json_root_value(draft_doc)))goto done;
        if(!vr_crypto_sha256(bytes,length,digest))goto done;
        static const char hex[]="0123456789abcdef";
        for(size_t i=0;i<32;++i){hash[i*2]=hex[digest[i]>>4];hash[i*2+1]=hex[digest[i]&15U];}hash[64]=0;
    }
    (void)snprintf(priority_buf,sizeof(priority_buf),"%lld",(long long)priority);
    (void)snprintf(size_buf,sizeof(size_buf),"%zu",length);
    source_params[12]=priority_buf;source_params[13]=enabled?"true":"false";source_params[14]=hash;
    UErrorCode e=U_ZERO_ERROR;s.p.cm=ucasemap_open("",0,&e);if(!s.p.cm||U_FAILURE(e))goto done;
    double now=monotonic_now();if(now<0.)goto done;
    if(!streaming)s.deadline=now+30.;
    if(lane){
        double wait_until=now+3.;
        for(;;){
            if(!persist_time(&s))goto done;
            int rc=pthread_mutex_trylock(lane);
            if(rc==0){locked=true;break;}
            if(rc!=EBUSY||monotonic_now()>=wait_until){
                vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary import database lane busy");goto done;
            }
            const struct timespec pause={.tv_nsec=10000000L};(void)nanosleep(&pause,NULL);
        }
    }
    if(!persist_time(&s)||(streaming&&!archive_unchanged(&guard,error))||!vr_db_transaction_begin(db,&s.tx,error)||
       !command(s.tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,error)||!persist_time(&s)||
       (owner&&(!dictionary_db_identity(owner,s.tx,error)||!dictionary_archive_current(owner,receipt))))goto done;
    if(!returning_id(s.tx,
       "INSERT INTO translation_dictionary_sources "
       "(id,name,slug,description,source_lang,target_lang,format,license,license_url,source_url,version,attribution,domain,priority,enabled,metadata,updated_at) "
       "VALUES(gen_random_uuid(),$1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13::integer,$14::boolean,jsonb_build_object('last_import_sha256',$15::text),now()) "
       "ON CONFLICT(slug) DO UPDATE SET name=EXCLUDED.name,description=EXCLUDED.description,source_lang=EXCLUDED.source_lang,"
       "target_lang=EXCLUDED.target_lang,format=EXCLUDED.format,license=EXCLUDED.license,license_url=EXCLUDED.license_url,"
       "source_url=EXCLUDED.source_url,version=EXCLUDED.version,attribution=EXCLUDED.attribution,domain=EXCLUDED.domain,"
       "priority=EXCLUDED.priority,enabled=EXCLUDED.enabled,metadata=EXCLUDED.metadata,updated_at=now() RETURNING id::text",
       15,source_params,s.source_id,error))goto done;
    if(!returning_id(s.tx,
       "INSERT INTO translation_dictionary_import_batches "
       "(id,source_id,status,filename,archive_path,file_sha256,file_size_bytes,format,import_mode,requested_by,started_at,updated_at) "
       "VALUES(gen_random_uuid(),$1::uuid,'running',$2,$3,$4,$5::bigint,$6,$7,'manual',now(),now()) RETURNING id::text",
       7,(const char*const[]){s.source_id,filename,trusted_archive_path,hash,size_buf,source_params[5],mode},s.batch_id,error))goto done;
    if(strcmp(mode,"replace")==0){
        if(!command(s.tx,"DELETE FROM translation_dictionary_entries WHERE source_id=$1::uuid",
                                           1,(const char*const[]){s.source_id},error))goto done;
        if(owner){
            if(!vr_db_transaction_query(s.tx,"SELECT NOT EXISTS(SELECT 1 FROM translation_dictionary_entries WHERE source_id=$1::uuid)",
                1,(const char*const[]){s.source_id},&result,error))goto done;
            const char *v=vr_db_result_rows(result)==1U?vr_db_result_value(result,0,0,NULL):NULL;
            if(!v||strcmp(v,"t"))goto done;
            vr_db_result_free(result);result=NULL;
        }
    }
    if(streaming){
        uint64_t emitted=0;
        bool received=xml_stream?
            vr_dictionary_import_stream_xml_fd(archive_fd,format,source_params[3],source_params[4],source_params[11],
                                               persist_stream_visit,&s,cancelled,&emitted,error):delimited_stream?
            vr_dictionary_import_stream_delimited_fd(archive_fd,format,source_params[3],source_params[4],source_params[11],
                                                    persist_stream_visit,&s,cancelled,&emitted,error):
            vr_dictionary_import_stream_lines_fd(archive_fd,format,source_params[3],source_params[4],source_params[11],
                                               persist_stream_visit,&s,cancelled,&emitted,error);
        if(!received||!archive_unchanged(&guard,error))goto done;
        if(emitted!=(uint64_t)s.parsed){
            vr_error_set(error,VR_ERROR_INTERNAL,"dictionary streamed receipt count mismatch");goto done;
        }
    }else (void)vr_json_array_visit(draft_doc,vr_json_root_value(draft_doc),persist_draft,&s);
    if(s.failed||!persist_time(&s))goto done;
    if(!command_owned(&s,"UPDATE translation_dictionary_sources SET entry_count=(SELECT LEAST(COUNT(*),2147483647)::integer FROM translation_dictionary_entries WHERE source_id=$1::uuid),updated_at=now() WHERE id=$1::uuid",
                1,(const char*const[]){s.source_id},error))goto done;
    (void)snprintf(parsed,sizeof(parsed),"%zu",s.parsed);(void)snprintf(upserted,sizeof(upserted),"%zu",s.upserted);
    (void)snprintf(skipped,sizeof(skipped),"%zu",s.skipped);(void)snprintf(max_entries,sizeof(max_entries),"%lld",(long long)s.max_entries);
    if(!vr_db_transaction_query(s.tx,
        "UPDATE translation_dictionary_import_batches SET status='succeeded',"
        "stats=jsonb_build_object('parsed',$2::bigint,'upserted',$3::bigint,'skipped',$4::bigint,'max_entries',$5::bigint,'full_import',$5::bigint=0),"
        "error='',finished_at=now(),updated_at=now() WHERE id=$1::uuid "
        "RETURNING (stats||jsonb_build_object('source_id',source_id,'batch_id',id,'status',status,'sha256',file_sha256))::text",
        5,(const char*const[]){s.batch_id,parsed,upserted,skipped,max_entries},&result,error))goto done;
    size_t n=0;const char *json=vr_db_result_rows(result)==1?vr_db_result_value(result,0,0,&n):NULL;
    if(!json||!(payload=strndup(json,n))||!persist_time(&s)||(streaming&&!archive_unchanged(&guard,error)))goto done;
    if(owner){
        vr_db_result_free(result);result=NULL;
        /* Exact scoped final physical source/batch receipt before commit.
         * Repeated identical terms can legitimately upsert the same row;
         * enforce each affected write and final count, not unique=upserts. */
        if(!vr_db_transaction_query(s.tx,"SELECT (b.stats||jsonb_build_object('source_id',b.source_id,'batch_id',b.id,'status',b.status,'sha256',b.file_sha256))::text"
           " FROM translation_dictionary_import_batches b JOIN translation_dictionary_sources d ON d.id=b.source_id"
           " WHERE b.id=$1::uuid AND b.source_id=$2::uuid AND b.status='succeeded'"
           " AND b.filename=$3 AND b.archive_path=$4 AND b.file_sha256=$5 AND b.file_size_bytes=$6::bigint"
           " AND b.format=$7 AND b.import_mode=$8 AND b.requested_by='manual' AND b.error='' AND b.finished_at IS NOT NULL"
           " AND b.stats=jsonb_build_object('parsed',$9::bigint,'upserted',$10::bigint,'skipped',$11::bigint,'max_entries',$12::bigint,'full_import',$12::bigint=0)"
           " AND d.slug=$13 AND d.metadata=jsonb_build_object('last_import_sha256',$5::text)"
           " AND d.entry_count=(SELECT LEAST(COUNT(*),2147483647)::integer FROM translation_dictionary_entries WHERE source_id=d.id)",
           13,(const char*const[]){s.batch_id,s.source_id,filename,trusted_archive_path,hash,size_buf,source_params[5],mode,
                                 parsed,upserted,skipped,max_entries,source_params[1]},&result,error))goto done;
        const char *actual=vr_db_result_rows(result)==1U?vr_db_result_value(result,0,0,NULL):NULL;
        if(!actual||strcmp(actual,payload)||!dictionary_archive_current(owner,receipt)||
           !dictionary_db_identity(owner,s.tx,error)||!persist_time(&s))goto done;
    }
    okay=vr_db_transaction_commit(s.tx,error);s.tx=NULL;
    if(effects){effects->commit_confirmed=okay;if(!okay)effects->uncertain=true;}
    if(okay){*response=payload;payload=NULL;}
done:
    if(s.tx){vr_db_transaction_rollback(s.tx);if(effects)effects->uncertain=true;}
    if(locked){int unlock=pthread_mutex_unlock(lane);if(effects&&unlock!=0){effects->uncertain=true;okay=false;}}
    vr_db_result_free(result);free(config);free(drafts);free(payload);
    vr_json_document_free(cfg);vr_json_document_free(draft_doc);if(s.p.cm)ucasemap_close(s.p.cm);
    if(!okay&&error&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"dictionary import persistence failed");
    return okay;
}

bool vr_dictionary_import_persist_core(vr_db_pool *db,const char *fields,size_t fields_length,
                      const char *filename,const char *trusted_archive_path,const unsigned char *bytes,size_t length,
                      char **response,vr_error *error){
    return persist_impl(db,NULL,NULL,fields,fields_length,filename,trusted_archive_path,bytes,length,-1,0,NULL,response,error,NULL,NULL,NULL,0,NULL);
}
bool vr_dictionary_import_persist_stream_fd(vr_db_pool *db,pthread_mutex_t *lane,const atomic_bool *cancelled,
                      const char *fields,size_t fields_length,const char *filename,const char *trusted_archive_path,
                      int archive_fd,uint64_t expected_size,const char *expected_sha,char **response,vr_error *error){
    return persist_impl(db,lane,cancelled,fields,fields_length,filename,trusted_archive_path,NULL,0,
                        archive_fd,expected_size,expected_sha,response,error,NULL,NULL,NULL,0,NULL);
}

#define MP_FIELD_MAX 8192U
#define MP_FIELDS_MAX 128U
#define MP_HEADERS_MAX 8192U
static bool mp_token(unsigned char c){
    return c&&((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
        strchr("!#$%&'*+-.^\x60|~",(int)c)!=NULL);
}
static void mp_space(piece *p){
    while(p->n&&(p->s[0]==' '||p->s[0]=='\t')){++p->s;--p->n;}
}
static bool mp_take(piece *p,char c){
    if(!p->n||p->s[0]!=c)return false;
    ++p->s;--p->n;return true;
}
static piece mp_next_token(piece *p){
    size_t n=0;while(n<p->n&&mp_token((unsigned char)p->s[n]))++n;
    piece v={p->s,n};p->s+=n;p->n-=n;return v;
}
/* Shared bounded parameter tokenizer for MIME and Content-Disposition.
 * Disposition quoted filenames preserve literal backslashes except escaped
 * quotes, matching browser Windows-path uploads and Rust's quoted form.
 * MIME boundary parameter uses the MIME restricted ASCII grammar. */
static bool mp_parameter(piece *p,piece *name,char *value,size_t cap,size_t *n,bool mime){
    if(!mp_take(p,';'))return false;
    if(mime){while(p->n&&p->s[0]==' '){++p->s;--p->n;}}
    else mp_space(p);
    *name=mp_next_token(p);if(!name->n)return false;
    if(!mime)mp_space(p);
    if(!mp_take(p,'='))return false;
    if(!mime)mp_space(p);
    *n=0;
    if(mp_take(p,'"')){
        bool closed=false;
        while(p->n){
            unsigned char ch=(unsigned char)p->s[0];++p->s;--p->n;
            if(ch=='"'){closed=true;break;}
            if(ch=='\\'&&!mime&&p->n&&p->s[0]=='"'){ch='"';++p->s;--p->n;}
            if(ch<32U||ch==127U||(mime&&ch>=127U)||*n+1U>=cap)return false;
            value[(*n)++]=(char)ch;
        }
        if(!closed)return false;
        if(mime){while(p->n&&p->s[0]==' '){++p->s;--p->n;}}
        else mp_space(p);
    }else{
        piece bare=mp_next_token(p);
        if(bare.n>=cap||(mime&&!bare.n&&p->n))return false;
        memcpy(value,bare.s,bare.n);*n=bare.n;
        if(!mime)mp_space(p);
    }
    value[*n]=0;
    return !p->n||p->s[0]==';';
}
bool vr_dictionary_import_boundary(const char *media,char boundary[71]){
    if(!media||!boundary)return false;
    boundary[0]=0;
    piece p=literal(media);
    if(p.n<19U||!form_ascii_eq((piece){p.s,19U},"multipart/form-data"))return false;
    p.s+=19U;p.n-=19U;bool seen=false;
    while(p.n){
        if(p.n==1&&p.s[0]==';')break;
        char value[4096];size_t n;piece name;
        if(!mp_parameter(&p,&name,value,sizeof(value),&n,true))return false;
        if(form_ascii_eq(name,"boundary")){
            if(seen||!n||n>70U||value[n-1]==' ')return false;
            for(size_t i=0;i<n;++i){
                unsigned char c=(unsigned char)value[i];
                if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
                     strchr("'()+_,-./:=? ",(int)c)))return false;
            }
            memcpy(boundary,value,n+1U);seen=true;
        }
    }
    return seen;
}
typedef struct {
    piece file;char *filename,*fields;
} multipart_upload;
static void multipart_free(multipart_upload *u){free(u->filename);free(u->fields);}
static bool mp_disposition(piece line,char name[MP_FIELD_MAX+1],char filename[MP_FIELD_MAX+1],bool *filename_present,bool strict){
    if(strict&&memchr(line.s,92,line.n))return false;
    mp_space(&line);piece kind=mp_next_token(&line);
    if(!form_ascii_eq(kind,"form-data"))return false;
    mp_space(&line);bool named=false;
    *filename_present=false;name[0]=0;filename[0]=0;
    while(line.n){
        char value[MP_FIELD_MAX+1];size_t n;piece key;
        bool valid=mp_parameter(&line,&key,value,sizeof(value),&n,false)&&utf8((piece){value,n});
        /* Locked multer searches for a name substring before interpreting
         * the parameters. A filename before the actual name can otherwise
         * contain its own name-like text. Strict canonical field name first. */
        if(valid&&strict&&!named&&!equal(key,literal("name")))valid=false;
        if(valid){
            if((strict?equal(key,literal("name")):form_ascii_eq(key,"name"))&&!named){memcpy(name,value,n+1U);named=true;}
            else if((strict?equal(key,literal("filename")):form_ascii_eq(key,"filename"))&&!*filename_present){memcpy(filename,value,n+1U);*filename_present=true;}
            else if(strict)valid=false;
        }
        if(strict)vr_crypto_clear(value,sizeof(value));
        if(!valid)return false;
    }
    return !strict||(named&&name[0]);
}
static bool mp_headers(piece h,char name[MP_FIELD_MAX+1],char filename[MP_FIELD_MAX+1],bool *filename_present,bool strict){
    bool disposition=false,media=false;
    while(h.n){
        const char *e=memmem(h.s,h.n,"\r\n",2U);
        size_t n=e?(size_t)(e-h.s):h.n;
        piece line={h.s,n};
        for(size_t i=0;i<n;++i){
            unsigned char c=(unsigned char)line.s[i];
            if((c<32U&&c!='\t')||c==127U||(strict&&(c<32U||c>=127U)))return false;
        }
        piece key=mp_next_token(&line);
        if(!key.n||!mp_take(&line,':'))return false;
        if(form_ascii_eq(key,"content-disposition")){
            if(disposition||!mp_disposition(line,name,filename,filename_present,strict))return false;
            disposition=true;
        }else if(strict){
            if(media||!form_ascii_eq(key,"content-type"))return false;
            mp_space(&line);
            while(line.n&&line.s[line.n-1U]==' ')--line.n;
            if(!form_ascii_eq(line,"application/json")&&!form_ascii_eq(line,"text/plain"))return false;
            media=true;
        }
        h.s+=n+(e?2U:0U);h.n-=n+(e?2U:0U);
    }
    return disposition;
}
int vr_multipart_model_file_header(const char *headers,size_t length,const char **detail){
    char name[MP_FIELD_MAX+1U],filename[MP_FIELD_MAX+1U];
    bool present;
    if(!mp_headers((piece){headers,length},name,filename,&present,false)){
        *detail="invalid input: malformed model multipart";return 400;
    }
    if(strcmp(name,"file")){
        *detail="invalid input: multipart field must be file";return 400;
    }
    size_t n=strlen(filename);
    if(!present||n<4U||!form_ascii_eq((piece){filename+n-4U,4U},".zip")){
        *detail="invalid input: only .zip is supported";return 400;
    }
    return 200;
}

static int multipart_parse(const char *boundary,const char *body,size_t length,multipart_upload *upload,vr_error *error){
    if(!boundary||!body||strlen(boundary)>70U||!boundary[0]||length>VR_DICTIONARY_MULTIPART_MAX){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"malformed dictionary multipart upload");return 400;
    }
    char marker[75];size_t b=strlen(boundary),m=b+4U;
    memcpy(marker,"\r\n--",4);memcpy(marker+4,boundary,b);
    piece remain={body,length};
    size_t field_count=0;bool file=false;int status=400;
    yyjson_mut_doc *fields=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=fields?yyjson_mut_obj(fields):NULL;
    if(!obj){status=500;goto done;}
    yyjson_mut_doc_set_root(fields,obj);
    if(remain.n<b+2U||memcmp(remain.s,marker+2,b+2U)!=0)goto done;
    remain.s+=b+2U;remain.n-=b+2U;
    for(;;){
        if(remain.n>=2U&&memcmp(remain.s,"--",2U)==0){
            remain.s+=2U;remain.n-=2U;
            /* Canonical browser closing boundary only. Do not silently ignore
             * arbitrary epilogue or bytes after malformed closing markers. */
            if(remain.n&&!(remain.n==2U&&memcmp(remain.s,"\r\n",2U)==0))goto done;
            if(!file){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"dictionary upload file is required");goto done;}
            upload->fields=yyjson_mut_write(fields,0,NULL);
            status=upload->fields?200:500;goto done;
        }
        if(remain.n<2U||memcmp(remain.s,"\r\n",2U)!=0)goto done;
        remain.s+=2U;remain.n-=2U;
        size_t scan=remain.n<MP_HEADERS_MAX+4U?remain.n:MP_HEADERS_MAX+4U;
        const char *headers=memmem(remain.s,scan,"\r\n\r\n",4U);
        if(!headers){if(remain.n>MP_HEADERS_MAX)status=413;goto done;}
        size_t header_n=(size_t)(headers-remain.s);
        char name[MP_FIELD_MAX+1],filename[MP_FIELD_MAX+1];bool filename_present;
        if(!mp_headers((piece){remain.s,header_n},name,filename,&filename_present,false))goto done;
        remain.s=headers+4;remain.n-=header_n+4U;
        const char *delimiter=memmem(remain.s,remain.n,marker,m);
        if(!delimiter)goto done;
        piece data={remain.s,(size_t)(delimiter-remain.s)};
        remain.s=delimiter+m;remain.n-=data.n+m;
        if(strcmp(name,"file")==0){
            if(file){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"only one dictionary file may be uploaded");goto done;}
            if(data.n>VR_DICTIONARY_CORE_FILE_MAX){
                vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary upload exceeds bounded 2 MiB file limit");status=413;goto done;
            }
            upload->filename=strdup(filename_present?filename:"dictionary.dat");
            if(!upload->filename){status=500;goto done;}
            upload->file=data;file=true;
        }else{
            if(data.n>MP_FIELD_MAX){
                vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary form field exceeds 8 KiB");status=413;goto done;
            }
            if(++field_count>MP_FIELDS_MAX){
                vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary upload exceeds field count budget");status=413;goto done;
            }
            if(!utf8(data)){
                vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"dictionary form field must be UTF-8");goto done;
            }
            yyjson_mut_val *k=yyjson_mut_strcpy(fields,name),*v=yyjson_mut_strncpy(fields,data.s,data.n);
            if(!k||!v||!yyjson_mut_obj_add(obj,k,v)){status=500;goto done;}
        }
    }
done:
    yyjson_mut_doc_free(fields);
    if(status!=200&&error&&error->code==VR_ERROR_NONE)
        vr_error_set(error,status==413?VR_ERROR_UNAVAILABLE:status==400?VR_ERROR_INVALID_ARGUMENT:VR_ERROR_OUT_OF_MEMORY,
                     status==413?"dictionary multipart headers exceed 8 KiB":status==400?"malformed dictionary multipart upload":"dictionary multipart allocation failed");
    return status;
}

static int multipart_visit(const char *boundary,const char *body,size_t length,size_t max_body,
                              const atomic_bool *cancelled,vr_multipart_field_visitor visit,void *context,bool strict){
    if(!boundary||!body||!visit||!boundary[0]||strlen(boundary)>70U||length>max_body)return 400;
    char marker[75];size_t b=strlen(boundary),m=b+4U;
    memcpy(marker,"\r\n--",4);memcpy(marker+4,boundary,b);
    piece remain={body,length};
    if(remain.n<b+2U||memcmp(remain.s,marker+2,b+2U))return 400;
    remain.s+=b+2U;remain.n-=b+2U;
    for(;;){
        if(cancelled&&atomic_load(cancelled))return 503;
        if(remain.n>=2U&&!memcmp(remain.s,"--",2U)){
            remain.s+=2U;remain.n-=2U;
            return !remain.n||(remain.n==2U&&!memcmp(remain.s,"\r\n",2U))?200:400;
        }
        if(remain.n<2U||memcmp(remain.s,"\r\n",2U))return 400;
        remain.s+=2U;remain.n-=2U;
        size_t scan=remain.n<MP_HEADERS_MAX+4U?remain.n:MP_HEADERS_MAX+4U;
        const char *headers=memmem(remain.s,scan,"\r\n\r\n",4U);
        if(!headers)return remain.n>MP_HEADERS_MAX?413:400;
        size_t header_n=(size_t)(headers-remain.s);
        char name[MP_FIELD_MAX+1],filename[MP_FIELD_MAX+1];bool filename_present;
        if(!mp_headers((piece){remain.s,header_n},name,filename,&filename_present,strict)){
            if(strict){vr_crypto_clear(name,sizeof(name));vr_crypto_clear(filename,sizeof(filename));}
            return 400;
        }
        remain.s=headers+4;remain.n-=header_n+4U;
        const char *at=remain.s,*end=remain.s+remain.n,*delimiter=NULL;
        while(at<end){
            if(cancelled&&atomic_load(cancelled)){
                if(strict){vr_crypto_clear(name,sizeof(name));vr_crypto_clear(filename,sizeof(filename));}
                return 503;
            }
            const char *candidate=memmem(at,(size_t)(end-at),marker,m);
            if(!candidate)break;
            const char *after=candidate+m;
            if((size_t)(end-after)>=2U&&(!memcmp(after,"--",2U)||!memcmp(after,"\r\n",2U))){
                delimiter=candidate;break;
            }
            /* multer terminates at its first marker even when following
             * boundary syntax is malformed. Never skip that first marker
             * and reinterpret later bytes for the strict owned role. */
            if(strict){
                vr_crypto_clear(name,sizeof(name));vr_crypto_clear(filename,sizeof(filename));
                return 400; /* strict caller holds this unqualified framing */
            }
            at=candidate+1U;
        }
        if(!delimiter){
            if(strict){vr_crypto_clear(name,sizeof(name));vr_crypto_clear(filename,sizeof(filename));}
            return 400;
        }
        size_t n=(size_t)(delimiter-remain.s);
        int status=visit(context,name,filename,filename_present,remain.s,n);
        if(strict){vr_crypto_clear(name,sizeof(name));vr_crypto_clear(filename,sizeof(filename));}
        if(status!=200)return status;
        remain.s=delimiter+m;remain.n-=n+m;
    }
}

int vr_multipart_visit_fields(const char *boundary,const char *body,size_t length,size_t max_body,
        const atomic_bool *cancelled,vr_multipart_field_visitor visit,void *context){
    return multipart_visit(boundary,body,length,max_body,cancelled,visit,context,false);
}
int vr_multipart_visit_fields_strict(const char *boundary,const char *body,size_t length,size_t max_body,
        const atomic_bool *cancelled,vr_multipart_field_visitor visit,void *context){
    return multipart_visit(boundary,body,length,max_body,cancelled,visit,context,true);
}
bool vr_multipart_boundary_strict(const char *media,size_t length,char boundary[71]){
    if(!media||!boundary)return false;
    boundary[0]=0;
    piece p={media,length};
    if(p.n<19U||!form_ascii_eq((piece){p.s,19U},"multipart/form-data"))return false;
    p.s+=19U;p.n-=19U;
    char value[71];size_t n;piece name;
    bool valid=mp_parameter(&p,&name,value,sizeof(value),&n,true)&&!p.n&&equal(name,literal("boundary"))&&
        n&&n<=70U&&value[n-1U]!=' ';
    for(size_t i=0;valid&&i<n;++i){
        unsigned char c=(unsigned char)value[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
             strchr("'()+_,-./:=? ",(int)c)))valid=false;
    }
    if(valid)memcpy(boundary,value,n+1U);
    vr_crypto_clear(value,sizeof(value));return valid;
}

static bool archive_key(const char *configured,const char *filename,char key[1025],char path[1026],const char **anchor,vr_error *error){
    const char *root=configured?configured:"data/dictionaries";
    if(strlen(root)>700U||!utf8(literal(root))){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"dictionary archive root exceeds bound");return false;
    }
    bool absolute=root[0]=='/';*anchor=absolute?"/":".";
    size_t used=0;piece remaining=literal(root);
    while(remaining.n){
        while(remaining.n&&remaining.s[0]=='/'){++remaining.s;--remaining.n;}
        size_t n=0;while(n<remaining.n&&remaining.s[n]!='/')++n;
        piece component={remaining.s,n};remaining.s+=n;remaining.n-=n;
        if(!component.n||equal(component,literal(".")))continue;
        if(equal(component,literal(".."))){vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"unsafe dictionary archive root");return false;}
        if(used)key[used++]='/';
        memcpy(key+used,component.s,n);used+=n;
    }
    if(used)key[used++]='/';
    char *safe=filename_clean(literal(filename),false);if(!safe)return false;
    time_t now=time(NULL);struct tm utc;char date[32];unsigned char bytes[6];
    if(now==(time_t)-1||!gmtime_r(&now,&utc)||!strftime(date,sizeof(date),"%Y%m%d-%H%M%S",&utc)||
        !vr_crypto_random_bytes(bytes,sizeof(bytes))){free(safe);return false;}
    char random[13];static const char digits[]="0123456789abcdef";
    for(size_t i=0;i<sizeof(bytes);++i){random[i*2]=digits[bytes[i]>>4];random[i*2+1]=digits[bytes[i]&15U];}
    random[12]=0;
    int n=snprintf(key+used,1025U-used,"imports/%s/%s/%s",date,random,safe);free(safe);
    if(n<0||(size_t)n>=1025U-used||!vr_storage_key_valid(key,strlen(key))){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"unsafe dictionary archive key");return false;
    }
    n=snprintf(path,1026U,"%s%s",absolute?"/":"",key);
    return n>0&&(size_t)n<1026U;
}
static int import_detail(int status,const vr_error *error,char **response){
    if(status==200)return 200;
    const char *prefix=status==400?"invalid input: ":status==409?"conflict: ":status==413?"payload too large: ":"";
    const char *message=status==500?"internal server error":error&&error->message[0]?error->message:"dictionary import unavailable";
    char detail[512];(void)snprintf(detail,sizeof(detail),"%s%s",prefix,message);
    if(!utf8(literal(detail)))strcpy(detail,"invalid dictionary import");
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
    if(obj&&yyjson_mut_obj_add_strcpy(doc,obj,"detail",detail)){
        yyjson_mut_doc_set_root(doc,obj);*response=yyjson_mut_write(doc,0,NULL);
    }
    yyjson_mut_doc_free(doc);return status;
}

/* Dormant incremental receive. This is a synchronous worker-side parser,
 * never called on the HTTP reactor. Canonical browser multipart framing
 * matches the existing strict bounded adapter; no preamble/extra epilogue. */
typedef enum {MP_STREAM_INITIAL,MP_STREAM_SUFFIX,MP_STREAM_HEADERS,MP_STREAM_DATA,MP_STREAM_FINAL,MP_STREAM_BAD} mp_stream_phase;
struct vr_dictionary_upload_stream {
    mp_stream_phase phase;
    const atomic_bool *cancelled;
    char *root,*filename;
    char archive_path[1026];
    unsigned char delimiter[74],pending[74];
    size_t delimiter_n,prefix[74],pending_n,initial_at;
    unsigned char suffix_first;size_t suffix_n,final_n;
    char headers[MP_HEADERS_MAX+4U];size_t headers_n;
    char field_name[MP_FIELD_MAX+1U],field[MP_FIELD_MAX];size_t field_n,field_count;
    bool file_part,file_seen,file_complete,in_part,cleanup_uncertain;
    const vr_dictionary_import_owner *owned_root;
    char sink[64U*1024U];size_t sink_n;
    uint64_t body_bytes,file_bytes;
    yyjson_mut_doc *fields;yyjson_mut_val *obj;
    vr_storage_new_stream *writer;
    EVP_MD_CTX *digest;
    int status;vr_error failure;
};
static bool mp_stream_cancelled(const vr_dictionary_upload_stream *s){
    return s->cancelled&&atomic_load(s->cancelled);
}
static int mp_stream_fail(vr_dictionary_upload_stream *s,int status,vr_error *error,const char *message){
    if(message)vr_error_set(&s->failure,status==413?VR_ERROR_UNAVAILABLE:status==400?VR_ERROR_INVALID_ARGUMENT:
                            status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",message);
    else if(error&&error->code!=VR_ERROR_NONE)s->failure=*error;
    else vr_error_set(&s->failure,VR_ERROR_INTERNAL,"dictionary multipart stream failed");
    s->phase=MP_STREAM_BAD;s->status=status;
    vr_error cleanup;
    if(!vr_storage_new_stream_abort(&s->writer,&cleanup)){
        s->failure=cleanup;s->status=500;s->cleanup_uncertain=true;
    }
    if(error)*error=s->failure;
    return s->status;
}
bool vr_dictionary_upload_stream_abort(vr_dictionary_upload_stream **stream,vr_error *error){
    vr_error_clear(error);if(!stream||!*stream)return true;
    vr_dictionary_upload_stream *s=*stream;*stream=NULL;
    bool okay=vr_storage_new_stream_abort(&s->writer,error);
    EVP_MD_CTX_free(s->digest);yyjson_mut_doc_free(s->fields);
    free(s->root);free(s->filename);free(s);return okay;
}
void vr_dictionary_stream_receipt_free(vr_dictionary_stream_receipt *receipt){
    if(!receipt)return;
    if(receipt->fd>=0)(void)close(receipt->fd);
    free(receipt->filename);free(receipt->fields_json);free(receipt->archive_path);free(receipt);
}
int vr_dictionary_upload_stream_begin(const char *media,const char *configured_root,const atomic_bool *cancelled,
                                       vr_dictionary_upload_stream **stream,vr_error *error){
    vr_error_clear(error);if(!stream)return 500;*stream=NULL;
    char boundary[71];
    if(!vr_dictionary_import_boundary(media,boundary)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"Invalid boundary for multipart/form-data request");return 400;
    }
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){
        vr_error_set(error,VR_ERROR_CONFLICT,"V1 dictionary writes disabled");return 409;
    }
    if(cancelled&&atomic_load(cancelled)){
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary upload cancelled");return 503;
    }
    const char *root=configured_root?configured_root:"data/dictionaries";
    if(strlen(root)>700U||!utf8(literal(root))){
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"dictionary archive root exceeds bound");return 500;
    }
    vr_dictionary_upload_stream *s=calloc(1,sizeof(*s));
    if(!s)goto oom;
    s->root=strdup(root);s->fields=yyjson_mut_doc_new(NULL);s->obj=s->fields?yyjson_mut_obj(s->fields):NULL;
    if(!s->root||!s->obj){(void)vr_dictionary_upload_stream_abort(&s,NULL);goto oom;}
    yyjson_mut_doc_set_root(s->fields,s->obj);
    s->phase=MP_STREAM_INITIAL;s->cancelled=cancelled;
    size_t n=strlen(boundary);s->delimiter_n=n+4U;
    memcpy(s->delimiter,"\r\n--",4U);memcpy(s->delimiter+4U,boundary,n);
    for(size_t i=1,matched=0;i<s->delimiter_n;++i){
        while(matched&&s->delimiter[i]!=s->delimiter[matched])matched=s->prefix[matched-1U];
        if(s->delimiter[i]==s->delimiter[matched])++matched;
        s->prefix[i]=matched;
    }
    *stream=s;return 200;
oom:
    vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"dictionary multipart stream allocation failed");return 500;
}
static int mp_stream_flush(vr_dictionary_upload_stream *s,vr_error *error){
    if(mp_stream_cancelled(s))return mp_stream_fail(s,503,error,"dictionary upload cancelled");
    if(s->sink_n){
        if(!vr_storage_new_stream_write(s->writer,s->sink,s->sink_n,error))return mp_stream_fail(s,500,error,NULL);
        if(EVP_DigestUpdate(s->digest,s->sink,s->sink_n)!=1)return mp_stream_fail(s,500,error,"dictionary upload hash failed");
        s->sink_n=0;
    }
    return 200;
}
static int mp_stream_emit(vr_dictionary_upload_stream *s,const unsigned char *data,size_t n,vr_error *error){
    if(s->file_part){
        if((uint64_t)n>VR_DICTIONARY_STREAM_FILE_MAX-s->file_bytes)
            return mp_stream_fail(s,413,error,"dictionary upload exceeds 512 MiB");
        s->file_bytes+=(uint64_t)n;
        for(size_t at=0;at<n;){
            size_t take=n-at,room=sizeof(s->sink)-s->sink_n;if(take>room)take=room;
            memcpy(s->sink+s->sink_n,data+at,take);s->sink_n+=take;at+=take;
            if(s->sink_n==sizeof(s->sink)){
                int status=mp_stream_flush(s,error);if(status!=200)return status;
            }
        }
    }else{
        if(n>MP_FIELD_MAX-s->field_n)return mp_stream_fail(s,413,error,"dictionary form field exceeds 8 KiB");
        memcpy(s->field+s->field_n,data,n);s->field_n+=n;
    }
    return 200;
}
static int mp_stream_headers(vr_dictionary_upload_stream *s,vr_error *error){
    char filename[MP_FIELD_MAX+1U];bool has_filename=false;
    if(!mp_headers((piece){s->headers,s->headers_n-4U},s->field_name,filename,&has_filename,false))
        return mp_stream_fail(s,400,error,"malformed dictionary multipart upload");
    s->file_part=strcmp(s->field_name,"file")==0;s->field_n=0;
    if(s->file_part){
        if(s->file_seen)return mp_stream_fail(s,400,error,"only one dictionary file may be uploaded");
        s->file_seen=true;s->filename=strdup(has_filename?filename:"dictionary.dat");
        if(!s->filename)return mp_stream_fail(s,500,error,"dictionary multipart stream allocation failed");
        char key[1025];const char *anchor=NULL;
        if(!archive_key(s->root,s->filename,key,s->archive_path,&anchor,error))return mp_stream_fail(s,500,error,NULL);
        const char *writer_key=key;
        if(s->owned_root){
            if(!dictionary_target(s->owned_root,s->archive_path))
                return mp_stream_fail(s,500,error,"dictionary archive target not qualified");
            anchor=s->owned_root->root;writer_key=s->archive_path+strlen(anchor)+1U;
        }
        if(!vr_storage_new_stream_begin(anchor,writer_key,&s->writer,error))return mp_stream_fail(s,500,error,NULL);
        s->digest=EVP_MD_CTX_new();
        if(!s->digest||EVP_DigestInit_ex(s->digest,EVP_sha256(),NULL)!=1)
            return mp_stream_fail(s,500,error,"dictionary upload hash failed");
    }else if(++s->field_count>MP_FIELDS_MAX)
        return mp_stream_fail(s,413,error,"dictionary upload exceeds field count budget");
    s->in_part=true;s->phase=MP_STREAM_DATA;s->pending_n=0;return 200;
}
static int mp_stream_end_part(vr_dictionary_upload_stream *s,vr_error *error){
    if(!s->in_part)return 200;
    if(s->file_part){
        int status=mp_stream_flush(s,error);if(status!=200)return status;
        s->file_complete=true;
    }else{
        if(!utf8((piece){s->field,s->field_n}))
            return mp_stream_fail(s,400,error,"dictionary form field must be UTF-8");
        yyjson_mut_val *k=yyjson_mut_strcpy(s->fields,s->field_name),
                       *v=yyjson_mut_strncpy(s->fields,s->field,s->field_n);
        if(!k||!v||!yyjson_mut_obj_add(s->obj,k,v))
            return mp_stream_fail(s,500,error,"dictionary multipart stream allocation failed");
    }
    s->in_part=false;return 200;
}
/* Existing upload KMP prefix logic, but writes are batched and multi-part
 * field values stay bounded. No complete delimiter may enter file payload. */
static int mp_stream_data_byte(vr_dictionary_upload_stream *s,unsigned char byte,vr_error *error){
    while(s->pending_n&&byte!=s->delimiter[s->pending_n]){
        size_t fallback=s->prefix[s->pending_n-1U],emit=s->pending_n-fallback;
        int status=mp_stream_emit(s,s->pending,emit,error);if(status!=200)return status;
        if(fallback)memmove(s->pending,s->pending+emit,fallback);
        s->pending_n=fallback;
    }
    if(byte==s->delimiter[s->pending_n]){
        s->pending[s->pending_n++]=byte;
        if(s->pending_n==s->delimiter_n){s->pending_n=0;s->phase=MP_STREAM_SUFFIX;s->suffix_n=0;}
        return 200;
    }
    return mp_stream_emit(s,&byte,1U,error);
}
int vr_dictionary_upload_stream_feed(vr_dictionary_upload_stream *s,const void *data,size_t length,vr_error *error){
    vr_error_clear(error);
    if(!s){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid dictionary upload stream");return 400;}
    if(s->phase==MP_STREAM_BAD){if(error)*error=s->failure;return s->status;}
    if(!data&&length)return mp_stream_fail(s,400,error,"malformed dictionary multipart upload");
    if(mp_stream_cancelled(s))return mp_stream_fail(s,503,error,"dictionary upload cancelled");
    if((uint64_t)length>VR_DICTIONARY_STREAM_MULTIPART_MAX-s->body_bytes)
        return mp_stream_fail(s,413,error,"dictionary multipart upload exceeds 513 MiB");
    s->body_bytes+=(uint64_t)length;
    const unsigned char *b=data;
    for(size_t i=0;i<length;){
        if((i%16384U)==0U&&mp_stream_cancelled(s))return mp_stream_fail(s,503,error,"dictionary upload cancelled");
        /* Fast path copies entire spans that cannot start a delimiter. */
        if(s->phase==MP_STREAM_DATA&&!s->pending_n&&b[i]!=s->delimiter[0]){
            size_t scan=length-i;if(scan>sizeof(s->sink))scan=sizeof(s->sink);
            const unsigned char *start=memchr(b+i,s->delimiter[0],scan);
            size_t n=start?(size_t)(start-(b+i)):scan;
            int status=mp_stream_emit(s,b+i,n,error);if(status!=200)return status;
            i+=n;continue;
        }
        unsigned char ch=b[i++];
        switch(s->phase){
            case MP_STREAM_INITIAL:
                if(ch!=s->delimiter[s->initial_at+2U])
                    return mp_stream_fail(s,400,error,"malformed dictionary multipart upload");
                if(++s->initial_at==s->delimiter_n-2U){s->phase=MP_STREAM_SUFFIX;s->suffix_n=0;}
                break;
            case MP_STREAM_SUFFIX:
                if(!s->suffix_n){s->suffix_first=ch;s->suffix_n=1U;break;}
                else{
                    bool more=s->suffix_first=='\r'&&ch=='\n',final=s->suffix_first=='-'&&ch=='-';
                    if(!more&&!final)return mp_stream_fail(s,400,error,"malformed dictionary multipart upload");
                    int status=mp_stream_end_part(s,error);if(status!=200)return status;
                    s->phase=final?MP_STREAM_FINAL:MP_STREAM_HEADERS;
                    s->headers_n=0U;s->final_n=0U;
                }
                break;
            case MP_STREAM_HEADERS:
                if(s->headers_n==sizeof(s->headers))
                    return mp_stream_fail(s,413,error,"dictionary multipart headers exceed 8 KiB");
                s->headers[s->headers_n++]=(char)ch;
                if(s->headers_n>=4U&&memcmp(s->headers+s->headers_n-4U,"\r\n\r\n",4U)==0){
                    int status=mp_stream_headers(s,error);if(status!=200)return status;
                }
                break;
            case MP_STREAM_DATA:{
                int status=mp_stream_data_byte(s,ch,error);if(status!=200)return status;break;
            }
            case MP_STREAM_FINAL:
                if(s->final_n>=2U||ch!=(s->final_n==0U?'\r':'\n'))
                    return mp_stream_fail(s,400,error,"malformed dictionary multipart upload");
                ++s->final_n;break;
            case MP_STREAM_BAD:
                if(error)*error=s->failure;
                return s->status;
        }
    }
    return 200;
}
int vr_dictionary_upload_stream_finish(vr_dictionary_upload_stream **stream,vr_dictionary_stream_receipt **receipt,vr_error *error){
    vr_error_clear(error);if(receipt)*receipt=NULL;
    if(!stream||!*stream||!receipt){
        (void)vr_dictionary_upload_stream_abort(stream,NULL);
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid dictionary upload stream finish");return 400;
    }
    vr_dictionary_upload_stream *s=*stream;int status=500;
    vr_dictionary_stream_receipt *out=NULL;vr_storage_new_file *file=NULL;
    if(s->phase==MP_STREAM_BAD){if(error)*error=s->failure;status=s->status;goto done;}
    if(mp_stream_cancelled(s)){status=mp_stream_fail(s,503,error,"dictionary upload cancelled");goto done;}
    if(s->phase!=MP_STREAM_FINAL||s->final_n==1U){status=mp_stream_fail(s,400,error,"malformed dictionary multipart upload");goto done;}
    if(!s->file_complete){status=mp_stream_fail(s,400,error,"dictionary upload file is required");goto done;}
    out=calloc(1,sizeof(*out));if(!out)goto oom;out->fd=-1;
    out->filename=strdup(s->filename);out->archive_path=strdup(s->archive_path);
    out->fields_json=yyjson_mut_write(s->fields,0,NULL);out->size=s->file_bytes;
    if(!out->filename||!out->archive_path||!out->fields_json)goto oom;
    unsigned char digest[EVP_MAX_MD_SIZE];unsigned int n=0;
    if(EVP_DigestFinal_ex(s->digest,digest,&n)!=1||n!=32U){
        status=mp_stream_fail(s,500,error,"dictionary upload hash failed");goto done;
    }
    static const char hex[]="0123456789abcdef";
    for(size_t i=0;i<32;++i){out->sha256[i*2U]=hex[digest[i]>>4];out->sha256[i*2U+1U]=hex[digest[i]&15U];}
    out->sha256[64]=0;
    if(mp_stream_cancelled(s)){status=mp_stream_fail(s,503,error,"dictionary upload cancelled");goto done;}
    if(!vr_storage_new_stream_publish(&s->writer,&file,&out->fd,error)){status=500;goto done;}
    struct stat info;
    if(fstat(out->fd,&info)!=0||!S_ISREG(info.st_mode)||info.st_size<0||(uint64_t)info.st_size!=out->size){
        vr_error_set(error,VR_ERROR_INTERNAL,"dictionary archive size mismatch");goto done;
    }
    /* Receive is now complete: no rollback handle after success, even if
     * caller later rejects config/parser/SQL or closes the receipt fd. */
    if(!vr_storage_new_file_finish(file,true,error)){file=NULL;goto done;}
    file=NULL;
    *receipt=out;out=NULL;status=200;goto done;
oom:
    vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"dictionary multipart stream allocation failed");
done:
    if(file)(void)vr_storage_new_file_finish(file,false,NULL);
    vr_dictionary_stream_receipt_free(out);
    vr_error cleanup;
    if(!vr_dictionary_upload_stream_abort(stream,&cleanup)&&status!=200){
        if(error)*error=cleanup;
        status=500;
    }
    return status;
}

/* B194: no duplicate multipart decoder or archive writer. The scope
 * retains the exact generated archive path even when legacy storage
 * helpers consumed their failure handles; no blind retry/deletion then.
 * Supervisor issuance, descriptor-only writer and recovery are held. */
struct vr_dictionary_owned_stream {
    const vr_dictionary_import_owner *owner;vr_db_pool *db;pthread_mutex_t *lane;
    vr_dictionary_upload_stream *stream;vr_dictionary_stream_receipt *receipt;
    const atomic_bool *cancel,*stopping;int64_t deadline;bool terminal;
    char planned_archive[1026];vr_dictionary_owned_evidence effects;
};
static bool dictionary_owned_live(vr_dictionary_owned_stream *s){
    double now=monotonic_now();
    return s&&s->cancel&&s->stopping&&!atomic_load(s->cancel)&&!atomic_load(s->stopping)&&
        now>=0.&&now<(double)s->deadline/1000.;
}
static bool dictionary_owned_current(vr_dictionary_owned_stream *s){
    return s&&dictionary_owner_current(s->owner,s->db,s->lane);
}
static void dictionary_plan(vr_dictionary_owned_stream *s){
    if(s->stream&&s->stream->archive_path[0])memcpy(s->planned_archive,s->stream->archive_path,sizeof(s->planned_archive));
}
int vr_dictionary_owned_begin(const vr_dictionary_import_owner *owner,vr_db_pool *db,pthread_mutex_t *lane,
    const char *media,int64_t deadline,const atomic_bool *cancel,const atomic_bool *stopping,
    vr_dictionary_owned_stream **out,vr_error *error){
    if(!out||*out||!dictionary_owner_authority())return 501;
#if !defined(VR_WITH_QUALIFIED_DICTIONARY_IMPORT) || VR_WITH_QUALIFIED_DICTIONARY_IMPORT != 1
    (void)owner;(void)db;(void)lane;(void)media;(void)deadline;(void)cancel;(void)stopping;(void)error;return 501;
#else
    if(!error||!media||!dictionary_owner_current(owner,db,lane))return 501;
    vr_dictionary_owned_stream *s=calloc(1,sizeof(*s));if(!s)return 500;
    s->owner=owner;s->db=db;s->lane=lane;s->cancel=cancel;s->stopping=stopping;s->deadline=deadline;
    if(!dictionary_owned_live(s)){free(s);return 503;}
    int status=vr_dictionary_upload_stream_begin(media,owner->root,cancel,&s->stream,error);
    if(status!=200||!s->stream){if(s->stream){s->effects.uncertain=true;*out=s;return 501;}free(s);return status==200?500:status;}
    s->stream->owned_root=owner;*out=s;return 100;
#endif
}
int vr_dictionary_owned_feed(vr_dictionary_owned_stream *s,const void *data,size_t n,vr_error *error){
    if(!dictionary_owner_authority()||!s||s->terminal||s->effects.uncertain||!s->stream||!error)return 501;
    if(!dictionary_owned_current(s)){s->effects.uncertain=true;return 501;}
    if(!dictionary_owned_live(s))return 503; /* owner must abort exact scope */
    if(!data||!n||n>256U*1024U)return 400;
    int status=vr_dictionary_upload_stream_feed(s->stream,data,n,error);dictionary_plan(s);
    /* Underlying create/publish error may consume a failed handle.
     * Any failed receive after a generated path requires reconciliation;
     * cannot claim that a directory or temp file was removed. */
    if(status!=200&&(s->planned_archive[0]||s->stream->cleanup_uncertain))s->effects.uncertain=true;
    if(!dictionary_owned_current(s))s->effects.uncertain=true;
    return s->effects.uncertain?501:status==200?100:status;
}
int vr_dictionary_owned_finish(vr_dictionary_owned_stream *s,char **response,vr_error *error){
    if(!dictionary_owner_authority()||!s||s->terminal||s->effects.uncertain||!s->stream||
       !response||*response||!error)return 501;
    if(!dictionary_owned_current(s)){s->effects.uncertain=true;return 501;}
    if(!dictionary_owned_live(s))return 503;
    dictionary_plan(s);s->terminal=true; /* single permitted completion */
    int status=vr_dictionary_upload_stream_finish(&s->stream,&s->receipt,error);
    if(status!=200||!s->receipt){
        s->effects.uncertain=s->planned_archive[0]||s->stream||s->receipt||status==200;
        return s->effects.uncertain?501:status;
    }
    s->effects.archive_confirmed=true; /* durable receive even before config */
    if(!dictionary_owned_current(s)||!dictionary_archive_current(s->owner,s->receipt)){
        s->effects.uncertain=true;return 501;
    }
    if(!dictionary_owned_live(s))return 503;
    vr_dictionary_stream_receipt *r=s->receipt;
    bool ok=persist_impl(s->db,s->lane,s->cancel,r->fields_json,strlen(r->fields_json),r->filename,r->archive_path,
        NULL,0,r->fd,r->size,r->sha256,response,error,s->owner,r,s->stopping,s->deadline,&s->effects);
    if(!dictionary_owned_current(s)||!dictionary_archive_current(s->owner,r))s->effects.uncertain=true;
    if(s->effects.uncertain||!dictionary_owned_live(s)){free(*response);*response=NULL;return s->effects.uncertain?501:503;}
    if(ok&&s->effects.commit_confirmed&&*response)return 200;
    free(*response);*response=NULL;
    return error->code==VR_ERROR_INVALID_ARGUMENT?400:error->code==VR_ERROR_CONFLICT?409:error->code==VR_ERROR_UNAVAILABLE?503:500;
}
vr_dictionary_owned_evidence vr_dictionary_owned_state(const vr_dictionary_owned_stream *s){
    return s?s->effects:(vr_dictionary_owned_evidence){0};
}
bool vr_dictionary_owned_abort(vr_dictionary_owned_stream **owned,vr_error *error){
    if(!dictionary_owner_authority()||!owned||!*owned)return false;
    vr_dictionary_owned_stream *s=*owned;
    if(s->terminal||s->effects.uncertain||s->effects.archive_confirmed)return false;
    if(!dictionary_owned_current(s)){s->effects.uncertain=true;return false;}
    dictionary_plan(s);
    if(!vr_dictionary_upload_stream_abort(&s->stream,error)||!dictionary_owned_current(s)){
        s->effects.uncertain=true;return false;
    }
    /* Existing abort proves exact writer cleanup; generated empty parent
     * directories and helper cleanup residuals are qualification holds. */
    *owned=NULL;free(s);return true;
}
bool vr_dictionary_owned_release(vr_dictionary_owned_stream **owned,vr_error *error){
    if(!dictionary_owner_authority()||!owned||!*owned)return false;
    vr_dictionary_owned_stream *s=*owned;
    if(!s->terminal||s->stream||s->effects.uncertain)return false;
    if(!dictionary_owned_current(s)||(s->receipt&&!dictionary_archive_current(s->owner,s->receipt))){
        s->effects.uncertain=true;vr_error_set(error,VR_ERROR_CONFLICT,"dictionary archive owner changed; retained");return false;
    }
    if(s->receipt&&s->receipt->fd>=0){
        int fd=s->receipt->fd;s->receipt->fd=-1; /* never retry an uncertain close */
        if(close(fd)!=0){s->effects.uncertain=true;vr_error_set(error,VR_ERROR_CONFLICT,"dictionary archive descriptor close uncertain; retained");return false;}
    }
    vr_dictionary_stream_receipt_free(s->receipt);*owned=NULL;free(s);return true;
}

int vr_dictionary_import_stream_http_result(vr_db_pool *db,pthread_mutex_t *lane,
    const atomic_bool *cancelled,int status,const vr_dictionary_stream_receipt *receipt,
    char **response,vr_error *error){
    if(!response||*response||!error)return 500;
    if(status==200){
        if(!receipt||receipt->fd<0||!receipt->fields_json||!receipt->filename||
           !receipt->archive_path){vr_error_set(error,VR_ERROR_INTERNAL,"dictionary receive receipt missing");status=500;}
        else if(!vr_dictionary_import_persist_stream_fd(db,lane,cancelled,
            receipt->fields_json,strlen(receipt->fields_json),receipt->filename,receipt->archive_path,
            receipt->fd,receipt->size,receipt->sha256,response,error)){
            free(*response);*response=NULL;
            status=error->code==VR_ERROR_INVALID_ARGUMENT?400:error->code==VR_ERROR_CONFLICT?409:
                   error->code==VR_ERROR_UNAVAILABLE?503:500;
        }
    }
    /* Status 200 requires a real persisted receipt DTO. A failed allocation
     * must not be reported as a successful import. */
    if(status==200&&!*response){vr_error_set(error,VR_ERROR_INTERNAL,"dictionary import receipt missing");status=500;}
    return import_detail(status,error,response);
}

int vr_dictionary_import_http_core(vr_db_pool *db,pthread_mutex_t *lane,const char *boundary,
                                   const char *body,size_t length,const atomic_bool *cancelled,char **response,vr_error *error){
    if(!response)return 500;
    *response=NULL;vr_error_clear(error);
    multipart_upload upload={0};int status=500;
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){
        status=409;vr_error_set(error,VR_ERROR_CONFLICT,"V1 dictionary writes disabled");goto done;
    }
    status=multipart_parse(boundary,body,length,&upload,error);
    if(status!=200)goto done;
    if(cancelled&&atomic_load(cancelled)){status=503;vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary import cancelled");goto done;}
    char key[1025],path[1026];const char *anchor=NULL;vr_storage_new_file *file=NULL;
    if(!archive_key(getenv("SUBTITLE_DICTIONARY_DATA_DIR"),upload.filename,key,path,&anchor,error)||
       !vr_storage_install_new(anchor,key,upload.file.s,upload.file.n,&file,error)){
        status=500;goto done;
    }
    /* Valid receive retains original archive even for config, parser or SQL
     * failure, and across uncertain COMMIT. Trusted directory local invariant
     * is the same as reviewed no-replace storage helper. */
    if(!vr_storage_new_file_finish(file,true,error)){status=500;goto done;}
    if(!persist_impl(db,lane,cancelled,upload.fields,strlen(upload.fields),upload.filename,path,
                     (const unsigned char*)upload.file.s,upload.file.n,-1,0,NULL,response,error,NULL,NULL,NULL,0,NULL)){
        status=error&&error->code==VR_ERROR_INVALID_ARGUMENT?400:error&&error->code==VR_ERROR_CONFLICT?409:
               error&&error->code==VR_ERROR_UNAVAILABLE?503:500;goto done;
    }
    status=200;
done:
    multipart_free(&upload);
    return import_detail(status,error,response);
}


/* Dormant streaming line formats: one bounded Draft at a time, no growing
 * JSON aggregate. Consumer must discard/roll back all rows on any false
 * result: the original blocking Rust parser/channel also emits rows before
 * a later malformed line or I/O failure. Never activates HTTP/DB. */
static bool stream_cancelled(const atomic_bool *cancelled,vr_error *error){
    if(cancelled&&atomic_load(cancelled)){
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary parsing worker interrupted");return true;
    }
    return false;
}
static bool stream_flush(parser *p,bool okay,vr_dictionary_draft_visitor visitor,
                         void *context,uint64_t *emitted,const atomic_bool *cancelled){
    if(okay&&stream_cancelled(cancelled,p->error))okay=false;
    if(okay&&p->count>1U){vr_error_set(p->error,VR_ERROR_INTERNAL,"dictionary streaming record emitted multiple drafts");okay=false;}
    if(okay&&p->count){
        yyjson_mut_val *row=yyjson_mut_arr_get(p->array,0U);size_t length=0;
        char *json=row?yyjson_mut_val_write(row,0U,&length):NULL;
        if(!json)okay=false;
        else if(length>CORE_OUTPUT_MAX){
            vr_error_set(p->error,VR_ERROR_UNAVAILABLE,"dictionary parser output exceeds bounded core budget");okay=false;
        }else if(!visitor(json,length,context,p->error)){
            if(p->error&&p->error->code==VR_ERROR_NONE)
                vr_error_set(p->error,VR_ERROR_UNAVAILABLE,"dictionary parser receiver closed");
            okay=false;
        }else ++*emitted;
        free(json);
    }
    yyjson_mut_doc_free(p->doc);p->doc=NULL;p->array=NULL;p->count=0;p->charged=0;
    return okay;
}
static bool stream_line(parser *p,piece line,bool cedict,vr_dictionary_draft_visitor visitor,
                        void *context,uint64_t *emitted,const atomic_bool *cancelled){
    if(stream_cancelled(cancelled,p->error))return false;
    return stream_flush(p,cedict?cedict_line(p,line):jsonl_line(p,line),visitor,context,emitted,cancelled);
}
static bool stream_identity(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_size==b->st_size&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool stream_ready_limit(parser *p,int fd,struct stat *before,const atomic_bool *cancelled,
                               uint64_t limit,vr_error_code code,const char *message){
    if(p->source.n>CORE_FORM_MAX||p->target.n>CORE_FORM_MAX||p->domain.n>CORE_FORM_MAX||
       !utf8(p->source)||!utf8(p->target)||!utf8(p->domain)){
        vr_error_set(p->error,VR_ERROR_INVALID_ARGUMENT,"dictionary stream defaults exceed bound");return false;
    }
    if(fstat(fd,before)!=0||!S_ISREG(before->st_mode)||before->st_size<0){
        vr_error_set(p->error,VR_ERROR_INVALID_ARGUMENT,"dictionary stream requires regular archive fd");return false;
    }
    if((uint64_t)before->st_size>limit){
        vr_error_set(p->error,code,message);return false;
    }
    return !stream_cancelled(cancelled,p->error);
}
static bool stream_ready(parser *p,int fd,struct stat *before,const atomic_bool *cancelled){
    return stream_ready_limit(p,fd,before,cancelled,VR_DICTIONARY_STREAM_FILE_MAX,VR_ERROR_UNAVAILABLE,"dictionary upload exceeds 512 MiB");
}
static bool stream_finish(int fd,const struct stat *before,const atomic_bool *cancelled,vr_error *error){
    if(stream_cancelled(cancelled,error))return false;
    struct stat after;
    if(fstat(fd,&after)!=0||!stream_identity(before,&after)){
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary archive changed during parsing");return false;
    }
    return true;
}
bool vr_dictionary_import_stream_lines_fd(int fd,const char *format,const char *source_lang,const char *target_lang,
                         const char *domain,vr_dictionary_draft_visitor visitor,void *context,
                         const atomic_bool *cancelled,uint64_t *emitted,vr_error *error){
    vr_error_clear(error);if(emitted)*emitted=0;
    if(fd<0||!format||!source_lang||!target_lang||!domain||!visitor||!emitted){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid dictionary stream arguments");return false;
    }
    bool cedict=strcmp(format,"cedict")==0||strcmp(format,"cc-cedict")==0;
    if(!cedict&&strcmp(format,"jsonl")!=0&&strcmp(format,"wiktextract")!=0){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"unsupported dictionary streaming format");return false;
    }
    parser p={.source=literal(source_lang),.target=literal(target_lang),.domain=literal(domain),
              .error=error,.jsonl_max_bytes=VR_DICTIONARY_STREAM_LINE_MAX};
    struct stat before;
    if(!stream_ready(&p,fd,&before,cancelled))return false;
    UErrorCode e=U_ZERO_ERROR;p.cm=ucasemap_open("",0,&e);
    char *line=malloc(VR_DICTIONARY_STREAM_LINE_MAX);
    unsigned char *chunk=malloc(64U*1024U);
    bool okay=false;off_t offset=0;size_t line_n=0;
    if(!p.cm||U_FAILURE(e)||!line||!chunk)goto done;
    while(offset<before.st_size){
        if(stream_cancelled(cancelled,error))goto done;
        off_t remaining=before.st_size-offset;
        size_t want=remaining<(off_t)(64U*1024U)?(size_t)remaining:64U*1024U;
        ssize_t got=pread(fd,chunk,want,offset);
        if(got<0&&errno==EINTR)continue;
        if(got<=0){
            vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary archive changed or read failed");goto done;
        }
        offset+=(off_t)got;
        for(size_t at=0;at<(size_t)got;){
            const unsigned char *newline=memchr(chunk+at,'\n',(size_t)got-at);
            size_t n=newline?(size_t)(newline-(chunk+at))+1U:(size_t)got-at;
            if(n>VR_DICTIONARY_STREAM_LINE_MAX-line_n){
                vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,cedict?"dictionary CEDICT line exceeds 4 MiB bounded streaming limit":
                    "dictionary JSONL line exceeds 4 MiB");goto done;
            }
            memcpy(line+line_n,chunk+at,n);line_n+=n;at+=n;
            if(newline){
                if(!stream_line(&p,(piece){line,line_n},cedict,visitor,context,emitted,cancelled))goto done;
                line_n=0;
            }
        }
    }
    if(line_n&&!stream_line(&p,(piece){line,line_n},cedict,visitor,context,emitted,cancelled))goto done;
    okay=stream_finish(fd,&before,cancelled,error);
done:
    yyjson_mut_doc_free(p.doc);if(p.cm)ucasemap_close(p.cm);
    free(line);free(chunk);
    if(!okay&&error&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"dictionary streaming allocation failed");
    return okay;
}


bool vr_dictionary_import_stream_delimited_fd(int fd,const char *format,const char *source_lang,const char *target_lang,
                         const char *domain,vr_dictionary_draft_visitor visitor,void *context,
                         const atomic_bool *cancelled,uint64_t *emitted,vr_error *error){
    vr_error_clear(error);if(emitted)*emitted=0;
    if(fd<0||!format||!source_lang||!target_lang||!domain||!visitor||!emitted){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid dictionary stream arguments");return false;
    }
    bool csv=strcmp(format,"csv")==0||strcmp(format,"ecdict")==0;
    bool tsv=strcmp(format,"tsv")==0||strcmp(format,"tab")==0;
    if(!csv&&!tsv){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"unsupported dictionary streaming format");return false;
    }
    parser p={.source=literal(source_lang),.target=literal(target_lang),.domain=literal(domain),
              .error=error,.csv_json_max_bytes=3U*VR_DICTIONARY_STREAM_RECORD_MAX};
    struct stat before;
    if(!stream_ready(&p,fd,&before,cancelled))return false;
    UErrorCode e=U_ZERO_ERROR;p.cm=ucasemap_open("",0,&e);p.numeric_locale=newlocale(LC_NUMERIC_MASK,"C",(locale_t)0);
    unsigned char *chunk=malloc(CSV_CHUNK);bool okay=false;
    if(!p.cm||U_FAILURE(e)||!p.numeric_locale||!chunk)goto done;
    csv_input input={.fd=fd,.size=before.st_size,.chunk=chunk,.record_limit=VR_DICTIONARY_STREAM_RECORD_MAX,
                     .cancelled=cancelled,.error=error};
    if(!delimited_reader(&p,&input,csv?',':'\t',visitor,context,emitted))goto done;
    okay=stream_finish(fd,&before,cancelled,error);
done:
    yyjson_mut_doc_free(p.doc);if(p.cm)ucasemap_close(p.cm);
    if(p.numeric_locale)freelocale(p.numeric_locale);
    free(chunk);
    if(!okay&&error&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"dictionary streaming allocation failed");
    return okay;
}


/* Dormant XML fd stream. One outermost matching concept is buffered because
 * the original emits descendants in document preorder, and nested concepts
 * also contribute groups to their outer concept. Non-concept content is
 * validated by Expat but is not retained. */
#define VR_XML_STREAM_TEXT_MAX (4U*1024U*1024U)
#define VR_XML_STREAM_HEAP_MAX (16U*1024U*1024U)
typedef struct {size_t used;bool exceeded;} xml_heap_budget;
typedef union {
    max_align_t align;
    struct {size_t bytes;xml_heap_budget *budget;} h;
} xml_heap_header;
static _Thread_local xml_heap_budget *xml_heap_active;
static void *xml_heap_malloc(size_t size){
    xml_heap_budget *b=xml_heap_active;
    if(!b)return NULL;
    if(!size)size=1;
    if(size>VR_XML_STREAM_HEAP_MAX-sizeof(xml_heap_header)||
       sizeof(xml_heap_header)+size>VR_XML_STREAM_HEAP_MAX-b->used){b->exceeded=true;return NULL;}
    size_t n=sizeof(xml_heap_header)+size;
    xml_heap_header *h=malloc(n);if(!h)return NULL;
    h->h.bytes=n;h->h.budget=b;b->used+=n;return h+1;
}
static void xml_heap_free(void *ptr){
    if(ptr){xml_heap_header *h=(xml_heap_header*)ptr-1;h->h.budget->used-=h->h.bytes;free(h);}
}
static void *xml_heap_realloc(void *ptr,size_t size){
    if(!ptr)return xml_heap_malloc(size);
    if(!size)size=1;
    xml_heap_header *h=(xml_heap_header*)ptr-1;
    xml_heap_budget *b=h->h.budget;size_t old=h->h.bytes;
    if(size>VR_XML_STREAM_HEAP_MAX-sizeof(xml_heap_header)||
       sizeof(xml_heap_header)+size>VR_XML_STREAM_HEAP_MAX-(b->used-old)){b->exceeded=true;return NULL;}
    size_t n=sizeof(xml_heap_header)+size;
    h=realloc(h,n);if(!h)return NULL;
    h->h.bytes=n;h->h.budget=b;b->used=b->used-old+n;return h+1;
}
typedef struct {
    xml_state x; /* first member: existing comment/PI/DTD handlers */
    size_t depth;bool tmx;
    char *scratch;
} xml_fd_state;
static bool xml_fd_check(xml_fd_state *s){
    if(s->x.failed)return false;
    if(stream_cancelled(s->x.cancelled,s->x.p->error)){
        xml_abort(&s->x,"dictionary parsing worker interrupted",VR_ERROR_UNAVAILABLE);return false;
    }
    return true;
}
static void XMLCALL xml_fd_start(void *ctx,const XML_Char *name,const XML_Char **attrs){
    xml_fd_state *s=ctx;if(!xml_fd_check(s))return;
    if(s->depth>=VR_XML_DEPTH_MAX){xml_abort(&s->x,"dictionary XML exceeds depth or event budget",VR_ERROR_UNAVAILABLE);return;}
    ++s->depth;
    if(s->x.depth||xml_type(name)==(s->tmx?XML_CONCEPT_TMX:XML_CONCEPT_TBX))xml_start(&s->x,name,attrs);
}
static void XMLCALL xml_fd_end(void *ctx,const XML_Char *name){
    xml_fd_state *s=ctx;if(!xml_fd_check(s))return;
    if(s->depth)--s->depth;
    if(!s->x.depth)return;
    xml_end(&s->x,name);
    if(s->x.depth)return;
    /* At outer concept close, process all matching nested concepts preorder. */
    for(size_t i=0;i<s->x.count;++i){
        if(!xml_fd_check(s))return;
        if(s->x.events[i].kind==(s->tmx?XML_CONCEPT_TMX:XML_CONCEPT_TBX)&&
           !xml_concept(&s->x,i,s->tmx,s->scratch)){
            s->x.failed=true;(void)XML_StopParser(s->x.reader,XML_FALSE);return;
        }
    }
    s->x.count=0;s->x.used=0;s->x.work=0;s->x.merge=false;
}
static void XMLCALL xml_fd_characters(void *ctx,const XML_Char *chars,int length){
    xml_fd_state *s=ctx;if(xml_fd_check(s)&&s->x.depth)xml_characters(&s->x,chars,length);
}

bool vr_dictionary_import_stream_xml_fd(int fd,const char *format,const char *source_lang,const char *target_lang,
                         const char *domain,vr_dictionary_draft_visitor visitor,void *context,
                         const atomic_bool *cancelled,uint64_t *emitted,vr_error *error){
    vr_error_clear(error);if(emitted)*emitted=0;
    if(fd<0||!format||!source_lang||!target_lang||!domain||!visitor||!emitted){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid dictionary stream arguments");return false;
    }
    bool tmx=strcmp(format,"tmx")==0;
    if(!tmx&&strcmp(format,"tbx")!=0){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"unsupported dictionary streaming format");return false;
    }
    parser p={.source=literal(source_lang),.target=literal(target_lang),.domain=literal(domain),.error=error};
    struct stat before;
    if(!stream_ready_limit(&p,fd,&before,cancelled,VR_DICTIONARY_STREAM_XML_MAX,VR_ERROR_INVALID_ARGUMENT,
                           "XML dictionary exceeds 64 MiB safe parsing limit"))return false;
    UErrorCode e=U_ZERO_ERROR;p.cm=ucasemap_open("",0,&e);
    xml_fd_state s={.x={.p=&p,.capacity=VR_XML_STREAM_TEXT_MAX,.visitor=visitor,.context=context,
                        .cancelled=cancelled,.emitted=emitted},.tmx=tmx};
    s.x.events=calloc(VR_XML_EVENTS_MAX,sizeof(*s.x.events));
    s.x.data=malloc(VR_XML_STREAM_TEXT_MAX);
    s.scratch=malloc(VR_XML_STREAM_TEXT_MAX+VR_XML_EVENTS_MAX);
    unsigned char *chunk=malloc(CSV_CHUNK+3U);
    xml_heap_budget budget={0},*previous=xml_heap_active;
    xml_heap_active=&budget;
    static const XML_Memory_Handling_Suite mem={xml_heap_malloc,xml_heap_realloc,xml_heap_free};
    s.x.reader=XML_ParserCreate_MM("UTF-8",&mem,"\x1f");
    bool okay=false;off_t offset=0;size_t carry=0;
    if(!p.cm||U_FAILURE(e)||!s.x.events||!s.x.data||!s.scratch||!chunk||!s.x.reader)goto done;
    XML_SetUserData(s.x.reader,&s);
    XML_SetElementHandler(s.x.reader,xml_fd_start,xml_fd_end);
    XML_SetCharacterDataHandler(s.x.reader,xml_fd_characters);
    XML_SetCommentHandler(s.x.reader,xml_comment);
    XML_SetProcessingInstructionHandler(s.x.reader,xml_pi);
    XML_SetStartDoctypeDeclHandler(s.x.reader,xml_doctype);
    XML_SetExternalEntityRefHandler(s.x.reader,xml_external);
    if(!XML_SetParamEntityParsing(s.x.reader,XML_PARAM_ENTITY_PARSING_NEVER))goto done;
    while(offset<before.st_size){
        if(stream_cancelled(cancelled,error))goto done;
        off_t remaining=before.st_size-offset;
        size_t want=remaining<(off_t)CSV_CHUNK?(size_t)remaining:CSV_CHUNK;
        ssize_t got=pread(fd,chunk+carry,want,offset);
        if(got<0&&errno==EINTR)continue;
        if(got<=0){vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary archive changed or read failed");goto done;}
        offset+=(off_t)got;
        size_t full=carry+(size_t)got;
        int32_t valid=(int32_t)full;
        if(offset<before.st_size){U8_TRUNCATE_IF_INCOMPLETE(chunk,0,valid);}
        if(!utf8((piece){(const char*)chunk,(size_t)valid})){
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"dictionary XML is not valid UTF-8");goto done;
        }
        if(XML_Parse(s.x.reader,(const char*)chunk,valid,XML_FALSE)!=XML_STATUS_OK)goto parse_fail;
        carry=full-(size_t)valid;
        if(carry)memmove(chunk,chunk+valid,carry);
    }
    if(carry){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"dictionary XML is not valid UTF-8");goto done;}
    if(XML_Parse(s.x.reader,"",0,XML_TRUE)!=XML_STATUS_OK)goto parse_fail;
    okay=stream_finish(fd,&before,cancelled,error);goto done;
parse_fail:
    if(!s.x.failed){
        vr_error_set(error,budget.exceeded?VR_ERROR_UNAVAILABLE:VR_ERROR_INVALID_ARGUMENT,
                     budget.exceeded?"dictionary XML exceeds parser heap budget":"malformed dictionary XML");
    }
done:
    if(s.x.reader)XML_ParserFree(s.x.reader);
    xml_heap_active=previous;
    yyjson_mut_doc_free(p.doc);if(p.cm)ucasemap_close(p.cm);
    free(s.x.events);free(s.x.data);free(s.scratch);free(chunk);
    if(!okay&&error&&error->code==VR_ERROR_NONE)
        vr_error_set(error,budget.exceeded?VR_ERROR_UNAVAILABLE:VR_ERROR_OUT_OF_MEMORY,
                     budget.exceeded?"dictionary XML exceeds parser heap budget":"dictionary XML streaming allocation failed");
    return okay;
}

bool vr_dictionary_import_parse_core(const char *format,const unsigned char *bytes,size_t length,
                                      const char *source_lang,const char *target_lang,const char *domain,
                                      char **draft_json,vr_error *error) {
    vr_error_clear(error);
    if (draft_json!=NULL) *draft_json=NULL;
    if (draft_json==NULL||format==NULL||bytes==NULL||source_lang==NULL||target_lang==NULL||domain==NULL) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid dictionary parser arguments");return false;
    }
    bool cedict=strcmp(format,"cedict")==0||strcmp(format,"cc-cedict")==0;
    bool csv=strcmp(format,"csv")==0||strcmp(format,"ecdict")==0;
    bool tsv=strcmp(format,"tsv")==0||strcmp(format,"tab")==0;
    bool tmx=strcmp(format,"tmx")==0,tbx=strcmp(format,"tbx")==0;
    if (!tmx&&!tbx&&!csv&&!tsv&&!cedict&&strcmp(format,"jsonl")!=0&&strcmp(format,"wiktextract")!=0) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"unsupported bounded dictionary parser format");return false;
    }
    parser p={.source=literal(source_lang),.target=literal(target_lang),.domain=literal(domain),.error=error};
    if (length>VR_DICTIONARY_CORE_FILE_MAX || p.source.n>CORE_FORM_MAX ||
        p.target.n>CORE_FORM_MAX || p.domain.n>CORE_FORM_MAX ||
        !utf8(p.source)||!utf8(p.target)||!utf8(p.domain)) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary parser exceeds input budget or invalid defaults");return false;
    }
    UErrorCode e=U_ZERO_ERROR;p.cm=ucasemap_open("",0,&e);
    p.doc=yyjson_mut_doc_new(NULL);p.array=p.doc==NULL?NULL:yyjson_mut_arr(p.doc);
    if (p.cm==NULL||U_FAILURE(e)||p.array==NULL) goto done;
    yyjson_mut_doc_set_root(p.doc,p.array);
    if (csv||tsv) {
        p.numeric_locale=newlocale(LC_NUMERIC_MASK,"C",(locale_t)0);
        if(!p.numeric_locale||!delimited(&p,bytes,length,csv?',':'\t'))goto done;
    }
    else if(tmx||tbx){if(!xml_parse_core(&p,bytes,length,tmx))goto done;}
    else for(size_t start=0U;start<length;) {
        size_t end=start;while(end<length&&bytes[end]!='\n')++end;
        if (end<length) ++end;
        piece line={(const char *)bytes+start,end-start};
        if (!(cedict?cedict_line(&p,line):jsonl_line(&p,line))) goto done;
        start=end;
    }
    size_t output_n=0U;
    *draft_json=yyjson_mut_write(p.doc,0U,&output_n);
    if (*draft_json!=NULL && output_n>CORE_OUTPUT_MAX) {
        free(*draft_json);*draft_json=NULL;
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"dictionary parser output exceeds bounded core budget");
    }
done:
    yyjson_mut_doc_free(p.doc);if (p.cm!=NULL) ucasemap_close(p.cm);
    if(p.numeric_locale)freelocale(p.numeric_locale);
    if (*draft_json!=NULL) return true;
    if (error!=NULL&&error->code==VR_ERROR_NONE)
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"dictionary parser allocation failed");
    return false;
}
