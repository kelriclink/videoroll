#ifndef VR_WHISPER_UPLOAD_WIRE_H
#define VR_WHISPER_UPLOAD_WIRE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {const char *text;size_t length;} vr_upload_text;
typedef enum {VR_UPLOAD_FIRST_ERROR,VR_UPLOAD_FIRST_MISSING,VR_UPLOAD_FIRST_PRESENT} vr_upload_first;
typedef struct {bool malformed;uint64_t size;bool write_ok;} vr_upload_chunk;
typedef struct {
    /* Typed query and first parsed multipart field from fictional inputs. */
    vr_upload_text name,gate,field_name,filename;
    vr_upload_first first;
    /* Virtual outcomes only, no actual filesystem. */
    bool root_ok,dest_probe_ok,dest_exists,temp_open_ok;
    const vr_upload_chunk *chunks;size_t chunk_count;
    bool flush_ok,sync_ok;
} vr_upload_wire_input;
typedef struct {
    /* status==0 and ready only means synthetic wire complete; never HTTP success. */
    bool ready;
    unsigned status;
    const char *detail;
    char name[65];
    uint64_t completed_bytes;
    size_t completed_writes;
    /* Attempt bits: root, dest probe, temp open, flush, sync. Not actual I/O. */
    unsigned attempts;
} vr_upload_wire_result;
/* Pure bounded synthetic accounting. No multipart parser, real upload,
 * paths, files, model, ZIP extraction, credentials or live route. */
vr_upload_wire_result vr_whisper_upload_wire(const vr_upload_wire_input *);
#endif
