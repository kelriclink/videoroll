#include "videoroll/translation_glossary.h"
#include "translation_grounding_internal.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define ROW_LIMIT 1024U
#define KEY_LIMIT 256U
#define TERM_LIMIT 240U
#define ALIAS_LIMIT 64U
#define RESULT_LIMIT 64U
#define SCOPE_LIMIT 8192U
#define IDENTITY_TEXT_LIMIT 960U
#define SEARCH_LIMIT (128U*1024U*1024U)
#define MEMORY_LIMIT (2U*1024U*1024U)
#define MEMORY_NODES 8192U
#define MEMORY_DEPTH 32U
typedef struct {yyjson_val *raw,*value;size_t order;normalized identity;} entry;
typedef struct {entry *entries;entry **by_identity;size_t count;} catalog;
typedef struct {
    yyjson_mut_doc *doc;yyjson_mut_val *out;
    normalized *cues;size_t rows,search,scoped;
    normalized seen[RESULT_LIMIT];size_t seen_count;
} builder;
static bool fail(vr_error *e,vr_error_code code,const char *message){vr_error_set(e,code,"%s",message);return false;}
static bool alnum(unsigned char c){return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');}
static bool bounded_chars(const char *text,size_t n,size_t limit){
    if(!text||n>INT32_MAX)return false;
    int32_t i=0;size_t count=0;
    while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)text,i,(int32_t)n,cp);if(cp<0||++count>limit)return false;}
    return true;
}
static bool trim(const char **s,size_t *n){
    size_t start,length;
    if(!vr_management_trim_unicode_space(*s,*n,&start,&length))return false;
    *s+=start;*n=length;return true;
}
static bool same(const normalized *a,const normalized *b){return a->length==b->length&&!memcmp(a->text,b->text,a->length);}
static bool identity(const char *text,size_t len,normalized *out,vr_error *e){
    if(len>IDENTITY_TEXT_LIMIT)return fail(e,VR_ERROR_INVALID_ARGUMENT,"translation glossary term exceeds text budget");
    if(!vr_quality_normalize(text,len,false,out,e))return false;
    /* normalize_term on already lowercase, NFKC, whitespace-collapsed input:
     * split at hyphen/underscore/space, discard empty pieces and join. */
    size_t n=0;bool sep=false;
    for(size_t i=0;i<out->length;i++){
        char c=out->text[i];
        if(c=='-'||c=='_'||c==' '){sep=n>0U;continue;}
        if(sep){out->text[n++]=' ';sep=false;}
        out->text[n++]=c;
    }
    out->length=n;out->text[n]=0;return true;
}
static int key_compare(const void *aa,const void *bb){
    const entry *a=aa,*b=bb;
    size_t an=yyjson_get_len(a->raw),bn=yyjson_get_len(b->raw),n=an<bn?an:bn;
    int c=memcmp(yyjson_get_str(a->raw),yyjson_get_str(b->raw),n);
    if(c)return c;
    if(an!=bn)return an<bn?-1:1;
    return a->order<b->order?-1:a->order>b->order?1:0;
}
static bool key_equal(const entry *a,const entry *b){
    size_t n=yyjson_get_len(a->raw);
    return n==yyjson_get_len(b->raw)&&!memcmp(yyjson_get_str(a->raw),yyjson_get_str(b->raw),n);
}
static int identity_order(const normalized *a,const normalized *b){
    size_t n=a->length<b->length?a->length:b->length;
    int c=memcmp(a->text,b->text,n);
    if(c)return c;
    return a->length<b->length?-1:a->length>b->length?1:0;
}
static int identity_compare(const void *a,const void *b){
    const entry *const *aa=a,*const *bb=b;
    return identity_order(&(*aa)->identity,&(*bb)->identity);
}
static void catalog_clear(catalog *g){
    if(g->entries)for(size_t i=0;i<g->count;i++)vr_quality_normalized_clear(&g->entries[i].identity);
    free(g->by_identity);free(g->entries);memset(g,0,sizeof(*g));
}
static bool catalog_read(yyjson_val *glossary,catalog *g,vr_error *e){
    memset(g,0,sizeof(*g));
    if(!yyjson_is_obj(glossary))return true;
    size_t count=yyjson_obj_size(glossary);
    if(count>KEY_LIMIT)return fail(e,VR_ERROR_INVALID_ARGUMENT,"translation glossary exceeds key budget");
    if(!count)return true;
    g->entries=calloc(count,sizeof(*g->entries));
    if(!g->entries)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation glossary");
    size_t i,n;yyjson_val *key,*value;
    yyjson_obj_foreach(glossary,i,n,key,value)g->entries[g->count++]=(entry){.raw=key,.value=value,.order=i};
    qsort(g->entries,g->count,sizeof(*g->entries),key_compare);
    size_t unique=0;
    for(size_t start=0;start<g->count;){
        size_t last=start;
        while(last+1U<g->count&&key_equal(&g->entries[start],&g->entries[last+1U]))last++;
        g->entries[unique++]=g->entries[last];start=last+1U;
    }
    g->count=unique;
    g->by_identity=calloc(unique,sizeof(*g->by_identity));
    if(!g->by_identity){catalog_clear(g);return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate glossary identity index");}
    for(i=0;i<g->count;i++){
        entry *item=&g->entries[i];
        if(!identity(yyjson_get_str(item->raw),yyjson_get_len(item->raw),&item->identity,e)){
            catalog_clear(g);return false;
        }
        g->by_identity[i]=item;
    }
    qsort(g->by_identity,g->count,sizeof(*g->by_identity),identity_compare);
    return true;
}
static bool catalog_has(const catalog *g,const char *term,size_t len,bool *found,vr_error *e){
    *found=false;
    if(!g->count)return true;
    normalized key={0};
    if(!identity(term,len,&key,e))return false;
    if(key.length){
        size_t lo=0,hi=g->count;
        while(lo<hi){
            size_t mid=lo+(hi-lo)/2U;
            int cmp=identity_order(&key,&g->by_identity[mid]->identity);
            if(!cmp){*found=true;break;}
            if(cmp<0)hi=mid;else lo=mid+1U;
        }
    }
    vr_quality_normalized_clear(&key);return true;
}
bool vr_translation_glossary_validate(yyjson_val *glossary,vr_error *e){
    if(!glossary||yyjson_is_null(glossary))return true;
    if(!yyjson_is_obj(glossary))return fail(e,VR_ERROR_INVALID_ARGUMENT,"translate_glossary must be an object");
    catalog g={0};bool ok=false;
    if(!catalog_read(glossary,&g,e)){
        if(e->code==VR_ERROR_INVALID_ARGUMENT)
            return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation glossary (maximum 64 distinct bounded term mappings)");
        return false;
    }
    if(g.count>64U)goto invalid;
    for(size_t i=0;i<g.count;i++){
        entry *x=&g.entries[i];
        const char *k=yyjson_get_str(x->raw),*v=yyjson_get_str(x->value);
        size_t kn=yyjson_get_len(x->raw),vn=v?yyjson_get_len(x->value):0;
        if(!x->identity.length||!bounded_chars(k,kn,TERM_LIMIT)||!v||!bounded_chars(v,vn,TERM_LIMIT)||
           !trim(&k,&kn)||!kn||!trim(&v,&vn)||!vn)goto invalid;
        for(size_t j=0;j<i;j++)if(same(&x->identity,&g.entries[j].identity))goto invalid;
    }
    ok=true;goto done;
invalid:
    fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation glossary (maximum 64 distinct bounded term mappings)");
done:
    catalog_clear(&g);return ok;
}
bool vr_translation_glossary_contains(yyjson_val *glossary,const char *term,size_t len,bool *contains,vr_error *e){
    *contains=false;
    catalog g={0};
    if(!catalog_read(glossary,&g,e))return false;
    bool ok=catalog_has(&g,term,len,contains,e);
    catalog_clear(&g);return ok;
}
void vr_ground_pattern_clear(vr_ground_pattern *p){free(p->prefix);vr_quality_normalized_clear(&p->needle);memset(p,0,sizeof(*p));}
bool vr_ground_pattern_init(const char *s,size_t n,vr_ground_pattern *p,vr_error *e){
    memset(p,0,sizeof(*p));
    if(!vr_quality_normalize(s,n,true,&p->needle,e))return false;
    if(!p->needle.length)return true;
    p->prefix=malloc(p->needle.length*sizeof(*p->prefix));
    if(!p->prefix){vr_ground_pattern_clear(p);return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation mention pattern");}
    vr_quality_build_prefix(&p->needle,p->prefix);
    p->ascii=alnum((unsigned char)p->needle.text[0]);
    for(size_t i=0;p->ascii&&i<p->needle.length;i++){
        unsigned char c=(unsigned char)p->needle.text[i];
        if(!alnum(c)&&c!='_'&&c!='.'&&c!='+'&&c!='-'&&c!=' ')p->ascii=false;
    }
    return true;
}
bool vr_ground_match(const normalized *hay,const vr_ground_pattern *p,size_t *work,bool *found,vr_error *e){
    *found=false;size_t n=p->needle.length;
    if(!n||n>hay->length)return true;
    size_t cost=2U*(hay->length+n);
    if(cost>SEARCH_LIMIT-*work)return fail(e,VR_ERROR_INVALID_ARGUMENT,"translation constraint search exceeds aggregate budget");
    *work+=cost;
    for(size_t i=0,j=0;i<hay->length;i++){
        while(j&&hay->text[i]!=p->needle.text[j])j=p->prefix[j-1U];
        if(hay->text[i]==p->needle.text[j])j++;
        if(j==n){
            size_t start=i+1U-n,end=i+1U;
            if(!p->ascii||((!start||!alnum((unsigned char)hay->text[start-1U]))&&
                           (end==hay->length||!alnum((unsigned char)hay->text[end])))){
                *found=true;return true;
            }
            /* Rust match_indices is non-overlapping even for rejected ASCII
             * boundary matches. Resume only after the previous match. */
            j=0;
        }
    }
    return true;
}
bool vr_translation_mentions(const char *source,size_t sn,const char *needle,size_t nn,bool *mentions,vr_error *e){
    *mentions=false;normalized hay={0};vr_ground_pattern p={0};size_t work=0;
    bool ok=vr_quality_normalize(source,sn,true,&hay,e)&&vr_ground_pattern_init(needle,nn,&p,e)&&vr_ground_match(&hay,&p,&work,mentions,e);
    vr_quality_normalized_clear(&hay);vr_ground_pattern_clear(&p);return ok;
}
static const char *text_field(yyjson_val *row,const char *key,size_t *length){
    yyjson_val *v=yyjson_obj_get(row,key);const char *s=yyjson_get_str(v);
    *length=s?yyjson_get_len(v):0;return s?s:"";
}
static bool aliases_has(const catalog *g,yyjson_val *aliases,bool *found,vr_error *e){
    *found=false;
    if(!yyjson_is_arr(aliases))return true;
    if(yyjson_arr_size(aliases)>ALIAS_LIMIT)return fail(e,VR_ERROR_INVALID_ARGUMENT,"translation aliases exceed budget");
    size_t i,n;yyjson_val *a;
    yyjson_arr_foreach(aliases,i,n,a){
        if(!yyjson_is_str(a))continue;
        if(!catalog_has(g,yyjson_get_str(a),yyjson_get_len(a),found,e))return false;
        if(*found)return true;
    }
    return true;
}
static bool add_constraint(builder *b,const char *source,size_t sn,const char *target,size_t tn,
                           const char *mode,yyjson_val *aliases,vr_error *e){
    if(b->seen_count>=RESULT_LIMIT)return true;
    if(!trim(&source,&sn)||!trim(&target,&tn)||!sn||!tn||
       !bounded_chars(source,sn,TERM_LIMIT)||!bounded_chars(target,tn,TERM_LIMIT))return true;
    size_t alias_count=yyjson_is_arr(aliases)?yyjson_arr_size(aliases):0;
    if(alias_count>ALIAS_LIMIT)return fail(e,VR_ERROR_INVALID_ARGUMENT,"translation aliases exceed budget");
    normalized key={0};vr_ground_pattern patterns[ALIAS_LIMIT+1U]={0};size_t used=0;
    bool ok=false;
    if(!identity(source,sn,&key,e))goto done;
    for(size_t i=0;i<b->seen_count;i++)if(same(&key,&b->seen[i])){ok=true;goto done;}
    if(!vr_ground_pattern_init(source,sn,&patterns[used],e))goto done;
    used++;
    size_t i,n;yyjson_val *alias;
    yyjson_arr_foreach(aliases,i,n,alias){
        if(!yyjson_is_str(alias))continue;
        if(yyjson_get_len(alias)>960U){fail(e,VR_ERROR_INVALID_ARGUMENT,"translation alias exceeds text budget");goto done;}
        if(!vr_ground_pattern_init(yyjson_get_str(alias),yyjson_get_len(alias),&patterns[used],e))goto done;
        used++;
    }
    size_t ids[ROW_LIMIT],count=0;
    for(i=0;i<b->rows;i++){
        for(size_t j=0;j<used;j++){
            bool found=false;
            if(!vr_ground_match(&b->cues[i],&patterns[j],&b->search,&found,e))goto done;
            if(found){ids[count++]=i+1U;break;}
        }
    }
    if(count){
        if(count>SCOPE_LIMIT-b->scoped){fail(e,VR_ERROR_INVALID_ARGUMENT,"translation constraints exceed aggregate scope budget");goto done;}
        b->scoped+=count;
        yyjson_mut_val *obj=yyjson_mut_obj(b->doc),*blocks=yyjson_mut_arr(b->doc);
        if(!obj||!blocks)goto oom;
        for(i=0;i<count;i++)if(!yyjson_mut_arr_append(blocks,yyjson_mut_uint(b->doc,ids[i])))goto oom;
        if(!yyjson_mut_obj_add_val(b->doc,obj,"source",yyjson_mut_strncpy(b->doc,source,sn))||
           !yyjson_mut_obj_add_val(b->doc,obj,"target",yyjson_mut_strncpy(b->doc,target,tn))||
           !yyjson_mut_obj_add_str(b->doc,obj,"mode",mode)||!yyjson_mut_obj_add_val(b->doc,obj,"applies_to_blocks",blocks)||
           !yyjson_mut_arr_append(b->out,obj))goto oom;
        b->seen[b->seen_count++]=key;memset(&key,0,sizeof(key));
    }
    ok=true;goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation constraints");
done:
    vr_quality_normalized_clear(&key);
    for(i=0;i<used;i++)vr_ground_pattern_clear(&patterns[i]);
    return ok;
}
bool vr_translation_constraints(const vr_translation_rows *batch,yyjson_val *glossary,yyjson_val *memory,
                                 yyjson_mut_doc **out,vr_error *e){
    *out=NULL;
    if(!batch||batch->count>ROW_LIMIT||(batch->count&&!batch->rows))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation constraint batch");
    catalog g={0};builder b={0};bool ok=false;
    if(!catalog_read(glossary,&g,e))return false;
    b.doc=yyjson_mut_doc_new(NULL);b.out=b.doc?yyjson_mut_arr(b.doc):NULL;b.rows=batch->count;
    b.cues=calloc(b.rows?b.rows:1U,sizeof(*b.cues));
    if(!b.out||!b.cues)goto oom;
    yyjson_mut_doc_set_root(b.doc,b.out);
    size_t total=0;
    for(size_t i=0;i<b.rows;i++){
        const vr_translation_row *row=&batch->rows[i];
        if((!row->text&&row->length)||row->length>16U*1024U*1024U-total){
            fail(e,VR_ERROR_INVALID_ARGUMENT,"translation constraint batch exceeds budget");goto done;
        }
        total+=row->length;
        if(!vr_quality_normalize(row->text?row->text:"",row->length,true,&b.cues[i],e))goto done;
    }
    for(size_t i=0;i<g.count&&i<64U&&b.seen_count<RESULT_LIMIT;i++){
        const entry *item=&g.entries[i];const char *v=yyjson_get_str(item->value);
        if(v&&!add_constraint(&b,yyjson_get_str(item->raw),yyjson_get_len(item->raw),v,yyjson_get_len(item->value),"hard",NULL,e))goto done;
    }
    for(unsigned kind=0;kind<2U&&b.seen_count<RESULT_LIMIT;kind++){
        yyjson_val *array=yyjson_obj_get(memory,kind?"characters":"terminology");
        size_t i,n;yyjson_val *row;
        yyjson_arr_foreach(array,i,n,row){
            if(i>=(kind?32U:64U)||b.seen_count>=RESULT_LIMIT)break;
            size_t sn,tn;
            const char *s=text_field(row,kind?"name":"source",&sn),*t=text_field(row,kind?"target_name":"target",&tn);
            bool covered=false;
            if(!catalog_has(&g,s,sn,&covered,e))goto done;
            if(covered)continue;
            yyjson_val *aliases=kind?yyjson_obj_get(row,"aliases"):NULL;
            if(kind&&!aliases_has(&g,aliases,&covered,e))goto done;
            if(!covered&&!add_constraint(&b,s,sn,t,tn,"preferred",aliases,e))goto done;
        }
    }
    *out=b.doc;ok=true;goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation constraints");
done:
    catalog_clear(&g);
    if(b.cues){for(size_t i=0;i<b.rows;i++)vr_quality_normalized_clear(&b.cues[i]);free(b.cues);}
    for(size_t i=0;i<b.seen_count;i++)vr_quality_normalized_clear(&b.seen[i]);
    if(!ok)yyjson_mut_doc_free(b.doc);
    return ok;
}
static bool shape(yyjson_val *v,unsigned depth,size_t *nodes){
    if(depth>MEMORY_DEPTH||++*nodes>MEMORY_NODES)return false;
    size_t i,n;yyjson_val *item,*key;
    if(yyjson_is_arr(v)){
        if(yyjson_arr_size(v)>MEMORY_NODES-*nodes)return false;
        yyjson_arr_foreach(v,i,n,item)if(!shape(item,depth+1U,nodes))return false;
    }else if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>(MEMORY_NODES-*nodes)/2U)return false;
        yyjson_obj_foreach(v,i,n,key,item)if(++*nodes>MEMORY_NODES||!shape(item,depth+1U,nodes))return false;
    }
    return true;
}
/* Measure before exposing a merged memory result. Conservative escaping
 * bound, node and nesting limits agree with the restore/clone reader. */
