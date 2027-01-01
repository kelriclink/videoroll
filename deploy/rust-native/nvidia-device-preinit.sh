#!/bin/sh
# Root-owned, bounded repair. Never unload/reset the driver or replace an
# existing device node. Display modesetting is not a CUDA prerequisite.
set -eu
python=${VIDEOROLL_GPU_PROBE_PYTHON:-/DATA/youdub-runtime/venv/bin/python}
account=${VIDEOROLL_GPU_PROBE_USER:-videoroll}
state=${GPU_READINESS_PATH:-/run/videoroll-gpu-readiness.json}
modprobe=${MODPROBE_PATH:-/usr/sbin/modprobe}
nvidia_modprobe=${NVIDIA_MODPROBE_PATH:-/usr/bin/nvidia-modprobe}
nvidia_smi=${NVIDIA_SMI_PATH:-/usr/bin/nvidia-smi}
timeout=${TIMEOUT_PATH:-/usr/bin/timeout}
runuser=${RUNUSER_PATH:-/usr/sbin/runuser}
case "$state" in /*) ;; *) echo 'GPU_READINESS_PATH must be absolute' >&2; exit 2;; esac
publish() {
    temp=$(mktemp "${state}.XXXXXX")
    printf '{"ready":%s,"reason":"%s","sampled_at_unix":%s}\n' "$1" "$2" "$(date +%s)" > "$temp"
    chmod 0644 "$temp"
    mv -f "$temp" "$state"
}
nodes_ready() {
    [ -c /dev/nvidia0 ] && [ -c /dev/nvidiactl ] &&
    [ -c /dev/nvidia-uvm ] && [ -c /dev/nvidia-uvm-tools ]
}
create_missing() {
    # NVIDIA's own helper is preferred. Fallback uses the *live* registered
    # character-device major, never a hard-coded UVM major or an existing node.
    if [ ! -e "$1" ] && [ ! -L "$1" ] && [ -n "$2" ]; then
        mknod -m 0666 "$1" c "$2" "$3" || :
    fi
}
repair_nodes() {
    "$modprobe" nvidia || :
    "$modprobe" nvidia_uvm || :
    "$nvidia_modprobe" -c 0 || :
    "$nvidia_modprobe" -u || :
    core=$(awk '$2=="nvidia-frontend" || $2=="nvidia" {print $1; exit}' /proc/devices)
    uvm=$(awk '$2=="nvidia-uvm" {print $1; exit}' /proc/devices)
    # Only create GPU 0 when the loaded NVIDIA driver reports minor 0.
    if grep -qsE '^Device Minor:[[:space:]]*0$' /proc/driver/nvidia/gpus/*/information; then
        create_missing /dev/nvidia0 "$core" 0
    fi
    create_missing /dev/nvidiactl "$core" 255
    create_missing /dev/nvidia-uvm "$uvm" 0
    create_missing /dev/nvidia-uvm-tools "$uvm" 1
}
reason=device_nodes_missing
for attempt in $(seq 1 5); do
    nodes_ready || repair_nodes
    if nodes_ready; then
        reason=nvml_unavailable
        if "$timeout" 5 "$nvidia_smi" --query-gpu=memory.total,memory.free --format=csv,noheader,nounits >/dev/null 2>&1; then
            # Don't allocate a new CUDA context while another compute process
            # owns the GPU. Retain the last real probe, not a fabricated ready.
            if apps=$("$timeout" 5 "$nvidia_smi" --query-compute-apps=pid --format=csv,noheader,nounits 2>/dev/null); then
                if [ -n "$apps" ]; then
                    echo "CUDA probe deferred: GPU compute process active"
                    exit 0
                fi
            fi
            reason=probe_runtime_missing
            if [ -x "$python" ] && id "$account" >/dev/null 2>&1; then
                reason=cuda_compute_failed
                if "$timeout" 15 "$runuser" -u "$account" -- "$python" -c 'import torch; assert torch.version.cuda and torch.cuda.is_available(); x=torch.ones(1,device="cuda"); assert (x+1).item()==2; torch.cuda.synchronize()'; then
                    publish true cuda_compute_ok
                    echo "NVIDIA CUDA compute ready (attempt $attempt)"
                    exit 0
                fi
            fi
        fi
    fi
    publish false "$reason"
    sleep 2
done
echo "NVIDIA CUDA not ready after bounded retries: $reason" >&2
exit 1
