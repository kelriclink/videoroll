"""Private mount namespace DRM fixture; no actual GPU or inference.

Run as root in a disposable mount namespace:
unshare -m --propagation private python3 backend/c/tests/subtitle_intel_hardware_differential.py
"""
import os
import pathlib
import subprocess
import tempfile
import time
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read

P="/subtitle/hardware/intel"
original_env=fixture.env_for
mode={}
def env_for(root,db):return dict(original_env(root,db),**mode)
fixture.env_for=env_for

def main():
    # Refuse running with the host's mount namespace, even as root.
    assert os.readlink("/proc/self/ns/mnt")!=os.readlink("/proc/1/ns/mnt"),"private mount namespace required"
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-intel-probe-") as tmp:
            root=pathlib.Path(tmp)
            fake=root/"drm";fake.mkdir()
            physical=root/"pci";physical.mkdir()
            slot=physical/"0000:03:00.0";slot.mkdir()
            driver=root/"drivers"/"i915";driver.mkdir(parents=True)
            node=root/"renderD128";node.touch()
            (fake/"renderD128").mkdir()
            (fake/"renderD128"/"device").symlink_to(slot,target_is_directory=True)
            (slot/"driver").symlink_to(driver,target_is_directory=True)
            (slot/"vendor").write_text("  0X8086\n")
            (slot/"device").write_text("\u30000x56a5\n")
            subprocess.run(["mount","--bind",str(fake),"/sys/class/drm"],check=True)
            try:
                assert (pathlib.Path("/sys/class/drm/renderD128/device/vendor")).read_text()=="  0X8086\n"
                def start_group(name,env):
                    mode.clear();mode.update(env)
                    group=[]
                    for binary,lang in ((fixture.RUST,"rust"),(fixture.C,"c")):
                        for role in ("api","service"):
                            home=root/(name+"-"+lang+"-"+role);home.mkdir()
                            item=fixture.start(binary,home,db) if role=="api" else read.service(binary,home,db)
                            instances.append(item);group.append((item,home))
                    return group
                def call(group,i,auth=True):
                    prefix,h=("/api/v1",read.API) if i%2==0 else ("",read.HEADER)
                    return read.call(group[i][0][2],prefix+P,h if auth else {})
                def pair(group):
                    for i,j in ((0,2),(1,3)):
                        a,b=call(group,i),call(group,j)
                        assert a==b,(i,a,b)
                    return a
                def close(group):
                    for item,_ in reversed(group):
                        fixture.stop(item);instances.remove(item)
                absent=start_group("missing",{"SUBTITLE_INTEL_GPU_RENDER_DEVICE":str(root/"absent"),"VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE":str(root/"never-launch")})
                status,body=pair(absent);assert status==200 and body["available"] is False
                assert body["openvino_error"]=="native Rust does not load the Python OpenVINO runtime"
                for i in range(4):assert call(absent,i,False)[0]==401
                close(absent)
                present=start_group("present",{"SUBTITLE_INTEL_GPU_RENDER_DEVICE":str(node)})
                status,body=pair(present)
                assert status==200 and body=={"checked":True,"available":True,"render_device":str(node),
                    "model_name":None,"driver":"i915","pci_slot":"0000:03:00.0","pci_id":"0x56a5",
                    "detail":"检测到 Intel DRM 渲染设备","openvino_devices":[],"openvino_gpu_available":False,
                    "openvino_error":"local inference runtime not configured"},body
                (slot/"vendor").write_text("0x1002\n")
                status,body=pair(present);assert status==200 and body["available"] is False and body["detail"]=="渲染设备不是 Intel PCI 设备"
                (slot/"vendor").write_bytes(b"\xff\xfe")
                status,body=pair(present);assert not body["available"]
                (slot/"device").unlink();(slot/"driver").unlink()
                status,body=pair(present);assert body["driver"] is None and body["pci_id"] is None
                (slot/"vendor").write_text("0x8086")
                (slot/"device").write_text("")
                status,body=pair(present);assert body["pci_id"]==""
                # Removing node makes the native error branch independent of sysfs.
                node.unlink()
                status,body=pair(present);assert not body["available"] and body["pci_slot"] is None
                node.touch()
                # C intentionally refuses substituted attribute symlinks,
                # oversized files and FIFOs. No read of unrelated data or
                # waiting for an external writer. Only private fake sysfs.
                (slot/"device").unlink()
                unrelated=root/"unrelated";unrelated.write_text("fixture-private-value")
                (slot/"device").symlink_to(unrelated)
                for i in (2,3):
                    status,body=call(present,i);assert status==200 and body["pci_id"] is None
                (slot/"device").unlink()
                (slot/"device").write_text("x"*4097)
                for i in (2,3):
                    status,body=call(present,i);assert status==200 and body["pci_id"] is None
                (slot/"device").unlink();os.mkfifo(slot/"device")
                for i in (2,3):
                    start=time.monotonic()
                    status,body=call(present,i);assert status==200 and body["pci_id"] is None
                    assert time.monotonic()-start<1
                    assert read.call(present[i][0][2],"/health",{})[0]==200
                (slot/"device").unlink()
                close(present)
                # Fixed fake native executable, launched only by Rust reference.
                # It cannot use GPU, call external network, or start inference.
                mock=root/"native-device-mock"
                mock.write_text('''#!/usr/bin/python3
import os,sys,json,struct,pathlib
assert sys.argv[1:]==["--serve"]
assert os.environ["HF_HUB_OFFLINE"]=="1"
n=struct.unpack(">I",sys.stdin.buffer.read(4))[0]
assert n==18 and json.loads(sys.stdin.buffer.read(n))=={"kind":"devices"}
(pathlib.Path(os.environ["HOME"])/"mock-called").write_text("device-only")
out=json.dumps({"ok":True,"result":{"devices":["CPU","GPU.0"]}}).encode()
sys.stdout.buffer.write(struct.pack(">I",len(out))+out);sys.stdout.buffer.flush()
''')
                mock.chmod(0o700)
                configured=start_group("configured",{"SUBTITLE_INTEL_GPU_RENDER_DEVICE":str(node),"VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE":str(mock)})
                for i in (0,1):
                    status,body=call(configured,i)
                    assert status==200 and body["openvino_devices"]==["CPU","GPU.0"] and body["openvino_gpu_available"] is True,(status,body)
                    assert (configured[i][1]/"mock-called").read_text()=="device-only"
                for i in (2,3):
                    assert call(configured,i)==(501,{"detail":"native OpenVINO device query not migrated"})
                    assert not (configured[i][1]/"mock-called").exists()
                    assert call(configured,i,False)[0]==401
                    assert read.call(configured[i][0][2],"/health",{})[0]==200
                close(configured)
                print("PASS private synthetic DRM missing/present/non-Intel/invalid attributes and auth exact; configured child Rust-only mock, C explicit partial refusal/no spawn",flush=True)
            finally:subprocess.run(["umount","/sys/class/drm"],check=True)
    finally:
        for instance in reversed(instances):fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
