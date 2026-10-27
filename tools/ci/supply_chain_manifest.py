#!/usr/bin/env python3
"""Write the supply-chain manifest of a configured FlowEngine build (FR-DEP-003).

The manifest is JSON (an SPDX-lite subset: name, version, license, sha256, scope) that lists

  * the project version and the source tree hash (sha256 over the sorted (path, file sha256)
    pairs of the tracked files; `git ls-files` when available, else a directory walk);
  * the enabled build options and the optional modules they turn on;
  * every third-party component in that build, with license, version and the sha256 of the
    vendored files: the core and every optional module have none, doctest (MIT, a single
    header) exists only when FE_BUILD_TESTS=ON and is linked into test executables only;
  * the platform libraries the configured targets link (Threads, dl, rt, frameworks, bcrypt,
    ...): they come with the operating system or toolchain and are not shipped by FlowEngine;
  * the CVE scan status. There is no third-party code in the shipped targets, so nothing is
    scanned; the status says so and names the test-only component.

Usage: supply_chain_manifest.py [--build-dir DIR] [--output FILE] [--source-dir DIR]
Requires only the Python 3 standard library. The build directory must be configured (it
holds CMakeCache.txt). With no --output the manifest goes to stdout.
"""

import argparse
import hashlib
import json
import pathlib
import platform
import re
import subprocess
import sys

SCHEMA = "flowengine-supply-chain/1"

# Option -> optional module it enables (the fe_* target family of CMakeLists.txt).
MODULE_OPTIONS = {
    "FE_WITH_TEXT": "fe_text",
    "FE_WITH_PLUGINS": "fe_plugins",
    "FE_WITH_RECORDING": "fe_recording",
    "FE_WITH_PROCESS_PLUGINS": "fe_process_plugins",
    "FE_WITH_REMOTE": "fe_remote",
    "FE_WITH_SHM_IPC": "shared memory IPC extension",
    "FE_WITH_SANDBOX": "plugin host sandbox extension",
    "FE_WITH_GPU_METAL": "fe_gpu_metal",
    "FE_WITH_GPU_CUDA": "fe_gpu_cuda",
    "FE_WITH_SERVICE": "fe_service",
    "FE_BUILD_CLI": "flowengine CLI",
}

TRUE_VALUES = {"ON", "TRUE", "YES", "Y", "1"}


def read_cache(build_dir):
    cache = {}
    types = {}
    path = build_dir / "CMakeCache.txt"
    if not path.is_file():
        sys.exit(f"error: {path} not found; configure the build first")
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        match = re.match(r"^([A-Za-z0-9_.+-]+)(?::[A-Z]+)?=(.*)$", line)
        if match:
            cache[match.group(1)] = match.group(2)
            kind = re.match(r"^[^:=]+:([A-Z]+)=", line)
            types[match.group(1)] = kind.group(1) if kind else ""
    return cache, types


def is_on(cache, name):
    return cache.get(name, "OFF").upper() in TRUE_VALUES


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def tracked_files(source_dir):
    try:
        out = subprocess.run(
            ["git", "-C", str(source_dir), "ls-files", "-z"],
            check=True, capture_output=True,
        ).stdout
        names = [n for n in out.decode("utf-8").split("\0") if n]
        if names:
            return sorted(names), "git ls-files"
    except (OSError, subprocess.CalledProcessError):
        pass
    skipped = {".git", "node_modules"}
    names = []
    for path in source_dir.rglob("*"):
        rel = path.relative_to(source_dir)
        if path.is_file() and not (set(rel.parts) & skipped) \
                and not rel.parts[0].startswith("build"):
            names.append(rel.as_posix())
    return sorted(names), "directory walk"


def source_tree_hash(source_dir):
    names, method = tracked_files(source_dir)
    digest = hashlib.sha256()
    count = 0
    for name in names:
        path = source_dir / name
        if not path.is_file():  # deleted in the working tree, or a submodule entry
            continue
        digest.update(name.encode("utf-8") + b"\0" + sha256_file(path).encode() + b"\n")
        count += 1
    return {"algorithm": "sha256", "value": digest.hexdigest(), "files": count,
            "method": method}


def git_commit(source_dir):
    try:
        out = subprocess.run(["git", "-C", str(source_dir), "rev-parse", "HEAD"],
                             check=True, capture_output=True, text=True).stdout.strip()
        dirty = subprocess.run(["git", "-C", str(source_dir), "status", "--porcelain"],
                               check=True, capture_output=True, text=True).stdout.strip()
        return {"commit": out, "dirty": bool(dirty)}
    except (OSError, subprocess.CalledProcessError):
        return None


def project_version(source_dir):
    text = (source_dir / "CMakeLists.txt").read_text(encoding="utf-8")
    match = re.search(r"project\(\s*flowengine\s+VERSION\s+([0-9][0-9.]*)", text)
    return match.group(1) if match else "unknown"


