#define _GNU_SOURCE

#include "videoroll/youtube_meta.h"

#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"
#include "videoroll/settings_youtube.h"
#include "videoroll/storage.h"
#include "videoroll/youtube_sources.h"
#include "youtube_asset_time.h"

#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define VR_YOUTUBE_METADATA_LIMIT (64U * 1024U * 1024U)
#define VR_YOUTUBE_DESCRIPTION_LIMIT 30000U

static bool trim_title(const char *text, size_t length, const char **trimmed,
                       size_t *trimmed_length, size_t *characters) {
    int32_t offset = 0;
    size_t first = length;
    size_t last = 0U;
    size_t count = 0U;
    if (length > (size_t)INT32_MAX) return false;
    while (offset < (int32_t)length) {
        int32_t beginning = offset;
        UChar32 codepoint;
        U8_NEXT((const uint8_t *)text, offset, (int32_t)length, codepoint);
        if (codepoint < 0) return false;
        if (!u_isUWhiteSpace(codepoint)) {
            if (first == length) first = (size_t)beginning;
            last = (size_t)offset;
        }
    }
    if (first != length) {
        offset = (int32_t)first;
        while (offset < (int32_t)last) {
            UChar32 codepoint;
            U8_NEXT((const uint8_t *)text, offset, (int32_t)last, codepoint);
            if (codepoint < 0) return false;
            ++count;
        }
    }
    *trimmed = first == length ? text + length : text + first;
    *trimmed_length = first == length ? 0U : last - first;
    *characters = count;
    return true;
}

static bool utf8_prefix(const char *text, size_t length, size_t limit,
                        size_t *prefix_length) {
    int32_t offset = 0;
    size_t characters = 0U;
    if (length > (size_t)INT32_MAX) return false;
    while (offset < (int32_t)length && characters < limit) {
        UChar32 codepoint;
        U8_NEXT((const uint8_t *)text, offset, (int32_t)length, codepoint);
        if (codepoint < 0) return false;
        ++characters;
    }
    *prefix_length = (size_t)offset;
    return true;
}

static bool allowed_youtube_url(const char *text, vr_error *error) {
    static const char *const hosts[] = {
        "youtube.com", "www.youtube.com", "m.youtube.com",
        "music.youtube.com", "youtu.be", "www.youtu.be"
    };
    CURLU *url = NULL;
    char *scheme = NULL, *host = NULL, *user = NULL, *password = NULL;
    bool allowed = false;
    if (!vr_curl_runtime_init(error)) return false;
    url = curl_url();
    if (url == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to parse YouTube URL");
        return false;
    }
    if (curl_url_set(url, CURLUPART_URL, text, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_SCHEME, &scheme, 0U) != CURLUE_OK ||
        curl_url_get(url, CURLUPART_HOST, &host, 0U) != CURLUE_OK) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid URL");
        goto done;
    }
    (void)curl_url_get(url, CURLUPART_USER, &user, 0U);
    (void)curl_url_get(url, CURLUPART_PASSWORD, &password, 0U);
    if (strcasecmp(scheme, "http") != 0 && strcasecmp(scheme, "https") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "source must use HTTP(S)");
        goto done;
    }
    for (size_t i = 0U; i < sizeof(hosts) / sizeof(hosts[0]); ++i) {
        if (strcasecmp(host, hosts[i]) == 0) allowed = true;
    }
    if (!allowed) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "only YouTube video sources are accepted");
        goto done;
    }
    if ((user != NULL && user[0] != '\0') || password != NULL) {
        allowed = false;
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "credentials in URL are not supported");
        goto done;
    }
    vr_error_clear(error);
done:
    curl_free(scheme);
    curl_free(host);
    curl_free(user);
    curl_free(password);
    curl_url_cleanup(url);
    return allowed;
}

static bool set_optional_string(vr_json_document *output,
                                const vr_json_document *metadata,
                                const char *field, vr_error *error) {
    vr_json_value value = vr_json_object_get_value(
        metadata, vr_json_root_value(metadata), field);
    const char *text = NULL;
    size_t length = 0U;
    if (value != NULL && vr_json_value_is_string(metadata, value, &text, &length))
        return vr_json_object_copy_value(output, field, metadata, value, error);
    return vr_json_object_set_null(output, field, error);
}

static int error_status(const vr_error *error) {
    if (error->code == VR_ERROR_INVALID_ARGUMENT) return 400;
    if (error->code == VR_ERROR_NOT_FOUND) return 404;
    if (error->code == VR_ERROR_UNAVAILABLE) return 502;
    return 500;
}

#define VR_STORAGE_KEY_LIMIT 1024U

static void bytes_to_hex(const unsigned char *bytes, size_t byte_count,
                         char *output) {
    static const char digits[] = "0123456789abcdef";
    for (size_t index = 0U; index < byte_count; ++index) {
        output[index * 2U] = digits[bytes[index] >> 4U];
        output[index * 2U + 1U] = digits[bytes[index] & 0x0fU];
    }
    output[byte_count * 2U] = '\0';
}

