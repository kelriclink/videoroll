"""Run the local SAU pair with only the environment needed by each role."""
import os
import sys

base = os.getenv("SAU_LAUNCH_DIR") or "/opt/videoroll/runtime/sau-check"
runtime = os.getenv("SAU_RUNTIME_DIR") or base
if not os.path.isabs(base) or not os.path.isabs(runtime):
    raise SystemExit("SAU_LAUNCH_DIR and SAU_RUNTIME_DIR must be absolute")
env = {k: os.environ[k] for k in ("DATABASE_URL", "INTERNAL_API_SECRET", "PATH", "HOME")}
for key in ("SAU_RUNTIME_DIR", "SAU_EXECUTABLE", "SAU_COOKIES_DIR", "SYSTEMCTL_PATH",
            "NVIDIA_SMI_PATH", "EMBEDDING_MODEL_ROOT"):
    if os.getenv(key):
        env[key] = os.environ[key]
env["DATABASE_URL"] = env["DATABASE_URL"].replace("postgresql+psycopg://", "postgresql://", 1)
if sys.argv[1:] == ["api"]:
    env.update(VIDEOROLL_V2_SAU_BIND=os.getenv("VIDEOROLL_V2_SAU_BIND") or "127.0.0.1:18087", VIDEOROLL_C_SAU_LOGIN_CANCEL="true",
               VIDEOROLL_C_SAU_EXTERNAL_CHECKER="true")
    args = [os.getenv("SAU_API_PATH") or base + "/videoroll-c", "service", "social-publisher"]
elif sys.argv[1:] == ["checker"]:
    env.update(VIDEOROLL_V2_SAU_BIND=os.getenv("VIDEOROLL_V2_SAU_CHECKER_BIND") or "127.0.0.1:18088", VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK="true",
               SAU_EXECUTABLE=os.getenv("SAU_EXECUTABLE") or "/opt/videoroll/venvs/social/bin/sau", SAU_RUNTIME_DIR=runtime,
               SAU_COOKIES_DIR=os.getenv("SAU_COOKIES_DIR") or runtime + "/cookies",
               PYTHONPATH=os.getenv("SAU_PYTHONPATH") or runtime, SAU_HEADLESS=os.getenv("SAU_HEADLESS") or "true")
    args = [os.getenv("SAU_CHECKER_PATH") or base + "/videoroll-sau"]
else:
    raise SystemExit("expected api or checker")
if not os.path.isabs(args[0]):
    raise SystemExit("SAU_API_PATH and SAU_CHECKER_PATH must be absolute")
os.execve(args[0], args, env)
