#include "videoroll/dictionary_import_core.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <unicode/ucasemap.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <stdlib.h>
#include <string.h>

#define CORE_OUTPUT_MAX (8U*1024U*1024U)
#define CORE_FORM_MAX (8U*1024U)
#define COMPACT_CAP 12U
typedef struct {const char *s;size_t n;} piece;
typedef struct {char *text,*lower;size_t n,lower_n;} compact_item;
typedef struct {compact_item items[COMPACT_CAP];size_t count;UCaseMap *cm;bool failed;} compact_list;
typedef struct {
    yyjson_mut_doc *doc;yyjson_mut_val *array;
    size_t count,charged;UCaseMap *cm;
    piece source,target,domain;
    vr_error *error;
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
    if (list->count==COMPACT_CAP) return true;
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
static bool draft(parser *p,piece term,piece source,piece target,piece definition,
                  const compact_list *translations,bool cedict,piece traditional,piece pinyin,
                  const vr_json_document *doc,vr_json_value tags) {
    if (p->count>=VR_DICTIONARY_CORE_DRAFT_MAX) {
        vr_error_set(p->error,VR_ERROR_UNAVAILABLE,"dictionary parser exceeds draft limit");return false;
    }
    if (!charge(p,512U)) return false;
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
    if (!vr_json_parse(line.s,line.n,VR_DICTIONARY_CORE_FILE_MAX,&doc,&parse_error)) {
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
bool vr_dictionary_import_parse_core(const char *format,const unsigned char *bytes,size_t length,
                                      const char *source_lang,const char *target_lang,const char *domain,
                                      char **draft_json,vr_error *error) {
    vr_error_clear(error);
    if (draft_json!=NULL) *draft_json=NULL;
    if (draft_json==NULL||format==NULL||bytes==NULL||source_lang==NULL||target_lang==NULL||domain==NULL) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid dictionary parser arguments");return false;
    }
    bool cedict=strcmp(format,"cedict")==0||strcmp(format,"cc-cedict")==0;
    if (!cedict&&strcmp(format,"jsonl")!=0&&strcmp(format,"wiktextract")!=0) {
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
    for(size_t start=0U;start<length;) {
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
    if (*draft_json!=NULL) return true;
    if (error!=NULL&&error->code==VR_ERROR_NONE)
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"dictionary parser allocation failed");
    return false;
}