static bool random_uuid_text(char output[37], vr_error *error) {
    static const char digits[] = "0123456789abcdef";
    unsigned char bytes[16];
    size_t out = 0U;
    if (!vr_crypto_random_bytes(bytes, sizeof(bytes))) {
        vr_error_set(error, VR_ERROR_INTERNAL, "secure random generation failed");
        return false;
    }
    bytes[6] = (unsigned char)((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = (unsigned char)((bytes[8] & 0x3fU) | 0x80U);
    for (size_t index = 0U; index < sizeof(bytes); ++index) {
        if (index == 4U || index == 6U || index == 8U || index == 10U)
            output[out++] = '-';
        output[out++] = digits[bytes[index] >> 4U];
        output[out++] = digits[bytes[index] & 0x0fU];
    }
    output[out] = '\0';
    vr_crypto_clear(bytes, sizeof(bytes));
    return true;
}

static int open_asset_parent(const char *storage_root, const char *storage_key,
                             mode_t mode, char leaf[256], vr_error *error) {
    char path[VR_STORAGE_KEY_LIMIT + 1U];
    size_t length;
    size_t cursor = 0U;
    int directory;
    if (storage_root == NULL || storage_root[0] == '\0' || storage_key == NULL ||
        (length = strlen(storage_key)) > VR_STORAGE_KEY_LIMIT ||
        !vr_storage_key_valid(storage_key, length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        return -1;
    }
    memcpy(path, storage_key, length + 1U);
    directory = open(storage_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "storage root is unavailable");
        return -1;
    }
    while (cursor < length) {
        size_t end = cursor;
        int next;
        while (end < length && path[end] != '/') ++end;
        if (end == length) {
            size_t leaf_length = end - cursor;
            if (leaf_length >= 256U) {
                close(directory);
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "asset filename is too long");
                return -1;
            }
            memcpy(leaf, path + cursor, leaf_length);
            leaf[leaf_length] = '\0';
            return directory;
        }
        path[end] = '\0';
        next = openat(directory, path + cursor,
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT) {
            if (mkdirat(directory, path + cursor, mode) != 0 && errno != EEXIST) {
                close(directory);
                vr_error_set(error, VR_ERROR_INTERNAL, "unable to create asset directory");
                return -1;
            }
            next = openat(directory, path + cursor,
                          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        if (next < 0) {
            bool symlink = errno == ELOOP;
            if (!symlink && errno == ENOTDIR) {
                struct stat status;
                symlink = fstatat(directory, path + cursor, &status,
                                  AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(status.st_mode);
            }
            close(directory);
            vr_error_set(error, symlink ? VR_ERROR_INVALID_ARGUMENT : VR_ERROR_INTERNAL,
                         symlink ? "symbolic link in storage path" :
                                    "asset directory is unavailable");
            return -1;
        }
        if (!vr_artifact_sync(directory)) {
            vr_error_set_io(error, VR_ERROR_INTERNAL, errno, "unable to sync asset directory");
            close(next);
            close(directory);
            return -1;
        }
        close(directory);
        directory = next;
        cursor = end + 1U;
    }
    close(directory);
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
    return -1;
}

static bool write_metadata_file(int parent, const char *leaf,
                                const char *bytes, size_t length,
                                vr_error *error) {
    int descriptor = openat(parent, leaf,
                            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
    size_t written = 0U;
    bool okay = false;
    if (descriptor < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to create metadata asset file");
        return false;
    }
    while (written < length) {
        ssize_t amount = write(descriptor, bytes + written, length - written);
        if (amount > 0) {
            written += (size_t)amount;
        } else if (amount < 0 && errno == EINTR) {
            continue;
        } else {
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to write metadata asset file");
            goto done;
        }
    }
    if (!vr_artifact_sync(descriptor) || !vr_artifact_sync(parent)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to sync metadata asset file");
        goto done;
    }
    okay = true;
done:
    if (close(descriptor) != 0 && okay) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to close metadata asset file");
        okay = false;
    }
    if (!okay) (void)unlinkat(parent, leaf, 0);
    return okay;
}

static bool metadata_view(const vr_json_document *metadata,
                          const char *fallback_url,
                          vr_json_document **view, vr_error *error) {
    const char *raw_title = NULL;
    const char *title = NULL;
    size_t raw_title_length = 0U;
    size_t title_length = 0U;
    size_t title_characters = 0U;
    vr_json_value webpage_value;
    const char *webpage_url;
    size_t webpage_length;
    const char *metadata_url = NULL;
    size_t metadata_url_length = 0U;
    char *url_copy = NULL;
    const char *description = "";
    size_t description_length = 0U;
    const char *metadata_description = NULL;
    size_t metadata_description_length = 0U;
    size_t description_prefix = 0U;
    bool succeeded = false;
    *view = NULL;
    if (metadata == NULL || !vr_json_root_is_object(metadata)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube metadata is not an object");
        return false;
    }
    if (!vr_json_object_string(metadata, "title", &raw_title, &raw_title_length) ||
        !trim_title(raw_title, raw_title_length, &title, &title_length, &title_characters) ||
        title_characters == 0U || title_characters > 1000U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "YouTube metadata title missing or too long");
        return false;
    }
    webpage_url = fallback_url == NULL ? "" : fallback_url;
    webpage_length = strlen(webpage_url);
    webpage_value = vr_json_object_get_value(metadata, vr_json_root_value(metadata),
                                             "webpage_url");
    if (webpage_value != NULL &&
        vr_json_value_is_string(metadata, webpage_value, &metadata_url,
                                &metadata_url_length) && metadata_url_length != 0U) {
        webpage_url = metadata_url;
        webpage_length = metadata_url_length;
    }
    if (memchr(webpage_url, '\0', webpage_length) != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid URL");
        return false;
    }
    url_copy = strndup(webpage_url, webpage_length);
    if (url_copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy YouTube metadata URL");
        return false;
    }
    if (!allowed_youtube_url(url_copy, error)) goto done;
    *view = NULL;
    vr_json_document *result = NULL;
    if (!vr_json_parse("{}", 2U, 2U * 1024U * 1024U, &result, error) ||
        !vr_json_object_set_string(result, "title", title, title_length, error)) {
        vr_json_document_free(result);
        goto done;
    }
    vr_json_value description_value = vr_json_object_get_value(
        metadata, vr_json_root_value(metadata), "description");
    if (description_value != NULL &&
        vr_json_value_is_string(metadata, description_value,
                                &metadata_description, &metadata_description_length)) {
        description = metadata_description;
        description_length = metadata_description_length;
    }
    if (!utf8_prefix(description, description_length, VR_YOUTUBE_DESCRIPTION_LIMIT,
                     &description_prefix) ||
        !vr_json_object_set_string(result, "description", description,
                                   description_prefix, error) ||
        !vr_json_object_set_string(result, "webpage_url", webpage_url,
                                   webpage_length, error) ||
        !set_optional_string(result, metadata, "uploader", error) ||
        !set_optional_string(result, metadata, "upload_date", error)) {
        vr_json_document_free(result);
        goto done;
    }
    vr_json_value duration_value = vr_json_object_get_value(
        metadata, vr_json_root_value(metadata), "duration");
    double duration = 0.0;
    if (duration_value != NULL && vr_json_value_number(metadata, duration_value, &duration) &&
        isfinite(duration) && duration >= 0.0) {
        uint64_t seconds = duration >= (double)UINT64_MAX
            ? UINT64_MAX : (uint64_t)duration;
        if (!vr_json_object_set_u64(result, "duration", seconds, error)) {
            vr_json_document_free(result);
            goto done;
        }
    } else if (!vr_json_object_set_null(result, "duration", error)) {
        vr_json_document_free(result);
        goto done;
    }
    *view = result;
    succeeded = true;
done:
    free(url_copy);
    return succeeded;
}

/* serde_json's object semantics keep the last duplicate key. Canonicalize
 * the parsed value for validation/view while hashing the original file bytes. */
static bool metadata_normalize_document(vr_json_document **doc,vr_error *error) {
    char *canonical=NULL;
    size_t length=0U;
    vr_json_document *normalized=NULL;
    bool okay=vr_json_write_canonical(*doc,VR_YOUTUBE_METADATA_LIMIT,&canonical,&length,error) &&
        vr_json_parse(canonical,length,VR_YOUTUBE_METADATA_LIMIT,&normalized,error);
    free(canonical);
    if (okay) {
        vr_json_document_free(*doc);
        *doc=normalized;
    } else vr_json_document_free(normalized);
    return okay;
}


static int64_t thumbnail_integer(const vr_json_document *doc,vr_json_value item,const char *key) {
    vr_json_value value=vr_json_object_get_value(doc,item,key);
    int64_t number;
    if (vr_json_value_i64(doc,value,&number)) return number;
    const char *raw;
    size_t length;
    if (!vr_json_value_is_string(doc,value,&raw,&length) || length==0U || length>20U) return 0;
    char text[21];
    memcpy(text,raw,length); text[length]='\0';
    size_t start=(text[0]=='+' || text[0]=='-')?1U:0U;
    if (start==length) return 0;
    for (size_t i=start;i<length;++i) if (text[i]<'0' || text[i]>'9') return 0;
    errno=0;
    char *end;
    intmax_t parsed=strtoimax(text,&end,10);
    return errno==0 && end==text+length && parsed>=INT64_MIN && parsed<=INT64_MAX?(int64_t)parsed:0;
}
static int64_t thumbnail_mul(int64_t a,int64_t b) {
    int64_t out;
    return __builtin_mul_overflow(a,b,&out)?((a<0)!=(b<0)?INT64_MIN:INT64_MAX):out;
}
static int64_t thumbnail_add(int64_t a,int64_t b) {
    int64_t out;
    return __builtin_add_overflow(a,b,&out)?(a<0?INT64_MIN:INT64_MAX):out;
}
/* Original pick_thumbnail_url: first maximum, including string integers. */
static char *pick_thumbnail_url(const vr_json_document *doc) {
    vr_json_value root=vr_json_root_value(doc),items=vr_json_object_get_value(doc,root,"thumbnails");
    const char *best=NULL;
    size_t best_length=0U;
    int64_t score=-1;
    if (vr_json_value_is_array(doc,items)) for (size_t i=0;i<vr_json_value_size(doc,items);++i) {
        vr_json_value item=vr_json_array_get_value(doc,items,i);
        const char *raw,*trimmed;
        size_t length,trim_length,characters;
        if (!vr_json_value_is_string(doc,vr_json_object_get_value(doc,item,"url"),&raw,&length) || length==0U) {
            if (!vr_json_value_is_string(doc,vr_json_object_get_value(doc,item,"src"),&raw,&length)) continue;
        }
        if (!trim_title(raw,length,&trimmed,&trim_length,&characters) || !trim_length) continue;
        int64_t candidate=thumbnail_add(thumbnail_mul(thumbnail_integer(doc,item,"width"),
            thumbnail_integer(doc,item,"height")),thumbnail_mul(thumbnail_integer(doc,item,"preference"),10));
        if (candidate>score) { score=candidate;best=trimmed;best_length=trim_length; }
    }
    if (best==NULL) {
        const char *raw;
        size_t length,characters;
        if (!vr_json_object_string(doc,"thumbnail",&raw,&length) ||
            !trim_title(raw,length,&best,&best_length,&characters)) return NULL;
    }
    return best_length && memchr(best,'\0',best_length)==NULL?strndup(best,best_length):NULL;
}


/* Original downloaded-info receipt: the exact sidecar bytes and the
 * typed snapshot that will be committed beside the raw media. */
struct vr_youtube_downloaded_info {
    char key[VR_STORAGE_KEY_LIMIT+1U];
    char sha[65];
    char bytes[32];
    char video_id[12];
    char duration[16];
    bool has_duration;
    char *title, *description, *webpage_url, *uploader, *upload_date, *thumbnail;
    char *repair;
    size_t repair_length;
};

void vr_youtube_downloaded_info_free(vr_youtube_downloaded_info *info) {
    if (info==NULL) return;
    free(info->title);
    free(info->description);
    free(info->webpage_url);
    free(info->uploader);
    free(info->upload_date);
    free(info->thumbnail);
    free(info->repair);
    free(info);
}

static bool downloaded_string(const char *value,size_t length,char **output,vr_error *error) {
    if (memchr(value,'\0',length)!=NULL) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"downloaded YouTube metadata contains NUL");
        return false;
    }
    *output=strndup(value,length);
    if (*output==NULL) {
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"unable to copy downloaded metadata field");
        return false;
    }
    return true;
}

/* Rust trim().chars().take(limit); a blank uploader uses channel, while
 * a present but blank channel/upload_date is stored as an empty string. */
static bool downloaded_trimmed(const vr_json_document *doc,const char *field,size_t limit,
                               bool omit_blank,char **output,vr_error *error) {
    const char *raw,*trimmed;
    size_t length,trim_length,characters,prefix;
    *output=NULL;
    if (!vr_json_object_string(doc,field,&raw,&length)) return true;
    if (!trim_title(raw,length,&trimmed,&trim_length,&characters) ||
        !utf8_prefix(trimmed,trim_length,limit,&prefix)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid downloaded YouTube metadata text");
        return false;
    }
    if (omit_blank && characters==0U) return true;
    return downloaded_string(trimmed,prefix,output,error);
}

