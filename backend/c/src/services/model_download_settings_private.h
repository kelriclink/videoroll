#ifndef VR_MODEL_DOWNLOAD_SETTINGS_PRIVATE_H
#define VR_MODEL_DOWNLOAD_SETTINGS_PRIVATE_H
/* Internal source-only helper. Included only under absent model download
 * execution gates; no exported callable DB adapter or global config read. */
#include "videoroll/db.h"
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
typedef enum {MD_CFG_OK,MD_CFG_HELD,MD_CFG_IO,MD_CFG_CANCELED,MD_CFG_UNCERTAIN} md_cfg_result;
static bool md_cfg_live(int64_t deadline,const atomic_bool *cancel){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return false;
    int64_t now=(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
    return now>=0&&now<deadline&&(!cancel||!atomic_load(cancel));
}
static bool md_cfg_lane(pthread_mutex_t *lane,int64_t deadline,const atomic_bool *cancel){
    if(!lane)return false;
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return false;
    int64_t now=(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
    if(deadline>now+3000)deadline=now+3000;
    while(md_cfg_live(deadline,cancel)){
        int rc=pthread_mutex_trylock(lane);if(!rc)return true;if(rc!=EBUSY)return false;
        struct timespec pause={.tv_nsec=20000000L};(void)nanosleep(&pause,NULL);
    }
    return false;
}
/* Match complete persisted Value qualification guards from the existing
 * translation settings adapter; no raw row or unrelated catalog crosses
 * SQL result. Projection holds larger/malformed envelopes, not fake default. */
#define MD_VALUE_HOLD \
    " WHEN octet_length(v::text)>4194304 THEN NULL" \
    " WHEN jsonb_path_exists(v,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')" \
    " OR jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ >= 1e309 || @ <= -1e309))') THEN NULL" \
    " WHEN jsonb_path_exists(v,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN NULL"
static md_cfg_result md_cfg_project(vr_db_pool *db,pthread_mutex_t *lane,bool embedding,
    int64_t deadline,const atomic_bool *cancel,char **out){
    if(!out||*out||!db||!lane)return MD_CFG_HELD;
    if(!md_cfg_live(deadline,cancel))return MD_CFG_CANCELED;
    if(!md_cfg_lane(lane,deadline,cancel))return md_cfg_live(deadline,cancel)?MD_CFG_HELD:MD_CFG_CANCELED;
    static const char root_query[]=
        "WITH stored AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'null'::jsonb) AS v)"
        " SELECT CASE" MD_VALUE_HOLD
        " WHEN jsonb_typeof(v->'rag_embedding_model_dir') IN ('object','array') THEN NULL"
        " WHEN jsonb_typeof(v->'rag_embedding_model_dir') IS DISTINCT FROM 'string' THEN ''"
        " WHEN octet_length(v->>'rag_embedding_model_dir')>8192 THEN NULL"
        " ELSE v->>'rag_embedding_model_dir' END FROM stored";
    /* Rust ASR view trims Unicode whitespace, uses default empty if
     * nonstring/blank, takes max2048 scalars. Empty/nonempty is unchanged
     * by truncation of a nonempty trimmed string. SQL tests only whether
     * all scalars are Rust whitespace, not proxy URL/secret itself. */
    static const char proxy_query[]=
        "WITH stored AS (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.asr'),'null'::jsonb) AS v)"
        " SELECT CASE" MD_VALUE_HOLD
        " WHEN jsonb_typeof(v->'model_download_proxy') IN ('object','array') THEN NULL"
        " WHEN jsonb_typeof(v->'model_download_proxy') IS DISTINCT FROM 'string' THEN '1'"
        " WHEN octet_length(v->>'model_download_proxy')>32768 THEN NULL"
        " WHEN translate(v->>'model_download_proxy',"
        " chr(9)||chr(10)||chr(11)||chr(12)||chr(13)||chr(32)||chr(133)||chr(160)||chr(5760)||"
        " chr(8192)||chr(8193)||chr(8194)||chr(8195)||chr(8196)||chr(8197)||chr(8198)||chr(8199)||chr(8200)||chr(8201)||chr(8202)||"
        " chr(8232)||chr(8233)||chr(8239)||chr(8287)||chr(12288),'')='' THEN '1' ELSE '0' END FROM stored";
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error e={0};md_cfg_result result=MD_CFG_IO;
    if(!md_cfg_live(deadline,cancel)){result=MD_CFG_CANCELED;goto done;}
    if(!vr_db_transaction_begin(db,&tx,&e)||
       !vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&r,&e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&r,&e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!md_cfg_live(deadline,cancel)){result=MD_CFG_CANCELED;goto done;}
    if(!vr_db_transaction_query(tx,embedding?root_query:proxy_query,0,NULL,&r,&e)||
       vr_db_result_rows(r)!=1U||vr_db_result_columns(r)!=1U)goto done;
    if(!md_cfg_live(deadline,cancel)){result=MD_CFG_CANCELED;goto done;}
    if(vr_db_result_is_null(r,0,0)){result=MD_CFG_HELD;goto done;}
    size_t len=0;const char *value=vr_db_result_value(r,0,0,&len);
    if(!value||len>(embedding?8192U:1U)||memchr(value,0,len)){result=MD_CFG_HELD;goto done;}
    if(!embedding&&(len!=1U||(value[0]!='0'&&value[0]!='1'))){result=MD_CFG_HELD;goto done;}
    *out=strndup(value,len);if(*out)result=MD_CFG_OK;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(pthread_mutex_unlock(lane)!=0){free(*out);*out=NULL;return MD_CFG_UNCERTAIN;}
    return result;
}
#undef MD_VALUE_HOLD
#endif
