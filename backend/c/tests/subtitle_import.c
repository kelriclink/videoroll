#include "videoroll/subtitle_srt_codec.h"
#include "videoroll/subtitle_ass_layout.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t canvas[]={1920,1080};

static void check_split(const char *raw){
    char *cues=NULL,*script=NULL;size_t n=0,bytes=0;vr_error e={0};
    assert(vr_subtitle_parse_srt(raw,strlen(raw),&cues,&n,&e));
    yyjson_doc *doc=yyjson_read(cues,n,0);yyjson_val *rows=yyjson_doc_get_root(doc);
    assert(yyjson_arr_size(rows)==2);
    yyjson_val *first=yyjson_arr_get_first(rows),*last=yyjson_arr_get_last(rows);
    assert(!strcmp(yyjson_get_str(yyjson_obj_get(first,"text")),"hello\nthere"));
    assert(!strcmp(yyjson_get_str(yyjson_obj_get(last,"text")),"world"));
    assert(yyjson_get_uint(yyjson_obj_get(last,"start_ms"))==2000);
    assert(vr_subtitle_cues_ass(cues,n,canvas,100,100,false,&script,&bytes,&e));
    /* ASS output is length-delimited, not necessarily NUL terminated. */
    char *copy=malloc(bytes+1);assert(copy);memcpy(copy,script,bytes);copy[bytes]=0;
    assert(strstr(copy,"Dialogue: 0,0:00:01.00,0:00:02.00,")&&strstr(copy,"Dialogue: 0,0:00:02.00,0:00:03.00,"));
    assert(!strstr(copy,"-->"));
    free(copy);free(script);free(cues);yyjson_doc_free(doc);
}

static void no_dialogue(const char *raw){
    char *cues=NULL,*script=NULL;size_t n=0,bytes=0;vr_error e={0};
    assert(vr_subtitle_parse_srt(raw,strlen(raw),&cues,&n,&e));
    assert(!vr_subtitle_cues_ass(cues,n,canvas,100,100,false,&script,&bytes,&e));
    assert(e.code==VR_ERROR_INVALID_ARGUMENT&&!script&&!bytes);free(cues);
}

int main(void){
    check_split("1\n00:00:01,000 --> 00:00:02,000\nhello\nthere\n \n2\n00:00:02,000 --> 00:00:03,000\nworld\n");
    check_split("1\r\n00:00:01,000 --> 00:00:02,000\r\nhello\r\nthere\r\n\t　 \r\n2\r\n00:00:02,000 --> 00:00:03,000\r\nworld");
    no_dialogue("no subtitles here");
    no_dialogue("1\n00:00:01,000 --> 00:00:02,000\n \t\n");
    no_dialogue("1\n00:00:01,000 --> 00:00:01,005\nhello\n"); /* rounds to zero ASS duration */
    const char silent[]="{\"no_speech\":true,\"render_display\":[]}";
    vr_error e={0};char *script=NULL;size_t bytes=0;
    assert(vr_subtitle_snapshot_ass(silent,strlen(silent),"",canvas,100,100,false,&script,&bytes,&e));
    free(script);
    return 0;
}