static bool downloaded_info_from_bytes(const char *key,const char *data,size_t length,
                                       const char *url,const char *expected,
                                       vr_youtube_downloaded_info **output,vr_error *error) {
    vr_json_document *metadata=NULL,*view=NULL;
    vr_youtube_downloaded_info *info=NULL;
    bool okay=false;
    *output=NULL;
    if (length==0U || !vr_json_parse(data,length,VR_YOUTUBE_METADATA_LIMIT,&metadata,error)) {
        /* A missing or truncated file is recoverable; valid JSON for a
         * different video is not. */
        if (length==0U || error->code==VR_ERROR_INVALID_ARGUMENT) {
            vr_error_clear(error);
            okay=true;
        }
        goto done;
    }
    if (!metadata_normalize_document(&metadata,error)) goto done;
    const char *id=NULL;
    size_t id_length=0U;
    if (!vr_json_object_string(metadata,"id",&id,&id_length) ||
        id_length!=11U || memcmp(id,expected,11U)!=0) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"downloaded YouTube metadata ID mismatch");
        goto done;
    }
    if (!metadata_view(metadata,url,&view,error)) goto done;
    info=calloc(1,sizeof(*info));
    if (info==NULL) {
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"unable to allocate downloaded metadata");
        goto done;
    }
    (void)snprintf(info->key,sizeof(info->key),"%s",key);
    (void)snprintf(info->video_id,sizeof(info->video_id),"%s",expected);
    const char *title=NULL,*page=NULL,*description="";
    size_t title_length,page_length,description_length=0U;
    uint64_t duration=0U;
    (void)vr_json_object_string(metadata,"description",&description,&description_length);
    if (!vr_json_object_string(view,"title",&title,&title_length) ||
        !vr_json_object_string(view,"webpage_url",&page,&page_length)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"downloaded metadata view incomplete"); goto done;
    }
    if (!downloaded_string(title,title_length,&info->title,error) ||
        !downloaded_string(description,description_length,&info->description,error) ||
        !downloaded_string(page,page_length,&info->webpage_url,error) ||
        !downloaded_trimmed(metadata,"uploader",256U,true,&info->uploader,error) ||
        (info->uploader==NULL && !downloaded_trimmed(metadata,"channel",256U,false,&info->uploader,error)) ||
        !downloaded_trimmed(metadata,"upload_date",32U,false,&info->upload_date,error)) goto done;
    info->thumbnail=pick_thumbnail_url(metadata);
    info->has_duration=vr_json_object_u64(view,"duration",&duration) && duration<=INT32_MAX;
    if (info->has_duration) (void)snprintf(info->duration,sizeof(info->duration),"%" PRIu64,duration);
    unsigned char digest[32];
    if (!vr_crypto_sha256((const unsigned char *)data,length,digest)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"unable to hash downloaded metadata"); goto done;
    }
    bytes_to_hex(digest,sizeof(digest),info->sha);
    vr_crypto_clear(digest,sizeof(digest));
    (void)snprintf(info->bytes,sizeof(info->bytes),"%zu",length);
    *output=info;
    info=NULL;
    okay=true;
done:
    vr_youtube_downloaded_info_free(info);
    vr_json_document_free(metadata);
    vr_json_document_free(view);
    return okay;
}

static bool read_downloaded_info(const char *root,const char *key,const char *url,
                                 const char *expected,vr_youtube_downloaded_info **info,
                                 vr_error *error) {
    char *data=NULL;
    size_t length=0U;
    *info=NULL;
    if (!vr_storage_read_file(root,key,VR_YOUTUBE_METADATA_LIMIT,&data,&length,error)) {
        if (error->code==VR_ERROR_NOT_FOUND) {
            vr_error_clear(error); return true;
        }
        /* The safe reader reports nonregular fstat results as its
         * generic INTERNAL sentinel (also used by subtitle callers). For
         * this downloaded sidecar the original Rust explicitly rejects
         * them as Invalid; preserve actual syscall I/O errors unchanged. */
        if (error->code==VR_ERROR_INVALID_ARGUMENT ||
            (error->code==VR_ERROR_INTERNAL && error->system_errno==0 &&
             strcmp(error->message,"storage file is not regular")==0))
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"downloaded YouTube metadata invalid");
        return false;
    }
    bool okay=downloaded_info_from_bytes(key,data,length,url,expected,info,error);
    free(data);
    return okay;
}

bool vr_youtube_downloaded_info_prepare(vr_db_pool *database,const vr_config *config,
                                        const char *media_key,const char *url,
                                        const vr_download_job_lease *lease,bool *suspended,
                                        vr_youtube_downloaded_info **info,vr_error *error) {
    char sidecar[VR_STORAGE_KEY_LIMIT+1U],expected[12];
    char *fetched=NULL,*serialized=NULL;
    size_t fetched_length=0U,serialized_length=0U;
    vr_json_document *fetched_doc=NULL;
    vr_youtube_downloaded_info *validation=NULL;
    bool okay=false;
    if (info==NULL || config==NULL || media_key==NULL) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid downloaded metadata arguments"); return false;
    }
    *info=NULL;
    if (!vr_storage_key_valid(media_key,strlen(media_key)) ||
        !vr_youtube_video_id_from_url(url,expected,error)) return false;
    const char *dot=strrchr(media_key,'.'),*slash=strrchr(media_key,'/');
    if (dot==NULL || slash==NULL || dot<slash ||
        (size_t)(dot-media_key)+strlen(".info.json")>=sizeof(sidecar)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid downloaded metadata path"); return false;
    }
    (void)snprintf(sidecar,sizeof(sidecar),"%.*s.info.json",(int)(dot-media_key),media_key);
    if (!read_downloaded_info(config->storage_root,sidecar,url,expected,info,error)) return false;
    if (*info!=NULL) return true;

    /* The existing extractor uses --skip-download --dump-single-json, so a
     * failed optional lookup never transfers media or destroys a prior record. */
    if (!vr_youtube_extract_metadata_json_worker(database,config,lease,suspended,url,&fetched,&fetched_length,error) ||
        !downloaded_info_from_bytes(sidecar,fetched,fetched_length,url,expected,&validation,error) ||
        validation==NULL) {
        if (*suspended || error->code==VR_ERROR_CONFLICT || error->code==VR_ERROR_INTERNAL ||
            error->code==VR_ERROR_OUT_OF_MEMORY || error->code==VR_ERROR_INVALID_CONFIGURATION) goto done;
        vr_error_clear(error); okay=true; goto done;
    }
    if (!vr_json_parse(fetched,fetched_length,VR_YOUTUBE_METADATA_LIMIT,&fetched_doc,error) ||
        !vr_json_write_canonical(fetched_doc,VR_YOUTUBE_METADATA_LIMIT,&serialized,&serialized_length,error) ||
        !downloaded_info_from_bytes(sidecar,serialized,serialized_length,url,expected,info,error))
        goto done;
    if (*info==NULL) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"recovered YouTube metadata failed read-back validation"); goto done;
    }
    /* Delay the atomic staged sidecar repair until the caller owns the final
     * proof/asset/GC transaction. No metadata record is written for wrong raw
     * bytes or a lost lease. */
    (*info)->repair=serialized;
    (*info)->repair_length=serialized_length;
    serialized=NULL;
    okay=true;
done:
    free(fetched);
    free(serialized);
    vr_json_document_free(fetched_doc);
    vr_youtube_downloaded_info_free(validation);
    if (!okay) { vr_youtube_downloaded_info_free(*info); *info=NULL; }
    return okay;
}

static bool downloaded_info_command(vr_db_transaction *tx,const char *sql,int count,
                                     const char *const params[],vr_error *error) {
    vr_db_result *row=NULL;
    bool okay=vr_db_transaction_query(tx,sql,count,params,&row,error);
    vr_db_result_free(row);
    return okay;
}


/* Prepared cover owns its private temporary file and its final link until
 * COMMIT succeeds or becomes unknown. A confirmed abort removes the link. */
struct vr_youtube_downloaded_cover {
    char *directory,*input,*output;
    int parent;
    char key[VR_STORAGE_KEY_LIMIT+1U],sha[65],bytes[32],asset_id[37];
    bool linked;
    vr_artifact_commit_outcome outcome;
    dev_t dev;
    ino_t inode;
};

void vr_youtube_downloaded_cover_free(vr_youtube_downloaded_cover *cover) {
    if (!cover) return;
    if (cover->linked && cover->outcome==VR_ARTIFACT_ABORTED && cover->parent>=0) {
        struct stat s;
        const char *name=strrchr(cover->key,'/')+1;
        if (fstatat(cover->parent,name,&s,AT_SYMLINK_NOFOLLOW)==0 &&
            s.st_dev==cover->dev && s.st_ino==cover->inode) (void)unlinkat(cover->parent,name,0);
    }
    if (cover->parent>=0) close(cover->parent);
    if (cover->input) { (void)unlink(cover->input);free(cover->input); }
    if (cover->output) { (void)unlink(cover->output);free(cover->output); }
    if (cover->directory) { (void)rmdir(cover->directory);free(cover->directory); }
    free(cover);
}