static bool memory_charge(size_t *used,size_t amount){
    if(amount>MEMORY_LIMIT-*used)return false;
    *used+=amount;return true;
}
static bool memory_string(const char *s,size_t n,size_t *bytes){
    if(!memory_charge(bytes,2U)||n>MEMORY_LIMIT-*bytes)return false;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)s[i];
        if(!memory_charge(bytes,c<0x20U?6U:c=='"'||c=='\\'?2U:1U))return false;
    }
    return true;
}
static bool mutable_shape(yyjson_mut_val *v,unsigned depth,size_t *nodes,size_t *bytes){
    if(!v||depth>MEMORY_DEPTH||++*nodes>MEMORY_NODES)return false;
    if(yyjson_mut_is_str(v))return memory_string(yyjson_mut_get_str(v),yyjson_mut_get_len(v),bytes);
    if(yyjson_mut_is_null(v)||yyjson_mut_is_bool(v))return memory_charge(bytes,5U);
    if(yyjson_mut_is_num(v))return memory_charge(bytes,32U);
    size_t i,n;yyjson_mut_val *item,*key;
    if(yyjson_mut_is_arr(v)){
        if(yyjson_mut_arr_size(v)>MEMORY_NODES-*nodes||!memory_charge(bytes,2U))return false;
        yyjson_mut_arr_foreach(v,i,n,item)if(!memory_charge(bytes,1U)||!mutable_shape(item,depth+1U,nodes,bytes))return false;
        return true;
    }
    if(yyjson_mut_is_obj(v)){
        if(yyjson_mut_obj_size(v)>(MEMORY_NODES-*nodes)/2U||!memory_charge(bytes,2U))return false;
        yyjson_mut_obj_foreach(v,i,n,key,item)if(++*nodes>MEMORY_NODES||
            !memory_charge(bytes,2U)||!memory_string(yyjson_mut_get_str(key),yyjson_mut_get_len(key),bytes)||
            !mutable_shape(item,depth+1U,nodes,bytes))return false;
        return true;
    }
    return false;
}
bool vr_translation_memory_result_fits(yyjson_mut_doc *doc,vr_error *e){
    size_t nodes=0,bytes=0;
    return (doc&&mutable_shape(yyjson_mut_doc_get_root(doc),0U,&nodes,&bytes))||
           fail(e,VR_ERROR_INVALID_ARGUMENT,"translation memory result exceeds aggregate shape or byte budget");
}
yyjson_doc *vr_translation_memory_document(const char *raw,size_t length,vr_error *e){
    if(!raw||!length||length>MEMORY_LIMIT){fail(e,VR_ERROR_INVALID_ARGUMENT,"translation memory exceeds budget");return NULL;}
    vr_json_document *source=NULL;char *canonical=NULL;size_t n=0;
    yyjson_doc *parsed=yyjson_read(raw,length,0);size_t nodes=0;
    if(!parsed||!shape(yyjson_doc_get_root(parsed),0,&nodes)){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"translation memory exceeds shape budget");
        yyjson_doc_free(parsed);return NULL;
    }
    yyjson_doc_free(parsed);parsed=NULL;
    if(vr_json_parse(raw,length,MEMORY_LIMIT,&source,e)&&vr_json_write_canonical(source,MEMORY_LIMIT,&canonical,&n,e)){
        parsed=yyjson_read(canonical,n,0);
        if(!parsed)fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to copy translation memory");
    }
    free(canonical);vr_json_document_free(source);return parsed;
}
bool vr_translation_protect_glossary(const char *raw,size_t length,yyjson_val *glossary,
                                     yyjson_mut_doc **out,vr_error *e){
    *out=NULL;
    catalog g={0};yyjson_doc *parsed=NULL;yyjson_mut_doc *doc=NULL;bool ok=false;
    if(!catalog_read(glossary,&g,e))return false;
    parsed=vr_translation_memory_document(raw,length,e);
    if(!parsed)goto done;
    doc=yyjson_doc_mut_copy(parsed,NULL);if(!doc)goto oom;
    yyjson_val *root=yyjson_doc_get_root(parsed);
    yyjson_mut_val *copy=yyjson_mut_doc_get_root(doc);
    for(unsigned kind=0;kind<2U;kind++){
        const char *key=kind?"characters":"terminology";
        yyjson_val *array=yyjson_obj_get(root,key);
        if(!yyjson_is_arr(array))continue;
        if(yyjson_arr_size(array)>ROW_LIMIT){fail(e,VR_ERROR_INVALID_ARGUMENT,"translation memory rows exceed budget");goto done;}
        yyjson_mut_val *retained=yyjson_mut_arr(doc);
        if(!retained)goto oom;
        size_t i,m;yyjson_val *row;
        yyjson_arr_foreach(array,i,m,row){
            size_t len;const char *term=text_field(row,kind?"name":"source",&len);
            bool covered=false;
            if(!catalog_has(&g,term,len,&covered,e))goto done;
            if(!covered&&!aliases_has(&g,yyjson_obj_get(row,"aliases"),&covered,e))goto done;
            if(!covered){
                yyjson_mut_val *item=yyjson_val_mut_copy(doc,row);
                if(!item||!yyjson_mut_arr_append(retained,item))goto oom;
            }
        }
        yyjson_mut_val *field=yyjson_mut_strcpy(doc,key);
        if(!field||!yyjson_mut_obj_put(copy,field,retained))goto oom;
    }
    if(!vr_translation_memory_result_fits(doc,e))goto done;
    *out=doc;ok=true;goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate protected translation memory");
done:
    catalog_clear(&g);yyjson_doc_free(parsed);
    if(!ok)yyjson_mut_doc_free(doc);
    return ok;
}
