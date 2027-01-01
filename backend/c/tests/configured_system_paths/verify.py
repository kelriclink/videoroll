#!/usr/bin/env python3
"""Offline configuration overrides; never invoke host systemctl/GPU/inference."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


def main():
    process, embedding = map(Path, sys.argv[1:])
    env = dict(os.environ)
    keys = ("SYSTEMCTL_PATH", "NVIDIA_SMI_PATH", "EMBEDDING_MODEL_ROOT",
            "INDEX_ECHO_2B_MODEL_DIR", "INDEX_ECHO_9B_MODEL_DIR", "INDEX_ECHO_SERVICE_UNIT",
            "SUBTITLE_RAG_EMBEDDING_MODEL_DIR", "VR_TEST_CANCEL")
    for key in keys:
        env.pop(key, None)

    def run(exe, *args, **overrides):
        subprocess.run([str(exe), *args], env=env | overrides, check=True, timeout=10)

    run(process, "defaults", "true")
    run(process, "defaults", "true", **{key: "" for key in keys[:6]})
    run(process, "configured", "true", INDEX_ECHO_2B_MODEL_DIR="/fixture/two-b",
        INDEX_ECHO_9B_MODEL_DIR="/fixture/nine-b", INDEX_ECHO_SERVICE_UNIT="fixture-echo.service")

    # Model tests do not need trusted binary ownership or a GPU/runtime.
    with tempfile.TemporaryDirectory(prefix="vr-model-root-") as temp:
        root = Path(temp)
        models = root / "configured-models"
        alternate = root / "subtitle-override"
        outside = root / "outside"
        for directory in (models, alternate, outside):
            model = directory / "synthetic-model"
            model.mkdir(parents=True)
            for name in ("tokenizer.json", "openvino_model.xml", "openvino_model.bin"):
                (model / name).write_text("synthetic fixture\n")
        common = {"EMBEDDING_MODEL_ROOT": str(models),
                  "VR_TEST_EXPECTED_MODEL_PATH": str(models / "synthetic-model")}
        run(embedding, "configured", "true", **common)
        run(embedding, str(models), "true", **common)
        run(embedding, str(outside), "false", **common)
        run(embedding, "configured", "false", **(common | {"EMBEDDING_MODEL_ROOT": str(root / "absent")}))
        run(embedding, "configured", "false", **(common | {"EMBEDDING_MODEL_ROOT": "/"}))
        run(embedding, "configured", "true", **(common | {
            "SUBTITLE_RAG_EMBEDDING_MODEL_DIR": str(alternate),
            "VR_TEST_EXPECTED_MODEL_PATH": str(alternate / "synthetic-model")}))
        run(embedding, "configured", "true",
            SUBTITLE_RAG_EMBEDDING_MODEL_DIR=str(alternate),
            VR_TEST_EXPECTED_MODEL_PATH=str(alternate / "synthetic-model"))

    # Production deliberately requires root-owned binaries under trusted,
    # non-world-writable ancestors. Do not weaken it for unprivileged tests.
    if os.geteuid() != 0:
        print("PASS defaults/empty defaults and 7 model-root cases; binary execution skipped (requires root)")
        return
    with tempfile.TemporaryDirectory(prefix="vr-configured-paths-", dir=Path.home()) as temp:
        root = Path(temp)
        exports = {}
        for size in ("2b", "9b"):
            model = root / ("export model " + size)
            model.mkdir()
            for name in ("modeling_dubbing.py", "config.json"):
                (model / name).write_text("synthetic fixture\n")
            for name in ("stlm_llm", "stlm_ckpt", "cosyvoice3"):
                (model / name).mkdir()
            exports["INDEX_ECHO_" + size.upper() + "_MODEL_DIR"] = str(model)
        run(process, "export-2b", "true", **exports)
        run(process, "export-9b", "false", **exports)
        (Path(exports["INDEX_ECHO_9B_MODEL_DIR"]) / "SHA256SUMS.txt").write_text("synthetic checksum\n")
        run(process, "export-9b", "true", **exports)
        run(process, "export-invalid", "false", **exports)
        for size in ("2b", "9b"):
            key = "INDEX_ECHO_" + size.upper() + "_MODEL_DIR"
            model = Path(exports[key])
            run(process, "export-" + size, "false", **(exports | {key: str(root / "missing-model")}))
            model.chmod(0o722)
            run(process, "export-" + size, "false", **exports)
            model.chmod(0o755)
            alias = root / (size + "-symlink")
            alias.symlink_to(model)
            run(process, "export-" + size, "false", **(exports | {key: str(alias)}))
        log = root / "invocations"
        systemctl = root / "systemctl fixture"
        smi = root / "nvidia-smi fixture"
        for path, output in ((systemctl, ""), (smi, "printf '32768\\n'\n")):
            path.write_text("#!/bin/sh\n" + output +
                            "printf '%s\\n' \"$*\" >> " + shlex.quote(str(log)) + "\n")
            path.chmod(0o700)
        common = {"SYSTEMCTL_PATH": str(systemctl), "NVIDIA_SMI_PATH": str(smi)}
        run(process, "start", "true", **common)
        run(process, "stop", "true", **common)
        run(process, "gpu", "true", **common)
        unit = "fixture-index-echo.service"
        run(process, "start", "true", **(common | {"INDEX_ECHO_SERVICE_UNIT": unit}))
        run(process, "stop", "true", **(common | {"INDEX_ECHO_SERVICE_UNIT": unit}))
        expected = ["--no-ask-password --no-block start videoroll-index-echo.service",
                    "--no-ask-password stop videoroll-index-echo.service",
                    "--query-gpu=memory.free --format=csv,noheader,nounits",
                    "--no-ask-password --no-block start " + unit,
                    "--no-ask-password stop " + unit]
        assert log.read_text().splitlines() == expected
        for action in ("start", "stop", "gpu"):
            run(process, action, "false", **(common | {"VR_TEST_CANCEL": "1"}))
        for key, path, action in (("SYSTEMCTL_PATH", systemctl, "start"),
                                  ("NVIDIA_SMI_PATH", smi, "gpu")):
            run(process, action, "false", **(common | {key: str(root / "missing")}))
            path.chmod(0o722)
            run(process, action, "false", **common)
            path.chmod(0o700)
            alias = root / (path.name + "-symlink")
            alias.symlink_to(path)
            run(process, action, "false", **(common | {key: str(alias)}))
        assert log.read_text().splitlines() == expected
    print("PASS defaults/empty defaults and loaded Index-Echo fields, 7 embedding-root cases, "
          "10 Index-Echo export cases, 5 configured binary/unit executions, "
          "3 cancellations and 6 unsafe/missing-binary rejections")


if __name__ == "__main__":
    main()