static bool thumbnail_allowed(const char *raw) {
    static const char *const domains[]={"youtube.com","ytimg.com","googleusercontent.com","ggpht.com"};
    CURLU *url=curl_url();
    char *scheme=NULL,*host=NULL;
    bool okay=false;
    if (url && curl_url_set(url,CURLUPART_URL,raw,CURLU_DISALLOW_USER)==CURLUE_OK &&
        curl_url_get(url,CURLUPART_SCHEME,&scheme,0)==CURLUE_OK &&
        curl_url_get(url,CURLUPART_HOST,&host,0)==CURLUE_OK &&
        (!strcasecmp(scheme,"http") || !strcasecmp(scheme,"https"))) {
        size_t length=strlen(host);
        while (length && host[length-1]=='.') host[--length]='\0';
        for (size_t i=0;i<sizeof(domains)/sizeof(domains[0]);++i) {
            size_t n=strlen(domains[i]);
            if (length>=n && !strcasecmp(host+length-n,domains[i]) &&
                (length==n || host[length-n-1]=='.')) { okay=true;break; }
        }
    }
    curl_free(scheme);curl_free(host);curl_url_cleanup(url);
    return okay;
}


/* Long thumbnail requests and conversion share the native download lease.
 * Never hold a transaction while doing network or media work. */
typedef struct {
    vr_db_pool *db;
    const vr_config *config;
    const vr_download_job_lease *lease;
    bool *suspended;
    time_t pause_at,heartbeat_at;
    bool failed;
} thumbnail_guard;
static bool thumbnail_active(thumbnail_guard *guard) {
    struct timespec now;
    vr_error error;
    vr_error_clear(&error);
    if (guard->failed || *guard->suspended || clock_gettime(CLOCK_MONOTONIC,&now)!=0) return false;
    if (now.tv_sec>=guard->pause_at) {
        if (!vr_download_queue_paused(guard->db,guard->suspended,&error) || *guard->suspended) {
            guard->failed=true;return false;
        }
        guard->pause_at=now.tv_sec+5;
    }
    if (now.tv_sec>=guard->heartbeat_at) {
        bool held=false;
        if (!vr_download_lease_heartbeat(guard->db,guard->lease->job_id,guard->lease->lease_token,
                guard->config->job_lease_seconds,&held,&error) || !held) {
            guard->failed=true;return false;
        }
        guard->heartbeat_at=now.tv_sec+30;
    }
    return true;
}
static int thumbnail_check(void *opaque,curl_off_t total,curl_off_t current,
                           curl_off_t upload_total,curl_off_t upload_current) {
    (void)total;(void)current;(void)upload_total;(void)upload_current;
    return thumbnail_active(opaque)?0:1;
}

typedef struct {
    CURL *curl;
    FILE *file;
    uint64_t total,limit;
} thumbnail_stream;
static size_t thumbnail_write(char *data,size_t size,size_t count,void *opaque) {
    thumbnail_stream *s=opaque;
    if (size && count>SIZE_MAX/size) return 0;
    size_t length=size*count;
    long status=0;
    (void)curl_easy_getinfo(s->curl,CURLINFO_RESPONSE_CODE,&status);
    if (status<200 || status>=300) return length;
    if (length>s->limit-s->total) return 0;
    size_t written=fwrite(data,1,length,s->file);
    s->total+=written;
    return written;
}
static uint64_t thumbnail_limit(void) {
    uint64_t limit=20U*1024U*1024U;
    const char *raw=getenv("YOUTUBE_THUMBNAIL_MAX_BYTES");
    if (raw && (*raw=='+' || (*raw>='0' && *raw<='9'))) {
        char *end=NULL;
        errno=0;
        uintmax_t n=strtoumax(raw,&end,10);
        if (!errno && end!=raw && !*end) limit=n;
    }
    if (limit<1024U*1024U) limit=1024U*1024U;
    if (limit>50U*1024U*1024U) limit=50U*1024U*1024U;
    return limit;
}
static bool fetch_thumbnail(thumbnail_guard *guard,const char *raw,const char *path) {
    const vr_config *config=guard->config;
    vr_db_pool *db=guard->db;
    vr_error error;
    vr_error_clear(&error);
    char *cookies=NULL,*proxy=NULL,*url=NULL;
    size_t cookies_length=0,proxy_length=0;
    bool cookies_enabled=false,compatibility=false,okay=false;
    CURL *curl=NULL;
    FILE *file=NULL;
    if (!vr_curl_runtime_init(&error) || !thumbnail_allowed(raw) ||
        !vr_settings_youtube_runtime_input_json(config,db,&cookies,&cookies_length,&proxy,&proxy_length,
                                                 &cookies_enabled,&compatibility,&error)) goto done;
    url=strdup(raw);
    curl=curl_easy_init();
    file=fopen(path,"wb");
    if (!url || !curl || !file) goto done;
    thumbnail_stream stream={.curl=curl,.file=file,.limit=thumbnail_limit()};
    const char *ua=getenv("YOUTUBE_USER_AGENT");
    if (!ua) ua="Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36";
    if (curl_easy_setopt(curl,CURLOPT_PROTOCOLS_STR,"http,https")!=CURLE_OK ||
        curl_easy_setopt(curl,CURLOPT_FOLLOWLOCATION,0L)!=CURLE_OK ||
        curl_easy_setopt(curl,CURLOPT_TIMEOUT,30L)!=CURLE_OK ||
        curl_easy_setopt(curl,CURLOPT_NOSIGNAL,1L)!=CURLE_OK ||
        curl_easy_setopt(curl,CURLOPT_USERAGENT,ua)!=CURLE_OK ||
        curl_easy_setopt(curl,CURLOPT_NOPROGRESS,0L)!=CURLE_OK ||
        curl_easy_setopt(curl,CURLOPT_XFERINFOFUNCTION,thumbnail_check)!=CURLE_OK ||
        curl_easy_setopt(curl,CURLOPT_XFERINFODATA,guard)!=CURLE_OK ||
        curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,thumbnail_write)!=CURLE_OK ||
        curl_easy_setopt(curl,CURLOPT_WRITEDATA,&stream)!=CURLE_OK) goto done;
    if (proxy && *proxy && (curl_easy_setopt(curl,CURLOPT_PROXY,proxy)!=CURLE_OK ||
                            curl_easy_setopt(curl,CURLOPT_NOPROXY,"")!=CURLE_OK)) goto done;
    for (unsigned hop=0;hop<=5U;++hop) {
        if (!thumbnail_active(guard) || !thumbnail_allowed(url) || curl_easy_setopt(curl,CURLOPT_URL,url)!=CURLE_OK ||
            curl_easy_perform(curl)!=CURLE_OK) break;
        long status=0;
        if (curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status)!=CURLE_OK) break;
        if (status==301 || status==302 || status==303 || status==307 || status==308) {
            char *next=NULL;
            if (hop==5U || curl_easy_getinfo(curl,CURLINFO_REDIRECT_URL,&next)!=CURLE_OK || !next) break;
            char *copy=strdup(next);
            if (!copy) break;
            free(url);url=copy;
            continue;
        }
        okay=status>=200 && status<300 && stream.total>0 && fflush(file)==0;
        break;
    }
done:
    if (file && fclose(file)!=0) okay=false;
    curl_easy_cleanup(curl);free(url);
    if (cookies) { vr_crypto_clear(cookies,cookies_length);free(cookies); }
    free(proxy);
    return okay;
}

static bool convert_thumbnail(thumbnail_guard *guard,const char *binary,const char *input,const char *output) {
    if (!thumbnail_active(guard)) return false;
    pid_t child=fork();
    if (child<0) return false;
    if (child==0) {
        int nul=open("/dev/null",O_RDWR);
        if (nul<0) _exit(127);
        (void)dup2(nul,STDIN_FILENO);(void)dup2(nul,STDOUT_FILENO);(void)dup2(nul,STDERR_FILENO);
        if (nul>STDERR_FILENO) close(nul);
        execlp(binary,binary,"-nostdin","-y","-loglevel","error","-protocol_whitelist","file,pipe",
            "-format_whitelist","jpeg_pipe,png_pipe,webp_pipe,gif,gif_pipe,apng,bmp_pipe,tiff_pipe,jpegxl_pipe,ico,image2,image2pipe",
            "-i",input,
            "-vf","scale=1146:717:force_original_aspect_ratio=increase,crop=1146:717",
            "-frames:v","1","-q:v","2",output,(char *)NULL);
        _exit(127);
    }
    struct timespec start,now,delay={.tv_nsec=100000000L};
    bool clock_ok=clock_gettime(CLOCK_MONOTONIC,&start)==0;
    int status;
    while (clock_ok && thumbnail_active(guard)) {
        pid_t result=waitpid(child,&status,WNOHANG);
        if (result==child) return WIFEXITED(status) && WEXITSTATUS(status)==0;
        if (result<0 && errno!=EINTR) return false;
        if (clock_gettime(CLOCK_MONOTONIC,&now)!=0 || now.tv_sec-start.tv_sec>=60) break;
        (void)nanosleep(&delay,NULL);
    }
    (void)kill(child,SIGKILL);
    while (waitpid(child,&status,0)<0 && errno==EINTR) {}
    return false;
}

