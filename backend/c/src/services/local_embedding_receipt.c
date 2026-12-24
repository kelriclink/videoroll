#include "videoroll/local_embedding_receipt.h"
#include "videoroll/subtitle_embedding_vector.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#define TEXT_CAP 65536U
#define META_CAP 4096U
#define SPECIMEN_NODES 8192U
#define SPECIMEN_BYTES (1024U*1024U)
static vr_local_embedding_result fail(unsigned s,const char *d){return(vr_local_embedding_result){s,d,NULL};}
#define HOLD() return fail(0U,"fixture hold")
static bool valid(vr_embedding_specimen s,size_t cap){return s.len<=cap&&(s.text||!s.len);}
static bool space(UChar32 cp){return(cp>=9&&cp<=13)||cp==32||cp==0x85||cp==0xa0||cp==0x1680||
    (cp>=0x2000&&cp<=0x200a)||cp==0x2028||cp==0x2029||cp==0x202f||cp==0x205f||cp==0x3000;}
static bool trim(vr_embedding_specimen *s,size_t *count){
    int32_t i=0,a=-1,b=0,n=(int32_t)s->len;size_t seen=0,first=0,last=0;
    while(i<n){int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s->text,i,n,cp);
        if(cp<0)return false;
        ++seen;if(!space(cp)){if(a<0){a=at;first=seen;}b=i;last=seen;}}
    if(a<0){s->len=0;*count=0;return true;}
    s->text+=a;s->len=(size_t)(b-a);*count=last-first+1U;return true;
}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
static bool eq(vr_embedding_specimen s,const char *x,bool fold){
    size_t n=strlen(x);if(!s.text||s.len!=n)return false;
    for(size_t i=0;i<n;i++){unsigned char c=(unsigned char)s.text[i];if((fold?lower(c):c)!=(unsigned char)x[i])return false;}
    return true;
}
static bool device_ok(vr_embedding_specimen s){return eq(s,"openvino",true)||eq(s,"openvino:cpu",true)||eq(s,"openvino:gpu",true)||eq(s,"openvino:gpu.0",true)||eq(s,"openvino:gpu.1",true);}
/* Bounded already-returned normalized Value. Numeric vector samples restricted
 * to exact ordinary dyadic f32 values, no raw/ambiguous boundary numerics. */
