#define _GNU_SOURCE

#include "videoroll/download_runtime.h"
#include "download_queue.h"
#include "videoroll/worker_policy.h"

#include "videoroll/download_reuse.h"
#include "download_local.h"
#include "videoroll/json.h"
#include "videoroll/storage.h"
#include "videoroll/youtube_sources.h"
#include "videoroll/youtube_meta.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <limits.h>
#include <poll.h>
#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MANUAL_DOWNLOAD_FILTER \
    "j.task_id=$1::uuid AND w.id=$2::uuid AND w.task_id=j.task_id " \
    "AND j.stage='download' AND j.state='pending' AND j.available_at<=now() " \
    "AND j.attempts<j.max_attempts AND w.current_stage='download' " \
    "AND w.state='running' AND w.generation=j.generation " \
    "AND w.configuration->'manual_download_only'='true'::jsonb " \
    "AND NOT (w.configuration ? 'source_recovery') " \
    "AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status " \
    "AND t.source_type IN ('local','youtube')"

static bool uuid_text(const char *value) {
    if (strlen(value) != 36U) return false;
    for (size_t index = 0; index < 36U; ++index) {
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (value[index] != '-') return false;
        } else if (strchr("0123456789abcdefABCDEF", value[index]) == NULL) {
            return false;
        }
    }
    return true;
}

static bool task_raw_key(const char *key, const char *task_id) {
    const char *identifier;
    if (!vr_storage_key_valid(key, strlen(key))) return false;
    if (strncmp(key, "v2/raw/", 7U) == 0) identifier = key + 7U;
    else if (strncmp(key, "raw/", 4U) == 0) identifier = key + 4U;
    else return false;
    return strlen(identifier) > 37U && strncasecmp(identifier, task_id, 36U) == 0 &&
           identifier[36] == '/';
}

typedef enum { ORDINARY_KEY_OWNED, ORDINARY_KEY_INVALID, ORDINARY_KEY_UNMIGRATED } ordinary_key_scope;

/* Match uuid 1.29.3 parse_str accepted forms for one storage path segment.
 * The result is canonical lowercase-independent hyphenated text. */
static bool ordinary_uuid_segment(const char *segment, size_t length, char uuid[37]) {
    if (length==38U && segment[0]=='{' && segment[37]=='}') {
        ++segment; length=36U;
    } else if (length==45U && strncasecmp(segment,"urn:uuid:",9U)==0) {
        segment+=9U; length=36U;
    }
    if (length==36U) {
        memcpy(uuid,segment,36U); uuid[36]='\0';
        return uuid_text(uuid);
    }
    if (length!=32U) return false;
    size_t cursor=0;
    for (size_t i=0;i<36U;++i) {
        if (i==8U || i==13U || i==18U || i==23U) uuid[i]='-';
        else uuid[i]=segment[cursor++];
    }
    uuid[36]='\0';
    return uuid_text(uuid);
}

/* Rust task_asset_key accepts legacy task-owned directories and the listed
 * native prefixes. Native keys without a recognized owner are deliberately
 * not migrated: the original accepts them, but this worker will neither
 * read nor restore an ambiguous path. Raw downloader output remains subject
 * to stricter task_raw_key, and manual / explicit recovery remain unchanged. */
static ordinary_key_scope ordinary_registered_key(const char *key, const char *task_id) {
    static const char *const legacy[]={"raw","final","sub","work","log","meta","dub"};
    static const char *const native[]={"raw","sub","render","dubbing","artifacts","youtube-meta","subtitles"};
    if (!key || !vr_storage_key_valid(key,strlen(key))) return ORDINARY_KEY_INVALID;
    const bool v2=strncmp(key,"v2/",3U)==0;
    const char *prefix=v2?key+3U:key;
    const char *slash=strchr(prefix,'/');
    if (!slash) return v2?ORDINARY_KEY_UNMIGRATED:ORDINARY_KEY_INVALID;
    size_t length=(size_t)(slash-prefix);
    const char *const *prefixes=v2?native:legacy;
    size_t count=v2?sizeof(native)/sizeof(native[0]):sizeof(legacy)/sizeof(legacy[0]);
    bool supported=false;
    for (size_t i=0;i<count;++i)
        if (strlen(prefixes[i])==length && memcmp(prefix,prefixes[i],length)==0) {supported=true;break;}
    if (!supported) return v2?ORDINARY_KEY_UNMIGRATED:ORDINARY_KEY_INVALID;
    const char *owner=slash+1U;
    const char *tail=strchr(owner,'/');
    size_t owner_length=tail?(size_t)(tail-owner):strlen(owner);
    char id[37];
    if (!ordinary_uuid_segment(owner,owner_length,id))
        return v2?ORDINARY_KEY_UNMIGRATED:ORDINARY_KEY_INVALID;
    if (strcasecmp(id,task_id)!=0) return ORDINARY_KEY_INVALID;
    if (!tail) return v2?ORDINARY_KEY_UNMIGRATED:ORDINARY_KEY_INVALID;
    return ORDINARY_KEY_OWNED;
}

typedef struct {
    vr_db_pool *database;
    const vr_config *config;
    const vr_download_job_lease *lease;
    bool *suspended;
    double pause_at, heartbeat_at;
    const volatile sig_atomic_t *stop;
    /* Optional proof guard for selected raw reuse leases. */
    bool (*scope_check)(void *context, vr_error *error);
    void *scope_context;
    double scope_at;
    const atomic_bool *cancel;
    vr_storage_digest_guard callback;
    void *callback_context;
} verification_guard;

static double verification_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static bool verification_active(void *context, vr_error *error) {
    verification_guard *guard = context;
    if (guard->stop && *guard->stop) {
        vr_error_set(error,VR_ERROR_CONFLICT,"local download worker stopping");
        return false;
    }
    if (guard->cancel && atomic_load(guard->cancel)) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"media probe canceled");
        return false;
    }
    if (guard->callback && !guard->callback(guard->callback_context,error)) return false;
    if (!guard->database) return true;
    double now = verification_now();
    if (guard->scope_check && now<=0.0) {
        vr_error_set(error,VR_ERROR_INTERNAL,"manual scope clock unavailable");
        return false;
    }
    if (now >= guard->pause_at) {
        if (!vr_download_queue_paused(guard->database, guard->suspended, error)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "verification pause check failed");
            return false;
        }
        if (*guard->suspended) {
            vr_error_set(error, VR_ERROR_CONFLICT, "global queue paused");
            return false;
        }
        guard->pause_at = now + 5.0;
    }
    /* Check scope before extending a lease whose proof may have changed.
     * Poll during controlled hashing and child waits, not for NULL callers. */
    if (guard->scope_check && now>=guard->scope_at) {
        if (!guard->scope_check(guard->scope_context,error)) return false;
        guard->scope_at=now+1.0;
    }
    if (now >= guard->heartbeat_at) {
        bool held = false;
        if (!vr_download_lease_heartbeat(guard->database,guard->lease->job_id,
                guard->lease->lease_token,guard->config->job_lease_seconds,&held,error)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "verification heartbeat failed");
            return false;
        }
        if (!held) {
            vr_error_set(error, VR_ERROR_CONFLICT, "worker lease lost during verification");
            return false;
        }
        guard->heartbeat_at = now + 30.0;
    }
    return true;
}

/* Force scope at an I/O boundary, with no added DB call for existing
 * ordinary/recovery callers. Never invoke while holding the settle tx. */
static bool verification_scope_boundary(verification_guard *guard,vr_error *error) {
    if (!guard || !guard->scope_check) return true;
    guard->scope_at=0.0;
    return verification_active(guard,error);
}

static void probe_child_io_exit(int error_fd,int cause) {
    if (error_fd>=0) {
        ssize_t n;
        do {n=write(error_fd,&cause,sizeof(cause));} while(n<0&&errno==EINTR);
    }
    _exit(127);
}

/* The probe opens the same regular file descriptor instead of resolving the key again. */
static bool probe_duration_impl(const char *binary, int file, verification_guard *guard,
                                bool rust_errors, int64_t *milliseconds, vr_video_probe *media,
                                bool subtitle, vr_error *error) {
    if (guard && !verification_active(guard,error)) return false;
    int output[2], spawn_error[2]={-1,-1};
    if (pipe(output)!=0) {
        if (rust_errors) {vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"ffprobe output pipe failed");return false;}
        goto unavailable;
    }
    /* A child that fails exec reports the actual OS errno; exit 127 can also
     * be a real executable's exit status and must not be guessed. CLOEXEC
     * means successful ffprobe and its descendants cannot keep the pipe open. */
    if (rust_errors && pipe2(spawn_error,O_CLOEXEC)!=0) {
        int cause=errno;close(output[0]);close(output[1]);
        vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"ffprobe spawn pipe failed");return false;
    }

    if (!verification_scope_boundary(guard,error)) {
        close(output[0]);close(output[1]);
        if (spawn_error[0]>=0) close(spawn_error[0]);
        if (spawn_error[1]>=0) close(spawn_error[1]);
        return false;
    }
#ifdef __linux__
    const pid_t parent=getpid();
