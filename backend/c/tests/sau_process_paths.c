/* Offline white-box test: no registry authority, database, browser or real SAU.
 * The runner compiles this once for each otherwise dormant process source. */
#include SAU_DRAFT_SOURCE
#include <assert.h>

static void defaults(void){
    struct sau_paths paths;vr_error error={0};
    assert(!unsetenv("SAU_RUNTIME_DIR")&&!unsetenv("SAU_COOKIES_DIR")&&!unsetenv("SAU_EXECUTABLE"));
    assert(load_paths(&paths,&error));
    assert(!strcmp(paths.root,"/opt/social-auto-upload-rust"));
    assert(!strcmp(paths.cookies,"/opt/social-auto-upload-rust/cookies"));
    assert(!strcmp(paths.executable,"/opt/social-auto-upload-rust/.venv/bin/sau"));
    assert(!setenv("SAU_RUNTIME_DIR","",1)&&!setenv("SAU_COOKIES_DIR","",1)&&!setenv("SAU_EXECUTABLE","",1));
    assert(load_paths(&paths,&error));
    assert(!strcmp(paths.root,"/opt/social-auto-upload-rust"));
    assert(!strcmp(paths.cookies,"/opt/social-auto-upload-rust/cookies"));
    assert(!strcmp(paths.executable,"/opt/social-auto-upload-rust/.venv/bin/sau"));
}

static void rejected_paths(void){
    struct sau_paths paths;vr_error error={0};char huge[PATH_MAX+64];
    memset(huge,'x',sizeof(huge));huge[0]='/';huge[sizeof(huge)-1]=0;
    assert(!setenv("SAU_RUNTIME_DIR",huge,1));assert(!load_paths(&paths,&error));
    assert(!setenv("SAU_RUNTIME_DIR","relative",1));assert(!load_paths(&paths,&error));
    assert(!setenv("SAU_RUNTIME_DIR","/fixture/link/.",1));assert(!load_paths(&paths,&error));
    assert(!setenv("SAU_RUNTIME_DIR","/fixture/link/..",1));assert(!load_paths(&paths,&error));
    assert(!setenv("SAU_RUNTIME_DIR","/fixture/runtime",1));
    assert(!setenv("SAU_COOKIES_DIR",huge,1));assert(!load_paths(&paths,&error));
    assert(!setenv("SAU_COOKIES_DIR","relative",1));assert(!load_paths(&paths,&error));
    assert(!setenv("SAU_COOKIES_DIR","/fixture/link/./cookies",1));assert(!load_paths(&paths,&error));
    assert(!setenv("SAU_COOKIES_DIR","/fixture/cookies",1));
    assert(!setenv("SAU_EXECUTABLE",huge,1));assert(!load_paths(&paths,&error));
    assert(!setenv("SAU_EXECUTABLE","relative",1));assert(!load_paths(&paths,&error));
}

static void directory_contract(const char *path){
    struct stat st,wrong;assert(!lstat(path,&st));
    assert(directory_path_same(path,&st));
    wrong=st;wrong.st_ino++;assert(!directory_path_same(path,&wrong));
    wrong=st;wrong.st_dev++;assert(!directory_path_same(path,&wrong));
    wrong=st;wrong.st_gid++;wrong.st_uid++;assert(directory_path_same(path,&wrong));
    assert(!directory_path_same(path,NULL));
    assert(!chmod(path,0755));assert(directory_path_same(path,&st));
    assert(!chmod(path,0600));assert(directory_path_same(path,&st));
    assert(!chmod(path,01700));assert(directory_path_same(path,&st));
    assert(!chmod(path,0700));assert(directory_path_same(path,&st));
    if(geteuid()==0){
        assert(!chown(path,0,st.st_gid));assert(directory_path_same(path,&st));
        assert(!chown(path,st.st_uid,0));assert(directory_path_same(path,&st));
        assert(!chown(path,st.st_uid,st.st_gid));assert(directory_path_same(path,&st));
    }
    char link[PATH_MAX];assert(snprintf(link,sizeof(link),"%s-link",path)>0);
    assert(!symlink(path,link));assert(!directory_path_same(link,&st));
    char slash[PATH_MAX];assert(snprintf(slash,sizeof(slash),"%s/",link)>0);
    char normalized[PATH_MAX];assert(configured_directory(normalized,sizeof(normalized),slash));
    assert(!directory_path_same(normalized,&st));assert(!unlink(link));
    assert(!directory_path_same(link,&st));
}

