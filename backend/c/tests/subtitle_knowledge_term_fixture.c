/* Test-only adapter for the dormant shared knowledge term module. Strict
 * generated disposable DB grammar + random marker before any mutation. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_knowledge_term.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
extern char **environ;
static bool hexadecimal(const char *s,size_t n){
    if(strlen(s)!=n)return false;
    for(size_t i=0;i<n;++i)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    return true;
}
static bool disposable_dsn(const char *s){
    static const char prefix[]="postgresql://postgres:",host[]="@127.0.0.1:",db[]="/postgres";
    if(strncmp(s,prefix,sizeof(prefix)-1))return false;
    s+=sizeof(prefix)-1;
    if(strlen(s)!=32+sizeof(host)-1+5+sizeof(db)-1)return false;
    char pw[33];memcpy(pw,s,32);pw[32]=0;
    if(!hexadecimal(pw,32))return false;
    s+=32;if(strncmp(s,host,sizeof(host)-1))return false;
    s+=sizeof(host)-1;unsigned int port=0;
    for(size_t i=0;i<5;++i){if(s[i]<'0'||s[i]>'9')return false;port=port*10+(unsigned)(s[i]-'0');}
    if(port<32768||port>65535||strcmp(s+5,db))return false;
    for(char **p=environ;*p;++p)if((*p)[0]=='P'&&(*p)[1]=='G')return false;
    return true;
}
static void reply(int code,const char *detail,const char *id){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;
    if(obj){yyjson_mut_doc_set_root(doc,obj);
        if(code==200)yyjson_mut_obj_add_strcpy(doc,obj,"id",id);
        else yyjson_mut_obj_add_strcpy(doc,obj,"detail",detail?detail:"internal server error");
        char *json=yyjson_mut_write(doc,0,NULL);
        if(json){printf("%d:%s\n",code,json);free(json);}
    }
    yyjson_mut_doc_free(doc);
}
int main(int argc,char **argv){
    const char *flag=getenv("VR_KNOWLEDGE_TERM_TEST_ONLY");
    if(argc!=4||!flag||strcmp(flag,"1")||!disposable_dsn(argv[1])||!hexadecimal(argv[2],48)||
       (strcmp(argv[3],"generic")&&strcmp(argv[3],"dictionary")))return 2;
    vr_knowledge_term_policy policy=!strcmp(argv[3],"generic")?VR_KNOWLEDGE_TERM_ADVISORY_DEDUPE:VR_KNOWLEDGE_TERM_DICTIONARY_DEDUPE;
    vr_db_pool *db=NULL;vr_db_result *r=NULL;vr_db_transaction *tx=NULL;vr_error e;
    if(!vr_db_pool_open(argv[1],1,3,&db,&e))return 2;
    if(!vr_db_query_params(db,"SELECT 1 FROM vr_knowledge_term_test_marker WHERE token=$1",1,
        (const char *const[]){argv[2]},&r,&e)||vr_db_result_rows(r)!=1){
        vr_db_result_free(r);vr_db_pool_close(db);return 2;
    }
    vr_db_result_free(r);r=NULL;
    static char body[2U*1024U*1024U+1U];
    size_t n=fread(body,1,sizeof(body),stdin);
    if(ferror(stdin)){vr_db_pool_close(db);return 2;}
    vr_knowledge_term_row row;
    const char *detail=NULL;int code=vr_knowledge_term_prepare(body,n,&row,&detail,&e);
    char *rag_domain=NULL;char id[37]={0};
    atomic_bool cancel=ATOMIC_VAR_INIT(false);
    if(code!=200)goto done;
    int64_t now=vr_knowledge_term_now_ms(),deadline=now+30000;
    code=500;detail="internal server error";
    if(now<0||!vr_db_transaction_begin(db,&tx,&e)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&r,&e))goto done;
    vr_db_result_free(r);r=NULL;
    code=vr_knowledge_no_key_config(tx,&rag_domain,&e);
    if(code==501){detail="knowledge embedding configuration is not migrated";goto done;}
    if(code!=200)goto done;
    if(strcmp(row.kind,"term")){code=502;detail="upstream temporarily unavailable";goto done;}
    code=vr_knowledge_term_write_no_vector(tx,&row,policy,&cancel,deadline,id,&e);
    if(code!=200)goto done;
    if(!vr_knowledge_term_active(&cancel,deadline)){code=503;goto done;}
    if(getenv("SUBTITLE_RAG_EMBEDDING_API_KEY")!=NULL){code=501;detail="knowledge embedding configuration is not migrated";goto done;}
    bool committed=vr_db_transaction_commit(tx,&e);tx=NULL;
    if(!committed){code=500;detail="internal server error";}
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    vr_db_pool_close(db);free(rag_domain);vr_knowledge_term_row_clear(&row);
    reply(code,detail,id);return 0;
}
