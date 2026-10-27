#!/usr/bin/env python3
"""Measure the core size increment and idle memory (NFR-LIGHT-004, NFR-LIGHT-005).

NFR-LIGHT-004 asks for the increment of the Embedded Core in a final binary (Release,
without symbols, C++ runtime or optional modules). The script defines it as

    increment = stripped size of engine_probe - stripped size of baseline_probe

where engine_probe links only fe_core (static library) and creates an Engine, and
baseline_probe is the same program without FlowEngine: both use the same C++ runtime
features and the same linker dead-strip option, so what is left is what the linker took
from fe_core and what the engine instantiation needs.

NFR-LIGHT-005 asks for the idle resident memory of a Core with no running graph. The script
holds engine_probe (one Engine, no graph) and, when the build has it, flowengine-service
(no engine data, no client) idle, and reads the resident set size from `ps` after a settling
time. The process floor (baseline_probe) is reported next to them.

The build directory must be configured and built as Release with the targets fe_core and,
for the service figure, fe_service_bin:

    cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DFE_BUILD_TESTS=OFF
    cmake --build build-rel --target fe_core fe_service_bin
    python3 tools/perf/measure_footprint.py --build-dir build-rel --label "my machine" \\
        --report footprint.json

POSIX only (macOS, Linux; needs `strip` and `ps`). Requires only the Python 3 standard
library. The numbers are as reproducible as the machine: record --label.
"""

import argparse
import json
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
PROBES = ROOT / "tools" / "perf" / "footprint"
MIB = 1024 * 1024


def cache_value(build_dir, key):
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        sys.exit(f"error: {cache} not found; configure the build first")
    match = re.search(rf"^{key}:\w+=(.*)$", cache.read_text(), flags=re.M)
    return match.group(1) if match else ""


def run(cmd, **kwargs):
    done = subprocess.run(cmd, capture_output=True, text=True, **kwargs)
    if done.returncode != 0:
        sys.exit(f"error: {' '.join(cmd[:3])} ... failed:\n{done.stdout}{done.stderr}")
    return done.stdout


def machine_details():
    details = {"system": platform.system(), "release": platform.release(),
               "machine": platform.machine(), "logicalCpus": os.cpu_count()}
    try:
        if platform.system() == "Darwin":
            details["cpu"] = run(["sysctl", "-n", "machdep.cpu.brand_string"]).strip()
            details["memoryBytes"] = int(run(["sysctl", "-n", "hw.memsize"]).strip())
        else:
            for line in pathlib.Path("/proc/cpuinfo").read_text().splitlines():
                if line.startswith("model name"):
                    details["cpu"] = line.split(":", 1)[1].strip()
                    break
            for line in pathlib.Path("/proc/meminfo").read_text().splitlines():
                if line.startswith("MemTotal"):
                    details["memoryBytes"] = int(line.split()[1]) * 1024
                    break
    except (OSError, subprocess.CalledProcessError, ValueError):
        pass
    return details


def build_probe(compiler, name, library, tmp, include_dir, dead_strip):
    exe = tmp / name
    cmd = [compiler, "-std=c++17", "-O2", "-DNDEBUG", str(PROBES / f"{name}.cpp"),
           "-o", str(exe), dead_strip, "-pthread"]
    if library:
        cmd[3:3] = ["-I", str(include_dir)]
        cmd += [str(library)]
    run(cmd)
    unstripped = exe.stat().st_size
    run(["strip", str(exe)])
    return exe, unstripped, exe.stat().st_size


def rss_kib(pid):
    return int(run(["ps", "-o", "rss=", "-p", str(pid)]).strip())


