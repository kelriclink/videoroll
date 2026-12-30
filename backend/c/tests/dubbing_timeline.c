/* Offline fixture: link with the timeline, subtitle codec/transcript (with
 * function sections and --gc-sections), safe_read, crypto, error and yyjson.
 * The registry below is the only DB implementation in this executable. */
#define _POSIX_C_SOURCE 200809L
#include "../src/services/dubbing_timeline.h"
#include "../src/services/subtitle_external_transcript.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TASK "00000000-0000-0000-0000-000000000001"
#define PREFIX "v2/sub/" TASK "/job/"
#define KEY PREFIX "segments.json"
#define VIDEO "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define CUE "{\"start_ms\":1000,\"end_ms\":8000,\"text\":\"　完整中文译稿。 \",\"secondary_text\":\"source\"}"
#define ROWS "\"translated\":[" CUE "]"
#define TEXT_ROW(text) "{\"start_ms\":1,\"end_ms\":2,\"text\":\"" text "\"}"

struct vr_db_result {size_t rows;const char *sha;};
static struct vr_db_result registry;
static unsigned queries;
static char digest[65];

bool vr_db_query_params(vr_db_pool *pool,const char *sql,int count,const char *const params[],
                        vr_db_result **row,vr_error *error) {
    (void)error;
    assert(!pool&&count==2&&!strcmp(params[0],TASK)&&!strcmp(params[1],KEY));
    assert(strstr(sql,"task_id=$1")&&strstr(sql,"kind='segments_json'")&&strstr(sql,"storage_key=$2"));
    assert(strstr(sql,"ORDER BY created_at DESC")&&strstr(sql,"LIMIT 1"));
    *row=&registry;++queries;return true;
}
void vr_db_result_free(vr_db_result *row) {assert(row==&registry);}
size_t vr_db_result_rows(const vr_db_result *row) {return row->rows;}
const char *vr_db_result_value(const vr_db_result *row,size_t i,size_t j,size_t *length) {
    assert(!i&&!j&&!length&&row->rows==1);return row->sha;
}

static void snapshot(const char *path,const char *json) {
    FILE *f=fopen(path,"wb");assert(f);
    assert(fputs(json,f)>=0&&fclose(f)==0);
    assert(vr_subtitle_hash(json,strlen(json),digest));
    registry=(struct vr_db_result){1,digest};
}

static void rejected(vr_dubbing *d) {
    vr_error e={0};
    assert(!vr_dub_timeline(d,&e)&&e.code!=VR_ERROR_NONE&&!d->tts_path&&!d->tts_proof);
}

static void release(vr_dubbing *d) {
    assert(unlink(d->tts_path)==0);
    free(d->tts_path);free(d->tts_proof);d->tts_path=d->tts_proof=NULL;
}

