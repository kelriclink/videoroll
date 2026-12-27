#define _POSIX_C_SOURCE 200809L
#include "videoroll/terminal_cleanup_page.h"
#include "subtitle_request.h"
#include <string.h>
#include <time.h>

static bool active(const atomic_bool *cancel,int64_t deadline) {
    struct timespec now;
    return (!cancel||!atomic_load(cancel))&&clock_gettime(CLOCK_MONOTONIC,&now)==0&&(int64_t)now.tv_sec<deadline;
}
static int64_t deadline(void) {
    struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC,&now)==0?(int64_t)now.tv_sec+15LL:-1;
}
static bool fail(vr_error *e,const char *text) {vr_error_set(e,VR_ERROR_CONFLICT,"%s",text);return false;}
static bool canonical_task(const char *s) {
    char out[37];
    return s&&strlen(s)<=45U&&vr_subtitle_uuid(s,strlen(s),out)&&!strcmp(s,out);
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e) {
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,p,r,e);
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e) {
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,bool readonly,vr_error *e) {
    return vr_db_transaction_begin(db,tx,e)&&
        (!readonly||command(*tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY",e))&&
        command(*tx,"SET LOCAL statement_timeout='1000ms'",e)&&command(*tx,"SET LOCAL lock_timeout='250ms'",e);
}
static bool flag(vr_db_result *r,size_t row,size_t col,bool *out) {
    const char *s=vr_db_result_value(r,row,col,NULL);
    if(!s||(*s!='t'&&*s!='f')||s[1])return false;
    *out=*s=='t';return true;
}
static bool copy_text(vr_db_result *r,size_t row,size_t col,char *dst,size_t cap) {
    size_t n=0;const char *s=vr_db_result_value(r,row,col,&n);
    if(!s||n>=cap||memchr(s,0,n))return false;
    memcpy(dst,s,n);dst[n]=0;return true;
}
static const char page_sql[]=
 "SELECT t.id::text,t.updated_at::text,"
 " (EXISTS(SELECT 1 FROM assets a WHERE a.task_id=t.id) OR EXISTS(SELECT 1 FROM subtitles s WHERE s.task_id=t.id)),isfinite(t.updated_at)"
 " FROM tasks t WHERE t.status::text IN ('published','failed','canceled')"
 " AND (t.status::text<>'canceled' OR t.stopped_status IS NULL)"
 " AND ($1::timestamptz IS NULL OR (t.updated_at,t.id)>($1::timestamptz,$2::uuid))"
 " AND NOT EXISTS(SELECT 1 FROM dubbing_jobs d WHERE d.task_id=t.id AND d.status IN"
 " ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested','paused','preview_ready','needs_review'))"
 " AND NOT EXISTS(SELECT 1 FROM subtitle_jobs s WHERE s.task_id=t.id AND s.status::text IN('queued','running'))"
 " AND NOT EXISTS(SELECT 1 FROM render_jobs r WHERE r.task_id=t.id AND r.status::text IN('queued','running'))"
 " AND NOT EXISTS(SELECT 1 FROM operation_inbox o WHERE o.task_id=t.id AND o.status IN('pending','awaiting','running','processing','unknown'))"
 " AND NOT EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id AND w.state IN('running','paused','unknown'))"
 " ORDER BY t.updated_at,t.id LIMIT 128";
bool vr_terminal_cleanup_page_read(vr_db_pool *db,const char *after_time,const char *after_id,
    const atomic_bool *cancel,vr_terminal_cleanup_page *out,vr_error *e) {
    if(!out||!e)return false;
    vr_error_clear(e);
    memset(out,0,sizeof(*out));
    int64_t end=deadline();
    if(!db||!active(cancel,end)||(after_time==NULL)!=(after_id==NULL)||
       (after_time&&(!*after_time||strlen(after_time)>=80U||!canonical_task(after_id))))return fail(e,"invalid cleanup page cursor");
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    const char *p[]={after_time,after_id};
    if(!begin(db,&tx,true,e)||!query(tx,page_sql,2,p,&r,e)||vr_db_result_rows(r)>VR_TERMINAL_CLEANUP_PAGE_SIZE)goto done;
    for(size_t i=0;i<vr_db_result_rows(r);++i){
        vr_terminal_cleanup_page_row *row=&out->rows[i];bool finite=false;
        if(!active(cancel,end)||!copy_text(r,i,0,row->id,sizeof(row->id))||!canonical_task(row->id)||
           !copy_text(r,i,1,row->updated,sizeof(row->updated))||!flag(r,i,2,&row->has_rows)||!flag(r,i,3,&finite)||!finite)goto done;
        ++out->count;
    }
    ok=active(cancel,end);
done:
    vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    if(!ok){
        memset(out,0,sizeof(*out));
        if(e->code==VR_ERROR_NONE)fail(e,"cleanup page query failed");
    }
    return ok;
}
