#define _GNU_SOURCE
#include "subtitle_asr_paths.h"
#include "videoroll/subtitle_intel_hardware.h"
#include "videoroll/management.h"
#include "videoroll/json.h"
#include "videoroll/local_inference_devices.h"
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unicode/utf8.h>

#define DRM_ATTR_MAX 4096U
#define DEVICE_BODY_MAX ((12U*1024U*1024U)+65536U)
static bool cancelled_now(const atomic_bool *flag) {
    return flag && atomic_load(flag);
}
static bool valid_utf8(const char *text,size_t bytes) {
    if(!text || bytes>INT32_MAX) return false;
    int32_t i=0,n=(int32_t)bytes;
    while(i<n) {
        UChar32 cp;U8_NEXT((const uint8_t *)text,i,n,cp);
        if(cp<0) return false;
    }
    return true;
}
static bool exists(const char *path) {
    struct stat st;return stat(path,&st)==0;
}
/* Rust Path::file_name skips trailing slash and current-directory
 * components and returns None for parent-only/current-only/root paths. */
static void render_basename(const char *path,char name[NAME_MAX+1]) {
    size_t end=strlen(path);
    while(end) {
        while(end && path[end-1]=='/') --end;
        size_t start=end;
        while(start && path[start-1]!='/') --start;
        size_t n=end-start;
        if(n==1 && path[start]=='.') {end=start;continue;}
        if(!n || n>NAME_MAX || (n==2 && memcmp(path+start,"..",2)==0)) break;
        memcpy(name,path+start,n);name[n]=0;return;
    }
    memcpy(name,"renderD128",11);
}
/* Linux DRM class device symlinks are expected; individual sysfs vendor
 * and PCI device attributes are regular files. Do not follow substituted
 * attribute symlinks, FIFOs, or special files. Only 4096 bytes of sysfs
 * metadata may be read, never the render node itself. */
