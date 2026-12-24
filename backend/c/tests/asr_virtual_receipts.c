#include "videoroll/asr_virtual_receipts.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse(const char *line, vr_asr_test_kind *mode,uint64_t *hi,uint64_t *lo,
                  vr_avr_event events[2],size_t *count) {
    yyjson_doc *doc=yyjson_read(line,strlen(line),0);
    if (!doc) return false;
    yyjson_val *root=yyjson_doc_get_root(doc);
    bool ok=yyjson_is_arr(root) && yyjson_arr_size(root)==4U;
    uint64_t v[3]={0};
    for (size_t i=0;ok && i<3U;++i) {
        yyjson_val *item=yyjson_arr_get(root,i);
        ok=yyjson_is_uint(item);
        if (ok) v[i]=yyjson_get_uint(item);
    }
    yyjson_val *list=ok?yyjson_arr_get(root,3U):NULL;
    ok=ok && v[0]<=VR_ASR_TEST_CLOUDFLARE && yyjson_is_arr(list) && yyjson_arr_size(list)<=2U;
    if (ok) {
        *mode=(vr_asr_test_kind)v[0];*hi=v[1];*lo=v[2];*count=yyjson_arr_size(list);
    }
    for (size_t i=0;ok && i<*count;++i) {
        yyjson_val *row=yyjson_arr_get(list,i);
        ok=yyjson_is_arr(row) && yyjson_arr_size(row)==3U;
        for (size_t j=0;ok && j<3U;++j) {
            yyjson_val *item=yyjson_arr_get(row,j);
            ok=yyjson_is_uint(item);
            if (ok) v[j]=yyjson_get_uint(item);
        }
        ok=ok && v[0]<=VR_AVR_HTTP && v[2]<=VR_AVR_TEXT_501;
        if (ok) events[i]=(vr_avr_event){(vr_avr_kind)v[0],v[1],(vr_avr_body)v[2]};
    }
    yyjson_doc_free(doc);
    return ok;
}

int main(void) {
    char line[512];
    while (fgets(line,sizeof(line),stdin)) {
        if (!strchr(line,'\n') && !feof(stdin)) return 2;
        vr_asr_test_kind mode;
        uint64_t hi=0,lo=0;
        size_t count=0;
        vr_avr_event events[2];
        vr_avr_result result;
        if (!parse(line,&mode,&hi,&lo,events,&count) ||
            !vr_asr_virtual_receipts(mode,hi,lo,events,count,&result)) {
            if (puts("HOLD")<0) return 2;
        } else {
            int written=printf("{\"consumed\":%zu,\"http_status\":200,\"body\":%s}\n",result.consumed,result.body);
            free(result.body);
            if (written<0) return 2;
        }
    }
    return ferror(stdin)?2:0;
}
