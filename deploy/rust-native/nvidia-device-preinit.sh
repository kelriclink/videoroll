#!/bin/sh
# Retry device creation after driver/udev startup; never reset a running GPU.
set -eu
for attempt in $(seq 1 30); do
    /usr/sbin/modprobe nvidia_uvm || :
    /usr/bin/nvidia-modprobe -c 0 || :
    /usr/bin/nvidia-modprobe -m || :
    /usr/bin/nvidia-modprobe -u || :
    if [ -c /dev/nvidia0 ] && [ -c /dev/nvidiactl ] &&
       [ -c /dev/nvidia-modeset ] && [ -c /dev/nvidia-uvm ] &&
       /usr/bin/timeout 5 /usr/bin/nvidia-smi --query-gpu=memory.total,memory.free --format=csv,noheader,nounits >/dev/null 2>&1; then
        echo "NVIDIA devices and NVML ready (attempt $attempt)"
        exit 0
    fi
    sleep 2
done
echo "NVIDIA devices not ready after bounded retries" >&2
exit 1
