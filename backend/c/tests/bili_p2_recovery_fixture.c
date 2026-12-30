/* Private process-per-step driver. Link only with --wrap=curl_easy_perform.
 * The owner read in the real resolver and all synthetic worker exchanges
 * are restricted to the test server on IPv4 loopback. */
#include "videoroll/bili_p2_admission.h"
#include "videoroll/bili_p2_edit_core.h"
#include "videoroll/bili_p2_worker_draft.h"
#include "videoroll/storage.h"
#include <assert.h>
#include <curl/curl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <yyjson.h>

#if defined(NDEBUG) || !defined(VR_TEST_ONLY_P2_FIXTURE)
#error This driver requires an isolated debug test build
#endif

static vr_db_pool *db;
static vr_config cfg;
static vr_error err;
static const char *marker, *fault;
static int port;
static char *owner;
static unsigned prepared;

CURLcode __real_curl_easy_perform(CURL *);
CURLcode __wrap_curl_easy_perform(CURL *easy) {
    char *url = NULL, local[256];
    const char prefix[] = "https://member.bilibili.com/";
    assert(curl_easy_getinfo(easy, CURLINFO_EFFECTIVE_URL, &url) == CURLE_OK && url);
    assert(!strncmp(url, prefix, sizeof(prefix)-1));
    int n = snprintf(local, sizeof(local), "http://127.0.0.1:%d/%s", port, url+sizeof(prefix)-1);
    assert(n > 0 && (size_t)n < sizeof(local));
    assert(curl_easy_setopt(easy, CURLOPT_URL, local) == CURLE_OK);
    assert(curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http") == CURLE_OK);
    assert(curl_easy_setopt(easy, CURLOPT_PROXY, "") == CURLE_OK);
    assert(curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L) == CURLE_OK);
    assert(curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 3000L) == CURLE_OK);
    return __real_curl_easy_perform(easy);
}