def idle_rss(cmd, settle, wait_ready):
    """Start `cmd`, wait for it to settle, return the resident set size in KiB."""
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    try:
        if wait_ready:
            if "ready" not in (proc.stdout.readline() or ""):
                sys.exit(f"error: {cmd[0]} did not report ready")
        time.sleep(settle)
        if proc.poll() is not None:
            sys.exit(f"error: {cmd[0]} exited early with code {proc.returncode}")
        return rss_kib(proc.pid)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--build-dir", type=pathlib.Path, required=True)
    parser.add_argument("--label", default="", help="hardware description for the report")
    parser.add_argument("--report", type=pathlib.Path, help="write the report as JSON")
    parser.add_argument("--settle", type=float, default=3.0, help="seconds idle before sampling")
    parser.add_argument("--samples", type=int, default=3, help="idle RSS runs; the median counts")
    args = parser.parse_args(argv)

    build_dir = args.build_dir.resolve()
    build_type = cache_value(build_dir, "CMAKE_BUILD_TYPE")
    compiler = cache_value(build_dir, "CMAKE_CXX_COMPILER") or "c++"
    if build_type not in ("Release", "MinSizeRel"):
        print(f"warning: build type is '{build_type or '(none)'}', not Release: sizes are not "
              "NFR-LIGHT-004 figures", file=sys.stderr)
    library = next(iter(build_dir.glob("libfe_core.a")), None)
    if library is None:
        sys.exit(f"error: libfe_core.a not found in {build_dir}; build the fe_core target")
    dead_strip = "-Wl,-dead_strip" if platform.system() == "Darwin" else "-Wl,--gc-sections"
    include_dir = ROOT / "include"

    report = {"label": args.label, "machine": machine_details(), "buildType": build_type,
              "compiler": run([compiler, "--version"]).splitlines()[0],
              "coreStaticLibraryBytes": library.stat().st_size}
    with tempfile.TemporaryDirectory() as tmp_name:
        tmp = pathlib.Path(tmp_name)
        base, base_full, base_stripped = build_probe(compiler, "baseline_probe", None, tmp,
                                                     include_dir, dead_strip)
        eng, eng_full, eng_stripped = build_probe(compiler, "engine_probe", library, tmp,
                                                  include_dir, dead_strip)
        report["size"] = {
            "baselineStrippedBytes": base_stripped,
            "engineStrippedBytes": eng_stripped,
            "coreIncrementBytes": eng_stripped - base_stripped,
            "coreIncrementUnstrippedBytes": eng_full - base_full,
            "targetBytes": 8 * MIB,
        }
        hold = str(int(args.settle) + 30)

        def median(cmd):
            values = sorted(idle_rss(cmd, args.settle, True) for _ in range(args.samples))
            return values[len(values) // 2] * 1024

        report["idleRss"] = {"baselineProcessBytes": median([str(base), hold]),
                             "engineNoGraphBytes": median([str(eng), hold]),
                             "targetBytes": 32 * MIB}
        service = build_dir / "tools" / "service" / "flowengine-service"
        if service.is_file():
            data_dir = tmp / "service-data"
            cmd = [str(service), "--port", "0", "--data-dir", str(data_dir)]
            values = sorted(idle_rss(cmd, args.settle, False) for _ in range(args.samples))
            stripped = tmp / "flowengine-service"
            shutil.copy(service, stripped)
            run(["strip", str(stripped)])
            report["service"] = {"idleRssBytes": values[len(values) // 2] * 1024,
                                 "strippedBinaryBytes": stripped.stat().st_size,
                                 "binaryBytes": service.stat().st_size,
                                 "note": "binary includes every module the build enabled and "
                                         "the reference nodes; the NFR-LIGHT-004 figure is "
                                         "the core increment only"}
        else:
            report["service"] = None

    size, idle = report["size"], report["idleRss"]
    print(f"label: {args.label or '(none)'}   build: {build_type}   {report['compiler']}")
    print(f"core increment (stripped): {size['coreIncrementBytes'] / MIB:.2f} MiB "
          f"(target <= 8 MiB; unstripped {size['coreIncrementUnstrippedBytes'] / MIB:.2f} MiB)")
    print(f"idle RSS: process floor {idle['baselineProcessBytes'] / MIB:.1f} MiB, "
          f"engine without a graph {idle['engineNoGraphBytes'] / MIB:.1f} MiB (target <= 32 MiB)")
    if report["service"]:
        print(f"flowengine-service idle RSS: {report['service']['idleRssBytes'] / MIB:.1f} MiB, "
              f"stripped binary {report['service']['strippedBinaryBytes'] / MIB:.2f} MiB")
    if args.report:
        args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {args.report}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