#endif
    pid_t child = fork();
    if (child == 0) {
        if (spawn_error[0]>=0) close(spawn_error[0]);
#ifdef __linux__
        /* Only the dedicated local worker supplies a stop pointer. Its
         * one trusted FFprobe must not outlive a killed worker. */
        if (guard && guard->stop) {
            if (prctl(PR_SET_PDEATHSIG,SIGKILL,0L,0L,0L)) probe_child_io_exit(spawn_error[1],errno);
            if (getppid()!=parent) _exit(127);
        }
#endif
        if (guard && setpgid(0,0) != 0) probe_child_io_exit(spawn_error[1],errno);
        close(output[0]);
        int sink = open("/dev/null", O_WRONLY);
        if (sink < 0 || dup2(file, STDIN_FILENO) < 0 ||
            dup2(output[1], STDOUT_FILENO) < 0 || dup2(sink, STDERR_FILENO) < 0)
            probe_child_io_exit(spawn_error[1],errno);
        close(output[1]);
        close(sink);
        signal(SIGALRM, SIG_DFL);
        alarm(30U);
        execlp(binary, binary, "-v", "error", "-protocol_whitelist", "file",
               "-format_whitelist", "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm",
               "-show_entries", media ? "format=duration,format_name:stream=codec_type,codec_name,width,height,bit_rate,avg_frame_rate,r_frame_rate,pix_fmt,bits_per_raw_sample" : "format=duration:stream=codec_type",
               "-of", "json", "/proc/self/fd/0", (char *)NULL);
        probe_child_io_exit(spawn_error[1],errno);
    }
    int fork_error=errno;
    close(output[1]);
    if (spawn_error[1]>=0) close(spawn_error[1]);
    if (child < 0) {
        close(output[0]);
        if (spawn_error[0]>=0) close(spawn_error[0]);
        if (rust_errors) {vr_error_set_io(error,VR_ERROR_INTERNAL,fork_error,"ffprobe spawn failed");return false;}
        goto unavailable;
    }

    char buffer[16384];
    size_t length = 0;
    bool complete = false, interrupted = false;
    int status = 0;
    pid_t waited = 0;
    if (guard) {
        (void)setpgid(child,child);
        const int flags = fcntl(output[0],F_GETFL);
        double deadline = verification_now() + 30.0;
        if (flags >= 0 && fcntl(output[0],F_SETFL,flags|O_NONBLOCK) == 0) {
            while (length < sizeof(buffer) && verification_now() < deadline) {
                if (!verification_active(guard,error)) { interrupted = true; break; }
                if (!complete) {
                    ssize_t count = read(output[0],buffer+length,sizeof(buffer)-length);
                    if (count > 0) { length += (size_t)count; continue; }
                    if (count == 0) complete = true;
                    else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) break;
                }
                if (complete) {
                    waited = waitpid(child,&status,WNOHANG);
                    if (waited == child || (waited < 0 && errno != EINTR)) break;
                    (void)poll(NULL,0,100);
                } else {
                    struct pollfd pfd = {.fd=output[0],.events=POLLIN};
                    (void)poll(&pfd,1,100);
                }
            }
        }
        close(output[0]);
        if (waited != child) {
            (void)kill(-child,SIGKILL);
            (void)kill(child,SIGKILL);
            do { waited=waitpid(child,&status,0); } while (waited<0 && errno==EINTR);
            if (spawn_error[0]>=0) close(spawn_error[0]);
            if (interrupted) return false;
            if (rust_errors && verification_now()>=deadline) {
                vr_error_set(error,VR_ERROR_UNAVAILABLE,"source probe timed out");
                return false;
            }
            goto unavailable;
        }
    } else {
        while (length < sizeof(buffer)) {
            ssize_t count = read(output[0], buffer + length, sizeof(buffer) - length);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) {
                complete = count == 0;
                break;
            }
            length += (size_t)count;
        }
        close(output[0]);
        if (!complete) (void)kill(child, SIGKILL);
        do {
            waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
    }
    if (spawn_error[0]>=0) {
        int cause=0;ssize_t n;
        do {n=read(spawn_error[0],&cause,sizeof(cause));} while(n<0&&errno==EINTR);
        close(spawn_error[0]);
        if (n==(ssize_t)sizeof(cause) && cause) {
            vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"ffprobe spawn failed");return false;
        }
    }
    /* The child has been reaped. Accept no probe output after scope drift. */
    if (!verification_scope_boundary(guard,error)) return false;
    if (!complete || waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (rust_errors && complete && waited==child) {
            vr_error_set(error,VR_ERROR_UNAVAILABLE,
                WIFSIGNALED(status)&&WTERMSIG(status)==SIGALRM?"source probe timed out":"ffprobe cannot parse the rendered media");
            return false;
        }
        goto unavailable;
    }

    vr_json_document *document = NULL;
    if (!vr_json_parse(buffer, length, sizeof(buffer), &document, error)) {
        if (rust_errors) {vr_error_set(error,VR_ERROR_UNAVAILABLE,"invalid ffprobe output");return false;}
        goto unavailable;
    }
    vr_json_value root = vr_json_root_value(document);
    vr_json_value format = vr_json_object_get_value(document, root, "format");
    vr_json_value duration = vr_json_object_get_value(document, format, "duration");
    vr_json_value streams = vr_json_object_get_value(document, root, "streams");
    const char *duration_text;
    size_t duration_length;
    bool video = false, subrip = false;
    if (media) *media=(vr_video_probe){.width=1920U,.height=1080U,.frame_rate=30.0,.bit_depth=8U};
    for (size_t index = 0; index < vr_json_value_size(document, streams); ++index) {
        vr_json_value stream = vr_json_array_get_value(document, streams, index);
        vr_json_value codec_type = vr_json_object_get_value(document, stream, "codec_type");
        const char *type;
        size_t type_length;
        if (!vr_json_value_is_string(document,codec_type,&type,&type_length)) continue;
        if (!video && type_length == 5U && memcmp(type, "video", 5U) == 0) {
            video = true;
            if (media) {
                uint64_t w=0,h=0;
                vr_json_value_u64(document,vr_json_object_get_value(document,stream,"width"),&w);
                vr_json_value_u64(document,vr_json_object_get_value(document,stream,"height"),&h);
                media->width=w && w<=UINT32_MAX ? (uint32_t)w : 1920U;
                media->height=h && h<=UINT32_MAX ? (uint32_t)h : 1080U;
                const char *rate_keys[]={"avg_frame_rate","r_frame_rate"};
                for (size_t k=0;k<sizeof(rate_keys)/sizeof(*rate_keys);++k) {
                    const char *rate;
                    size_t n;
                    if (!vr_json_value_is_string(document,vr_json_object_get_value(document,stream,rate_keys[k]),&rate,&n)) continue;
                    if (!n||n>=sizeof(media->frame_rate_rational)||strlen(rate)!=n) continue;
                    size_t slash=strspn(rate,"0123456789");
                    if (!slash||rate[slash]!='/'||slash+1U>=n||strspn(rate+slash+1U,"0123456789")!=n-slash-1U) continue;
                    errno=0;
                    unsigned long a=strtoul(rate,NULL,10),b=strtoul(rate+slash+1U,NULL,10);
                    if (errno||!a||!b||a>INT_MAX||b>INT_MAX) continue;
                    media->frame_rate=(double)a/(double)b;
                    memcpy(media->frame_rate_rational,rate,n+1U);
                    break;
                }
                const char *depth,*pix;
                size_t depth_n,pix_n;
                if (vr_json_value_is_string(document,vr_json_object_get_value(document,stream,"bits_per_raw_sample"),&depth,&depth_n)
                    && depth_n&&depth_n<=2U&&strspn(depth,"0123456789")==depth_n) {
                    unsigned long bits=strtoul(depth,NULL,10);
                    if (bits>=8U&&bits<=16U) media->bit_depth=(unsigned)bits;
                } else if (vr_json_value_is_string(document,vr_json_object_get_value(document,stream,"pix_fmt"),&pix,&pix_n)
                    && strlen(pix)==pix_n) {
                    if (strstr(pix,"p010")||strstr(pix,"p10")) media->bit_depth=10U;
                    else if (strstr(pix,"p012")||strstr(pix,"p12")) media->bit_depth=12U;
                    else if (strstr(pix,"p016")||strstr(pix,"p16")||!strncmp(pix,"rgb48",5U)||
                        !strncmp(pix,"bgr48",5U)||!strncmp(pix,"rgba64",6U)||!strncmp(pix,"bgra64",6U)) media->bit_depth=16U;
                    else if (strstr(pix,"p14")) media->bit_depth=14U;
                    else if (strstr(pix,"p9")) media->bit_depth=9U;
                }
                const char *bitrate;
                size_t bitrate_n;
                if (vr_json_value_is_string(document,vr_json_object_get_value(document,stream,"bit_rate"),&bitrate,&bitrate_n)
                    && bitrate_n && bitrate[0]>='1' && bitrate[0]<='9') {
                    char *end;
                    errno=0;
                    unsigned long long n=strtoull(bitrate,&end,10);
                    if (!errno&&end==bitrate+bitrate_n) media->video_bitrate=(uint64_t)n;
                }
            } else break;
        } else if (media&&type_length==5U&&!memcmp(type,"audio",5U)) {
            media->has_audio=true;
        } else if (media&&!subrip&&type_length==8U&&!memcmp(type,"subtitle",8U)) {
            const char *codec;
            size_t n;
            subrip=vr_json_value_is_string(document,vr_json_object_get_value(document,stream,"codec_name"),&codec,&n)&&
                n==6U&&!memcmp(codec,"subrip",6U);
        }
    }
    if (media&&subrip) {
        const char *name;
        size_t n;
        if (vr_json_value_is_string(document,vr_json_object_get_value(document,format,"format_name"),&name,&n))
            media->soft_sub=n>=8U&&!memcmp(name,"matroska",8U)&&(n==8U||name[8]==',');
    }
    if (subtitle && !media->has_audio) {
        vr_json_document_free(document);
        return true;
    }
    bool valid = false;
    if ((video || subtitle) && vr_json_value_is_string(document, duration, &duration_text, &duration_length)) {
        char *end;
        double seconds = strtod(duration_text, &end);
        double rounded = round(seconds * 1000.0);
        if (end == duration_text + duration_length && isfinite(seconds) &&
            seconds >= 0.1 && (seconds >= (double)INT64_MAX/1000.0 || rounded >= (double)INT64_MAX) && rust_errors) {
            vr_json_document_free(document);
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"source duration invalid");
            return false;
        }
        if (end != duration_text && end == duration_text + duration_length && isfinite(rounded) &&
            (subtitle ? seconds>0 && seconds<=172800.0 : seconds>=0.1 && rounded<(double)INT64_MAX)) {
            *milliseconds = (int64_t)rounded;
            if (media) media->duration_seconds=seconds;
            valid = true;
        }
    }
    vr_json_document_free(document);
    if (valid) return true;
    if (subtitle) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"subtitle source duration invalid");
        return false;
    }
    if (rust_errors) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"media missing a valid video stream or duration");
        return false;
    }

unavailable:
    vr_error_set(error, VR_ERROR_UNAVAILABLE, "ffprobe did not return valid video duration");
    return false;
}

static bool probe_duration(const char *binary, int file, verification_guard *guard,
                           int64_t *milliseconds, vr_error *error) {
    return probe_duration_impl(binary,file,guard,false,milliseconds,NULL,false,error);
}

bool vr_probe_video_dimensions(const char *binary,int file,uint32_t dimensions[2],vr_error *error) {
    return vr_probe_video_dimensions_controlled(binary,file,dimensions,NULL,NULL,error);
}

bool vr_probe_video_dimensions_controlled(const char *binary,int file,uint32_t dimensions[2],
    vr_storage_digest_guard callback,void *context,vr_error *error) {
    vr_video_probe media;
    if (!vr_probe_video_controlled(binary,file,&media,callback,context,error)) return false;
    dimensions[0]=media.width;dimensions[1]=media.height;
    return true;
}

bool vr_probe_video_controlled(const char *binary,int file,vr_video_probe *media,
    vr_storage_digest_guard callback,void *context,vr_error *error) {
    verification_guard guard={.callback=callback,.callback_context=context};
    int64_t duration;
    return probe_duration_impl(binary,file,&guard,true,&duration,media,false,error);
}

bool vr_probe_subtitle_media(const char *binary,int file,vr_video_probe *media,
    vr_storage_digest_guard callback,void *context,vr_error *error) {
    verification_guard guard={.callback=callback,.callback_context=context};
    int64_t duration;
    return probe_duration_impl(binary,file,&guard,true,&duration,media,true,error);
}

bool vr_download_probe_duration(const char *binary, int file,
                                int64_t *milliseconds, vr_error *error) {
    return probe_duration(binary,file,NULL,milliseconds,error);
}

bool vr_download_probe_duration_cancelable(const char *binary,int file,
    const atomic_bool *cancel,int64_t *milliseconds,vr_error *error) {
    verification_guard guard = {.cancel=cancel};
    return probe_duration_impl(binary,file,&guard,true,milliseconds,NULL,false,error);
}

bool vr_download_probe_duration_worker(vr_db_pool *database, const vr_config *config,
    const vr_download_job_lease *lease, bool *suspended, int file,
    int64_t *milliseconds, vr_error *error) {
    verification_guard guard = {.database=database,.config=config,.lease=lease,.suspended=suspended};
    return probe_duration(config->ffprobe_binary,file,&guard,milliseconds,error);
}

static bool changed_one(vr_db_transaction *transaction, const char *sql,
                        int count, const char *const args[], vr_error *error) {
    vr_db_result *result = NULL;
    if (!vr_db_transaction_query(transaction, sql, count, args, &result, error))
        return false;
    unsigned long changed;
    bool okay = vr_db_result_affected_rows(result, &changed) && changed == 1UL;
    vr_db_result_free(result);
    if (!okay) vr_error_set(error, VR_ERROR_CONFLICT, "manual download evidence changed");
    return okay;
}

static bool lock_row(vr_db_transaction *transaction, const char *sql,
                     int count, const char *const args[], vr_error *error) {
    vr_db_result *result = NULL;
    if (!vr_db_transaction_query(transaction, sql, count, args, &result, error))
        return false;
    bool found = vr_db_result_rows(result) == 1U;
    vr_db_result_free(result);
    if (!found) vr_error_set(error, VR_ERROR_CONFLICT, "manual download is no longer eligible");
    return found;
}

bool vr_download_reuse(vr_db_pool *database, const vr_config *config,
                       const char *task_id, const char *workflow_id,
                       bool *settled, vr_error *error) {
    static const char select_asset[] =
        "SELECT a.id::text,a.storage_key,a.sha256,a.size_bytes::text,t.source_type::text,"
        "t.source_url,j.id::text FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id "
        "JOIN tasks t ON t.id=j.task_id JOIN LATERAL (SELECT id,storage_key,sha256,size_bytes "
        "FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind "
        "ORDER BY created_at DESC,id DESC LIMIT 1) a ON true WHERE " MANUAL_DOWNLOAD_FILTER;
    const char *args[] = {task_id, workflow_id};
    enum { ASSET_ID, STORAGE_KEY, SHA256, SIZE, SOURCE_TYPE, SOURCE_URL, JOB_ID, FIELD_COUNT };
    char *fields[FIELD_COUNT] = {0};
    vr_db_result *asset = NULL;
    vr_db_transaction *transaction = NULL;
    bool okay = false;
    int descriptor = -1;
    *settled = false;

    if (!uuid_text(task_id) || !uuid_text(workflow_id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "task and workflow must be UUIDs");
        return false;
    }
    if (!vr_db_query_params(database, select_asset, 2, args, &asset, error)) goto done;
    if (vr_db_result_rows(asset) == 0U) {
        okay = true;
        goto done;
    }
    for (size_t index = 0U; index < FIELD_COUNT; ++index) {
        const char *value = vr_db_result_value(asset, 0, index, NULL);
        if (value == NULL) continue;
        fields[index] = strdup(value);
        if (fields[index] == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy download evidence");
            goto done;
        }
    }
    vr_db_result_free(asset);
    asset = NULL;
    const char *asset_id = fields[ASSET_ID];
    const char *key = fields[STORAGE_KEY];
    const char *expected_hash = fields[SHA256];
    const char *expected_size = fields[SIZE];
    const char *source_type = fields[SOURCE_TYPE];
    const char *source_url = fields[SOURCE_URL];
    const char *job_id = fields[JOB_ID];
    if (key == NULL || !task_raw_key(key, task_id)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "registered raw asset is outside the task raw directory");
        goto done;
    }
    char video_id[12];
    if (strcmp(source_type, "youtube") == 0 &&
        (source_url == NULL || !vr_youtube_video_id_from_url(source_url, video_id, error))) {
        if (source_url == NULL) vr_error_set(error, VR_ERROR_CONFLICT, "missing YouTube source");
        goto done;
    }
    uint64_t size, opened_size;
    struct stat before, after;
    int64_t milliseconds;
    char hash[65], size_text[32], duration_text[32];
    descriptor = vr_storage_open_file(config->storage_root, key, &opened_size, error);
    if (descriptor < 0) goto done;
    if (fstat(descriptor, &before) != 0) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to inspect registered source");
        goto done;
    }
    if (!vr_storage_fd_sha256(descriptor, hash, &size, error)) goto done;
    (void)snprintf(size_text, sizeof(size_text), "%" PRIu64, size);
    if (size == 0U || size != opened_size ||
        (expected_hash != NULL && strcasecmp(expected_hash, hash) != 0) ||
        (expected_size != NULL && strcmp(expected_size, size_text) != 0)) {
        vr_error_set(error, VR_ERROR_CONFLICT, "registered source checksum or size mismatch");
        goto done;
    }
    if (!vr_download_probe_duration(config->ffprobe_binary, descriptor,
                                    &milliseconds, error)) goto done;
    (void)snprintf(duration_text, sizeof(duration_text), "%" PRId64, milliseconds);

    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if (!lock_row(transaction,
                  "SELECT 1 WHERE pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",
                  0, NULL, error) ||
        !lock_row(transaction, "SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE", 1,
                  args, error) ||
        !lock_row(transaction, "SELECT id FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE", 1,
                  (const char *const[]){workflow_id}, error) ||
        !lock_row(transaction, "SELECT id FROM vr2_jobs WHERE id=$1::uuid FOR UPDATE", 1,
                  (const char *const[]){job_id}, error)) goto done;

    /* This path only verifies an existing file. Claim and completion can therefore
     * be committed together, with no media work or waiting under database locks. */
    if (!lock_row(transaction,
        "SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id "
        "JOIN tasks t ON t.id=j.task_id WHERE " MANUAL_DOWNLOAD_FILTER
        " AND j.id=$3::uuid AND t.source_type::text=$4 AND t.source_url IS NOT DISTINCT FROM $5::text"
        " AND NOT EXISTS(SELECT 1 FROM app_settings WHERE key='workflow.global_pause'"
        " AND value_json->'paused'='true'::jsonb)",
        5, (const char *const[]){task_id, workflow_id, job_id, source_type, source_url}, error))
        goto done;

    int current = vr_storage_open_file(config->storage_root, key, &opened_size, error);
    if (current < 0) goto done;
    bool same_file = fstat(current, &after) == 0 &&
        before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
        opened_size == size && before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
        before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
    close(current);
    if (!same_file) {
        vr_error_set(error, VR_ERROR_CONFLICT, "registered source changed during verification");
        goto done;
    }

    if (!changed_one(transaction,
        "UPDATE assets SET duration_ms=$4::bigint WHERE id=$1::uuid AND storage_key=$2 "
        "AND task_id=$3::uuid AND kind='video_raw'::asset_kind "
        "AND sha256 IS NOT DISTINCT FROM $5::text AND size_bytes IS NOT DISTINCT FROM $6::bigint "
        "AND id=(SELECT id FROM assets WHERE task_id=$3::uuid AND kind='video_raw'::asset_kind "
        "ORDER BY created_at DESC,id DESC LIMIT 1)",
        6, (const char *const[]){asset_id, key, task_id, duration_text, expected_hash, expected_size}, error))
        goto done;
    if (strncmp(key, "v2/", 3U) == 0 &&
        (!changed_one(transaction,
            "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) "
            "VALUES($1,$2,$3::bigint,'live',now()+interval '2 days') "
            "ON CONFLICT(storage_key) DO UPDATE SET checksum_sha256=excluded.checksum_sha256,"
            "size_bytes=excluded.size_bytes,state='live',updated_at=now(),"
            "retain_until=GREATEST(storage_objects.retain_until,excluded.retain_until) "
            "WHERE storage_objects.state<>'deleting'",
            3, (const char *const[]){key, hash, size_text}, error) ||
         !lock_row(transaction,
            "WITH ref AS (INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) "
            "VALUES($1,'workflow',$2::uuid,'video_raw') ON CONFLICT DO NOTHING RETURNING 1) "
            "SELECT 1 FROM ref UNION ALL SELECT 1 FROM storage_object_refs "
            "WHERE storage_key=$1 AND owner_type='workflow' AND owner_id=$2::uuid "
            "AND role='video_raw' LIMIT 1",
            2, (const char *const[]){key, workflow_id}, error))) goto done;

    if (!changed_one(transaction,
        "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) "
        "SELECT gen_random_uuid(),workflow_id,id,'job.claimed',jsonb_build_object("
        "'stage',stage,'attempts',attempts+1,'previous_state',state,"
        "'previous_lease_until',lease_until,'lease_token',gen_random_uuid()) "
        "FROM vr2_jobs WHERE id=$1::uuid AND state='pending'",
        1, (const char *const[]){job_id}, error)) goto done;

    if (!changed_one(transaction,
        "UPDATE vr2_jobs SET state='succeeded',attempts=attempts+1,started_at=COALESCE(started_at,now()),"
        "result=jsonb_build_object('source','existing_asset','storage_key',$2::text,'sha256',$3::text,"
        "'size_bytes',$4::bigint),last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=now(),"
        "updated_at=now() WHERE id=$1::uuid",
        4, (const char *const[]){job_id, key, hash, size_text}, error) ||
        !changed_one(transaction, "UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1::uuid",
            1, (const char *const[]){workflow_id}, error) ||
        !changed_one(transaction,
            "UPDATE tasks SET status=CASE WHEN status IN ('created','ingested') "
            "THEN 'downloaded'::task_status ELSE status END,updated_at=CASE WHEN status IN ('created','ingested') "
            "THEN now() ELSE updated_at END WHERE id=$1::uuid", 1, args, error) ||
        !changed_one(transaction,
            "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) "
            "SELECT gen_random_uuid(),workflow_id,id,'job.succeeded',jsonb_build_object('stage',stage,'result',result) "
            "FROM vr2_jobs WHERE id=$1::uuid", 1, (const char *const[]){job_id}, error) ||
        !changed_one(transaction,
            "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) "
            "VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'workflow.succeeded','{}'::jsonb)",
            2, (const char *const[]){workflow_id, job_id}, error)) goto done;

    okay = vr_db_transaction_commit(transaction, error);
    transaction = NULL;
    *settled = okay;
