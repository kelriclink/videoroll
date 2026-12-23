#include "videoroll/translation_quality.h"
#include "videoroll/management.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/ustring.h>
#include <unicode/unorm2.h>
#include <unicode/utf8.h>
#include <unicode/utf16.h>

#define QUALITY_INPUT_MAX (64U*1024U)
#define QUALITY_NORM_MAX (1024U*1024U)
#define QUALITY_ROWS_MAX 1024U
#define NUMBER_BYTES 128U
typedef struct {char *text;size_t length,cap,chars;} normalized;
typedef struct {char (*items)[NUMBER_BYTES];size_t count,cap;} numbers;
static bool fail(vr_error *e,vr_error_code code,const char *message){
    vr_error_set(e,code,"%s",message);return false;
}
static void clear_norm(normalized *s){free(s->text);memset(s,0,sizeof(*s));}
static bool add_codepoint(normalized *out,UChar32 cp,vr_error *e){
    uint8_t encoded[4];int32_t n=0;UBool error=false;
    if(cp<0)return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid subtitle scalar");
    U8_APPEND(encoded,n,4,(uint32_t)cp,error);
    if(error||out->length+(size_t)n>QUALITY_NORM_MAX)return fail(e,VR_ERROR_INVALID_ARGUMENT,"normalized subtitle exceeds budget");
    size_t need=out->length+(size_t)n+1U;
    if(need>out->cap){
        size_t cap=out->cap?out->cap:32U;
        while(cap<need)cap*=2U;
        char *text=realloc(out->text,cap);
        if(!text)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to normalize subtitle");
        out->text=text;out->cap=cap;
    }
    memcpy(out->text+out->length,encoded,(size_t)n);out->length+=(size_t)n;out->text[out->length]=0;out->chars++;
    return true;
}
static bool add_normalized(normalized *out,UChar32 cp,bool context,bool *space,vr_error *e){
    size_t limit=context?4000U:SIZE_MAX;
    if(u_isUWhiteSpace(cp)){if(out->length)*space=true;return true;}
    if(out->chars>=limit)return true;
    if(*space){if(!add_codepoint(out,' ',e))return false;*space=false;}
    if(out->chars>=limit)return true;
    if(context&&cp==0x00df){
        if(!add_codepoint(out,'s',e))return false;
        return out->chars>=limit||add_codepoint(out,'s',e);
    }
    if(context&&cp==0x03c2)cp=0x03c3;
    return add_codepoint(out,cp,e);
}
static UChar32 next_scalar(const UChar *s,int32_t n,int32_t *i){
    UChar first=s[(*i)++];
    if(U16_IS_LEAD(first)){
        if(*i>=n||!U16_IS_TRAIL(s[*i]))return -1;
        UChar trail=s[(*i)++];
        return (UChar32)U16_GET_SUPPLEMENTARY(first,trail);
    }
    return U16_IS_TRAIL(first)?-1:(UChar32)first;
}
static bool normalize(const char *text,size_t length,bool context,normalized *out,vr_error *e){
    memset(out,0,sizeof(*out));
    if(!text||length>QUALITY_INPUT_MAX)return fail(e,VR_ERROR_INVALID_ARGUMENT,"subtitle text exceeds quality budget");
    UErrorCode status=U_ZERO_ERROR;int32_t source_n=0;
    u_strFromUTF8(NULL,0,&source_n,text,(int32_t)length,&status);
    if(U_FAILURE(status)&&status!=U_BUFFER_OVERFLOW_ERROR)return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid subtitle UTF-8");
    UChar *source=malloc(((size_t)source_n+1U)*sizeof(*source)),*nfkc=NULL;
    if(!source)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to normalize subtitle");
    bool ok=false;status=U_ZERO_ERROR;
    u_strFromUTF8(source,source_n+1,&source_n,text,(int32_t)length,&status);
    const UNormalizer2 *normalizer=unorm2_getNFKCInstance(&status);
    if(U_FAILURE(status))goto invalid;
    status=U_ZERO_ERROR;
    int32_t nn=unorm2_normalize(normalizer,source,source_n,NULL,0,&status);
    if((U_FAILURE(status)&&status!=U_BUFFER_OVERFLOW_ERROR)||nn<0||(size_t)nn>QUALITY_NORM_MAX)goto invalid;
    nfkc=malloc(((size_t)nn+1U)*sizeof(*nfkc));
    if(!nfkc)goto oom;
    status=U_ZERO_ERROR;
    nn=unorm2_normalize(normalizer,source,source_n,nfkc,nn+1,&status);
    if(U_FAILURE(status))goto invalid;
    bool space=false;
    for(int32_t i=0;i<nn;){
        int32_t start=i;UChar32 cp=next_scalar(nfkc,nn,&i);
        if(cp<0)goto invalid;
        /* Rust flat_map(char::to_lowercase) operates on each Unicode scalar,
         * not context-sensitive whole-string final sigma. ICU one-scalar
         * lower in root locale retains expansions such as capital dotted I. */
        UChar lower[8];status=U_ZERO_ERROR;
        int32_t ln=u_strToLower(lower,8,nfkc+start,i-start,"",&status);
        if(U_FAILURE(status)||ln<0||ln>8)goto invalid;
        for(int32_t j=0;j<ln;){UChar32 c=next_scalar(lower,ln,&j);if(c<0)goto invalid;
            if(!add_normalized(out,c,context,&space,e))goto done;}
        if(context&&out->chars>=4000U)break;
    }
    if(!out->text){
        out->text=calloc(1,1);if(!out->text)goto oom;out->cap=1U;
    }
    ok=true;goto done;
invalid:
    fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid or oversized normalized subtitle");goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to normalize subtitle");
