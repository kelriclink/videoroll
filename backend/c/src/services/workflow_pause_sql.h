#ifndef VR_WORKFLOW_PAUSE_SQL_H
#define VR_WORKFLOW_PAUSE_SQL_H
/* Shared existing native pause predicates and SQL; no public authority. */
#define VR_PAUSE_RENDER_WHERE \
    " WHERE e.runtime_engine='rust-v2' AND e.workflow_id=$1::uuid" \
    " AND e.state IN ('queued','running','uploading','paused')" \
    " AND j.id=e.job_id AND j.runtime_engine='rust-v2'" \
    " AND j.stage IN ('render','dubbing') AND j.status='awaiting'" \
    " AND j.task_id=e.task_id AND j.workflow_id=e.workflow_id" \
    " AND j.external_ticket=e.id::text" \
    " AND w.id=e.workflow_id AND w.engine='rust-v2' AND w.task_id=e.task_id" \
    " AND t.id=e.task_id AND t.runtime_owner='rust'"
#define VR_PAUSE_SUBTITLE_WHERE \
    " WHERE j.workflow_id=$1::uuid" \
    " AND j.stage='subtitle' AND s.id=j.id AND s.operation_key=j.operation_key" \
    " AND s.status::text='running'"
static const char render_jobs_lock_sql[] =
    "SELECT id FROM operation_inbox WHERE workflow_id=$1::uuid"
    " AND runtime_engine='rust-v2' AND stage IN ('render','dubbing')"
    " AND status='awaiting' ORDER BY id FOR UPDATE";
static const char pause_render_executions_sql[] =
    "UPDATE render_executions e SET state='paused',"
    " lease_until=CASE WHEN e.lease_until>now() THEN e.lease_until ELSE NULL END,"
    " error_message='workflow paused',finished_at=NULL,updated_at=now()"
    " FROM operation_inbox j,pipeline_runs w,tasks t" VR_PAUSE_RENDER_WHERE;
static const char queue_subtitle_jobs_sql[] =
    "UPDATE subtitle_jobs s SET status='queued',lease_owner=NULL,lease_until=NULL,"
    "updated_at=now() FROM vr2_jobs j" VR_PAUSE_SUBTITLE_WHERE;
static const char pause_workflow_sql[] =
    "UPDATE vr2_workflows SET state='paused',updated_at=now() WHERE id=$1::uuid";

const char *vr_workflow_detail_projection_sql(void);
#endif