typedef struct {char body[8192]; size_t used;} buffer;
static size_t collect(char *p, size_t size, size_t count, void *ctx) {
    buffer *b = ctx;
    size_t n = size*count;
    if (n > sizeof(b->body)-b->used) return 0;
    memcpy(b->body+b->used, p, n);
    b->used += n;
    return n;
}
static yyjson_doc *request(const char *path, int64_t aid, const char *body, size_t bytes) {
    char url[180];
    snprintf(url, sizeof(url), "https://member.bilibili.com/%s?aid=%" PRId64, path, aid);
    buffer b = {0};
    CURL *easy = curl_easy_init();
    assert(easy);
    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &b);
    if (body) {
        curl_easy_setopt(easy, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, (long)bytes);
    }
    CURLcode code = curl_easy_perform(easy);
    curl_easy_cleanup(easy);
    if (body && code == CURLE_GOT_NOTHING &&
        (!strcmp(fault,"drop-upload") || !strcmp(fault,"drop-edit"))) return NULL;
    assert(code == CURLE_OK);
    yyjson_doc *doc = yyjson_read(b.body, b.used, 0);
    assert(doc);
    return doc;
}
bool vr_p2_fixture_authority(void) {
    return db && marker && port > 0;
}
static bool actor(void *ctx, const char *id, vr_error *e) {
    (void)e;
    return ctx == db && !strcmp(id, marker);
}
static bool prepare(void *ctx, const vr_bili_p2_claim_view *w, vr_bili_p2_source_proof *proof, vr_error *e) {
    vr_db_result *r = NULL;
    assert(w->historical && vr_db_query_params(ctx,
        "SELECT request_json->>'p1_cid',request_json->>'bvid' FROM operation_inbox WHERE id=$1::uuid"
        " AND request_json->>'video_key'=$2 AND COALESCE(request_json->>'recovery_id',request_json->>'dubbing_job_id')=$3",
        3, (const char *[]){w->publish,w->key,w->dubbing}, &r, e));
    assert(vr_db_result_rows(r)==1);
    proof->original_cid = atoll(vr_db_result_value(r,0,0,NULL));
    snprintf(proof->bvid, sizeof(proof->bvid), "%s", vr_db_result_value(r,0,1,NULL));
    proof->aid = w->aid;
    proof->historical = true;
    ++prepared;
    vr_db_result_free(r);
    return true;
}
static bool current(void *ctx, const vr_bili_p2_claim_view *w, const vr_bili_p2_source_proof *proof, vr_error *e) {
    (void)e;
    return ctx == db && w->historical && w->aid == proof->aid;
}
static bool view(void *ctx, const vr_bili_p2_claim_view *w, vr_bili_p2_owner_stage stage,
                 vr_bili_p2_owner_observation *o, vr_error *e) {
    (void)ctx; (void)stage; (void)e;
    yyjson_doc *doc = request("x/vupre/web/archive/view", w->aid, NULL, 0);
    yyjson_val *data = yyjson_obj_get(yyjson_doc_get_root(doc), "data");
    yyjson_val *archive = yyjson_obj_get(data,"archive"), *videos = yyjson_obj_get(data,"videos");
    o->aid = yyjson_get_sint(yyjson_obj_get(archive,"aid"));
    snprintf(o->bvid,sizeof(o->bvid),"%s",yyjson_get_str(yyjson_obj_get(archive,"bvid")));
    o->pages = (unsigned)yyjson_arr_size(videos);
    o->p1_cid = yyjson_get_sint(yyjson_obj_get(yyjson_arr_get(videos,0),"cid"));
    o->p2_cid = yyjson_get_sint(yyjson_obj_get(yyjson_arr_get(videos,1),"cid"));
    free(owner);
    owner = yyjson_val_write(data,0,NULL);
    yyjson_doc_free(doc);
    return owner != NULL;
}
static bool upload_fd(void *ctx, const vr_bili_p2_claim_view *w, int fd, uint64_t size,
                      vr_bili_p2_upload_observation *o, vr_error *e) {
    (void)ctx; (void)e;
    assert(fd>=0 && size>0 && size<1024*1024);
    char *media=malloc((size_t)size);
    assert(media);
    size_t at=0;
    while (at<size) {
        ssize_t n=read(fd,media+at,(size_t)size-at);
        assert(n>0);
        at+=(size_t)n;
    }
    yyjson_doc *doc = request("bucket/dub.mp4",w->aid,media,(size_t)size);
    free(media);
    if (!doc) {
        assert(!strcmp(fault,"drop-upload"));
        /* A failed adapter may leave a zeroed (NO_EFFECT) result. */
        *o = (vr_bili_p2_upload_observation){0};
        return false;
    }
    if (!strcmp(fault,"lost-upload")) _exit(71);
    if (!strcmp(fault,"empty-upload")) {yyjson_doc_free(doc); return true;}
    yyjson_val *root = yyjson_doc_get_root(doc);
    o->result = VR_BILI_P2_WIRE_OK;
    o->cid = yyjson_get_sint(yyjson_obj_get(root,"biz_id"));
    snprintf(o->filename,sizeof(o->filename),"%s",yyjson_get_str(yyjson_obj_get(root,"filename")));
    yyjson_doc_free(doc);
    return true;
}
static bool upload(void *ctx, const vr_bili_p2_claim_view *w, vr_bili_p2_upload_observation *o, vr_error *e) {
    uint64_t size=0;
    int fd=vr_storage_open_file(cfg.storage_root,w->key,&size,e);
    assert(fd>=0 && size==42);
    bool ok=upload_fd(ctx,w,fd,size,o,e);
    close(fd);
    return ok;
}
static vr_p2_edit_text span(const char *s) {return (vr_p2_edit_text){s,strlen(s)};}
static bool edit(void *ctx, const vr_bili_p2_claim_view *w, vr_bili_p2_edit_observation *o, vr_error *e) {
    (void)ctx; (void)e;
    char *body = NULL;
    const char *detail = NULL;
    assert(vr_bili_p2_edit_payload(span(owner),w->aid,span(w->filename),w->cid,span(w->title),
                                   span("fixture-token-only"),&body,&detail)==200);
    yyjson_doc *doc = request("x/vu/web/edit",w->aid,body,strlen(body));
    if (!doc) {
        assert(!strcmp(fault,"drop-edit"));
        free(body);
        /* Neither an untrusted ACK nor a partial rejection can be used. */
        *o = (vr_bili_p2_edit_observation){.result=VR_BILI_P2_WIRE_OK,.has_rejection_code=true,.rejection_code=123};
        return false;
    }
    if (!strcmp(fault,"lost-edit")) _exit(72);
    o->result = yyjson_get_sint(yyjson_obj_get(yyjson_doc_get_root(doc),"code"))==0 ?
        VR_BILI_P2_WIRE_OK : VR_BILI_P2_WIRE_UNCERTAIN;
    free(body);
    yyjson_doc_free(doc);
    return true;
}
static void tick(void) {
    vr_bili_p2_worker_operator op = {.context=db,.current_actor=actor,.prepare=prepare,.current_source=current,
        .observe_owner=view,.observe_upload=upload,.observe_edit=edit,
        .local_storage_root=cfg.storage_root,.observe_local_upload=upload_fd};
    vr_bili_p2_pending *pending = NULL;
    unsigned wait = 0;
    vr_bili_p2_worker_result result = vr_bili_p2_historical_step(db,marker,&op,NULL,&pending,&wait,&err);
    if (result==VR_P2_WORKER_EMPTY) {assert(!pending && !wait); puts("idle"); return;}
    if (result==VR_P2_WORKER_HELD) {assert(!pending && !wait); puts("held"); return;}
    if (result==VR_P2_WORKER_WAIT) {
        assert(pending && wait>=50 && wait<=2000 && prepared==1);
        if (!strcmp(fault,"saved-upload")) _exit(73);
        if (!strcmp(fault,"cancel-submit")) {
            atomic_bool cancel = true;
            result = vr_bili_p2_historical_step(db,marker,&op,&cancel,&pending,&wait,&err);
            assert(result==VR_P2_WORKER_UNKNOWN_RETAINED && !pending && !wait);
            free(owner);
            puts("retained");
            return;
        }
        assert(!strcmp(fault,"wait-upload") || !strcmp(fault,"wait-submit"));
        /* Advance only the fixture's gate; no sleep or second claim. */
        vr_db_result *r = NULL;
        const char *key = !strcmp(fault,"wait-upload") ? "runtime.bilibili.throttle.upload" : "runtime.bilibili.throttle.submit";
        assert(vr_db_query_params(db,"DELETE FROM app_settings WHERE key=$1",1,&key,&r,&err));
        vr_db_result_free(r);
        result = vr_bili_p2_historical_step(db,marker,&op,NULL,&pending,&wait,&err);
    } else {
        assert(strcmp(fault,"wait-upload") && strcmp(fault,"wait-submit"));
    }
    assert(result==VR_P2_WORKER_SETTLED || result==VR_P2_WORKER_SETTLED_RETAINED);
    assert(!pending && !wait && prepared<=1);
    free(owner);
    puts("settled");
}
int main(int argc, char **argv) {
    assert(argc==7);
    marker=argv[1]; port=atoi(argv[2]); fault=argv[6];
    assert(port>0 && port<65536 && strlen(marker)==36 && vr_config_load(&cfg,&err));
    assert(strstr(cfg.database_url,"?host=%2Ftmp%2Fvr-p2-recovery-") && vr_db_pool_open(cfg.database_url,2,3,&db,&err));
    vr_db_result *r=NULL;
    assert(vr_db_query_params(db,"SELECT 1 FROM p2_fixture WHERE marker=$1::uuid",1,&marker,&r,&err));
    assert(vr_db_result_rows(r)==1);
    vr_db_result_free(r);
    if (!strcmp(argv[3],"tick")) tick();
    else {
        char *response=NULL;
        bool plain=false;
        int status;
        if (!strcmp(argv[3],"admit"))
            status=vr_bili_p2_admit(db,&cfg,argv[4],argv[5],fault,strlen(fault),NULL,&response,&plain,&err);
        else if (!strcmp(argv[3],"read"))
            status=vr_bili_p2_read(db,argv[4],argv[5],NULL,&response,&err);
        else {
            assert(!strcmp(argv[3],"resolve"));
            status=vr_bili_p2_resolve(db,&cfg,argv[4],argv[5],fault,strlen(fault),NULL,&response,&plain,&err);
        }
        printf("%d %s\n",status,response?response:err.message);
        free(response);
    }
    vr_db_pool_close(db);
    return 0;
}