done:
    free(source);free(nfkc);if(!ok)clear_norm(out);return ok;
}
static bool digit(unsigned char c){return c>='0'&&c<='9';}
static bool alpha(unsigned char c){return (c>='a'&&c<='z')||(c>='A'&&c<='Z');}
static bool alnum(unsigned char c){return alpha(c)||digit(c);}
static bool canonical_number(const char *token,size_t n,size_t scale,char out[NUMBER_BYTES]){
    if(!n||n>96U||scale>12U)return false;
    char sign=token[0]=='-'||token[0]=='+'?token[0]:0;
    while(n&&(*token=='-'||*token=='+')){token++;n--;}
    if(!n)return false;
    size_t dot=SIZE_MAX,comma=SIZE_MAX;
    for(size_t i=0;i<n;i++){if(token[i]=='.')dot=i;else if(token[i]==',')comma=i;}
    char decimal=0,group=0;
    if(dot!=SIZE_MAX&&comma!=SIZE_MAX){decimal=dot>comma?'.':',';group=dot>comma?',':'.';}
    else if(dot!=SIZE_MAX||comma!=SIZE_MAX){
        char sep=dot!=SIZE_MAX?'.':',';
        size_t groups=0,first=0,previous=0;bool all_three=true;
        for(size_t i=0;i<=n;i++)if(i==n||token[i]==sep){
            if(!groups)first=i;else if(i-previous!=3U)all_three=false;
            groups++;previous=i+1U;
        }
        if((groups>2U&&all_three)||(groups==2U&&all_three&&first&&!(first==1U&&token[0]=='0')))
            group=sep;
        else decimal=sep;
    }
    char digits[NUMBER_BYTES];size_t used=0,integer=0;bool point=false;
    for(size_t i=0;i<n;i++){
        char c=token[i];
        if(group&&c==group)continue;
        if(decimal&&c==decimal){if(point)return false;point=true;integer=used;continue;}
        if(!digit((unsigned char)c))return false;
        digits[used++]=c;
    }
    if(!point)integer=used;
    if(!integer)return false;
    size_t at=integer+scale;
    while(used<at)digits[used++]='0';
    size_t a=0,b=used;
    while(a<at&&digits[a]=='0')a++;
    while(b>at&&digits[b-1U]=='0')b--;
    size_t out_n=0;
    if(sign)out[out_n++]=sign;
    if(a==at)out[out_n++]='0';
    else{memcpy(out+out_n,digits+a,at-a);out_n+=at-a;}
    if(b>at){out[out_n++]='.';memcpy(out+out_n,digits+at,b-at);out_n+=b-at;}
    out[out_n]=0;return true;
}
static bool add_number(numbers *set,const char *value,vr_error *e){
    if(set->count>=QUALITY_NORM_MAX/2U)return fail(e,VR_ERROR_INVALID_ARGUMENT,"numeric warning set exceeds budget");
    if(set->count==set->cap){
        size_t cap=set->cap?set->cap*2U:32U;
        void *p=realloc(set->items,cap*sizeof(*set->items));
        if(!p)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to collect subtitle numbers");
        set->items=p;set->cap=cap;
    }
    memcpy(set->items[set->count++],value,strlen(value)+1U);return true;
}
static int compare(const void *a,const void *b){return strcmp(a,b);}
static void sort_unique(numbers *set){
    if(set->count>1U)qsort(set->items,set->count,sizeof(*set->items),compare);
    size_t out=0;
    for(size_t i=0;i<set->count;i++)if(!out||strcmp(set->items[i],set->items[out-1U])){
        if(i!=out)memcpy(set->items[out],set->items[i],strlen(set->items[i])+1U);
        out++;
    }
    set->count=out;
}
static bool contains_number(const numbers *set,const char *value){
    return set->count&&bsearch(value,set->items,set->count,sizeof(*set->items),compare)!=NULL;
}
static size_t scale_for(const char *tail,size_t n){
    while(n&&*tail==' '){tail++;n--;}
    if(n>=3U&&!memcmp(tail,"万",3U))return 4U;
    if(n>=3U&&(!memcmp(tail,"亿",3U)||!memcmp(tail,"億",3U)))return 8U;
    if(n>=3U&&!memcmp(tail,"兆",3U))return 12U;
    static const char *const names[]={"thousand","million","billion","trillion"};
    for(size_t i=0;i<4U;i++){
        size_t len=strlen(names[i]);
        if(n>=len&&!memcmp(tail,names[i],len)&&(n==len||(!alnum((unsigned char)tail[len])&&tail[len]!='_')))
            return (i+1U)*3U;
    }
    return 0;
}
static bool collect_numbers(const normalized *s,bool source,numbers *values,numbers *ids,vr_error *e){
    const char *text=s->text;size_t n=s->length;
    for(size_t i=0;i<n;){
        size_t start=i;
        if((text[i]=='+'||text[i]=='-')&&i+1U<n&&digit((unsigned char)text[i+1U]))i++;
        if(!digit((unsigned char)text[i])){i++;continue;}
        while(i<n&&(digit((unsigned char)text[i])||
                    ((text[i]=='.'||text[i]==',')&&i+1U<n&&digit((unsigned char)text[i+1U]))))i++;
        bool identifier=text[start]=='-'&&start>0U&&alpha((unsigned char)text[start-1U]);
        size_t actual=start+(identifier?1U:0U);
        size_t scale=scale_for(text+i,n-i);
        char value[NUMBER_BYTES];
        if(canonical_number(text+actual,i-actual,scale,value)&&!add_number(values,value,e))return false;
        if(!source||!scale){
            if(canonical_number(text+actual,i-actual,0,value)){
                if(identifier&&source&&!add_number(ids,value,e))return false;
                if(!add_number(values,value,e))return false;
            }
        }
    }
    sort_unique(values);sort_unique(ids);return true;
}
static bool missing(yyjson_mut_doc *doc,yyjson_mut_val *array,const normalized *source,const normalized *target,vr_error *e){
    numbers a={0},b={0},ids={0},unused={0};bool ok=false;
    if(!collect_numbers(source,true,&a,&ids,e)||!collect_numbers(target,false,&b,&unused,e))goto done;
    for(size_t i=0;i<a.count&&yyjson_mut_arr_size(array)<12U;i++){
        const char *value=a.items[i];
        if(contains_number(&b,value))continue;
        if(contains_number(&ids,value)){
            char signed_value[NUMBER_BYTES];size_t n=strlen(value);
            if(n+2U<=sizeof(signed_value)){
                signed_value[0]='-';memcpy(signed_value+1U,value,n+1U);
                if(contains_number(&b,signed_value))continue;
            }
        }
        yyjson_mut_val *v=yyjson_mut_strcpy(doc,value);
        if(!v||!yyjson_mut_arr_append(array,v)){fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate numeric warnings");goto done;}
    }
    ok=true;
done:
    free(a.items);free(b.items);free(ids.items);free(unused.items);return ok;
}
bool vr_translation_missing_numbers(const char *source,size_t sn,const char *target,size_t tn,yyjson_mut_doc **out,vr_error *e){
    *out=NULL;normalized s={0},t={0};yyjson_mut_doc *d=NULL;bool ok=false;
    if(!normalize(source,sn,false,&s,e)||!normalize(target,tn,false,&t,e))goto done;
    d=yyjson_mut_doc_new(NULL);yyjson_mut_val *array=d?yyjson_mut_arr(d):NULL;
    if(!array){fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate numeric warnings");goto done;}
    yyjson_mut_doc_set_root(d,array);
    if(!missing(d,array,&s,&t,e))goto done;
    *out=d;ok=true;
done:
    clear_norm(&s);clear_norm(&t);if(!ok)yyjson_mut_doc_free(d);return ok;
}
static bool valid_rows(const vr_translation_rows *r){
    if(!r||r->count>QUALITY_ROWS_MAX||(r->count&&!r->rows))return false;
    size_t total=0;
    for(size_t i=0;i<r->count;i++){
        size_t n=r->rows[i].length;
        if((!r->rows[i].text&&n)||n>QUALITY_INPUT_MAX||n>16U*1024U*1024U-total)return false;
        total+=n;
    }
    return true;
}
static bool norm_equal(const normalized *a,const normalized *b){
    return a->length==b->length&&!memcmp(a->text,b->text,a->length);
}
static bool norm_contains(const normalized *hay,const normalized *needle){
    if(needle->length>hay->length)return false;
    for(size_t i=0;i<=hay->length-needle->length;i++)if(!memcmp(hay->text+i,needle->text,needle->length))return true;
    return false;
}
static bool same_string(yyjson_val *v,const char *s){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));
}
static yyjson_mut_val *issue(yyjson_mut_doc *doc,yyjson_mut_val *array,uint64_t index,const char *type,const char *severity){
    yyjson_mut_val *o=yyjson_mut_obj(doc);
    if(!o||!yyjson_mut_obj_add_uint(doc,o,"idx",index)||!yyjson_mut_obj_add_str(doc,o,"type",type)||
       !yyjson_mut_obj_add_str(doc,o,"severity",severity)||!yyjson_mut_arr_append(array,o))return NULL;
    return o;
}
bool vr_translation_quality_issues(const vr_translation_rows *source,const vr_translation_rows *target,
                                    yyjson_val *constraints,yyjson_mut_doc **out,vr_error *e){
    *out=NULL;
    if(!valid_rows(source)||!valid_rows(target)||(yyjson_is_arr(constraints)&&yyjson_arr_size(constraints)>160U))
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid subtitle quality rows or constraints");
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *array=d?yyjson_mut_arr(d):NULL;
    if(!array){yyjson_mut_doc_free(d);return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate subtitle quality issues");}
    yyjson_mut_doc_set_root(d,array);
    normalized prev_s={0},prev_t={0};
    normalized *targets=calloc(target->count?target->count:1U,sizeof(*targets));bool ok=false;
    if(!targets)goto oom;
    size_t count=source->count<target->count?source->count:target->count;
    size_t normalized_total=0;
    for(size_t i=0;i<target->count;i++){
        const vr_translation_row *r=&target->rows[i];
        if(!normalize(r->text?r->text:"",r->length,false,&targets[i],e))goto done;
        if(targets[i].length>32U*1024U*1024U-normalized_total){fail(e,VR_ERROR_INVALID_ARGUMENT,"normalized subtitle quality batch exceeds budget");goto done;}
        normalized_total+=targets[i].length;
    }
    for(size_t i=0;i<count;i++){
        const vr_translation_row *s=&source->rows[i],*t=&target->rows[i];
        normalized full_s={0},ctx_s={0},ctx_t={0};
        if(!normalize(s->text?s->text:"",s->length,false,&full_s,e)||
           !normalize(s->text?s->text:"",s->length,true,&ctx_s,e)||
           !normalize(t->text?t->text:"",t->length,true,&ctx_t,e)){
            clear_norm(&full_s);clear_norm(&ctx_s);clear_norm(&ctx_t);goto done;
        }
        yyjson_mut_val *expected=yyjson_mut_arr(d);
        if(!expected||!missing(d,expected,&full_s,&targets[i],e)){
            clear_norm(&full_s);clear_norm(&ctx_s);clear_norm(&ctx_t);goto done;
        }
        clear_norm(&full_s);
        if(yyjson_mut_arr_size(expected)){
            yyjson_mut_val *o=issue(d,array,i+1U,"number_mismatch","warning");
            if(!o||!yyjson_mut_obj_add_val(d,o,"expected",expected)){clear_norm(&ctx_s);clear_norm(&ctx_t);goto oom;}
        }
        if(i&&!norm_equal(&prev_s,&ctx_s)&&norm_equal(&prev_t,&ctx_t)&&ctx_t.chars>=2U&&ctx_s.chars>=3U&&prev_s.chars>=3U){
            yyjson_mut_val *a=issue(d,array,i,"adjacent_duplicate_translation","warning");
            yyjson_mut_val *b=issue(d,array,i+1U,"adjacent_duplicate_translation","warning");
            if(!a||!b||!yyjson_mut_obj_add_uint(d,a,"neighbor_idx",i+1U)||!yyjson_mut_obj_add_uint(d,b,"neighbor_idx",i)){
                clear_norm(&ctx_s);clear_norm(&ctx_t);goto oom;
            }
        }
        clear_norm(&prev_s);clear_norm(&prev_t);prev_s=ctx_s;prev_t=ctx_t;
    }
    for(size_t i=0;i<source->count;i++){
        size_t trimmed=0,start=0;
        if(i<target->count){
            const vr_translation_row *r=&target->rows[i];
            if(!vr_management_trim_unicode_space(r->text?r->text:"",r->length,&start,&trimmed))goto done;
        }
        if(!trimmed&&!issue(d,array,i+1U,"empty_translation","error"))goto oom;
    }
    size_t i,n;yyjson_val *c;
    yyjson_arr_foreach(constraints,i,n,c){
        yyjson_val *value=yyjson_obj_get(c,"target");const char *expected=yyjson_get_str(value);
        size_t en=expected?yyjson_get_len(value):0;expected=expected?expected:"";
        bool hard=same_string(yyjson_obj_get(c,"mode"),"hard");
        yyjson_val *ids=yyjson_obj_get(c,"applies_to_blocks");
        if(en>240U*4U||(yyjson_is_arr(ids)&&yyjson_arr_size(ids)>QUALITY_ROWS_MAX)){
            fail(e,VR_ERROR_INVALID_ARGUMENT,"subtitle quality constraint exceeds budget");goto done;
        }
        normalized needle={0};
        if(!normalize(expected,en,false,&needle,e))goto done;
        size_t j,m;yyjson_val *id;
        yyjson_arr_foreach(ids,j,m,id){
            if(!yyjson_is_uint(id))continue;
            uint64_t value_id=yyjson_get_uint(id),index=value_id?value_id-1U:0U;
            if(index<target->count&&norm_contains(&targets[(size_t)index],&needle))continue;
            yyjson_mut_val *o=issue(d,array,value_id,hard?"hard_term_missing":"preferred_term_missing",hard?"error":"warning");
            yyjson_val *sv=yyjson_obj_get(c,"source");
            yyjson_mut_val *span=sv?yyjson_val_mut_copy(d,sv):yyjson_mut_null(d);
            if(!o||!span||!yyjson_mut_obj_add_val(d,o,"source_span",span)||
               !yyjson_mut_obj_add_val(d,o,"expected",yyjson_mut_strncpy(d,expected,en))){clear_norm(&needle);goto oom;}
        }
        clear_norm(&needle);
    }
    *out=d;ok=true;goto done;
oom:
    fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate subtitle quality issues");
done:
    clear_norm(&prev_s);clear_norm(&prev_t);
    if(targets){for(size_t k=0;k<target->count;k++)clear_norm(&targets[k]);free(targets);}
    if(!ok)yyjson_mut_doc_free(d);
    return ok;
}
bool vr_translation_quality_blocking(yyjson_val *issues){
    size_t i,n;yyjson_val *v;
    yyjson_arr_foreach(issues,i,n,v)if(same_string(yyjson_obj_get(v,"severity"),"error")&&!same_string(yyjson_obj_get(v,"type"),"number_mismatch"))return true;
    return false;
}
