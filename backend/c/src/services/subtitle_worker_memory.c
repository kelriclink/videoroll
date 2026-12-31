#define _POSIX_C_SOURCE 200809L
#include "subtitle_worker_memory.h"
#include "translation_quality_internal.h"
#include "videoroll/management.h"

#include <math.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

enum { CANDIDATES=400, FUZZY_LIMIT=256, MEMORY_ROWS=50, EXAMPLES=6 };

static bool memory_error(vr_error *error,vr_error_code code,const char *message){
    vr_error_set(error,code,"%s",message);return false;
}

static size_t take(const char *s,size_t n,size_t limit){
    size_t i=0;
    while(i<n&&limit--){
        i++;
        while(i<n&&U8_IS_TRAIL((uint8_t)s[i]))i++;
    }
    return i;
}

static char *copy_prefix(const char *s,size_t limit){return strndup(s,take(s,strlen(s),limit));}

static size_t scalars(const char *text,size_t n,UChar32 out[FUZZY_LIMIT]){
    size_t count=0;
    for(int32_t i=0;i<(int32_t)n;){
        if(count==FUZZY_LIMIT)return FUZZY_LIMIT+1;
        UChar32 cp;
        U8_NEXT((const uint8_t *)text,i,(int32_t)n,cp);
        if(cp<0)return FUZZY_LIMIT+1;
        out[count++]=cp;
    }
    return count;
}

/* Match longest contiguous blocks using the earliest pair on ties.
 * The explicit stack has at most one entry per matched scalar. */
static double similarity(const UChar32 *a,size_t an,const UChar32 *b,size_t bn){
    typedef struct {size_t al,ah,bl,bh;} span;
    span pending[FUZZY_LIMIT];
    size_t top=0,total=0;
    pending[top++]=(span){0,an,0,bn};
    while(top){
        span r=pending[--top];
        size_t prev[FUZZY_LIMIT+1]={0},best=0,ai=0,bi=0;
        for(size_t i=r.al;i<r.ah;i++){
            size_t diagonal=0;
            for(size_t j=r.bl;j<r.bh;j++){
                size_t *cell=&prev[j-r.bl+1],old=*cell;
                *cell=a[i]==b[j]?diagonal+1:0;
                if(*cell>best){best=*cell;ai=i+1-best;bi=j+1-best;}
                diagonal=old;
            }
        }
        if(!best)continue;
        total+=best;
        if(ai>r.al&&bi>r.bl)pending[top++]=(span){r.al,ai,r.bl,bi};
        if(ai+best<r.ah&&bi+best<r.bh)pending[top++]=(span){ai+best,r.ah,bi+best,r.bh};
    }
    return 2.0*(double)total/(double)(an+bn);
}

typedef struct {
    const char *source,*norm,*target;
    size_t source_bytes,target_bytes,source_chars,norm_bytes;
    UChar32 codepoints[FUZZY_LIMIT];
    size_t n;
    bool same;
} candidate;

typedef struct {double score;size_t cue;const candidate *item;} match;

static bool better_local(match a,match b){
    if(!b.item||a.score!=b.score)return a.score>b.score;
    if(a.item->same!=b.item->same)return a.item->same;
    return a.item->source_chars<b.item->source_chars;
}

static int compare_match(const void *a,const void *b){
    const match *x=a,*y=b;
    if(x->score!=y->score)return x->score>y->score?-1:1;
    if(x->cue!=y->cue)return x->cue<y->cue?-1:1;
    /* Pointers refer to one array in database order. */
    if(x->item==y->item)return 0;
    if(better_local(*x,*y))return -1;
    if(better_local(*y,*x))return 1;
    return x->item<y->item?-1:1;
}