static bool read_attr(const char *path,char out[DRM_ATTR_MAX+1],size_t *length,
                      const atomic_bool *cancel) {
    *length=0;
    if(cancelled_now(cancel)) return false;
    /* O_PATH does not activate a device/FIFO. Inspect the held inode
     * first, then reopen that exact regular inode via the Linux fd link. */
    int handle=open(path,O_PATH|O_CLOEXEC|O_NOFOLLOW);
    if(handle<0) return false;
    struct stat st,opened;
    if(fstat(handle,&st)!=0 || !S_ISREG(st.st_mode) || cancelled_now(cancel)) {
        close(handle);return false;
    }
    char fd_path[64];
    (void)snprintf(fd_path,sizeof(fd_path),"/proc/self/fd/%d",handle);
    int fd=open(fd_path,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if(fd<0){close(handle);return false;}
    bool ok=fstat(fd,&opened)==0 && S_ISREG(opened.st_mode) &&
        opened.st_dev==st.st_dev && opened.st_ino==st.st_ino;
    close(handle);
    size_t n=0;
    while(ok && n<=DRM_ATTR_MAX && !cancelled_now(cancel)) {
        ssize_t got=read(fd,out+n,DRM_ATTR_MAX+1U-n);
        if(got<0 && errno==EINTR)continue;
        if(got<0) {ok=false;break;}
        if(!got)break;
        n+=(size_t)got;
        if(n>DRM_ATTR_MAX) {ok=false;break;}
    }
    close(fd);
    if(!ok || cancelled_now(cancel) || !valid_utf8(out,n)) return false;
    size_t offset=0,trimmed=0;
    if(!vr_management_trim_unicode_space(out,n,&offset,&trimmed)) return false;
    memmove(out,out+offset,trimmed);out[trimmed]=0;*length=trimmed;return true;
}
static char *join_path(const char *root,const char *name) {
    size_t a=strlen(root),b=strlen(name);
    if(a>SIZE_MAX-b-2U)return NULL;
    char *out=malloc(a+b+2U);
    if(out)(void)snprintf(out,a+b+2U,"%s/%s",root,name);
    return out;
}
static const char *last_component(const char *path) {
    const char *end=path?strrchr(path,'/'):NULL;
    return end && end[1]?end+1:NULL;
}
static bool put_optional(vr_json_document *doc,const char *key,const char *text,size_t bytes,vr_error *e) {
    return text?vr_json_object_set_string(doc,key,text,bytes,e):vr_json_object_set_null(doc,key,e);
}
static bool ascii_intel(const char *value,size_t bytes) {
    if(bytes!=6U)return false;
    return value[0]=='0' && (value[1]=='x'||value[1]=='X') && memcmp(value+2,"8086",4)==0;
}
static int fixed_error(char **response,int code,const char *json) {
    *response=strdup(json);return *response?code:500;
}
static bool gpu_device(const vr_json_document *doc,vr_json_value item,size_t index,void *arg) {
    (void)index;
    const char *text=NULL;size_t bytes=0;
    if(vr_json_value_is_string(doc,item,&text,&bytes)&&bytes>=3U&&!memcmp(text,"GPU",3U))
        *(bool*)arg=true;
    return true;
}
int vr_subtitle_intel_hardware_read(const atomic_bool *cancel,char **response,vr_error *e) {
    const char *render=getenv("SUBTITLE_INTEL_GPU_RENDER_DEVICE");
    if(!render || !*render || !valid_utf8(render,strlen(render)))render="/dev/dri/renderD128";
    *response=NULL;
    if(cancelled_now(cancel))return fixed_error(response,503,"{\"detail\":\"hardware probe cancelled\"}");
    char name[NAME_MAX+1];
    render_basename(render,name);
    char *base=join_path("/sys/class/drm",name),*sys=base?join_path(base,"device"):NULL;
    free(base);
    if(!sys)return fixed_error(response,500,"{\"detail\":\"internal server error\"}");
    bool found=exists(render)&&exists(sys);
    char *vendor_path=NULL,*device_path=NULL,*driver_path=NULL,*canonical=NULL,*driver_real=NULL,*missing=NULL;
    char vendor[DRM_ATTR_MAX+1],device[DRM_ATTR_MAX+1];size_t vendor_n=0,device_n=0;
    const char *pci_slot=NULL,*driver=NULL,*pci_id=NULL;
    bool intel=false,has_gpu=false,native_success=false;
    vr_json_document *native=NULL;vr_json_value devices=NULL;
    const char *detail=NULL,*runtime_error=NULL;
    if(found) {
        vendor_path=join_path(sys,"vendor");device_path=join_path(sys,"device");driver_path=join_path(sys,"driver");
        if(vendor_path && read_attr(vendor_path,vendor,&vendor_n,cancel))intel=ascii_intel(vendor,vendor_n);
        if(device_path && read_attr(device_path,device,&device_n,cancel))pci_id=device;
        if(!cancelled_now(cancel))canonical=realpath(sys,NULL);
        if(!cancelled_now(cancel) && driver_path)driver_real=realpath(driver_path,NULL);
        pci_slot=last_component(canonical);driver=last_component(driver_real);
        if(pci_slot && !valid_utf8(pci_slot,strlen(pci_slot)))pci_slot=NULL;
        /* Original driver path uses to_string_lossy; invalid UTF-8 names in
         * trusted kernel sysfs are not expected. Return null conservatively. */
        if(driver && !valid_utf8(driver,strlen(driver)))driver=NULL;
        detail=intel?"检测到 Intel DRM 渲染设备":"渲染设备不是 Intel PCI 设备";
        runtime_error="local inference runtime not configured";
        if(vr_asr_openvino_installed()||getenv("VIDEOROLL_C_INFERENCE")) {
            native_success=vr_local_inference_devices(cancel,&native,&devices,e);
            runtime_error=native_success?NULL:"OpenVINO runtime device query failed";
            if(native_success&&vr_json_value_is_array(native,devices))
                (void)vr_json_array_visit(native,devices,gpu_device,&has_gpu);
        }
    } else {
        static const char prefix[]="未找到渲染设备：";
        size_t n=strlen(render);
        if(n<=SIZE_MAX-sizeof(prefix)) {
            missing=malloc(n+sizeof(prefix));
            if(missing){memcpy(missing,prefix,sizeof(prefix)-1U);memcpy(missing+sizeof(prefix)-1U,render,n+1U);}
        }
        detail=missing; runtime_error="OpenVINO device query skipped because the render device is missing";
    }
    vr_json_document *doc=NULL;
    static const char initial[]="{\"openvino_devices\":[]}";
    bool ok=!cancelled_now(cancel) && detail && vr_json_parse(initial,sizeof(initial)-1U,65536U,&doc,e) &&
        vr_json_object_set_bool(doc,"checked",true,e) &&
        vr_json_object_set_bool(doc,"available",intel,e) &&
        vr_json_object_set_string(doc,"render_device",render,strlen(render),e) &&
        vr_json_object_set_null(doc,"model_name",e) &&
        put_optional(doc,"driver",driver,driver?strlen(driver):0U,e) &&
        put_optional(doc,"pci_slot",pci_slot,pci_slot?strlen(pci_slot):0U,e) &&
        put_optional(doc,"pci_id",pci_id,device_n,e) &&
        vr_json_object_set_string(doc,"detail",detail,strlen(detail),e) &&
        vr_json_object_set_bool(doc,"openvino_gpu_available",has_gpu,e) &&
        put_optional(doc,"openvino_error",runtime_error,runtime_error?strlen(runtime_error):0U,e);
    if(ok&&native_success)ok=vr_json_object_copy_value_last(doc,"openvino_devices",native,devices,e);
    size_t bytes=0;
    if(ok)ok=vr_json_write(doc,response,&bytes,e);
    vr_json_document_free(doc);vr_json_document_free(native);
    free(vendor_path);free(device_path);free(driver_path);free(canonical);free(driver_real);free(missing);free(sys);
    if(!ok || bytes>DEVICE_BODY_MAX){free(*response);return fixed_error(response,500,"{\"detail\":\"internal server error\"}");}
    return 200;
}