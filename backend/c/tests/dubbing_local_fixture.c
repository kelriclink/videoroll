/* Offline unit boundary: fake the database/lease only. The mux, probes,
 * digest, new-file installation and rollback all run against real files. */
#include "dubbing_local.h"
#include "videoroll/download_runtime.h"
#include "videoroll/subtitle_ass_layout.h"
#include <assert.h>
#include <unistd.h>

bool vr_db_query_params(vr_db_pool *db,const char *sql,int n,const char *const *params,vr_db_result **r,vr_error *e) {
    (void)db;(void)sql;(void)n;(void)params;(void)r;(void)e;assert(0);return false;
}
bool vr_download_queue_paused(vr_db_pool *db,bool *paused,vr_error *e) {
    (void)db;(void)paused;(void)e;assert(0);return false;
}
bool vr_download_lease_heartbeat(vr_db_pool *db,const char *id,const char *token,unsigned seconds,bool *held,vr_error *e) {
    (void)db;(void)id;(void)token;(void)seconds;(void)held;(void)e;assert(0);return false;
}
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct vr_db_transaction {bool locked,registered,finished;};
struct vr_db_result {const char *fields[6];};
static struct vr_db_transaction state;
static struct vr_db_result source,proof,rejected;
static char **expected;
static const char *mode;
static bool rollback;

/* Remote rendering must not run on the local handoff. */
bool vr_subtitle_cues_ass(const char *cues,size_t n,const uint32_t dimensions[2],uint32_t primary,
    uint32_t secondary,bool overlay,char **script,size_t *bytes,vr_error *error) {
    (void)cues;(void)n;(void)dimensions;(void)primary;(void)secondary;
    (void)overlay;(void)script;(void)bytes;(void)error;abort();
}
bool vr_dub_one(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *error) {
    (void)error;
    assert(tx->locked&&n==8&&strstr(sql,"'local_render_sha256',jsonb_build_object("));
    printf("%s %s %s\n",p[5],p[6],p[7]);
    tx->finished=true;return true;
}

bool vr_db_transaction_begin(vr_db_pool *db,vr_db_transaction **tx,vr_error *error) {
    (void)db;(void)error;*tx=&state;return true;
}
bool vr_db_transaction_query(vr_db_transaction *tx,const char *sql,int n,const char *const *p,
    vr_db_result **row,vr_error *error) {
    (void)error;
    if (n==3) {
        assert(strstr(sql,"kind='video_final'"));
        *row=&source;
        if (tx->locked&&!strcmp(mode,"changed")) *row=&proof;
    } else {
        assert(n==18&&tx->locked&&tx->registered&&strstr(sql,"dubbing_model_status='succeeded'"));
        assert(!strcmp(p[13],source.fields[1])&&strlen(p[14])==64&&strlen(p[15])==64&&strlen(p[16])==64);
        assert(!strcmp(p[5],"raw.mp4")&&!strcmp(p[6],"display.srt"));
        assert(strstr(sql,"NOT (result_json ? 'local_render_sha256')")&&
               strstr(sql,"jsonb_build_object('mixed',$15::text,'voice',$16::text,'aligned',$17::text)"));
        if (expected) for (int i=0;i<3;++i) {
            if (strcmp(expected[i],p[14+i])) {*row=&rejected;return true;}
        }
        printf("%s %s %s\n",p[7],p[9],p[10]);
        *row=&proof;
    }
    return true;
}
size_t vr_db_result_rows(const vr_db_result *r) {return r==&rejected?0U:1U;}
size_t vr_db_result_columns(const vr_db_result *r) {(void)r;return 6;}
const char *vr_db_result_value(const vr_db_result *r,size_t i,size_t j,size_t *n) {
    (void)i;(void)n;return r->fields[j];
}
void vr_db_result_free(vr_db_result *r) {(void)r;}
bool vr_db_transaction_commit(vr_db_transaction *tx,vr_error *error) {
    (void)error;assert(!tx->locked||tx->finished);return true;
}
bool vr_db_transaction_rollback_checked(vr_db_transaction *tx) {(void)tx;rollback=true;return true;}
void vr_db_transaction_rollback(vr_db_transaction *tx) {(void)vr_db_transaction_rollback_checked(tx);}
bool vr_dub_guard(void *context,vr_error *error) {
    (void)context;
    if (!strcmp(mode,"cancel")&&access("mux.started",F_OK)==0) {
        vr_error_set(error,VR_ERROR_CONFLICT,"lease lost during mux");return false;
    }
    return true;
}
bool vr_dub_renew(vr_dubbing *d,vr_error *error) {return vr_dub_guard(d,error);}
bool vr_dub_lock(vr_dubbing *d,vr_db_transaction *tx,vr_error *error) {
    (void)d;(void)error;tx->locked=true;return true;
}
bool vr_register_workflow_asset(vr_db_transaction *tx,const vr_native_stage_lease *lease,const char *kind,
    const char *key,const char *sha,uint64_t size,vr_error *error) {
    (void)lease;(void)key;(void)error;assert(tx->locked&&!strcmp(kind,"video_dubbed")&&strlen(sha)==64&&size);
    tx->registered=true;return true;
}
bool vr_dub_local_finish(vr_dubbing *d,vr_db_transaction *tx,const char *receipt,vr_error *error) {
    (void)d;(void)receipt;
    if (!strcmp(mode,"rollback")) {vr_error_set(error,VR_ERROR_CONFLICT,"rollback");return false;}
    tx->finished=true;return true;
}
int main(int argc,char **argv) {
    assert(argc==8||argc==11);mode=argv[1];
    if (argc==11) expected=argv+8;
    vr_config cfg={.storage_root=argv[2],.youdub_runtime=argv[3],.ffmpeg_binary="ffmpeg",.ffprobe_binary="ffprobe"};
    if (!strcmp(mode,"cancel")) cfg.ffmpeg_binary="./block-mux";
    vr_dubbing d={.config=&cfg,.pinned=true,.local_ready=true,.pin=argv[4],.pin_key="pin.json",
        .lease={.job_id="job",.task_id="task"},.video.key="raw.mp4",.srt.key="display.srt"};
    source=(struct vr_db_result){{"p1.mkv",argv[5],argv[6],"asset","render",argv[5]}};
    yyjson_doc *doc=yyjson_read(argv[7],strlen(argv[7]),0);
    assert(doc);
    vr_error error={0};
    d.local_ready=strcmp(mode,"handoff")!=0;
    bool ok=d.local_ready?vr_dub_local(&d,yyjson_doc_get_root(doc),&error):
                          vr_dub_handoff(&d,yyjson_doc_get_root(doc),&error);
    yyjson_doc_free(doc);
    if (!ok) fprintf(stderr,"%s\n",error.message);
    if (!strcmp(mode,"rollback")||!strcmp(mode,"swapped")) assert(rollback&&state.registered&&!state.finished);
    if (!strcmp(mode,"changed")) assert(rollback&&!state.registered);
    return ok?0:1;
}
