/* Reuse the downloader's argument builder, bounded process capture, proxy
 * and temporary cookie handling. Only a canonical YouTube URL is passed. */
#include "videoroll/subtitle_caption_selection.h"
#include "videoroll/subtitle_srt_codec.h"
#include "subtitle_asr_worker.h"
#include <dirent.h>

bool vr_youtube_caption_fetch(vr_db_pool *db,const vr_config *config,const char *source,const char *target,
    const char *mode,vr_storage_digest_guard guard,void *ctx,char **selection,char **cues,vr_error *e){
    char id[12],url[80],dir[4096],output[4096],track[100],pattern[70];
    *selection=NULL;*cues=NULL;
    if(!source||!vr_youtube_video_id_from_url(source,id,e))return false;
    snprintf(url,sizeof(url),"https://www.youtube.com/watch?v=%s",id);
    metadata_process_control control={.subtitle_guard=guard,.subtitle_context=ctx};
    char *raw=NULL,*input=NULL,*cookies=NULL,*proxy=NULL,*cookie=NULL,*temporary=NULL,*log=NULL,*srt=NULL;
    bool ok=false,created=false,enabled=false,compat=false;
    size_t n=0,cn=0,pn=0;int status=-1;
    yyjson_doc *info=NULL,*chosen=NULL;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=d?yyjson_mut_obj(d):NULL;
    vr_source_args args={0};
    if(!obj||!extract_metadata_json(db,config,url,&raw,&n,&control,e)||!(info=yyjson_read(raw,n,0)))goto done;
    yyjson_mut_val *tracks=yyjson_mut_obj_add_obj(d,obj,"info");
    if(!tracks)goto done;
    const char *keys[]={"language","original_language","audio_language","default_audio_language","subtitles","automatic_captions"};
    for(size_t i=0;i<sizeof(keys)/sizeof(*keys);i++){
        yyjson_val *v=yyjson_obj_get(yyjson_doc_get_root(info),keys[i]);
        if(v&&!yyjson_mut_obj_add_val(d,tracks,keys[i],yyjson_val_mut_copy(d,v)))goto done;
    }
    if(!yyjson_mut_obj_add_str(d,obj,"target",target)||!yyjson_mut_obj_add_str(d,obj,"mode",mode))goto done;
    yyjson_mut_doc_set_root(d,obj);input=yyjson_mut_write(d,0,&n);
    if(!input||vr_subtitle_caption_selection(input,n,selection,e)!=200||!*selection)goto done;
    chosen=yyjson_read(*selection,strlen(*selection),0);
    const char *language=yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(chosen),"language"));
    const char *type=yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(chosen),"source"));
    const char *temporary_root=getenv("VIDEOROLL_TEMP_DIR");
    if(!temporary_root||!*temporary_root)temporary_root=getenv("TMPDIR");
    if(!temporary_root||!*temporary_root)temporary_root="/tmp";
    int dn=snprintf(dir,sizeof(dir),"%s/vr-captions-XXXXXX",temporary_root);
    if(!language||!type||strlen(language)>64||temporary_root[0]!='/'||dn<0||
       (size_t)dn>=sizeof(dir)||!mkdtemp(dir))goto done;
    created=true;
    if(strspn(language,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=strlen(language))goto done;
    int on=snprintf(output,sizeof(output),"%s/track.%%(ext)s",dir);
    if(on<0||(size_t)on>=sizeof(output))goto done;
    snprintf(track,sizeof(track),"track.%s.srt",language);
    snprintf(pattern,sizeof(pattern),"^%s$",language);
    if(!vr_settings_youtube_runtime_input_json(config,db,&cookies,&cn,&proxy,&pn,&enabled,&compat,e)||
       !resolver_cookie_path(config,enabled,cookies,cn,&cookie,&temporary,e))goto done;
    bool manual=!strcmp(type,"subtitles");
    const char *base[]={config->download_binary?config->download_binary:"yt-dlp","--ignore-config","--no-playlist",
        "--skip-download","--no-warnings","--sub-langs",pattern,"--sub-format","vtt/srt/best","--convert-subs","srt",
        "--output",output,manual?"--write-subs":"--no-write-subs",manual?"--no-write-auto-subs":"--write-auto-subs"};
    for(size_t i=0;i<sizeof(base)/sizeof(*base);i++)if(!source_args_add_cstr(&args,base[i],e))goto done;
    if(proxy&&*proxy&&(!source_args_add_cstr(&args,"--proxy",e)||!source_args_add_cstr(&args,proxy,e)))goto done;
    if(cookie&&*cookie&&(!source_args_add_cstr(&args,"--cookies",e)||!source_args_add_cstr(&args,cookie,e)))goto done;
    if(config->ffmpeg_binary&&config->ffmpeg_binary[0]=='/'&&(!source_args_add_cstr(&args,"--ffmpeg-location",e)||
       !source_args_add_cstr(&args,config->ffmpeg_binary,e)))goto done;
    if(!add_transport_args(&args,e)||!caption_extractor_args(compat,&args,e)||
       !source_args_add_cstr(&args,"--",e)||!source_args_add_cstr(&args,url,e)||
       !run_source_process_controlled(&args,128*1024,90,"caption fetch timed out",VR_ERROR_UNAVAILABLE,
          "caption output too large",&log,&n,&status,&control,NULL,e)||status||
       !vr_storage_read_file(dir,track,8U*1024U*1024U,&srt,&n,e)||!vr_subtitle_parse_srt(srt,n,cues,&pn,e))goto done;
    ok=true;
done:
    if(temporary)unlink(temporary);
    if(created){
        DIR *files=opendir(dir);
        if(files){
            struct dirent *entry;
            while((entry=readdir(files)))if(!strncmp(entry->d_name,"track.",6))unlinkat(dirfd(files),entry->d_name,0);
            closedir(files);
        }
        rmdir(dir);
    }
    free(raw);free(input);free(proxy);free(cookie);free(temporary);free(log);free(srt);
    vr_secret_compat_free(cookies,cn);source_args_clear(&args);
    yyjson_doc_free(info);yyjson_doc_free(chosen);yyjson_mut_doc_free(d);
    if(!ok){free(*selection);free(*cues);*selection=NULL;*cues=NULL;}
    return ok;
}
