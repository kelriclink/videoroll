#include "videoroll/agent_context_finish_fixture.h"
#include "videoroll/agent_terms_fixture.h"
#include "videoroll/crypto.h"
#include "videoroll/management.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define SAMPLE 3600U
#define BLOCK 5000U
#define PROMPT 12000U
#define SPAN(s) ((vr_agent_finish_span){(s), sizeof(s)-1U})
typedef struct { char *data; size_t length, chars, limit; } buffer;

static bool valid(vr_agent_finish_span s, size_t *bytes) {
    if (!s.data || s.length > VR_AGENT_FINISH_INPUT_LIMIT - *bytes) return false;
    for (int32_t i = 0; i < (int32_t)s.length;) {
        UChar32 cp;
        U8_NEXT((const uint8_t *)s.data, i, (int32_t)s.length, cp);
        if (cp < 0) return false;
    }
    *bytes += s.length;
    return true;
}

static bool start(buffer *b, size_t limit) {
    *b = (buffer){ .data=malloc(4U*limit+1U), .limit=limit };
    return b->data != NULL;
}

static void append(buffer *b, vr_agent_finish_span s, size_t limit) {
    size_t available = b->limit - b->chars;
    if (limit > available) limit = available;
    int32_t i = 0;
    size_t chars = 0U;
    while (i < (int32_t)s.length && chars < limit) {
        UChar32 cp;
        U8_NEXT((const uint8_t *)s.data, i, (int32_t)s.length, cp);
        ++chars; /* already validated UTF-8 or internal constant */
    }
    memcpy(b->data+b->length, s.data, (size_t)i);
    b->length += (size_t)i;
    b->chars += chars;
    b->data[b->length]='\0';
}

bool vr_agent_finish_sample(const vr_agent_finish_span *cues, size_t n, char **out, size_t *length) {
    if (!out || !length) return false;
    *out=NULL; *length=0U;
    if (n > VR_AGENT_FINISH_CUE_LIMIT || (n && !cues)) return false;
    size_t bytes=0U;
    for (size_t i=0; i<n; ++i) if (!valid(cues[i],&bytes)) return false;

    buffer b;
    if (!start(&b,SAMPLE)) return false;
    const size_t begin[]={0U,n>24U?n-24U:0U}, end[]={n<24U?n:24U,n};
    for (size_t pass=0; pass<2U; ++pass) {
        for (size_t i=begin[pass]; i<end[pass] && b.chars<SAMPLE; ++i) {
            size_t off=0U, len=0U;
            if (!vr_management_trim_unicode_space(cues[i].data,cues[i].length,&off,&len)) {
                free(b.data); return false;
            }
            if (!len) continue;
            if (b.length) append(&b,SPAN("\n"),SIZE_MAX);
            append(&b,(vr_agent_finish_span){cues[i].data+off,len},SIZE_MAX);
        }
    }
    b.data[b.length]='\0'; *out=b.data; *length=b.length; return true;
}

