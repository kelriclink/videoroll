#define _POSIX_C_SOURCE 200809L
#include "videoroll/dictionary_import_core.h"
#include "videoroll/storage.h"
#include "yyjson.h"
#include <fcntl.h>
#include <unistd.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct {atomic_bool cancel;uint64_t received,stop;bool close,mutate;int fd;} stream_context;
static bool stream_emit(const char *json,size_t length,void *ctx,vr_error *error){
    (void)error;stream_context *s=ctx;
    if(s->close&&s->received==s->stop)return false;
    if(fwrite(json,1,length,stdout)!=length||putchar('\n')==EOF)return false;
    ++s->received;
    if(!s->close&&s->stop&&s->received==s->stop)atomic_store(&s->cancel,true);
    if(s->mutate&&s->received==1U&&pwrite(s->fd,"!",1,0)!=1)return false;
    return true;
}
static int stream_main(char **argv){
    stream_context context={0};atomic_init(&context.cancel,false);
    if(strcmp(argv[7],"pre_cancel")==0)atomic_store(&context.cancel,true);
    else if(strncmp(argv[7],"cancel:",7)==0)context.stop=strtoull(argv[7]+7,NULL,10);
    else if(strncmp(argv[7],"close:",6)==0){context.close=true;context.stop=strtoull(argv[7]+6,NULL,10);}
    else if(strcmp(argv[7],"mutate")==0)context.mutate=true;
    context.fd=open(argv[6],(context.mutate?O_RDWR:O_RDONLY)|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(context.fd<0)return 2;
    off_t offset=lseek(context.fd,3,SEEK_SET);
    uint64_t emitted=0;vr_error e;
    bool delimited=strcmp(argv[1],"stream-delimited")==0;
    bool xml=strcmp(argv[1],"stream-xml")==0;
    bool okay=xml?vr_dictionary_import_stream_xml_fd(context.fd,argv[2],argv[3],argv[4],argv[5],stream_emit,&context,&context.cancel,&emitted,&e):
        delimited?vr_dictionary_import_stream_delimited_fd(context.fd,argv[2],argv[3],argv[4],argv[5],stream_emit,&context,&context.cancel,&emitted,&e):
        vr_dictionary_import_stream_lines_fd(context.fd,argv[2],argv[3],argv[4],argv[5],stream_emit,&context,&context.cancel,&emitted,&e);
    if(emitted!=context.received||(offset>=0&&lseek(context.fd,0,SEEK_CUR)!=offset)){
        close(context.fd);return 2;
    }
    close(context.fd);
    if(okay)printf("END:%" PRIu64 "\n",emitted);
    else printf("ERR:%s\n",e.message);
    return 0;
}

static vr_db_pool *test_database(const char *url,const char *token,vr_error *e){
    /* Only the disposable database has a fresh random marker. */
    if(!strstr(url,"@127.0.0.1:")||!getenv("VR_DICTIONARY_TEST_ONLY"))return NULL;
    vr_db_pool *db=NULL;vr_db_result *marker=NULL;
    if(!vr_db_pool_open(url,1U,3U,&db,e))return NULL;
    bool owned=vr_db_query_params(db,"SELECT 1 FROM vr_dictionary_import_test_marker WHERE token=$1",1,
                   (const char *const[]){token},&marker,e)&&vr_db_result_rows(marker)==1;
    vr_db_result_free(marker);
    if(!owned){vr_db_pool_close(db);return NULL;}
    return db;
}
static void *test_cancel_reader(void *ctx){
    atomic_bool *cancelled=ctx;char ch;
    if(read(STDIN_FILENO,&ch,1)==1)atomic_store(cancelled,true);
    return NULL;
}
static int persist_stream_main(char **argv){
    vr_error e;vr_db_pool *db=test_database(argv[2],argv[3],&e);
    if(!db)return 2;
    int fd=open(argv[5],O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0){vr_db_pool_close(db);return 2;}
    off_t position=lseek(fd,3,SEEK_SET);
    atomic_bool cancelled=ATOMIC_VAR_INIT(false);pthread_t thread;bool wait=false;
    if(strcmp(argv[9],"pre_cancel")==0)atomic_store(&cancelled,true);
    if(strcmp(argv[9],"wait_cancel")==0){
        if(pthread_create(&thread,NULL,test_cancel_reader,&cancelled)!=0){close(fd);vr_db_pool_close(db);return 2;}
        wait=true;
    }
    char *json=NULL;uint64_t size=strtoull(argv[7],NULL,10);
    bool okay=vr_dictionary_import_persist_stream_fd(db,NULL,&cancelled,argv[6],strlen(argv[6]),argv[4],argv[5],
                                                    fd,size,argv[8],&json,&e);
    if(wait){
        /* Test harness writes one byte or closes its pipe; a canceled
         * import never requires a detached test thread to finish. */
        (void)pthread_cancel(thread);(void)pthread_join(thread,NULL);
    }
    bool offset_ok=position<0||lseek(fd,0,SEEK_CUR)==position;
    close(fd);vr_db_pool_close(db);
    if(!offset_ok){free(json);return 2;}
    if(okay){puts(json);free(json);}
    else{if(json)return 2;printf("ERR:%d:%s\n",(int)e.code,e.message);}
    return 0;
}


static int receipt_output(vr_dictionary_stream_receipt *receipt){
    vr_error e;char hash[65];uint64_t size=0;
    if(!receipt||receipt->fd<0||(fcntl(receipt->fd,F_GETFL)&O_ACCMODE)!=O_RDONLY||
       lseek(receipt->fd,3,SEEK_SET)!=3||
       !vr_storage_fd_sha256(receipt->fd,hash,&size,&e)||size!=receipt->size||strcmp(hash,receipt->sha256)!=0||
       lseek(receipt->fd,0,SEEK_CUR)!=3)return 2;
    yyjson_doc *fields=yyjson_read(receipt->fields_json,strlen(receipt->fields_json),0U);
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;char *text=NULL;
    if(obj&&fields&&yyjson_mut_obj_add_strcpy(doc,obj,"filename",receipt->filename)&&
       yyjson_mut_obj_add_strcpy(doc,obj,"archive_path",receipt->archive_path)&&
       yyjson_mut_obj_add_strcpy(doc,obj,"sha256",receipt->sha256)&&
       yyjson_mut_obj_add_uint(doc,obj,"bytes",receipt->size)&&
       yyjson_mut_obj_add_val(doc,obj,"fields",yyjson_val_mut_copy(doc,yyjson_doc_get_root(fields)))){
        yyjson_mut_doc_set_root(doc,obj);text=yyjson_mut_write(doc,0U,NULL);
    }
    yyjson_doc_free(fields);yyjson_mut_doc_free(doc);
    if(!text)return 2;
    puts(text);free(text);return 0;
}
static int receive_result(vr_dictionary_upload_stream **stream,int status,vr_error *e){
    vr_dictionary_stream_receipt *receipt=NULL;
    if(*stream){
        int finished=vr_dictionary_upload_stream_finish(stream,&receipt,e);
        if(status!=200&&finished!=status){vr_dictionary_stream_receipt_free(receipt);return 2;}
        status=finished;
    }
    if(status!=200){
        if(receipt)return 2;
        printf("ERR:%d:%s\n",status,e->message);return 0;
    }
    int rc=receipt_output(receipt);vr_dictionary_stream_receipt_free(receipt);return rc;
}
static int receive_stream_main(char **argv){
    atomic_bool cancelled=ATOMIC_VAR_INIT(false);vr_error e;vr_dictionary_upload_stream *stream=NULL;
    size_t chunk=strtoull(argv[4],NULL,10);
    if(chunk==0||chunk>65536U)return 2;
    const char *mode=argv[5];uint64_t stop=0,seen=0;bool aborting=false;
    if(strcmp(mode,"pre_cancel")==0)atomic_store(&cancelled,true);
    else if(strncmp(mode,"cancel:",7U)==0)stop=strtoull(mode+7,NULL,10);
    else if(strncmp(mode,"abort:",6U)==0){stop=strtoull(mode+6,NULL,10);aborting=true;}
    unsigned char *buffer=malloc(chunk);if(!buffer)return 2;
    int status=vr_dictionary_upload_stream_begin(argv[3],argv[2],&cancelled,&stream,&e);
    while(status==200){
        size_t n=fread(buffer,1U,chunk,stdin);
        if(!n){if(ferror(stdin))status=500;break;}
        status=vr_dictionary_upload_stream_feed(stream,buffer,n,&e);seen+=(uint64_t)n;
        if(status==200&&stop&&seen>=stop){
            if(aborting){
                bool okay=vr_dictionary_upload_stream_abort(&stream,&e);free(buffer);
                if(!okay)return 2;
                puts("ERR:503:dictionary upload aborted");return 0;
            }
            atomic_store(&cancelled,true);
            status=vr_dictionary_upload_stream_feed(stream,NULL,0U,&e);break;
        }
    }
    free(buffer);
    return receive_result(&stream,status,&e);
}
static int receive_limit_main(char **argv){
    atomic_bool cancelled=ATOMIC_VAR_INIT(false);vr_error e;vr_dictionary_upload_stream *stream=NULL;
    static char chunk[65536];memset(chunk,'x',sizeof(chunk));
    uint64_t remain=strtoull(argv[3],NULL,10);
    if(remain>VR_DICTIONARY_STREAM_FILE_MAX+1U)return 2;
    int status=vr_dictionary_upload_stream_begin("multipart/form-data; boundary=limit",argv[2],&cancelled,&stream,&e);
    static const char head[]="--limit\r\nContent-Disposition: form-data; name=\"file\"; filename=\"limit.dat\"\r\n\r\n";
    if(status==200)status=vr_dictionary_upload_stream_feed(stream,head,sizeof(head)-1U,&e);
    while(status==200&&remain){
        size_t n=remain<sizeof(chunk)?(size_t)remain:sizeof(chunk);
        status=vr_dictionary_upload_stream_feed(stream,chunk,n,&e);remain-=(uint64_t)n;
    }
    static const char end[]="\r\n--limit--\r\n";
    if(status==200)status=vr_dictionary_upload_stream_feed(stream,end,sizeof(end)-1U,&e);
    return receive_result(&stream,status,&e);
}

int main(int argc,char **argv) {
    if(argc==6&&strcmp(argv[1],"receive-stream")==0)return receive_stream_main(argv);
    if(argc==4&&strcmp(argv[1],"receive-limit")==0)return receive_limit_main(argv);
    if(argc==10&&strcmp(argv[1],"persist-stream")==0)return persist_stream_main(argv);
    if(argc==8&&(strcmp(argv[1],"stream")==0||strcmp(argv[1],"stream-delimited")==0||strcmp(argv[1],"stream-xml")==0))return stream_main(argv);
    bool config=argc==3&&strcmp(argv[1],"config")==0;
    bool persist=argc==7&&strcmp(argv[1],"persist")==0;
    if (!config&&!persist&&argc!=5) return 2;
    static unsigned char raw[VR_DICTIONARY_CORE_FILE_MAX+1U];
    size_t length=fread(raw,1U,sizeof(raw),stdin);
    if (ferror(stdin)) return 2;
    char *json=NULL;vr_error e;
    if(persist){
        vr_db_pool *db=test_database(argv[2],argv[3],&e);
        if(!db)return 2;
        bool okay=vr_dictionary_import_persist_core(db,argv[6],strlen(argv[6]),argv[4],argv[5],raw,length,&json,&e);
        vr_db_pool_close(db);
        if(!okay){printf("ERR:%d:%s\n",(int)e.code,e.message);return 0;}
        puts(json);free(json);return 0;
    }
    bool okay=config?vr_dictionary_import_config_core((const char*)raw,length,argv[2],&json,&e):
        vr_dictionary_import_parse_core(argv[1],raw,length,argv[2],argv[3],argv[4],&json,&e);
    if (!okay) {
        if (json!=NULL) return 2;
        printf("ERR:%s\n",e.message);return 0;
    }
    puts(json);free(json);return 0;
}
