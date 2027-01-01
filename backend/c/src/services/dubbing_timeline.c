#define _GNU_SOURCE
#include "dubbing_timeline.h"
#include "subtitle_external_transcript.h"
#include "videoroll/subtitle_srt_codec.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

/* Never let a first/last-key parser difference change which proof or cue
 * gets used. yyjson compares decoded keys including their full lengths. */
static bool unique(yyjson_val *obj,const char *field,yyjson_val **out) {
    yyjson_val *key,*val;
    size_t i,n;
    *out=NULL;
    yyjson_obj_foreach(obj,i,n,key,val) {
        if (!yyjson_equals_str(key,field)) continue;
        if (*out) return false;
        *out=val;
    }
    return true;
}

static bool prior_pin(const char *pin,bool *legacy,vr_error *error) {
    yyjson_doc *doc=pin?yyjson_read(pin,strlen(pin),0):NULL;
    yyjson_val *root=yyjson_doc_get_root(doc),*key,*hash,*srt;
    bool ok=yyjson_is_obj(root)&&unique(root,"tts_segments_key",&key)&&
        unique(root,"tts_segments_sha256",&hash)&&unique(root,"tts_srt_sha256",&srt)&&
        ((!key&&!hash&&!srt)||(yyjson_is_str(key)&&yyjson_is_str(hash)&&yyjson_is_str(srt)));
    if (ok) *legacy=!srt;
    else vr_error_set(error,VR_ERROR_CONFLICT,"YouDub source pin is invalid");
    yyjson_doc_free(doc);
    return ok;
}

static bool registered(vr_dubbing *d,const char *key,const char *hash,vr_error *error) {
    vr_db_result *row=NULL;
    if (!vr_db_query_params(d->db,
        "SELECT sha256 FROM assets WHERE task_id=$1::uuid AND kind='segments_json' AND storage_key=$2"
        " ORDER BY created_at DESC,id DESC LIMIT 1",2,(const char *[]){d->lease.task_id,key},&row,error)) return false;
    const char *expected=vr_db_result_rows(row)==1?vr_db_result_value(row,0,0,NULL):NULL;
    bool ok=expected&&!strcmp(hash,expected);
    vr_db_result_free(row);
    if (!ok) vr_error_set(error,VR_ERROR_CONFLICT,"translated timeline checksum mismatch or unregistered");
    return ok;
}

/* Unlike a display subtitle, a synthesis cue must survive SRT parsing as
 * one nonempty block. Keep ordinary multiline text, including CRLF. */
static bool primary_text(yyjson_val *value) {
    if (!yyjson_is_str(value)||yyjson_get_len(value)>20000U) return false;
    const uint8_t *s=(const uint8_t *)yyjson_get_str(value);
    int32_t n=(int32_t)yyjson_get_len(value);
    bool content=false;
    unsigned breaks=0;
    for (int32_t i=0;i<n;) {
        UChar32 cp;
        U8_NEXT(s,i,n,cp);
        if (cp<=0) return false;
        if (cp=='\r'||cp=='\n') {
            if (cp=='\r'&&i<n&&s[i]=='\n') ++i;
            ++breaks;
        } else if (!u_isUWhiteSpace(cp)) {
            if (content&&breaks>1) return false;
            content=true;breaks=0;
        }
    }
    return content;
}

static bool primary_srt(yyjson_val *snapshot,const char *video,char **srt,size_t *size,vr_error *error) {
    yyjson_val *source,*rows,*row;
    if (!yyjson_is_obj(snapshot)||!unique(snapshot,"source_video_sha256",&source)||
        !unique(snapshot,"translated",&rows)||!yyjson_is_arr(rows)) goto invalid;
    /* Older snapshots may omit the fingerprint. A present field must match
     * exactly, never null, malformed or a NUL-terminated prefix match. */
    if (source&&(!video||!yyjson_equals_str(source,video))) {
        vr_error_set(error,VR_ERROR_CONFLICT,"translated timeline belongs to a different source video");return false;
    }
    if (!yyjson_arr_size(rows)) {
        vr_error_set(error,VR_ERROR_CONFLICT,"translated subtitle timeline is empty");return false;
    }
    size_t i,n;
    yyjson_arr_foreach(rows,i,n,row) {
        yyjson_val *secondary,*field;
        if (!yyjson_is_obj(row)||!unique(row,"start_ms",&field)||!unique(row,"end_ms",&field)||
            !unique(row,"text",&field)||!primary_text(field)||!unique(row,"confidence",&field)||
            !unique(row,"secondary_text",&secondary)) goto invalid;
        /* The document is private. Validate the optional string before
         * discarding it; let the shared SRT writer validate the other fields. */
        if (secondary&&!yyjson_is_null(secondary)&&(!yyjson_is_str(secondary)||!yyjson_set_null(secondary))) goto invalid;
    }
    return vr_subtitle_write_srt(rows,srt,size,error);
invalid:
    vr_error_set(error,VR_ERROR_CONFLICT,"YouDub requires the canonical translated subtitle timeline");
    return false;
}

