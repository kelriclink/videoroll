#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "videoroll/http_server.h"
#include "videoroll/egress_fetch_http.h"
#include "videoroll/egress_policy.h"

#include "videoroll/auth.h"
#include "videoroll/admin_auth.h"
#include "videoroll/alerts.h"
#include "videoroll/ai_usage.h"
#include "videoroll/management.h"
#include "videoroll/contracts.h"
#include "videoroll/subtitle_browser_gateway.h"
#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/render_management.h"
#include "videoroll/settings_read.h"
#include "videoroll/settings_review.h"
#include "videoroll/settings_youtube.h"
#include "videoroll/settings_write.h"
#include "videoroll/publish_platforms.h"
#include "videoroll/bilibili_settings.h"
#include "videoroll/bilibili_auth.h"
#include "videoroll/bilibili_account_control.h"
#include "videoroll/bilibili_direct_prepare.h"
#include "videoroll/bilibili_direct_enqueue.h"
#include "videoroll/bilibili_recommend_trusted.h"
#include "videoroll/bilibili_job.h"
#include "videoroll/bilibili_read.h"
#include "videoroll/publish_meta.h"
#include "videoroll/manual_publish_guard.h"
#include "videoroll/publish_all_guard.h"
#include "videoroll/social_publish_read.h"
#include "videoroll/bili_p2_admission.h"
#include "videoroll/sau_receipt_resolve.h"
#include "videoroll/publish_draft.h"
#include "videoroll/publish_review.h"
#include "videoroll/subtitle_jobs.h"
#include "videoroll/subtitle_dictionary.h"
#include "videoroll/dictionary_import_core.h"
#include "dictionary_http_stream.h"
#include "model_upload_stream.h"
#include "videoroll/knowledge_http.h"
#include "videoroll/subtitle_knowledge.h"
#include "videoroll/subtitle_knowledge_validate.h"
#include "videoroll/subtitle_knowledge_import_validate.h"
#include "videoroll/subtitle_providers.h"
#include "videoroll/subtitle_remote_models.h"
#include "videoroll/subtitle_translate_settings.h"
#include "videoroll/translate_test.h"
#include "videoroll/subtitle_asr_test.h"
#include "videoroll/subtitle_asr_execution.h"
#include "videoroll/subtitle_diagnostic_execution.h"
#include "videoroll/subtitle_embedding_test.h"
#include "videoroll/subtitle_model_store.h"
#include "videoroll/subtitle_model_proxy_test.h"
#include "videoroll/subtitle_model_proxy_execution.h"
#include "videoroll/subtitle_knowledge_rebuild_preflight.h"
#include "videoroll/subtitle_auto_profile.h"
#include "videoroll/subtitle_asr_settings.h"
#include "videoroll/subtitle_intel_hardware.h"
#include "videoroll/subtitle_queue.h"
#include "videoroll/render_profiles.h"
#include "videoroll/subtitle_embedding_runtime.h"
#include "videoroll/subtitle_embedding_models.h"
#include "videoroll/subtitle_reports.h"
#include "videoroll/agent_verification.h"
#include "videoroll/subtitle_agent_skills.h"
#include "videoroll/subtitle_agents.h"
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include "videoroll/task_read.h"
#include "videoroll/task_publish_reconcile.h"
#include "videoroll/download_runtime.h"
#include "videoroll/task_playout.h"
#include "videoroll/task_create.h"
#include "videoroll/task_resume_recent.h"
#include "videoroll/task_youtube_download.h"
#include "videoroll/task_upload.h"
#include "videoroll/task_control.h"
#include "videoroll/task_asset_delete.h"
#include "videoroll/youtube_meta.h"
#include "videoroll/trusted_proxy.h"
#include "videoroll/youtube_home_scan.h"
#include "videoroll/youtube_sources.h"
#include "videoroll/remote_auto_youtube.h"
#include "videoroll/workdir_maintenance.h"
#include "videoroll/terminal_cleanup_run.h"
#include "videoroll/terminal_cleanup_scan.h"
#include "videoroll/system_resource_runtime.h"
#include "videoroll/system_overview_draft.h"
#include "videoroll/realtime.h"
#include "videoroll/social_accounts.h"
#include "videoroll/sau_native_read.h"
#include "videoroll/sau_direct_admission.h"
#include "videoroll/sau_login_service.h"
#include "videoroll/dubbing_status.h"
#include "videoroll/dubbing_engine_control_draft.h"
#include "videoroll/dubbing_batch_settings.h"
#include "videoroll/bilibili_discovery.h"
#include "videoroll/consumer_ready.h"
#include "../services/subtitle_asr_paths.h"

#include <libwebsockets.h>
#include "videoroll/vr_executor.h"

#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <strings.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/file.h>
#include <sys/xattr.h>
#include <errno.h>
#include <unistd.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>

#define VR_HTTP_PATH_CAPACITY 2048U
#define VR_HTTP_METHOD_CAPACITY 16U
#define VR_HTTP_BODY_LIMIT (2U * 1024U * 1024U)
#define VR_HTTP_RESPONSE_LIMIT (4U * 1024U * 1024U)
#define VR_HTTP_WRITE_CHUNK 384U
#define VR_HTTP_FILE_WRITE_CHUNK (64U * 1024U)
#define VR_HTTP_HEADER_CAPACITY 4096U
#define VR_WORKDIR_INFLIGHT_LIMIT 2U
#define VR_UPLOAD_FINISH_THREADS 2U
#define VR_UPLOAD_ADMISSION_LIMIT 4U
#define VR_MANUAL_DOWNLOAD_INFLIGHT_LIMIT 2U
#define VR_YOUTUBE_SOURCE_IO_INFLIGHT_LIMIT 2U
#define VR_SOCIAL_ACCOUNTS_INFLIGHT_LIMIT 2U
#define VR_WORKDIR_POLL_USECS 20000U

typedef struct vr_http_workdir_job vr_http_workdir_job;
typedef enum {VR_FS_WORKDIR,VR_FS_WORKDIR_CLEANUP,VR_FS_TERMINAL_CLEANUP,VR_FS_EMBEDDING_MODELS,VR_FS_EMBEDDING_MODELS_LIST,VR_FS_WHISPER_MODELS,VR_FS_AGENT_SKILLS,VR_FS_SUBTITLE_QUALITY,VR_FS_SUBTITLE_CONTEXT,VR_FS_INTEL_HARDWARE,VR_FS_REMOTE_MODELS,VR_FS_SUBTITLE_CONTEXT_WRITE,VR_FS_DUB_RETRY,VR_FS_DUB_CREATE,VR_FS_DICTIONARY_IMPORT,VR_FS_MANUAL_PUBLISH,VR_FS_KNOWLEDGE_VALIDATE,VR_FS_P2_APPEND,VR_FS_P2_READ,VR_FS_P2_RESOLVE,VR_FS_SAU_RESOLVE,VR_FS_DICTIONARY_PROMOTE_VALIDATE,VR_FS_PUBLISH_ALL,VR_FS_KNOWLEDGE_IMPORT_VALIDATE,VR_FS_REVIEW_RUN,VR_FS_SOCIAL_JOBS_READ,VR_FS_BILI_ACCOUNTS_READ,VR_FS_BILI_ACCOUNT_SAVE,VR_FS_BILI_ACCOUNT_DISABLE,VR_FS_ASR_TEST_EXTERNAL,VR_FS_ASR_TEST_GROQ,VR_FS_ASR_TEST_CLOUDFLARE,VR_FS_EMBEDDING_TEST,VR_FS_MODEL_PROXY_TEST,VR_FS_MODEL_DOWNLOAD_WHISPER,VR_FS_MODEL_DOWNLOAD_EMBEDDING,VR_FS_MODEL_REMOVE_WHISPER,VR_FS_MODEL_REMOVE_EMBEDDING,VR_FS_KNOWLEDGE_REBUILD_VALIDATE,VR_FS_BILI_JOB_READ,VR_FS_BILI_DIRECT,VR_FS_SYSTEM_OVERVIEW,VR_FS_SYSTEM_RESOURCES,VR_FS_SOCIAL_ACCOUNT_DELETE,VR_FS_SAU_ACCOUNT_DISABLE,VR_FS_SOCIAL_ACCOUNT_CHECK,VR_FS_SAU_RECHECK,VR_FS_DUB_ENGINE_CONTROL,VR_FS_DUB_BATCH,VR_FS_DUB_MOSS_BATCH,VR_FS_DUB_PROVIDER,VR_FS_YOUTUBE_SOURCE_CREATE,VR_FS_YOUTUBE_SCAN_IDENTITY,VR_FS_YOUTUBE_SCAN_ROW,VR_FS_YOUTUBE_DOWNLOAD,VR_FS_SAU_LOGIN_START,VR_FS_SAU_PUBLISH,VR_FS_SAU_ACCOUNT_IMPORT,VR_FS_EGRESS_FETCH,
                VR_FS_SUBTITLE_RECOVER,VR_FS_DUBBING_RECOVER,
                VR_FS_WORKER_OUTPUT_UPLOAD_FINISH,VR_FS_TASK_UPLOAD_FINISH,
                VR_FS_STORAGE_SETTINGS_GET,VR_FS_STORAGE_SETTINGS_PUT} vr_http_fs_kind;
static bool asr_test_kind(vr_http_fs_kind kind){
    return kind==VR_FS_ASR_TEST_EXTERNAL||kind==VR_FS_ASR_TEST_GROQ||kind==VR_FS_ASR_TEST_CLOUDFLARE;
}
#define VR_BILI_INFLIGHT_LIMIT 1U
#define VR_BILI_DEADLINE_MS 20000
#define VR_BILI_RECOMMEND_DEADLINE_MS 150000
#define VR_BILI_RECOMMEND_BODY_SECONDS 15
#define VR_BILI_RECOMMEND_PATH "/bilibili/archive/type/recommend"
#define VR_QUEUE_INFLIGHT_LIMIT 2U

typedef struct vr_http_queue_job vr_http_queue_job;
typedef struct {
    atomic_uint inflight;
    atomic_bool stopping;
    pthread_mutex_t db_lane;
} vr_http_queue_state;

typedef struct vr_http_bili_job vr_http_bili_job;
typedef struct {
    atomic_uint inflight, recommend_inflight;
    atomic_bool stopping;
} vr_http_bili_state;

typedef enum { RAW_OTHER, RAW_LITERAL, RAW_ESCAPED } vr_raw_match;

typedef struct {
    char path[VR_HTTP_PATH_CAPACITY];
    vr_raw_match raw_match;
    char method[VR_HTTP_METHOD_CAPACITY];
    char *response;
    char *request_body;
    size_t request_body_length;
    size_t response_length;
    size_t response_offset;
    unsigned int response_status;
    int file_descriptor;
    uint64_t file_offset;
    uint64_t file_remaining;
    vr_worker_output_upload *worker_upload;
    vr_task_upload *task_upload;
    const char *task_upload_detail;
    unsigned int task_upload_error;
    const char *worker_upload_detail;
    unsigned int worker_upload_error;
    bool wait_for_body;
    bool sau_delete_request;
    enum { VR_BILI_JSON_NONE, VR_BILI_JSON_RECOMMEND, VR_BILI_JSON_PUBLISH } bili_json_request;
    bool bili_json_body_complete;
    size_t bili_json_expected;
    size_t egress_body_expected;
    int64_t egress_body_deadline;
    bool egress_request,egress_body_complete;
    bool response_pending;
    bool streaming_file;
    bool worker_upload_request;
    bool task_upload_request;
    bool dictionary_request,dictionary_body_complete,dictionary_early_response,knowledge_import_request;
    bool sau_login_request,sau_publish_request,sau_import_request,sau_body_complete;
    size_t sau_body_expected;
    bool desktop_grant_request, desktop_grant_body_complete;
    size_t desktop_grant_expected;
    atomic_bool *dictionary_busy_owner;
    size_t dictionary_expected;
    int64_t dictionary_deadline_ms;
    char dictionary_boundary[71];
    vr_http_workdir_job *upload_reservation;
    vr_http_workdir_job *workdir_job;
    vr_dictionary_http_stream *dictionary_stream;
    vr_model_upload_stream *model_upload_stream;
    bool model_upload_request, model_upload_body_complete, model_upload_rx_paused;
    int64_t model_upload_deadline_ms;
    bool dictionary_rx_paused,dictionary_stream_terminal;
    vr_http_bili_job *bili_job;
    vr_http_queue_job *queue_job;
    vr_exec_ticket *ticket;
    struct task_read_job *completed_read;
    struct task_control_job *completed_control;
    bool control_pending;
    struct completion_job *completed_worker;
    bool storage_include_capabilities, storage_ttl_changed;
    int64_t storage_ttl_days;
} vr_http_session;

/* The limit includes bodies in flight, queued finishes and running finishes.
 * Reserve the job before consuming a body: enqueue must be infallible. */
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    pthread_t threads[VR_UPLOAD_FINISH_THREADS];
    size_t nthreads;
    atomic_uint admitted;
    bool stopping;
    vr_http_workdir_job *head, *tail;
} vr_upload_pool;

typedef struct {
    const vr_config *config;
    vr_db_pool *database;
    const char *service_role;
    vr_upload_pool *uploads;
    vr_executor *executor;
    atomic_uint workdir_inflight;
    atomic_uint download_inflight;
    /* The HTTP loop alone reads/writes IDs. Detached workers only release
     * their slot after settling the request, even on socket disconnect. */
    char download_tasks[VR_MANUAL_DOWNLOAD_INFLIGHT_LIMIT][37];
    atomic_bool download_active[VR_MANUAL_DOWNLOAD_INFLIGHT_LIMIT];
    atomic_uint source_io_inflight;
    atomic_uint model_download_inflight;
    atomic_uint model_upload_inflight;
    atomic_bool dictionary_import_busy,knowledge_import_busy;
    vr_http_bili_state *bili_state;
    atomic_uint social_accounts_inflight;
    vr_http_queue_state *queue_state;
    atomic_uint dubbing_status_inflight;
    atomic_uint discovery_inflight;
    atomic_uint bili_publish_inflight;
    atomic_uint task_publish_inflight;
    atomic_uint resource_inflight;
    atomic_uint overview_inflight;
    atomic_uint storage_settings_inflight;
    vr_resource_runtime *resources;
    vr_system_overview_owner *overview;
    vr_realtime *realtime;
} vr_http_context;

struct vr_http_workdir_job {
    atomic_uint references;
    atomic_bool cancelled;
    atomic_bool done;
    vr_http_context *context;
    bool social_accounts;
    vr_http_fs_kind kind;
    char task_id[37];
    size_t download_slot;
    char model_name[VR_HTTP_PATH_CAPACITY];
    bool social_health;
    bool native_sau_list;
    bool plain_error;
    bool dubbing_status;
    bool dubbing_summary;
    bool discovery;
    bool discovery_refresh;
    const char *platform; /* NULL or static allow-listed platform */
    char session_id[37]; /* owned canonical UUID, or empty for accounts */
    char provider_id[129];
    char job_id[37];
    bool cancel_session; /* DELETE only, never set for GET or workdir */
    unsigned int status;
    char dictionary_boundary[71];
    char *request_body;
    size_t request_length;
    char *body;
    vr_error source_io_error;
    vr_worker_output_upload *worker_upload;
    vr_task_upload *task_upload;
    const char *upload_detail;
    vr_upload_pool *upload_pool;
    vr_http_workdir_job *upload_next;
    bool storage_include_capabilities, storage_ttl_changed;
    int64_t storage_ttl_days;
};

static void workdir_job_unref(vr_http_workdir_job *job) {
    if (job != NULL && atomic_fetch_sub(&job->references, 1U) == 1U) {
        if (job->body != NULL) vr_crypto_clear(job->body, strlen(job->body));
        free(job->body);
        if (job->request_body!=NULL) vr_crypto_clear(job->request_body,job->request_length);
        free(job->request_body);
        free(job);
    }
}

/* Only the HTTP event loop ever sees the wsi or its session. Closing a
 * socket releases its reference and signals cancellation; the worker keeps
 * an independent reference until filesystem and SQL work is finished. */
static void workdir_job_cancel(vr_http_session *session) {
    if (session->workdir_job != NULL) {
        atomic_store(&session->workdir_job->cancelled, true);
        workdir_job_unref(session->workdir_job);
        session->workdir_job = NULL;
    }
}

static bool dubbing_setting_kind(vr_http_fs_kind kind) {
    return kind == VR_FS_DUB_BATCH || kind == VR_FS_DUB_MOSS_BATCH || kind == VR_FS_DUB_PROVIDER;
}

static bool model_download_kind(vr_http_fs_kind kind) {
    return kind == VR_FS_MODEL_DOWNLOAD_WHISPER || kind == VR_FS_MODEL_DOWNLOAD_EMBEDDING;
}

typedef struct {
    const char *name, *state;
    size_t name_length, state_length;
    bool unexpected;
} sau_import_fields;

static int sau_import_field(void *opaque,const char *name,const char *filename,
                            bool filename_present,const char *bytes,size_t length){
    (void)filename;
    (void)filename_present;
    sau_import_fields *fields=opaque;
    if(!strcmp(name,"account_name")&&!fields->name){
        fields->name=bytes;
        fields->name_length=length;
    }else if(!strcmp(name,"file")&&!fields->state){
        fields->state=bytes;
        fields->state_length=length;
    }else{
        fields->unexpected=true;
        return 400;
    }
    return 200;
}

static unsigned int sau_import_run(vr_http_workdir_job *job){
    sau_import_fields fields={0};
    int status=vr_multipart_visit_fields_strict(job->dictionary_boundary,job->request_body,
        job->request_length,VR_HTTP_BODY_LIMIT,&job->cancelled,sau_import_field,&fields);
    const bool native=job->native_sau_list;
    const char *response=NULL;
    if(status==503)response="{\"detail\":\"service temporarily unavailable\"}";
    else if(fields.unexpected)response=native?
        "{\"detail\":\"invalid input: unexpected or duplicate multipart field\"}":
        "{\"detail\":\"invalid input: unexpected SAU multipart field\"}";
    else if(status!=200)response=native?
        "{\"detail\":\"invalid input: invalid multipart form\"}":
        "{\"detail\":\"invalid input: malformed SAU multipart form\"}";
    else if(!fields.name)response=native?
        "{\"detail\":\"invalid input: account_name is required\"}":
        "{\"detail\":\"invalid input: SAU account_name missing\"}";
    else if(!fields.state)response=native?
        "{\"detail\":\"invalid input: file is required\"}":
        "{\"detail\":\"invalid input: SAU storage_state file missing\"}";
    if(response){
        job->body=strdup(response);
        return job->body?(status==503?503U:status==413?413U:400U):500U;
    }
    if(native)
        return vr_sau_native_import(job->context->database,job->platform,fields.name,fields.name_length,
            (const unsigned char *)fields.state,fields.state_length,&job->cancelled,&job->body);
    return vr_social_account_import(job->context->config,job->platform,
        fields.name,fields.name_length,(const unsigned char *)fields.state,fields.state_length,
        &job->cancelled,&job->body);
}

static bool publish_receipt_kind(vr_http_fs_kind kind) {
    return kind == VR_FS_P2_RESOLVE || kind == VR_FS_SAU_RESOLVE;
}

static bool youtube_source_io_kind(vr_http_fs_kind kind) {
    return kind == VR_FS_YOUTUBE_SOURCE_CREATE || kind == VR_FS_YOUTUBE_SCAN_IDENTITY ||
           kind == VR_FS_YOUTUBE_SCAN_ROW;
}

/* Keep database and upstream diagnostics out of publication responses. */
static void workdir_publication_response(vr_http_workdir_job *job, int status,
                                         const vr_error *error) {
    if (status == 200 && job->body != NULL) {
        job->status = 200U;
        return;
    }
    if (job->body != NULL) vr_crypto_clear(job->body, strlen(job->body));
    free(job->body);
    job->body = NULL;
    if (status < 400 || status > 599) status = 500;
    job->status = (unsigned int)status;
    const char *detail = status == 502 ? "upstream temporarily unavailable"
        : status == 503 ? "service temporarily unavailable"
        : status == 501 ? "C publication operation is not migrated yet"
        : status >= 500 || !error->message[0] ? "internal server error"
        : error->message;
    if (job->plain_error && status < 500) {
        job->body = strdup(detail);
        return;
    }
    job->plain_error = false;
    vr_json_document *doc = NULL;
    size_t length = 0U;
    if (vr_json_parse("{}", 2U, 128U, &doc, NULL) &&
        vr_json_object_set_string(doc, "detail", detail, strlen(detail), NULL))
        (void)vr_json_write(doc, &job->body, &length, NULL);
    vr_json_document_free(doc);
}

static bool task_publish_kind(vr_http_fs_kind kind) {
    return kind == VR_FS_REVIEW_RUN || kind == VR_FS_MANUAL_PUBLISH || kind == VR_FS_PUBLISH_ALL;
}

static bool storage_settings_kind(vr_http_fs_kind kind) {
    return kind == VR_FS_STORAGE_SETTINGS_GET || kind == VR_FS_STORAGE_SETTINGS_PUT;
}

static bool upload_finish_kind(vr_http_fs_kind kind) {
    return kind == VR_FS_WORKER_OUTPUT_UPLOAD_FINISH || kind == VR_FS_TASK_UPLOAD_FINISH;
}

static bool cleanup_flag_enabled(const char *name);

static void *upload_pool_run(void *argument) {
    vr_upload_pool *pool = argument;
    for (;;) {
        pthread_mutex_lock(&pool->lock);
        while (!pool->head && !pool->stopping)
            pthread_cond_wait(&pool->ready, &pool->lock);
        vr_http_workdir_job *job = pool->head;
        if (job) {
            pool->head = job->upload_next;
            if (!pool->head) pool->tail = NULL;
        }
        pthread_mutex_unlock(&pool->lock);
        if (!job) return NULL;

        /* A disconnect releases the HTTP reference, never a queued file. */
        size_t length = 0U;
        if (job->kind == VR_FS_WORKER_OUTPUT_UPLOAD_FINISH) {
            job->status = (unsigned int)vr_worker_output_upload_finish(
                job->worker_upload, &job->body, &length, &job->upload_detail);
            vr_worker_output_upload_abort(job->worker_upload);
            job->worker_upload = NULL;
        } else {
            job->status = (unsigned int)vr_task_upload_finish(
                job->task_upload, &job->body, &length, &job->upload_detail);
            vr_task_upload_abort(job->task_upload);
            job->task_upload = NULL;
        }
        if (job->status == 200U || job->status == 201U) {
            if (job->body == NULL || length == 0U) job->status = 500U;
        }
        atomic_fetch_sub(&pool->admitted, 1U);
        atomic_store(&job->done, true);
        workdir_job_unref(job);
    }
}

static void *workdir_job_run(void *argument) {
    vr_http_workdir_job *job = argument;
    vr_http_context *context = job->context;
    atomic_uint *counter = job->kind == VR_FS_YOUTUBE_DOWNLOAD ? &context->download_inflight
        : job->kind == VR_FS_BILI_DIRECT ? &context->bili_publish_inflight
        : task_publish_kind(job->kind) ? &context->task_publish_inflight
        : storage_settings_kind(job->kind) ? &context->storage_settings_inflight
        : youtube_source_io_kind(job->kind) ? &context->source_io_inflight
        : model_download_kind(job->kind) ? &context->model_download_inflight
        : job->social_accounts ? &context->social_accounts_inflight
        : job->dubbing_status ? &context->dubbing_status_inflight
        : job->discovery ? &context->discovery_inflight : job->kind==VR_FS_SYSTEM_RESOURCES ? &context->resource_inflight :
          job->kind==VR_FS_SYSTEM_OVERVIEW ? &context->overview_inflight : &context->workdir_inflight;
    if (storage_settings_kind(job->kind)) {
        size_t length = 0U;
        vr_error error = {0};
        const bool ok = !atomic_load(&job->cancelled) && (job->kind == VR_FS_STORAGE_SETTINGS_PUT
            ? vr_settings_storage_update_json(context->database, job->storage_ttl_changed,
                job->storage_ttl_days, &job->body, &length, &error)
            : vr_settings_storage_json(context->database, job->storage_include_capabilities,
                cleanup_flag_enabled("VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP"),
                vr_terminal_scan_enabled(), context->config->cleanup_grace_seconds / 3600U,
                &job->body, &length, &error));
        job->status = ok ? HTTP_STATUS_OK : HTTP_STATUS_INTERNAL_SERVER_ERROR;
        if (!ok && (error.code == VR_ERROR_LOCK_BUSY || error.code == VR_ERROR_UNAVAILABLE)) {
            job->status = 503U;
            job->body = strdup("{\"detail\":\"storage settings temporarily unavailable\"}");
        }
    } else if (job->kind == VR_FS_EGRESS_FETCH) {
        vr_egress_fetch_error error={0};
        if(vr_egress_fetch_http(job->request_body,job->request_length,&job->cancelled,&job->body,&error)){
            job->status=200U;
        }else{
            job->status=error.status?error.status:502U;
            vr_json_document *doc=NULL;
            size_t length=0;
            const char *detail=error.detail?error.detail:"egress fetch failed";
            if(vr_json_parse("{}",2U,128U,&doc,NULL)&&vr_json_object_set_string(doc,"detail",detail,strlen(detail),NULL))
                (void)vr_json_write(doc,&job->body,&length,NULL);
            vr_json_document_free(doc);
        }
    } else if (job->kind == VR_FS_SUBTITLE_RECOVER || job->kind == VR_FS_DUBBING_RECOVER) {
        vr_error error = {0};
        const char *root = context->config->storage_root;
        const bool recovered = job->kind == VR_FS_SUBTITLE_RECOVER
            ? vr_worker_recover_failed_subtitle(context->database, root, job->job_id, &error)
            : vr_worker_recover_failed_dubbing(context->database, root, job->job_id, &error);
        if (recovered) {
            job->status = 202U;
            job->body = strdup("{\"state\":\"pending\"}");
        } else if (error.code == VR_ERROR_NOT_FOUND) {
            job->status = 404U;
            job->body = strdup("{\"detail\":\"operation not found\"}");
        } else if (error.code == VR_ERROR_CONFLICT || error.code == VR_ERROR_INVALID_ARGUMENT) {
            job->status = 409U;
            job->body = strdup("{\"detail\":\"operation cannot be safely recovered\"}");
        } else if (error.code == VR_ERROR_UNAVAILABLE || error.code == VR_ERROR_LOCK_BUSY) {
            job->status = 503U;
            job->body = strdup("{\"detail\":\"recovery temporarily unavailable\"}");
        }
        if (job->body == NULL) job->status = 500U;
    } else if (job->kind == VR_FS_YOUTUBE_DOWNLOAD) {
        /* Mirror the Rust spawned manual operation. The socket only owns
         * the response. A disconnect must not cancel an admitted lease. */
        vr_error error = {0};
        int status = vr_task_youtube_download_json(context->database, context->config,
                                                   job->task_id, &job->body, &error);
        atomic_store(&context->download_active[job->download_slot],false);
        job->status = status >= 200 && status <= 599 ? (unsigned)status : 500U;
    } else if(job->kind==VR_FS_MODEL_REMOVE_WHISPER||job->kind==VR_FS_MODEL_REMOVE_EMBEDDING){
        job->status=(unsigned)vr_subtitle_model_remove(context->database,&context->queue_state->db_lane,
            job->kind==VR_FS_MODEL_REMOVE_EMBEDDING,job->model_name,&job->cancelled,&job->body);
    } else if (youtube_source_io_kind(job->kind)) {
        /* Admission owns the operation. HTTP disconnect only discards the reply. */
        size_t length = 0U;
        bool succeeded;
        if (job->kind == VR_FS_YOUTUBE_SOURCE_CREATE) {
            succeeded = vr_youtube_sources_create_json(context->database, context->config,
                job->request_body, job->request_length, &job->body, &length, &job->source_io_error);
        } else if (job->kind == VR_FS_YOUTUBE_SCAN_IDENTITY) {
            succeeded = vr_youtube_sources_scan_identity_json(context->database, context->config,
                job->request_body, job->request_length, &job->body, &length, &job->source_io_error);
        } else {
            char path[sizeof("/youtube/sources//scan") + 36U];
            (void)snprintf(path, sizeof(path), "/youtube/sources/%s/scan", job->task_id);
            succeeded = vr_youtube_sources_scan_json(context->database, context->config,
                path, job->request_body, job->request_length, &job->body, &length,
                &job->source_io_error);
        }
        job->status = succeeded && job->body && length ? 200U : 500U;
    } else if(model_download_kind(job->kind)){
        job->status=(unsigned)vr_subtitle_model_download(context->database,&context->queue_state->db_lane,
            job->kind==VR_FS_MODEL_DOWNLOAD_EMBEDDING,job->request_body,job->request_length,
            &job->cancelled,&job->body,&job->plain_error);
    } else if(job->kind==VR_FS_EMBEDDING_TEST){
#ifdef VR_WITH_EMBEDDING_PROVIDER_TESTS
        job->status=(unsigned int)vr_embedding_diagnostic_run(context->database,job->request_body,job->request_length,
#else
        job->status=(unsigned int)vr_subtitle_embedding_test_preflight(job->request_body,job->request_length,
#endif
            &job->cancelled,&job->body,&job->plain_error);
#ifdef VR_WITH_KNOWLEDGE_WRITES
    } else if(job->kind==VR_FS_KNOWLEDGE_REBUILD_VALIDATE||job->kind==VR_FS_KNOWLEDGE_VALIDATE||
              job->kind==VR_FS_KNOWLEDGE_IMPORT_VALIDATE||job->kind==VR_FS_DICTIONARY_PROMOTE_VALIDATE){
        vr_knowledge_operation op=job->kind==VR_FS_KNOWLEDGE_REBUILD_VALIDATE?VR_KNOW_REBUILD:
            job->kind==VR_FS_KNOWLEDGE_IMPORT_VALIDATE?VR_KNOW_IMPORT:
            job->kind==VR_FS_DICTIONARY_PROMOTE_VALIDATE?VR_KNOW_PROMOTE:VR_KNOW_ITEM;
        job->status=(unsigned)vr_knowledge_http_run(op,context->database,&context->queue_state->db_lane,
            job->request_body,job->request_length,job->dictionary_boundary,&job->cancelled,&job->body,&job->plain_error);
#else
    } else if(job->kind==VR_FS_KNOWLEDGE_REBUILD_VALIDATE){
        const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
        bool enabled=gate&&(!strcmp(gate,"true")||!strcmp(gate,"1"));
        job->status=(unsigned int)vr_subtitle_knowledge_rebuild_preflight(job->request_body,
            job->request_length,enabled,&job->cancelled,&job->body,&job->plain_error);
#endif
    } else if(job->kind==VR_FS_MODEL_PROXY_TEST){
        job->status=(unsigned int)vr_subtitle_model_proxy_diagnostic_run(context->database,job->request_body,
            job->request_length,&job->cancelled,&job->body,&job->plain_error);
    } else if (dubbing_setting_kind(job->kind)) {
        job->status = vr_dubbing_settings_update(context->config, context->database,
            job->kind == VR_FS_DUB_PROVIDER ? VR_DUBBING_SETTING_PROVIDER :
            job->kind == VR_FS_DUB_MOSS_BATCH ? VR_DUBBING_SETTING_MOSS_BATCH : VR_DUBBING_SETTING_BATCH, job->request_body, job->request_length,
            &job->cancelled, &job->body, &job->plain_error);
    } else if(job->kind==VR_FS_DUB_ENGINE_CONTROL){
        job->status=vr_dubbing_engine_control(context->config,context->database,job->request_body,job->request_length,
            &job->cancelled,&job->body,&job->plain_error);
    } else if(asr_test_kind(job->kind)){
        vr_asr_test_kind kind=job->kind==VR_FS_ASR_TEST_EXTERNAL?VR_ASR_TEST_EXTERNAL:
            job->kind==VR_FS_ASR_TEST_GROQ?VR_ASR_TEST_GROQ:VR_ASR_TEST_CLOUDFLARE;
#ifdef VR_WITH_ASR_PROVIDER_TESTS
        job->status=(unsigned int)vr_asr_diagnostic_run(context->database,kind,job->request_body,job->request_length,
#else
        job->status=(unsigned int)vr_subtitle_asr_test_preflight(kind,job->request_body,job->request_length,
#endif
            &job->cancelled,&job->body,&job->plain_error);
#ifndef VR_WITH_KNOWLEDGE_WRITES
    } else if(job->kind==VR_FS_KNOWLEDGE_VALIDATE||job->kind==VR_FS_KNOWLEDGE_IMPORT_VALIDATE){
        const char *detail=NULL;
        job->status=(unsigned int)(job->kind==VR_FS_KNOWLEDGE_IMPORT_VALIDATE
            ?vr_knowledge_import_validate(job->dictionary_boundary,job->request_body,job->request_length,&job->cancelled,&job->body,&detail)
            :vr_knowledge_upsert_validate(job->request_body,job->request_length,&job->cancelled,&detail,&job->plain_error));
        if(detail&&!job->body){
            if(job->plain_error)job->body=strdup(detail);
            else{
                char message[256];
                int n=snprintf(message,sizeof(message),"{\"detail\":\"%s\"}",detail);
                if(n>0&&(size_t)n<sizeof(message))job->body=strdup(message);
            }
        }
    } else if (job->kind==VR_FS_DICTIONARY_PROMOTE_VALIDATE) {
        vr_error error;
        job->status=(unsigned int)vr_dictionary_promote_preflight(context->database,&context->queue_state->db_lane,
            &job->cancelled,job->request_body,job->request_length,&job->body,&error);
#endif
    } else if (job->kind==VR_FS_DICTIONARY_IMPORT) {
        vr_error error;
        job->status=(unsigned int)vr_dictionary_import_http_core(context->database,&context->queue_state->db_lane,
            job->dictionary_boundary,job->request_body,job->request_length,&job->cancelled,&job->body,&error);
    } else if (job->discovery) {
        job->status = vr_bilibili_discovery(context->database, job->discovery_refresh, &job->cancelled, &job->body);
    } else if (job->dubbing_status) {
        job->status = vr_dubbing_status(context->config, context->database, job->dubbing_summary,
                                        &job->cancelled, &job->body);
    } else if (job->social_accounts) {
        if (job->kind==VR_FS_SOCIAL_ACCOUNT_DELETE)
            job->status=vr_social_account_delete(context->config,job->session_id,&job->cancelled,&job->body);
        else if (job->kind==VR_FS_SAU_RECHECK)
            job->status=vr_sau_native_recheck(context->database,job->session_id,&job->cancelled,&job->body);
        else if (job->kind==VR_FS_SAU_ACCOUNT_IMPORT)
            job->status=sau_import_run(job);
        else if (job->kind==VR_FS_SAU_PUBLISH)
            job->status=vr_sau_direct_http(context->database,context->config->sau_external_publisher,
                job->platform,job->request_body,job->request_length,&job->cancelled,&job->body,&job->plain_error);
        else if (job->kind==VR_FS_SAU_LOGIN_START)
            job->status=vr_sau_login_http(context->config,context->database,job->native_sau_list,job->platform,
                job->request_body,job->request_length,&job->cancelled,&job->body,&job->plain_error);
        else if (job->kind==VR_FS_SOCIAL_ACCOUNT_CHECK)
            job->status=vr_social_account_check(context->config,job->session_id,&job->cancelled,&job->body);
        else if (job->kind==VR_FS_SAU_ACCOUNT_DISABLE)
            job->status=vr_sau_native_account_disable(context->database,job->session_id,&job->cancelled,&job->body);
        else if (job->native_sau_list && job->cancel_session && job->session_id[0] &&
                 context->config->sau_login_cancel_allowed)
            job->status = vr_sau_native_session_cancel(context->database, job->session_id,
                                                        &job->cancelled, &job->body);
        else if (job->native_sau_list && job->session_id[0])
            job->status = vr_sau_native_session(context->database, job->session_id, &job->cancelled, &job->body);
        else if (job->native_sau_list)
            job->status = vr_sau_native_accounts(context->database, job->platform, &job->cancelled, &job->body);
        else if (job->social_health)
            job->status = vr_social_health_get(context->config, &job->cancelled, &job->body);
        else if (job->cancel_session)
            job->status = vr_social_login_session_cancel(context->config, job->session_id,
                                                         &job->cancelled, &job->body);
        else if (job->session_id[0])
            job->status = vr_social_login_session_get(context->config, job->session_id,
                                                      &job->cancelled, &job->body);
        else
            job->status = vr_social_accounts_get(context->config, job->platform,
                                                 &job->cancelled, &job->body);
    } else if (job->kind == VR_FS_P2_APPEND || job->kind == VR_FS_P2_READ ||
               publish_receipt_kind(job->kind)) {
        vr_error error = {0};
        int status;
        if (job->kind == VR_FS_P2_READ)
            status = vr_bili_p2_read(context->database, job->task_id, job->job_id,
                                    &job->cancelled, &job->body, &error);
        else if (job->kind == VR_FS_P2_RESOLVE)
            status = vr_bili_p2_resolve(context->database, context->config, job->task_id, job->job_id,
                                       job->request_body, job->request_length, &job->cancelled,
                                       &job->body, &job->plain_error, &error);
        else if (job->kind == VR_FS_SAU_RESOLVE)
            status = vr_sau_receipt_resolve(context->database, job->task_id, job->job_id,
                                           job->request_body, job->request_length, &job->cancelled,
                                           &job->body, &job->plain_error, &error);
        else
            status = vr_bili_p2_admit(context->database, context->config, job->task_id, job->job_id,
                                      job->request_body, job->request_length, &job->cancelled,
                                      &job->body, &job->plain_error, &error);
        workdir_publication_response(job, status, &error);
    } else if (job->kind == VR_FS_SYSTEM_OVERVIEW) {
        size_t len=0;
        vr_error error={0};
        if(vr_system_overview_read(context->overview,context->database,&job->cancelled,&job->body,&len,&error))job->status=200U;
        else if(error.code==VR_ERROR_INTERNAL)job->status=500U;
        else if(error.code==VR_ERROR_UNAVAILABLE&&!strcmp(error.message,"overview database query timed out"))job->status=502U;
        else job->status=503U;
        if(!job->body)job->body=strdup(job->status==500U?"{\"detail\":\"internal server error\"}":
            job->status==502U?"{\"detail\":\"upstream temporarily unavailable\"}":"{\"detail\":\"system overview unavailable\"}");
    } else if (job->kind == VR_FS_SYSTEM_RESOURCES) {
        job->status=(unsigned int)vr_resource_runtime_read(context->resources,context->database,&job->cancelled,&job->body);
        if(!job->body)job->body=strdup(job->status==503U?"{\"detail\":\"resource sampling unavailable\"}":"{\"detail\":\"internal server error\"}");
    } else if (job->kind == VR_FS_BILI_DIRECT) {
        vr_error error = {0};
        const int status = vr_bili_direct_enqueue_v1(context->database, context->config,
            job->request_body ? job->request_body : "", job->request_length,
            &job->cancelled, &job->body, &job->plain_error, &error);
        workdir_publication_response(job, status, &error);
    } else if (job->kind == VR_FS_BILI_JOB_READ) {
        job->status=vr_bilibili_job_read(context->database,job->job_id,&job->cancelled,&job->body);
    } else if (job->kind == VR_FS_BILI_ACCOUNT_SAVE || job->kind == VR_FS_BILI_ACCOUNT_DISABLE) {
        vr_error error = {0};
        const int status = job->kind == VR_FS_BILI_ACCOUNT_SAVE
            ? vr_bilibili_named_account_save(context->database, job->request_body,
                                             job->request_length, &job->body, &error)
            : vr_bilibili_named_account_disable(context->database, job->job_id,
                                                &job->body, &error);
        job->status = (unsigned)status;
        if (status == 422 || (status == 400 && !strcmp(error.message,"invalid JSON body"))) {
            job->plain_error = true;
            job->body = strdup(status == 422 ? "Failed to deserialize the JSON body into the target type"
                                             : "Failed to parse the request body as JSON");
        } else if (status == 400 || status == 404) {
            const char *prefix = status == 400 ? "invalid input: " : "resource not found: ";
            char detail[512];
            vr_json_document *doc = NULL;
            size_t length = 0U;
            (void)snprintf(detail, sizeof(detail), "%s%s", prefix, error.message);
            if (vr_json_parse("{}", 2U, sizeof(detail), &doc, NULL) &&
                vr_json_object_set_string(doc, "detail", detail, strlen(detail), NULL))
                (void)vr_json_write(doc, &job->body, &length, NULL);
            vr_json_document_free(doc);
        }
    } else if (job->kind == VR_FS_BILI_ACCOUNTS_READ) {
        job->status=vr_bilibili_accounts_read(context->database,&job->cancelled,&job->body);
    } else if (job->kind == VR_FS_SOCIAL_JOBS_READ) {
        vr_error error;
        int status=vr_social_publish_read(context->database,job->task_id,job->job_id,&job->cancelled,&job->body,&error);
        job->status=(unsigned int)status;
        if(status!=200){
            vr_json_document *doc=NULL;size_t length=0U;
            if(!vr_json_parse("{}",2U,128U,&doc,NULL)||
               !vr_json_object_set_string(doc,"detail",error.message,strlen(error.message),NULL)||
               !vr_json_write(doc,&job->body,&length,NULL))job->status=500U;
            vr_json_document_free(doc);
        }
    } else if (job->kind == VR_FS_PUBLISH_ALL) {
        vr_error error;
        int status=vr_publish_all_guard(context->database,context->config,job->task_id,job->request_body,
            job->request_length,&job->cancelled,&job->body,&job->plain_error,&error);
        job->status=(unsigned int)status;
        if(status!=200){
            if(job->plain_error)job->body=strdup(error.message);
            else{
                vr_json_document *doc=NULL;size_t length=0U;
                if(!vr_json_parse("{}",2U,128U,&doc,NULL)||
                   !vr_json_object_set_string(doc,"detail",error.message,strlen(error.message),NULL)||
                   !vr_json_write(doc,&job->body,&length,NULL))job->status=500U;
                vr_json_document_free(doc);
            }
        }
    } else if (job->kind == VR_FS_REVIEW_RUN) {
        vr_error error;
        int status=vr_publish_review_run(context->database,context->config->storage_root,job->task_id,
            job->request_body,job->request_length,&job->cancelled,&job->body,&job->plain_error,&error);
        job->status=(unsigned int)status;
        if(status!=200){
            if(job->plain_error)job->body=strdup(error.message);
            else{
                char detail[sizeof(error.message)+32U];
                snprintf(detail,sizeof(detail),"%s%s",status==400?"invalid input: ":status==404?"resource not found: ":"",error.message);
                vr_json_document *doc=NULL;size_t length=0U;
                if(!vr_json_parse("{}",2U,128U,&doc,NULL)||
                   !vr_json_object_set_string(doc,"detail",detail,strlen(detail),NULL)||
                   !vr_json_write(doc,&job->body,&length,NULL))job->status=500U;
                vr_json_document_free(doc);
            }
        }
    } else if (job->kind == VR_FS_MANUAL_PUBLISH) {
        vr_error error = {0};
        const int status=vr_manual_publish_action(context->database,context->config,job->task_id,
            job->request_body,job->request_length,&job->cancelled,&job->body,&job->plain_error,&error);
        workdir_publication_response(job, status, &error);
    } else if (job->kind == VR_FS_DUB_RETRY || job->kind==VR_FS_DUB_CREATE) {
        const char *runtime=context->config->youdub_runtime;
        if (!runtime) runtime=getenv("VIDEOROLL_YOUDUB_RUNTIME");
        if (!runtime) runtime="/DATA/youdub-runtime";
        vr_error error;
        int status=job->kind==VR_FS_DUB_RETRY?
            vr_dubbing_retry_admission(context->database,runtime,context->config->storage_root,job->task_id,job->job_id,
                                        &job->cancelled,&job->body,&error):
            vr_manual_dubbing_admission(context->database,context->config,job->task_id,
                job->request_body,job->request_length,&job->cancelled,&job->body,&error);
        job->status=(unsigned int)status;
        if (status!=200 || !job->body) {
            free(job->body);job->body=NULL;
            if (status==200) job->status=500U;
            char detail[1024];vr_json_document *doc=NULL;size_t length=0U;
            (void)snprintf(detail,sizeof(detail),"%s%s",
                status==400?"invalid input: ":status==404?"resource not found: ":status==409?"conflict: ":"",
                status==502?"upstream temporarily unavailable":status>=500||status==200?"internal server error":error.message);
            if (!vr_json_parse("{}",2U,128U,&doc,&error) ||
                !vr_json_object_set_string(doc,"detail",detail,strlen(detail),&error) ||
                !vr_json_write(doc,&job->body,&length,&error)) {
                free(job->body);job->body=NULL;
                job->status=500U;
            }
            vr_json_document_free(doc);
        }
    } else if (job->kind != VR_FS_WORKDIR && job->kind != VR_FS_WORKDIR_CLEANUP && job->kind != VR_FS_TERMINAL_CLEANUP) {
        vr_error error;
        job->status = (unsigned int)(job->kind == VR_FS_SUBTITLE_QUALITY
            ? vr_subtitle_quality_read(context->database, &context->queue_state->db_lane,
                                       context->config->storage_root, job->task_id, &job->cancelled, &job->body, &error)
            : job->kind == VR_FS_SUBTITLE_CONTEXT_WRITE
              ? vr_subtitle_translation_context_write(context->database,&context->queue_state->db_lane,
                  context->config->storage_root,job->task_id,job->request_body,job->request_length,&job->cancelled,&job->body,&error)
            : job->kind == VR_FS_SUBTITLE_CONTEXT
              ? vr_subtitle_translation_context_read(context->database, &context->queue_state->db_lane,
                  context->config->storage_root, job->task_id, &job->cancelled, &job->body, &error)
            : job->kind == VR_FS_REMOTE_MODELS
            ? vr_subtitle_remote_models_read(context->database,&context->queue_state->db_lane,job->provider_id,&job->cancelled,&job->body,&error)
            : job->kind == VR_FS_INTEL_HARDWARE
            ? vr_subtitle_intel_hardware_read(&job->cancelled, &job->body, &error)
            : job->kind == VR_FS_WHISPER_MODELS
            ? vr_subtitle_whisper_models_read(&job->cancelled, &job->body, &error)
            : job->kind == VR_FS_AGENT_SKILLS
              ? vr_subtitle_agent_skills_read(context->database, &context->queue_state->db_lane,
                                              &job->cancelled, &job->body, &error)
              : job->kind == VR_FS_EMBEDDING_MODELS_LIST
              ? vr_subtitle_embedding_models_list(context->database,&context->queue_state->db_lane,
                    job->request_body,job->request_length,&job->cancelled,&job->body,&error)
              : vr_subtitle_embedding_models_read(context->database, &context->queue_state->db_lane,
                                                &job->cancelled, &job->body, &error));
    } else if(job->kind==VR_FS_WORKDIR_CLEANUP||job->kind==VR_FS_TERMINAL_CLEANUP){
        vr_error error;vr_error_clear(&error);
        const char *detail=NULL;
        job->status=(unsigned)(job->kind==VR_FS_WORKDIR_CLEANUP
            ? vr_workdir_cleanup(context->database,&job->cancelled,&job->body,&detail,&error)
            : vr_terminal_cleanup_execute(context->database,context->config,&job->cancelled,&job->body,&detail,&error));
        if(!job->body&&detail){
            vr_json_document *doc=NULL;size_t n=0;
            if(vr_json_parse("{}",2,128,&doc,NULL)&&vr_json_object_set_string(doc,"detail",detail,strlen(detail),NULL))
                (void)vr_json_write(doc,&job->body,&n,NULL);
            vr_json_document_free(doc);
        }
    } else {
        vr_error error;
        job->status = vr_workdir_maintenance_json(context->database, &job->cancelled,
                                                   &job->body, &error) ? 200U : 500U;
    }
    if(job->kind==VR_FS_DICTIONARY_IMPORT)atomic_store(&context->dictionary_import_busy,false);
    if(job->kind==VR_FS_KNOWLEDGE_IMPORT_VALIDATE)atomic_store(&context->knowledge_import_busy,false);
    atomic_store(&job->done, true);
    workdir_job_unref(job);
    atomic_fetch_sub(counter, 1U);
    return NULL;
}


struct vr_http_bili_job {
    atomic_uint references;
    atomic_bool cancelled,done;
    vr_http_bili_state *state;
    vr_db_pool *database;
    bool categories, recommendation, plain_error;
    char *request_body;
    size_t request_length;
    char account_id[37];
    int64_t deadline_ms;
    int status;
    char *response;
    vr_error error;
};

static int64_t bili_http_now_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static void bili_job_unref(vr_http_bili_job *job){
    if(job&&atomic_fetch_sub(&job->references,1U)==1U){
        if(job->response){vr_crypto_clear(job->response,strlen(job->response));free(job->response);}
        vr_crypto_clear(job->request_body,job->request_length);
        free(job->request_body);
        vr_crypto_clear(job,sizeof(*job));free(job);
    }
}
static void bili_job_cancel(vr_http_session *session){
    if(session->bili_job){
        atomic_store(&session->bili_job->cancelled,true);
        bili_job_unref(session->bili_job);session->bili_job=NULL;
    }
}
static void *bili_job_run(void *argument){
    vr_http_bili_job *job=argument;
    vr_http_bili_state *state=job->state;
    atomic_uint *inflight=job->recommendation?&state->recommend_inflight:&state->inflight;
    if(job->recommendation){
        job->status=vr_bili_recommend_v1(job->database,job->request_body?job->request_body:"",job->request_length,
            &job->cancelled,&state->stopping,job->deadline_ms,&job->response,&job->plain_error,&job->error);
    }else if(job->account_id[0]){
        job->status=vr_bilibili_named_account_check(job->database,job->account_id,&job->cancelled,
            &state->stopping,job->deadline_ms,&job->response,&job->error);
    }else{
        job->status=vr_bilibili_metadata_read(job->database,job->categories,&job->cancelled,
            &state->stopping,job->deadline_ms,&job->response,&job->error);
    }
    atomic_store(&job->done,true);
    bili_job_unref(job);
    atomic_fetch_sub(inflight,1U);
    return NULL;
}

/* One running queue DB operation per listener (standalone pool has only two
 * connections), one waiting job. Worker owns request copy and no wsi/session.
 * Session teardown marks cancelled; queued writes recheck before mutation. */
struct vr_http_queue_job {
    atomic_uint references;
    atomic_bool cancelled,done;
    vr_http_queue_state *state;
    vr_db_pool *database;
    uint32_t worker_count;
    bool write,embedding,task_queue,translate_settings,auto_profile,provider_catalog,translate_test,plain_error;
    int64_t task_queue_limit;
    bool agent_videos,asr_runtime,queue_pause,cleanup_progress,render_profiles;
    int64_t video_limit,video_offset;
    char video_search[513];
    const char *storage_root;
    bool provider_update,provider_delete;char provider_id[VR_HTTP_PATH_CAPACITY];
    char *request;
    size_t length;
    int status;
    const char *detail;
    char owned_detail[512];
    char *response;
};
static void queue_job_unref(vr_http_queue_job *job) {
    if (job && atomic_fetch_sub(&job->references,1U)==1U) {
        vr_crypto_clear(job->request,job->length);
        free(job->request);free(job->response);free(job);
    }
}
static void queue_job_cancel(vr_http_session *session) {
    if (session->queue_job) {
        atomic_store(&session->queue_job->cancelled,true);
        queue_job_unref(session->queue_job);session->queue_job=NULL;
    }
}
#ifdef VR_WITH_TRANSLATE_PROVIDER_TESTS
/* Keep settings work serialized. Network waits never own the DB lane. */
static void run_translation_diagnostic(vr_http_queue_job *job) {
    vr_http_queue_state *state=job->state;
    vr_error error={0};
    vr_db_result *rows=NULL;
    yyjson_doc *docs[3]={NULL};
    yyjson_mut_doc *result=NULL;
    vr_translate_test_input input={0};
    bool ready=false;
    if (pthread_mutex_lock(&state->db_lane)!=0) return;
    if (atomic_load(&job->cancelled) || atomic_load(&state->stopping)) goto release;
    job->status=vr_translate_test_admit(job->database,job->request,job->length,
        &job->detail,&job->plain_error,&error,&ready);
    if (!ready) goto release;
    ready=false;
    job->status=500;
    job->detail="internal server error";
    if (vr_translate_test_parse(job->request,job->length,&input,&error)!=200) goto release;
    /* A single snapshot binds provider selection and credentials together. */
    if (!vr_db_query_params(job->database,
        "SELECT CASE WHEN octet_length(value_json::text)<=4194304 THEN value_json::text "
        "WHEN value_json IS NULL THEN '{}' END FROM unnest(ARRAY['subtitle.translate',"
        "'subtitle.auto_profile','subtitle.model_providers']) WITH ORDINALITY AS k(name,pos) "
        "LEFT JOIN app_settings ON key=k.name ORDER BY k.pos",0,NULL,&rows,&error) ||
        vr_db_result_rows(rows)!=3U) goto release;
    for (size_t i=0;i<3U;++i) {
        size_t n=0;
        const char *raw=vr_db_result_value(rows,i,0,&n);
        if (!raw || !(docs[i]=yyjson_read(raw,n,0))) goto release;
    }
    ready=true;
release:
    vr_db_result_free(rows);
    pthread_mutex_unlock(&state->db_lane);
    if (ready && !atomic_load(&job->cancelled) && !atomic_load(&state->stopping)) {
        if (vr_translate_test_execute_snapshot(job->database,&state->db_lane,&input,
                yyjson_doc_get_root(docs[0]),yyjson_doc_get_root(docs[1]),yyjson_doc_get_root(docs[2]),
                getenv("VIDEOROLL_V2_INDEX_ENDPOINT"),&job->cancelled,&result,&error)) {
            job->response=yyjson_mut_write(result,0,NULL);
            if (job->response) job->status=200;
        } else if (error.code==VR_ERROR_INVALID_ARGUMENT || error.code==VR_ERROR_NOT_FOUND) {
            job->status=error.code==VR_ERROR_NOT_FOUND?404:400;
            snprintf(job->owned_detail,sizeof(job->owned_detail),"%s%s",
                     job->status==404?"resource not found: ":"invalid input: ",error.message);
            job->detail=job->owned_detail;
        } else if (error.code!=VR_ERROR_OUT_OF_MEMORY && error.code!=VR_ERROR_INTERNAL) {
            job->status=502;
            job->detail="upstream temporarily unavailable";
        }
    }
    yyjson_mut_doc_free(result);
    for (size_t i=0;i<3U;++i) yyjson_doc_free(docs[i]);
    vr_translate_test_input_clear(&input);
}
#endif

static void *queue_job_run(void *argument) {
    vr_http_queue_job *job=argument;
    vr_http_queue_state *state=job->state;
    job->status=503;
    job->detail="queue service unavailable";
#ifdef VR_WITH_TRANSLATE_PROVIDER_TESTS
    if (job->translate_test) run_translation_diagnostic(job);
    else
#endif
    if (pthread_mutex_lock(&state->db_lane)==0) {
        if (!atomic_load(&job->cancelled) && !atomic_load(&state->stopping)) {
            vr_error error;
            if(job->render_profiles){
                job->status=vr_render_profiles(job->database,job->write,job->request,job->length,&job->cancelled,
                    &job->response,job->owned_detail,&job->plain_error,&error);
                job->detail=job->owned_detail;
            }else if(job->queue_pause){
                job->status=vr_queue_pause_put(job->database,job->request,job->length,&job->cancelled,
                    &job->response,&job->detail,&job->plain_error,&error);
            }else if(job->cleanup_progress){
                job->status=vr_terminal_cleanup_progress(job->database,&job->response,&error)?200:500;
                job->detail="internal server error";
            }else if(job->asr_runtime){
                job->status=vr_subtitle_asr_runtime_read(job->database,job->storage_root,&job->cancelled,&job->response,&error)?200:500;
                job->detail="internal server error";
            }else if(job->agent_videos){
                job->status=vr_subtitle_agent_videos(job->database,job->video_search[0]?job->video_search:NULL,
                    job->video_limit,job->video_offset,&job->response,&error)?200:500;
                job->detail="internal server error";
            }else if(job->translate_test){
                job->status=vr_translate_test_validate(job->database,job->request,job->length,&job->detail,&job->plain_error,&error);
            }else if(job->provider_catalog){
                job->status=job->provider_delete?
                    vr_subtitle_provider_delete(job->database,job->provider_id,&job->response,&job->detail,&error):job->provider_update?
                    vr_subtitle_provider_update(job->database,job->provider_id,job->request,job->length,&job->response,&job->detail,&error):job->write?
                    vr_subtitle_provider_create(job->database,job->request,job->length,&job->response,&job->detail,&error):
                    vr_subtitle_provider_catalog(job->database,&job->response,&job->detail,&error);
                if(job->detail){snprintf(job->owned_detail,sizeof(job->owned_detail),"%s",job->detail);job->detail=job->owned_detail;}
            } else if(job->auto_profile){
                job->status=job->write?
                    vr_subtitle_auto_profile_write(job->database,job->request,job->length,&job->response,&job->detail,&error):
                    (vr_subtitle_auto_profile_read(job->database,&job->response,&error)?200:500);
                /* Original AppError::Database masks GET read/decode
                 * failures as generic500, not a queue admission failure. */
                if(!job->write&&job->status==500)job->detail="internal server error";
                if(job->detail){snprintf(job->owned_detail,sizeof(job->owned_detail),"%s",job->detail);job->detail=job->owned_detail;}
            } else if (job->translate_settings) {
                job->status=job->write?
                    vr_subtitle_translate_settings_write(job->database,job->request,job->length,&job->response,&job->detail,&error):
                    vr_subtitle_translate_settings_read(job->database,&job->response,&job->detail,&error);
                /* Some provider errors are TLS strings. Copy to job-owned
                 * memory before the detached worker exits. */
                if(job->detail){snprintf(job->owned_detail,sizeof(job->owned_detail),"%s",job->detail);job->detail=job->owned_detail;}
            } else if (job->write) {
                job->status=vr_subtitle_queue_settings_write(job->database,job->worker_count,
                                job->request,job->length,&job->response,&job->detail,&error);
            } else {
                job->status=(job->embedding?
                    vr_subtitle_embedding_runtime_read(job->database,&job->response,&error):
                    (job->task_queue?vr_subtitle_task_queue_read(job->database,job->worker_count,job->task_queue_limit,job->storage_root,&job->cancelled,&job->response,&error):
                     vr_subtitle_broker_snapshot(job->database,&job->response,&error)))?200:500;
                job->detail="internal server error";
            }
        }
        (void)pthread_mutex_unlock(&state->db_lane);
    }
    atomic_store(&job->done,true);
    queue_job_unref(job);
    atomic_fetch_sub(&state->inflight,1U);
    return NULL;
}

static int queue_response(struct lws *wsi, vr_http_session *session,
                          unsigned int status, const char *json_body);
static int queue_header_only(struct lws *wsi,unsigned int status,size_t length,const char *type,const char *allow);
static int queue_response_with_type(struct lws *wsi, vr_http_session *session,
                                    unsigned int status, const char *body,
                                    const char *content_type,
                                    const char *set_cookie, const char *retry_after);

static int queue_render_management_detail(struct lws *wsi,
                                          vr_http_session *session,
                                          unsigned int status,
                                          const char *detail);

static volatile sig_atomic_t vr_stop_requested;

static void request_stop(int signal_number) {
    (void)signal_number;
    vr_stop_requested = 1;
}

static const char *http_method_name(int method) {
    switch (method) {
    case LWSHUMETH_GET: return "GET";
    case LWSHUMETH_POST: return "POST";
    case LWSHUMETH_PUT: return "PUT";
    case LWSHUMETH_PATCH: return "PATCH";
    case LWSHUMETH_DELETE: return "DELETE";
    case LWSHUMETH_HEAD: return "HEAD";
    case LWSHUMETH_OPTIONS: return "OPTIONS";
    default: return "UNKNOWN";
    }
}

static void release_upload_reservation(vr_http_session *session) {
    if (session->upload_reservation) {
        atomic_fetch_sub(&session->upload_reservation->upload_pool->admitted, 1U);
        workdir_job_unref(session->upload_reservation);
        session->upload_reservation = NULL;
    }
}

static void clear_task_read(struct task_read_job *job);
static void clear_task_control(struct task_control_job *job);
static void clear_completion(struct completion_job *job);
static void reset_session(vr_http_session *session) {
    vr_executor_cancel(session->ticket);
    clear_task_read(session->completed_read);
    clear_task_control(session->completed_control);
    clear_completion(session->completed_worker);
    release_upload_reservation(session);
    vr_dictionary_http_stream_cancel(&session->dictionary_stream);
    vr_model_upload_stream_cancel(&session->model_upload_stream);
    workdir_job_cancel(session);
    if(session->dictionary_busy_owner)atomic_store(session->dictionary_busy_owner,false);
    bili_job_cancel(session);
    queue_job_cancel(session);
    if (session->worker_upload != NULL) {
        vr_worker_output_upload_abort(session->worker_upload);
        session->worker_upload = NULL;
    }
    if (session->task_upload != NULL) {
        vr_task_upload_abort(session->task_upload);
        session->task_upload = NULL;
    }
    if (session->streaming_file && session->file_descriptor >= 0) {
        (void)close(session->file_descriptor);
    }
    vr_crypto_clear(session->request_body, session->request_body_length);
    free(session->request_body);
    vr_crypto_clear(session->response, session->response_length);
    free(session->response);
    memset(session, 0, sizeof(*session));
}

/* LWS 4.3.5 normalizes the URI before any HTTP callback. Keep a bounded
 * prefix of the GET request line per accepted HTTP/1 socket, never query
 * bytes or headers. opaque_user_data belongs to realtime, not this parser. */
typedef struct {
    unsigned char prefix[sizeof("GET ") + 3U * sizeof("/api/v1/subtitle/agents/videos")];
    size_t used;
    bool stopped, complete;
} vr_raw_target;

static void observe_target(vr_raw_target *target, const unsigned char *buf, int len) {
    static const char get[] = "GET ";
    for (int i = 0; i < len && !target->stopped; ++i) {
        unsigned char c = buf[i];
        if (target->used < sizeof(get)-1U) {
            if (c != get[target->used]) { target->stopped = true; break; }
        } else if (c == '?' || c == ' ') {
            target->complete = target->stopped = true;
            break;
        } else if (c <= ' ' || target->used == sizeof(target->prefix)) {
            target->stopped = true;
            break;
        }
        target->prefix[target->used++] = c;
    }
}

/* Compare against the normalized path. Axum's gateway may decode letters
 * within a segment, but never an encoded separator. */
static vr_raw_match match_target(const vr_raw_target *target, const char *uri, int len) {
    if (!target || !target->complete) return RAW_OTHER;
    static const char hex[] = "0123456789ABCDEF";
    size_t pos = sizeof("GET ")-1U;
    vr_raw_match result = RAW_LITERAL;
    for (int i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)uri[i];
        if (pos == target->used) return RAW_OTHER;
        if (target->prefix[pos] == c) { ++pos; continue; }
        if (c == '/' || target->prefix[pos] != '%' || target->used-pos < 3U ||
            toupper(target->prefix[pos+1U]) != hex[c >> 4] ||
            toupper(target->prefix[pos+2U]) != hex[c & 15U]) return RAW_OTHER;
        pos += 3U;
        result = RAW_ESCAPED;
    }
    return pos == target->used ? result : RAW_OTHER;
}

static const char *contract_path(const char *path) {
    static const char prefix[] = "/api/v1";
    static const char auth_prefix[] = "/api/auth";
    static const char legacy_worker_prefix[] = "/api/render-workers/v1";
    static const char native_worker_prefix[] = "/render-workers/v1";
    if (strcmp(path, "/health") == 0 || strcmp(path, "/ready") == 0) {
        return path;
    }
    if (strncmp(path, legacy_worker_prefix, sizeof(legacy_worker_prefix) - 1U) == 0 &&
        (path[sizeof(legacy_worker_prefix) - 1U] == '/' ||
         path[sizeof(legacy_worker_prefix) - 1U] == '\0')) {
        return path + 4U;
    }
    if (strncmp(path, native_worker_prefix, sizeof(native_worker_prefix) - 1U) == 0 &&
        (path[sizeof(native_worker_prefix) - 1U] == '/' ||
         path[sizeof(native_worker_prefix) - 1U] == '\0')) {
        return path;
    }
    if (strncmp(path, auth_prefix, sizeof(auth_prefix) - 1U) == 0 &&
        (path[sizeof(auth_prefix) - 1U] == '/' || path[sizeof(auth_prefix) - 1U] == '\0')) {
        const char *stripped = path + 4U;
        return stripped[0] == '\0' ? "/" : stripped;
    }
    if (strncmp(path, prefix, sizeof(prefix) - 1U) == 0 &&
        (path[sizeof(prefix) - 1U] == '/' || path[sizeof(prefix) - 1U] == '\0')) {
        const char *stripped = path + sizeof(prefix) - 1U;
        return stripped[0] == '\0' ? "/" : stripped;
    }
    return NULL;
}

static bool copy_header(struct lws *wsi, enum lws_token_indexes token,
                        char output[VR_HTTP_HEADER_CAPACITY]) {
    const int length = lws_hdr_total_length(wsi, token);
    int copied;
    output[0] = '\0';
    if (length <= 0 || (size_t)length >= VR_HTTP_HEADER_CAPACITY) {
        return true;
    }
    copied = lws_hdr_copy(wsi, output, (int)VR_HTTP_HEADER_CAPACITY, token);
    if (copied < 0) {
        output[0] = '\0';
        return false;
    }
    output[(size_t)copied < VR_HTTP_HEADER_CAPACITY ? (size_t)copied : 0U] = '\0';
    return true;
}

/* Native/legacy worker bearer handlers read HeaderMap::get (first
 * Authorization field), with HeaderValue::to_str before token validation.
 * LWS aggregate copies can include NUL bytes and comma-join repeats.
 * Validate all raw field bytes/lengths before using the first fragment;
 * do not reinterpret a valid credential prefix followed by NUL. */
static bool worker_copy_authorization(struct lws *wsi,
                                      char output[VR_HTTP_HEADER_CAPACITY]) {
    const enum lws_token_indexes token=WSI_TOKEN_HTTP_AUTHORIZATION;
    const int total=lws_hdr_total_length(wsi,token);
    memset(output,0xff,VR_HTTP_HEADER_CAPACITY);
    if (total==0) goto absent;
    if (total<0 || (size_t)total>=VR_HTTP_HEADER_CAPACITY) goto invalid;
    int copied=lws_hdr_copy(wsi,output,(int)VR_HTTP_HEADER_CAPACITY,token);
    if (copied!=total || memchr(output,'\0',(size_t)total)!=NULL ||
        output[total]!='\0') goto invalid;
    for (int i=0;i<total;++i) {
        const unsigned char c=(unsigned char)output[i];
        if ((c<32U && c!='\t') || c==127U) goto invalid;
    }
    const int first=lws_hdr_fragment_length(wsi,token,0);
    if (first<0 || first>total) goto invalid;
    /* Clear the aggregate (which may include another credential) before
     * retaining only the exact first field in the caller's buffer. */
    memset(output,0xff,VR_HTTP_HEADER_CAPACITY);
    copied=lws_hdr_copy_fragment(wsi,output,(int)VR_HTTP_HEADER_CAPACITY,token,0);
    if (copied!=first || memchr(output,'\0',(size_t)first)!=NULL ||
        output[first]!='\0') goto invalid;
    for (int i=0;i<first;++i) {
        /* Hyper accepts obs-text bytes in a field value, but Rust
         * HeaderValue::to_str only admits visible ASCII or HTAB. Treat
         * a non-ASCII first field as absent, preserving JSON/Query
         * extraction ordering for otherwise valid HTTP messages. */
        if ((unsigned char)output[i]>=127U) goto absent;
    }
    memset(output+(size_t)first+1U,0,VR_HTTP_HEADER_CAPACITY-(size_t)first-1U);
    return true;
absent:
    vr_crypto_clear(output,VR_HTTP_HEADER_CAPACITY);
    return true;
invalid:
    vr_crypto_clear(output,VR_HTTP_HEADER_CAPACITY);
    return false;
}

static bool copy_internal_token_header(struct lws *wsi,
                                       char output[VR_HTTP_HEADER_CAPACITY]) {
    static const char name[] = "x-videoroll-v2-internal-token:";
    int copied;
    const int length = lws_hdr_custom_length(wsi, name, (int)(sizeof(name) - 1U));
    output[0] = '\0';
    if (length <= 0 || (size_t)length >= VR_HTTP_HEADER_CAPACITY) {
        return true;
    }
    copied = lws_hdr_custom_copy(wsi, output, (int)VR_HTTP_HEADER_CAPACITY,
                                 name, (int)(sizeof(name) - 1U));
    if (copied < 0) {
        output[0] = '\0';
        return false;
    }
    output[(size_t)copied < VR_HTTP_HEADER_CAPACITY ? (size_t)copied : 0U] = '\0';
    return true;
}

static bool copy_custom_header(struct lws *wsi, const char *name,
                              char output[VR_HTTP_HEADER_CAPACITY]) {
    const int name_length = (int)strlen(name);
    const int length = lws_hdr_custom_length(wsi, name, name_length);
    int copied;
    output[0] = '\0';
    if (length <= 0 || (size_t)length >= VR_HTTP_HEADER_CAPACITY) {
        return true;
    }
    copied = lws_hdr_custom_copy(wsi, output, (int)VR_HTTP_HEADER_CAPACITY,
                                 name, name_length);
    if (copied < 0) {
        output[0] = '\0';
        return false;
    }
    output[(size_t)copied < VR_HTTP_HEADER_CAPACITY ? (size_t)copied : 0U] = '\0';
    return true;
}

static bool local_worker_peer(struct lws *wsi) {
    char ip[64];
    struct in6_addr v6;
    unsigned char v[4];
    if (!lws_get_peer_simple(wsi, ip, sizeof(ip)))
        return false;
    if (inet_pton(AF_INET, ip, v) == 1)
        return v[0] == 10 || v[0] == 127 || (v[0] == 172 && v[1] >= 16 && v[1] <= 31) ||
               (v[0] == 192 && v[1] == 168) || (v[0] == 169 && v[1] == 254);
    return inet_pton(AF_INET6, ip, &v6) == 1 &&
           (IN6_IS_ADDR_LOOPBACK(&v6) || IN6_IS_ADDR_LINKLOCAL(&v6) ||
            (v6.s6_addr[0] & 0xfe) == 0xfc);
}

static bool public_auth_endpoint(const vr_route_contract *route) {
    if (route == NULL || strcmp(route->service, "orchestrator_api") != 0) {
        return false;
    }
    /* The remote YouTube route has its own Bearer auth on POST, and its
     * retired GET must remain publicly discoverable with HTTP 410. */
    if (strcmp(route->path, "/remote/auto/youtube") == 0) {
        return true;
    }
    return strcmp(route->path, "/auth/status") == 0 ||
            strcmp(route->path, "/auth/login") == 0 ||
            strcmp(route->path, "/auth/logout") == 0 ||
            strcmp(route->path, "/auth/setup") == 0 ||
            strcmp(route->path, "/render-workers/v1/protocol") == 0;
}

static bool query_limit(struct lws *wsi, char value[32], long long *limit,
                        bool *provided) {
    char raw[320]; /* lws copies intervening query fragments too */
    char *end = NULL;
    long long parsed;
    int length = lws_get_urlarg_by_name_safe(wsi, "limit", raw, (int)sizeof(raw));
    *provided = length >= 0;
    if (length < 0) {
        *limit = 50;
        (void)snprintf(value, 32U, "%d", 50);
        return true;
    }
    if (length >= 63 || length == 0 || strlen(raw) != (size_t)length) {
        return false;
    }
    errno = 0;
    parsed = strtoll(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0') {
        return false;
    }
    if (parsed < 1) {
        parsed = 1;
    } else if (parsed > 500) {
        parsed = 500;
    }
    *limit = parsed;
    return snprintf(value, 32U, "%lld", parsed) > 0;
}

/* lws_get_urlarg_by_name_safe returns "absent" on an oversized preceding
 * argument. Bound every fragment first, including the name and '='. */
static bool task_query_bounded(struct lws *wsi) {
    for (int i = 0; i < 64; ++i) {
        int len = lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, i);
        if (len <= 0) return true;
        if (len > 258) return false;
    }
    return false;
}

static bool query_status(struct lws *wsi, char status[320], bool *provided) {
    int length = lws_get_urlarg_by_name_safe(wsi, "status=", status, 320);
    *provided = length >= 0;
    if (length < 0) {
        status[0] = '\0';
        return true;
    }
    return length > 0 && length < 63 && strlen(status) == (size_t)length && vr_task_status_valid(status);
}

static int respond_task_read(struct lws *wsi, vr_http_session *session,
                             vr_task_read_status result,
                             vr_json_payload *payload) {
    int response;
    if (result == VR_TASK_READ_NOT_FOUND) {
        return queue_response(wsi, session, HTTP_STATUS_NOT_FOUND,
                              "{\"detail\":\"resource not found: task not found\"}");
    }
    if (result == VR_TASK_READ_ITEM_NOT_FOUND) {
        return queue_response(wsi, session, HTTP_STATUS_NOT_FOUND,
                              "{\"detail\":\"resource not found: publish_meta not saved\"}");
    }
    if (result != VR_TASK_READ_OK || payload == NULL || payload->data == NULL) {
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    response = queue_response(wsi, session, HTTP_STATUS_OK, payload->data);
    vr_json_payload_clear(payload);
    return response;
}

typedef enum { TASK_LIST, TASK_DETAIL, TASK_PIPELINE, READY_PROBE } task_read_kind;
struct task_read_job {
    /* Only finish_task_read (on the owner) may use these two fields. */
    struct lws *wsi;
    vr_http_session *session;
    const vr_http_context *context;
    task_read_kind kind;
    char key[64], cursor[65], q[257];
    long long limit;
    vr_task_read_status result;
    vr_json_payload payload;
};
static void clear_task_read(struct task_read_job *job) {
    if (!job) return;
    vr_json_payload_clear(&job->payload);
    free(job);
}
/* Resolve columns in the API search path without taking locks on hot tables.
 * A missing relation resolves to NULL, which cannot match pg_attribute. */
static const char ready_sql[] =
    "SELECT 1 WHERE NOT EXISTS (SELECT FROM (VALUES "
    "('tasks','id source_type source_url source_license source_proof_url status stopped_status priority created_by error_code error_message retry_count created_at updated_at'),"
    "('task_media_summary','task_id storage_key title author duration_seconds thumbnail_url'),"
    "('app_settings','key value_json'),"
    "('publish_jobs','id task_id platform state upload_active upload_progress updated_at'),"
    "('vr2_jobs','id workflow_id stage state'),('vr2_workflows','id task_id'),"
    "('assets','task_id storage_key')) AS r(rel,cols) "
    "CROSS JOIN LATERAL string_to_table(cols,' ') AS c(col) "
    "WHERE NOT EXISTS (SELECT FROM pg_attribute a WHERE a.attrelid=to_regclass(rel) "
    "AND a.attname=col::name AND NOT a.attisdropped))";

static bool ready_local_workers(void) {
    const char *root = getenv("VIDEOROLL_C_WORKER_PID_ROOT");
    if (!root) return true; /* API-only hosts have no local consumer contract. */
    if (*root != '/' || !vr_asr_openvino_installed()) return false;
    struct stat st;
    if (stat(vr_asr_native_path(), &st) || !S_ISREG(st.st_mode)) return false;
    static const char *roles[] = {"download-worker", "subtitle-worker", "render-worker",
                                  "dubbing-worker", "publish-worker"};
    for (size_t i = 0; i < sizeof roles / sizeof roles[0]; ++i)
        if (!vr_consumer_ready(root, roles[i])) return false;
    return true;
}

static void *run_task_read(void *arg) {
    struct task_read_job *job = arg;
    const vr_http_context *ctx = job->context;
    vr_error error = {0};
    switch (job->kind) {
    case TASK_LIST:
        job->result = vr_task_list_page_json(ctx->database, job->key[0] ? job->key : NULL,
            job->limit, job->cursor[0] ? job->cursor : NULL, job->q[0] ? job->q : NULL,
            &job->payload, &error);
        break;
    case TASK_DETAIL:
        job->result = vr_task_get_json(ctx->database, ctx->config->storage_root,
            job->key, &job->payload, &error);
        break;
    case TASK_PIPELINE:
        job->result = vr_task_pipeline_json(ctx->database, job->key, job->limit,
            &job->payload, &error);
        break;
    case READY_PROBE: {
        vr_db_result *result = NULL;
        if (vr_db_query_params(ctx->database, ready_sql, 0, NULL, &result, &error) &&
            vr_db_result_rows(result) == 1 && ready_local_workers()) {
            job->payload.data = strdup("{\"database\":\"ok\"}");
            job->result = VR_TASK_READ_OK;
        }
        vr_db_result_free(result);
        break;
    }
    }
    return NULL;
}
static void finish_task_read(void *arg, bool cancelled) {
    struct task_read_job *job = arg;
    if (cancelled) { clear_task_read(job); return; }
    job->session->ticket = NULL;
    job->session->completed_read = job;
    /* Write only inside the LWS callback, never in the worker or drain. */
    lws_set_timer_usecs(job->wsi, 1);
}
static int submit_task_read(struct lws *wsi, vr_http_session *session,
                            const vr_http_context *ctx, task_read_kind kind,
                            const char *key, long long limit, const char *cursor, const char *q) {
    struct task_read_job *job = calloc(1, sizeof(*job));
    if (job) {
        job->wsi = wsi;
        job->session = session;
        job->context = ctx;
        job->kind = kind;
        job->limit = limit;
        if (cursor) snprintf(job->cursor, sizeof(job->cursor), "%s", cursor);
        if (q) snprintf(job->q, sizeof(job->q), "%s", q);
        if (key) snprintf(job->key, sizeof(job->key), "%s", key);
        session->ticket = vr_executor_submit(ctx->executor,
            kind == READY_PROBE ? VR_EXEC_READY : VR_EXEC_DB, run_task_read, job, finish_task_read);
    }
    if (!job || !session->ticket) {
        free(job);
        return queue_response(wsi, session, 503U, "{\"detail\":\"read capacity exhausted\"}");
    }
    /* Queue time counts. Leave room for transient locks above the normal
     * 500ms list latency target; readiness has its own lane and deadline. */
    lws_set_timer_usecs(wsi, kind == READY_PROBE ? 100000U : 1000000U);
    return 0;
}

static int list_tasks(struct lws *wsi, vr_http_session *session,
                      const vr_http_context *context) {
    char status[320];
    char limit_value[32];
    bool status_provided;
    bool limit_provided;
    long long limit;
    if (!task_query_bounded(wsi) || !query_status(wsi, status, &status_provided)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid TaskStatus filter\"}");
    }
    if (!query_limit(wsi, limit_value, &limit, &limit_provided)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid limit query parameter\"}");
    }
    (void)limit_provided;
    (void)limit_value;
    char cursor_buf[320], q_buf[320];
    int cn = lws_get_urlarg_by_name_safe(wsi, "cursor=", cursor_buf, (int)sizeof(cursor_buf));
    int qn = lws_get_urlarg_by_name_safe(wsi, "q=", q_buf, (int)sizeof(q_buf));
    const char *cursor = cn < 0 ? NULL : cursor_buf;
    const char *q = qn <= 0 ? NULL : q_buf;
    if (cn > 64 || qn > 256 || (cursor && strlen(cursor) != (size_t)cn) ||
        (q && strlen(q) != (size_t)qn) || !vr_task_cursor_valid(cursor)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid cursor or search query\"}");
    }
    return submit_task_read(wsi, session, context, TASK_LIST, status_provided ? status : NULL, limit, cursor, q);
}

static bool valid_uuid_text(const char *input) {
    size_t index;
    if (input == NULL || strlen(input) != 36U) {
        return false;
    }
    for (index = 0U; index < 36U; ++index) {
        const char byte = input[index];
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (byte != '-') {
                return false;
            }
        } else if (!((byte >= '0' && byte <= '9') ||
                     (byte >= 'a' && byte <= 'f') ||
                     (byte >= 'A' && byte <= 'F'))) {
            return false;
        }
    }
    return true;
}

static bool task_uuid_from_path(const char *path, const char *suffix, char output[37]) {
    static const char prefix[] = "/tasks/";
    const char *segment;
    if (strncmp(path, prefix, sizeof(prefix) - 1U) != 0) {
        return false;
    }
    segment = path + sizeof(prefix) - 1U;
    if (strlen(segment) < 36U || !valid_uuid_text(segment)) {
        char candidate[37];
        if (strlen(segment) < 36U) {
            return false;
        }
        memcpy(candidate, segment, 36U);
        candidate[36] = '\0';
        if (!valid_uuid_text(candidate)) {
            return false;
        }
        memcpy(output, candidate, sizeof(candidate));
    } else {
        memcpy(output, segment, 37U);
    }
    if (suffix != NULL) {
        return strcmp(segment + 36U, suffix) == 0;
    }
    return segment[36] == '\0';
}

static bool task_asset_ids_from_path(const char *path, const char *tail,
                                     char task_id[37], char asset_id[37]) {
    static const char prefix[] = "/tasks/";
    static const char assets_segment[] = "/assets/";
    const char *task_segment;
    const char *asset_segment;
    if (path == NULL || task_id == NULL || asset_id == NULL ||
        strncmp(path, prefix, sizeof(prefix) - 1U) != 0) return false;
    task_segment = path + sizeof(prefix) - 1U;
    if (strlen(task_segment) != 36U + sizeof(assets_segment) - 1U + 36U +
                                (tail == NULL ? 0U : 1U + strlen(tail)) ||
        task_segment[36] != '/' ||
        memcmp(task_segment + 36U, assets_segment,
               sizeof(assets_segment) - 1U) != 0) return false;
    asset_segment = task_segment + 36U + sizeof(assets_segment) - 1U;
    memcpy(task_id, task_segment, 36U);
    task_id[36] = '\0';
    if (!valid_uuid_text(task_id) ||
        (tail == NULL ? asset_segment[36] != '\0' :
         asset_segment[36] != '/' || strcmp(asset_segment + 37U, tail) != 0)) return false;
    memcpy(asset_id, asset_segment, 36U);
    asset_id[36] = '\0';
    return valid_uuid_text(asset_id);
}

/* Selected task/render/SAU session reads, worker artifact reads and
 * separately verified task stop/resume Path routes use this extractor.
 * Match uuid 1.29.3 and Axum 0.8.9 diagnostic precedence without changing
 * other write or worker validation. */
static bool read_task_uuid(const char *value, size_t length, char output[37],
                           char reason[128]) {
    const char *inner = value;
    size_t width = length;
    size_t error_offset = 0U;
    bool formatted = length == 36U;
    bool wrapped = false;
    if (length != 36U && length >= 2U && value[0] == '{' && value[length-1U] == '}') {
        inner = value+1U;
        width = length-2U;
        error_offset = length == 38U ? 0U : 1U;
        formatted = true;
        wrapped = true;
    } else if (length != 36U && length >= 9U && strncasecmp(value,"urn:uuid:",9U)==0) {
        inner = value+9U;
        width = length-9U;
        error_offset = length == 45U ? 0U : 9U;
        formatted = true;
        wrapped = true;
    }
    size_t groups[5] = {0}, group = 0U, digit_count = 0U;
    char digits[32];
    int32_t i = 0;
    /* Reject invalid UTF8 before character diagnostics as Axum does. */
    while (i < (int32_t)length) {
        UChar32 cp;
        U8_NEXT((const uint8_t*)value,i,(int32_t)length,cp);
        if (cp < 0) {
            (void)snprintf(reason,128U,"non-UTF8 input");
            return false;
        }
    }
    if (length == 0U || length > 45U) {
        (void)snprintf(reason,128U,"invalid length: found %zu",length);
        return false;
    }
    i = 0;
    while (i < (int32_t)width) {
        int32_t start = i;
        UChar32 cp;
        U8_NEXT((const uint8_t*)inner,i,(int32_t)width,cp);
        if ((cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'f') ||
            (cp >= 'A' && cp <= 'F')) {
            if (group < 5U) ++groups[group];
            if (digit_count < sizeof(digits))
                digits[digit_count] = (char)(cp >= 'A' && cp <= 'F' ? cp + ('a'-'A') : cp);
            ++digit_count;
        } else if (cp == '-') {
            formatted = true;
            ++group;
        } else {
            (void)snprintf(reason,128U,"invalid character: found `%.*s` at %zu",
                           (int)(i-start),inner+start,(size_t)start+error_offset);
            return false;
        }
    }
    if (!formatted) {
        if (width != 32U || digit_count != 32U) {
            (void)snprintf(reason,128U,"invalid length: found %zu",length);
            return false;
        }
    } else {
        static const size_t sizes[] = {8U,4U,4U,4U,12U};
        if (group != 4U) {
            (void)snprintf(reason,128U,"invalid group count: expected 5, found %zu",group+1U);
            return false;
        }
        for (size_t g=0U;g<5U;++g) {
            if (groups[g] != sizes[g]) {
                (void)snprintf(reason,128U,"invalid group length in group %zu: expected %zu, found %zu",
                               g,sizes[g],groups[g]);
                return false;
            }
        }
        if (width != 36U || digit_count != 32U ||
            (wrapped && length != 38U && length != 45U)) {
            (void)snprintf(reason,128U,"invalid group length in group 4: expected 12, found %zu",groups[4]);
            return false;
        }
    }
    size_t pos=0U;
    for (size_t n=0U;n<36U;++n)
        output[n]=(n==8U||n==13U||n==18U||n==23U)?'-':digits[pos++];
    output[36]='\0';
    return true;
}

static bool read_uuid_from_path(const char *path, const char *prefix,
                                const char *key, const char *suffix,
                                     char output[37], char message[VR_HTTP_PATH_CAPACITY+256U]) {
    const size_t prefix_length = strlen(prefix);
    if (strncmp(path,prefix,prefix_length)!=0) goto bad_path;
    const char *value=path+prefix_length;
    const char *end=strchr(value,'/');
    const size_t length=end?(size_t)(end-value):strlen(value);
    if ((suffix && (!end || strcmp(end,suffix)!=0)) || (!suffix && end)) goto bad_path;
    char reason[128];
    if (read_task_uuid(value,length,output,reason)) return true;
    if (strcmp(reason,"non-UTF8 input")==0)
        (void)snprintf(message,VR_HTTP_PATH_CAPACITY+256U,"Invalid URL: Invalid UTF-8 in `%s`",key);
    else
        (void)snprintf(message,VR_HTTP_PATH_CAPACITY+256U,
                       "Invalid URL: Cannot parse `%s` with value `%.*s`: UUID parsing failed: %s",
                       key,(int)length,value,reason);
    return false;
bad_path:
    (void)snprintf(message,VR_HTTP_PATH_CAPACITY+256U,"Invalid URL: invalid %s path",strcmp(key,"execution_id")==0 ? "execution" : "task");
    return false;
}

static bool read_task_uuid_from_path(const char *path, const char *suffix,
                                     char output[37], char message[VR_HTTP_PATH_CAPACITY+256U]) {
    return read_uuid_from_path(path, "/tasks/", "id", suffix, output, message);
}

static bool read_task_asset_uuids(const char *path, const char *tail,
                                 char task_id[37], char asset_id[37],
                                 char message[VR_HTTP_PATH_CAPACITY + 256U]) {
    static const char prefix[] = "/tasks/";
    static const char assets[] = "/assets/";
    if (strncmp(path, prefix, sizeof(prefix) - 1U) != 0) goto invalid_path;
    const char *task = path + sizeof(prefix) - 1U;
    const char *separator = strchr(task, '/');
    if (separator == NULL || separator == task ||
        strncmp(separator, assets, sizeof(assets) - 1U) != 0) goto invalid_path;
    const char *asset = separator + sizeof(assets) - 1U;
    const char *suffix = strchr(asset, '/');
    if (suffix == NULL || suffix == asset || strcmp(suffix + 1U, tail) != 0)
        goto invalid_path;

    const char *values[] = {task, asset};
    const char *keys[] = {"id", "asset_id"};
    const size_t lengths[] = {(size_t)(separator - task), (size_t)(suffix - asset)};
    char *ids[] = {task_id, asset_id};
    char reasons[2][128];
    bool valid[2];
    /* Axum rejects invalid UTF-8 before parsing either UUID. */
    for (size_t i = 0U; i < 2U; ++i) {
        valid[i] = read_task_uuid(values[i], lengths[i], ids[i], reasons[i]);
        if (!valid[i] && strcmp(reasons[i], "non-UTF8 input") == 0) {
            (void)snprintf(message, VR_HTTP_PATH_CAPACITY + 256U,
                           "Invalid URL: Invalid UTF-8 in `%s`", keys[i]);
            return false;
        }
    }
    for (size_t i = 0U; i < 2U; ++i) {
        if (!valid[i]) {
            (void)snprintf(message, VR_HTTP_PATH_CAPACITY + 256U,
                           "Invalid URL: Cannot parse `%s` with value `%.*s`: UUID parsing failed: %s",
                           keys[i], (int)lengths[i], values[i], reasons[i]);
            return false;
        }
    }
    return true;

invalid_path:
    (void)snprintf(message, VR_HTTP_PATH_CAPACITY + 256U, "Invalid URL: invalid task asset path");
    return false;
}

static int get_task(struct lws *wsi, vr_http_session *session,
                    const vr_http_context *context, const char *path) {
    char id[37];
    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_task_uuid_from_path(path, NULL, id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    return submit_task_read(wsi, session, context, TASK_DETAIL, id, 0, NULL, NULL);
}

static int get_task_pipeline(struct lws *wsi, vr_http_session *session,
                             const vr_http_context *context, const char *path) {
    char id[37], invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U], limit_value[32];
    bool limit_provided;
    long long limit;
    if (!read_task_uuid_from_path(path, "/pipeline", id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    if (!query_limit(wsi, limit_value, &limit, &limit_provided)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid limit query parameter\"}");
    }
    return submit_task_read(wsi, session, context, TASK_PIPELINE, id, limit > 100 ? 100 : limit, NULL, NULL);
}

struct task_control_job {
    /* Only the executor's owner callback may touch the HTTP connection. */
    struct lws *wsi;
    vr_http_session *session;
    vr_db_pool *database;
    char task_id[37];
    bool stop;
    size_t matched, changed;
    int status;
    vr_error error;
    vr_task_read_status read_status;
    vr_json_payload payload;
};

static void clear_task_control(struct task_control_job *job) {
    if (!job) return;
    vr_json_payload_clear(&job->payload);
    free(job);
}

static void *run_task_control(void *arg) {
    struct task_control_job *job = arg;
    if (!job->task_id[0]) {
        job->status = vr_task_control_bulk(job->database, job->stop, &job->matched,
                                           &job->changed, &job->error);
    } else {
        job->status = vr_task_control(job->database, job->task_id, job->stop, &job->error);
        if (job->status == HTTP_STATUS_OK)
            job->read_status = vr_task_get_visible_json(job->database, job->task_id,
                                                        &job->payload, &job->error);
    }
    return NULL;
}

static void finish_task_control(void *arg, bool cancelled) {
    struct task_control_job *job = arg;
    if (cancelled) { clear_task_control(job); return; }
    job->session->ticket = NULL;
    job->session->control_pending = false;
    job->session->completed_control = job;
    lws_set_timer_usecs(job->wsi, 1);
}

static int respond_task_control(struct lws *wsi, vr_http_session *session,
                                struct task_control_job *job) {
    const int status = job->status;
    if (status != HTTP_STATUS_OK) {
        char detail[384];
        const char *prefix = status == HTTP_STATUS_BAD_REQUEST ? "invalid input: " :
                             status == HTTP_STATUS_NOT_FOUND ? "resource not found: " :
                             status == 409U ? "conflict: " : "";
        const char *message = status == HTTP_STATUS_INTERNAL_SERVER_ERROR
            ? "internal server error" : job->error.message;
        const int length = snprintf(detail, sizeof(detail), "%s%s", prefix, message);
        if (length < 0 || (size_t)length >= sizeof(detail))
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        return queue_render_management_detail(wsi, session, (unsigned int)status,
                                              detail);
    }
    if (job->task_id[0])
        return respond_task_read(wsi, session, job->read_status, &job->payload);
    char response[128];
    const int length = snprintf(response, sizeof(response),
        "{\"matched_count\":%zu,\"changed_count\":%zu}",
        job->matched, job->changed);
    if (length < 0 || (size_t)length >= sizeof(response))
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    return queue_response(wsi, session, HTTP_STATUS_OK, response);
}

static int submit_task_control(struct lws *wsi, vr_http_session *session,
                               const vr_http_context *context, const char *path,
                               const char *handler) {
    const bool stop = !strcmp(handler, "stop_task") || !strcmp(handler, "stop_all_tasks");
    char task_id[37] = {0}, invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (path && !read_task_uuid_from_path(path, stop ? "/actions/stop" : "/actions/resume",
                                          task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    struct task_control_job *job = calloc(1, sizeof(*job));
    if (job) {
        job->wsi = wsi;
        job->session = session;
        job->database = context->database;
        job->stop = stop;
        memcpy(job->task_id, task_id, sizeof(task_id));
        session->ticket = vr_executor_submit(context->executor, VR_EXEC_DB, run_task_control,
                                             job, finish_task_control);
    }
    if (!job || !session->ticket) {
        free(job);
        return queue_response(wsi, session, 503U, "{\"detail\":\"task control capacity exhausted\"}");
    }
    session->control_pending = true;
    /* Include queue time. Bulk control can atomically update up to 1000 tasks. */
    lws_set_timer_usecs(wsi, path ? 5000000U : 30000000U);
    return 0;
}

static int create_task(struct lws *wsi, vr_http_session *session,
                       const vr_http_context *context) {
    vr_json_payload payload = {0};
    vr_error error;
    const int status = vr_task_create_json(
        context->database, context->config->storage_root,
        session->request_body, session->request_body_length,
        &payload, &error);
    if (status != HTTP_STATUS_OK && status != 201U) {
        char detail[384];
        const char *prefix = status == HTTP_STATUS_BAD_REQUEST ? "invalid input: " :
                             status == HTTP_STATUS_NOT_FOUND ? "resource not found: " :
                             status == 409U ? "conflict: " : "";
        const char *message = status == HTTP_STATUS_INTERNAL_SERVER_ERROR
            ? "internal server error" : error.message;
        const int length = snprintf(detail, sizeof(detail), "%s%s", prefix,
                                    message == NULL ? "internal server error" : message);
        if (length < 0 || (size_t)length >= sizeof(detail))
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        return queue_render_management_detail(wsi, session, (unsigned int)status,
                                              detail);
    }
    if (payload.data == NULL || payload.length == 0U) {
        vr_json_payload_clear(&payload);
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    const int response = queue_response(wsi, session, (unsigned int)status,
                                        payload.data);
    vr_json_payload_clear(&payload);
    return response;
}

static int get_task_youtube_metadata(struct lws *wsi, vr_http_session *session,
                                     const vr_http_context *context, const char *path) {
    char task_id[37];
    char *response = NULL;
    vr_error error;
    vr_error_clear(&error);
    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_task_uuid_from_path(path, "/youtube_meta", task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    int status = vr_task_youtube_metadata(context->database,
        context->config->storage_root, task_id, &response, &error);
    if (status != 200) {
        const char *message = status == 500 ? "internal server error" : error.message;
        return queue_render_management_detail(wsi, session, (unsigned int)status, message);
    }
    int queued = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return queued;
}

static int post_task_youtube_metadata(struct lws *wsi, vr_http_session *session,
                                      const vr_http_context *context, const char *path) {
    char task_id[37];
    char *response = NULL;
    vr_error error;
    vr_error_clear(&error);
    if (!task_uuid_from_path(path, "/actions/youtube_meta", task_id)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid UUID\"}");
    }
    int status = vr_task_youtube_metadata_fetch(context->database, context->config,
                                                task_id, &response, &error);
    if (status != 200) {
        const char *message = status == 500 ? "internal server error" :
                              status == 502 ? "upstream temporarily unavailable" : error.message;
        return queue_render_management_detail(wsi, session, (unsigned int)status, message);
    }
    int queued = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return queued;
}

static int get_task_youtube_download_progress(struct lws *wsi,
                                              vr_http_session *session,
                                              const vr_http_context *context,
                                              const char *path) {
    char task_id[37];
    char *response = NULL;
    vr_error error;
    vr_error_clear(&error);
    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_task_uuid_from_path(path, "/youtube_download_progress", task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    int status = vr_task_youtube_download_progress(context->database,
        context->config->storage_root, task_id, &response, &error);
    if (status != 200) {
        const char *message = status == 500 ? "internal server error" : error.message;
        return queue_render_management_detail(wsi, session, (unsigned int)status, message);
    }
    int queued = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return queued;
}

static int list_task_assets(struct lws *wsi, vr_http_session *session,
                            const vr_http_context *context, const char *path) {
    char task_id[37];
    vr_json_payload payload = {0};
    vr_error error;
    vr_task_read_status result;

    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_task_uuid_from_path(path, "/assets", task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    result = vr_task_assets_json(context->database, task_id, &payload, &error);
    return respond_task_read(wsi, session, result, &payload);
}

static int delete_task_asset(struct lws *wsi, vr_http_session *session,
                             const vr_http_context *context, const char *path) {
    char task_id[37];
    char asset_id[37];
    vr_error error;
    int status;
    vr_error_clear(&error);
    if (!task_asset_ids_from_path(path, NULL, task_id, asset_id)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid UUID\"}");
    }
    status = vr_task_asset_delete(context->database, task_id, asset_id, &error);
    if (status != 200) {
        char detail[384];
        const char *prefix = status == 400 ? "invalid input: " :
                             status == 404 ? "resource not found: " :
                             status == 409 ? "conflict: " : "";
        if (status >= 500) {
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        }
        (void)snprintf(detail, sizeof(detail), "%s%s", prefix, error.message);
        return queue_render_management_detail(wsi, session, (unsigned int)status, detail);
    }
    return queue_response(wsi, session, HTTP_STATUS_OK, "{\"deleted\":true}");
}

static int add_task_asset_to_playout(struct lws *wsi, vr_http_session *session,
                                     const vr_http_context *context,
                                     const char *path) {
    char task_id[37];
    char asset_id[37];
    char *response = NULL;
    vr_error error;
    int status;
    vr_error_clear(&error);
    if (!task_asset_ids_from_path(path, "playout", task_id, asset_id)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid UUID\"}");
    }
    status = vr_task_asset_add_playout(context->database,
        context->config->storage_root, context->config->playout_root,
        task_id, asset_id, &response, &error);
    if (status != 200) {
        char detail[384];
        const char *prefix = status == 400 ? "invalid input: " :
                             status == 404 ? "resource not found: " :
                             status == 409 ? "conflict: " : "";
        if (status >= 500) {
            const char *message = status == 502 ? "upstream temporarily unavailable" :
                                                   "internal server error";
            const int queued = queue_render_management_detail(
                wsi, session, (unsigned int)status, message);
            free(response);
            return queued;
        }
        (void)snprintf(detail, sizeof(detail), "%s%s", prefix, error.message);
        const int queued = queue_render_management_detail(
            wsi, session, (unsigned int)status, detail);
        free(response);
        return queued;
    }
    const int queued = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return queued;
}

static const char *agent_video_integer(const char *raw,size_t n,int64_t *out);
static int list_task_subtitle_jobs(struct lws *wsi, vr_http_session *session,
                                   const vr_http_context *context, const char *path) {
    char task_id[37];
    int64_t limit = 50;
    vr_json_payload payload = {0};
    vr_error error;
    vr_task_read_status result;

    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_task_uuid_from_path(path, "/subtitle_jobs", task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    /* LimitQuery uses Option<i64>; preserve decoded-field input order,
     * including valid long decimal zero padding. Other shared query_limit
     * callers are intentionally unchanged. */
    bool found = false;
    char fragment[VR_HTTP_HEADER_CAPACITY];
    for (int i = 0;; ++i) {
        int len = lws_hdr_copy_fragment(wsi, fragment, (int)sizeof(fragment),
                                        WSI_TOKEN_HTTP_URI_ARGS, i);
        if (len < 0) {
            if (lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, i) > 0)
                return queue_response_with_type(wsi, session, 400U,
                    "Failed to deserialize query string", "text/plain; charset=utf-8", NULL, NULL);
            break;
        }
        if (len < 5 || memcmp(fragment, "limit", 5U) || (len != 5 && fragment[5] != '=')) continue;
        if (found)
            return queue_response_with_type(wsi, session, 400U,
                "Failed to deserialize query string: duplicate field `limit`", "text/plain; charset=utf-8", NULL, NULL);
        found = true;
        size_t prefix = len == 5 ? 5U : 6U;
        int64_t parsed = 0;
        const char *why = agent_video_integer(fragment + prefix, (size_t)len - prefix, &parsed);
        if (why) {
            char message[160];
            (void)snprintf(message, sizeof(message), "Failed to deserialize query string: limit: %s", why);
            return queue_response_with_type(wsi, session, 400U, message,
                                            "text/plain; charset=utf-8", NULL, NULL);
        }
        limit = parsed < 1 ? 1 : parsed > 500 ? 500 : parsed;
    }
    result = vr_task_subtitle_jobs_json(context->database, task_id, limit,
                                        &payload, &error);
    return respond_task_read(wsi, session, result, &payload);
}

static int list_task_playout_assets(struct lws *wsi, vr_http_session *session,
                                    const vr_http_context *context, const char *path) {
    char task_id[37];
    vr_json_payload payload = {0};
    vr_error error;
    vr_task_read_status result;

    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_task_uuid_from_path(path, "/playout-assets", task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    result = vr_task_playout_assets_json(context->database, task_id, &payload, &error);
    return respond_task_read(wsi, session, result, &payload);
}

static int list_converted_videos(struct lws *wsi, vr_http_session *session,
                                 const vr_http_context *context) {
    char limit_value[32];
    long long limit;
    bool limit_provided;
    vr_json_payload payload = {0};
    vr_error error;
    vr_task_read_status result;

    if (!query_limit(wsi, limit_value, &limit, &limit_provided)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid limit query parameter\"}");
    }
    (void)limit_provided;
    (void)limit_value;
    if (limit > 200) limit = 200;
    result = vr_task_converted_videos_json(context->database, limit, &payload, &error);
    return respond_task_read(wsi, session, result, &payload);
}

static int list_task_dubbing_jobs(struct lws *wsi, vr_http_session *session,
                                  const vr_http_context *context, const char *path) {
    char task_id[37];
    char limit_value[32];
    long long limit;
    bool limit_provided;
    vr_json_payload payload = {0};
    vr_error error;
    vr_task_read_status result;

    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_task_uuid_from_path(path, "/dubbing_jobs", task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    if (!query_limit(wsi, limit_value, &limit, &limit_provided)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid limit query parameter\"}");
    }
    (void)limit_provided;
    (void)limit_value;
    result = vr_task_dubbing_jobs_json(context->database, task_id, limit, &payload, &error);
    return respond_task_read(wsi, session, result, &payload);
}

static int list_task_publish_jobs(struct lws *wsi, vr_http_session *session,
                                  const vr_http_context *context, const char *path) {
    char task_id[37];
    char limit_value[32];
    long long limit;
    bool limit_provided;
    vr_json_payload payload = {0};
    vr_error error;
    vr_task_read_status result;

    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_task_uuid_from_path(path, "/publish_jobs", task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    if (!query_limit(wsi, limit_value, &limit, &limit_provided)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid limit query parameter\"}");
    }
    (void)limit_provided;
    (void)limit_value;
    result = vr_task_publish_jobs_json(context->database, task_id, limit, &payload, &error);
    return respond_task_read(wsi, session, result, &payload);
}

static int list_task_publish_batches(struct lws *wsi, vr_http_session *session,
                                     const vr_http_context *context, const char *path) {
    char task_id[37];
    char raw[64];
    char *end = NULL;
    long long limit = 20;
    const int raw_length = lws_get_urlarg_by_name_safe(
        wsi, "limit", raw, (int)sizeof(raw));
    vr_json_payload payload = {0};
    vr_error error;
    vr_task_read_status result;

    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_uuid_from_path(path, "/tasks/", "task_id", "/publish_batches", task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    if (raw_length >= 0) {
        if (raw_length == 0 || (size_t)raw_length >= sizeof(raw) - 1U) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"limit must be between 1 and 100\"}");
        }
        errno = 0;
        limit = strtoll(raw, &end, 10);
        if (errno != 0 || end == raw || *end != '\0') {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"limit must be between 1 and 100\"}");
        }
        if (limit < 1 || limit > 100) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid input: limit must be between 1 and 100\"}");
        }
    }
    result = vr_task_publish_batches_json(context->database, task_id, limit,
                                          &payload, &error);
    return respond_task_read(wsi, session, result, &payload);
}

static int get_task_publish_batch(struct lws *wsi, vr_http_session *session,
                                  const vr_http_context *context, const char *path) {
    static const char prefix[] = "/tasks/";
    static const char separator[] = "/publish_batches/";
    char task_id[37], batch_id[37];
    char detail[VR_HTTP_PATH_CAPACITY + 256U];
    const char *middle = strchr(path + sizeof(prefix) - 1U, '/');
    if (middle == NULL || !read_uuid_from_path(path, prefix, "task_id", middle, task_id, detail)) {
        return queue_response_with_type(wsi, session, 400U,
                                        middle ? detail : "Invalid URL: invalid task path",
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    if (!read_uuid_from_path(middle, separator, "batch_id", NULL, batch_id, detail)) {
        return queue_response_with_type(wsi, session, 400U, detail,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    vr_json_payload payload = {0};
    vr_error error;
    const vr_task_read_status status = vr_task_publish_batch_json(
        context->database, task_id, batch_id, &payload, &error);
    if (status == VR_TASK_READ_ITEM_NOT_FOUND) {
        return queue_response(wsi, session, 404U,
                              "{\"detail\":\"resource not found: publish batch not found\"}");
    }
    return respond_task_read(wsi, session, status, &payload);
}

static int get_task_publish_meta(struct lws *wsi, vr_http_session *session,
                                 const vr_http_context *context, const char *path) {
    char task_id[37];
    vr_json_payload payload = {0};
    vr_error error;
    vr_task_read_status result;

    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_task_uuid_from_path(path, "/publish_meta", task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    result = vr_task_publish_meta_json(context->database, context->config->storage_root,
                                       task_id, &payload, &error);
    if (result == VR_TASK_READ_ERROR && error.code == VR_ERROR_INVALID_ARGUMENT) {
        char body[384];
        (void)snprintf(body, sizeof(body), "{\"detail\":\"invalid input: %s\"}", error.message);
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST, body);
    }
    return respond_task_read(wsi, session, result, &payload);
}

static int put_task_publish_meta(struct lws *wsi, vr_http_session *session,
                                 const vr_http_context *context, const char *path) {
    char task_id[37];
    char *response = NULL;
    vr_error error;
    int status;
    vr_error_clear(&error);
    if (!task_uuid_from_path(path, "/publish_meta", task_id)) {
        status = 400;
        vr_error_set(&error, VR_ERROR_INVALID_ARGUMENT, "invalid UUID");
    } else {
        status = vr_publish_meta_save(context->database, context->config->storage_root,
                                      task_id, session->request_body,
                                      session->request_body_length, &response, &error);
    }
    if (status != 200) {
        char detail[320];
        const char *prefix = status == 400 ? "invalid input: " :
                             status == 404 ? "resource not found: " :
                             status == 409 ? "conflict: " : "";
        const char *message = status == 400 || status == 404 || status == 409
            ? error.message : "internal server error";
        const int length = snprintf(detail, sizeof(detail), "%s%s", prefix,
                                     message == NULL ? "internal server error" : message);
        if (length < 0 || (size_t)length >= sizeof(detail))
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        return queue_render_management_detail(wsi, session, (unsigned int)status, detail);
    }
    {
        const int result = queue_response(wsi, session, HTTP_STATUS_OK, response);
        free(response);
        return result;
    }
}

static int task_publish_meta_draft(struct lws *wsi, vr_http_session *session,
                                   const vr_http_context *context,
                                   const char *path, bool generate) {
    char task_id[37];
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    int status;
    vr_error_clear(&error);
    if (!task_uuid_from_path(path, "/publish_meta/draft", task_id)) {
        status = HTTP_STATUS_BAD_REQUEST;
        vr_error_set(&error, VR_ERROR_INVALID_ARGUMENT, "invalid UUID");
    } else if (generate) {
        status = vr_publish_meta_draft_generate(context->database,
            context->config->storage_root, task_id, session->request_body,
            session->request_body_length, &response, &response_length, &error);
    } else {
        status = vr_publish_meta_draft_read(context->database,
            context->config->storage_root, task_id, &response, &response_length, &error);
    }
    if (status != HTTP_STATUS_OK) {
        char detail[320];
        const char *prefix = status == HTTP_STATUS_BAD_REQUEST ? "invalid input: " :
                             status == HTTP_STATUS_NOT_FOUND ? "resource not found: " :
                             status == 409U ? "conflict: " : "";
        const char *message = status == HTTP_STATUS_BAD_REQUEST ||
                              status == HTTP_STATUS_NOT_FOUND || status == 409U ||
                              status == 422U || status == 413U
            ? error.message : status == HTTP_STATUS_BAD_GATEWAY
                ? "upstream temporarily unavailable" : "internal server error";
        const int length = snprintf(detail, sizeof(detail), "%s%s", prefix,
                                     message == NULL ? "internal server error" : message);
        if (length < 0 || (size_t)length >= sizeof(detail))
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        return queue_render_management_detail(wsi, session, (unsigned int)status, detail);
    }
    if (response == NULL || response_length == 0U)
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    {
        const int result = queue_response(wsi, session, HTTP_STATUS_OK, response);
        free(response);
        return result;
    }
}

static int get_task_publish_meta_draft(struct lws *wsi, vr_http_session *session,
                                       const vr_http_context *context,
                                       const char *path) {
    return task_publish_meta_draft(wsi, session, context, path, false);
}

static int post_task_publish_meta_draft(struct lws *wsi, vr_http_session *session,
                                        const vr_http_context *context,
                                        const char *path) {
    return task_publish_meta_draft(wsi, session, context, path, true);
}

static int get_task_publish_review(struct lws *wsi, vr_http_session *session,
                                   const vr_http_context *context, const char *path) {
    char task_id[37];
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    int status;
    vr_error_clear(&error);
    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_task_uuid_from_path(path, "/publish_review", task_id, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    status = vr_publish_review_read(context->database, context->config->storage_root,
                                    task_id, &response, &response_length, &error);
    if (status != 200) {
        char detail[320];
        const char *prefix = status == 400 ? "invalid input: " :
                             status == 404 ? "resource not found: " : "";
        const char *message = status == 400 || status == 404
            ? error.message : "internal server error";
        const int length = snprintf(detail, sizeof(detail), "%s%s", prefix,
                                     message == NULL ? "internal server error" : message);
        if (length < 0 || (size_t)length >= sizeof(detail))
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        return queue_render_management_detail(wsi, session, (unsigned int)status, detail);
    }
    (void)response_length;
    {
        const int result = queue_response(wsi, session, HTTP_STATUS_OK, response);
        free(response);
        return result;
    }
}

static bool cleanup_flag_enabled(const char *name) {
    const char *value = getenv(name);
    return value != NULL && (strcmp(value, "true") == 0 || strcmp(value, "1") == 0);
}

static int query_deserialization_error(struct lws *wsi, vr_http_session *session,
                                       const char *detail) {
    char message[192];
    (void)snprintf(message, sizeof(message), "Failed to deserialize query string%s%s",
                   detail ? ": " : "", detail ? detail : "");
    return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, message,
                                    "text/plain; charset=utf-8", NULL, NULL);
}

static int start_workdir_job(struct lws *, vr_http_session *, vr_http_context *, vr_http_fs_kind);

static int get_storage_settings(struct lws *wsi, vr_http_session *session,
                                 vr_http_context *context) {
    bool found = false;
    session->storage_include_capabilities = false;

    for (int i = 0;; ++i) {
        static const char key[] = "include_capabilities";
        const size_t key_len = sizeof(key) - 1U;
        char fragment[VR_HTTP_HEADER_CAPACITY];
        const int len = lws_hdr_copy_fragment(wsi, fragment, (int)sizeof(fragment),
                                              WSI_TOKEN_HTTP_URI_ARGS, i);
        if (len < 0) {
            if (lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, i) > 0)
                return query_deserialization_error(wsi, session, NULL);
            break;
        }
        if ((size_t)len < key_len || memcmp(fragment, key, key_len) ||
            ((size_t)len > key_len && fragment[key_len] != '=')) continue;
        if (found)
            return query_deserialization_error(wsi, session, "duplicate field `include_capabilities`");
        found = true;
        const char *raw = fragment + ((size_t)len > key_len ? key_len + 1U : key_len);
        const size_t raw_len = (size_t)len - (size_t)(raw - fragment);
        if (raw_len == 4U && !memcmp(raw, "true", 4U)) {
            session->storage_include_capabilities = true;
        } else if (raw_len != 5U || memcmp(raw, "false", 5U)) {
            return query_deserialization_error(wsi, session,
                "include_capabilities: provided string was not `true` or `false`");
        }
    }
    return start_workdir_job(wsi, session, context, VR_FS_STORAGE_SETTINGS_GET);
}

static int put_storage_settings(struct lws *wsi, vr_http_session *session,
                                 vr_http_context *context) {
    vr_json_document *document = NULL;
    bool asset_ttl_days_changed = false;
    int64_t asset_ttl_days = 0;
    vr_error error;

    if (!vr_json_parse(session->request_body, session->request_body_length,
                       VR_HTTP_BODY_LIMIT, &document, &error)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid JSON body\"}");
    }
    if (!vr_json_root_is_object(document)) {
        vr_json_document_free(document);
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid input: storage settings must be an object\"}");
    }
    if (vr_json_object_has(document, "asset_ttl_days") &&
        !vr_json_object_is_null(document, "asset_ttl_days")) {
        if (!vr_json_object_i64(document, "asset_ttl_days", &asset_ttl_days)) {
            vr_json_document_free(document);
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid input: asset_ttl_days must be an integer\"}");
        }
        asset_ttl_days_changed = true;
    }
    vr_json_document_free(document);
    session->storage_ttl_changed = asset_ttl_days_changed;
    session->storage_ttl_days = asset_ttl_days;
    return start_workdir_job(wsi, session, context, VR_FS_STORAGE_SETTINGS_PUT);
}

static int get_remote_api_settings(struct lws *wsi, vr_http_session *session,
                                   const vr_http_context *context) {
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;

    if (!vr_settings_remote_api_json(context->database, &response,
                                     &response_length, &error)) {
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    (void)response_length;
    {
        const int result = queue_response(wsi, session, HTTP_STATUS_OK, response);
        free(response);
        return result;
    }
}

static int publish_platform_settings(struct lws *wsi, vr_http_session *session,
                                    const vr_http_context *context, const char *path,
                                    bool update) {
    static const char prefix[] = "/settings/publish/platforms/";
    const char *platform = NULL;
    vr_json_document *document = NULL;
    char *response = NULL;
    bool enabled = false;
    vr_error error;
    int result;
    if (update) {
        if (strncmp(path, prefix, sizeof(prefix)-1U) != 0)
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                 "{\"detail\":\"invalid input: unsupported publishing platform\"}");
        platform = path + sizeof(prefix)-1U;
        if (!vr_json_parse(session->request_body, session->request_body_length,
                           VR_HTTP_BODY_LIMIT, &document, &error))
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid JSON body\"}");
        if (!vr_json_object_bool(document, "enabled", &enabled)) {
            vr_json_document_free(document);
            return queue_response(wsi, session, 422U,
                                  "{\"detail\":\"enabled must be a boolean\"}");
        }
        vr_json_document_free(document);
    }
    if (!vr_publish_platforms_json(context->database, context->config,
                                   platform, enabled, &response, &error)) {
        if (error.code == VR_ERROR_CONFLICT)
            return queue_response(wsi, session, HTTP_STATUS_CONFLICT,
                 "{\"detail\":\"conflict: SAU publishing requires explicit opt-in, a sidecar, internal secret and shared media root\"}");
        if (error.code == VR_ERROR_INVALID_ARGUMENT)
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                 "{\"detail\":\"invalid input: unsupported publishing platform\"}");
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

/* The Rust Json<AuthUpdate> extractor admits application/json and
 * application subtypes with +json suffix. Reject absent/non-JSON MIME. */
static bool bili_mime_token(unsigned char c) {
    return c&&((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
           strchr("!#$%&'*+-.^_`|~",(int)c));
}
static const char *bili_mime_ws(const char *p) {
    while(*p==' '||*p=='\t')p++;
    return p;
}
static bool bilibili_auth_json_content_type(struct lws *wsi) {
    char content_type[VR_HTTP_HEADER_CAPACITY];
    if(!copy_header(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,content_type))return false;
    const char *start=bili_mime_ws(content_type);
    const char *semicolon=strchr(start,';');
    const char *end=semicolon?semicolon:start+strlen(start);
    while(end>start&&(end[-1]==' '||end[-1]=='\t'))end--;
    if((size_t)(end-start)<=12U||strncasecmp(start,"application/",12U))return false;
    start+=12U;size_t n=(size_t)(end-start);
    for(size_t i=0;i<n;i++)if(!bili_mime_token((unsigned char)start[i]))return false;
    if(!((n==4U&&!strncasecmp(start,"json",4U))||
         (n>5U&&!strncasecmp(end-5,"+json",5U))))return false;
    /* Reject malformed parameters rather than accepting just a MIME prefix. */
    if(semicolon){
        const char *p=semicolon;
        while(*p){
            if(*p++!=';')return false;
            p=bili_mime_ws(p);
            const char *key=p;
            while(bili_mime_token((unsigned char)*p))p++;
            if(key==p)return false;
            p=bili_mime_ws(p);
            if(*p++!='=')return false;
            p=bili_mime_ws(p);
            if(*p=='"'){
                ++p;
                while(*p&&*p!='"'){
                    if(*p=='\\'){if(!p[1])return false;++p;}
                    if((unsigned char)*p<32U&&*p!='\t')return false;
                    ++p;
                }
                if(*p++!='"')return false;
            }else{
                /* mime::Mime accepts an explicitly empty unquoted value. */
                while(bili_mime_token((unsigned char)*p))p++;
            }
            p=bili_mime_ws(p);
        }
    }
    return true;
}

/* Worker complete/fail match Axum 0.8 Json content-type admission, which
 * uses mime::Mime 0.3 rather than a permissive prefix test. In particular
 * subtype() can be json before a structured suffix, and parameter spaces
 * around '=' or before an unquoted ';' are invalid. Keep the older Bili
 * helper unchanged: its distinct adapter error behavior is not this scope. */
static bool first_strict_content_type(struct lws *wsi,char content_type[VR_HTTP_HEADER_CAPACITY]) {
    /* LWS exposes raw header byte lengths and preserves repeated headers
     * as fragments. Its aggregate copy can contain embedded NUL even when
     * the prefix is valid JSON MIME. Reject any truncated/ambiguous copy
     * or invalid field-value control before selecting the first fragment,
     * which matches Axum HeaderMap::get for repeated Content-Type. */
    const int total=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE);
    if (total<=0 || (size_t)total>=VR_HTTP_HEADER_CAPACITY) return false;
    memset(content_type,0xff,VR_HTTP_HEADER_CAPACITY);
    int copied=lws_hdr_copy(wsi,content_type,(int)VR_HTTP_HEADER_CAPACITY,WSI_TOKEN_HTTP_CONTENT_TYPE);
    if (copied!=total || memchr(content_type,'\0',(size_t)total)!=NULL ||
        content_type[total]!='\0') return false;
    for (int i=0;i<total;++i) {
        const unsigned char c=(unsigned char)content_type[i];
        if ((c<32U && c!='\t') || c==127U) return false;
    }
    const int first=lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,0);
    if (first<=0 || first>total) return false;
    memset(content_type,0xff,VR_HTTP_HEADER_CAPACITY);
    copied=lws_hdr_copy_fragment(wsi,content_type,(int)VR_HTTP_HEADER_CAPACITY,
                                WSI_TOKEN_HTTP_CONTENT_TYPE,0);
    if (copied!=first || memchr(content_type,'\0',(size_t)first)!=NULL ||
        content_type[first]!='\0') return false;
    return true;
}

/* Axum Json and Multipart both parse the entire mime::Mime parameter list. */
static bool mime_parameters_valid(const char *p, bool require_boundary) {
    bool boundary=false;
    if (*p==';') ++p;
    while (*p) {
        while (*p==' ') ++p;
        if (!*p) break; /* mime accepts a trailing empty parameter list. */
        const char *name=p;
        while (bili_mime_token((unsigned char)*p)) ++p;
        if (p==name || *p!='=') return false;
        if (p-name==8 && !strncasecmp(name,"boundary",8U)) boundary=true;
        ++p;
        if (*p=='"') {
            ++p;
            const char *value=p;
            /* mime's restricted quoted grammar does not unescape backslash.
             * A closing quote requires at least one preceding value byte. */
            while (*p && (*p!='"' || p==value)) {
                const unsigned char c=(unsigned char)*p;
                if (c<=31U || c>=127U) return false;
                ++p;
            }
            if (*p!='"') return false;
            ++p;
            while (*p==' ') ++p;
        } else {
            const char *value=p;
            while (bili_mime_token((unsigned char)*p)) ++p;
            if (*p==';' && p==value) return false;
        }
        if (*p==';') ++p;
        else if (*p) return false;
    }
    return !require_boundary || boundary;
}

static bool worker_json_content_type(struct lws *wsi) {
    char content_type[VR_HTTP_HEADER_CAPACITY];
    if(!first_strict_content_type(wsi,content_type)||strncasecmp(content_type,"application/",12U)!=0)return false;
    const char *subtype=content_type+12U;
    const char *p=subtype;
    const char *plus=NULL;
    while (*p && *p!=';') {
        if (!bili_mime_token((unsigned char)*p)) return false;
        if (*p=='+' && p>subtype) plus=p;
        ++p;
    }
    if (p==subtype) return false;
    const char *base_end=plus?plus:p;
    if (!((base_end-subtype==4 && strncasecmp(subtype,"json",4U)==0) ||
          (plus && p-plus==5 && strncasecmp(plus+1,"json",4U)==0))) return false;
    return mime_parameters_valid(p, false);
}
static int start_bili_job(struct lws *wsi,vr_http_session *session,
                                   const vr_http_context *context,bool categories,
                                   const char *account_id,bool recommendation){
    vr_http_bili_state *state=context->bili_state;
    atomic_uint *inflight=recommendation?&state->recommend_inflight:&state->inflight;
    int64_t now=bili_http_now_ms();
    if(now<0||atomic_load(&state->stopping)||session->bili_job)
        return queue_response(wsi,session,503U,"{\"detail\":\"metadata worker unavailable\"}");
    if(atomic_fetch_add(inflight,1U)>=VR_BILI_INFLIGHT_LIMIT){
        atomic_fetch_sub(inflight,1U);
        return queue_response(wsi,session,503U,"{\"detail\":\"metadata worker busy\"}");
    }
    vr_http_bili_job *job=calloc(1U,sizeof(*job));
    if(!job){
        atomic_fetch_sub(inflight,1U);
        return queue_response(wsi,session,503U,"{\"detail\":\"metadata worker unavailable\"}");
    }
    atomic_init(&job->references,2U);atomic_init(&job->cancelled,false);atomic_init(&job->done,false);
    job->state=state;job->database=context->database;job->categories=categories;
    if(account_id)memcpy(job->account_id,account_id,sizeof(job->account_id));
    job->recommendation=recommendation;
    if(recommendation){
        job->request_body=session->request_body;
        job->request_length=session->request_body_length;
        session->request_body=NULL;
        session->request_body_length=0U;
    }
    job->deadline_ms=now+(recommendation?VR_BILI_RECOMMEND_DEADLINE_MS:VR_BILI_DEADLINE_MS);
    int rc = !vr_executor_submit(context->executor, VR_EXEC_NETWORK, bili_job_run, job, NULL);
    if(rc!=0){
        bili_job_unref(job);bili_job_unref(job);
        atomic_fetch_sub(inflight,1U);
        return queue_response(wsi,session,503U,"{\"detail\":\"metadata worker unavailable\"}");
    }
    session->bili_job=job;
    lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,recommendation?155:25);
    lws_set_timer_usecs(wsi,20000);
    return 0;
}

static int bilibili_metadata_handler(struct lws *wsi,vr_http_session *session,
                                     const vr_http_context *context,bool categories){
    return start_bili_job(wsi,session,context,categories,NULL,false);
}

static int start_bili_json_job(struct lws *wsi, vr_http_session *session, vr_http_context *context);

/* The dispatcher's role authentication runs before admitting the body. */
static int bilibili_json_handler(struct lws *wsi, vr_http_session *session,
                                 vr_http_context *context) {
    if(!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with \x60" "Content-Type: application/json\x60",
            "text/plain; charset=utf-8",NULL,NULL);
    char value[32],extra[2];
    const int n=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH);
    if(lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_TRANSFER_ENCODING)!=0||
       lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_TRANSFER_ENCODING,0)>0||
       lws_hdr_copy_fragment(wsi,extra,(int)sizeof(extra),WSI_TOKEN_HTTP_TRANSFER_ENCODING,0)>=0||
       n<0||lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH,1)>0||
       lws_hdr_copy_fragment(wsi,extra,(int)sizeof(extra),WSI_TOKEN_HTTP_CONTENT_LENGTH,1)>=0||
       (n==0&&lws_hdr_copy_fragment(wsi,extra,(int)sizeof(extra),WSI_TOKEN_HTTP_CONTENT_LENGTH,0)>=0)||
       (n>0&&((size_t)n>=sizeof(value)||
        lws_hdr_copy_fragment(wsi,value,(int)sizeof(value),WSI_TOKEN_HTTP_CONTENT_LENGTH,0)!=n||
        memchr(value,0,(size_t)n)||value[n])))
        return queue_response(wsi,session,400U,"{\"detail\":\"Bilibili JSON request requires unambiguous Content-Length\"}");
    size_t expected=0U;
    for(int i=0;i<n;++i){
        if(value[i]<'0'||value[i]>'9')
            return queue_response(wsi,session,400U,"{\"detail\":\"invalid Bilibili JSON Content-Length\"}");
        const size_t digit=(size_t)(value[i]-'0');
        if(expected>(VR_HTTP_BODY_LIMIT-digit)/10U)
            return queue_response_with_type(wsi,session,413U,"Failed to buffer the request body: length limit exceeded",
                "text/plain; charset=utf-8",NULL,NULL);
        expected=expected*10U+digit;
    }
    session->bili_json_expected=expected;
    if(!expected){
        session->bili_json_body_complete=true;
        return start_bili_json_job(wsi,session,context);
    }
    session->request_body=malloc(expected);
    if(!session->request_body)
        return queue_response(wsi,session,500U,"{\"detail\":\"internal server error\"}");
    session->wait_for_body=true;
    lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,VR_BILI_RECOMMEND_BODY_SECONDS+2);
    lws_set_timer_usecs(wsi,VR_BILI_RECOMMEND_BODY_SECONDS*1000000U);
    return 0;
}

static int poll_bili_job(struct lws *wsi,vr_http_session *session){
    vr_http_bili_job *job=session->bili_job;
    if(!job)return 0;
    int64_t now=bili_http_now_ms();
    if(!atomic_load(&job->done)){
        if(now>=0&&now<job->deadline_ms){lws_set_timer_usecs(wsi,20000);return 0;}
        bili_job_cancel(session);
        lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,10);
        return queue_response(wsi,session,502U,"{\"detail\":\"upstream temporarily unavailable\"}");
    }
    session->bili_job=NULL;
    lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,10);
    unsigned int status=(unsigned int)job->status;char body[384];
    const char *payload=job->response;
    if(job->recommendation){
        int result;
        if(status==200U&&payload)result=queue_response(wsi,session,status,payload);
        else if(status>=400U&&status<600U&&job->plain_error&&job->error.message[0])
            result=queue_response_with_type(wsi,session,status,job->error.message,"text/plain; charset=utf-8",NULL,NULL);
        else if(status==502U)
            result=queue_response(wsi,session,status,"{\"detail\":\"upstream temporarily unavailable\"}");
        else if(status==503U)
            result=queue_response(wsi,session,status,"{\"detail\":\"Bilibili recommendation interrupted\"}");
        else if((status==400U||status==404U||status==409U)&&job->error.message[0]){
            const char *prefix=status==400U?"invalid input: ":status==404U?"resource not found: ":"conflict: ";
            (void)snprintf(body,sizeof(body),"%s%s",prefix,job->error.message);
            result=queue_render_management_detail(wsi,session,status,body);
        }
        else result=queue_response(wsi,session,500U,"{\"detail\":\"internal server error\"}");
        bili_job_unref(job);
        return result;
    }
    if(job->account_id[0]&&(status==400U||status==409U||status==501U)){
        const char *prefix=status==400U?"invalid input: ":status==409U?"conflict: ":"";
        (void)snprintf(body,sizeof(body),"%s%s",prefix,job->error.message);
        int result=queue_render_management_detail(wsi,session,status,body);
        bili_job_unref(job);
        return result;
    }
    if(status==400){
        (void)snprintf(body,sizeof(body),"{\"detail\":\"invalid input: %s\"}",job->error.message);payload=body;
    }else if(status!=200||!payload){
        payload=status==401?"{\"detail\":\"not authorized\"}":status==502?
            "{\"detail\":\"upstream temporarily unavailable\"}":
            "{\"detail\":\"internal server error\"}";
        if(status==200)status=500;
    }
    int result=queue_response(wsi,session,status,payload);
    bili_job_unref(job);return result;
}

static int bilibili_settings_handler(struct lws *wsi, vr_http_session *session,
                                     const vr_http_context *context, const char *path) {
    char *payload=NULL;
    char error_body[384];
    vr_error error;
    const bool write=strcmp(session->method,"PUT")==0;
    const bool auth_settings=strcmp(path,"/bilibili/auth/settings")==0;
    if(write&&auth_settings&&!bilibili_auth_json_content_type(wsi))
        return queue_response(wsi,session,415U,"{\"detail\":\"Expected request with \\u0060Content-Type: application/json\\u0060\"}");
    if(write&&!auth_settings&&!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`",
                                        "text/plain; charset=utf-8",NULL,NULL);
    int (*handler)(vr_db_pool *,const char *,size_t,char **,vr_error *)=
        auth_settings?vr_bilibili_auth_settings:vr_bilibili_settings;
    int status=handler(context->database,
             write?(session->request_body?session->request_body:""):NULL,
             write?session->request_body_length:0,&payload,&error);
    if(status!=200){
        if(!auth_settings&&write&&(status==422||status==413||
                 (status==400&&!strcmp(error.message,"invalid JSON body")))) {
            const char *detail=status==422?"Failed to deserialize the JSON body into the target type":
                status==413?"Failed to buffer the request body":"Failed to parse the request body";
            return queue_response_with_type(wsi,session,(unsigned int)status,detail,
                                            "text/plain; charset=utf-8",NULL,NULL);
        }
        if(status==400 || status==409){
            (void)snprintf(error_body,sizeof(error_body),"%s%s",
                           status==400?"invalid input: ":"conflict: ",error.message);
            return queue_render_management_detail(wsi,session,(unsigned int)status,error_body);
        }
        return queue_response(wsi,session,(unsigned int)status,status==422?
                              "{\"detail\":\"invalid request body\"}":
                              status==502?"{\"detail\":\"upstream temporarily unavailable\"}":
                              "{\"detail\":\"internal server error\"}");
    }
    int result=queue_response(wsi,session,200,payload);
    free(payload);return result;
}

static int get_publish_review_settings(struct lws *wsi, vr_http_session *session,
                                       const vr_http_context *context) {
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    int result;

    if (!vr_settings_review_json(context->database, &response,
                                 &response_length, &error)) {
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static int put_publish_review_settings(struct lws *wsi, vr_http_session *session,
                                       const vr_http_context *context) {
    vr_json_document *document = NULL;
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    int result;

    if (!vr_json_parse(session->request_body, session->request_body_length,
                       VR_HTTP_BODY_LIMIT, &document, &error)) {
        return queue_response(wsi, session, 422U,
                              "{\"detail\":\"invalid JSON body\"}");
    }
    if (!vr_json_root_is_object(document)) {
        vr_json_document_free(document);
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid input: review settings must be object\"}");
    }
    vr_json_document_free(document);
    document = NULL;
    if (!vr_settings_review_update_json(context->database,
                                        session->request_body,
                                        session->request_body_length,
                                        &response, &response_length, &error)) {
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            char body[384];
            (void)snprintf(body, sizeof(body),
                           "{\"detail\":\"invalid input: %s\"}", error.message);
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST, body);
        }
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static int get_youtube_settings(struct lws *wsi, vr_http_session *session,
                                const vr_http_context *context) {
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    int result;
    if (!vr_settings_youtube_json(context->database, context->config,
                                  &response, &response_length, &error)) {
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            char body[384];
            (void)snprintf(body, sizeof(body),
                           "{\"detail\":\"invalid input: %s\"}", error.message);
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST, body);
        }
        if (error.code == VR_ERROR_UNAVAILABLE) {
            return queue_response(wsi, session, 502U,
                                  "{\"detail\":\"upstream temporarily unavailable\"}");
        }
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static int put_youtube_settings(struct lws *wsi, vr_http_session *session,
                                const vr_http_context *context) {
    vr_json_document *document = NULL;
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    int result;
    if (!vr_json_parse(session->request_body, session->request_body_length,
                       VR_HTTP_BODY_LIMIT, &document, &error)) {
        return queue_response(wsi, session, 422U,
                              "{\"detail\":\"invalid JSON body\"}");
    }
    vr_json_document_free(document);
    if (!vr_settings_youtube_update_json(context->database, context->config,
                                         session->request_body,
                                         session->request_body_length,
                                         &response, &response_length, &error)) {
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            char body[384];
            (void)snprintf(body, sizeof(body),
                           "{\"detail\":\"invalid input: %s\"}", error.message);
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST, body);
        }
        if (error.code == VR_ERROR_UNAVAILABLE) {
            return queue_response(wsi, session, 502U,
                                  "{\"detail\":\"upstream temporarily unavailable\"}");
        }
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static int test_youtube_proxy(struct lws *wsi, vr_http_session *session,
                              const vr_http_context *context) {
    vr_json_document *document = NULL;
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    int result;
    if (!vr_json_parse(session->request_body, session->request_body_length,
                       VR_HTTP_BODY_LIMIT, &document, &error)) {
        return queue_response(wsi, session, 422U,
                              "{\"detail\":\"invalid JSON body\"}");
    }
    vr_json_document_free(document);
    if (!vr_settings_youtube_test_proxy_json(context->database, context->config,
                                             session->request_body,
                                             session->request_body_length,
                                             &response, &response_length, &error)) {
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            char body[384];
            (void)snprintf(body, sizeof(body),
                           "{\"detail\":\"invalid input: %s\"}", error.message);
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST, body);
        }
        if (error.code == VR_ERROR_UNAVAILABLE) {
            return queue_response(wsi, session, 502U,
                                  "{\"detail\":\"upstream temporarily unavailable\"}");
        }
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static int run_youtube_home_scan(struct lws *wsi, vr_http_session *session,
                                 const vr_http_context *context) {
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    unsigned int status = HTTP_STATUS_INTERNAL_SERVER_ERROR;
    const char *message = "internal server error";
    int result;
    if (!vr_youtube_home_scan_run_json(context->database, context->config,
                                       &response, &response_length, &error)) {
        char body[384];
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            status = HTTP_STATUS_BAD_REQUEST;
            (void)snprintf(body, sizeof(body), "{\"detail\":\"invalid input: %s\"}",
                           error.message);
        } else if (error.code == VR_ERROR_CONFLICT) {
            status = 409U;
            message = error.message[0] == '\0'
                ? "YOUTUBE_HOME_SCAN_ALREADY_RUNNING: another home scan is active"
                : error.message;
        } else if (error.code == VR_ERROR_UNAVAILABLE) {
            status = 502U;
            message = "upstream temporarily unavailable";
        }
        if (error.code != VR_ERROR_INVALID_ARGUMENT) {
            (void)snprintf(body, sizeof(body), "{\"detail\":\"%s\"}", message);
        }
        return queue_response(wsi, session, status, body);
    }
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static bool valid_alert_status(const char *status) {
    return strcmp(status, "all") == 0 || strcmp(status, "active") == 0 ||
           strcmp(status, "open") == 0 || strcmp(status, "acknowledged") == 0 ||
           strcmp(status, "resolved") == 0;
}

static bool alert_uuid_from_path(const char *path, const char *suffix,
                                 char output[37]) {
    static const char prefix[] = "/operations/alerts/";
    const char *segment;
    size_t suffix_length;
    size_t path_length;
    if (path == NULL || suffix == NULL || output == NULL ||
        strncmp(path, prefix, sizeof(prefix) - 1U) != 0) return false;
    segment = path + sizeof(prefix) - 1U;
    suffix_length = strlen(suffix);
    path_length = strlen(segment);
    if (path_length != 36U + suffix_length ||
        memcmp(segment + 36U, suffix, suffix_length) != 0) return false;
    memcpy(output, segment, 36U);
    output[36] = '\0';
    return valid_uuid_text(output);
}

static int respond_alert_service_error(struct lws *wsi, vr_http_session *session,
                                       const vr_error *error) {
    if (error->code == VR_ERROR_INVALID_ARGUMENT && strcmp(error->message, "invalid alert report payload") == 0) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid input: invalid alert report payload\"}");
    }
    if (error->code == VR_ERROR_INVALID_CONFIGURATION) {
        return queue_response(wsi, session, 422U,
                              "{\"detail\":\"invalid alert report body\"}");
    }
    if (error->code == VR_ERROR_INVALID_ARGUMENT) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid alert request\"}");
    }
    if (error->code == VR_ERROR_NOT_FOUND) {
        return queue_response(wsi, session, HTTP_STATUS_NOT_FOUND,
                              "{\"detail\":\"resource not found: alert not found\"}");
    }
    return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                          "{\"detail\":\"internal server error\"}");
}

static int alerts_handler(struct lws *wsi, vr_http_session *session,
                          const vr_http_context *context, const char *path,
                          const char *handler) {
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    int result;

    if (strcmp(handler, "get_alerts") == 0) {
        char status[64] = "all";
        char raw_limit[64];
        char raw_task_id[64];
        char canonical_task_id[37];
        char *end = NULL;
        int64_t limit = 200;
        int status_length = -1;
        int limit_length;
        int task_id_length = -1;
        const char *task_id = NULL;
        /* The pinned LWS helper writes into its destination even when
         * no key matches, and returns -1 on an oversized fragment as well.
         * Scan these two GET filters directly, retaining first matches.
         * A missing status really defaults to 'all'; never silently drop
         * a requested task filter because a preceding fragment was long. */
        for (int index = 0;; ++index) {
            char fragment[VR_HTTP_HEADER_CAPACITY];
            const int length = lws_hdr_copy_fragment(wsi, fragment, (int)sizeof(fragment),
                                                     WSI_TOKEN_HTTP_URI_ARGS, index);
            if (length < 0) {
                if (lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, index) > 0)
                    return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                          "{\"detail\":\"invalid alert request\"}");
                break;
            }
            const size_t n = (size_t)length;
            const char *eq = memchr(fragment, '=', n);
            const size_t name_length = eq ? (size_t)(eq - fragment) : n;
            const char *value = eq ? eq + 1 : fragment + n;
            const size_t value_length = n - (size_t)(value - fragment);
            if (status_length < 0 && name_length == 6U &&
                memcmp(fragment, "status", 6U) == 0) {
                status_length = (int)value_length;
                if (value_length < sizeof(status)) {
                    memcpy(status, value, value_length);
                    status[value_length] = '\0';
                }
            } else if (task_id_length < 0 && name_length == 7U &&
                       memcmp(fragment, "task_id", 7U) == 0) {
                task_id_length = (int)value_length;
                if (value_length < sizeof(raw_task_id)) {
                    memcpy(raw_task_id, value, value_length);
                    raw_task_id[value_length] = '\0';
                }
            }
        }
        if (status_length >= 0 &&
            (status_length == 0 || (size_t)status_length >= sizeof(status) - 1U ||
             memchr(status, '\0', (size_t)status_length) != NULL ||
             !valid_alert_status(status))) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid input: invalid alert status\"}");
        }
        limit_length = lws_get_urlarg_by_name_safe(wsi, "limit", raw_limit,
                                                    (int)sizeof(raw_limit));
        if (limit_length >= 0) {
            long long parsed;
            if (limit_length == 0 || (size_t)limit_length >= sizeof(raw_limit) - 1U) {
                return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                      "{\"detail\":\"invalid input: alert limit must be 1..1000\"}");
            }
            errno = 0;
            parsed = strtoll(raw_limit, &end, 10);
            if (errno != 0 || end == raw_limit || *end != '\0' || parsed < 1 || parsed > 1000) {
                return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                      "{\"detail\":\"invalid input: alert limit must be 1..1000\"}");
            }
            limit = (int64_t)parsed;
        }
        if (task_id_length >= 0) {
            unsigned char bytes[16];
            static const char hex[] = "0123456789abcdef";
            size_t at = 0U;
            /* Rust Query<Option<Uuid>> accepts canonical, compact, braced
             * and URN inputs. Normalize only this read filter so the SQL
             * still compares persisted details_json task_id as exact text. */
            if ((size_t)task_id_length >= sizeof(raw_task_id) ||
                !vr_agent_uuid_parse(raw_task_id, (size_t)task_id_length, bytes)) {
                return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                      "{\"detail\":\"invalid task_id\"}");
            }
            for (size_t i = 0U; i < sizeof(bytes); ++i) {
                if (i == 4U || i == 6U || i == 8U || i == 10U)
                    canonical_task_id[at++] = '-';
                canonical_task_id[at++] = hex[bytes[i] >> 4U];
                canonical_task_id[at++] = hex[bytes[i] & 15U];
            }
            canonical_task_id[at] = '\0';
            task_id = canonical_task_id;
        }
        if (!vr_alerts_list_json(context->database, status, task_id, limit,
                                 &response, &response_length, &error)) {
            return respond_alert_service_error(wsi, session, &error);
        }
    } else if (strcmp(handler, "post_alert_report") == 0) {
        if (!vr_alerts_report_json(context->database, session->request_body,
                                   session->request_body_length,
                                   &response, &response_length, &error)) {
            return respond_alert_service_error(wsi, session, &error);
        }
    } else if (strcmp(handler, "post_alert_scan") == 0) {
        if (!vr_alerts_scan_json(context->database, &response,
                                 &response_length, &error)) {
            return respond_alert_service_error(wsi, session, &error);
        }
    } else if (strcmp(handler, "acknowledge_alert") == 0 ||
               strcmp(handler, "resolve_alert") == 0) {
        char alert_id[37];
        const bool resolve = strcmp(handler, "resolve_alert") == 0;
        if (!alert_uuid_from_path(path, resolve ? "/resolve" : "/ack", alert_id)) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid UUID\"}");
        }
        if (!vr_alerts_transition_json(context->database, alert_id, resolve,
                                       &response, &response_length, &error)) {
            return respond_alert_service_error(wsi, session, &error);
        }
    } else {
        return queue_response(wsi, session, HTTP_STATUS_NOT_IMPLEMENTED,
                              "{\"detail\":\"C handler is not migrated yet\"}");
    }
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static bool query_bounded_i64(struct lws *wsi, const char *name, int64_t fallback,
                              int64_t minimum, int64_t maximum,
                              int64_t *output) {
    char raw[64];
    char *end = NULL;
    const int length = lws_get_urlarg_by_name_safe(wsi, name, raw, (int)sizeof(raw));
    long long parsed;
    *output = fallback;
    if (length < 0) return true;
    if (length == 0 || (size_t)length >= sizeof(raw) - 1U) return false;
    errno = 0;
    parsed = strtoll(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0' ||
        parsed < (long long)minimum || parsed > (long long)maximum) return false;
    *output = (int64_t)parsed;
    return true;
}

static int resume_recent_failed_tasks(struct lws *wsi, vr_http_session *session,
                                      const vr_http_context *context) {
    int64_t window_hours;
    int64_t limit;
    char *response = NULL;
    vr_error error;
    int status;
    if (!query_bounded_i64(wsi, "window_hours", 24, 1, 168, &window_hours) ||
        !query_bounded_i64(wsi, "limit", 200, 1, 500, &limit)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
            "{\"detail\":\"window_hours must be 1..168 and limit 1..500\"}");
    }
    status = vr_task_resume_failed_recent_json(
        context->database, context->config->storage_root,
        window_hours, limit, &response, &error);
    if (status != HTTP_STATUS_OK || response == NULL) {
        free(response);
        return queue_response(wsi, session, (unsigned int)status,
            status == HTTP_STATUS_BAD_REQUEST
                ? "{\"detail\":\"window_hours must be 1..168 and limit 1..500\"}"
                : "{\"detail\":\"recovery admission failed\"}");
    }
    const int result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static int enqueue_youtube_download(struct lws *wsi, vr_http_session *session,
                                    const vr_http_context *context,
                                    const char *path) {
    char task_id[37], invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
    char *response = NULL;
    vr_error error;
    int status;
    if (!read_uuid_from_path(path,"/tasks/","task_id","/actions/youtube_download_enqueue",task_id,invalid_uuid))
        return queue_response_with_type(wsi,session,400U,invalid_uuid,"text/plain; charset=utf-8",NULL,NULL);
    status = vr_task_youtube_download_enqueue_json(context->database,
        context->config->storage_root, task_id, &response, &error);
    if (response == NULL) {
        free(response);
        return queue_response(wsi, session,
            status == HTTP_STATUS_BAD_REQUEST ? HTTP_STATUS_BAD_REQUEST :
                status == HTTP_STATUS_NOT_FOUND ? HTTP_STATUS_NOT_FOUND :
                status == HTTP_STATUS_BAD_GATEWAY ? HTTP_STATUS_BAD_GATEWAY : HTTP_STATUS_INTERNAL_SERVER_ERROR,
            status == HTTP_STATUS_BAD_REQUEST
                ? "{\"detail\":\"invalid download enqueue request\"}"
                : status == HTTP_STATUS_NOT_FOUND
                    ? "{\"detail\":\"resource not found\"}"
                    : status==HTTP_STATUS_BAD_GATEWAY ? "{\"detail\":\"upstream temporarily unavailable\"}" : "{\"detail\":\"internal server error\"}");
    }
    const int queued = queue_response(wsi, session, (unsigned int)status, response);
    free(response);
    return queued;
}

static int ai_usage_handler(struct lws *wsi, vr_http_session *session,
                            const vr_http_context *context, const char *handler) {
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    int result;
    bool succeeded;
    if (strcmp(handler, "get_ai_usage_pricing") == 0) {
        succeeded = vr_ai_usage_pricing_get_json(context->database, &response,
                                             &response_length, &error);
    } else if (strcmp(handler, "put_ai_usage_pricing") == 0) {
        succeeded = vr_ai_usage_pricing_update_json(
            context->database, session->request_body, session->request_body_length,
            &response, &response_length, &error);
    } else if (strcmp(handler, "get_ai_usage") == 0) {
        int64_t hours;
        int64_t recent_limit;
        if (!query_bounded_i64(wsi, "hours", 24, 1, 2160, &hours) ||
            !query_bounded_i64(wsi, "recent_limit", 50, 1, 200, &recent_limit)) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid input: hours must be 1..2160 and recent_limit 1..200\"}");
        }
        succeeded = vr_ai_usage_summary_json(context->database, hours, recent_limit,
                                              &response, &response_length, &error);
    } else {
        return queue_response(wsi, session, HTTP_STATUS_NOT_IMPLEMENTED,
                              "{\"detail\":\"C handler is not migrated yet\"}");
    }
    if (!succeeded) {
        if (error.code == VR_ERROR_INVALID_CONFIGURATION) {
            return queue_response(wsi, session, 422U,
                                  "{\"detail\":\"invalid AI pricing JSON body\"}");
        }
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                strcmp(error.message, "models must be an object") == 0
                    ? "{\"detail\":\"invalid input: models must be an object\"}"
                    : "{\"detail\":\"invalid AI usage or pricing input\"}");
        }
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static bool request_header_space(unsigned char value) {
    return value == (unsigned char)' ' || value == (unsigned char)'\t' ||
           value == (unsigned char)'\n' || value == (unsigned char)'\r' ||
           value == (unsigned char)'\f' || value == (unsigned char)'\v';
}

static void request_origin(struct lws *wsi, char origin[272]) {
    static const char forwarded_host_name[] = "x-forwarded-host:";
    static const char forwarded_proto_name[] = "x-forwarded-proto:";
    char forwarded_host[VR_HTTP_HEADER_CAPACITY];
    char host_header[VR_HTTP_HEADER_CAPACITY];
    char forwarded_proto[VR_HTTP_HEADER_CAPACITY];
    const char *host = host_header;
    size_t host_length;
    size_t start = 0U;
    size_t end;
    size_t index;
    bool valid = true;
    const char *scheme = "http";

    if (!copy_custom_header(wsi, forwarded_host_name, forwarded_host) ||
        !copy_header(wsi, WSI_TOKEN_HOST, host_header)) {
        host_header[0] = '\0';
        forwarded_host[0] = '\0';
    }
    if (lws_hdr_custom_length(wsi, forwarded_host_name,
                              (int)(sizeof(forwarded_host_name) - 1U)) > 0) {
        host = forwarded_host;
    }
    host_length = strlen(host);
    while (start < host_length && request_header_space((unsigned char)host[start])) {
        ++start;
    }
    end = host_length;
    while (end > start && request_header_space((unsigned char)host[end - 1U])) {
        --end;
    }
    host_length = end - start;
    if (host_length == 0U || host_length > 255U) valid = false;
    for (index = 0U; valid && index < host_length; ++index) {
        const unsigned char byte = (unsigned char)host[start + index];
        if (!((byte >= (unsigned char)'a' && byte <= (unsigned char)'z') ||
              (byte >= (unsigned char)'A' && byte <= (unsigned char)'Z') ||
              (byte >= (unsigned char)'0' && byte <= (unsigned char)'9') ||
              byte == (unsigned char)'.' || byte == (unsigned char)'-' ||
              byte == (unsigned char)'_' || byte == (unsigned char)':' ||
              byte == (unsigned char)'[' || byte == (unsigned char)']')) {
            valid = false;
        }
    }
    if (!valid) {
        host = "127.0.0.1";
        start = 0U;
        host_length = strlen(host);
    } else {
        host += start;
    }

    if (copy_custom_header(wsi, forwarded_proto_name, forwarded_proto)) {
        char *comma = strchr(forwarded_proto, ',');
        size_t proto_length = comma == NULL ? strlen(forwarded_proto) :
            (size_t)(comma - forwarded_proto);
        size_t proto_start = 0U;
        size_t proto_end = proto_length;
        while (proto_start < proto_end &&
               request_header_space((unsigned char)forwarded_proto[proto_start])) {
            ++proto_start;
        }
        while (proto_end > proto_start &&
               request_header_space((unsigned char)forwarded_proto[proto_end - 1U])) {
            --proto_end;
        }
        if (proto_end - proto_start == 5U &&
            memcmp(forwarded_proto + proto_start, "https", 5U) == 0) {
            scheme = "https";
        }
    }
    (void)snprintf(origin, 272U, "%s://%.*s", scheme,
                   (int)host_length, host);
}

static int management_handler(struct lws *wsi, vr_http_session *session,
                              const vr_http_context *context,
                              const char *handler) {
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    bool succeeded;
    int result;
    if (strcmp(handler, "recent_native_jobs") == 0) {
        succeeded = vr_management_dubbing_summary_json(
            context->database, &response, &response_length, &error);
    } else if (strcmp(handler, "connection") == 0) {
        char origin[272];
        request_origin(wsi, origin);
        succeeded = vr_management_render_connection_json(
            context->database, origin, &response, &response_length, &error);
    } else if (strcmp(handler, "update_connection") == 0) {
        succeeded = vr_management_render_connection_update_json(
            context->database, session->request_body, session->request_body_length,
            &response, &response_length, &error);
    } else {
        return queue_response(wsi, session, HTTP_STATUS_NOT_IMPLEMENTED,
                              "{\"detail\":\"C handler is not migrated yet\"}");
    }
    if (!succeeded) {
        if (error.code == VR_ERROR_INVALID_CONFIGURATION) {
            return queue_response(wsi, session, 422U,
                                  "{\"detail\":\"invalid server_url JSON body\"}");
        }
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid server_url\"}");
        }
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static bool native_render_management(void) {
    const char *value = getenv("VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE");
    return value != NULL && (strcmp(value, "true") == 0 || strcmp(value, "1") == 0);
}

static bool native_historical_p2_render(bool native) {
    const char *outbox = getenv("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY");
    const char *allow_v1_control = getenv("VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL");
    const bool native_outbox_only = outbox != NULL && strcmp(outbox, "true") == 0;
    const bool v1_control_allowed = allow_v1_control != NULL &&
        (strcmp(allow_v1_control, "true") == 0 || strcmp(allow_v1_control, "1") == 0);
    return native_outbox_only && native && !v1_control_allowed;
}

static bool query_optional_uuid(struct lws *wsi, const char *name,
                                char output[64], const char **value) {
    const int length = lws_get_urlarg_by_name_safe(wsi, name, output, 64);
    *value = NULL;
    if (length < 0) return true;
    if (length != 36 || !valid_uuid_text(output)) return false;
    *value = output;
    return true;
}

static bool query_execution_limit(struct lws *wsi, int64_t *limit) {
    char raw[64];
    char *cursor;
    char *end = NULL;
    int length;
    long long parsed;
    *limit = 100;
    length = lws_get_urlarg_by_name_safe(wsi, "limit", raw, (int)sizeof(raw));
    if (length < 0) return true;
    if (length == 0 || (size_t)length >= sizeof(raw) - 1U) return false;
    cursor = raw;
    if (*cursor == '+' || *cursor == '-') ++cursor;
    if (*cursor == '\0') return false;
    for (; *cursor != '\0'; ++cursor) {
        if (*cursor < '0' || *cursor > '9') return false;
    }
    errno = 0;
    parsed = strtoll(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0') return false;
    if (parsed < 1) parsed = 1;
    if (parsed > 500) parsed = 500;
    *limit = (int64_t)parsed;
    return true;
}

static bool dictionary_query_text(struct lws *wsi, const char *name,
                                  char output[2048], const char **value) {
    int len=lws_get_urlarg_by_name_safe(wsi,name,output,2048);
    *value=NULL;
    if (len<=0) return true;
    if (len>=2047) return false;
    size_t start=0, trimmed=0;
    if (!vr_management_trim_unicode_space(output,(size_t)len,&start,&trimmed)) return false;
    memmove(output,output+start,trimmed);
    output[trimmed]='\0';
    *value=output;
    return true;
}

/* SourceQuery is a subset of EntryQuery. Decode known fields in request
 * order: an invalid first value wins over a later duplicate, but a duplicate
 * wins over its own value. Preserve the SQL parameter order below. */
enum { DICT_ID, DICT_Q, DICT_FROM, DICT_TO, DICT_DOMAIN, DICT_ENABLED,
       DICT_LIMIT, DICT_OFFSET, DICT_FIELDS, DICT_ERROR_SIZE = 224 };
typedef struct {
    char source_id[37], text[4][2048], limit[32], offset[32];
    const char *values[DICT_FIELDS];
} dictionary_filters;

static bool dictionary_parse_filters(struct lws *wsi, bool entries, dictionary_filters *filters,
                                     char error[DICT_ERROR_SIZE]) {
    static const char *const names[DICT_FIELDS] = {
        "source_id", "q", "source_lang", "target_lang", "domain", "enabled", "limit", "offset"
    };
    bool seen[DICT_FIELDS] = {false};
    int64_t limit = 100, offset = 0;
    for (int index = 0;; ++index) {
        char fragment[VR_HTTP_HEADER_CAPACITY];
        int len = lws_hdr_copy_fragment(wsi, fragment, (int)sizeof(fragment), WSI_TOKEN_HTTP_URI_ARGS, index);
        if (len < 0) {
            if (lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, index) > 0) return false;
            break;
        }
        const char *eq = memchr(fragment, '=', (size_t)len);
        size_t key_len = eq ? (size_t)(eq - fragment) : (size_t)len;
        size_t k = 0;
        while (k < DICT_FIELDS && (strlen(names[k]) != key_len || memcmp(names[k], fragment, key_len))) ++k;
        if (k == DICT_FIELDS || (!entries && k != DICT_Q && k != DICT_ENABLED && k != DICT_LIMIT)) continue;
        if (seen[k]) {
            (void)snprintf(error, DICT_ERROR_SIZE, "Failed to deserialize query string: duplicate field `%s`", names[k]);
            return false;
        }
        seen[k] = true;
        const char *value = eq ? eq + 1 : fragment + len;
        size_t n = (size_t)(fragment + len - value);
        if (k == DICT_ID) {
            char reason[128];
            if (!read_task_uuid(value, n, filters->source_id, reason)) {
                (void)snprintf(error, DICT_ERROR_SIZE,
                    "Failed to deserialize query string: source_id: UUID parsing failed: %s", reason);
                return false;
            }
            filters->values[k] = filters->source_id;
        } else if (k == DICT_LIMIT || k == DICT_OFFSET) {
            const char *why = agent_video_integer(value, n, k == DICT_LIMIT ? &limit : &offset);
            if (why) {
                (void)snprintf(error, DICT_ERROR_SIZE, "Failed to deserialize query string: %s: %s", names[k], why);
                return false;
            }
        } else if (k == DICT_ENABLED) {
            if (n == 4 && !memcmp(value, "true", 4)) filters->values[k] = "true";
            else if (n == 5 && !memcmp(value, "false", 5)) filters->values[k] = "false";
            else {
                (void)snprintf(error, DICT_ERROR_SIZE,
                    "Failed to deserialize query string: enabled: provided string was not `true` or `false`");
                return false;
            }
        } else if (n) {
            /* Rust filters out the empty value before trimming Unicode whitespace. */
            size_t start, width;
            char *text = filters->text[k - DICT_Q];
            if (n >= sizeof(filters->text[0]) - 1U || memchr(value, 0, n) ||
                !vr_management_trim_unicode_space(value, n, &start, &width)) return false;
            memcpy(text, value + start, width);
            text[width] = '\0';
            filters->values[k] = text;
        }
    }
    limit = limit < 1 ? 1 : limit > 500 ? 500 : limit;
    (void)snprintf(filters->limit, sizeof(filters->limit), "%lld", (long long)limit);
    (void)snprintf(filters->offset, sizeof(filters->offset), "%lld", (long long)(offset < 0 ? 0 : offset));
    filters->values[DICT_LIMIT] = filters->limit;
    filters->values[DICT_OFFSET] = filters->offset;
    return true;
}

static int subtitle_dictionary_handler(struct lws *wsi, vr_http_session *session,
                                       const vr_http_context *context,const char *handler) {
    if (strcmp(handler,"list_dictionary_import_presets_view")==0)
        return queue_response(wsi,session,200,vr_dictionary_presets());
    const bool entries=strcmp(handler,"list_dictionary_entries_view")==0;
    dictionary_filters filters = {0};
    char message[DICT_ERROR_SIZE] = {0};
    if (!dictionary_parse_filters(wsi, entries, &filters, message)) {
        if (message[0])
            return queue_response_with_type(wsi, session, 400U, message, "text/plain; charset=utf-8", NULL, NULL);
        return queue_response(wsi, session, 400, "{\"detail\":\"invalid dictionary query\"}");
    }
    char *payload = NULL;
    vr_error error;
    bool okay = entries
        ? vr_dictionary_entries(context->database, filters.values, &payload, &error)
        : vr_dictionary_sources(context->database, filters.values[DICT_ENABLED], filters.values[DICT_Q],
                                filters.limit, &payload, &error);
    if (!okay) return queue_response(wsi,session,500,"{\"detail\":\"internal server error\"}");
    int result=queue_response(wsi,session,200,payload);
    free(payload);
    return result;
}

static bool subtitle_dictionary_read_route(const vr_route_contract *route) {
    return strcmp(route->service,"subtitle_service")==0 &&
        (strcmp(route->handler,"list_dictionary_import_presets_view")==0 ||
         strcmp(route->handler,"list_dictionary_sources_view")==0 ||
         strcmp(route->handler,"list_dictionary_entries_view")==0);
}

static bool dictionary_json_media(struct lws *wsi) {
    char media[VR_HTTP_HEADER_CAPACITY];
    if (!copy_header(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,media)) return false;
    size_t len=strcspn(media,";");
    while (len>0 && (media[len-1]==' ' || media[len-1]=='\t')) --len;
    return (len==16 && strncasecmp(media,"application/json",16)==0) ||
        (len>17 && strncasecmp(media,"application/",12)==0 &&
         strncasecmp(media+len-5,"+json",5)==0);
}

static int subtitle_dictionary_lookup_handler(struct lws *wsi,vr_http_session *session,
                                              const vr_http_context *context) {
    if (!dictionary_json_media(wsi))
        return queue_response(wsi,session,415,"{\"detail\":\"Expected request with Content-Type: application/json\"}");
    char *response=NULL;
    const char *detail=NULL;
    vr_error error;
    int status=vr_dictionary_lookup(context->database,session->request_body,
                                     session->request_body_length,&response,&detail,&error);
    if (status!=200) return queue_render_management_detail(wsi,session,(unsigned)status,detail);
    int result=queue_response(wsi,session,200,response);
    free(response);
    return result;
}
static bool subtitle_dictionary_lookup_route(const vr_route_contract *route) {
    return strcmp(route->service,"subtitle_service")==0 &&
           strcmp(route->handler,"lookup_dictionary_view")==0;
}

static int subtitle_dictionary_write_handler(struct lws *wsi, vr_http_session *session,
                                             const vr_http_context *context,const char *path,
                                             const char *handler) {
    const bool entry=strcmp(handler,"update_dictionary_entry_view")==0 ||
                     strcmp(handler,"delete_dictionary_entry_view")==0;
    const bool deleting=strcmp(session->method,"DELETE")==0;
    const char *prefix=entry?"/subtitle/dictionaries/entries/":"/subtitle/dictionaries/sources/";
    if (strncmp(path,prefix,strlen(prefix))!=0 || !valid_uuid_text(path+strlen(prefix)))
        return queue_response(wsi,session,400,"{\"detail\":\"invalid dictionary UUID\"}");
    if (!deleting && !dictionary_json_media(wsi))
        return queue_response(wsi,session,415,"{\"detail\":\"Expected request with Content-Type: application/json\"}");
    char *response=NULL;
    const char *detail=NULL;
    vr_error error;
    int status=vr_dictionary_write(context->database,entry,deleting,path+strlen(prefix),
                         session->request_body,session->request_body_length,&response,&detail,&error);
    if (status!=200) return queue_render_management_detail(wsi,session,(unsigned)status,detail);
    int result=queue_response(wsi,session,200,response);
    free(response);
    return result;
}
static bool subtitle_dictionary_write_route(const vr_route_contract *route) {
    return strcmp(route->service,"subtitle_service")==0 &&
        (strcmp(route->handler,"update_dictionary_source_view")==0 ||
         strcmp(route->handler,"delete_dictionary_source_view")==0 ||
         strcmp(route->handler,"update_dictionary_entry_view")==0 ||
         strcmp(route->handler,"delete_dictionary_entry_view")==0);
}

static bool knowledge_exact_query(struct lws *wsi,const char *name,
                                  char output[2048],const char **value) {
    int len=lws_get_urlarg_by_name_safe(wsi,name,output,2048);
    *value=NULL;
    if (len<=0) return true;
    if (len>=2047) return false;
    *value=output;
    return true;
}

/* Filters has Option<i64> pagination fields. Preserve their received
 * order for Axum Query rejection, without changing the shared query helpers
 * or the legacy bounds/decoding of knowledge text filters. */
static bool knowledge_pagination(struct lws *wsi,int64_t *limit,int64_t *offset,
                                 char error[160]) {
    static const char *const keys[]={"limit","offset"};
    bool found[2]={false,false};
    *limit=100;
    *offset=0;
    error[0]='\0';
    for(int index=0;;index++){
        char fragment[VR_HTTP_HEADER_CAPACITY];
        int len=lws_hdr_copy_fragment(wsi,fragment,(int)sizeof(fragment),
                                      WSI_TOKEN_HTTP_URI_ARGS,index);
        if(len<0){
            if(lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_URI_ARGS,index)>0)return false;
            break;
        }
        size_t n=(size_t)len;
        const char *eq=memchr(fragment,'=',n);
        size_t name_len=eq?(size_t)(eq-fragment):n;
        for(size_t k=0;k<2U;k++){
            if(name_len!=strlen(keys[k])||memcmp(fragment,keys[k],name_len))continue;
            if(found[k]){
                (void)snprintf(error,160,"Failed to deserialize query string: duplicate field `%s`",keys[k]);
                return false;
            }
            found[k]=true;
            const char *value=eq?eq+1:fragment+n;
            const char *why=agent_video_integer(value,n-(size_t)(value-fragment),
                                                k==0U?limit:offset);
            if(why){
                (void)snprintf(error,160,"Failed to deserialize query string: %s: %s",keys[k],why);
                return false;
            }
            break;
        }
    }
    *limit=*limit<1?1:*limit>500?500:*limit;
    if(*offset<0)*offset=0;
    return true;
}

static int subtitle_knowledge_handler(struct lws *wsi,vr_http_session *session,
                                      const vr_http_context *context,const char *path) {
    if (strcmp(session->method,"DELETE")==0) {
        const char *prefix="/subtitle/knowledge/items/";
        if (strncmp(path,prefix,strlen(prefix))!=0 || !valid_uuid_text(path+strlen(prefix)))
            return queue_response(wsi,session,400,"{\"detail\":\"invalid knowledge UUID\"}");
        const char *detail=NULL;
        vr_error error;
        int status=vr_knowledge_delete(context->database,path+strlen(prefix),&detail,&error);
        if (status!=200) return queue_render_management_detail(wsi,session,(unsigned)status,detail);
        return queue_response(wsi,session,200,"{\"deleted\":true}");
    }
    char type[2048],status[2048],query[2048],domain[2048],limit_buf[32],offset_buf[32];
    const char *filters[6]={NULL};
    int64_t limit=100,offset=0;
    /* Rust keeps item_type/status literal, but trims q/domain only after
     * checking whether the original value is empty. */
    if (!knowledge_exact_query(wsi,"item_type",type,&filters[0]) ||
        !knowledge_exact_query(wsi,"status",status,&filters[1]) ||
        !dictionary_query_text(wsi,"q",query,&filters[2]) ||
        !dictionary_query_text(wsi,"domain",domain,&filters[3]))
        return queue_response(wsi,session,400,"{\"detail\":\"invalid knowledge query\"}");
    char query_error[160];
    if (!knowledge_pagination(wsi,&limit,&offset,query_error)) {
        if (query_error[0])
            return queue_response_with_type(wsi,session,400,query_error,
                                            "text/plain; charset=utf-8",NULL,NULL);
        return queue_response(wsi,session,400,"{\"detail\":\"invalid knowledge query\"}");
    }
    (void)snprintf(limit_buf,sizeof(limit_buf),"%lld",(long long)limit);
    (void)snprintf(offset_buf,sizeof(offset_buf),"%lld",(long long)offset);
    filters[4]=limit_buf; filters[5]=offset_buf;
    char *payload=NULL;
    vr_error error;
    if (!vr_knowledge_list(context->database,filters,&payload,&error))
        return queue_response(wsi,session,500,"{\"detail\":\"internal server error\"}");
    int result=queue_response(wsi,session,200,payload);
    free(payload);
    return result;
}
static bool subtitle_knowledge_route(const vr_route_contract *route) {
    return strcmp(route->service,"subtitle_service")==0 &&
        (strcmp(route->handler,"list_knowledge_items_view")==0 ||
         strcmp(route->handler,"delete_knowledge_item_view")==0);
}

enum { AGENT_QUERY_ERROR_CAPACITY = 224 };

/* Reuse the existing AgentVideoQuery decimal parser for AgentQuery.
 * Iterate the same already-decoded LWS query fragments in order so
 * known duplicate fields are refused before parsing duplicate values. */
static int agent_runs_query(struct lws *wsi,char status[65],char task_id[37],
                            int64_t *limit,int64_t *offset,bool *descendants,
                            bool *unassigned,bool *summary,char error[AGENT_QUERY_ERROR_CAPACITY]){
    static const char *const keys[]={"status","limit","include_descendants","task_id",
                                    "unassigned","offset","summary"};
    enum {K_STATUS,K_LIMIT,K_DESCENDANTS,K_TASK,K_UNASSIGNED,K_OFFSET,K_SUMMARY,K_COUNT};
    bool found[K_COUNT]={0};
    char raw_status[VR_HTTP_HEADER_CAPACITY];size_t status_len=0U;
    status[0]=0;task_id[0]=0;*limit=30;*offset=0;
    *descendants=false;*unassigned=false;*summary=false;
    for(int index=0;;index++){
        char fragment[VR_HTTP_HEADER_CAPACITY];
        int len=lws_hdr_copy_fragment(wsi,fragment,(int)sizeof(fragment),WSI_TOKEN_HTTP_URI_ARGS,index);
        if(len<0){
            if(lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_URI_ARGS,index)>0)goto malformed;
            break;
        }
        size_t n=(size_t)len;
        const char *eq=memchr(fragment,'=',n);
        size_t name_len=eq?(size_t)(eq-fragment):n;
        for(size_t k=0;k<K_COUNT;k++){
            if(name_len!=strlen(keys[k])||memcmp(fragment,keys[k],name_len))continue;
            if(found[k]){
                (void)snprintf(error,AGENT_QUERY_ERROR_CAPACITY,"Failed to deserialize query string: duplicate field `%s`",keys[k]);
                return 400;
            }
            found[k]=true;
            const char *value=eq?eq+1:fragment+n;
            size_t vlen=n-(size_t)(value-fragment);
            if(k==K_STATUS){memcpy(raw_status,value,vlen);status_len=vlen;}
            else if(k==K_LIMIT||k==K_OFFSET){
                const char *why=agent_video_integer(value,vlen,k==K_LIMIT?limit:offset);
                if(why){
                    (void)snprintf(error,AGENT_QUERY_ERROR_CAPACITY,"Failed to deserialize query string: %s: %s",keys[k],why);
                    return 400;
                }
            }else if(k==K_TASK){
                char reason[128];
                if(!read_task_uuid(value,vlen,task_id,reason)){
                    (void)snprintf(error,AGENT_QUERY_ERROR_CAPACITY,
                        "Failed to deserialize query string: task_id: UUID parsing failed: %s",reason);
                    return 400;
                }
            }else{
                bool value_bool=false;
                if(vlen==4U&&!memcmp(value,"true",4U))value_bool=true;
                else if(vlen!=5U||memcmp(value,"false",5U)){
                    (void)snprintf(error,AGENT_QUERY_ERROR_CAPACITY,"Failed to deserialize query string: %s: provided string was not `true` or `false`",keys[k]);
                    return 400;
                }
                if(k==K_DESCENDANTS)*descendants=value_bool;
                else if(k==K_UNASSIGNED)*unassigned=value_bool;
                else *summary=value_bool;
            }
            break;
        }
    }
    if(found[K_STATUS]){
        size_t start=0,trimmed=0;
        if(!vr_management_trim_unicode_space(raw_status,status_len,&start,&trimmed)||trimmed>64U)return 422;
        for(int32_t i=0;i<(int32_t)trimmed;){
            UChar32 cp;U8_NEXT((const uint8_t*)raw_status+start,i,(int32_t)trimmed,cp);
            if(cp<0||u_charType(cp)==U_CONTROL_CHAR)return 422;
        }
        memcpy(status,raw_status+start,trimmed);status[trimmed]=0;
    }
    return 200;
malformed:
    (void)snprintf(error,AGENT_QUERY_ERROR_CAPACITY,"Failed to deserialize query string");return 400;
}

static bool subtitle_agent_route(const vr_route_contract *route) {
    return strcmp(route->service,"subtitle_service")==0 &&
        (strcmp(route->handler,"list_agent_runs_view")==0 ||
         strcmp(route->handler,"get_agent_run_view")==0);
}
static int subtitle_agent_handler(struct lws *wsi,vr_http_session *session,
                                  const vr_http_context *context,const char *path,
                                  const char *handler) {
    char status[65],task_id[37],run_id[37],limit_s[32],offset_s[32],query_error[AGENT_QUERY_ERROR_CAPACITY];
    const char *filters[6]={NULL};
    const char *id=NULL,*detail=NULL;
    bool descendants=false,unassigned=false,summary=false;
    int64_t limit=30,offset=0;
    if (strcmp(handler,"get_agent_run_view")==0) {
        char message[VR_HTTP_PATH_CAPACITY+256U];
        if (!read_uuid_from_path(path,"/subtitle/agents/runs/","run_id",NULL,run_id,message)) {
            if (strcmp(context->service_role,"orchestrator_api")==0)
                return queue_response(wsi,session,404,"{\"detail\":\"subtitle browser operation not found\"}");
            return queue_response_with_type(wsi,session,400U,message,"text/plain; charset=utf-8",NULL,NULL);
        }
        id=run_id;
    } else {
        int query_status=agent_runs_query(wsi,status,task_id,&limit,&offset,&descendants,
                                          &unassigned,&summary,query_error);
        if(query_status==422)return queue_render_management_detail(wsi,session,400,"invalid input: invalid agent status filter");
        if(query_status!=200)return queue_response_with_type(wsi,session,400U,query_error,"text/plain; charset=utf-8",NULL,NULL);
        filters[0]=*status?status:NULL;filters[2]=*task_id?task_id:NULL;
        if (limit<1) limit=1;
        if (limit>100) limit=100;
        if (offset<0) offset=0;
        if (offset>1000000) offset=1000000;
        if ((unassigned && filters[2]) || (descendants && (unassigned || filters[2] || offset>0 || summary)))
            return queue_render_management_detail(wsi,session,400,"invalid input: incompatible agent list filters");
        (void)snprintf(limit_s,sizeof(limit_s),"%lld",(long long)limit);
        (void)snprintf(offset_s,sizeof(offset_s),"%lld",(long long)offset);
        filters[1]=limit_s; filters[3]=unassigned?"true":"false";
        filters[4]=offset_s; filters[5]=summary?"true":"false";
    }
    char *payload=NULL;
    vr_error error;
    int result=vr_subtitle_agent_runs(context->database,filters,descendants,id,&payload,&detail,&error);
    if (result!=200) return queue_render_management_detail(wsi,session,(unsigned)result,detail);
    result=queue_response(wsi,session,200,payload);
    free(payload);
    return result;
}

static bool subtitle_broker_route(const vr_route_contract *route) {
    return strcmp(route->service,"subtitle_service")==0 &&
        (strcmp(route->handler,"get_task_queue")==0 ||
         strcmp(route->handler,"get_task_queue_broker")==0 ||
         strcmp(route->handler,"update_task_queue_settings")==0 ||
         strcmp(route->handler,"get_embedding_runtime_status")==0);
}
/* Query<AgentVideoQuery> rejects a known duplicate at its position, and
 * performs typed integer extraction before business validation of search. */
static const char *agent_video_integer(const char *raw,size_t n,int64_t *out){
    if(!n)return "cannot parse integer from empty string";
    size_t i=0;bool negative=false;
    if(raw[i]=='+'||raw[i]=='-'){negative=raw[i]=='-';i++;}
    if(i==n)return "invalid digit found in string";
    uint64_t v=0,maximum=negative?(uint64_t)INT64_MAX+1U:(uint64_t)INT64_MAX;
    for(;i<n;i++){
        if(raw[i]<'0'||raw[i]>'9')return "invalid digit found in string";
        unsigned digit=(unsigned)(raw[i]-'0');
        if(v>(maximum-digit)/10U)return negative?"number too small to fit in target type":"number too large to fit in target type";
        v=v*10U+digit;
    }
    *out=negative?(v==maximum?INT64_MIN:-(int64_t)v):(int64_t)v;
    return NULL;
}
static int agent_video_query(struct lws *wsi,char output[513],int64_t *limit,int64_t *offset,char error[160]){
    static const char *const keys[]={"limit","offset","search"};
    char raw_search[VR_HTTP_HEADER_CAPACITY];size_t search_len=0;
    bool found[3]={false,false,false};
    output[0]='\0';*limit=30;*offset=0;
    for(int index=0;;index++){
        char fragment[VR_HTTP_HEADER_CAPACITY];
        int len=lws_hdr_copy_fragment(wsi,fragment,(int)sizeof(fragment),WSI_TOKEN_HTTP_URI_ARGS,index);
        if(len<0){
            if(lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_URI_ARGS,index)>0)goto malformed;
            break;
        }
        size_t n=(size_t)len;
        const char *eq=memchr(fragment,'=',n);
        size_t name_len=eq?(size_t)(eq-fragment):n;
        for(size_t k=0;k<3;k++){
            if(name_len!=strlen(keys[k])||memcmp(fragment,keys[k],name_len))continue;
            if(found[k]){
                (void)snprintf(error,160,"Failed to deserialize query string: duplicate field `%s`",keys[k]);
                return 400;
            }
            found[k]=true;
            const char *value=eq?eq+1:fragment+n;
            size_t vlen=n-(size_t)(value-fragment);
            if(k==2){
                memcpy(raw_search,value,vlen);search_len=vlen;
            }else{
                const char *why=agent_video_integer(value,vlen,k==0?limit:offset);
                if(why){(void)snprintf(error,160,"Failed to deserialize query string: %s: %s",keys[k],why);return 400;}
            }
            break;
        }
    }
    if(found[2]){
        size_t start=0,trimmed=0;
        if(!vr_management_trim_unicode_space(raw_search,search_len,&start,&trimmed)||trimmed>512U)goto search_invalid;
        for(int32_t i=0;i<(int32_t)trimmed;){
            UChar32 cp;U8_NEXT((const uint8_t*)raw_search+start,i,(int32_t)trimmed,cp);
            if(cp<0||u_charType(cp)==U_CONTROL_CHAR)goto search_invalid;
        }
        memcpy(output,raw_search+start,trimmed);output[trimmed]='\0';
    }
    if(*limit<1)*limit=1;
    if(*limit>50)*limit=50;
    if(*offset<0)*offset=0;
    if(*offset>100000)*offset=100000;
    return 200;
search_invalid:
    return 422; /* internal classification: HTTP 400 JSON business error */
malformed:
    (void)snprintf(error,160,"Failed to deserialize query string");return 400;
}
static int subtitle_broker_handler(struct lws *wsi,vr_http_session *session,
                                   const vr_http_context *context,const char *handler) {
    const bool translate_test=strcmp(handler,"translate_test")==0;
    const bool agent_videos=strcmp(handler,"agent_videos")==0;
    char video_search[513]={0},video_error[160];
    int64_t video_limit=30,video_offset=0;
    if(agent_videos){
        int result=agent_video_query(wsi,video_search,&video_limit,&video_offset,video_error);
        if(result==422)return queue_render_management_detail(wsi,session,400U,"invalid input: invalid video search");
        if(result!=200)return queue_response_with_type(wsi,session,400U,video_error,"text/plain; charset=utf-8",NULL,NULL);
    }
    bool write=strcmp(session->method,"PUT")==0||strcmp(handler,"create_model_provider")==0||translate_test;
    bool task_queue=strcmp(handler,"get_task_queue")==0;
    int64_t limit=200;
    if (task_queue) {
        /* QueueQuery is Option<i64>. Keep the existing bounded decoded
         * fragment source but consume each known field in input order.
         * A valid i64 can have many leading zeroes; no secondary 64-byte
         * string limit or strtoll truncation is needed. */
        char fragment[VR_HTTP_HEADER_CAPACITY];
        bool found=false;
        for (int i=0;;++i) {
            int len=lws_hdr_copy_fragment(wsi,fragment,(int)sizeof(fragment),WSI_TOKEN_HTTP_URI_ARGS,i);
            if (len<0) {
                if (lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_URI_ARGS,i)>0)
                    return queue_response_with_type(wsi,session,400U,"Failed to deserialize query string","text/plain; charset=utf-8",NULL,NULL);
                break;
            }
            if (len<5 || memcmp(fragment,"limit",5U) || (len!=5 && fragment[5]!='=')) continue;
            if (found)
                return queue_response_with_type(wsi,session,400U,"Failed to deserialize query string: duplicate field `limit`","text/plain; charset=utf-8",NULL,NULL);
            found=true;
            size_t prefix=len==5?5U:6U;
            int64_t parsed=0;
            const char *why=agent_video_integer(fragment+prefix,(size_t)len-prefix,&parsed);
            if(why){
                char message[160];
                (void)snprintf(message,sizeof(message),"Failed to deserialize query string: limit: %s",why);
                return queue_response_with_type(wsi,session,400U,message,"text/plain; charset=utf-8",NULL,NULL);
            }
            limit=parsed==0?200:parsed<1?1:parsed>2000?2000:parsed;
        }
    }
    const bool translation=strcmp(handler,"put_translate_settings_view")==0||strcmp(handler,"get_translate_settings_view")==0;
    const bool auto_profile=strcmp(handler,"put_subtitle_auto_profile")==0||strcmp(handler,"get_subtitle_auto_profile")==0;
    const bool provider_update=strcmp(handler,"update_model_provider")==0;
    const bool provider_delete=strcmp(handler,"remove_model_provider")==0;
    const bool provider_catalog=provider_update||provider_delete||strcmp(handler,"get_model_providers")==0||strcmp(handler,"create_model_provider")==0;
    const char *provider_id=NULL;
    if(provider_update||provider_delete){
        static const char marker[]="/subtitle/translate/model-providers/";
        const char *at=strstr(session->path,marker);
        if(!at)return queue_response(wsi,session,400U,"{\"detail\":\"invalid provider path\"}");
        provider_id=at+sizeof(marker)-1U;
        /* LWS decoded once; exact identifier bytes, including literal '%'. */
        size_t n=strlen(provider_id);int32_t pos=0;
        if(!strcmp(context->service_role,"orchestrator_api")){
            bool allowed=n>0&&n<=128U;
            for(size_t i=0;i<n&&allowed;i++){
                unsigned char ch=(unsigned char)provider_id[i];
                allowed=(ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9')||ch=='_'||ch=='-';
            }
            if(!allowed)return queue_response(wsi,session,404U,"{\"detail\":\"subtitle browser operation not found\"}");
        }
        while(pos<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)provider_id,pos,(int32_t)n,cp);
            if(cp<0)return queue_response(wsi,session,400U,"{\"detail\":\"Invalid UTF-8 in provider_id\"}");}
    }
    bool native_json=!strcmp(handler,"queue_pause_put")||!strcmp(handler,"render_profiles");
    if((translate_test||(write&&native_json))&&!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
    if (write && !translate_test && !native_json && !((translation||auto_profile||provider_catalog)?worker_json_content_type(wsi):bilibili_auth_json_content_type(wsi)))
        return queue_response(wsi,session,415,"{\"detail\":\"Expected request with Content-Type: application/json\"}");
    vr_http_queue_state *state=context->queue_state;
    if (atomic_load(&state->stopping) || session->queue_job)
        return queue_response(wsi,session,503U,"{\"detail\":\"queue service unavailable\"}");
    if (atomic_fetch_add(&state->inflight,1U)>=VR_QUEUE_INFLIGHT_LIMIT) {
        atomic_fetch_sub(&state->inflight,1U);
        return queue_response(wsi,session,503U,"{\"detail\":\"queue service busy\"}");
    }
    vr_http_queue_job *job=calloc(1,sizeof(*job));
    if (!job) {
        atomic_fetch_sub(&state->inflight,1U);
        return queue_response(wsi,session,503U,"{\"detail\":\"queue service unavailable\"}");
    }
    atomic_init(&job->references,2U);atomic_init(&job->cancelled,false);atomic_init(&job->done,false);
    job->state=state;job->database=context->database;job->write=write;
    job->embedding=strcmp(handler,"get_embedding_runtime_status")==0;
    job->task_queue=task_queue;job->task_queue_limit=limit;job->storage_root=context->config->storage_root;
    job->queue_pause=!strcmp(handler,"queue_pause_put");
    job->render_profiles=!strcmp(handler,"render_profiles");
    job->cleanup_progress=!strcmp(handler,"cleanup_progress");
    job->asr_runtime=strcmp(handler,"asr_runtime")==0;
    job->agent_videos=agent_videos;job->video_limit=video_limit;job->video_offset=video_offset;
    if(agent_videos)memcpy(job->video_search,video_search,sizeof(job->video_search));
    job->translate_settings=translation;job->auto_profile=auto_profile;job->provider_catalog=provider_catalog;job->provider_update=provider_update;job->provider_delete=provider_delete;job->translate_test=translate_test;
    if(provider_id)snprintf(job->provider_id,sizeof(job->provider_id),"%s",provider_id);
    job->worker_count=context->config->worker_count;
    if (write && session->request_body_length) {
        job->length=session->request_body_length;
        job->request=malloc(job->length);
        if (!job->request) {
            queue_job_unref(job);queue_job_unref(job);
            atomic_fetch_sub(&state->inflight,1U);
            return queue_response(wsi,session,503U,"{\"detail\":\"queue service unavailable\"}");
        }
        memcpy(job->request,session->request_body,job->length);
    }
    int rc = !vr_executor_submit(context->executor, VR_EXEC_DB, queue_job_run, job, NULL);
    if (rc!=0) {
        queue_job_unref(job);queue_job_unref(job);
        atomic_fetch_sub(&state->inflight,1U);
        return queue_response(wsi,session,503U,"{\"detail\":\"queue service unavailable\"}");
    }
    session->queue_job=job;
    lws_set_timeout(wsi,PENDING_TIMEOUT_USER_OK,60);
    lws_set_timer_usecs(wsi,20000);
    return 0;
}
static int poll_queue_job(struct lws *wsi,vr_http_session *session) {
    vr_http_queue_job *job=session->queue_job;
    if (!job) return 0;
    if (!atomic_load(&job->done)) {lws_set_timer_usecs(wsi,20000);return 0;}
    session->queue_job=NULL;
    lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,10);
    int result=job->status==200 && job->response?
        queue_response(wsi,session,200,job->response):
        job->plain_error?queue_response_with_type(wsi,session,(unsigned)job->status,job->detail,"text/plain; charset=utf-8",NULL,NULL):
        queue_render_management_detail(wsi,session,job->status==200?500U:(unsigned)job->status,job->detail);
    queue_job_unref(job);return result;
}

static bool subtitle_asr_settings_route(const vr_route_contract *route) {
    return strcmp(route->service,"subtitle_service")==0 &&
        (strcmp(route->handler,"get_asr_settings_view")==0 ||
         strcmp(route->handler,"put_asr_settings_view")==0 ||
         strcmp(route->handler,"get_subtitle_settings_view")==0);
}
static int subtitle_asr_settings_handler(struct lws *wsi,vr_http_session *session,
                                          const vr_http_context *context,const char *handler) {
    char *payload=NULL;vr_error error;
    if (strcmp(session->method,"PUT")==0) {
        if (!dictionary_json_media(wsi))
            return queue_response(wsi,session,415,"{\"detail\":\"Expected request with Content-Type: application/json\"}");
        const char *detail=NULL;
        int status=vr_subtitle_asr_settings_write(context->database,session->request_body,
              session->request_body_length,&payload,&detail,&error);
        if (status!=200) return queue_render_management_detail(wsi,session,(unsigned)status,detail);
    } else if (!(strcmp(handler,"get_subtitle_settings_view")==0?
               vr_subtitle_runtime_settings_read(context->database,&payload,&error):
               vr_subtitle_asr_settings_read(context->database,&payload,&error)))
        return queue_response(wsi,session,500,"{\"detail\":\"internal server error\"}");
    int result=queue_response(wsi,session,200,payload);
    free(payload);return result;
}

static bool subtitle_auto_profile_route(const vr_route_contract *route) {
    return strcmp(route->service,"subtitle_service")==0 &&
        (strcmp(route->handler,"get_subtitle_auto_profile")==0||strcmp(route->handler,"put_subtitle_auto_profile")==0);
}
static int subtitle_auto_profile_handler(struct lws *wsi,vr_http_session *session,
                                           const vr_http_context *context) {
    return subtitle_broker_handler(wsi,session,context,strcmp(session->method,"PUT")==0?
        "put_subtitle_auto_profile":"get_subtitle_auto_profile");
}

static bool subtitle_translate_settings_route(const vr_route_contract *route) {
    return strcmp(route->service,"subtitle_service")==0 &&
        (strcmp(route->handler,"get_translate_settings_view")==0||strcmp(route->handler,"put_translate_settings_view")==0);
}
static int subtitle_translate_settings_handler(struct lws *wsi,vr_http_session *session,
                                                const vr_http_context *context) {
    return subtitle_broker_handler(wsi,session,context,strcmp(session->method,"PUT")==0?
        "put_translate_settings_view":"get_translate_settings_view");
}

static bool subtitle_provider_catalog_route(const vr_route_contract *route) {
    return strcmp(route->service,"subtitle_service")==0 &&
        (strcmp(route->handler,"get_model_providers")==0||strcmp(route->handler,"create_model_provider")==0||strcmp(route->handler,"update_model_provider")==0||strcmp(route->handler,"remove_model_provider")==0);
}
static int subtitle_provider_catalog_handler(struct lws *wsi,vr_http_session *session,
                                              const vr_http_context *context) {
    return subtitle_broker_handler(wsi,session,context,strcmp(session->method,"DELETE")==0?"remove_model_provider":strcmp(session->method,"PUT")==0?"update_model_provider":strcmp(session->method,"POST")==0?
        "create_model_provider":"get_model_providers");
}

static bool execution_action_uuid_from_path(const char *path,
                                            const char *action,
                                            char output[37]) {
    static const char prefix[] = "/render-management/executions/";
    const char *segment;
    size_t action_length;
    if (path == NULL || action == NULL || output == NULL ||
        strncmp(path, prefix, sizeof(prefix) - 1U) != 0) return false;
    action_length = strlen(action);
    segment = path + sizeof(prefix) - 1U;
    if (strlen(segment) != 36U + action_length ||
        memcmp(segment + 36U, action, action_length) != 0) return false;
    memcpy(output, segment, 36U);
    output[36] = '\0';
    return valid_uuid_text(output);
}

static bool enrollment_uuid_from_path(const char *path, char output[37]) {
    static const char prefix[] = "/render-management/enrollments/";
    const char *segment;
    if (path == NULL || output == NULL ||
        strncmp(path, prefix, sizeof(prefix) - 1U) != 0) return false;
    segment = path + sizeof(prefix) - 1U;
    if (strlen(segment) != 36U || !valid_uuid_text(segment)) return false;
    memcpy(output, segment, 36U);
    output[36] = '\0';
    return true;
}

static bool worker_uuid_from_path(const char *path, const char *suffix,
                                  char output[37]) {
    static const char prefix[] = "/render-management/workers/";
    const char *segment;
    size_t segment_length;
    size_t suffix_length = suffix == NULL ? 0U : strlen(suffix);
    char candidate[37];
    if (path == NULL || output == NULL ||
        strncmp(path, prefix, sizeof(prefix) - 1U) != 0) return false;
    segment = path + sizeof(prefix) - 1U;
    segment_length = strlen(segment);
    if (segment_length != 36U + suffix_length ||
        (suffix != NULL && memcmp(segment + 36U, suffix, suffix_length) != 0)) {
        return false;
    }
    memcpy(candidate, segment, 36U);
    candidate[36] = '\0';
    if (!valid_uuid_text(candidate)) return false;
    memcpy(output, candidate, sizeof(candidate));
    return true;
}

static bool device_path_from_path(const char *path, char worker_id[37],
                                  char device_id[257], size_t *device_id_length) {
    static const char prefix[] = "/render-management/workers/";
    static const char devices_marker[] = "/devices/";
    const char *segment;
    char candidate[37];
    if (path == NULL || worker_id == NULL || device_id == NULL ||
        device_id_length == NULL ||
        strncmp(path, prefix, sizeof(prefix) - 1U) != 0) return false;
    segment = path + sizeof(prefix) - 1U;
    if (strlen(segment) < 36U + sizeof(devices_marker) - 1U) return false;
    memcpy(candidate, segment, 36U);
    candidate[36] = '\0';
    if (!valid_uuid_text(candidate) ||
        memcmp(segment + 36U, devices_marker, sizeof(devices_marker) - 1U) != 0) {
        return false;
    }

    /* LWS percent-decodes the URI once before dispatch. Device IDs are
     * exact advertised strings, including literal '%'. Decoding again
     * would let "%253A" select the distinct device containing ':'.
     * Validate UTF-8 and retain the original bytes; do not normalize. */
    const char *decoded = segment + 36U + sizeof(devices_marker) - 1U;
    const size_t length = strlen(decoded);
    if (length == 0U || length > INT32_MAX) return false;
    int32_t cursor = 0;
    while (cursor < (int32_t)length) {
        UChar32 codepoint;
        U8_NEXT((const uint8_t *)decoded, cursor, (int32_t)length, codepoint);
        if (codepoint <= 0) return false;
    }
    /* Keep the established >256-byte result so the business handler can
     * reject it in its usual authorization/validation order without use. */
    const size_t copied = length <= 256U ? length : 256U;
    memcpy(device_id, decoded, copied);
    device_id[copied] = '\0';
    *device_id_length = length;
    memcpy(worker_id, candidate, sizeof(candidate));
    return true;
}

static bool render_management_writes_enabled(bool native) {
    const char *allow_v1_control = getenv("VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL");
    return native || (allow_v1_control != NULL &&
        (strcmp(allow_v1_control, "true") == 0 ||
         strcmp(allow_v1_control, "1") == 0));
}

static int queue_render_management_detail(struct lws *wsi,
                                          vr_http_session *session,
                                          unsigned int status,
                                          const char *detail) {
    static const char empty_object[] = "{}";
    vr_json_document *document = NULL;
    char *body = NULL;
    size_t body_length = 0U;
    int result;
    vr_error error;
    if (detail == NULL ||
        !vr_json_parse(empty_object, sizeof(empty_object) - 1U, 128U,
                       &document, &error) ||
        !vr_json_object_set_string(document, "detail", detail,
                                   strlen(detail), &error) ||
        !vr_json_write(document, &body, &body_length, &error)) {
        vr_json_document_free(document);
        free(body);
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    (void)body_length;
    result = queue_response(wsi, session, status, body);
    free(body);
    vr_json_document_free(document);
    return result;
}

static int render_management_handler(struct lws *wsi, vr_http_session *session,
                                     const vr_http_context *context,
                                     const char *path, const char *handler) {
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    const bool native = native_render_management();
    const bool historical_p2 = native_historical_p2_render(native);
    bool succeeded;
    int result;
    if (strcmp(handler, "protocol") == 0) {
        static const char legacy_protocol[] =
            "{\"protocol_version\":1,\"render_spec_versions\":[1],"
            "\"transfer_modes\":[\"http\"],\"features\":["
            "\"worker_registration\",\"capability_report\",\"pull_claim\","
            "\"lease_heartbeat\",\"progress\",\"log_tail\",\"range_download\","
            "\"output_upload\",\"fencing\",\"retryable_failure\",\"cancel_poll\"],"
            "\"lease_seconds\":180}";
        static const char native_protocol[] =
            "{\"protocol_version\":1,\"render_spec_versions\":[1],"
            "\"transfer_modes\":[\"http\"],\"features\":["
            "\"worker_registration\",\"capability_report\",\"pull_claim\","
            "\"lease_heartbeat\",\"progress\",\"log_tail\",\"range_download\","
            "\"output_upload\",\"fencing\",\"retryable_failure\",\"cancel_poll\"],"
            "\"lease_seconds\":240}";
        static const char legacy_prefix[] = "/api/render-workers/v1/";
        const bool legacy = strncmp(session->path, legacy_prefix,
                                    sizeof(legacy_prefix) - 1U) == 0;
        return queue_response(wsi, session, HTTP_STATUS_OK,
                              legacy ? legacy_protocol : native_protocol);
    }
    if (strcmp(handler, "workers") == 0) {
        succeeded = vr_render_management_workers_json(
            context->database, native, &response, &response_length, &error);
    } else if (strcmp(handler, "enrollments") == 0) {
        succeeded = vr_render_management_enrollments_json(
            context->database, native, &response, &response_length, &error);
    } else if (strcmp(handler, "create_enrollment") == 0) {
        char origin[272];
        request_origin(wsi, origin);
        succeeded = vr_render_management_enrollment_create_json(
            context->database, session->request_body,
            session->request_body_length, native,
            render_management_writes_enabled(native), origin,
            &response, &response_length, &error);
    } else if (strcmp(handler, "revoke_enrollment") == 0) {
        char enrollment_id[37];
        if (!enrollment_uuid_from_path(path, enrollment_id)) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid UUID\"}");
        }
        succeeded = vr_render_management_enrollment_revoke_json(
            context->database, enrollment_id, native,
            render_management_writes_enabled(native),
            &response, &response_length, &error);
    } else if (strcmp(handler, "control_worker") == 0) {
        char worker_id[37];
        if (!worker_uuid_from_path(path, NULL, worker_id)) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid UUID\"}");
        }
        succeeded = vr_render_management_worker_update_json(
            context->database, worker_id, native,
            render_management_writes_enabled(native),
            session->request_body, session->request_body_length,
            &response, &response_length, &error);
    } else if (strcmp(handler, "revoke_worker") == 0) {
        char worker_id[37];
        if (!worker_uuid_from_path(path, "/revoke-credential", worker_id)) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid UUID\"}");
        }
        succeeded = vr_render_management_worker_revoke_json(
            context->database, worker_id, native,
            render_management_writes_enabled(native),
            &response, &response_length, &error);
    } else if (strcmp(handler, "control_device") == 0) {
        char worker_id[37];
        char device_id[257];
        size_t device_id_length;
        if (!device_path_from_path(path, worker_id, device_id, &device_id_length)) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid render device path\"}");
        }
        succeeded = vr_render_management_device_update_json(
            context->database, worker_id, device_id, device_id_length,
            native, render_management_writes_enabled(native),
            session->request_body, session->request_body_length,
            &response, &response_length, &error);
    } else if (strcmp(handler, "executions") == 0) {
        char worker_id[64];
        char task_id[64];
        char state[VR_HTTP_PATH_CAPACITY];
        const char *worker_filter;
        const char *task_filter;
        const char *state_filter = NULL;
        int state_length;
        int64_t limit;
        if (!query_optional_uuid(wsi, "worker_id", worker_id, &worker_filter) ||
            !query_optional_uuid(wsi, "task_id", task_id, &task_filter) ||
            !query_execution_limit(wsi, &limit)) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid render execution filter\"}");
        }
        state_length = lws_get_urlarg_by_name_safe(
            wsi, "state", state, (int)sizeof(state));
        if (state_length > 0 && (size_t)state_length < sizeof(state) - 1U &&
            state[0] != '\0') {
            state_filter = state;
        } else if (state_length >= (int)sizeof(state) - 1) {
            state_filter = "__state_filter_exceeds_http_limit__";
        }
        succeeded = vr_render_management_executions_json(
            context->database, worker_filter, task_filter, state_filter, limit,
            native, historical_p2, &response, &response_length, &error);
    } else if (strcmp(handler, "execution") == 0) {
        char execution_id[37];
        char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
        if (!read_uuid_from_path(path, "/render-management/executions/", "execution_id",
                                 NULL, execution_id, invalid_uuid)) {
            return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, invalid_uuid,
                                            "text/plain; charset=utf-8", NULL, NULL);
        }
        succeeded = vr_render_management_execution_json(
            context->database, execution_id, native, historical_p2,
            &response, &response_length, &error);
    } else if (strcmp(handler, "cancel") == 0 ||
               strcmp(handler, "requeue") == 0) {
        char execution_id[37];
        const bool requeue = strcmp(handler, "requeue") == 0;
        if (!execution_action_uuid_from_path(path,
                requeue ? "/requeue" : "/cancel", execution_id)) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid UUID\"}");
        }
        succeeded = vr_render_management_execution_action_json(
            context->database, execution_id, requeue, native, historical_p2,
            render_management_writes_enabled(native), session->request_body,
            session->request_body_length, &response, &response_length, &error);
    } else {
        return queue_response(wsi, session, HTTP_STATUS_NOT_IMPLEMENTED,
                              "{\"detail\":\"C handler is not migrated yet\"}");
    }
    if (!succeeded) {
        if (error.code == VR_ERROR_INVALID_CONFIGURATION) {
            if (strcmp(handler, "cancel") == 0 ||
                strcmp(handler, "requeue") == 0) {
                return queue_response(wsi, session, 422U,
                    "{\"detail\":\"invalid execution action JSON body\"}");
            }
            return queue_response(wsi, session, 422U,
                strcmp(handler, "control_worker") == 0
                    ? "{\"detail\":\"invalid render worker JSON body\"}"
                    : (strcmp(handler, "control_device") == 0
                        ? "{\"detail\":\"invalid render device JSON body\"}"
                        : "{\"detail\":\"invalid render enrollment JSON body\"}"));
        }
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            const char *detail = "{\"detail\":\"invalid render management request\"}";
            if (strcmp(handler, "cancel") == 0 ||
                strcmp(handler, "requeue") == 0) {
                return queue_render_management_detail(wsi, session, 400U,
                                                       error.message);
            } else if (strcmp(handler, "create_enrollment") == 0) {
                detail = "{\"detail\":\"label must be <=128 bytes, ttl_minutes 5..1440\"}";
            } else if (strcmp(handler, "control_worker") == 0 &&
                       strcmp(error.message, "max_concurrency must be between 1 and 32") == 0) {
                detail = "{\"detail\":\"max_concurrency must be between 1 and 32\"}";
            } else if (strcmp(handler, "control_worker") == 0 &&
                       strcmp(error.message, "worker_key must be 1..128 characters") == 0) {
                detail = "{\"detail\":\"worker_key must be 1..128 characters\"}";
            } else if (strcmp(handler, "control_device") == 0) {
                detail = "{\"detail\":\"render device ID is invalid\"}";
            }
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  detail);
        }
        if (error.code == VR_ERROR_NOT_FOUND) {
            const char *detail = strcmp(handler, "execution") == 0
                ? "{\"detail\":\"resource not found: render execution not found\"}"
                : "{\"detail\":\"render execution not found\"}";
            if (strcmp(handler, "revoke_enrollment") == 0) {
                detail = "{\"detail\":\"render worker enrollment not found\"}";
            } else if (strcmp(handler, "control_worker") == 0 ||
                       strcmp(handler, "revoke_worker") == 0) {
                detail = "{\"detail\":\"render worker not found\"}";
            } else if (strcmp(handler, "control_device") == 0) {
                detail = strcmp(error.message, "render worker not found") == 0
                    ? "{\"detail\":\"render worker not found\"}"
                    : "{\"detail\":\"render device not found on worker\"}";
            }
            return queue_response(wsi, session, HTTP_STATUS_NOT_FOUND, detail);
        }
        if (error.code == VR_ERROR_CONFLICT) {
            if (strcmp(handler, "cancel") == 0 ||
                strcmp(handler, "requeue") == 0) {
                return queue_render_management_detail(wsi, session, 409U,
                                                       error.message);
            }
            if (strcmp(handler, "control_worker") == 0 &&
                strcmp(error.message, "render worker key is already in use") == 0) {
                return queue_response(wsi, session, 409U,
                    "{\"detail\":\"render worker key is already in use\"}");
            }
            if (strcmp(handler, "control_device") == 0 &&
                strcmp(error.message,
                       "native render device scheduling is not yet supported; drain the entire worker instead") == 0) {
                return queue_response(wsi, session, 409U,
                    "{\"detail\":\"native render device scheduling is not yet supported; drain the entire worker instead\"}");
            }
            return queue_response(wsi, session, 409U,
                "{\"detail\":\"V1 RenderWorker controls disabled until explicitly enabled on an isolated or audited deployment\"}");
        }
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    vr_crypto_clear(response, response_length);
    free(response);
    return result;
}

static int subtitle_job_handler(struct lws *wsi, vr_http_session *session,
                                const vr_http_context *context, const char *path) {
    if(!strcmp(session->method,"POST")&&!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,
            "Expected request with `Content-Type: application/json`",
            "text/plain; charset=utf-8",NULL,NULL);
    char *response = NULL;
    vr_error error;
    vr_error_clear(&error);
    int status = strcmp(session->method, "POST") == 0 ?
        vr_subtitle_job_create(context->database, context->config->storage_root,
                               session->request_body, session->request_body_length, &response, &error) :
        vr_subtitle_job_get(context->database, path + sizeof("/subtitle/jobs/") - 1U, &response, &error);
    if (status != 200) {
        if (status == 400 && strcmp(session->method, "GET") == 0) {
            char unused[37], message[VR_HTTP_PATH_CAPACITY + 256U];
            if (!read_uuid_from_path(path, "/subtitle/jobs/", "job_id", NULL, unused, message))
                return queue_response_with_type(wsi, session, 400U, message, "text/plain; charset=utf-8", NULL, NULL);
        }
        char detail[300];
        const char *prefix = status == 400 ? "invalid input: " : status == 404 ? "resource not found: " :
                             status == 409 ? "conflict: " : "";
        const char *message = status == 500 ? "internal server error" :
                              status == 502 ? "upstream temporarily unavailable" : error.message;
        (void)snprintf(detail, sizeof(detail), "%s%s", prefix, message);
        return queue_render_management_detail(wsi, session, (unsigned int)status, detail);
    }
    int queued = queue_response(wsi, session, 200, response);
    free(response);
    return queued;
}

static int subtitle_retranslate_handler(struct lws *wsi, vr_http_session *session,
                                        const vr_http_context *context, const char *path) {
    char task_id[37];
    char *response = NULL;
    vr_error error;
    vr_error_clear(&error);
    if (!task_uuid_from_path(path, "/actions/subtitle_retranslate", task_id)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid UUID\"}");
    }
    int status = vr_subtitle_retranslate_action(context->database,
        context->config->storage_root, task_id, session->request_body,
        session->request_body_length, &response, &error);
    if (status != 200) {
        char detail[300];
        const char *prefix = status == 400 ? "invalid input: " :
                             status == 404 ? "resource not found: " :
                             status == 409 ? "conflict: " : "";
        const char *message = status == 500 ? "internal server error" :
                              status == 502 ? "upstream temporarily unavailable" : error.message;
        int detail_length = snprintf(detail, sizeof(detail), "%s%s", prefix, message);
        if (detail_length < 0 || (size_t)detail_length >= sizeof(detail))
            return queue_render_management_detail(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                                  "internal server error");
        return queue_render_management_detail(wsi, session, (unsigned int)status, detail);
    }
    int queued = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return queued;
}

static int subtitle_manual_action_handler(struct lws *wsi, vr_http_session *session,
                                          const vr_http_context *context, const char *path) {
    char task_id[37];
    char *response = NULL;
    vr_error error;
    vr_error_clear(&error);
    if (!task_uuid_from_path(path, "/actions/subtitle", task_id)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid UUID\"}");
    }
    int status = vr_subtitle_manual_action(context->database,
        context->config->storage_root, task_id, session->request_body,
        session->request_body_length, &response, &error);
    if (status != 200) {
        char detail[300];
        const char *prefix = status == 400 ? "invalid input: " :
                             status == 404 ? "resource not found: " :
                             status == 409 ? "conflict: " : "";
        const char *message = status == 500 ? "internal server error" :
                              status == 502 ? "upstream temporarily unavailable" : error.message;
        int detail_length = snprintf(detail, sizeof(detail), "%s%s", prefix, message);
        if (detail_length < 0 || (size_t)detail_length >= sizeof(detail))
            return queue_render_management_detail(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                                  "internal server error");
        return queue_render_management_detail(wsi, session, (unsigned int)status, detail);
    }
    int queued = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return queued;
}

static int subtitle_resume_action_handler(struct lws *wsi, vr_http_session *session,
                                          const vr_http_context *context, const char *path) {
    char task_id[37];
    char *response = NULL;
    vr_error error;
    vr_error_clear(&error);
    if (!task_uuid_from_path(path, "/actions/subtitle_resume", task_id)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid UUID\"}");
    }
    int status = vr_subtitle_resume_action(context->database,
        context->config->storage_root, task_id, &response, &error);
    if (status != 200) {
        char detail[300];
        const char *prefix = status == 400 ? "invalid input: " :
                             status == 404 ? "resource not found: " :
                             status == 409 ? "conflict: " : "";
        const char *message = status == 500 ? "internal server error" :
                              status == 502 ? "upstream temporarily unavailable" : error.message;
        int detail_length = snprintf(detail, sizeof(detail), "%s%s", prefix, message);
        if (detail_length < 0 || (size_t)detail_length >= sizeof(detail))
            return queue_render_management_detail(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                                  "internal server error");
        return queue_render_management_detail(wsi, session, (unsigned int)status, detail);
    }
    int queued = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return queued;
}

static int start_workdir_job_with_task(struct lws *,vr_http_session *,vr_http_context *,vr_http_fs_kind,const char *);

static int youtube_source_post_error(struct lws *wsi, vr_http_session *session,
                                     bool asynchronous, const vr_error *error) {
    unsigned int status = 500U;
    const char *prefix = "", *message = "internal server error";
    if (error->code == VR_ERROR_INVALID_ARGUMENT) {
        status = 400U;
        prefix = "invalid input: ";
        message = error->message;
    } else if (error->code == VR_ERROR_NOT_FOUND) {
        status = 404U;
        prefix = "resource not found: ";
        message = error->message;
    } else if (error->code == VR_ERROR_CONFLICT) {
        status = 409U;
        prefix = "conflict: ";
        message = error->message;
    } else if (error->code == VR_ERROR_UNAVAILABLE) {
        status = asynchronous ? 503U : 502U;
        message = asynchronous ? "scan worker temporarily unavailable" : "upstream temporarily unavailable";
    }
    char detail[sizeof(error->message) + 32U];
    (void)snprintf(detail, sizeof(detail), "%s%s", prefix, message);
    return queue_render_management_detail(wsi, session, status, detail);
}

static int youtube_sources_handler(struct lws *wsi, vr_http_session *session,
                                   vr_http_context *context,
                                   const char *handler) {
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    bool succeeded;
    bool asynchronous = strcmp(handler, "start_source_scan") == 0;
    bool ingestion = strcmp(handler, "ingest_single") == 0;
    bool patch=!strcmp(handler,"patch_source"),deletion=!strcmp(handler,"delete_source");
    unsigned int mutation_status=500U;bool plain_error=false;
    bool deduped = false;
    int result;
    /* Path extraction precedes Json extraction for the original PATCH.
     * Never let wildcard suffixes select a source by a shorter prefix. */
    if ((patch || deletion) && !vr_youtube_sources_mutation_path_valid(session->path))
        return queue_response_with_type(wsi,session,400U,"Invalid URL: invalid YouTube source ID",
            "text/plain; charset=utf-8",NULL,NULL);
    if (patch && !worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`",
            "text/plain; charset=utf-8",NULL,NULL);
    if (patch && session->request_body_length == 0U)
        return queue_response_with_type(wsi, session, 400U,
            "Failed to parse the request body as JSON: EOF while parsing a value at line 1 column 0",
            "text/plain; charset=utf-8", NULL, NULL);
    const bool post=strcmp(session->method,"POST")==0;
    if (post) {
        const unsigned int rejected=vr_youtube_post_preflight(handler,session->path,
            session->request_body,session->request_body_length,worker_json_content_type(wsi),
            lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,0)>0);
        if (rejected) {
            if (rejected==404U) return queue_response(wsi,session,404U,
                !strcmp(context->service_role,"orchestrator_api")?
                    "{\"detail\":\"youtube browser operation not found\"}":"{\"detail\":\"Not Found\"}");
            if (rejected==500U) return queue_response(wsi,session,500U,"{\"detail\":\"internal server error\"}");
            const char *detail=rejected==415U?"Expected request with `Content-Type: application/json`":
                rejected==413U?"Failed to buffer the request body":
                rejected==422U?"Failed to deserialize the JSON body into the target type":
                "Failed to parse the request body";
            return queue_response_with_type(wsi,session,rejected,detail,"text/plain; charset=utf-8",NULL,NULL);
        }
    }
    if (strcmp(handler, "list_sources") == 0) {
        succeeded = vr_youtube_sources_list_json(context->database, &response,
                                                  &response_length, &error);
    } else if (strcmp(handler, "create_source") == 0) {
        return start_workdir_job_with_task(wsi, session, context, VR_FS_YOUTUBE_SOURCE_CREATE, NULL);
    } else if (strcmp(handler, "patch_source") == 0) {
        succeeded = vr_youtube_sources_patch_json(
            context->database,session->path,session->request_body,
            session->request_body_length,&response,&response_length,&mutation_status,&plain_error,&error);
    } else if (strcmp(handler, "scan_source") == 0) {
        return start_workdir_job_with_task(wsi, session, context, VR_FS_YOUTUBE_SCAN_IDENTITY, NULL);
    } else if (strcmp(handler, "scan_source_by_row_id") == 0) {
        /* Preflight verified the path prefix, UUID and exact suffix. */
        const char *local = !strncmp(session->path, "/api/v1", 7U) ? session->path + 7U : session->path;
        char source_id[37];
        memcpy(source_id, local + sizeof("/youtube/sources/") - 1U, sizeof(source_id) - 1U);
        source_id[sizeof(source_id) - 1U] = '\0';
        return start_workdir_job_with_task(wsi, session, context, VR_FS_YOUTUBE_SCAN_ROW, source_id);
    } else if (asynchronous) {
        succeeded = vr_youtube_sources_scan_start_json(
            context->database, context->config, session->path,
            session->request_body, session->request_body_length,
            &response, &response_length, &error);
    } else if (ingestion) {
        succeeded = vr_youtube_ingest_json(
            context->database, session->request_body,
            session->request_body_length, &deduped,
            &response, &response_length, &error);
    } else {
        succeeded = vr_youtube_sources_delete_json(context->database, session->path,
                                                    &response, &response_length, &error);
    }
    if (!succeeded) {
        if (patch || deletion) {
            if (patch && plain_error) return queue_response_with_type(wsi,session,mutation_status,error.message,
                "text/plain; charset=utf-8",NULL,NULL);
            if (deletion) mutation_status=error.code==VR_ERROR_NOT_FOUND?404U:
                                         error.code==VR_ERROR_INVALID_ARGUMENT?400U:500U;
            char detail[384];
            const char *prefix=mutation_status==400U?"invalid input: ":mutation_status==404U?"resource not found: ":"";
            const char *message=mutation_status==500U?"internal server error":error.message;
            (void)snprintf(detail,sizeof(detail),"%s%s",prefix,message);
            return queue_render_management_detail(wsi,session,mutation_status,detail);
        }
        if (post) return youtube_source_post_error(wsi, session, asynchronous, &error);
        char body[384];
        unsigned int status = HTTP_STATUS_INTERNAL_SERVER_ERROR;
        const char *detail = "internal server error";
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            status = HTTP_STATUS_BAD_REQUEST;
            detail = error.message;
            (void)snprintf(body, sizeof(body), "{\"detail\":\"%s\"}", detail);
        } else if (error.code == VR_ERROR_NOT_FOUND) {
            status = HTTP_STATUS_NOT_FOUND;
            (void)snprintf(body, sizeof(body), "{\"detail\":\"source not found\"}");
        } else if (error.code == VR_ERROR_CONFLICT) {
            status = 409U;
            (void)snprintf(body, sizeof(body), "{\"detail\":\"%s\"}", error.message);
        } else if (error.code == VR_ERROR_UNAVAILABLE) {
            status = asynchronous ? 503U : 502U;
            (void)snprintf(body, sizeof(body), asynchronous
                           ? "{\"detail\":\"scan worker temporarily unavailable\"}"
                           : "{\"detail\":\"upstream temporarily unavailable\"}");
        } else {
            (void)snprintf(body, sizeof(body), "{\"detail\":\"%s\"}", detail);
        }
        return queue_response(wsi, session, status, body);
    }
    (void)response_length;
    result = queue_response(wsi, session,
                            asynchronous ? 202U
                                         : ingestion && !deduped ? 201U
                                                                 : HTTP_STATUS_OK,
                            response);
    free(response);
    return result;
}

static int put_remote_api_settings(struct lws *wsi, vr_http_session *session,
                                   const vr_http_context *context) {
    vr_json_document *document = NULL;
    const char *token = NULL;
    size_t token_length = 0U;
    bool token_changed = false;
    char *response = NULL;
    size_t response_length = 0U;
    vr_error error;
    int result;

    if (!vr_json_parse(session->request_body, session->request_body_length,
                       VR_HTTP_BODY_LIMIT, &document, &error)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid JSON body\"}");
    }
    if (!vr_json_root_is_object(document)) {
        vr_json_document_free(document);
        return queue_response(wsi, session, 422U,
                              "{\"detail\":\"request body must be an object\"}");
    }
    if (!vr_json_object_has_only_field(document, "token")) {
        vr_json_document_free(document);
        return queue_response(wsi, session, 422U,
                              "{\"detail\":\"request body contains an unknown field\"}");
    }
    if (vr_json_object_has(document, "token") &&
        !vr_json_object_is_null(document, "token")) {
        if (!vr_json_object_string(document, "token", &token, &token_length)) {
            vr_json_document_free(document);
            return queue_response(wsi, session, 422U,
                                  "{\"detail\":\"token must be a string or null\"}");
        }
        token_changed = true;
    }
    if (!vr_settings_remote_api_update_json(context->database, token_changed,
                                            token, token_length, &response,
                                            &response_length, &error)) {
        vr_json_document_free(document);
        if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid input: remote API token must contain 8–512 characters\"}");
        }
        if (error.code == VR_ERROR_CONFLICT) {
            return queue_response(wsi, session, 409U,
                                  "{\"detail\":\"remote API settings are not a JSON object\"}");
        }
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    vr_json_document_free(document);
    (void)response_length;
    result = queue_response(wsi, session, HTTP_STATUS_OK, response);
    free(response);
    return result;
}

static int queue_response_with_probe(struct lws *wsi, vr_http_session *session,
                                    unsigned int status, const char *json_body,
                                    const char *content_type,
                                    const char *set_cookie, const char *retry_after,const char *allow,
                                    const vr_db_pool_status *db_status) {
    static const unsigned char retry_header[] = "retry-after:";
    int written;
    unsigned char header_buffer[LWS_PRE + 512U];
    unsigned char *position = &header_buffer[LWS_PRE];
    unsigned char *end = &header_buffer[sizeof(header_buffer)];
    const size_t length = strlen(json_body);
    const size_t previous_response_length = session->response_length;

    if (length > VR_HTTP_RESPONSE_LIMIT) {
        status = HTTP_STATUS_INTERNAL_SERVER_ERROR;
        json_body = "{\"detail\":\"response exceeds configured limit\"}";
        content_type = "application/json";
    }
    session->response_length = strlen(json_body);
    vr_crypto_clear(session->response, previous_response_length);
    free(session->response);
    session->response = malloc(session->response_length + 1U);
    if (session->response == NULL) {
        session->response_length = 0U;
        return -1;
    }
    memcpy(session->response, json_body, session->response_length + 1U);
    session->response_offset = 0U;
    session->response_status = status;
    session->response_pending = true;

    if (lws_add_http_common_headers(wsi, status, content_type,
                                   (lws_filepos_t)session->response_length,
                                   &position, end) != 0) {
        session->response_pending = false;
        return -1;
    }
    if(session->dictionary_early_response||
       (session->egress_request&&!session->egress_body_complete)||
       (session->bili_json_request&&!session->bili_json_body_complete)||
       session->sau_delete_request||
       (session->dictionary_request&&!session->dictionary_body_complete)||
       (session->model_upload_request&&!session->model_upload_body_complete)||
       ((session->sau_login_request||session->sau_publish_request||session->sau_import_request)&&!session->sau_body_complete)||
       (session->desktop_grant_request&&!session->desktop_grant_body_complete)){
        session->dictionary_early_response=true;
        if(lws_add_http_header_by_token(wsi,WSI_TOKEN_CONNECTION,(const unsigned char*)"close",5,&position,end)!=0){
            session->response_pending=false;return -1;
        }
    }
    if (session->desktop_grant_request &&
        lws_add_http_header_by_name(wsi, (const unsigned char *)"cache-control:",
                                    (const unsigned char *)"private, no-store", 17,
                                    &position, end) != 0) {
        session->response_pending = false;
        return -1;
    }
    if (set_cookie != NULL &&
        lws_add_http_header_by_token(wsi, WSI_TOKEN_HTTP_SET_COOKIE,
                                     (const unsigned char *)set_cookie,
                                     (int)strlen(set_cookie), &position, end) != 0) {
        session->response_pending = false;
        return -1;
    }
    if (retry_after != NULL &&
        lws_add_http_header_by_name(wsi, retry_header,
                                    (const unsigned char *)retry_after,
                                    (int)strlen(retry_after), &position, end) != 0) {
        session->response_pending = false;
        return -1;
    }
    if (allow != NULL &&
        lws_add_http_header_by_name(wsi,(const unsigned char*)"allow:",
                                    (const unsigned char*)allow,(int)strlen(allow),&position,end)!=0) {
        session->response_pending=false;
        return -1;
    }
    if (db_status != NULL) {
        char available[32];
        (void)snprintf(available, sizeof(available), "%zu", db_status->available);
        if (lws_add_http_header_by_name(wsi, (const unsigned char *)"x-videoroll-db-available:",
                                        (const unsigned char *)available, (int)strlen(available),
                                        &position, end) != 0 ||
            lws_add_http_header_by_name(wsi, (const unsigned char *)"cache-control:",
                                        (const unsigned char *)"no-store", 8, &position, end) != 0) {
            session->response_pending = false;
            return -1;
        }
    }
    if (lws_finalize_write_http_header(wsi, &header_buffer[LWS_PRE], &position, end) != 0) {
        session->response_pending = false;
        return -1;
    }
    /* Axum HEAD runs the GET handler (including authentication) but sends
     * headers only. Keep Content-Length of that handler's representation. */
    if(!strcmp(session->method,"HEAD") || session->response_length == 0U){
        vr_crypto_clear(session->response,session->response_length);
        free(session->response);session->response=NULL;
        session->response_length=0U;session->response_offset=0U;session->response_pending=false;
        return session->dictionary_early_response || lws_http_transaction_completed(wsi) ? -1 : 0;
    }
    written = lws_callback_on_writable(wsi);
    return written < 0 ? -1 : 0;
}

static int queue_response_with_type_allow(struct lws *wsi, vr_http_session *session,
                                    unsigned int status, const char *json_body,
                                    const char *content_type,
                                    const char *set_cookie, const char *retry_after,const char *allow) {
    return queue_response_with_probe(wsi, session, status, json_body, content_type,
                                     set_cookie, retry_after, allow, NULL);
}

static int queue_response_with_type(struct lws *wsi,vr_http_session *session,
                                    unsigned int status,const char *json_body,
                                    const char *content_type,const char *set_cookie,const char *retry_after) {
    return queue_response_with_type_allow(wsi,session,status,json_body,content_type,set_cookie,retry_after,NULL);
}
static int queue_response_with_headers(struct lws *wsi, vr_http_session *session,
                                       unsigned int status, const char *json_body,
                                       const char *set_cookie, const char *retry_after) {
    return queue_response_with_type(wsi, session, status, json_body,
                                    "application/json", set_cookie, retry_after);
}

static int queue_response_with_set_cookie(struct lws *wsi, vr_http_session *session,
                                          unsigned int status, const char *json_body,
                                          const char *set_cookie) {
    return queue_response_with_headers(wsi, session, status, json_body, set_cookie, NULL);
}

static int queue_response(struct lws *wsi, vr_http_session *session,
                          unsigned int status, const char *json_body) {
    return queue_response_with_set_cookie(wsi, session, status, json_body, NULL);
}

static int queue_file_response_with_headers(struct lws *wsi,
                                            vr_http_session *session,
                                            unsigned int status, int descriptor,
                                            uint64_t start, uint64_t end,
                                            uint64_t file_size,
                                            const char *content_type,
                                            bool private_no_store) {
    static const unsigned char accept_ranges_header[] = "accept-ranges:";
    static const unsigned char content_range_header[] = "content-range:";
    static const unsigned char nosniff_header[] = "x-content-type-options:";
    static const unsigned char cache_control_header[] = "cache-control:";
    unsigned char header_buffer[LWS_PRE + 512U];
    unsigned char *position = &header_buffer[LWS_PRE];
    unsigned char *limit = &header_buffer[sizeof(header_buffer)];
    char content_range[96];
    int content_range_length;
    const uint64_t length = end - start + 1U;
    int written;

    if (descriptor < 0 || content_type == NULL || start > end || end >= file_size ||
        length > (uint64_t)INT64_MAX) {
        if (descriptor >= 0) (void)close(descriptor);
        return -1;
    }
    const bool head = !strcmp(session->method, "HEAD");
    vr_crypto_clear(session->response, session->response_length);
    free(session->response);
    session->response = NULL;
    session->response_length = 0U;
    session->response_offset = 0U;
    session->response_status = status;
    session->file_descriptor = descriptor;
    session->file_offset = start;
    session->file_remaining = length;
    session->streaming_file = true;
    session->response_pending = true;

    if (lws_add_http_common_headers(wsi, status, content_type,
                                    (lws_filepos_t)length, &position, limit) != 0 ||
        lws_add_http_header_by_name(wsi, accept_ranges_header,
                                    (const unsigned char *)"bytes", 5,
                                    &position, limit) != 0 ||
        lws_add_http_header_by_name(wsi, nosniff_header,
                                    (const unsigned char *)"nosniff", 7,
                                    &position, limit) != 0) {
        session->response_pending = false;
        session->streaming_file = false;
        session->file_descriptor = -1;
        (void)close(descriptor);
        return -1;
    }
    if (private_no_store &&
        lws_add_http_header_by_name(wsi, cache_control_header,
                                    (const unsigned char *)"private, no-store",
                                    sizeof("private, no-store") - 1U,
                                    &position, limit) != 0) {
        session->response_pending = false;
        session->streaming_file = false;
        session->file_descriptor = -1;
        (void)close(descriptor);
        return -1;
    }
    if (status == 206U) {
        content_range_length = snprintf(content_range, sizeof(content_range),
                                        "bytes %llu-%llu/%llu",
                                        (unsigned long long)start,
                                        (unsigned long long)end,
                                        (unsigned long long)file_size);
        if (content_range_length < 0 ||
            (size_t)content_range_length >= sizeof(content_range) ||
            lws_add_http_header_by_name(wsi, content_range_header,
                                        (const unsigned char *)content_range,
                                        content_range_length,
                                        &position, limit) != 0) {
            session->response_pending = false;
            session->streaming_file = false;
            session->file_descriptor = -1;
            (void)close(descriptor);
            return -1;
        }
    }
    if (lws_finalize_write_http_header(wsi, &header_buffer[LWS_PRE],
                                       &position, limit) != 0) {
        session->response_pending = false;
        session->streaming_file = false;
        session->file_descriptor = -1;
        (void)close(descriptor);
        return -1;
    }
    if (head) {
        reset_session(session); /* also closes the descriptor */
        return lws_http_transaction_completed(wsi) ? -1 : 0;
    }
    written = lws_callback_on_writable(wsi);
    if (written < 0) {
        session->response_pending = false;
        session->streaming_file = false;
        session->file_descriptor = -1;
        (void)close(descriptor);
        return -1;
    }
    return 0;
}

static int queue_file_response(struct lws *wsi, vr_http_session *session,
                               unsigned int status, int descriptor,
                               uint64_t start, uint64_t end, uint64_t file_size) {
    return queue_file_response_with_headers(wsi, session, status, descriptor,
                                            start, end, file_size,
                                            "application/octet-stream", false);
}

static int admin_auth_request(struct lws *wsi, vr_http_session *session,
                              const vr_http_context *context, bool setup) {
    static const char bootstrap_header[] = "x-videoroll-admin-bootstrap:";
    vr_json_document *document = NULL;
    vr_admin_auth_reply reply;
    vr_error error;
    const char *password = NULL;
    size_t password_length = 0U;
    char bootstrap_secret[VR_HTTP_HEADER_CAPACITY] = {0};
    char peer_ip[64];
    char forwarded_for[VR_HTTP_HEADER_CAPACITY];
    char source_ip[64];
    const bool have_forwarded = copy_header(wsi, WSI_TOKEN_X_FORWARDED_FOR, forwarded_for);
    const bool ambiguous_forwarded =
        lws_hdr_fragment_length(wsi, WSI_TOKEN_X_FORWARDED_FOR, 1) >= 0;
    const bool have_password =
        vr_json_parse(session->request_body, session->request_body_length,
                      VR_HTTP_BODY_LIMIT, &document, &error) &&
        vr_json_root_is_object(document) &&
        vr_json_object_string(document, "password", &password, &password_length);
    const char *peer = lws_get_peer_simple(wsi, peer_ip, sizeof(peer_ip));
    int response;

    if (!have_password) {
        vr_json_document_free(document);
        return queue_response(wsi, session, 422U,
                              "{\"detail\":\"request body must contain a string password\"}");
    }
    if (!have_forwarded) {
        vr_crypto_clear((void *)password, password_length);
        vr_json_document_free(document);
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    if (peer == NULL || peer[0] == '\0') {
        (void)snprintf(peer_ip, sizeof(peer_ip), "unknown");
    }
    if (!vr_trusted_proxy_source_ip(context->config, peer_ip, forwarded_for,
                                    ambiguous_forwarded, source_ip, sizeof(source_ip))) {
        vr_crypto_clear((void *)password, password_length);
        vr_json_document_free(document);
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    if (setup) {
        if (!copy_custom_header(wsi, bootstrap_header, bootstrap_secret)) {
            vr_crypto_clear((void *)password, password_length);
            vr_crypto_clear(bootstrap_secret, sizeof(bootstrap_secret));
            vr_json_document_free(document);
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        }
        {
            const bool setup_ok = vr_admin_setup(
                context->database, context->config, source_ip,
                bootstrap_secret, strlen(bootstrap_secret), password,
                password_length, &reply, &error);
            vr_crypto_clear((void *)password, password_length);
            vr_crypto_clear(bootstrap_secret, sizeof(bootstrap_secret));
            if (!setup_ok) {
                vr_json_document_free(document);
                return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                      "{\"detail\":\"internal server error\"}");
            }
        }
    } else {
        const bool login_ok = vr_admin_login(context->database, context->config, source_ip,
                                             password, password_length, &reply, &error);
        vr_crypto_clear((void *)password, password_length);
        if (!login_ok) {
            vr_json_document_free(document);
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        }
    }
    response = queue_response_with_headers(wsi, session, reply.status, reply.body,
                                           reply.set_cookie[0] == '\0' ? NULL : reply.set_cookie,
                                           reply.retry_after[0] == '\0' ? NULL : reply.retry_after);
    vr_json_document_free(document);
    return response;
}

static bool parse_range_number(const char *value, size_t length,
                               uint64_t *number) {
    uint64_t parsed = 0U;
    if (value == NULL || number == NULL || length == 0U) return false;
    for (size_t index = 0U; index < length; ++index) {
        const unsigned char digit = (unsigned char)value[index];
        if (digit < (unsigned char)'0' || digit > (unsigned char)'9') return false;
        const uint64_t numeric_digit = (uint64_t)(digit - (unsigned char)'0');
        if (parsed > (UINT64_MAX - numeric_digit) / 10U) return false;
        parsed = parsed * 10U + numeric_digit;
    }
    *number = parsed;
    return true;
}

static bool parse_worker_range(const char *requested, uint64_t size,
                               uint64_t *start, uint64_t *end) {
    const char *raw;
    const char *dash;
    size_t length;
    size_t left_length;
    size_t right_length;
    uint64_t parsed_start;
    uint64_t parsed_end;
    if (requested == NULL || start == NULL || end == NULL || size == 0U) return false;
    while (*requested != '\0' && isspace((unsigned char)*requested)) ++requested;
    length = strlen(requested);
    while (length > 0U && isspace((unsigned char)requested[length - 1U])) --length;
    if (length < sizeof("bytes=") - 1U ||
        memcmp(requested, "bytes=", sizeof("bytes=") - 1U) != 0) return false;
    raw = requested + sizeof("bytes=") - 1U;
    length -= sizeof("bytes=") - 1U;
    if (memchr(raw, ',', length) != NULL) return false;
    dash = memchr(raw, '-', length);
    if (dash == NULL) return false;
    left_length = (size_t)(dash - raw);
    right_length = length - left_length - 1U;
    if (left_length == 0U) {
        uint64_t suffix;
        if (!parse_range_number(dash + 1, right_length, &suffix) || suffix == 0U)
            return false;
        *start = suffix >= size ? 0U : size - suffix;
        *end = size - 1U;
        return true;
    }
    if (!parse_range_number(raw, left_length, &parsed_start) || parsed_start >= size)
        return false;
    if (right_length == 0U) {
        parsed_end = size - 1U;
    } else if (!parse_range_number(dash + 1, right_length, &parsed_end)) {
        return false;
    } else if (parsed_end >= size) {
        parsed_end = size - 1U;
    }
    if (parsed_end < parsed_start) return false;
    *start = parsed_start;
    *end = parsed_end;
    return true;
}

static const char *asset_content_type(const char *storage_key) {
    const char *extension = storage_key == NULL ? NULL : strrchr(storage_key, '.');
    if (extension == NULL || extension[1] == '\0') return "application/octet-stream";
    ++extension;
    if (strcasecmp(extension, "mp4") == 0 || strcasecmp(extension, "m4v") == 0)
        return "video/mp4";
    if (strcasecmp(extension, "webm") == 0) return "video/webm";
    if (strcasecmp(extension, "mkv") == 0) return "video/x-matroska";
    if (strcasecmp(extension, "mov") == 0) return "video/quicktime";
    if (strcasecmp(extension, "mp3") == 0) return "audio/mpeg";
    if (strcasecmp(extension, "wav") == 0) return "audio/wav";
    if (strcasecmp(extension, "m4a") == 0) return "audio/mp4";
    if (strcasecmp(extension, "flac") == 0) return "audio/flac";
    if (strcasecmp(extension, "srt") == 0) return "application/x-subrip";
    if (strcasecmp(extension, "ass") == 0) return "text/plain; charset=utf-8";
    if (strcasecmp(extension, "json") == 0) return "application/json";
    if (strcasecmp(extension, "png") == 0) return "image/png";
    if (strcasecmp(extension, "webp") == 0) return "image/webp";
    if (strcasecmp(extension, "jpg") == 0 || strcasecmp(extension, "jpeg") == 0)
        return "image/jpeg";
    return "application/octet-stream";
}

static int stream_task_asset(struct lws *wsi, vr_http_session *session,
                             const vr_http_context *context, const char *path,
                             const char *tail) {
    char task_id[37];
    char asset_id[37];
    char invalid_uuid[VR_HTTP_PATH_CAPACITY + 256U];
    char range[VR_HTTP_HEADER_CAPACITY];
    char *storage_key = NULL;
    uint64_t file_size = 0U;
    uint64_t start = 0U;
    uint64_t end = 0U;
    const char *content_type;
    vr_error error;
    const int range_length = lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_RANGE);
    int descriptor;

    if (!read_task_asset_uuids(path, tail, task_id, asset_id, invalid_uuid))
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                        invalid_uuid, "text/plain; charset=utf-8", NULL, NULL);
    descriptor = vr_task_asset_open(context->database, context->config->storage_root,
                                    task_id, asset_id, &storage_key, &file_size, &error);
    if (descriptor < 0) {
        char detail[320];
        unsigned int status;
        if (error.code == VR_ERROR_NOT_FOUND) {
            status = HTTP_STATUS_NOT_FOUND;
            (void)snprintf(detail, sizeof(detail), "resource not found: %s", error.message);
        } else if (error.code == VR_ERROR_INVALID_ARGUMENT) {
            status = HTTP_STATUS_BAD_REQUEST;
            (void)snprintf(detail, sizeof(detail), "invalid input: %s", error.message);
        } else {
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        }
        return queue_render_management_detail(wsi, session, status, detail);
    }
    content_type = asset_content_type(storage_key);
    free(storage_key);
    end = file_size - 1U;
    if (range_length > 0) {
        if (!copy_header(wsi, WSI_TOKEN_HTTP_RANGE, range)) {
            (void)close(descriptor);
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        }
        if (!parse_worker_range(range, file_size, &start, &end)) {
            (void)close(descriptor);
            return queue_render_management_detail(
                wsi, session, HTTP_STATUS_BAD_REQUEST,
                "invalid input: invalid or unsupported Range header");
        }
        return queue_file_response_with_headers(
            wsi, session, 206U, descriptor, start, end, file_size, content_type, true);
    }
    return queue_file_response_with_headers(
        wsi, session, HTTP_STATUS_OK, descriptor, start, end, file_size,
        content_type, true);
}

static bool worker_artifact_route_parts(const char *path, char execution_id[37],
                                       const char **role, size_t *role_length,
                                       char message[VR_HTTP_PATH_CAPACITY+256U]) {
    static const char prefix[] = "/render-workers/v1/executions/";
    static const char artifact_segment[] = "/artifacts/";
    const char *execution;
    const char *end;
    const char *role_start;
    char reason[128];
    size_t length;
    bool valid;
    /* Path<(Uuid,String)> validates decoded UTF-8 of every parameter before
     * Serde parses the UUID. LWS already decoded once: never decode again or
     * permit an additional separator in either parameter. */
    if (path == NULL || execution_id == NULL || role == NULL || role_length == NULL ||
        strncmp(path, prefix, sizeof(prefix) - 1U) != 0) goto bad_path;
    execution = path + sizeof(prefix) - 1U;
    end = strchr(execution, '/');
    if (!end || strncmp(end, artifact_segment, sizeof(artifact_segment)-1U)!=0)
        goto bad_path;
    role_start = end + sizeof(artifact_segment)-1U;
    if (role_start[0] == '\0' || strchr(role_start, '/') != NULL) goto bad_path;
    length = (size_t)(end-execution);
    valid = read_task_uuid(execution, length, execution_id, reason);
    if (!valid && strcmp(reason,"non-UTF8 input")==0) {
        (void)snprintf(message,VR_HTTP_PATH_CAPACITY+256U,"Invalid URL: Invalid UTF-8 in `id`");
        return false;
    }
    *role_length = strlen(role_start);
    for (int32_t i=0; i<(int32_t)*role_length;) {
        UChar32 cp;
        U8_NEXT((const uint8_t*)role_start,i,(int32_t)*role_length,cp);
        if (cp<0) {
            (void)snprintf(message,VR_HTTP_PATH_CAPACITY+256U,"Invalid URL: Invalid UTF-8 in `role`");
            return false;
        }
    }
    if (!valid) {
        (void)snprintf(message,VR_HTTP_PATH_CAPACITY+256U,
                       "Invalid URL: Cannot parse `id` with value `%.*s`: UUID parsing failed: %s",
                       (int)length,execution,reason);
        return false;
    }
    *role = role_start;
    return true;
bad_path:
    (void)snprintf(message,VR_HTTP_PATH_CAPACITY+256U,"Invalid URL: invalid render artifact path");
    return false;
}

static bool worker_output_route_execution_id(const char *path,
                                             char execution_id[37]) {
    static const char prefix[] = "/render-workers/v1/executions/";
    static const char output_suffix[] = "/output";
    const char *execution;
    if (path == NULL || execution_id == NULL ||
        strncmp(path, prefix, sizeof(prefix) - 1U) != 0) return false;
    execution = path + sizeof(prefix) - 1U;
    if (strlen(execution) != 36U + sizeof(output_suffix) - 1U ||
        execution[36] != '/' ||
        memcmp(execution + 36U, output_suffix, sizeof(output_suffix) - 1U) != 0)
        return false;
    memcpy(execution_id, execution, 36U);
    execution_id[36] = '\0';
    return valid_uuid_text(execution_id);
}

static int download_worker_artifact(struct lws *wsi, vr_http_session *session,
                                    const vr_http_context *context,
                                    const char *path) {
    char execution_id[37];
    char authorization[VR_HTTP_HEADER_CAPACITY];
    char range[VR_HTTP_HEADER_CAPACITY];
    const char *role = NULL;
    size_t role_length = 0U;
    const char *detail = NULL;
    uint64_t file_size = 0U;
    uint64_t start = 0U;
    uint64_t end = 0U;
    int descriptor = -1;
    int status;
    bool partial = false;
    const bool have_range = lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_RANGE) > 0;

    char invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
    if (!worker_artifact_route_parts(path, execution_id, &role, &role_length, invalid_uuid)) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                        invalid_uuid, "text/plain; charset=utf-8", NULL, NULL);
    }
    if (!worker_copy_authorization(wsi,authorization)) {
        return queue_response(wsi,session,HTTP_STATUS_UNAUTHORIZED,
                              "{\"detail\":\"not authorized\"}");
    }
    status = vr_worker_artifact_open(context->database,
                                     context->config->storage_root,
                                     authorization, execution_id, role, role_length,
                                     &descriptor, &file_size, &detail);
    vr_crypto_clear(authorization, sizeof(authorization));
    if (status != 200) {
        return queue_render_management_detail(wsi, session, (unsigned int)status,
                                              detail == NULL ? "internal server error" : detail);
    }
    if (have_range) {
        if (!copy_header(wsi, WSI_TOKEN_HTTP_RANGE, range)) {
            (void)close(descriptor);
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        }
        if (!parse_worker_range(range, file_size, &start, &end)) {
            (void)close(descriptor);
            return queue_render_management_detail(
                wsi, session, HTTP_STATUS_BAD_REQUEST,
                "invalid input: invalid Range header");
        }
        partial = true;
    } else {
        end = file_size - 1U;
    }
    return queue_file_response(wsi, session, partial ? 206U : HTTP_STATUS_OK,
                               descriptor, start, end, file_size);
}

/* libwebsockets stores each decoded query argument in its own fragment.
 * Match the whole key (including bare keys), not a prefix. Axum/Serde's
 * Query<OutputProbe> rejects duplicate fence_token fields before auth. */
static int worker_output_fence_count(struct lws *wsi) {
    static const char key[] = "fence_token";
    char fragment[VR_HTTP_HEADER_CAPACITY];
    int count = 0;
    for (int index = 0;; ++index) {
        const int length = lws_hdr_copy_fragment(wsi, fragment, (int)sizeof(fragment),
                                                 WSI_TOKEN_HTTP_URI_ARGS, index);
        if (length < 0) {
            if (lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, index) > 0)
                count = -1; /* Do not process a possibly ambiguous oversized query. */
            break;
        }
        const size_t key_length = sizeof(key) - 1U;
        if ((size_t)length >= key_length &&
            memcmp(fragment, key, key_length) == 0 &&
            ((size_t)length == key_length || fragment[key_length] == '=')) {
            if (++count == 2) break;
        }
    }
    vr_crypto_clear(fragment, sizeof(fragment));
    return count;
}

static int probe_worker_output(struct lws *wsi, vr_http_session *session,
                               const vr_http_context *context, const char *path) {
    char execution_id[37];
    char authorization[VR_HTTP_HEADER_CAPACITY];
    char fence_token[VR_HTTP_HEADER_CAPACITY] = {0};
    char detail[256];
    char *response = NULL;
    size_t response_length = 0U;
    const int fence_length = lws_get_urlarg_by_name_safe(
        wsi, "fence_token", fence_token, (int)sizeof(fence_token));
    int status;
    int queued;

    if (!worker_output_route_execution_id(path, execution_id)) {
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid UUID\"}");
    }
    const int fence_count = worker_output_fence_count(wsi);
    if (fence_count == 0 || fence_count > 1) {
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST,
            fence_count == 0
                ? "Failed to deserialize query string: missing field `fence_token`"
                : "Failed to deserialize query string: duplicate field `fence_token`",
            "text/plain; charset=utf-8", NULL, NULL);
    }
    if (fence_count < 0 || fence_length < 0 ||
        (size_t)fence_length >= sizeof(fence_token) - 1U ||
        memchr(fence_token, '\0', (size_t)fence_length) != NULL) {
        return queue_render_management_detail(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                              "invalid render worker request");
    }
    if (!worker_copy_authorization(wsi,authorization)) {
        return queue_response(wsi,session,HTTP_STATUS_UNAUTHORIZED,
                              "{\"detail\":\"not authorized\"}");
    }
    status = vr_worker_output_probe(context->database, authorization, execution_id,
                                    fence_token, &response, &response_length,
                                    detail, sizeof(detail));
    vr_crypto_clear(authorization, sizeof(authorization));
    if (status != 200) {
        return queue_render_management_detail(wsi, session, (unsigned int)status,
                                              detail[0] == '\0'
                                                  ? "internal server error" : detail);
    }
    (void)response_length;
    queued = queue_response(wsi, session, HTTP_STATUS_OK, response);
    vr_crypto_clear(response, strlen(response));
    free(response);
    return queued;
}

/* Only the event loop admits requests and starts threads. Resource failures
 * must surface here, never when transferring ownership after the final byte. */
static bool reserve_upload(vr_http_session *session, vr_upload_pool *pool,
                           vr_http_fs_kind kind) {
    if (atomic_load(&pool->admitted) >= VR_UPLOAD_ADMISSION_LIMIT) return false;
    while (pool->nthreads < VR_UPLOAD_FINISH_THREADS) {
        if (pthread_create(&pool->threads[pool->nthreads], NULL, upload_pool_run, pool)) break;
        ++pool->nthreads;
    }
    if (!pool->nthreads) return false;
    vr_http_workdir_job *job = calloc(1U, sizeof(*job));
    if (!job) return false;
    atomic_init(&job->references, 1U);
    atomic_init(&job->cancelled, false);
    atomic_init(&job->done, false);
    job->upload_pool = pool;
    job->kind = kind;
    session->upload_reservation = job;
    atomic_fetch_add(&pool->admitted, 1U);
    return true;
}

static int reject_upload(struct lws *wsi, vr_http_session *session) {
    session->dictionary_early_response = true; /* close with unread body */
    return queue_response(wsi, session, 503U, "{\"detail\":\"upload service busy\"}");
}

static int enqueue_upload(struct lws *wsi, vr_http_session *session) {
    vr_http_workdir_job *job = session->upload_reservation;
    vr_upload_pool *pool = job->upload_pool;
    job->worker_upload = session->worker_upload;
    job->task_upload = session->task_upload;
    session->worker_upload = NULL;
    session->task_upload = NULL;
    session->upload_reservation = NULL;
    session->workdir_job = job;
    atomic_fetch_add(&job->references, 1U);
    pthread_mutex_lock(&pool->lock);
    if (pool->tail) pool->tail->upload_next = job;
    else pool->head = job;
    pool->tail = job;
    pthread_cond_signal(&pool->ready);
    pthread_mutex_unlock(&pool->lock);
    lws_set_timeout(wsi, PENDING_TIMEOUT_USER_OK, 120);
    lws_set_timer_usecs(wsi, VR_WORKDIR_POLL_USECS);
    return 0;
}

static int finish_worker_output_upload(struct lws *wsi, vr_http_session *session) {
    if (session->worker_upload_error == 0U && session->worker_upload != NULL) {
        return enqueue_upload(wsi, session);
    }
    const char *detail = session->worker_upload_detail;
    const unsigned int status = session->worker_upload_error;
    return queue_render_management_detail(
        wsi, session, status == 0U ? HTTP_STATUS_BAD_REQUEST : status,
        detail == NULL ? "invalid render worker request" : detail);
}

static int start_worker_output_upload(struct lws *wsi, vr_http_session *session,
                                      const vr_http_context *context,
                                      const char *path) {
    char execution_id[37];
    char authorization[VR_HTTP_HEADER_CAPACITY];
    char content_type[VR_HTTP_HEADER_CAPACITY];
    const char *detail = NULL;
    int status;
    char message[VR_HTTP_PATH_CAPACITY + 256U];
    if (!read_uuid_from_path(path, "/render-workers/v1/executions/", "id", "/output", execution_id, message)) {
        /* Reject before upload setup; never reinterpret unread multipart bytes. */
        session->dictionary_early_response = true;
        return queue_response_with_type(wsi, session, 400U, message,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    if (!worker_copy_authorization(wsi,authorization)) {
        return queue_response(wsi,session,HTTP_STATUS_UNAUTHORIZED,
                              "{\"detail\":\"not authorized\"}");
    }
    if (!copy_header(wsi, WSI_TOKEN_HTTP_CONTENT_TYPE, content_type)) {
        vr_crypto_clear(authorization, sizeof(authorization));
        return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                              "{\"detail\":\"internal server error\"}");
    }
    status = vr_worker_output_upload_begin(
        context->database, context->config->storage_root,
        context->config->ffprobe_binary, authorization, execution_id,
        content_type[0] == '\0' ? NULL : content_type,
        &session->worker_upload, &detail);
    vr_crypto_clear(authorization, sizeof(authorization));
    const int content_length = lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_CONTENT_LENGTH);
    const int transfer_encoding = lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_TRANSFER_ENCODING);
    if (status != 200) {
        if (content_length > 0 || transfer_encoding > 0) {
            session->worker_upload_request = true;
            session->worker_upload_error = (unsigned int)status;
            session->worker_upload_detail = detail;
            session->wait_for_body = true;
            return 0;
        }
        return queue_render_management_detail(
            wsi, session, (unsigned int)status,
            detail == NULL ? "internal server error" : detail);
    }
    if (!reserve_upload(session, context->uploads, VR_FS_WORKER_OUTPUT_UPLOAD_FINISH))
        return reject_upload(wsi, session);
    session->worker_upload_request = true;
    session->worker_upload_error = 0U;
    session->worker_upload_detail = NULL;
    session->wait_for_body = content_length > 0 || transfer_encoding > 0;
    if (session->wait_for_body) return 0;
    return finish_worker_output_upload(wsi, session);
}

static int finish_task_upload(struct lws *wsi, vr_http_session *session) {
    if (session->task_upload_error == 0U && session->task_upload != NULL) {
        return enqueue_upload(wsi, session);
    }
    const char *detail = session->task_upload_detail;
    const unsigned int status = session->task_upload_error;
    return queue_render_management_detail(wsi, session,
        status == 0U ? HTTP_STATUS_INTERNAL_SERVER_ERROR : status,
        detail == NULL ? "internal server error" : detail);
}

/* An invalid/missing credential has no auth error. A lookup failure means
 * the credential could not be checked; do not expose PostgreSQL diagnostics. */
static unsigned int request_auth_status(const vr_http_context *context, bool headers_ok,
                                        const char *authorization, const char *internal_token,
                                        const char *cookie) {
    vr_error error = {0};
    if (headers_ok && vr_auth_request_authorized(context->database, context->config,
                                                 authorization, internal_token, cookie, &error))
        return HTTP_STATUS_OK;
    return error.code == VR_ERROR_NONE ? HTTP_STATUS_UNAUTHORIZED : 503U;
}

static int start_task_upload(struct lws *wsi, vr_http_session *session,
                             const vr_http_context *context, const char *path,
                             const char *handler) {
    char task_id[37];
    char authorization[VR_HTTP_HEADER_CAPACITY];
    char internal_token[VR_HTTP_HEADER_CAPACITY];
    char cookie[VR_HTTP_HEADER_CAPACITY];
    char content_type[VR_HTTP_HEADER_CAPACITY];
    const bool cover = strcmp(handler, "upload_task_cover") == 0;
    const char *tail = cover ? "/upload/cover" : "/upload/video";
    const char *kind = cover ? "cover" : "video";
    const char *detail = NULL;
    unsigned int status = 0U;
    int content_length;
    int transfer_encoding;
    const bool headers_ok = copy_header(wsi, WSI_TOKEN_HTTP_AUTHORIZATION, authorization) &&
                            copy_internal_token_header(wsi, internal_token) &&
                            copy_header(wsi, WSI_TOKEN_HTTP_COOKIE, cookie);
    const bool content_type_ok =
        copy_header(wsi, WSI_TOKEN_HTTP_CONTENT_TYPE, content_type);
    if (!task_uuid_from_path(path, tail, task_id)) {
        status = HTTP_STATUS_BAD_REQUEST;
        detail = "invalid UUID";
    } else if ((status = request_auth_status(context, headers_ok, authorization,
                                             internal_token, cookie)) != HTTP_STATUS_OK) {
        detail = status == 503U ? "authentication temporarily unavailable" : "not authorized";
    } else if (!content_type_ok) {
        status = HTTP_STATUS_BAD_REQUEST;
        detail = "invalid Content-Type header";
    } else {
        const int begin = vr_task_upload_begin(context->database,
            context->config->storage_root, context->config->ffmpeg_binary,
            context->config->ffprobe_binary, task_id, kind,
            content_type[0] == '\0' ? NULL : content_type,
            &session->task_upload, &detail);
        status = begin == HTTP_STATUS_OK ? 0U : (unsigned int)begin;
    }
    vr_crypto_clear(authorization, sizeof(authorization));
    vr_crypto_clear(internal_token, sizeof(internal_token));
    vr_crypto_clear(cookie, sizeof(cookie));
    content_length = lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_CONTENT_LENGTH);
    transfer_encoding = lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_TRANSFER_ENCODING);
    if (!status && !reserve_upload(session, context->uploads, VR_FS_TASK_UPLOAD_FINISH))
        return reject_upload(wsi, session);
    session->task_upload_request = true;
    session->task_upload_error = status;
    session->task_upload_detail = detail;
    session->wait_for_body = content_length > 0 || transfer_encoding > 0;
    if (session->wait_for_body) return 0;
    return finish_task_upload(wsi, session);
}

/* These two retired routes still run Axum's Path<(Uuid, Uuid)> extractor.
 * Match its accepted UUID spellings and rejection text without parsing
 * into bytes or consulting task/job state. Restricted to retirement. */
static bool retired_uuid_valid(const char *value, size_t length,
                               char reason[128]) {
    static const size_t expected[] = {8U, 4U, 4U, 4U, 12U};
    const char *inner = value;
    size_t width = length;
    size_t error_offset = 0U;
    size_t groups[5] = {0};
    size_t group = 0U;
    bool hyphenated = length == 36U;
    if (length > 45U || length == 0U) {
        (void)snprintf(reason, 128U, "invalid length: found %zu", length);
        return false;
    }
    if (length >= 2U && value[0] == '{' && value[length - 1U] == '}') {
        inner = value + 1U;
        width = length - 2U;
        hyphenated = true;
        error_offset = length == 38U ? 0U : 1U;
    } else if (length >= 9U && strncasecmp(value, "urn:uuid:", 9U) == 0) {
        inner = value + 9U;
        width = length - 9U;
        hyphenated = true;
        error_offset = length == 45U ? 0U : 9U;
    }
    for (size_t i = 0U; i < width; ++i) {
        const unsigned char ch = (unsigned char)inner[i];
        if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
            (ch >= 'A' && ch <= 'F')) {
            if (group < 5U) ++groups[group];
        } else if (ch == '-') {
            hyphenated = true;
            ++group;
        } else {
            size_t character_width = 1U;
            if (ch >= 0xc2U && ch <= 0xf4U) {
                character_width = ch < 0xe0U ? 2U : ch < 0xf0U ? 3U : 4U;
                if (character_width > width - i) character_width = 1U;
                for (size_t j = 1U; j < character_width; ++j) {
                    if (((unsigned char)inner[i + j] & 0xc0U) != 0x80U) {
                        character_width = 1U;
                        break;
                    }
                }
            }
            (void)snprintf(reason, 128U, "invalid character: found `%.*s` at %zu",
                           (int)character_width, inner + i, i + error_offset);
            return false;
        }
    }
    if (!hyphenated) {
        if (width == 32U) return true;
        (void)snprintf(reason, 128U, "invalid length: found %zu", length);
        return false;
    }
    if (group != 4U) {
        (void)snprintf(reason, 128U, "invalid group count: expected 5, found %zu", group + 1U);
        return false;
    }
    for (size_t i = 0U; i < 5U; ++i) {
        if (groups[i] != expected[i]) {
            (void)snprintf(reason, 128U,
                           "invalid group length in group %zu: expected %zu, found %zu",
                           i, expected[i], groups[i]);
            return false;
        }
    }
    return true;
}

static int retired_dubbing_workflow(struct lws *wsi, vr_http_session *session,
                                    const char *path) {
    static const char prefix[] = "/tasks/";
    static const char middle[] = "/dubbing_jobs/";
    const char *task;
    const char *job;
    const char *end;
    char reason[128];
    char body[VR_HTTP_PATH_CAPACITY + 256U];
    if (strncmp(path, prefix, sizeof(prefix) - 1U) != 0)
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST, "{\"detail\":\"invalid UUID\"}");
    task = path + sizeof(prefix) - 1U;
    job = strstr(task, middle);
    if (job == NULL)
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST, "{\"detail\":\"invalid UUID\"}");
    const size_t task_length = (size_t)(job - task);
    job += sizeof(middle) - 1U;
    end = strchr(job, '/');
    if (end == NULL)
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST, "{\"detail\":\"invalid UUID\"}");
    const size_t job_length = (size_t)(end - job);
    const char *field = NULL;
    const char *value = NULL;
    size_t length = 0U;
    if (!retired_uuid_valid(task, task_length, reason)) {
        field = "task_id"; value = task; length = task_length;
    } else if (!retired_uuid_valid(job, job_length, reason)) {
        field = "job_id"; value = job; length = job_length;
    }
    if (field != NULL) {
        (void)snprintf(body, sizeof(body),
                       "Invalid URL: Cannot parse `%s` with value `%.*s`: UUID parsing failed: %s",
                       field, (int)length, value, reason);
        return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST, body,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    return queue_response(wsi, session, 410U,
        "{\"detail\":\"Legacy previews and sentence rewriting have been removed. Create a new native YouDub job.\"}");
}

/* Shared deferred GET lifecycle; operation-specific quotas prevent one
 * slow SAU origin starving workdir reports (or the reverse). */
static int sau_native_reply(struct lws *wsi,vr_http_session *session,unsigned int status,
                            const char *body,const char *type) {
    return queue_response_with_type(wsi,session,status,body,type,NULL,NULL);
}

static int start_deferred_job_impl(struct lws *wsi, vr_http_session *session,
                          vr_http_context *context, bool social_accounts,
                          const char *platform, const char *session_id,
                          bool dubbing_status, bool dubbing_summary,
                          bool discovery, bool discovery_refresh, bool social_health, bool native_sau_list, vr_http_fs_kind kind,
                          const char *task_id,const char *job_id) {
    atomic_uint *counter = kind == VR_FS_YOUTUBE_DOWNLOAD ? &context->download_inflight
        : kind == VR_FS_BILI_DIRECT ? &context->bili_publish_inflight
        : task_publish_kind(kind) ? &context->task_publish_inflight
        : storage_settings_kind(kind) ? &context->storage_settings_inflight
        : youtube_source_io_kind(kind) ? &context->source_io_inflight
        : model_download_kind(kind) ? &context->model_download_inflight
        : social_accounts ? &context->social_accounts_inflight
        : dubbing_status ? &context->dubbing_status_inflight
        : discovery ? &context->discovery_inflight : kind==VR_FS_SYSTEM_RESOURCES ? &context->resource_inflight :
          kind==VR_FS_SYSTEM_OVERVIEW ? &context->overview_inflight : &context->workdir_inflight;
    const unsigned int limit = kind == VR_FS_EGRESS_FETCH ? 40U
        : kind == VR_FS_YOUTUBE_DOWNLOAD ? VR_MANUAL_DOWNLOAD_INFLIGHT_LIMIT
        : storage_settings_kind(kind) ? 2U
        : youtube_source_io_kind(kind) ? VR_YOUTUBE_SOURCE_IO_INFLIGHT_LIMIT
        : (kind == VR_FS_BILI_DIRECT || task_publish_kind(kind)) ? 2U
        : model_download_kind(kind) ? 2U
        : social_accounts ? VR_SOCIAL_ACCOUNTS_INFLIGHT_LIMIT
        : dubbing_status ? 2U : discovery ? 1U : (kind==VR_FS_SYSTEM_RESOURCES||kind==VR_FS_SYSTEM_OVERVIEW) ? 4U : VR_WORKDIR_INFLIGHT_LIMIT;
    size_t download_slot=VR_MANUAL_DOWNLOAD_INFLIGHT_LIMIT;
    if (kind==VR_FS_YOUTUBE_DOWNLOAD) {
        for (size_t i=0; i<VR_MANUAL_DOWNLOAD_INFLIGHT_LIMIT; ++i) {
            if (!atomic_load(&context->download_active[i])) download_slot=i;
            else if (strcasecmp(context->download_tasks[i],task_id)==0)
                return queue_response(wsi,session,409U,
                    "{\"detail\":{\"code\":\"YOUTUBE_DOWNLOAD_IN_PROGRESS\","
                    "\"message\":\"youtube download is already in progress\"}}");
        }
    }
    if (atomic_fetch_add(counter, 1U) >= limit ||
        (kind==VR_FS_YOUTUBE_DOWNLOAD && download_slot==VR_MANUAL_DOWNLOAD_INFLIGHT_LIMIT)) {
        atomic_fetch_sub(counter, 1U);
        const char *body=social_accounts ? "{\"detail\":\"social account service busy\"}"
            : dubbing_status ? "{\"detail\":\"dubbing status service busy\"}"
            : discovery ? "{\"detail\":\"bilibili discovery busy\"}"
            : kind==VR_FS_YOUTUBE_DOWNLOAD ? "{\"detail\":\"YouTube download service busy\"}"
            : youtube_source_io_kind(kind) ? "{\"detail\":\"YouTube source service busy\"}"
            : kind==VR_FS_BILI_DIRECT ? "{\"detail\":\"bilibili publish service busy\"}"
            : task_publish_kind(kind) ? "{\"detail\":\"task publishing or review service busy\"}"
            : model_download_kind(kind) ? "{\"detail\":\"model download service busy\"}"
            : kind==VR_FS_SYSTEM_RESOURCES ? "{\"detail\":\"resource sampling busy\"}"
            : kind==VR_FS_SYSTEM_OVERVIEW ? "{\"detail\":\"system overview busy\"}"
            : storage_settings_kind(kind) ? "{\"detail\":\"storage settings busy\"}"
            : kind==VR_FS_EGRESS_FETCH ? "{\"detail\":\"egress fetch service busy\"}"
                        : "{\"detail\":\"workdir scanner busy\"}";
        return native_sau_list?sau_native_reply(wsi,session,503U,body,"application/json"):
            queue_response(wsi,session,503U,body);
    }
    vr_http_workdir_job *job = calloc(1U, sizeof(*job));
    if (job == NULL) {
        atomic_fetch_sub(counter, 1U);
        const char *body="{\"detail\":\"internal server error\"}";
        return native_sau_list?sau_native_reply(wsi,session,500U,body,"application/json"):
            queue_response(wsi,session,500U,body);
    }
    atomic_init(&job->references, 2U);
    atomic_init(&job->cancelled, false);
    atomic_init(&job->done, false);
    job->context = context;
    job->social_accounts = social_accounts;
    job->kind = kind;
    if (kind == VR_FS_STORAGE_SETTINGS_GET) {
        job->storage_include_capabilities = session->storage_include_capabilities;
    } else if (kind == VR_FS_STORAGE_SETTINGS_PUT) {
        job->storage_ttl_changed = session->storage_ttl_changed;
        job->storage_ttl_days = session->storage_ttl_days;
    }
    if(kind==VR_FS_MODEL_REMOVE_WHISPER||kind==VR_FS_MODEL_REMOVE_EMBEDDING){
        const char *prefix=kind==VR_FS_MODEL_REMOVE_EMBEDDING?"/subtitle/embedding/models/":"/subtitle/models/";
        const char *path=!strcmp(context->service_role,"subtitle_service")?session->path:contract_path(session->path);
        if(path&&!strncmp(path,prefix,strlen(prefix)))
            (void)snprintf(job->model_name,sizeof(job->model_name),"%s",path+strlen(prefix));
    }
    if (task_id != NULL) memcpy(job->task_id, task_id, sizeof(job->task_id));
    if (kind==VR_FS_YOUTUBE_DOWNLOAD) {
        job->download_slot=download_slot;
        memcpy(context->download_tasks[download_slot],task_id,sizeof(job->task_id));
        atomic_store(&context->download_active[download_slot],true);
    }
    job->social_health = social_health;
    job->native_sau_list = native_sau_list;
    job->dubbing_status = dubbing_status;
    job->dubbing_summary = dubbing_summary;
    job->discovery = discovery;
    job->discovery_refresh = discovery_refresh;
    if(kind==VR_FS_REMOTE_MODELS && platform) {
        size_t n=strlen(platform);
        if(n<sizeof(job->provider_id))memcpy(job->provider_id,platform,n+1U);
    } else job->platform = platform;
    if(kind==VR_FS_BILI_JOB_READ||kind==VR_FS_BILI_ACCOUNT_DISABLE){
        if(!job_id){free(job);atomic_fetch_sub(counter,1U);return queue_response(wsi,session,500U,"{\"detail\":\"internal server error\"}");}
        memcpy(job->job_id,job_id,sizeof(job->job_id));
    }
    if (kind==VR_FS_DUB_RETRY || kind==VR_FS_DUB_CREATE || kind==VR_FS_MANUAL_PUBLISH || kind==VR_FS_P2_APPEND || kind==VR_FS_P2_READ || kind==VR_FS_PUBLISH_ALL || kind==VR_FS_REVIEW_RUN || kind==VR_FS_SOCIAL_JOBS_READ || publish_receipt_kind(kind)) {
        if (!task_id || ((kind==VR_FS_DUB_RETRY||kind==VR_FS_P2_APPEND||kind==VR_FS_P2_READ||publish_receipt_kind(kind)) && !job_id)) {
            free(job);atomic_fetch_sub(counter,1U);
            return queue_response(wsi,session,500U,"{\"detail\":\"internal server error\"}");
        }
        if (job_id) memcpy(job->job_id,job_id,sizeof(job->job_id));
        if ((kind==VR_FS_DUB_CREATE||kind==VR_FS_MANUAL_PUBLISH||kind==VR_FS_P2_APPEND||kind==VR_FS_PUBLISH_ALL||kind==VR_FS_REVIEW_RUN||publish_receipt_kind(kind)) && session->request_body_length) {
            job->request_body=malloc(session->request_body_length+1U);
            if (!job->request_body) {
                free(job);atomic_fetch_sub(counter,1U);
                return queue_response(wsi,session,500U,"{\"detail\":\"internal server error\"}");
            }
            memcpy(job->request_body,session->request_body,session->request_body_length);
            job->request_length=session->request_body_length;
            job->request_body[job->request_length]='\0';
        }
    }
    if (session_id != NULL) {
        memcpy(job->session_id, session_id, sizeof(job->session_id));
        job->cancel_session = strcmp(session->method, "DELETE") == 0;
    }
    const bool take_body = kind==VR_FS_BILI_DIRECT||kind==VR_FS_BILI_ACCOUNT_SAVE||kind==VR_FS_EGRESS_FETCH||kind==VR_FS_SUBTITLE_CONTEXT_WRITE||kind==VR_FS_DICTIONARY_IMPORT||kind==VR_FS_EMBEDDING_MODELS_LIST||kind==VR_FS_KNOWLEDGE_VALIDATE||kind==VR_FS_DICTIONARY_PROMOTE_VALIDATE||kind==VR_FS_KNOWLEDGE_IMPORT_VALIDATE||asr_test_kind(kind)||kind==VR_FS_EMBEDDING_TEST||kind==VR_FS_MODEL_PROXY_TEST||model_download_kind(kind)||kind==VR_FS_KNOWLEDGE_REBUILD_VALIDATE||kind==VR_FS_DUB_ENGINE_CONTROL||dubbing_setting_kind(kind)||kind==VR_FS_SAU_LOGIN_START||kind==VR_FS_SAU_PUBLISH||kind==VR_FS_SAU_ACCOUNT_IMPORT||youtube_source_io_kind(kind);
    if (take_body) {
        job->request_body=session->request_body;job->request_length=session->request_body_length;
        if(kind==VR_FS_DICTIONARY_IMPORT||kind==VR_FS_KNOWLEDGE_IMPORT_VALIDATE||kind==VR_FS_SAU_ACCOUNT_IMPORT)memcpy(job->dictionary_boundary,session->dictionary_boundary,sizeof(job->dictionary_boundary));
    }
    vr_exec_class lane = VR_EXEC_FILE;
    if (kind == VR_FS_YOUTUBE_DOWNLOAD || model_download_kind(kind) || kind == VR_FS_DUB_ENGINE_CONTROL)
        lane = VR_EXEC_EXTERNAL;
    else if (job->social_accounts || job->discovery || youtube_source_io_kind(kind) ||
             kind == VR_FS_EGRESS_FETCH || kind == VR_FS_BILI_DIRECT || asr_test_kind(kind) ||
             kind == VR_FS_EMBEDDING_TEST || kind == VR_FS_MODEL_PROXY_TEST || kind == VR_FS_REMOTE_MODELS)
        lane = VR_EXEC_NETWORK;
    else if (storage_settings_kind(kind) || job->dubbing_status || task_publish_kind(kind))
        lane = VR_EXEC_DB;
    int rc = !vr_executor_submit(context->executor, lane, workdir_job_run, job, NULL);
    if (rc != 0) {
        /* Context PUT/dictionary import/embedding list/knowledge/promote/knowledge import body still belongs to session when no worker
         * starts; dictionary reservation is also still session-owned. Manual
         * dubbing/publish/P2 own a copy instead, which the job must release. */
        if (take_body) {
            job->request_body=NULL;job->request_length=0U;
        }
        if (kind==VR_FS_YOUTUBE_DOWNLOAD) atomic_store(&context->download_active[download_slot],false);
        workdir_job_unref(job);workdir_job_unref(job); /* no thread was started */
        atomic_fetch_sub(counter, 1U);
        const char *body="{\"detail\":\"internal server error\"}";
        return native_sau_list?sau_native_reply(wsi,session,500U,body,"application/json"):
            queue_response(wsi,session,500U,body);
    }
    if (take_body) {
        session->request_body=NULL;session->request_body_length=0U;
        if(kind==VR_FS_DICTIONARY_IMPORT||kind==VR_FS_KNOWLEDGE_IMPORT_VALIDATE)session->dictionary_busy_owner=NULL;
    }
    session->workdir_job = job;
    /* Keep the HTTP transaction alive through the bounded scanner, pool
     * acquisition and SQL deadlines. Never remove the connection timeout. */
    int timeout=kind==VR_FS_EGRESS_FETCH?65:model_download_kind(kind)?3620:kind==VR_FS_YOUTUBE_DOWNLOAD?3600:discovery?70:kind==VR_FS_SYSTEM_RESOURCES?12:kind==VR_FS_SYSTEM_OVERVIEW?16:(kind==VR_FS_WORKDIR_CLEANUP||kind==VR_FS_TERMINAL_CLEANUP)?3600:40;
    if (storage_settings_kind(kind)) timeout = 20;
#ifdef VR_WITH_KNOWLEDGE_WRITES
    if(kind==VR_FS_KNOWLEDGE_REBUILD_VALIDATE||kind==VR_FS_KNOWLEDGE_VALIDATE||
       kind==VR_FS_KNOWLEDGE_IMPORT_VALIDATE||kind==VR_FS_DICTIONARY_PROMOTE_VALIDATE)timeout=225;
#endif
    if (youtube_source_io_kind(kind)) timeout = kind == VR_FS_YOUTUBE_SOURCE_CREATE ? 120 : 1800;
    if (kind == VR_FS_DUB_ENGINE_CONTROL) timeout = 1860;
    if (kind == VR_FS_DUB_PROVIDER) timeout = 120;
    /* Each subtitle window can consume its own model request deadline. */
    if (kind == VR_FS_BILI_DIRECT || task_publish_kind(kind)) timeout = 1800;
    lws_set_timeout(wsi,PENDING_TIMEOUT_USER_OK,timeout);
    lws_set_timer_usecs(wsi, VR_WORKDIR_POLL_USECS);
    return 0;
}

static int start_bili_json_job(struct lws *wsi, vr_http_session *session, vr_http_context *context) {
    if (session->bili_json_request == VR_BILI_JSON_PUBLISH)
        return start_deferred_job_impl(wsi, session, context, false, NULL, NULL,
            false, false, false, false, false, false, VR_FS_BILI_DIRECT, NULL, NULL);
    return start_bili_job(wsi, session, context, false, NULL, true);
}

static int bilibili_job_handler(struct lws *wsi,vr_http_session *session,
                                vr_http_context *context,const char *path){
    char id[37],message[VR_HTTP_PATH_CAPACITY+256U];
    if(!read_uuid_from_path(path,"/bilibili/publish/jobs/","job_id",NULL,id,message))
        return queue_response_with_type(wsi,session,400U,message,"text/plain; charset=utf-8",NULL,NULL);
    return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,false,false,false,false,false,false,
                                   VR_FS_BILI_JOB_READ,NULL,id);
}

static int start_deferred_job(struct lws *wsi, vr_http_session *session,
                          vr_http_context *context, bool social_accounts,
                          const char *platform, const char *session_id,
                          bool dubbing_status, bool dubbing_summary,
                          bool discovery, bool discovery_refresh, bool social_health, bool native_sau_list) {
    return start_deferred_job_impl(wsi, session, context, social_accounts, platform,
        session_id, dubbing_status, dubbing_summary, discovery, discovery_refresh, social_health, native_sau_list, VR_FS_WORKDIR, NULL,NULL);
}

static int start_workdir_job_with_task(struct lws *wsi, vr_http_session *session,
                             vr_http_context *context, vr_http_fs_kind kind, const char *task_id) {
    return start_deferred_job_impl(wsi, session, context, false, NULL, NULL,
                                  false, false, false, false, false, false, kind, task_id,NULL);
}

static int download_youtube_action(struct lws *wsi, vr_http_session *session,
                                   vr_http_context *context, const char *path) {
    char task_id[37];
    if (!task_uuid_from_path(path, "/actions/youtube_download", task_id))
        return queue_response_with_type(wsi, session, 400U, "Invalid URL: invalid task_id",
                                        "text/plain; charset=utf-8", NULL, NULL);
    return start_workdir_job_with_task(wsi, session, context, VR_FS_YOUTUBE_DOWNLOAD, task_id);
}

static int start_workdir_job(struct lws *wsi, vr_http_session *session,
                             vr_http_context *context, vr_http_fs_kind kind) {
    return start_workdir_job_with_task(wsi, session, context, kind, NULL);
}

static int embedding_models_list_handler(struct lws *wsi,vr_http_session *session,vr_http_context *context) {
    if(!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
    return start_workdir_job(wsi,session,context,VR_FS_EMBEDDING_MODELS_LIST);
}

static bool subtitle_model_delete_route(const vr_route_contract *route){
    return !strcmp(route->service,"subtitle_service")&&!strcmp(route->method,"DELETE")&&
        (!strcmp(route->handler,"delete_whisper_model")||!strcmp(route->handler,"delete_embedding_model"));
}
static int subtitle_model_delete_handler(struct lws *wsi,vr_http_session *session,
                                        vr_http_context *context,const char *handler){
    return start_workdir_job(wsi,session,context,!strcmp(handler,"delete_embedding_model")?
        VR_FS_MODEL_REMOVE_EMBEDDING:VR_FS_MODEL_REMOVE_WHISPER);
}
static bool subtitle_model_download_route(const vr_route_contract *route){
    return !strcmp(route->service,"subtitle_service")&&!strcmp(route->method,"POST")&&
        (!strcmp(route->handler,"download_whisper_model")||!strcmp(route->handler,"download_embedding_model"));
}
static int subtitle_model_download_handler(struct lws *wsi,vr_http_session *session,vr_http_context *context,const char *handler){
    if(!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
    return start_workdir_job(wsi,session,context,!strcmp(handler,"download_embedding_model")?
        VR_FS_MODEL_DOWNLOAD_EMBEDDING:VR_FS_MODEL_DOWNLOAD_WHISPER);
}
static bool subtitle_embedding_test_route(const vr_route_contract *route){
    return !strcmp(route->service,"subtitle_service")&&!strcmp(route->method,"POST")&&!strcmp(route->handler,"test_embedding");
}
static int subtitle_embedding_test_handler(struct lws *wsi,vr_http_session *session,vr_http_context *context){
    if(!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
    return start_workdir_job(wsi,session,context,VR_FS_EMBEDDING_TEST);
}
static bool subtitle_asr_test_route(const vr_route_contract *route){
    return !strcmp(route->service,"subtitle_service")&&!strcmp(route->method,"POST")&&
           (!strcmp(route->handler,"test_external_whisper")||!strcmp(route->handler,"test_groq_whisper")||
            !strcmp(route->handler,"test_cloudflare_workers_ai"));
}
static int subtitle_asr_test_handler(struct lws *wsi,vr_http_session *session,
                                    vr_http_context *context,const char *handler){
    if(!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
    vr_http_fs_kind kind=!strcmp(handler,"test_external_whisper")?VR_FS_ASR_TEST_EXTERNAL:
        !strcmp(handler,"test_groq_whisper")?VR_FS_ASR_TEST_GROQ:VR_FS_ASR_TEST_CLOUDFLARE;
    return start_workdir_job(wsi,session,context,kind);
}
static bool subtitle_model_proxy_test_route(const vr_route_contract *route){
    return !strcmp(route->service,"subtitle_service")&&!strcmp(route->method,"POST")&&
           !strcmp(route->handler,"test_model_download_proxy");
}
static int subtitle_model_proxy_test_handler(struct lws *wsi,vr_http_session *session,
                                             vr_http_context *context){
    if(!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
    return start_workdir_job(wsi,session,context,VR_FS_MODEL_PROXY_TEST);
}
static bool subtitle_knowledge_rebuild_route(const vr_route_contract *route){
    return !strcmp(route->service,"subtitle_service")&&!strcmp(route->method,"POST")&&
           !strcmp(route->handler,"rebuild_knowledge_embeddings_view");
}
static int subtitle_knowledge_rebuild_handler(struct lws *wsi,vr_http_session *session,
                                              vr_http_context *context){
    if(!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
    return start_workdir_job(wsi,session,context,VR_FS_KNOWLEDGE_REBUILD_VALIDATE);
}
static int knowledge_validate_handler(struct lws *wsi,vr_http_session *session,vr_http_context *context) {
    if(!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
    return start_workdir_job(wsi,session,context,VR_FS_KNOWLEDGE_VALIDATE);
}


static bool subtitle_dictionary_promote_route(const vr_route_contract *route){
    return strcmp(route->service,"subtitle_service")==0&&strcmp(route->handler,"promote_dictionary_entry_view")==0;
}
static int dictionary_promote_preflight_handler(struct lws *wsi,vr_http_session *session,vr_http_context *context){
    if(!worker_json_content_type(wsi))
        return queue_response_with_type(wsi,session,415,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
    return start_workdir_job(wsi,session,context,VR_FS_DICTIONARY_PROMOTE_VALIDATE);
}

/* Auth has already been checked by dispatch_request, now before any body
 * allocation. Admission reserves one bounded receive/worker per listener. */
/* Reactor performs bounded copying and receive flow control only; stream
 * parsing/archive and SQL run on the reserved detached worker. */
static int dictionary_large_start(struct lws *wsi,vr_http_session *session,vr_http_context *context,int64_t now){
    int status=vr_dictionary_http_stream_start(context->database,&context->queue_state->db_lane,
        &context->dictionary_import_busy,&context->workdir_inflight,VR_WORKDIR_INFLIGHT_LIMIT,
        session->dictionary_boundary,session->dictionary_expected,&session->dictionary_stream);
    if(status!=100)return queue_response(wsi,session,(unsigned int)status,status==503?
        "{\"detail\":\"dictionary import worker busy\"}":"{\"detail\":\"internal server error\"}");
    session->dictionary_busy_owner=NULL; /* worker owns reservation */
    session->dictionary_deadline_ms=now+900000;
    session->wait_for_body=true;
    lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,900);
    lws_set_timer_usecs(wsi,VR_WORKDIR_POLL_USECS);
    return 0;
}
static int dictionary_large_feed(struct lws *wsi,vr_http_session *session,const void *input,size_t length){
    int64_t now=bili_http_now_ms();if(now<0||now>=session->dictionary_deadline_ms)return -1;
    bool pause=false;
    int status=vr_dictionary_http_stream_feed(session->dictionary_stream,input,length,&pause);
    if(status!=100){
        session->dictionary_stream_terminal=true;
        vr_dictionary_http_stream_cancel(&session->dictionary_stream);
        return queue_response(wsi,session,(unsigned int)status,status==400?
            "{\"detail\":\"invalid input: invalid content length\"}":"{\"detail\":\"dictionary input buffer unavailable\"}");
    }
    if(pause&&!session->dictionary_rx_paused){
        session->dictionary_rx_paused=true;
        if(lws_rx_flow_control(wsi,0)<0)return -1;
    }
    return 0;
}
static int dictionary_large_finish(struct lws *wsi,vr_http_session *session){
    int64_t now=bili_http_now_ms();if(now<0||now>=session->dictionary_deadline_ms)return -1;
    if(vr_dictionary_http_stream_finish(session->dictionary_stream)!=100){
        session->dictionary_stream_terminal=true;
        vr_dictionary_http_stream_cancel(&session->dictionary_stream);
        return queue_response(wsi,session,400,"{\"detail\":\"invalid input: malformed dictionary multipart upload\"}");
    }
    session->dictionary_body_complete=true;session->dictionary_deadline_ms=now+40000;
    lws_set_timeout(wsi,PENDING_TIMEOUT_USER_OK,40);
    lws_set_timer_usecs(wsi,VR_WORKDIR_POLL_USECS);
    return 0;
}
static int dictionary_large_poll(struct lws *wsi,vr_http_session *session){
    const char *body=NULL;unsigned int status=500;
    if(vr_dictionary_http_stream_result(session->dictionary_stream,&status,&body)){
        /* Detach only after a terminal fence. queue_response copies body;
         * an early response closes the HTTP connection, never resumes RX
         * into the generic body/dispatch path. */
        session->dictionary_stream_terminal=true;
        int rc=queue_response(wsi,session,body?status:500,body?body:"{\"detail\":\"internal server error\"}");
        vr_dictionary_http_stream_cancel(&session->dictionary_stream);
        if(!rc&&session->dictionary_rx_paused&&session->dictionary_body_complete){
            session->dictionary_rx_paused=false;if(lws_rx_flow_control(wsi,1)<0)return -1;
        }
        return rc;
    }
    int64_t now=bili_http_now_ms();if(now<0||now>=session->dictionary_deadline_ms)return -1;
    if(session->dictionary_rx_paused&&!session->dictionary_body_complete&&
       vr_dictionary_http_stream_low_water(session->dictionary_stream)){
        session->dictionary_rx_paused=false;if(lws_rx_flow_control(wsi,1)<0)return -1;
    }
    lws_set_timer_usecs(wsi,VR_WORKDIR_POLL_USECS);return 0;
}

#include "model_upload_http.inc"

static int dictionary_import_admit(struct lws *wsi,vr_http_session *session,vr_http_context *context){
    char content_type[VR_HTTP_HEADER_CAPACITY];
    if(!first_strict_content_type(wsi,content_type)||
       !vr_dictionary_import_boundary(content_type,session->dictionary_boundary))
        return queue_response_with_type(wsi,session,400,"Invalid boundary for multipart/form-data request","text/plain; charset=utf-8",NULL,NULL);
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1")))
        return queue_response(wsi,session,409,"{\"detail\":\"conflict: V1 dictionary writes disabled\"}");
    int cl=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH);
    int te=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_TRANSFER_ENCODING);
    if(cl>0&&te>0)return queue_response(wsi,session,400,"{\"detail\":\"invalid input: ambiguous dictionary body framing\"}");
    if(cl>0){
        char value[32],extra[32];
        /* Accept one literal CL fragment only; reject duplicates, even
         * matching lengths, and parser-combined/ambiguous representations. */
        if(lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH,1)>0||
           lws_hdr_copy_fragment(wsi,extra,(int)sizeof(extra),WSI_TOKEN_HTTP_CONTENT_LENGTH,1)>=0||
           lws_hdr_copy_fragment(wsi,value,(int)sizeof(value),WSI_TOKEN_HTTP_CONTENT_LENGTH,0)!=cl)
            return queue_response(wsi,session,400,"{\"detail\":\"invalid input: ambiguous dictionary body framing\"}");
        if((size_t)cl>=sizeof(value)||lws_hdr_copy(wsi,value,(int)sizeof(value),WSI_TOKEN_HTTP_CONTENT_LENGTH)!=cl||
           memchr(value,0,(size_t)cl)||value[cl])return queue_response(wsi,session,400,"{\"detail\":\"invalid input: invalid content length\"}");
        size_t n=0;
        for(int i=0;i<cl;++i){
            unsigned char c=(unsigned char)value[i];
            if(c<'0'||c>'9')return queue_response(wsi,session,400,"{\"detail\":\"invalid input: invalid content length\"}");
            size_t digit=(size_t)(c-'0');
            if(n>(VR_DICTIONARY_STREAM_MULTIPART_MAX-digit)/10U)
                return queue_response(wsi,session,413,"{\"detail\":\"payload too large: dictionary request exceeds 513 MiB limit\"}");
            n=n*10U+digit;
        }
        if(!n)return queue_response(wsi,session,400,"{\"detail\":\"invalid input: malformed dictionary multipart upload\"}");
        session->dictionary_expected=n;
    }else if(te>0){
        /* Existing LWS HTTP server does not expose a reliably completed
         * chunked request body here. Fail closed; never hold admission or
         * archive transport framing bytes as a dictionary. */
        return queue_response(wsi,session,400,"{\"detail\":\"invalid input: dictionary upload requires Content-Length\"}");
    }else return queue_response(wsi,session,400,"{\"detail\":\"invalid input: malformed dictionary multipart upload\"}");
    int64_t now=bili_http_now_ms();
    if(now<0||atomic_exchange(&context->dictionary_import_busy,true))
        return queue_response(wsi,session,503,"{\"detail\":\"dictionary import worker busy\"}");
    session->dictionary_busy_owner=&context->dictionary_import_busy;
    if(session->dictionary_expected>VR_DICTIONARY_CORE_FILE_MAX)
        return dictionary_large_start(wsi,session,context,now);
    session->dictionary_deadline_ms=now+30000;
    session->request_body=malloc(VR_DICTIONARY_MULTIPART_MAX);
    if(!session->request_body)
        return queue_response(wsi,session,500,"{\"detail\":\"internal server error\"}");
    session->wait_for_body=true;
    lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,30);
    lws_set_timer_usecs(wsi,30000000U);
    return 0;
}
/* Knowledge import shares the bounded multipart receive lifecycle but
 * has a separate reservation and the original 5MiB+16KiB body allowance.
 * No archive or model is ever created in this pre-model worker. */
static int knowledge_import_admit(struct lws *wsi,vr_http_session *session,vr_http_context *context){
    char content_type[VR_HTTP_HEADER_CAPACITY];
    if(!first_strict_content_type(wsi,content_type)||
       !vr_dictionary_import_boundary(content_type,session->dictionary_boundary))
        return queue_response_with_type(wsi,session,400,"Invalid boundary for multipart/form-data request","text/plain; charset=utf-8",NULL,NULL);
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1")))
        return queue_response(wsi,session,409,"{\"detail\":\"conflict: V1 knowledge writes disabled\"}");
    int cl=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH);
    int te=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_TRANSFER_ENCODING);
    if(cl<=0||te>0)return queue_response(wsi,session,400,"{\"detail\":\"invalid input: knowledge upload requires unambiguous Content-Length\"}");
    char value[32];
    if((size_t)cl>=sizeof(value)||lws_hdr_copy(wsi,value,(int)sizeof(value),WSI_TOKEN_HTTP_CONTENT_LENGTH)!=cl||
       memchr(value,0,(size_t)cl)||value[cl])
        return queue_response(wsi,session,400,"{\"detail\":\"invalid input: invalid content length\"}");
    size_t n=0;
    for(int i=0;i<cl;i++){
        unsigned char c=(unsigned char)value[i];
        if(c<'0'||c>'9')return queue_response(wsi,session,400,"{\"detail\":\"invalid input: invalid content length\"}");
        size_t digit=(size_t)(c-'0');
        if(n>(VR_KNOWLEDGE_IMPORT_BODY_MAX-digit)/10U)
            return queue_response(wsi,session,413,"{\"detail\":\"payload too large: knowledge import request exceeds bounded limit\"}");
        n=n*10U+digit;
    }
    if(!n)return queue_response(wsi,session,400,"{\"detail\":\"invalid input: invalid knowledge import multipart\"}");
    int64_t now=bili_http_now_ms();
    if(now<0||atomic_exchange(&context->knowledge_import_busy,true))
        return queue_response(wsi,session,503,"{\"detail\":\"knowledge import worker busy\"}");
    session->dictionary_busy_owner=&context->knowledge_import_busy;
    session->dictionary_expected=n;
    session->dictionary_deadline_ms=now+30000;
    session->request_body=malloc(n);
    if(!session->request_body)return queue_response(wsi,session,500,"{\"detail\":\"internal server error\"}");
    session->wait_for_body=true;
    lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,30);
    lws_set_timer_usecs(wsi,30000000U);
    return 0;
}
static int dictionary_import_feed(struct lws *wsi,vr_http_session *session,const void *input,size_t length){
    int64_t now=bili_http_now_ms();
    if(now<0||now>=session->dictionary_deadline_ms)return -1;
    size_t cap=session->knowledge_import_request?VR_KNOWLEDGE_IMPORT_BODY_MAX:VR_DICTIONARY_MULTIPART_MAX;
    if(!session->request_body||session->request_body_length>cap||length>cap-session->request_body_length||
       (session->dictionary_expected&&length>session->dictionary_expected-session->request_body_length)){
        (void)lws_return_http_status(wsi,HTTP_STATUS_REQ_ENTITY_TOO_LARGE,session->knowledge_import_request?"knowledge request exceeds bounded limit":"dictionary request exceeds bounded 3 MiB limit");
        return -1;
    }
    if(length)memcpy(session->request_body+session->request_body_length,input,length);
    session->request_body_length+=length;return 0;
}
static int dictionary_import_finish(struct lws *wsi,vr_http_session *session,vr_http_context *context){
    int64_t now=bili_http_now_ms();
    if(now<0||now>=session->dictionary_deadline_ms)return -1;
    if(!session->request_body_length||(session->dictionary_expected&&session->request_body_length!=session->dictionary_expected))
        return queue_response(wsi,session,400,session->knowledge_import_request?
            "{\"detail\":\"invalid input: invalid knowledge import multipart\"}":
            "{\"detail\":\"invalid input: malformed dictionary multipart upload\"}");
    return start_workdir_job(wsi,session,context,session->knowledge_import_request?VR_FS_KNOWLEDGE_IMPORT_VALIDATE:VR_FS_DICTIONARY_IMPORT);
}
static bool subtitle_dictionary_import_route(const vr_route_contract *route){
    return strcmp(route->service,"subtitle_service")==0&&strcmp(route->handler,"import_dictionary_view")==0;
}

static int subtitle_report_handler(struct lws *wsi,vr_http_session *session,
                                     vr_http_context *context,const char *path,bool context_mode) {
    static const char prefix[]="/subtitle/tasks/";
    const char *suffix=context_mode?"/translation-context":"/quality";
    const size_t length=strlen(path), p=sizeof(prefix)-1U, s=strlen(suffix);
    unsigned char uuid[16];
    if (length<=p+s || strncmp(path,prefix,p)!=0 || strcmp(path+length-s,suffix)!=0 ||
        !vr_agent_uuid_parse(path+p,length-p-s,uuid)) {
        if (strcmp(context->service_role,"orchestrator_api")==0)
            return queue_response(wsi,session,404,"{\"detail\":\"subtitle browser operation not found\"}");
        if (strcmp(session->method,"GET")==0) {
            char unused[37],message[VR_HTTP_PATH_CAPACITY+256U];
            if (!read_uuid_from_path(path,prefix,"task_id",suffix,unused,message))
                return queue_response_with_type(wsi,session,400U,message,"text/plain; charset=utf-8",NULL,NULL);
        }
        return queue_response(wsi,session,400,"{\"detail\":\"invalid UUID\"}");
    }
    static const char hex[]="0123456789abcdef";
    char canonical[37];size_t at=0U;
    for (size_t i=0U;i<16U;++i) {
        if (i==4U||i==6U||i==8U||i==10U) canonical[at++]='-';
        canonical[at++]=hex[uuid[i]>>4U];canonical[at++]=hex[uuid[i]&15U];
    }
    canonical[at]='\0';
    bool write=context_mode&&strcmp(session->method,"PUT")==0;
    if (write&&!worker_json_content_type(wsi))
        return queue_response(wsi,session,415U,"{\"detail\":\"Expected request with Content-Type: application/json\"}");
    return start_workdir_job_with_task(wsi,session,context,write?VR_FS_SUBTITLE_CONTEXT_WRITE:
        context_mode?VR_FS_SUBTITLE_CONTEXT:VR_FS_SUBTITLE_QUALITY,canonical);
}

/* Only the remaining GET browser wildcard uses this refusal decision.
 * Original legacy_allowed + native_extension; no transport or concrete
 * handler changes. The path has already been normalized by LWS, which
 * must be fixed at raw ingress separately. */
static bool subtitle_browser_get_allowed(const char *path) {
    static const char *const paths[]={
        "/subtitle/settings","/subtitle/models","/subtitle/task_queue",
        "/subtitle/asr/settings","/subtitle/translate/settings","/subtitle/asr/runtime",
        "/subtitle/auto/profile","/subtitle/translate/model-providers",
        "/subtitle/hardware/intel","/subtitle/embedding/runtime","/subtitle/agents/runs",
        "/subtitle/agent/skills","/subtitle/dictionaries/sources","/subtitle/dictionaries/entries",
        "/subtitle/dictionaries/import-presets","/subtitle/knowledge/items",
        "/subtitle/task_queue/broker","/subtitle/task_queue/settings",
        "/subtitle/embedding/models","/subtitle/agents/videos"
    };
    for(size_t i=0;i<sizeof(paths)/sizeof(paths[0]);i++)if(!strcmp(path,paths[i]))return true;
    if(vr_route_path_matches("/subtitle/jobs/{job_id}",path))return true;
    if(vr_route_path_matches("/subtitle/translate/model-providers/{provider_id}/remote-models",path)) {
        const char prefix[]="/subtitle/translate/model-providers/";
        const char *id=path+sizeof(prefix)-1U,*end=strchr(id,'/');
        size_t n=end?(size_t)(end-id):0U;
        if(!n||n>128U)return false;
        for(size_t i=0;i<n;i++) {
            unsigned char c=(unsigned char)id[i];
            if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'))
                return false;
        }
        return true;
    }
    char id[37],message[VR_HTTP_PATH_CAPACITY+256U];
    if(vr_route_path_matches("/subtitle/agents/runs/{run_id}",path))
        return read_uuid_from_path(path,"/subtitle/agents/runs/","run_id",NULL,id,message);
    if(vr_route_path_matches("/subtitle/tasks/{task_id}/quality",path))
        return read_uuid_from_path(path,"/subtitle/tasks/","task_id","/quality",id,message);
    if(vr_route_path_matches("/subtitle/tasks/{task_id}/translation-context",path))
        return read_uuid_from_path(path,"/subtitle/tasks/","task_id","/translation-context",id,message);
    return false;
}

/* Mutation gateway allow-list, used ONLY for unresolved wildcard refusal.
 * Genuine allowed operations retain their existing handler/status. */
static bool subtitle_browser_mutation_allowed(const char *method,const char *path) {
    if(!strcmp(method,"POST")) {
        static const char *const allowed[]={
            "/subtitle/translate/model-providers","/subtitle/translate/test",
            "/subtitle/models/download","/subtitle/models/upload","/subtitle/models/proxy/test",
            "/subtitle/asr/external/test","/subtitle/asr/groq/test","/subtitle/asr/cloudflare/test",
            "/subtitle/embedding/models/list","/subtitle/embedding/models/download",
            "/subtitle/embedding/test","/subtitle/knowledge/items","/subtitle/knowledge/rebuild-embeddings",
            "/subtitle/dictionaries/import","/subtitle/dictionaries/lookup","/subtitle/dictionaries/promote",
            "/subtitle/jobs","/subtitle/knowledge/import"
        };
        for(size_t i=0;i<sizeof(allowed)/sizeof(allowed[0]);i++)if(!strcmp(path,allowed[i]))return true;
        return false;
    }
    bool put=!strcmp(method,"PUT"),del=!strcmp(method,"DELETE");
    if(!put&&!del)return false;
    if(put) {
        static const char *const allowed[]={
            "/subtitle/asr/settings","/subtitle/translate/settings","/subtitle/task_queue/settings",
            "/subtitle/task_queue/pause","/subtitle/auto/profile"
        };
        for(size_t i=0;i<sizeof(allowed)/sizeof(allowed[0]);i++)if(!strcmp(path,allowed[i]))return true;
        if(vr_route_path_matches("/subtitle/tasks/{task_id}/translation-context",path)) {
            char id[37],message[VR_HTTP_PATH_CAPACITY+256U];
            return read_uuid_from_path(path,"/subtitle/tasks/","task_id","/translation-context",id,message);
        }
    }
    if(vr_route_path_matches("/subtitle/translate/model-providers/{provider_id}",path)) {
        const char prefix[]="/subtitle/translate/model-providers/";
        const char *id=path+sizeof(prefix)-1U;
        size_t n=strlen(id);
        if(!n||n>128U)return false;
        for(size_t i=0;i<n;i++) {
            unsigned char c=(unsigned char)id[i];
            if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'))
                return false;
        }
        return true;
    }
    return vr_route_path_matches("/subtitle/models/{name}",path) ||
           vr_route_path_matches("/subtitle/dictionaries/sources/{name}",path) ||
           vr_route_path_matches("/subtitle/dictionaries/entries/{name}",path) ||
           vr_route_path_matches("/subtitle/knowledge/items/{name}",path) ||
           (del&&vr_route_path_matches("/subtitle/embedding/models/{name}",path));
}

static bool subtitle_browser_mutation_denied(const vr_route_contract *route,const char *method,const char *path) {
    return route && path && (!strcmp(method,"POST")||!strcmp(method,"PUT")||!strcmp(method,"DELETE")) &&
        !strcmp(route->service,"orchestrator_api") &&
        !strcmp(route->handler,"proxy_subtitle_browser_operation") &&
        !subtitle_browser_mutation_allowed(method,path);
}

static int remote_models_handler(struct lws *wsi,vr_http_session *session,
                                  vr_http_context *context,const char *path) {
    static const char prefix[]="/subtitle/translate/model-providers/";
    static const char suffix[]="/remote-models";
    size_t n=strlen(path),p=sizeof(prefix)-1U,s=sizeof(suffix)-1U;
    const bool internal_service=!strcmp(context->service_role,"subtitle_service");
    if(n<=p+s || strncmp(path,prefix,p) || strcmp(path+n-s,suffix))
        goto refused;
    size_t len=n-p-s;
    /* The original standalone Path<String> can admit broader decoded IDs.
     * Until the raw ingress boundary is equivalent, qualify only the
     * same ASCII-safe identifiers as the browser gateway. */
    for(size_t i=0;i<len;i++) {
        unsigned char c=(unsigned char)path[p+i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'))goto refused;
    }
    if(len>128U) {
        if(internal_service)
            return queue_response(wsi,session,400U,"{\"detail\":\"invalid input: remote provider ID invalid\"}");
        goto refused;
    }
    char id[129];
    memcpy(id,path+p,len);
    id[len]=0;
    return start_deferred_job_impl(wsi,session,context,false,id,NULL,false,false,false,false,false,false,VR_FS_REMOTE_MODELS,NULL,NULL);
refused:
    return queue_response(wsi,session,404U,internal_service
        ? "{\"detail\":\"Not Found\"}"
        : "{\"detail\":\"subtitle browser operation not found\"}");
}

static int start_dubbing_retry_job(struct lws *wsi,vr_http_session *session,vr_http_context *context,
                                   const char *task_id,const char *job_id) {
    return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,
                                   false,false,false,false,false,false,VR_FS_DUB_RETRY,task_id,job_id);
}

static int start_manual_dubbing_job(struct lws *wsi,vr_http_session *session,vr_http_context *context,
                                    const char *task_id) {
    return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,
                                   false,false,false,false,false,false,VR_FS_DUB_CREATE,task_id,NULL);
}

static int poll_workdir_job(struct lws *wsi, vr_http_session *session) {
    vr_http_workdir_job *job = session->workdir_job;
    if (job == NULL) return 0;
    if (!atomic_load(&job->done)) {
        lws_set_timer_usecs(wsi, VR_WORKDIR_POLL_USECS);
        return 0;
    }
    session->workdir_job = NULL;
    lws_set_timeout(wsi, PENDING_TIMEOUT_HTTP_CONTENT, 10);
    if (upload_finish_kind(job->kind) && job->status != 200U && job->status != 201U) {
        const int queued = queue_render_management_detail(wsi, session, job->status,
            job->upload_detail == NULL ? "internal server error" : job->upload_detail);
        workdir_job_unref(job);
        return queued;
    }
    if (youtube_source_io_kind(job->kind) && job->status != 200U) {
        const int queued = youtube_source_post_error(wsi, session, false, &job->source_io_error);
        workdir_job_unref(job);
        return queued;
    }
    if (job->kind == VR_FS_YOUTUBE_DOWNLOAD && !job->body) {
        unsigned status = job->status >= 400U ? job->status : 500U;
        const char *detail = status == HTTP_STATUS_BAD_REQUEST
            ? "{\"detail\":\"invalid YouTube download request\"}"
            : status == HTTP_STATUS_NOT_FOUND
                ? "{\"detail\":\"resource not found\"}"
                : status == HTTP_STATUS_CONFLICT
                    ? "{\"detail\":\"conflict\"}"
                    : status == HTTP_STATUS_BAD_GATEWAY
                        ? "{\"detail\":\"upstream temporarily unavailable\"}"
                        : "{\"detail\":\"internal server error\"}";
        workdir_job_unref(job);
        return queue_response(wsi, session, status, detail);
    }
    unsigned int status = job->status;
    const char *body = job->body;
    if (!body) {
        if (status == 503U) {
            switch (job->kind) {
            case VR_FS_EMBEDDING_MODELS:
            case VR_FS_EMBEDDING_MODELS_LIST:
            case VR_FS_WHISPER_MODELS:
            case VR_FS_REMOTE_MODELS:
                body = "{\"detail\":\"model listing interrupted or exceeds bounds\"}";
                break;
            default:
                body = "{\"detail\":\"service temporarily unavailable\"}";
                break;
            }
        } else if (status == 502U) {
            body = "{\"detail\":\"upstream temporarily unavailable\"}";
        } else {
            status = HTTP_STATUS_INTERNAL_SERVER_ERROR;
            body = "{\"detail\":\"internal server error\"}";
        }
    }
    const bool plain=(job->plain_error&&job->body)||
        (job->kind==VR_FS_EMBEDDING_MODELS_LIST&&(status==400U||status==422U));
    const int queued=plain
        ? queue_response_with_type(wsi,session,status,body,"text/plain; charset=utf-8",NULL,NULL)
        : queue_response(wsi,session,status,body);
    workdir_job_unref(job);
    return queued;
}

static int social_accounts_handler(struct lws *wsi, vr_http_session *session,
                                    vr_http_context *context) {
    static const char key[] = "platform";
    char fragment[VR_HTTP_HEADER_CAPACITY];
    char value[VR_HTTP_HEADER_CAPACITY];
    unsigned int count = 0U;
    for (int index = 0;; ++index) {
        const int length = lws_hdr_copy_fragment(wsi, fragment, (int)sizeof(fragment),
                                                 WSI_TOKEN_HTTP_URI_ARGS, index);
        if (length < 0) {
            if (lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, index) > 0)
                return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                      "{\"detail\":\"invalid input: unsupported SAU platform\"}");
            break;
        }
        const size_t key_length = sizeof(key) - 1U;
        if ((size_t)length >= key_length && memcmp(fragment, key, key_length) == 0 &&
            ((size_t)length == key_length || fragment[key_length] == '=')) {
            if (++count > 1U)
                return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST,
                    "Failed to deserialize query string: duplicate field `platform`",
                    "text/plain; charset=utf-8", NULL, NULL);
        }
    }
    if (count == 0U) return start_deferred_job(wsi, session, context, true, NULL, NULL, false, false, false, false, false, false);
    const int length = lws_get_urlarg_by_name_safe(wsi, key, value, (int)sizeof(value));
    const char *platform = NULL;
    if (length >= 0 && (size_t)length < sizeof(value) &&
        memchr(value, '\0', (size_t)length) == NULL) {
        if (strcmp(value, "douyin") == 0) platform = "douyin";
        else if (strcmp(value, "xiaohongshu") == 0) platform = "xiaohongshu";
        else if (strcmp(value, "kuaishou") == 0) platform = "kuaishou";
    }
    if (platform == NULL)
        return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                              "{\"detail\":\"invalid input: unsupported SAU platform\"}");
    return start_deferred_job(wsi, session, context, true, platform, NULL, false, false, false, false, false, false);
}

/* Both roles share extraction after their existing authentication. Only a
 * platform from the fixed allow-list enters the worker; invalid platform is NULL
 * (and still waits until JSON extraction, as in Rust). Never retain a
 * session path pointer in a detached worker. */
static const char *sau_native_platform(const char *raw,size_t len);
static int sau_body_request_handler(struct lws *wsi,vr_http_session *session,
        vr_http_context *context,const char *path,bool native){
    const bool publish=session->sau_publish_request;
    const bool import=session->sau_import_request;
    if(!session->sau_login_request&&!publish&&!import)return -1;
    if(!session->sau_body_complete){
        /* Header dispatch authenticated first on both roles. Frame exactly
         * one Content-Length, bound before allocation, and close any early
         * refusal before unread bytes can become a new request. */
        if(import){
            const char *enabled=native?NULL:getenv("VIDEOROLL_C_SAU_IMPORT_PROXY");
            if(!native&&(!enabled||strcmp(enabled,"true")))
                return queue_response(wsi,session,501U,"{\"detail\":\"C SAU account import proxy not enabled\"}");
            char media[VR_HTTP_HEADER_CAPACITY],extra[2];
            const int n=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE);
            if(n<=0||(size_t)n>=sizeof(media)||
               lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,1)>0||
               lws_hdr_copy_fragment(wsi,extra,(int)sizeof(extra),WSI_TOKEN_HTTP_CONTENT_TYPE,1)>=0||
               lws_hdr_copy(wsi,media,(int)sizeof(media),WSI_TOKEN_HTTP_CONTENT_TYPE)!=n||
               memchr(media,0,(size_t)n)||
               !vr_multipart_boundary_strict(media,(size_t)n,session->dictionary_boundary))
                return queue_response_with_type(wsi,session,400U,"Invalid boundary for multipart/form-data request",
                    "text/plain; charset=utf-8",NULL,NULL);
        }else if(!worker_json_content_type(wsi))
            return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`",
                "text/plain; charset=utf-8",NULL,NULL);
        const int cl=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH),
                  te=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_TRANSFER_ENCODING);
        char extra[2];
        size_t expected=0U;
        if(te!=0||lws_hdr_copy_fragment(wsi,extra,(int)sizeof(extra),WSI_TOKEN_HTTP_TRANSFER_ENCODING,0)>=0)
            return queue_response(wsi,session,400U,"{\"detail\":\"invalid input: SAU request requires unambiguous Content-Length\"}");
        if(cl<0||(cl==0&&lws_hdr_copy_fragment(wsi,extra,(int)sizeof(extra),WSI_TOKEN_HTTP_CONTENT_LENGTH,0)>=0))
            return queue_response(wsi,session,400U,"{\"detail\":\"invalid input: invalid SAU content length\"}");
        if(cl>0){
            char value[32];
            if((size_t)cl>=sizeof(value)||lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH,1)>0||
               lws_hdr_copy_fragment(wsi,extra,(int)sizeof(extra),WSI_TOKEN_HTTP_CONTENT_LENGTH,1)>=0||
               lws_hdr_copy_fragment(wsi,value,(int)sizeof(value),WSI_TOKEN_HTTP_CONTENT_LENGTH,0)!=cl||
               memchr(value,0,(size_t)cl)||value[cl])
                return queue_response(wsi,session,400U,"{\"detail\":\"invalid input: invalid SAU content length\"}");
            const size_t limit=publish?128U*1024U:VR_HTTP_BODY_LIMIT;
            bool exceeds=false;
            for(int i=0;i<cl;++i){
                unsigned char c=(unsigned char)value[i];
                if(c<'0'||c>'9')return queue_response(wsi,session,400U,"{\"detail\":\"invalid input: invalid SAU content length\"}");
                size_t digit=(size_t)(c-'0');
                if(exceeds||expected>(limit-digit)/10U)exceeds=true;
                else expected=expected*10U+digit;
            }
            if(exceeds)return queue_response_with_type(wsi,session,413U,"Failed to buffer the request body: length limit exceeded",
                "text/plain; charset=utf-8",NULL,NULL);
        }
        if(expected){
            session->request_body=malloc(expected);
            if(!session->request_body)return queue_response(wsi,session,500U,"{\"detail\":\"internal server error\"}");
            session->sau_body_expected=expected;session->wait_for_body=true;
            lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,30);
            return 0;
        }
        session->sau_body_complete=true;
    }
    const char *prefix=publish?"/sau/":import?(native?"/accounts/":"/settings/publish/social/accounts/"):
        native?"/login-sessions/":"/settings/publish/social/login-sessions/";
    const size_t n=strlen(prefix);
    const char *platform=NULL;
    if(path&&!strncmp(path,prefix,n)){
        const char *raw=path+n;
        size_t len=strlen(raw);
        if(publish){
            static const char suffix[]="/publish";
            size_t end=sizeof(suffix)-1U;
            if(len>end&&!memcmp(raw+len-end,suffix,end))len-=end;
            else len=0U;
            int32_t at=0;
            while(at<(int32_t)len){UChar32 cp;U8_NEXT((const uint8_t *)raw,at,(int32_t)len,cp);
                if(cp<0)return queue_response_with_type(wsi,session,400U,"Invalid URL: Invalid UTF-8 in `platform`",
                    "text/plain; charset=utf-8",NULL,NULL);}
            platform=sau_native_platform(raw,len);
        }else if(native){
            platform=sau_native_platform(raw,len);
        }else{
            if(!strcmp(raw,"douyin"))platform="douyin";
            else if(!strcmp(raw,"xiaohongshu"))platform="xiaohongshu";
            else if(!strcmp(raw,"kuaishou"))platform="kuaishou";
        }
    }
    if(import&&!platform)
        return queue_response(wsi,session,400U,native?"{\"detail\":\"invalid input: unsupported social platform\"}":
            "{\"detail\":\"invalid input: unsupported SAU platform\"}");
    return start_deferred_job_impl(wsi,session,context,true,platform,NULL,false,false,
        false,false,false,native,import?VR_FS_SAU_ACCOUNT_IMPORT:publish?VR_FS_SAU_PUBLISH:VR_FS_SAU_LOGIN_START,NULL,NULL);
}

static int social_login_session_handler(struct lws *wsi, vr_http_session *session,
                                        vr_http_context *context, const char *path) {
    static const char prefix[] = "/settings/publish/social/login-sessions/";
    if (strncmp(path, prefix, sizeof(prefix) - 1U) != 0)
        return queue_response(wsi, session, 400U, "{\"detail\":\"invalid session path\"}");
    const char *raw = path + sizeof(prefix) - 1U;
    char id[37], reason[128], message[VR_HTTP_PATH_CAPACITY + 256U];
    if (strchr(raw, '/') != NULL)
        return queue_response(wsi, session, 400U, "{\"detail\":\"invalid session path\"}");
    if (!read_task_uuid(raw, strlen(raw), id, reason)) {
        if (strcmp(reason, "non-UTF8 input") == 0)
            (void)snprintf(message, sizeof(message), "Invalid URL: Invalid UTF-8 in `handle`");
        else
            (void)snprintf(message, sizeof(message),
                           "Invalid URL: Cannot parse `handle` with value `%s`: UUID parsing failed: %s",
                           raw, reason);
        return queue_response_with_type(wsi, session, 400U, message,
                                        "text/plain; charset=utf-8", NULL, NULL);
    }
    return start_deferred_job(wsi, session, context, true, NULL, id, false, false, false, false, false, false);
}

static int discovery_handler(struct lws *wsi, vr_http_session *session, vr_http_context *context) {
    char fragment[VR_HTTP_HEADER_CAPACITY], raw[VR_HTTP_HEADER_CAPACITY], message[VR_HTTP_HEADER_CAPACITY+128U];
    unsigned int count=0;
    for (int i=0;;++i) {
        int len=lws_hdr_copy_fragment(wsi,fragment,(int)sizeof(fragment),WSI_TOKEN_HTTP_URI_ARGS,i);
        if (len<0) {
            if (lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_URI_ARGS,i)>0)
                return queue_response_with_type(wsi,session,400U,"Failed to deserialize query string",
                                                "text/plain; charset=utf-8",NULL,NULL);
            break;
        }
        if (len>=7&&!memcmp(fragment,"refresh",7U)&&(len==7||fragment[7]=='='))++count;
    }
    if (count>1U)
        return queue_response_with_type(wsi,session,400U,"Failed to deserialize query string: duplicate field `refresh`",
                                        "text/plain; charset=utf-8",NULL,NULL);
    bool refresh=false;
    if(count==1U) {
        int len=lws_get_urlarg_by_name_safe(wsi,"refresh",raw,(int)sizeof(raw));
        if(len==4&&!memcmp(raw,"true",4U))refresh=true;
        else if(!(len==5&&!memcmp(raw,"false",5U))) {
            if(len<0)raw[0]=0;
            (void)snprintf(message,sizeof(message),"Failed to deserialize query string: refresh: provided string was not `true` or `false`");
            return queue_response_with_type(wsi,session,400U,message,"text/plain; charset=utf-8",NULL,NULL);
        }
    }
    return start_deferred_job(wsi,session,context,false,NULL,NULL,false,false,true,refresh,false,false);
}

/* Header-only responses for native health probes and method fallbacks. */
static int queue_header_only(struct lws *wsi,unsigned int status,size_t length,
                              const char *type,const char *allow) {
    unsigned char buffer[LWS_PRE+512U];
    unsigned char *p=buffer+LWS_PRE,*end=buffer+sizeof(buffer);
    if(lws_add_http_header_status(wsi,status,&p,end)!=0||
       lws_add_http_header_content_length(wsi,(lws_filepos_t)length,&p,end)!=0||
       (type&&lws_add_http_header_by_token(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,
                    (const unsigned char*)type,(int)strlen(type),&p,end)!=0)||
       (allow&&lws_add_http_header_by_name(wsi,(const unsigned char*)"allow:",
                    (const unsigned char*)allow,(int)strlen(allow),&p,end)!=0)||
       lws_finalize_write_http_header(wsi,buffer+LWS_PRE,&p,end)!=0)return -1;
    return lws_http_transaction_completed(wsi)?-1:0;
}
static int start_egress_fetch(struct lws *wsi,vr_http_session *session,vr_http_context *context) {
    return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,false,false,
        false,false,false,false,VR_FS_EGRESS_FETCH,NULL,NULL);
}

static int reject_egress_body(struct lws *wsi,vr_http_session *session,unsigned status,const char *body) {
    session->wait_for_body=false;
    lws_set_timer_usecs(wsi,LWS_SET_TIMER_USEC_CANCEL);
    return queue_response(wsi,session,status,body);
}

/* The DB-free Egress role exposes health and authenticated fetch only. */
static int egress_dispatch(struct lws *wsi,vr_http_session *session,vr_http_context *context) {
    if (!strcmp(session->path,"/health")&&!strcmp(session->method,"GET"))
        return queue_response(wsi,session,200U,"{\"status\":\"ok\"}");
    if(!strcmp(session->path,"/health")&&!strcmp(session->method,"HEAD"))
        return queue_header_only(wsi,200U,sizeof("{\"status\":\"ok\"}")-1U,"application/json",NULL);
    if (!strcmp(session->path,"/fetch")&&!strcmp(session->method,"POST")) {
        session->egress_request=true;
        static const char name[]="x-videoroll-internal-token:";
        int len=lws_hdr_custom_length(wsi,name,(int)(sizeof(name)-1U));
        if (len<0) return queue_response(wsi,session,401U,"{\"detail\":\"internal service credentials required\"}");
        char supplied[VR_HTTP_HEADER_CAPACITY]={0},expected[68]={0};
        vr_error error;
        bool valid=false;
        if (len>0&&(size_t)len<sizeof(supplied)&&
            lws_hdr_custom_copy(wsi,supplied,(int)sizeof(supplied),name,(int)(sizeof(name)-1U))==len&&
            !memchr(supplied,0,(size_t)len)) {
            const char *start=supplied;size_t n=(size_t)len;
            while(n&&(*start==' '||*start=='\t')){++start;--n;}
            while(n&&(start[n-1U]==' '||start[n-1U]=='\t'))--n;
            valid=vr_auth_internal_service_token(context->config,expected,sizeof(expected),&error)&&
                n==strlen(expected)&&vr_crypto_constant_time_equal((const unsigned char*)start,
                                                                 (const unsigned char*)expected,n);
        }
        vr_crypto_clear(supplied,sizeof(supplied));vr_crypto_clear(expected,sizeof(expected));
        if(!valid)return queue_response(wsi,session,403U,"{\"detail\":\"invalid internal service credentials\"}");
        char value[32];
        int cl=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH);
        if(lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_TRANSFER_ENCODING,0)>=0||
           lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH,1)>=0||
           (cl<=0&&lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH,0)>=0))
            return queue_response(wsi,session,400U,"{\"detail\":\"egress requires unambiguous Content-Length\"}");
        if(cl<=0){
            session->egress_body_complete=true;
            return start_egress_fetch(wsi,session,context);
        }
        if((size_t)cl>=sizeof(value)||lws_hdr_copy(wsi,value,(int)sizeof(value),WSI_TOKEN_HTTP_CONTENT_LENGTH)!=cl)
            return queue_response(wsi,session,400U,"{\"detail\":\"invalid egress Content-Length\"}");
        size_t length=0;
        for(int i=0;i<cl;++i){
            if(value[i]<'0'||value[i]>'9')
                return queue_response(wsi,session,400U,"{\"detail\":\"invalid egress Content-Length\"}");
            size_t digit=(size_t)(value[i]-'0');
            if(length>(VR_EGRESS_BODY_LIMIT-digit)/10U)
                return queue_response(wsi,session,413U,"{\"detail\":\"egress request body is too large\"}");
            length=length*10U+digit;
        }
        if(!length){
            session->egress_body_complete=true;
            return start_egress_fetch(wsi,session,context);
        }
        int64_t now=bili_http_now_ms();
        if(now<0)return queue_response(wsi,session,500U,"{\"detail\":\"internal server error\"}");
        session->request_body=malloc(length);
        if(!session->request_body)return queue_response(wsi,session,500U,"{\"detail\":\"internal server error\"}");
        session->egress_body_expected=length;
        session->egress_body_deadline=now+10000;
        session->wait_for_body=true;
        lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,12);
        lws_set_timer_usecs(wsi,10000000);
        return 0;
    }
    if(!strcmp(session->path,"/health"))return queue_header_only(wsi,405U,0U,NULL,"GET,HEAD");
    if(!strcmp(session->path,"/fetch"))return queue_header_only(wsi,405U,0U,NULL,"POST");
    return queue_header_only(wsi,404U,0U,NULL,NULL);
}

static unsigned int sau_native_auth(struct lws *wsi,const vr_http_context *context) {
    static const char name[]="x-videoroll-internal-token:";
    char token[VR_HTTP_HEADER_CAPACITY]={0},expected[68]={0};
    vr_error error;unsigned int status=403U;
    /* Length and bytes must agree: strlen() would silently authorize a
     * correct token prefix followed by an embedded NUL or truncated suffix. */
    const int len=lws_hdr_custom_length(wsi,name,(int)(sizeof(name)-1U));
    if(len<=0)status=401U;
    else if((size_t)len<sizeof(token)&&
            lws_hdr_custom_copy(wsi,token,(int)sizeof(token),name,(int)(sizeof(name)-1U))==len&&
            memchr(token,0,(size_t)len)==NULL) {
        const char *start=token;size_t n=(size_t)len;
        while(n&&(*start==' '||*start=='\t')){start++;n--;}
        while(n&&(start[n-1U]==' '||start[n-1U]=='\t'))n--;
        if(!n)status=401U;
        else if(vr_auth_internal_service_token(context->config,expected,sizeof(expected),&error)&&
            n==strlen(expected)&&vr_crypto_constant_time_equal((const unsigned char*)start,
                                                              (const unsigned char*)expected,n))status=200U;
    }
    vr_crypto_clear(token,sizeof(token));vr_crypto_clear(expected,sizeof(expected));return status;
}
static const char *sau_native_platform(const char *raw,size_t len) {
    int32_t pos=0,first=-1,last=0;
    while(pos<(int32_t)len){
        int32_t start=pos;UChar32 cp;U8_NEXT((const uint8_t*)raw,pos,(int32_t)len,cp);
        if(cp<0)return NULL;
        if(!u_isUWhiteSpace(cp)){if(first<0)first=start;last=pos;}
    }
    if(first<0)return NULL;
    size_t n=(size_t)(last-first);
    const char *platforms[]={"douyin","xiaohongshu","kuaishou"};
    for(size_t i=0;i<3U;i++)if(strlen(platforms[i])==n&&!strncasecmp(raw+first,platforms[i],n))return platforms[i];
    return NULL;
}
static int sau_native_accounts_handler(struct lws *wsi,vr_http_session *session,vr_http_context *context){
    char fragment[VR_HTTP_HEADER_CAPACITY],raw[VR_HTTP_HEADER_CAPACITY];
    unsigned int count=0;bool empty=false;
    for(int i=0;;i++){
        int n=lws_hdr_copy_fragment(wsi,fragment,(int)sizeof(fragment),WSI_TOKEN_HTTP_URI_ARGS,i);
        if(n<0){
            if(lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_URI_ARGS,i)>0)
                return sau_native_reply(wsi,session,400U,"{\"detail\":\"invalid input: unsupported social platform\"}","application/json");
            break;
        }
        if(n>=8&&!memcmp(fragment,"platform",8U)&&(n==8||fragment[8]=='=')){
            ++count;empty=n<=9;
        }
    }
    if(count>1U)return sau_native_reply(wsi,session,400U,
        "Failed to deserialize query string: duplicate field `platform`","text/plain; charset=utf-8");
    const char *platform=NULL;
    if(count==1U){
        int len=lws_get_urlarg_by_name_safe(wsi,"platform",raw,(int)sizeof(raw));
        if(len>0&&(size_t)len<sizeof(raw))platform=sau_native_platform(raw,(size_t)len);
        /* Original Rust treats a present empty string as no filter, but
         * whitespace-only string as invalid after trim. */
        if((len>0&&!platform)||(len<=0&&!empty))return sau_native_reply(wsi,session,400U,"{\"detail\":\"invalid input: unsupported social platform\"}","application/json");
    }
    return start_deferred_job(wsi,session,context,true,platform,NULL,false,false,false,false,false,true);
}
static int sau_native_session_handler(struct lws *wsi,vr_http_session *session,vr_http_context *context) {
    static const char prefix[]="/login-sessions/";
    const char *raw=session->path+sizeof(prefix)-1U;
    char id[37],reason[128],message[VR_HTTP_PATH_CAPACITY+256U];
    if(!read_task_uuid(raw,strlen(raw),id,reason)){
        if(!strcmp(reason,"non-UTF8 input"))
            (void)snprintf(message,sizeof(message),"Invalid URL: Invalid UTF-8 in `session_id`");
        else
            (void)snprintf(message,sizeof(message),"Invalid URL: Cannot parse `session_id` with value `%s`: UUID parsing failed: %s",raw,reason);
        return sau_native_reply(wsi,session,400U,message,"text/plain; charset=utf-8");
    }
    return start_deferred_job(wsi,session,context,true,NULL,id,false,false,false,false,false,true);
}
/* Disabled import stops at Axum's lazy Multipart extractor. Never use
 * this header-only check to admit an upload or interpret its body. */
static bool sau_has_form_boundary(struct lws *wsi) {
    char media[VR_HTTP_HEADER_CAPACITY];
    static const char type[]="multipart/form-data";
    if(!first_strict_content_type(wsi,media) || strncasecmp(media,type,sizeof(type)-1U))
        return false;
    const char *p=media+sizeof(type)-1U;
    /* mime::Mime::subtype excludes a structured suffix. */
    if(*p=='+') {
        ++p;
        while(bili_mime_token((unsigned char)*p) && *p!='+') ++p;
    }
    return *p==';' && mime_parameters_valid(p,true);
}

static int sau_native_import_disabled(struct lws *wsi,vr_http_session *session){
    static const char boundary_error[]="Invalid `boundary` for `multipart/form-data` request";
    /* Rust Path<String> is extracted before Multipart, including UTF-8. */
    int32_t n=(int32_t)strlen(session->path),at=0;
    while(at<n){UChar32 cp;U8_NEXT((const uint8_t*)session->path,at,n,cp);
        if(cp<0)return sau_native_reply(wsi,session,400U,
            "Invalid URL: Invalid UTF-8 in `account_id`","text/plain; charset=utf-8");}
    if(!sau_has_form_boundary(wsi))
        return sau_native_reply(wsi,session,400U,boundary_error,"text/plain; charset=utf-8");
    /* This path is used when C account import is disabled. */
    return sau_native_reply(wsi,session,409U,
        "{\"detail\":\"conflict: native SAU account check worker not explicitly enabled\"}","application/json");
}
#include "sau_delete_ingress.inc"

static int sau_account_delete_handler(struct lws *wsi,vr_http_session *session,
                                    vr_http_context *context,const char *path,bool native) {
    const char *prefix=native?"/accounts/":"/settings/publish/social/accounts/";
    char id[37],message[VR_HTTP_PATH_CAPACITY+256U];
    size_t n=strlen(prefix);
    /* Only the already canonical UUID spelling, never a prefix/suffix or
     * lexical expansion. Auth is completed by the caller's existing role. */
    if(strncmp(path,prefix,n)||strlen(path+n)!=36U||
       !read_uuid_from_path(path,prefix,"account_id",NULL,id,message)||strcmp(path+n,id))
        return queue_response_with_type(wsi,session,400U,"Invalid URL: invalid social account ID",
                                       "text/plain; charset=utf-8",NULL,NULL);
    return start_deferred_job_impl(wsi,session,context,true,NULL,id,false,false,false,false,false,native,
        native?VR_FS_SAU_ACCOUNT_DISABLE:VR_FS_SOCIAL_ACCOUNT_DELETE,NULL,NULL);
}

static int db_health_response(struct lws *wsi, vr_http_session *session,
                              vr_http_context *context, const char *healthy_body) {
    if (!context->database) return queue_response(wsi, session, 200U, healthy_body);
    const vr_db_pool_status db_status = vr_db_pool_snapshot(context->database);
    const bool healthy = db_status.connected > 0U;
    return queue_response_with_probe(wsi, session, healthy ? 200U : 503U,
        healthy ? healthy_body : "{\"status\":\"unavailable\",\"database\":\"unavailable\"}",
        "application/json", NULL, NULL, NULL, &db_status);
}

static int sau_native_dispatch(struct lws *wsi, vr_http_session *session, vr_http_context *context) {
    if(!strcmp(session->path,"/health")){
        if(!strcmp(session->method,"GET")||!strcmp(session->method,"HEAD"))
            return db_health_response(wsi, session, context, "{\"status\":\"ok\",\"driver\":\"sau\"}");
        return queue_header_only(wsi,405U,0U,NULL,"GET,HEAD");
    }
    bool accounts=!strcmp(session->path,"/accounts");
    bool login_session=vr_route_path_matches("/login-sessions/{session_id}",session->path);
    bool recheck=vr_route_path_matches("/accounts/{account_id}/check",session->path);
    bool account_resource=vr_route_path_matches("/accounts/{account_id}",session->path);
    bool publish=vr_route_path_matches("/sau/{platform}/publish",session->path);
    bool supported_path=accounts||account_resource||recheck||login_session||publish;
    if(!supported_path)return queue_header_only(wsi,404U,0U,NULL,NULL);
    /* A refusal at headers must close the connection with an unread body. */
    const bool import=account_resource&&!strcmp(session->method,"POST");
    if(import)session->sau_import_request=true;
    unsigned int auth=sau_native_auth(wsi,context);
    if(auth==401U)return sau_native_reply(wsi,session,401U,"{\"detail\":\"internal service credentials required\"}","application/json");
    if(auth!=200U)return sau_native_reply(wsi,session,403U,"{\"detail\":\"invalid internal service credentials\"}","application/json");
    const bool read = !strcmp(session->method,"GET") || !strcmp(session->method,"HEAD");
    const bool post = !strcmp(session->method,"POST");
    const bool remove = !strcmp(session->method,"DELETE");
    if(accounts){
        if(read)return sau_native_accounts_handler(wsi,session,context);
        return queue_header_only(wsi,405U,0U,NULL,"GET,HEAD");
    }
    if(publish){
        if(post)return sau_body_request_handler(wsi,session,context,session->path,true);
        return queue_header_only(wsi,405U,0U,NULL,"POST");
    }
    if(login_session){
        if(post)return sau_body_request_handler(wsi,session,context,session->path,true);
        if(read || (remove && context->config->sau_login_cancel_allowed))
            return sau_native_session_handler(wsi,session,context);
        if(remove)return sau_native_reply(wsi,session,501U,
            "{\"detail\":\"C native SAU login cancellation is not enabled\"}","application/json");
        return queue_header_only(wsi,405U,0U,NULL,"GET,HEAD,POST,DELETE");
    }
    if(recheck){
        if(!post)return queue_header_only(wsi,405U,0U,NULL,"POST");
        /* Match Rust path extraction before checking worker availability. */
        char id[37],message[VR_HTTP_PATH_CAPACITY+256U];
        if(!read_uuid_from_path(session->path,"/accounts/","account_id","/check",id,message))
            return sau_native_reply(wsi,session,400U,message,"text/plain; charset=utf-8");
        if (context->config->sau_external_checker)
            return start_deferred_job_impl(wsi,session,context,true,NULL,id,false,false,false,false,false,true,
                                           VR_FS_SAU_RECHECK,NULL,NULL);
        return sau_native_reply(wsi,session,409U,
            "{\"detail\":\"conflict: native SAU account check worker not explicitly enabled\"}","application/json");
    }
    if(import){
        if(context->config->sau_native_import)
            return sau_body_request_handler(wsi,session,context,session->path,true);
        return sau_native_import_disabled(wsi,session);
    }
    if(remove){
        if(sau_account_delete_ingress_qualified(wsi,session,context->config,true))
            return sau_account_delete_handler(wsi,session,context,session->path,true);
        return sau_native_reply(wsi,session,501U,
            "{\"detail\":\"C native SAU account deletion requires a trusted Unix ingress\"}","application/json");
    }
    return queue_header_only(wsi,405U,0U,NULL,"POST,DELETE");
}

static int worker_reply(struct lws *wsi, vr_http_session *session, int code, char *response) {
    if (!response && code == 200) code = 500;
    int queued = code == 200 ? queue_response(wsi, session, 200, response) :
        queue_render_management_detail(wsi, session, (unsigned)code,
            code == 401 ? "not authorized" : code == 409 ? "render worker control conflict" :
            code == 500 ? "internal server error" : "invalid render worker request");
    if (response) vr_crypto_clear(response, strlen(response));
    free(response);
    return queued;
}

/* Keep verification and settlement together, including the file identity
 * checks around hashing. Only the owner accesses session and wsi. */
struct completion_job {
    struct lws *wsi;
    vr_http_session *session;
    const vr_http_context *context;
    char id[37], authorization[VR_HTTP_HEADER_CAPACITY];
    char *body, *response;
    size_t length;
    bool writes, claim;
    int code;
};
static void clear_completion(struct completion_job *job) {
    if (!job) return;
    vr_crypto_clear(job->authorization, sizeof(job->authorization));
    vr_crypto_clear(job->body, job->length);
    free(job->body);
    if (job->response) vr_crypto_clear(job->response, strlen(job->response));
    free(job->response);
    free(job);
}
static void *run_completion(void *arg) {
    struct completion_job *job = arg;
    job->code = vr_worker_wire(job->context->database, job->claim ? "claim" : "complete", job->id, job->authorization,
        job->context->config->storage_root, job->body, job->length, job->writes, &job->response);
    return NULL;
}
static void finish_completion(void *arg, bool cancelled) {
    struct completion_job *job = arg;
    if (cancelled) { clear_completion(job); return; }
    job->session->ticket = NULL;
    job->session->completed_worker = job;
    lws_set_timer_usecs(job->wsi, 1);
}
static int submit_completion(struct lws *wsi, vr_http_session *session,
                             const vr_http_context *ctx, const char *id, const char *auth, bool claim) {
    struct completion_job *job = calloc(1, sizeof(*job));
    if (job) {
        job->wsi = wsi;
        job->session = session;
        job->context = ctx;
        job->claim = claim;
        job->writes = render_management_writes_enabled(false);
        strcpy(job->id, id);
        strcpy(job->authorization, auth);
        job->body = session->request_body;
        job->length = session->request_body_length;
        session->request_body = NULL;
        session->request_body_length = 0;
        session->ticket = vr_executor_submit(ctx->executor, claim ? VR_EXEC_DB : VR_EXEC_FILE,
                                             run_completion, job, finish_completion);
        if (session->ticket) return 0;
        clear_completion(job);
    }
    return queue_response(wsi, session, 503U, claim ? "{\"detail\":\"database capacity exhausted\"}" :
                                                      "{\"detail\":\"file capacity exhausted\"}");
}

static int dispatch_request(struct lws *wsi, vr_http_session *session,
                           vr_http_context *context) {
    const bool internal_service = strcmp(context->service_role, "orchestrator_api") != 0;
    const char *path = internal_service ? session->path : contract_path(session->path);
    const bool read_method = !strcmp(session->method, "GET") || !strcmp(session->method, "HEAD");
    const bool root_health = !strcmp(session->path, "/health");
    if (root_health || (!internal_service && !strcmp(session->path, "/api/v1/health"))) {
        if (internal_service && strcmp(session->method, "GET") != 0) {
            /* The standalone service allowlist runs before the GET handler. */
            return queue_response(wsi, session, HTTP_STATUS_NOT_FOUND, "{\"detail\":\"Not Found\"}");
        }
        if (!read_method) return queue_header_only(wsi, 405U, 0U, NULL, "GET,HEAD");
        return db_health_response(wsi, session, context,
                              !internal_service && root_health
                                  ? "{\"status\":\"ok\",\"service\":\"videoroll-v2\"}"
                                  : "{\"status\":\"ok\"}");
    }
    if (!internal_service && !strcmp(session->path, "/ready")) {
        if (!read_method) return queue_header_only(wsi, 405U, 0U, NULL, "GET,HEAD");
        return submit_task_read(wsi, session, context, READY_PROBE, NULL, 0, NULL, NULL);
    }
    const vr_route_contract *route = path == NULL ? NULL :
        (internal_service
             ? vr_legacy_route_find_in_service(context->service_role, session->method, path)
             : vr_legacy_route_find(session->method, path));
    /* Axum supplies HEAD for native GET handlers. Browser gateway routes
     * match the original request method, and desktop authorization is
     * handled by its private listener. */
    if (!internal_service && route == NULL && path && !strcmp(session->method, "HEAD")) {
        const vr_route_contract *get = vr_legacy_route_find("GET", path);
        if (get && !strcmp(get->service, "orchestrator_api") &&
            !strchr(get->path, ':') && strcmp(get->handler, "bilibili_discovery") &&
            strcmp(get->handler, "authorize_grant")) {
            route = get;
        }
    }
    static const vr_route_contract bili_account_save_route = {
        .service="orchestrator_api", .method="POST", .path="/bilibili/accounts",
        .handler="save_named_account"
    }, bili_account_disable_route = {
        .service="orchestrator_api", .method="DELETE", .path="/bilibili/accounts/{account_id}",
        .handler="disable_named_account"
    }, bili_account_check_route = {
        .service="orchestrator_api", .method="POST", .path="/bilibili/accounts/{account_id}/check",
        .handler="check_named_account"
    };
    if (!internal_service && path) {
        if (!strcmp(session->method, "POST") && !strcmp(path, bili_account_save_route.path))
            route = &bili_account_save_route;
        else if (!strcmp(session->method, "POST") &&
                 vr_route_path_matches(bili_account_check_route.path, path))
            route = &bili_account_check_route;
        else if (!strcmp(session->method, "DELETE") &&
                 vr_route_path_matches(bili_account_disable_route.path, path))
            route = &bili_account_disable_route;
    }
    /* Refusal only: share the existing outer classifier without claiming
     * raw URI proof or admitting the allowed named-account DELETE. This
     * synthetic auth sentinel is not a registered legacy/business route. */
    static const vr_route_contract bili_delete_refusal_route = {
        .service="orchestrator_api", .method="DELETE", .path="/bilibili/{service_path:path}",
        .handler="refuse_bilibili_delete", .c_migration_status="partial", .contract_status="inventory_only"
    };
    if(!internal_service&&route==NULL&&path&&!strcmp(session->method,"DELETE")&&
       vr_bilibili_delete_normalized_refusal(path,strlen(path)))route=&bili_delete_refusal_route;
    /* Rust native extension, intentionally outside the 217 Python legacy
     * route inventory. Feed it through the same orchestrator auth boundary. */
    static const vr_route_contract overview_route={
        .service="orchestrator_api",.method="GET",.path="/system/overview",.handler="system_overview"
    };
    if(!internal_service&&path&&!strcmp(path,overview_route.path)){
        if(!read_method)return queue_header_only(wsi,405U,0U,NULL,"GET,HEAD");
        route=&overview_route;
    }
    static const vr_route_contract profile_routes[]={
        {.service="orchestrator_api",.method="GET",.path="/render-management/local-device-profiles",.handler="render_profiles"},
        {.service="orchestrator_api",.method="PUT",.path="/render-management/local-device-profiles",.handler="render_profiles"}
    };
    if(!internal_service&&path&&!strcmp(path,profile_routes[0].path)){
        if(read_method)route=&profile_routes[0];
        else if(!strcmp(session->method,"PUT"))route=&profile_routes[1];
        else return queue_header_only(wsi,405U,0U,NULL,"GET,HEAD,PUT");
    }
    static const vr_route_contract dubbing_setting_routes[] = {
        {.service="orchestrator_api",.method="PUT",.path="/settings/dubbing/batch",.handler="dubbing_batch"},
        {.service="orchestrator_api",.method="PUT",.path="/settings/dubbing/moss-batch",.handler="dubbing_batch"},
        {.service="orchestrator_api",.method="PUT",.path="/settings/dubbing/provider",.handler="dubbing_provider"}
    };
    if (!internal_service && path) {
        for (size_t i = 0; i < sizeof(dubbing_setting_routes) / sizeof(dubbing_setting_routes[0]); ++i) {
            if (!strcmp(path, dubbing_setting_routes[i].path)) {
                if (strcmp(session->method, "PUT")) return queue_header_only(wsi, 405U, 0U, NULL, "PUT");
                route = &dubbing_setting_routes[i];
                break;
            }
        }
    }
    static const vr_route_contract cleanup_progress_route = {
        .service="orchestrator_api",.method="GET",.path="/maintenance/storage/cleanup-terminal",
        .handler="cleanup_progress",.c_migration_status="implemented",.contract_status="inventory_only"
    }, queue_pause_route = {
        .service="orchestrator_api",.method="PUT",.path="/subtitle/task_queue/pause",
        .handler="queue_pause_put",.c_migration_status="implemented",.contract_status="inventory_only"
    };
    if(!internal_service&&path){
        if(!strcmp(path,cleanup_progress_route.path)){
            if(read_method)route=&cleanup_progress_route;
            else if(strcmp(session->method,"POST"))return queue_header_only(wsi,405U,0U,NULL,"POST,GET,HEAD");
        }
        if(!strcmp(path,queue_pause_route.path)&&!strcmp(session->method,"PUT"))route=&queue_pause_route;
    }
    /* Rust browser gateway uses any(dispatch) for subtitle service paths.
     * Wrong methods are authenticated then refused by the allowlist, unlike
     * the native core MethodRouter fallback for the three paths above. */
    static const vr_route_contract queue_pause_refusal_route={
        .service="orchestrator_api",.method="GET",.path="/subtitle/task_queue/pause",.handler="refuse_queue_pause_method"
    };
    if(!internal_service&&path&&!strcmp(path,queue_pause_route.path)&&strcmp(session->method,"PUT"))
        route=&queue_pause_refusal_route;
    static const vr_route_contract sau_health_route = {
        .service="orchestrator_api", .method="GET", .path="/settings/publish/social/health",
        .handler="social_health", .c_migration_status="implemented", .contract_status="inventory_only"
    };
    if (!internal_service && route==NULL && path!=NULL &&
        read_method && !strcmp(path,sau_health_route.path))
        route=&sau_health_route;
    static const vr_route_contract p2_read_route = {
        .service="orchestrator_api", .method="GET", .path="/tasks/{task_id}/publish_jobs/{publish_job_id}/p2",
        .handler="get_bilibili_p2", .c_migration_status="partial", .contract_status="inventory_only"
    };
    if (!internal_service && route == NULL && path &&
        vr_route_path_matches(p2_read_route.path, path)) {
        if (!read_method) return queue_header_only(wsi, 405U, 0U, NULL, "GET,HEAD");
        route = &p2_read_route;
    }
    static const vr_route_contract p2_resolve_route = {
        .service="orchestrator_api", .method="POST", .path="/tasks/{id}/publish_jobs/{publish_job_id}/p2/resolve",
        .handler="resolve_bilibili_p2"
    }, sau_resolve_route = {
        .service="orchestrator_api", .method="POST", .path="/tasks/{id}/publish_jobs/{job_id}/sau/resolve",
        .handler="resolve_mixed_sau_receipt"
    };
    if(!internal_service && route==NULL && path!=NULL){
        const vr_route_contract *receipt_route = vr_route_path_matches(p2_resolve_route.path,path) ? &p2_resolve_route :
            vr_route_path_matches(sau_resolve_route.path,path) ? &sau_resolve_route : NULL;
        if(receipt_route){
            if(strcmp(session->method,"POST"))return queue_header_only(wsi,405U,0U,NULL,"POST");
            route=receipt_route;
        }
    }
    static const vr_route_contract social_list_route = {
        .service="orchestrator_api", .method="GET", .path="/tasks/{task_id}/social_publish_jobs",
        .handler="social_publish_jobs", .c_migration_status="partial", .contract_status="inventory_only"
    }, social_detail_route = {
        .service="orchestrator_api", .method="GET", .path="/tasks/{task_id}/social_publish_jobs/{job_id}",
        .handler="social_publish_job", .c_migration_status="partial", .contract_status="inventory_only"
    };
    if (!internal_service && route == NULL && path) {
        const vr_route_contract *social_route =
            vr_route_path_matches(social_list_route.path, path) ? &social_list_route :
            vr_route_path_matches(social_detail_route.path, path) ? &social_detail_route : NULL;
        if (social_route) {
            if (!read_method) return queue_header_only(wsi, 405U, 0U, NULL, "GET,HEAD");
            route = social_route;
        }
    }
    /* Match the browser gateway's any(method) fallback without routing
     * requests to operations outside the authenticated allowlist. */
    static const vr_route_contract browser_refusal_route = {
        .service="orchestrator_api", .path="/", .handler="refuse_browser_service_method"
    };
    static const vr_route_contract reconcile_route = {
        .service = "orchestrator_api", .method = "POST", .path = "/tasks/{id}/reconcile",
        .handler = "reconcile_task"
    };
    if (!internal_service && route == NULL && path && !strcmp(session->method, "POST") &&
        vr_route_path_matches(reconcile_route.path, path)) route = &reconcile_route;
    static const vr_route_contract task_pipeline_route = {
        .service = "orchestrator_api", .method = "GET", .path = "/tasks/{id}/pipeline",
        .handler = "get_task_pipeline"
    }, publish_batch_route = {
        .service = "orchestrator_api", .method = "GET",
        .path = "/tasks/{id}/publish_batches/{batch_id}", .handler = "get_task_publish_batch"
    };
    static const vr_route_contract media_recovery_routes[] = {
        {.service = "orchestrator_api", .method = "POST",
         .path = "/pipeline/jobs/{job_id}/recover-subtitle", .handler = "recover_subtitle"},
        {.service = "orchestrator_api", .method = "POST",
         .path = "/pipeline/jobs/{job_id}/recover-dubbing", .handler = "recover_dubbing"}
    };
    if (!internal_service && route == NULL && path != NULL &&
        vr_route_path_matches(task_pipeline_route.path, path)) {
        route = &task_pipeline_route;
    }
    if (!internal_service && route == NULL && path != NULL &&
        vr_route_path_matches(publish_batch_route.path, path)) {
        route = &publish_batch_route;
    }
    if (!internal_service && route == NULL && path != NULL) {
        for (size_t i = 0; i < sizeof(media_recovery_routes) / sizeof(media_recovery_routes[0]); ++i) {
            if (vr_route_path_matches(media_recovery_routes[i].path, path)) {
                route = &media_recovery_routes[i];
                break;
            }
        }
    }
    const char *browser_refusal = NULL;
    if (!internal_service && route == NULL && path) {
        if (vr_route_path_matches("/subtitle/{service_path:path}", path))
            browser_refusal = "{\"detail\":\"subtitle browser operation not found\"}";
        else if (vr_route_path_matches("/youtube/{service_path:path}", path))
            browser_refusal = "{\"detail\":\"youtube browser operation not found\"}";
        else if (vr_route_path_matches("/bilibili/{service_path:path}", path))
            browser_refusal = "{\"detail\":\"bilibili browser operation not found\"}";
        if (browser_refusal != NULL) route = &browser_refusal_route;
    }
    char authorization[VR_HTTP_HEADER_CAPACITY];
    char internal_token[VR_HTTP_HEADER_CAPACITY];
    char cookie[VR_HTTP_HEADER_CAPACITY];

    if (!internal_service && route == NULL) {
        return queue_response(wsi, session, HTTP_STATUS_NOT_FOUND,
                              "{\"detail\":\"resource not found: unsupported route\"}");
    }
    if (internal_service) {
        const char *method_allow=!strcmp(context->service_role,"subtitle_service") &&
            !strcmp(session->method,"GET") && path && !strcmp(path,"/subtitle/task_queue/settings")?"PUT":NULL;
        static const char service_token_header[] = "x-videoroll-internal-token:";
        char supplied_token[VR_HTTP_HEADER_CAPACITY];
        char expected_token[68];
        vr_error auth_error;
        const bool have_token = copy_custom_header(wsi, service_token_header, supplied_token);
        const char *token_start = supplied_token;
        size_t token_length;
        if (!have_token || supplied_token[0] == '\0') {
            return queue_response_with_type_allow(wsi,session,HTTP_STATUS_UNAUTHORIZED,
                                  "{\"detail\":\"internal service credentials required\"}","application/json",NULL,NULL,method_allow);
        }
        token_length = strlen(supplied_token);
        while (token_length > 0U && (*token_start == ' ' || *token_start == '\t')) {
            ++token_start;
            --token_length;
        }
        while (token_length > 0U &&
               (token_start[token_length - 1U] == ' ' || token_start[token_length - 1U] == '\t')) {
            --token_length;
        }
        if (token_length == 0U) {
            return queue_response_with_type_allow(wsi,session,HTTP_STATUS_UNAUTHORIZED,
                                  "{\"detail\":\"internal service credentials required\"}","application/json",NULL,NULL,method_allow);
        }
        if (!vr_auth_internal_service_token(context->config, expected_token,
                                            sizeof(expected_token), &auth_error) ||
            token_length != strlen(expected_token) ||
            !vr_crypto_constant_time_equal((const unsigned char *)token_start,
                                           (const unsigned char *)expected_token,
                                           token_length)) {
            vr_crypto_clear(expected_token, sizeof(expected_token));
            return queue_response_with_type_allow(wsi,session,HTTP_STATUS_FORBIDDEN,
                                  "{\"detail\":\"invalid internal service credentials\"}","application/json",NULL,NULL,method_allow);
        }
        vr_crypto_clear(expected_token, sizeof(expected_token));
        if (route == NULL) {
            return queue_response_with_type_allow(wsi,session,HTTP_STATUS_NOT_FOUND,
                                  "{\"detail\":\"Not Found\"}","application/json",NULL,NULL,method_allow);
        }
        if (subtitle_agent_route(route)) return subtitle_agent_handler(wsi,session,context,path,route->handler);
        if (strcmp(route->service,"subtitle_service")==0 &&
            (strcmp(route->handler,"get_task_subtitle_quality")==0 || strcmp(route->handler,"get_task_translation_context")==0 ||
             strcmp(route->handler,"put_task_translation_context")==0))
            return subtitle_report_handler(wsi,session,context,path,strcmp(route->handler,"get_task_subtitle_quality")!=0);
        if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"get_intel_hardware_view")==0)
            return start_workdir_job(wsi,session,context,VR_FS_INTEL_HARDWARE);
        if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"list_embedding_models_for_dir")==0)
            return embedding_models_list_handler(wsi,session,context);
        if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"list_embedding_models")==0)
            return start_workdir_job(wsi,session,context,VR_FS_EMBEDDING_MODELS);
        if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"list_whisper_models")==0)
            return start_workdir_job(wsi,session,context,VR_FS_WHISPER_MODELS);
        if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"list_agent_skills_view")==0)
            return start_workdir_job(wsi,session,context,VR_FS_AGENT_SKILLS);
        if (subtitle_broker_route(route)||strcmp(route->handler,"translate_test")==0) return subtitle_broker_handler(wsi,session,context,route->handler);
        if (subtitle_asr_settings_route(route)) return subtitle_asr_settings_handler(wsi,session,context,route->handler);
        if (subtitle_asr_test_route(route)) return subtitle_asr_test_handler(wsi,session,context,route->handler);
        if (subtitle_embedding_test_route(route)) return subtitle_embedding_test_handler(wsi,session,context);
        if (subtitle_model_upload_route(route)) return subtitle_model_upload_admit(wsi,session,context);
        if (subtitle_model_download_route(route)) return subtitle_model_download_handler(wsi,session,context,route->handler);
        if (subtitle_model_delete_route(route)) return subtitle_model_delete_handler(wsi,session,context,route->handler);
        if (subtitle_model_proxy_test_route(route)) return subtitle_model_proxy_test_handler(wsi,session,context);
        if (subtitle_knowledge_rebuild_route(route)) return subtitle_knowledge_rebuild_handler(wsi,session,context);
        if (subtitle_auto_profile_route(route)) return subtitle_auto_profile_handler(wsi,session,context);
        if (subtitle_translate_settings_route(route)) return subtitle_translate_settings_handler(wsi,session,context);
        if (!strcmp(route->service,"subtitle_service") && !strcmp(route->handler,"remote_model_provider_models"))
            return remote_models_handler(wsi,session,context,path);
        if (subtitle_provider_catalog_route(route)) return subtitle_provider_catalog_handler(wsi,session,context);
        if(strcmp(route->service,"subtitle_service")==0&&strcmp(route->handler,"upsert_knowledge_item_view")==0)
            return knowledge_validate_handler(wsi,session,context);
        if (subtitle_knowledge_route(route)) return subtitle_knowledge_handler(wsi,session,context,path);
        if(strcmp(route->service,"subtitle_service")==0&&strcmp(route->handler,"import_knowledge_items_view")==0)
            return knowledge_import_admit(wsi,session,context);
        if(subtitle_dictionary_import_route(route))return dictionary_import_admit(wsi,session,context);
        if(subtitle_dictionary_promote_route(route))return dictionary_promote_preflight_handler(wsi,session,context);
        if (subtitle_dictionary_lookup_route(route)) return subtitle_dictionary_lookup_handler(wsi,session,context);
        if (subtitle_dictionary_write_route(route)) return subtitle_dictionary_write_handler(wsi,session,context,path,route->handler);
        if (subtitle_dictionary_read_route(route)) return subtitle_dictionary_handler(wsi,session,context,route->handler);
        if (session->bili_json_request && !strcmp(route->service,"bilibili_publisher") &&
            (!strcmp(route->handler,"recommend_archive_type") || !strcmp(route->handler,"publish")))
            return bilibili_json_handler(wsi,session,context);
        if(strcmp(route->service,"bilibili_publisher")==0&&strcmp(route->handler,"get_job")==0)
            return bilibili_job_handler(wsi,session,context,path);
        if(strcmp(route->service,"bilibili_publisher")==0&&
            (strcmp(route->handler,"get_auth_me")==0||strcmp(route->handler,"get_archive_types")==0))
            return bilibili_metadata_handler(wsi,session,context,strcmp(route->handler,"get_archive_types")==0);
        if (strcmp(route->service, "bilibili_publisher") == 0 &&
            (strcmp(path,"/bilibili/publish/settings")==0||strcmp(path,"/bilibili/auth/settings")==0))
            return bilibili_settings_handler(wsi,session,context,path);
        if (strcmp(route->service, "subtitle_service") == 0 &&
            (strcmp(route->handler, "create_job") == 0 || strcmp(route->handler, "get_job") == 0))
            return subtitle_job_handler(wsi, session, context, path);
        if (strcmp(session->method, "GET") == 0 &&
            strcmp(route->handler, "list_sources") == 0) {
            if (session->raw_match != RAW_LITERAL)
                return queue_response(wsi, session, 404U, "{\"detail\":\"Not Found\"}");
            return youtube_sources_handler(wsi, session, context, route->handler);
        }
        if (strcmp(session->method, "POST") == 0 &&
            strcmp(route->handler, "create_source") == 0) {
            return youtube_sources_handler(wsi, session, context, route->handler);
        }
        if (strcmp(session->method, "POST") == 0 &&
            (strcmp(route->handler, "scan_source") == 0 ||
             strcmp(route->handler, "scan_source_by_row_id") == 0 ||
             strcmp(route->handler, "start_source_scan") == 0 ||
             strcmp(route->handler, "ingest_single") == 0)) {
            return youtube_sources_handler(wsi, session, context, route->handler);
        }
        if (strcmp(session->method, "PATCH") == 0 &&
            strcmp(route->handler, "patch_source") == 0) {
            return youtube_sources_handler(wsi, session, context, route->handler);
        }
        if (strcmp(session->method, "DELETE") == 0 &&
            strcmp(route->handler, "delete_source") == 0) {
            return youtube_sources_handler(wsi, session, context, route->handler);
        }
        return queue_response(wsi, session, HTTP_STATUS_NOT_IMPLEMENTED,
                              "{\"detail\":\"C handler is not migrated yet\"}");
    }
    if (read_method && strcmp(path, "/auth/status") == 0) {
        const vr_http_context *request_context = context;
        char password_hash[512];
        char body[96];
        const bool have_headers = copy_header(wsi, WSI_TOKEN_HTTP_COOKIE, cookie);
        bool trusted;
        int body_length;
        if (!vr_auth_load_admin_password_hash(request_context->database,
                                             password_hash, sizeof(password_hash), NULL)) {
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        }
        trusted = have_headers && vr_auth_admin_cookie_valid(
            request_context->config->legacy_internal_secret, password_hash, cookie);
        body_length = snprintf(body, sizeof(body), "{\"password_set\":%s,\"trusted\":%s}",
                               password_hash[0] == '\0' ? "false" : "true",
                               trusted ? "true" : "false");
        if (body_length < 0 || (size_t)body_length >= sizeof(body)) {
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        }
        return queue_response(wsi, session, HTTP_STATUS_OK, body);
    }
    if (strcmp(session->method, "POST") == 0 && strcmp(path, "/auth/logout") == 0) {
        const vr_http_context *request_context = context;
        const char *secure_flag = request_context->config->secure_cookies ? "Secure; " : "";
        char set_cookie[160];
        int header_length = snprintf(set_cookie, sizeof(set_cookie),
                                     "videoroll_admin_device=; Max-Age=0; Path=/; "
                                     "HttpOnly; SameSite=Lax; %s", secure_flag);
        if (header_length < 0 || (size_t)header_length >= sizeof(set_cookie)) {
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        }
        return queue_response_with_set_cookie(wsi, session, HTTP_STATUS_OK,
                                              "{\"trusted\":false}", set_cookie);
    }
    if (strcmp(session->method, "POST") == 0 && strcmp(path, "/auth/login") == 0) {
        return admin_auth_request(wsi, session, context, false);
    }
    if (strcmp(session->method, "POST") == 0 && strcmp(path, "/auth/setup") == 0) {
        return admin_auth_request(wsi, session, context, true);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "remote_auto_youtube") == 0) {
        const vr_http_context *request_context = context;
        static const char idempotency_header[] = "idempotency-key:";
        char idempotency_key[VR_HTTP_HEADER_CAPACITY];
        char *response = NULL;
        size_t response_length = 0U;
        vr_error error;
        int status;
        if (!copy_header(wsi, WSI_TOKEN_HTTP_AUTHORIZATION, authorization) ||
            !copy_custom_header(wsi, idempotency_header, idempotency_key)) {
            return queue_render_management_detail(wsi, session, 400U,
                                                  "invalid request headers");
        }
        status = vr_remote_auto_youtube_post(
            request_context->database, authorization, idempotency_key,
            session->request_body, session->request_body_length,
            &response, &response_length, &error);
        vr_crypto_clear(authorization, sizeof(authorization));
        vr_crypto_clear(idempotency_key, sizeof(idempotency_key));
        if (status != HTTP_STATUS_OK) {
            const char *detail = status >= 500 ? "internal server error" :
                (error.message[0] == '\0' ? "remote YouTube request failed" : error.message);
            return queue_render_management_detail(wsi, session,
                                                  (unsigned int)status, detail);
        }
        if (response == NULL || response_length == 0U) {
            free(response);
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"internal server error\"}");
        }
        {
            const int queued = queue_response(wsi, session, HTTP_STATUS_OK, response);
            vr_crypto_clear(response, response_length);
            free(response);
            return queued;
        }
    }
    if (read_method &&
        strcmp(route->handler, "remote_auto_youtube_legacy") == 0) {
        return queue_response(
            wsi, session, 410U,
            "{\"detail\":\"Remote API query-token requests were removed; use POST JSON with Authorization: Bearer and Idempotency-Key.\"}");
    }
    if (read_method &&
        strcmp(route->handler, "download_artifact") == 0 &&
        !strcmp(route->service, "orchestrator_api")) {
        return download_worker_artifact(wsi, session, context, path);
    }
    if (read_method &&
        strcmp(route->handler, "registered_output") == 0 &&
        !strcmp(route->service, "orchestrator_api")) {
        return probe_worker_output(wsi, session, context, path);
    }
    if (!strcmp(route->service, "orchestrator_api") &&
        (!strcmp(route->handler, "local_enroll") || !strcmp(route->handler, "enroll") ||
         !strcmp(route->handler, "claim") || !strcmp(route->handler, "heartbeat") || !strcmp(route->handler, "execution_logs") ||
         !strcmp(route->handler, "execution_progress") ||
         !strcmp(route->handler, "execution_heartbeat") ||
         !strcmp(route->handler, "complete") ||
         !strcmp(route->handler, "fail") ||
         !strcmp(route->handler, "execution_cancel")) &&
        !strncmp(path, "/render-workers/v1/", 19)) {
        char id[37] = {0};
        char *response = NULL;
        const char *report_suffix = !strcmp(route->handler, "execution_heartbeat") ? "/heartbeat" :
                                    !strcmp(route->handler, "execution_progress") ? "/progress" :
                                    !strcmp(route->handler, "execution_cancel") ? "/cancel" :
                                    !strcmp(route->handler, "complete") ? "/complete" :
                                    !strcmp(route->handler, "fail") ? "/fail" : NULL;
        if (report_suffix) {
            /* Path<Uuid> runs before Json and bearer checks in the original
             * execution reporting/cancel/complete/fail routes. Do not widen
             * other worker writes (claim, logs, worker heartbeat). */
            char invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
            if (!read_uuid_from_path(path, "/render-workers/v1/executions/", "id",
                                    report_suffix, id, invalid_uuid))
                return queue_response_with_type(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                        invalid_uuid, "text/plain; charset=utf-8", NULL, NULL);
        } else if (strcmp(route->handler, "enroll") && strcmp(route->handler, "local_enroll")) {
            const char *end = strrchr(path, '/');
            if (!end || end - path < 37 || end[-37] != '/')
                return queue_response(wsi, session, 400, "{}");
            memcpy(id, end - 36, 36);
            if (!valid_uuid_text(id))
                return queue_response(wsi, session, 400, "{\"detail\":\"invalid UUID\"}");
        }
        /* Original Path<Uuid> precedes Json<T>; Json validates MIME before
         * deserialization and before the handler's bearer/owner checks. */
        if ((!strcmp(route->handler,"complete") || !strcmp(route->handler,"fail")) &&
            !worker_json_content_type(wsi))
            return queue_response_with_type(wsi,session,415U,
                "Expected request with `Content-Type: application/json`",
                "text/plain; charset=utf-8",NULL,NULL);
        /* Enrollment uses a one-time body token, not bearer authorization;
         * preserve that separate route's previous header handling. */
        const bool auth_header_ok=!strcmp(route->handler,"enroll")
            ? copy_header(wsi,WSI_TOKEN_HTTP_AUTHORIZATION,authorization)
            : worker_copy_authorization(wsi,authorization);
        if (!auth_header_ok)
            return queue_response(wsi, session, 401, "{\"detail\":\"not authorized\"}");
        if (!strcmp(route->handler, "local_enroll")) {
            const char *secret = context->config->bootstrap_secret;
            if (!local_worker_peer(wsi))
                return queue_render_management_detail(
                    wsi, session, 403, "local enrollment restricted to private networks");
            if (!secret || !*secret || strncasecmp(authorization, "Bearer ", 7) ||
                strlen(authorization + 7) != strlen(secret) ||
                !vr_crypto_constant_time_equal((const unsigned char *)secret,
                                               (const unsigned char *)authorization + 7,
                                               strlen(secret)))
                return queue_render_management_detail(wsi, session, 401, "not authorized");
        }
        bool claim = !strcmp(route->handler, "claim");
        if (claim || !strcmp(route->handler, "complete")) {
            int queued = submit_completion(wsi, session, context, id, authorization, claim);
            vr_crypto_clear(authorization, sizeof(authorization));
            return queued;
        }
        int code = vr_worker_wire(context->database, route->handler, id, authorization,
                                  context->config->storage_root, session->request_body,
                                  session->request_body_length,
                                  render_management_writes_enabled(false), &response);
        vr_crypto_clear(authorization, sizeof(authorization));
        return worker_reply(wsi, session, code, response);
    }
    if (!public_auth_endpoint(route)) {
        const bool headers_ok = copy_header(wsi, WSI_TOKEN_HTTP_AUTHORIZATION, authorization) &&
                                copy_internal_token_header(wsi, internal_token) &&
                                copy_header(wsi, WSI_TOKEN_HTTP_COOKIE, cookie);
        const unsigned int status = request_auth_status(context, headers_ok, authorization,
                                                        internal_token, cookie);
        vr_crypto_clear(authorization, sizeof(authorization));
        vr_crypto_clear(internal_token, sizeof(internal_token));
        vr_crypto_clear(cookie, sizeof(cookie));
        if (status != HTTP_STATUS_OK) return queue_response(wsi, session, status,
            status == 503U ? "{\"detail\":\"authentication temporarily unavailable\"}"
                           : "{\"detail\":\"not authorized\"}");
    }
    if (route == &task_pipeline_route) {
        return read_method ? get_task_pipeline(wsi, session, context, path)
                           : queue_header_only(wsi, 405U, 0U, NULL, "GET,HEAD");
    }
    if (route == &publish_batch_route) {
        return read_method ? get_task_publish_batch(wsi, session, context, path)
                           : queue_header_only(wsi, 405U, 0U, NULL, "GET,HEAD");
    }
    if (route == &media_recovery_routes[0] || route == &media_recovery_routes[1]) {
        if (strcmp(session->method, "POST") != 0)
            return queue_header_only(wsi, 405U, 0U, NULL, "POST");
        const bool subtitle = route == &media_recovery_routes[0];
        const char *suffix = subtitle ? "/recover-subtitle" : "/recover-dubbing";
        char job_id[37], detail[VR_HTTP_PATH_CAPACITY + 256U];
        if (!read_uuid_from_path(path, "/pipeline/jobs/", "job_id", suffix, job_id, detail))
            return queue_response_with_type(wsi, session, 400U, detail,
                                            "text/plain; charset=utf-8", NULL, NULL);
        return start_deferred_job_impl(wsi, session, context, false, NULL, NULL,
            false, false, false, false, false, false,
            subtitle ? VR_FS_SUBTITLE_RECOVER : VR_FS_DUBBING_RECOVER, NULL, job_id);
    }
    if (route == &browser_refusal_route)
        return queue_response(wsi, session, HTTP_STATUS_NOT_FOUND, browser_refusal);
    if(!strcmp(route->handler,"cleanup_terminal_storage_resources")&&
       !cleanup_flag_enabled("VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP"))
        return queue_render_management_detail(wsi,session,409U,"conflict: terminal storage cleanup disabled; enable explicitly");
    if(!strcmp(route->handler,"cleanup_workdir_maintenance")&&
       !cleanup_flag_enabled("VIDEOROLL_V2_ALLOW_V1_WORKDIR_CLEANUP"))
        return queue_render_management_detail(wsi,session,409U,"conflict: V1 workdir cleanup disabled; enable explicitly");
    if(!strcmp(route->handler,"cleanup_terminal_storage_resources"))
        return start_workdir_job(wsi,session,context,VR_FS_TERMINAL_CLEANUP);
    if(!strcmp(route->handler,"cleanup_workdir_maintenance"))
        return start_workdir_job(wsi,session,context,VR_FS_WORKDIR_CLEANUP);
    if(route==&queue_pause_refusal_route)
        return queue_response(wsi,session,404U,"{\"detail\":\"subtitle browser operation not found\"}");
    if(route==&overview_route)return start_workdir_job(wsi,session,context,VR_FS_SYSTEM_OVERVIEW);
    if(route==&queue_pause_route||route==&cleanup_progress_route||route==&profile_routes[0]||route==&profile_routes[1])
        return subtitle_broker_handler(wsi,session,context,route->handler);
    if (route == &bili_account_save_route) {
        if (!worker_json_content_type(wsi))
            return queue_response_with_type(wsi, session, 415U,
                "Expected request with `Content-Type: application/json`", "text/plain; charset=utf-8", NULL, NULL);
        return start_deferred_job_impl(wsi, session, context, false, NULL, NULL,
            false, false, false, false, false, false, VR_FS_BILI_ACCOUNT_SAVE, NULL, NULL);
    }
    if (route == &bili_account_disable_route) {
        char id[37], detail[VR_HTTP_PATH_CAPACITY+256U];
        if (!read_uuid_from_path(path, "/bilibili/accounts/", "account_id", NULL, id, detail))
            return queue_response_with_type(wsi, session, 400U, detail,
                                            "text/plain; charset=utf-8", NULL, NULL);
        return start_deferred_job_impl(wsi, session, context, false, NULL, NULL,
            false, false, false, false, false, false, VR_FS_BILI_ACCOUNT_DISABLE, NULL, id);
    }
    if (route == &bili_account_check_route) {
        char id[37], detail[VR_HTTP_PATH_CAPACITY+256U];
        if (!read_uuid_from_path(path, "/bilibili/accounts/", "account_id", "/check", id, detail))
            return queue_response_with_type(wsi, session, 400U, detail,
                                            "text/plain; charset=utf-8", NULL, NULL);
        return start_bili_job(wsi,session,context,false,id,false);
    }
    if(route==&bili_delete_refusal_route)
        return queue_response(wsi,session,404U,"{\"detail\":\"bilibili browser operation not found\"}");
    if(!strcmp(route->service,"orchestrator_api")&&!strcmp(route->handler,"system_resources")&&read_method)
        return start_workdir_job(wsi,session,context,VR_FS_SYSTEM_RESOURCES);
    /* Original browser gateway accepts only enumerated GET paths. This
     * wildcard is not a proxy; only dispatch its concrete read extension
     * here, leaving the remaining concrete routes alone.
     * Raw-target validation before libwebsockets normalization is separate. */
    if (!strcmp(session->method,"GET") &&
        !strcmp(route->service,"orchestrator_api") &&
        !strcmp(route->handler,"proxy_bilibili_browser_operation")) {
        const bool allowed=!strcmp(path,"/bilibili/archive/types") ||
            !strcmp(path,"/bilibili/auth/me") || !strcmp(path,"/bilibili/auth/settings") ||
            !strcmp(path,"/bilibili/publish/settings") || !strcmp(path,"/bilibili/discovery") ||
            !strcmp(path,"/bilibili/accounts") ||
            vr_route_path_matches("/bilibili/publish/jobs/{job_id}",path);
        if (!allowed) return queue_response(wsi,session,404U,
            "{\"detail\":\"bilibili browser operation not found\"}");
        if (!strcmp(path,"/bilibili/accounts"))
            return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,false,false,false,false,false,false,VR_FS_BILI_ACCOUNTS_READ,NULL,NULL);
    }

    /* Legacy gateway permits only these POST/PUT paths. No proxying:
     * concrete routes and genuine native account extensions keep their
     * existing status. Deny wrong-method paths before path-only handlers
     * can incorrectly expose a settings read. */
    if ((!strcmp(session->method,"POST") || !strcmp(session->method,"PUT")) &&
        !strcmp(route->service,"orchestrator_api") &&
        !strcmp(route->handler,"proxy_bilibili_browser_operation")) {
        const bool allowed=!strcmp(session->method,"POST") ?
            (!strcmp(path,"/bilibili/archive/type/recommend") || !strcmp(path,"/bilibili/publish") ||
             !strcmp(path,"/bilibili/accounts") ||
             vr_route_path_matches("/bilibili/accounts/{account_id}/check",path)) :
            (!strcmp(path,"/bilibili/auth/settings") || !strcmp(path,"/bilibili/publish/settings"));
        if (!allowed) return queue_response(wsi,session,404U,
            "{\"detail\":\"bilibili browser operation not found\"}");
        if (session->bili_json_request)
            return bilibili_json_handler(wsi,session,context);
    }

    /* Exact publisher routes outrank the browser wildcard above. Both
     * must enter the same bounded JSON reader after gateway auth. */
    if (session->bili_json_request && !strcmp(route->service,"bilibili_publisher") &&
        (!strcmp(route->handler,"recommend_archive_type") || !strcmp(route->handler,"publish")))
        return bilibili_json_handler(wsi,session,context);

    if(route==&social_list_route||route==&social_detail_route){
        char task_id[37],job_id[37],reason[128],error[VR_HTTP_PATH_CAPACITY+256U];
        if(route==&social_list_route){
            if(!read_task_uuid_from_path(path,"/social_publish_jobs",task_id,error))
                return queue_response_with_type(wsi,session,400U,error,"text/plain; charset=utf-8",NULL,NULL);
            return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,false,false,false,false,false,false,VR_FS_SOCIAL_JOBS_READ,task_id,NULL);
        }
        static const char prefix[]="/tasks/",middle[]="/social_publish_jobs/";
        const char *first=path+sizeof(prefix)-1U,*sep=strstr(first,middle);
        if(strncmp(path,prefix,sizeof(prefix)-1U)||!sep)
            return queue_response_with_type(wsi,session,400U,"Invalid URL: invalid task path","text/plain; charset=utf-8",NULL,NULL);
        const char *second=sep+sizeof(middle)-1U,*bad=NULL,*field=NULL;
        size_t n=0;
        if(!read_task_uuid(first,(size_t)(sep-first),task_id,reason)){bad=first;n=(size_t)(sep-first);field="id";}
        else if(!read_task_uuid(second,strlen(second),job_id,reason)){bad=second;n=strlen(second);field="job_id";}
        if(bad){
            if(!strcmp(reason,"non-UTF8 input"))snprintf(error,sizeof(error),"Invalid URL: Invalid UTF-8 in `%s`",field);
            else snprintf(error,sizeof(error),"Invalid URL: Cannot parse `%s` with value `%.*s`: UUID parsing failed: %s",field,(int)n,bad,reason);
            return queue_response_with_type(wsi,session,400U,error,"text/plain; charset=utf-8",NULL,NULL);
        }
        return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,false,false,false,false,false,false,VR_FS_SOCIAL_JOBS_READ,task_id,job_id);
    }
    if (route==&p2_read_route || route==&p2_resolve_route || route==&sau_resolve_route ||
        (!strcmp(session->method,"POST")&&!strcmp(route->service,"orchestrator_api")&&
        !strcmp(route->path,"/tasks/{task_id}/publish_jobs/{publish_job_id}/append_p2"))) {
        static const char prefix[]="/tasks/",middle[]="/publish_jobs/";
        const bool read=route==&p2_read_route;
        const vr_http_fs_kind kind=read ? VR_FS_P2_READ : route==&p2_resolve_route ? VR_FS_P2_RESOLVE :
            route==&sau_resolve_route ? VR_FS_SAU_RESOLVE : VR_FS_P2_APPEND;
        const char *suffix=read?"/p2":kind==VR_FS_P2_RESOLVE?"/p2/resolve":
            kind==VR_FS_SAU_RESOLVE?"/sau/resolve":"/append_p2";
        char task[37],pub[37],reason[128],detail[VR_HTTP_PATH_CAPACITY+256U];
        const char *first=path+sizeof(prefix)-1U,*sep=strstr(first,middle);
        const char *second=sep?sep+sizeof(middle)-1U:NULL,*end=second?strchr(second,'/'):NULL;
        const char *bad=NULL,*field=NULL;size_t n=0;
        if(strncmp(path,prefix,sizeof(prefix)-1U)||!sep||!end||strcmp(end,suffix))
            return queue_response_with_type(wsi,session,400U,"Invalid URL: invalid task path","text/plain; charset=utf-8",NULL,NULL);
        if(!read_task_uuid(first,(size_t)(sep-first),task,reason)){bad=first;n=(size_t)(sep-first);field="id";}
        else if(!read_task_uuid(second,(size_t)(end-second),pub,reason)){bad=second;n=(size_t)(end-second);field=kind==VR_FS_SAU_RESOLVE?"job_id":"publish_job_id";}
        if(bad){
            if(!strcmp(reason,"non-UTF8 input"))snprintf(detail,sizeof(detail),"Invalid URL: Invalid UTF-8 in `%s`",field);
            else snprintf(detail,sizeof(detail),"Invalid URL: Cannot parse `%s` with value `%.*s`: UUID parsing failed: %s",field,(int)n,bad,reason);
            return queue_response_with_type(wsi,session,400U,detail,"text/plain; charset=utf-8",NULL,NULL);
        }
        if(!read&&!worker_json_content_type(wsi))
            return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
        return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,false,false,false,false,false,false,kind,task,pub);
    }
    if (!strcmp(session->method,"POST")&&!strcmp(route->service,"orchestrator_api")&&
        !strcmp(route->handler,"publish_all_platforms")) {
        char task_id[37],invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
        if(!read_task_uuid_from_path(path,"/actions/publish_all",task_id,invalid_uuid))
            return queue_response_with_type(wsi,session,400U,invalid_uuid,"text/plain; charset=utf-8",NULL,NULL);
        if(!worker_json_content_type(wsi))
            return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
        return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,false,false,false,false,false,false,VR_FS_PUBLISH_ALL,task_id,NULL);
    }
    if (!strcmp(session->method,"POST")&&!strcmp(route->service,"orchestrator_api")&&
        !strcmp(route->handler,"run_task_publish_review")) {
        char task_id[37],invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
        if(!read_task_uuid_from_path(path,"/actions/publish_review",task_id,invalid_uuid))
            return queue_response_with_type(wsi,session,400U,invalid_uuid,"text/plain; charset=utf-8",NULL,NULL);
        if(!worker_json_content_type(wsi))
            return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
        return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,false,false,false,false,false,false,VR_FS_REVIEW_RUN,task_id,NULL);
    }
    if (!strcmp(session->method,"POST")&&!strcmp(route->service,"orchestrator_api")&&
        !strcmp(route->handler,"enqueue_publish_job")) {
        char task_id[37],invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
        if(!read_task_uuid_from_path(path,"/actions/publish",task_id,invalid_uuid))
            return queue_response_with_type(wsi,session,400U,invalid_uuid,"text/plain; charset=utf-8",NULL,NULL);
        if(!worker_json_content_type(wsi))
            return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
        return start_deferred_job_impl(wsi,session,context,false,NULL,NULL,false,false,false,false,false,false,VR_FS_MANUAL_PUBLISH,task_id,NULL);
    }
    if (strcmp(session->method,"POST")==0 && strcmp(route->handler,"create")==0 &&
        strcmp(route->service,"orchestrator_api")==0 && strstr(path,"/actions/dubbing")!=NULL) {
        char task_id[37],invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
        if (!read_task_uuid_from_path(path,"/actions/dubbing",task_id,invalid_uuid))
            return queue_response_with_type(wsi,session,400U,invalid_uuid,"text/plain; charset=utf-8",NULL,NULL);
        if (!worker_json_content_type(wsi))
            return queue_response_with_type(wsi,session,415U,
                "Expected request with `Content-Type: application/json`","text/plain; charset=utf-8",NULL,NULL);
        return start_manual_dubbing_job(wsi,session,context,task_id);
    }
    if (strcmp(session->method,"POST")==0 &&
        (strcmp(route->handler,"control")==0 || strcmp(route->handler,"retry")==0) &&
        strcmp(route->service,"orchestrator_api")==0 &&
        strstr(path,"/dubbing_jobs/")!=NULL) {
        bool retry=!strcmp(route->handler,"retry");
        static const char prefix[]="/tasks/",middle[]="/dubbing_jobs/",key[]="action";
        char task_id[37],job_id[37],reason[128],detail[VR_HTTP_PATH_CAPACITY+256U];
        const char *task=path+sizeof(prefix)-1U,*split=strstr(task,middle);
        if (strncmp(path,prefix,sizeof(prefix)-1U) || !split)
            return queue_response(wsi,session,400U,"{\"detail\":\"invalid UUID\"}");
        const char *job=split+sizeof(middle)-1U,*end=strchr(job,'/');
        if (!end || strcmp(end,retry?"/retry":"/control"))
            return queue_response(wsi,session,400U,"{\"detail\":\"invalid UUID\"}");
        const char *field=NULL,*bad=NULL;size_t width=0U;
        if (!read_task_uuid(task,(size_t)(split-task),task_id,reason)) {
            field="id";bad=task;width=(size_t)(split-task);
        } else if (!read_task_uuid(job,(size_t)(end-job),job_id,reason)) {
            field="job_id";bad=job;width=(size_t)(end-job);
        }
        if (field) {
            (void)snprintf(detail,sizeof(detail),"Invalid URL: Cannot parse `%s` with value `%.*s`: UUID parsing failed: %s",field,(int)width,bad,reason);
            return queue_response_with_type(wsi,session,400U,detail,"text/plain; charset=utf-8",NULL,NULL);
        }
        if (retry) return start_dubbing_retry_job(wsi,session,context,task_id,job_id);
        char action[VR_HTTP_HEADER_CAPACITY]={0},fragment[VR_HTTP_HEADER_CAPACITY];
        unsigned count=0U;
        for (int i=0;;++i) {
            const int n=lws_hdr_copy_fragment(wsi,fragment,(int)sizeof(fragment),WSI_TOKEN_HTTP_URI_ARGS,i);
            if (n<0) {
                if (lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_URI_ARGS,i)>0)
                    return queue_response_with_type(wsi,session,400U,"Failed to deserialize query string","text/plain; charset=utf-8",NULL,NULL);
                break;
            }
            const size_t k=sizeof(key)-1U;
            if ((size_t)n>=k && !memcmp(fragment,key,k) && ((size_t)n==k || fragment[k]=='=')) {
                if (++count>1U)
                    return queue_response_with_type(wsi,session,400U,
                        "Failed to deserialize query string: duplicate field `action`","text/plain; charset=utf-8",NULL,NULL);
                size_t length=(size_t)n==k?0U:(size_t)n-k-1U;
                const char *raw=fragment+((size_t)n==k?k:k+1U);
                if (memchr(raw,'\0',length)) strcpy(action,"invalid");
                else {memcpy(action,raw,length);action[length]='\0';}
            }
        }
        if (!count)
            return queue_response_with_type(wsi,session,400U,
                "Failed to deserialize query string: missing field `action`","text/plain; charset=utf-8",NULL,NULL);
        vr_error error;
        int status=vr_dubbing_job_control(context->database,task_id,job_id,action,&error);
        if (status==200) {
            (void)snprintf(detail,sizeof(detail),"{\"job_id\":\"%s\",\"status\":\"%s\"}",job_id,
                           !strcmp(action,"pause")?"paused":"canceled");
            return queue_response(wsi,session,200U,detail);
        }
        (void)snprintf(detail,sizeof(detail),"%s%s",
            status==400?"invalid input: ":status==404?"resource not found: ":status==409?"conflict: ":"",
            status>=500?"internal server error":error.message);
        return queue_render_management_detail(wsi,session,(unsigned int)status,detail);
    }
    if (strcmp(session->method,"POST")==0 &&
        strcmp(route->handler,"auto_dubbing")==0 &&
        strcmp(route->service,"orchestrator_api")==0) {
        char task_id[37],invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
        if (!read_uuid_from_path(path,"/tasks/","task_id","/actions/auto_dubbing",task_id,invalid_uuid))
            return queue_response_with_type(wsi,session,400U,invalid_uuid,"text/plain; charset=utf-8",NULL,NULL);
        const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
        bool configured=(backend && !strcmp(backend,"index-echo")) ||
            (context->config->youdub_python && context->config->youdub_bridge);
        char *response=NULL;
        vr_error error;
        int status=vr_auto_dubbing_admission(context->database,task_id,configured,&response,&error);
        if (status==200 && response) {
            const int queued=queue_response(wsi,session,200U,response);free(response);return queued;
        }
        free(response);
        if (status==200) status=500;
        char detail[1024];
        (void)snprintf(detail,sizeof(detail),"%s%s",
            status==404?"resource not found: ":status==409?"conflict: ":"",
            status==502?"upstream temporarily unavailable":status>=500?"internal server error":error.message);
        return queue_render_management_detail(wsi,session,(unsigned int)status,detail);
    }
    if (strcmp(session->method,"POST")==0 &&
        strcmp(route->handler,"auto_publish_task")==0 &&
        strcmp(route->service,"orchestrator_api")==0) {
        char task_id[37],dubbing_id[37],invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
        const char *dubbing=NULL;
        if (!read_task_uuid_from_path(path,"/actions/auto_publish",task_id,invalid_uuid))
            return queue_response_with_type(wsi,session,400U,invalid_uuid,"text/plain; charset=utf-8",NULL,NULL);
        static const char key[]="dubbing_job_id";
        char fragment[VR_HTTP_HEADER_CAPACITY],raw[VR_HTTP_HEADER_CAPACITY],reason[128];
        unsigned count=0U;
        size_t raw_length=0U;
        for (int index=0;;++index) {
            const int n=lws_hdr_copy_fragment(wsi,fragment,(int)sizeof(fragment),WSI_TOKEN_HTTP_URI_ARGS,index);
            if (n<0) {
                if (lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_URI_ARGS,index)>0)
                    return queue_response_with_type(wsi,session,400U,"Failed to deserialize query string","text/plain; charset=utf-8",NULL,NULL);
                break;
            }
            const size_t k=sizeof(key)-1U;
            if ((size_t)n>=k && !memcmp(fragment,key,k) && ((size_t)n==k || fragment[k]=='=')) {
                if (++count>1U)
                    return queue_response_with_type(wsi,session,400U,
                        "Failed to deserialize query string: duplicate field `dubbing_job_id`","text/plain; charset=utf-8",NULL,NULL);
                raw_length=(size_t)n==k?0U:(size_t)n-k-1U;
                memcpy(raw,fragment+((size_t)n==k?k:k+1U),raw_length);
            }
        }
        if (count==1U) {
            if (!read_task_uuid(raw,raw_length,dubbing_id,reason)) {
                (void)snprintf(invalid_uuid,sizeof(invalid_uuid),"Failed to deserialize query string: dubbing_job_id: UUID parsing failed: %s",reason);
                return queue_response_with_type(wsi,session,400U,invalid_uuid,"text/plain; charset=utf-8",NULL,NULL);
            }
            dubbing=dubbing_id;
        }
        char *response=NULL;
        vr_error error;
        int status=vr_auto_publish_admission(context->database,task_id,dubbing,
            context->config->native_bilibili_allowed,&response,&error);
        if (status==200 && response) {
            const int queued=queue_response(wsi,session,200U,response);free(response);return queued;
        }
        free(response);
        if (status==200) status=500;
        char detail[1024];
        (void)snprintf(detail,sizeof(detail),"%s%s",
            status==400?"invalid input: ":status==404?"resource not found: ":status==409?"conflict: ":"",
            status==502?"upstream temporarily unavailable":status>=500?"internal server error":error.message);
        return queue_render_management_detail(wsi,session,(unsigned int)status,detail);
    }
    if (strcmp(session->method,"POST")==0 &&
        strcmp(route->handler,"auto_subtitle_handoff")==0 &&
        strcmp(route->service,"orchestrator_api")==0) {
        char task_id[37],invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
        if (!read_task_uuid_from_path(path,"/actions/auto_subtitle_handoff",task_id,invalid_uuid))
            return queue_response_with_type(wsi,session,400U,invalid_uuid,"text/plain; charset=utf-8",NULL,NULL);
        char *response=NULL;
        vr_error error;
        int status=vr_auto_subtitle_handoff(context->database,task_id,&response,&error);
        if (status==200 && response) {
            const int queued=queue_response(wsi,session,200U,response);free(response);return queued;
        }
        free(response);
        if (status==200) status=500;
        char detail[1024];
        (void)snprintf(detail,sizeof(detail),"%s%s",
            status==404?"resource not found: ":status==409?"conflict: ":"",
            status==502?"upstream temporarily unavailable":status>=500?"internal server error":error.message);
        return queue_render_management_detail(wsi,session,(unsigned int)status,detail);
    }
    if (strcmp(session->method,"POST")==0 &&
        strcmp(route->handler,"start_auto_youtube_for_existing_task")==0 &&
        strcmp(route->service,"orchestrator_api")==0) {
        char task_id[37],invalid_uuid[VR_HTTP_PATH_CAPACITY+256U];
        if (!read_task_uuid_from_path(path,"/actions/auto_youtube_start",task_id,invalid_uuid))
            return queue_response_with_type(wsi,session,400U,invalid_uuid,"text/plain; charset=utf-8",NULL,NULL);
        char *response=NULL;
        size_t length=0U;
        vr_error error;
        int status=vr_auto_youtube_start(context->database,task_id,&response,&length,&error);
        if (status==200 && response && length) {
            const int queued=queue_response(wsi,session,200U,response);
            free(response);return queued;
        }
        free(response);
        if (status==200) status=500;
        char detail[1024];
        (void)snprintf(detail,sizeof(detail),"%s%s",
            status==404?"resource not found: ":status==409?"conflict: ":"",
            status>=500?"internal server error":error.message);
        return queue_render_management_detail(wsi,session,(unsigned int)status,detail);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "auto_youtube") == 0 &&
        strcmp(route->service,"orchestrator_api")==0) {
        if (!worker_json_content_type(wsi))
            return queue_response_with_type(wsi,session,415U,
                "Expected request with `Content-Type: application/json`",
                "text/plain; charset=utf-8",NULL,NULL);
        char *response=NULL;
        size_t length=0U;
        vr_error error;
        int status=vr_auto_youtube_post(context->database,session->request_body,
            session->request_body_length,&response,&length,&error);
        if (status==200 || status==201) {
            if (!response || !length) {free(response);return queue_response(wsi,session,500U,"{\"detail\":\"internal server error\"}");}
            const int queued=queue_response(wsi,session,(unsigned int)status,response);
            free(response);return queued;
        }
        free(response);
        char detail[1024];
        (void)snprintf(detail,sizeof(detail),"%s%s",
            status==400?"invalid input: ":status==409?"conflict: ":"",
            status>=500?"internal server error":error.message);
        return queue_render_management_detail(wsi,session,(unsigned int)status,detail);
    }
    /* After browser authentication, before either static GET reaches SQL.
     * Encoded letters pass the gateway but miss the native static router. */
    if (!strcmp(session->method, "GET") && session->raw_match != RAW_LITERAL &&
        (!strcmp(path, "/youtube/sources") || !strcmp(path, "/subtitle/agents/videos"))) {
        if (session->raw_match == RAW_ESCAPED)
            return queue_header_only(wsi, 404U, 0U, NULL, NULL);
        return queue_response(wsi, session, 404U, !strcmp(path, "/youtube/sources") ?
            "{\"detail\":\"youtube browser operation not found\"}" :
            "{\"detail\":\"subtitle browser operation not found\"}");
    }
    /* Concrete canonical YouTube GET/POST/PATCH/DELETE adapters own the
     * allowed operations. Deny remaining wildcards after browser auth;
     * never forward arbitrary decoded paths or expand raw-target trust. */
    if (!strcmp(route->service,"orchestrator_api") &&
        (!strcmp(session->method,"GET") || !strcmp(session->method,"POST") ||
         !strcmp(session->method,"PATCH") || !strcmp(session->method,"DELETE")) &&
        !strcmp(route->handler,"proxy_youtube_browser_operation"))
        return queue_response(wsi,session,HTTP_STATUS_NOT_FOUND,
                              "{\"detail\":\"youtube browser operation not found\"}");
    if (!strcmp(session->method,"GET") &&
        !strcmp(route->service,"orchestrator_api") &&
        !strcmp(route->handler,"proxy_subtitle_browser_operation") &&
        !subtitle_browser_get_allowed(path))
        return queue_response(wsi,session,404U,
            "{\"detail\":\"subtitle browser operation not found\"}");

    /* Native browser extension intentionally absent from the original
     * standalone HMAC adapter allow-list and original route inventory. */
    if (!strcmp(route->service,"orchestrator_api") &&
        !strcmp(route->handler,"proxy_subtitle_browser_operation") &&
        !strcmp(session->method,"GET") && !strcmp(path,"/subtitle/agents/videos"))
        return subtitle_broker_handler(wsi,session,context,"agent_videos");
    if (!strcmp(route->service,"orchestrator_api") &&
        !strcmp(route->handler,"proxy_subtitle_browser_operation") &&
        !strcmp(session->method,"GET") && !strcmp(path,"/subtitle/asr/runtime"))
        return subtitle_broker_handler(wsi,session,context,"asr_runtime");
    if (!strcmp(route->service,"orchestrator_api") &&
        !strcmp(route->handler,"proxy_subtitle_browser_operation") &&
        !strcmp(session->method,"GET") && !strcmp(path,"/subtitle/task_queue/settings"))
        return queue_response_with_type_allow(wsi,session,405U,
            "{\"detail\":\"Method Not Allowed\"}","application/json",NULL,NULL,"PUT");

    if (subtitle_browser_mutation_denied(route,session->method,path))
        return queue_response(wsi,session,404U,
            "{\"detail\":\"subtitle browser operation not found\"}");

    if (subtitle_agent_route(route)) return subtitle_agent_handler(wsi,session,context,path,route->handler);
    if (strcmp(route->service,"subtitle_service")==0 &&
        (strcmp(route->handler,"get_task_subtitle_quality")==0 || strcmp(route->handler,"get_task_translation_context")==0 ||
         strcmp(route->handler,"put_task_translation_context")==0))
        return subtitle_report_handler(wsi,session,context,path,strcmp(route->handler,"get_task_subtitle_quality")!=0);
    if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"get_intel_hardware_view")==0)
        return start_workdir_job(wsi,session,context,VR_FS_INTEL_HARDWARE);
    if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"list_embedding_models_for_dir")==0)
        return embedding_models_list_handler(wsi,session,context);
    if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"list_embedding_models")==0)
        return start_workdir_job(wsi,session,context,VR_FS_EMBEDDING_MODELS);
    if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"list_whisper_models")==0)
        return start_workdir_job(wsi,session,context,VR_FS_WHISPER_MODELS);
    if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"list_agent_skills_view")==0)
        return start_workdir_job(wsi,session,context,VR_FS_AGENT_SKILLS);
    if (subtitle_broker_route(route)||strcmp(route->handler,"translate_test")==0) return subtitle_broker_handler(wsi,session,context,route->handler);
    if (subtitle_asr_settings_route(route)) return subtitle_asr_settings_handler(wsi,session,context,route->handler);
    if (subtitle_asr_test_route(route)) return subtitle_asr_test_handler(wsi,session,context,route->handler);
    if (subtitle_embedding_test_route(route)) return subtitle_embedding_test_handler(wsi,session,context);
    if (subtitle_model_upload_route(route)) return subtitle_model_upload_admit(wsi,session,context);
    if (subtitle_model_download_route(route)) return subtitle_model_download_handler(wsi,session,context,route->handler);
    if (subtitle_model_delete_route(route)) return subtitle_model_delete_handler(wsi,session,context,route->handler);
    if (subtitle_model_proxy_test_route(route)) return subtitle_model_proxy_test_handler(wsi,session,context);
    if (subtitle_knowledge_rebuild_route(route)) return subtitle_knowledge_rebuild_handler(wsi,session,context);
    if (subtitle_auto_profile_route(route)) return subtitle_auto_profile_handler(wsi,session,context);
    if (subtitle_translate_settings_route(route)) return subtitle_translate_settings_handler(wsi,session,context);
    if (route == &sau_health_route)
        return start_deferred_job(wsi,session,context,true,NULL,NULL,false,false,false,false,true,false);
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        strcmp(session->method, "GET") == 0 &&
        strcmp(route->handler, "bilibili_discovery") == 0)
        return discovery_handler(wsi,session,context);
    if (route == &dubbing_setting_routes[0] || route == &dubbing_setting_routes[1] ||
        route == &dubbing_setting_routes[2]) {
        if (!worker_json_content_type(wsi)) {
            return queue_response_with_type(wsi, session, 415U,
                "Expected request with `Content-Type: application/json`", "text/plain; charset=utf-8", NULL, NULL);
        }
        return start_workdir_job(wsi, session, context,
            route == &dubbing_setting_routes[2] ? VR_FS_DUB_PROVIDER :
            route == &dubbing_setting_routes[1] ? VR_FS_DUB_MOSS_BATCH : VR_FS_DUB_BATCH);
    }
    if (!strcmp(route->service,"orchestrator_api")&&!strcmp(session->method,"PUT")&&
        !strcmp(path,"/settings/dubbing/native")) {
        if(!worker_json_content_type(wsi))
            return queue_response_with_type(wsi,session,415U,"Expected request with `Content-Type: application/json`",
                "text/plain; charset=utf-8",NULL,NULL);
        return start_workdir_job(wsi,session,context,VR_FS_DUB_ENGINE_CONTROL);
    }
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        read_method &&
        (strcmp(path, "/settings/dubbing") == 0 || strcmp(path, "/settings/dubbing/native") == 0)) {
        return start_deferred_job(wsi, session, context, false, NULL, NULL, true,
                                  strcmp(path, "/settings/dubbing") == 0, false, false, false, false);
    }
    if (strcmp(route->service,"subtitle_service")==0 && strcmp(route->handler,"remote_model_provider_models")==0)
        return remote_models_handler(wsi,session,context,path);
    if (subtitle_provider_catalog_route(route)) return subtitle_provider_catalog_handler(wsi,session,context);
    if(strcmp(route->service,"subtitle_service")==0&&strcmp(route->handler,"upsert_knowledge_item_view")==0)
        return knowledge_validate_handler(wsi,session,context);
    if (subtitle_knowledge_route(route)) return subtitle_knowledge_handler(wsi,session,context,path);
    if(strcmp(route->service,"subtitle_service")==0&&strcmp(route->handler,"import_knowledge_items_view")==0)
        return knowledge_import_admit(wsi,session,context);
    if(subtitle_dictionary_import_route(route))return dictionary_import_admit(wsi,session,context);
    if(subtitle_dictionary_promote_route(route))return dictionary_promote_preflight_handler(wsi,session,context);
    if (subtitle_dictionary_lookup_route(route)) return subtitle_dictionary_lookup_handler(wsi,session,context);
    if (subtitle_dictionary_write_route(route)) return subtitle_dictionary_write_handler(wsi,session,context,path,route->handler);
    if (subtitle_dictionary_read_route(route)) return subtitle_dictionary_handler(wsi,session,context,route->handler);
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        read_method &&
        strcmp(route->handler, "get_workdir_maintenance") == 0) {
        return start_deferred_job(wsi, session, context, false, NULL, NULL, false, false, false, false, false, false);
    }
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        read_method &&
        strcmp(route->handler, "list_social_publish_accounts") == 0) {
        return social_accounts_handler(wsi, session, context);
    }
    if (!strcmp(route->service, "orchestrator_api") && !strcmp(session->method, "POST") &&
        !strcmp(route->handler, "check_social_publish_account")) {
#ifdef VR_WITH_SAU_CHECK_PROXY
        char id[37], message[VR_HTTP_PATH_CAPACITY + 256U];
        if (!read_uuid_from_path(path, "/settings/publish/social/accounts/", "id", "/check", id, message))
            return queue_response_with_type(wsi, session, 400U, message,
                                            "text/plain; charset=utf-8", NULL, NULL);
        return start_deferred_job_impl(wsi, session, context, true, NULL, id, false, false,
                                       false, false, false, false, VR_FS_SOCIAL_ACCOUNT_CHECK, NULL, NULL);
#else
        return queue_response(wsi,session,501U,
            "{\"detail\":\"C SAU account check proxy not enabled (VR_WITH_SAU_CHECK_PROXY)\"}");
#endif
    }
    if (strcmp(route->service,"orchestrator_api")==0 && !strcmp(session->method,"DELETE") &&
        !strcmp(route->handler,"delete_social_publish_account")) {
        if (!sau_account_delete_ingress_qualified(wsi,session,context->config,false))
            return queue_response(wsi,session,501U,
                "{\"detail\":\"C SAU account deletion requires a trusted Unix ingress\"}");
        return sau_account_delete_handler(wsi,session,context,path,false);
    }
    if(!strcmp(route->service,"orchestrator_api")&&!strcmp(session->method,"POST")&&
       !strcmp(route->handler,"import_social_publish_account"))
        return sau_body_request_handler(wsi,session,context,path,false);
    if(!strcmp(route->service,"orchestrator_api")&&!strcmp(session->method,"POST")&&
       !strcmp(route->handler,"start_social_login_session"))
        return sau_body_request_handler(wsi,session,context,path,false);
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        ((read_method &&
          strcmp(route->handler, "get_social_login_session") == 0) ||
         (strcmp(session->method, "DELETE") == 0 &&
          strcmp(route->handler, "cancel_social_login_session") == 0))) {
        return social_login_session_handler(wsi, session, context, path);
    }
    if (strcmp(route->service, "subtitle_service") == 0 &&
        (strcmp(route->handler, "create_job") == 0 || strcmp(route->handler, "get_job") == 0))
        return subtitle_job_handler(wsi, session, context, path);
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "enqueue_subtitle_job") == 0)
        return subtitle_manual_action_handler(wsi, session, context, path);
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "resume_subtitle_job") == 0)
        return subtitle_resume_action_handler(wsi, session, context, path);
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "retranslate_subtitle_indices") == 0)
        return subtitle_retranslate_handler(wsi, session, context, path);
    if (strcmp(route->service, "youtube_ingest") == 0 &&
        ((strcmp(session->method, "GET") == 0 &&
          strcmp(route->handler, "list_sources") == 0) ||
         (strcmp(session->method, "POST") == 0 &&
          (strcmp(route->handler, "create_source") == 0 ||
           strcmp(route->handler, "scan_source") == 0 ||
           strcmp(route->handler, "scan_source_by_row_id") == 0 ||
           strcmp(route->handler, "start_source_scan") == 0 ||
           strcmp(route->handler, "ingest_single") == 0)) ||
         (strcmp(session->method, "PATCH") == 0 &&
          strcmp(route->handler, "patch_source") == 0) ||
         (strcmp(session->method, "DELETE") == 0 &&
          strcmp(route->handler, "delete_source") == 0))) {
        return youtube_sources_handler(wsi, session, context, route->handler);
    }
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        ((read_method &&
          strcmp(route->handler, "get_alerts") == 0) ||
         (strcmp(session->method, "POST") == 0 &&
          (strcmp(route->handler, "post_alert_report") == 0 ||
           strcmp(route->handler, "post_alert_scan") == 0 ||
           strcmp(route->handler, "acknowledge_alert") == 0 ||
           strcmp(route->handler, "resolve_alert") == 0)))) {
        return alerts_handler(wsi, session, context, path, route->handler);
    }
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        ((read_method &&
          (strcmp(route->handler, "get_ai_usage") == 0 ||
           strcmp(route->handler, "get_ai_usage_pricing") == 0)) ||
         (strcmp(session->method, "PUT") == 0 &&
          strcmp(route->handler, "put_ai_usage_pricing") == 0))) {
        return ai_usage_handler(wsi, session, context, route->handler);
    }
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        ((read_method &&
          (strcmp(route->handler, "recent_native_jobs") == 0 ||
           strcmp(route->handler, "connection") == 0)) ||
         (strcmp(session->method, "PUT") == 0 &&
          strcmp(route->handler, "update_connection") == 0))) {
        return management_handler(wsi, session, context, route->handler);
    }
    if (strcmp(route->service, "orchestrator_api") == 0 &&
        ((read_method &&
          (strcmp(route->handler, "workers") == 0 ||
           strcmp(route->handler, "enrollments") == 0 ||
           strcmp(route->handler, "executions") == 0 ||
           strcmp(route->handler, "execution") == 0 ||
           strcmp(route->handler, "protocol") == 0)) ||
         (strcmp(session->method, "POST") == 0 &&
          (strcmp(route->handler, "create_enrollment") == 0 ||
           strcmp(route->handler, "revoke_worker") == 0 ||
           strcmp(route->handler, "cancel") == 0 ||
           strcmp(route->handler, "requeue") == 0)) ||
         (strcmp(session->method, "PATCH") == 0 &&
          (strcmp(route->handler, "control_worker") == 0 ||
           strcmp(route->handler, "control_device") == 0)) ||
         (strcmp(session->method, "DELETE") == 0 &&
          strcmp(route->handler, "revoke_enrollment") == 0))) {
        return render_management_handler(wsi, session, context, path,
                                         route->handler);
    }
    if (route == &reconcile_route) {
        char id[37], message[VR_HTTP_PATH_CAPACITY + 256U];
        vr_error error;
        bool repaired;
        vr_json_payload payload = {0};
        if (!read_task_uuid_from_path(path, "/reconcile", id, message))
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST, message);
        if (!vr_task_publish_reconcile(context->database, (const char *const[]){id}, 1, &repaired, 1, &error))
            return queue_response(wsi, session, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                  "{\"detail\":\"task reconciliation failed\"}");
        vr_task_read_status result = vr_task_get_visible_json(context->database, id, &payload, &error);
        return respond_task_read(wsi, session, result, &payload);
    }
    if (read_method && strcmp(route->handler, "list_tasks") == 0) {
        return list_tasks(wsi, session, context);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "create_task") == 0) {
        return create_task(wsi, session, context);
    }
    if (read_method && strcmp(route->handler, "get_task") == 0) {
        return get_task(wsi, session, context, path);
    }
    if (strcmp(session->method, "POST") == 0 &&
        (strcmp(route->handler, "stop_task") == 0 ||
         strcmp(route->handler, "resume_stopped_task") == 0)) {
        return submit_task_control(wsi, session, context, path, route->handler);
    }
    if (strcmp(session->method, "POST") == 0 &&
        (strcmp(route->handler, "stop_all_tasks") == 0 ||
         strcmp(route->handler, "resume_all_stopped_tasks") == 0)) {
        return submit_task_control(wsi, session, context, NULL, route->handler);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "resume_recent_failed_tasks") == 0) {
        return resume_recent_failed_tasks(wsi, session, context);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "enqueue_youtube_download") == 0) {
        return enqueue_youtube_download(wsi, session, context, path);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "download_youtube") == 0) {
        return download_youtube_action(wsi, session, context, path);
    }
    if (read_method && strcmp(route->handler, "get_cached_youtube_meta") == 0) {
        return get_task_youtube_metadata(wsi, session, context, path);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "fetch_youtube_meta") == 0) {
        return post_task_youtube_metadata(wsi, session, context, path);
    }
    if (read_method && strcmp(route->handler, "get_youtube_download_progress") == 0) {
        return get_task_youtube_download_progress(wsi, session, context, path);
    }
    if (read_method && strcmp(route->handler, "list_task_assets") == 0) {
        return list_task_assets(wsi, session, context, path);
    }
    if (strcmp(session->method, "DELETE") == 0 &&
        strcmp(route->handler, "delete_task_asset") == 0) {
        return delete_task_asset(wsi, session, context, path);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "add_task_asset_to_playout") == 0) {
        return add_task_asset_to_playout(wsi, session, context, path);
    }
    if (read_method &&
        (strcmp(route->handler, "download_task_asset") == 0 ||
         strcmp(route->handler, "stream_task_asset") == 0)) {
        const char *tail = strcmp(route->handler, "download_task_asset") == 0
            ? "download" : "stream";
        return stream_task_asset(wsi, session, context, path, tail);
    }
    if (read_method && strcmp(route->handler, "list_task_subtitle_jobs") == 0) {
        return list_task_subtitle_jobs(wsi, session, context, path);
    }
    if (read_method && strcmp(route->handler, "list_task_playout_assets") == 0) {
        return list_task_playout_assets(wsi, session, context, path);
    }
    if (read_method && strcmp(route->handler, "list_converted_videos") == 0) {
        return list_converted_videos(wsi, session, context);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "retired_legacy_workflow") == 0) {
        return retired_dubbing_workflow(wsi, session, path);
    }
    if (read_method && strcmp(route->handler, "dubbing_history") == 0) {
        return list_task_dubbing_jobs(wsi, session, context, path);
    }
    if (read_method && strcmp(route->handler, "list_task_publish_jobs") == 0) {
        return list_task_publish_jobs(wsi, session, context, path);
    }
    if (read_method && strcmp(route->handler, "list_task_publish_batches") == 0) {
        return list_task_publish_batches(wsi, session, context, path);
    }
    if (read_method && strcmp(route->handler, "get_task_publish_meta") == 0) {
        return get_task_publish_meta(wsi, session, context, path);
    }
    if (strcmp(session->method, "PUT") == 0 &&
        strcmp(route->handler, "put_task_publish_meta") == 0) {
        return put_task_publish_meta(wsi, session, context, path);
    }
    if (read_method && strcmp(route->handler, "get_task_publish_review") == 0) {
        return get_task_publish_review(wsi, session, context, path);
    }
    if (read_method && strcmp(route->handler, "get_task_publish_meta_draft") == 0) {
        return get_task_publish_meta_draft(wsi, session, context, path);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "generate_task_publish_meta_draft") == 0) {
        return post_task_publish_meta_draft(wsi, session, context, path);
    }
    if(strcmp(route->service,"bilibili_publisher")==0&&strcmp(route->handler,"get_job")==0)
        return bilibili_job_handler(wsi,session,context,path);
    if(strcmp(route->service,"bilibili_publisher")==0&&
        (strcmp(route->handler,"get_auth_me")==0||strcmp(route->handler,"get_archive_types")==0))
        return bilibili_metadata_handler(wsi,session,context,strcmp(route->handler,"get_archive_types")==0);
    if (strcmp(path,"/bilibili/publish/settings")==0||strcmp(path,"/bilibili/auth/settings")==0)
        return bilibili_settings_handler(wsi,session,context,path);
    if (read_method &&
        strcmp(route->handler, "read_publish_platform_settings") == 0) {
        return publish_platform_settings(wsi, session, context, path, false);
    }
    if (strcmp(session->method, "PUT") == 0 &&
        strcmp(route->handler, "put_publish_platform_setting") == 0) {
        return publish_platform_settings(wsi, session, context, path, true);
    }
    if (read_method &&
        strcmp(route->handler, "get_storage_settings") == 0) {
        return get_storage_settings(wsi, session, context);
    }
    if (strcmp(session->method, "PUT") == 0 &&
        strcmp(route->handler, "put_storage_settings") == 0) {
        return put_storage_settings(wsi, session, context);
    }
    if (read_method &&
        strcmp(route->handler, "get_remote_api_settings_view") == 0) {
        return get_remote_api_settings(wsi, session, context);
    }
    if (read_method &&
        strcmp(route->handler, "get_publish_review_settings_view") == 0) {
        return get_publish_review_settings(wsi, session, context);
    }
    if (strcmp(session->method, "PUT") == 0 &&
        strcmp(route->handler, "put_remote_api_settings_view") == 0) {
        return put_remote_api_settings(wsi, session, context);
    }
    if (strcmp(session->method, "PUT") == 0 &&
        strcmp(route->handler, "put_publish_review_settings_view") == 0) {
        return put_publish_review_settings(wsi, session, context);
    }
    if (read_method &&
        strcmp(route->handler, "get_youtube_settings_view") == 0) {
        return get_youtube_settings(wsi, session, context);
    }
    if (strcmp(session->method, "PUT") == 0 &&
        strcmp(route->handler, "put_youtube_settings_view") == 0) {
        return put_youtube_settings(wsi, session, context);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "test_youtube_proxy") == 0) {
        return test_youtube_proxy(wsi, session, context);
    }
    if (strcmp(session->method, "POST") == 0 &&
        strcmp(route->handler, "run_youtube_home_scan_now") == 0) {
        return run_youtube_home_scan(wsi, session, context);
    }
    return queue_response(wsi, session, HTTP_STATUS_NOT_IMPLEMENTED,
                          "{\"detail\":\"C handler is not migrated yet\"}");
}

static int write_response(struct lws *wsi, vr_http_session *session) {
    unsigned char buffer[LWS_PRE + VR_HTTP_FILE_WRITE_CHUNK];
    unsigned char *payload = &buffer[LWS_PRE];
    size_t remaining;
    size_t amount;
    enum lws_write_protocol protocol;
    int result;

    if (!session->response_pending) {
        return 0;
    }
    if (session->streaming_file) {
        uint64_t file_remaining = session->file_remaining;
        size_t file_amount = file_remaining > VR_HTTP_FILE_WRITE_CHUNK
            ? VR_HTTP_FILE_WRITE_CHUNK : (size_t)file_remaining;
        size_t loaded = 0U;
        while (loaded < file_amount) {
            const ssize_t count = pread(session->file_descriptor, payload + loaded,
                                        file_amount - loaded,
                                        (off_t)(session->file_offset + (uint64_t)loaded));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return -1;
            loaded += (size_t)count;
        }
        protocol = (uint64_t)file_amount == file_remaining
            ? LWS_WRITE_HTTP_FINAL : LWS_WRITE_HTTP;
        result = lws_write(wsi, payload, file_amount, protocol);
        if (result < 0 || (size_t)result != file_amount) return -1;
        session->file_offset += (uint64_t)file_amount;
        session->file_remaining -= (uint64_t)file_amount;
        if (protocol == LWS_WRITE_HTTP_FINAL) {
            session->response_pending = false;
            reset_session(session);
            return lws_http_transaction_completed(wsi) ? -1 : 0;
        }
        return lws_callback_on_writable(wsi) < 0 ? -1 : 0;
    }
    remaining = session->response_length - session->response_offset;
    amount = remaining > VR_HTTP_WRITE_CHUNK ? VR_HTTP_WRITE_CHUNK : remaining;
    memcpy(payload, session->response + session->response_offset, amount);
    protocol = amount == remaining ? LWS_WRITE_HTTP_FINAL : LWS_WRITE_HTTP;
    result = lws_write(wsi, payload, amount, protocol);
    if (result < 0 || (size_t)result != amount) {
        return -1;
    }
    session->response_offset += amount;
    if (protocol == LWS_WRITE_HTTP_FINAL) {
        session->response_pending = false;
        bool close_early=session->dictionary_early_response;
        reset_session(session);
        if(close_early)return -1; /* never reuse a connection with rejected unread body */
        return lws_http_transaction_completed(wsi) ? -1 : 0;
    }
    return lws_callback_on_writable(wsi) < 0 ? -1 : 0;
}

static int append_request_body(struct lws *wsi, vr_http_session *session,
                               const void *input, size_t length) {
    char *resized;
    if (length > VR_HTTP_BODY_LIMIT - session->request_body_length) {
        (void)lws_return_http_status(wsi, HTTP_STATUS_REQ_ENTITY_TOO_LARGE,
                                     "request body exceeds 2 MiB");
        return -1;
    }
    if (length == 0U) {
        return 0;
    }
    resized = realloc(session->request_body, session->request_body_length + length);
    if (resized == NULL) {
        (void)lws_return_http_status(wsi, HTTP_STATUS_INTERNAL_SERVER_ERROR,
                                     "unable to buffer request");
        return -1;
    }
    memcpy(resized + session->request_body_length, input, length);
    session->request_body = resized;
    session->request_body_length += length;
    return 0;
}

static int append_remote_auto_body(struct lws *wsi, vr_http_session *session,
                                   const void *input, size_t length) {
    static const size_t remote_limit = 32U * 1024U;
    if (session->request_body_length > remote_limit) return 0;
    if (length > remote_limit - session->request_body_length) {
        vr_crypto_clear(session->request_body, session->request_body_length);
        free(session->request_body);
        session->request_body = NULL;
        /* Preserve auth and Idempotency-Key precedence before returning 413. */
        session->request_body_length = remote_limit + 1U;
        return 0;
    }
    return append_request_body(wsi, session, input, length);
}

static bool remote_auto_post_path(const vr_http_session *session) {
    const char *path;
    if (session == NULL || strcmp(session->method, "POST") != 0) return false;
    path = contract_path(session->path);
    return path != NULL && strcmp(path, "/remote/auto/youtube") == 0;
}

#include "desktop_grants.inc"

static int vr_lws_callback(struct lws *wsi, enum lws_callback_reasons reason,
                           void *user, void *input, size_t length) {
    vr_http_session *session = user;
    vr_http_context *context = lws_context_user(lws_get_context(wsi));

    switch (reason) {
    case LWS_CALLBACK_SERVER_NEW_CLIENT_INSTANTIATED:
        if (context && (!strcmp(context->service_role, "orchestrator_api") ||
                        !strcmp(context->service_role, "youtube_ingest")))
            lws_set_opaque_parent_data(wsi, calloc(1, sizeof(vr_raw_target)));
        return 0;
    case LWS_CALLBACK_HTTP_CONFIRM_UPGRADE:
        if (context && strcmp(context->service_role, "desktop_authorizer") == 0) return -1;
        if(context&&!strcmp(context->service_role,"orchestrator_api"))
            return vr_realtime_http_confirm(context->realtime,wsi);
        return 0;
    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION: {
        vr_realtime_session *rt=lws_get_opaque_user_data(wsi);
        int code=context?vr_realtime_filter(context->realtime,wsi,&rt):-1;
        if(!code)lws_set_opaque_user_data(wsi,rt);
        return code;
    }
    case LWS_CALLBACK_ESTABLISHED:
        return vr_realtime_established(wsi,lws_get_opaque_user_data(wsi));
    case LWS_CALLBACK_RECEIVE:
        return vr_realtime_receive(wsi,lws_get_opaque_user_data(wsi),input,length);
    case LWS_CALLBACK_SERVER_WRITEABLE:
        return vr_realtime_writeable(wsi,lws_get_opaque_user_data(wsi));
    case LWS_CALLBACK_CLOSED:
    case LWS_CALLBACK_WSI_DESTROY: {
        if (reason == LWS_CALLBACK_WSI_DESTROY) {
            free(lws_get_opaque_parent_data(wsi));
            lws_set_opaque_parent_data(wsi, NULL);
        }
        vr_realtime_session *rt=lws_get_opaque_user_data(wsi);
        if(rt){lws_set_opaque_user_data(wsi,NULL);vr_realtime_close(&rt);}
        return 0;
    }
    case LWS_CALLBACK_HTTP: {
        char *uri = NULL;
        int uri_length = 0;
        const int method = lws_http_get_uri_and_method(wsi, &uri, &uri_length);
        const char *method_name = http_method_name(method);
        int content_length;
        if (session == NULL || input == NULL || method < 0 || uri == NULL || uri_length <= 0) {
            return -1;
        }
        if(session->dictionary_early_response&&session->response_pending)return -1;
        reset_session(session);
        vr_raw_target *target = lws_get_opaque_parent_data(wsi);
        session->raw_match = match_target(target, uri, uri_length);
        if (target) memset(target, 0, sizeof(*target)); /* next keep-alive request */
        if ((size_t)uri_length >= sizeof(session->path)) {
            return queue_response(wsi, session, HTTP_STATUS_REQ_URI_TOO_LONG,
                                  "{\"detail\":\"URI too long\"}");
        }
        /* Paths are consumed by C string-based route matchers. The LWS
         * parser rejects encoded NUL; defend against any embedded NUL
         * reaching here instead of dispatching a truncated prefix. */
        if (memchr(uri, '\0', (size_t)uri_length) != NULL) {
            return queue_response(wsi, session, HTTP_STATUS_BAD_REQUEST,
                                  "{\"detail\":\"invalid request path\"}");
        }
        memcpy(session->path, uri, (size_t)uri_length);
        session->path[uri_length] = '\0';
        /* libwebsockets already separates literal URI arguments into
         * WSI_TOKEN_HTTP_URI_ARGS. A '?' remaining in this decoded path
         * is data (for example %3F), not a delimiter. Never truncate it:
         * doing so can dispatch a different valid mutation. */
        (void)snprintf(session->method, sizeof(session->method), "%s", method_name);
#if defined(LWS_WITH_UNIX_SOCK) && defined(LWS_WITH_CUSTOM_HEADERS)
        if (strcmp(context->service_role, "desktop_authorizer") == 0)
            return desktop_authorizer_dispatch(wsi, session, context);
#endif
        if (!strcmp(context->service_role, "orchestrator_api") &&
            (!strcmp(session->path, "/desktop/authorize") ||
             !strcmp(session->path, "/api/v1/desktop/authorize")))
            return desktop_public_authorize(wsi, session, context);
        if (strcmp(context->service_role, "orchestrator_api") == 0 && desktop_grant_path(session))
            return desktop_grant_begin(wsi, session, context);
        if (strcmp(context->service_role,"egress_gateway")==0)
            return egress_dispatch(wsi,session,context);
        /* Authenticate SAU writes before buffering their bounded JSON or
         * multipart bodies. Other SAU routes finish dispatch at headers. */
        if(!strcmp(session->method,"POST")){
            const bool native=!strcmp(context->service_role,"social_publisher");
            const bool api=!strcmp(context->service_role,"orchestrator_api");
            const char *sau_path=native?session->path:api?contract_path(session->path):NULL;
            if(native&&vr_route_path_matches("/sau/{platform}/publish",session->path)){
                session->sau_publish_request=true;
                return sau_native_dispatch(wsi,session,context);
            }
            if(api&&sau_path&&vr_route_path_matches("/settings/publish/social/accounts/{platform}",sau_path)){
                session->sau_import_request=true;
                return dispatch_request(wsi,session,context);
            }
            if(sau_path&&vr_route_path_matches(native?"/login-sessions/{platform}":
                    "/settings/publish/social/login-sessions/{platform}",sau_path)){
                session->sau_login_request=true;
                return native?sau_native_dispatch(wsi,session,context):dispatch_request(wsi,session,context);
            }
        }
        if (!strcmp(session->method,"DELETE")) {
            const bool native = !strcmp(context->service_role,"social_publisher");
            const char *path = native ? session->path :
                !strcmp(context->service_role,"orchestrator_api") ? contract_path(session->path) : NULL;
            if (path && vr_route_path_matches(native ? "/accounts/{account_id}" :
                    "/settings/publish/social/accounts/{account_id}", path)) {
                session->sau_delete_request = true;
                return native ? sau_native_dispatch(wsi,session,context) : dispatch_request(wsi,session,context);
            }
        }
        if (strcmp(context->service_role,"social_publisher")==0)
            return sau_native_dispatch(wsi,session,context);
        if (strcmp(session->method, "POST") == 0 &&
            strcmp(context->service_role, "orchestrator_api") == 0) {
            const char *normalized = contract_path(session->path);
            if (normalized && vr_route_path_matches("/render-workers/v1/executions/{id}/output", normalized)) {
                return start_worker_output_upload(wsi, session, context, normalized);
            }
            const vr_route_contract *route = normalized == NULL ? NULL :
                vr_legacy_route_find("POST", normalized);
            if (route != NULL &&
                (strcmp(route->handler, "upload_task_cover") == 0 ||
                 strcmp(route->handler, "upload_task_video") == 0)) {
                return start_task_upload(wsi, session, context,
                                         normalized, route->handler);
            }
        }
        const char *model_path = !strcmp(context->service_role,"orchestrator_api") ?
            contract_path(session->path) : !strcmp(context->service_role,"subtitle_service") ? session->path : NULL;
        if (model_path && !strcmp(model_path,"/subtitle/models/upload") && !strcmp(session->method,"POST")) {
            session->model_upload_request=true;
            return dispatch_request(wsi,session,context);
        }
        const char *dictionary_path=strcmp(context->service_role,"orchestrator_api")==0?contract_path(session->path):session->path;
        if(strcmp(session->method,"POST")==0&&dictionary_path&&(strcmp(dictionary_path,"/subtitle/dictionaries/import")==0||strcmp(dictionary_path,"/subtitle/knowledge/import")==0)&&
           (strcmp(context->service_role,"orchestrator_api")==0||strcmp(context->service_role,"subtitle_service")==0)){
            session->dictionary_request=true;
            session->knowledge_import_request=strcmp(dictionary_path,"/subtitle/knowledge/import")==0;
            return dispatch_request(wsi,session,context);
        }
        const char *bili_path = !strcmp(context->service_role,"orchestrator_api") ?
            contract_path(session->path) : !strcmp(context->service_role,"bilibili_publisher") ? session->path : NULL;
        if (bili_path && !strcmp(session->method,"POST")) {
            if (!strcmp(bili_path,VR_BILI_RECOMMEND_PATH)) session->bili_json_request = VR_BILI_JSON_RECOMMEND;
            else if (!strcmp(bili_path,"/bilibili/publish")) session->bili_json_request = VR_BILI_JSON_PUBLISH;
            if (session->bili_json_request) return dispatch_request(wsi,session,context);
        }
        content_length = lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_CONTENT_LENGTH);
        session->wait_for_body = content_length > 0;
        /* Header length counts characters. LWS sends no body completion for zero bytes. */
        if (session->wait_for_body && strcmp(session->method, "PATCH") == 0 &&
            vr_youtube_sources_mutation_path_valid(session->path) &&
            !lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_TRANSFER_ENCODING)) {
            char value[32];
            if ((size_t)content_length < sizeof(value) &&
                lws_hdr_copy(wsi, value, sizeof(value), WSI_TOKEN_HTTP_CONTENT_LENGTH) == content_length &&
                strspn(value, "0") == (size_t)content_length)
                session->wait_for_body = false;
        }
        if (!session->wait_for_body) {
            return dispatch_request(wsi, session, context);
        }
        return 0;
    }
    case LWS_CALLBACK_HTTP_BODY:
        if (session && session->sau_delete_request)
            return session->response_pending || length == 0U ? 0 : -1;
        if(session&&session->bili_json_request){
            if(session->response_pending)return 0;
            if(!session->wait_for_body||session->bili_json_body_complete||
               session->request_body_length>session->bili_json_expected||
               length>session->bili_json_expected-session->request_body_length)return -1;
            if(length)memcpy(session->request_body+session->request_body_length,input,length);
            session->request_body_length+=length;
            return 0;
        }
        if (session && session->desktop_grant_request)
            return desktop_grant_feed(wsi, session, input, length);
        if(session&&(session->sau_login_request||session->sau_publish_request||session->sau_import_request)){
            if(session->response_pending&&session->dictionary_early_response)return 0;
            if(!session->wait_for_body||session->response_pending||
               session->request_body_length>session->sau_body_expected||
               length>session->sau_body_expected-session->request_body_length)return -1;
            if(length){
                memcpy(session->request_body+session->request_body_length,input,length);
                session->request_body_length+=length;
            }
            return 0;
        }
        if(!strcmp(context->service_role,"egress_gateway")){
            if(!session||!session->wait_for_body)return 0;
            int64_t now=bili_http_now_ms();
            if(now<0||now>=session->egress_body_deadline)
                return reject_egress_body(wsi,session,408U,"{\"detail\":\"egress request body deadline exceeded\"}");
            if(session->request_body_length>session->egress_body_expected||
               length>session->egress_body_expected-session->request_body_length)
                return reject_egress_body(wsi,session,413U,"{\"detail\":\"egress request body is too large\"}");
            if(length)memcpy(session->request_body+session->request_body_length,input,length);
            session->request_body_length+=length;
            return 0;
        }
        if(!strcmp(context->service_role,"social_publisher"))return 0;
        if(session&&session->response_pending&&session->dictionary_early_response)return 0;
        if(session&&session->dictionary_stream_terminal)return session->response_pending?0:-1;
        if (session == NULL || session->response_pending) {
            return -1;
        }
        if (session->worker_upload_request) {
            if (session->worker_upload_error != 0U || session->worker_upload == NULL) return 0;
            const char *detail = NULL;
            int status = vr_worker_output_upload_feed(session->worker_upload,
                                                       input, length, &detail);
            if (status != 200) {
                session->worker_upload_error = (unsigned int)status;
                session->worker_upload_detail = detail;
                vr_worker_output_upload_abort(session->worker_upload);
                session->worker_upload = NULL;
                release_upload_reservation(session);
            }
            return 0;
        }
        if (session->task_upload_request) {
            if (session->task_upload_error != 0U || session->task_upload == NULL) return 0;
            const char *detail = NULL;
            const int status = vr_task_upload_feed(session->task_upload,
                                                    input, length, &detail);
            if (status != HTTP_STATUS_OK) {
                session->task_upload_error = (unsigned int)status;
                session->task_upload_detail = detail;
                vr_task_upload_abort(session->task_upload);
                session->task_upload = NULL;
                release_upload_reservation(session);
            }
            return 0;
        }
        if(session->model_upload_stream)return subtitle_model_upload_feed(wsi,session,input,length);
        if(session->dictionary_stream)return dictionary_large_feed(wsi,session,input,length);
        if(session->dictionary_busy_owner)return dictionary_import_feed(wsi,session,input,length);
        if (remote_auto_post_path(session))
            return append_remote_auto_body(wsi, session, input, length);
        return append_request_body(wsi, session, input, length);
    case LWS_CALLBACK_HTTP_BODY_COMPLETION:
        if (session && session->sau_delete_request) return 0;
        if(session&&session->bili_json_request){
            if(session->response_pending||session->bili_json_body_complete)return 0;
            if(!session->wait_for_body||session->request_body_length!=session->bili_json_expected)return -1;
            session->wait_for_body=false;
            session->bili_json_body_complete=true;
            lws_set_timer_usecs(wsi,LWS_SET_TIMER_USEC_CANCEL);
            return start_bili_json_job(wsi,session,context);
        }
        if (session && session->desktop_grant_request) {
            if (session->desktop_grant_body_complete ||
                (session->response_pending && session->dictionary_early_response)) return 0;
            if (!session->wait_for_body || session->response_pending) return -1;
            return desktop_grant_finish(wsi, session, context);
        }
        if(session&&(session->sau_login_request||session->sau_publish_request||session->sau_import_request)){
            if(session->response_pending&&session->dictionary_early_response)return 0;
            if(session->sau_body_complete)return 0;
            if(!session->wait_for_body||session->response_pending||
               session->request_body_length!=session->sau_body_expected)return -1;
            session->wait_for_body=false;session->sau_body_complete=true;
            bool native=!strcmp(context->service_role,"social_publisher");
            return sau_body_request_handler(wsi,session,context,
                native?session->path:contract_path(session->path),native);
        }
        if(!strcmp(context->service_role,"egress_gateway")){
            if(!session||!session->wait_for_body)return 0;
            int64_t now=bili_http_now_ms();
            if(now<0||now>=session->egress_body_deadline)
                return reject_egress_body(wsi,session,408U,"{\"detail\":\"egress request body deadline exceeded\"}");
            if(session->request_body_length!=session->egress_body_expected)
                return reject_egress_body(wsi,session,400U,"{\"detail\":\"incomplete egress request body\"}");
            session->wait_for_body=false;
            session->egress_body_complete=true;
            lws_set_timer_usecs(wsi,LWS_SET_TIMER_USEC_CANCEL);
            return start_egress_fetch(wsi,session,context);
        }
        if(!strcmp(context->service_role,"social_publisher"))return 0;
        if(session&&session->response_pending&&session->dictionary_early_response)return 0;
        if(session&&session->dictionary_stream_terminal)return session->response_pending?0:-1;
        if (session == NULL || session->response_pending) {
            return -1;
        }
        session->wait_for_body = false;
        if (session->worker_upload_request) {
            return finish_worker_output_upload(wsi, session);
        }
        if (session->task_upload_request) {
            return finish_task_upload(wsi, session);
        }
        if(session->model_upload_stream)return subtitle_model_upload_complete(wsi,session);
        if(session->dictionary_stream)return dictionary_large_finish(wsi,session);
        if(session->dictionary_busy_owner){session->dictionary_body_complete=true;return dictionary_import_finish(wsi,session,context);}
        return dispatch_request(wsi, session, context);
    case LWS_CALLBACK_HTTP_WRITEABLE:
        return session == NULL ? -1 : write_response(wsi, session);
    case LWS_CALLBACK_TIMER:
        if (session == NULL) return 0;
        if(lws_get_opaque_user_data(wsi))return vr_realtime_timer(wsi,lws_get_opaque_user_data(wsi));
        if (session->ticket) {
            vr_executor_cancel(session->ticket);
            session->ticket = NULL;
            if (session->control_pending) {
                session->control_pending = false;
                /* Cancellation skips queued work, but a COMMIT may precede
                 * cancellation of the readback. Never replay the mutation. */
                return queue_response(wsi, session, 504U,
                    "{\"detail\":\"task control deadline exceeded; check task state before retrying\"}");
            }
            return queue_response(wsi, session, 504U, "{\"detail\":\"read deadline exceeded\"}");
        }
        if (session->completed_control) {
            struct task_control_job *job = session->completed_control;
            session->completed_control = NULL;
            int rc = respond_task_control(wsi, session, job);
            clear_task_control(job);
            return rc;
        }
        if (session->completed_worker) {
            struct completion_job *job = session->completed_worker;
            session->completed_worker = NULL;
            int rc = worker_reply(wsi, session, job->code, job->response);
            job->response = NULL;
            clear_completion(job);
            return rc;
        }
        if (session->completed_read) {
            struct task_read_job *job = session->completed_read;
            session->completed_read = NULL;
            int rc = job->kind == READY_PROBE && !job->payload.data
                ? queue_response(wsi, session, 503U, "{\"status\":\"unavailable\"}")
                : respond_task_read(wsi, session, job->result, &job->payload);
            clear_task_read(job);
            return rc;
        }
        if(session->egress_body_expected&&session->wait_for_body)
            return reject_egress_body(wsi,session,408U,"{\"detail\":\"egress request body deadline exceeded\"}");
        if(session->bili_json_request&&session->wait_for_body){
            session->wait_for_body=false;
            return queue_response(wsi,session,408U,"{\"detail\":\"Bilibili JSON request body deadline exceeded\"}");
        }
        if (session->bili_job != NULL) return poll_bili_job(wsi, session);
        if (session->queue_job != NULL) return poll_queue_job(wsi, session);
        if(session->model_upload_stream)return subtitle_model_upload_poll(wsi,session);
        if(session->dictionary_stream)return dictionary_large_poll(wsi,session);
        if(session->dictionary_busy_owner)return -1;
        return poll_workdir_job(wsi, session);
    case LWS_CALLBACK_HTTP_DROP_PROTOCOL:
    case LWS_CALLBACK_CLOSED_HTTP:
        if (session != NULL) {
            reset_session(session);
        }
        return 0;
    default:
        return lws_callback_http_dummy(wsi, reason, user, input, length);
    }
}

/* Private signed-enum ABI verified against LWS 4.3.5. Never change the
 * parser's input, consumption count, return code or client-side parsing. */
extern int __real_lws_parse(struct lws *, unsigned char *, int *);
int __wrap_lws_parse(struct lws *wsi, unsigned char *buf, int *len) {
    const struct lws_protocols *protocol = lws_get_protocol(wsi);
    if (protocol && protocol->callback == vr_lws_callback) {
        vr_raw_target *target = lws_get_opaque_parent_data(wsi);
        if (target) observe_target(target, buf, *len);
    }
    return __real_lws_parse(wsi, buf, len);
}

/* Opt-in filesystem listener. The role owner and root are trusted; the
 * gate group gets connect/search, never directory write. No client can
 * substitute a path component through a symlink or writable ancestor. */
static bool uds_ancestor_ok(const struct stat *st) {
    return S_ISDIR(st->st_mode) &&
        (st->st_uid==0U || st->st_uid==geteuid()) &&
        (st->st_mode&0022U)==0U;
}
static bool uds_no_acl_fd(int fd,const char *name) {
    return fgetxattr(fd,name,NULL,0)<0&&(errno==ENODATA||errno==EOPNOTSUPP);
}
static bool uds_no_acl_path(const char *path) {
    return lgetxattr(path,"system.posix_acl_access",NULL,0)<0&&
        (errno==ENODATA||errno==EOPNOTSUPP);
}
static bool uds_empty_directory(int fd) {
    /* Use an independent directory open; a dup shares readdir offset
     * and could leave a later emptiness check accidentally at EOF. */
    int copy=openat(fd,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(copy<0)return false;
    DIR *dir=fdopendir(copy);
    if(!dir){(void)close(copy);return false;}
    bool empty=true;struct dirent *entry;
    errno=0;
    while((entry=readdir(dir))!=NULL){
        if(strcmp(entry->d_name,".")&&strcmp(entry->d_name,"..")){empty=false;break;}
    }
    if(errno)empty=false;
    if(closedir(dir)!=0)empty=false;
    return empty;
}
static int uds_open_parent(const char *path,vr_error *error) {
    if(!vr_config_socket_path_valid(path)||geteuid()==0U||getegid()==0U)goto invalid;
    char copy[sizeof(((struct sockaddr_un *)0)->sun_path)];
    memcpy(copy,path,strlen(path)+1U);
    int fd=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0)goto invalid;
    struct stat st;
    if(fstat(fd,&st)!=0||!uds_ancestor_ok(&st))goto close_invalid;
    char *segment=copy+1,*slash=NULL;
    while((slash=strchr(segment,'/'))!=NULL){
        *slash='\0';
        int next=openat(fd,segment,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        if(next<0)goto close_invalid;
        (void)close(fd);fd=next;
        if(fstat(fd,&st)!=0||!uds_ancestor_ok(&st))goto close_invalid;
        segment=slash+1;
    }
    if(st.st_uid!=geteuid()||st.st_gid!=getegid()||
       (st.st_mode&07777U)!=0750U||
       !uds_no_acl_fd(fd,"system.posix_acl_access")||
       !uds_no_acl_fd(fd,"system.posix_acl_default")||
       flock(fd,LOCK_EX|LOCK_NB)!=0)goto close_invalid;
    /* Hold the dedicated directory lock for this listener's lifetime so
     * cooperating starts cannot race LWS's socket creation/unlink. Fail
     * closed even for a stale socket or dangling symlink. */
    if(fstatat(fd,segment,&st,AT_SYMLINK_NOFOLLOW)==0||errno!=ENOENT||
       !uds_empty_directory(fd))goto close_invalid;
    return fd;
close_invalid:
    (void)close(fd);
invalid:
    vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,
        "exclusive HTTP socket requires nonroot role identity, trusted real ancestors, exclusive empty ACL-free owner/group 0750 parent and absent socket path");
    return -1;
}
static bool uds_parent_mode(int fd,mode_t mode) {
    struct stat st;
    return fchmod(fd,mode)==0&&fstat(fd,&st)==0&&S_ISDIR(st.st_mode)&&
        st.st_uid==geteuid()&&st.st_gid==getegid()&&(st.st_mode&07777U)==mode&&
        uds_no_acl_fd(fd,"system.posix_acl_access")&&uds_no_acl_fd(fd,"system.posix_acl_default");
}
static void uds_restore_empty(int fd) {
    /* After a failed startup, restore shared traversal only when no
     * residual entry exists. Otherwise leave private for administrator
     * inspection; a stale path or interrupted startup is not repaired. */
    if(uds_empty_directory(fd)&&uds_parent_mode(fd,0750))return;
    (void)uds_parent_mode(fd,0700);
}
static bool uds_owned_socket(const struct stat *st) {
    return S_ISSOCK(st->st_mode)&&st->st_uid==geteuid()&&st->st_gid==getegid();
}
static bool same_inode(const struct stat *a,const struct stat *b) {
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino;
}
static bool uds_publish(int fd,const char *path,struct stat *owned,vr_error *error) {
    const char *leaf=strrchr(path,'/')+1;
    struct stat first,absolute,last;
    /* LWS 4.3.5 unconditionally chmods a bound UDS to 0660 inside
     * context creation. Parent is hidden at 0700 while we verify the
     * socket; the gate cannot traverse it yet. */
    if(fstatat(fd,leaf,&first,AT_SYMLINK_NOFOLLOW)!=0||!uds_owned_socket(&first)||
       ((first.st_mode&07777U)!=0700U&&(first.st_mode&07777U)!=0600U&&
        (first.st_mode&07777U)!=0660U)||
       lstat(path,&absolute)!=0||!same_inode(&first,&absolute)||!uds_no_acl_path(path)||
       fchmodat(fd,leaf,0660,AT_SYMLINK_NOFOLLOW)!=0||
       fstatat(fd,leaf,&last,AT_SYMLINK_NOFOLLOW)!=0||!uds_owned_socket(&last)||
       !same_inode(&first,&last)||(last.st_mode&07777U)!=0660U||
       lstat(path,&absolute)!=0||!same_inode(&last,&absolute)||!uds_no_acl_path(path)){
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to verify and publish exclusive HTTP filesystem socket");
        return false;
    }
    *owned=last;return true;
}
static void uds_cleanup(int fd,const char *path,const struct stat *owned) {
    const char *leaf=strrchr(path,'/')+1;
    struct stat current;
    /* LWS may remove the socket at destruction. If it did not, remove
     * only the exact verified inode in the still-open trusted parent. */
    if(fstatat(fd,leaf,&current,AT_SYMLINK_NOFOLLOW)==0&&uds_owned_socket(&current)&&
       same_inode(&current,owned))(void)unlinkat(fd,leaf,0);
}

static void wake_http(void *ctx) { lws_cancel_service(ctx); }

int vr_http_server_run(const vr_config *config, vr_db_pool *database,
                       const char *service_role, vr_error *error) {
    static const struct lws_protocols protocols[] = {
        {"http", vr_lws_callback, sizeof(vr_http_session), 0U, 0U, NULL, 0U},
        {NULL, NULL, 0U, 0U, 0U, NULL, 0U},
    };
    struct lws_context_creation_info info;
    struct lws_context *context;
    struct sigaction action;
    /* API-only owners start as NULL for every role and share the teardown. */
    vr_http_context http_context = {
        .config = config,
        .database = database,
        .service_role = service_role,
    };
    vr_http_bili_state bili_state;
    vr_http_queue_state queue_state;
    char service_token[68];
    int service_result = 0;
    int uds_parent=-1;
    struct stat uds_socket;

    if (config == NULL || service_role == NULL ||
        (database == NULL && strcmp(service_role,"egress_gateway") != 0)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "HTTP server config and database are required");
        return -1;
    }
    vr_error_clear(error);
    if (!sau_account_delete_config_valid(config,service_role,error)) return -1;
    const bool desktop_authorizer = strcmp(service_role, "desktop_authorizer") == 0;
    if (desktop_authorizer) {
#if defined(LWS_WITH_UNIX_SOCK) && defined(LWS_WITH_CUSTOM_HEADERS)
        if (!config->http_socket_path || config->bind_port != 0U || config->bind_host[0] ||
            config->desktop_proxy_uid == 0U || config->desktop_proxy_uid == UINT32_MAX ||
            config->desktop_proxy_uid == (uint32_t)geteuid()) {
            vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
                "desktop authorizer requires an exclusive Unix socket and a distinct nonroot proxy UID");
            return -1;
        }
#else
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION,
            "desktop authorizer requires libwebsockets Unix sockets and custom header support");
        return -1;
#endif
    }
    if (!desktop_authorizer && strcmp(service_role, "orchestrator_api") != 0 &&
        !vr_auth_internal_service_token(config, service_token,
                                        sizeof(service_token), error)) {
        return -1;
    }
    vr_crypto_clear(service_token, sizeof(service_token));
    atomic_init(&http_context.workdir_inflight, 0U);
    atomic_init(&http_context.download_inflight, 0U);
    for (size_t i=0;i<VR_MANUAL_DOWNLOAD_INFLIGHT_LIMIT;++i)
        atomic_init(&http_context.download_active[i],false);
    atomic_init(&http_context.source_io_inflight, 0U);
    atomic_init(&http_context.model_download_inflight, 0U);
    atomic_init(&http_context.model_upload_inflight, 0U);
    atomic_init(&http_context.dictionary_import_busy,false);
    atomic_init(&http_context.knowledge_import_busy,false);
    atomic_init(&bili_state.inflight,0U);
    atomic_init(&bili_state.recommend_inflight,0U);
    atomic_init(&bili_state.stopping,false);
    http_context.bili_state=&bili_state;
    atomic_init(&http_context.social_accounts_inflight, 0U);
    atomic_init(&queue_state.inflight,0U);atomic_init(&queue_state.stopping,false);
    http_context.queue_state=&queue_state;
    atomic_init(&http_context.dubbing_status_inflight, 0U);
    atomic_init(&http_context.discovery_inflight, 0U);
    atomic_init(&http_context.bili_publish_inflight, 0U);
    atomic_init(&http_context.task_publish_inflight, 0U);
    atomic_init(&http_context.resource_inflight, 0U);
    atomic_init(&http_context.overview_inflight, 0U);
    atomic_init(&http_context.storage_settings_inflight, 0U);
    memset(&info, 0, sizeof(info));
    info.port = (int)config->bind_port;
    info.iface = config->bind_host;
    info.protocols = protocols;
    info.user = &http_context;
    info.uid = (uid_t)-1;
    info.gid = (gid_t)-1;
    info.options = LWS_SERVER_OPTION_VALIDATE_UTF8;
    if (desktop_authorizer) info.max_http_header_data = 32768U;
    if(config->http_socket_path){
        if(config->bind_port!=0U||config->bind_host[0]!='\0'){
            vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"exclusive HTTP filesystem socket cannot also bind TCP");
            return -1;
        }
#ifdef LWS_WITH_UNIX_SOCK
        info.options|=LWS_SERVER_OPTION_UNIX_SOCK;
        info.iface=config->http_socket_path;
        info.port=0;
#else
        vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,"libwebsockets filesystem socket support is unavailable");
        return -1;
#endif
    }

    /* A stop delivered during listener creation must not be lost by
     * resetting the flag after bind/publication. */
    vr_stop_requested=0;
    memset(&action, 0, sizeof(action));
    action.sa_handler = request_stop;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) != 0 || sigaction(SIGTERM, &action, NULL) != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to install HTTP shutdown signal handlers");
        return -1;
    }
    if (pthread_mutex_init(&queue_state.db_lane,NULL)!=0) {
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to initialize queue service");
        return -1;
    }
    lws_set_log_level(LLL_ERR | LLL_WARN, NULL);
    if(config->http_socket_path){
        uds_parent=uds_open_parent(config->http_socket_path,error);
        if(uds_parent<0){
            (void)pthread_mutex_destroy(&queue_state.db_lane);
            return -1;
        }
        if(!uds_parent_mode(uds_parent,0700)){
            uds_restore_empty(uds_parent);
            (void)close(uds_parent);
            vr_error_set(error,VR_ERROR_INTERNAL,"unable to hide exclusive HTTP socket parent");
            (void)pthread_mutex_destroy(&queue_state.db_lane);
            return -1;
        }
    }
    /* Role startup is single-threaded before the HTTP event loop and
     * deferred jobs. Restore its original umask immediately after bind,
     * even on failure. Never retry with a TCP listener. */
    mode_t saved_umask=0;
    if(uds_parent>=0)saved_umask=umask(0077);
    context = lws_create_context(&info);
    if(uds_parent>=0)(void)umask(saved_umask);
    if (context == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to create libwebsockets context");
        if(uds_parent>=0){
            uds_restore_empty(uds_parent);
            (void)close(uds_parent);
        }
        (void)pthread_mutex_destroy(&queue_state.db_lane);
        return -1;
    }
    if(uds_parent>=0){
        if(vr_stop_requested){
            lws_context_destroy(context);
            uds_restore_empty(uds_parent);
            (void)close(uds_parent);
            (void)pthread_mutex_destroy(&queue_state.db_lane);
            return 0;
        }
        if(!uds_publish(uds_parent,config->http_socket_path,&uds_socket,error)){
            lws_context_destroy(context);
            uds_restore_empty(uds_parent);
            (void)close(uds_parent);
            (void)pthread_mutex_destroy(&queue_state.db_lane);
            return -1;
        }
        if(!uds_parent_mode(uds_parent,0750)){
            (void)uds_parent_mode(uds_parent,0700);
            lws_context_destroy(context);
            uds_cleanup(uds_parent,config->http_socket_path,&uds_socket);
            uds_restore_empty(uds_parent);
            (void)close(uds_parent);
            vr_error_set(error,VR_ERROR_INTERNAL,"unable to publish exclusive HTTP socket parent");
            (void)pthread_mutex_destroy(&queue_state.db_lane);
            return -1;
        }
    }

    vr_upload_pool uploads = {.lock = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER};
    atomic_init(&uploads.admitted, 0U);
    http_context.uploads = &uploads;
    if(!strcmp(service_role,"orchestrator_api")){
        http_context.overview=vr_overview_create(database,config->worker_count);
        http_context.resources=vr_resource_runtime_create(config->storage_root);
        http_context.realtime=vr_realtime_create(config,database,http_context.resources);
    }
    http_context.executor = vr_executor_create(wake_http, context);
    if (!http_context.executor) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to start HTTP executor");
        service_result = -1;
    }
    while (http_context.executor && !vr_stop_requested) {
        service_result = lws_service(context, 250);
        vr_executor_complete(http_context.executor);
        if (service_result < 0) {
            vr_error_set(error, VR_ERROR_INTERNAL, "libwebsockets event loop failed");
            break;
        }
    }
    atomic_store(&bili_state.stopping,true);
    atomic_store(&queue_state.stopping,true);
    vr_executor_stop(http_context.executor);
    lws_context_destroy(context);
    vr_executor_destroy(http_context.executor);
    /* Session reset aborts partial bodies. Drain completed bodies while DB
     * and storage are still alive, including those whose sockets closed. */
    pthread_mutex_lock(&uploads.lock);
    uploads.stopping = true;
    pthread_cond_broadcast(&uploads.ready);
    pthread_mutex_unlock(&uploads.lock);
    for (size_t i = 0; i < uploads.nthreads; ++i) pthread_join(uploads.threads[i], NULL);
    pthread_cond_destroy(&uploads.ready);
    pthread_mutex_destroy(&uploads.lock);
    if(uds_parent>=0){
        uds_cleanup(uds_parent,config->http_socket_path,&uds_socket);
        if(!uds_empty_directory(uds_parent)){
            (void)uds_parent_mode(uds_parent,0700);
            vr_error_set(error,VR_ERROR_INTERNAL,"exclusive HTTP socket directory not empty after shutdown");
            service_result=-1;
        }
        (void)close(uds_parent);
    }
    /* Context destruction cancels every deferred job. Keep DB and stack alive until all drain. */
    while (atomic_load(&http_context.download_inflight) != 0U ||
           atomic_load(&http_context.source_io_inflight) != 0U ||
           atomic_load(&http_context.model_download_inflight) != 0U ||
           atomic_load(&http_context.model_upload_inflight) != 0U ||
           atomic_load(&http_context.workdir_inflight) != 0U ||
           atomic_load(&bili_state.inflight) != 0U ||
           atomic_load(&bili_state.recommend_inflight) != 0U ||
           atomic_load(&http_context.social_accounts_inflight) != 0U ||
           atomic_load(&queue_state.inflight) != 0U ||
           atomic_load(&http_context.dubbing_status_inflight) != 0U ||
           atomic_load(&http_context.discovery_inflight) != 0U ||
           atomic_load(&http_context.bili_publish_inflight) != 0U ||
           atomic_load(&http_context.task_publish_inflight) != 0U ||
           atomic_load(&http_context.resource_inflight) != 0U ||
           atomic_load(&http_context.overview_inflight) != 0U ||
           atomic_load(&http_context.storage_settings_inflight) != 0U) {
        const struct timespec delay = {.tv_nsec = 20000000L};
        (void)nanosleep(&delay, NULL);
    }
    vr_realtime_destroy(http_context.realtime);
    vr_overview_destroy(http_context.overview);
    vr_resource_runtime_destroy(http_context.resources);
    (void)pthread_mutex_destroy(&queue_state.db_lane);
    vr_bilibili_discovery_cleanup();
    return service_result < 0 ? -1 : 0;
}
