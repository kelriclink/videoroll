#ifndef VR_NATIVE_RAW_UPLOAD_STORAGE_PRIVATE_H
#define VR_NATIVE_RAW_UPLOAD_STORAGE_PRIVATE_H
#include "videoroll/storage.h"
#include <stdatomic.h>
typedef struct vr_native_raw_storage_owner vr_native_raw_storage_owner;
typedef struct vr_native_raw_storage vr_native_raw_storage;
/* Dormant private root owner only; no mint or existing caller. An uncertain
 * start/append/promotion/close retains its object and does not retry/unlink. */
bool vr_native_raw_storage_begin(vr_native_raw_storage_owner *,const char *task,const char *file,
    const char *key,uint64_t cap,const atomic_bool *,vr_native_raw_storage **,vr_error *);
bool vr_native_raw_storage_append(vr_native_raw_storage *,const unsigned char *,size_t,const atomic_bool *,vr_error *);
bool vr_native_raw_storage_publish(vr_native_raw_storage *,const atomic_bool *,uint64_t *,char digest[65],vr_error *);
bool vr_native_raw_storage_prove(vr_native_raw_storage *,const atomic_bool *,uint64_t,const char digest[65],vr_error *);
/* One-way settlement fence bound by the qualified native controller. */
bool vr_native_raw_storage_db_attempt(vr_native_raw_storage *,const atomic_bool *,vr_error *);
bool vr_native_raw_storage_db_ack(vr_native_raw_storage *,const atomic_bool *,vr_error *);
/* Keep never deletes. Drop only on positively confirmed no DB write; cannot
 * heal a held storage owner. Both require exact pinned inode and close ACK. */
bool vr_native_raw_storage_finish(vr_native_raw_storage **,const atomic_bool *,bool keep,vr_error *);
#endif