static bool add_example(yyjson_mut_doc *d,yyjson_mut_val *out,match m,size_t start){
    yyjson_mut_val *row=yyjson_mut_obj(d),*blocks=NULL;
    const candidate *c=m.item;
    return row&&yyjson_mut_obj_add_strncpy(d,row,"source",c->source,c->source_bytes)&&
        yyjson_mut_obj_add_strncpy(d,row,"target",c->target,c->target_bytes)&&
        yyjson_mut_obj_add_real(d,row,"similarity",round(m.score*10000.0)/10000.0)&&
        yyjson_mut_obj_add_str(d,row,"scope",c->same?"same_task":"approved_global")&&
        (blocks=yyjson_mut_obj_add_arr(d,row,"applies_to_blocks"))&&
        yyjson_mut_arr_add_uint(d,blocks,start+m.cue+1)&&yyjson_mut_arr_append(out,row);
}

yyjson_doc *vr_subtitle_memory_recall(vr_db_pool *db,const char *task,const char *lang,
    const char *domain,const vr_translation_rows *batch,size_t start,vr_error *e){
    static const char query[]="SELECT left(source_text,240),left(source_norm,4001),left(target_text,8001),"
        " task_id=$1::uuid,char_length(source_text) FROM translation_memory_entries WHERE target_lang=$2"
        " AND (task_id=$1::uuid OR status='approved') AND (task_id=$1::uuid OR $4='' OR domain='' OR domain=$4)"
        " ORDER BY (source_norm=ANY(ARRAY(SELECT jsonb_array_elements_text($3::jsonb)))) DESC,"
        " (task_id=$1::uuid) DESC NULLS LAST,(status='approved') DESC,updated_at DESC,id LIMIT 400";
    normalized norms[MEMORY_ROWS]={0},seen[EXAMPLES]={0};
    match ranked[MEMORY_ROWS*2],chosen[EXAMPLES];
    size_t count=0,accepted=0,budget=24000000;
    candidate *items=NULL;
    vr_db_result *r=NULL;
    yyjson_doc *result=NULL;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *array=d?yyjson_mut_arr(d):NULL;
    char *raw=NULL,*language=copy_prefix(lang,16),*topic=copy_prefix(domain,500);
    if(batch->count>MEMORY_ROWS||!array||!language||!topic)goto done;
    yyjson_mut_doc_set_root(d,array);
    for(size_t i=0;i<batch->count;i++){
        vr_translation_row row=batch->rows[i];
        if(!vr_quality_normalize(row.text,row.length,true,&norms[i],e)||
            !yyjson_mut_arr_add_strn(d,array,norms[i].text,norms[i].length))goto done;
    }
    raw=yyjson_mut_write(d,0,NULL);
    if(!raw||!vr_db_query_params(db,query,4,(const char *const[]){task,language,raw,topic},&r,e))goto done;
    size_t n=vr_db_result_rows(r);
    if(n>CANDIDATES||!(items=calloc(n?n:1,sizeof(*items))))goto done;
    for(size_t i=0;i<n;i++){
        candidate *c=&items[i];
        size_t size=0,first=0,trimmed=0;
        c->source=vr_db_result_value(r,i,0,&c->source_bytes);
        c->norm=vr_db_result_value(r,i,1,&c->norm_bytes);
        c->target=vr_db_result_value(r,i,2,&size);
        const char *same=vr_db_result_value(r,i,3,NULL),*chars=vr_db_result_value(r,i,4,NULL);
        if(!c->source||!c->norm_bytes||!c->target||!chars||
           !vr_management_trim_unicode_space(c->target,size,&first,&trimmed)||!trimmed)continue;
        c->source_chars=strtoul(chars,NULL,10);
        c->same=same&&*same=='t';
        c->target_bytes=take(c->target,size,240);
        c->n=scalars(c->norm,c->norm_bytes,c->codepoints);
    }
    for(size_t i=0;i<batch->count;i++){
        if(!norms[i].length)continue;
        UChar32 points[FUZZY_LIMIT];
        size_t len=scalars(norms[i].text,norms[i].length,points);
        match local[2]={0};
        for(size_t j=0;j<n;j++){
            const candidate *c=&items[j];
            if(!c->n)continue;
            double threshold=len<12?(c->same?0.85:0.92):(c->same?0.58:0.78),score;
            if(norms[i].length==c->norm_bytes&&!memcmp(norms[i].text,c->norm,c->norm_bytes))score=1.0;
            else{
                if(len>FUZZY_LIMIT||c->n>FUZZY_LIMIT||len*c->n>budget||
                    2.0*(double)(len<c->n?len:c->n)/(double)(len+c->n)<threshold)continue;
                budget-=len*c->n;
                score=similarity(points,len,c->codepoints,c->n);
            }
            if(score<threshold)continue;
            match m={score,i,c};
            if(better_local(m,local[0])){local[1]=local[0];local[0]=m;}
            else if(better_local(m,local[1]))local[1]=m;
        }
        for(size_t j=0;j<2&&local[j].item;j++)ranked[count++]=local[j];
    }
    qsort(ranked,count,sizeof(*ranked),compare_match);
    yyjson_mut_val *out=yyjson_mut_arr(d);
    if(!out)goto done;
    for(size_t i=0;i<count&&accepted<EXAMPLES;i++){
        const candidate *c=ranked[i].item;
        normalized key={0};
        if(!vr_quality_normalize(c->source,c->source_bytes,true,&key,e))goto done;
        bool duplicate=false;
        for(size_t j=0;j<accepted;j++){
            const candidate *prior=chosen[j].item;
            if(ranked[i].cue==chosen[j].cue&&key.length==seen[j].length&&
                !memcmp(key.text,seen[j].text,key.length)&&c->target_bytes==prior->target_bytes&&
                !memcmp(c->target,prior->target,c->target_bytes)){duplicate=true;break;}
        }
        if(duplicate){vr_quality_normalized_clear(&key);continue;}
        chosen[accepted]=ranked[i];seen[accepted++]=key;
        if(!add_example(d,out,ranked[i],start))goto done;
    }
    result=yyjson_mut_val_imut_copy(out,NULL);
done:
    for(size_t i=0;i<MEMORY_ROWS;i++)vr_quality_normalized_clear(&norms[i]);
    for(size_t i=0;i<accepted;i++)vr_quality_normalized_clear(&seen[i]);
    free(items);free(raw);free(language);free(topic);vr_db_result_free(r);yyjson_mut_doc_free(d);
    if(!result&&e->code==VR_ERROR_NONE)memory_error(e,VR_ERROR_INTERNAL,"cannot recall subtitle translation memory");
    return result;
}

