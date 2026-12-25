#include "system_resource_local_collect_core.h"
typedef struct {const vr_resource_kernel_fd *proc,*cgroup2,*cpu,*memory;} kernel_context;
static vr_local_open_field kernel_open(void *arg,vr_local_field field){
    const kernel_context *ctx=arg;
    const vr_resource_kernel_fd *root=NULL;
    const char *name=NULL;
    switch(field){
    case VR_LOCAL_CPU_STAT:root=ctx->proc;name="stat";break;
    case VR_LOCAL_MEMINFO:root=ctx->proc;name="meminfo";break;
    case VR_LOCAL_LOADAVG:root=ctx->proc;name="loadavg";break;
    case VR_LOCAL_MEM_V2_MAX:root=ctx->cgroup2;name="memory.max";break;
    case VR_LOCAL_MEM_V2_CURRENT:root=ctx->cgroup2;name="memory.current";break;
    case VR_LOCAL_CPU_V2_MAX:root=ctx->cgroup2;name="cpu.max";break;
    case VR_LOCAL_MEM_V1_MAX:root=ctx->memory;name="memory.limit_in_bytes";break;
    case VR_LOCAL_MEM_V1_CURRENT:root=ctx->memory;name="memory.usage_in_bytes";break;
    case VR_LOCAL_CPU_V1_QUOTA:root=ctx->cpu;name="cpu.cfs_quota_us";break;
    case VR_LOCAL_CPU_V1_PERIOD:root=ctx->cpu;name="cpu.cfs_period_us";break;
    default:break;
    }
    vr_resource_kernel_fd *child=root?vr_resource_kernel_child(root,name,VR_RESOURCE_KERNEL_REGULAR):NULL;
    return (vr_local_open_field){.fd=vr_resource_kernel_borrow(child),.owner=child};
}
static void kernel_close(void *arg,vr_local_open_field field){
    (void)arg;vr_resource_kernel_close(field.owner);
}
vr_resource_local_collect_result vr_resource_local_collect_kernel(const vr_resource_kernel_fd *proc,
    const vr_resource_kernel_fd *cgroup2,uint64_t cores,int64_t deadline,
    const atomic_bool *cancelled,vr_resource_local_snapshot *out){
    if(!out)return VR_LOCAL_COLLECT_FAILED;
    *out=(vr_resource_local_snapshot){0};
    if(!vr_resource_kernel_is_proc_root(proc)||
        (cgroup2&&!vr_resource_kernel_is_cgroup2_root(cgroup2)))return VR_LOCAL_COLLECT_FAILED;
    kernel_context c={.proc=proc,.cgroup2=cgroup2};
    return vr_resource_local_collect_core(kernel_open,kernel_close,&c,false,cores,deadline,cancelled,out);
}
vr_resource_local_collect_result vr_resource_local_collect_kernel_v1(const vr_resource_kernel_fd *proc,const vr_resource_kernel_fd *cgroup2,
    const vr_resource_kernel_fd *cpu,const vr_resource_kernel_fd *memory,uint64_t cores,int64_t deadline,const atomic_bool *cancelled,vr_resource_local_snapshot *out){
    if(!out)return VR_LOCAL_COLLECT_FAILED;*out=(vr_resource_local_snapshot){0};
    if(!vr_resource_kernel_is_proc_root(proc)||(cgroup2&&!vr_resource_kernel_is_cgroup2_root(cgroup2))||
       (cpu&&!vr_resource_kernel_is_cgroup1_root(cpu,proc,VR_RESOURCE_CGROUP_V1_CPU))||
       (memory&&!vr_resource_kernel_is_cgroup1_root(memory,proc,VR_RESOURCE_CGROUP_V1_MEMORY)))return VR_LOCAL_COLLECT_FAILED;
    kernel_context c={.proc=proc,.cgroup2=cgroup2,.cpu=cpu,.memory=memory};
    return vr_resource_local_collect_core(kernel_open,kernel_close,&c,true,cores,deadline,cancelled,out);
}
