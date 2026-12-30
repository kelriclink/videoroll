#ifndef VIDEOROLL_STORAGE_INTEGRITY_H
#define VIDEOROLL_STORAGE_INTEGRITY_H

/* Read-only CLI: a snapshot and filesystem observations, never deletion authority. */
int vr_storage_integrity_audit(int argc, char **argv);

#endif
