#include "videoroll/dictionary_import_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv) {
    bool config=argc==3&&strcmp(argv[1],"config")==0;
    if (!config&&argc!=5) return 2;
    static unsigned char raw[VR_DICTIONARY_CORE_FILE_MAX+1U];
    size_t length=fread(raw,1U,sizeof(raw),stdin);
    if (ferror(stdin)) return 2;
    char *json=NULL;vr_error e;
    bool okay=config?vr_dictionary_import_config_core((const char*)raw,length,argv[2],&json,&e):
        vr_dictionary_import_parse_core(argv[1],raw,length,argv[2],argv[3],argv[4],&json,&e);
    if (!okay) {
        if (json!=NULL) return 2;
        printf("ERR:%s\n",e.message);return 0;
    }
    puts(json);free(json);return 0;
}
