#!/usr/bin/env python3
"""Read-only C Outbox ownership check for stopping the Rust consumer."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys


ROLE_FLAGS = {
    "outbox-worker": ("VIDEOROLL_V2_STANDALONE", "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY",
                      "VIDEOROLL_V2_C_OUTBOX_WORKER"),
    "publish-batch-finished-worker": ("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY",),
    "publish-cleanup-worker": ("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY", "VIDEOROLL_V2_C_PUBLISH_CLEANUP"),
}

NATIVE_BATCH = "rust.publish.batch_finished"
NATIVE_CLEANUP = "rust.publish.cleanup"
ACKNOWLEDGED = {("native_acknowledged", "native_completed"), ("legacy_acknowledged", "dispatched")}


def capability(role):
    missing = [flag for flag in ROLE_FLAGS.get(role, ()) if os.environ.get(flag) != "true"]
    return {"declared_role": role, "missing_flags": missing, "enabled": bool(role) and not missing}


def audit(binary):
    result = subprocess.run([str(binary.resolve(strict=True)), "outbox-audit", "--require-ready"],
                            capture_output=True, text=True, timeout=30)
    report = json.loads(result.stdout)
    ready, groups = report["delivery_ledger_ready"], report["groups"]
    if type(ready) is not bool or result.returncode != int(not ready) or not isinstance(groups, list):
        raise ValueError("unreliable delivery ledger report")
    return ready, groups


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path, help="full videoroll-c executable")
    parser.add_argument("--batch-finished", choices=("outbox-worker", "publish-batch-finished-worker"),
                        help="sole C owner in the handoff plan for rust.publish.batch_finished")
    parser.add_argument("--cleanup", choices=("publish-cleanup-worker",),
                        help="C owner in the handoff plan for rust.publish.cleanup")
    parser.add_argument("--capabilities-only", action="store_true",
                        help="check declared Outbox roles and flags without connecting to PostgreSQL")
    args = parser.parse_args()
    capabilities = {NATIVE_BATCH: capability(args.batch_finished), NATIVE_CLEANUP: capability(args.cleanup)}
    # These types can be generated after handoff; empty queues don't waive the plan.
    plan_ready = all(role["enabled"] for role in capabilities.values())
    if args.capabilities_only:
        print(json.dumps({"ready": plan_ready, "capabilities": capabilities}, indent=2))
        return 0 if plan_ready else 1
    blockers = []
    try:
        ledger_ready, groups = audit(args.binary)
        for group in groups:
            handler, status, disposition, count = (group[k] for k in ("handler", "status", "disposition", "count"))
            if not all(isinstance(v, str) and v for v in (handler, status, disposition)) or type(count) is not int or count <= 0:
                raise ValueError("invalid delivery ledger group")
            eligibility = group["eligibility"]
            if eligibility == "COMPLETED" and (disposition, status) in ACKNOWLEDGED:
                continue
            owner = capabilities.get(handler)
            if status == "native_pending" and eligibility in ("CONSUMABLE", "DEFERRED") and owner:
                if owner["enabled"]:
                    continue
                reason = "consumer_flags_disabled" if owner["declared_role"] else "no_declared_consumer"
            else:
                reason = "no_qualified_c_consumer_or_reconciliation_required"
            blockers.append({**group, "reason": reason})
    except (OSError, subprocess.TimeoutExpired, ValueError, KeyError, TypeError):
        # Do not relay libpq diagnostics or arbitrary command output (credentials/DSN).
        print(json.dumps({"ready": False, "error": "no reliable delivery ledger report"}))
        return 1

    ready = ledger_ready and plan_ready and not blockers
    print(json.dumps({"ready": ready, "delivery_ledger_ready": ledger_ready, "capabilities": capabilities,
                      "blockers": blockers, "note": "Outbox snapshot only; declared roles are not proof of liveness, "
                      "producer coverage, exclusive ownership or successful delivery"}, indent=2))
    return 0 if ready else 1


if __name__ == "__main__":
    sys.exit(main())