done:
    if (descriptor >= 0) close(descriptor);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_db_result_free(asset);
    for (size_t index = 0U; index < FIELD_COUNT; ++index) free(fields[index]);
    return okay;
}

static int open_recovery_parent(const char *root, const char *key, vr_error *error);

/* Historical receipt proof is the original Rust 64 ASCII hex requirement.
 * Presence is not enough, and an empty file is never treated as verified. */
static bool ordinary_verified_checksum(const char *sha) {
    return sha && strlen(sha)==64U && strspn(sha,"0123456789abcdefABCDEF")==64U;
}

/* Bind the URL and the latest raw asset (including absence) to this attempt. */
typedef struct {
    vr_db_pool *database;
    const vr_download_job_lease *lease;
    const char *url,*asset_id,*key,*sha,*size;
    bool transfer;
} manual_reuse_scope;

static bool manual_reuse_scope_check(void *context,vr_error *error) {
    const manual_reuse_scope *scope=context;
    const vr_download_job_lease *lease=scope->lease;
    vr_db_transaction *tx=NULL;
    vr_db_result *row=NULL;
    bool okay=false;
    char generation[16];
    (void)snprintf(generation,sizeof(generation),"%d",lease->generation);
    /* Bound server-side proof work without changing a pooled connection's
     * global settings. The existing pool-acquire timeout still applies;
     * synchronous libpq socket I/O is not an absolute wall-clock deadline. */
    if (!vr_db_transaction_begin(scope->database,&tx,error) ||
        !vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&row,error)) goto done;
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='1s'",0,NULL,&row,error)) goto done;
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,"SET LOCAL lock_timeout='250ms'",0,NULL,&row,error)) goto done;
    vr_db_result_free(row);row=NULL;
    if (!vr_db_transaction_query(tx,
        "SELECT EXISTS(SELECT 1 FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id"
        " JOIN vr2_jobs j ON j.workflow_id=w.id"
        " WHERE t.id=$1::uuid AND w.id=$2::uuid AND j.id=$3::uuid AND j.lease_token=$4::uuid"
        " AND j.state='running' AND j.lease_until>clock_timestamp() AND w.generation=j.generation"
        " AND j.task_id=t.id AND j.generation=$10::int"
        " AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status AND t.source_type='youtube' AND t.source_url=$5"
        " AND w.state='running' AND w.current_stage='download' AND j.stage='download'"
        " AND w.configuration->'manual_download_only'='true'::jsonb"
        " AND w.configuration->'manual_download_enqueued'='true'::jsonb AND NOT (w.configuration ? 'source_recovery')"
        " AND (NOT $11::boolean OR NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation))"
        " AND (($11::boolean AND $6::uuid IS NULL AND NOT EXISTS(SELECT 1 FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind))"
        " OR EXISTS(SELECT 1 FROM assets a WHERE a.task_id=t.id"
        " AND a.id=$6::uuid AND a.kind='video_raw'::asset_kind AND a.storage_key=$7"
        " AND (($11::boolean AND a.sha256 IS NOT DISTINCT FROM $8::text AND a.size_bytes IS NOT DISTINCT FROM $9::bigint)"
        " OR (NOT $11::boolean AND a.sha256=$8 AND a.size_bytes=$9::bigint))"
        " AND a.id=(SELECT id FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1)"
        " AND (SELECT count(*) FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind AND storage_key=$7)=1))"
        " AND NOT EXISTS(SELECT 1 FROM operation_inbox op WHERE op.operation_key='youtube-download:'||t.id::text"
        " AND op.status IN ('pending','queued','processing','unknown')))",
        11,(const char *const[]){lease->task_id,lease->workflow_id,lease->job_id,lease->lease_token,
                                scope->url,scope->asset_id,scope->key,scope->sha,scope->size,generation,
                                scope->transfer?"true":"false"},&row,error)) goto done;
    const char *eligible=vr_db_result_value(row,0,0,NULL);
    if (vr_db_result_type(row)!=VR_DB_RESULT_ROWS || vr_db_result_rows(row)!=1U ||
        vr_db_result_columns(row)!=1U || !eligible ||
        (strcmp(eligible,"t")!=0 && strcmp(eligible,"f")!=0)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"invalid manual enqueued scope result");goto done;
    }
    if (strcmp(eligible,"f")==0) {
        vr_error_set(error,VR_ERROR_CONFLICT,"manual enqueued raw proof changed after claim");goto done;
    }
    okay=true;
done:
    vr_db_result_free(row);
    if (tx) vr_db_transaction_rollback(tx);
    return okay;
}

typedef struct {
    vr_db_pool *database;
    const vr_download_job_lease *lease;
    const vr_local_raw *raw;
    bool changed;
} local_scope;

/* Recheck the claim snapshot during verification, then under settlement locks. */
static bool local_proof_current(local_scope *scope, vr_db_transaction *tx, vr_error *error) {
    static const char sql[]=
        "SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " JOIN tasks t ON t.id=j.task_id JOIN assets a ON a.task_id=t.id"
        " WHERE j.id=$1::uuid AND j.workflow_id=$2::uuid AND j.task_id=$3::uuid"
        " AND j.state='running' AND j.stage='download' AND j.lease_token=$4::uuid"
        " AND j.lease_until>clock_timestamp() AND j.generation=$5::int AND w.generation=j.generation"
        " AND w.state='running' AND w.current_stage=j.stage AND t.runtime_owner='rust'"
        " AND a.id=$6::uuid AND a.storage_key=$7 AND a.sha256=$8 AND a.size_bytes=$9::bigint"
        " AND a.id=(SELECT id FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind"
        " ORDER BY created_at DESC,id DESC LIMIT 1)"
        " AND " VR_LOCAL_DOWNLOAD_SCOPE;
    const vr_download_job_lease *lease=scope->lease;
    const vr_local_raw *raw=scope->raw;
    char generation[16];
    (void)snprintf(generation,sizeof(generation),"%d",lease->generation);
    const char *args[]={lease->job_id,lease->workflow_id,lease->task_id,lease->lease_token,
                        generation,raw->id,raw->key,raw->sha,raw->size};
    vr_db_result *row=NULL;
    if (tx ? !vr_db_transaction_query(tx,sql,9,args,&row,error)
           : !vr_db_query_params(scope->database,sql,9,args,&row,error)) return false;
    scope->changed=vr_db_result_rows(row)!=1U;
    vr_db_result_free(row);
    if (scope->changed) vr_error_set(error,VR_ERROR_CONFLICT,"local raw lease or proof changed");
    return !scope->changed;
}

static bool local_scope_check(void *context, vr_error *error) {
    return local_proof_current(context,NULL,error);
}

/* Bounded ordinary download. A missing registered source requires its exact
 * historical checksum/path proof; Index-Echo is deliberately not claimed. */