int main(void) {
    char root[]="/tmp/vr-dubbing-timeline-XXXXXX";
    assert(mkdtemp(root));
    vr_config cfg={.storage_root=root};
    vr_dubbing d={.config=&cfg,.lease.task_id=TASK,.video.digest=VIDEO,.srt.key="v2/subtitles/" TASK "/fixed.srt"};
    vr_error e={0};
    assert(vr_dub_timeline(&d,&e)&&!d.tts_path&&!d.tts_proof);
    d.srt.key="v2/sub/" TASK "/subtitle.srt";
    assert(vr_dub_timeline(&d,&e)&&!d.tts_path&&!d.tts_proof);
    d.srt.key=PREFIX "fixed.srt";
    assert(vr_dub_timeline(&d,&e)&&!d.tts_path&&!d.tts_proof);
    d.srt.key=PREFIX "subtitle.srt";d.pinned=true;d.pin="{\"schema\":1}";
    assert(vr_dub_timeline(&d,&e)&&!d.tts_path&&!d.tts_proof);
    d.pin="{\"tts_provider\":\"voxcpm2\",\"local_render_profile\":{}}";
    assert(vr_dub_timeline(&d,&e)&&!d.tts_path&&!d.tts_proof);
    d.pin="{\"tts_segments_key\":\"incomplete\"}";rejected(&d);
    d.pin="{\"tts_srt_sha256\":null}";rejected(&d);
    d.pin="{";rejected(&d);
    d.pinned=false;d.pin=NULL;rejected(&d);
    assert(!queries);

    char path[256];
    snprintf(path,sizeof(path),"%s/" KEY,root);
    assert(vr_storage_create_directories(root,"v2/sub/" TASK "/job",0700,&e));
    snapshot(path,"{\"source_video_sha256\":\"" VIDEO "\",\"render_display\":[{\"text\":\"split\"}]," ROWS "}");
    registry.rows=0;rejected(&d);
    registry.rows=1;registry.sha=NULL;rejected(&d);
    registry.sha=VIDEO;rejected(&d);
    registry.sha=digest;
    assert(vr_dub_timeline(&d,&e)&&d.tts_path&&d.tts_proof);
    const char expected[]="1\n00:00:01,000 --> 00:00:08,000\n完整中文译稿。\n\n";
    char actual[sizeof(expected)],hash[65];
    struct stat st;
    assert(!lstat(d.tts_path,&st)&&S_ISREG(st.st_mode)&&(st.st_mode&0777)==0600);
    FILE *f=fopen(d.tts_path,"rb");assert(f);
    assert(fread(actual,1,sizeof(actual),f)==sizeof(expected)-1&&!memcmp(actual,expected,sizeof(expected)-1));
    assert(!fclose(f)&&vr_subtitle_hash(expected,sizeof(expected)-1,hash));
    yyjson_doc *doc=yyjson_read(d.tts_proof,strlen(d.tts_proof),0);
    yyjson_val *proof=yyjson_doc_get_root(doc);
    assert(yyjson_obj_size(proof)==3&&yyjson_equals_str(yyjson_obj_get(proof,"tts_segments_key"),KEY));
    assert(yyjson_equals_str(yyjson_obj_get(proof,"tts_segments_sha256"),digest));
    assert(yyjson_equals_str(yyjson_obj_get(proof,"tts_srt_sha256"),hash));
    yyjson_doc_free(doc);
    d.pin=strdup(d.tts_proof);d.pinned=true;release(&d);
    assert(vr_dub_timeline(&d,&e)&&!strcmp(d.pin,d.tts_proof));release(&d);
    free(d.pin);d.pin=NULL;d.pinned=false;
    snapshot(path,"{" ROWS "}");assert(vr_dub_timeline(&d,&e));release(&d);
    snapshot(path,"{\"translated\":[" TEXT_ROW("第一行\\r\\n第二行") "," CUE "]}");
    assert(vr_dub_timeline(&d,&e));release(&d);

    const char *invalid[]={"not JSON","{}","{\"translated\":[]}",
        "{\"translated\":[" TEXT_ROW("") "]}",
        "{\"translated\":[" CUE "," TEXT_ROW("　\\t\\u00a0") "]}",
        "{\"translated\":[" TEXT_ROW("x\\u0000y") "]}",
        "{\"translated\":[" TEXT_ROW("x\\r\\n \\r\\n2\\n00:00:00,100 --> 00:00:00,900\\ny") "]}",
        "{\"source_video_sha256\":\"other\"," ROWS "}",
        "{\"source_video_sha256\":null," ROWS "}",
        "{\"source_video_sha256\":\"" VIDEO "\\u0000a\"," ROWS "}",
        "{\"source_video_sha256\":\"" VIDEO "\",\"source_video_sha256\":\"other\"," ROWS "}",
        "{" ROWS ",\"translated\":[]}",
        "{\"translated\":[{\"start_ms\":2,\"end_ms\":1,\"text\":\"x\"}]}",
        "{\"translated\":[{\"start_ms\":1,\"end_ms\":2,\"text\":\"x\",\"secondary_text\":42}]}",
        "{\"translated\":[{\"start_ms\":1,\"end_ms\":2,\"text\":\"x\",\"text\":\"y\"}]}"};
    for (size_t i=0;i<sizeof(invalid)/sizeof(*invalid);++i) {snapshot(path,invalid[i]);rejected(&d);}
    unsigned before=queries;
    assert(!truncate(path,VR_SUBTITLE_CHECKPOINT_LIMIT+1));rejected(&d);
    assert(!unlink(path)&&!symlink("missing",path));rejected(&d);
    assert(queries==before&&!unlink(path));
    const char *dirs[]={"v2/sub/" TASK "/job","v2/sub/" TASK,"v2/sub","v2"};
    for (size_t i=0;i<sizeof(dirs)/sizeof(*dirs);++i) {
        snprintf(path,sizeof(path),"%s/%s",root,dirs[i]);assert(!rmdir(path));
    }
    assert(!rmdir(root));
    puts("dubbing timeline: OK");return 0;
}