/* Consume already projected Value with Rust/serde last-wins repeated keys. */
static bool field(yyjson_val *row,const char *key,yyjson_val **out) {
    *out=NULL;
    if (!yyjson_is_obj(row)) return true;
    if (yyjson_obj_size(row)>256U) return false;
    size_t i,max,n=strlen(key); yyjson_val *k,*v;
    yyjson_obj_foreach(row,i,max,k,v) {
        if (yyjson_get_len(k)==n && !memcmp(yyjson_get_str(k),key,n)) *out=v;
    }
    return true;
}
static vr_agent_finish_span text(yyjson_val *v) {
    return yyjson_is_str(v)?(vr_agent_finish_span){yyjson_get_str(v),yyjson_get_len(v)}:SPAN("");
}
static vr_agent_finish_span mut_text(yyjson_mut_val *v) {
    return yyjson_mut_is_str(v)?(vr_agent_finish_span){yyjson_mut_get_str(v),yyjson_mut_get_len(v)}:SPAN("");
}
static bool rust_space(UChar32 cp) {
    return (cp>=9&&cp<=13)||cp==0x20||cp==0x85||cp==0xa0||cp==0x1680||
           (cp>=0x2000&&cp<=0x200a)||cp==0x2028||cp==0x2029||cp==0x202f||
           cp==0x205f||cp==0x3000;
}
static bool lexical_domain(vr_agent_finish_span s) {
    /* The existing term fixture uses ICU NFKC/whole lowercase for mentions.
     * Explicitly restrict further rather than extrapolate across toolchain
     * Unicode-version differences. Display fields are not normalized. */
    if (s.length>VR_AGENT_FINISH_INPUT_LIMIT) return false;
    for(int32_t i=0;i<(int32_t)s.length;){
        UChar32 cp; U8_NEXT((const uint8_t *)s.data,i,(int32_t)s.length,cp);
        if (!(cp>=0 && cp<=0x7f) && !(cp>=0x4e00&&cp<=0x9fff) && !rust_space(cp))
            return false;
    }
    return true;
}
static bool append_terms(buffer *block,vr_agent_finish_span source,yyjson_val *final) {
    yyjson_val *raw=NULL;
    if (!field(final,"terms",&raw)) return false;
    if (!yyjson_is_arr(raw)||!yyjson_arr_size(raw)) return true;
    if (!lexical_domain(source)) return false;
    size_t n=yyjson_arr_size(raw);
    if(n>60U)n=60U;
    for(size_t i=0;i<n;++i){
        yyjson_val *old=NULL;
        if(!field(yyjson_arr_get(raw,i),"source",&old)||!lexical_domain(text(old)))
            return false;
    }
    yyjson_mut_doc *terms=NULL;
    vr_error error={0};
    if(!vr_agent_terms_fixture(source.data,source.length,final,NULL,&terms,&error))
        return false;
    yyjson_mut_val *accepted=yyjson_mut_obj_get(yyjson_mut_doc_get_root(terms),"accepted");
    if(yyjson_mut_arr_size(accepted)){
        append(block,SPAN("\n【Agent 术语映射（已检查出现在原始字幕中）】\n"),SIZE_MAX);
        size_t i,max; yyjson_mut_val *row;
        yyjson_mut_arr_foreach(accepted,i,max,row){
            append(block,mut_text(yyjson_mut_obj_get(row,"source")),SIZE_MAX);
            append(block,SPAN(" → "),SIZE_MAX);
            append(block,mut_text(yyjson_mut_obj_get(row,"target")),SIZE_MAX);
            append(block,SPAN("\n"),SIZE_MAX);
        }
    }
    yyjson_mut_doc_free(terms); return true;
}
static void uuid_text(vr_agent_finish_id id,char out[37]){
    static const char hex[]="0123456789abcdef";size_t at=0U;
    for(size_t i=0;i<16U;++i){
        if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';
        out[at++]=hex[id.id[i]>>4U];out[at++]=hex[id.id[i]&15U];
    }
    out[at]='\0';
}
static bool seen(const vr_agent_finish_result *r,vr_agent_finish_id id){
    for(size_t i=0;i<r->evidence_count;++i)
        if(!memcmp(r->evidence[i].id,id.id,16U))return true;
    return false;
}
static bool digest(const buffer *b,char out[65]){
    unsigned char h[32]; static const char hex[]="0123456789abcdef";
    if(!vr_crypto_sha256((const unsigned char *)b->data,b->length,h))return false;
    for(size_t i=0;i<32U;++i){out[2U*i]=hex[h[i]>>4U];out[2U*i+1U]=hex[h[i]&15U];}
    out[64]='\0'; return true;
}
void vr_agent_finish_clear(vr_agent_finish_result *out){
    if(!out)return;
    free(out->prompt); memset(out,0,sizeof(*out));
}
bool vr_agent_finish_context(vr_agent_finish_mode mode,vr_agent_finish_span source,yyjson_val *final,
        vr_agent_finish_span base,const vr_agent_finish_id *ids,size_t ni,
        const vr_agent_finish_web *web,size_t nw,const vr_agent_finish_doc *docs,size_t nd,
        vr_agent_finish_result *out){
    if(!out||out->prompt||mode<VR_AGENT_FINISH_MERGE||mode>VR_AGENT_FINISH_PARALLEL||
       ni>VR_AGENT_FINISH_LIST_LIMIT||nw>VR_AGENT_FINISH_LIST_LIMIT||nd>VR_AGENT_FINISH_LIST_LIMIT||
       (ni&&!ids)||(nw&&!web)||(nd&&!docs))return false;
    size_t bytes=0U;
    yyjson_val *raw_summary=NULL;
    if(!field(final,"summary",&raw_summary))return false;
    vr_agent_finish_span summary=text(raw_summary);
    if(!valid(source,&bytes)||!valid(base,&bytes)||!valid(summary,&bytes))return false;
    for(size_t i=0;i<nw;++i)
        if(!valid(web[i].title,&bytes)||!valid(web[i].marker,&bytes)||!valid(web[i].snippet,&bytes))return false;
    for(size_t i=0;i<nd;++i)if(!valid(docs[i].content,&bytes))return false;
    buffer block={0},prompt={0};
    vr_agent_finish_result result={0};
    if(!start(&block,BLOCK)||!start(&prompt,PROMPT))goto fail;
    if(summary.length){
        append(&block,SPAN("\n【Agent 主题摘要（仅参考，不可代替字幕事实）】\n"),SIZE_MAX);
        append(&block,summary,1800U);
    }
    if(!append_terms(&block,source,final))goto fail;
    /* Intermediate block saturates at 5000, above 4000 source budget, so
     * clipping storage early does not alter later eligibility or final text. */
    for(size_t i=0;i<nw&&i<4U;++i){
        size_t available=block.chars<4000U?4000U-block.chars:0U;
        if(available<100U)break;
        char ordinal=(char)('1'+i);
        append(&block,SPAN("\n【公开检索资料 "),SIZE_MAX);
        append(&block,(vr_agent_finish_span){&ordinal,1U},SIZE_MAX);
        append(&block,SPAN("】"),SIZE_MAX);
        append(&block,web[i].title,SIZE_MAX);
        append(&block,SPAN(" ("),SIZE_MAX);
        append(&block,web[i].marker,SIZE_MAX);
        append(&block,SPAN(")："),SIZE_MAX);
        append(&block,web[i].snippet,available<700U?available:700U);
        append(&block,SPAN("\n"),SIZE_MAX);
    }
    append(&prompt,base,SIZE_MAX);
    append(&prompt,(vr_agent_finish_span){block.data,block.length},SIZE_MAX);
    if(ni)memcpy(result.evidence,ids,ni*sizeof(*ids));
    result.evidence_count=ni;
    if(mode!=VR_AGENT_FINISH_MERGE){
        for(size_t i=0;i<nd;++i){
            if(seen(&result,docs[i].id)||result.evidence_count>=50U)continue;
            size_t remaining=PROMPT-prompt.chars;
            if(mode==VR_AGENT_FINISH_PARALLEL&&remaining<100U)break;
            result.evidence[result.evidence_count++]=docs[i].id;
            if(mode==VR_AGENT_FINISH_SERIAL&&remaining<=100U)continue;
            char uuid[37];uuid_text(docs[i].id,uuid);
            append(&prompt,mode==VR_AGENT_FINISH_SERIAL?SPAN("\n[动态检索 "):SPAN("\n[子Agent检索 "),SIZE_MAX);
            append(&prompt,(vr_agent_finish_span){uuid,36U},SIZE_MAX);
            append(&prompt,SPAN("] "),SIZE_MAX);
            size_t limit=remaining-80U;
            append(&prompt,docs[i].content,limit<650U?limit:650U);
        }
    }
    if(!digest(&prompt,result.digest))goto fail;
    result.prompt=prompt.data;result.prompt_length=prompt.length;
    *out=result;free(block.data);return true;
fail:
    free(block.data);free(prompt.data);return false;
}
