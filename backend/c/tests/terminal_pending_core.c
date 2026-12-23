#include "videoroll/terminal_pending.h"
#include "videoroll/json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
int main(int argc,char **argv){
    if(argc==4&&!strcmp(argv[1],"identity")){
        vr_json_document *doc=NULL;vr_error e;vr_error_clear(&e);
        if(!vr_json_parse(argv[3],strlen(argv[3]),128U*1024U,&doc,&e)){puts("-");return 0;}
        const char *key=NULL,*bucket=NULL,*stamp=NULL;size_t kn=0,bn=0,sn=0;
        (void)vr_json_object_string(doc,"storage_key",&key,&kn);
        (void)vr_json_object_string(doc,"requested_at",&stamp,&sn);
        if(!vr_json_object_has(doc,"bucket")||vr_json_object_is_null(doc,"bucket"))bucket="";
        else (void)vr_json_object_string(doc,"bucket",&bucket,&bn);
        char task[37];
        bool passed=vr_terminal_pending_identity(argv[2],strlen(argv[2]),key,kn,bucket,bn,stamp,sn,1798761600,0,task);
        puts(passed?task:"-");vr_json_document_free(doc);return 0;
    }
    if(argc!=2)return 2;
    const char *dsn=getenv("VIDEOROLL_TEST_DATABASE_URL");if(!dsn)return 2;
    vr_error e;vr_error_clear(&e);vr_db_pool *db=NULL;
    if(!vr_db_pool_open(dsn,1U,2U,&db,&e))return 2;
    vr_terminal_pending_report report;
    bool okay=vr_terminal_pending_inspect(db,strtoimax(argv[1],NULL,10),NULL,&report,&e);
    if(!okay){printf("ERROR %d\n",e.code);vr_db_pool_close(db);return 2;}
    for(size_t i=0;i<report.count;i++)printf("%s%d",i?",":"",(int)report.rows[i]);
    puts("");vr_db_pool_close(db);return 0;
}