static bool ordinary_download(vr_db_pool *database, const vr_config *config,
                              const char *task_id, const char *workflow_id, bool acquire,
                              const vr_download_job_lease *selected, bool manual_enqueued, bool manual_transfer,
                              const vr_local_raw *local, bool *settled, vr_error *error) {
    if (local && (!selected || acquire || manual_enqueued || manual_transfer)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"local worker requires a reuse-only lease");return false;
    }
    /* A resident already owns the lease selected under VR_DOWNLOAD_RESIDENT_SCOPE.
     * Independent manual transfer admission remains hard-disabled. */
    if (manual_transfer && (!manual_enqueued || !acquire ||
                            (!selected && !vr_download_manual_transfer_authorized()))) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"manual enqueued transfer authority not qualified");return false;
    }
    *settled = false;
    const char *backend = getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if (backend && strcmp(backend,"index-echo")==0) return selected ?
        vr_download_worker_scope_defer(database,selected,"Index-Echo execution not migrated",error) : true;
    if (!uuid_text(task_id) || !uuid_text(workflow_id)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"task and workflow must be UUIDs");
        return false;
    }
    const char *params[]={task_id,workflow_id};
    enum { ID, KEY, SHA, SIZE, TYPE, URL, N };
    char *fields[N]={0};
    vr_db_result *row=NULL;
    vr_db_transaction *tx=NULL;
    vr_download_job_lease lease={0};
    bool claimed=selected!=NULL, suspended=false, okay=false, fresh=false, historical=false;
    if (selected) lease=*selected;
    const char *outside_scope=NULL;
    bool mapped_failure=false, invalid_dispatch=false, commit_uncertain=false;
    vr_error dispatch_error={0};
    char *candidate_key=NULL;
    vr_youtube_downloaded_info *info=NULL;
    vr_youtube_downloaded_cover *cover=NULL;
    int fd=-1, destination=-1;
    manual_reuse_scope manual_scope={0};
    verification_guard guard={.database=database,.config=config,.lease=&lease,.suspended=&suspended};
    local_scope scope_local={.database=database,.lease=&lease,.raw=local};
    if (local) {
        guard.stop=local->stop;
        guard.scope_check=local_scope_check;
        guard.scope_context=&scope_local;
    }
    if (selected && !verification_active(&guard,error)) goto done;
    if (!vr_db_query_params(database,
        "SELECT a.id::text,a.storage_key,a.sha256,a.size_bytes::text,t.source_type::text,t.source_url"
        " FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id"
        " LEFT JOIN LATERAL (SELECT id,storage_key,sha256,size_bytes FROM assets"
        " WHERE task_id=t.id AND kind='video_raw'::asset_kind"
        " ORDER BY created_at DESC,id DESC LIMIT 1) a ON true"
        " WHERE t.id=$1::uuid AND w.id=$2::uuid AND t.runtime_owner='rust'"
        " AND t.status<>'canceled'::task_status AND ($3::boolean OR t.source_type IN ('local','youtube'))"
        " AND w.state='running' AND w.current_stage='download'"
        " AND (($4::boolean AND t.source_type='youtube' AND w.configuration->'manual_download_only'='true'::jsonb"
        " AND w.configuration->'manual_download_enqueued'='true'::jsonb)"
        " OR (NOT $4::boolean AND NOT COALESCE(w.configuration->'manual_download_only'='true'::jsonb,false)))"
        " AND NOT (w.configuration ? 'source_recovery')",
        4,(const char *const[]){task_id,workflow_id,acquire?"true":"false",manual_enqueued?"true":"false"},&row,error)) goto done;
    if (vr_db_result_rows(row)==0U) {
        if (selected) outside_scope="ordinary workflow changed after claim";
        else okay=true;
        goto done;
    }
    for (size_t i=0;i<N;++i) {
        const char *value=vr_db_result_value(row,0,i,NULL);
        if (value && !(fields[i]=strdup(value))) {
            vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"unable to copy raw evidence"); goto done;
        }
    }
    vr_db_result_free(row); row=NULL;
    if (local && (!fields[TYPE] || strcmp(fields[TYPE],"local") ||
        !fields[ID] || strcmp(fields[ID],local->id) || !fields[KEY] || strcmp(fields[KEY],local->key) ||
        !fields[SHA] || strcmp(fields[SHA],local->sha) || !fields[SIZE] || strcmp(fields[SIZE],local->size))) {
        outside_scope="local raw proof changed after claim";goto done;
    }
    fresh=fields[ID]==NULL;
    if (fresh && !acquire) {okay=true;goto done;}
    char video[12];
    /* Rust dispatch validates source before accessing media. A real run claims
     * and settles recognized invalid-source errors; reuse-only stays narrow. */
    if (strcmp(fields[TYPE],"youtube")==0) {
        if (!fields[URL]) {
            vr_error_set(&dispatch_error,VR_ERROR_INVALID_ARGUMENT,"missing YouTube source");
            invalid_dispatch=true;
        } else if (!vr_youtube_video_id_from_url(fields[URL],video,&dispatch_error)) {
            invalid_dispatch=true;
        }
    } else if (strcmp(fields[TYPE],"local")!=0) {
        vr_error_set(&dispatch_error,VR_ERROR_INVALID_ARGUMENT,"unsupported V2 download source");
        invalid_dispatch=true;
    } else if (fresh) {
        vr_error_set(&dispatch_error,VR_ERROR_CONFLICT,"local task has no registered video_raw; upload it before starting");
        invalid_dispatch=true;
    }
    if (invalid_dispatch && !acquire) {okay=true;goto done;}
    if (!invalid_dispatch && !fresh) {
        ordinary_key_scope scope=ordinary_registered_key(fields[KEY],task_id);
        if (scope==ORDINARY_KEY_INVALID && acquire) {
            vr_error_set(&dispatch_error,VR_ERROR_CONFLICT,"source storage key does not belong to task");
            invalid_dispatch=true;
        } else if (scope!=ORDINARY_KEY_OWNED) {
            if (selected) outside_scope="registered media namespace not migrated";
            else okay=true;
            goto done;
        }
    }
    uint64_t opened_size=0,size=0;
    if (!fresh && !invalid_dispatch) {
        fd=vr_storage_open_file(config->storage_root,fields[KEY],&opened_size,error);
        if (local && fd<0) {outside_scope="local raw file unavailable";goto done;}
        if (fd<0) {
            if (error->code!=VR_ERROR_NOT_FOUND) {
                if (!acquire || !error->system_errno) {
                    if (selected && !error->system_errno) outside_scope="registered media path not safely readable";
                    goto done;
                }
                /* Definite syscall failure can settle under the scoped lease,
                 * without guessing that a registered inaccessible file is absent. */
                dispatch_error=*error;invalid_dispatch=true;
            } else {
                vr_error_clear(error);
                if (!acquire) {okay=true;goto done;}
                historical=true;
            }
        } else if (opened_size==0) {
            /* fstat on the safe regular-file descriptor proves zero bytes.
             * Rust's ordinary early reuse requires >0. When the checksum is
             * absent/invalid or this is local, its next branch fails before
             * any transfer; execute that same failure without modifying the
             * zero file. A YouTube file with a valid proof could be a normal
             * downloader destination, so retain the no-overwrite scope fence. */
            if (acquire && (!ordinary_verified_checksum(fields[SHA]) ||
                            strcmp(fields[TYPE],"local")==0)) {
                close(fd); fd=-1;
                historical=true;
            } else {
                if (selected) outside_scope="empty registered media path requires reconciliation";
                else okay=true;
                goto done;
            }
        }
    }
    if (manual_transfer && !selected) {
        const char *proof[]={fields[ID],fields[KEY],fields[SHA],fields[SIZE],fields[URL]};
        if (!fields[URL] || !vr_download_claim_manual_enqueued_transfer(database,task_id,workflow_id,
            config->job_lease_seconds,proof,&lease,&claimed,error)) goto done;
    } else if (manual_enqueued && !manual_transfer) {
        /* Only verified, present, task-owned raw reuse. The earlier lookup is
         * not authority: claim checks the same latest asset proof atomically. */
        uint64_t verified_size=0;
        char verified_sha[65], verified_bytes[32];
        if (fd<0 || fresh || historical || invalid_dispatch || !ordinary_verified_checksum(fields[SHA]) ||
            !fields[SIZE] || !task_raw_key(fields[KEY],task_id)) {okay=true;goto done;}
        if (!vr_storage_fd_sha256(fd,verified_sha,&verified_size,error)) goto done;
        (void)snprintf(verified_bytes,sizeof(verified_bytes),"%" PRIu64,verified_size);
        if (!verified_size || verified_size!=opened_size || strcasecmp(verified_sha,fields[SHA])!=0 ||
            strcmp(verified_bytes,fields[SIZE])!=0) {okay=true;goto done;}
        const char *proof[]={fields[ID],fields[KEY],fields[SHA],fields[SIZE],fields[URL]};
        if (!vr_download_claim_manual_enqueued(database,task_id,workflow_id,config->job_lease_seconds,
                                                proof,&lease,&claimed,error)) goto done;
    } else if (!selected && !vr_download_claim_ordinary(database,task_id,workflow_id,config->job_lease_seconds,
                                   &lease,&claimed,error)) goto done;
    if (!claimed) {okay=true;goto done;}
    if (manual_enqueued) {
        manual_scope=(manual_reuse_scope){.database=database,.lease=&lease,.url=fields[URL],
            .asset_id=fields[ID],.key=fields[KEY],.sha=fields[SHA],.size=fields[SIZE],.transfer=manual_transfer};
        guard.scope_check=manual_reuse_scope_check;
        guard.scope_context=&manual_scope;
        if (!verification_scope_boundary(&guard,error)) goto done;
    }
    if (invalid_dispatch) {*error=dispatch_error;mapped_failure=true;goto done;}
    const bool transferred=fresh||historical;
    if (historical) {
        if (!ordinary_verified_checksum(fields[SHA])) {
            vr_error_set(error,VR_ERROR_CONFLICT,"missing registered source has no verified checksum");goto done;
        }
        if (strcmp(fields[TYPE],"youtube")!=0) {
            vr_error_set(error,VR_ERROR_CONFLICT,"local task has no registered video_raw; upload it before starting");goto done;
        }
    }
    if (transferred) {
        if (!verification_active(&guard,error)) goto done;
        /* Bind admission to either no asset or the exact latest historical
         * proof. The same proof is locked again before durable settlement. */
        if (!vr_db_query_params(database,
            "SELECT EXISTS(SELECT 1 FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id"
            " JOIN vr2_jobs j ON j.workflow_id=w.id WHERE t.id=$1::uuid AND w.id=$2::uuid"
            " AND t.source_url=$3 AND t.source_type='youtube' AND t.runtime_owner='rust'"
            " AND t.status<>'canceled'::task_status AND w.state='running' AND w.current_stage='download'"
            " AND j.id=$4::uuid AND j.state='running' AND j.lease_token=$5::uuid"
            " AND j.lease_until>clock_timestamp() AND w.generation=j.generation"
            " AND ((NOT $10::boolean AND NOT COALESCE(w.configuration->'manual_download_only'='true'::jsonb,false))"
            " OR ($10::boolean AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)"
            " AND w.configuration->'manual_download_only'='true'::jsonb"
            " AND w.configuration->'manual_download_enqueued'='true'::jsonb"
            " AND NOT EXISTS(SELECT 1 FROM operation_inbox op WHERE op.operation_key='youtube-download:'||t.id::text"
            " AND op.status IN ('pending','queued','processing','unknown'))))"
            " AND NOT (w.configuration ? 'source_recovery'))"
            " AND (($6::uuid IS NULL AND NOT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind))"
            " OR EXISTS(SELECT 1 FROM assets a WHERE a.id=$6::uuid AND a.task_id=$1::uuid"
            " AND a.kind='video_raw'::asset_kind AND a.storage_key=$7::text"
            " AND a.sha256 IS NOT DISTINCT FROM $8::text AND a.size_bytes IS NOT DISTINCT FROM $9::bigint"
            " AND a.id=(SELECT id FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1)))",
            10,(const char *const[]){task_id,workflow_id,fields[URL],lease.job_id,lease.lease_token,
                                   fields[ID],fields[KEY],fields[SHA],fields[SIZE],manual_transfer?"true":"false"},&row,error)) goto done;
        const char *eligible=vr_db_result_value(row,0,0,NULL);
        bool absent=eligible && strcmp(eligible,"t")==0;
        vr_db_result_free(row);row=NULL;
        if (!absent) {vr_error_set(error,VR_ERROR_CONFLICT,"registered source changed before transfer");goto done;}
        char root[128];
        (void)snprintf(root,sizeof(root),"v2/raw/%s",task_id);
        if (!vr_storage_create_directories(config->storage_root,root,0755U,error)) goto done;
        /* Rust ingest checks completed root media before backend directories. */
        uint64_t root_size=0;
        int64_t root_duration=0;
        if (!vr_youtube_download_find_root_worker(database,config,&lease,&suspended,root,
            &candidate_key,&root_size,&root_duration,error)) goto done;
        if (candidate_key) {
            fd=vr_storage_open_file(config->storage_root,candidate_key,&opened_size,error);
            if (fd<0) goto done;
            if (opened_size!=root_size) {
                vr_error_set(error,VR_ERROR_CONFLICT,"downloaded source changed after transfer");goto done;
            }
        }
        if (fd<0) {
            int64_t downloaded_duration;
            uint64_t downloaded_size=0;
            /* A historical path can itself be a normal downloader target. Check
             * existing backend checkpoints first, then isolate transfer under
             * this workflow if the old path could be overwritten by yt-dlp. */
            char staging[160];
            const char *transfer_root=root;
            if (historical) {
                if (!vr_youtube_download_find_backend_worker(database,config,&lease,&suspended,root,
                    &candidate_key,&downloaded_size,&downloaded_duration,error)) goto done;
                size_t prefix=strlen(root);
                const char *base=strrchr(fields[KEY],'/');
                if (!candidate_key && strncmp(fields[KEY],root,prefix)==0 && fields[KEY][prefix]=='/' &&
                    base && strncmp(base+1,"source.",7)==0) {
                    (void)snprintf(staging,sizeof(staging),"%s/ordinary-restore-%s",root,workflow_id);
                    size_t n=strlen(staging);
                    if (strncmp(fields[KEY],staging,n)==0 && fields[KEY][n]=='/')
                        (void)snprintf(staging,sizeof(staging),"%s/ordinary-restore-%s-safe",root,workflow_id);
                    transfer_root=staging;
                    if (!vr_storage_create_directories(config->storage_root,transfer_root,0755U,error)) goto done;
                }
            }
            mapped_failure=true;
            if (!candidate_key && !vr_youtube_download_run_worker(database,config,&lease,fields[URL],
                transfer_root,&candidate_key,&downloaded_size,&downloaded_duration,&suspended,error)) goto done;
            mapped_failure=false;
            size_t n=strlen(root);
            if (!candidate_key || strncmp(candidate_key,root,n)!=0 || candidate_key[n]!='/' ||
                !task_raw_key(candidate_key,task_id)) {
                vr_error_set(error,VR_ERROR_CONFLICT,"downloaded file must belong to storage root");goto done;
            }
            fd=vr_storage_open_file(config->storage_root,candidate_key,&opened_size,error);
            if (fd<0) goto done;
            if (opened_size!=downloaded_size) {
                vr_error_set(error,VR_ERROR_CONFLICT,"downloaded source changed after transfer");goto done;
            }
        }
        if (fresh) {
            fields[KEY]=strdup(candidate_key);
            if (!fields[KEY]) {vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"unable to copy source key");goto done;}
        }
        if (historical && strcmp(candidate_key,fields[KEY])==0) {
            vr_error_set(error,VR_ERROR_CONFLICT,"historical source reappeared during recovery");goto done;
        }
    }
    const char *media_key=transferred?candidate_key:fields[KEY];
    struct stat before,after;
    char sha[65], bytes[32], duration[32], generation[16];
    int64_t ms;
    if (fstat(fd,&before)!=0) {vr_error_set_io(error,VR_ERROR_UNAVAILABLE,errno,"unable to inspect registered source");goto done;}
    if (!verification_scope_boundary(&guard,error) ||
        !vr_storage_fd_sha256_controlled(fd,sha,&size,verification_active,&guard,error)) goto done;
    (void)snprintf(bytes,sizeof(bytes),"%" PRIu64,size);
    const bool mismatch=(fields[SHA] && strcasecmp(fields[SHA],sha)!=0) ||
        (fields[SIZE] && strcmp(fields[SIZE],bytes)!=0);
    if (size==0 || size!=opened_size || (!transferred && mismatch)) {
        vr_error_set(error,VR_ERROR_CONFLICT,"registered source checksum/size mismatch; reconcile source before retry");goto done;
    }
    /* A chosen media probe failure must settle, unlike discovery of a bad candidate. */
    if (!probe_duration_impl(config->ffprobe_binary,fd,&guard,true,&ms,NULL,false,error)) {
        mapped_failure=error->code==VR_ERROR_UNAVAILABLE || error->code==VR_ERROR_INVALID_ARGUMENT;
        goto done;
    }
    if (transferred) {
        if (size>INT64_MAX) {vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"media size out of range");goto done;}
        vr_download_progress progress={.downloaded_bytes=(int64_t)size,.has_total_bytes=true,.total_bytes=(int64_t)size,.percent=99};
        bool recorded=false;
        if (!vr_download_progress_record(database,lease.job_id,lease.lease_token,&progress,&recorded,error)) goto done;
        if (!recorded) {vr_error_set(error,VR_ERROR_CONFLICT,"worker lease lost during stage");goto done;}
        mapped_failure=true;
        if (!vr_youtube_downloaded_info_prepare(database,config,media_key,fields[URL],&lease,&suspended,&info,error)) goto done;
        mapped_failure=false;
        if (suspended || !verification_active(&guard,error)) goto done;
        if (historical && mismatch) {
            vr_error_set(error,VR_ERROR_CONFLICT,"redownloaded source differs from historical asset; reconcile before using derived media");goto done;
        }
        if (historical) {
            uint64_t ignored_size;
            int existing=vr_storage_open_file(config->storage_root,fields[KEY],&ignored_size,error);
            if (existing>=0) close(existing);
            if (existing>=0 || error->code!=VR_ERROR_NOT_FOUND) {
                vr_error_set(error,VR_ERROR_CONFLICT,"historical source reappeared during recovery");goto done;
            }
            vr_error_clear(error);
        }
        if (info) cover=vr_youtube_downloaded_cover_prepare(database,config,task_id,info,&lease,&suspended);
        if (suspended || !verification_active(&guard,error)) goto done;
    }
    (void)snprintf(duration,sizeof(duration),"%" PRId64,ms);
    (void)snprintf(generation,sizeof(generation),"%d",lease.generation);
    if (guard.scope_check ? !verification_scope_boundary(&guard,error) : !verification_active(&guard,error)) goto done;
    if (!vr_db_transaction_begin(database,&tx,error)) goto done;
    if (!lock_row(tx,"SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE",1,params,error) ||
        !lock_row(tx,"SELECT id FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",1,&params[1],error) ||
        !lock_row(tx,"SELECT id FROM vr2_jobs WHERE id=$1::uuid FOR UPDATE",1,
                 (const char *const[]){lease.job_id},error)) goto done;
    if (local && (*local->stop || !local_proof_current(&scope_local,tx,error))) goto done;
    if (!lock_row(tx,
        "SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"
        " WHERE t.id=$1::uuid AND w.id=$2::uuid AND j.id=$3::uuid AND j.lease_token=$4::uuid"
        " AND j.state='running' AND j.lease_until>clock_timestamp() AND j.stage='download'"
        " AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status AND t.source_type::text=$5"
        " AND t.source_url IS NOT DISTINCT FROM $6::text AND w.task_id=t.id"
        " AND w.state='running' AND w.current_stage=j.stage AND w.generation=j.generation"
        " AND j.generation=$7::int"
        " AND (NOT $9::boolean OR NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation))"
        " AND (($8::boolean AND t.source_type='youtube' AND w.configuration->'manual_download_only'='true'::jsonb"
        " AND w.configuration->'manual_download_enqueued'='true'::jsonb"
        " AND NOT EXISTS(SELECT 1 FROM operation_inbox op WHERE op.operation_key='youtube-download:'||t.id::text"
        " AND op.status IN ('pending','queued','processing','unknown')))"
        " OR (NOT $8::boolean AND NOT COALESCE(w.configuration->'manual_download_only'='true'::jsonb,false)))"
        " AND NOT (w.configuration ? 'source_recovery')"
        " AND NOT EXISTS(SELECT 1 FROM app_settings WHERE key='workflow.global_pause' AND value_json->'paused'='true'::jsonb)",
        9,(const char *const[]){task_id,workflow_id,lease.job_id,lease.lease_token,
                               fields[TYPE],fields[URL],generation,manual_enqueued?"true":"false",
                               manual_transfer?"true":"false"},error)) goto done;
    int current=vr_storage_open_file(config->storage_root,media_key,&opened_size,error);
    if (current<0) goto done;
    bool unchanged=fstat(current,&after)==0 && opened_size==size &&
        before.st_dev==after.st_dev && before.st_ino==after.st_ino &&
        before.st_ctim.tv_sec==after.st_ctim.tv_sec && before.st_ctim.tv_nsec==after.st_ctim.tv_nsec;
    close(current);
    if (!unchanged) {vr_error_set(error,VR_ERROR_CONFLICT,"registered source changed during verification");goto done;}
    if (fresh) {
        if (!lock_row(tx,"SELECT 1 WHERE NOT EXISTS(SELECT 1 FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind)",
                      1,params,error)) goto done;
    } else if (!changed_one(tx,
        "UPDATE assets SET duration_ms=$4::bigint WHERE id=$1::uuid AND storage_key=$2 AND task_id=$3::uuid"
        " AND kind='video_raw'::asset_kind AND sha256 IS NOT DISTINCT FROM $5::text"
        " AND size_bytes IS NOT DISTINCT FROM $6::bigint AND id=(SELECT id FROM assets WHERE task_id=$3::uuid"
        " AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1)",
        6,(const char *const[]){fields[ID],fields[KEY],task_id,duration,fields[SHA],fields[SIZE]},error)) goto done;
    if (manual_enqueued && !fresh && !lock_row(tx,
        "SELECT 1 WHERE (SELECT count(*) FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind AND storage_key=$2)=1",
        2,(const char *const[]){task_id,fields[KEY]},error)) goto done;
    if (transferred || strncmp(fields[KEY],"v2/",3)==0) {
        if (!changed_one(tx,
            "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
            " VALUES($1,$2,$3::bigint,'live',now()+interval '2 days') ON CONFLICT(storage_key)"
            " DO UPDATE SET checksum_sha256=excluded.checksum_sha256,size_bytes=excluded.size_bytes,"
            " state='live',updated_at=now(),retain_until=GREATEST(storage_objects.retain_until,excluded.retain_until)"
            " WHERE storage_objects.state<>'deleting' AND (NOT $4::boolean OR"
            " (storage_objects.state='live' AND storage_objects.size_bytes=excluded.size_bytes"
            " AND lower(storage_objects.checksum_sha256)=excluded.checksum_sha256))",
            4,(const char *const[]){fields[KEY],sha,bytes,local?"true":"false"},error)) {
            if (error->code==VR_ERROR_CONFLICT)
                vr_error_set(error,VR_ERROR_CONFLICT,"garbage collector has fenced this object; retry with a new key");
            goto done;
        }
        if (!vr_db_transaction_query(tx,
            "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
            " VALUES($1,'workflow',$2::uuid,'video_raw') ON CONFLICT DO NOTHING",
            2,(const char *const[]){fields[KEY],workflow_id},&row,error)) goto done;
        vr_db_result_free(row);row=NULL;
    }
    if (fresh) {
        if (!changed_one(tx,
            "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes,duration_ms)"
            " VALUES(gen_random_uuid(),$1::uuid,'video_raw'::asset_kind,$2,$3,$4::bigint,$5::bigint)",
            5,(const char *const[]){task_id,fields[KEY],sha,bytes,duration},error)) goto done;
    }
    if (transferred && (!vr_youtube_downloaded_info_persist(tx,config->storage_root,task_id,fields[URL],info,error) ||
                        !vr_youtube_downloaded_cover_persist(tx,config->storage_root,task_id,cover,error))) goto done;
    if (historical) {
        /* GC/evidence/lease are fenced before filesystem mutation. Link the
         * verified descriptor, never overwrite a path that reappeared. */
        if (!lock_row(tx,"SELECT 1 FROM vr2_jobs WHERE id=$1::uuid AND state='running'"
            " AND lease_token=$2::uuid AND lease_until>clock_timestamp()",2,
            (const char *const[]){lease.job_id,lease.lease_token},error)) goto done;
        destination=open_recovery_parent(config->storage_root,fields[KEY],error);
        if (destination<0) goto done;
        char proc[64];
        (void)snprintf(proc,sizeof(proc),"/proc/self/fd/%d",fd);
        if (linkat(AT_FDCWD,proc,destination,strrchr(fields[KEY],'/')+1,AT_SYMLINK_FOLLOW)!=0) {
            if (errno==EEXIST) vr_error_set(error,VR_ERROR_CONFLICT,"historical source reappeared during recovery");
            else vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"historical source cannot be linked");
            goto done;
        }
        /* Keep staged link for crash recovery and avoid unlinking a concurrently
         * replaced candidate pathname. Both names refer to the verified inode. */
    }
    if (!changed_one(tx,"UPDATE tasks SET status=CASE WHEN status IN ('created','ingested') THEN 'downloaded'::task_status ELSE status END,"
        " error_code=CASE WHEN $2::boolean AND status IN ('created','ingested') THEN NULL ELSE error_code END,"
        " error_message=CASE WHEN $2::boolean AND status IN ('created','ingested') THEN NULL ELSE error_message END,"
        " updated_at=CASE WHEN status IN ('created','ingested') THEN now() ELSE updated_at END WHERE id=$1::uuid",
        2,(const char *const[]){task_id,transferred?"true":"false"},error) ||
        !changed_one(tx,
        "UPDATE vr2_jobs SET state='succeeded',result=jsonb_build_object('storage_key',$2::text,"
        " 'sha256',$3::text,'size_bytes',$4::bigint)||CASE WHEN $6::boolean THEN '{}'::jsonb ELSE '{\"source\":\"existing_asset\"}'::jsonb END,"
        " last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now()"
        " WHERE id=$1::uuid AND state='running' AND lease_token=$5::uuid AND lease_until>clock_timestamp()",
        6,(const char *const[]){lease.job_id,fields[KEY],sha,bytes,lease.lease_token,transferred?"true":"false"},error) ||
        !changed_one(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.succeeded',jsonb_build_object('stage',stage,'result',result)"
        " FROM vr2_jobs WHERE id=$1::uuid",1,(const char *const[]){lease.job_id},error)) goto done;
    if (manual_enqueued) {
        if (!changed_one(tx,"UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1::uuid",
                         1,&params[1],error) ||
            !changed_one(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
                         " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'workflow.succeeded','{}'::jsonb)",
                         2,(const char *const[]){workflow_id,lease.job_id},error)) goto done;
        if (manual_transfer && !lock_row(tx,
            "SELECT 1 FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id"
            " JOIN vr2_jobs j ON j.workflow_id=w.id WHERE t.id=$1::uuid AND w.id=$2::uuid"
            " AND t.runtime_owner='rust' AND t.source_type='youtube' AND t.source_url=$3"
            " AND t.status NOT IN ('created','ingested','canceled')"
            " AND w.state='succeeded' AND w.current_stage='download' AND w.generation=$4::int"
            " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)"
            " AND NOT EXISTS(SELECT 1 FROM vr2_jobs next WHERE next.workflow_id=w.id AND next.generation=w.generation AND next.stage='subtitle')"
            " AND w.configuration->'manual_download_only'='true'::jsonb"
            " AND w.configuration->'manual_download_enqueued'='true'::jsonb"
            " AND NOT (w.configuration ? 'source_recovery')"
            " AND j.id=$5::uuid AND j.task_id=t.id AND j.generation=w.generation"
            " AND j.stage='download' AND j.state='succeeded' AND j.lease_token IS NULL AND j.lease_until IS NULL"
            " AND j.finished_at IS NOT NULL AND j.last_error IS NULL"
            " AND j.result=(jsonb_build_object('storage_key',$6::text,'sha256',$7::text,'size_bytes',$8::bigint)"
            " || CASE WHEN $9::boolean THEN '{}'::jsonb ELSE '{\"source\":\"existing_asset\"}'::jsonb END)"
            " AND EXISTS(SELECT 1 FROM assets a WHERE a.task_id=t.id AND a.kind='video_raw'::asset_kind"
            " AND a.storage_key=$6 AND a.duration_ms=$10::bigint"
            " AND ($11::uuid IS NULL OR a.id=$11::uuid)"
            " AND (a.sha256 IS NULL OR lower(a.sha256)=lower($7)) AND (a.size_bytes IS NULL OR a.size_bytes=$8::bigint)"
            " AND (NOT $12::boolean OR (a.sha256=$7 AND a.size_bytes=$8::bigint))"
            " AND a.id=(SELECT id FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1))"
            " AND (SELECT count(*) FROM assets WHERE task_id=t.id AND kind='video_raw'::asset_kind AND storage_key=$6)=1"
            " AND (NOT ($9::boolean OR left($6,3)='v2/') OR EXISTS(SELECT 1 FROM storage_objects o"
            " JOIN storage_object_refs r ON r.storage_key=o.storage_key WHERE o.storage_key=$6 AND o.state='live'"
            " AND o.checksum_sha256=$7 AND o.size_bytes=$8::bigint AND r.owner_id=w.id AND r.owner_type='workflow' AND r.role='video_raw'))"
            " AND EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id"
            " AND e.kind='job.succeeded' AND e.details=jsonb_build_object('stage',j.stage,'result',j.result))"
            " AND EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id"
            " AND e.kind='workflow.succeeded' AND e.details='{}'::jsonb)",
            12,(const char *const[]){task_id,workflow_id,fields[URL],generation,lease.job_id,fields[KEY],sha,bytes,
                                     transferred?"true":"false",duration,fields[ID],fresh?"true":"false"},error)) goto done;
        const vr_artifact_commit_outcome outcome=vr_youtube_downloaded_cover_commit(&tx,cover,error);
        *settled=okay=outcome==VR_ARTIFACT_COMMITTED;
        commit_uncertain=outcome==VR_ARTIFACT_UNKNOWN;
        goto done;
    }
    /* Non-Echo ordinary Download always advances to Subtitle. Preserve the original
     * business operation key and five attempts; no immediate stage execution. */
    if (!vr_db_transaction_query(tx,
        "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'subtitle',$3::int,"
        " 'vr2:'||$1::text||':subtitle:'||$3::text,'{}'::jsonb,5,'rust-v2')"
        " ON CONFLICT(operation_key) DO NOTHING",
        3,(const char *const[]){workflow_id,task_id,generation},&row,error)) goto done;
    if (local) {
        unsigned long inserted;
        if (!vr_db_result_affected_rows(row,&inserted) || inserted!=1UL) {
            outside_scope="local subtitle operation already exists";goto done;
        }
    }
    vr_db_result_free(row);row=NULL;
    if (!changed_one(tx,"UPDATE vr2_workflows SET current_stage='subtitle',updated_at=now() WHERE id=$1::uuid",
                     1,&params[1],error)) goto done;
    if (local && *local->stop) goto done;
    const vr_artifact_commit_outcome outcome=vr_youtube_downloaded_cover_commit(&tx,cover,error);
    *settled=okay=outcome==VR_ARTIFACT_COMMITTED;
    commit_uncertain=outcome==VR_ARTIFACT_UNKNOWN;
