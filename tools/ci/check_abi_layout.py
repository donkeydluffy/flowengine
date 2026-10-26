#!/usr/bin/env python3
"""Check the layout of the plugin C ABI structs against a committed baseline (NFR-MAINT-003).

The structs of include/flowengine/plugin/abi.h are what plugins built months ago still
share with a newer host (FR-PLUGIN-010/012). The script parses every `typedef struct`
of the header, compiles a tiny probe with the configured C++ compiler that prints
sizeof/alignof of each struct and offsetof/sizeof of each member, and compares the result
with tools/ci/abi_layout_baseline.json:

  * identical layout: pass;
  * a struct or member appended at the end (existing members keep name, offset and size; the
    first new member starts at or after the old sizeof, so a plugin built against the old
    header never sees it as covered by its struct_size), or a new struct: fail with the
    message that the baseline needs --update-baseline, which is the explicit act of
    accepting the append. With the flag the baseline is rewritten;
  * anything else (a removed, reordered, resized or moved member; a smaller struct; a new
    member inside the old size): fail, and --update-baseline refuses to write it. Such a
    change needs a new FE_PLUGIN_ABI_VERSION and a deliberate baseline rewrite by hand.

The baseline is keyed by pointer size (the ABI uses size_t and pointers; the layouts on
LP64 and LLP64 64-bit targets are the same). A pointer size with no baseline entry fails;
add it with --update-baseline on such a target.

Usage: check_abi_layout.py [--cxx COMPILER | --build-dir DIR] [--baseline FILE]
                           [--header FILE] [--update-baseline]
Requires only the Python 3 standard library and a C++ compiler (GCC, Clang or MSVC cl).
"""

import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_HEADER = ROOT / "include" / "flowengine" / "plugin" / "abi.h"
DEFAULT_BASELINE = pathlib.Path(__file__).resolve().parent / "abi_layout_baseline.json"


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def parse_structs(text):
    """Return [(typedef name, [member names])] in header order."""
    text = strip_comments(text)
    structs = []
    for match in re.finditer(r"typedef\s+struct\s+\w*\s*\{(.*?)\}\s*(\w+)\s*;", text, flags=re.S):
        members = []
        for decl in match.group(1).split(";"):
            decl = " ".join(decl.split())
            if not decl:
                continue
            fn = re.search(r"\(\s*\*\s*(\w+)\s*\)", decl)
            if fn:
                members.append(fn.group(1))
                continue
            name = re.search(r"(\w+)\s*(\[[^\]]*\]\s*)*$", decl)
            if not name:
                sys.exit(f"error: cannot parse member of {match.group(2)}: '{decl}'")
            members.append(name.group(1))
        structs.append((match.group(2), members))
    if not structs:
        sys.exit("error: no struct found in the header")
    return structs


def probe_source(header, structs):
    lines = ['#include <cstdio>', '#include <cstddef>', f'#include "{header.as_posix()}"',
             "int main() {",
             '  std::printf("pointer_size %zu\\n", sizeof(void*));',
             '  std::printf("abi_version %u\\n", (unsigned)FE_PLUGIN_ABI_VERSION);']
    for name, members in structs:
        lines.append(f'  std::printf("struct {name} %zu %zu\\n", sizeof({name}), alignof({name}));')
        for member in members:
            lines.append(
                f'  std::printf("member {name} {member} %zu %zu\\n", offsetof({name}, {member}),'
                f" sizeof((({name}*)nullptr)->{member}));")
    lines += ["  return 0;", "}"]
    return "\n".join(lines) + "\n"


def find_compiler(args):
    if args.cxx:
        return args.cxx
    if args.build_dir:
        cache = args.build_dir / "CMakeCache.txt"
        if cache.is_file():
            match = re.search(r"^CMAKE_CXX_COMPILER:\w+=(.+)$", cache.read_text(), flags=re.M)
            if match:
                return match.group(1)
    for candidate in (os.environ.get("CXX"), "c++", "g++", "clang++", "cl"):
        if candidate and shutil.which(candidate):
            return candidate
    sys.exit("error: no C++ compiler found; pass --cxx or --build-dir")