def doctest_component(source_dir):
    root = source_dir / "tests" / "third_party" / "doctest"
    header = root / "doctest.h"
    if not header.is_file():
        return None
    version = "unknown"
    parts = {}
    for key in ("MAJOR", "MINOR", "PATCH"):
        match = re.search(rf"#define DOCTEST_VERSION_{key} (\d+)", header.read_text(errors="replace"))
        if match:
            parts[key] = match.group(1)
    if len(parts) == 3:
        version = f"{parts['MAJOR']}.{parts['MINOR']}.{parts['PATCH']}"
    files = {"tests/third_party/doctest/doctest.h": sha256_file(header)}
    license_file = root / "LICENSE.txt"
    if license_file.is_file():
        files["tests/third_party/doctest/LICENSE.txt"] = sha256_file(license_file)
    return {
        "name": "doctest",
        "version": version,
        "license": "MIT",
        "supplier": "https://github.com/doctest/doctest",
        "scope": "test-only",
        "linkedInto": "test executables (never fe_core, an optional module, or a shipped tool)",
        "vendored": True,
        "sha256": files,
        "cves": [],
    }


def platform_libraries(cache):
    system = cache.get("CMAKE_SYSTEM_NAME") or platform.system()
    libs = [{"name": "Threads", "provides": "std::thread backend (pthread / Win32)",
             "targets": ["fe_core"]}]
    if system == "Windows":
        libs.append({"name": "bcrypt", "provides": "CNG SHA-256", "targets": ["fe_core"]})
        if is_on(cache, "FE_WITH_PLUGINS"):
            libs.append({"name": "wintrust, crypt32", "provides": "Authenticode check",
                         "targets": ["fe_plugins"]})
        libs.append({"name": "psapi", "provides": "process memory (tools/perf)",
                     "targets": ["fe_perf"], "optional": True})
    else:
        if is_on(cache, "FE_WITH_PLUGINS"):
            libs.append({"name": "dl", "provides": "dlopen (CMAKE_DL_LIBS)",
                         "targets": ["fe_dynamic_library"]})
        if system == "Linux" and is_on(cache, "FE_WITH_SHM_IPC"):
            libs.append({"name": "rt", "provides": "shm_open before glibc 2.34",
                         "targets": ["fe_core"]})
        if system == "Darwin" and is_on(cache, "FE_WITH_PLUGINS"):
            libs.append({"name": "Security.framework, CoreFoundation.framework",
                         "provides": "code signature check", "targets": ["fe_plugins"]})
        if system == "Darwin" and is_on(cache, "FE_WITH_GPU_METAL"):
            libs.append({"name": "Metal.framework, Foundation.framework, libobjc",
                         "provides": "Metal device backend", "targets": ["fe_gpu_metal"]})
    if is_on(cache, "FE_WITH_GPU_CUDA"):
        libs.append({"name": "CUDA driver (loaded at run time with dlopen / LoadLibrary)",
                     "provides": "CUDA device backend", "targets": ["fe_gpu_cuda"]})
    for lib in libs:
        lib["license"] = "operating system / toolchain"
        lib["scope"] = "platform"
        lib["vendored"] = False
    return libs


def build_manifest(source_dir, build_dir):
    cache, types = read_cache(build_dir)
    # The FE_* switches of the build: BOOL options, plus the sanitizer selection.
    options = {k: v for k, v in sorted(cache.items())
               if k.startswith("FE_") and (types.get(k) == "BOOL" or k == "FE_SANITIZE")}
    modules = [name for opt, name in MODULE_OPTIONS.items() if is_on(cache, opt)]
    third_party = []
    if is_on(cache, "FE_BUILD_TESTS"):
        doctest = doctest_component(source_dir)
        if doctest:
            third_party.append(doctest)
    shipped = [c for c in third_party if c["scope"] != "test-only"]
    commit = git_commit(source_dir)
    manifest = {
        "schema": SCHEMA,
        "project": {
            "name": "flowengine",
            "version": project_version(source_dir),
            "license": "not declared (no LICENSE file in the repository)",
            "gitCommit": commit,
            "sourceTreeHash": source_tree_hash(source_dir),
        },
        "build": {
            "type": cache.get("CMAKE_BUILD_TYPE", "") or "(none)",
            "system": cache.get("CMAKE_SYSTEM_NAME") or platform.system(),
            "machine": cache.get("CMAKE_SYSTEM_PROCESSOR") or platform.machine(),
            "cxxCompiler": cache.get("CMAKE_CXX_COMPILER", ""),
            "generator": cache.get("CMAKE_GENERATOR", ""),
            "options": options,
            "optionalModules": modules,
        },
        "thirdParty": third_party,
        "platformLibraries": platform_libraries(cache),
        "cveScan": {
            "status": "not-applicable" if not shipped else "not-run",
            "detail": (
                "no third-party code in the shipped targets; the only third-party component "
                "in this build is test-only" if third_party and not shipped else
                "no third-party code in this build" if not third_party else
                "third-party code is present; no scanner is wired into the build"
            ),
        },
    }
    return manifest


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    default_source = pathlib.Path(__file__).resolve().parents[2]
    parser.add_argument("--source-dir", type=pathlib.Path, default=default_source)
    parser.add_argument("--build-dir", type=pathlib.Path, default=pathlib.Path("build"))
    parser.add_argument("--output", type=pathlib.Path)
    args = parser.parse_args(argv)
    manifest = build_manifest(args.source_dir.resolve(), args.build_dir.resolve())
    text = json.dumps(manifest, indent=2, sort_keys=False) + "\n"
    if args.output:
        args.output.write_text(text, encoding="utf-8")
        print(f"wrote {args.output}")
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