done:
    if (fd>=0) close(fd);
    if (destination>=0) close(destination);
    if (tx) {
        bool rolled_back=vr_db_transaction_rollback_checked(tx);
        if (local && !rolled_back) {
            vr_error_set(error,VR_ERROR_INTERNAL,"unable to confirm local download rollback");
            commit_uncertain=true;
        }
    }
    vr_db_result_free(row);
    free(candidate_key);
    vr_youtube_downloaded_info_free(info);
    vr_youtube_downloaded_cover_free(cover);
    for (size_t i=0;i<N;++i) free(fields[i]);
    if (commit_uncertain) return false;
    if (claimed && !okay) {
        vr_error original=*error;
        if (!suspended && !vr_download_queue_paused(database,&suspended,error)) return false;
        if (suspended) return vr_download_worker_defer(database,&lease,NULL,error);
        if (local) {
            if (*local->stop) outside_scope="ordinary local worker stopping";
            if (scope_local.changed) outside_scope="local raw lease or proof changed";
            if (!outside_scope && !local_proof_current(&scope_local,NULL,error)) {
                if (!scope_local.changed) return false;
                outside_scope="local raw lease or proof changed";
            }
        }
        if (outside_scope) return vr_download_worker_scope_defer(database,&lease,outside_scope,error);
        if (original.system_errno==ENOSPC)
            return vr_download_worker_defer_io(database,&lease,&original,error);
        if (original.system_errno) {
            char message[384];
            (void)snprintf(message,sizeof(message),"file error: %s (os error %d)",
                strerror(original.system_errno),original.system_errno);
            return vr_download_worker_fail(database,&lease,message,error);
        }
        if (original.code!=VR_ERROR_CONFLICT &&
            !(mapped_failure && (original.code==VR_ERROR_UNAVAILABLE || original.code==VR_ERROR_INVALID_ARGUMENT))) {*error=original;return false;}
        char message[384];
        (void)snprintf(message,sizeof(message),"%s: %s",original.code==VR_ERROR_CONFLICT?"conflict":
            original.code==VR_ERROR_INVALID_ARGUMENT?"invalid input":"stage is not available",original.message);
        return vr_download_worker_fail(database,&lease,message,error);
    }
    return okay;
}

