#ifndef VIDEOROLL_DICTIONARY_IMPORT_CORE_H
#define VIDEOROLL_DICTIONARY_IMPORT_CORE_H
#include "videoroll/error.h"
#include "videoroll/db.h"
#include <stdbool.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#define VR_DICTIONARY_MULTIPART_MAX (3U*1024U*1024U)

#define VR_DICTIONARY_CORE_FILE_MAX (2U*1024U*1024U)
#define VR_DICTIONARY_CORE_DRAFT_MAX 16384U
/* Inactive bounded pure parser. CEDICT/cc-cedict, JSONL/wiktextract, CSV/ECDICT,
 * TSV/tab and TMX/TBX (no DTD/entity definitions).
 * No file/network/DB, unsupported format fails closed. Returns owned JSON
 * array of original Draft fields, not a completed import or durable receipt. */
bool vr_dictionary_import_parse_core(const char *format,const unsigned char *bytes,size_t length,
                                      const char *source_lang,const char *target_lang,const char *domain,
                                      char **draft_json,vr_error *error);
/* Inactive configuration contract: actual original form keys and defaults,
 * fields is a bounded string-valued JSON object, result adds safe_filename.
 * Rejects NUL instead of allowing later PostgreSQL text truncation. */
bool vr_dictionary_import_config_core(const char *fields,size_t fields_length,const char *filename,
                                     char **config_json,vr_error *error);
/* Inactive internal persistence core. Caller must already own the exact
 * durable archived bytes at a generated safe path. This function stores
 * that path but does not open/delete/create any file, even on rollback or
 * uncertain commit. Auth/multipart/archive ownership are not yet wired. */
bool vr_dictionary_import_persist_core(vr_db_pool *db,const char *fields,size_t fields_length,
                      const char *filename,const char *trusted_archive_path,const unsigned char *bytes,size_t length,
                      char **response,vr_error *error);
/* Bounded partial multipart HTTP worker: body and boundary are already
 * authenticated/limited by reactor admission. All FS/DB work off reactor. */
/* Shared header validation for the first field of a model upload. */
int vr_multipart_model_file_header(const char *headers, size_t length, const char **detail);
bool vr_dictionary_import_boundary(const char *media,char boundary[71]);
int vr_dictionary_import_http_core(vr_db_pool *db,pthread_mutex_t *lane,const char *boundary,
                                   const char *body,size_t length,const atomic_bool *cancelled,char **response,vr_error *error);
/* Dormant caller-owned regular archive fd, no path or DB. Sequential row
 * callback is borrowed for call only; false after earlier rows requires
 * caller rollback, not a partial successful import. fd offset unchanged. */
#define VR_DICTIONARY_STREAM_FILE_MAX (512ULL*1024ULL*1024ULL)
#define VR_DICTIONARY_STREAM_LINE_MAX (4U*1024U*1024U)
typedef bool (*vr_dictionary_draft_visitor)(const char *json,size_t length,void *context,vr_error *error);
bool vr_dictionary_import_stream_lines_fd(int fd,const char *format,const char *source_lang,const char *target_lang,
                         const char *domain,vr_dictionary_draft_visitor visitor,void *context,
                         const atomic_bool *cancelled,uint64_t *emitted,vr_error *error);
/* Dormant streaming counterpart for delimited records, same fd/callback
 * ownership and atomic caller rollback requirement. 4MiB raw record cap
 * (including embedded newlines) and 4096-column budget, no total row cap. */
#define VR_DICTIONARY_STREAM_RECORD_MAX (4U*1024U*1024U)
bool vr_dictionary_import_stream_delimited_fd(int fd,const char *format,const char *source_lang,const char *target_lang,
                         const char *domain,vr_dictionary_draft_visitor visitor,void *context,
                         const atomic_bool *cancelled,uint64_t *emitted,vr_error *error);
/* Dormant XML regular-fd stream; original 64MiB file cap, bounded
 * outer concept (4MiB text/65536 events), DTD forbidden, per-row visitor.
 * A late error may follow emitted rows: discard/rollback on false. */
#define VR_DICTIONARY_STREAM_XML_MAX (64ULL*1024ULL*1024ULL)
bool vr_dictionary_import_stream_xml_fd(int fd,const char *format,const char *source_lang,const char *target_lang,
                         const char *domain,vr_dictionary_draft_visitor visitor,void *context,
                         const atomic_bool *cancelled,uint64_t *emitted,vr_error *error);
/* Dormant transaction receiver for all ten streaming formats (XML 64MiB cap). Caller
 * owns durable archive fd/path and trusted receipt SHA256+size from receive;
 * verifies fd identity/hash, does not open/delete any path. One transaction,
 * no aggregate, no route activation; rollback all on late parse/cancel. */
bool vr_dictionary_import_persist_stream_fd(vr_db_pool *db,pthread_mutex_t *lane,const atomic_bool *cancelled,
                      const char *fields,size_t fields_length,const char *filename,const char *trusted_archive_path,
                      int archive_fd,uint64_t expected_size,const char *expected_sha,char **response,vr_error *error);
