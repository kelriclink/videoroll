#include "videoroll/dictionary_import_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv) {
    bool config=argc==3&&strcmp(argv[1],"config")==0;
    bool persist=argc==7&&strcmp(argv[1],"persist")==0;
    if (!config&&!persist&&argc!=5) return 2;
    static unsigned char raw[VR_DICTIONARY_CORE_FILE_MAX+1U];
    size_t length=fread(raw,1U,sizeof(raw),stdin);
    if (ferror(stdin)) return 2;
    char *json=NULL;vr_error e;
    if(persist){
        /* Only the disposable test database has the fresh random marker. */
        if(!strstr(argv[2],"@127.0.0.1:")||!getenv("VR_DICTIONARY_TEST_ONLY"))return 2;
        vr_db_pool *db=NULL;vr_db_result *marker=NULL;
        if(!vr_db_pool_open(argv[2],1U,3U,&db,&e))return 2;
        bool owned=vr_db_query_params(db,"SELECT 1 FROM vr_dictionary_import_test_marker WHERE token=$1",1,
                   (const char *const[]){argv[3]},&marker,&e)&&vr_db_result_rows(marker)==1;
        vr_db_result_free(marker);
        if(!owned){vr_db_pool_close(db);return 2;}
        bool okay=vr_dictionary_import_persist_core(db,argv[6],strlen(argv[6]),argv[4],argv[5],raw,length,&json,&e);
        vr_db_pool_close(db);
        if(!okay){printf("ERR:%d:%s\n",(int)e.code,e.message);return 0;}
        puts(json);free(json);return 0;
    }
    bool okay=config?vr_dictionary_import_config_core((const char*)raw,length,argv[2],&json,&e):
        vr_dictionary_import_parse_core(argv[1],raw,length,argv[2],argv[3],argv[4],&json,&e);
    if (!okay) {
        if (json!=NULL) return 2;
        printf("ERR:%s\n",e.message);return 0;
    }
    puts(json);free(json);return 0;
}