bool vr_download_manual_enqueued_reuse(vr_db_pool *database, const vr_config *config,
                                      const char *task_id, const char *workflow_id,
                                      bool *settled, vr_error *error) {
    if (!database || !config || !settled || !error || !task_id || !workflow_id ||
        !uuid_text(task_id) || !uuid_text(workflow_id) ||
        strpbrk(task_id,"ABCDEF") || strpbrk(workflow_id,"ABCDEF")) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid manual enqueued reuse arguments");
        return false;
    }
    *settled=false;
    if (config->remote_renderer_enabled || config->worker_gateway) return true;
    return ordinary_download(database,config,task_id,workflow_id,false,NULL,true,false,NULL,settled,error);
}

/* Source-only native manual dispatch: a separate constant-false gate precedes
 * DB, filesystem, configuration and execution. No CLI/HTTP/Worker caller. */
bool vr_download_manual_enqueued_transfer_run(vr_db_pool *database,const vr_config *config,
    const char *task_id,const char *workflow_id,bool *settled,vr_error *error) {
    if (!vr_download_manual_transfer_authorized()) {
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"manual enqueued transfer authority not qualified");return false;
    }
    if (!database || !config || !settled || *settled || !error || !task_id || !workflow_id ||
        !uuid_text(task_id) || !uuid_text(workflow_id) ||
        strpbrk(task_id,"ABCDEF") || strpbrk(workflow_id,"ABCDEF") ||
        config->remote_renderer_enabled || config->worker_gateway) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid manual enqueued transfer owner");return false;
    }
    return ordinary_download(database,config,task_id,workflow_id,true,NULL,true,true,NULL,settled,error);
}

bool vr_download_ordinary_reuse(vr_db_pool *database, const vr_config *config,
                                const char *task_id, const char *workflow_id,
                                bool *settled, vr_error *error) {
    return ordinary_download(database,config,task_id,workflow_id,false,NULL,false,false,NULL,settled,error);
}

bool vr_download_ordinary_run(vr_db_pool *database, const vr_config *config,
                               const char *task_id, const char *workflow_id,
                               bool *settled, vr_error *error) {
    return ordinary_download(database,config,task_id,workflow_id,true,NULL,false,false,NULL,settled,error);
}

bool vr_download_ordinary_tick(vr_db_pool *database, const vr_config *config,
                               bool *processed, bool *settled, vr_error *error) {
    vr_download_job_lease lease={0};
    if (!database || !config || !processed || !settled || !error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid ordinary tick arguments");
        return false;
    }
    *processed=false; *settled=false;
    /* Rust permits cooperative pause only for local execution. Do not claim
     * under the not-yet-migrated remote worker dispatch configuration. */
    if (config->remote_renderer_enabled || config->worker_gateway) return true;
    if (!vr_download_claim_ordinary_next(database,config->job_lease_seconds,&lease,processed,error)) return false;
    if (!*processed) return true;
    return ordinary_download(database,config,lease.task_id,lease.workflow_id,true,&lease,false,false,NULL,settled,error);
}

bool vr_download_local_tick(vr_db_pool *database, const vr_config *config,
                            const volatile sig_atomic_t *stop, bool *processed, vr_error *error) {
    vr_download_job_lease lease={0};
    vr_local_raw raw={.stop=stop};
    bool settled=false;
    if (!database || !config || !stop || !processed || !error || config->remote_renderer_enabled ||
        config->worker_gateway || !config->ffprobe_binary || config->ffprobe_binary[0]!='/' ||
        access(config->ffprobe_binary,X_OK)!=0) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid ordinary local worker configuration");
        return false;
    }
    *processed=false;
    if (*stop) return true;
    if (!vr_download_claim_local(database,config->job_lease_seconds,&raw,&lease,processed,error)) return false;
    if (!*processed) return true;
    return ordinary_download(database,config,lease.task_id,lease.workflow_id,false,&lease,false,false,&raw,&settled,error);
}

/* A bounded recovery-worker checkpoint: use an already completed source only.
 * New network downloads, metadata/cover and worker retry lifecycle stay separate. */
static int open_recovery_parent(const char *root, const char *key, vr_error *error) {
    char copy[1025];
    if (!vr_storage_key_valid(key, strlen(key))) return -1;
    (void)snprintf(copy, sizeof(copy), "%s", key);
    char *last = strrchr(copy, '/');
    if (last == NULL) return -1;
    *last = '\0';
    if (!vr_storage_create_directories(root, copy, 0755U, error)) return -1;
    int dir = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int cause=dir<0?errno:0;
    char *save = NULL;
    for (char *part = strtok_r(copy, "/", &save); dir >= 0 && part != NULL;
         part = strtok_r(NULL, "/", &save)) {
        int next = openat(dir, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next<0) cause=errno;
        close(dir);
        dir = next;
    }
    if (dir < 0) vr_error_set_io(error,VR_ERROR_UNAVAILABLE,cause,"historical source parent unavailable");
    return dir;
}

static const char recovery_evidence[] =
    "SELECT a.id::text,a.storage_key,lower(a.sha256),a.size_bytes::text,t.source_url,"
    "w.configuration->'source_recovery'->>'video_id' "
    "FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id "
    "JOIN LATERAL (SELECT id,storage_key,sha256,size_bytes FROM assets "
    "WHERE task_id=t.id AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1) a ON true "
    "WHERE t.id=$1::uuid AND w.id=$2::uuid AND w.state='running' AND w.current_stage='download' "
    "AND t.runtime_owner='rust' AND t.source_type::text='youtube' AND t.source_license::text<>'unknown' "
    "AND t.status::text NOT IN ('canceled','published','publishing') AND t.stopped_status IS NULL "
    "AND a.sha256 ~ '^[0-9A-Fa-f]{64}$' AND a.size_bytes>0 "
    "AND w.configuration->'source_recovery'=jsonb_build_object('asset_id',a.id,"
    "'storage_key',a.storage_key,'sha256',lower(a.sha256),'size_bytes',a.size_bytes,"
    "'video_id',w.configuration->'source_recovery'->>'video_id') "
    "AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)";

/* Same proof and ownership checks before expensive transfer and before the
 * final filesystem/database commit. The caller owns the transaction. */
static bool recovery_lock_proof(vr_db_transaction *tx, const vr_download_job_lease *lease,
                                 char *const fields[], size_t count, const char *key,
                                 vr_error *error) {
    vr_db_result *row = NULL;
    const char *task_id=lease->task_id, *workflow_id=lease->workflow_id;
    const char *params[]={task_id,workflow_id};
    char generation[16];
    (void)snprintf(generation,sizeof(generation),"%d",lease->generation);
    bool okay=false;
    if (!lock_row(tx, "SELECT id FROM tasks WHERE id=$1::uuid FOR UPDATE", 1, params, error) ||
        !lock_row(tx, "SELECT id FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE", 1,
                   (const char *const[]){workflow_id}, error) ||
        !lock_row(tx, "SELECT id FROM vr2_jobs WHERE id=$1::uuid AND state='running'"
                   " AND lease_token=$2::uuid AND lease_until>clock_timestamp() FOR UPDATE", 2,
                   (const char *const[]){lease->job_id, lease->lease_token}, error)) goto done;
    if (!vr_db_transaction_query(tx, recovery_evidence, 2, params, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U) {
        vr_error_set(error, VR_ERROR_CONFLICT, "historical source identity changed during recovery"); goto done;
    }
    for (size_t i = 0; i < count; ++i) {
        const char *cell = vr_db_result_value(row, 0, i, NULL);
        if (cell == NULL || strcmp(cell, fields[i]) != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "historical source identity changed during recovery"); goto done;
        }
    }
    vr_db_result_free(row); row = NULL;
    if (!lock_row(tx, "SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " WHERE j.id=$1::uuid AND w.id=$2::uuid AND j.task_id=$3::uuid AND j.generation=w.generation AND j.generation=$4::integer"
        " AND j.stage='download' AND w.current_stage=j.stage"
        " AND NOT EXISTS(SELECT 1 FROM app_settings WHERE key='workflow.global_pause' AND value_json->'paused'='true'::jsonb)"
        " AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$3::uuid)"
        " AND NOT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$3::uuid)"
        " AND NOT EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key='youtube-download:'||$3::uuid::text"
        " AND (status NOT IN ('completed','succeeded','failed','canceled') OR lease_owner IS NOT NULL OR lease_until IS NOT NULL))"
        " AND NOT EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$3::uuid AND stage IN ('publish','sau_publish')"
        " AND NOT (state='succeeded' AND COALESCE(result->>'skipped','')<>''))"
        " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$3::uuid)"
        " AND NOT EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$3::uuid)",
        4, (const char *const[]){lease->job_id, workflow_id, task_id,generation}, error)) goto done;
    if (!vr_db_transaction_query(tx, "SELECT state FROM storage_workdirs WHERE path_key='v2/raw/'||$1::uuid::text FOR UPDATE",
                                 1, params, &row, error)) goto done;
    const char *state = vr_db_result_value(row, 0, 0, NULL);
    if (state != NULL && strcmp(state, "deleting") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "source workdir is deleting"); goto done;
    }
    vr_db_result_free(row); row = NULL;

    if (!vr_db_transaction_query(tx,"SELECT state FROM storage_objects WHERE storage_key=$1 FOR UPDATE",
        1,(const char *const[]){key},&row,error)) goto done;
    state=vr_db_result_value(row,0,0,NULL);
    if (state!=NULL && strcmp(state,"deleting")==0) {
        vr_error_set(error,VR_ERROR_CONFLICT,"historical source object is deleting"); goto done;
    }
    okay=true;
done:
    vr_db_result_free(row);
    return okay;
}

/* A recovery-run previously returned a no-op on all missing evidence.
 * Rust rejects current=None as well as a changed AssetInfo identity.
 * Require a fully typed canonical admitted proof and either no current
 * raw row, or a separately qualified current raw identity that differs
 * in ID, key, digest or size. Neither path reads historical media or
 * reinterprets other unsupported proof shapes. */
typedef struct {
    char identity[8193];
    char job[37];
} recovery_id_conflict;