vr_youtube_downloaded_cover *vr_youtube_downloaded_cover_prepare(vr_db_pool *db,const vr_config *config,
        const char *task,const vr_youtube_downloaded_info *info,const vr_download_job_lease *lease,bool *suspended) {
    if (!info || !info->thumbnail) return NULL;
    thumbnail_guard guard={.db=db,.config=config,.lease=lease,.suspended=suspended};
    vr_youtube_downloaded_cover *cover=calloc(1,sizeof(*cover));
    if (!cover) return NULL;
    cover->parent=-1;
    char *directory=NULL;
    if (asprintf(&directory,"%s/.youtube-cover-XXXXXX",config->storage_root)<0) goto failed;
    if (!mkdtemp(directory)) { free(directory);goto failed; }
    cover->directory=directory;
    if (asprintf(&cover->input,"%s/thumbnail.img",directory)<0 ||
        asprintf(&cover->output,"%s/thumbnail.jpg",directory)<0 ||
        !fetch_thumbnail(&guard,info->thumbnail,cover->input) ||
        !convert_thumbnail(&guard,config->ffmpeg_binary,cover->input,cover->output)) goto failed;
    int fd=open(cover->output,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (fd<0) goto failed;
    vr_error error;
    vr_error_clear(&error);
    struct stat s;
    uint64_t size=0;
    bool okay=fstat(fd,&s)==0 && S_ISREG(s.st_mode) && vr_storage_fd_sha256(fd,cover->sha,&size,&error) &&
              size>0U && size<=INT64_MAX;
    close(fd);
    unsigned char nonce[6];
    char hex[13];
    if (!okay || !vr_crypto_random_bytes(nonce,sizeof(nonce)) ||
        !random_uuid_text(cover->asset_id,&error)) goto failed;
    bytes_to_hex(nonce,sizeof(nonce),hex);
    cover->dev=s.st_dev;cover->inode=s.st_ino;
    (void)snprintf(cover->bytes,sizeof(cover->bytes),"%" PRIu64,size);
    if (snprintf(cover->key,sizeof(cover->key),"final/%s/cover_youtube_%.16s_%s.jpg",task,cover->sha,hex)
        >=(int)sizeof(cover->key)) goto failed;
    return cover;
failed:
    vr_youtube_downloaded_cover_free(cover);
    return NULL;
}

/* The raw task/proof/lease transaction serializes task+digest deduplication.
 * Only create the final link under that fence, never overwrite another file. */
bool vr_youtube_downloaded_cover_persist(vr_db_transaction *tx,const char *root,const char *task,
        vr_youtube_downloaded_cover *cover,vr_error *error) {
    if (!cover) return true;
    vr_db_result *row=NULL;
    if (!vr_db_transaction_query(tx,
        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='cover_image'::asset_kind AND sha256=$2)",
        2,(const char *const[]){task,cover->sha},&row,error)) return false;
    const char *value=vr_db_result_value(row,0,0,NULL);
    bool exists=value && !strcmp(value,"t");
    vr_db_result_free(row);
    if (exists) return true;
    char leaf[256];
    vr_error optional;
    vr_error_clear(&optional);
    cover->parent=open_asset_parent(root,cover->key,0755,leaf,&optional);
    if (cover->parent<0) return true;
    int fd=open(cover->output,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (fd<0) return true;
    struct stat s;
    char path[64],hash[65],size_text[32];
    uint64_t size=0;
    (void)snprintf(path,sizeof(path),"/proc/self/fd/%d",fd);
    bool valid=fstat(fd,&s)==0 && s.st_dev==cover->dev && s.st_ino==cover->inode &&
               vr_storage_fd_sha256(fd,hash,&size,&optional);
    (void)snprintf(size_text,sizeof(size_text),"%" PRIu64,size);
    if (valid && !strcmp(hash,cover->sha) && !strcmp(size_text,cover->bytes) && vr_artifact_sync(fd))
        cover->linked=linkat(AT_FDCWD,path,cover->parent,leaf,AT_SYMLINK_FOLLOW)==0;
    close(fd);
    if (!cover->linked) return true;
    if (!vr_artifact_sync(cover->parent)) {
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"unable to sync downloaded cover directory");
        return false;
    }
    return downloaded_info_command(tx,
        "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        " VALUES($1,$2,$3::bigint,'live',now()+interval '2 days')",
        3,(const char *const[]){cover->key,cover->sha,cover->bytes},error) &&
        downloaded_info_command(tx,
        "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1,'task',$2::uuid,'cover_image') ON CONFLICT DO NOTHING",
        2,(const char *const[]){cover->key,task},error) &&
        downloaded_info_command(tx,
        "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
         " VALUES($1::uuid,$2::uuid,'cover_image'::asset_kind,$3,$4,$5::bigint)",
         5,(const char *const[]){cover->asset_id,task,cover->key,cover->sha,cover->bytes},error);
}
vr_artifact_commit_outcome vr_youtube_downloaded_cover_commit(
        vr_db_transaction **tx,vr_youtube_downloaded_cover *cover,vr_error *error) {
    if (!cover || !cover->linked) return vr_artifact_commit(tx,NULL,NULL,error);
    cover->outcome=vr_artifact_commit(tx,cover->asset_id,cover->key,error);
    return cover->outcome;
}


static bool downloaded_info_object(vr_db_transaction *tx,const vr_youtube_downloaded_info *info,
                                   vr_error *error) {
    vr_db_result *row=NULL;
    if (!vr_db_transaction_query(tx,"SELECT state,checksum_sha256,size_bytes::text FROM storage_objects"
        " WHERE storage_key=$1 FOR UPDATE",1,(const char *const[]){info->key},&row,error)) return false;
    bool okay=vr_db_result_rows(row)==0U;
    if (!okay && vr_db_result_rows(row)==1U) {
        const char *state=vr_db_result_value(row,0,0,NULL);
        const char *sha=vr_db_result_value(row,0,1,NULL);
        const char *bytes=vr_db_result_value(row,0,2,NULL);
        okay=state!=NULL && strcmp(state,"live")==0 && sha!=NULL &&
             strcasecmp(sha,info->sha)==0 && bytes!=NULL && strcmp(bytes,info->bytes)==0;
    }
    vr_db_result_free(row);
    if (!okay) vr_error_set(error,VR_ERROR_CONFLICT,"downloaded metadata storage object changed or deleting");
    return okay;
}

bool vr_youtube_downloaded_info_persist(vr_db_transaction *tx,const char *storage_root,
                                        const char *task_id,const char *url,
                                        const vr_youtube_downloaded_info *info,vr_error *error) {
    if (info==NULL) return true;
    vr_youtube_downloaded_info *current=NULL;
    vr_db_result *row=NULL;
    bool okay=false;
    if (!downloaded_info_object(tx,info,error) ||
        !read_downloaded_info(storage_root,info->key,url,info->video_id,&current,error)) goto done;
    if (current==NULL && info->repair!=NULL) {
        if (!vr_storage_write_atomic(storage_root,info->key,info->repair,info->repair_length,error) ||
            !read_downloaded_info(storage_root,info->key,url,info->video_id,&current,error)) goto done;
    }
    if (current==NULL || strcmp(current->sha,info->sha)!=0 || strcmp(current->bytes,info->bytes)!=0) {
        vr_error_set(error,VR_ERROR_CONFLICT,"downloaded metadata checkpoint changed"); goto done;
    }
    /* Rust persists the full description, not the truncated API view. Use the
     * prepared sidecar's exact key, size and digest for the task's reference. */
    if (!downloaded_info_command(tx,
        "INSERT INTO youtube_video_meta(task_id,source_id,title,description,webpage_url,uploader,upload_date,duration)"
        " VALUES($1::uuid,$2,$3,$4,$5,$6,$7,$8::integer) ON CONFLICT(task_id) DO UPDATE SET"
        " source_id=EXCLUDED.source_id,title=EXCLUDED.title,description=EXCLUDED.description,"
        " webpage_url=EXCLUDED.webpage_url,uploader=EXCLUDED.uploader,upload_date=EXCLUDED.upload_date,"
        " duration=EXCLUDED.duration,updated_at=now()",
        8,(const char *const[]){task_id,info->video_id,info->title,info->description,info->webpage_url,
                              info->uploader,info->upload_date,info->has_duration?info->duration:NULL},error) ||
        !downloaded_info_command(tx,
        "INSERT INTO task_media_summary(task_id,storage_key,title,author,duration_seconds,thumbnail_url)"
        " VALUES($1::uuid,$2,$3,$4,$5::int,left($6,4096)) ON CONFLICT(task_id) DO UPDATE SET"
        " storage_key=EXCLUDED.storage_key,title=EXCLUDED.title,author=EXCLUDED.author,"
        " duration_seconds=EXCLUDED.duration_seconds,thumbnail_url=EXCLUDED.thumbnail_url",
        6,(const char *const[]){task_id,info->key,info->title,info->uploader,
                              info->has_duration?info->duration:NULL,info->thumbnail},error) ||
        !downloaded_info_command(tx,
        "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        " VALUES($1,$2,$3::bigint,'live',now()+interval '2 days') ON CONFLICT(storage_key) DO NOTHING",
        3,(const char *const[]){info->key,info->sha,info->bytes},error) ||
        !downloaded_info_object(tx,info,error) ||
        !downloaded_info_command(tx,
        "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1,'task',$2::uuid,'metadata_json') ON CONFLICT DO NOTHING",
        2,(const char *const[]){info->key,task_id},error)) goto done;
    if (!vr_db_transaction_query(tx,
        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='metadata_json'::asset_kind"
        " AND storage_key=$2 AND (sha256 IS NULL OR lower(sha256)<>lower($3) OR size_bytes IS DISTINCT FROM $4::bigint))",
        4,(const char *const[]){task_id,info->key,info->sha,info->bytes},&row,error)) goto done;
    const char *conflict=vr_db_result_value(row,0,0,NULL);
    if (conflict==NULL || strcmp(conflict,"f")!=0) {
        vr_error_set(error,VR_ERROR_CONFLICT,"downloaded metadata asset receipt differs"); goto done;
    }
    okay=downloaded_info_command(tx,
        "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
        " SELECT gen_random_uuid(),$1::uuid,'metadata_json'::asset_kind,$2,$3,$4::bigint WHERE NOT EXISTS("
        " SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='metadata_json'::asset_kind AND storage_key=$2)",
        4,(const char *const[]){task_id,info->key,info->sha,info->bytes},error);
done:
    vr_db_result_free(row);
    vr_youtube_downloaded_info_free(current);
    return okay;
}

