#ifndef VIDEOROLL_DICTIONARY_IMPORT_CORE_H
#define VIDEOROLL_DICTIONARY_IMPORT_CORE_H
#include "videoroll/error.h"
#include "videoroll/db.h"
#include <stdbool.h>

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
#endif