static bool recovery_identity_replaced(vr_db_pool *database,const char *task_id,
    const char *workflow_id,const vr_download_job_lease *lease,
    recovery_id_conflict *proof,bool *matched,vr_error *error) {
    static const char sql[]=
        "SELECT jsonb_build_array(j.id,w.generation,a.id,a.storage_key,a.sha256,a.size_bytes,a.created_at,a.duration_ms,"
        "t.source_url,w.configuration)::text,"
        " j.id::text,p.storage_key,t.source_url,w.configuration->'source_recovery'->>'video_id',a.storage_key "
        "FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id"
        " JOIN vr2_jobs j ON j.workflow_id=w.id AND j.task_id=t.id AND j.generation=w.generation"
        " LEFT JOIN LATERAL (SELECT id,storage_key,sha256,size_bytes,created_at,duration_ms FROM assets"
        " WHERE task_id=t.id AND kind='video_raw'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1) a ON true"
        " CROSS JOIN LATERAL (SELECT w.configuration->'source_recovery'->>'storage_key' AS storage_key,"
        " w.configuration->'source_recovery'->>'sha256' AS sha256,"
        " w.configuration->'source_recovery'->'size_bytes' AS size_bytes) p"
        " WHERE t.id=$1::uuid AND w.id=$2::uuid AND w.state='running' AND w.current_stage='download'"
        " AND j.stage='download' AND j.operation_key='vr2:'||w.id::text||':download:'||w.generation::text"
        " AND j.payload='{}'::jsonb AND w.generation>0"
        " AND t.runtime_owner='rust' AND t.source_type::text='youtube' AND t.source_license::text<>'unknown'"
        " AND t.status::text NOT IN ('canceled','published','publishing') AND t.stopped_status IS NULL"
        " AND to_jsonb(t)->>'lock_owner' IS NULL AND to_jsonb(t)->>'lock_until' IS NULL"
        " AND isfinite(t.created_at) AND isfinite(t.updated_at)"
        " AND EXTRACT(YEAR FROM t.created_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999"
        " AND EXTRACT(YEAR FROM t.updated_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999"
        " AND current_setting('server_encoding')='UTF8' AND current_setting('client_encoding')='UTF8'"
        " AND p.sha256 COLLATE \"C\" ~ '^[0-9a-f]{64}$' AND jsonb_typeof(p.size_bytes)='number'"
        " AND (p.size_bytes#>>'{}') COLLATE \"C\" ~ '^[1-9][0-9]{0,18}$'"
        " AND (length(p.size_bytes#>>'{}')<19 OR (p.size_bytes#>>'{}') COLLATE \"C\"<='9223372036854775807')"
        " AND (a.id IS NULL OR (isfinite(a.created_at)"
        " AND EXTRACT(YEAR FROM a.created_at AT TIME ZONE 'UTC') BETWEEN 1 AND 9999"
        " AND a.sha256 COLLATE \"C\" ~ '^[0-9A-Fa-f]{64}$' AND a.size_bytes>0"
        " AND octet_length(a.storage_key)<=1024"
        " AND left(a.storage_key,length('v2/raw/'||t.id::text||'/')) COLLATE \"C\"='v2/raw/'||t.id::text||'/'"
        " AND ((w.configuration->'source_recovery'->>'asset_id') COLLATE \"C\"<>a.id::text"
        " OR a.storage_key COLLATE \"C\"<>p.storage_key OR lower(a.sha256) COLLATE \"C\"<>p.sha256"
        " OR to_jsonb(a.size_bytes)<>p.size_bytes)))"
        " AND octet_length(t.source_url)<=4096 AND octet_length(p.storage_key)<=1024"
        " AND left(p.storage_key,length('v2/raw/'||t.id::text||'/')) COLLATE \"C\"='v2/raw/'||t.id::text||'/'"
        " AND (w.configuration->'source_recovery'->>'asset_id') COLLATE \"C\" ~ '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'"
        " AND (w.configuration->'source_recovery'->>'video_id') COLLATE \"C\" ~ '^[A-Za-z0-9_-]{11}$'"
        /* Exact admitted proof shape; no alternate config/parallel/retired
         * options, JSON raw sentinel, unknown fields or other mismatches. */
        " AND w.configuration=jsonb_build_object('source_recovery',jsonb_build_object("
        " 'asset_id',w.configuration->'source_recovery'->>'asset_id','storage_key',p.storage_key,"
        " 'sha256',p.sha256,'size_bytes',p.size_bytes,"
        " 'video_id',w.configuration->'source_recovery'->>'video_id'),"
        " 'auto_publish',false,'auto_publish_platforms','[]'::jsonb,'auto_dub_p2',false)"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)"
        " AND (($3::uuid IS NULL AND j.attempts>=0 AND j.attempts<j.max_attempts AND"
        " ((j.state='pending' AND j.available_at<=now()) OR (j.state='running' AND"
        " (j.lease_until IS NULL OR j.lease_until<=clock_timestamp()))))"
        " OR (j.id=$3::uuid AND j.state='running' AND j.lease_token=$4::uuid"
        " AND j.lease_until>clock_timestamp() AND j.generation=$5::integer"
        " AND j.attempts=$6::integer AND j.max_attempts=$7::integer))";
    vr_db_result *row=NULL;
    char generation[16],attempts[16],maximum[16],video[12],short_url[40],watch_url[64];
    *matched=false;
    memset(proof,0,sizeof(*proof));
    if(lease){
        (void)snprintf(generation,sizeof(generation),"%d",lease->generation);
        (void)snprintf(attempts,sizeof(attempts),"%d",lease->attempts);
        (void)snprintf(maximum,sizeof(maximum),"%d",lease->max_attempts);
    }
    const char *params[]={task_id,workflow_id,lease?lease->job_id:NULL,lease?lease->lease_token:NULL,
        lease?generation:NULL,lease?attempts:NULL,lease?maximum:NULL};
    if(!vr_db_query_params(database,sql,7,params,&row,error))return false;
    if(vr_db_result_rows(row)!=1U||vr_db_result_columns(row)!=6U)goto hold;
    size_t n=0;
    const char *identity=vr_db_result_value(row,0U,0U,&n);
    if(!identity||n>=sizeof(proof->identity)||memchr(identity,0,n))goto hold;
    const char *job=vr_db_result_value(row,0U,1U,NULL);
    const char *key=vr_db_result_value(row,0U,2U,NULL);
    const char *url=vr_db_result_value(row,0U,3U,NULL);
    const char *expected=vr_db_result_value(row,0U,4U,NULL);
    if(!job||!uuid_text(job)||!key||!task_raw_key(key,task_id)||!url||!expected)goto hold;
    for(const unsigned char *c=(const unsigned char*)key;*c;++c)
        if(*c<32U||*c>=127U)goto hold;
    if(!vr_db_result_is_null(row,0U,5U)){
        const char *current_key=vr_db_result_value(row,0U,5U,NULL);
        if(!current_key||!task_raw_key(current_key,task_id))goto hold;
        for(const unsigned char *c=(const unsigned char*)current_key;*c;++c)
            if(*c<32U||*c>=127U)goto hold;
    }
    if(!vr_youtube_video_id_from_url(url,video,error)||strcmp(video,expected))goto hold;
    /* Limit this DB-only failure to canonical URLs already shared by
     * Rust/C. Neither a noncanonical URL nor storage proof is repaired. */
    (void)snprintf(short_url,sizeof(short_url),"https://youtu.be/%s",video);
    (void)snprintf(watch_url,sizeof(watch_url),"https://www.youtube.com/watch?v=%s",video);
    if(strcmp(url,short_url)&&strcmp(url,watch_url))goto hold;
    memcpy(proof->identity,identity,n);
    memcpy(proof->job,job,37U);
    *matched=true;
hold:
    vr_db_result_free(row);
    vr_error_clear(error);
    return true;
}

/* No transfer/probe/checkpoint invocation. Claim under the existing
 * scheduler fence; read the exact same identity after claim under its
 * live lease. Only then settle the original typed Conflict. Uncertain
 * evidence/claim or post-claim drift is left to normal lease expiry. */
static bool recovery_replaced_worker_fail(vr_db_pool *database,const vr_config *config,
    const char *task_id,const char *workflow_id,vr_error *error) {
    recovery_id_conflict before,after;
    vr_download_job_lease lease={0};
    bool matched=false,claimed=false,paused=false;
    if(config->remote_renderer_enabled||config->worker_gateway)return true;
    if(!recovery_identity_replaced(database,task_id,workflow_id,NULL,&before,&matched,error))return false;
    if(!matched)return true;
    if(!vr_download_claim_recovery(database,task_id,workflow_id,config->job_lease_seconds,&lease,&claimed,error))return false;
    if(!claimed)return true;
    if(strcmp(before.job,lease.job_id)||
       !recovery_identity_replaced(database,task_id,workflow_id,&lease,&after,&matched,error)) {
        if(error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_CONFLICT,"recovery identity claim drifted");
        return false;
    }
    if(!matched||strcmp(before.identity,after.identity)){
        vr_error_set(error,VR_ERROR_CONFLICT,"recovery identity changed after claim; lease expiry required");
        return false;
    }
    if(!vr_download_queue_paused(database,&paused,error))return false;
    if(paused)return vr_download_worker_defer(database,&lease,NULL,error);
    return vr_download_worker_fail(database,&lease,
        "conflict: historical source identity changed during recovery",error);
}

