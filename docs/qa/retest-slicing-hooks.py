#!/usr/bin/env python3
"""Run the existing real-plugin test binaries without reconfiguring the app build."""

import argparse
from datetime import datetime
import hashlib
import json
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", default="Release", choices=["Release", "Debug", "RelWithDebInfo"])
    parser.add_argument("--output-dir", type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    stamp = datetime.now().astimezone().strftime("%Y%m%d-%H%M%S")
    output = args.output_dir or root / "build" / ("hook-retest-" + stamp)
    output.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env["CMAKE_PREFIX_PATH"] = str(root / "build/deps-prefix")
    host_packages = root / "build/plugin-test-packages"
    if not (host_packages / "numpy/__init__.py").is_file():
        raise RuntimeError("Missing host-test NumPy. Install tests/plugin_host/requirements.txt into build/plugin-test-packages first.")
    env["PYTHONPATH"] = str(host_packages)
    records = []
    binaries = {}
    for target, expected in [("plugin_host_tests", 2), ("slicing_pipeline_tests", 17)]:
        binary = root / "build/tests/plugin_host" / args.config / target
        if not binary.is_file():
            raise RuntimeError(f"Missing {binary}; build the {target} target first.")
        binaries[target] = {"path": str(binary), "sha256": hashlib.sha256(binary.read_bytes()).hexdigest()}
        listed = subprocess.run([str(binary), "--list-tests", "--verbosity", "quiet"], cwd=root,
                                env=env, capture_output=True, text=True, timeout=30)
        names = [line.strip() for line in listed.stdout.splitlines()
                 if line.strip() and not re.match(r"^\[\d{4}-\d{2}-\d{2} ", line)]
        if listed.returncode or len(names) != expected:
            raise RuntimeError(f"Unexpected discovery for {target}: {listed.returncode}, {names}")
        for name in names:
            index = len(records) + 1
            command = [str(binary), name]
            started = datetime.now().astimezone().isoformat(timespec="seconds")
            try:
                result = subprocess.run(command, cwd=root, env=env, capture_output=True, text=True, timeout=90)
                text = result.stdout + result.stderr
                passed = result.returncode == 0 and "All tests passed" in text and "No tests ran" not in text
                returncode = result.returncode
            except subprocess.TimeoutExpired:
                text, passed, returncode = "Timed out after 90 seconds.\n", False, None
            filename = f"case-{index:02d}.log"
            (output / filename).write_text(text, encoding="utf-8")
            records.append({"name": name, "target": target, "passed": passed,
                            "returncode": returncode, "started_at": started, "log": filename})
            print(f"{'PASS' if passed else 'FAIL'} {index:02d} {name}", flush=True)
    stage_source = root / "build/tests/plugin_host/artifacts" / args.config
    stages = [json.loads(line) for line in (stage_source / "events.jsonl").read_text().splitlines()]
    stage_ok = len(stages) == 13 and len({row["stage"] for row in stages}) == 13
    for name in ["events.jsonl", "processed.gcode"]:
        shutil.copy2(stage_source / name, output / name)
    summary = {"recorded_at": datetime.now().astimezone().isoformat(timespec="seconds"),
               "head": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=root).decode().strip(),
               "config": args.config, "binaries": binaries, "host_test_packages": str(host_packages),
               "passed": sum(row["passed"] for row in records),
               "total": len(records), "real_stages": len(stages), "stage_check_passed": stage_ok,
               "cases": records, "gui_acceptance": False}
    (output / "summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2) + "\n")
    print(f"Result: {summary['passed']}/{summary['total']}; real stages: {len(stages)}/13; output: {output}")
    return 0 if summary["passed"] == summary["total"] == 19 and stage_ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as error:
        print(f"ERROR: {error}", file=sys.stderr)
        sys.exit(1)