static void launch_fixture(const struct sau_paths *paths,const char *output){
    int gate[2],errors[2];assert(!pipe2(gate,O_CLOEXEC)&&!pipe2(errors,O_CLOEXEC));
    int executable=open(paths->executable,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    int cwd=open(paths->root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    int nullfd=open("/dev/null",O_RDWR|O_CLOEXEC);assert(executable>=0&&cwd>=0&&nullfd>=0);
#if defined(SAU_UPLOAD)
    vr_sau_process_draft process={0};process.paths=*paths;process.executable=executable;process.cwd=cwd;process.cover=-1;
    strcpy(process.work.platform,"douyin");strcpy(process.account,"fixture");strcpy(process.video_path,"/fixture/video.mp4");
    static const char metadata[]="{\"meta\":{\"title\":\"fixture\"},\"video\":{\"key\":\"video\"},\"cover\":{\"key\":\"\"}}";
    assert(args(&process,metadata,sizeof(metadata)-1U));assert(!strcmp(process.argv[0],paths->executable));
#elif defined(SAU_LOGIN)
    vr_sau_login_process process={0};process.paths=*paths;process.rt.executable_fd=executable;process.rt.cwd_fd=cwd;
    strcpy(process.platform,"douyin");strcpy(process.name,"fixture");
    process.headless_env="DOUYIN_COOKIE_AUTH_HEADLESS=true";
#else
    vr_sau_check_process process={0};process.paths=*paths;process.rt.executable=executable;process.rt.cwd=cwd;
    strcpy(process.platform,"douyin");strcpy(process.name,"fixture");
#endif
    pid_t parent=getpid(),child=fork();assert(child>=0);
    if(!child){
        close(gate[1]);close(errors[0]);
#if defined(SAU_UPLOAD)
        child_exec(&process,gate[0],errors[1],nullfd,parent);
#else
        execute(&process,gate[0],errors[1],nullfd,parent);
#endif
        _exit(126);
    }
    close(gate[0]);close(errors[1]);unsigned char go=0x5a;assert(write(gate[1],&go,1)==1);close(gate[1]);
    int status=0;assert(waitpid(child,&status,0)==child&&WIFEXITED(status)&&WEXITSTATUS(status)==0);
    assert(read(errors[0],&go,1)==0);close(errors[0]);close(executable);close(cwd);close(nullfd);
    FILE *file=fopen(output,"r");assert(file);char line[PATH_MAX+64],expected[PATH_MAX+64];
    assert(fgets(line,sizeof(line),file));assert(snprintf(expected,sizeof(expected),"%s\n",paths->root)>0);assert(!strcmp(line,expected));
    assert(fgets(line,sizeof(line),file));assert(snprintf(expected,sizeof(expected),"%s/.venv/bin:/usr/bin:/bin\n",paths->root)>0);assert(!strcmp(line,expected));
    assert(fgets(line,sizeof(line),file));assert(snprintf(expected,sizeof(expected),"%s\n",paths->cookies)>0);assert(!strcmp(line,expected));
    assert(fgets(line,sizeof(line),file)&&!strcmp(line,"douyin\n"));
#if defined(SAU_UPLOAD)
    assert(fgets(line,sizeof(line),file)&&!strcmp(line,"upload-video\n"));
    for(size_t i=0;i<process.argc;i++)free(process.argv[i]);
#elif defined(SAU_LOGIN)
    assert(fgets(line,sizeof(line),file)&&!strcmp(line,"login\n"));
#else
    assert(fgets(line,sizeof(line),file)&&!strcmp(line,"check\n"));
#endif
    assert(!fclose(file));
}

int main(int argc,char **argv){
    assert(argc==5);defaults();rejected_paths();
    struct sau_paths paths;vr_error error={0};char trailing[PATH_MAX];
    assert(snprintf(trailing,sizeof(trailing),"%s///",argv[1])>0);
    assert(!setenv("SAU_RUNTIME_DIR",trailing,1)&&!setenv("SAU_COOKIES_DIR",argv[2],1)&&!unsetenv("SAU_EXECUTABLE"));
    assert(load_paths(&paths,&error));assert(!strcmp(paths.root,argv[1]));
    char derived[PATH_MAX];assert(snprintf(derived,sizeof(derived),"%s/.venv/bin/sau",argv[1])>0);
    assert(!strcmp(paths.executable,derived));
    assert(!setenv("SAU_EXECUTABLE",argv[3],1));assert(load_paths(&paths,&error));
    assert(!strcmp(paths.cookies,argv[2])&&!strcmp(paths.executable,argv[3]));
    directory_contract(paths.root);directory_contract(paths.cookies);
    struct stat executable;assert(!lstat(paths.executable,&executable));
#if defined(SAU_CHECK)
    assert(path_same(paths.executable,&executable,true,true));
#else
    assert(path_same(paths.executable,&executable,true));
#endif
    assert(!setenv("SAU_RUNTIME_DIR","/changed-after-load",1)&&!setenv("SAU_COOKIES_DIR","/changed-after-load",1)&&!setenv("SAU_EXECUTABLE","/changed-after-load",1));
    /* The parked child's argv and clean environment use the validated snapshot,
     * not mutable getenv strings, even when cookies live outside the runtime. */
    launch_fixture(&paths,argv[4]);
    puts("PASS defaults/empty/overrides/derived/snapshot/real-child-env/relaxed-owner-mode/symlink/device-inode/long/relative");
    return 0;
}
