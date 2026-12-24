/* Offline unit fixture for the stored ASR read guard; no DB, HTTP or host data.
 * From backend/c: cc -std=c17 -Iinclude -Ithird_party/yyjson/src \
 * tests/subtitle_asr_stored_json_depth.c src/infra/json.c src/app/error.c \
 * third_party/yyjson/src/yyjson.c -lm -o /tmp/vr_asr_stored_json_depth
 * Use the unchanged subtitle_asr_settings_actual_get.py separately for the
 * B62 194-pair actual HTTP differential (expected exit0 after the depth fix). */
#include "../src/services/subtitle_asr_stored_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIMIT (4U*1024U*1024U)

static unsigned cases;
static void check(const char *name,const char *s,size_t n,bool expected) {
    vr_error e;
    vr_json_document *d=NULL;
    bool actual=vr_asr_stored_json_parse(s,n,LIMIT,&d,&e);
    ++cases;
    if (actual!=expected || (d!=NULL)!=expected ||
        (expected ? e.code!=VR_ERROR_NONE : e.code!=VR_ERROR_INVALID_ARGUMENT)) {
        fprintf(stderr,"FAIL %s\n",name);
        vr_json_document_free(d);
        exit(1);
    }
    vr_json_document_free(d);
}

/* Alternate object/array containers; count the root too. Strings deliberately
 * contain escaped quotes, escaped backslashes and apparent delimiters. */
static void check_depth(unsigned depth,bool object_first,bool expected) {
    char raw[2048],*at=raw;
    const char leaf[]="\"\\\\\\\"{[}]\"";
    for (unsigned i=0;i<depth;++i) {
        bool object=(i%2U==0U)==object_first;
        if (object) {memcpy(at,"{\"k\":",5U);at+=5U;}
        else *at++='[';
    }
    memcpy(at,leaf,sizeof(leaf)-1U);at+=sizeof(leaf)-1U;
    for (unsigned i=depth;i>0U;--i) {
        bool object=((i-1U)%2U==0U)==object_first;
        *at++=object?'}':']';
    }
    check("mixed depth",raw,(size_t)(at-raw),expected);
}

int main(void) {
    static const struct {const char *s;bool valid;} fixed[]={
        {"null",true},{"true",true},{"42",true},{"\"plain\"",true},
        {"{}",true},{"[]",true},{"[{},[],{}]",true},
        {"{\"a\":\"{[}]\",\"b\":\"\\\\\\\"{[}]\"}",true},
        {"{]",false},{"[",false},{"]",false},{"[1,]",false},
        {"{\"a\":}",false},{"tru",false},{"\"unterminated",false},
        {"\"dangling\\",false},{"\"bad\\q\"",false},{"",false}
    };
    for (size_t i=0;i<sizeof(fixed)/sizeof(*fixed);++i)
        check("fixed",fixed[i].s,strlen(fixed[i].s),fixed[i].valid);
    check("null pointer",NULL,0,false);
    for (unsigned depth=126U;depth<=129U;++depth) {
        check_depth(depth,true,depth<=127U);
        check_depth(depth,false,depth<=127U);
    }
    /* A long quoted string cannot consume the container depth budget. */
    char *raw=malloc((size_t)LIMIT+1U);
    if (!raw) return 1;
    memset(raw,'[',(size_t)LIMIT+1U);raw[0]='"';raw[LIMIT-1U]='"';
    check("exact byte limit",raw,LIMIT,true);
    check("over byte limit",raw,(size_t)LIMIT+1U,false);
    free(raw);
    printf("PASS %u stored ASR JSON depth/size/syntax fixtures\n",cases);
    return 0;
}
