#include "videoroll/whisper_upload_wire.h"
#include <string.h>
#include <unicode/utf8.h>
#define TEXT_CAP 4096U
#define CHUNK_CAP 65536U
#define MAX_ZIP UINT64_C(21474836480)
static bool bounded(vr_upload_text s){return s.length<=TEXT_CAP&&(s.text||!s.length);}
static bool white(UChar32 cp){return (cp>=9&&cp<=13)||cp==32||cp==0x85||cp==0xa0||cp==0x1680||
    (cp>=0x2000&&cp<=0x200a)||cp==0x2028||cp==0x2029||cp==0x202f||cp==0x205f||cp==0x3000;}
static bool trim(vr_upload_text *s){
    int32_t i=0,a=-1,b=0,n=(int32_t)s->length;
    while(i<n){int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s->text,i,n,cp);
        if(cp<0)return false;
        if(!white(cp)){if(a<0)a=at;b=i;}}
    if(a<0){s->length=0;return true;}
    s->text+=a;s->length=(size_t)(b-a);return true;
}
static bool alnum(unsigned char c){return(c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');}
static bool name_valid(vr_upload_text s){
    if(s.length<1U||s.length>64U||!alnum((unsigned char)s.text[0]))return false;
    for(size_t i=0;i<s.length;i++){unsigned char c=(unsigned char)s.text[i];
        if(!alnum(c)&&c!='.'&&c!='_'&&c!='-')return false;}
    return true;
}
static bool same(vr_upload_text s,const char *v){size_t n=strlen(v);return s.length==n&&s.text&&!memcmp(s.text,v,n);}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+('a'-'A')):c;}
static bool zip(vr_upload_text s){
    if(s.length<4U)return false;
    const unsigned char *p=(const unsigned char*)s.text+s.length-4U;
    return p[0]=='.'&&lower(p[1])=='z'&&lower(p[2])=='i'&&lower(p[3])=='p';
}
static vr_upload_wire_result fail(vr_upload_wire_result r,unsigned status,const char *detail){r.status=status;r.detail=detail;return r;}
#define HOLD() return fail(r,0U,"fixture hold")
#define IO() return fail(r,500U,"internal server error")
vr_upload_wire_result vr_whisper_upload_wire(const vr_upload_wire_input *in){
    vr_upload_wire_result r={0};
    if(!in||!bounded(in->name)) { HOLD(); }
    vr_upload_text name=in->name;
    if(!trim(&name)) { HOLD(); }
    if(!name_valid(name))return fail(r,400U,"invalid input: invalid model name");
    memcpy(r.name,name.text,name.length);r.name[name.length]='\0';
    if(!bounded(in->gate)) { HOLD(); }
    if(!same(in->gate,"true")&&!same(in->gate,"1"))return fail(r,409U,"conflict: V1 model upload disabled");
    switch(in->first){
    case VR_UPLOAD_FIRST_ERROR:return fail(r,400U,"invalid input: malformed model multipart");
    case VR_UPLOAD_FIRST_MISSING:return fail(r,400U,"invalid input: model upload file is required");
    case VR_UPLOAD_FIRST_PRESENT:break;
    default:{HOLD();}
    }
    if(!bounded(in->field_name)) { HOLD(); }
    if(!same(in->field_name,"file"))return fail(r,400U,"invalid input: multipart field must be file");
    if(!bounded(in->filename)) { HOLD(); }
    if(!zip(in->filename))return fail(r,400U,"invalid input: only .zip is supported");
    r.attempts|=1U;if(!in->root_ok){IO();}
    r.attempts|=2U;if(!in->dest_probe_ok){IO();}
    if(in->dest_exists)return fail(r,400U,"invalid input: model already exists; delete it first");
    r.attempts|=4U;if(!in->temp_open_ok){IO();}
    if(in->chunk_count>CHUNK_CAP||(!in->chunks&&in->chunk_count)){HOLD();}
    uint64_t total=0;
    for(size_t i=0;i<in->chunk_count;i++){
        vr_upload_chunk c=in->chunks[i];
        if(c.malformed)return fail(r,400U,"invalid input: malformed ZIP upload chunk");
        if(c.size>UINT64_MAX-total)return fail(r,413U,"payload too large: model zip too large");
        total+=c.size;
        if(total>MAX_ZIP)return fail(r,413U,"payload too large: model zip too large: max 21474836480 bytes");
        if(!c.write_ok){IO();}
        /* Only completed fictional write_all calls, never actual partial writes. */
        r.completed_bytes=total;++r.completed_writes;
    }
    r.attempts|=8U;if(!in->flush_ok){IO();}
    r.attempts|=16U;if(!in->sync_ok){IO();}
    r.ready=true;r.detail="ready for extraction (fixture only)";return r;
}