static bool memory_id(const char *task,const char *lang,const char *norm,char out[37]){
    static const unsigned char ns[]={0x35,0xa1,0x4a,0xca,0xeb,0xce,0x46,0xa0,0x96,0xa1,0xba,0xe6,0xb3,0x0d,0x83,0xe1};
    static const char prefix[]="videoroll-translation-memory|";
    EVP_MD_CTX *ctx=EVP_MD_CTX_new();
    unsigned char d[EVP_MAX_MD_SIZE];
    unsigned n=0;
    bool ok=ctx&&EVP_DigestInit_ex(ctx,EVP_sha1(),NULL)==1&&EVP_DigestUpdate(ctx,ns,sizeof(ns))==1&&
        EVP_DigestUpdate(ctx,prefix,sizeof(prefix)-1)==1&&EVP_DigestUpdate(ctx,task,strlen(task))==1&&
        EVP_DigestUpdate(ctx,"|",1)==1&&EVP_DigestUpdate(ctx,lang,strlen(lang))==1&&
        EVP_DigestUpdate(ctx,"|",1)==1&&EVP_DigestUpdate(ctx,norm,strlen(norm))==1&&
        EVP_DigestFinal_ex(ctx,d,&n)==1&&n==20;
    EVP_MD_CTX_free(ctx);
    if(!ok)return false;
    d[6]=(unsigned char)((d[6]&0x0fU)|0x50U);
    d[8]=(unsigned char)((d[8]&0x3fU)|0x80U);
    return snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        d[0],d[1],d[2],d[3],d[4],d[5],d[6],d[7],d[8],d[9],d[10],d[11],d[12],d[13],d[14],d[15])==36;
}