static char *proof_json(const char *key,const char *hash,const char *srt_hash) {
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL;
    char *proof=NULL;
    if (root&&yyjson_mut_obj_add_str(doc,root,"tts_segments_key",key)&&
        yyjson_mut_obj_add_str(doc,root,"tts_segments_sha256",hash)&&
        yyjson_mut_obj_add_str(doc,root,"tts_srt_sha256",srt_hash)) {
        yyjson_mut_doc_set_root(doc,root);
        proof=yyjson_mut_write(doc,0,NULL);
    }
    yyjson_mut_doc_free(doc);
    return proof;
}

static bool private_srt(char *path,const char *data,size_t size,vr_error *error) {
    int fd=mkostemp(path,O_CLOEXEC);
    if (fd<0) {
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"cannot create private TTS subtitle");return false;
    }
    int cause=0;
    for (size_t offset=0;offset<size;) {
        ssize_t written=write(fd,data+offset,size-offset);
        if (written<0&&errno==EINTR) continue;
        if (written<=0) {cause=written<0?errno:EIO;break;}
        offset+=(size_t)written;
    }
    if (!cause&&fsync(fd)) cause=errno;
    if (close(fd)&&!cause) cause=errno;
    if (!cause) return true;
    unlink(path);
    vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"cannot persist private TTS subtitle");
    return false;
}

bool vr_dub_timeline(vr_dubbing *d,vr_error *error) {
    const char *srt_key=d->srt.key,*leaf=strrchr(srt_key,'/');
    char prefix[sizeof(d->lease.task_id)+sizeof("v2/sub//")];
    snprintf(prefix,sizeof(prefix),"v2/sub/%s/",d->lease.task_id);
    if (!leaf||strcmp(leaf,"/subtitle.srt")||strncmp(srt_key,prefix,strlen(prefix))||
        (size_t)(leaf-srt_key)<strlen(prefix)) return true;
    bool legacy=false;
    if (d->pinned&&!prior_pin(d->pin,&legacy,error)) return false;
    if (legacy) return true;

    char *key=NULL,*bytes=NULL,*srt=NULL,*proof=NULL,*path=NULL;
    char hash[65],srt_hash[65];
    yyjson_doc *doc=NULL;
    size_t length,size;
    bool ok=false;
    size_t base=(size_t)(leaf-srt_key);
    key=malloc(base+sizeof("/segments.json"));
    if (!key) goto done;
    memcpy(key,srt_key,base);
    memcpy(key+base,"/segments.json",sizeof("/segments.json"));
    /* Hash exactly the bytes we parse, without reopening the asset. */
    if (!vr_storage_read_file(d->config->storage_root,key,VR_SUBTITLE_CHECKPOINT_LIMIT,&bytes,&length,error)||
        !vr_subtitle_hash(bytes,length,hash)||!registered(d,key,hash,error)) goto done;
    doc=yyjson_read(bytes,length,0);
    if (!doc) {vr_error_set(error,VR_ERROR_CONFLICT,"translated timeline invalid");goto done;}
    if (!primary_srt(yyjson_doc_get_root(doc),d->video.digest,&srt,&size,error)||
        !vr_subtitle_hash(srt,size,srt_hash)) goto done;
    proof=proof_json(key,hash,srt_hash);
    const char *temporary=getenv("VIDEOROLL_TEMP_DIR");
    if(!temporary||!*temporary)temporary=getenv("TMPDIR");
    if(!temporary||!*temporary)temporary="/tmp";
    if(temporary[0]!='/' || asprintf(&path,"%s/videoroll-tts-XXXXXX",temporary)<0)path=NULL;
    if (!proof||!path||!private_srt(path,srt,size,error)) goto done;
    d->tts_path=path;d->tts_proof=proof;ok=true;
done:
    yyjson_doc_free(doc);free(key);free(bytes);free(srt);
    if (!ok) {
        free(proof);free(path);
        if (error->code==VR_ERROR_NONE) vr_error_set(error,VR_ERROR_INTERNAL,"cannot prepare translated TTS timeline");
    }
    return ok;
}