static bool budget(const yyjson_val *v,size_t depth,size_t *nodes,size_t *bytes){
    if(!v||++*nodes>SPECIMEN_NODES||depth>127U)return false;
    if(yyjson_is_str(v)){size_t n=yyjson_get_len(v);if(n>SPECIMEN_BYTES-*bytes)return false;*bytes+=n;return true;}
    if(yyjson_is_num(v))return !yyjson_is_real(v)||isfinite(yyjson_get_real(v));
    if(yyjson_is_null(v)||yyjson_is_bool(v))return true;
    if(yyjson_is_arr(v)){yyjson_arr_iter it=yyjson_arr_iter_with(v);yyjson_val *x;
        while((x=yyjson_arr_iter_next(&it)))if(!budget(x,depth+1U,nodes,bytes))return false;
        return true;}
    if(yyjson_is_obj(v)){yyjson_obj_iter it=yyjson_obj_iter_with(v);yyjson_val *k;
        while((k=yyjson_obj_iter_next(&it)))if(!budget(k,depth+1U,nodes,bytes)||!budget(yyjson_obj_iter_get_val(k),depth+1U,nodes,bytes))return false;
        return true;}
    return false;
}
static bool numeric_qualified(const yyjson_val *v){
    if(!yyjson_is_num(v))return true;
    if(yyjson_is_uint(v))return yyjson_get_uint(v)<=UINT64_C(16777216);
    if(yyjson_is_sint(v)){int64_t n=yyjson_get_sint(v);return n>=-INT64_C(16777216)&&n<=INT64_C(16777216);}
    double n=yyjson_get_real(v);return isfinite(n)&&fabs(n)<=32768.0&&floor(n*256.0)==n*256.0;
}
vr_local_embedding_result vr_local_embedding_receipt(const vr_local_embedding_input *in){
    if(!in||!valid(in->text,TEXT_CAP)||!in->text.text){HOLD();}
    vr_embedding_specimen text=in->text;size_t chars=0;
    if(!trim(&text,&chars)){HOLD();}
    if(!chars)return fail(400U,"invalid input: text is required");
    if(chars>2000U)return fail(400U,"invalid input: text too long (max 2000 chars)");
    if(!in->load_qualified||!valid(in->provider,META_CAP)||!eq(in->provider,"local",false)||
       !valid(in->model,META_CAP)||!in->model.text||!valid(in->device,META_CAP)||!in->device.text||
       in->dims<1U||in->dims>4096U||!isfinite(in->timeout)||in->timeout<5.0||in->timeout>600.0){HOLD();}
    vr_embedding_specimen provider=in->provider,model=in->model,device=in->device;
    uint64_t expected=in->dims;
    if(in->override_provider.text){provider=in->override_provider;
        if(!valid(provider,META_CAP)||!trim(&provider,&chars)||!eq(provider,"local",true)){HOLD();}}
    if(in->override_model.text){model=in->override_model;
        if(!valid(model,META_CAP)||!trim(&model,&chars)){HOLD();}
        if(!chars||chars>512U)return fail(400U,"invalid input: embedding model is invalid");}
    if(in->key_present||in->base_present){HOLD();}
    if(in->timeout_present&&(!isfinite(in->override_timeout)||in->override_timeout<1.0||in->override_timeout>600.0))
        return fail(400U,"invalid input: embedding timeout is invalid");
    if(in->dims_present){expected=in->override_dims;if(expected<1U||expected>4096U)
        return fail(400U,"invalid input: embedding dimensions must be 1..4096");}
    /* model_dir override may be present but never transferred (virtual prior
     * path success). Device remains untrimmed as original override. */
    if(in->override_device.text)device=in->override_device;
    if(!valid(device,META_CAP)){HOLD();}
    if(!device_ok(device))return fail(400U,"invalid input: local embedding requires an OpenVINO device");
    if(!text.len||text.len>128U*1024U)return fail(400U,"invalid input: local embedding text size invalid");
    if(!in->prior_local_qualified||!in->returned_value){HOLD();}
    size_t nodes=0,bytes=0;if(!budget(in->returned_value,0U,&nodes,&bytes)){HOLD();}
    const yyjson_val *raw=yyjson_obj_get(in->returned_value,"embedding");
    if(yyjson_is_arr(raw)){yyjson_arr_iter it=yyjson_arr_iter_with(raw);yyjson_val *v;
        while((v=yyjson_arr_iter_next(&it)))if(!numeric_qualified(v)){HOLD();}}
    size_t n=0;char *wire=yyjson_val_write(in->returned_value,0,&n);if(!wire||n>VR_EMBEDDING_RESPONSE_MAX_BYTES){free(wire);HOLD();}
    vr_error e;vr_embedding_vector vec;
    bool okay=vr_subtitle_embedding_response(VR_EMBEDDING_LOCAL,(size_t)expected,wire,n,&vec,&e);free(wire);
    if(!okay)return fail(502U,"upstream temporarily unavailable");
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d){HOLD();}
    yyjson_mut_val *o=yyjson_mut_obj(d);
    okay=o&&yyjson_mut_obj_add_str(d,o,"provider","local")&&yyjson_mut_obj_add_strncpy(d,o,"model",model.text,model.len)&&
        yyjson_mut_obj_add_uint(d,o,"dimensions",vec.count)&&yyjson_mut_obj_add_uint(d,o,"expected_dimensions",expected)&&
        yyjson_mut_obj_add_bool(d,o,"ok",vec.count==expected);
    char *body=NULL;if(okay){yyjson_mut_doc_set_root(d,o);body=yyjson_mut_write(d,0,NULL);}
    yyjson_mut_doc_free(d);if(!body){HOLD();}return(vr_local_embedding_result){200U,NULL,body};
}