static bool latest_metadata(vr_db_pool *database, const char *storage_root,
                            const char *task_id, vr_json_document **metadata,
                            vr_json_document **asset, bool *found,
                            bool *time_bounded,vr_error *error) {
    static const char query[] =
        "SELECT json_build_object('id',id,'task_id',task_id,'kind',kind::text,"
        "'storage_key',storage_key,'sha256',sha256,'size_bytes',size_bytes,"
        "'duration_ms',duration_ms,'created_at',"
        " CASE WHEN (" VR_YT_ASSET_TIME_GUARD("created_at") ")='ok' THEN "
        VR_YT_UTC_TIMESTAMP("created_at") " END)::text,storage_key,"
        VR_YT_ASSET_TIME_GUARD("created_at")
        " FROM assets WHERE task_id=$1::uuid AND kind='metadata_json'::asset_kind"
        " ORDER BY created_at DESC,id DESC LIMIT 1";
    vr_db_result *row = NULL;
    char *bytes = NULL;
    size_t bytes_length = 0U;
    bool okay = false;
    *metadata = NULL;
    *asset = NULL;
    *found = false;
    *time_bounded = false;
    if (!vr_db_query_params(database, query, 1, (const char *const[]){task_id},
                            &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) {
        okay = true;
        goto done;
    }
    const char *guard=vr_db_result_value(row,0U,2U,NULL);
    if (!guard || strcmp(guard,"ok")) {
        *time_bounded=guard && !strcmp(guard,"bounded");
        vr_error_set(error,*time_bounded?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,
                     *time_bounded?"YouTube metadata asset timestamp exceeds qualified conversion bounds":
                     "YouTube metadata asset timestamp cannot decode as Chrono UTC");goto done;
    }
    const char *asset_json = vr_db_result_value(row, 0U, 0U, NULL);
    const char *storage_key = vr_db_result_value(row, 0U, 1U, NULL);
    if (asset_json == NULL || storage_key == NULL ||
        !vr_json_parse(asset_json, strlen(asset_json), 2U * 1024U * 1024U,
                       asset, error) || !vr_json_root_is_object(*asset)) goto done;
    if (!vr_storage_read_file(storage_root, storage_key, VR_YOUTUBE_METADATA_LIMIT,
                              &bytes, &bytes_length, error)) goto done;
    if (!vr_json_parse(bytes, bytes_length, VR_YOUTUBE_METADATA_LIMIT, metadata, error) ||
        !vr_json_root_is_object(*metadata)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cached YouTube metadata corrupt");
        goto done;
    }
    *found = true;
    okay = true;
done:
    vr_db_result_free(row);
    free(bytes);
    if (!okay) {
        vr_json_document_free(*metadata);
        vr_json_document_free(*asset);
        *metadata = NULL;
        *asset = NULL;
    }
    return okay;
}

static bool metadata_action_response(const vr_json_document *view,
                                     const vr_json_document *asset,
                                     char **response, vr_error *error) {
    char *view_json = NULL;
    char *asset_json = NULL;
    size_t view_length = 0U;
    size_t asset_length = 0U;
    size_t total;
    bool okay = false;
    *response = NULL;
    if (!vr_json_write(view, &view_json, &view_length, error) ||
        !vr_json_write(asset, &asset_json, &asset_length, error)) goto done;
    static const char prefix[] = "{\"metadata\":";
    static const char middle[] = ",\"metadata_asset\":";
    static const char suffix[] = "}";
    if (view_length > SIZE_MAX - sizeof(prefix) - sizeof(middle) - sizeof(suffix) ||
        asset_length > SIZE_MAX - sizeof(prefix) - sizeof(middle) - sizeof(suffix) - view_length) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "YouTube metadata response is too large");
        goto done;
    }
    total = (sizeof(prefix) - 1U) + view_length + (sizeof(middle) - 1U) +
            asset_length + (sizeof(suffix) - 1U);
    *response = malloc(total + 1U);
    if (*response == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate YouTube metadata response");
        goto done;
    }
    size_t cursor = 0U;
    memcpy(*response + cursor, prefix, sizeof(prefix) - 1U);
    cursor += sizeof(prefix) - 1U;
    memcpy(*response + cursor, view_json, view_length);
    cursor += view_length;
    memcpy(*response + cursor, middle, sizeof(middle) - 1U);
    cursor += sizeof(middle) - 1U;
    memcpy(*response + cursor, asset_json, asset_length);
    cursor += asset_length;
    memcpy(*response + cursor, suffix, sizeof(suffix) - 1U);
    cursor += sizeof(suffix) - 1U;
    (*response)[cursor] = '\0';
    vr_error_clear(error);
    okay = true;
done:
    free(view_json);
    free(asset_json);
    if (!okay) {
        free(*response);
        *response = NULL;
    }
    return okay;
}

