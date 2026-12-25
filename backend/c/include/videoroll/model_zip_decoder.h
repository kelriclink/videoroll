#ifndef VIDEOROLL_MODEL_ZIP_DECODER_H
#define VIDEOROLL_MODEL_ZIP_DECODER_H
#include "videoroll/model_zip_owned_extract.h"
/* Borrowed exact sealed readonly spool FD. Operator must independently
 * hold B144 root-wide cooperative writer/active-use lock and ensure all
 * writable spool descriptions/processes are closed; not client facts. */
typedef struct {
    int fd;
    uint64_t dev,ino,mount,size;
    int64_t mtime_sec,mtime_ns,ctime_sec,ctime_ns;
    void *owner_context;
    bool (*still_owned)(void *,int spool_fd);
} vr_zip_decoder_proof;
typedef struct vr_zip_decoder vr_zip_decoder;
/* Read-only archive handle plus independent central/local raw-name
 * proof; success owns only duplicated fds and libzip handle. On uncertain
 * failure keep returned decoder and poison entire outer transaction. */
vr_zip_owned_op vr_zip_decoder_open(const vr_zip_decoder_proof *,bool operator_qualified,
    bool exclusive_writer,int64_t deadline,const atomic_bool *,vr_zip_decoder **,size_t *count);
vr_zip_owned_op vr_zip_decoder_metadata(vr_zip_decoder *,size_t index,vr_zip_owned_metadata *);
vr_zip_owned_op vr_zip_decoder_member_open(vr_zip_decoder *,size_t index);
vr_zip_owned_op vr_zip_decoder_read(vr_zip_decoder *,unsigned char *,size_t capacity,size_t *n,bool *eof);
vr_zip_owned_op vr_zip_decoder_member_close(vr_zip_decoder *);
/* Known abort permitted, consumes only confirmed success. Never retries
 * zip_fclose after an error (libzip consumes file even on error). */
bool vr_zip_decoder_close(vr_zip_decoder **);
/* No syscall/decoder call: poison retained stream and detach cancel. */
void vr_zip_decoder_retain_uncertain(vr_zip_decoder *);
#endif
