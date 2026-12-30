/* Built only by dubbing_local_finish.py in its private socket directory. */
#include "dubbing_local.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc,char **argv) {
    char root[128],url[256];
    if (argc!=7||!getcwd(root,sizeof(root))||strncmp(root,"/tmp/vr-p2-",11)||
        strspn(root+11,"abcdefghijklmnopqrstuvwxyz0123456789_")!=8||strlen(root)!=19) return 2;
    snprintf(url,sizeof(url),"host=%s/pg user=postgres dbname=postgres options='-c statement_timeout=5000'",root);
    vr_dubbing d={.params={argv[1],argv[2],argv[3],argv[4],"1"}};
    vr_db_transaction *tx=NULL,*pause=NULL;
    vr_error error={0};
    int rc=2;
    if (!vr_db_pool_open(url,2,3,&d.db,&error)) goto done;
    if (!strcmp(argv[6],"fence")&&(!vr_db_transaction_begin(d.db,&pause,&error)||
        !vr_dub_one(pause,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&error))) goto done;
    if (!vr_db_transaction_begin(d.db,&tx,&error)||
        !vr_dub_one(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",1,d.params+2,&error)||
        !vr_dub_one(tx,"SELECT id FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",1,d.params+1,&error)||
        !vr_dub_one(tx,"UPDATE operation_inbox SET dubbing_source_video_key='raw',dubbing_source_srt_key='srt',"
            " dubbing_output_video_key=$2::jsonb->>'video_key',dubbing_model_job_id=($2::jsonb->>'native_id')::uuid,"
            " dubbing_model_status='succeeded',dubbing_run_created_at=now() WHERE id=$1::uuid RETURNING id",
            2,(const char *[]){argv[1],argv[5]},&error)||
        !vr_dub_one(tx,"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
            " VALUES(gen_random_uuid(),$1::uuid,'video_dubbed',$2::jsonb->>'video_key',repeat('a',64),123) RETURNING id",
            2,(const char *[]){argv[3],argv[5]},&error)) goto done;
    if (!vr_dub_local_finish(&d,tx,argv[5],&error)) {
        if (error.code==VR_ERROR_CONFLICT) rc=1;
        goto done;
    }
    if (!strcmp(argv[6],"rollback")) rc=0;
    else {rc=vr_db_transaction_commit(tx,&error)?0:2;tx=NULL;}
done:
    if (tx&&!vr_db_transaction_rollback_checked(tx)) rc=2;
    if (pause&&!vr_db_transaction_rollback_checked(pause)) rc=2;
    if (rc==2) fprintf(stderr,"fixture failure: %s\n",error.message);
    if (d.db) vr_db_pool_close(d.db);
    return rc;
}