static bool stage_entry(yyjson_mut_doc *d,yyjson_mut_val *a,const char *task,const char *lang,
    const char *source,const char *target,vr_error *e){
    size_t sn=strlen(source),tn=strlen(target),first=0,len=0;
    if(!vr_management_trim_unicode_space(target,tn,&first,&len))return false;
    if(!len)return true;
    target+=first;tn=take(target,len,8000);
    normalized norm;
    if(!vr_quality_normalize(source,sn,true,&norm,e))return false;
    bool ok=true;
    if(norm.length){
        char id[37];
        yyjson_mut_val *o=yyjson_mut_arr(d);
        ok=vr_management_trim_unicode_space(source,sn,&first,&len)&&memory_id(task,lang,norm.text,id)&&o&&
            yyjson_mut_arr_add_strcpy(d,o,id)&&yyjson_mut_arr_add_strncpy(d,o,source+first,take(source+first,len,8000))&&
            yyjson_mut_arr_add_strncpy(d,o,norm.text,norm.length)&&yyjson_mut_arr_add_strncpy(d,o,target,tn)&&yyjson_mut_arr_append(a,o);
    }
    vr_quality_normalized_clear(&norm);return ok;
}

bool vr_subtitle_memory_store(vr_db_transaction *tx,const vr_subtitle_execution *s,vr_error *e){
    const char *task=s->lease.task_id,*lang=s->profile.target,*domain=s->pending_memory.domain;
    const vr_asr_overlap_cue *source=s->pending_memory.source,*target=s->pending_memory.target;
    size_t count=s->pending_memory.count;
    static const char query[]="INSERT INTO translation_memory_entries(id,source_text,source_norm,target_text,target_lang,"
        "domain,task_id,subtitle_job_id,source_kind,status,quality_score,usage_count)"
        " SELECT DISTINCT ON (value->>0) (value->>0)::uuid,"
        " first_value(value->>1) OVER (PARTITION BY value->>0 ORDER BY ordinality),value->>2,value->>3,"
        " $2,$3,$1::uuid,$5::uuid,'machine','machine',0,0"
        " FROM jsonb_array_elements($4::jsonb) WITH ORDINALITY ORDER BY value->>0,ordinality DESC"
        " ON CONFLICT(id) DO UPDATE SET target_text=EXCLUDED.target_text,domain=EXCLUDED.domain,"
        " subtitle_job_id=EXCLUDED.subtitle_job_id,updated_at=now()"
        " WHERE translation_memory_entries.status='machine' AND translation_memory_entries.source_kind='machine'";
    char *language=copy_prefix(lang,16),*topic=copy_prefix(domain,500);
    bool ok=language&&topic;
    for(size_t i=0;ok&&i<count;){
        yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
        yyjson_mut_val *a=d?yyjson_mut_arr(d):NULL;
        ok=a!=NULL;
        size_t last=count-i<128?count:i+128;
        for(;ok&&i<last;i++)ok=stage_entry(d,a,task,lang,source[i].text,target[i].text,e);
        if(ok&&yyjson_mut_arr_size(a)){
            vr_db_result *r=NULL;
            yyjson_mut_doc_set_root(d,a);
            char *raw=yyjson_mut_write(d,0,NULL);
            ok=raw&&vr_db_transaction_query(tx,query,5,(const char *const[]){task,language,topic,raw,s->lease.job_id},&r,e);
            free(raw);vr_db_result_free(r);
        }
        yyjson_mut_doc_free(d);
    }
    free(language);free(topic);
    if(!ok&&e->code==VR_ERROR_NONE)memory_error(e,VR_ERROR_INTERNAL,"cannot store subtitle translation memory");
    return ok;
}