def run_probe(compiler, header, structs):
    with tempfile.TemporaryDirectory() as tmp:
        tmpdir = pathlib.Path(tmp)
        source = tmpdir / "abi_probe.cpp"
        source.write_text(probe_source(header, structs), encoding="utf-8")
        exe = tmpdir / ("abi_probe.exe" if os.name == "nt" else "abi_probe")
        if pathlib.Path(compiler).stem.lower() == "cl":
            cmd = [compiler, "/nologo", "/std:c++17", "/EHsc", str(source), f"/Fe:{exe}",
                   f"/Fo:{tmpdir}\\"]
        else:
            cmd = [compiler, "-std=c++17", str(source), "-o", str(exe)]
        build = subprocess.run(cmd, capture_output=True, text=True, cwd=tmpdir)
        if build.returncode != 0:
            sys.exit(f"error: probe did not compile:\n{build.stdout}{build.stderr}")
        out = subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout
    layout = {"structs": {}}
    for line in out.splitlines():
        words = line.split()
        if words[0] == "pointer_size":
            layout["pointer_size"] = int(words[1])
        elif words[0] == "abi_version":
            layout["abi_version"] = int(words[1])
        elif words[0] == "struct":
            layout["structs"][words[1]] = {"size": int(words[2]), "align": int(words[3]),
                                           "members": []}
        else:
            layout["structs"][words[1]]["members"].append(
                {"name": words[2], "offset": int(words[3]), "size": int(words[4])})
    return layout


def compare(old, new):
    """Return (breaking, additive) lists of messages for struct layouts old -> new."""
    breaking, additive = [], []
    if old["abi_version"] != new["abi_version"]:
        additive.append(f"FE_PLUGIN_ABI_VERSION {old['abi_version']} -> {new['abi_version']}")
    for name, was in old["structs"].items():
        now = new["structs"].get(name)
        if now is None:
            breaking.append(f"{name}: removed")
            continue
        if now["align"] != was["align"]:
            breaking.append(f"{name}: alignment {was['align']} -> {now['align']}")
        kept = len(was["members"])
        if len(now["members"]) < kept:
            breaking.append(f"{name}: members removed")
            continue
        for index, member in enumerate(was["members"]):
            cur = now["members"][index]
            if cur != member:
                breaking.append(f"{name}.{member['name']}: was offset {member['offset']} size "
                                f"{member['size']}, now '{cur['name']}' offset {cur['offset']} "
                                f"size {cur['size']}")
        appended = now["members"][kept:]
        for member in appended:
            if member["offset"] < was["size"]:
                breaking.append(f"{name}.{member['name']}: appended at offset {member['offset']}"
                                f", inside the old size {was['size']}")
            else:
                additive.append(f"{name}.{member['name']}: appended at offset {member['offset']}")
        if now["size"] < was["size"]:
            breaking.append(f"{name}: size {was['size']} -> {now['size']}")
        elif now["size"] != was["size"] and not appended:
            breaking.append(f"{name}: size {was['size']} -> {now['size']} with no new member")
    for name in new["structs"]:
        if name not in old["structs"]:
            additive.append(f"{name}: new struct")
    return breaking, additive


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--cxx", help="C++ compiler (default: from --build-dir, $CXX, c++)")
    parser.add_argument("--build-dir", type=pathlib.Path, help="configured CMake build directory")
    parser.add_argument("--baseline", type=pathlib.Path, default=DEFAULT_BASELINE)
    parser.add_argument("--header", type=pathlib.Path, default=DEFAULT_HEADER)
    parser.add_argument("--update-baseline", action="store_true",
                        help="accept appended members/structs and rewrite the baseline")
    args = parser.parse_args(argv)

    header = args.header.resolve()
    structs = parse_structs(header.read_text(encoding="utf-8"))
    layout = run_probe(find_compiler(args), header, structs)
    key = f"ptr{layout['pointer_size']}"

    baseline = {}
    if args.baseline.is_file():
        baseline = json.loads(args.baseline.read_text(encoding="utf-8"))
    entry = baseline.get("layouts", {}).get(key)
    entry_layout = None
    if entry is not None:
        entry_layout = {"abi_version": entry["abi_version"], "structs": entry["structs"]}

    current = {"abi_version": layout["abi_version"], "structs": layout["structs"]}
    if entry_layout is None:
        print(f"no baseline for pointer size {layout['pointer_size']} in {args.baseline}")
        breaking, additive = [], ["no baseline entry"]
    else:
        breaking, additive = compare(entry_layout, current)

    for message in breaking:
        print(f"ABI BREAK: {message}")
    for message in additive:
        print(f"ABI change (append): {message}")
    if breaking:
        print("The layout changed in a way old plugins cannot survive. Restore it, or bump "
              "FE_PLUGIN_ABI_VERSION and rewrite the baseline by hand.")
        return 1
    if additive:
        if not args.update_baseline:
            print("Appended members change the layout; accept them with --update-baseline.")
            return 1
        baseline.setdefault("layouts", {})[key] = current
        baseline["comment"] = ("Plugin C ABI layout (tools/ci/check_abi_layout.py). Only "
                               "appends may change it, and only through --update-baseline.")
        args.baseline.write_text(json.dumps(baseline, indent=1) + "\n", encoding="utf-8")
        print(f"baseline updated: {args.baseline}")
        return 0
    count = sum(len(s["members"]) for s in layout["structs"].values())
    print(f"ABI layout matches the baseline ({len(layout['structs'])} structs, {count} members, "
          f"{key})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
