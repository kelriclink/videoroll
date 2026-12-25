/* Pure ModelDirRequest decoding. No database, file, socket or root access. */
#include "videoroll/subtitle_embedding_models.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(const char *input,int expected,const char *value,size_t length,
                  const char *error){
    char *dir=NULL,*body=NULL;size_t n=0U;
    int status=vr_subtitle_embedding_dir_request(input,strlen(input),&dir,&n,&body);
    assert(status==expected);
    if(expected==200){
        assert(!body&&n==length);
        if(value)assert(dir&&!memcmp(dir,value,length)&&dir[length]==0);
        else assert(!dir);
    }else{
        assert(!dir&&body);
        if(error)assert(!strcmp(body,error));
    }
    free(dir);free(body);
}
int main(int argc,char **argv){
    if(argc==2){
        char *dir=NULL,*body=NULL;size_t n=0U;
        int status=vr_subtitle_embedding_dir_request(argv[1],strlen(argv[1]),&dir,&n,&body);
        printf("%d\t%s",status,body?body:"");
        free(dir);free(body);
        return 0;
    }
    assert(argc==1);
    check("{}",200,NULL,0,NULL);
    check("[null]",200,NULL,0,NULL);
    check("{\"unknown\":1e1000,\"model_dir\":\"a\\u0000b\"}",200,"a\0b",3,NULL);
    check("{\"unknown\":{\"a\":[-1e1000,1e-99999]},\"model_dir\":null}",200,NULL,0,NULL);
    check("{\"model_dir\\u0000\":1e1000,\"model_dir\":\" x \"}",200," x ",3,NULL);
    check("{\"model_dir\":1e1000}",400,NULL,0,NULL);
    check("{\"model_dir\":1,\"unknown\":1e1000}",422,NULL,0,NULL);
    check("{\"model_dir\":null,\"unknown\":1e1000,\"model_dir\":null}",422,NULL,0,NULL);
    check("{\"unknown\":1e+}",400,NULL,0,NULL);
    check("",400,NULL,0,"Failed to parse the request body as JSON: EOF while parsing a value at line 1 column 0");
    check(" \n  ",400,NULL,0,"Failed to parse the request body as JSON: EOF while parsing a value at line 2 column 2");
    check("null",422,NULL,0,"Failed to deserialize the JSON body into the target type: invalid type: null, expected struct ModelDirRequest at line 1 column 4");
    check("\n true",422,NULL,0,"Failed to deserialize the JSON body into the target type: invalid type: boolean `true`, expected struct ModelDirRequest at line 2 column 5");
    check("false",422,NULL,0,"Failed to deserialize the JSON body into the target type: invalid type: boolean `false`, expected struct ModelDirRequest at line 1 column 5");
    check("[]",422,NULL,0,"Failed to deserialize the JSON body into the target type: invalid length 0, expected struct ModelDirRequest with 1 element at line 1 column 2");
    check("[null,null]",400,NULL,0,"Failed to parse the request body as JSON: trailing characters at line 1 column 7");
    check("[ \"x\\\"y\",\n null]",400,NULL,0,"Failed to parse the request body as JSON: trailing characters at line 2 column 2");
    puts("PASS pure ModelDirRequest ignored numbers, exact lengths and bounded typed errors");
    return 0;
}