int vr_task_youtube_metadata_fetch(vr_db_pool *database, const vr_config *config,
                                   const char *task_id, char **response,
                                   vr_error *error) {
    static const char task_sql[] =
        "SELECT t.source_type::text,t.source_url,"
        " CASE WHEN " VR_YT_UTC_INVALID("t.created_at") " OR " VR_YT_UTC_INVALID("t.updated_at")
        " THEN 'invalid' ELSE 'ok' END FROM tasks t WHERE t.id=$1::uuid"
        " AND (t.runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows v"
        " WHERE v.task_id=t.id))";
    static const char ownership_sql[] =
        "SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid AND runtime_owner='rust')";
    static const char object_sql[] =
        "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        " VALUES($1,$2,$3::bigint,'live',now()+interval '2 days')";
    static const char reference_sql[] =
        "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1,'task',$2::uuid,'metadata_json')";
    static const char title_sql[] =
        "INSERT INTO app_settings(key,value_json,version)"
        " VALUES('task.title.'||$1::text,jsonb_build_object('source_title',$2::text),1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=CASE"
        " WHEN NULLIF(trim(app_settings.value_json->>'source_title'),'') IS NULL"
        " THEN jsonb_set(app_settings.value_json,'{source_title}',to_jsonb($2::text),true)"
        " ELSE app_settings.value_json END,version=CASE"
        " WHEN NULLIF(trim(app_settings.value_json->>'source_title'),'') IS NULL"
        " THEN app_settings.version+1 ELSE app_settings.version END,updated_at=now()";
    /* Existing fresh write is unchanged; only its ordinary now() receipt
     * projection must use the same original AssetInfo UTC wire format as
     * cached replay, so a fresh receipt remains equal to the later cache. */
    static const char asset_sql[] =
        "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
        " VALUES($1::uuid,$2::uuid,'metadata_json'::asset_kind,$3,$4,$5::bigint)"
        " RETURNING json_build_object('id',id,'task_id',task_id,'kind',kind::text,"
        "'storage_key',storage_key,'sha256',sha256,'size_bytes',size_bytes,"
        "'duration_ms',duration_ms,'created_at'," VR_YT_UTC_TIMESTAMP("created_at") ")::text";
    vr_db_result *task = NULL;
    vr_db_result *row = NULL;
    vr_db_transaction *transaction = NULL;
    vr_json_document *metadata = NULL;
    vr_json_document *view = NULL;
    vr_json_document *asset = NULL;
    char *fetched = NULL;
    char *serialized = NULL;
    size_t fetched_length = 0U;
    size_t serialized_length = 0U;
    char task_id_lower[37];
    char video_id[12];
    char asset_id[37];
    char storage_key[128];
    char leaf[256];
    char digest_hex[65];
    unsigned char digest[32];
    char size_text[32];
    const char *source_url = NULL;
    char *source_url_owned = NULL;
    const char *title = NULL;
    size_t title_length = 0U;
    int parent = -1;
    bool file_written = false;
    vr_artifact_commit_outcome outcome = VR_ARTIFACT_ABORTED;
    bool found = false;
    bool time_bounded = false;
    bool succeeded = false;
    int status = 500;
    vr_error_clear(error);
    if (response == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube metadata action arguments");
        return 400;
    }
    *response = NULL;
    if (database == NULL || config == NULL || task_id == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid YouTube metadata action arguments");
        return 400;
    }
    if (strlen(task_id) != 36U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task id for YouTube metadata");
        return 400;
    }
    for (size_t index = 0U; index < 36U; ++index) {
        char byte = task_id[index];
        task_id_lower[index] = byte >= 'A' && byte <= 'F'
            ? (char)(byte - 'A' + 'a') : byte;
    }
    task_id_lower[36] = '\0';
    if (!vr_db_query_params(database, task_sql, 1,
            (const char *const[]){task_id_lower}, &task, error)) goto done;
    if (vr_db_result_rows(task) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "V2 task not found");
        status = 404;
        goto done;
    }
    const char *task_time=vr_db_result_value(task,0U,2U,NULL);
    if (!task_time || strcmp(task_time,"ok")) {
        vr_error_set(error,VR_ERROR_INTERNAL,"YouTube task timestamps cannot decode as Chrono UTC");goto done;
    }
    const char *source_type = vr_db_result_value(task, 0U, 0U, NULL);
    if (source_type == NULL || strcmp(source_type, "youtube") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "not a YouTube task");
        status = 400;
        goto done;
    }
    source_url = vr_db_result_value(task, 0U, 1U, NULL);
    if (source_url == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube source URL missing");
        status = 400;
        goto done;
    }
    source_url_owned = strdup(source_url);
    if (source_url_owned == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy YouTube source URL");
        goto done;
    }
    source_url = source_url_owned;
    if (!vr_youtube_video_id_from_url(source_url, video_id, error)) {
        status = 400;
        goto done;
    }
    vr_db_result_free(task);
    task = NULL;
    if (!latest_metadata(database, config->storage_root, task_id_lower,
                         &metadata, &asset, &found, &time_bounded,error)) {
        status = time_bounded?503:error_status(error);
        goto done;
    }
    if (found) {
        if (!metadata_view(metadata, source_url, &view, error) ||
            !metadata_action_response(view, asset, response, error)) {
            status = error_status(error);
            goto done;
        }
        status = 200;
        succeeded = true;
        goto done;
    }
    if (!vr_youtube_extract_metadata_json(database, config, source_url,
                                          &fetched, &fetched_length, error)) {
        status = error_status(error);
        goto done;
    }
    if (!vr_json_parse(fetched, fetched_length, VR_YOUTUBE_METADATA_LIMIT,
                       &metadata, error) || !vr_json_root_is_object(metadata) ||
        !metadata_view(metadata, source_url, &view, error)) {
        if (error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube metadata is not an object");
        status = error_status(error);
        goto done;
    }
    if (!vr_json_write(metadata, &serialized, &serialized_length, error)) {
        status = error_status(error);
        goto done;
    }
    if (serialized_length > VR_YOUTUBE_METADATA_LIMIT) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube metadata too large");
        status = 400;
        goto done;
    }
    if (!vr_crypto_sha256((const unsigned char *)serialized, serialized_length, digest)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to hash YouTube metadata");
        goto done;
    }
    bytes_to_hex(digest, sizeof(digest), digest_hex);
    vr_crypto_clear(digest, sizeof(digest));
    if (!random_uuid_text(asset_id, error)) goto done;
    int key_length = snprintf(storage_key, sizeof(storage_key),
                              "v2/youtube-meta/%s/%s.json", task_id_lower, asset_id);
    if (key_length < 0 || (size_t)key_length >= sizeof(storage_key)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "metadata storage key is too long");
        goto done;
    }
    parent = open_asset_parent(config->storage_root, storage_key, 0700, leaf, error);
    if (parent < 0) goto done;
    if (!write_metadata_file(parent, leaf, serialized, serialized_length, error)) goto done;
    file_written = true;
    title = NULL;
    if (!vr_json_object_string(metadata, "title", &title, &title_length) ||
        !trim_title(title, title_length, &title, &title_length, &(size_t){0U}) ||
        memchr(title, '\0', title_length) != NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "YouTube metadata title missing or too long");
        status = 400;
        goto done;
    }
    (void)snprintf(size_text, sizeof(size_text), "%zu", serialized_length);
    if (!vr_db_transaction_begin(database, &transaction, error) ||
        !vr_db_transaction_query(transaction, ownership_sql, 1,
            (const char *const[]){task_id_lower}, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U ||
        strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") != 0) {
        vr_db_result_free(row);
        row = NULL;
        vr_error_set(error, VR_ERROR_NOT_FOUND, "V2 task ownership lost");
        status = 404;
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction, object_sql, 3,
            (const char *const[]){storage_key, digest_hex, size_text}, &row, error)) goto done;
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction, reference_sql, 2,
            (const char *const[]){storage_key, task_id_lower}, &row, error)) goto done;
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction, title_sql, 2,
            (const char *const[]){task_id_lower, title}, &row, error)) goto done;
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction, asset_sql, 5,
            (const char *const[]){asset_id, task_id_lower, storage_key,
                                  digest_hex, size_text}, &row, error) ||
        vr_db_result_rows(row) != 1U) goto done;
    const char *asset_json = vr_db_result_value(row, 0U, 0U, NULL);
    if (asset_json == NULL || !vr_json_parse(asset_json, strlen(asset_json),
            2U * 1024U * 1024U, &asset, error) || !vr_json_root_is_object(asset)) goto done;
    vr_db_result_free(row);
    row = NULL;
    outcome = vr_artifact_commit(&transaction, asset_id, storage_key, error);
    if (outcome != VR_ARTIFACT_COMMITTED) goto done;
    if (!metadata_action_response(view, asset, response, error)) goto done;
    status = 200;
    succeeded = true;
done:
    vr_db_result_free(task);
    vr_db_result_free(row);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    if (file_written && outcome == VR_ARTIFACT_ABORTED && parent >= 0) (void)unlinkat(parent, leaf, 0);
    if (parent >= 0) close(parent);
    vr_json_document_free(metadata);
    vr_json_document_free(view);
    vr_json_document_free(asset);
    free(fetched);
    free(serialized);
    free(source_url_owned);
    if (!succeeded) {
        free(*response);
        *response = NULL;
        if (status == 500) status = error_status(error);
    }
    return status;
}

int vr_task_youtube_metadata(vr_db_pool *database, const char *storage_root,
                             const char *task_id, char **response,
                             vr_error *error) {
    static const char task_sql[] =
        "SELECT source_type::text,source_url FROM tasks WHERE id=$1::uuid";
    static const char asset_sql[] =
        "SELECT storage_key FROM assets WHERE task_id=$1::uuid"
        " AND kind='metadata_json'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1";
    vr_db_result *task = NULL, *asset = NULL;
    vr_json_document *metadata = NULL, *output = NULL;
    char *bytes = NULL;
    size_t bytes_length = 0U;
    int status = 500;
    *response = NULL;
    if (!vr_db_query_params(database, task_sql, 1,
            (const char *const[]){task_id}, &task, error)) goto done;
    if (vr_db_result_rows(task) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "resource not found: task not found");
        status = 404;
        goto done;
    }
    const char *source_type = vr_db_result_value(task, 0U, 0U, NULL);
    if (source_type == NULL || strcmp(source_type, "youtube") != 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "not a YouTube task");
        status = 400;
        goto done;
    }
    const char *fallback_url = vr_db_result_value(task, 0U, 1U, NULL);
    if (fallback_url == NULL) fallback_url = "";
    /* libpq owns fallback_url until the task result is freed at done. */
    if (!vr_db_query_params(database, asset_sql, 1,
            (const char *const[]){task_id}, &asset, error)) goto done;
    if (vr_db_result_rows(asset) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "resource not found: YouTube metadata not fetched");
        status = 404;
        goto done;
    }
    const char *storage_key = vr_db_result_value(asset, 0U, 0U, NULL);
    if (!vr_storage_read_file(storage_root, storage_key, VR_YOUTUBE_METADATA_LIMIT,
                              &bytes, &bytes_length, error)) {
        status = error_status(error);
        goto done;
    }
    if (!vr_json_parse(bytes, bytes_length, VR_YOUTUBE_METADATA_LIMIT,
                       &metadata, error) || !vr_json_root_is_object(metadata)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "cached YouTube metadata corrupt");
        status = 400;
        goto done;
    }
    if (!metadata_normalize_document(&metadata,error) ||
        !metadata_view(metadata,fallback_url,&output,error)) {
        status=error_status(error);
        goto done;
    }
    size_t response_length = 0U;
    if (!vr_json_write(output, response, &response_length, error)) goto done;
    (void)response_length;
    status = 200;
