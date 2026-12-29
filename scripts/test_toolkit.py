#!/usr/bin/env python3
"""Exercise the follow-on Splitter toolkit in real source and compiled 4D hosts."""

import argparse
import json
import pathlib
import shutil
import tempfile

from check_host import ROOT, payload, run_host
from binary import architecture, host_version


def verify(result, compiled):
    observed = payload(result, "SPLITTER_TOOLKIT=")
    if observed["failures"]:
        raise RuntimeError(f"Toolkit host assertions failed: {observed}\n{result}")
    if observed["passed"] < 20:
        raise RuntimeError(f"Incomplete toolkit corpus: {observed}")
    return observed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tool4d", type=pathlib.Path, required=True)
    parser.add_argument("--plugin", type=pathlib.Path, required=True)
    parser.add_argument("--report", type=pathlib.Path, default=ROOT / "build/toolkit-host-report.json")
    args = parser.parse_args()
    host = args.tool4d.resolve(strict=True)
    plugin = args.plugin.resolve(strict=True)
    version = host_version(host)
    host_architecture = architecture(host)
    target = "arm64_macOS_lib" if host_architecture == "arm64" else "x86_64_generic"
    args.report.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="toolkit-", dir=args.report.parent) as temp:
        fixture = pathlib.Path(temp).resolve() / "host"
        shutil.copytree(ROOT / "tests/toolkit/Project", fixture / "Project")
        shutil.copytree(plugin, fixture / "Plugins" / plugin.name)
        compile_template = (ROOT / "tests/toolkit/probe_compile.4dm.in").read_text(encoding="utf-8")
        (fixture / "Project/Sources/Methods/probe_compile.4dm").write_text(
            compile_template.replace("@TARGET@", target), encoding="utf-8"
        )
        project = fixture / "Project/SplitterToolkitTests.4DProject"
        compilation = payload(run_host(host, project, "probe_compile"), "SPLITTER_COMPILE=")
        if compilation["success"] is not True:
            raise RuntimeError(f"Toolkit host compilation failed: {compilation}")
        source_result = run_host(host, project, "test_toolkit")
        source = verify(source_result, False)
        compiled_result = run_host(host, project, "test_toolkit", compiled=True)
        compiled = verify(compiled_result, True)
        report = {
            "status": "passed",
            "host": version,
            "platform": "macos-arm64",
            "target": target,
            "source_sha256": {},
            "source": source,
            "compiled": compiled,
            "source_execution": source_result,
            "compiled_execution": compiled_result,
            "compilation": compilation,
        }
        args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"Toolkit source and compiled host assertions passed: {source['passed']} cases")
        print(f"Evidence: {args.report}")


if __name__ == "__main__":
    main()
