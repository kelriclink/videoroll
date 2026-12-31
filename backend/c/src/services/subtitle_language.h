#ifndef VR_SUBTITLE_LANGUAGE_H
#define VR_SUBTITLE_LANGUAGE_H

#include <string.h>
#include <strings.h>

typedef struct { const char *db,*mkv; } vr_subtitle_language;

/* Accept primary subtags (including regional variants) and common ASR labels.
 * Only canonical constants may reach the ledger or FFmpeg. */
static inline vr_subtitle_language vr_subtitle_language_for(const char *tag){
    static const struct { vr_subtitle_language code; const char *alias,*name; } languages[]={
        {{"zh","zho"},"chi","Chinese"},{{"en","eng"},"eng","English"},
        {{"ja","jpn"},"jpn","Japanese"},{{"ko","kor"},"kor","Korean"},
        {{"de","deu"},"ger","German"}
    };
    size_t n=tag?strcspn(tag,"-_"):0;
    for(size_t i=0;n&&i<sizeof(languages)/sizeof(*languages);i++){
        vr_subtitle_language code=languages[i].code;
        if((n==2&&!strncasecmp(tag,code.db,n))||
           (n==3&&(!strncasecmp(tag,code.mkv,n)||!strncasecmp(tag,languages[i].alias,n)))||
           !strcasecmp(tag,languages[i].name))return code;
    }
    return (vr_subtitle_language){"und","und"};
}

#endif