/* Dormant incremental multipart receive. Feed only on worker/caller thread,
 * never HTTP reactor. Root is trusted configuration; cancellation pointer
 * must outlive stream finish/abort; canonical framing,
 * 512MiB file/513MiB body, <=128 fields, 8KiB field/header bounds. */
#define VR_DICTIONARY_STREAM_MULTIPART_MAX (VR_DICTIONARY_STREAM_FILE_MAX+1024ULL*1024ULL)
typedef struct vr_dictionary_upload_stream vr_dictionary_upload_stream;
typedef struct {
    int fd;char *filename,*fields_json,*archive_path;uint64_t size;char sha256[65];
} vr_dictionary_stream_receipt;
int vr_dictionary_upload_stream_begin(const char *media,const char *configured_root,const atomic_bool *cancelled,
                                       vr_dictionary_upload_stream **stream,vr_error *error);
int vr_dictionary_upload_stream_feed(vr_dictionary_upload_stream *stream,const void *data,size_t length,vr_error *error);
/* finish consumes stream, publishes only valid complete receive, returns
 * owned readonly pinned fd and generated path/receipt. Free closes fd and
 * memory, never deletes the valid archive even after later config/SQL error. */
int vr_dictionary_upload_stream_finish(vr_dictionary_upload_stream **stream,vr_dictionary_stream_receipt **receipt,vr_error *error);
bool vr_dictionary_upload_stream_abort(vr_dictionary_upload_stream **stream,vr_error *error);
void vr_dictionary_stream_receipt_free(vr_dictionary_stream_receipt *receipt);
/* Worker-only HTTP result for the existing authenticated streaming importer.
 * A successful receive must supply its exact internally owned receipt;
 * valid archives retained even when configuration/parser/SQL later fails. */
int vr_dictionary_import_stream_http_result(vr_db_pool *db,pthread_mutex_t *lane,
    const atomic_bool *cancelled,int status,const vr_dictionary_stream_receipt *receipt,
    char **response,vr_error *error);

/* B194 unminted independent archive/DB worker authority; no constructor.
 * Known archive is never rolled back on config or transaction failure.
 * Each operation reports private evidence, not a wire response. Retain
 * opaque stream for unknown or confirmed archive until owner acknowledges;
 * release refuses uncertainty. All normal builds remain hard-held. */
typedef struct vr_dictionary_import_owner vr_dictionary_import_owner;
typedef struct vr_dictionary_owned_stream vr_dictionary_owned_stream;
typedef struct {bool archive_confirmed,commit_confirmed,uncertain;} vr_dictionary_owned_evidence;
int vr_dictionary_owned_begin(const vr_dictionary_import_owner *,vr_db_pool *,pthread_mutex_t *,
    const char *media,int64_t deadline_ms,const atomic_bool *,const atomic_bool *,
    vr_dictionary_owned_stream **,vr_error *);
int vr_dictionary_owned_feed(vr_dictionary_owned_stream *,const void *,size_t,vr_error *);
int vr_dictionary_owned_finish(vr_dictionary_owned_stream *,char **response,vr_error *);
bool vr_dictionary_owned_abort(vr_dictionary_owned_stream **,vr_error *);
vr_dictionary_owned_evidence vr_dictionary_owned_state(const vr_dictionary_owned_stream *);
bool vr_dictionary_owned_release(vr_dictionary_owned_stream **,vr_error *);

/* Shared read-only canonical multipart field visitor. Existing dictionary
 * importer is unchanged. Callback receives borrowed spans, no file writes.
 * Non-200 callback status is terminal; malformed framing returns 400. */
typedef int (*vr_multipart_field_visitor)(void *context,const char *name,const char *filename,
                                          bool filename_present,const char *bytes,size_t length);
int vr_multipart_visit_fields(const char *boundary,const char *body,size_t length,size_t max_body,
                              const atomic_bool *cancelled,vr_multipart_field_visitor visit,void *context);
/* Same ordered bounded multipart visitor, stricter canonical SAU subset:
 * exactly one boundary parameter, explicit name, no duplicate/unknown
 * disposition params or part headers except singleton ordinary Content-Type.
 * Rejection of broader MIME grammar is a hold, not general parser parity. */
bool vr_multipart_boundary_strict(const char *media,size_t length,char boundary[71]);
int vr_multipart_visit_fields_strict(const char *boundary,const char *body,size_t length,size_t max_body,
    const atomic_bool *cancelled,vr_multipart_field_visitor visit,void *context);

/* Shared csv-core-compatible bounded memory reader, UTF-8 input already
 * validated by caller. Borrowed fields valid only during callback. */
typedef struct {const char *data;size_t length;} vr_csv_field_view;
typedef int (*vr_csv_record_visitor)(void *context,const vr_csv_field_view *fields,size_t count,size_t record_index);
int vr_csv_visit_records(const char *bytes,size_t length,const atomic_bool *cancelled,
                         vr_csv_record_visitor visit,void *context);
#endif