done:
    vr_db_result_free(task);
    vr_db_result_free(asset);
    vr_json_document_free(metadata);
    vr_json_document_free(output);
    free(bytes);
    return status;
}

/* Rust uses DateTime<Utc>::to_rfc3339() here, rather than serde's Z.
 * Emit AutoSi fractional precision without changing the underlying instant
 * or a historical progress object's persisted, arbitrary updated_at value. */
#define VR_PROGRESS_US(expr) "to_char((" expr ") AT TIME ZONE 'UTC','US')"
#define VR_PROGRESS_RFC3339(expr) \
    "(to_char((" expr ") AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS') ||" \
    " CASE WHEN " VR_PROGRESS_US(expr) "='000000' THEN ''" \
    " WHEN right(" VR_PROGRESS_US(expr) ",3)='000' THEN '.'||left(" \
    VR_PROGRESS_US(expr) ",3) ELSE '.'||" VR_PROGRESS_US(expr) " END ||'+00:00')"

int vr_task_youtube_download_progress(vr_db_pool *database, const char *storage_root,
                                      const char *task_id, char **response,
                                      vr_error *error) {
    static const char task_exists_sql[] =
        "SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid)";
    static const char progress_legacy_sql[] =
        "WITH latest AS (SELECT id,state,last_error,updated_at,lease_until"
        " FROM vr2_jobs WHERE task_id=$1::uuid AND stage='download'"
        " ORDER BY generation DESC,created_at DESC LIMIT 1),"
        " metrics AS (SELECT p.job_id,p.downloaded_bytes,p.total_bytes,p.speed_bytes_per_second,"
        " p.eta_seconds,p.percent FROM vr2_download_progress p JOIN latest j ON p.job_id=j.id"
        " WHERE p.task_id=$1::uuid),"
        " raw AS (SELECT storage_key,size_bytes FROM assets WHERE task_id=$1::uuid"
        " AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1),"
        " saved AS (SELECT value_json FROM app_settings WHERE key='youtube.download_progress.'||$1::text)"
        " SELECT CASE WHEN j.id IS NULL THEN"
        " (jsonb_build_object('task_id',$1::uuid,"
        " 'status',COALESCE(s.value_json->'status',to_jsonb('idle'::text)),"
        " 'active',COALESCE(s.value_json->'active','false'::jsonb),"
        " 'progress',COALESCE(s.value_json->'progress','0'::jsonb),"
        " 'downloaded_bytes',COALESCE(s.value_json->'downloaded_bytes','0'::jsonb),"
        " 'total_bytes',COALESCE(s.value_json->'total_bytes','null'::jsonb),"
        " 'speed_bytes_per_second',COALESCE(s.value_json->'speed_bytes_per_second','null'::jsonb),"
        " 'eta_seconds',COALESCE(s.value_json->'eta_seconds','null'::jsonb),"
        " 'filename',COALESCE(s.value_json->'filename','null'::jsonb),"
        " 'error',COALESCE(s.value_json->'error','null'::jsonb),"
        " 'updated_at',COALESCE(s.value_json->'updated_at','null'::jsonb))||"
        " CASE WHEN i.status='processing' AND (i.lease_until IS NULL OR i.lease_until<=now())"
        " THEN jsonb_build_object('status','queued','active',false,"
        " 'error','Download owner lost; awaiting lease recovery','updated_at'," VR_PROGRESS_RFC3339("i.updated_at") ")"
        " WHEN i.status IN ('queued','pending') THEN jsonb_build_object('status','queued',"
        " 'active',false,'error',i.last_error,'updated_at'," VR_PROGRESS_RFC3339("i.updated_at") ")"
        " WHEN i.status='failed' THEN jsonb_build_object('status','failed','active',false,"
        " 'error',i.last_error)"
        " WHEN i.status='completed' THEN jsonb_build_object('status','completed','active',false,"
        " 'progress',100,'error',NULL)"
        " WHEN i.status='processing' THEN jsonb_build_object('active',true)"
        " ELSE '{}'::jsonb END)";
    static const char progress_native_sql[] =
        " ELSE jsonb_build_object('task_id',$1::uuid,"
        " 'status',CASE WHEN j.state='pending' THEN 'queued'"
        " WHEN j.state='running' AND j.lease_until>now() AND m.percent=99 THEN 'storing'"
        " WHEN j.state='running' AND j.lease_until>now() AND m.percent=95 THEN 'processing'"
        " WHEN j.state='running' AND j.lease_until>now() THEN 'downloading'"
        " WHEN j.state='running' THEN 'queued' WHEN j.state='awaiting' THEN 'processing'"
        " WHEN j.state='succeeded' THEN 'completed'"
        " WHEN j.state IN ('failed','canceled','unknown') THEN 'failed' ELSE 'idle' END,"
        " 'active',COALESCE(j.state='running' AND j.lease_until>now(),false),"
        " 'progress',CASE WHEN j.state='succeeded' THEN 100"
        " WHEN (j.state='running' AND j.lease_until>now()) OR j.state='failed'"
        " THEN COALESCE(m.percent,0) ELSE 0 END,"
        " 'downloaded_bytes',CASE WHEN j.state='succeeded' THEN COALESCE(a.size_bytes,0)"
        " WHEN (j.state='running' AND j.lease_until>now()) OR j.state='failed'"
        " THEN COALESCE(m.downloaded_bytes,0) ELSE 0 END,"
        " 'total_bytes',CASE WHEN j.state='succeeded' THEN a.size_bytes"
        " WHEN (j.state='running' AND j.lease_until>now()) OR j.state='failed' THEN m.total_bytes"
        " ELSE NULL END,"
        " 'speed_bytes_per_second',CASE WHEN (j.state='running' AND j.lease_until>now()) OR j.state='failed'"
        " THEN m.speed_bytes_per_second ELSE NULL END,"
        " 'eta_seconds',CASE WHEN j.state='succeeded' THEN 0 WHEN (j.state='running' AND j.lease_until>now()) OR j.state='failed'"
        " THEN m.eta_seconds ELSE NULL END,"
        " 'filename',CASE WHEN j.state='succeeded' AND a.storage_key IS NOT NULL"
        " THEN regexp_replace(a.storage_key,'^.*/','') ELSE NULL END,"
        " 'error',CASE WHEN j.state='succeeded' THEN NULL ELSE j.last_error END,"
        " 'updated_at'," VR_PROGRESS_RFC3339("j.updated_at") ") END::text,"
        " CASE WHEN j.state='succeeded' AND a.size_bytes IS NULL THEN a.storage_key END"
        " FROM (SELECT 1) AS singleton LEFT JOIN latest j ON true"
        " LEFT JOIN metrics m ON true LEFT JOIN raw a ON true"
        " LEFT JOIN saved s ON true LEFT JOIN operation_inbox i"
        " ON i.operation_key='youtube-download:'||$1::text";
    vr_db_result *row = NULL;
    int status = 500;
    *response = NULL;
    if (!vr_db_query_params(database, task_exists_sql, 1,
            (const char *const[]){task_id}, &row, error)) goto done;
    if (strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") != 0) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "resource not found: task not found");
        status = 404;
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    char progress_sql[sizeof(progress_legacy_sql) + sizeof(progress_native_sql) - 1U];
    memcpy(progress_sql, progress_legacy_sql, sizeof(progress_legacy_sql) - 1U);
    memcpy(progress_sql + sizeof(progress_legacy_sql) - 1U,
           progress_native_sql, sizeof(progress_native_sql));
    if (!vr_db_query_params(database, progress_sql, 1,
            (const char *const[]){task_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "download progress is unavailable");
        goto done;
    }
    const char *serialized = vr_db_result_value(row, 0U, 0U, NULL);
    size_t serialized_length = 0U;
    if (serialized == NULL) {
        vr_error_set(error, VR_ERROR_INTERNAL, "download progress is unavailable");
        goto done;
    }
    serialized_length = strlen(serialized);
    const char *storage_key = vr_db_result_value(row, 0U, 1U, NULL);
    if (storage_key != NULL) {
        uint64_t file_size = 0U;
        int descriptor = vr_storage_open_file(storage_root, storage_key, &file_size, error);
        if (descriptor < 0) goto done;
        (void)close(descriptor);
        vr_json_document *document = NULL;
        int64_t size = file_size > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)file_size;
        if (!vr_json_parse(serialized, serialized_length, 2U * 1024U * 1024U,
                           &document, error) ||
            !vr_json_object_set_i64(document, "downloaded_bytes", size, error) ||
            !vr_json_object_set_i64(document, "total_bytes", size, error) ||
            !vr_json_write(document, response, &serialized_length, error)) {
            vr_json_document_free(document);
            goto done;
        }
        vr_json_document_free(document);
    } else {
        *response = malloc(serialized_length + 1U);
        if (*response == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy download progress");
            goto done;
        }
        memcpy(*response, serialized, serialized_length + 1U);
    }
    status = 200;
done:
    vr_db_result_free(row);
    if (status != 200) {
        free(*response);
        *response = NULL;
        if (status == 500) status = error_status(error);
    }
    return status;
}
