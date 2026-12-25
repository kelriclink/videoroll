#ifndef VIDEOROLL_SUBTITLE_KNOWLEDGE_TERM_H
#define VIDEOROLL_SUBTITLE_KNOWLEDGE_TERM_H
#include "videoroll/db.h"
#include "videoroll/subtitle_embedding_vector.h"
#include <stdatomic.h>
#include <stdint.h>
/* Dormant shared term upsert contract. The caller owns each string field
 * and transaction; write_no_vector never commits or calls a model. */
typedef enum {
    VR_KNOWLEDGE_TERM_DICTIONARY_DEDUPE, /* dictionary promote always dedupes, no advisory */
    VR_KNOWLEDGE_TERM_ADVISORY_DEDUPE    /* generic create dedupes nonempty only, advisory lock */
} vr_knowledge_term_policy;
typedef struct {
    char *kind,*term,*normalized,*translation,*target_lang,*domain,*aliases_json;
    char *title,*content,*description,*sources_json,*status,*created_by;
    double confidence;
    /* Only populated by the dormant full-write extractor. Raw before trim. */
    char *embedding_text;size_t embedding_text_length;char embedding_text_hash[65];
} vr_knowledge_term_row;
void vr_knowledge_term_row_clear(vr_knowledge_term_row *row);
char *vr_knowledge_term_trim(const char *text,size_t length);
char *vr_knowledge_term_normalize(const char *term);
char *vr_knowledge_term_aliases_json(const char *raw,vr_error *error);
/* Generic Rust Upsert DTO + gate + semantic validation + normalized row.
 * On success kind may be document, but no-vector write accepts only term. */
int vr_knowledge_term_prepare(const char *raw,size_t length,vr_knowledge_term_row *row,
                              const char **detail,vr_error *error);
int vr_knowledge_item_prepare_embedding(const char *raw,size_t length,vr_knowledge_term_row *row,
                              const char **detail,vr_error *error);
/* New dormant vector-aware bind; caller owns tx, no commit/model call.
 * A NULL vector is a qualified openai term fallback only. */
int vr_knowledge_item_write_embedding(vr_db_transaction *tx,const vr_knowledge_term_row *row,
    vr_knowledge_term_policy policy,const vr_embedding_vector *vector,const char *model_key,
    const char *hash,const atomic_bool *cancelled,int64_t deadline,char id[37],vr_error *error);
/* Existing settings row SHARE lock. Returns only nonsecret rag_domain and
 * eligibility from SQL, no raw key/URL, env secret presence => 501. */
int vr_knowledge_no_key_config(vr_db_transaction *tx,char **domain,vr_error *error);
int64_t vr_knowledge_term_now_ms(void);
bool vr_knowledge_term_active(const atomic_bool *cancelled,int64_t deadline);
int vr_knowledge_term_write_no_vector(vr_db_transaction *tx,const vr_knowledge_term_row *row,
                        vr_knowledge_term_policy policy,const atomic_bool *cancelled,int64_t deadline,
                        char id[37],vr_error *error);
#endif
