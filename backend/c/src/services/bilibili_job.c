#include "videoroll/bilibili_job.h"
#include <stdlib.h>
#include <string.h>

/* chrono's UTC serialization uses 0, 3 or 6 fractional digits at PG precision. */
#define TIMESTAMP(field) "to_char(" field " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')" \
    "||CASE WHEN to_char(" field " AT TIME ZONE 'UTC','US')='000000' THEN ''" \
    " WHEN right(to_char(" field " AT TIME ZONE 'UTC','US'),3)='000'" \
    " THEN '.'||to_char(" field " AT TIME ZONE 'UTC','MS')" \
    " ELSE '.'||to_char(" field " AT TIME ZONE 'UTC','US') END||'Z'"

int vr_bilibili_job_read(vr_db_pool *db,const char *job_id,char **response,vr_error *error){
    static const char sql[]=
        "SELECT jsonb_build_object('id',id,'task_id',task_id,'state',state::text,"
        "'aid',aid,'bvid',bvid,'created_at'," TIMESTAMP("created_at")
        ",'updated_at'," TIMESTAMP("updated_at") ")::text FROM publish_jobs WHERE id=$1::uuid";
    vr_db_result *row=NULL;int status=500;size_t n=0;
    *response=NULL;
    if(!vr_db_query_params(db,sql,1,(const char *const[]){job_id},&row,error))goto done;
    if(!vr_db_result_rows(row)){status=404;goto done;}
    const char *value=vr_db_result_value(row,0,0,&n);
    if(!value||n>2U*1024U*1024U)goto done;
    *response=malloc(n+1U);
    if(!*response){vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"allocation failed");goto done;}
    memcpy(*response,value,n);(*response)[n]=0;status=200;
done:
    vr_db_result_free(row);return status;
}
