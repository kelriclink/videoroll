#ifndef VR_TASK_OWNERSHIP_AUDIT_H
#define VR_TASK_OWNERSHIP_AUDIT_H

const char *vr_ownership_stage(const char *status, const char *source);
int vr_task_ownership_main(int argc, char **argv);
int vr_task_ownership_audit_main(int argc, char **argv);

#endif