static bool download_recovery_checkpoint(vr_db_pool *database, const vr_config *config,
                                     const char *task_id, const char *workflow_id,
                                     bool worker, bool allow_download, const vr_download_job_lease *selected,
                                     bool *settled, vr_error *error) {
    enum {RID, KEY, HASH, SIZE, URL, VIDEO, N};
    char *fields[N] = {0};
    vr_db_result *row = NULL;
    vr_db_transaction *tx = NULL;
    vr_download_job_lease lease;
    bool claimed = false, okay = false, staged = false, suspended = false;
    bool recovery_hash_enospc = false;
    vr_artifact_commit_outcome cover_outcome = VR_ARTIFACT_ABORTED;
    int fd = -1, dir = -1;
    uint64_t opened_size = 0, size = 0;
    int64_t duration;
    struct stat before, after;
    char sha[65], bytes[32], ms[32], video[12], stage[1025], recovery_dir[160];
    char *downloaded_key = NULL;
    vr_youtube_downloaded_info *downloaded_info = NULL;
    vr_youtube_downloaded_cover *cover = NULL;
    const char *params[] = {task_id, workflow_id};
    *settled = false;
    if (!uuid_text(task_id) || !uuid_text(workflow_id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "task and workflow must be UUIDs");
        return false;
    }
    if (selected) {
        lease=*selected;
        claimed=true;
        verification_guard initial={.database=database,.config=config,.lease=&lease,.suspended=&suspended};
        if (!verification_active(&initial,error)) goto done;
    }
    if (!vr_db_query_params(database, recovery_evidence, 2, params, &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) {
        vr_db_result_free(row); row=NULL;
        if (selected) {
            recovery_id_conflict proof;
            bool replaced=false;
            if (!recovery_identity_replaced(database,task_id,workflow_id,&lease,&proof,&replaced,error)) return false;
            if (!replaced) return vr_download_worker_scope_defer(database,&lease,"unverified source recovery proof",error);
            vr_error_set(error,VR_ERROR_CONFLICT,"historical source identity changed during recovery");
            goto done;
        }
        /* Checkpoint-only/tick keep their no-claim hold. */
        okay=worker&&allow_download ?
            recovery_replaced_worker_fail(database,config,task_id,workflow_id,error) : true;
        goto done;
    }
    for (size_t i = 0; i < N; ++i) {
        const char *cell = vr_db_result_value(row, 0, i, NULL);
        if (cell == NULL || (fields[i] = strdup(cell)) == NULL) {
            vr_error_set(error, VR_ERROR_CONFLICT, "invalid source recovery proof"); goto done;
        }
    }
    vr_db_result_free(row); row = NULL;
    const char *key = fields[KEY];
    if (strncmp(key, "v2/raw/", 7U) != 0 || !task_raw_key(key, task_id) ||
        !vr_youtube_video_id_from_url(fields[URL], video, error) ||
        strcmp(video, fields[VIDEO]) != 0) {
        vr_error_set(error, VR_ERROR_CONFLICT, "historical source identity changed during recovery");
        goto done;
    }
    (void)snprintf(recovery_dir,sizeof(recovery_dir),"v2/raw/%s/recovery-%s",task_id,workflow_id);
    const size_t recovery_prefix=strlen(recovery_dir);
    if (allow_download && strncmp(key,recovery_dir,recovery_prefix)==0 && key[recovery_prefix]=='/') {
        vr_error_set(error,VR_ERROR_CONFLICT,"historical source cannot be inside the current recovery generation"); goto done;
    }
    /* Network-capable runs own their lease before probing generation candidates,
     * just as Rust claims before entering ingest. Checkpoint-only commands still
     * avoid claiming when there is no local media. */
    if (worker && allow_download && !claimed) {
        if (!vr_download_claim_recovery(database,task_id,workflow_id,config->job_lease_seconds,&lease,&claimed,error)) goto done;
        if (!claimed) { okay = true; goto done; }
        if (!vr_download_queue_paused(database,&suspended,error) || suspended) goto done;
    }
    fd = vr_storage_open_file(config->storage_root, key, &opened_size, error);
    if (fd < 0) {
        if (error->code != VR_ERROR_NOT_FOUND) goto done;
        /* Check canonical root checkpoints first, like Rust ingest. Only an
         * explicitly selected recovery-run may search backends or transfer media. */
        static const char *const formats[] = {"mp4", "mkv", "webm", "mov"};
        for (size_t i = 0; i < sizeof(formats)/sizeof(formats[0]); ++i) {
            char candidate[160];
            uint64_t candidate_size;
            (void)snprintf(candidate, sizeof(candidate), "v2/raw/%s/recovery-%s/source.%s",
                           task_id, workflow_id, formats[i]);
            int next = vr_storage_open_file(config->storage_root, candidate, &candidate_size, error);
            if (next < 0) {
                if (error->code != VR_ERROR_NOT_FOUND) goto done;
                continue;
            }
            if (allow_download) {
                int64_t candidate_duration;
                if (candidate_size==0U || !vr_download_probe_duration_worker(database,config,&lease,&suspended,next,&candidate_duration,error)) {
                    close(next);
                    if (candidate_size && error->code!=VR_ERROR_UNAVAILABLE) goto done;
                    vr_error_clear(error);
                    continue;
                }
            }
            if (fd >= 0) {
                close(next);
                vr_error_set(error, VR_ERROR_CONFLICT, "multiple completed source formats require reconciliation");
                goto done;
            }
            fd = next;
            opened_size = candidate_size;
            (void)snprintf(stage, sizeof(stage), "%s", candidate);
        }
        if (fd < 0 && !allow_download) { vr_error_clear(error); okay = true; goto done; }
        staged = true;
    }
    /* A recovery-run may acquire the missing checkpoint with this same lease.
     * Checkpoint-only commands still leave absent media unclaimed. */
    if (worker && !claimed) {
        if (!vr_download_claim_recovery(database, task_id, workflow_id, config->job_lease_seconds, &lease, &claimed, error)) goto done;
        if (!claimed) { okay = true; goto done; }
        if (!vr_download_queue_paused(database,&suspended,error) || suspended) goto done;
    }
    if (fd < 0 && allow_download) {
        if (!vr_db_transaction_begin(database,&tx,error) ||
            !recovery_lock_proof(tx,&lease,fields,N,key,error)) goto done;
        /* Release locks before running an external process, but keep the
         * native lease and recheck the proof/GC/publication fence at commit. */
        bool preflight=vr_db_transaction_commit(tx,error);
        tx=NULL;
        if (!preflight) goto done;
        fd=vr_storage_open_file(config->storage_root,key,&opened_size,error);
        if (fd>=0) staged=false;
        else {
            if (error->code!=VR_ERROR_NOT_FOUND) goto done;
            uint64_t download_size=0;
            int64_t download_duration=0;
            if (!vr_youtube_download_run_worker(database,config,&lease,fields[URL],
                recovery_dir,&downloaded_key,&download_size,&download_duration,&suspended,error)) goto done;
            size_t prefix=strlen(recovery_dir);
            if (downloaded_key==NULL || strlen(downloaded_key)>=sizeof(stage) ||
                strncmp(downloaded_key,recovery_dir,prefix)!=0 || downloaded_key[prefix]!='/' ||
                !vr_storage_key_valid(downloaded_key,strlen(downloaded_key))) {
                vr_error_set(error,VR_ERROR_CONFLICT,"downloaded file must belong to recovery generation"); goto done;
            }
            (void)snprintf(stage,sizeof(stage),"%s",downloaded_key);
            fd=vr_storage_open_file(config->storage_root,stage,&opened_size,error);
            if (fd<0) goto done;
            if (opened_size!=download_size) {
                vr_error_set(error,VR_ERROR_CONFLICT,"recovery checkpoint changed after transfer"); goto done;
            }
        }
    }
    if (fstat(fd, &before) != 0) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "unable to inspect recovery checkpoint"); goto done;
    }
    verification_guard guard = {.database=database,.config=config,.lease=&lease,.suspended=&suspended};
    if (!vr_storage_fd_sha256_controlled(fd,sha,&size,worker?verification_active:NULL,&guard,error)) {
        /* Only the original digest read's preserved OS errno is proven here.
         * Other I/O, transfer and metadata error paths stay in their current
         * migration scope. No downloader diagnostic or status is classified. */
        recovery_hash_enospc = error->system_errno == ENOSPC;
        goto done;
    }
    (void)snprintf(bytes, sizeof(bytes), "%" PRIu64, size);
    const bool mismatch = size == 0U || size != opened_size || strcmp(fields[HASH], sha) != 0 ||
        strcmp(fields[SIZE], bytes) != 0;
    if (worker && !staged && mismatch) {
        vr_error_set(error, VR_ERROR_CONFLICT, "registered source checksum/size mismatch; reconcile source before retry");
        goto done;
    }
    /* Rust's staged path probes and reports 99 before comparing the historical
     * digest. The conservative manual checkpoint still checks the hash first. */
    if ((!worker || !staged) && mismatch) {
        vr_error_set(error, VR_ERROR_CONFLICT, "redownloaded source differs from historical asset");
        goto done;
    }
    if (worker) {
        if (!vr_download_queue_paused(database,&suspended,error) || suspended) goto done;
        bool held = false;
        if (!vr_download_lease_heartbeat(database,lease.job_id,lease.lease_token,config->job_lease_seconds,&held,error)) goto done;
        if (!held) { vr_error_set(error,VR_ERROR_CONFLICT,"worker lease lost during stage"); goto done; }
    }
    if (!probe_duration(config->ffprobe_binary,fd,worker?&guard:NULL,&duration,error)) goto done;
    (void)snprintf(ms, sizeof(ms), "%" PRId64, duration);
    if (worker && (!vr_download_queue_paused(database,&suspended,error) || suspended)) goto done;
    if (worker && staged) {
        if (size>INT64_MAX) { vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"media size out of range"); goto done; }
        bool recorded = false;
        vr_download_progress progress = {.downloaded_bytes=(int64_t)size,.has_total_bytes=true,
            .total_bytes=(int64_t)size,.percent=99};
        if (!vr_download_progress_record(database,lease.job_id,lease.lease_token,&progress,&recorded,error)) goto done;
        if (!recorded) { vr_error_set(error,VR_ERROR_CONFLICT,"worker lease lost during stage"); goto done; }
        if (allow_download) {
            bool held=false;
            if (!vr_download_lease_heartbeat(database,lease.job_id,lease.lease_token,config->job_lease_seconds,&held,error)) goto done;
            if (!held) { vr_error_set(error,VR_ERROR_CONFLICT,"download lease lost before metadata"); goto done; }
            if (!vr_youtube_downloaded_info_prepare(database,config,stage,fields[URL],&lease,&suspended,&downloaded_info,error)) goto done;
            if (suspended || !vr_download_queue_paused(database,&suspended,error) || suspended) goto done;
            held=false;
            if (!vr_download_lease_heartbeat(database,lease.job_id,lease.lease_token,config->job_lease_seconds,&held,error)) goto done;
            if (!held) { vr_error_set(error,VR_ERROR_CONFLICT,"download lease lost before metadata settlement"); goto done; }
        }
        if (mismatch) {
            vr_error_set(error,VR_ERROR_CONFLICT,"redownloaded source differs from historical asset; reconcile before using derived media");
            goto done;
        }
        if (allow_download && downloaded_info) {
            cover=vr_youtube_downloaded_cover_prepare(database,config,task_id,downloaded_info,&lease,&suspended);
            if (suspended || !vr_download_queue_paused(database,&suspended,error) || suspended) goto done;
            bool held=false;
            if (!vr_download_lease_heartbeat(database,lease.job_id,lease.lease_token,config->job_lease_seconds,&held,error)) goto done;
            if (!held) { vr_error_set(error,VR_ERROR_CONFLICT,"download lease lost before cover settlement"); goto done; }
        }
    }

    /* The conservative manual checkpoint claims after verification; the Worker
     * tick already owns its attempt. Both use the same native admission fence. */
    if (!worker && !vr_download_claim_recovery(database, task_id, workflow_id, config->job_lease_seconds, &lease, &claimed, error)) goto done;
    if (!claimed) { okay = true; goto done; }
    if (!vr_db_transaction_begin(database,&tx,error) ||
        !recovery_lock_proof(tx,&lease,fields,N,key,error)) goto done;
    /* Lock or register the exact old object before any filesystem mutation. */
    if (!changed_one(tx,
        "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        " VALUES($1,$2,$3::bigint,'live',now()+interval '2 days')"
        " ON CONFLICT(storage_key) DO UPDATE SET checksum_sha256=excluded.checksum_sha256,"
        " size_bytes=excluded.size_bytes,state='live',updated_at=now(),"
        " retain_until=GREATEST(storage_objects.retain_until,excluded.retain_until)"
        " WHERE storage_objects.state<>'deleting'",
        3, (const char *const[]){key,sha,bytes}, error) ||
        !changed_one(tx,
        "UPDATE assets SET duration_ms=$4::bigint WHERE id=$1::uuid AND task_id=$2::uuid"
        " AND storage_key=$3 AND lower(sha256)=$5 AND size_bytes=$6::bigint"
        " AND id=(SELECT id FROM assets WHERE task_id=$2::uuid AND kind='video_raw'::asset_kind"
        " ORDER BY created_at DESC,id DESC LIMIT 1)",
        6, (const char *const[]){fields[RID],task_id,key,ms,sha,bytes}, error)) goto done;

    int current = vr_storage_open_file(config->storage_root, staged ? stage : key, &opened_size, error);
    if (current < 0) goto done;
    bool unchanged = fstat(current, &after) == 0 && before.st_dev == after.st_dev &&
        before.st_ino == after.st_ino && opened_size == size &&
        before.st_ctim.tv_sec == after.st_ctim.tv_sec && before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
    close(current);
    if (!unchanged) { vr_error_set(error, VR_ERROR_CONFLICT, "recovery checkpoint changed"); goto done; }

    if (!lock_row(tx, "SELECT 1 FROM vr2_jobs WHERE id=$1::uuid"
        " AND state='running' AND lease_token=$2::uuid AND lease_until>clock_timestamp()",
        2,(const char *const[]){lease.job_id,lease.lease_token},error)) goto done;
    /* Persist the optional downloaded metadata only within the same proof,
     * raw asset and active job transaction. A failed raw hash never writes it. */
    if (!vr_youtube_downloaded_info_persist(tx,config->storage_root,task_id,fields[URL],downloaded_info,error) ||
        !vr_youtube_downloaded_cover_persist(tx,config->storage_root,task_id,cover,error)) goto done;
    if (staged) {
        dir = open_recovery_parent(config->storage_root, key, error);
        if (dir < 0 || !lock_row(tx, "SELECT 1 FROM vr2_jobs WHERE id=$1::uuid"
            " AND state='running' AND lease_token=$2::uuid AND lease_until>clock_timestamp()",
            2,(const char *const[]){lease.job_id,lease.lease_token},error)) goto done;
        char proc[64];
        (void)snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
        /* Link the verified inode, not an independently resolved staging path.
         * Never replace a historical path that reappeared meanwhile. */
        if (linkat(AT_FDCWD, proc, dir, strrchr(key,'/')+1, AT_SYMLINK_FOLLOW) != 0) {
            vr_error_set(error, VR_ERROR_CONFLICT, "historical source reappeared or cannot be linked");
            goto done;
        }
        /* Retain the staged link for crash recovery; cleanup is a separate step. */
    }
    if (!vr_db_transaction_query(tx,
        "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
        " VALUES($1,'workflow',$2::uuid,'video_raw') ON CONFLICT DO NOTHING",
        2, (const char *const[]){key,workflow_id}, &row, error)) goto done;
    vr_db_result_free(row); row = NULL;
    /* Rust reserves 99 for a staged source until the successful receipt
     * takes precedence in the task DTO. Existing-asset reuse does not report it. */
    if (staged && !changed_one(tx,
        "UPDATE tasks SET download_stage_job_id=$2::uuid,download_stage_bytes=$3::bigint,"
        "download_stage_total_bytes=$3::bigint,download_stage_speed=NULL,"
        "download_stage_eta_seconds=NULL,download_stage_percent=99,download_stage_updated_at=now()"
        " WHERE id=$1::uuid",
        3,(const char *const[]){task_id,lease.job_id,bytes},error)) goto done;
    if (!changed_one(tx,
        "UPDATE vr2_jobs SET state='succeeded',result=jsonb_build_object('storage_key',$2::text,"
        " 'sha256',$3::text,'size_bytes',$4::bigint)||CASE WHEN $6::boolean THEN '{}'::jsonb"
        " ELSE '{\"source\":\"existing_asset\"}'::jsonb END,last_error=NULL,lease_token=NULL,"
        " lease_until=NULL,finished_at=now(),updated_at=now() WHERE id=$1::uuid"
        " AND state='running' AND lease_token=$5::uuid AND lease_until>clock_timestamp()",
        6,(const char *const[]){lease.job_id,key,sha,bytes,lease.lease_token,staged?"true":"false"},error) ||
        !changed_one(tx,"UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1::uuid",
        1,(const char *const[]){workflow_id},error) ||
        !changed_one(tx,"UPDATE tasks SET status='downloaded'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid",
        1,params,error) ||
        !changed_one(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.succeeded',jsonb_build_object('stage',stage,'result',result)"
        " FROM vr2_jobs WHERE id=$1::uuid",1,(const char *const[]){lease.job_id},error) ||
        !changed_one(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'workflow.source_recovered',jsonb_build_object('asset_id',$3::uuid))",
        3,(const char *const[]){workflow_id,lease.job_id,fields[RID]},error)) goto done;
    cover_outcome = vr_youtube_downloaded_cover_commit(&tx,cover,error);
    *settled = okay = cover_outcome == VR_ARTIFACT_COMMITTED;
done:
    if (fd >= 0) close(fd);
    if (dir >= 0) close(dir);
    if (tx != NULL) vr_db_transaction_rollback(tx);
    vr_db_result_free(row);
    for (size_t i = 0; i < N; ++i) free(fields[i]);
    free(downloaded_key);
    vr_youtube_downloaded_info_free(downloaded_info);
    vr_youtube_downloaded_cover_free(cover);
    if (cover_outcome == VR_ARTIFACT_UNKNOWN) return false;
    if (worker && claimed && !okay) {
        /* Release all file/transaction guards before durable settlement. A
         * stale lease cannot change the task, retry budget or pause samples. */
        vr_error original = *error;
        if (!suspended && !vr_download_queue_paused(database,&suspended,error)) return false;
        if (suspended) return vr_download_worker_defer(database,&lease,NULL,error);
        if (allow_download && recovery_hash_enospc &&
            vr_worker_interruptible(VR_WORKER_STAGE_DOWNLOAD,config->remote_renderer_enabled,
                                    config->worker_gateway != NULL))
            return vr_download_worker_defer_io(database,&lease,&original,error);
        /* C errors for unmigrated database/IO conditions are not equivalent
         * to Rust's typed errors. Leave those to the expiry/recovery path. */
        if (original.code != VR_ERROR_CONFLICT && original.code != VR_ERROR_UNAVAILABLE &&
            !(allow_download && original.code==VR_ERROR_INVALID_ARGUMENT)) {
            *error = original;
            return false;
        }
        char message[384];
        (void)snprintf(message,sizeof(message),"%s: %s",
            original.code==VR_ERROR_CONFLICT?"conflict":original.code==VR_ERROR_INVALID_ARGUMENT?
            "invalid input":"stage is not available",original.message);
        return vr_download_worker_fail(database,&lease,message,error);
    }
    return okay;
}

bool vr_download_recovery_checkpoint(vr_db_pool *database, const vr_config *config,
                                     const char *task_id, const char *workflow_id,
                                     bool *settled, vr_error *error) {
    return download_recovery_checkpoint(database,config,task_id,workflow_id,false,false,NULL,settled,error);
}

bool vr_download_recovery_tick(vr_db_pool *database, const vr_config *config,
                               const char *task_id, const char *workflow_id,
                               bool *settled, vr_error *error) {
    return download_recovery_checkpoint(database,config,task_id,workflow_id,true,false,NULL,settled,error);
}

bool vr_download_recovery_run(vr_db_pool *database, const vr_config *config,
                               const char *task_id, const char *workflow_id,
                               bool *settled, vr_error *error) {
    return download_recovery_checkpoint(database,config,task_id,workflow_id,true,true,NULL,settled,error);
}

bool vr_download_resident_tick(vr_db_pool *database, const vr_config *config,
                               bool *processed, bool *settled, vr_error *error) {
    vr_download_job_lease lease={0};
    vr_download_queue_kind kind;
    if (!database || !config || !processed || !settled || !error) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid resident download arguments");
        return false;
    }
    *processed=false;
    *settled=false;
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if (config->remote_renderer_enabled || config->worker_gateway ||
        (backend && strcmp(backend,"index-echo")==0)) return true;
    if (!vr_download_claim_resident(database,config->job_lease_seconds,&lease,&kind,processed,error)) return false;
    if (!*processed) return true;
    if (kind==VR_QUEUE_RECOVERY)
        return download_recovery_checkpoint(database,config,lease.task_id,lease.workflow_id,
                                              true,true,&lease,settled,error);
    const bool manual=kind==VR_QUEUE_MANUAL;
    return ordinary_download(database,config,lease.task_id,lease.workflow_id,true,&lease,
                             manual,manual,NULL,settled,error);
}
