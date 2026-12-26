"""Run the local SAU pair with only the environment needed by each role."""
import os
import sys

base = "/opt/videoroll/runtime/sau-check"
env = {k: os.environ[k] for k in ("DATABASE_URL", "INTERNAL_API_SECRET", "PATH", "HOME")}
env["DATABASE_URL"] = env["DATABASE_URL"].replace("postgresql+psycopg://", "postgresql://", 1)
if sys.argv[1:] == ["api"]:
    env.update(VIDEOROLL_V2_SAU_BIND="127.0.0.1:18087", VIDEOROLL_C_SAU_LOGIN_CANCEL="true",
               VIDEOROLL_C_SAU_EXTERNAL_CHECKER="true")
    args = [base + "/videoroll-c", "service", "social-publisher"]
elif sys.argv[1:] == ["checker"]:
    env.update(VIDEOROLL_V2_SAU_BIND="127.0.0.1:18088", VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK="true",
               SAU_EXECUTABLE="/opt/videoroll/venvs/social/bin/sau", SAU_RUNTIME_DIR=base,
               SAU_COOKIES_DIR=base + "/cookies", PYTHONPATH=base, SAU_HEADLESS="true")
    args = [base + "/videoroll-sau"]
else:
    raise SystemExit("expected api or checker")
os.execve(args[0], args, env)
